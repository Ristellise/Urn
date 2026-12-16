#include "ashes/gpu/dxvk_bridge.hpp"
#include "common/log.hpp"
#include "ashes/wm/user32_win.hpp"

#include <SDL3/SDL.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <mutex>
#include <sched.h>
#include <sys/prctl.h>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#define WIN32_LEAN_AND_MEAN
#include <d3d11_4.h>
#include <dxgi1_6.h>

namespace urn::gpu {

namespace {

using FnCreateDXGIFactory  = HRESULT (*)(REFIID, void**);
using FnCreateDXGIFactory1 = HRESULT (*)(REFIID, void**);
using FnCreateDXGIFactory2 = HRESULT (*)(UINT, REFIID, void**);
using FnD3D11CreateDevice  = HRESULT (*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
                                         const D3D_FEATURE_LEVEL*, UINT, UINT,
                                         ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
using FnD3D11CreateDeviceAndSwapChain = HRESULT (*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
                                                    const D3D_FEATURE_LEVEL*, UINT, UINT,
                                                    const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**,
                                                    ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

struct DxvkLibs {
  void* dxgi_so = nullptr;
  void* d3d11_so = nullptr;
  FnCreateDXGIFactory  CreateDXGIFactory  = nullptr;
  FnCreateDXGIFactory1 CreateDXGIFactory1 = nullptr;
  FnCreateDXGIFactory2 CreateDXGIFactory2 = nullptr;
  FnD3D11CreateDevice  D3D11CreateDevice  = nullptr;
  FnD3D11CreateDeviceAndSwapChain D3D11CreateDeviceAndSwapChain = nullptr;
};

DxvkLibs g_dxvk;
std::mutex g_com_mtx;

struct ProxyKey {
  void* real;
  uint32_t iface_id;
  bool operator==(const ProxyKey& o) const { return real == o.real && iface_id == o.iface_id; }
};

struct ProxyKeyHash {
  size_t operator()(const ProxyKey& k) const {
    return std::hash<void*>()(k.real) ^ (static_cast<size_t>(k.iface_id) * 2654435761ULL);
  }
};

std::unordered_map<ProxyKey, GuestComProxy*, ProxyKeyHash> g_proxies;

bool ensure_dxvk_loaded() {
  if (g_dxvk.d3d11_so && g_dxvk.dxgi_so) return true;

  // Locate libdxvk_dxgi.so / libdxvk_d3d11.so relative to cwd or executable
  const char* search_dirs[] = {
    "out/dxvk-native/lib",
    "../out/dxvk-native/lib",
    ".",
  };
  std::filesystem::path lib_dir;
  for (const char* d : search_dirs) {
    if (std::filesystem::exists(std::filesystem::path(d) / "libdxvk_d3d11.so")) {
      lib_dir = std::filesystem::canonical(d);
      break;
    }
  }

  std::string dxgi_path  = lib_dir.empty() ? "libdxvk_dxgi.so"  : (lib_dir / "libdxvk_dxgi.so").string();
  std::string d3d11_path = lib_dir.empty() ? "libdxvk_d3d11.so" : (lib_dir / "libdxvk_d3d11.so").string();

  // Force DXVK-Native to use SDL3 WSI backend!
  setenv("DXVK_WSI_DRIVER", "SDL3", 0);

  g_dxvk.dxgi_so  = dlopen(dxgi_path.c_str(), RTLD_NOW | RTLD_GLOBAL);
  g_dxvk.d3d11_so = dlopen(d3d11_path.c_str(), RTLD_NOW | RTLD_GLOBAL);
  if (!g_dxvk.dxgi_so || !g_dxvk.d3d11_so) {
    URN_ERROR("dxvk", "Failed to dlopen DXVK-Native (%s / %s): %s",
              dxgi_path.c_str(), d3d11_path.c_str(), dlerror());
    return false;
  }

  g_dxvk.CreateDXGIFactory  = reinterpret_cast<FnCreateDXGIFactory>(dlsym(g_dxvk.dxgi_so, "CreateDXGIFactory"));
  g_dxvk.CreateDXGIFactory1 = reinterpret_cast<FnCreateDXGIFactory1>(dlsym(g_dxvk.dxgi_so, "CreateDXGIFactory1"));
  g_dxvk.CreateDXGIFactory2 = reinterpret_cast<FnCreateDXGIFactory2>(dlsym(g_dxvk.dxgi_so, "CreateDXGIFactory2"));
  g_dxvk.D3D11CreateDevice  = reinterpret_cast<FnD3D11CreateDevice>(dlsym(g_dxvk.d3d11_so, "D3D11CreateDevice"));
  g_dxvk.D3D11CreateDeviceAndSwapChain =
      reinterpret_cast<FnD3D11CreateDeviceAndSwapChain>(dlsym(g_dxvk.d3d11_so, "D3D11CreateDeviceAndSwapChain"));

  URN_INFO("dxvk", "Loaded DXVK-Native from %s (WSI=SDL3)", lib_dir.string().c_str());
  return true;
}

URN_MS_ABI HRESULT guest_CreateDXGIFactory(const GUID* riid, void** ppFactory) {
  if (!ensure_dxvk_loaded() || !g_dxvk.CreateDXGIFactory || !riid || !ppFactory) return E_FAIL;
  void* raw = nullptr;
  HRESULT hr = g_dxvk.CreateDXGIFactory(*riid, &raw);
  *ppFactory = (hr >= 0 && raw) ? wrap_com_by_iid(riid, raw) : nullptr;
  URN_INFO("dxvk", "CreateDXGIFactory -> hr=0x%x factory=%p", static_cast<unsigned>(hr), *ppFactory);
  return hr;
}

URN_MS_ABI HRESULT guest_CreateDXGIFactory1(const GUID* riid, void** ppFactory) {
  if (!ensure_dxvk_loaded() || !g_dxvk.CreateDXGIFactory1 || !riid || !ppFactory) return E_FAIL;
  void* raw = nullptr;
  HRESULT hr = g_dxvk.CreateDXGIFactory1(*riid, &raw);
  *ppFactory = (hr >= 0 && raw) ? wrap_com_by_iid(riid, raw) : nullptr;
  URN_INFO("dxvk", "CreateDXGIFactory1 -> hr=0x%x factory=%p", static_cast<unsigned>(hr), *ppFactory);
  return hr;
}

URN_MS_ABI HRESULT guest_CreateDXGIFactory2(UINT flags, const GUID* riid, void** ppFactory) {
  if (!ensure_dxvk_loaded() || !g_dxvk.CreateDXGIFactory2 || !riid || !ppFactory) return E_FAIL;
  void* raw = nullptr;
  HRESULT hr = g_dxvk.CreateDXGIFactory2(flags, *riid, &raw);
  *ppFactory = (hr >= 0 && raw) ? wrap_com_by_iid(riid, raw) : nullptr;
  URN_INFO("dxvk", "CreateDXGIFactory2(flags=0x%x) -> hr=0x%x factory=%p",
           flags, static_cast<unsigned>(hr), *ppFactory);
  return hr;
}

URN_MS_ABI HRESULT guest_D3D11CreateDevice(void* pAdapter, D3D_DRIVER_TYPE DriverType, HMODULE Software,
                                           UINT Flags, const D3D_FEATURE_LEVEL* pFeatureLevels,
                                           UINT FeatureLevels, UINT SDKVersion,
                                           void** ppDevice, D3D_FEATURE_LEVEL* pFeatureLevel,
                                           void** ppImmediateContext) {
  if (!ensure_dxvk_loaded() || !g_dxvk.D3D11CreateDevice) return E_FAIL;
  auto* real_adapter = static_cast<IDXGIAdapter*>(unwrap_com_ptr(pAdapter));
  ID3D11Device* raw_dev = nullptr;
  ID3D11DeviceContext* raw_ctx = nullptr;
  HRESULT hr = g_dxvk.D3D11CreateDevice(real_adapter, DriverType, Software, Flags,
                                        pFeatureLevels, FeatureLevels, SDKVersion,
                                        ppDevice ? &raw_dev : nullptr,
                                        pFeatureLevel,
                                        ppImmediateContext ? &raw_ctx : nullptr);
  if (ppDevice) {
    GUID iid = __uuidof(ID3D11Device);
    *ppDevice = (hr >= 0 && raw_dev) ? wrap_com_by_iid(&iid, raw_dev) : nullptr;
  }
  if (ppImmediateContext) {
    GUID iid = __uuidof(ID3D11DeviceContext);
    *ppImmediateContext = (hr >= 0 && raw_ctx) ? wrap_com_by_iid(&iid, raw_ctx) : nullptr;
  }
  URN_INFO("dxvk", "D3D11CreateDevice(driver=%d, flags=0x%x) -> hr=0x%x dev=%p ctx=%p",
           static_cast<int>(DriverType), Flags, static_cast<unsigned>(hr),
           ppDevice ? *ppDevice : nullptr, ppImmediateContext ? *ppImmediateContext : nullptr);
  return hr;
}

URN_MS_ABI HRESULT guest_D3D11CreateDeviceAndSwapChain(
    void* pAdapter, D3D_DRIVER_TYPE DriverType, HMODULE Software, UINT Flags,
    const D3D_FEATURE_LEVEL* pFeatureLevels, UINT FeatureLevels, UINT SDKVersion,
    const DXGI_SWAP_CHAIN_DESC* pSwapChainDesc, void** ppSwapChain,
    void** ppDevice, D3D_FEATURE_LEVEL* pFeatureLevel, void** ppImmediateContext) {
  if (!ensure_dxvk_loaded() || !g_dxvk.D3D11CreateDeviceAndSwapChain) return E_FAIL;
  auto* real_adapter = static_cast<IDXGIAdapter*>(unwrap_com_ptr(pAdapter));
  DXGI_SWAP_CHAIN_DESC scd_copy{};
  if (pSwapChainDesc) {
    scd_copy = *pSwapChainDesc;
    scd_copy.OutputWindow = reinterpret_cast<HWND>(win_hwnd_to_dxvk_hwnd(scd_copy.OutputWindow));
  }
  IDXGISwapChain* raw_sc = nullptr;
  ID3D11Device* raw_dev = nullptr;
  ID3D11DeviceContext* raw_ctx = nullptr;
  HRESULT hr = g_dxvk.D3D11CreateDeviceAndSwapChain(
      real_adapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion,
      pSwapChainDesc ? &scd_copy : nullptr,
      ppSwapChain ? &raw_sc : nullptr,
      ppDevice ? &raw_dev : nullptr,
      pFeatureLevel,
      ppImmediateContext ? &raw_ctx : nullptr);
  if (ppSwapChain) {
    GUID iid = __uuidof(IDXGISwapChain);
    *ppSwapChain = (hr >= 0 && raw_sc) ? wrap_com_by_iid(&iid, raw_sc) : nullptr;
  }
  if (ppDevice) {
    GUID iid = __uuidof(ID3D11Device);
    *ppDevice = (hr >= 0 && raw_dev) ? wrap_com_by_iid(&iid, raw_dev) : nullptr;
  }
  if (ppImmediateContext) {
    GUID iid = __uuidof(ID3D11DeviceContext);
    *ppImmediateContext = (hr >= 0 && raw_ctx) ? wrap_com_by_iid(&iid, raw_ctx) : nullptr;
  }
  return hr;
}

} // namespace

void* wrap_com_ptr(void* real_obj, uint32_t iface_id) {
  if (!real_obj) return nullptr;
  // Upgrade generic ID3D11Resource to its concrete single-inheritance subclass
  // (Buffer / Texture1D / Texture2D / Texture3D) so callers that check GetType()
  // and static_cast<ID3D11Texture2D*>(res)->GetDesc() without QueryInterface work.
  static const uint32_t kResId   = []() { GUID g = __uuidof(ID3D11Resource);  return lookup_iface_id_by_guid(&g); }();
  static const uint32_t kBufId   = []() { GUID g = __uuidof(ID3D11Buffer);    return lookup_iface_id_by_guid(&g); }();
  static const uint32_t kTex1DId = []() { GUID g = __uuidof(ID3D11Texture1D); return lookup_iface_id_by_guid(&g); }();
  static const uint32_t kTex2DId = []() { GUID g = __uuidof(ID3D11Texture2D); return lookup_iface_id_by_guid(&g); }();
  static const uint32_t kTex3DId = []() { GUID g = __uuidof(ID3D11Texture3D); return lookup_iface_id_by_guid(&g); }();
  if (iface_id == kResId && kResId != 0) {
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    static_cast<ID3D11Resource*>(real_obj)->GetType(&dim);
    switch (dim) {
      case D3D11_RESOURCE_DIMENSION_BUFFER:    if (kBufId)   iface_id = kBufId;   break;
      case D3D11_RESOURCE_DIMENSION_TEXTURE1D: if (kTex1DId) iface_id = kTex1DId; break;
      case D3D11_RESOURCE_DIMENSION_TEXTURE2D: if (kTex2DId) iface_id = kTex2DId; break;
      case D3D11_RESOURCE_DIMENSION_TEXTURE3D: if (kTex3DId) iface_id = kTex3DId; break;
      default: break;
    }
  }
  std::lock_guard<std::mutex> lock(g_com_mtx);
  ProxyKey key{real_obj, iface_id};
  if (auto it = g_proxies.find(key); it != g_proxies.end()) {
    return it->second;
  }
  auto* p = new GuestComProxy{get_vtable_for_iface(iface_id), real_obj, kComProxyMagic, iface_id};
  g_proxies[key] = p;
  return p;
}

void* wrap_com_by_iid(const void* riid_guid, void* real_obj) {
  if (!real_obj) return nullptr;
  uint32_t id = lookup_iface_id_by_guid(riid_guid);
  if (id == 0) {
    const auto* g = static_cast<const GUID*>(riid_guid);
    bool is_iunknown = g && g->Data1 == 0 && g->Data2 == 0 && g->Data3 == 0 &&
                       g->Data4[0] == 0xC0 && g->Data4[7] == 0x46;
    if (!is_iunknown) {
      URN_WARN("dxvk", "Unknown COM IID {%08x-%04x-%04x-...} wrapped with generic vtable",
               g ? g->Data1 : 0, g ? g->Data2 : 0, g ? g->Data3 : 0);
    }
  }
  return wrap_com_ptr(real_obj, id);
}

void notify_com_released(GuestComProxy* proxy, uint32_t remaining_refs) {
  if (remaining_refs != 0 || !proxy) return;
  std::lock_guard<std::mutex> lock(g_com_mtx);
  g_proxies.erase(ProxyKey{proxy->real, proxy->iface_id});
  proxy->magic = 0;
  delete proxy;
}

void* win_hwnd_to_dxvk_hwnd(void* guest_hwnd) {
  return win32::get_sdl_window_for_hwnd(guest_hwnd);
}

void* dxvk_hwnd_to_win_hwnd(void* /*dxvk_hwnd*/) {
  return win32::get_primary_hwnd();
}

static std::atomic<bool> g_wayland_fs_managed{false};
static std::atomic<bool> g_wayland_fs_active{false};

bool apply_wayland_borderless_fullscreen(void* sdl_win_raw, bool want_fullscreen) {
#ifndef __ANDROID__
  const char* drv = SDL_GetCurrentVideoDriver();
  if (!drv || std::strcmp(drv, "wayland") != 0) return false;
  auto* win = static_cast<SDL_Window*>(sdl_win_raw ? sdl_win_raw : win32::get_sdl_window_for_hwnd(nullptr));
  if (!win) return false;
  g_wayland_fs_managed.store(true, std::memory_order_relaxed);
  g_wayland_fs_active.store(want_fullscreen, std::memory_order_relaxed);
  // Keep undefined_x/y intact (never call SDL_SetWindowPosition) so SDL3 Wayland calls
  // xdg_toplevel_set_fullscreen(toplevel, NULL) and KWin/Sway/Hyprland places it on the focused monitor!
  SDL_SetWindowFullscreenMode(win, nullptr);
  SDL_SetWindowFullscreen(win, want_fullscreen);
  return true;
#else
  (void)sdl_win_raw;
  (void)want_fullscreen;
  return false;
#endif
}

bool query_wayland_fullscreen_state(bool* out_fullscreen) {
  if (!g_wayland_fs_managed.load(std::memory_order_relaxed)) return false;
  if (out_fullscreen) *out_fullscreen = g_wayland_fs_active.load(std::memory_order_relaxed);
  return true;
}

void* get_frame_latency_waitable_event() {
  static void* s_event = nullptr;
  if (!s_event) {
    // Call our own kernel32 CreateEventW(nullptr, manual_reset=TRUE, initial_state=TRUE, nullptr)
    using FnCreateEventW = void* (URN_MS_ABI *)(void*, int32_t, int32_t, const char16_t*);
    auto fn = reinterpret_cast<FnCreateEventW>(
        win32::Runtime::instance().get_host_proc_address("kernel32.dll", "CreateEventW"));
    if (fn) {
      s_event = fn(nullptr, 1, 1, nullptr);
    }
  }
  return s_event;
}

void pace_present_frame(uint32_t sync_interval) {
  static int s_fps_cap = -1;
  static int s_spin_pace = -1;
  static thread_local bool t_slack_set = false;
  if (!t_slack_set) {
    t_slack_set = true;
    ::prctl(PR_SET_TIMERSLACK, 1UL, 0, 0, 0);
  }
  if (s_fps_cap < 0) {
    const char* env = std::getenv("URN_FPS");
    s_fps_cap = (env && *env) ? std::atoi(env) : 60; // default 60 FPS cap (set URN_FPS=0 for uncapped)
  }
  if (s_spin_pace < 0) {
    const char* env = std::getenv("URN_SPIN_PACE");
    s_spin_pace = (!env || !env[0] || env[0] != '0') ? 1 : 0; // ON by default
  }
  static uint32_t s_last_logged_si = 0xFFFFFFFFu;
  if (sync_interval != s_last_logged_si) {
    s_last_logged_si = sync_interval;
    URN_INFO("dxvk", "pace_present_frame: sync_interval=%u fps_cap=%d spin_pace=%d",
             sync_interval, s_fps_cap, s_spin_pace);
  }
  if (s_fps_cap <= 0) return;

  int div = (sync_interval > 1) ? static_cast<int>(sync_interval) : 1;
  int target_fps = std::max(15, s_fps_cap / div);

  using Clock = std::chrono::steady_clock;
  static auto s_next_frame = Clock::now();
  auto frame_dur = std::chrono::nanoseconds(1000000000LL / target_fps);
  // Leave a 0.35 ms phase margin when hardware VSync (`sync_interval >= 1`) is active so
  // software pacing never wakes slightly past SurfaceFlinger's VSync latch and drops 60 -> 30 FPS!
  auto guard = (sync_interval >= 1) ? std::chrono::microseconds(350) : std::chrono::microseconds(0);
  auto now = Clock::now();
  if (now + guard < s_next_frame) {
    auto target = s_next_frame - guard;
    if (s_spin_pace) {
      // Sleep cleanly until 250us before target (avoids 1ms sched_yield kernel syscall storm),
      // then finish with a brief user-space spin tail for ~0.02ms frametime precision.
      auto sleep_until_t = target - std::chrono::microseconds(250);
      if (now < sleep_until_t) {
        std::this_thread::sleep_until(sleep_until_t);
      }
      while (Clock::now() < target) {
#if defined(__aarch64__)
        __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__)
        __asm__ volatile("pause" ::: "memory");
#endif
      }
    } else {
      std::this_thread::sleep_until(target);
    }
    s_next_frame += frame_dur;
  } else {
    // Frame already arrived on or past target (e.g. guest has its own 60 Hz timer):
    // re-anchor cleanly to `now + frame_dur` so we never trigger catch-up bursts that beat against the guest timer!
    s_next_frame = now + frame_dur;
  }
}

void log_d3d11_tex2d_diag(uint32_t w, uint32_t h, uint32_t fmt, uint32_t bind_flags,
                          uint32_t sample_cnt, uint32_t misc_flags) {
  static int s_diag = -1;
  if (s_diag < 0) {
    const char* env = std::getenv("URN_D3D11_DIAG");
    s_diag = (env && env[0] == '1') ? 1 : 0;
  }
  if (!s_diag) return;
  // Only log RenderTarget (0x20), DepthStencil (0x40), or UnorderedAccess (0x80) surfaces
  if ((bind_flags & 0xE0u) == 0) return;
  static std::mutex s_mtx;
  static std::unordered_set<uint64_t> s_seen;
  uint64_t key = (static_cast<uint64_t>(fmt) << 48) | (static_cast<uint64_t>(bind_flags & 0xFFu) << 40) |
                 (static_cast<uint64_t>(sample_cnt & 0xFFu) << 32) |
                 (static_cast<uint64_t>(w & 0xFFFFu) << 16) | (h & 0xFFFFu);
  {
    std::lock_guard<std::mutex> lk(s_mtx);
    if (!s_seen.insert(key).second) return;
  }
  URN_INFO("dxvk", "[D3D11-DIAG] Tex2D %ux%u DXGI_FMT=%u bind=0x%x msaa=%u misc=0x%x",
           w, h, fmt, bind_flags, sample_cnt, misc_flags);
}

void register_dxvk_apis(win32::Runtime& rt) {
  rt.register_api("dxgi.dll",  "CreateDXGIFactory",  &guest_CreateDXGIFactory);
  rt.register_api("dxgi.dll",  "CreateDXGIFactory1", &guest_CreateDXGIFactory1);
  rt.register_api("dxgi.dll",  "CreateDXGIFactory2", &guest_CreateDXGIFactory2);
  rt.register_api("d3d11.dll", "D3D11CreateDevice",  &guest_D3D11CreateDevice);
  rt.register_api("d3d11.dll", "D3D11CreateDeviceAndSwapChain",
                  &guest_D3D11CreateDeviceAndSwapChain);
}

} // namespace urn::gpu
