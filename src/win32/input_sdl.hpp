#pragma once

#include "win32/win32_types.hpp"

#include <SDL3/SDL.h>
#include <cstdint>

namespace urn::win32 {

// Translates an SDL_Scancode into a Win32 Virtual-Key code (VK_*).
uint8_t sdl_scancode_to_vk(SDL_Scancode sc);

// Translates an SDL_Scancode into a PS/2 Set-1 MakeCode (plus `is_e0` extended flag) for RawInput/WM_KEYDOWN.
uint16_t sdl_scancode_to_ps2(SDL_Scancode sc, bool* is_e0 = nullptr);

// Creates a Win64 RawInput packet handle (passed as lParam to WM_INPUT = 0x00FF).
int64_t push_raw_key_event(uint8_t vk, uint16_t makecode, bool is_e0, bool down);
int64_t push_raw_mouse_event(int32_t dx, int32_t dy, uint16_t button_flags, int16_t wheel_delta);

// Shared live input state updated from SDL3 events in PeekMessageW.
struct LiveInputState {
  int32_t mouse_x = 0;
  int32_t mouse_y = 0;
  uint8_t keys[256]{}; // bit 0x80 = down, bit 0x01 = toggled
};

LiveInputState& live_input();

// Translates a Win32 GetKeyNameText lParam (PS/2 Set-1 scancode in bits 16..23 + extended bit 24)
// into the exact US-English Windows key name ("Space", "Shift", "Tab", "Enter", "Up", "F1", ...).
const char* ps2_lparam_to_key_name(uint32_t lparam);

// Returns a bitmask (bits 0..3) of currently connected SDL3 gamepads mapped to XInput slots 0..3.
uint32_t xinput_connected_gamepad_mask();
void xinput_refresh_gamepads();

// Registers xinput1_4.dll / xinput1_3.dll / xinput9_1_0.dll backed by SDL3 Gamepad API.
void register_xinput_apis(Runtime& rt);

} // namespace urn::win32
