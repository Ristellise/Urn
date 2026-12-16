#pragma once

#include "runtime/win32_types.hpp"

struct SDL_Window;

namespace urn::win32 {

void register_user32_apis(Runtime& rt);
void register_user32_input_apis(Runtime& rt);

// Returns the real SDL3 window backing a guest Win32 HWND (for DXVK-Native / Vulkan WSI).
SDL_Window* get_sdl_window_for_hwnd(HANDLE hwnd);
HANDLE get_primary_hwnd();

// Called by DXVK bridge when SwapChain is created or resized so mouse coordinates always
// map 1:1 from any resized SDL_Window (tiling WM / Wayland / Android) into Unity's viewport.
void notify_swapchain_size(int32_t w, int32_t h);

// Virtual input injection (for TAS automation and future Android touch overlay).
void inject_mouse_move(int32_t x, int32_t y);
void inject_mouse_button(int button /*1=L,2=R,3=M*/, bool down);
void inject_key(uint8_t vk, bool down);

} // namespace urn::win32
