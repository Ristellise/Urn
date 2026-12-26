#pragma once

#include "runtime/win32_types.hpp"

#include <SDL3/SDL.h>
#include <cstdint>
#include <vector>

namespace urn::win32 {

// Shared live input state updated from SDL3 events on the primary window pump.
struct LiveInputState {
  int32_t mouse_x = 0;
  int32_t mouse_y = 0;
  uint8_t keys[256]{};          // bit 0x80 = down, bit 0x01 = toggled
  uint8_t async_pressed[256]{}; // latched 1 on key/mouse down, cleared by GetAsyncKeyState()
};

LiveInputState& live_input();

// Keycode / scancode translation helpers (SDL3 <-> Win32 VK <-> PS/2 Set-1 MakeCode).
uint8_t     sdl_scancode_to_vk(SDL_Scancode sc);
uint16_t    sdl_scancode_to_ps2(SDL_Scancode sc, bool* is_e0 = nullptr);
uint16_t    vk_to_ps2_scancode(uint8_t vk, bool* is_e0 = nullptr);
const char* ps2_lparam_to_key_name(uint32_t lparam);

// Shared Win64/Win32 RawInput packet ring (passed as lParam to WM_INPUT = 0x00FF).
int64_t  push_raw_key_event(uint8_t vk, uint16_t makecode, bool is_e0, bool down);
int64_t  push_raw_mouse_event(int32_t dx, int32_t dy, uint16_t button_flags, int16_t wheel_delta);
uint32_t copy_raw_input_packet(uint64_t seq, bool header_only, void* out_buf, uint32_t* inout_size);

// Shared DirectInput8 device state builders (used identically by PE64 and PE32 dinput8.dll).
void fill_dinput_keyboard_state(uint8_t* dst256);
void fill_dinput_mouse_state(void* dst, uint32_t cb, bool abs_axis,
                             bool* io_has_last, int32_t* io_last_x, int32_t* io_last_y);

// Connected SDL3 gamepads mapped to XInput slots 0..3.
uint32_t xinput_connected_gamepad_mask();
void     xinput_refresh_gamepads();

// Decoupled Android / touch virtual input queue (lock-free fast path when idle).
struct VirtualInputEvent {
  enum Kind : uint8_t { Key, MouseBtn, MouseDelta, MouseWheel } kind;
  uint8_t vk = 0;
  bool pressed = false;
  int32_t a = 0, b = 0;
};

void inject_virtual_key(uint8_t vk, bool pressed);
void inject_virtual_mouse_button(int button, bool pressed); // 1=LMB, 2=RMB, 3=MMB
void inject_virtual_mouse_delta(int32_t dx, int32_t dy);
void inject_virtual_mouse_wheel(int16_t delta);
bool drain_virtual_input_events(std::vector<VirtualInputEvent>& out);
bool is_relative_mouse_mode();
void set_virtual_gamepad_state(bool active,
                               uint16_t buttons,
                               uint8_t lt,
                               uint8_t rt,
                               int16_t lx,
                               int16_t ly,
                               int16_t rx,
                               int16_t ry);
bool has_physical_gamepad();

// Input DLL registrars (PE64 + PE32).
void register_xinput_apis(Runtime& rt);
void register_wow32_xinput();
void register_dinput8_apis(Runtime& rt);
void register_wow32_dinput();
void register_hid_setupapi(Runtime& rt);

} // namespace urn::win32
