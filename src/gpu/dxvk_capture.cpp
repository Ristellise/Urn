#include "gpu/dxvk_capture.hpp"
#include "common/log.hpp"

#include <SDL3/SDL.h>
#include <cstring>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <d3d11_4.h>
#include <dxgi1_6.h>

namespace urn::gpu {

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
    std::vector<uint8_t> rgba(static_cast<size_t>(desc.Width) * desc.Height * 4);
    const auto* src_base = static_cast<const uint8_t*>(mapped.pData);
    for (UINT y = 0; y < desc.Height; ++y) {
      const uint8_t* srow = src_base + static_cast<size_t>(y) * mapped.RowPitch;
      uint8_t* drow = rgba.data() + static_cast<size_t>(y) * desc.Width * 4;
      for (UINT x = 0; x < desc.Width; ++x) {
        if (is_bgra) {
          drow[x * 4 + 0] = srow[x * 4 + 2];
          drow[x * 4 + 1] = srow[x * 4 + 1];
          drow[x * 4 + 2] = srow[x * 4 + 0];
        } else {
          drow[x * 4 + 0] = srow[x * 4 + 0];
          drow[x * 4 + 1] = srow[x * 4 + 1];
          drow[x * 4 + 2] = srow[x * 4 + 2];
        }
        drow[x * 4 + 3] = 255;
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

} // namespace urn::gpu
