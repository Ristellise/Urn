#include "win32/wow32_bridge.hpp"
#include "win32/lowmem32.hpp"
#include "win32/runtime.hpp"
#include "common/log.hpp"

#include <atomic>
#include <cstring>

namespace urn::win32 {

namespace {

struct DirectInput8Com32 {
  uint32_t vtbl32;
  std::atomic<uint32_t> refs{1};
};

// IDirectInput8W COM methods (32-bit __stdcall, arg[0] = this)
uint32_t di8_QueryInterface(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u; // E_POINTER
  const auto* g = static_cast<const uint32_t*>(p32(a[1]));
  if (g && (g[0] == 0x00000000u || g[0] == 0xBF798030u || g[0] == 0xBF798031u)) {
    auto* self = static_cast<DirectInput8Com32*>(p32(a[0]));
    self->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[2])) = a[0];
    return 0; // S_OK
  }
  *static_cast<uint32_t*>(p32(a[2])) = 0;
  return 0x80004002u; // E_NOINTERFACE
}
uint32_t di8_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<DirectInput8Com32*>(p32(a[0]))->refs.fetch_add(1) + 1;
}
uint32_t di8_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* self = static_cast<DirectInput8Com32*>(p32(a[0]));
  uint32_t r = self->refs.fetch_sub(1) - 1;
  if (r == 0) low32_free(self);
  return r;
}
uint32_t di8_CreateDevice(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = 0;
  return 0x80040154u; // DIERR_DEVICENOTREG (gamepads served via XInput -> SDL3)
}
uint32_t di8_EnumDevices(const uint32_t*, cpu::Guest32Regs*) {
  return 0; // DI_OK (0 legacy DirectInput devices; XInput handles SDL3 gamepads)
}
uint32_t di8_GetDeviceStatus(const uint32_t*, cpu::Guest32Regs*) {
  return 1; // DI_NOTATTACHED
}
uint32_t di8_RunControlPanel(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t di8_Initialize(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t di8_FindDevice(const uint32_t*, cpu::Guest32Regs*) { return 0x80070002u; }
uint32_t di8_EnumDevicesBySemantics(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t di8_ConfigureDevices(const uint32_t*, cpu::Guest32Regs*) { return 0; }

uint32_t get_di8_vtable32() {
  static uint32_t s_vtbl32 = 0;
  if (!s_vtbl32) {
    auto* v = static_cast<uint32_t*>(low32_calloc(11, sizeof(uint32_t)));
    auto slot = [&](int idx, const char* nm) {
      v[idx] = to32(resolve_wow32_import("dinput8.dll", nm, 0, false, true));
    };
    slot(0,  "__di8_QueryInterface");
    slot(1,  "__di8_AddRef");
    slot(2,  "__di8_Release");
    slot(3,  "__di8_CreateDevice");
    slot(4,  "__di8_EnumDevices");
    slot(5,  "__di8_GetDeviceStatus");
    slot(6,  "__di8_RunControlPanel");
    slot(7,  "__di8_Initialize");
    slot(8,  "__di8_FindDevice");
    slot(9,  "__di8_EnumDevicesBySemantics");
    slot(10, "__di8_ConfigureDevices");
    s_vtbl32 = to32(v);
  }
  return s_vtbl32;
}

uint32_t w32_DirectInput8Create(const uint32_t* a, cpu::Guest32Regs*) {
  // HRESULT DirectInput8Create(HINSTANCE, DWORD dwVersion, REFIID, LPVOID* ppvOut, LPUNKNOWN)
  if (!a[3]) return 0x80004003u;
  auto* obj = static_cast<DirectInput8Com32*>(low32_calloc(1, sizeof(DirectInput8Com32)));
  obj->vtbl32 = get_di8_vtable32();
  obj->refs.store(1);
  *static_cast<uint32_t*>(p32(a[3])) = to32(obj);
  URN_INFO("dinput8", "DirectInput8Create(ver=0x%x) -> 0x%08x", a[1], to32(obj));
  return 0; // DI_OK
}

uint32_t w32_AMGetErrorTextW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || a[2] == 0) return 0;
  char tmp[64];
  int n = std::snprintf(tmp, sizeof(tmp), "HRESULT 0x%08x", a[0]);
  uint32_t copy = std::min<uint32_t>(a[2] - 1, static_cast<uint32_t>(n));
  auto* dst = static_cast<char16_t*>(p32(a[1]));
  for (uint32_t i = 0; i < copy; ++i) dst[i] = static_cast<char16_t>(tmp[i]);
  dst[copy] = 0;
  return copy;
}

} // namespace

void register_wow32_dinput() {
  reg32_custom("quartz.dll",  "AMGetErrorTextW",            3, w32_AMGetErrorTextW);
  reg32_custom("dinput8.dll", "DirectInput8Create",         5, w32_DirectInput8Create);
  reg32_custom("dinput8.dll", "__di8_QueryInterface",       3, di8_QueryInterface);
  reg32_custom("dinput8.dll", "__di8_AddRef",               1, di8_AddRef);
  reg32_custom("dinput8.dll", "__di8_Release",              1, di8_Release);
  reg32_custom("dinput8.dll", "__di8_CreateDevice",         4, di8_CreateDevice);
  reg32_custom("dinput8.dll", "__di8_EnumDevices",          5, di8_EnumDevices);
  reg32_custom("dinput8.dll", "__di8_GetDeviceStatus",      2, di8_GetDeviceStatus);
  reg32_custom("dinput8.dll", "__di8_RunControlPanel",      3, di8_RunControlPanel);
  reg32_custom("dinput8.dll", "__di8_Initialize",           3, di8_Initialize);
  reg32_custom("dinput8.dll", "__di8_FindDevice",           4, di8_FindDevice);
  reg32_custom("dinput8.dll", "__di8_EnumDevicesBySemantics", 6, di8_EnumDevicesBySemantics);
  reg32_custom("dinput8.dll", "__di8_ConfigureDevices",     5, di8_ConfigureDevices);
}

} // namespace urn::win32
