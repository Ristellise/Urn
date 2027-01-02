#include "ashes/gpu/gdi_internal.hpp"
#include "ashes/gpu/surface_upload.hpp"
#include "ashes/wm/wm_core.hpp"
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
static bool is_screen_or_window_dc_handle(uint32_t hdc) {
  return hdc == 0x00DC0001u || (hdc & 0xFFF00000u) == 0x00E00000u;
}

GdiDC* find_gdi_dc_locked(uint32_t hdc) {
  auto it = g_dcs.find(hdc);
  if (it != g_dcs.end()) return it->second;
  if (is_screen_or_window_dc_handle(hdc)) {
    auto* dc = new GdiDC();
    g_dcs[hdc] = dc;
    return dc;
  }
  return nullptr;
}

uint32_t gdi_create_compatible_dc_core() {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  uint32_t h = g_next_dc++;
  g_dcs[h] = new GdiDC();
  return h;
}

uint32_t create_external_surface_dc(uint8_t* bgra_bits, int32_t width, int32_t height,
                                    int32_t stride, uint32_t* out_hbmp) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* o = new GdiObj{};
  o->kind = GdiObjKind::Bitmap;
  o->bmp.width = width;
  o->bmp.height = height;
  o->bmp.stride = stride;
  o->bmp.bpp = 32;
  o->bmp.bits = bgra_bits;
  o->bmp.bottom_up = false;
  o->bmp.external_bits = true;
  uint32_t hbmp = alloc_gdi_obj(o);
  auto* dc = new GdiDC();
  dc->selected_bmp = hbmp;
  uint32_t hdc = g_next_dc++;
  g_dcs[hdc] = dc;
  if (out_hbmp) *out_hbmp = hbmp;
  return hdc;
}

void destroy_external_surface_dc(uint32_t hdc, uint32_t hbmp) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  if (hdc) {
    if (auto it = g_dcs.find(hdc); it != g_dcs.end()) {
      delete it->second;
      g_dcs.erase(it);
    }
  }
  if (hbmp) {
    if (auto it = g_objs.find(hbmp); it != g_objs.end()) {
      delete it->second;
      g_objs.erase(it);
    }
  }
}

bool gdi_delete_dc_core(uint32_t hdc) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  if (is_screen_or_window_dc_handle(hdc)) return true;
  if (auto it = g_dcs.find(hdc); it != g_dcs.end()) {
    delete it->second;
    g_dcs.erase(it);
  }
  return true;
}

int32_t gdi_get_device_caps_core(uint32_t /*hdc*/, int32_t idx) {
  switch (idx) {
    case 8:   return wm::query_display_metrics().mon_w; // HORZRES
    case 10:  return wm::query_display_metrics().mon_h; // VERTRES
    case 12:  return 32;  // BITSPIXEL
    case 14:  return 1;   // PLANES
    case 24:  return 24;  // NUMCOLORS / SIZEPALETTE fallback
    case 88:  return 96;  // LOGPIXELSX
    case 90:  return 96;  // LOGPIXELSY
    case 116: return wm::query_display_metrics().hz;    // VREFRESH
    default:  return 0;
  }
}

uint32_t gdi_get_stock_object_core(int32_t idx) {
  return 0x006D0001u + (static_cast<uint32_t>(idx) & 0xFFu);
}

uint32_t gdi_select_object_core(uint32_t hdc, uint32_t hobj) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* dc = find_gdi_dc_locked(hdc);
  if (!dc) return 0;
  auto* obj = find_gdi_obj_locked(hobj);
  if (!obj) {
    // Stock brush / pen / font restoration
    if (hobj >= 0x006D0001u && hobj <= 0x006D0006u) {
      uint32_t prev = dc->selected_brush;
      dc->selected_brush = hobj;
      return prev ? prev : 0x006D0001u;
    }
    if (hobj >= 0x006D0007u && hobj <= 0x006D0009u) {
      uint32_t prev = dc->selected_pen;
      dc->selected_pen = hobj;
      return prev ? prev : 0x006D0008u;
    }
    if (hobj == 0x006D000Eu || (hobj >= 0x006D000Bu && hobj <= 0x006D0012u)) {
      uint32_t prev = dc->selected_font;
      dc->selected_font = 0;
      return prev ? prev : 0x006D000Eu;
    }
    return 0x006D0001u;
  }
  uint32_t prev = 0;
  if (obj->kind == GdiObjKind::Bitmap)      { prev = dc->selected_bmp;   dc->selected_bmp   = hobj; }
  else if (obj->kind == GdiObjKind::Font)   { prev = dc->selected_font;  dc->selected_font  = hobj; return prev ? prev : 0x006D000Eu; }
  else if (obj->kind == GdiObjKind::Brush)  { prev = dc->selected_brush; dc->selected_brush = hobj; }
  else if (obj->kind == GdiObjKind::Pen)    { prev = dc->selected_pen;   dc->selected_pen   = hobj; }
  else if (obj->kind == GdiObjKind::Region) { dc->clip_rgn = hobj; return 2u; /*SIMPLEREGION*/ }
  return prev ? prev : 0x006D0001u;
}

bool gdi_delete_object_core(uint32_t hobj) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto it = g_objs.find(hobj);
  if (it == g_objs.end()) return true;
  GdiObj* o = it->second;
  if (o->kind == GdiObjKind::Bitmap && o->bmp.bits && !o->bmp.external_bits) low32_free(o->bmp.bits);
  if (o->kind == GdiObjKind::Font && o->font.ft_face) FT_Done_Face(o->font.ft_face);
  delete o;
  g_objs.erase(it);
  return true;
}

uint32_t gdi_get_current_object_core(uint32_t hdc, uint32_t obj_type) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* dc = find_gdi_dc_locked(hdc);
  if (!dc) return 0x006D0001u;
  switch (obj_type) {
    case 1: return dc->selected_pen   ? dc->selected_pen   : 0x006D0008u; // OBJ_PEN
    case 2: return dc->selected_brush ? dc->selected_brush : 0x006D0001u; // OBJ_BRUSH
    case 5: return dc->selected_pal   ? dc->selected_pal   : 0x006D0010u; // OBJ_PAL
    case 6: return dc->selected_font  ? dc->selected_font  : 0x006D000Eu; // OBJ_FONT
    case 7: return dc->selected_bmp   ? dc->selected_bmp   : 0x006D0001u; // OBJ_BITMAP
    default: return 0x006D0001u;
  }
}

