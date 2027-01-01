#include "ashes/gpu/dxvk_capture.hpp"
#include "common/log.hpp"

#include <SDL3/SDL.h>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <d3d11_4.h>
#include <dxgi1_6.h>

namespace urn::gpu {

void unpack_r10g10b10a2_pixel(uint32_t px, uint8_t* rgba) {
  auto to8 = [](uint32_t v10) -> uint8_t {
    return static_cast<uint8_t>((v10 * 255u + 511u) / 1023u);
  };
  rgba[0] = to8(px & 0x3FFu);         // R (bits 0..9)
  rgba[1] = to8((px >> 10) & 0x3FFu); // G (bits 10..19)
  rgba[2] = to8((px >> 20) & 0x3FFu); // B (bits 20..29)
  rgba[3] = 255;                      // opaque
}

bool save_swapchain_png(void* real_swapchain_raw, const std::string& png_path) {
  if (!real_swapchain_raw) return false;
  auto* sc = static_cast<IDXGISwapChain*>(real_swapchain_raw);

  ID3D11Texture2D* backbuf = nullptr;
  HRESULT hr = sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuf));
  if (hr < 0 || !backbuf) {
    URN_ERROR("capture", "SwapChain::GetBuffer failed (hr=0x%x)", static_cast<unsigned>(hr));
    return false;
  }

  D3D11_TEXTURE2D_DESC desc{};
  backbuf->GetDesc(&desc);

  ID3D11Device* dev = nullptr;
  backbuf->GetDevice(&dev);
  if (!dev) {
    backbuf->Release();
    return false;
  }

  ID3D11DeviceContext* ctx = nullptr;
  dev->GetImmediateContext(&ctx);
  if (!ctx) {
    dev->Release();
    backbuf->Release();
    return false;
  }

  D3D11_TEXTURE2D_DESC st_desc = desc;
  st_desc.MipLevels = 1;
  st_desc.ArraySize = 1;
  st_desc.SampleDesc.Count = 1;
  st_desc.SampleDesc.Quality = 0;
  st_desc.Usage = D3D11_USAGE_STAGING;
  st_desc.BindFlags = 0;
  st_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  st_desc.MiscFlags = 0;

  ID3D11Texture2D* staging = nullptr;
  hr = dev->CreateTexture2D(&st_desc, nullptr, &staging);
  if (hr < 0 || !staging) {
    URN_ERROR("capture", "CreateTexture2D(staging) failed (hr=0x%x)", static_cast<unsigned>(hr));
    ctx->Release();
    dev->Release();
    backbuf->Release();
    return false;
  }

  ctx->CopyResource(staging, backbuf);

  D3D11_MAPPED_SUBRESOURCE mapped{};
  hr = ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);
  bool ok = false;
  if (hr >= 0 && mapped.pData) {
    // Convert BGRA/RGBA to SDL_PIXELFORMAT_RGBA32 (ABGR8888 little-endian) with opaque alpha
    bool is_bgra = (desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                    desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                    desc.Format == DXGI_FORMAT_B8G8R8X8_UNORM);
    bool is_r10  = (desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM);
    std::vector<uint8_t> rgba(static_cast<size_t>(desc.Width) * desc.Height * 4);
    const auto* src_base = static_cast<const uint8_t*>(mapped.pData);
    for (UINT y = 0; y < desc.Height; ++y) {
      const uint8_t* srow = src_base + static_cast<size_t>(y) * mapped.RowPitch;
      uint8_t* drow = rgba.data() + static_cast<size_t>(y) * desc.Width * 4;
      for (UINT x = 0; x < desc.Width; ++x) {
        if (is_r10) {
          uint32_t px = 0;
          std::memcpy(&px, srow + x * 4, 4);
          unpack_r10g10b10a2_pixel(px, drow + x * 4);
        } else if (is_bgra) {
          drow[x * 4 + 0] = srow[x * 4 + 2];
          drow[x * 4 + 1] = srow[x * 4 + 1];
          drow[x * 4 + 2] = srow[x * 4 + 0];
          drow[x * 4 + 3] = 255;
        } else {
          drow[x * 4 + 0] = srow[x * 4 + 0];
          drow[x * 4 + 1] = srow[x * 4 + 1];
          drow[x * 4 + 2] = srow[x * 4 + 2];
          drow[x * 4 + 3] = 255;
        }
      }
    }
    ctx->Unmap(staging, 0);

    SDL_Surface* surf = SDL_CreateSurfaceFrom(
        static_cast<int>(desc.Width), static_cast<int>(desc.Height),
        SDL_PIXELFORMAT_RGBA32, rgba.data(), static_cast<int>(desc.Width * 4));
    if (surf) {
      ok = SDL_SavePNG(surf, png_path.c_str());
      SDL_DestroySurface(surf);
      if (ok) {
        URN_INFO("capture", "Saved %ux%u screenshot -> %s", desc.Width, desc.Height, png_path.c_str());
      } else {
        URN_ERROR("capture", "SDL_SavePNG failed: %s", SDL_GetError());
      }
    }
  } else {
    URN_ERROR("capture", "Map(staging) failed (hr=0x%x)", static_cast<unsigned>(hr));
  }

  staging->Release();
  ctx->Release();
  dev->Release();
  backbuf->Release();
  return ok;
}

