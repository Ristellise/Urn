#pragma once

#include <string>

namespace urn::gpu {

// Captures the current backbuffer of a real DXVK-Native IDXGISwapChain* to a PNG file via SDL_SavePNG.
bool save_swapchain_png(void* real_swapchain, const std::string& png_path);

// Optional built-in FFmpeg MP4 recorder (`--record out.mp4`).
void start_video_recording(const std::string& mp4_path, int fps = 60);
bool is_recording();
void record_swapchain_frame(void* real_swapchain);
void stop_video_recording();

} // namespace urn::gpu
