#pragma once

#include <cstdint>
#include <string>

namespace urn::gpu {

// Unpacks a DXGI_FORMAT_R10G10B10A2_UNORM pixel (bits 0..9=R, 10..19=G, 20..29=B) into RGBA8.
void unpack_r10g10b10a2_pixel(uint32_t px, uint8_t* rgba);

// Captures the current backbuffer of a real DXVK-Native IDXGISwapChain* to a PNG file via SDL_SavePNG.
bool save_swapchain_png(void* real_swapchain, const std::string& png_path);

// Optional built-in FFmpeg MP4 recorder (`--record out.mp4`).
void start_video_recording(const std::string& mp4_path, int fps = 60);
bool is_recording();
void record_swapchain_frame(void* real_swapchain);
void stop_video_recording();

} // namespace urn::gpu
