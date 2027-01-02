#include "runtime/win32_types.hpp"
#include "ashes/input/input_sdl.hpp"
#include "ashes/wm/wm_core.hpp"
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

struct RAWINPUTDEVICELIST {
  HANDLE hDevice;
  DWORD  dwType;
};

// Exact bidirectional PS/2 Set-1 MakeCode <-> Win32 VK lookup table (for MapVirtualKeyW/ExW)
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

URN_MS_ABI DWORD u32_GetRawInputDeviceList(void* list_raw, DWORD* pNum, DWORD cbSize) {
  if (!pNum) return 0xFFFFFFFFu;
  uint32_t pad_mask = xinput_connected_gamepad_mask();
  DWORD total = 2;
  for (uint32_t i = 0; i < 4; ++i) {
    if (pad_mask & (1u << i)) ++total;
  }
  if (!list_raw) {
    *pNum = total;
    return 0;
  }
  const DWORD want_cb = Runtime::instance().is_32bit_process() ? 8u : static_cast<DWORD>(sizeof(RAWINPUTDEVICELIST));
  if (*pNum < total || cbSize < want_cb) {
    *pNum = total;
    cpu::set_last_error(kErrorInsufficientBuffer);
    return 0xFFFFFFFFu;
  }
  if (cbSize == 8u) {
    auto* list32 = static_cast<uint32_t*>(list_raw);
    list32[0] = 0x7001u; list32[1] = 0u;
    list32[2] = 0x7002u; list32[3] = 1u;
    DWORD out_i = 2;
    for (uint32_t i = 0; i < 4; ++i) {
      if (pad_mask & (1u << i)) {
        list32[out_i * 2 + 0] = static_cast<uint32_t>(kRawGamepadBase + i);
        list32[out_i * 2 + 1] = 2u;
        ++out_i;
      }
    }
    *pNum = out_i;
    return out_i;
  }
  auto* list = static_cast<RAWINPUTDEVICELIST*>(list_raw);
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
  return copy_raw_input_packet(reinterpret_cast<uintptr_t>(hRawInput),
                               uiCommand == 0x10000005u, pData, pcbSize);
}

URN_MS_ABI void u32_keybd_event(uint8_t bVk, uint8_t /*bScan*/, DWORD dwFlags, void* /*dwExtraInfo*/) {
  bool down = (dwFlags & 0x0002u /*KEYEVENTF_KEYUP*/) == 0;
  auto& inp = live_input();
  if (down) {
    if ((inp.keys[bVk] & 0x80u) == 0) inp.keys[bVk] ^= 0x01u;
    inp.keys[bVk] |= 0x80u;
    inp.async_pressed[bVk] = 1;
  } else {
    inp.keys[bVk] &= static_cast<uint8_t>(~0x80u);
  }
  inject_virtual_key(bVk, down);
}

URN_MS_ABI void u32_mouse_event(DWORD dwFlags, int32_t dx, int32_t dy, int32_t dwData, void* /*dwExtraInfo*/) {
  if (dwFlags & 0x0001u /*MOUSEEVENTF_MOVE*/) {
    if (dwFlags & 0x8000u /*MOUSEEVENTF_ABSOLUTE*/) {
      auto dm = wm::query_display_metrics();
      int32_t x = static_cast<int32_t>((static_cast<int64_t>(dx) * dm.mon_w) / 65535);
      int32_t y = static_cast<int32_t>((static_cast<int64_t>(dy) * dm.mon_h) / 65535);
      auto& inp = live_input();
      inp.mouse_x = x;
      inp.mouse_y = y;
      wm::set_cursor_screen_pos(x, y);
    } else if (dx != 0 || dy != 0) {
      inject_virtual_mouse_delta(dx, dy);
    }
  }
  if (dwFlags & 0x0002u /*LEFTDOWN*/)   inject_virtual_mouse_button(1, true);
  if (dwFlags & 0x0004u /*LEFTUP*/)     inject_virtual_mouse_button(1, false);
  if (dwFlags & 0x0008u /*RIGHTDOWN*/)  inject_virtual_mouse_button(2, true);
  if (dwFlags & 0x0010u /*RIGHTUP*/)    inject_virtual_mouse_button(2, false);
  if (dwFlags & 0x0020u /*MIDDLEDOWN*/) inject_virtual_mouse_button(3, true);
  if (dwFlags & 0x0040u /*MIDDLEUP*/)   inject_virtual_mouse_button(3, false);
  if (dwFlags & 0x0800u /*WHEEL*/)      inject_virtual_mouse_wheel(static_cast<int16_t>(dwData));
}

