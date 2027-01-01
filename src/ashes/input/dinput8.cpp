#include "ashes/input/input_sdl.hpp"
#include "cpu/exec_backend.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/runtime.hpp"
#include "runtime/wow32_bridge.hpp"
#include "common/log.hpp"

#include <atomic>
#include <cstring>

namespace urn::win32 {

namespace {

enum class DiDevKind : uint32_t {
  Keyboard = 1,
  Mouse    = 2,
};

// Shared DirectInput8 device state shared by both 64-bit and 32-bit COM wrappers.
struct DiDeviceState {
  DiDevKind kind{DiDevKind::Keyboard};
  bool acquired{false};
  bool abs_axis{false};
  bool has_last_mouse{false};
  int32_t last_mx{0};
  int32_t last_my{0};

  void on_acquire() {
    acquired = true;
    if (kind == DiDevKind::Mouse) {
      const auto& inp = live_input();
      last_mx = inp.mouse_x;
      last_my = inp.mouse_y;
      has_last_mouse = true;
    }
  }

  uint32_t get_state(uint32_t cb, void* dst) {
    if (!dst || cb == 0) return 0x80070057u; // E_INVALIDARG
    if (kind == DiDevKind::Keyboard && cb >= 256) {
      fill_dinput_keyboard_state(static_cast<uint8_t*>(dst));
      return 0;
    }
    if (kind == DiDevKind::Mouse && cb >= 16) {
      fill_dinput_mouse_state(dst, cb, abs_axis, &has_last_mouse, &last_mx, &last_my);
      return 0;
    }
    std::memset(dst, 0, cb);
    return 0;
  }
};

// ===========================================================================
// 1. PE64 DirectInput8 COM adapters (URN_MS_ABI)
// ===========================================================================

struct DI8Obj64 {
  void** vtable;
  std::atomic<uint32_t> refs{1};
  bool is_wide{false};
  DiDeviceState st{};
};

struct DiGuid {
  uint32_t d1;
  uint16_t d2, d3;
  uint8_t  d4[8];
};
static_assert(sizeof(DiGuid) == 16);

constexpr DiGuid kGuidSysMouse    = {0x6F1D2B60u, 0xD5A0u, 0x11CFu, {0xBF,0xC7,0x44,0x45,0x53,0x54,0x00,0x00}};
constexpr DiGuid kGuidSysKeyboard = {0x6F1D2B61u, 0xD5A0u, 0x11CFu, {0xBF,0xC7,0x44,0x45,0x53,0x54,0x00,0x00}};

struct DIDEVICEINSTANCEA_LOCAL {
  DWORD  dwSize;
  DiGuid guidInstance;
  DiGuid guidProduct;
  DWORD  dwDevType;
  char   tszInstanceName[260];
  char   tszProductName[260];
  DiGuid guidFFDriver;
  WORD   wUsagePage;
  WORD   wUsage;
};
static_assert(sizeof(DIDEVICEINSTANCEA_LOCAL) == 580);

struct DIDEVICEINSTANCEW_LOCAL {
  DWORD    dwSize;
  DiGuid   guidInstance;
  DiGuid   guidProduct;
  DWORD    dwDevType;
  char16_t tszInstanceName[260];
  char16_t tszProductName[260];
  DiGuid   guidFFDriver;
  WORD     wUsagePage;
  WORD     wUsage;
};
static_assert(sizeof(DIDEVICEINSTANCEW_LOCAL) == 1100);

URN_MS_ABI LONG di64_QueryInterface(DI8Obj64* self, const void*, void** ppv) {
  if (!ppv) return static_cast<LONG>(0x80004003u);
  if (self) self->refs.fetch_add(1);
  *ppv = self;
  return 0;
}
URN_MS_ABI uint32_t di64_AddRef(DI8Obj64* self) {
  return self ? self->refs.fetch_add(1) + 1 : 1;
}
URN_MS_ABI uint32_t di64_Release(DI8Obj64* self) {
  if (!self) return 0;
  uint32_t r = self->refs.fetch_sub(1) - 1;
  if (r == 0) delete self;
  return r;
}
URN_MS_ABI LONG di64_ReturnOk(DI8Obj64*) { return 0; }
URN_MS_ABI LONG di64_GetCapabilities(DI8Obj64* self, void* lpCaps) {
  if (!self || !lpCaps) return static_cast<LONG>(0x80070057u);
  auto* caps = static_cast<uint32_t*>(lpCaps);
  uint32_t sz = caps[0];
  if (sz >= 24) {
    std::memset(caps, 0, sz);
    caps[0] = sz;
    caps[1] = 0x00000001u; // DIDC_ATTACHED
    caps[2] = (self->st.kind == DiDevKind::Mouse) ? 0x00000112u : 0x00000413u;
    caps[3] = (self->st.kind == DiDevKind::Mouse) ? 3u : 0u;
    caps[4] = (self->st.kind == DiDevKind::Mouse) ? 5u : 128u;
  }
  return 0;
}
URN_MS_ABI LONG di64_GetProperty(DI8Obj64* self, const void* rguidProp, void* pdiph) {
  if (self && pdiph && reinterpret_cast<uintptr_t>(rguidProp) == 4u /*DIPROP_AXISMODE*/) {
    auto* hdr = static_cast<uint32_t*>(pdiph);
    if (hdr[0] >= 20) hdr[4] = self->st.abs_axis ? 1u : 0u;
  }
  return 0;
}
URN_MS_ABI LONG di64_SetProperty(DI8Obj64* self, const void* rguidProp, const void* pdiph) {
  if (self && pdiph && reinterpret_cast<uintptr_t>(rguidProp) == 4u /*DIPROP_AXISMODE*/) {
    const auto* hdr = static_cast<const uint32_t*>(pdiph);
    if (hdr[0] >= 20) self->st.abs_axis = (hdr[4] == 1u);
  }
  return 0;
}
URN_MS_ABI LONG di64_Acquire(DI8Obj64* self) {
  if (self) self->st.on_acquire();
  return 0;
}
URN_MS_ABI LONG di64_Unacquire(DI8Obj64* self) {
  if (self) self->st.acquired = false;
  return 0;
}
URN_MS_ABI LONG di64_GetDeviceState(DI8Obj64* self, DWORD cbData, void* lpvData) {
  return self ? static_cast<LONG>(self->st.get_state(cbData, lpvData)) : 0;
}
URN_MS_ABI LONG di64_GetDeviceData(DI8Obj64*, DWORD, void*, DWORD* pdwInOut, DWORD) {
  if (pdwInOut) *pdwInOut = 0;
  return 0;
}

URN_MS_ABI LONG di64_EnumDevices(DI8Obj64* self, DWORD dwDevType, void* lpCallback, void* pvRef, DWORD /*dwFlags*/) {
  if (!lpCallback) return static_cast<LONG>(0x80070057u);
  uint32_t cls = dwDevType & 0xFFu;
  bool want_mouse = (cls == 0 /*DI8DEVCLASS_ALL*/ || cls == 2 /*DI8DEVCLASS_POINTER*/ || cls == 0x12 /*DI8DEVTYPE_MOUSE*/);
  bool want_kbd   = (cls == 0 /*DI8DEVCLASS_ALL*/ || cls == 3 /*DI8DEVCLASS_KEYBOARD*/ || cls == 0x13 /*DI8DEVTYPE_KEYBOARD*/);

  auto emit = [&](const DiGuid& g, DWORD dev_type, const char* name, WORD usage_page, WORD usage) -> bool {
    uint64_t cont = 1;
    if (self && self->is_wide) {
      DIDEVICEINSTANCEW_LOCAL inst{};
      inst.dwSize = sizeof(inst);
      inst.guidInstance = g;
      inst.guidProduct = g;
      inst.dwDevType = dev_type;
      for (size_t i = 0; name[i] && i < 259; ++i) {
        inst.tszInstanceName[i] = static_cast<char16_t>(name[i]);
        inst.tszProductName[i]  = static_cast<char16_t>(name[i]);
      }
      inst.wUsagePage = usage_page;
      inst.wUsage = usage;
      cont = cpu::backend().call_guest64(reinterpret_cast<uint64_t>(lpCallback),
                                         reinterpret_cast<uint64_t>(&inst),
                                         reinterpret_cast<uint64_t>(pvRef));
    } else {
      DIDEVICEINSTANCEA_LOCAL inst{};
      inst.dwSize = sizeof(inst);
      inst.guidInstance = g;
      inst.guidProduct = g;
      inst.dwDevType = dev_type;
      std::snprintf(inst.tszInstanceName, sizeof(inst.tszInstanceName), "%s", name);
      std::snprintf(inst.tszProductName, sizeof(inst.tszProductName), "%s", name);
      inst.wUsagePage = usage_page;
      inst.wUsage = usage;
      cont = cpu::backend().call_guest64(reinterpret_cast<uint64_t>(lpCallback),
                                         reinterpret_cast<uint64_t>(&inst),
                                         reinterpret_cast<uint64_t>(pvRef));
    }
    return cont != 0; // DIENUM_CONTINUE = 1, DIENUM_STOP = 0
  };

  if (want_mouse) {
    if (!emit(kGuidSysMouse, 0x00000112u /*DI8DEVTYPE_MOUSE|SUBTYPE*/, "Mouse", 1, 2)) return 0;
  }
  if (want_kbd) {
    if (!emit(kGuidSysKeyboard, 0x00000413u /*DI8DEVTYPE_KEYBOARD|PCENH*/, "Keyboard", 1, 6)) return 0;
  }
  return 0;
}

void* g_di8_dev_vt64[36]{};
void* g_di8_vt64[16]{};
bool  g_di8_vt64_inited = false;

URN_MS_ABI LONG di64_CreateDevice(DI8Obj64* self, const uint32_t* rguid, void** ppDev, void*) {
  if (!ppDev) return static_cast<LONG>(0x80004003u);
  uint32_t d1 = rguid ? rguid[0] : 0x6F1D2B61u;
  if (d1 != 0x6F1D2B61u /*GUID_SysKeyboard*/ && d1 != 0x6F1D2B60u /*GUID_SysMouse*/) {
    *ppDev = nullptr;
    return static_cast<LONG>(0x80040154u); // DIERR_DEVICENOTREG
  }
  auto* dev = new DI8Obj64{g_di8_dev_vt64};
  dev->is_wide = self ? self->is_wide : false;
  dev->st.kind = (d1 == 0x6F1D2B60u) ? DiDevKind::Mouse : DiDevKind::Keyboard;
  *ppDev = dev;
  URN_INFO("dinput8", "IDirectInput8::CreateDevice(%s) -> %p",
           dev->st.kind == DiDevKind::Mouse ? "GUID_SysMouse" : "GUID_SysKeyboard",
           static_cast<void*>(dev));
  return 0;
}

void* g_di7_vt64[16]{};

URN_MS_ABI LONG di64_CreateDeviceEx(DI8Obj64* self, const uint32_t* rguid, const uint32_t* /*riid*/, void** ppDev, void* outer) {
  return di64_CreateDevice(self, rguid, ppDev, outer);
}

URN_MS_ABI LONG dinput8_DirectInput8Create64(HANDLE, DWORD dwVersion, const uint32_t* riid, void** ppvOut, void*) {
  if (!g_di8_vt64_inited) {
    g_di8_vt64_inited = true;
    void* ok_thunk = cpu::wrap_com64_slot(&di64_ReturnOk);
    for (auto& s : g_di8_vt64) s = ok_thunk;
    g_di8_vt64[0] = cpu::wrap_com64_slot(&di64_QueryInterface);
    g_di8_vt64[1] = cpu::wrap_com64_slot(&di64_AddRef);
    g_di8_vt64[2] = cpu::wrap_com64_slot(&di64_Release);
    g_di8_vt64[3] = cpu::wrap_com64_slot(&di64_CreateDevice);
    g_di8_vt64[4] = cpu::wrap_com64_slot(&di64_EnumDevices);
    for (size_t i = 0; i < 16; ++i) g_di7_vt64[i] = g_di8_vt64[i];
    g_di7_vt64[9] = cpu::wrap_com64_slot(&di64_CreateDeviceEx);
    for (auto& s : g_di8_dev_vt64) s = ok_thunk;
    g_di8_dev_vt64[0]  = g_di8_vt64[0];
    g_di8_dev_vt64[1]  = g_di8_vt64[1];
    g_di8_dev_vt64[2]  = g_di8_vt64[2];
    g_di8_dev_vt64[3]  = cpu::wrap_com64_slot(&di64_GetCapabilities);
    g_di8_dev_vt64[5]  = cpu::wrap_com64_slot(&di64_GetProperty);
    g_di8_dev_vt64[6]  = cpu::wrap_com64_slot(&di64_SetProperty);
    g_di8_dev_vt64[7]  = cpu::wrap_com64_slot(&di64_Acquire);
    g_di8_dev_vt64[8]  = cpu::wrap_com64_slot(&di64_Unacquire);
    g_di8_dev_vt64[9]  = cpu::wrap_com64_slot(&di64_GetDeviceState);
    g_di8_dev_vt64[10] = cpu::wrap_com64_slot(&di64_GetDeviceData);
  }
  if (!ppvOut) return static_cast<LONG>(0x80070057u);
  bool is_di7 = (dwVersion < 0x0800u) || (riid && riid[0] != 0xBF798030u && riid[0] != 0xBF798031u);
  auto* obj = new DI8Obj64{is_di7 ? g_di7_vt64 : g_di8_vt64};
  // All DirectInput Wide IIDs end in an odd Data1 (89521361, 5944E663, 9A4CB685, BF798031)
  obj->is_wide = riid ? ((riid[0] & 1u) != 0) : true;
  *ppvOut = obj;
  URN_INFO("dinput8", "DirectInputCreate(ver=0x%x, di7=%d, wide=%d) -> %p",
           dwVersion, is_di7 ? 1 : 0, obj->is_wide ? 1 : 0, static_cast<void*>(obj));
  return 0;
}

URN_MS_ABI LONG dinput_DirectInputCreateA64(HANDLE hinst, DWORD ver, void** ppDI, void* outer) {
  static constexpr uint32_t kIidDi1A[4] = {0x89521360u, 0, 0, 0};
  return dinput8_DirectInput8Create64(hinst, ver, kIidDi1A, ppDI, outer);
}
URN_MS_ABI LONG dinput_DirectInputCreateW64(HANDLE hinst, DWORD ver, void** ppDI, void* outer) {
  static constexpr uint32_t kIidDi1W[4] = {0x89521361u, 0, 0, 0};
  return dinput8_DirectInput8Create64(hinst, ver, kIidDi1W, ppDI, outer);
}

// ===========================================================================
// 2. PE32 DirectInput8 COM adapters (lowmem32 vtables)
// ===========================================================================

struct DirectInput8Com32 {
  uint32_t vtbl32;
  std::atomic<uint32_t> refs{1};
  bool is_wide = true;
};

struct DirectInputDevice8Com32 {
  uint32_t vtbl32;
  std::atomic<uint32_t> refs{1};
  DiDeviceState st{};
};

uint32_t did_QueryInterface(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  static_cast<DirectInputDevice8Com32*>(p32(a[0]))->refs.fetch_add(1);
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
      caps[2] = (self->st.kind == DiDevKind::Mouse) ? 0x00000112u : 0x00000413u;
      caps[3] = (self->st.kind == DiDevKind::Mouse) ? 3u : 0u;
      caps[4] = (self->st.kind == DiDevKind::Mouse) ? 5u : 128u;
    }
  }
  return 0;
}
uint32_t did_GetProperty(const uint32_t* a, cpu::Guest32Regs*) {
  auto* self = static_cast<DirectInputDevice8Com32*>(p32(a[0]));
  if (a[2] && a[1] == 4u /*DIPROP_AXISMODE*/) {
    auto* hdr = static_cast<uint32_t*>(p32(a[2]));
    if (hdr[0] >= 20) hdr[4] = self->st.abs_axis ? 1u : 0u;
  }
  return 0;
}
uint32_t did_SetProperty(const uint32_t* a, cpu::Guest32Regs*) {
  auto* self = static_cast<DirectInputDevice8Com32*>(p32(a[0]));
  if (a[2] && a[1] == 4u /*DIPROP_AXISMODE*/) {
    const auto* hdr = static_cast<const uint32_t*>(p32(a[2]));
    if (hdr[0] >= 20) self->st.abs_axis = (hdr[4] == 1u);
  }
  return 0;
}
uint32_t did_Acquire(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<DirectInputDevice8Com32*>(p32(a[0]))->st.on_acquire();
  return 0;
}
uint32_t did_Unacquire(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<DirectInputDevice8Com32*>(p32(a[0]))->st.acquired = false;
  return 0;
}
uint32_t did_GetDeviceState(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<DirectInputDevice8Com32*>(p32(a[0]))->st.get_state(a[1], p32(a[2]));
}
uint32_t did_GetDeviceData(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = 0;
  return 0;
}
uint32_t did_GetForceFeedbackState(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0;
  return 0;
}
uint32_t did_Ok(const uint32_t*, cpu::Guest32Regs*)      { return 0; }
uint32_t did_NotImpl(const uint32_t*, cpu::Guest32Regs*) { return 0x80004001u; }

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

