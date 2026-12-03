#include "win32/input_sdl.hpp"
#include "common/log.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>

namespace urn::win32 {

namespace {

LiveInputState g_live_input{};

struct XINPUT_GAMEPAD {
  WORD    wButtons;
  BYTE    bLeftTrigger;
  BYTE    bRightTrigger;
  int16_t sThumbLX;
  int16_t sThumbLY;
  int16_t sThumbRX;
  int16_t sThumbRY;
};

struct XINPUT_STATE {
  DWORD          dwPacketNumber;
  XINPUT_GAMEPAD Gamepad;
};

struct XINPUT_VIBRATION {
  WORD wLeftMotorSpeed;
  WORD wRightMotorSpeed;
};

struct XINPUT_CAPABILITIES {
  BYTE             Type;
  BYTE             SubType;
  WORD             Flags;
  XINPUT_GAMEPAD   Gamepad;
  XINPUT_VIBRATION Vibration;
};

struct XINPUT_BATTERY_INFORMATION {
  BYTE BatteryType;
  BYTE BatteryLevel;
};

std::mutex g_pad_mtx;
SDL_Gamepad* g_pads[4]{};
DWORD g_packet_num[4]{};
std::atomic<bool> g_xinput_enabled{true};

void ensure_sdl_gamepad_init() {
  if (!SDL_WasInit(SDL_INIT_GAMEPAD)) {
    SDL_InitSubSystem(SDL_INIT_GAMEPAD);
  }
}

void refresh_pads_locked() {
  ensure_sdl_gamepad_init();
  SDL_UpdateGamepads();
  int count = 0;
  SDL_JoystickID* ids = SDL_GetGamepads(&count);
  for (int i = 0; i < 4; ++i) {
    if (g_pads[i] && !SDL_GamepadConnected(g_pads[i])) {
      URN_INFO("xinput", "Disconnected SDL3 Gamepad #%d", i);
      SDL_CloseGamepad(g_pads[i]);
      g_pads[i] = nullptr;
    }
  }
  if (ids) {
    for (int k = 0; k < count; ++k) {
      bool already = false;
      for (int i = 0; i < 4; ++i) {
        if (g_pads[i] && SDL_GetGamepadID(g_pads[i]) == ids[k]) { already = true; break; }
      }
      if (already) continue;
      for (int i = 0; i < 4; ++i) {
        if (!g_pads[i]) {
          g_pads[i] = SDL_OpenGamepad(ids[k]);
          if (g_pads[i]) {
            const char* nm = SDL_GetGamepadName(g_pads[i]);
            URN_INFO("xinput", "Connected SDL3 Gamepad #%d: %s", i, nm ? nm : "Unknown");
          }
          break;
        }
      }
    }
    SDL_free(ids);
  }
}

SDL_Gamepad* get_or_open_pad(DWORD idx) {
  if (idx >= 4) return nullptr;
  if (g_pads[idx] && SDL_GamepadConnected(g_pads[idx])) {
    SDL_UpdateGamepads();
    return g_pads[idx];
  }
  refresh_pads_locked();
  return g_pads[idx];
}

struct VirtualGamepadState {
  bool active = false;
  uint16_t buttons = 0;
  uint8_t lt = 0, rt = 0;
  int16_t lx = 0, ly = 0, rx = 0, ry = 0;
};
VirtualGamepadState g_vpad;

DWORD fill_xinput_state(DWORD idx, XINPUT_STATE* out, bool include_guide) {
  if (!out || idx >= 4) return 1167; // ERROR_DEVICE_NOT_CONNECTED
  std::lock_guard<std::mutex> lock(g_pad_mtx);
  SDL_Gamepad* pad = get_or_open_pad(idx);
  if (!pad) {
    if (idx == 0 && g_vpad.active) {
      std::memset(out, 0, sizeof(XINPUT_STATE));
      out->dwPacketNumber = ++g_packet_num[0];
      if (!g_xinput_enabled.load()) return 0;
      out->Gamepad.wButtons      = include_guide ? g_vpad.buttons : static_cast<WORD>(g_vpad.buttons & ~0x0400u);
      out->Gamepad.bLeftTrigger  = g_vpad.lt;
      out->Gamepad.bRightTrigger = g_vpad.rt;
      out->Gamepad.sThumbLX      = g_vpad.lx;
      out->Gamepad.sThumbLY      = g_vpad.ly;
      out->Gamepad.sThumbRX      = g_vpad.rx;
      out->Gamepad.sThumbRY      = g_vpad.ry;
      return 0;
    }
    return 1167;
  }

  std::memset(out, 0, sizeof(XINPUT_STATE));
  out->dwPacketNumber = ++g_packet_num[idx];
  if (!g_xinput_enabled.load()) return 0; // XInputEnable(FALSE) zeroes state per Win32 spec
  WORD btns = 0;
  if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_UP))        btns |= 0x0001;
  if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_DOWN))      btns |= 0x0002;
  if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_LEFT))      btns |= 0x0004;
  if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_RIGHT))     btns |= 0x0008;
  if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_START))          btns |= 0x0010;
  if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_BACK))           btns |= 0x0020;
  if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_LEFT_STICK))     btns |= 0x0040;
  if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_RIGHT_STICK))    btns |= 0x0080;
  if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER))  btns |= 0x0100;
  if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) btns |= 0x0200;
  if (include_guide && SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_GUIDE)) btns |= 0x0400;
  if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_SOUTH))          btns |= 0x1000; // A
  if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_EAST))           btns |= 0x2000; // B
  if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_WEST))           btns |= 0x4000; // X
  if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_NORTH))          btns |= 0x8000; // Y
  out->Gamepad.wButtons = btns;

  auto trig = [&](SDL_GamepadAxis ax) -> BYTE {
    int v = SDL_GetGamepadAxis(pad, ax);
    return static_cast<BYTE>(std::clamp(v * 255 / 32767, 0, 255));
  };
  out->Gamepad.bLeftTrigger  = trig(SDL_GAMEPAD_AXIS_LEFT_TRIGGER);
  out->Gamepad.bRightTrigger = trig(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
  out->Gamepad.sThumbLX = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX);
  out->Gamepad.sThumbLY = static_cast<int16_t>(-std::clamp<int>(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY), -32767, 32767));
  out->Gamepad.sThumbRX = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX);
  out->Gamepad.sThumbRY = static_cast<int16_t>(-std::clamp<int>(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY), -32767, 32767));
  return 0; // ERROR_SUCCESS
}

