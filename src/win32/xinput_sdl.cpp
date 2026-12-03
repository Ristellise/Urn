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

std::mutex g_pad_mtx;
SDL_Gamepad* g_pads[4]{};
DWORD g_packet_num[4]{};
std::atomic<bool> g_xinput_enabled{true};

SDL_Gamepad* get_or_open_pad(DWORD idx) {
  if (idx >= 4) return nullptr;
  if (g_pads[idx] && SDL_GamepadConnected(g_pads[idx])) {
    return g_pads[idx];
  }
  if (g_pads[idx]) {
    SDL_CloseGamepad(g_pads[idx]);
    g_pads[idx] = nullptr;
  }
  int count = 0;
  SDL_JoystickID* ids = SDL_GetGamepads(&count);
  if (ids && static_cast<int>(idx) < count) {
    g_pads[idx] = SDL_OpenGamepad(ids[idx]);
  }
  SDL_free(ids);
  return g_pads[idx];
}

URN_MS_ABI DWORD xinput_GetState(DWORD idx, XINPUT_STATE* out) {
  if (!out || idx >= 4) return 1167; // ERROR_DEVICE_NOT_CONNECTED
  std::lock_guard<std::mutex> lock(g_pad_mtx);
  SDL_Gamepad* pad = get_or_open_pad(idx);
  if (!pad) return 1167;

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

URN_MS_ABI DWORD xinput_SetState(DWORD idx, XINPUT_VIBRATION* vib) {
  if (!vib || idx >= 4) return 1167;
  std::lock_guard<std::mutex> lock(g_pad_mtx);
  SDL_Gamepad* pad = get_or_open_pad(idx);
  if (!pad) return 1167;
  SDL_RumbleGamepad(pad, vib->wLeftMotorSpeed, vib->wRightMotorSpeed, 1000);
  return 0;
}

URN_MS_ABI DWORD xinput_GetCapabilities(DWORD idx, DWORD /*flags*/, XINPUT_CAPABILITIES* caps) {
  if (!caps || idx >= 4) return 1167;
  std::lock_guard<std::mutex> lock(g_pad_mtx);
  if (!get_or_open_pad(idx)) return 1167;
  std::memset(caps, 0, sizeof(XINPUT_CAPABILITIES));
  caps->Type = 1;    // XINPUT_DEVTYPE_GAMEPAD
  caps->SubType = 1; // XINPUT_DEVSUBTYPE_GAMEPAD
  return 0;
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

void register_xinput_apis(Runtime& rt) {
  for (const char* dll : {"xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll"}) {
    rt.register_api(dll, "XInputGetState",        reinterpret_cast<void*>(&xinput_GetState));
    rt.register_api(dll, "XInputSetState",        reinterpret_cast<void*>(&xinput_SetState));
    rt.register_api(dll, "XInputGetCapabilities", reinterpret_cast<void*>(&xinput_GetCapabilities));
    rt.register_api(dll, "XInputEnable",          reinterpret_cast<void*>(&xinput_Enable));
  }
}

} // namespace urn::win32