uint32_t gdi_get_object_type_core(uint32_t h) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  if (is_screen_or_window_dc_handle(h)) return 3u; // OBJ_DC
  if (g_dcs.find(h) != g_dcs.end()) return 10u; // OBJ_MEMDC
  if (auto* o = find_gdi_obj_locked(h)) {
    switch (o->kind) {
      case GdiObjKind::Pen:     return 1u;  // OBJ_PEN
      case GdiObjKind::Brush:   return 2u;  // OBJ_BRUSH
      case GdiObjKind::Palette: return 5u;  // OBJ_PAL
      case GdiObjKind::Font:    return 6u;  // OBJ_FONT
      case GdiObjKind::Bitmap:  return 7u;  // OBJ_BITMAP
      case GdiObjKind::Region:  return 8u;  // OBJ_REGION
    }
  }
  return 0u;
}

uint32_t gdi_create_solid_brush_core(uint32_t color) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* obj = new GdiObj{};
  obj->kind = GdiObjKind::Brush;
  obj->brush_color = color;
  return alloc_gdi_obj(obj);
}

uint32_t gdi_create_pen_core(int32_t /*style*/, int32_t /*width*/, uint32_t color) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* obj = new GdiObj{};
  obj->kind = GdiObjKind::Pen;
  obj->brush_color = color;
  return alloc_gdi_obj(obj);
}

uint32_t gdi_create_rect_rgn_core(int32_t l, int32_t t, int32_t r, int32_t b) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* obj = new GdiObj{};
  obj->kind = GdiObjKind::Region;
  obj->rgn_rect[0] = l; obj->rgn_rect[1] = t; obj->rgn_rect[2] = r; obj->rgn_rect[3] = b;
  return alloc_gdi_obj(obj);
}

uint32_t gdi_create_compatible_bitmap_core(int32_t w, int32_t h) {
  w = std::max(1, w);
  h = std::max(1, h);
  int32_t stride = w * 4;
  auto* bits = static_cast<uint8_t*>(low32_calloc(1, static_cast<size_t>(stride) * static_cast<size_t>(h)));
  auto* obj = new GdiObj{};
  obj->kind = GdiObjKind::Bitmap;
  obj->bmp = GdiBitmap{w, h, stride, 32, bits};
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  return alloc_gdi_obj(obj);
}

uint32_t gdi_create_bitmap_core(int32_t w, int32_t h, uint32_t planes, uint32_t bits_per_pixel, const uint8_t* bits_src) {
  w = std::max(1, w);
  h = std::max(1, h);
  uint16_t bpp = static_cast<uint16_t>(std::max<uint32_t>(1, planes * bits_per_pixel));
  int32_t stride = ((w * bpp + 31) / 32) * 4;
  auto* bits = static_cast<uint8_t*>(low32_calloc(1, static_cast<size_t>(stride) * static_cast<size_t>(h)));
  if (bits && bits_src) std::memcpy(bits, bits_src, static_cast<size_t>(stride) * static_cast<size_t>(h));
  auto* obj = new GdiObj{};
  obj->kind = GdiObjKind::Bitmap;
  obj->bmp = GdiBitmap{w, h, stride, bpp, bits};
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  return alloc_gdi_obj(obj);
}

uint32_t gdi_create_dib_section_core(const uint32_t* bmi, uint8_t** out_bits) {
  if (!bmi) return 0;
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
  if (out_bits) *out_bits = bits;
  return handle;
}

int32_t gdi_set_bk_mode_core(uint32_t hdc, int32_t mode) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* dc = find_gdi_dc_locked(hdc);
  if (!dc) return 1;
  int32_t prev = dc->bk_mode;
  dc->bk_mode = mode;
  return prev;
}
int32_t gdi_get_bk_mode_core(uint32_t hdc) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* dc = find_gdi_dc_locked(hdc);
  return dc ? dc->bk_mode : 1;
}
uint32_t gdi_set_text_color_core(uint32_t hdc, uint32_t color) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* dc = find_gdi_dc_locked(hdc);
  if (!dc) return 0;
  uint32_t prev = dc->text_color;
  dc->text_color = color;
  return prev;
}
uint32_t gdi_get_text_color_core(uint32_t hdc) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* dc = find_gdi_dc_locked(hdc);
  return dc ? dc->text_color : 0x00FFFFFFu;
}
uint32_t gdi_set_bk_color_core(uint32_t hdc, uint32_t color) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* dc = find_gdi_dc_locked(hdc);
  if (!dc) return 0;
  uint32_t prev = dc->bk_color;
  dc->bk_color = color;
  return prev;
}
uint32_t gdi_get_bk_color_core(uint32_t hdc) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* dc = find_gdi_dc_locked(hdc);
  return dc ? dc->bk_color : 0u;
}
uint32_t gdi_set_text_align_core(uint32_t hdc, uint32_t align) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* dc = find_gdi_dc_locked(hdc);
  if (!dc) return 0;
  uint32_t prev = dc->text_align;
  dc->text_align = align;
  return prev;
}
uint32_t gdi_get_text_align_core(uint32_t hdc) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* dc = find_gdi_dc_locked(hdc);
  return dc ? dc->text_align : 0u;
}

} // namespace gdi32_impl

