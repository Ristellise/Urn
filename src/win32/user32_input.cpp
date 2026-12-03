#include "win32/win32_types.hpp"
#include "win32/input_sdl.hpp"
#include "common/log.hpp"

#include <cstring>
#include <mutex>
#include <unordered_map>

namespace urn::win32 {

namespace {

const HANDLE kRawMouseDev    = reinterpret_cast<HANDLE>(0x7001ULL);
const HANDLE kRawKeyboardDev = reinterpret_cast<HANDLE>(0x7002ULL);
constexpr uintptr_t kRawGamepadBase = 0x7010ULL; // 0x7010..0x7013 -> XInput pads 0..3

bool is_raw_gamepad_handle(HANDLE h, uint32_t* out_idx = nullptr) {
  uintptr_t v = reinterpret_cast<uintptr_t>(h);
  if (v >= kRawGamepadBase && v < kRawGamepadBase + 4) {
    if (out_idx) *out_idx = static_cast<uint32_t>(v - kRawGamepadBase);
    return true;
  }
  return false;
}

struct RAWINPUTHEADER {
  DWORD  dwType;   // 0 = RIM_TYPEMOUSE, 1 = RIM_TYPEKEYBOARD
  DWORD  dwSize;
  HANDLE hDevice;
  uint64_t wParam;
};
static_assert(sizeof(RAWINPUTHEADER) == 24);

struct RAWMOUSE {
  WORD  usFlags;
  WORD  usPad;
  WORD  usButtonFlags;
  WORD  usButtonData;
  DWORD ulRawButtons;
  LONG  lLastX;
  LONG  lLastY;
  DWORD ulExtraInformation;
};
static_assert(sizeof(RAWMOUSE) == 24);

struct RAWKEYBOARD {
  WORD  MakeCode;
  WORD  Flags;     // 0=MAKE, 1=BREAK, 2=E0
  WORD  Reserved;
  WORD  VKey;
  DWORD Message;
  DWORD ExtraInformation;
};
static_assert(sizeof(RAWKEYBOARD) == 16);

struct RAWINPUT_PACKET {
  RAWINPUTHEADER header;
  union {
    RAWMOUSE    mouse;
    RAWKEYBOARD keyboard;
  } data;
};

struct RAWINPUTDEVICELIST {
  HANDLE hDevice;
  DWORD  dwType;
};

constexpr size_t kRawRingSize = 256;
std::mutex g_raw_mtx;
RAWINPUT_PACKET g_raw_ring[kRawRingSize]{};
uint64_t g_raw_seq = 1;

// Exact bidirectional PS/2 Set-1 MakeCode <-> Win32 VK lookup table (for MapVirtualKeyW/ExW & RawInput)
struct KeyMapEntry { uint16_t ps2; uint8_t vk; };
constexpr KeyMapEntry kPs2VkTable[] = {
  {0x01, 0x1B}, {0x02, '1'},  {0x03, '2'},  {0x04, '3'},  {0x05, '4'},  {0x06, '5'},
  {0x07, '6'},  {0x08, '7'},  {0x09, '8'},  {0x0A, '9'},  {0x0B, '0'},  {0x0C, 0xBD},
  {0x0D, 0xBB}, {0x0E, 0x08}, {0x0F, 0x09},
  {0x10, 'Q'},  {0x11, 'W'},  {0x12, 'E'},  {0x13, 'R'},  {0x14, 'T'},  {0x15, 'Y'},
  {0x16, 'U'},  {0x17, 'I'},  {0x18, 'O'},  {0x19, 'P'},  {0x1A, 0xDB}, {0x1B, 0xDD},
  {0x1C, 0x0D}, {0x1D, 0xA2},
  {0x1E, 'A'},  {0x1F, 'S'},  {0x20, 'D'},  {0x21, 'F'},  {0x22, 'G'},  {0x23, 'H'},
  {0x24, 'J'},  {0x25, 'K'},  {0x26, 'L'},  {0x27, 0xBA}, {0x28, 0xDE}, {0x29, 0xC0},
  {0x2A, 0xA0}, {0x2B, 0xDC},
  {0x2C, 'Z'},  {0x2D, 'X'},  {0x2E, 'C'},  {0x2F, 'V'},  {0x30, 'B'},  {0x31, 'N'},
  {0x32, 'M'},  {0x33, 0xBC}, {0x34, 0xBE}, {0x35, 0xBF}, {0x36, 0xA1},
  {0x38, 0xA4}, {0x39, 0x20},
  {0x3B, 0x70}, {0x3C, 0x71}, {0x3D, 0x72}, {0x3E, 0x73}, {0x3F, 0x74}, {0x40, 0x75},
  {0x41, 0x76}, {0x42, 0x77}, {0x43, 0x78}, {0x44, 0x79}, {0x57, 0x7A}, {0x58, 0x7B},
  {0x47, 0x24}, {0x48, 0x26}, {0x49, 0x21}, {0x4B, 0x25}, {0x4D, 0x27},
  {0x4F, 0x23}, {0x50, 0x28}, {0x51, 0x22}, {0x52, 0x2D}, {0x53, 0x2E},
};

struct DISPLAY_DEVICEA {
  DWORD cb;
  char  DeviceName[32];
  char  DeviceString[128];
  DWORD StateFlags;
  char  DeviceID[128];
  char  DeviceKey[128];
};

struct DISPLAY_DEVICEW {
  DWORD    cb;
  char16_t DeviceName[32];
  char16_t DeviceString[128];
  DWORD    StateFlags;
  char16_t DeviceID[128];
  char16_t DeviceKey[128];
};

URN_MS_ABI BOOL u32_EnumDisplayDevicesA(LPCSTR lpDevice, DWORD iDevNum, DISPLAY_DEVICEA* dd, DWORD) {
  if (!dd || iDevNum > 0) return 0;
  DWORD cb = dd->cb;
  std::memset(dd, 0, sizeof(DISPLAY_DEVICEA));
  dd->cb = cb;
  if (!lpDevice) {
    std::strcpy(dd->DeviceName, "\\\\.\\DISPLAY1");
    std::strcpy(dd->DeviceString, "Urn Virtual Vulkan Display");
    dd->StateFlags = 0x00000005u; // DISPLAY_DEVICE_ACTIVE | DISPLAY_DEVICE_PRIMARY_DEVICE
  } else {
    std::strcpy(dd->DeviceName, "\\\\.\\DISPLAY1\\Monitor0");
    std::strcpy(dd->DeviceString, "Urn Monitor");
    dd->StateFlags = 0x00000001u;
  }
  return 1;
}

URN_MS_ABI BOOL u32_EnumDisplayDevicesW(LPCWSTR lpDevice, DWORD iDevNum, DISPLAY_DEVICEW* dd, DWORD) {
  if (!dd || iDevNum > 0) return 0;
  DWORD cb = dd->cb;
  std::memset(dd, 0, sizeof(DISPLAY_DEVICEW));
  dd->cb = cb;
  if (!lpDevice) {
    const char16_t n[] = u"\\\\.\\DISPLAY1";
    const char16_t s[] = u"Urn Virtual Vulkan Display";
    std::memcpy(dd->DeviceName, n, sizeof(n));
    std::memcpy(dd->DeviceString, s, sizeof(s));
    dd->StateFlags = 0x00000005u;
  } else {
    const char16_t n[] = u"\\\\.\\DISPLAY1\\Monitor0";
    const char16_t s[] = u"Urn Monitor";
    std::memcpy(dd->DeviceName, n, sizeof(n));
    std::memcpy(dd->DeviceString, s, sizeof(s));
    dd->StateFlags = 0x00000001u;
  }
  return 1;
}

URN_MS_ABI BOOL u32_RegisterRawInputDevices(const void*, DWORD, DWORD) { return 1; }

URN_MS_ABI DWORD u32_GetRawInputDeviceList(RAWINPUTDEVICELIST* list, DWORD* pNum, DWORD cbSize) {
  if (!pNum) return 0xFFFFFFFFu;
  uint32_t pad_mask = xinput_connected_gamepad_mask();
  DWORD total = 2;
  for (uint32_t i = 0; i < 4; ++i) {
    if (pad_mask & (1u << i)) ++total;
  }
  if (!list) {
    *pNum = total;
    return 0;
  }
  if (*pNum < total || cbSize < sizeof(RAWINPUTDEVICELIST)) {
    *pNum = total;
    cpu::set_last_error(kErrorInsufficientBuffer);
    return 0xFFFFFFFFu;
  }
  list[0] = {kRawMouseDev, 0};    // RIM_TYPEMOUSE
  list[1] = {kRawKeyboardDev, 1}; // RIM_TYPEKEYBOARD
  DWORD out_i = 2;
  for (uint32_t i = 0; i < 4; ++i) {
    if (pad_mask & (1u << i)) {
      list[out_i++] = {reinterpret_cast<HANDLE>(kRawGamepadBase + i), 2 /*RIM_TYPEHID*/};
    }
  }
  *pNum = out_i;
  return out_i;
}

URN_MS_ABI DWORD u32_GetRawInputDeviceInfoW(HANDLE hDev, DWORD uiCommand, void* pData, DWORD* pcbSize) {
  if (!pcbSize) return 0xFFFFFFFFu;
  uint32_t pad_idx = 0;
  bool is_pad = is_raw_gamepad_handle(hDev, &pad_idx);
  if (uiCommand == 0x20000007u) { // RIDI_DEVICENAME
    std::u16string name;
    if (is_pad) {
      // Standard Windows XInput HID device path with `IG_0X` so Unity Input System binds XInputControllerWindows!
      char buf[128];
      std::snprintf(buf, sizeof(buf),
                    "\\\\?\\HID#VID_045E&PID_028E&IG_%02u#7&12345678&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}",
                    pad_idx);
      for (const char* p = buf; *p; ++p) name.push_back(static_cast<char16_t>(*p));
    } else {
      name = (hDev == kRawKeyboardDev) ? u"\\\\?\\HID#URN_KBD#0" : u"\\\\?\\HID#URN_MOUSE#0";
    }
    DWORD chars = static_cast<DWORD>(name.size() + 1);
    if (!pData || *pcbSize < chars) { *pcbSize = chars; return pData ? 0xFFFFFFFFu : 0; }
    std::memcpy(pData, name.c_str(), chars * sizeof(char16_t));
    *pcbSize = chars;
    return chars;
  }
  if (uiCommand == 0x2000000Bu) { // RIDI_DEVICEINFO (32 bytes)
    if (!pData || *pcbSize < 32) { *pcbSize = 32; return pData ? 0xFFFFFFFFu : 0; }
    std::memset(pData, 0, 32);
    DWORD sz = 32;
    DWORD type = is_pad ? 2u /*RIM_TYPEHID*/ : ((hDev == kRawKeyboardDev) ? 1u : 0u);
    std::memcpy(pData, &sz, 4);
    std::memcpy(static_cast<uint8_t*>(pData) + 4, &type, 4);
    if (type == 2) {
      // RID_DEVICE_INFO_HID: dwVendorId(+8), dwProductId(+12), dwVersionNumber(+16), usUsagePage(+20), usUsage(+22)
      DWORD vid = 0x045Eu, pid = 0x028Eu, ver = 0x0114u;
      WORD up = 0x0001u, usage = 0x0005u; // Generic Desktop / Gamepad
      std::memcpy(static_cast<uint8_t*>(pData) + 8,  &vid, 4);
      std::memcpy(static_cast<uint8_t*>(pData) + 12, &pid, 4);
      std::memcpy(static_cast<uint8_t*>(pData) + 16, &ver, 4);
      std::memcpy(static_cast<uint8_t*>(pData) + 20, &up, 2);
      std::memcpy(static_cast<uint8_t*>(pData) + 22, &usage, 2);
    } else if (type == 1) {
      DWORD keys = 104;
      std::memcpy(static_cast<uint8_t*>(pData) + 28, &keys, 4);
    } else {
      DWORD btns = 5;
      std::memcpy(static_cast<uint8_t*>(pData) + 12, &btns, 4);
    }
    *pcbSize = 32;
    return 32;
  }
  *pcbSize = 0;
  return 0;
}

URN_MS_ABI DWORD u32_GetRawInputData(HANDLE hRawInput, DWORD uiCommand, void* pData, DWORD* pcbSize, DWORD /*cbHdr*/) {
  if (!pcbSize) return 0xFFFFFFFFu;
  uint64_t seq = reinterpret_cast<uintptr_t>(hRawInput);
  if (seq == 0) return 0xFFFFFFFFu;
  std::lock_guard<std::mutex> lock(g_raw_mtx);
  const auto& pkt = g_raw_ring[seq % kRawRingSize];
  DWORD need = (uiCommand == 0x10000005u) ? sizeof(RAWINPUTHEADER) : pkt.header.dwSize;
  if (!pData) {
    *pcbSize = need;
    return 0;
  }
  if (*pcbSize < need) {
    *pcbSize = need;
    return 0xFFFFFFFFu;
  }
  std::memcpy(pData, &pkt, need);
  *pcbSize = need;
  return need;
}

URN_MS_ABI DWORD u32_GetRawInputBuffer(void* pData, DWORD* pcbSize, DWORD /*cbHdr*/) {
  if (!pcbSize) return 0xFFFFFFFFu;
  if (!pData) {
    *pcbSize = 0;
    return 0;
  }
  return 0;
}

URN_MS_ABI HANDLE u32_RegisterDeviceNotificationW(HANDLE, void*, DWORD) {
  return reinterpret_cast<HANDLE>(0x5001);
}
URN_MS_ABI BOOL u32_UnregisterDeviceNotification(HANDLE) { return 1; }

URN_MS_ABI int16_t u32_GetKeyState(int32_t vk) {
  if (vk < 0 || vk >= 256) return 0;
  return (live_input().keys[vk] & 0x80) ? static_cast<int16_t>(0x8000) : 0;
}
URN_MS_ABI int16_t u32_GetAsyncKeyState(int32_t vk) { return u32_GetKeyState(vk); }
URN_MS_ABI BOOL    u32_GetKeyboardState(BYTE* s) {
  if (s) std::memcpy(s, live_input().keys, 256);
  return 1;
}
URN_MS_ABI HANDLE  u32_GetKeyboardLayout(DWORD)  { return reinterpret_cast<HANDLE>(0x04090409ULL); }
URN_MS_ABI DWORD   u32_MapVirtualKeyW(DWORD code, DWORD map_type) {
  if (map_type == 0 || map_type == 4) { // MAPVK_VK_TO_VSC / MAPVK_VK_TO_VSC_EX
    if (code == 0x10) return 0x2A; // VK_SHIFT -> LSHIFT
    if (code == 0x11) return 0x1D; // VK_CONTROL -> LCTRL
    if (code == 0x12) return 0x38; // VK_MENU -> LALT
    for (const auto& e : kPs2VkTable) {
      if (e.vk == code) return e.ps2;
    }
    return 0;
  }
  if (map_type == 1 || map_type == 3) { // MAPVK_VSC_TO_VK / MAPVK_VSC_TO_VK_EX
    uint16_t sc = static_cast<uint16_t>(code & 0xFFu);
    for (const auto& e : kPs2VkTable) {
      if (e.ps2 == sc) {
        if (map_type == 1) {
          if (e.vk == 0xA0 || e.vk == 0xA1) return 0x10;
          if (e.vk == 0xA2 || e.vk == 0xA3) return 0x11;
          if (e.vk == 0xA4 || e.vk == 0xA5) return 0x12;
        }
        return e.vk;
      }
    }
    return 0;
  }
  if (map_type == 2) { // MAPVK_VK_TO_CHAR
    if ((code >= 'A' && code <= 'Z') || (code >= '0' && code <= '9') || code == ' ') return code;
    return 0;
  }
  return 0;
}
URN_MS_ABI DWORD   u32_MapVirtualKeyExW(DWORD code, DWORD map_type, HANDLE) {
  return u32_MapVirtualKeyW(code, map_type);
}
URN_MS_ABI int32_t u32_ToUnicodeEx(DWORD vk, DWORD /*sc*/, const BYTE* key_state,
                                   LPWSTR out_buf, int32_t out_len, DWORD /*flags*/, HANDLE /*hkl*/) {
  if (!out_buf || out_len <= 0) return 0;
  bool shift = key_state && ((key_state[0x10] & 0x80) || (key_state[0xA0] & 0x80) || (key_state[0xA1] & 0x80));
  bool caps  = key_state && ((key_state[0x14] & 0x01) != 0);
  bool ctrl  = key_state && ((key_state[0x11] & 0x80) || (key_state[0xA2] & 0x80) || (key_state[0xA3] & 0x80));

  char16_t ch = 0;
  if (vk >= 'A' && vk <= 'Z') {
    if (ctrl) {
      ch = static_cast<char16_t>(vk - 'A' + 1);
    } else {
      bool upper = shift ^ caps;
      ch = static_cast<char16_t>(upper ? vk : (vk - 'A' + 'a'));
    }
  } else if (vk >= '0' && vk <= '9') {
    static constexpr char16_t kShiftDigits[10] = {')', '!', '@', '#', '$', '%', '^', '&', '*', '('};
    ch = shift ? kShiftDigits[vk - '0'] : static_cast<char16_t>(vk);
  } else if (vk >= 0x60 && vk <= 0x69) { // VK_NUMPAD0..9
    ch = static_cast<char16_t>('0' + (vk - 0x60));
  } else {
    switch (vk) {
      case 0x08: ch = '\b'; break; // VK_BACK
      case 0x09: ch = '\t'; break; // VK_TAB
      case 0x0D: ch = '\r'; break; // VK_RETURN
      case 0x1B: ch = 0x1B; break; // VK_ESCAPE
      case 0x20: ch = ' ';  break; // VK_SPACE
      case 0x6A: ch = '*';  break; // VK_MULTIPLY
      case 0x6B: ch = '+';  break; // VK_ADD
      case 0x6D: ch = '-';  break; // VK_SUBTRACT
      case 0x6E: ch = '.';  break; // VK_DECIMAL
      case 0x6F: ch = '/';  break; // VK_DIVIDE
      case 0xBA: ch = shift ? ':' : ';'; break;
      case 0xBB: ch = shift ? '+' : '='; break;
      case 0xBC: ch = shift ? '<' : ','; break;
      case 0xBD: ch = shift ? '_' : '-'; break;
      case 0xBE: ch = shift ? '>' : '.'; break;
      case 0xBF: ch = shift ? '?' : '/'; break;
      case 0xC0: ch = shift ? '~' : '`'; break;
      case 0xDB: ch = shift ? '{' : '['; break;
      case 0xDC: ch = shift ? '|' : '\\'; break;
      case 0xDD: ch = shift ? '}' : ']'; break;
      case 0xDE: ch = shift ? '"' : '\''; break;
      default: break;
    }
  }
  if (ch == 0) return 0;
  out_buf[0] = ch;
  if (out_len > 1) out_buf[1] = 0;
  return 1;
}
URN_MS_ABI int32_t u32_ToUnicode(DWORD vk, DWORD sc, const BYTE* ks, LPWSTR buf, int32_t len, DWORD fl) {
  return u32_ToUnicodeEx(vk, sc, ks, buf, len, fl, nullptr);
}
URN_MS_ABI int32_t u32_ToAscii(DWORD vk, DWORD sc, const BYTE* ks, WORD* out_ch, DWORD fl) {
  char16_t buf[2]{};
  int32_t n = u32_ToUnicodeEx(vk, sc, ks, buf, 2, fl, nullptr);
  if (n > 0 && out_ch) *out_ch = static_cast<WORD>(buf[0] & 0xFFu);
  return n;
}
URN_MS_ABI int32_t u32_GetDoubleClickTime() { return 500; }

URN_MS_ABI BOOL u32_TrackMouseEvent(void*) { return 1; }
URN_MS_ABI LONG u32_GetDisplayConfigBufferSizes(DWORD, DWORD* paths, DWORD* modes) {
  if (paths) *paths = 0;
  if (modes) *modes = 0;
  return 50; // ERROR_NOT_SUPPORTED
}
URN_MS_ABI LONG u32_QueryDisplayConfig(DWORD, DWORD*, void*, DWORD*, void*, void*) { return 50; }
URN_MS_ABI LONG u32_DisplayConfigGetDeviceInfo(void*) { return 50; }

URN_MS_ABI HANDLE imm_GetContext(HANDLE) { return nullptr; }
URN_MS_ABI BOOL   imm_ReleaseContext(HANDLE, HANDLE) { return 1; }
URN_MS_ABI HANDLE imm_AssociateContext(HANDLE, HANDLE) { return nullptr; }
URN_MS_ABI BOOL   imm_SetOpenStatus(HANDLE, BOOL) { return 1; }
URN_MS_ABI BOOL   imm_GetOpenStatus(HANDLE) { return 0; }
URN_MS_ABI LONG   imm_GetCompositionStringW(HANDLE, DWORD, void*, DWORD) { return 0; }
URN_MS_ABI BOOL   imm_SetCompositionWindow(HANDLE, const void*) { return 1; }
URN_MS_ABI BOOL   imm_SetCandidateWindow(HANDLE, const void*) { return 1; }

URN_MS_ABI LONG dwm_DwmIsCompositionEnabled(BOOL* enabled) {
  if (enabled) *enabled = 1;
  return 0;
}
URN_MS_ABI LONG dwm_DwmFlush() { return 0; }
URN_MS_ABI LONG dwm_DwmGetWindowAttribute(HANDLE, DWORD, void* pv, DWORD cb) {
  if (pv && cb > 0) std::memset(pv, 0, cb);
  return 0;
}
URN_MS_ABI LONG dwm_DwmSetWindowAttribute(HANDLE, DWORD, const void*, DWORD) { return 0; }

} // namespace

uint16_t sdl_scancode_to_ps2(SDL_Scancode sc, bool* is_e0) {
  if (is_e0) *is_e0 = false;
  switch (sc) {
    case SDL_SCANCODE_ESCAPE:    return 0x01;
    case SDL_SCANCODE_1:         return 0x02;
    case SDL_SCANCODE_2:         return 0x03;
    case SDL_SCANCODE_3:         return 0x04;
    case SDL_SCANCODE_4:         return 0x05;
    case SDL_SCANCODE_5:         return 0x06;
    case SDL_SCANCODE_6:         return 0x07;
    case SDL_SCANCODE_7:         return 0x08;
    case SDL_SCANCODE_8:         return 0x09;
    case SDL_SCANCODE_9:         return 0x0A;
    case SDL_SCANCODE_0:         return 0x0B;
    case SDL_SCANCODE_BACKSPACE: return 0x0E;
    case SDL_SCANCODE_TAB:       return 0x0F;
    case SDL_SCANCODE_Q:         return 0x10;
    case SDL_SCANCODE_W:         return 0x11;
    case SDL_SCANCODE_E:         return 0x12;
    case SDL_SCANCODE_R:         return 0x13;
    case SDL_SCANCODE_T:         return 0x14;
    case SDL_SCANCODE_Y:         return 0x15;
    case SDL_SCANCODE_U:         return 0x16;
    case SDL_SCANCODE_I:         return 0x17;
    case SDL_SCANCODE_O:         return 0x18;
    case SDL_SCANCODE_P:         return 0x19;
    case SDL_SCANCODE_RETURN:    return 0x1C;
    case SDL_SCANCODE_LCTRL:     return 0x1D;
    case SDL_SCANCODE_RCTRL:     if (is_e0) *is_e0 = true; return 0x1D;
    case SDL_SCANCODE_A:         return 0x1E;
    case SDL_SCANCODE_S:         return 0x1F;
    case SDL_SCANCODE_D:         return 0x20;
    case SDL_SCANCODE_F:         return 0x21;
    case SDL_SCANCODE_G:         return 0x22;
    case SDL_SCANCODE_H:         return 0x23;
    case SDL_SCANCODE_J:         return 0x24;
    case SDL_SCANCODE_K:         return 0x25;
    case SDL_SCANCODE_L:         return 0x26;
    case SDL_SCANCODE_LSHIFT:    return 0x2A;
    case SDL_SCANCODE_Z:         return 0x2C;
    case SDL_SCANCODE_X:         return 0x2D;
    case SDL_SCANCODE_C:         return 0x2E;
    case SDL_SCANCODE_V:         return 0x2F;
    case SDL_SCANCODE_B:         return 0x30;
    case SDL_SCANCODE_N:         return 0x31;
    case SDL_SCANCODE_M:         return 0x32;
    case SDL_SCANCODE_RSHIFT:    return 0x36;
    case SDL_SCANCODE_LALT:      return 0x38;
    case SDL_SCANCODE_RALT:      if (is_e0) *is_e0 = true; return 0x38;
    case SDL_SCANCODE_SPACE:     return 0x39;
    case SDL_SCANCODE_F1:        return 0x3B;
    case SDL_SCANCODE_F2:        return 0x3C;
    case SDL_SCANCODE_F3:        return 0x3D;
    case SDL_SCANCODE_F4:        return 0x3E;
    case SDL_SCANCODE_F5:        return 0x3F;
    case SDL_SCANCODE_F6:        return 0x40;
    case SDL_SCANCODE_F7:        return 0x41;
    case SDL_SCANCODE_F8:        return 0x42;
    case SDL_SCANCODE_F9:        return 0x43;
    case SDL_SCANCODE_F10:       return 0x44;
    case SDL_SCANCODE_F11:       return 0x57;
    case SDL_SCANCODE_F12:       return 0x58;
    case SDL_SCANCODE_UP:        if (is_e0) *is_e0 = true; return 0x48;
    case SDL_SCANCODE_LEFT:      if (is_e0) *is_e0 = true; return 0x4B;
    case SDL_SCANCODE_RIGHT:     if (is_e0) *is_e0 = true; return 0x4D;
    case SDL_SCANCODE_DOWN:      if (is_e0) *is_e0 = true; return 0x50;
    case SDL_SCANCODE_INSERT:    if (is_e0) *is_e0 = true; return 0x52;
    case SDL_SCANCODE_DELETE:    if (is_e0) *is_e0 = true; return 0x53;
    case SDL_SCANCODE_HOME:      if (is_e0) *is_e0 = true; return 0x47;
    case SDL_SCANCODE_END:       if (is_e0) *is_e0 = true; return 0x4F;
    case SDL_SCANCODE_PAGEUP:    if (is_e0) *is_e0 = true; return 0x49;
    case SDL_SCANCODE_PAGEDOWN:  if (is_e0) *is_e0 = true; return 0x51;
    default:                     return 0;
  }
}

int64_t push_raw_key_event(uint8_t vk, uint16_t makecode, bool is_e0, bool down) {
  std::lock_guard<std::mutex> lock(g_raw_mtx);
  uint64_t seq = ++g_raw_seq;
  auto& pkt = g_raw_ring[seq % kRawRingSize];
  std::memset(&pkt, 0, sizeof(pkt));
  pkt.header.dwType  = 1; // RIM_TYPEKEYBOARD
  pkt.header.dwSize  = sizeof(RAWINPUTHEADER) + sizeof(RAWKEYBOARD);
  pkt.header.hDevice = kRawKeyboardDev;
  pkt.header.wParam  = 0; // RIM_INPUT
  pkt.data.keyboard.MakeCode = makecode;
  pkt.data.keyboard.Flags    = (down ? 0u : 1u) | (is_e0 ? 2u : 0u);
  pkt.data.keyboard.VKey     = vk;
  pkt.data.keyboard.Message  = down ? 0x0100u : 0x0101u;
  return static_cast<int64_t>(seq);
}

int64_t push_raw_mouse_event(int32_t dx, int32_t dy, uint16_t button_flags, int16_t wheel_delta) {
  std::lock_guard<std::mutex> lock(g_raw_mtx);
  uint64_t seq = ++g_raw_seq;
  auto& pkt = g_raw_ring[seq % kRawRingSize];
  std::memset(&pkt, 0, sizeof(pkt));
  pkt.header.dwType  = 0; // RIM_TYPEMOUSE
  pkt.header.dwSize  = sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE);
  pkt.header.hDevice = kRawMouseDev;
  pkt.header.wParam  = 0;
  pkt.data.mouse.usFlags       = 0; // MOUSE_MOVE_RELATIVE
  pkt.data.mouse.usButtonFlags = button_flags;
  pkt.data.mouse.usButtonData  = static_cast<WORD>(wheel_delta);
  pkt.data.mouse.lLastX        = dx;
  pkt.data.mouse.lLastY        = dy;
  return static_cast<int64_t>(seq);
}

