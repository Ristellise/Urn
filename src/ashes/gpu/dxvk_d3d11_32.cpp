#include "ashes/gpu/wow32_d2d1_internal.hpp"
#include "ashes/gpu/dxvk_bridge.hpp"
#include "ashes/gpu/dxvk_capture.hpp"
#include "ashes/wm/wm_core.hpp"
#include "tools/tas_driver.hpp"
#include "common/log.hpp"
#include "common/perf_stats.hpp"

#include <SDL3/SDL.h>
#include <algorithm>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <mutex>
#include <unordered_map>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <d3d11_4.h>
#include <dxgi1_6.h>

namespace urn::win32::d2d32 {

namespace {

using FnCreateDXGIFactory1 = HRESULT (*)(REFIID, void**);
using FnD3D11CreateDevice  = HRESULT (*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
                                         const D3D_FEATURE_LEVEL*, UINT, UINT,
                                         ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

struct Dxvk11Lib32 {
  bool loaded = false;
  void* dxgi_so = nullptr;
  void* d3d11_so = nullptr;
  FnCreateDXGIFactory1 CreateDXGIFactory1 = nullptr;
  FnD3D11CreateDevice  D3D11CreateDevice = nullptr;
};

Dxvk11Lib32 g_dx11;
std::mutex  g_dx11_mtx;

bool ensure_dxvk11_loaded() {
  std::lock_guard<std::mutex> lk(g_dx11_mtx);
  if (g_dx11.loaded) return g_dx11.D3D11CreateDevice != nullptr;
  g_dx11.loaded = true;
  setenv("DXVK_WSI_DRIVER", "SDL3", 0);
  setenv("DXVK_LOG_PATH", "none", 0);

  namespace fs = std::filesystem;
  std::error_code ec;
  fs::path self_dir = fs::read_symlink("/proc/self/exe", ec).parent_path();
  std::vector<fs::path> dirs;
  if (const char* env_dir = std::getenv("URN_DXVK_DIR"); env_dir && env_dir[0]) dirs.emplace_back(env_dir);
  if (!self_dir.empty()) {
    dirs.push_back(self_dir / "lib");
    dirs.push_back(self_dir / "../lib");
    dirs.push_back(self_dir / "../out/dxvk-native/lib");
    dirs.push_back(self_dir);
  }
  dirs.push_back(fs::current_path(ec) / "out/dxvk-native/lib");
  for (const auto& d : dirs) {
    if (fs::exists(d / "libdxvk_d3d11.so", ec)) {
      g_dx11.dxgi_so  = dlopen((d / "libdxvk_dxgi.so").c_str(), RTLD_NOW | RTLD_GLOBAL);
      g_dx11.d3d11_so = dlopen((d / "libdxvk_d3d11.so").c_str(), RTLD_NOW | RTLD_GLOBAL);
      break;
    }
  }
  if (!g_dx11.d3d11_so) {
    g_dx11.dxgi_so  = dlopen("libdxvk_dxgi.so", RTLD_NOW | RTLD_GLOBAL);
    g_dx11.d3d11_so = dlopen("libdxvk_d3d11.so", RTLD_NOW | RTLD_GLOBAL);
  }
  if (g_dx11.dxgi_so)  g_dx11.CreateDXGIFactory1 = reinterpret_cast<FnCreateDXGIFactory1>(dlsym(g_dx11.dxgi_so, "CreateDXGIFactory1"));
  if (g_dx11.d3d11_so) g_dx11.D3D11CreateDevice  = reinterpret_cast<FnD3D11CreateDevice>(dlsym(g_dx11.d3d11_so, "D3D11CreateDevice"));
  return g_dx11.D3D11CreateDevice != nullptr;
}

struct Com11Proxy32 {
  uint32_t vtbl32 = 0;
  void*    real = nullptr;
  void*    map_real = nullptr;
  void*    map_low = nullptr;
  size_t   map_bytes = 0;
  bool     map_ro = false;
};

struct SubRes32 { uint32_t pSysMem, SysMemPitch, SysMemSlicePitch; };
struct Mapped32 { uint32_t pData, RowPitch, DepthPitch; };
struct InputElem32 {
  uint32_t SemanticName, SemanticIndex, Format, InputSlot, AlignedByteOffset, InputSlotClass, InstanceDataStepRate;
};
struct SwapChainDesc32 {
  DXGI_MODE_DESC BufferDesc;
  DXGI_SAMPLE_DESC SampleDesc;
  DXGI_USAGE BufferUsage;
  UINT BufferCount;
  uint32_t OutputWindow;
  BOOL Windowed;
  DXGI_SWAP_EFFECT SwapEffect;
  UINT Flags;
};
static_assert(sizeof(SwapChainDesc32) == 60);

uint32_t vtbl_dev32(), vtbl_ctx32(), vtbl_child32(), vtbl_buf32(), vtbl_tex1d32(), vtbl_tex2d32(), vtbl_tex3d32();
uint32_t vtbl_srv32(), vtbl_rtv32(), vtbl_dsv32(), vtbl_uav32();
uint32_t vtbl_blend32(), vtbl_dss32(), vtbl_rs32(), vtbl_ss32(), vtbl_query32(), vtbl_cl32();
uint32_t vtbl_dxgi_dev32(), vtbl_dxgi_adp32(), vtbl_dxgi_fac32(), vtbl_dxgi_sc32(), vtbl_dxgi_out32();

uint32_t vtbl_for_resource32(ID3D11Resource* r) {
  if (!r) return vtbl_tex2d32();
  D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
  r->GetType(&dim);
  switch (dim) {
    case D3D11_RESOURCE_DIMENSION_BUFFER:    return vtbl_buf32();
    case D3D11_RESOURCE_DIMENSION_TEXTURE1D: return vtbl_tex1d32();
    case D3D11_RESOURCE_DIMENSION_TEXTURE2D: return vtbl_tex2d32();
    case D3D11_RESOURCE_DIMENSION_TEXTURE3D: return vtbl_tex3d32();
    default: return vtbl_tex2d32();
  }
}

uint32_t wrap11(void* real, uint32_t vtbl) {
  if (!real) return 0;
  auto* px = static_cast<Com11Proxy32*>(low32_calloc(1, sizeof(Com11Proxy32)));
  px->vtbl32 = vtbl;
  px->real = real;
  return to32(px);
}

inline void* un11(uint32_t g) { return g ? static_cast<Com11Proxy32*>(p32(g))->real : nullptr; }

uint32_t vtbl_for_iid32(const uint32_t* g) {
  if (!g) return vtbl_child32();
  switch (g[0]) {
    case 0xdb6f6ddbu: case 0xa04bfb29u: return vtbl_dev32();
    case 0xc0bfa96cu: case 0xbb2c6faaU: return vtbl_ctx32();
    case 0x54ec77fau: case 0x77db970fu: case 0x05008617u: case 0x6007896cu: return vtbl_dxgi_dev32();
    case 0x2411e7e1u: case 0x29038f61u: case 0x0aa1ae0au: return vtbl_dxgi_adp32();
    case 0x7b7166ecu: case 0x770aae78u: case 0x50c83a1cu: return vtbl_dxgi_fac32();
    case 0x310d36a0u: case 0x790a45f7u: case 0xa8be2ac4u: return vtbl_dxgi_sc32();
    case 0xae02eedbu: return vtbl_dxgi_out32();
    case 0xf8fb5c27u: return vtbl_tex1d32();
    case 0x6f15aaf2u: return vtbl_tex2d32();
    case 0x037e866eu: return vtbl_tex3d32();
    case 0x48570b85u: return vtbl_buf32();
    case 0xdc8e63f3u: return vtbl_tex2d32(); // ID3D11Resource
    case 0xb0e06fe0u: return vtbl_srv32();
    case 0xdfdba067u: return vtbl_rtv32();
    case 0x9fdac92au: return vtbl_dsv32();
    case 0x28acf509u: return vtbl_uav32();
    case 0x75b68faau: return vtbl_blend32();
    case 0x03823efbu: return vtbl_dss32();
    case 0x9bb4ab81u: return vtbl_rs32();
    case 0xda6fea51u: return vtbl_ss32();
    case 0xd6c00747u: case 0xeb573d72u: return vtbl_query32();
    case 0xa24bc4d1u: return vtbl_cl32();
    default: return vtbl_child32();
  }
}

uint32_t c11_QI(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || !a[2]) return 0x80004003u;
  void* out = nullptr;
  HRESULT hr = static_cast<IUnknown*>(un11(a[0]))->QueryInterface(*static_cast<const IID*>(p32(a[1])), &out);
  *static_cast<uint32_t*>(p32(a[2])) = (hr >= 0 && out) ? wrap11(out, vtbl_for_iid32(static_cast<const uint32_t*>(p32(a[1])))) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t c11_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<IUnknown*>(un11(a[0]))->AddRef();
}
uint32_t c11_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<Com11Proxy32*>(p32(a[0]));
  ULONG r = static_cast<IUnknown*>(px->real)->Release();
  if (r == 0) {
    if (px->map_low) low32_free(px->map_low);
    low32_free(px);
  }
  return r;
}
uint32_t c11_Ok(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t c11_GetDevice(const uint32_t* a, cpu::Guest32Regs*) {
  ID3D11Device* d = nullptr;
  static_cast<ID3D11DeviceChild*>(un11(a[0]))->GetDevice(&d);
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = wrap11(d, vtbl_dev32());
  return 0;
}

// --- DXGI ---
uint32_t dxgi11_GetParent(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || !a[2]) return 0x80070057u;
  void* out = nullptr;
  HRESULT hr = static_cast<IDXGIObject*>(un11(a[0]))->GetParent(*static_cast<const IID*>(p32(a[1])), &out);
  *static_cast<uint32_t*>(p32(a[2])) = (hr >= 0 && out) ? wrap11(out, vtbl_for_iid32(static_cast<const uint32_t*>(p32(a[1])))) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t dxgi11_GetAdapter(const uint32_t* a, cpu::Guest32Regs*) {
  IDXGIAdapter* ad = nullptr;
  HRESULT hr = static_cast<IDXGIDevice*>(un11(a[0]))->GetAdapter(&ad);
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = (hr >= 0 && ad) ? wrap11(ad, vtbl_dxgi_adp32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t dxgi11_EnumOutputs(const uint32_t* a, cpu::Guest32Regs*) {
  IDXGIOutput* o = nullptr;
  HRESULT hr = static_cast<IDXGIAdapter*>(un11(a[0]))->EnumOutputs(a[1], &o);
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = (hr >= 0 && o) ? wrap11(o, vtbl_dxgi_out32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t dxgi11_AdpGetDesc(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0x80070057u;
  DXGI_ADAPTER_DESC hd{};
  HRESULT hr = static_cast<IDXGIAdapter*>(un11(a[0]))->GetDesc(&hd);
  if (hr >= 0) {
    auto* dst = static_cast<uint8_t*>(p32(a[1]));
    std::memset(dst, 0, 292);
    auto* wd = reinterpret_cast<char16_t*>(dst);
    for (int i = 0; i < 127 && hd.Description[i]; ++i) wd[i] = static_cast<char16_t>(hd.Description[i]);
    std::memcpy(dst + 256, &hd.VendorId, 36);
  }
  return static_cast<uint32_t>(hr);
}
uint32_t dxgi11_OutGetDesc(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0x80070057u;
  DXGI_OUTPUT_DESC hd{};
  HRESULT hr = static_cast<IDXGIOutput*>(un11(a[0]))->GetDesc(&hd);
  if (hr >= 0) {
    auto* dst = static_cast<uint8_t*>(p32(a[1]));
    std::memset(dst, 0, 92);
    auto* wd = reinterpret_cast<char16_t*>(dst);
    for (int i = 0; i < 31 && hd.DeviceName[i]; ++i) wd[i] = static_cast<char16_t>(hd.DeviceName[i]);
    std::memcpy(dst + 64, &hd.DesktopCoordinates, 24);
    uint32_t hmon = 0x10001u;
    std::memcpy(dst + 88, &hmon, 4);
  }
  return static_cast<uint32_t>(hr);
}
uint32_t dxgi11_OutGetModeList(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDXGIOutput*>(un11(a[0]))->GetDisplayModeList(
      static_cast<DXGI_FORMAT>(a[1]), a[2], static_cast<UINT*>(p32(a[3])), static_cast<DXGI_MODE_DESC*>(p32(a[4]))));
}
uint32_t dxgi11_OutFindClosest(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDXGIOutput*>(un11(a[0]))->FindClosestMatchingMode(
      static_cast<const DXGI_MODE_DESC*>(p32(a[1])), static_cast<DXGI_MODE_DESC*>(p32(a[2])), static_cast<IUnknown*>(un11(a[3]))));
}
uint32_t dxgi11_EnumAdapters(const uint32_t* a, cpu::Guest32Regs*) {
  IDXGIAdapter* ad = nullptr;
  HRESULT hr = static_cast<IDXGIFactory*>(un11(a[0]))->EnumAdapters(a[1], &ad);
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = (hr >= 0 && ad) ? wrap11(ad, vtbl_dxgi_adp32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t dxgi11_CreateSwapChain(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || !a[2] || !a[3]) return 0x80070057u;
  const auto* s32 = static_cast<const SwapChainDesc32*>(p32(a[2]));
  SDL_Window* sdl_win = wm::sdl_window_for_hwnd(s32->OutputWindow);
#ifndef __ANDROID__
  if (sdl_win && s32->Windowed && s32->BufferDesc.Width >= 160 && s32->BufferDesc.Height >= 120) {
    int cw = 0, ch = 0;
    SDL_GetWindowSize(sdl_win, &cw, &ch);
    if (cw < 160 || ch < 120) {
      SDL_SetWindowSize(sdl_win, static_cast<int>(s32->BufferDesc.Width), static_cast<int>(s32->BufferDesc.Height));
    }
  }
#endif
  DXGI_SWAP_CHAIN_DESC sd{};
  sd.BufferDesc = s32->BufferDesc;
  sd.SampleDesc = s32->SampleDesc;
  sd.BufferUsage = s32->BufferUsage;
  sd.BufferCount = s32->BufferCount;
  sd.OutputWindow = reinterpret_cast<HWND>(sdl_win);
  sd.Windowed = s32->Windowed;
  sd.SwapEffect = s32->SwapEffect;
  sd.Flags = s32->Flags;
  IDXGISwapChain* sc = nullptr;
  HRESULT hr = static_cast<IDXGIFactory*>(un11(a[0]))->CreateSwapChain(static_cast<IUnknown*>(un11(a[1])), &sd, &sc);
  if (hr >= 0 && sc && sd.BufferDesc.Width >= 160 && sd.BufferDesc.Height >= 120) {
    wm::notify_swapchain_size(static_cast<int32_t>(sd.BufferDesc.Width),
                              static_cast<int32_t>(sd.BufferDesc.Height));
  }
  *static_cast<uint32_t*>(p32(a[3])) = (hr >= 0 && sc) ? wrap11(sc, vtbl_dxgi_sc32()) : 0;
  URN_INFO("dxvk32", "CreateSwapChain(%ux%u) -> hr=0x%x sc=%p", sd.BufferDesc.Width, sd.BufferDesc.Height, static_cast<unsigned>(hr), static_cast<void*>(sc));
  return static_cast<uint32_t>(hr);
}
uint32_t dxgi11_ScPresent(const uint32_t* a, cpu::Guest32Regs*) {
  auto* sc = static_cast<IDXGISwapChain*>(un11(a[0]));
  static uint64_t s_frames = 0;
  ++s_frames;
  if (tas::is_active()) {
    auto cb = [](void* ctx, const char* path) { gpu::save_swapchain_png(ctx, path); };
    tas::on_frame_presented_sdl(s_frames, cb, sc);
  }
  uint64_t t0 = perf::on_present_begin();
  HRESULT hr = sc->Present(a[1], a[2]);
  uint64_t t1 = perf::on_present_begin();
  perf::on_present_end(t0, t1, t1, s_frames, 0);
  if (s_frames <= 5 || (s_frames % 60) == 0) {
    URN_INFO("dxvk32", "IDXGISwapChain::Present frame #%llu (hr=0x%x)", static_cast<unsigned long long>(s_frames), static_cast<unsigned>(hr));
  }
  return static_cast<uint32_t>(hr);
}
uint32_t dxgi11_ScGetBuffer(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2] || !a[3]) return 0x80070057u;
  void* out = nullptr;
  HRESULT hr = static_cast<IDXGISwapChain*>(un11(a[0]))->GetBuffer(a[1], *static_cast<const IID*>(p32(a[2])), &out);
  *static_cast<uint32_t*>(p32(a[3])) = (hr >= 0 && out) ? wrap11(out, vtbl_tex2d32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t dxgi11_ScGetDesc(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0x80070057u;
  DXGI_SWAP_CHAIN_DESC hd{};
  HRESULT hr = static_cast<IDXGISwapChain*>(un11(a[0]))->GetDesc(&hd);
  if (hr >= 0) {
    auto* d = static_cast<SwapChainDesc32*>(p32(a[1]));
    d->BufferDesc = hd.BufferDesc; d->SampleDesc = hd.SampleDesc;
    d->BufferUsage = hd.BufferUsage; d->BufferCount = hd.BufferCount;
    d->OutputWindow = wm::primary_hwnd(); d->Windowed = hd.Windowed;
    d->SwapEffect = hd.SwapEffect; d->Flags = hd.Flags;
  }
  return static_cast<uint32_t>(hr);
}
uint32_t dxgi11_ScResizeBuffers(const uint32_t* a, cpu::Guest32Regs*) {
  HRESULT hr = static_cast<IDXGISwapChain*>(un11(a[0]))->ResizeBuffers(a[1], a[2], a[3], static_cast<DXGI_FORMAT>(a[4]), a[5]);
  if (hr >= 0 && a[2] >= 160 && a[3] >= 120) {
    wm::notify_swapchain_size(static_cast<int32_t>(a[2]), static_cast<int32_t>(a[3]));
  }
  return static_cast<uint32_t>(hr);
}
uint32_t dxgi11_ScGetFullscreen(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0;
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = 0;
  return 0;
}

// --- ID3D11Device ---
std::vector<D3D11_SUBRESOURCE_DATA> convert_subres32(uint32_t ptr32, size_t count) {
  std::vector<D3D11_SUBRESOURCE_DATA> out(count);
  const auto* s = static_cast<const SubRes32*>(p32(ptr32));
  for (size_t i = 0; i < count; ++i) {
    out[i].pSysMem = p32(s[i].pSysMem);
    out[i].SysMemPitch = s[i].SysMemPitch;
    out[i].SysMemSlicePitch = s[i].SysMemSlicePitch;
  }
  return out;
}

uint32_t d11_CreateBuffer(const uint32_t* a, cpu::Guest32Regs*) {
  auto sr = a[2] ? convert_subres32(a[2], 1) : std::vector<D3D11_SUBRESOURCE_DATA>{};
  ID3D11Buffer* b = nullptr;
  HRESULT hr = static_cast<ID3D11Device*>(un11(a[0]))->CreateBuffer(
      static_cast<const D3D11_BUFFER_DESC*>(p32(a[1])), a[2] ? sr.data() : nullptr, a[3] ? &b : nullptr);
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = (hr >= 0 && b) ? wrap11(b, vtbl_buf32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d11_CreateTex2D(const uint32_t* a, cpu::Guest32Regs*) {
  const auto* td = static_cast<const D3D11_TEXTURE2D_DESC*>(p32(a[1]));
  size_t n = td ? std::max<size_t>(1, static_cast<size_t>(std::max(1u, td->MipLevels)) * std::max(1u, td->ArraySize)) : 1;
  auto sr = a[2] ? convert_subres32(a[2], n) : std::vector<D3D11_SUBRESOURCE_DATA>{};
  ID3D11Texture2D* t = nullptr;
  HRESULT hr = static_cast<ID3D11Device*>(un11(a[0]))->CreateTexture2D(td, a[2] ? sr.data() : nullptr, a[3] ? &t : nullptr);
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = (hr >= 0 && t) ? wrap11(t, vtbl_tex2d32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d11_CreateSRV(const uint32_t* a, cpu::Guest32Regs*) {
  ID3D11ShaderResourceView* v = nullptr;
  HRESULT hr = static_cast<ID3D11Device*>(un11(a[0]))->CreateShaderResourceView(
      static_cast<ID3D11Resource*>(un11(a[1])), static_cast<const D3D11_SHADER_RESOURCE_VIEW_DESC*>(p32(a[2])), a[3] ? &v : nullptr);
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = (hr >= 0 && v) ? wrap11(v, vtbl_srv32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d11_CreateRTV(const uint32_t* a, cpu::Guest32Regs*) {
  ID3D11RenderTargetView* v = nullptr;
  HRESULT hr = static_cast<ID3D11Device*>(un11(a[0]))->CreateRenderTargetView(
      static_cast<ID3D11Resource*>(un11(a[1])), static_cast<const D3D11_RENDER_TARGET_VIEW_DESC*>(p32(a[2])), a[3] ? &v : nullptr);
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = (hr >= 0 && v) ? wrap11(v, vtbl_rtv32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d11_CreateDSV(const uint32_t* a, cpu::Guest32Regs*) {
  ID3D11DepthStencilView* v = nullptr;
  HRESULT hr = static_cast<ID3D11Device*>(un11(a[0]))->CreateDepthStencilView(
      static_cast<ID3D11Resource*>(un11(a[1])), static_cast<const D3D11_DEPTH_STENCIL_VIEW_DESC*>(p32(a[2])), a[3] ? &v : nullptr);
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = (hr >= 0 && v) ? wrap11(v, vtbl_dsv32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d11_CreateIL(const uint32_t* a, cpu::Guest32Regs*) {
  std::vector<D3D11_INPUT_ELEMENT_DESC> elems(a[2]);
  const auto* e32 = static_cast<const InputElem32*>(p32(a[1]));
  for (uint32_t i = 0; i < a[2]; ++i) {
    elems[i] = {static_cast<LPCSTR>(p32(e32[i].SemanticName)), e32[i].SemanticIndex,
                static_cast<DXGI_FORMAT>(e32[i].Format), e32[i].InputSlot, e32[i].AlignedByteOffset,
                static_cast<D3D11_INPUT_CLASSIFICATION>(e32[i].InputSlotClass), e32[i].InstanceDataStepRate};
  }
  ID3D11InputLayout* il = nullptr;
  HRESULT hr = static_cast<ID3D11Device*>(un11(a[0]))->CreateInputLayout(
      elems.data(), a[2], p32(a[3]), a[4], a[5] ? &il : nullptr);
  if (a[5]) *static_cast<uint32_t*>(p32(a[5])) = (hr >= 0 && il) ? wrap11(il, vtbl_child32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d11_CreateVS(const uint32_t* a, cpu::Guest32Regs*) {
  ID3D11VertexShader* s = nullptr;
  HRESULT hr = static_cast<ID3D11Device*>(un11(a[0]))->CreateVertexShader(
      p32(a[1]), a[2], static_cast<ID3D11ClassLinkage*>(un11(a[3])), a[4] ? &s : nullptr);
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = (hr >= 0 && s) ? wrap11(s, vtbl_child32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d11_CreateGS(const uint32_t* a, cpu::Guest32Regs*) {
  ID3D11GeometryShader* s = nullptr;
  HRESULT hr = static_cast<ID3D11Device*>(un11(a[0]))->CreateGeometryShader(
      p32(a[1]), a[2], static_cast<ID3D11ClassLinkage*>(un11(a[3])), a[4] ? &s : nullptr);
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = (hr >= 0 && s) ? wrap11(s, vtbl_child32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d11_CreatePS(const uint32_t* a, cpu::Guest32Regs*) {
  ID3D11PixelShader* s = nullptr;
  HRESULT hr = static_cast<ID3D11Device*>(un11(a[0]))->CreatePixelShader(
      p32(a[1]), a[2], static_cast<ID3D11ClassLinkage*>(un11(a[3])), a[4] ? &s : nullptr);
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = (hr >= 0 && s) ? wrap11(s, vtbl_child32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d11_CreateCS(const uint32_t* a, cpu::Guest32Regs*) {
  ID3D11ComputeShader* s = nullptr;
  HRESULT hr = static_cast<ID3D11Device*>(un11(a[0]))->CreateComputeShader(
      p32(a[1]), a[2], static_cast<ID3D11ClassLinkage*>(un11(a[3])), a[4] ? &s : nullptr);
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = (hr >= 0 && s) ? wrap11(s, vtbl_child32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d11_CreateBlend(const uint32_t* a, cpu::Guest32Regs*) {
  ID3D11BlendState* s = nullptr;
  HRESULT hr = static_cast<ID3D11Device*>(un11(a[0]))->CreateBlendState(static_cast<const D3D11_BLEND_DESC*>(p32(a[1])), a[2] ? &s : nullptr);
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = (hr >= 0 && s) ? wrap11(s, vtbl_blend32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d11_CreateDSS(const uint32_t* a, cpu::Guest32Regs*) {
  ID3D11DepthStencilState* s = nullptr;
  HRESULT hr = static_cast<ID3D11Device*>(un11(a[0]))->CreateDepthStencilState(static_cast<const D3D11_DEPTH_STENCIL_DESC*>(p32(a[1])), a[2] ? &s : nullptr);
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = (hr >= 0 && s) ? wrap11(s, vtbl_dss32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d11_CreateRS(const uint32_t* a, cpu::Guest32Regs*) {
  ID3D11RasterizerState* s = nullptr;
  HRESULT hr = static_cast<ID3D11Device*>(un11(a[0]))->CreateRasterizerState(static_cast<const D3D11_RASTERIZER_DESC*>(p32(a[1])), a[2] ? &s : nullptr);
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = (hr >= 0 && s) ? wrap11(s, vtbl_rs32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d11_CreateSS(const uint32_t* a, cpu::Guest32Regs*) {
  ID3D11SamplerState* s = nullptr;
  HRESULT hr = static_cast<ID3D11Device*>(un11(a[0]))->CreateSamplerState(static_cast<const D3D11_SAMPLER_DESC*>(p32(a[1])), a[2] ? &s : nullptr);
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = (hr >= 0 && s) ? wrap11(s, vtbl_ss32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d11_CreateQuery(const uint32_t* a, cpu::Guest32Regs*) {
  ID3D11Query* q = nullptr;
  HRESULT hr = static_cast<ID3D11Device*>(un11(a[0]))->CreateQuery(static_cast<const D3D11_QUERY_DESC*>(p32(a[1])), a[2] ? &q : nullptr);
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = (hr >= 0 && q) ? wrap11(q, vtbl_query32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d11_CheckFormat(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<ID3D11Device*>(un11(a[0]))->CheckFormatSupport(static_cast<DXGI_FORMAT>(a[1]), static_cast<UINT*>(p32(a[2]))));
}
uint32_t d11_CheckMSAA(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<ID3D11Device*>(un11(a[0]))->CheckMultisampleQualityLevels(static_cast<DXGI_FORMAT>(a[1]), a[2], static_cast<UINT*>(p32(a[3]))));
}
uint32_t d11_CheckFeat(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<ID3D11Device*>(un11(a[0]))->CheckFeatureSupport(static_cast<D3D11_FEATURE>(a[1]), p32(a[2]), a[3]));
}
uint32_t d11_GetFL(const uint32_t* a, cpu::Guest32Regs*)    { return static_cast<uint32_t>(static_cast<ID3D11Device*>(un11(a[0]))->GetFeatureLevel()); }
uint32_t d11_GetFlags(const uint32_t* a, cpu::Guest32Regs*) { return static_cast<ID3D11Device*>(un11(a[0]))->GetCreationFlags(); }
uint32_t d11_GetRem(const uint32_t* a, cpu::Guest32Regs*)   { return static_cast<uint32_t>(static_cast<ID3D11Device*>(un11(a[0]))->GetDeviceRemovedReason()); }
uint32_t d11_GetImmCtx(const uint32_t* a, cpu::Guest32Regs*) {
  ID3D11DeviceContext* c = nullptr;
  static_cast<ID3D11Device*>(un11(a[0]))->GetImmediateContext(&c);
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = wrap11(c, vtbl_ctx32());
  return 0;
}

// --- ID3D11DeviceContext ---
template <typename T, void (STDMETHODCALLTYPE ID3D11DeviceContext::*Fn)(UINT, UINT, T* const*)>
uint32_t ctx_SetArr(const uint32_t* a, cpu::Guest32Regs*) {
  T* arr[128]{};
  uint32_t n = std::min<uint32_t>(a[2], 128);
  const auto* src = static_cast<const uint32_t*>(p32(a[3]));
  if (src) for (uint32_t i = 0; i < n; ++i) arr[i] = static_cast<T*>(un11(src[i]));
  (static_cast<ID3D11DeviceContext*>(un11(a[0]))->*Fn)(a[1], n, arr);
  return 0;
}
template <typename T, void (STDMETHODCALLTYPE ID3D11DeviceContext::*Fn)(T*, ID3D11ClassInstance* const*, UINT)>
uint32_t ctx_SetShader(const uint32_t* a, cpu::Guest32Regs*) {
  (static_cast<ID3D11DeviceContext*>(un11(a[0]))->*Fn)(static_cast<T*>(un11(a[1])), nullptr, 0);
  return 0;
}
uint32_t ctx_DrawIndexed(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<ID3D11DeviceContext*>(un11(a[0]))->DrawIndexed(a[1], a[2], static_cast<INT>(a[3])); return 0;
}
uint32_t ctx_Draw(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<ID3D11DeviceContext*>(un11(a[0]))->Draw(a[1], a[2]); return 0;
}
uint32_t ctx_Map(const uint32_t* a, cpu::Guest32Regs*) {
  auto* rpx = static_cast<Com11Proxy32*>(p32(a[1]));
  auto* res = static_cast<ID3D11Resource*>(rpx->real);
  D3D11_MAPPED_SUBRESOURCE mr{};
  HRESULT hr = static_cast<ID3D11DeviceContext*>(un11(a[0]))->Map(res, a[2], static_cast<D3D11_MAP>(a[3]), a[4], &mr);
  if (hr >= 0 && a[5]) {
    auto* out = static_cast<Mapped32*>(p32(a[5]));
    out->RowPitch = mr.RowPitch; out->DepthPitch = mr.DepthPitch;
    if (is_low32_ptr(mr.pData)) {
      out->pData = to32(mr.pData); rpx->map_low = nullptr;
    } else {
      D3D11_RESOURCE_DIMENSION dim{};
      res->GetType(&dim);
      size_t sz = mr.RowPitch ? mr.RowPitch : 65536;
      if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
        D3D11_BUFFER_DESC bd{}; static_cast<ID3D11Buffer*>(res)->GetDesc(&bd); sz = bd.ByteWidth;
      } else if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
        D3D11_TEXTURE2D_DESC td{}; static_cast<ID3D11Texture2D*>(res)->GetDesc(&td);
        uint32_t rows = std::max(1u, td.Height >> (a[2] % std::max(1u, td.MipLevels)));
        if (td.Format >= 70 && td.Format <= 84) rows = (rows + 3u) / 4u;
        sz = static_cast<size_t>(mr.RowPitch) * rows;
      }
      if (rpx->map_low) low32_free(rpx->map_low);
      void* low = low32_malloc(std::max<size_t>(16, sz));
      if (low && a[3] != D3D11_MAP_WRITE_DISCARD) std::memcpy(low, mr.pData, sz);
      rpx->map_real = mr.pData; rpx->map_low = low; rpx->map_bytes = sz; rpx->map_ro = (a[3] == D3D11_MAP_READ);
      out->pData = to32(low);
    }
  }
  return static_cast<uint32_t>(hr);
}
uint32_t ctx_Unmap(const uint32_t* a, cpu::Guest32Regs*) {
  auto* rpx = static_cast<Com11Proxy32*>(p32(a[1]));
  if (rpx->map_low) {
    if (!rpx->map_ro && rpx->map_real && rpx->map_bytes) std::memcpy(rpx->map_real, rpx->map_low, rpx->map_bytes);
    low32_free(rpx->map_low);
    rpx->map_low = rpx->map_real = nullptr; rpx->map_bytes = 0;
  }
  static_cast<ID3D11DeviceContext*>(un11(a[0]))->Unmap(static_cast<ID3D11Resource*>(rpx->real), a[2]);
  return 0;
}
uint32_t ctx_IASetIL(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<ID3D11DeviceContext*>(un11(a[0]))->IASetInputLayout(static_cast<ID3D11InputLayout*>(un11(a[1]))); return 0;
}
uint32_t ctx_IASetVB(const uint32_t* a, cpu::Guest32Regs*) {
  ID3D11Buffer* bufs[32]{};
  uint32_t n = std::min<uint32_t>(a[2], 32);
  const auto* src = static_cast<const uint32_t*>(p32(a[3]));
  if (src) for (uint32_t i = 0; i < n; ++i) bufs[i] = static_cast<ID3D11Buffer*>(un11(src[i]));
  static_cast<ID3D11DeviceContext*>(un11(a[0]))->IASetVertexBuffers(a[1], n, bufs, static_cast<const UINT*>(p32(a[4])), static_cast<const UINT*>(p32(a[5])));
  return 0;
}
uint32_t ctx_IASetIB(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<ID3D11DeviceContext*>(un11(a[0]))->IASetIndexBuffer(static_cast<ID3D11Buffer*>(un11(a[1])), static_cast<DXGI_FORMAT>(a[2]), a[3]); return 0;
}
uint32_t ctx_DrawIdxInst(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<ID3D11DeviceContext*>(un11(a[0]))->DrawIndexedInstanced(a[1], a[2], a[3], static_cast<INT>(a[4]), a[5]); return 0;
}
uint32_t ctx_DrawInst(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<ID3D11DeviceContext*>(un11(a[0]))->DrawInstanced(a[1], a[2], a[3], a[4]); return 0;
}
uint32_t ctx_IASetTopo(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<ID3D11DeviceContext*>(un11(a[0]))->IASetPrimitiveTopology(static_cast<D3D11_PRIMITIVE_TOPOLOGY>(a[1])); return 0;
}
uint32_t ctx_OMSetRTV(const uint32_t* a, cpu::Guest32Regs*) {
  ID3D11RenderTargetView* rtvs[8]{};
  uint32_t n = std::min<uint32_t>(a[1], 8);
  const auto* src = static_cast<const uint32_t*>(p32(a[2]));
  if (src) for (uint32_t i = 0; i < n; ++i) rtvs[i] = static_cast<ID3D11RenderTargetView*>(un11(src[i]));
  static_cast<ID3D11DeviceContext*>(un11(a[0]))->OMSetRenderTargets(n, rtvs, static_cast<ID3D11DepthStencilView*>(un11(a[3])));
  return 0;
}
uint32_t ctx_OMSetBlend(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<ID3D11DeviceContext*>(un11(a[0]))->OMSetBlendState(static_cast<ID3D11BlendState*>(un11(a[1])), static_cast<const FLOAT*>(p32(a[2])), a[3]);
  return 0;
}
uint32_t ctx_OMSetDSS(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<ID3D11DeviceContext*>(un11(a[0]))->OMSetDepthStencilState(static_cast<ID3D11DepthStencilState*>(un11(a[1])), a[2]);
  return 0;
}
uint32_t ctx_RSSetState(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<ID3D11DeviceContext*>(un11(a[0]))->RSSetState(static_cast<ID3D11RasterizerState*>(un11(a[1]))); return 0;
}
uint32_t ctx_RSSetVP(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<ID3D11DeviceContext*>(un11(a[0]))->RSSetViewports(a[1], static_cast<const D3D11_VIEWPORT*>(p32(a[2]))); return 0;
}
uint32_t ctx_ZeroPtrOut(const uint32_t* a, int idx, int count_idx) {
  if (a[idx]) {
    uint32_t n = (count_idx >= 0) ? std::min<uint32_t>(a[count_idx], 32) : 1u;
    std::memset(p32(a[idx]), 0, n * 4);
  }
  return 0;
}
uint32_t ctx_GetArr4(const uint32_t* a, cpu::Guest32Regs*)    { return ctx_ZeroPtrOut(a, 3, 2); }
uint32_t ctx_GetShader4(const uint32_t* a, cpu::Guest32Regs*) { if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0; if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = 0; return 0; }
uint32_t ctx_Get1Out2(const uint32_t* a, cpu::Guest32Regs*)   { return ctx_ZeroPtrOut(a, 1, -1); }
uint32_t ctx_SOSetTargets(const uint32_t* a, cpu::Guest32Regs*) {
  ID3D11Buffer* bufs[4]{};
  uint32_t n = std::min<uint32_t>(a[1], 4);
  const auto* src = static_cast<const uint32_t*>(p32(a[2]));
  if (src) for (uint32_t i = 0; i < n; ++i) bufs[i] = static_cast<ID3D11Buffer*>(un11(src[i]));
  static_cast<ID3D11DeviceContext*>(un11(a[0]))->SOSetTargets(n, bufs, static_cast<const UINT*>(p32(a[3])));
  return 0;
}
uint32_t ctx_RSSetScissor(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<ID3D11DeviceContext*>(un11(a[0]))->RSSetScissorRects(a[1], static_cast<const D3D11_RECT*>(p32(a[2]))); return 0;
}
uint32_t ctx_CopySub(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<ID3D11DeviceContext*>(un11(a[0]))->CopySubresourceRegion(
      static_cast<ID3D11Resource*>(un11(a[1])), a[2], a[3], a[4], a[5],
      static_cast<ID3D11Resource*>(un11(a[6])), a[7], static_cast<const D3D11_BOX*>(p32(a[8])));
  return 0;
}
uint32_t ctx_CopyRes(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<ID3D11DeviceContext*>(un11(a[0]))->CopyResource(static_cast<ID3D11Resource*>(un11(a[1])), static_cast<ID3D11Resource*>(un11(a[2])));
  return 0;
}
uint32_t ctx_UpdateSub(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<ID3D11DeviceContext*>(un11(a[0]))->UpdateSubresource(
      static_cast<ID3D11Resource*>(un11(a[1])), a[2], static_cast<const D3D11_BOX*>(p32(a[3])), p32(a[4]), a[5], a[6]);
  return 0;
}
uint32_t ctx_ClearRTV(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<ID3D11DeviceContext*>(un11(a[0]))->ClearRenderTargetView(static_cast<ID3D11RenderTargetView*>(un11(a[1])), static_cast<const FLOAT*>(p32(a[2])));
  return 0;
}
uint32_t ctx_ClearDSV(const uint32_t* a, cpu::Guest32Regs*) {
  float d = bits_to_f32(a[3]);
  static_cast<ID3D11DeviceContext*>(un11(a[0]))->ClearDepthStencilView(static_cast<ID3D11DepthStencilView*>(un11(a[1])), a[2], d, static_cast<UINT8>(a[4]));
  return 0;
}
uint32_t ctx_GenMips(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<ID3D11DeviceContext*>(un11(a[0]))->GenerateMips(static_cast<ID3D11ShaderResourceView*>(un11(a[1]))); return 0;
}
uint32_t d11_CreateDeferredCtx(const uint32_t* a, cpu::Guest32Regs*) {
  ID3D11DeviceContext* out = nullptr;
  HRESULT hr = static_cast<ID3D11Device*>(un11(a[0]))->CreateDeferredContext(a[1], a[2] ? &out : nullptr);
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = (hr >= 0 && out) ? wrap11(out, vtbl_ctx32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d11_CreateTex1D(const uint32_t* a, cpu::Guest32Regs*) {
  std::vector<D3D11_SUBRESOURCE_DATA> init;
  const D3D11_SUBRESOURCE_DATA* pinit = nullptr;
  const auto* desc = static_cast<const D3D11_TEXTURE1D_DESC*>(p32(a[1]));
  if (a[2] && desc) {
    uint32_t n = std::max(1u, desc->MipLevels ? desc->MipLevels : 1u) * std::max(1u, desc->ArraySize);
    init.resize(n);
    const auto* s32 = static_cast<const uint32_t*>(p32(a[2]));
    for (uint32_t i = 0; i < n; ++i) { init[i].pSysMem = p32(s32[i * 3]); init[i].SysMemPitch = s32[i * 3 + 1]; init[i].SysMemSlicePitch = s32[i * 3 + 2]; }
    pinit = init.data();
  }
  ID3D11Texture1D* out = nullptr;
  HRESULT hr = static_cast<ID3D11Device*>(un11(a[0]))->CreateTexture1D(desc, pinit, a[3] ? &out : nullptr);
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = (hr >= 0 && out) ? wrap11(out, vtbl_tex1d32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d11_CreateTex3D(const uint32_t* a, cpu::Guest32Regs*) {
  std::vector<D3D11_SUBRESOURCE_DATA> init;
  const D3D11_SUBRESOURCE_DATA* pinit = nullptr;
  const auto* desc = static_cast<const D3D11_TEXTURE3D_DESC*>(p32(a[1]));
  if (a[2] && desc) {
    uint32_t n = std::max(1u, desc->MipLevels ? desc->MipLevels : 1u);
    init.resize(n);
    const auto* s32 = static_cast<const uint32_t*>(p32(a[2]));
    for (uint32_t i = 0; i < n; ++i) { init[i].pSysMem = p32(s32[i * 3]); init[i].SysMemPitch = s32[i * 3 + 1]; init[i].SysMemSlicePitch = s32[i * 3 + 2]; }
    pinit = init.data();
  }
  ID3D11Texture3D* out = nullptr;
  HRESULT hr = static_cast<ID3D11Device*>(un11(a[0]))->CreateTexture3D(desc, pinit, a[3] ? &out : nullptr);
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = (hr >= 0 && out) ? wrap11(out, vtbl_tex3d32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d11_CreateUAV(const uint32_t* a, cpu::Guest32Regs*) {
  ID3D11UnorderedAccessView* out = nullptr;
  HRESULT hr = static_cast<ID3D11Device*>(un11(a[0]))->CreateUnorderedAccessView(
      static_cast<ID3D11Resource*>(un11(a[1])),
      static_cast<const D3D11_UNORDERED_ACCESS_VIEW_DESC*>(p32(a[2])), a[3] ? &out : nullptr);
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = (hr >= 0 && out) ? wrap11(out, vtbl_uav32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d11_CreateHS(const uint32_t* a, cpu::Guest32Regs*) {
  ID3D11HullShader* out = nullptr;
  HRESULT hr = static_cast<ID3D11Device*>(un11(a[0]))->CreateHullShader(p32(a[1]), a[2], static_cast<ID3D11ClassLinkage*>(un11(a[3])), a[4] ? &out : nullptr);
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = (hr >= 0 && out) ? wrap11(out, vtbl_child32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d11_CreateDS(const uint32_t* a, cpu::Guest32Regs*) {
  ID3D11DomainShader* out = nullptr;
  HRESULT hr = static_cast<ID3D11Device*>(un11(a[0]))->CreateDomainShader(p32(a[1]), a[2], static_cast<ID3D11ClassLinkage*>(un11(a[3])), a[4] ? &out : nullptr);
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = (hr >= 0 && out) ? wrap11(out, vtbl_child32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d11_CreatePred(const uint32_t* a, cpu::Guest32Regs*) {
  ID3D11Predicate* out = nullptr;
  HRESULT hr = static_cast<ID3D11Device*>(un11(a[0]))->CreatePredicate(static_cast<const D3D11_QUERY_DESC*>(p32(a[1])), a[2] ? &out : nullptr);
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = (hr >= 0 && out) ? wrap11(out, vtbl_query32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t ctx_ExecCL(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<ID3D11DeviceContext*>(un11(a[0]))->ExecuteCommandList(
      static_cast<ID3D11CommandList*>(un11(a[1])), static_cast<BOOL>(a[2]));
  return 0;
}
uint32_t ctx_GetType(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<ID3D11DeviceContext*>(un11(a[0]))->GetType());
}
uint32_t ctx_GetCtxFlags(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<ID3D11DeviceContext*>(un11(a[0]))->GetContextFlags();
}
uint32_t ctx_FinishCL(const uint32_t* a, cpu::Guest32Regs*) {
  ID3D11CommandList* cl = nullptr;
  HRESULT hr = static_cast<ID3D11DeviceContext*>(un11(a[0]))->FinishCommandList(static_cast<BOOL>(a[1]), a[2] ? &cl : nullptr);
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = (hr >= 0 && cl) ? wrap11(cl, vtbl_cl32()) : 0;
  return static_cast<uint32_t>(hr);
}

uint32_t ctx_ClearState(const uint32_t* a, cpu::Guest32Regs*) { static_cast<ID3D11DeviceContext*>(un11(a[0]))->ClearState(); return 0; }
uint32_t ctx_Flush(const uint32_t* a, cpu::Guest32Regs*)      { static_cast<ID3D11DeviceContext*>(un11(a[0]))->Flush(); return 0; }

// ID3D11Resource methods (slots 7..9) + typed GetDesc (slot 10)
uint32_t res11_GetType(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) static_cast<ID3D11Resource*>(un11(a[0]))->GetType(static_cast<D3D11_RESOURCE_DIMENSION*>(p32(a[1])));
  return 0;
}
uint32_t res11_SetEvict(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<ID3D11Resource*>(un11(a[0]))->SetEvictionPriority(a[1]);
  return 0;
}
uint32_t res11_GetEvict(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<ID3D11Resource*>(un11(a[0]))->GetEvictionPriority();
}
uint32_t tex1d11_GetDesc(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) static_cast<ID3D11Texture1D*>(un11(a[0]))->GetDesc(static_cast<D3D11_TEXTURE1D_DESC*>(p32(a[1])));
  return 0;
}
uint32_t tex2d11_GetDesc(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) static_cast<ID3D11Texture2D*>(un11(a[0]))->GetDesc(static_cast<D3D11_TEXTURE2D_DESC*>(p32(a[1])));
  return 0;
}
uint32_t tex3d11_GetDesc(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) static_cast<ID3D11Texture3D*>(un11(a[0]))->GetDesc(static_cast<D3D11_TEXTURE3D_DESC*>(p32(a[1])));
  return 0;
}
uint32_t buf11_GetDesc(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) static_cast<ID3D11Buffer*>(un11(a[0]))->GetDesc(static_cast<D3D11_BUFFER_DESC*>(p32(a[1])));
  return 0;
}

// ID3D11View::GetResource (slot 7) + typed GetDesc (slot 8)
uint32_t view11_GetResource(const uint32_t* a, cpu::Guest32Regs*) {
  ID3D11Resource* r = nullptr;
  static_cast<ID3D11View*>(un11(a[0]))->GetResource(&r);
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = r ? wrap11(r, vtbl_for_resource32(r)) : 0;
  return 0;
}
uint32_t srv11_GetDesc(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) static_cast<ID3D11ShaderResourceView*>(un11(a[0]))->GetDesc(static_cast<D3D11_SHADER_RESOURCE_VIEW_DESC*>(p32(a[1])));
  return 0;
}
uint32_t rtv11_GetDesc(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) static_cast<ID3D11RenderTargetView*>(un11(a[0]))->GetDesc(static_cast<D3D11_RENDER_TARGET_VIEW_DESC*>(p32(a[1])));
  return 0;
}
uint32_t dsv11_GetDesc(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) static_cast<ID3D11DepthStencilView*>(un11(a[0]))->GetDesc(static_cast<D3D11_DEPTH_STENCIL_VIEW_DESC*>(p32(a[1])));
  return 0;
}
uint32_t uav11_GetDesc(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) static_cast<ID3D11UnorderedAccessView*>(un11(a[0]))->GetDesc(static_cast<D3D11_UNORDERED_ACCESS_VIEW_DESC*>(p32(a[1])));
  return 0;
}

// State / Query / CommandList slot 7..8
uint32_t blend11_GetDesc(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) static_cast<ID3D11BlendState*>(un11(a[0]))->GetDesc(static_cast<D3D11_BLEND_DESC*>(p32(a[1])));
  return 0;
}
uint32_t dss11_GetDesc(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) static_cast<ID3D11DepthStencilState*>(un11(a[0]))->GetDesc(static_cast<D3D11_DEPTH_STENCIL_DESC*>(p32(a[1])));
  return 0;
}
uint32_t rs11_GetDesc(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) static_cast<ID3D11RasterizerState*>(un11(a[0]))->GetDesc(static_cast<D3D11_RASTERIZER_DESC*>(p32(a[1])));
  return 0;
}
uint32_t ss11_GetDesc(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) static_cast<ID3D11SamplerState*>(un11(a[0]))->GetDesc(static_cast<D3D11_SAMPLER_DESC*>(p32(a[1])));
  return 0;
}
uint32_t query11_GetDataSize(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<ID3D11Asynchronous*>(un11(a[0]))->GetDataSize();
}
uint32_t query11_GetDesc(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) static_cast<ID3D11Query*>(un11(a[0]))->GetDesc(static_cast<D3D11_QUERY_DESC*>(p32(a[1])));
  return 0;
}
uint32_t cl11_GetCtxFlags(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<ID3D11CommandList*>(un11(a[0]))->GetContextFlags();
}

uint32_t vtbl_child32() {
  static uint32_t v = build_com_vtbl32("d3d11.dll", "dx11child", 12, {
    {0,{3,c11_QI}}, {1,{1,c11_AddRef}}, {2,{1,c11_Release}}, {3,{2,c11_GetDevice}},
    {4,{4,c11_Ok}}, {5,{4,c11_Ok}}, {6,{3,c11_Ok}},
  });
  return v;
}
uint32_t vtbl_buf32() {
  static uint32_t v = build_com_vtbl32("d3d11.dll", "dx11buf", 12, {
    {0,{3,c11_QI}}, {1,{1,c11_AddRef}}, {2,{1,c11_Release}}, {3,{2,c11_GetDevice}},
    {4,{4,c11_Ok}}, {5,{4,c11_Ok}}, {6,{3,c11_Ok}},
    {7,{2,res11_GetType}}, {8,{2,res11_SetEvict}}, {9,{1,res11_GetEvict}}, {10,{2,buf11_GetDesc}},
  });
  return v;
}
uint32_t vtbl_tex1d32() {
  static uint32_t v = build_com_vtbl32("d3d11.dll", "dx11tex1d", 12, {
    {0,{3,c11_QI}}, {1,{1,c11_AddRef}}, {2,{1,c11_Release}}, {3,{2,c11_GetDevice}},
    {4,{4,c11_Ok}}, {5,{4,c11_Ok}}, {6,{3,c11_Ok}},
    {7,{2,res11_GetType}}, {8,{2,res11_SetEvict}}, {9,{1,res11_GetEvict}}, {10,{2,tex1d11_GetDesc}},
  });
  return v;
}
uint32_t vtbl_tex2d32() {
  static uint32_t v = build_com_vtbl32("d3d11.dll", "dx11tex2d", 12, {
    {0,{3,c11_QI}}, {1,{1,c11_AddRef}}, {2,{1,c11_Release}}, {3,{2,c11_GetDevice}},
    {4,{4,c11_Ok}}, {5,{4,c11_Ok}}, {6,{3,c11_Ok}},
    {7,{2,res11_GetType}}, {8,{2,res11_SetEvict}}, {9,{1,res11_GetEvict}}, {10,{2,tex2d11_GetDesc}},
  });
  return v;
}
uint32_t vtbl_tex3d32() {
  static uint32_t v = build_com_vtbl32("d3d11.dll", "dx11tex3d", 12, {
    {0,{3,c11_QI}}, {1,{1,c11_AddRef}}, {2,{1,c11_Release}}, {3,{2,c11_GetDevice}},
    {4,{4,c11_Ok}}, {5,{4,c11_Ok}}, {6,{3,c11_Ok}},
    {7,{2,res11_GetType}}, {8,{2,res11_SetEvict}}, {9,{1,res11_GetEvict}}, {10,{2,tex3d11_GetDesc}},
  });
  return v;
}
uint32_t vtbl_srv32() {
  static uint32_t v = build_com_vtbl32("d3d11.dll", "dx11srv", 9, {
    {0,{3,c11_QI}}, {1,{1,c11_AddRef}}, {2,{1,c11_Release}}, {3,{2,c11_GetDevice}},
    {4,{4,c11_Ok}}, {5,{4,c11_Ok}}, {6,{3,c11_Ok}}, {7,{2,view11_GetResource}}, {8,{2,srv11_GetDesc}},
  });
  return v;
}
uint32_t vtbl_rtv32() {
  static uint32_t v = build_com_vtbl32("d3d11.dll", "dx11rtv", 9, {
    {0,{3,c11_QI}}, {1,{1,c11_AddRef}}, {2,{1,c11_Release}}, {3,{2,c11_GetDevice}},
    {4,{4,c11_Ok}}, {5,{4,c11_Ok}}, {6,{3,c11_Ok}}, {7,{2,view11_GetResource}}, {8,{2,rtv11_GetDesc}},
  });
  return v;
}
uint32_t vtbl_dsv32() {
  static uint32_t v = build_com_vtbl32("d3d11.dll", "dx11dsv", 9, {
    {0,{3,c11_QI}}, {1,{1,c11_AddRef}}, {2,{1,c11_Release}}, {3,{2,c11_GetDevice}},
    {4,{4,c11_Ok}}, {5,{4,c11_Ok}}, {6,{3,c11_Ok}}, {7,{2,view11_GetResource}}, {8,{2,dsv11_GetDesc}},
  });
  return v;
}
uint32_t vtbl_uav32() {
  static uint32_t v = build_com_vtbl32("d3d11.dll", "dx11uav", 9, {
    {0,{3,c11_QI}}, {1,{1,c11_AddRef}}, {2,{1,c11_Release}}, {3,{2,c11_GetDevice}},
    {4,{4,c11_Ok}}, {5,{4,c11_Ok}}, {6,{3,c11_Ok}}, {7,{2,view11_GetResource}}, {8,{2,uav11_GetDesc}},
  });
  return v;
}
uint32_t vtbl_blend32() {
  static uint32_t v = build_com_vtbl32("d3d11.dll", "dx11blend", 8, {
    {0,{3,c11_QI}}, {1,{1,c11_AddRef}}, {2,{1,c11_Release}}, {3,{2,c11_GetDevice}},
    {4,{4,c11_Ok}}, {5,{4,c11_Ok}}, {6,{3,c11_Ok}}, {7,{2,blend11_GetDesc}},
  });
  return v;
}
uint32_t vtbl_dss32() {
  static uint32_t v = build_com_vtbl32("d3d11.dll", "dx11dss", 8, {
    {0,{3,c11_QI}}, {1,{1,c11_AddRef}}, {2,{1,c11_Release}}, {3,{2,c11_GetDevice}},
    {4,{4,c11_Ok}}, {5,{4,c11_Ok}}, {6,{3,c11_Ok}}, {7,{2,dss11_GetDesc}},
  });
  return v;
}
uint32_t vtbl_rs32() {
  static uint32_t v = build_com_vtbl32("d3d11.dll", "dx11rs", 8, {
    {0,{3,c11_QI}}, {1,{1,c11_AddRef}}, {2,{1,c11_Release}}, {3,{2,c11_GetDevice}},
    {4,{4,c11_Ok}}, {5,{4,c11_Ok}}, {6,{3,c11_Ok}}, {7,{2,rs11_GetDesc}},
  });
  return v;
}
uint32_t vtbl_ss32() {
  static uint32_t v = build_com_vtbl32("d3d11.dll", "dx11ss", 8, {
    {0,{3,c11_QI}}, {1,{1,c11_AddRef}}, {2,{1,c11_Release}}, {3,{2,c11_GetDevice}},
    {4,{4,c11_Ok}}, {5,{4,c11_Ok}}, {6,{3,c11_Ok}}, {7,{2,ss11_GetDesc}},
  });
  return v;
}
uint32_t vtbl_query32() {
  static uint32_t v = build_com_vtbl32("d3d11.dll", "dx11qry", 9, {
    {0,{3,c11_QI}}, {1,{1,c11_AddRef}}, {2,{1,c11_Release}}, {3,{2,c11_GetDevice}},
    {4,{4,c11_Ok}}, {5,{4,c11_Ok}}, {6,{3,c11_Ok}}, {7,{1,query11_GetDataSize}}, {8,{2,query11_GetDesc}},
  });
  return v;
}
uint32_t vtbl_cl32() {
  static uint32_t v = build_com_vtbl32("d3d11.dll", "dx11cl", 8, {
    {0,{3,c11_QI}}, {1,{1,c11_AddRef}}, {2,{1,c11_Release}}, {3,{2,c11_GetDevice}},
    {4,{4,c11_Ok}}, {5,{4,c11_Ok}}, {6,{3,c11_Ok}}, {7,{1,cl11_GetCtxFlags}},
  });
  return v;
}
uint32_t vtbl_dxgi_dev32() {
  static uint32_t v = build_com_vtbl32("dxgi.dll", "dx11gdev", 16, {
    {0,{3,c11_QI}}, {1,{1,c11_AddRef}}, {2,{1,c11_Release}}, {6,{3,dxgi11_GetParent}},
    {7,{2,dxgi11_GetAdapter}}, {12,{2,c11_Ok}}, {13,{2,c11_Ok}},
  });
  return v;
}
uint32_t vtbl_dxgi_adp32() {
  static uint32_t v = build_com_vtbl32("dxgi.dll", "dx11gadp", 14, {
    {0,{3,c11_QI}}, {1,{1,c11_AddRef}}, {2,{1,c11_Release}}, {6,{3,dxgi11_GetParent}},
    {7,{3,dxgi11_EnumOutputs}}, {8,{2,dxgi11_AdpGetDesc}}, {10,{2,dxgi11_AdpGetDesc}},
  });
  return v;
}
uint32_t dxgi11_OutWaitForVBlank(const uint32_t*, cpu::Guest32Regs*) {
  if (!tas::is_active()) gpu::wait_for_vblank_tick();
  return 0;
}
uint32_t vtbl_dxgi_out32() {
  static uint32_t v = build_com_vtbl32("dxgi.dll", "dx11gout", 19, {
    {0,{3,c11_QI}}, {1,{1,c11_AddRef}}, {2,{1,c11_Release}},
    {3,{4,c11_Ok}}, {4,{3,c11_Ok}}, {5,{4,c11_Ok}}, {6,{3,dxgi11_GetParent}},
    {7,{2,dxgi11_OutGetDesc}}, {8,{5,dxgi11_OutGetModeList}}, {9,{4,dxgi11_OutFindClosest}},
    {10,{1,dxgi11_OutWaitForVBlank}}, {11,{3,c11_Ok}}, {12,{1,c11_Ok}}, {18,{2,c11_Ok}},
  });
  return v;
}
uint32_t vtbl_dxgi_fac32() {
  static uint32_t v = build_com_vtbl32("dxgi.dll", "dx11gfac", 20, {
    {0,{3,c11_QI}}, {1,{1,c11_AddRef}}, {2,{1,c11_Release}}, {6,{3,dxgi11_GetParent}},
    {7,{3,dxgi11_EnumAdapters}}, {8,{3,c11_Ok}}, {9,{2,c11_Ok}}, {10,{4,dxgi11_CreateSwapChain}},
    {12,{3,dxgi11_EnumAdapters}},
  });
  return v;
}
uint32_t vtbl_dxgi_sc32() {
  static uint32_t v = build_com_vtbl32("dxgi.dll", "dx11gsc", 24, {
    {0,{3,c11_QI}}, {1,{1,c11_AddRef}}, {2,{1,c11_Release}}, {6,{3,dxgi11_GetParent}},
    {8,{3,dxgi11_ScPresent}}, {9,{4,dxgi11_ScGetBuffer}}, {10,{3,c11_Ok}},
    {11,{3,dxgi11_ScGetFullscreen}}, {12,{2,dxgi11_ScGetDesc}}, {13,{6,dxgi11_ScResizeBuffers}},
    {14,{2,c11_Ok}}, {15,{2,dxgi11_EnumOutputs}},
  });
  return v;
}
uint32_t vtbl_dev32() {
  static uint32_t v = build_com_vtbl32("d3d11.dll", "dx11dev", 43, {
    {0,{3,c11_QI}}, {1,{1,c11_AddRef}}, {2,{1,c11_Release}},
    {3,{4,d11_CreateBuffer}}, {4,{4,d11_CreateTex1D}}, {5,{4,d11_CreateTex2D}}, {6,{4,d11_CreateTex3D}},
    {7,{4,d11_CreateSRV}}, {8,{4,d11_CreateUAV}}, {9,{4,d11_CreateRTV}}, {10,{4,d11_CreateDSV}},
    {11,{6,d11_CreateIL}}, {12,{5,d11_CreateVS}}, {13,{5,d11_CreateGS}},
    {15,{5,d11_CreatePS}}, {16,{5,d11_CreateHS}}, {17,{5,d11_CreateDS}}, {18,{5,d11_CreateCS}},
    {20,{3,d11_CreateBlend}}, {21,{3,d11_CreateDSS}}, {22,{3,d11_CreateRS}},
    {23,{3,d11_CreateSS}}, {24,{3,d11_CreateQuery}}, {25,{3,d11_CreatePred}},
    {27,{3,d11_CreateDeferredCtx}},
    {29,{3,d11_CheckFormat}}, {30,{4,d11_CheckMSAA}}, {33,{4,d11_CheckFeat}},
    {34,{4,c11_Ok}}, {35,{4,c11_Ok}}, {36,{3,c11_Ok}},
    {37,{1,d11_GetFL}}, {38,{1,d11_GetFlags}}, {39,{1,d11_GetRem}},
    {40,{2,d11_GetImmCtx}}, {41,{2,c11_Ok}}, {42,{1,c11_Ok}},
  });
  return v;
}
uint32_t vtbl_ctx32() {
  static uint32_t v = build_com_vtbl32("d3d11.dll", "dx11ctx", 115, {
    {0,{3,c11_QI}}, {1,{1,c11_AddRef}}, {2,{1,c11_Release}}, {3,{2,c11_GetDevice}},
    {7,{4,ctx_SetArr<ID3D11Buffer, &ID3D11DeviceContext::VSSetConstantBuffers>}},
    {8,{4,ctx_SetArr<ID3D11ShaderResourceView, &ID3D11DeviceContext::PSSetShaderResources>}},
    {9,{4,ctx_SetShader<ID3D11PixelShader, &ID3D11DeviceContext::PSSetShader>}},
    {10,{4,ctx_SetArr<ID3D11SamplerState, &ID3D11DeviceContext::PSSetSamplers>}},
    {11,{4,ctx_SetShader<ID3D11VertexShader, &ID3D11DeviceContext::VSSetShader>}},
    {12,{4,ctx_DrawIndexed}}, {13,{3,ctx_Draw}}, {14,{6,ctx_Map}}, {15,{3,ctx_Unmap}},
    {16,{4,ctx_SetArr<ID3D11Buffer, &ID3D11DeviceContext::PSSetConstantBuffers>}},
    {17,{2,ctx_IASetIL}}, {18,{6,ctx_IASetVB}}, {19,{4,ctx_IASetIB}},
    {20,{6,ctx_DrawIdxInst}}, {21,{5,ctx_DrawInst}},
    {22,{4,ctx_SetArr<ID3D11Buffer, &ID3D11DeviceContext::GSSetConstantBuffers>}},
    {23,{4,ctx_SetShader<ID3D11GeometryShader, &ID3D11DeviceContext::GSSetShader>}},
    {24,{2,ctx_IASetTopo}},
    {25,{4,ctx_SetArr<ID3D11ShaderResourceView, &ID3D11DeviceContext::VSSetShaderResources>}},
    {26,{4,ctx_SetArr<ID3D11SamplerState, &ID3D11DeviceContext::VSSetSamplers>}},
    {27,{2,c11_Ok}}, {28,{2,c11_Ok}}, {29,{5,c11_Ok}}, {30,{3,c11_Ok}},
    {31,{4,ctx_SetArr<ID3D11ShaderResourceView, &ID3D11DeviceContext::GSSetShaderResources>}},
    {32,{4,ctx_SetArr<ID3D11SamplerState, &ID3D11DeviceContext::GSSetSamplers>}},
    {33,{4,ctx_OMSetRTV}}, {34,{8,c11_Ok}}, {35,{4,ctx_OMSetBlend}}, {36,{3,ctx_OMSetDSS}},
    {37,{4,ctx_SOSetTargets}}, {38,{1,c11_Ok}}, {39,{3,c11_Ok}}, {40,{3,c11_Ok}},
    {41,{4,c11_Ok}}, {42,{3,c11_Ok}},
    {43,{2,ctx_RSSetState}}, {44,{3,ctx_RSSetVP}}, {45,{3,ctx_RSSetScissor}},
    {46,{9,ctx_CopySub}}, {47,{3,ctx_CopyRes}}, {48,{7,ctx_UpdateSub}}, {49,{4,c11_Ok}},
    {50,{3,ctx_ClearRTV}}, {51,{3,c11_Ok}}, {52,{3,c11_Ok}}, {53,{5,ctx_ClearDSV}},
    {54,{2,ctx_GenMips}}, {55,{3,c11_Ok}}, {56,{2,c11_Ok}}, {57,{6,c11_Ok}}, {58,{3,ctx_ExecCL}},
    {59,{4,c11_Ok}}, {60,{4,c11_Ok}}, {61,{4,c11_Ok}}, {62,{4,c11_Ok}},
    {63,{4,c11_Ok}}, {64,{4,c11_Ok}}, {65,{4,c11_Ok}}, {66,{4,c11_Ok}},
    {67,{4,c11_Ok}}, {68,{5,c11_Ok}}, {69,{4,c11_Ok}}, {70,{4,c11_Ok}}, {71,{4,c11_Ok}},
    {72,{4,ctx_GetArr4}}, {73,{4,ctx_GetArr4}}, {74,{4,ctx_GetShader4}}, {75,{4,ctx_GetArr4}},
    {76,{4,ctx_GetShader4}}, {77,{4,ctx_GetArr4}}, {78,{2,ctx_Get1Out2}}, {79,{6,c11_Ok}},
    {80,{4,c11_Ok}}, {81,{4,ctx_GetArr4}}, {82,{4,ctx_GetShader4}}, {83,{2,ctx_Get1Out2}},
    {84,{4,ctx_GetArr4}}, {85,{4,ctx_GetArr4}}, {86,{3,c11_Ok}}, {87,{4,ctx_GetArr4}},
    {88,{4,ctx_GetArr4}}, {89,{4,c11_Ok}}, {90,{7,c11_Ok}}, {91,{4,c11_Ok}},
    {92,{3,c11_Ok}}, {93,{3,c11_Ok}}, {94,{2,ctx_Get1Out2}}, {95,{3,c11_Ok}}, {96,{3,c11_Ok}},
    {97,{4,ctx_GetArr4}}, {98,{4,ctx_GetShader4}}, {99,{4,ctx_GetArr4}}, {100,{4,ctx_GetArr4}},
    {101,{4,ctx_GetArr4}}, {102,{4,ctx_GetShader4}}, {103,{4,ctx_GetArr4}}, {104,{4,ctx_GetArr4}},
    {105,{4,ctx_GetArr4}}, {106,{4,ctx_GetArr4}}, {107,{4,ctx_GetShader4}}, {108,{4,ctx_GetArr4}}, {109,{4,ctx_GetArr4}},
    {110,{1,ctx_ClearState}}, {111,{1,ctx_Flush}}, {112,{1,ctx_GetType}}, {113,{1,ctx_GetCtxFlags}}, {114,{3,ctx_FinishCL}},
  });
  return v;
}

} // namespace

uint32_t create_dxvk_d3d11_device32(const uint32_t* a) {
  if (!ensure_dxvk11_loaded()) return 0x887A0004u;
  IDXGIAdapter* adp = static_cast<IDXGIAdapter*>(un11(a[0]));
  auto drv = adp ? D3D_DRIVER_TYPE_UNKNOWN : static_cast<D3D_DRIVER_TYPE>(a[1]);
  const auto* fls = static_cast<const D3D_FEATURE_LEVEL*>(p32(a[4]));
  ID3D11Device* dev = nullptr;
  D3D_FEATURE_LEVEL out_fl = D3D_FEATURE_LEVEL_11_0;
  ID3D11DeviceContext* ctx = nullptr;
  HRESULT hr = g_dx11.D3D11CreateDevice(adp, drv, nullptr, a[3], fls, a[5], a[6],
                                        a[7] ? &dev : nullptr, &out_fl, a[9] ? &ctx : nullptr);
  if (a[7]) *static_cast<uint32_t*>(p32(a[7])) = (hr >= 0 && dev) ? wrap11(dev, vtbl_dev32()) : 0;
  if (a[8]) *static_cast<uint32_t*>(p32(a[8])) = static_cast<uint32_t>(out_fl);
  if (a[9]) *static_cast<uint32_t*>(p32(a[9])) = (hr >= 0 && ctx) ? wrap11(ctx, vtbl_ctx32()) : 0;
  URN_INFO("dxvk32", "D3D11CreateDevice(driver=%u, flags=0x%x) -> hr=0x%x dev=%p ctx=%p",
           a[1], a[3], static_cast<unsigned>(hr), static_cast<void*>(dev), static_cast<void*>(ctx));
  return static_cast<uint32_t>(hr);
}

uint32_t create_dxvk_dxgi_factory32(const uint32_t* a) {
  if (!ensure_dxvk11_loaded() || !g_dx11.CreateDXGIFactory1 || !a[0] || !a[1]) return 0x80070057u;
  void* fac = nullptr;
  HRESULT hr = g_dx11.CreateDXGIFactory1(*static_cast<const IID*>(p32(a[0])), &fac);
  *static_cast<uint32_t*>(p32(a[1])) = (hr >= 0 && fac) ? wrap11(fac, vtbl_dxgi_fac32()) : 0;
  return static_cast<uint32_t>(hr);
}

} // namespace urn::win32::d2d32