namespace {

using namespace gdi32_impl;

uint32_t gdi32_CreateDIBSection(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  uint8_t* bits = nullptr;
  uint32_t h = gdi_create_dib_section_core(static_cast<const uint32_t*>(p32(a[1])), &bits);
  if (h && a[3]) *static_cast<uint32_t*>(p32(a[3])) = to32(bits);
  return h;
}

uint32_t gdi32_CreateRectRgnIndirect(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return gdi_create_rect_rgn_core(0, 0, 0, 0);
  const auto* r = static_cast<const int32_t*>(p32(a[0]));
  return gdi_create_rect_rgn_core(r[0], r[1], r[2], r[3]);
}
uint32_t gdi32_SetRectRgn(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  if (auto* o = find_gdi_obj_locked(a[0]); o && o->kind == GdiObjKind::Region) {
    o->rgn_rect[0] = static_cast<int32_t>(a[1]); o->rgn_rect[1] = static_cast<int32_t>(a[2]);
    o->rgn_rect[2] = static_cast<int32_t>(a[3]); o->rgn_rect[3] = static_cast<int32_t>(a[4]);
    return 1;
  }
  return 0;
}
uint32_t gdi32_OffsetRgn(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  if (auto* o = find_gdi_obj_locked(a[0]); o && o->kind == GdiObjKind::Region) {
    o->rgn_rect[0] += static_cast<int32_t>(a[1]); o->rgn_rect[2] += static_cast<int32_t>(a[1]);
    o->rgn_rect[1] += static_cast<int32_t>(a[2]); o->rgn_rect[3] += static_cast<int32_t>(a[2]);
    return 2u; // SIMPLEREGION
  }
  return 1u;
}
uint32_t gdi32_PtInRegion(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  if (auto* o = find_gdi_obj_locked(a[0]); o && o->kind == GdiObjKind::Region) {
    int32_t x = static_cast<int32_t>(a[1]), y = static_cast<int32_t>(a[2]);
    return (x >= o->rgn_rect[0] && x < o->rgn_rect[2] && y >= o->rgn_rect[1] && y < o->rgn_rect[3]) ? 1u : 0u;
  }
  return 0u;
}
uint32_t gdi32_RectInRegion(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  if (auto* o = find_gdi_obj_locked(a[0]); o && o->kind == GdiObjKind::Region && a[1]) {
    const auto* r = static_cast<const int32_t*>(p32(a[1]));
    return (r[0] < o->rgn_rect[2] && r[2] > o->rgn_rect[0] && r[1] < o->rgn_rect[3] && r[3] > o->rgn_rect[1]) ? 1u : 0u;
  }
  return 0u;
}
uint32_t gdi32_CombineRgn(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* dst = find_gdi_obj_locked(a[0]);
  auto* s1  = find_gdi_obj_locked(a[1]);
  if (dst && dst->kind == GdiObjKind::Region && s1 && s1->kind == GdiObjKind::Region) {
    std::memcpy(dst->rgn_rect, s1->rgn_rect, 16);
  }
  return 2u;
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
  bool dirty = false;
  int32_t dx0 = 0, dy0 = 0, dx1 = 0, dy1 = 0;

  void mark_dirty(int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    x0 = std::clamp(x0, 0, w); y0 = std::clamp(y0, 0, h);
    x1 = std::clamp(x1, 0, w); y1 = std::clamp(y1, 0, h);
    if (x1 <= x0 || y1 <= y0) return;
    if (!dirty) {
      dx0 = x0; dy0 = y0; dx1 = x1; dy1 = y1;
      dirty = true;
    } else {
      dx0 = std::min(dx0, x0); dy0 = std::min(dy0, y0);
      dx1 = std::max(dx1, x1); dy1 = std::max(dy1, y1);
    }
  }
};

std::mutex                                      g_present_mtx;
std::unordered_map<uint32_t, GdiWindowSurface>  g_win_surfaces;
struct DShowVideoOverlay {
  bool                 active = false;
  int32_t              w = 0;
  int32_t              h = 0;
  std::vector<uint8_t> bgra;
};
DShowVideoOverlay                               g_dshow_overlay;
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
  uint32_t prim_hwnd = wm::primary_hwnd();
  auto overlays = wm::get_visible_overlay_windows();

  static std::vector<uint8_t> s_front;
  int32_t bw = 0, bh = 0;
  int32_t dirty_x0 = 0, dirty_y0 = 0, dirty_x1 = 0, dirty_y1 = 0;
  bool has_dirty_rect = false;
  uint32_t base_hwnd = prim_hwnd;
  {
    std::lock_guard<std::mutex> lock(g_present_mtx);
    GdiWindowSurface* base = nullptr;
    if (auto it = g_win_surfaces.find(prim_hwnd); it != g_win_surfaces.end() && it->second.w > 0 && it->second.h > 0) {
      base = &it->second;
      base_hwnd = prim_hwnd;
    } else {
      for (auto& [hw, surf] : g_win_surfaces) {
        if (surf.w > 0 && surf.h > 0 && (!base || surf.w * surf.h > base->w * base->h)) {
          base = &surf;
          base_hwnd = hw;
        }
      }
    }
    if (!base) return;
    bw = base->w;
    bh = base->h;
    size_t need = static_cast<size_t>(bw) * static_cast<size_t>(bh) * 4;
    if (base->bgra.size() < need) return;
    if (s_front.size() != need) {
      s_front.resize(need);
      std::memcpy(s_front.data(), base->bgra.data(), need);
      dirty_x0 = 0; dirty_y0 = 0; dirty_x1 = bw; dirty_y1 = bh;
      has_dirty_rect = true;
    } else if (base->dirty && base->dx1 > base->dx0 && base->dy1 > base->dy0) {
      dirty_x0 = base->dx0; dirty_y0 = base->dy0; dirty_x1 = base->dx1; dirty_y1 = base->dy1;
      has_dirty_rect = true;
      for (int32_t y = dirty_y0; y < dirty_y1; ++y) {
        size_t row_off = (static_cast<size_t>(y) * bw + dirty_x0) * 4u;
        std::memcpy(s_front.data() + row_off, base->bgra.data() + row_off,
                    static_cast<size_t>(dirty_x1 - dirty_x0) * 4u);
      }
    } else {
      std::memcpy(s_front.data(), base->bgra.data(), need);
      dirty_x0 = 0; dirty_y0 = 0; dirty_x1 = bw; dirty_y1 = bh;
      has_dirty_rect = true;
    }
    base->dirty = false;
    base->dx0 = base->dy0 = base->dx1 = base->dy1 = 0;

    // Composite active DirectShow IVideoWindow child overlay on top of parent GDI canvas
    // (matches Windows WS_CHILD IVideoWindow Z-order and prevents background BitBlt flicker!).
    if (g_dshow_overlay.active && g_dshow_overlay.w > 0 && g_dshow_overlay.h > 0 &&
        g_dshow_overlay.bgra.size() >= static_cast<size_t>(g_dshow_overlay.w) * g_dshow_overlay.h * 4) {
      if (g_dshow_overlay.w == bw && g_dshow_overlay.h == bh) {
        std::memcpy(s_front.data(), g_dshow_overlay.bgra.data(), need);
      } else {
        for (int32_t y = 0; y < bh; ++y) {
          int32_t sy = static_cast<int32_t>((static_cast<int64_t>(y) * g_dshow_overlay.h) / bh);
          const uint8_t* srow = g_dshow_overlay.bgra.data() + static_cast<size_t>(sy) * g_dshow_overlay.w * 4;
          uint8_t* drow = s_front.data() + static_cast<size_t>(y) * bw * 4;
          for (int32_t x = 0; x < bw; ++x) {
            int32_t sx = static_cast<int32_t>((static_cast<int64_t>(x) * g_dshow_overlay.w) / bw);
            std::memcpy(drow + x * 4, srow + sx * 4, 4);
          }
        }
      }
      dirty_x0 = 0; dirty_y0 = 0; dirty_x1 = bw; dirty_y1 = bh;
      has_dirty_rect = true;
    }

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
      dirty_x0 = 0; dirty_y0 = 0; dirty_x1 = bw; dirty_y1 = bh;
      has_dirty_rect = true;
    }
  }
  if (bw <= 0 || bh <= 0) return;

  auto* win = wm::sdl_window_for_hwnd(base_hwnd);
  if (!win) return;