void register_user32_input_apis(Runtime& rt) {
  auto reg = [&](const char* name, void* fn) { rt.register_api("user32.dll", name, fn); };
  reg("EnumDisplayDevicesA",        reinterpret_cast<void*>(&u32_EnumDisplayDevicesA));
  reg("EnumDisplayDevicesW",        reinterpret_cast<void*>(&u32_EnumDisplayDevicesW));
  reg("RegisterRawInputDevices",    reinterpret_cast<void*>(&u32_RegisterRawInputDevices));
  reg("GetRawInputDeviceList",      reinterpret_cast<void*>(&u32_GetRawInputDeviceList));
  reg("GetRawInputDeviceInfoW",     reinterpret_cast<void*>(&u32_GetRawInputDeviceInfoW));
  reg("GetRawInputDeviceInfoA",     reinterpret_cast<void*>(&u32_GetRawInputDeviceInfoW));
  reg("GetRawInputData",            reinterpret_cast<void*>(&u32_GetRawInputData));
  reg("GetRawInputBuffer",          reinterpret_cast<void*>(&u32_GetRawInputBuffer));
  reg("RegisterDeviceNotificationW",reinterpret_cast<void*>(&u32_RegisterDeviceNotificationW));
  reg("UnregisterDeviceNotification",reinterpret_cast<void*>(&u32_UnregisterDeviceNotification));
  reg("GetKeyState",                reinterpret_cast<void*>(&u32_GetKeyState));
  reg("GetAsyncKeyState",           reinterpret_cast<void*>(&u32_GetAsyncKeyState));
  reg("GetKeyboardState",           reinterpret_cast<void*>(&u32_GetKeyboardState));
  reg("GetKeyboardLayout",          reinterpret_cast<void*>(&u32_GetKeyboardLayout));
  reg("MapVirtualKeyW",             reinterpret_cast<void*>(&u32_MapVirtualKeyW));
  reg("MapVirtualKeyA",             reinterpret_cast<void*>(&u32_MapVirtualKeyW));
  reg("MapVirtualKeyExW",           reinterpret_cast<void*>(&u32_MapVirtualKeyExW));
  reg("MapVirtualKeyExA",           reinterpret_cast<void*>(&u32_MapVirtualKeyExW));
  reg("ToUnicodeEx",                reinterpret_cast<void*>(&u32_ToUnicodeEx));
  reg("ToUnicode",                  reinterpret_cast<void*>(&u32_ToUnicode));
  reg("ToAscii",                    reinterpret_cast<void*>(&u32_ToAscii));
  reg("GetDoubleClickTime",         reinterpret_cast<void*>(&u32_GetDoubleClickTime));
  reg("TrackMouseEvent",            reinterpret_cast<void*>(&u32_TrackMouseEvent));
  reg("GetDisplayConfigBufferSizes",reinterpret_cast<void*>(&u32_GetDisplayConfigBufferSizes));
  reg("QueryDisplayConfig",         reinterpret_cast<void*>(&u32_QueryDisplayConfig));
  reg("DisplayConfigGetDeviceInfo", reinterpret_cast<void*>(&u32_DisplayConfigGetDeviceInfo));

  rt.register_api("imm32.dll",  "ImmGetContext",          reinterpret_cast<void*>(&imm_GetContext));
  rt.register_api("imm32.dll",  "ImmReleaseContext",      reinterpret_cast<void*>(&imm_ReleaseContext));
  rt.register_api("imm32.dll",  "ImmAssociateContext",    reinterpret_cast<void*>(&imm_AssociateContext));
  rt.register_api("imm32.dll",  "ImmSetOpenStatus",       reinterpret_cast<void*>(&imm_SetOpenStatus));
  rt.register_api("imm32.dll",  "ImmGetOpenStatus",       reinterpret_cast<void*>(&imm_GetOpenStatus));
  rt.register_api("imm32.dll",  "ImmGetCompositionStringW",reinterpret_cast<void*>(&imm_GetCompositionStringW));
  rt.register_api("imm32.dll",  "ImmSetCompositionWindow", reinterpret_cast<void*>(&imm_SetCompositionWindow));
  rt.register_api("imm32.dll",  "ImmSetCandidateWindow",   reinterpret_cast<void*>(&imm_SetCandidateWindow));
  rt.register_api("dwmapi.dll", "DwmIsCompositionEnabled",reinterpret_cast<void*>(&dwm_DwmIsCompositionEnabled));
  rt.register_api("dwmapi.dll", "DwmFlush",               reinterpret_cast<void*>(&dwm_DwmFlush));
  rt.register_api("dwmapi.dll", "DwmGetWindowAttribute",  reinterpret_cast<void*>(&dwm_DwmGetWindowAttribute));
  rt.register_api("dwmapi.dll", "DwmSetWindowAttribute",  reinterpret_cast<void*>(&dwm_DwmSetWindowAttribute));
}

} // namespace urn::win32