URN_MS_ABI DWORD xinput_GetState(DWORD idx, XINPUT_STATE* out) {
  return fill_xinput_state(idx, out, false);
}

URN_MS_ABI DWORD xinput_GetStateEx(DWORD idx, XINPUT_STATE* out) {
  return fill_xinput_state(idx, out, true);
}

URN_MS_ABI DWORD xinput_SetState(DWORD idx, XINPUT_VIBRATION* vib) {
  if (!vib || idx >= 4) return 1167;
  std::lock_guard<std::mutex> lock(g_pad_mtx);
  SDL_Gamepad* pad = get_or_open_pad(idx);
  if (!pad) return (idx == 0 && g_vpad.active) ? 0u : 1167u;
  SDL_RumbleGamepad(pad, vib->wLeftMotorSpeed, vib->wRightMotorSpeed, 1000);
  return 0;
}

URN_MS_ABI DWORD xinput_GetCapabilities(DWORD idx, DWORD /*flags*/, XINPUT_CAPABILITIES* caps) {
  if (!caps || idx >= 4) return 1167;
  std::lock_guard<std::mutex> lock(g_pad_mtx);
  if (!get_or_open_pad(idx) && !(idx == 0 && g_vpad.active)) return 1167;
  std::memset(caps, 0, sizeof(XINPUT_CAPABILITIES));
  caps->Type = 1;    // XINPUT_DEVTYPE_GAMEPAD
  caps->SubType = 1; // XINPUT_DEVSUBTYPE_GAMEPAD
  caps->Flags = 0;
  // Report full standard Xbox 360/One button, trigger, stick, and rumble capability bitmasks
  caps->Gamepad.wButtons      = 0xF3FFu;
  caps->Gamepad.bLeftTrigger  = 0xFFu;
  caps->Gamepad.bRightTrigger = 0xFFu;
  caps->Gamepad.sThumbLX      = static_cast<int16_t>(0xFFC0);
  caps->Gamepad.sThumbLY      = static_cast<int16_t>(0xFFC0);
  caps->Gamepad.sThumbRX      = static_cast<int16_t>(0xFFC0);
  caps->Gamepad.sThumbRY      = static_cast<int16_t>(0xFFC0);
  caps->Vibration.wLeftMotorSpeed  = 0xFFu;
  caps->Vibration.wRightMotorSpeed = 0xFFu;
  return 0;
}

URN_MS_ABI DWORD xinput_GetBatteryInformation(DWORD idx, BYTE /*devType*/, XINPUT_BATTERY_INFORMATION* bat) {
  if (!bat || idx >= 4) return 1167;
  std::lock_guard<std::mutex> lock(g_pad_mtx);
  SDL_Gamepad* pad = get_or_open_pad(idx);
  if (!pad) return 1167;
  int pct = -1;
  SDL_PowerState ps = SDL_GetGamepadPowerInfo(pad, &pct);
  bat->BatteryType = (ps == SDL_POWERSTATE_ON_BATTERY || ps == SDL_POWERSTATE_CHARGING) ? 2 /*ALKALINE*/ : 1 /*WIRED*/;
  bat->BatteryLevel = (pct < 0 || pct >= 70) ? 3 /*FULL*/ : (pct >= 35) ? 2 /*MEDIUM*/ : (pct >= 10) ? 1 /*LOW*/ : 0 /*EMPTY*/;
  return 0;
}