uint32_t di8_QueryInterface(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  const auto* g = static_cast<const uint32_t*>(p32(a[1]));
  if (g && (g[0] == 0x00000000u || g[0] == 0xBF798030u || g[0] == 0xBF798031u)) {
    static_cast<DirectInput8Com32*>(p32(a[0]))->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[2])) = a[0];
    return 0;
  }
  *static_cast<uint32_t*>(p32(a[2])) = 0;
  return 0x80004002u;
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
  if (!a[2]) return 0x80004003u;
  const auto* g = a[1] ? static_cast<const uint32_t*>(p32(a[1])) : nullptr;
  uint32_t d1 = g ? g[0] : 0;
  if (d1 == 0x6F1D2B61u || d1 == 0x6F1D2B60u) {
    auto* dev = static_cast<DirectInputDevice8Com32*>(low32_calloc(1, sizeof(DirectInputDevice8Com32)));
    dev->vtbl32 = get_did8_vtable32();
    dev->refs.store(1);
    dev->st.kind = (d1 == 0x6F1D2B60u) ? DiDevKind::Mouse : DiDevKind::Keyboard;
    *static_cast<uint32_t*>(p32(a[2])) = to32(dev);
    URN_INFO("dinput8", "IDirectInput8::CreateDevice(%s) -> 0x%08x",
             dev->st.kind == DiDevKind::Mouse ? "GUID_SysMouse" : "GUID_SysKeyboard", to32(dev));
    return 0;
  }
  URN_INFO("dinput8", "IDirectInput8::CreateDevice(guid=0x%08x) -> DIERR_DEVICENOTREG", d1);
  *static_cast<uint32_t*>(p32(a[2])) = 0;
  return 0x80040154u;
}
uint32_t di8_GetDeviceStatus(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t di8_FindDevice(const uint32_t*, cpu::Guest32Regs*)      { return 0x80070002u; }

uint32_t di8_EnumDevices(const uint32_t* a, cpu::Guest32Regs*) {
  // HRESULT EnumDevices(this, dwDevType, lpCallback, pvRef, dwFlags)
  if (!a[2]) return 0x80070057u;
  auto* self = static_cast<DirectInput8Com32*>(p32(a[0]));
  uint32_t cls = a[1] & 0xFFu;
  bool want_mouse = (cls == 0 || cls == 2 || cls == 0x12);
  bool want_kbd   = (cls == 0 || cls == 3 || cls == 0x13);
  auto emit = [&](const DiGuid& g, DWORD dev_type, const char* name, WORD usage_page, WORD usage) -> bool {
    uint32_t cont = 1;
    if (self && self->is_wide) {
      auto* inst = static_cast<DIDEVICEINSTANCEW_LOCAL*>(low32_calloc(1, sizeof(DIDEVICEINSTANCEW_LOCAL)));
      if (!inst) return false;
      inst->dwSize = sizeof(DIDEVICEINSTANCEW_LOCAL);
      inst->guidInstance = g;
      inst->guidProduct = g;
      inst->dwDevType = dev_type;
      for (size_t i = 0; name[i] && i < 259; ++i) {
        inst->tszInstanceName[i] = static_cast<char16_t>(name[i]);
        inst->tszProductName[i]  = static_cast<char16_t>(name[i]);
      }
      inst->wUsagePage = usage_page;
      inst->wUsage = usage;
      uint32_t cb_args[2] = {to32(inst), a[3]};
      cont = cpu::backend().call_guest32(a[2], cb_args, 2);
      low32_free(inst);
    } else {
      auto* inst = static_cast<DIDEVICEINSTANCEA_LOCAL*>(low32_calloc(1, sizeof(DIDEVICEINSTANCEA_LOCAL)));
      if (!inst) return false;
      inst->dwSize = sizeof(DIDEVICEINSTANCEA_LOCAL);
      inst->guidInstance = g;
      inst->guidProduct = g;
      inst->dwDevType = dev_type;
      std::snprintf(inst->tszInstanceName, sizeof(inst->tszInstanceName), "%s", name);
      std::snprintf(inst->tszProductName, sizeof(inst->tszProductName), "%s", name);
      inst->wUsagePage = usage_page;
      inst->wUsage = usage;
      uint32_t cb_args[2] = {to32(inst), a[3]};
      cont = cpu::backend().call_guest32(a[2], cb_args, 2);
      low32_free(inst);
    }
    return cont != 0;
  };
  if (want_mouse && !emit(kGuidSysMouse, 0x00000112u, "Mouse", 1, 2)) return 0;
  if (want_kbd   && !emit(kGuidSysKeyboard, 0x00000413u, "Keyboard", 1, 6)) return 0;
  return 0;
}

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

uint32_t di7_CreateDeviceEx(const uint32_t* a, cpu::Guest32Regs* r) {
  uint32_t fwd[4] = {a[0], a[1], a[3], a[4]};
  return di8_CreateDevice(fwd, r);
}

uint32_t get_di7_vtable32() {
  static uint32_t s_vtbl32 = 0;
  if (!s_vtbl32) {
    auto* v = static_cast<uint32_t*>(low32_calloc(10, sizeof(uint32_t)));
    auto slot = [&](int idx, const char* nm) {
      v[idx] = to32(resolve_wow32_import("dinput8.dll", nm, 0, false, true));
    };
    slot(0, "__di8_QueryInterface");
    slot(1, "__di8_AddRef");
    slot(2, "__di8_Release");
    slot(3, "__di8_CreateDevice");
    slot(4, "__di8_EnumDevices");
    slot(5, "__di8_GetDeviceStatus");
    slot(6, "__di8_RunControlPanel");
    slot(7, "__di8_Initialize");
    slot(8, "__di8_FindDevice");
    slot(9, "__di7_CreateDeviceEx");
    s_vtbl32 = to32(v);
  }
  return s_vtbl32;
}

uint32_t w32_DirectInput8Create(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[3]) return 0x80004003u;
  auto* obj = static_cast<DirectInput8Com32*>(low32_calloc(1, sizeof(DirectInput8Com32)));
  uint32_t d1 = a[2] ? *static_cast<const uint32_t*>(p32(a[2])) : 0xBF798031u;
  bool is_di7 = (a[1] < 0x0800u) || (d1 != 0xBF798030u && d1 != 0xBF798031u);
  obj->vtbl32 = is_di7 ? get_di7_vtable32() : get_di8_vtable32();
  obj->refs.store(1);
  obj->is_wide = (d1 & 1u) != 0;
  *static_cast<uint32_t*>(p32(a[3])) = to32(obj);
  URN_INFO("dinput8", "DirectInputCreate(ver=0x%x, di7=%d, wide=%d) -> 0x%08x",
           a[1], is_di7 ? 1 : 0, obj->is_wide ? 1 : 0, to32(obj));
  return 0;
}

