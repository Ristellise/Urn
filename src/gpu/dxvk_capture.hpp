#pragma once

#include <string>

namespace urn::gpu {

// Captures the current backbuffer of a real DXVK-Native IDXGISwapChain* to a PNG file via SDL_SavePNG.
bool save_swapchain_png(void* real_swapchain, const std::string& png_path);

} // namespace urn::gpu