URN_MS_ABI uint32_t u32_SendInput(uint32_t cInputs, const uint8_t* pInputs, int32_t cbSize) {
  if (!pInputs || cInputs == 0 || cbSize < 16) return 0;
  size_t union_off = (cbSize >= 40) ? 8u : 4u; // PE64 INPUT=40B (union @ +8), PE32 INPUT=28B (union @ +4)
  for (uint32_t i = 0; i < cInputs; ++i) {
    const uint8_t* ent = pInputs + static_cast<size_t>(i) * static_cast<size_t>(cbSize);
    uint32_t type = 0;
    std::memcpy(&type, ent, 4);
    const uint8_t* u = ent + union_off;
    if (type == 0u /*INPUT_MOUSE*/ && static_cast<size_t>(cbSize) >= union_off + 16u) {
      int32_t dx = 0, dy = 0, data = 0;
      uint32_t flags = 0;
      std::memcpy(&dx,    u + 0,  4);
      std::memcpy(&dy,    u + 4,  4);
      std::memcpy(&data,  u + 8,  4);
      std::memcpy(&flags, u + 12, 4);
      u32_mouse_event(flags, dx, dy, data, nullptr);
    } else if (type == 1u /*INPUT_KEYBOARD*/ && static_cast<size_t>(cbSize) >= union_off + 8u) {
      uint16_t vk = 0, scan = 0;
      uint32_t flags = 0;
      std::memcpy(&vk,    u + 0, 2);
      std::memcpy(&scan,  u + 2, 2);
      std::memcpy(&flags, u + 4, 4);
      u32_keybd_event(static_cast<uint8_t>(vk & 0xFFu), static_cast<uint8_t>(scan & 0xFFu), flags, nullptr);
    }
  }
  return cInputs;
}

URN_MS_ABI DWORD u32_GetGuiResources(HANDLE, DWORD) { return 16u; }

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
URN_MS_ABI int16_t u32_GetAsyncKeyState(int32_t vk) {
  if (vk < 0 || vk >= 256) return 0;
  auto& inp = live_input();
  uint16_t res = (inp.keys[vk] & 0x80u) ? 0x8000u : 0u;
  if (__atomic_exchange_n(&inp.async_pressed[vk], 0u, __ATOMIC_ACQ_REL)) res |= 0x0001u;
  return static_cast<int16_t>(res);
}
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
URN_MS_ABI LONG dwm_DwmGetWindowAttribute(HANDLE hwnd, DWORD attr, void* pv, DWORD cb) {
  if (pv && cb > 0) std::memset(pv, 0, cb);
  if (attr == 9 /*DWMWA_EXTENDED_FRAME_BOUNDS*/ && pv && cb >= 16) {
    auto* r = static_cast<int32_t*>(pv);
    wm::get_window_rect(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(hwnd)), &r[0], &r[1], &r[2], &r[3]);
  }
  return 0;
}
URN_MS_ABI BOOL imm_DisableIME(DWORD) { return 1; }