namespace {
std::mutex g_rec_mtx;
std::string g_rec_path;
int g_rec_fps = 60;
FILE* g_rec_pipe = nullptr;
UINT g_rec_w = 0, g_rec_h = 0;
ID3D11Texture2D* g_rec_staging = nullptr;
std::vector<uint8_t> g_rec_buf;
} // namespace

void start_video_recording(const std::string& mp4_path, int fps) {
  std::lock_guard<std::mutex> lock(g_rec_mtx);
  g_rec_path = mp4_path;
  g_rec_fps = (fps > 0) ? fps : 60;
  URN_INFO("record", "Armed video recording -> %s @ %d fps", g_rec_path.c_str(), g_rec_fps);
}

bool is_recording() {
  return !g_rec_path.empty();
}

void stop_video_recording() {
  std::lock_guard<std::mutex> lock(g_rec_mtx);
  if (g_rec_pipe) {
    pclose(g_rec_pipe);
    g_rec_pipe = nullptr;
    URN_INFO("record", "Finalized video recording -> %s", g_rec_path.c_str());
  }
  if (g_rec_staging) {
    g_rec_staging->Release();
    g_rec_staging = nullptr;
  }
  g_rec_path.clear();
}

void record_swapchain_frame(void* real_swapchain_raw) {
  if (g_rec_path.empty() || !real_swapchain_raw) return;
  std::lock_guard<std::mutex> lock(g_rec_mtx);
  auto* sc = static_cast<IDXGISwapChain*>(real_swapchain_raw);
  ID3D11Texture2D* backbuf = nullptr;
  if (sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuf)) < 0 || !backbuf) return;

  D3D11_TEXTURE2D_DESC desc{};
  backbuf->GetDesc(&desc);
  ID3D11Device* dev = nullptr;
  backbuf->GetDevice(&dev);
  ID3D11DeviceContext* ctx = nullptr;
  if (dev) dev->GetImmediateContext(&ctx);
  if (!dev || !ctx) {
    if (dev) dev->Release();
    backbuf->Release();
    return;
  }

  if (!g_rec_pipe || desc.Width != g_rec_w || desc.Height != g_rec_h) {
    if (g_rec_pipe) { pclose(g_rec_pipe); g_rec_pipe = nullptr; }
    if (g_rec_staging) { g_rec_staging->Release(); g_rec_staging = nullptr; }
    g_rec_w = desc.Width;
    g_rec_h = desc.Height;
    D3D11_TEXTURE2D_DESC st = desc;
    st.MipLevels = 1; st.ArraySize = 1; st.SampleDesc.Count = 1; st.SampleDesc.Quality = 0;
    st.Usage = D3D11_USAGE_STAGING; st.BindFlags = 0; st.CPUAccessFlags = D3D11_CPU_ACCESS_READ; st.MiscFlags = 0;
    dev->CreateTexture2D(&st, nullptr, &g_rec_staging);
    bool is_bgra = (desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM || desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
    char cmd[512];
    std::snprintf(cmd, sizeof(cmd),
                  "ffmpeg -y -loglevel error -f rawvideo -pixel_format %s -video_size %ux%u -framerate %d -i - "
                  "-c:v libx264 -preset ultrafast -pix_fmt yuv420p \"%s\"",
                  is_bgra ? "bgra" : "rgba", g_rec_w, g_rec_h, g_rec_fps, g_rec_path.c_str());
    g_rec_pipe = popen(cmd, "w");
    g_rec_buf.resize(static_cast<size_t>(g_rec_w) * g_rec_h * 4);
  }

  if (g_rec_pipe && g_rec_staging) {
    ctx->CopyResource(g_rec_staging, backbuf);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (ctx->Map(g_rec_staging, 0, D3D11_MAP_READ, 0, &mapped) >= 0 && mapped.pData) {
      size_t row_bytes = static_cast<size_t>(g_rec_w) * 4;
      if (mapped.RowPitch == row_bytes) {
        std::fwrite(mapped.pData, 1, row_bytes * g_rec_h, g_rec_pipe);
      } else {
        const auto* src = static_cast<const uint8_t*>(mapped.pData);
        for (UINT y = 0; y < g_rec_h; ++y) {
          std::memcpy(g_rec_buf.data() + y * row_bytes, src + y * mapped.RowPitch, row_bytes);
        }
        std::fwrite(g_rec_buf.data(), 1, g_rec_buf.size(), g_rec_pipe);
      }
      ctx->Unmap(g_rec_staging, 0);
    }
  }

  ctx->Release();
  dev->Release();
  backbuf->Release();
}

} // namespace urn::gpu