URN_MS_ABI DWORD xinput_GetKeystroke(DWORD idx, DWORD /*res*/, void*) {
  std::lock_guard<std::mutex> lock(g_pad_mtx);
  return get_or_open_pad(idx) ? 4306u /*ERROR_EMPTY*/ : 1167u;
}

URN_MS_ABI void xinput_Enable(BOOL enable) {
  bool en = (enable != 0);
  g_xinput_enabled.store(en);
  if (!en) {
    std::lock_guard<std::mutex> lock(g_pad_mtx);
    for (int i = 0; i < 4; ++i) {
      if (g_pads[i]) SDL_RumbleGamepad(g_pads[i], 0, 0, 0);
    }
  }
}

} // namespace

LiveInputState& live_input() {
  return g_live_input;
}

uint8_t sdl_scancode_to_vk(SDL_Scancode sc) {
  if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z) return static_cast<uint8_t>('A' + (sc - SDL_SCANCODE_A));
  if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_9) return static_cast<uint8_t>('1' + (sc - SDL_SCANCODE_1));
  if (sc == SDL_SCANCODE_0) return '0';
  if (sc >= SDL_SCANCODE_F1 && sc <= SDL_SCANCODE_F12) return static_cast<uint8_t>(0x70 + (sc - SDL_SCANCODE_F1));
  switch (sc) {
    case SDL_SCANCODE_RETURN:    return 0x0D;
    case SDL_SCANCODE_ESCAPE:    return 0x1B;
    case SDL_SCANCODE_BACKSPACE: return 0x08;
    case SDL_SCANCODE_TAB:       return 0x09;
    case SDL_SCANCODE_SPACE:     return 0x20;
    case SDL_SCANCODE_LEFT:      return 0x25;
    case SDL_SCANCODE_UP:        return 0x26;
    case SDL_SCANCODE_RIGHT:     return 0x27;
    case SDL_SCANCODE_DOWN:      return 0x28;
    case SDL_SCANCODE_LSHIFT:    return 0xA0;
    case SDL_SCANCODE_RSHIFT:    return 0xA1;
    case SDL_SCANCODE_LCTRL:     return 0xA2;
    case SDL_SCANCODE_RCTRL:     return 0xA3;
    case SDL_SCANCODE_LALT:      return 0xA4;
    case SDL_SCANCODE_RALT:      return 0xA5;
    case SDL_SCANCODE_INSERT:    return 0x2D;
    case SDL_SCANCODE_DELETE:    return 0x2E;
    case SDL_SCANCODE_HOME:      return 0x24;
    case SDL_SCANCODE_END:       return 0x23;
    case SDL_SCANCODE_PAGEUP:    return 0x21;
    case SDL_SCANCODE_PAGEDOWN:  return 0x22;
    default:                     return 0;
  }
}

uint32_t xinput_connected_gamepad_mask() {
  std::lock_guard<std::mutex> lock(g_pad_mtx);
  refresh_pads_locked();
  uint32_t mask = 0;
  for (int i = 0; i < 4; ++i) {
    if (g_pads[i] && SDL_GamepadConnected(g_pads[i])) mask |= (1u << i);
  }
  if (g_vpad.active) mask |= 1u;
  return mask;
}

bool has_physical_gamepad() {
  std::lock_guard<std::mutex> lock(g_pad_mtx);
  refresh_pads_locked();
  for (int i = 0; i < 4; ++i) {
    if (g_pads[i] && SDL_GamepadConnected(g_pads[i])) return true;
  }
  return false;
}

void set_virtual_gamepad_state(bool active,
                               uint16_t buttons,
                               uint8_t lt,
                               uint8_t rt,
                               int16_t lx,
                               int16_t ly,
                               int16_t rx,
                               int16_t ry) {
  std::lock_guard<std::mutex> lock(g_pad_mtx);
  g_vpad.active  = active;
  g_vpad.buttons = buttons;
  g_vpad.lt      = lt;
  g_vpad.rt      = rt;
  g_vpad.lx      = lx;
  g_vpad.ly      = ly;
  g_vpad.rx      = rx;
  g_vpad.ry      = ry;
}

void xinput_refresh_gamepads() {
  std::lock_guard<std::mutex> lock(g_pad_mtx);
  refresh_pads_locked();
}