#ifndef __ANDROID__
  if ((SDL_GetWindowFlags(win) & SDL_WINDOW_HIDDEN) != 0) SDL_ShowWindow(win);
#endif

  SDL_Renderer* s_ren = SDL_GetRenderer(win);
  if (!s_ren) {
    s_ren = SDL_CreateRenderer(win, nullptr);
    if (s_ren && !tas::is_active()) SDL_SetRenderVSync(s_ren, 1);
  }
  if (!s_ren) return;

  static urn::gpu::StreamingSurface2D s_surf;
  static SDL_Renderer* s_lp_ren = nullptr;
  static int32_t s_lp_w = 0, s_lp_h = 0;
  static uint64_t s_presents = 0;

  if (s_lp_ren != s_ren || s_lp_w != bw || s_lp_h != bh) {
    SDL_SetRenderLogicalPresentation(s_ren, bw, bh, SDL_LOGICAL_PRESENTATION_LETTERBOX);
    s_lp_ren = s_ren;
    s_lp_w = bw; s_lp_h = bh;
    s_surf.mark_dirty_full(bw, bh);
  } else if (has_dirty_rect) {
    s_surf.mark_dirty_rect(dirty_x0, dirty_y0, dirty_x1, dirty_y1, bw, bh);
  } else {
    s_surf.mark_dirty_full(bw, bh);
  }

  SDL_Texture* s_tex = s_surf.upload(s_ren, bw, bh, s_front.data(), bw * 4, SDL_BLENDMODE_NONE, true);
  if (!s_tex) return;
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
                              int32_t w, int32_t h, bool bottom_up, int32_t start_scan = 0, int32_t avail_lines = 0,
                              uint16_t bpp = 32) {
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
    int32_t max_w = std::clamp(std::max(cw, bw), 1, 4096);
    int32_t max_h = std::clamp(std::max(ch, bh), 1, 4096);
    if (is_full_frame || target_w <= 0 || target_h <= 0) {
      target_w = is_full_frame ? std::min(bw, 4096) : max_w;
      target_h = is_full_frame ? std::min(bh, 4096) : max_h;
    } else {
      target_w = std::clamp(std::max(target_w, std::min(dst_x + w, max_w)), 1, 4096);
      target_h = std::clamp(std::max(target_h, std::min(dst_y + h, max_h)), 1, 4096);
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
      surf.mark_dirty(0, 0, surf.w, surf.h);
    }

    int32_t upd_x0 = surf.w, upd_y0 = surf.h, upd_x1 = 0, upd_y1 = 0;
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
      upd_x0 = std::min(upd_x0, dx0);
      upd_y0 = std::min(upd_y0, dy);
      upd_x1 = std::max(upd_x1, dx0 + copy_w);
      upd_y1 = std::max(upd_y1, dy + 1);
      uint8_t* dst_p = surf.bgra.data() + (static_cast<size_t>(dy) * surf.w + dx0) * 4;
      if (bpp == 24) {
        const uint8_t* src_p = bits + static_cast<size_t>(sy_idx) * stride + sx0 * 3;
        for (int32_t x = 0; x < copy_w; ++x) {
          dst_p[x * 4 + 0] = src_p[x * 3 + 0];
          dst_p[x * 4 + 1] = src_p[x * 3 + 1];
          dst_p[x * 4 + 2] = src_p[x * 3 + 2];
          dst_p[x * 4 + 3] = 0xFF;
        }
      } else if (bpp == 16) {
        const auto* src_p = reinterpret_cast<const uint16_t*>(bits + static_cast<size_t>(sy_idx) * stride) + sx0;
        for (int32_t x = 0; x < copy_w; ++x) {
          uint16_t p = src_p[x];
          dst_p[x * 4 + 0] = static_cast<uint8_t>((p & 0x1F) << 3);
          dst_p[x * 4 + 1] = static_cast<uint8_t>(((p >> 5) & 0x1F) << 3);
          dst_p[x * 4 + 2] = static_cast<uint8_t>(((p >> 10) & 0x1F) << 3);
          dst_p[x * 4 + 3] = 0xFF;
        }
      } else {
        const uint8_t* src_p = bits + static_cast<size_t>(sy_idx) * stride + sx0 * 4;
        std::memcpy(dst_p, src_p, static_cast<size_t>(copy_w) * 4);
      }
    }
    if (upd_x1 > upd_x0 && upd_y1 > upd_y0) {
      surf.mark_dirty(upd_x0, upd_y0, upd_x1, upd_y1);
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
                             static_cast<int32_t>(a[3]), static_cast<int32_t>(a[4]), sb.bottom_up, 0, 0, sb.bpp);
  }
  return 1;
}

