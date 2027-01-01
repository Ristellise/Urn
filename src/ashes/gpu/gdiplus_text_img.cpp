#include "ashes/gpu/gdiplus_internal.hpp"
#include "ashes/gpu/gdi_internal.hpp"
#include "runtime/runtime.hpp"
#include "cpu/exec_backend.hpp"
#include "cpu/win32_thunk.hpp"
#include "common/log.hpp"

#include <cairo/cairo-ft.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
}

namespace urn::win32::gp {

namespace {

struct RectI  { int32_t x, y, w, h; };
struct RectF  { float x, y, w, h; };
struct PointF { float x, y; };

// ---------------------------------------------------------------------------
// Regions & Containers (8 functions) — native 64-bit + auto-marshaled 32-bit
// ---------------------------------------------------------------------------
URN_MS_ABI uint32_t gp_CreateRegionRectI(const RectI* r, void** out) {
  if (!r || !out) return 2;
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  uint32_t id = st.next_id++;
  st.regions[id] = new GpRegionObj{static_cast<float>(r->x), static_cast<float>(r->y),
                                   static_cast<float>(r->w), static_cast<float>(r->h), false};
  *out = to_h(id);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_CombineRegionRectI(void* hR, const RectI* r, int32_t /*mode*/) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.regions.find(h32(hR));
  if (it == st.regions.end() || !r) return 2;
  it->second->x = static_cast<float>(r->x); it->second->y = static_cast<float>(r->y);
  it->second->w = static_cast<float>(r->w); it->second->h = static_cast<float>(r->h);
  it->second->empty = (r->w <= 0 || r->h <= 0);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_GetRegionBounds(void* hR, void* /*hG*/, RectF* out) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.regions.find(h32(hR));
  if (it == st.regions.end() || !out) return 2;
  if (it->second->empty) *out = RectF{0, 0, 0, 0};
  else *out = RectF{it->second->x, it->second->y, it->second->w, it->second->h};
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_GetRegionScansCount(void* hR, uint32_t* out_cnt, void* /*hMat*/) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.regions.find(h32(hR));
  if (it == st.regions.end() || !out_cnt) return 2;
  *out_cnt = it->second->empty ? 0u : 1u;
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_GetRegionScans(void* hR, RectF* out_rects, int32_t* out_cnt, void* /*hMat*/) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.regions.find(h32(hR));
  if (it == st.regions.end() || !out_cnt) return 2;
  if (it->second->empty) { *out_cnt = 0; return kGdipOk; }
  if (out_rects) *out_rects = RectF{it->second->x, it->second->y, it->second->w, it->second->h};
  *out_cnt = 1;
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_SetClipRegion(void* hG, void* hR, int32_t /*mode*/) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(h32(hG));
  auto rit = st.regions.find(h32(hR));
  if (git == st.graphics.end() || rit == st.regions.end()) return 2;
  cairo_reset_clip(git->second->cr);
  if (!rit->second->empty) {
    cairo_rectangle(git->second->cr, rit->second->x, rit->second->y, rit->second->w, rit->second->h);
    cairo_clip(git->second->cr);
  }
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_BeginContainer2(void* hG, uint32_t* out_state) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(h32(hG));
  if (git == st.graphics.end() || !out_state) return 2;
  cairo_save(git->second->cr);
  static std::atomic<uint32_t> s_tok{1};
  *out_state = s_tok.fetch_add(1);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_EndContainer(void* hG, uint32_t /*state*/) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(h32(hG));
  if (git == st.graphics.end()) return 2;
  cairo_restore(git->second->cr);
  return kGdipOk;
}

// ---------------------------------------------------------------------------
// Text & Fonts (18 functions)
// ---------------------------------------------------------------------------
URN_MS_ABI uint32_t gp_NewInstalledFontCollection(void** out) {
  if (!out) return 2;
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto* fc = new GpFontCollectionObj{};
  fc->families = {"MS Gothic", "Meiryo", "Source Han Sans JP", "Arial"};
  uint32_t id = st.next_id++;
  st.fcolls[id] = fc;
  *out = to_h(id);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_PrivateAddFontFile(void* hFc, LPCWSTR ws) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.fcolls.find(h32(hFc));
  if (it != st.fcolls.end() && ws) it->second->families.push_back(utf::wstr_to_utf8(ws));
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_PrivateAddMemoryFont(void* hFc, const void*, int32_t) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.fcolls.find(h32(hFc)); it != st.fcolls.end()) {
    it->second->families.push_back("PrivateFont");
  }
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_GetFontCollectionFamilyCount(void* hFc, int32_t* out_cnt) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.fcolls.find(h32(hFc));
  if (it == st.fcolls.end() || !out_cnt) return 2;
  *out_cnt = static_cast<int32_t>(it->second->families.size());
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_GetFontCollectionFamilyList(void* hFc, int32_t cap, void** out, int32_t* out_found) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.fcolls.find(h32(hFc));
  if (it == st.fcolls.end() || !out || !out_found) return 2;
  int32_t cnt = std::min<int32_t>(cap, static_cast<int32_t>(it->second->families.size()));
  for (int32_t i = 0; i < cnt; ++i) {
    uint32_t fid = st.next_id++;
    st.families[fid] = new GpFontFamilyObj{it->second->families[static_cast<size_t>(i)]};
    out[i] = to_h(fid);
  }
  *out_found = cnt;
  return kGdipOk;
}
uint32_t gp32_GetFontCollectionFamilyList(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.fcolls.find(a[0]);
  if (it == st.fcolls.end() || !a[2] || !a[3]) return 2;
  int32_t cap = static_cast<int32_t>(a[1]);
  auto* out = static_cast<uint32_t*>(p32(a[2]));
  int32_t cnt = std::min<int32_t>(cap, static_cast<int32_t>(it->second->families.size()));
  for (int32_t i = 0; i < cnt; ++i) {
    uint32_t fid = st.next_id++;
    st.families[fid] = new GpFontFamilyObj{it->second->families[static_cast<size_t>(i)]};
    out[i] = fid;
  }
  *static_cast<int32_t*>(p32(a[3])) = cnt;
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_CloneFontFamily(void* hFam, void** out) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.families.find(h32(hFam));
  if (it == st.families.end() || !out) return 2;
  uint32_t id = st.next_id++;
  st.families[id] = new GpFontFamilyObj(*it->second);
  *out = to_h(id);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_GetFamilyName(void* hFam, LPWSTR dst, uint16_t /*lang*/) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.families.find(h32(hFam));
  if (it == st.families.end() || !dst) return 2;
  std::u16string w = utf::utf8_to_utf16(it->second->name);
  size_t c = std::min<size_t>(w.size(), 31);
  std::memcpy(dst, w.data(), c * 2);
  dst[c] = 0;
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_CloneStringFormat(void* hSf, void** out) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.sfs.find(h32(hSf));
  if (it == st.sfs.end() || !out) return 2;
  uint32_t id = st.next_id++;
  st.sfs[id] = new GpStringFormatObj(*it->second);
  *out = to_h(id);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_StringFormatGetGenericDefault(void** out) {
  if (!out) return 2;
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  uint32_t id = st.next_id++;
  st.sfs[id] = new GpStringFormatObj{};
  *out = to_h(id);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_SetStringFormatAlign(void* hSf, int32_t align) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.sfs.find(h32(hSf));
  if (it == st.sfs.end()) return 2;
  it->second->align = align;
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_SetStringFormatFlags(void* hSf, uint32_t flags) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.sfs.find(h32(hSf));
  if (it == st.sfs.end()) return 2;
  it->second->flags = flags;
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_CreateFontFromDC(void* hdc, void** out) {
  if (!out) return 2;
  std::string family = "sans-serif";
  float size = 16.0f;
  int32_t style = 0;
  {
    std::lock_guard<std::mutex> glock(gdi32_impl::gdi_mutex());
    if (auto* dc = gdi32_impl::find_gdi_dc_locked(h32(hdc)); dc && dc->selected_font) {
      if (auto* obj = gdi32_impl::find_gdi_obj_locked(dc->selected_font);
          obj && obj->kind == gdi32_impl::GdiObjKind::Font) {
        if (!obj->font.face_name.empty()) family = obj->font.face_name;
        if (obj->font.height > 0) size = static_cast<float>(obj->font.height);
        if (obj->font.weight >= 700) style |= 1;
        if (obj->font.italic) style |= 2;
      }
    }
  }
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  uint32_t id = st.next_id++;
  st.fonts[id] = new GpFontObj{std::move(family), size, style};
  *out = to_h(id);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_CreateFontFromLogfontA(void* /*hdc*/, const uint8_t* raw, void** out) {
  if (!raw || !out) return 2;
  int32_t lf_height = 0, lf_weight = 400;
  std::memcpy(&lf_height, raw + 0, 4);
  std::memcpy(&lf_weight, raw + 16, 4);
  uint8_t lf_italic = raw[20], lf_underline = raw[21], lf_strike = raw[22];
  char face_buf[33]{};
  std::memcpy(face_buf, raw + 28, 32);
  std::string family = face_buf[0] ? utf::ansi_to_utf8(face_buf) : "sans-serif";
  float size = lf_height ? static_cast<float>(std::abs(lf_height)) : 16.0f;
  int32_t style = 0;
  if (lf_weight >= 700) style |= 1;
  if (lf_italic) style |= 2;
  if (lf_underline) style |= 4;
  if (lf_strike) style |= 8;
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  uint32_t id = st.next_id++;
  st.fonts[id] = new GpFontObj{std::move(family), size, style};
  *out = to_h(id);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_SetMeasurableCharRanges(void* hSf, int32_t cnt, const int32_t* r) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.sfs.find(h32(hSf));
  if (it == st.sfs.end()) return 2;
  it->second->char_ranges.clear();
  if (r && cnt > 0) {
    for (int32_t i = 0; i < cnt; ++i) it->second->char_ranges.emplace_back(r[i * 2], r[i * 2 + 1]);
  }
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_SetTextRenderingHint(void* hG, int32_t hint) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.graphics.find(h32(hG)); it != st.graphics.end()) it->second->text_hint = hint;
  return kGdipOk;
}

} // namespace

std::string read_u16(uint32_t str32, int32_t len) {
  if (!str32) return {};
  auto* ws = static_cast<LPCWSTR>(p32(str32));
  size_t n = (len < 0) ? w16len(ws) : static_cast<size_t>(len);
  return utf::utf16_to_utf8(std::u16string_view(ws, n));
}

void apply_font(cairo_t* cr, const GpFontObj& font) {
  if (FT_Face ft = gdi32_impl::resolve_ft_face_for_family(font.family)) {
    static std::unordered_map<FT_Face, cairo_font_face_t*> s_ft_cairo;
    auto it = s_ft_cairo.find(ft);
    cairo_font_face_t* cff = (it != s_ft_cairo.end()) ? it->second : nullptr;
    if (!cff) {
      cff = cairo_ft_font_face_create_for_ft_face(ft, 0);
      s_ft_cairo[ft] = cff;
    }
    if (cff) {
      cairo_set_font_face(cr, cff);
      cairo_set_font_size(cr, font.size);
      return;
    }
  }
  cairo_select_font_face(cr, font.family.c_str(),
                         (font.style & 2) ? CAIRO_FONT_SLANT_ITALIC : CAIRO_FONT_SLANT_NORMAL,
                         (font.style & 1) ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
  cairo_set_font_size(cr, font.size);
}

namespace {

URN_MS_ABI uint32_t gp_DrawString(void* hG, LPCWSTR str, int32_t len, void* hFont,
                                  const RectF* r, void* hSf, void* hBrush) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(h32(hG));
  auto fit = st.fonts.find(h32(hFont));
  auto bit = st.brushes.find(h32(hBrush));
  if (git == st.graphics.end() || fit == st.fonts.end() || bit == st.brushes.end()) return 2;
  std::string text = read_u16_ptr(str, len);
  cairo_t* cr = git->second->cr;
  apply_font(cr, *fit->second);
  apply_brush(cr, *bit->second);
  cairo_font_extents_t fext{};
  cairo_font_extents(cr, &fext);
  float ascent = (fext.ascent > 0.0) ? static_cast<float>(fext.ascent) : fit->second->size;
  float x = 0, y = ascent;
  if (r) {
    x = r->x;
    y = r->y + ascent;
    if (hSf && r->w > 0.0f) {
      if (auto sfit = st.sfs.find(h32(hSf)); sfit != st.sfs.end() && sfit->second->align != 0) {
        cairo_text_extents_t ext{};
        cairo_text_extents(cr, text.c_str(), &ext);
        float tw = static_cast<float>(std::max(ext.x_advance, ext.width));
        if (sfit->second->align == 1) x = r->x + (r->w - tw) * 0.5f;
        else if (sfit->second->align == 2) x = r->x + (r->w - tw);
      }
    }
  }
  if (gdiplus_trace_enabled()) {
    URN_INFO("gdip", "DrawString(x=%.1f,y=%.1f sz=%.1f fam='%s' brush_kind=%d argb=0x%08x argb2=0x%08x) '%s'",
             x, y, fit->second->size, fit->second->family.c_str(),
             static_cast<int>(bit->second->kind), bit->second->argb, bit->second->argb2, text.c_str());
  }
  cairo_move_to(cr, x, y);
  cairo_show_text(cr, text.c_str());
  if (git->second->target) sync_image_to_guest(git->second->target);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_MeasureString(void* hG, LPCWSTR str, int32_t len, void* hFont,
                                     const RectF* lr, void* /*hSf*/, RectF* bb,
                                     int32_t* fitted, int32_t* lines) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(h32(hG));
  auto fit = st.fonts.find(h32(hFont));
  if (git == st.graphics.end() || fit == st.fonts.end() || !bb) return 2;
  std::string text = read_u16_ptr(str, len);
  cairo_t* cr = git->second->cr;
  apply_font(cr, *fit->second);
  cairo_font_extents_t fext{};
  cairo_font_extents(cr, &fext);
  cairo_text_extents_t ext{};
  cairo_text_extents(cr, text.c_str(), &ext);
  bb->x = lr ? lr->x : 0.0f;
  bb->y = lr ? lr->y : 0.0f;
  bb->w = static_cast<float>(std::max(ext.x_advance, ext.width));
  bb->h = (fext.ascent + fext.descent > 0.0) ? static_cast<float>(fext.ascent + fext.descent)
                                              : (fit->second->size * 1.25f);
  if (fitted) *fitted = static_cast<int32_t>(text.size());
  if (lines)  *lines = 1;
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_MeasureCharacterRanges(void* /*hG*/, LPCWSTR /*str*/, int32_t /*len*/, void* hFont,
                                              const RectF* lr, void* /*hSf*/, int32_t n, void** regions) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto fit = st.fonts.find(h32(hFont));
  if (fit == st.fonts.end() || !regions) return 2;
  RectF r = lr ? *lr : RectF{0, 0, 100, fit->second->size};
  for (int32_t i = 0; i < n; ++i) {
    if (auto rit = st.regions.find(h32(regions[i])); rit != st.regions.end()) {
      rit->second->x = r.x; rit->second->y = r.y;
      rit->second->w = fit->second->size * 0.6f; rit->second->h = fit->second->size * 1.2f;
      rit->second->empty = false;
    }
  }
  return kGdipOk;
}
uint32_t gp32_MeasureCharacterRanges(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto fit = st.fonts.find(a[3]);
  if (fit == st.fonts.end() || !a[7]) return 2;
  int32_t n = static_cast<int32_t>(a[6]);
  auto* rids = static_cast<const uint32_t*>(p32(a[7]));
  RectF lr = a[4] ? *static_cast<const RectF*>(p32(a[4])) : RectF{0, 0, 100, fit->second->size};
  for (int32_t i = 0; i < n; ++i) {
    if (auto rit = st.regions.find(rids[i]); rit != st.regions.end()) {
      rit->second->x = lr.x; rit->second->y = lr.y;
      rit->second->w = fit->second->size * 0.6f; rit->second->h = fit->second->size * 1.2f;
      rit->second->empty = false;
    }
  }
  return kGdipOk;
}

// ---------------------------------------------------------------------------
// Images & Codecs (27 functions)
// ---------------------------------------------------------------------------
URN_MS_ABI uint32_t gp_CloneImage(void* hImg, void** out) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.images.find(h32(hImg));
  if (it == st.images.end() || !out) return 2;
  const auto* src = it->second;
  auto* dst = new GpImageObj{};
  dst->width = src->width; dst->height = src->height; dst->stride = src->stride;
  dst->pixel_format = src->pixel_format;
  size_t bytes = static_cast<size_t>(dst->stride) * static_cast<size_t>(dst->height);
  dst->scan0 = static_cast<uint8_t*>(low32_malloc(bytes));
  if (dst->scan0 && src->scan0) std::memcpy(dst->scan0, src->scan0, bytes);
  dst->owns_scan0 = true;
  dst->surf = cairo_image_surface_create_for_data(dst->scan0, CAIRO_FORMAT_ARGB32, dst->width, dst->height, dst->stride);
  uint32_t id = st.next_id++;
  st.images[id] = dst;
  *out = to_h(id);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_BitmapGetPixel(void* hImg, int32_t x, int32_t y, uint32_t* out_px) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.images.find(h32(hImg));
  if (it == st.images.end() || !out_px) return 2;
  if (x < 0 || y < 0 || x >= it->second->width || y >= it->second->height || !it->second->scan0) return 2;
  uint32_t px = 0;
  std::memcpy(&px, it->second->scan0 + y * it->second->stride + x * 4, 4);
  *out_px = px;
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_GetImageBounds(void* hImg, RectF* out_r, uint32_t* out_unit) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.images.find(h32(hImg));
  if (it == st.images.end() || !out_r) return 2;
  *out_r = RectF{0, 0, static_cast<float>(it->second->width), static_cast<float>(it->second->height)};
  if (out_unit) *out_unit = 2; // UnitPixel
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_GetImageType(void*, uint32_t* out) {
  if (out) *out = 1; // ImageTypeBitmap
  return kGdipOk;
}
URN_MS_ABI uint32_t gp_GetImageFlags(void*, uint32_t* out) {
  if (out) *out = 2; // ImageFlagsHasAlpha
  return kGdipOk;
}
URN_MS_ABI uint32_t gp_GetImagePixelFormat(void* hImg, uint32_t* out) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.images.find(h32(hImg));
  if (out) *out = (it != st.images.end()) ? it->second->pixel_format : 0x0026200Au;
  return kGdipOk;
}
URN_MS_ABI uint32_t gp_GetImageRes(void*, float* out) {
  if (out) *out = 96.0f;
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_ImageRotateFlip(void* hImg, uint32_t rf_raw) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.images.find(h32(hImg));
  if (it == st.images.end() || !it->second->scan0) return 2;
  GpImageObj* img = it->second;
  uint32_t rf = rf_raw & 7u;
  if (rf == 0) return kGdipOk;
  cairo_surface_flush(img->surf);
  int32_t sw = img->width, sh = img->height;
  int32_t rot = rf & 3u;
  bool flip_x = (rf & 4u) != 0;
  int32_t dw = (rot & 1) ? sh : sw;
  int32_t dh = (rot & 1) ? sw : sh;
  int32_t dstride = dw * 4;
  auto* dst = static_cast<uint8_t*>(low32_calloc(1, static_cast<size_t>(dstride) * static_cast<size_t>(dh)));
  if (!dst) return 3;
  for (int32_t sy = 0; sy < sh; ++sy) {
    for (int32_t sx = 0; sx < sw; ++sx) {
      int32_t tx = sx, ty = sy;
      if (rot == 1)      { tx = sh - 1 - sy; ty = sx; }
      else if (rot == 2) { tx = sw - 1 - sx; ty = sh - 1 - sy; }
      else if (rot == 3) { tx = sy;          ty = sw - 1 - sx; }
      if (flip_x) tx = dw - 1 - tx;
      std::memcpy(dst + ty * dstride + tx * 4, img->scan0 + sy * img->stride + sx * 4, 4);
    }
  }
  if (img->surf) cairo_surface_destroy(img->surf);
  if (img->owns_scan0 && img->scan0) low32_free(img->scan0);
  img->scan0 = dst; img->owns_scan0 = true;
  img->width = dw; img->height = dh; img->stride = dstride;
  img->surf = cairo_image_surface_create_for_data(img->scan0, CAIRO_FORMAT_ARGB32, dw, dh, dstride);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_CloneBitmapAreaI(int32_t sx, int32_t sy, int32_t rw, int32_t rh,
                                        uint32_t fmt, void* hSrc, void** out) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.images.find(h32(hSrc));
  if (it == st.images.end() || !out) return 2;
  const auto* src = it->second;
  int32_t w = std::max(1, rw);
  int32_t h = std::max(1, rh);
  if (src->surf) cairo_surface_flush(src->surf);
  int32_t stride = w * 4;
  auto* scan0 = static_cast<uint8_t*>(low32_calloc(1, static_cast<size_t>(stride) * static_cast<size_t>(h)));
  if (!scan0) return 3;
  if (src->scan0) {
    for (int32_t row = 0; row < h; ++row) {
      int32_t src_y = sy + row;
      if (src_y < 0 || src_y >= src->height) continue;
      int32_t copy_x0 = std::max(0, -sx);
      int32_t copy_x1 = std::min(w, src->width - sx);
      if (copy_x1 > copy_x0) {
        std::memcpy(scan0 + row * stride + copy_x0 * 4,
                    src->scan0 + src_y * src->stride + (sx + copy_x0) * 4,
                    static_cast<size_t>(copy_x1 - copy_x0) * 4);
      }
    }
  }
  auto* dst = new GpImageObj{
      cairo_image_surface_create_for_data(scan0, CAIRO_FORMAT_ARGB32, w, h, stride),
      w, h, stride, scan0, true, fmt ? fmt : src->pixel_format};
  uint32_t id = st.next_id++;
  st.images[id] = dst;
  *out = to_h(id);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_DrawImageRectRect(void* hG, void* hImg, float dx, float dy, float dw, float dh,
                                         float sx, float sy, float sw, float sh, int32_t /*unit*/,
                                         void* /*attrs*/, void* /*cb*/, void* /*cbData*/) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(h32(hG));
  auto iit = st.images.find(h32(hImg));
  if (git == st.graphics.end() || iit == st.images.end() || !iit->second->surf) return 2;
  if (dw == 0.0f || dh == 0.0f || sw == 0.0f || sh == 0.0f) return kGdipOk;
  cairo_t* cr = git->second->cr;
  cairo_save(cr);
  cairo_rectangle(cr, dx, dy, dw, dh);
  cairo_clip(cr);
  cairo_translate(cr, dx, dy);
  cairo_scale(cr, static_cast<double>(dw) / sw, static_cast<double>(dh) / sh);
  cairo_set_source_surface(cr, iit->second->surf, -sx, -sy);
  cairo_pattern_set_filter(cairo_get_source(cr), cairo_filter_for_interp(git->second->interp_mode));
  cairo_paint(cr);
  cairo_restore(cr);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_DrawImageRect(void* hG, void* hImg, float dx, float dy, float dw, float dh) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(h32(hG));
  auto iit = st.images.find(h32(hImg));
  if (git == st.graphics.end() || iit == st.images.end() || !iit->second->surf) return 2;
  cairo_save(git->second->cr);
  cairo_translate(git->second->cr, dx, dy);
  if (iit->second->width > 0 && iit->second->height > 0) {
    cairo_scale(git->second->cr, dw / iit->second->width, dh / iit->second->height);
  }
  cairo_set_source_surface(git->second->cr, iit->second->surf, 0, 0);
  cairo_paint(git->second->cr);
  cairo_restore(git->second->cr);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_DrawImagePointsRect(void* hG, void* hImg, const PointF* pts, int32_t /*cnt*/,
                                           float sx, float sy, float sw, float sh, int32_t /*unit*/,
                                           void* /*attrs*/, void* /*cb*/, void* /*cbData*/) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(h32(hG));
  auto iit = st.images.find(h32(hImg));
  if (git == st.graphics.end() || iit == st.images.end() || !pts) return 2;
  if (sw <= 0.0f) sw = static_cast<float>(iit->second->width);
  if (sh <= 0.0f) sh = static_cast<float>(iit->second->height);
  cairo_save(git->second->cr);
  cairo_matrix_t m{};
  cairo_matrix_init(&m, (pts[1].x - pts[0].x) / sw, (pts[1].y - pts[0].y) / sw,
                    (pts[2].x - pts[0].x) / sh, (pts[2].y - pts[0].y) / sh, pts[0].x, pts[0].y);
  cairo_transform(git->second->cr, &m);
  cairo_set_source_surface(git->second->cr, iit->second->surf, -sx, -sy);
  cairo_rectangle(git->second->cr, 0, 0, sw, sh);
  cairo_fill(git->second->cr);
  cairo_restore(git->second->cr);
  return kGdipOk;
}

uint32_t decode_bytes_to_gp_image(const uint8_t* bytes, size_t len) {
  if (!bytes || len == 0) return 0;
  struct MemBuf { const uint8_t* ptr; size_t size; size_t pos; };
  MemBuf mb{bytes, len, 0};
  auto* av_buf = static_cast<uint8_t*>(av_malloc(32768));
  if (!av_buf) return 0;
  AVIOContext* avio = avio_alloc_context(av_buf, 32768, 0, &mb,
    [](void* opq, uint8_t* dst, int sz) -> int {
      auto* m = static_cast<MemBuf*>(opq);
      if (m->pos >= m->size) return AVERROR_EOF;
      size_t n = std::min<size_t>(static_cast<size_t>(sz), m->size - m->pos);
      std::memcpy(dst, m->ptr + m->pos, n);
      m->pos += n;
      return static_cast<int>(n);
    }, nullptr,
    [](void* opq, int64_t off, int whence) -> int64_t {
      auto* m = static_cast<MemBuf*>(opq);
      if (whence == AVSEEK_SIZE) return static_cast<int64_t>(m->size);
      int64_t np = (whence == SEEK_CUR) ? static_cast<int64_t>(m->pos) + off
                 : (whence == SEEK_END) ? static_cast<int64_t>(m->size) + off : off;
      if (np < 0 || static_cast<size_t>(np) > m->size) return -1;
      m->pos = static_cast<size_t>(np);
      return np;
    });
  AVFormatContext* fmt = avformat_alloc_context();
  fmt->pb = avio;
  if (avformat_open_input(&fmt, nullptr, nullptr, nullptr) < 0) {
    avformat_free_context(fmt); av_free(avio->buffer); avio_context_free(&avio); return 0;
  }
  avformat_find_stream_info(fmt, nullptr);
  int vidx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
  if (vidx < 0) { avformat_close_input(&fmt); avio_context_free(&avio); return 0; }
  const AVCodec* codec = avcodec_find_decoder(fmt->streams[vidx]->codecpar->codec_id);
  AVCodecContext* cc = codec ? avcodec_alloc_context3(codec) : nullptr;
  if (!cc || avcodec_parameters_to_context(cc, fmt->streams[vidx]->codecpar) < 0 || avcodec_open2(cc, codec, nullptr) < 0) {
    if (cc) avcodec_free_context(&cc);
    avformat_close_input(&fmt); avio_context_free(&avio); return 0;
  }
  AVPacket* pkt = av_packet_alloc();
  AVFrame* frm = av_frame_alloc();
  bool decoded = false;
  while (av_read_frame(fmt, pkt) >= 0) {
    if (pkt->stream_index == vidx && avcodec_send_packet(cc, pkt) >= 0 && avcodec_receive_frame(cc, frm) >= 0) {
      decoded = true; av_packet_unref(pkt); break;
    }
    av_packet_unref(pkt);
  }
  if (!decoded) { avcodec_send_packet(cc, nullptr); decoded = (avcodec_receive_frame(cc, frm) >= 0); }
  uint32_t out_id = 0;
  if (decoded && frm->width > 0 && frm->height > 0) {
    int w = frm->width, h = frm->height, stride = w * 4;
    auto* scan0 = static_cast<uint8_t*>(low32_calloc(1, static_cast<size_t>(stride) * static_cast<size_t>(h)));
    SwsContext* sws = sws_getContext(w, h, static_cast<AVPixelFormat>(frm->format),
                                     w, h, AV_PIX_FMT_BGRA, SWS_BILINEAR, nullptr, nullptr, nullptr);
    uint8_t* dst_s[4] = {scan0, nullptr, nullptr, nullptr};
    int dst_l[4] = {stride, 0, 0, 0};
    sws_scale(sws, frm->data, frm->linesize, 0, h, dst_s, dst_l);
    sws_freeContext(sws);
    for (int i = 0; i < w * h; ++i) {
      uint8_t* p = scan0 + i * 4;
      uint32_t al = p[3];
      if (al < 255) { p[0] = (p[0] * al + 127) / 255; p[1] = (p[1] * al + 127) / 255; p[2] = (p[2] * al + 127) / 255; }
    }
    auto* img = new GpImageObj{cairo_image_surface_create_for_data(scan0, CAIRO_FORMAT_ARGB32, w, h, stride),
                               w, h, stride, scan0, true, 0x0026200Au};
    auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
    out_id = st.next_id++;
    st.images[out_id] = img;
  }
  av_frame_free(&frm); av_packet_free(&pkt);
  avcodec_free_context(&cc); avformat_close_input(&fmt); avio_context_free(&avio);
  return out_id;
}

URN_MS_ABI uint32_t gp_LoadImageFromStream(void* stm, void** out) {
  if (!stm || !out) return 2;
  *out = nullptr;
  auto* vtbl = *static_cast<uint64_t**>(stm);
  if (!vtbl) return 2;
  uint64_t read_fn = vtbl[3];
  uint64_t seek_fn = vtbl[5];
  cpu::backend().call_guest64(seek_fn, reinterpret_cast<uint64_t>(stm), 0ULL, 0ULL, 0ULL, 0ULL);
  std::vector<uint8_t> raw;
  std::vector<uint8_t> chunk(16384);
  uint32_t got = 0;
  for (;;) {
    got = 0;
    cpu::backend().call_guest64(read_fn, reinterpret_cast<uint64_t>(stm),
                                reinterpret_cast<uint64_t>(chunk.data()), 16384ULL,
                                reinterpret_cast<uint64_t>(&got), 0ULL);
    if (got == 0) break;
    raw.insert(raw.end(), chunk.data(), chunk.data() + got);
    if (got < 16384u || raw.size() > 128 * 1024 * 1024) break;
  }
  uint32_t id = decode_bytes_to_gp_image(raw.data(), raw.size());
  if (!id) return 1;
  *out = to_h(id);
  return kGdipOk;
}
uint32_t gp32_LoadImageFromStream(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 2;
  *static_cast<uint32_t*>(p32(a[1])) = 0;
  uint32_t stm = a[0];
  uint32_t vtbl = *static_cast<uint32_t*>(p32(stm));
  uint32_t read_fn = static_cast<uint32_t*>(p32(vtbl))[3];
  uint32_t seek_fn = static_cast<uint32_t*>(p32(vtbl))[5];
  uint32_t seek_args[5] = {stm, 0, 0, 0, 0};
  cpu::call_guest32(seek_fn, seek_args, 5);

  std::vector<uint8_t> raw;
  void* chunk = low32_malloc(16384);
  auto* got32 = static_cast<uint32_t*>(low32_calloc(1, 4));
  while (chunk && got32) {
    *got32 = 0;
    uint32_t rargs[4] = {stm, to32(chunk), 16384u, to32(got32)};
    cpu::call_guest32(read_fn, rargs, 4);
    if (*got32 == 0) break;
    const auto* p = static_cast<const uint8_t*>(chunk);
    raw.insert(raw.end(), p, p + *got32);
    if (*got32 < 16384u || raw.size() > 128 * 1024 * 1024) break;
  }
  low32_free(got32);
  low32_free(chunk);
  if (raw.empty()) return 1;
  uint32_t id = decode_bytes_to_gp_image(raw.data(), raw.size());
  if (!id) return 1;
  *static_cast<uint32_t*>(p32(a[1])) = id;
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_CreateBitmapFromFile(LPCWSTR ws, void** out) {
  if (!ws || !out) return 2;
  std::string wp = utf::wstr_to_utf8(ws);
  auto hp = Runtime::instance().vfs.to_host_path(wp, false);
  FILE* f = std::fopen(hp.c_str(), "rb");
  if (!f) return 2;
  std::fseek(f, 0, SEEK_END);
  long sz = std::ftell(f);
  std::fseek(f, 0, SEEK_SET);
  if (sz <= 0) { std::fclose(f); return 2; }
  std::vector<uint8_t> buf(static_cast<size_t>(sz));
  std::fread(buf.data(), 1, buf.size(), f);
  std::fclose(f);
  uint32_t id = decode_bytes_to_gp_image(buf.data(), buf.size());
  if (!id) return 1;
  *out = to_h(id);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_CreateBitmapFromGdiDib(const uint32_t* bmi, const uint8_t* src, void** out) {
  if (!bmi || !src || !out) return 2;
  int32_t w = std::max(1, static_cast<int32_t>(bmi[1]));
  int32_t raw_h = static_cast<int32_t>(bmi[2]);
  int32_t h = std::max(1, std::abs(raw_h));
  uint16_t bpp = static_cast<uint16_t>(bmi[3] >> 16);
  if (!bpp) bpp = 32;
  int32_t src_stride = ((w * bpp + 31) / 32) * 4;
  int32_t dst_stride = w * 4;
  auto* scan0 = static_cast<uint8_t*>(low32_calloc(1, static_cast<size_t>(dst_stride) * static_cast<size_t>(h)));
  for (int32_t y = 0; y < h; ++y) {
    int32_t sy = (raw_h > 0) ? (h - 1 - y) : y;
    const uint8_t* sr = src + sy * src_stride;
    uint8_t* dr = scan0 + y * dst_stride;
    for (int32_t x = 0; x < w; ++x) {
      if (bpp == 24) {
        dr[x * 4 + 0] = sr[x * 3 + 0]; dr[x * 4 + 1] = sr[x * 3 + 1]; dr[x * 4 + 2] = sr[x * 3 + 2]; dr[x * 4 + 3] = 0xFF;
      } else {
        std::memcpy(dr + x * 4, sr + x * 4, 4);
        dr[x * 4 + 3] = 0xFF;
      }
    }
  }
  auto* img = new GpImageObj{cairo_image_surface_create_for_data(scan0, CAIRO_FORMAT_ARGB32, w, h, dst_stride),
                             w, h, dst_stride, scan0, true, 0x0026200Au};
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  uint32_t id = st.next_id++;
  st.images[id] = img;
  *out = to_h(id);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_CreateBitmapFromHBITMAP(void* /*hbm*/, void* /*hpal*/, void** out) {
  if (!out) return 2;
  int32_t w = 64, h = 64, stride = w * 4;
  auto* scan0 = static_cast<uint8_t*>(low32_calloc(1, static_cast<size_t>(stride) * static_cast<size_t>(h)));
  auto* img = new GpImageObj{cairo_image_surface_create_for_data(scan0, CAIRO_FORMAT_ARGB32, w, h, stride),
                             w, h, stride, scan0, true, 0x0026200Au};
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  uint32_t id = st.next_id++;
  st.images[id] = img;
  *out = to_h(id);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_SaveImageToFile(void* hImg, LPCWSTR ws, const void* /*clsid*/, const void* /*params*/) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.images.find(h32(hImg));
  if (it == st.images.end() || !it->second->surf || !ws) return 2;
  std::string wp = utf::wstr_to_utf8(ws);
  auto hp = Runtime::instance().vfs.to_host_path(wp, true);
  return (cairo_surface_write_to_png(it->second->surf, hp.c_str()) == CAIRO_STATUS_SUCCESS) ? kGdipOk : 1;
}

URN_MS_ABI uint32_t gp_GetImageEncodersSize(uint32_t* num, uint32_t* sz) {
  if (num) *num = 1;
  if (sz)  *sz = 128;
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_GetImageEncoders(uint32_t /*num*/, uint32_t sz, void* encoders) {
  if (!encoders || sz < 76) return 2;
  std::memset(encoders, 0, sz);
  static const uint8_t kPngClsid[16] = {0x06,0xF4,0x7C,0x55,0x04,0x1A,0xD3,0x11,0x9A,0x73,0x00,0x00,0xF8,0x1E,0xF3,0x2E};
  std::memcpy(encoders, kPngClsid, 16);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_RecordMetafileStream(void*, void*, int32_t, const RectF*, int32_t, LPCWSTR, void** out) {
  if (out) *out = nullptr;
  return 1;
}

} // namespace

void register_gdiplus_text_img(Runtime& rt) {
  // Regions & Containers (8)
  rt.register_api_both<&gp_CreateRegionRectI>("gdiplus.dll",                        "GdipCreateRegionRectI");
  rt.register_api_both<&gp_CombineRegionRectI>("gdiplus.dll",                       "GdipCombineRegionRectI");
  rt.register_api_both<&gp_GetRegionBounds>("gdiplus.dll",                          "GdipGetRegionBounds");
  rt.register_api_both<&gp_GetRegionScansCount>("gdiplus.dll",                      "GdipGetRegionScansCount");
  rt.register_api_both<&gp_GetRegionScans>("gdiplus.dll",                           "GdipGetRegionScans");
  rt.register_api_both<&gp_SetClipRegion>("gdiplus.dll",                            "GdipSetClipRegion");
  rt.register_api_both<&gp_BeginContainer2>("gdiplus.dll",                          "GdipBeginContainer2");
  rt.register_api_both<&gp_EndContainer>("gdiplus.dll",                             "GdipEndContainer");

  // Text & Fonts (18)
  rt.register_api_both<&gp_NewInstalledFontCollection>("gdiplus.dll",               "GdipNewInstalledFontCollection");
  rt.register_api_both<&gp_PrivateAddFontFile>("gdiplus.dll",                       "GdipPrivateAddFontFile");
  rt.register_api_both<&gp_PrivateAddMemoryFont>("gdiplus.dll",                     "GdipPrivateAddMemoryFont");
  rt.register_api_both<&gp_GetFontCollectionFamilyCount>("gdiplus.dll",             "GdipGetFontCollectionFamilyCount");
  rt.register_api_with_32("gdiplus.dll", "GdipGetFontCollectionFamilyList",         &gp_GetFontCollectionFamilyList, 4, gp32_GetFontCollectionFamilyList);
  rt.register_api_both<&gp_CloneFontFamily>("gdiplus.dll",                          "GdipCloneFontFamily");
  rt.register_api_both<&gp_GetFamilyName>("gdiplus.dll",                            "GdipGetFamilyName");
  rt.register_api_both<&gp_CloneStringFormat>("gdiplus.dll",                        "GdipCloneStringFormat");
  rt.register_api_both<&gp_StringFormatGetGenericDefault>("gdiplus.dll",            "GdipStringFormatGetGenericDefault");
  rt.register_api_both<&gp_CreateFontFromDC>("gdiplus.dll",                         "GdipCreateFontFromDC");
  rt.register_api_both<&gp_CreateFontFromLogfontA>("gdiplus.dll",                   "GdipCreateFontFromLogfontA");
  rt.register_api_both<&gp_SetStringFormatAlign>("gdiplus.dll",                     "GdipSetStringFormatAlign");
  rt.register_api_both<&gp_SetStringFormatFlags>("gdiplus.dll",                     "GdipSetStringFormatFlags");
  rt.register_api_both<&gp_SetMeasurableCharRanges>("gdiplus.dll",                  "GdipSetStringFormatMeasurableCharacterRanges");
  rt.register_api_both<&gp_SetTextRenderingHint>("gdiplus.dll",                     "GdipSetTextRenderingHint");
  rt.register_api_both<&gp_DrawString>("gdiplus.dll",                               "GdipDrawString");
  rt.register_api_both<&gp_MeasureString>("gdiplus.dll",                            "GdipMeasureString");
  rt.register_api_with_32("gdiplus.dll", "GdipMeasureCharacterRanges",              &gp_MeasureCharacterRanges, 8, gp32_MeasureCharacterRanges);

  // Images & Codecs (27)
  rt.register_api_both<&gp_CloneImage>("gdiplus.dll",                               "GdipCloneImage");
  rt.register_api_both<&gp_CloneBitmapAreaI>("gdiplus.dll",                         "GdipCloneBitmapAreaI");
  rt.register_api_both<&gp_BitmapGetPixel>("gdiplus.dll",                           "GdipBitmapGetPixel");
  rt.register_api_both<&gp_GetImageBounds>("gdiplus.dll",                           "GdipGetImageBounds");
  rt.register_api_both<&gp_GetImageType>("gdiplus.dll",                             "GdipGetImageType");
  rt.register_api_both<&gp_GetImageFlags>("gdiplus.dll",                            "GdipGetImageFlags");
  rt.register_api_both<&gp_GetImagePixelFormat>("gdiplus.dll",                      "GdipGetImagePixelFormat");
  rt.register_api_both<&gp_GetImageRes>("gdiplus.dll",                              "GdipGetImageHorizontalResolution");
  rt.register_api_both<&gp_GetImageRes>("gdiplus.dll",                              "GdipGetImageVerticalResolution");
  rt.register_api_both<&gp_ImageRotateFlip>("gdiplus.dll",                          "GdipImageRotateFlip");
  rt.register_api_both<&gp_DrawImageRect>("gdiplus.dll",                            "GdipDrawImageRect");
  rt.register_api_both<&gp_DrawImageRectRect>("gdiplus.dll",                        "GdipDrawImageRectRect");
  rt.register_api_both<&gp_DrawImagePointsRect>("gdiplus.dll",                      "GdipDrawImagePointsRect");
  rt.register_api_with_32("gdiplus.dll", "GdipLoadImageFromStream",                 &gp_LoadImageFromStream, 2, gp32_LoadImageFromStream);
  rt.register_api_with_32("gdiplus.dll", "GdipLoadImageFromStreamICM",              &gp_LoadImageFromStream, 2, gp32_LoadImageFromStream);
  rt.register_api_with_32("gdiplus.dll", "GdipCreateBitmapFromStream",              &gp_LoadImageFromStream, 2, gp32_LoadImageFromStream);
  rt.register_api_with_32("gdiplus.dll", "GdipCreateBitmapFromStreamICM",           &gp_LoadImageFromStream, 2, gp32_LoadImageFromStream);
  rt.register_api_both<&gp_CreateBitmapFromFile>("gdiplus.dll",                     "GdipCreateBitmapFromFile");
  rt.register_api_both<&gp_CreateBitmapFromFile>("gdiplus.dll",                     "GdipCreateBitmapFromFileICM");
  rt.register_api_both<&gp_CreateBitmapFromFile>("gdiplus.dll",                     "GdipLoadImageFromFile");
  rt.register_api_both<&gp_CreateBitmapFromFile>("gdiplus.dll",                     "GdipLoadImageFromFileICM");
  rt.register_api_both<&gp_CreateBitmapFromGdiDib>("gdiplus.dll",                   "GdipCreateBitmapFromGdiDib");
  rt.register_api_both<&gp_CreateBitmapFromHBITMAP>("gdiplus.dll",                  "GdipCreateBitmapFromHBITMAP");
  rt.register_api_both<&gp_SaveImageToFile>("gdiplus.dll",                          "GdipSaveImageToFile");
  rt.register_api_both<&gp_GetImageEncodersSize>("gdiplus.dll",                     "GdipGetImageEncodersSize");
  rt.register_api_both<&gp_GetImageEncoders>("gdiplus.dll",                         "GdipGetImageEncoders");
  rt.register_api_both<&gp_RecordMetafileStream>("gdiplus.dll",                     "GdipRecordMetafileStream");
}

} // namespace urn::win32::gp
