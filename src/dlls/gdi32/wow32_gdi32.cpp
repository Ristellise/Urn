#include "dlls/gdi32/wow32_gdi32_internal.hpp"
#include "wm/wm_core.hpp"
#include "tools/tas_driver.hpp"
#include "common/perf_stats.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <sys/syscall.h>
#include <unistd.h>

namespace urn::win32 {

namespace gdi32_impl {

namespace {
std::mutex g_gdi_mtx;
uint32_t g_next_dc = 0x00DC0100u;
uint32_t g_next_obj = 0x006D0100u;
std::unordered_map<uint32_t, GdiDC*> g_dcs;
std::unordered_map<uint32_t, GdiObj*> g_objs;
} // namespace

std::mutex& gdi_mutex() { return g_gdi_mtx; }
uint32_t alloc_gdi_obj(GdiObj* obj) {
  uint32_t h = g_next_obj++;
  g_objs[h] = obj;
  return h;
}
GdiObj* find_gdi_obj_locked(uint32_t handle) {
  auto it = g_objs.find(handle);
  return (it != g_objs.end()) ? it->second : nullptr;
}
GdiDC* find_gdi_dc_locked(uint32_t hdc) {
  auto it = g_dcs.find(hdc);
  return (it != g_dcs.end()) ? it->second : nullptr;
}

} // namespace gdi32_impl

namespace {

using namespace gdi32_impl;

uint32_t gdi32_CreateCompatibleDC(const uint32_t*, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  uint32_t h = g_next_dc++;
  g_dcs[h] = new GdiDC();
  return h;
}

uint32_t gdi32_DeleteDC(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  if (auto it = g_dcs.find(a[0]); it != g_dcs.end()) {
    delete it->second;
    g_dcs.erase(it);
  }
  return 1;
}

uint32_t gdi32_GetDeviceCaps(const uint32_t* a, cpu::Guest32Regs*) {
  switch (a[1]) {
    case 8:   return static_cast<uint32_t>(wm::query_display_metrics().mon_w); // HORZRES
    case 10:  return static_cast<uint32_t>(wm::query_display_metrics().mon_h); // VERTRES
    case 12:  return 32;  // BITSPIXEL
    case 14:  return 1;   // PLANES
    case 88:  return 96;  // LOGPIXELSX
    case 90:  return 96;  // LOGPIXELSY
    case 116: return static_cast<uint32_t>(wm::query_display_metrics().hz);    // VREFRESH
    default:  return 0;
  }
}

uint32_t gdi32_GetStockObject(const uint32_t* a, cpu::Guest32Regs*) {
  return 0x006D0001u + (a[0] & 0xFFu);
}

uint32_t gdi32_SelectObject(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* dc = find_gdi_dc_locked(a[0]);
  if (!dc) return 0;
  auto* obj = find_gdi_obj_locked(a[1]);
  if (!obj) return 0x006D0001u;
  uint32_t prev = 0;
  if (obj->kind == GdiObjKind::Bitmap)      { prev = dc->selected_bmp;   dc->selected_bmp   = a[1]; }
  else if (obj->kind == GdiObjKind::Font)   { prev = dc->selected_font;  dc->selected_font  = a[1]; }
  else if (obj->kind == GdiObjKind::Brush)  { prev = dc->selected_brush; dc->selected_brush = a[1]; }
  return prev ? prev : 0x006D0001u;
}

uint32_t gdi32_DeleteObject(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto it = g_objs.find(a[0]);
  if (it == g_objs.end()) return 1;
  GdiObj* o = it->second;
  if (o->kind == GdiObjKind::Bitmap && o->bmp.bits) low32_free(o->bmp.bits);
  if (o->kind == GdiObjKind::Font && o->font.ft_face) FT_Done_Face(o->font.ft_face);
  delete o;
  g_objs.erase(it);
  return 1;
}

uint32_t gdi32_CreateDIBSection(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  const auto* bmi = static_cast<const uint32_t*>(p32(a[1]));
  int32_t w = std::max(1, static_cast<int32_t>(bmi[1]));
  int32_t raw_h = static_cast<int32_t>(bmi[2]);
  int32_t h = std::max(1, std::abs(raw_h));
  uint16_t bpp = static_cast<uint16_t>(bmi[3] >> 16);
  if (bpp == 0) bpp = 32;
  int32_t stride = ((w * bpp + 31) / 32) * 4;
  auto* bits = static_cast<uint8_t*>(low32_calloc(1, static_cast<size_t>(stride) * static_cast<size_t>(h)));
  if (!bits) return 0;

  auto* obj = new GdiObj{};
  obj->kind = GdiObjKind::Bitmap;
  obj->bmp = GdiBitmap{w, h, stride, bpp, bits, raw_h > 0};
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  uint32_t handle = alloc_gdi_obj(obj);
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = to32(bits);
  return handle;
}

uint32_t gdi32_CreateCompatibleBitmap(const uint32_t* a, cpu::Guest32Regs*) {
  int32_t w = std::max(1, static_cast<int32_t>(a[1]));
  int32_t h = std::max(1, static_cast<int32_t>(a[2]));
  int32_t stride = w * 4;
  auto* bits = static_cast<uint8_t*>(low32_calloc(1, static_cast<size_t>(stride) * static_cast<size_t>(h)));
  auto* obj = new GdiObj{};
  obj->kind = GdiObjKind::Bitmap;
  obj->bmp = GdiBitmap{w, h, stride, 32, bits};
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  return alloc_gdi_obj(obj);
}

uint32_t gdi32_SetBkMode(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* dc = find_gdi_dc_locked(a[0]);
  if (!dc) return 1;
  uint32_t prev = static_cast<uint32_t>(dc->bk_mode);
  dc->bk_mode = static_cast<int32_t>(a[1]);
  return prev;
}
uint32_t gdi32_SetTextColor(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* dc = find_gdi_dc_locked(a[0]);
  if (!dc) return 0;
  uint32_t prev = dc->text_color;
  dc->text_color = a[1];
  return prev;
}
uint32_t gdi32_SetBkColor(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* dc = find_gdi_dc_locked(a[0]);
  if (!dc) return 0;
  uint32_t prev = dc->bk_color;
  dc->bk_color = a[1];
  return prev;
}
uint32_t gdi32_CreateSolidBrush(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* obj = new GdiObj{};
  obj->kind = GdiObjKind::Brush;
  obj->brush_color = a ? a[0] : 0x00FFFFFFu;
  return alloc_gdi_obj(obj);
}
uint32_t gdi32_CreateRectRgn(const uint32_t*, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* obj = new GdiObj{};
  obj->kind = GdiObjKind::Region;
  return alloc_gdi_obj(obj);
}
uint32_t gdi32_CombineRgn(const uint32_t*, cpu::Guest32Regs*) { return 2; }
uint32_t gdi32_ExtCreateRegion(const uint32_t*, cpu::Guest32Regs*) {
  return gdi32_CreateRectRgn(nullptr, nullptr);
}

uint32_t gdi32_SetPixel(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t hdc = a[0];
  int32_t x = static_cast<int32_t>(a[1]), y = static_cast<int32_t>(a[2]);
  uint32_t color = a[3];
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  if (auto* dc = find_gdi_dc_locked(hdc); dc && dc->selected_bmp) {
    if (auto* o = find_gdi_obj_locked(dc->selected_bmp); o && o->kind == GdiObjKind::Bitmap) {
      const auto& b = o->bmp;
      if (b.bits && x >= 0 && x < b.width && y >= 0 && y < b.height && b.bpp == 32) {
        uint8_t* px = b.bits + y * b.stride + x * 4;
        px[0] = static_cast<uint8_t>((color >> 16) & 0xFF);
        px[1] = static_cast<uint8_t>((color >> 8) & 0xFF);
        px[2] = static_cast<uint8_t>(color & 0xFF);
        px[3] = 0xFF;
      }
    }
  }
  return color;
}

uint32_t gdi32_GetPixel(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t hdc = a[0];
  int32_t x = static_cast<int32_t>(a[1]), y = static_cast<int32_t>(a[2]);
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  if (auto* dc = find_gdi_dc_locked(hdc); dc && dc->selected_bmp) {
    if (auto* o = find_gdi_obj_locked(dc->selected_bmp); o && o->kind == GdiObjKind::Bitmap) {
      const auto& b = o->bmp;
      if (b.bits && x >= 0 && x < b.width && y >= 0 && y < b.height && b.bpp == 32) {
        const uint8_t* px = b.bits + y * b.stride + x * 4;
        return static_cast<uint32_t>(px[2]) |
               (static_cast<uint32_t>(px[1]) << 8) |
               (static_cast<uint32_t>(px[0]) << 16);
      }
    }
  }
  return 0;
}

uint32_t gdi32_CreateBitmap(const uint32_t* a, cpu::Guest32Regs*) {
  int32_t w = std::max(1, static_cast<int32_t>(a[0]));
  int32_t h = std::max(1, static_cast<int32_t>(a[1]));
  uint16_t bpp = static_cast<uint16_t>(std::max<uint32_t>(1, a[2] * a[3]));
  int32_t stride = ((w * bpp + 31) / 32) * 4;
  auto* bits = static_cast<uint8_t*>(low32_calloc(1, static_cast<size_t>(stride) * static_cast<size_t>(h)));
  if (bits && a[4]) std::memcpy(bits, p32(a[4]), static_cast<size_t>(stride) * static_cast<size_t>(h));
  auto* obj = new GdiObj{};
  obj->kind = GdiObjKind::Bitmap;
  obj->bmp = GdiBitmap{w, h, stride, bpp, bits};
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  return alloc_gdi_obj(obj);
}

uint32_t gdi32_CreateDIBitmap(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  uint32_t args[6] = {a[0], a[1], 0, 0, 0, 0};
  return gdi32_CreateDIBSection(args, nullptr);
}

uint32_t gdi32_GetObjectW(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* o = find_gdi_obj_locked(a[0]);
  if (!o) return 0;
  if (o->kind == GdiObjKind::Bitmap) {
    struct BITMAP32 { int32_t bmType, bmWidth, bmHeight, bmWidthBytes; uint16_t bmPlanes, bmBitsPixel; uint32_t bmBits; };
    if (!a[2]) return sizeof(BITMAP32);
    BITMAP32 bm{0, o->bmp.width, o->bmp.height, o->bmp.stride, 1, o->bmp.bpp, to32(o->bmp.bits)};
    uint32_t n = std::min<uint32_t>(a[1], sizeof(BITMAP32));
    std::memcpy(p32(a[2]), &bm, n);
    return n;
  }
  if (o->kind == GdiObjKind::Font) {
    if (!a[2]) return sizeof(LOGFONTW32);
    LOGFONTW32 lf{};
    lf.lfHeight = -o->font.height;
    lf.lfWeight = o->font.weight;
    lf.lfItalic = o->font.italic ? 1 : 0;
    lf.lfCharSet = 128;
    std::u16string w = utf::utf8_to_utf16(o->font.face_name);
    size_t c = std::min<size_t>(31, w.size());
    std::memcpy(lf.lfFaceName, w.data(), c * 2);
    uint32_t n = std::min<uint32_t>(a[1], sizeof(LOGFONTW32));
    std::memcpy(p32(a[2]), &lf, n);
    return n;
  }
  return 0;
}

struct GdiWindowSurface {
  std::vector<uint8_t> bgra;
  int32_t w = 0;
  int32_t h = 0;
};

std::mutex                                      g_present_mtx;
std::unordered_map<uint32_t, GdiWindowSurface>  g_win_surfaces;
std::atomic<bool>                               g_pending_dirty{false};

bool is_window_dc32(uint32_t hdc, uint32_t* out_hwnd) {
  if (hdc == 0x00DC0001u) {
    if (out_hwnd) *out_hwnd = wm::primary_hwnd();
    return true;
  }
  if ((hdc & 0xFFF00000u) == 0x00E00000u) {
    if (out_hwnd) *out_hwnd = 0x00100000u | (hdc & 0x000FFFFFu);
    return true;
  }
  return false;
}

void flush_pending_gdi_present_impl() {
  if (!g_pending_dirty.exchange(false, std::memory_order_acq_rel)) return;
  auto* win = wm::primary_sdl_window();
  if (!win) return;

  uint32_t prim_hwnd = wm::primary_hwnd();
  auto overlays = wm::get_visible_overlay_windows();

  static std::vector<uint8_t> s_front;
  int32_t bw = 0, bh = 0;
  {
    std::lock_guard<std::mutex> lock(g_present_mtx);
    const GdiWindowSurface* base = nullptr;
    if (auto it = g_win_surfaces.find(prim_hwnd); it != g_win_surfaces.end() && it->second.w > 0 && it->second.h > 0) {
      base = &it->second;
    } else {
      for (const auto& [hw, surf] : g_win_surfaces) {
        if (surf.w > 0 && surf.h > 0 && (!base || surf.w * surf.h > base->w * base->h)) {
          base = &surf;
        }
      }
    }
    if (!base) return;
    bw = base->w;
    bh = base->h;
    size_t need = static_cast<size_t>(bw) * static_cast<size_t>(bh) * 4;
    if (base->bgra.size() < need) return;
    s_front.resize(need);
    std::memcpy(s_front.data(), base->bgra.data(), need);

    // Composite any visible secondary top-level windows (e.g. modal dialogs) in Z-order
    for (const auto& ov : overlays) {
      auto it = g_win_surfaces.find(ov.hwnd);
      if (it == g_win_surfaces.end() || it->second.w <= 0 || it->second.h <= 0) continue;
      const auto& os = it->second;
      int32_t ow = os.w, oh = os.h;
      int32_t rx = ov.rel_x, ry = ov.rel_y;
      if (rx + ow > bw) rx = std::max(0, bw - ow);
      if (ry + oh > bh) ry = std::max(0, bh - oh);
      if (rx < 0) rx = 0;
      if (ry < 0) ry = 0;
      int32_t cw = std::min(ow, bw - rx);
      int32_t ch = std::min(oh, bh - ry);
      if (cw <= 0 || ch <= 0) continue;
      for (int32_t y = 0; y < ch; ++y) {
        std::memcpy(s_front.data() + (static_cast<size_t>(ry + y) * bw + rx) * 4,
                    os.bgra.data() + static_cast<size_t>(y) * ow * 4,
                    static_cast<size_t>(cw) * 4);
      }
    }
  }
  if (bw <= 0 || bh <= 0) return;

#ifndef __ANDROID__
  if ((SDL_GetWindowFlags(win) & SDL_WINDOW_HIDDEN) != 0) SDL_ShowWindow(win);
#endif

  SDL_Renderer* s_ren = SDL_GetRenderer(win);
  if (!s_ren) {
    s_ren = SDL_CreateRenderer(win, nullptr);
    if (s_ren && !tas::is_active()) SDL_SetRenderVSync(s_ren, 1);
  }
  if (!s_ren) return;

  static SDL_Renderer* s_tex_ren = nullptr;
  static SDL_Texture*  s_tex = nullptr;
  static int32_t s_tex_w = 0, s_tex_h = 0;
  static uint64_t s_presents = 0;

  if (!s_tex || s_tex_ren != s_ren || s_tex_w != bw || s_tex_h != bh) {
    if (s_tex) SDL_DestroyTexture(s_tex);
    s_tex = SDL_CreateTexture(s_ren, SDL_PIXELFORMAT_XRGB8888, SDL_TEXTUREACCESS_STREAMING, bw, bh);
    s_tex_ren = s_ren;
    s_tex_w = bw; s_tex_h = bh;
    SDL_SetRenderLogicalPresentation(s_ren, bw, bh, SDL_LOGICAL_PRESENTATION_LETTERBOX);
  }
  if (!s_tex) return;

  SDL_UpdateTexture(s_tex, nullptr, s_front.data(), bw * 4);
  SDL_SetRenderDrawColor(s_ren, 0, 0, 0, 255);
  SDL_RenderClear(s_ren);
  SDL_RenderTexture(s_ren, s_tex, nullptr, nullptr);
  ++s_presents;
  if (tas::is_active()) {
    auto cb = [](void* ctx, const char* path) {
      if (SDL_Surface* surf = SDL_RenderReadPixels(static_cast<SDL_Renderer*>(ctx), nullptr)) {
        SDL_SavePNG(surf, path);
        SDL_DestroySurface(surf);
      }
    };
    tas::on_frame_presented_sdl(s_presents, cb, s_ren);
  }
  uint64_t t_p0 = perf::on_present_begin();
  SDL_RenderPresent(s_ren);
  uint64_t t_p1 = perf::on_present_begin();
  perf::on_present_end(t_p0, t_p1, t_p1, s_presents, 0);
  if (s_presents <= 5 || (s_presents % 60) == 0) {
    URN_INFO("gdi32", "Presented GDI frame #%llu (%dx%d)",
             static_cast<unsigned long long>(s_presents), bw, bh);
  }
}

void present_bgra32_to_window(uint32_t target_hwnd, const uint8_t* bits, int32_t bw, int32_t bh, int32_t stride,
                              int32_t src_x, int32_t top_src_y, int32_t dst_x, int32_t dst_y,
                              int32_t w, int32_t h, bool bottom_up, int32_t start_scan = 0, int32_t avail_lines = 0) {
  if (!bits || bw <= 0 || bh <= 0 || w <= 0 || h <= 0) return;
  if (avail_lines <= 0) avail_lines = bh;

  uint32_t root_hwnd = wm::root_toplevel_hwnd(target_hwnd);
  if (!root_hwnd) root_hwnd = wm::primary_hwnd();
  int32_t off_x = 0, off_y = 0;
  wm::get_child_offset_in_toplevel(target_hwnd, &off_x, &off_y);
  dst_x += off_x;
  dst_y += off_y;
  int32_t cw = 0, ch = 0;
  wm::get_client_rect(root_hwnd, &cw, &ch);

  bool flush_now = false;
  {
    std::lock_guard<std::mutex> lock(g_present_mtx);
    auto& surf = g_win_surfaces[root_hwnd];
    bool is_full_frame = (dst_x == 0 && dst_y == 0 && w == bw && h == bh && bh >= 120);
    int32_t target_w = surf.w;
    int32_t target_h = surf.h;
    if (is_full_frame || target_w <= 0 || target_h <= 0) {
      target_w = is_full_frame ? bw : std::max({cw, dst_x + w, bw});
      target_h = is_full_frame ? bh : std::max({ch, dst_y + h, bh});
    } else {
      target_w = std::max(target_w, dst_x + w);
      target_h = std::max(target_h, dst_y + h);
    }
    if (target_w != surf.w || target_h != surf.h) {
      std::vector<uint8_t> resized(static_cast<size_t>(target_w) * static_cast<size_t>(target_h) * 4, 0);
      int32_t copy_w = std::min(surf.w, target_w);
      int32_t copy_h = std::min(surf.h, target_h);
      for (int32_t y = 0; y < copy_h; ++y) {
        std::memcpy(resized.data() + static_cast<size_t>(y) * target_w * 4,
                    surf.bgra.data() + static_cast<size_t>(y) * surf.w * 4,
                    static_cast<size_t>(copy_w) * 4);
      }
      surf.bgra.swap(resized);
      surf.w = target_w;
      surf.h = target_h;
    }

    for (int32_t row = 0; row < h; ++row) {
      int32_t dy = dst_y + row;
      if (dy < 0 || dy >= surf.h) continue;
      int32_t sy_idx = bottom_up ? ((bh - 1 - (top_src_y + row)) - start_scan) : (top_src_y + row);
      if (sy_idx < 0 || sy_idx >= avail_lines) continue;
      int32_t dx0 = dst_x, sx0 = src_x, copy_w = w;
      if (dx0 < 0) { sx0 -= dx0; copy_w += dx0; dx0 = 0; }
      if (sx0 < 0) { dx0 -= sx0; copy_w += sx0; sx0 = 0; }
      copy_w = std::min({copy_w, surf.w - dx0, bw - sx0});
      if (copy_w <= 0) continue;
      const uint8_t* src_p = bits + static_cast<size_t>(sy_idx) * stride + sx0 * 4;
      uint8_t*       dst_p = surf.bgra.data() + (static_cast<size_t>(dy) * surf.w + dx0) * 4;
      std::memcpy(dst_p, src_p, static_cast<size_t>(copy_w) * 4);
    }
    flush_now = is_full_frame;
  }
  g_pending_dirty.store(true, std::memory_order_release);

  // Only present synchronously on a single-call full-frame blit; partial/strip updates
  // (e.g. Kirikiri 2's 120x 8-pixel strips per frame) coalesce in RAM and present atomically
  // once at EndPaint / GdiFlush / message-pump boundary!
  uint32_t cur_tid = static_cast<uint32_t>(syscall(SYS_gettid));
  uint32_t main_tid = wm::get_window_owner_tid(wm::primary_hwnd());
  if (main_tid == 0 || cur_tid == main_tid) {
    if (flush_now) flush_pending_gdi_present_impl();
  } else {
    wm::wake_sdl_event_loop();
  }
}

uint32_t gdi32_BitBlt(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t hdc_dst = a[0], hdc_src = a[5];
  int32_t dx = static_cast<int32_t>(a[1]), dy = static_cast<int32_t>(a[2]);
  int32_t w  = static_cast<int32_t>(a[3]), h  = static_cast<int32_t>(a[4]);
  int32_t sx = static_cast<int32_t>(a[6]), sy = static_cast<int32_t>(a[7]);
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* sdc = find_gdi_dc_locked(hdc_src);
  if (!sdc || !sdc->selected_bmp) return 1;
  auto* so = find_gdi_obj_locked(sdc->selected_bmp);
  if (!so || so->kind != GdiObjKind::Bitmap || !so->bmp.bits) return 1;
  const auto& sb = so->bmp;

  uint32_t dst_hwnd = 0;
  if (is_window_dc32(hdc_dst, &dst_hwnd)) {
    present_bgra32_to_window(dst_hwnd, sb.bits, sb.width, sb.height, sb.stride, sx, sy, dx, dy, w, h, sb.bottom_up);
    return 1;
  }
  if (auto* ddc = find_gdi_dc_locked(hdc_dst); ddc && ddc->selected_bmp) {
    if (auto* dob = find_gdi_obj_locked(ddc->selected_bmp); dob && dob->kind == GdiObjKind::Bitmap && dob->bmp.bits) {
      auto& db = dob->bmp;
      if (dx < 0) { sx -= dx; w += dx; dx = 0; }
      if (dy < 0) { sy -= dy; h += dy; dy = 0; }
      if (sx < 0) { dx -= sx; w += sx; sx = 0; }
      if (sy < 0) { dy -= sy; h += sy; sy = 0; }
      int32_t cw = std::min({w, sb.width - sx, db.width - dx});
      int32_t ch = std::min({h, sb.height - sy, db.height - dy});
      if (cw > 0 && ch > 0 && sb.bpp == db.bpp && (sb.bpp == 8 || sb.bpp == 16 || sb.bpp == 24 || sb.bpp == 32)) {
        int32_t bpp_bytes = sb.bpp / 8;
        for (int32_t y = 0; y < ch; ++y) {
          int32_t srow = sb.bottom_up ? (sb.height - 1 - (sy + y)) : (sy + y);
          int32_t drow = db.bottom_up ? (db.height - 1 - (dy + y)) : (dy + y);
          std::memcpy(db.bits + drow * db.stride + dx * bpp_bytes,
                      sb.bits + srow * sb.stride + sx * bpp_bytes,
                      static_cast<size_t>(cw * bpp_bytes));
        }
      }
    }
  }
  return 1;
}

uint32_t gdi32_StretchBlt(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* sdc = find_gdi_dc_locked(a[5]);
  if (!sdc || !sdc->selected_bmp) return 1;
  auto* so = find_gdi_obj_locked(sdc->selected_bmp);
  if (!so || so->kind != GdiObjKind::Bitmap || !so->bmp.bits) return 1;
  const auto& sb = so->bmp;
  uint32_t dst_hwnd = 0;
  if (is_window_dc32(a[0], &dst_hwnd)) {
    present_bgra32_to_window(dst_hwnd, sb.bits, sb.width, sb.height, sb.stride,
                             static_cast<int32_t>(a[6]), static_cast<int32_t>(a[7]),
                             static_cast<int32_t>(a[1]), static_cast<int32_t>(a[2]),
                             static_cast<int32_t>(a[3]), static_cast<int32_t>(a[4]), sb.bottom_up);
  }
  return 1;
}

uint32_t gdi32_SetDIBitsToDevice(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t dst_hwnd = 0;
  if (is_window_dc32(a[0], &dst_hwnd) && a[9] && a[10]) {
    const auto* bmi = static_cast<const uint32_t*>(p32(a[10]));
    int32_t bw = static_cast<int32_t>(bmi[1]), raw_h = static_cast<int32_t>(bmi[2]), bh = std::abs(raw_h);
    int32_t h = static_cast<int32_t>(a[4]);
    int32_t src_y = static_cast<int32_t>(a[6]);
    int32_t top_src_y = (raw_h > 0) ? (bh - src_y - h) : src_y;
    present_bgra32_to_window(dst_hwnd, static_cast<const uint8_t*>(p32(a[9])), bw, bh, bw * 4,
                             static_cast<int32_t>(a[5]), top_src_y,
                             static_cast<int32_t>(a[1]), static_cast<int32_t>(a[2]),
                             static_cast<int32_t>(a[3]), h,
                             raw_h > 0, static_cast<int32_t>(a[7]), static_cast<int32_t>(a[8]));
  }
  return a[8];
}

uint32_t gdi32_StretchDIBits(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t dst_hwnd = 0;
  if (is_window_dc32(a[0], &dst_hwnd) && a[9] && a[10]) {
    const auto* bmi = static_cast<const uint32_t*>(p32(a[10]));
    int32_t bw = static_cast<int32_t>(bmi[1]), raw_h = static_cast<int32_t>(bmi[2]), bh = std::abs(raw_h);
    int32_t sh = static_cast<int32_t>(a[8]);
    int32_t src_y = static_cast<int32_t>(a[6]);
    int32_t top_src_y = (raw_h > 0) ? (bh - src_y - sh) : src_y;
    present_bgra32_to_window(dst_hwnd, static_cast<const uint8_t*>(p32(a[9])), bw, bh, bw * 4,
                             static_cast<int32_t>(a[5]), top_src_y,
                             static_cast<int32_t>(a[1]), static_cast<int32_t>(a[2]),
                             static_cast<int32_t>(a[7]), sh, raw_h > 0);
  }
  return a[8];
}

uint32_t gdi32_GdiFlush(const uint32_t*, cpu::Guest32Regs*) {
  uint32_t cur_tid = static_cast<uint32_t>(syscall(SYS_gettid));
  uint32_t main_tid = wm::get_window_owner_tid(wm::primary_hwnd());
  if (main_tid == 0 || cur_tid == main_tid) flush_pending_gdi_present_impl();
  else wm::wake_sdl_event_loop();
  return 1;
}
uint32_t vfw_DrawDibOpen(const uint32_t*, cpu::Guest32Regs*) { return 0x00D1B001u; }
uint32_t vfw_DrawDibClose(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t vfw_DrawDibDraw(const uint32_t* a, cpu::Guest32Regs*) {
  // BOOL DrawDibDraw(hdd, hdc, xDst, yDst, dxDst, dyDst, lpbi, lpBits, xSrc, ySrc, dxSrc, dySrc, wFlags)
  if (!a[6]) return 1;
  uint32_t dst_hwnd = 0;
  if (!is_window_dc32(a[1], &dst_hwnd)) dst_hwnd = wm::primary_hwnd();
  const auto* bmi = static_cast<const uint32_t*>(p32(a[6]));
  int32_t bw = static_cast<int32_t>(bmi[1]), raw_h = static_cast<int32_t>(bmi[2]), bh = std::abs(raw_h);
  uint16_t bpp = static_cast<uint16_t>(bmi[3] >> 16);
  const auto* bits = a[7] ? static_cast<const uint8_t*>(p32(a[7]))
                          : (static_cast<const uint8_t*>(p32(a[6])) + bmi[0]);
  if (bw <= 0 || bh <= 0 || !bits) return 1;
  int32_t sx = static_cast<int32_t>(a[8]), sy = static_cast<int32_t>(a[9]);
  int32_t sw = static_cast<int32_t>(a[10]), sh = static_cast<int32_t>(a[11]);
  if (sw <= 0) sw = bw;
  if (sh <= 0) sh = bh;
  if (bpp == 32) {
    present_bgra32_to_window(dst_hwnd, bits, bw, bh, bw * 4, sx, sy,
                             static_cast<int32_t>(a[2]), static_cast<int32_t>(a[3]), sw, sh, raw_h > 0);
  } else if (bpp == 24) {
    int32_t src_stride = ((bw * 3) + 3) & ~3;
    std::vector<uint8_t> tmp(static_cast<size_t>(bw) * bh * 4);
    for (int32_t y = 0; y < bh; ++y) {
      const uint8_t* sr = bits + y * src_stride;
      uint8_t* dr = tmp.data() + y * bw * 4;
      for (int32_t x = 0; x < bw; ++x) {
        dr[x * 4 + 0] = sr[x * 3 + 0];
        dr[x * 4 + 1] = sr[x * 3 + 1];
        dr[x * 4 + 2] = sr[x * 3 + 2];
        dr[x * 4 + 3] = 0xFF;
      }
    }
    present_bgra32_to_window(dst_hwnd, tmp.data(), bw, bh, bw * 4, sx, sy,
                             static_cast<int32_t>(a[2]), static_cast<int32_t>(a[3]), sw, sh, raw_h > 0);
  } else if (bpp == 16) {
    int32_t src_stride = ((bw * 2) + 3) & ~3;
    std::vector<uint8_t> tmp(static_cast<size_t>(bw) * bh * 4);
    for (int32_t y = 0; y < bh; ++y) {
      const auto* sr = reinterpret_cast<const uint16_t*>(bits + y * src_stride);
      uint8_t* dr = tmp.data() + y * bw * 4;
      for (int32_t x = 0; x < bw; ++x) {
        uint16_t p = sr[x];
        dr[x * 4 + 0] = static_cast<uint8_t>((p & 0x1F) << 3);
        dr[x * 4 + 1] = static_cast<uint8_t>(((p >> 5) & 0x1F) << 3);
        dr[x * 4 + 2] = static_cast<uint8_t>(((p >> 10) & 0x1F) << 3);
        dr[x * 4 + 3] = 0xFF;
      }
    }
    present_bgra32_to_window(dst_hwnd, tmp.data(), bw, bh, bw * 4, sx, sy,
                             static_cast<int32_t>(a[2]), static_cast<int32_t>(a[3]), sw, sh, raw_h > 0);
  }
  return 1;
}

} // namespace

uint32_t make_window_dc32(uint32_t hwnd) {
  if (hwnd >= 0x00100000u && hwnd < 0x00200000u) {
    return 0x00E00000u | (hwnd & 0x000FFFFFu);
  }
  return 0x00DC0001u;
}

void mark_gdi_scene_dirty() {
  g_pending_dirty.store(true, std::memory_order_release);
}

void destroy_gdi_window_surface(uint32_t hwnd) {
  {
    std::lock_guard<std::mutex> lock(g_present_mtx);
    g_win_surfaces.erase(hwnd);
  }
  g_pending_dirty.store(true, std::memory_order_release);
}

void flush_pending_gdi_present() {
  flush_pending_gdi_present_impl();
}

bool fill_wow32_gdi_rect(uint32_t hdc, const int32_t* rect4, uint32_t hbrush) {
  if (!rect4) return false;
  uint32_t color = 0x00FFFFFFu;
  if (hbrush > 0 && hbrush <= 31) {
    uint32_t ca[1] = {hbrush - 1};
    color = invoke_wow32_user32_w("GetSysColor", ca, nullptr);
  }
  std::lock_guard<std::mutex> lock(gdi_mutex());
  if (hbrush > 31) {
    if (auto* b = find_gdi_obj_locked(hbrush); b && b->kind == GdiObjKind::Brush) {
      color = b->brush_color;
    }
  }
  auto* dc = find_gdi_dc_locked(hdc);
  if (!dc || !dc->selected_bmp) return true;
  auto* o = find_gdi_obj_locked(dc->selected_bmp);
  if (!o || o->kind != GdiObjKind::Bitmap || !o->bmp.bits || o->bmp.bpp != 32) return true;
  const auto& b = o->bmp;
  int32_t x0 = std::clamp(rect4[0], 0, b.width),  y0 = std::clamp(rect4[1], 0, b.height);
  int32_t x1 = std::clamp(rect4[2], 0, b.width),  y1 = std::clamp(rect4[3], 0, b.height);
  uint8_t cb = static_cast<uint8_t>((color >> 16) & 0xFF);
  uint8_t cg = static_cast<uint8_t>((color >> 8) & 0xFF);
  uint8_t cr = static_cast<uint8_t>(color & 0xFF);
  for (int32_t y = y0; y < y1; ++y) {
    uint8_t* row = b.bits + y * b.stride + x0 * 4;
    for (int32_t x = x0; x < x1; ++x, row += 4) {
      row[0] = cb; row[1] = cg; row[2] = cr; row[3] = 0xFF;
    }
  }
  return true;
}

void register_wow32_gdi32() {
  gdi32_impl::register_wow32_gdi32_font();
  gdi32_impl::register_wow32_gdi32_draw();
  reg32_custom("gdi32.dll", "CreateCompatibleDC",      1, gdi32_CreateCompatibleDC);
  reg32_custom("gdi32.dll", "DeleteDC",                1, gdi32_DeleteDC);
  reg32_custom("gdi32.dll", "GetDeviceCaps",           2, gdi32_GetDeviceCaps);
  reg32_custom("gdi32.dll", "GetStockObject",          1, gdi32_GetStockObject);
  reg32_custom("gdi32.dll", "SelectObject",            2, gdi32_SelectObject);
  reg32_custom("gdi32.dll", "DeleteObject",            1, gdi32_DeleteObject);
  reg32_custom("gdi32.dll", "CreateDIBSection",        6, gdi32_CreateDIBSection);
  reg32_custom("gdi32.dll", "CreateCompatibleBitmap",  3, gdi32_CreateCompatibleBitmap);
  reg32_custom("gdi32.dll", "SetBkMode",               2, gdi32_SetBkMode);
  reg32_custom("gdi32.dll", "SetTextColor",            2, gdi32_SetTextColor);
  reg32_custom("gdi32.dll", "SetBkColor",              2, gdi32_SetBkColor);
  reg32_custom("gdi32.dll", "CreateSolidBrush",        1, gdi32_CreateSolidBrush);
  reg32_custom("gdi32.dll", "CreateRectRgn",           4, gdi32_CreateRectRgn);
  reg32_custom("gdi32.dll", "CombineRgn",              4, gdi32_CombineRgn);
  reg32_custom("gdi32.dll", "ExtCreateRegion",         3, gdi32_ExtCreateRegion);
  reg32_custom("gdi32.dll", "SetPixel",                4, gdi32_SetPixel);
  reg32_custom("gdi32.dll", "GetPixel",                3, gdi32_GetPixel);
  reg32_custom("gdi32.dll", "CreateBitmap",            5, gdi32_CreateBitmap);
  reg32_custom("gdi32.dll", "CreateDIBitmap",          6, gdi32_CreateDIBitmap);
  reg32_custom("gdi32.dll", "GetObjectW",              3, gdi32_GetObjectW);
  reg32_custom("gdi32.dll", "BitBlt",                  9, gdi32_BitBlt);
  reg32_custom("gdi32.dll", "StretchBlt",             11, gdi32_StretchBlt);
  reg32_custom("gdi32.dll", "SetDIBitsToDevice",      12, gdi32_SetDIBitsToDevice);
  reg32_custom("gdi32.dll", "StretchDIBits",          13, gdi32_StretchDIBits);
  reg32_custom("gdi32.dll", "GdiFlush",                0, gdi32_GdiFlush);

  reg32_custom("msvfw32.dll", "DrawDibOpen",           0, vfw_DrawDibOpen);
  reg32_custom("msvfw32.dll", "DrawDibClose",          1, vfw_DrawDibClose);
  reg32_custom("msvfw32.dll", "DrawDibDraw",          13, vfw_DrawDibDraw);
}

} // namespace urn::win32