URN_MS_ABI HANDLE vfw64_DrawDibOpen() {
  return reinterpret_cast<HANDLE>(0x00D1B001ULL);
}
URN_MS_ABI BOOL vfw64_DrawDibClose(HANDLE) { return 1; }
URN_MS_ABI BOOL vfw64_DrawDibBegin(HANDLE, HANDLE, int32_t, int32_t, const void*, int32_t, int32_t, uint32_t) {
  return 1;
}
URN_MS_ABI BOOL vfw64_DrawDibEnd(HANDLE) { return 1; }
URN_MS_ABI HANDLE vfw64_MCIWndCreate() { return nullptr; }
URN_MS_ABI BOOL vfw64_DrawDibDraw(HANDLE /*hdd*/, HANDLE hdc, int32_t xDst, int32_t yDst,
                                  int32_t /*dxDst*/, int32_t /*dyDst*/, const uint32_t* bmi,
                                  const void* lpBits, int32_t xSrc, int32_t ySrc,
                                  int32_t dxSrc, int32_t dySrc, uint32_t /*wFlags*/) {
  if (!bmi) return 1;
  uint32_t dst_hwnd = 0;
  if (!is_window_dc32(gdi_h32(hdc), &dst_hwnd)) dst_hwnd = wm::primary_hwnd();
  int32_t bw = static_cast<int32_t>(bmi[1]), raw_h = static_cast<int32_t>(bmi[2]), bh = std::abs(raw_h);
  uint16_t bpp = static_cast<uint16_t>(bmi[3] >> 16);
  const auto* bits = lpBits ? static_cast<const uint8_t*>(lpBits)
                            : (reinterpret_cast<const uint8_t*>(bmi) + bmi[0]);
  if (bw <= 0 || bh <= 0 || !bits) return 1;
  int32_t sx = xSrc, sy = ySrc;
  int32_t sw = dxSrc, sh = dySrc;
  if (sw <= 0) sw = bw;
  if (sh <= 0) sh = bh;
  if (bpp == 32) {
    present_bgra32_to_window(dst_hwnd, bits, bw, bh, bw * 4, sx, sy, xDst, yDst, sw, sh, raw_h > 0);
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
    present_bgra32_to_window(dst_hwnd, tmp.data(), bw, bh, bw * 4, sx, sy, xDst, yDst, sw, sh, raw_h > 0);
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
    present_bgra32_to_window(dst_hwnd, tmp.data(), bw, bh, bw * 4, sx, sy, xDst, yDst, sw, sh, raw_h > 0);
  }
  return 1;
}

URN_MS_ABI HANDLE g64_CreatePolygonRgn(const void*, int32_t, int32_t) {
  return gdi_to_h(gdi_create_rect_rgn_core(0, 0, 0, 0));
}
URN_MS_ABI HANDLE g64_ExtCreateRegion(const void*, DWORD, const void*) {
  return gdi_to_h(gdi_create_rect_rgn_core(0, 0, 0, 0));
}
URN_MS_ABI BOOL g64_EqualRgn(HANDLE h1, HANDLE h2) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* o1 = find_gdi_obj_locked(gdi_h32(h1));
  auto* o2 = find_gdi_obj_locked(gdi_h32(h2));
  if (!o1 || !o2 || o1->kind != GdiObjKind::Region || o2->kind != GdiObjKind::Region) return 0;
  return std::memcmp(o1->rgn_rect, o2->rgn_rect, 16) == 0 ? 1 : 0;
}
URN_MS_ABI uint32_t g64_SetPixel(HANDLE hdc, int32_t x, int32_t y, uint32_t color) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  if (auto* dc = find_gdi_dc_locked(gdi_h32(hdc)); dc && dc->selected_bmp) {
    if (auto* o = find_gdi_obj_locked(dc->selected_bmp); o && o->kind == GdiObjKind::Bitmap) {
      const auto& b = o->bmp;
      if (b.bits && x >= 0 && x < b.width && y >= 0 && y < b.height) {
        int32_t row_idx = b.bottom_up ? (b.height - 1 - y) : y;
        uint8_t cb = static_cast<uint8_t>((color >> 16) & 0xFF);
        uint8_t cg = static_cast<uint8_t>((color >> 8) & 0xFF);
        uint8_t cr = static_cast<uint8_t>(color & 0xFF);
        if (b.bpp == 32) {
          uint8_t* px = b.bits + static_cast<size_t>(row_idx) * b.stride + x * 4;
          px[0] = cb; px[1] = cg; px[2] = cr; px[3] = 0xFF;
        } else if (b.bpp == 24) {
          uint8_t* px = b.bits + static_cast<size_t>(row_idx) * b.stride + x * 3;
          px[0] = cb; px[1] = cg; px[2] = cr;
        }
      }
    }
  }
  return color;
}
URN_MS_ABI uint32_t g64_GetPixel(HANDLE hdc, int32_t x, int32_t y) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  if (auto* dc = find_gdi_dc_locked(gdi_h32(hdc)); dc && dc->selected_bmp) {
    if (auto* o = find_gdi_obj_locked(dc->selected_bmp); o && o->kind == GdiObjKind::Bitmap) {
      const auto& b = o->bmp;
      if (b.bits && x >= 0 && x < b.width && y >= 0 && y < b.height) {
        int32_t row_idx = b.bottom_up ? (b.height - 1 - y) : y;
        if (b.bpp == 32) {
          const uint8_t* px = b.bits + static_cast<size_t>(row_idx) * b.stride + x * 4;
          return static_cast<uint32_t>(px[2]) | (static_cast<uint32_t>(px[1]) << 8) | (static_cast<uint32_t>(px[0]) << 16);
        } else if (b.bpp == 24) {
          const uint8_t* px = b.bits + static_cast<size_t>(row_idx) * b.stride + x * 3;
          return static_cast<uint32_t>(px[2]) | (static_cast<uint32_t>(px[1]) << 8) | (static_cast<uint32_t>(px[0]) << 16);
        }
      }
    }
  }
  return 0;
}
URN_MS_ABI HANDLE g64_CreateDIBitmap(HANDLE, const uint32_t* bmi, DWORD, const void*, const void*, uint32_t) {
  if (!bmi) return nullptr;
  uint8_t* bits = nullptr;
  return gdi_to_h(gdi_create_dib_section_core(bmi, &bits));
}
URN_MS_ABI int32_t g64_GetObjectW(HANDLE h, int32_t cb, void* dst) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* o = find_gdi_obj_locked(gdi_h32(h));
  if (!o) return 0;
  if (o->kind == GdiObjKind::Bitmap) {
    struct BITMAP64 { int32_t bmType, bmWidth, bmHeight, bmWidthBytes; uint16_t bmPlanes, bmBitsPixel; uint32_t pad; void* bmBits; };
    if (!dst) return sizeof(BITMAP64);
    BITMAP64 bm{0, o->bmp.width, o->bmp.height, o->bmp.stride, 1, o->bmp.bpp, 0, o->bmp.bits};
    uint32_t n = std::min<uint32_t>(static_cast<uint32_t>(cb), sizeof(bm));
    std::memcpy(dst, &bm, n);
    return static_cast<int32_t>(n);
  }
  if (o->kind == GdiObjKind::Font) {
    if (!dst) return sizeof(LOGFONTW32);
    LOGFONTW32 lf{};
    lf.lfHeight = -o->font.height; lf.lfWeight = o->font.weight;
    lf.lfItalic = o->font.italic ? 1 : 0; lf.lfCharSet = 128;
    std::u16string w = utf::utf8_to_utf16(o->font.face_name);
    size_t c = std::min<size_t>(31, w.size());
    std::memcpy(lf.lfFaceName, w.data(), c * 2);
    uint32_t n = std::min<uint32_t>(static_cast<uint32_t>(cb), sizeof(lf));
    std::memcpy(dst, &lf, n);
    return static_cast<int32_t>(n);
  }
  if (o->kind == GdiObjKind::Brush || o->kind == GdiObjKind::Pen) {
    uint32_t lb[3] = {0, o->brush_color, 0};
    if (!dst) return 12;
    uint32_t n = std::min<uint32_t>(static_cast<uint32_t>(cb), 12u);
    std::memcpy(dst, lb, n);
    return static_cast<int32_t>(n);
  }
  return 0;
}
URN_MS_ABI int32_t g64_SetDIBitsToDevice(HANDLE hdc, int32_t xDest, int32_t yDest, DWORD w, DWORD h,
                                         int32_t xSrc, int32_t ySrc, uint32_t startScan, uint32_t cLines,
                                         const void* bits, const uint32_t* bmi, uint32_t) {
  uint32_t dst_hwnd = 0;
  if (is_window_dc32(gdi_h32(hdc), &dst_hwnd) && bits && bmi) {
    int32_t bw = static_cast<int32_t>(bmi[1]), raw_h = static_cast<int32_t>(bmi[2]), bh = std::abs(raw_h);
    uint16_t bpp = static_cast<uint16_t>(bmi[3] >> 16);
    if (!bpp) bpp = 32;
    int32_t stride = ((bw * bpp + 31) / 32) * 4;
    int32_t top_src_y = (raw_h > 0) ? (bh - ySrc - static_cast<int32_t>(h)) : ySrc;
    present_bgra32_to_window(dst_hwnd, static_cast<const uint8_t*>(bits), bw, bh, stride,
                             xSrc, top_src_y, xDest, yDest, static_cast<int32_t>(w), static_cast<int32_t>(h),
                             raw_h > 0, static_cast<int32_t>(startScan), static_cast<int32_t>(cLines), bpp);
  }
  return static_cast<int32_t>(cLines);
}
URN_MS_ABI int32_t g64_StretchDIBits(HANDLE hdc, int32_t xDest, int32_t yDest, int32_t /*dw*/, int32_t /*dh*/,
                                     int32_t xSrc, int32_t ySrc, int32_t sw, int32_t sh,
                                     const void* bits, const uint32_t* bmi, uint32_t, DWORD) {
  uint32_t dst_hwnd = 0;
  if (is_window_dc32(gdi_h32(hdc), &dst_hwnd) && bits && bmi) {
    int32_t bw = static_cast<int32_t>(bmi[1]), raw_h = static_cast<int32_t>(bmi[2]), bh = std::abs(raw_h);
    uint16_t bpp = static_cast<uint16_t>(bmi[3] >> 16);
    if (!bpp) bpp = 32;
    int32_t stride = ((bw * bpp + 31) / 32) * 4;
    int32_t top_src_y = (raw_h > 0) ? (bh - ySrc - sh) : ySrc;
    present_bgra32_to_window(dst_hwnd, static_cast<const uint8_t*>(bits), bw, bh, stride,
                             xSrc, top_src_y, xDest, yDest, sw, sh, raw_h > 0, 0, 0, bpp);
  }
  return sh;
}

} // namespace

