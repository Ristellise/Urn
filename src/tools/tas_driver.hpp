#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace urn::tas {

// Loads a TAS script from either a file path or an inline ';'-separated command string:
//   "wait 120; shot /tmp/out.png; move 960 540; click left; wait 60; shot /tmp/out2.png; quit"
bool load_script(std::string_view file_or_inline);

bool is_active();

// Called on every IDXGISwapChain::Present with the real DXVK IDXGISwapChain* pointer and frame index.
void on_frame_presented(void* real_swapchain, uint64_t frame_num);

// Called on every 32-bit SDL3 renderer Present (uses custom screenshot callback).
void on_frame_presented_sdl(uint64_t frame_num, void (*shot_cb)(void* ctx, const char* path), void* ctx);

} // namespace urn::tas