const char* ps2_lparam_to_key_name(uint32_t lparam) {
  uint32_t sc = (lparam >> 16) & 0xFFu;
  bool ext = (lparam & (1u << 24)) != 0;
  if (ext) {
    switch (sc) {
      case 0x1C: return "Num Enter";
      case 0x1D: return "Right Ctrl";
      case 0x35: return "Num /";
      case 0x37: return "Prnt Scrn";
      case 0x38: return "Right Alt";
      case 0x45: return "Num Lock";
      case 0x46: return "Break";
      case 0x47: return "Home";
      case 0x48: return "Up";
      case 0x49: return "Page Up";
      case 0x4B: return "Left";
      case 0x4D: return "Right";
      case 0x4F: return "End";
      case 0x50: return "Down";
      case 0x51: return "Page Down";
      case 0x52: return "Insert";
      case 0x53: return "Delete";
      case 0x5B: return "Left Windows";
      case 0x5C: return "Right Windows";
      case 0x5D: return "Application";
      default: break;
    }
  }
  switch (sc) {
    case 0x01: return "Esc";
    case 0x02: return "1";   case 0x03: return "2";   case 0x04: return "3";
    case 0x05: return "4";   case 0x06: return "5";   case 0x07: return "6";
    case 0x08: return "7";   case 0x09: return "8";   case 0x0A: return "9";
    case 0x0B: return "0";   case 0x0C: return "-";   case 0x0D: return "=";
    case 0x0E: return "Backspace";
    case 0x0F: return "Tab";
    case 0x10: return "Q";   case 0x11: return "W";   case 0x12: return "E";
    case 0x13: return "R";   case 0x14: return "T";   case 0x15: return "Y";
    case 0x16: return "U";   case 0x17: return "I";   case 0x18: return "O";
    case 0x19: return "P";   case 0x1A: return "[";   case 0x1B: return "]";
    case 0x1C: return "Enter";
    case 0x1D: return "Ctrl";
    case 0x1E: return "A";   case 0x1F: return "S";   case 0x20: return "D";
    case 0x21: return "F";   case 0x22: return "G";   case 0x23: return "H";
    case 0x24: return "J";   case 0x25: return "K";   case 0x26: return "L";
    case 0x27: return ";";   case 0x28: return "'";   case 0x29: return "`";
    case 0x2A: return "Shift";
    case 0x2B: return "\\";
    case 0x2C: return "Z";   case 0x2D: return "X";   case 0x2E: return "C";
    case 0x2F: return "V";   case 0x30: return "B";   case 0x31: return "N";
    case 0x32: return "M";   case 0x33: return ",";   case 0x34: return ".";
    case 0x35: return "/";
    case 0x36: return "Right Shift";
    case 0x37: return "Num *";
    case 0x38: return "Alt";
    case 0x39: return "Space";
    case 0x3A: return "Caps Lock";
    case 0x3B: return "F1";  case 0x3C: return "F2";  case 0x3D: return "F3";
    case 0x3E: return "F4";  case 0x3F: return "F5";  case 0x40: return "F6";
    case 0x41: return "F7";  case 0x42: return "F8";  case 0x43: return "F9";
    case 0x44: return "F10";
    case 0x45: return "Pause";
    case 0x46: return "Scroll Lock";
    case 0x47: return "Num 7"; case 0x48: return "Num 8"; case 0x49: return "Num 9";
    case 0x4A: return "Num -";
    case 0x4B: return "Num 4"; case 0x4C: return "Num 5"; case 0x4D: return "Num 6";
    case 0x4E: return "Num +";
    case 0x4F: return "Num 1"; case 0x50: return "Num 2"; case 0x51: return "Num 3";
    case 0x52: return "Num 0"; case 0x53: return "Num Del";
    case 0x57: return "F11"; case 0x58: return "F12";
    default: return nullptr;
  }
}

void register_xinput_apis(Runtime& rt) {
  for (const char* dll : {"xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll"}) {
    rt.register_api(dll, "XInputGetState",              &xinput_GetState);
    rt.register_api(dll, "ord_100",                     &xinput_GetStateEx);
    rt.register_api(dll, "XInputGetStateEx",            &xinput_GetStateEx);
    rt.register_api(dll, "XInputSetState",              &xinput_SetState);
    rt.register_api(dll, "XInputGetCapabilities",       &xinput_GetCapabilities);
    rt.register_api(dll, "XInputGetBatteryInformation", &xinput_GetBatteryInformation);
    rt.register_api(dll, "XInputGetKeystroke",          &xinput_GetKeystroke);
    rt.register_api(dll, "XInputEnable",                &xinput_Enable);
  }
}

} // namespace urn::win32