uint32_t w32_DirectInputCreateA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  auto* obj = static_cast<DirectInput8Com32*>(low32_calloc(1, sizeof(DirectInput8Com32)));
  obj->vtbl32 = get_di7_vtable32();
  obj->refs.store(1);
  obj->is_wide = false;
  *static_cast<uint32_t*>(p32(a[2])) = to32(obj);
  URN_INFO("dinput8", "DirectInputCreateA(ver=0x%x) -> 0x%08x", a[1], to32(obj));
  return 0;
}

uint32_t w32_DirectInputCreateW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  auto* obj = static_cast<DirectInput8Com32*>(low32_calloc(1, sizeof(DirectInput8Com32)));
  obj->vtbl32 = get_di7_vtable32();
  obj->refs.store(1);
  obj->is_wide = true;
  *static_cast<uint32_t*>(p32(a[2])) = to32(obj);
  URN_INFO("dinput8", "DirectInputCreateW(ver=0x%x) -> 0x%08x", a[1], to32(obj));
  return 0;
}

} // namespace

void register_dinput8_apis(Runtime& rt) {
  rt.register_api_with_32("dinput8.dll", "DirectInput8Create",  &dinput8_DirectInput8Create64, 5, w32_DirectInput8Create);
  // DirectInput 1–7 (dinput.dll) shares the exact same SDL3 device state & vtable prefix (slots 0..8)!
  rt.register_api_with_32("dinput.dll",  "DirectInputCreateA",  &dinput_DirectInputCreateA64,  4, w32_DirectInputCreateA);
  rt.register_api_with_32("dinput.dll",  "DirectInputCreateW",  &dinput_DirectInputCreateW64,  4, w32_DirectInputCreateW);
  rt.register_api_with_32("dinput.dll",  "DirectInputCreateEx", &dinput8_DirectInput8Create64, 5, w32_DirectInput8Create);
}

