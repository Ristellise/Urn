#pragma once

#include <SDL3/SDL.h>
#include <cstdint>

namespace urn::win32 {

// Extracts the main PE executable's best .rsrc icon (PNG or 24/32-bit DIB) and sets it on the SDL3 window.
void apply_main_exe_window_icon(SDL_Window* win);

// Maps a Win32 IDC_* resource ID (e.g. 32512=IDC_ARROW, 32649=IDC_HAND) to an internal HCURSOR token.
uint32_t load_system_cursor_handle(uint32_t resource_id);

// Applies an HCURSOR token (from load_system_cursor_handle) to the live SDL3 cursor
// when the mouse is currently focused inside our game window.
uint32_t apply_cursor_handle(uint32_t hcursor);

// Restores the default visible OS arrow cursor when the pointer leaves the game window.
void restore_default_cursor();

} // namespace urn::win32
