#include "win32/wow32_bridge.hpp"
#include "win32/input_sdl.hpp"
#include "win32/lowmem32.hpp"
#include "win32/runtime.hpp"
#include "common/log.hpp"

#include <atomic>
#include <cstring>

namespace urn::win32 {

namespace {

enum class DiDevKind : uint32_t {
  Keyboard = 1,
  Mouse    = 2,
};

struct DirectInput8Com32 {
  uint32_t vtbl32;
  std::atomic<uint32_t> refs{1};
};

struct DirectInputDevice8Com32 {
  uint32_t vtbl32;
  std::atomic<uint32_t> refs{1};
  DiDevKind kind{DiDevKind::Keyboard};
  bool acquired{false};
  bool abs_axis{false};
  bool has_last_mouse{false};
  int32_t last_mx{0};
  int32_t last_my{0};
};

// --- IDirectInputDevice8A/W COM methods (32-bit __stdcall, 32 vtable slots) ---
uint32_t did_QueryInterface(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  auto* self = static_cast<DirectInputDevice8Com32*>(p32(a[0]));
  self->refs.fetch_add(1);
  *static_cast<uint32_t*>(p32(a[2])) = a[0];
  return 0;
}
uint32_t did_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<DirectInputDevice8Com32*>(p32(a[0]))->refs.fetch_add(1) + 1;
}
uint32_t did_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* self = static_cast<DirectInputDevice8Com32*>(p32(a[0]));
  uint32_t r = self->refs.fetch_sub(1) - 1;
  if (r == 0) low32_free(self);
  return r;
}
uint32_t did_GetCapabilities(const uint32_t* a, cpu::Guest32Regs*) {
  auto* self = static_cast<DirectInputDevice8Com32*>(p32(a[0]));
  if (a[1]) {
    auto* caps = static_cast<uint32_t*>(p32(a[1]));
    uint32_t sz = caps[0];
    if (sz >= 24) {
      std::memset(caps, 0, sz);
      caps[0] = sz;
      caps[1] = 0x00000001u; // DIDC_ATTACHED
      caps[2] = (self->kind == DiDevKind::Mouse) ? 0x00000112u : 0x00000413u; // DI8DEVTYPE_MOUSE / KEYBOARD
      caps[3] = (self->kind == DiDevKind::Mouse) ? 3u : 0u; // dwAxes
      caps[4] = (self->kind == DiDevKind::Mouse) ? 5u : 128u; // dwButtons
    }
  }
  return 0;
}
uint32_t did_EnumObjects(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t did_GetProperty(const uint32_t* a, cpu::Guest32Regs*) {
  auto* self = static_cast<DirectInputDevice8Com32*>(p32(a[0]));
  if (a[2]) {
    auto* hdr = static_cast<uint32_t*>(p32(a[2]));
    if (a[1] == 4u /*DIPROP_AXISMODE*/ && hdr[0] >= 20) {
      hdr[4] = self->abs_axis ? 1u : 0u;
    }
  }
  return 0;
}
uint32_t did_SetProperty(const uint32_t* a, cpu::Guest32Regs*) {
  auto* self = static_cast<DirectInputDevice8Com32*>(p32(a[0]));
  if (a[1] == 4u /*DIPROP_AXISMODE*/ && a[2]) {
    const auto* hdr = static_cast<const uint32_t*>(p32(a[2]));
    if (hdr[0] >= 20) self->abs_axis = (hdr[4] == 1u /*DIPROPAXISMODE_ABS*/);
  }
  return 0;
}
uint32_t did_Acquire(const uint32_t* a, cpu::Guest32Regs*) {
  auto* self = static_cast<DirectInputDevice8Com32*>(p32(a[0]));
  self->acquired = true;
  if (self->kind == DiDevKind::Mouse) {
    auto& inp = live_input();
    self->last_mx = inp.mouse_x;
    self->last_my = inp.mouse_y;
    self->has_last_mouse = true;
  }
  return 0; // DI_OK
}
uint32_t did_Unacquire(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<DirectInputDevice8Com32*>(p32(a[0]))->acquired = false;
  return 0;
}
uint32_t did_GetDeviceState(const uint32_t* a, cpu::Guest32Regs*) {
  auto* self = static_cast<DirectInputDevice8Com32*>(p32(a[0]));
  uint32_t cb = a[1];
  void* dst = p32(a[2]);
  if (!dst || cb == 0) return 0x80070057u; // E_INVALIDARG
  std::memset(dst, 0, cb);
  auto& inp = live_input();

  if (self->kind == DiDevKind::Keyboard && cb >= 256) {
    auto* keys = static_cast<uint8_t*>(dst);
    // Map every pressed Win32 VK into its DirectInput DIK_* scancode (PS/2 Set 1, E0 -> +0x80)
    for (uint32_t vk = 1; vk < 255; ++vk) {
      if (!(inp.keys[vk] & 0x80u)) continue;
      bool e0 = false;
      uint16_t sc = vk_to_ps2_scancode(static_cast<uint8_t>(vk), &e0);
      if (sc > 0 && sc < 0x80) {
        uint8_t dik = static_cast<uint8_t>(e0 ? (sc | 0x80u) : sc);
        keys[dik] = 0x80u;
      }
    }
    return 0;
  }

  if (self->kind == DiDevKind::Mouse && cb >= 16) {
    // DIMOUSESTATE (16B) / DIMOUSESTATE2 (20B): int32_t lX, lY, lZ; uint8_t rgbButtons[4 or 8];
    auto* st = static_cast<int32_t*>(dst);
    int32_t cx = inp.mouse_x;
    int32_t cy = inp.mouse_y;
    if (self->abs_axis) {
      st[0] = cx;
      st[1] = cy;
    } else {
      st[0] = self->has_last_mouse ? (cx - self->last_mx) : 0;
      st[1] = self->has_last_mouse ? (cy - self->last_my) : 0;
      self->last_mx = cx;
      self->last_my = cy;
      self->has_last_mouse = true;
    }
    st[2] = 0; // lZ (wheel)
    auto* btns = static_cast<uint8_t*>(dst) + 12;
    btns[0] = (inp.keys[0x01] & 0x80u) ? 0x80u : 0u; // LMB
    btns[1] = (inp.keys[0x02] & 0x80u) ? 0x80u : 0u; // RMB
    btns[2] = (inp.keys[0x04] & 0x80u) ? 0x80u : 0u; // MMB
    btns[3] = (inp.keys[0x05] & 0x80u) ? 0x80u : 0u; // X1
    return 0;
  }
  return 0;
}
uint32_t did_GetDeviceData(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = 0; // 0 buffered events
  return 0;
}
uint32_t did_SetDataFormat(const uint32_t*, cpu::Guest32Regs*)       { return 0; }
uint32_t did_SetEventNotification(const uint32_t*, cpu::Guest32Regs*){ return 0; }
uint32_t did_SetCooperativeLevel(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t did_GetObjectInfo(const uint32_t*, cpu::Guest32Regs*)       { return 0; }
uint32_t did_GetDeviceInfo(const uint32_t*, cpu::Guest32Regs*)       { return 0; }
uint32_t did_RunControlPanel(const uint32_t*, cpu::Guest32Regs*)     { return 0; }
uint32_t did_Initialize(const uint32_t*, cpu::Guest32Regs*)          { return 0; }
uint32_t did_CreateEffect(const uint32_t*, cpu::Guest32Regs*)        { return 0x80004001u; }
uint32_t did_EnumEffects(const uint32_t*, cpu::Guest32Regs*)         { return 0; }
uint32_t did_GetEffectInfo(const uint32_t*, cpu::Guest32Regs*)       { return 0x80004001u; }
uint32_t did_GetForceFeedbackState(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0;
  return 0;
}
uint32_t did_SendForceFeedbackCommand(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t did_EnumCreatedEffectObjects(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t did_Escape(const uint32_t*, cpu::Guest32Regs*)              { return 0x80004001u; }
uint32_t did_Poll(const uint32_t*, cpu::Guest32Regs*)                { return 0; } // DI_OK
uint32_t did_SendDeviceData(const uint32_t*, cpu::Guest32Regs*)      { return 0; }
uint32_t did_EnumEffectsInFile(const uint32_t*, cpu::Guest32Regs*)   { return 0; }
uint32_t did_WriteEffectToFile(const uint32_t*, cpu::Guest32Regs*)   { return 0; }
uint32_t did_BuildActionMap(const uint32_t*, cpu::Guest32Regs*)      { return 0; }
uint32_t did_SetActionMap(const uint32_t*, cpu::Guest32Regs*)        { return 0; }
uint32_t did_GetImageInfo(const uint32_t*, cpu::Guest32Regs*)        { return 0x80004001u; }

uint32_t get_did8_vtable32() {
  static uint32_t s_vtbl32 = 0;
  if (!s_vtbl32) {
    auto* v = static_cast<uint32_t*>(low32_calloc(32, sizeof(uint32_t)));
    auto slot = [&](int idx, const char* nm) {
      v[idx] = to32(resolve_wow32_import("dinput8.dll", nm, 0, false, true));
    };
    slot(0,  "__did8_QueryInterface");
    slot(1,  "__did8_AddRef");
    slot(2,  "__did8_Release");
    slot(3,  "__did8_GetCapabilities");
    slot(4,  "__did8_EnumObjects");
    slot(5,  "__did8_GetProperty");
    slot(6,  "__did8_SetProperty");
    slot(7,  "__did8_Acquire");
    slot(8,  "__did8_Unacquire");
    slot(9,  "__did8_GetDeviceState");
    slot(10, "__did8_GetDeviceData");
    slot(11, "__did8_SetDataFormat");
    slot(12, "__did8_SetEventNotification");
    slot(13, "__did8_SetCooperativeLevel");
    slot(14, "__did8_GetObjectInfo");
    slot(15, "__did8_GetDeviceInfo");
    slot(16, "__did8_RunControlPanel");
    slot(17, "__did8_Initialize");
    slot(18, "__did8_CreateEffect");
    slot(19, "__did8_EnumEffects");
    slot(20, "__did8_GetEffectInfo");
    slot(21, "__did8_GetForceFeedbackState");
    slot(22, "__did8_SendForceFeedbackCommand");
    slot(23, "__did8_EnumCreatedEffectObjects");
    slot(24, "__did8_Escape");
    slot(25, "__did8_Poll");
    slot(26, "__did8_SendDeviceData");
    slot(27, "__did8_EnumEffectsInFile");
    slot(28, "__did8_WriteEffectToFile");
    slot(29, "__did8_BuildActionMap");
    slot(30, "__did8_SetActionMap");
    slot(31, "__did8_GetImageInfo");
    s_vtbl32 = to32(v);
  }
  return s_vtbl32;
}

// --- IDirectInput8A/W COM methods (32-bit __stdcall, 11 vtable slots) ---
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
  // HRESULT CreateDevice(this, REFGUID rguid, LPDIRECTINPUTDEVICE8* lplpDirectInputDevice, LPUNKNOWN)
  if (!a[2]) return 0x80004003u;
  const auto* g = a[1] ? static_cast<const uint32_t*>(p32(a[1])) : nullptr;
  uint32_t d1 = g ? g[0] : 0;
  if (d1 == 0x6F1D2B61u /*GUID_SysKeyboard*/ || d1 == 0x6F1D2B60u /*GUID_SysMouse*/) {
    auto* dev = static_cast<DirectInputDevice8Com32*>(low32_calloc(1, sizeof(DirectInputDevice8Com32)));
    dev->vtbl32 = get_did8_vtable32();
    dev->refs.store(1);
    dev->kind = (d1 == 0x6F1D2B60u) ? DiDevKind::Mouse : DiDevKind::Keyboard;
    *static_cast<uint32_t*>(p32(a[2])) = to32(dev);
    URN_INFO("dinput8", "IDirectInput8::CreateDevice(%s) -> 0x%08x",
             dev->kind == DiDevKind::Mouse ? "GUID_SysMouse" : "GUID_SysKeyboard", to32(dev));
    return 0; // DI_OK
  }
  URN_INFO("dinput8", "IDirectInput8::CreateDevice(guid=0x%08x) -> DIERR_DEVICENOTREG", d1);
  *static_cast<uint32_t*>(p32(a[2])) = 0;
  return 0x80040154u; // DIERR_DEVICENOTREG
}
uint32_t di8_EnumDevices(const uint32_t*, cpu::Guest32Regs*)            { return 0; }
uint32_t di8_GetDeviceStatus(const uint32_t*, cpu::Guest32Regs*)        { return 1; }
uint32_t di8_RunControlPanel(const uint32_t*, cpu::Guest32Regs*)        { return 0; }
uint32_t di8_Initialize(const uint32_t*, cpu::Guest32Regs*)             { return 0; }
uint32_t di8_FindDevice(const uint32_t*, cpu::Guest32Regs*)             { return 0x80070002u; }
uint32_t di8_EnumDevicesBySemantics(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t di8_ConfigureDevices(const uint32_t*, cpu::Guest32Regs*)       { return 0; }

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
  if (!a[3]) return 0x80004003u;
  auto* obj = static_cast<DirectInput8Com32*>(low32_calloc(1, sizeof(DirectInput8Com32)));
  obj->vtbl32 = get_di8_vtable32();
  obj->refs.store(1);
  *static_cast<uint32_t*>(p32(a[3])) = to32(obj);
  URN_INFO("dinput8", "DirectInput8Create(ver=0x%x) -> 0x%08x", a[1], to32(obj));
  return 0; // DI_OK
}

} // namespace

void register_wow32_dinput() {
  reg32_custom("dinput8.dll", "DirectInput8Create",             5, w32_DirectInput8Create);
  reg32_custom("dinput8.dll", "__di8_QueryInterface",           3, di8_QueryInterface);
  reg32_custom("dinput8.dll", "__di8_AddRef",                   1, di8_AddRef);
  reg32_custom("dinput8.dll", "__di8_Release",                  1, di8_Release);
  reg32_custom("dinput8.dll", "__di8_CreateDevice",             4, di8_CreateDevice);
  reg32_custom("dinput8.dll", "__di8_EnumDevices",              5, di8_EnumDevices);
  reg32_custom("dinput8.dll", "__di8_GetDeviceStatus",          2, di8_GetDeviceStatus);
  reg32_custom("dinput8.dll", "__di8_RunControlPanel",          3, di8_RunControlPanel);
  reg32_custom("dinput8.dll", "__di8_Initialize",               3, di8_Initialize);
  reg32_custom("dinput8.dll", "__di8_FindDevice",               4, di8_FindDevice);
  reg32_custom("dinput8.dll", "__di8_EnumDevicesBySemantics",   6, di8_EnumDevicesBySemantics);
  reg32_custom("dinput8.dll", "__di8_ConfigureDevices",         5, di8_ConfigureDevices);

  reg32_custom("dinput8.dll", "__did8_QueryInterface",          3, did_QueryInterface);
  reg32_custom("dinput8.dll", "__did8_AddRef",                  1, did_AddRef);
  reg32_custom("dinput8.dll", "__did8_Release",                 1, did_Release);
  reg32_custom("dinput8.dll", "__did8_GetCapabilities",         2, did_GetCapabilities);
  reg32_custom("dinput8.dll", "__did8_EnumObjects",             4, did_EnumObjects);
  reg32_custom("dinput8.dll", "__did8_GetProperty",             3, did_GetProperty);
  reg32_custom("dinput8.dll", "__did8_SetProperty",             3, did_SetProperty);
  reg32_custom("dinput8.dll", "__did8_Acquire",                 1, did_Acquire);
  reg32_custom("dinput8.dll", "__did8_Unacquire",               1, did_Unacquire);
  reg32_custom("dinput8.dll", "__did8_GetDeviceState",          3, did_GetDeviceState);
  reg32_custom("dinput8.dll", "__did8_GetDeviceData",           5, did_GetDeviceData);
  reg32_custom("dinput8.dll", "__did8_SetDataFormat",           2, did_SetDataFormat);
  reg32_custom("dinput8.dll", "__did8_SetEventNotification",    2, did_SetEventNotification);
  reg32_custom("dinput8.dll", "__did8_SetCooperativeLevel",     3, did_SetCooperativeLevel);
  reg32_custom("dinput8.dll", "__did8_GetObjectInfo",           4, did_GetObjectInfo);
  reg32_custom("dinput8.dll", "__did8_GetDeviceInfo",           2, did_GetDeviceInfo);
  reg32_custom("dinput8.dll", "__did8_RunControlPanel",         3, did_RunControlPanel);
  reg32_custom("dinput8.dll", "__did8_Initialize",              4, did_Initialize);
  reg32_custom("dinput8.dll", "__did8_CreateEffect",            5, did_CreateEffect);
  reg32_custom("dinput8.dll", "__did8_EnumEffects",             4, did_EnumEffects);
  reg32_custom("dinput8.dll", "__did8_GetEffectInfo",           3, did_GetEffectInfo);
  reg32_custom("dinput8.dll", "__did8_GetForceFeedbackState",   2, did_GetForceFeedbackState);
  reg32_custom("dinput8.dll", "__did8_SendForceFeedbackCommand",2, did_SendForceFeedbackCommand);
  reg32_custom("dinput8.dll", "__did8_EnumCreatedEffectObjects",4, did_EnumCreatedEffectObjects);
  reg32_custom("dinput8.dll", "__did8_Escape",                  2, did_Escape);
  reg32_custom("dinput8.dll", "__did8_Poll",                    1, did_Poll);
  reg32_custom("dinput8.dll", "__did8_SendDeviceData",          5, did_SendDeviceData);
  reg32_custom("dinput8.dll", "__did8_EnumEffectsInFile",       5, did_EnumEffectsInFile);
  reg32_custom("dinput8.dll", "__did8_WriteEffectToFile",       5, did_WriteEffectToFile);
  reg32_custom("dinput8.dll", "__did8_BuildActionMap",          4, did_BuildActionMap);
  reg32_custom("dinput8.dll", "__did8_SetActionMap",            4, did_SetActionMap);
  reg32_custom("dinput8.dll", "__did8_GetImageInfo",            2, did_GetImageInfo);
}

} // namespace urn::win32