struct DWM_TIMING_INFO_LOCAL {
  DWORD cbSize;
  DWORD rateRefresh_num, rateRefresh_den;
  uint64_t qpcRefreshPeriod;
  DWORD rateCompose_num, rateCompose_den;
  uint64_t qpcVBlank;
  uint64_t cRefresh;
  DWORD cDXRefresh;
  uint64_t qpcCompose;
  uint64_t cFrame;
  DWORD cDXPresent;
  uint64_t cRefreshFrame;
  uint64_t cFrameSubmitted;
  DWORD cDXPresentSubmitted;
  uint64_t cFrameConfirmed;
  DWORD cDXPresentConfirmed;
  uint64_t cRefreshConfirmed;
  DWORD cDXRefreshConfirmed;
  uint64_t cFramesLate;
  DWORD cFramesOutstanding;
  uint64_t cFrameDisplayed;
  uint64_t qpcFrameDisplayed;
  uint64_t cRefreshFrameDisplayed;
  uint64_t cFrameComplete;
  uint64_t qpcFrameComplete;
  uint64_t cFramePending;
  uint64_t qpcFramePending;
  uint64_t cFramesDisplayed;
  uint64_t cFramesComplete;
  uint64_t cFramesPending;
  uint64_t cFramesAvailable;
  uint64_t cFramesDropped;
  uint64_t cFramesMissed;
  uint64_t cRefreshNextDisplayed;
  uint64_t cRefreshNextPresented;
  uint64_t cRefreshesDisplayed;
  uint64_t cRefreshesPresented;
  uint64_t cRefreshStarted;
  uint64_t cPixelsReceived;
  uint64_t cPixelsDrawn;
  uint64_t cBuffersEmpty;
};

URN_MS_ABI LONG dwm_DwmGetCompositionTimingInfo(HANDLE, void* pTimingInfo) {
  if (!pTimingInfo) return static_cast<LONG>(0x80070057u);
  auto* info = static_cast<DWM_TIMING_INFO_LOCAL*>(pTimingInfo);
  DWORD cb = info->cbSize;
  if (cb < 32) cb = sizeof(DWM_TIMING_INFO_LOCAL);
  std::memset(pTimingInfo, 0, cb);
  auto dm = wm::query_display_metrics();
  uint32_t hz = (dm.hz > 0) ? static_cast<uint32_t>(dm.hz) : 60u;
  info->cbSize = cb;
  info->rateRefresh_num = hz * 1000u;
  info->rateRefresh_den = 1000u;
  info->qpcRefreshPeriod = 1000000000ULL / hz;
  info->rateCompose_num = hz * 1000u;
  info->rateCompose_den = 1000u;
  return 0;
}

URN_MS_ABI LONG dwm_DwmSetWindowAttribute(HANDLE, DWORD, const void*, DWORD) { return 0; }

URN_MS_ABI HANDLE imm_GetDefaultIMEWnd(HANDLE) { return nullptr; }
URN_MS_ABI BOOL   imm_IsIME(HANDLE) { return 0; }
URN_MS_ABI BOOL   imm_SetCompositionFontW(HANDLE, const void*) { return 1; }
URN_MS_ABI BOOL   imm_SetCompositionFontA(HANDLE, const void*) { return 1; }
URN_MS_ABI BOOL   imm_SetConversionStatus(HANDLE, DWORD, DWORD) { return 1; }
URN_MS_ABI LONG   imm_GetCompositionStringA(HANDLE, DWORD, void*, DWORD) { return 0; }

} // namespace