namespace gdi32_impl {

void register_gdi32_core_extra(Runtime& rt) {
  rt.register_api_both<&g64_CreatePolygonRgn>("gdi32.dll",  "CreatePolygonRgn");
  rt.register_api_both<&g64_EqualRgn>("gdi32.dll",          "EqualRgn");
  rt.register_api_both<&g64_ExtCreateRegion>("gdi32.dll",   "ExtCreateRegion");
  rt.register_api_both<&g64_SetPixel>("gdi32.dll",          "SetPixel");
  rt.register_api_both<&g64_GetPixel>("gdi32.dll",          "GetPixel");
  rt.register_api_both<&g64_CreateDIBitmap>("gdi32.dll",    "CreateDIBitmap");
  rt.register_api_with_32("gdi32.dll", "GetObjectW",        &g64_GetObjectW, 3, gdi32_GetObjectW);
  rt.register_api_both<&g64_SetDIBitsToDevice>("gdi32.dll", "SetDIBitsToDevice");
  rt.register_api_both<&g64_StretchDIBits>("gdi32.dll",     "StretchDIBits");

  rt.register_api_both<&vfw64_DrawDibOpen>("msvfw32.dll",        "DrawDibOpen");
  rt.register_api_both<&vfw64_DrawDibClose>("msvfw32.dll",       "DrawDibClose");
  rt.register_api_both<&vfw64_DrawDibBegin>("msvfw32.dll",       "DrawDibBegin");
  rt.register_api_both<&vfw64_DrawDibEnd>("msvfw32.dll",         "DrawDibEnd");
  rt.register_api_both<&vfw64_DrawDibDraw>("msvfw32.dll",        "DrawDibDraw");
  rt.register_api_both_cdecl<&vfw64_MCIWndCreate>("msvfw32.dll", "MCIWndCreateA");
  rt.register_api_both_cdecl<&vfw64_MCIWndCreate>("msvfw32.dll", "MCIWndCreateW");
}

bool gdi_bitblt_core(uint32_t hdc_dst, int32_t dx, int32_t dy, int32_t w, int32_t h,
                     uint32_t hdc_src, int32_t sx, int32_t sy) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* sdc = find_gdi_dc_locked(hdc_src);
  if (!sdc || !sdc->selected_bmp) return true;
  auto* so = find_gdi_obj_locked(sdc->selected_bmp);
  if (!so || so->kind != GdiObjKind::Bitmap || !so->bmp.bits) return true;
  const auto& sb = so->bmp;

