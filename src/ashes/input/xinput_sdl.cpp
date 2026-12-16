#include "ashes/input/input_sdl.hpp"
#include "runtime/wow32_bridge.hpp"
#include "common/log.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>

namespace urn::win32 {

namespace {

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

void register_xinput_apis(Runtime& rt) {
  for (const char* dll : {"xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll"}) {
    rt.register_api(dll, "XInputGetState",              &xinput_GetState);
    rt.register_api(dll, "ord_2",                       &xinput_GetState);
    rt.register_api(dll, "ord_100",                     &xinput_GetStateEx);
    rt.register_api(dll, "XInputGetStateEx",            &xinput_GetStateEx);
    rt.register_api(dll, "XInputSetState",              &xinput_SetState);
    rt.register_api(dll, "ord_3",                       &xinput_SetState);
    rt.register_api(dll, "XInputGetCapabilities",       &xinput_GetCapabilities);
    rt.register_api(dll, "ord_4",                       &xinput_GetCapabilities);
    rt.register_api(dll, "XInputEnable",                &xinput_Enable);
    rt.register_api(dll, "ord_5",                       &xinput_Enable);
    rt.register_api(dll, "XInputGetBatteryInformation", &xinput_GetBatteryInformation);
    rt.register_api(dll, "ord_7",                       &xinput_GetBatteryInformation);
    rt.register_api(dll, "XInputGetKeystroke",          &xinput_GetKeystroke);
    rt.register_api(dll, "ord_8",                       &xinput_GetKeystroke);
  }
}

void register_wow32_xinput() {
  for (const char* xi : {"xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll"}) {
    reg32_fwd(xi, "XInputGetState",              2);
    reg32_fwd(xi, "XInputSetState",              2);
    reg32_fwd(xi, "XInputGetCapabilities",       3);
    reg32_fwd(xi, "XInputEnable",                1);
    reg32_fwd(xi, "XInputGetBatteryInformation", 3);
    reg32_fwd(xi, "XInputGetKeystroke",          3);
    reg32_custom(xi, "ord_2",   2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      return xinput_GetState(a[0], static_cast<XINPUT_STATE*>(p32(a[1])));
    });
    reg32_custom(xi, "ord_3",   2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      return xinput_SetState(a[0], static_cast<XINPUT_VIBRATION*>(p32(a[1])));
    });
    reg32_custom(xi, "ord_4",   3, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      return xinput_GetCapabilities(a[0], a[1], static_cast<XINPUT_CAPABILITIES*>(p32(a[2])));
    });
    reg32_custom(xi, "ord_5",   1, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      xinput_Enable(static_cast<BOOL>(a[0])); return 0;
    });
    reg32_custom(xi, "ord_7",   3, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      return xinput_GetBatteryInformation(a[0], static_cast<uint8_t>(a[1]), static_cast<XINPUT_BATTERY_INFORMATION*>(p32(a[2])));
    });
    reg32_custom(xi, "ord_8",   3, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      return xinput_GetKeystroke(a[0], a[1], p32(a[2]));
    });
    reg32_custom(xi, "ord_100", 2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
      return xinput_GetStateEx(a[0], static_cast<XINPUT_STATE*>(p32(a[1])));
    });
  }
}

} // namespace urn::win32