void register_user32_input_apis(Runtime& rt) {
  auto reg = [&](const char* name, auto fn) { rt.register_api("user32.dll", name, fn); };
  rt.register_api_both<&u32_SendInput>("user32.dll",   "SendInput");
  rt.register_api_both<&u32_keybd_event>("user32.dll", "keybd_event");
  rt.register_api_both<&u32_mouse_event>("user32.dll", "mouse_event");
  reg("EnumDisplayDevicesA",        &u32_EnumDisplayDevicesA);
  reg("EnumDisplayDevicesW",        &u32_EnumDisplayDevicesW);
  reg("GetGuiResources",            &u32_GetGuiResources);
  rt.register_api_both("user32.dll", "RegisterRawInputDevices",    &u32_RegisterRawInputDevices);
  rt.register_api_both("user32.dll", "GetRawInputDeviceList",      &u32_GetRawInputDeviceList);
  rt.register_api_both("user32.dll", "GetRawInputDeviceInfoW",     &u32_GetRawInputDeviceInfoW);
  rt.register_api_both("user32.dll", "GetRawInputDeviceInfoA",     &u32_GetRawInputDeviceInfoW);
  rt.register_api_both("user32.dll", "GetRawInputData",            &u32_GetRawInputData);
  rt.register_api_both<&u32_GetRawInputBuffer>("user32.dll", "GetRawInputBuffer");
  reg("RegisterDeviceNotificationW",&u32_RegisterDeviceNotificationW);
  reg("UnregisterDeviceNotification",&u32_UnregisterDeviceNotification);
  reg("GetKeyState",                &u32_GetKeyState);
  reg("GetAsyncKeyState",           &u32_GetAsyncKeyState);
  reg("GetKeyboardState",           &u32_GetKeyboardState);
  reg("GetKeyboardLayout",          &u32_GetKeyboardLayout);
  reg("MapVirtualKeyW",             &u32_MapVirtualKeyW);
  reg("MapVirtualKeyA",             &u32_MapVirtualKeyW);
  reg("MapVirtualKeyExW",           &u32_MapVirtualKeyExW);
  rt.register_api_both<&u32_MapVirtualKeyExW>("user32.dll", "MapVirtualKeyExA");
  reg("ToUnicodeEx",                &u32_ToUnicodeEx);
  reg("ToUnicode",                  &u32_ToUnicode);
  reg("ToAscii",                    &u32_ToAscii);
  reg("GetDoubleClickTime",         &u32_GetDoubleClickTime);
  reg("TrackMouseEvent",            &u32_TrackMouseEvent);
  rt.register_api_both("user32.dll", "GetDisplayConfigBufferSizes",&u32_GetDisplayConfigBufferSizes);
  rt.register_api_both("user32.dll", "QueryDisplayConfig",         &u32_QueryDisplayConfig);
  rt.register_api_both("user32.dll", "DisplayConfigGetDeviceInfo", &u32_DisplayConfigGetDeviceInfo);

  rt.register_api_both("imm32.dll", "ImmGetContext",            &imm_GetContext);
  rt.register_api_both("imm32.dll", "ImmReleaseContext",        &imm_ReleaseContext);
  rt.register_api_both("imm32.dll", "ImmAssociateContext",      &imm_AssociateContext);
  rt.register_api_both("imm32.dll", "ImmSetOpenStatus",         &imm_SetOpenStatus);
  rt.register_api_both("imm32.dll", "ImmGetOpenStatus",         &imm_GetOpenStatus);
  rt.register_api_both("imm32.dll", "ImmGetCompositionStringW", &imm_GetCompositionStringW);
  rt.register_api_both("imm32.dll", "ImmGetCompositionStringA", &imm_GetCompositionStringA);
  rt.register_api_both("imm32.dll", "ImmSetCompositionWindow",  &imm_SetCompositionWindow);
  rt.register_api_both("imm32.dll", "ImmSetCandidateWindow",    &imm_SetCandidateWindow);
  rt.register_api_both("imm32.dll", "ImmDisableIME",            &imm_DisableIME);
  rt.register_api_both("imm32.dll", "ImmGetDefaultIMEWnd",      &imm_GetDefaultIMEWnd);
  rt.register_api_both("imm32.dll", "ImmIsIME",                 &imm_IsIME);
  rt.register_api_both("imm32.dll", "ImmSetCompositionFontW",   &imm_SetCompositionFontW);
  rt.register_api_both("imm32.dll", "ImmSetCompositionFontA",   &imm_SetCompositionFontA);
  rt.register_api_both("imm32.dll", "ImmSetConversionStatus",   &imm_SetConversionStatus);
  rt.register_api("dwmapi.dll",     "DwmIsCompositionEnabled", &dwm_DwmIsCompositionEnabled);
  rt.register_api("dwmapi.dll",     "DwmFlush",                &dwm_DwmFlush);
  rt.register_api("dwmapi.dll",     "DwmGetWindowAttribute",   &dwm_DwmGetWindowAttribute);
  rt.register_api("dwmapi.dll",     "DwmSetWindowAttribute",   &dwm_DwmSetWindowAttribute);
  rt.register_api_both("dwmapi.dll","DwmGetCompositionTimingInfo", &dwm_DwmGetCompositionTimingInfo);
}

} // namespace urn::win32