void register_wow32_dinput() {
  reg32_custom("dinput8.dll", "__di7_CreateDeviceEx",            5, di7_CreateDeviceEx);
  reg32_custom("dinput8.dll", "__di8_QueryInterface",            3, di8_QueryInterface);
  reg32_custom("dinput8.dll", "__di8_AddRef",                    1, di8_AddRef);
  reg32_custom("dinput8.dll", "__di8_Release",                   1, di8_Release);
  reg32_custom("dinput8.dll", "__di8_CreateDevice",              4, di8_CreateDevice);
  reg32_custom("dinput8.dll", "__di8_EnumDevices",               5, di8_EnumDevices);
  reg32_custom("dinput8.dll", "__di8_GetDeviceStatus",           2, di8_GetDeviceStatus);
  reg32_custom("dinput8.dll", "__di8_RunControlPanel",           3, did_Ok);
  reg32_custom("dinput8.dll", "__di8_Initialize",                3, did_Ok);
  reg32_custom("dinput8.dll", "__di8_FindDevice",                4, di8_FindDevice);
  reg32_custom("dinput8.dll", "__di8_EnumDevicesBySemantics",    6, did_Ok);
  reg32_custom("dinput8.dll", "__di8_ConfigureDevices",          5, did_Ok);

  reg32_custom("dinput8.dll", "__did8_QueryInterface",           3, did_QueryInterface);
  reg32_custom("dinput8.dll", "__did8_AddRef",                   1, did_AddRef);
  reg32_custom("dinput8.dll", "__did8_Release",                  1, did_Release);
  reg32_custom("dinput8.dll", "__did8_GetCapabilities",          2, did_GetCapabilities);
  reg32_custom("dinput8.dll", "__did8_EnumObjects",              4, did_Ok);
  reg32_custom("dinput8.dll", "__did8_GetProperty",              3, did_GetProperty);
  reg32_custom("dinput8.dll", "__did8_SetProperty",              3, did_SetProperty);
  reg32_custom("dinput8.dll", "__did8_Acquire",                  1, did_Acquire);
  reg32_custom("dinput8.dll", "__did8_Unacquire",                1, did_Unacquire);
  reg32_custom("dinput8.dll", "__did8_GetDeviceState",           3, did_GetDeviceState);
  reg32_custom("dinput8.dll", "__did8_GetDeviceData",            5, did_GetDeviceData);
  reg32_custom("dinput8.dll", "__did8_SetDataFormat",            2, did_Ok);
  reg32_custom("dinput8.dll", "__did8_SetEventNotification",     2, did_Ok);
  reg32_custom("dinput8.dll", "__did8_SetCooperativeLevel",      3, did_Ok);
  reg32_custom("dinput8.dll", "__did8_GetObjectInfo",            4, did_Ok);
  reg32_custom("dinput8.dll", "__did8_GetDeviceInfo",            2, did_Ok);
  reg32_custom("dinput8.dll", "__did8_RunControlPanel",          3, did_Ok);
  reg32_custom("dinput8.dll", "__did8_Initialize",               4, did_Ok);
  reg32_custom("dinput8.dll", "__did8_CreateEffect",             5, did_NotImpl);
  reg32_custom("dinput8.dll", "__did8_EnumEffects",              4, did_Ok);
  reg32_custom("dinput8.dll", "__did8_GetEffectInfo",            3, did_NotImpl);
  reg32_custom("dinput8.dll", "__did8_GetForceFeedbackState",    2, did_GetForceFeedbackState);
  reg32_custom("dinput8.dll", "__did8_SendForceFeedbackCommand", 2, did_Ok);
  reg32_custom("dinput8.dll", "__did8_EnumCreatedEffectObjects", 4, did_Ok);
  reg32_custom("dinput8.dll", "__did8_Escape",                   2, did_NotImpl);
  reg32_custom("dinput8.dll", "__did8_Poll",                     1, did_Ok);
  reg32_custom("dinput8.dll", "__did8_SendDeviceData",           5, did_Ok);
  reg32_custom("dinput8.dll", "__did8_EnumEffectsInFile",        5, did_Ok);
  reg32_custom("dinput8.dll", "__did8_WriteEffectToFile",        5, did_Ok);
  reg32_custom("dinput8.dll", "__did8_BuildActionMap",           4, did_Ok);
  reg32_custom("dinput8.dll", "__did8_SetActionMap",             4, did_Ok);
  reg32_custom("dinput8.dll", "__did8_GetImageInfo",             2, did_NotImpl);

  reg32_fwd("setupapi.dll", "SetupDiGetClassDevsW",             4);
  reg32_fwd("setupapi.dll", "SetupDiGetClassDevsA",             4);
  reg32_fwd("setupapi.dll", "SetupDiEnumDeviceInterfaces",      5);
  reg32_fwd("setupapi.dll", "SetupDiDestroyDeviceInfoList",     1);
  reg32_fwd("setupapi.dll", "SetupDiEnumDeviceInfo",            3);
  reg32_fwd("setupapi.dll", "SetupDiGetDeviceInterfaceDetailW", 6);
  reg32_fwd("setupapi.dll", "SetupDiGetDeviceInterfaceDetailA", 6);
  reg32_fwd("setupapi.dll", "SetupDiGetDeviceInstanceIdW",      5);

  reg32_fwd("hid.dll",      "HidD_GetHidGuid",                  1);
  reg32_custom("hid.dll",   "HidD_GetAttributes",               2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    using Fn = BOOL (URN_MS_ABI*)(HANDLE, void*);
    auto fn = reinterpret_cast<Fn>(Runtime::instance().get_host_proc_address("hid.dll", "HidD_GetAttributes"));
    return (fn && a[1]) ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), p32(a[1]))) : 0u;
  });
}

} // namespace urn::win32