  uint32_t dst_hwnd = 0;
  if (is_window_dc32(hdc_dst, &dst_hwnd)) {
    present_bgra32_to_window(dst_hwnd, sb.bits, sb.width, sb.height, sb.stride, sx, sy, dx, dy, w, h, sb.bottom_up, 0, 0, sb.bpp);
    return true;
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
  return true;
}

bool gdi_alpha_blend_core(uint32_t hdc_dst, int32_t dx, int32_t dy, int32_t dw, int32_t dh,
                          uint32_t hdc_src, int32_t sx, int32_t sy, int32_t sw, int32_t sh, uint32_t blend_fn) {
  uint32_t dst_hwnd = 0;
  if (is_window_dc32(hdc_dst, &dst_hwnd)) {
    return gdi_bitblt_core(hdc_dst, dx, dy, std::min(dw, sw), std::min(dh, sh), hdc_src, sx, sy);
  }
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* sdc = find_gdi_dc_locked(hdc_src);
  auto* ddc = find_gdi_dc_locked(hdc_dst);
  if (!sdc || !ddc || !sdc->selected_bmp || !ddc->selected_bmp) return true;
  auto* so = find_gdi_obj_locked(sdc->selected_bmp);
  auto* dob = find_gdi_obj_locked(ddc->selected_bmp);
  if (!so || !dob || so->kind != GdiObjKind::Bitmap || dob->kind != GdiObjKind::Bitmap ||
      !so->bmp.bits || !dob->bmp.bits || so->bmp.bpp != 32 || dob->bmp.bpp != 32) return true;
  const auto& sb = so->bmp;
  auto& db = dob->bmp;
  uint32_t const_alpha = (blend_fn >> 16) & 0xFFu;
  bool use_src_alpha = ((blend_fn >> 24) & 0x01u) != 0;
  int32_t cw = std::min({dw, sw, sb.width - sx, db.width - dx});
  int32_t ch = std::min({dh, sh, sb.height - sy, db.height - dy});
  for (int32_t y = 0; y < ch; ++y) {
    if (dy + y < 0 || sy + y < 0) continue;
    int32_t srow = sb.bottom_up ? (sb.height - 1 - (sy + y)) : (sy + y);
    int32_t drow = db.bottom_up ? (db.height - 1 - (dy + y)) : (dy + y);
    const uint8_t* sp = sb.bits + srow * sb.stride + sx * 4;
    uint8_t* dp = db.bits + drow * db.stride + dx * 4;
    for (int32_t x = 0; x < cw; ++x, sp += 4, dp += 4) {
      if (dx + x < 0 || sx + x < 0) continue;
      uint32_t a = use_src_alpha ? ((static_cast<uint32_t>(sp[3]) * const_alpha) / 255u) : const_alpha;
      uint32_t inv = 255u - a;
      if (use_src_alpha) {
        dp[0] = static_cast<uint8_t>(std::min<uint32_t>(255u, (sp[0] * const_alpha + dp[0] * inv) / 255u));
        dp[1] = static_cast<uint8_t>(std::min<uint32_t>(255u, (sp[1] * const_alpha + dp[1] * inv) / 255u));
        dp[2] = static_cast<uint8_t>(std::min<uint32_t>(255u, (sp[2] * const_alpha + dp[2] * inv) / 255u));
      } else {
        dp[0] = static_cast<uint8_t>((sp[0] * a + dp[0] * inv) / 255u);
        dp[1] = static_cast<uint8_t>((sp[1] * a + dp[1] * inv) / 255u);
        dp[2] = static_cast<uint8_t>((sp[2] * a + dp[2] * inv) / 255u);
      }
      dp[3] = 0xFF;
    }
  }
  return true;
}

} // namespace gdi32_impl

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
  uint32_t cur_tid = static_cast<uint32_t>(syscall(SYS_gettid));
  uint32_t main_tid = wm::get_window_owner_tid(wm::primary_hwnd());
  if (main_tid == 0 || cur_tid == main_tid) flush_pending_gdi_present_impl();
  else wm::wake_sdl_event_loop();
}

void present_gdi_video_frame_bgra(uint32_t hwnd, const uint8_t* bgra, int w, int h) {
  if (!bgra || w <= 0 || h <= 0) return;
  uint32_t target = hwnd ? wm::root_toplevel_hwnd(hwnd) : wm::primary_hwnd();
  if (!target) target = wm::primary_hwnd();
  size_t bytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
  {
    std::lock_guard<std::mutex> lock(g_present_mtx);
    auto& base = g_win_surfaces[target];
    if (base.w <= 0 || base.h <= 0) {
      base.w = w; base.h = h;
      base.bgra.assign(bytes, 0);
    }
    g_dshow_overlay.w = w;
    g_dshow_overlay.h = h;
    g_dshow_overlay.bgra.resize(bytes);
    std::memcpy(g_dshow_overlay.bgra.data(), bgra, bytes);
    g_dshow_overlay.active = true;
  }
  g_pending_dirty.store(true, std::memory_order_release);
  flush_pending_gdi_present();
}

void clear_gdi_video_overlay() {
  {
    std::lock_guard<std::mutex> lock(g_present_mtx);
    if (!g_dshow_overlay.active) return;
    g_dshow_overlay.active = false;
    for (auto& [_, surf] : g_win_surfaces) surf.mark_dirty(0, 0, surf.w, surf.h);
  }
  g_pending_dirty.store(true, std::memory_order_release);
  flush_pending_gdi_present();
}

bool fill_wow32_gdi_rect(uint32_t hdc, const int32_t* rect4, uint32_t hbrush) {
  if (!rect4) return false;
  uint32_t color = 0x00FFFFFFu;
  if (hbrush == 0x006D0006u /*NULL_BRUSH*/) return true;
  if (hbrush > 0 && hbrush <= 31) {
    uint32_t ca[1] = {hbrush - 1};
    color = invoke_wow32_user32_w("GetSysColor", ca, nullptr);
  } else if (hbrush >= 0x006D0001u && hbrush <= 0x006D0005u) {
    static constexpr uint32_t kStockBr[5] = {0x00FFFFFFu, 0x00C0C0C0u, 0x00808080u, 0x00404040u, 0x00000000u};
    color = kStockBr[hbrush - 0x006D0001u];
  }
  std::lock_guard<std::mutex> lock(gdi_mutex());
  if (hbrush > 31 && (hbrush < 0x006D0001u || hbrush > 0x006D0006u)) {
    if (auto* b = find_gdi_obj_locked(hbrush); b && b->kind == GdiObjKind::Brush) {
      color = b->brush_color;
    }
  }
  uint8_t cb = static_cast<uint8_t>((color >> 16) & 0xFF);
  uint8_t cg = static_cast<uint8_t>((color >> 8) & 0xFF);
  uint8_t cr = static_cast<uint8_t>(color & 0xFF);

  uint32_t dst_hwnd = 0;
  if (is_window_dc32(hdc, &dst_hwnd)) {
    uint32_t root_hwnd = wm::root_toplevel_hwnd(dst_hwnd);
    if (!root_hwnd) root_hwnd = wm::primary_hwnd();
    int32_t ox = 0, oy = 0;
    wm::get_child_offset_in_toplevel(dst_hwnd, &ox, &oy);
    std::lock_guard<std::mutex> plk(g_present_mtx);
    auto it = g_win_surfaces.find(root_hwnd);
    if (it != g_win_surfaces.end() && it->second.w > 0 && it->second.h > 0) {
      auto& surf = it->second;
      int32_t x0 = std::clamp(rect4[0] + ox, 0, surf.w);
      int32_t y0 = std::clamp(rect4[1] + oy, 0, surf.h);
      int32_t x1 = std::clamp(rect4[2] + ox, 0, surf.w);
      int32_t y1 = std::clamp(rect4[3] + oy, 0, surf.h);
      for (int32_t y = y0; y < y1; ++y) {
        uint8_t* row = surf.bgra.data() + (static_cast<size_t>(y) * surf.w + x0) * 4;
        for (int32_t x = x0; x < x1; ++x, row += 4) {
          row[0] = cb; row[1] = cg; row[2] = cr; row[3] = 0xFF;
        }
      }
      if (x1 > x0 && y1 > y0) {
        surf.mark_dirty(x0, y0, x1, y1);
        g_pending_dirty.store(true, std::memory_order_release);
      }
    }
    return true;
  }

  auto* dc = find_gdi_dc_locked(hdc);
  if (!dc || !dc->selected_bmp) return true;
  auto* o = find_gdi_obj_locked(dc->selected_bmp);
  if (!o || o->kind != GdiObjKind::Bitmap || !o->bmp.bits) return true;
  const auto& b = o->bmp;
  int32_t x0 = std::clamp(rect4[0], 0, b.width),  y0 = std::clamp(rect4[1], 0, b.height);
  int32_t x1 = std::clamp(rect4[2], 0, b.width),  y1 = std::clamp(rect4[3], 0, b.height);
  for (int32_t y = y0; y < y1; ++y) {
    int32_t row_idx = b.bottom_up ? (b.height - 1 - y) : y;
    uint8_t* row_base = b.bits + static_cast<size_t>(row_idx) * b.stride;
    if (b.bpp == 32) {
      uint8_t* row = row_base + x0 * 4;
      for (int32_t x = x0; x < x1; ++x, row += 4) {
        row[0] = cb; row[1] = cg; row[2] = cr; row[3] = 0xFF;
      }
    } else if (b.bpp == 24) {
      uint8_t* row = row_base + x0 * 3;
      for (int32_t x = x0; x < x1; ++x, row += 3) {
        row[0] = cb; row[1] = cg; row[2] = cr;
      }
    } else if (b.bpp == 16) {
      uint16_t px = static_cast<uint16_t>(((cr >> 3) << 10) | ((cg >> 3) << 5) | (cb >> 3));
      auto* row = reinterpret_cast<uint16_t*>(row_base) + x0;
      for (int32_t x = x0; x < x1; ++x) row[x - x0] = px;
    }
  }
  return true;
}

void register_wow32_gdi32() {
  // Scalar/handle-compatible GDI32 + MSIMG32 exports forward directly to the 64-bit native implementations!
  reg32_fwd("gdi32.dll",       "CreateCompatibleDC",      1);
  reg32_fwd("gdi32.dll",       "DeleteDC",                1);
  reg32_fwd("gdi32.dll",       "GetDeviceCaps",           2);
  reg32_fwd("gdi32.dll",       "GetStockObject",          1);
  reg32_fwd("gdi32.dll",       "SelectObject",            2);
  reg32_fwd("gdi32.dll",       "DeleteObject",            1);
  reg32_fwd("gdi32.dll",       "GetCurrentObject",        2);
  reg32_fwd("gdi32.dll",       "GetObjectType",           1);
  reg32_custom("gdi32.dll",    "CreateDIBSection",        6, gdi32_CreateDIBSection);
  reg32_fwd("gdi32.dll",       "CreateCompatibleBitmap",  3);
  reg32_fwd("gdi32.dll",       "SetBkMode",               2);
  reg32_fwd("gdi32.dll",       "GetBkMode",               1);
  reg32_fwd("gdi32.dll",       "SetTextColor",            2);
  reg32_fwd("gdi32.dll",       "GetTextColor",            1);
  reg32_fwd("gdi32.dll",       "SetBkColor",              2);
  reg32_fwd("gdi32.dll",       "GetBkColor",              1);
  reg32_fwd("gdi32.dll",       "SetTextAlign",            2);
  reg32_fwd("gdi32.dll",       "GetTextAlign",            1);
  reg32_fwd("gdi32.dll",       "CreateSolidBrush",        1);
  reg32_fwd("gdi32.dll",       "CreateRectRgn",           4);
  reg32_custom("gdi32.dll",    "CreateRectRgnIndirect",   1, gdi32_CreateRectRgnIndirect);
  reg32_fwd("gdi32.dll",       "CreateEllipticRgn",       4);
  reg32_custom("gdi32.dll",    "SetRectRgn",              5, gdi32_SetRectRgn);
  reg32_custom("gdi32.dll",    "OffsetRgn",               3, gdi32_OffsetRgn);
  reg32_custom("gdi32.dll",    "PtInRegion",              3, gdi32_PtInRegion);
  reg32_custom("gdi32.dll",    "RectInRegion",            2, gdi32_RectInRegion);
  reg32_custom("gdi32.dll",    "CombineRgn",              4, gdi32_CombineRgn);
  reg32_fwd("gdi32.dll",       "CreateBitmap",            5);
  reg32_fwd("gdi32.dll",       "BitBlt",                  9);
  reg32_custom("gdi32.dll",    "StretchBlt",             11, gdi32_StretchBlt);
  reg32_fwd("gdi32.dll",       "GdiFlush",                0);

  reg32_fwd("msimg32.dll",     "AlphaBlend",             11);
  reg32_fwd("msimg32.dll",     "TransparentBlt",         11);
  reg32_fwd("msimg32.dll",     "GradientFill",            6);
}

} // namespace urn::win32
