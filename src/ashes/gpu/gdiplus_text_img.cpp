#include "ashes/gpu/gdiplus_internal.hpp"
#include "ashes/gpu/gdi_internal.hpp"
#include "runtime/runtime.hpp"
#include "cpu/win32_thunk.hpp"
#include "common/log.hpp"

#include <cairo/cairo-ft.h>
#include <algorithm>
#include <atomic>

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
// Regions & Containers (8 functions)
// ---------------------------------------------------------------------------
uint32_t gp_CreateRegionRectI(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 2;
  auto* r = static_cast<const RectI*>(p32(a[0]));
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  uint32_t id = st.next_id++;
  st.regions[id] = new GpRegionObj{static_cast<float>(r->x), static_cast<float>(r->y),
                                   static_cast<float>(r->w), static_cast<float>(r->h), false};
  *static_cast<uint32_t*>(p32(a[1])) = id;
  return kGdipOk;
}

uint32_t gp_CombineRegionRectI(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.regions.find(a[0]);
  if (it == st.regions.end() || !a[1]) return 2;
  auto* r = static_cast<const RectI*>(p32(a[1]));
  it->second->x = static_cast<float>(r->x); it->second->y = static_cast<float>(r->y);
  it->second->w = static_cast<float>(r->w); it->second->h = static_cast<float>(r->h);
  it->second->empty = (r->w <= 0 || r->h <= 0);
  return kGdipOk;
}

uint32_t gp_GetRegionBounds(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.regions.find(a[0]);
  if (it == st.regions.end() || !a[2]) return 2;
  auto* out = static_cast<RectF*>(p32(a[2]));
  if (it->second->empty) *out = RectF{0, 0, 0, 0};
  else *out = RectF{it->second->x, it->second->y, it->second->w, it->second->h};
  return kGdipOk;
}

uint32_t gp_GetRegionScansCount(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.regions.find(a[0]);
  if (it == st.regions.end() || !a[1]) return 2;
  *static_cast<uint32_t*>(p32(a[1])) = it->second->empty ? 0u : 1u;
  return kGdipOk;
}

uint32_t gp_GetRegionScans(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.regions.find(a[0]);
  if (it == st.regions.end() || !a[2]) return 2;
  if (it->second->empty) { *static_cast<uint32_t*>(p32(a[2])) = 0; return kGdipOk; }
  if (a[1]) *static_cast<RectF*>(p32(a[1])) = RectF{it->second->x, it->second->y, it->second->w, it->second->h};
  *static_cast<uint32_t*>(p32(a[2])) = 1;
  return kGdipOk;
}

uint32_t gp_SetClipRegion(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(a[0]);
  auto rit = st.regions.find(a[1]);
  if (git == st.graphics.end() || rit == st.regions.end()) return 2;
  cairo_reset_clip(git->second->cr);
  if (!rit->second->empty) {
    cairo_rectangle(git->second->cr, rit->second->x, rit->second->y, rit->second->w, rit->second->h);
    cairo_clip(git->second->cr);
  }
  return kGdipOk;
}

uint32_t gp_BeginContainer2(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(a[0]);
  if (git == st.graphics.end() || !a[1]) return 2;
  cairo_save(git->second->cr);
  static std::atomic<uint32_t> s_tok{1};
  *static_cast<uint32_t*>(p32(a[1])) = s_tok.fetch_add(1);
  return kGdipOk;
}

uint32_t gp_EndContainer(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(a[0]);
  if (git == st.graphics.end()) return 2;
  cairo_restore(git->second->cr);
  return kGdipOk;
}

// ---------------------------------------------------------------------------
// Text & Fonts (14 functions)
// ---------------------------------------------------------------------------
uint32_t gp_NewInstalledFontCollection(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 2;
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto* fc = new GpFontCollectionObj{};
  fc->families = {"MS Gothic", "Meiryo", "Source Han Sans JP", "Arial"};
  uint32_t id = st.next_id++;
  st.fcolls[id] = fc;
  *static_cast<uint32_t*>(p32(a[0])) = id;
  return kGdipOk;
}

uint32_t gp_PrivateAddFontFile(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.fcolls.find(a[0]);
  if (it != st.fcolls.end() && a[1]) {
    auto* ws = static_cast<LPCWSTR>(p32(a[1]));
    it->second->families.push_back(utf::wstr_to_utf8(ws));
  }
  return kGdipOk;
}

uint32_t gp_PrivateAddMemoryFont(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.fcolls.find(a[0]); it != st.fcolls.end()) {
    it->second->families.push_back("PrivateFont");
  }
  return kGdipOk;
}

uint32_t gp_GetFontCollectionFamilyCount(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.fcolls.find(a[0]);
  if (it == st.fcolls.end() || !a[1]) return 2;
  *static_cast<int32_t*>(p32(a[1])) = static_cast<int32_t>(it->second->families.size());
  return kGdipOk;
}

uint32_t gp_GetFontCollectionFamilyList(const uint32_t* a, cpu::Guest32Regs*) {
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

uint32_t gp_CloneFontFamily(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.families.find(a[0]);
  if (it == st.families.end() || !a[1]) return 2;
  uint32_t id = st.next_id++;
  st.families[id] = new GpFontFamilyObj(*it->second);
  *static_cast<uint32_t*>(p32(a[1])) = id;
  return kGdipOk;
}

uint32_t gp_GetFamilyName(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.families.find(a[0]);
  if (it == st.families.end() || !a[1]) return 2;
  std::u16string w = utf::utf8_to_utf16(it->second->name);
  size_t c = std::min<size_t>(w.size(), 31);
  auto* dst = static_cast<char16_t*>(p32(a[1]));
  std::memcpy(dst, w.data(), c * 2);
  dst[c] = 0;
  return kGdipOk;
}

uint32_t gp_CloneStringFormat(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.sfs.find(a[0]);
  if (it == st.sfs.end() || !a[1]) return 2;
  uint32_t id = st.next_id++;
  st.sfs[id] = new GpStringFormatObj(*it->second);
  *static_cast<uint32_t*>(p32(a[1])) = id;
  return kGdipOk;
}

uint32_t gp_StringFormatGetGenericDefault(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 2;
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  uint32_t id = st.next_id++;
  st.sfs[id] = new GpStringFormatObj{};
  *static_cast<uint32_t*>(p32(a[0])) = id;
  return kGdipOk;
}

uint32_t gp_SetStringFormatAlign(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.sfs.find(a[0]);
  if (it == st.sfs.end()) return 2;
  it->second->align = static_cast<int32_t>(a[1]);
  return kGdipOk;
}

uint32_t gp_SetStringFormatFlags(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.sfs.find(a[0]);
  if (it == st.sfs.end()) return 2;
  it->second->flags = a[1];
  return kGdipOk;
}

uint32_t gp_CreateFontFromDC(const uint32_t* a, cpu::Guest32Regs*) {
  // GdipCreateFontFromDC(HDC hdc, GpFont** font)
  if (!a[1]) return 2;
  std::string family = "sans-serif";
  float size = 16.0f;
  int32_t style = 0;
  {
    std::lock_guard<std::mutex> glock(gdi32_impl::gdi_mutex());
    if (auto* dc = gdi32_impl::find_gdi_dc_locked(a[0]); dc && dc->selected_font) {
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
  *static_cast<uint32_t*>(p32(a[1])) = id;
  return kGdipOk;
}

uint32_t gp_CreateFontFromLogfontA(const uint32_t* a, cpu::Guest32Regs*) {
  // GdipCreateFontFromLogfontA(HDC hdc, const LOGFONTA* logfont, GpFont** font)
  if (!a[1] || !a[2]) return 2;
  const auto* raw = static_cast<const uint8_t*>(p32(a[1]));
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
  *static_cast<uint32_t*>(p32(a[2])) = id;
  return kGdipOk;
}

uint32_t gp_SetMeasurableCharRanges(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.sfs.find(a[0]);
  if (it == st.sfs.end()) return 2;
  it->second->char_ranges.clear();
  if (a[2] && static_cast<int32_t>(a[1]) > 0) {
    auto* r = static_cast<const int32_t*>(p32(a[2]));
    for (int32_t i = 0; i < static_cast<int32_t>(a[1]); ++i) {
      it->second->char_ranges.emplace_back(r[i * 2], r[i * 2 + 1]);
    }
  }
  return kGdipOk;
}

uint32_t gp_SetTextRenderingHint(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.graphics.find(a[0]); it != st.graphics.end()) it->second->text_hint = static_cast<int32_t>(a[1]);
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

uint32_t gp_DrawString(const uint32_t* a, cpu::Guest32Regs*) {
  // GdipDrawString(graphics, str, len, font, layoutRect*, sf, brush)
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(a[0]);
  auto fit = st.fonts.find(a[3]);
  auto bit = st.brushes.find(a[6]);
  if (git == st.graphics.end() || fit == st.fonts.end() || bit == st.brushes.end()) return 2;
  std::string text = read_u16(a[1], static_cast<int32_t>(a[2]));
  cairo_t* cr = git->second->cr;
  apply_font(cr, *fit->second);
  apply_brush(cr, *bit->second);
  cairo_font_extents_t fext{};
  cairo_font_extents(cr, &fext);
  float ascent = (fext.ascent > 0.0) ? static_cast<float>(fext.ascent) : fit->second->size;
  float x = 0, y = ascent;
  if (a[4]) {
    auto* r = static_cast<const RectF*>(p32(a[4]));
    x = r->x;
    y = r->y + ascent;
    if (a[5] && r->w > 0.0f) {
      if (auto sfit = st.sfs.find(a[5]); sfit != st.sfs.end() && sfit->second->align != 0) {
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

uint32_t gp_MeasureString(const uint32_t* a, cpu::Guest32Regs*) {
  // GdipMeasureString(graphics, str, len, font, layoutRect*, sf, boundingBox*, codepointsFitted*, linesFilled*)
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(a[0]);
  auto fit = st.fonts.find(a[3]);
  if (git == st.graphics.end() || fit == st.fonts.end() || !a[6]) return 2;
  std::string text = read_u16(a[1], static_cast<int32_t>(a[2]));
  cairo_t* cr = git->second->cr;
  apply_font(cr, *fit->second);
  cairo_font_extents_t fext{};
  cairo_font_extents(cr, &fext);
  cairo_text_extents_t ext{};
  cairo_text_extents(cr, text.c_str(), &ext);
  auto* bb = static_cast<RectF*>(p32(a[6]));
  bb->x = a[4] ? static_cast<const RectF*>(p32(a[4]))->x : 0.0f;
  bb->y = a[4] ? static_cast<const RectF*>(p32(a[4]))->y : 0.0f;
  bb->w = static_cast<float>(std::max(ext.x_advance, ext.width));
  bb->h = (fext.ascent + fext.descent > 0.0) ? static_cast<float>(fext.ascent + fext.descent)
                                              : (fit->second->size * 1.25f);
  if (a[7]) *static_cast<int32_t*>(p32(a[7])) = static_cast<int32_t>(text.size());
  if (a[8]) *static_cast<int32_t*>(p32(a[8])) = 1;
  return kGdipOk;
}

uint32_t gp_MeasureCharacterRanges(const uint32_t* a, cpu::Guest32Regs*) {
  // GdipMeasureCharacterRanges(graphics, str, len, font, layoutRect*, sf, regionCount, regions*)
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
// Images & Codecs (17 functions)
// ---------------------------------------------------------------------------
uint32_t gp_CloneImage(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.images.find(a[0]);
  if (it == st.images.end() || !a[1]) return 2;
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
  *static_cast<uint32_t*>(p32(a[1])) = id;
  return kGdipOk;
}

uint32_t gp_BitmapGetPixel(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.images.find(a[0]);
  if (it == st.images.end() || !a[3]) return 2;
  int32_t x = static_cast<int32_t>(a[1]), y = static_cast<int32_t>(a[2]);
  if (x < 0 || y < 0 || x >= it->second->width || y >= it->second->height || !it->second->scan0) return 2;
  uint32_t px = 0;
  std::memcpy(&px, it->second->scan0 + y * it->second->stride + x * 4, 4);
  *static_cast<uint32_t*>(p32(a[3])) = px;
  return kGdipOk;
}

uint32_t gp_GetImageBounds(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.images.find(a[0]);
  if (it == st.images.end() || !a[1]) return 2;
  *static_cast<RectF*>(p32(a[1])) = RectF{0, 0, static_cast<float>(it->second->width), static_cast<float>(it->second->height)};
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = 2; // UnitPixel
  return kGdipOk;
}

uint32_t gp_GetImageType(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 1; // ImageTypeBitmap
  return kGdipOk;
}
uint32_t gp_GetImageFlags(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 2; // ImageFlagsHasAlpha
  return kGdipOk;
}
uint32_t gp_GetImagePixelFormat(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.images.find(a[0]);
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = (it != st.images.end()) ? it->second->pixel_format : 0x0026200Au;
  return kGdipOk;
}
uint32_t gp_GetImageRes(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<float*>(p32(a[1])) = 96.0f;
  return kGdipOk;
}
uint32_t gp_ImageRotateFlip(const uint32_t* a, cpu::Guest32Regs*) {
  // RotateFlipType: bit0..1 = 90deg steps (0=0,1=90,2=180,3=270), bit2 = flipX after rotate
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.images.find(a[0]);
  if (it == st.images.end() || !it->second->scan0) return 2;
  GpImageObj* img = it->second;
  uint32_t rf = a[1] & 7u;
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

uint32_t gp_CloneBitmapAreaI(const uint32_t* a, cpu::Guest32Regs*) {
  // GdipCloneBitmapAreaI(x, y, width, height, format, srcBitmap, dstBitmap**)
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.images.find(a[5]);
  if (it == st.images.end() || !a[6]) return 2;
  const auto* src = it->second;
  int32_t sx = static_cast<int32_t>(a[0]);
  int32_t sy = static_cast<int32_t>(a[1]);
  int32_t w  = std::max(1, static_cast<int32_t>(a[2]));
  int32_t h  = std::max(1, static_cast<int32_t>(a[3]));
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
      w, h, stride, scan0, true, a[4] ? a[4] : src->pixel_format};
  uint32_t id = st.next_id++;
  st.images[id] = dst;
  *static_cast<uint32_t*>(p32(a[6])) = id;
  return kGdipOk;
}

uint32_t gp_DrawImageRectRect(const uint32_t* a, cpu::Guest32Regs*) {
  // GdipDrawImageRectRect(g, img, dstx, dsty, dstw, dsth, srcx, srcy, srcw, srch, srcUnit, imgAttrs, cb, cbData)
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(a[0]);
  auto iit = st.images.find(a[1]);
  if (git == st.graphics.end() || iit == st.images.end() || !iit->second->surf) return 2;
  float dx = f32(a[2]), dy = f32(a[3]), dw = f32(a[4]), dh = f32(a[5]);
  float sx = f32(a[6]), sy = f32(a[7]), sw = f32(a[8]), sh = f32(a[9]);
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

uint32_t gp_DrawImageRect(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(a[0]);
  auto iit = st.images.find(a[1]);
  if (git == st.graphics.end() || iit == st.images.end() || !iit->second->surf) return 2;
  float dx = f32(a[2]), dy = f32(a[3]), dw = f32(a[4]), dh = f32(a[5]);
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

uint32_t gp_DrawImagePointsRect(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(a[0]);
  auto iit = st.images.find(a[1]);
  if (git == st.graphics.end() || iit == st.images.end() || !a[2]) return 2;
  auto* pts = static_cast<const PointF*>(p32(a[2]));
  float sw = f32(a[6]), sh = f32(a[7]);
  if (sw <= 0.0f) sw = static_cast<float>(iit->second->width);
  if (sh <= 0.0f) sh = static_cast<float>(iit->second->height);
  cairo_save(git->second->cr);
  cairo_matrix_t m{};
  cairo_matrix_init(&m, (pts[1].x - pts[0].x) / sw, (pts[1].y - pts[0].y) / sw,
                    (pts[2].x - pts[0].x) / sh, (pts[2].y - pts[0].y) / sh, pts[0].x, pts[0].y);
  cairo_transform(git->second->cr, &m);
  cairo_set_source_surface(git->second->cr, iit->second->surf, -f32(a[4]), -f32(a[5]));
  cairo_rectangle(git->second->cr, 0, 0, sw, sh);
  cairo_fill(git->second->cr);
  cairo_restore(git->second->cr);
  return kGdipOk;
}

struct MemAvioCtx { const uint8_t* data; size_t size; size_t pos; };

int mem_avio_read(void* opaque, uint8_t* buf, int buf_size) {
  auto* c = static_cast<MemAvioCtx*>(opaque);
  if (c->pos >= c->size) return AVERROR_EOF;
  size_t n = std::min<size_t>(static_cast<size_t>(buf_size), c->size - c->pos);
  std::memcpy(buf, c->data + c->pos, n);
  c->pos += n;
  return static_cast<int>(n);
}

int64_t mem_avio_seek(void* opaque, int64_t off, int whence) {
  auto* c = static_cast<MemAvioCtx*>(opaque);
  if (whence == 0x10000 /*AVSEEK_SIZE*/) return static_cast<int64_t>(c->size);
  int64_t np = (whence == SEEK_SET) ? off : (whence == SEEK_CUR) ? (static_cast<int64_t>(c->pos) + off)
                                    : (static_cast<int64_t>(c->size) + off);
  if (np < 0 || static_cast<size_t>(np) > c->size) return -1;
  c->pos = static_cast<size_t>(np);
  return np;
}

uint32_t gp_LoadImageFromStream(const uint32_t* a, cpu::Guest32Regs*) {
  // GpStatus GdipLoadImageFromStream(IStream* stream, GpImage** image)
  if (!a[0] || !a[1]) return 2;
  *static_cast<uint32_t*>(p32(a[1])) = 0;

  // Read all bytes from guest 32-bit COM IStream (slot 5 = Seek, slot 3 = Read)
  uint32_t stm = a[0];
  uint32_t vtbl = *static_cast<uint32_t*>(p32(stm));
  uint32_t read_fn = static_cast<uint32_t*>(p32(vtbl))[3];
  uint32_t seek_fn = static_cast<uint32_t*>(p32(vtbl))[5];
  uint32_t seek_args[5] = {stm, 0, 0, 0 /*STREAM_SEEK_SET*/, 0};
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
  if (raw.empty()) {
    URN_WARN("gdiplus", "GdipLoadImageFromStream: empty stream (stm=0x%x)", stm);
    return 1;
  }

  // Decode PNG/JPEG/BMP/GIF/WebP via FFmpeg into premultiplied ARGB32 (BGRA byte order)
  MemAvioCtx mctx{raw.data(), raw.size(), 0};
  auto* avio_buf = static_cast<uint8_t*>(av_malloc(16384));
  AVIOContext* avio = avio_alloc_context(avio_buf, 16384, 0, &mctx, &mem_avio_read, nullptr, &mem_avio_seek);
  AVFormatContext* fmt = avformat_alloc_context();
  fmt->pb = avio;
  int open_rc = avformat_open_input(&fmt, nullptr, nullptr, nullptr);
  if (open_rc < 0) {
    URN_WARN("gdiplus", "GdipLoadImageFromStream: avformat_open_input rc=%d sz=%zu head=%02x%02x%02x%02x%02x%02x%02x%02x",
             open_rc, raw.size(),
             raw.size() > 0 ? raw[0] : 0, raw.size() > 1 ? raw[1] : 0,
             raw.size() > 2 ? raw[2] : 0, raw.size() > 3 ? raw[3] : 0,
             raw.size() > 4 ? raw[4] : 0, raw.size() > 5 ? raw[5] : 0,
             raw.size() > 6 ? raw[6] : 0, raw.size() > 7 ? raw[7] : 0);
    avio_context_free(&avio);
    return 1;
  }
  avformat_find_stream_info(fmt, nullptr);
  int vidx = -1;
  for (unsigned i = 0; i < fmt->nb_streams; ++i) {
    if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) { vidx = static_cast<int>(i); break; }
  }
  if (vidx < 0) { avformat_close_input(&fmt); avio_context_free(&avio); return 1; }
  auto* par = fmt->streams[vidx]->codecpar;
  const AVCodec* dec = avcodec_find_decoder(par->codec_id);
  AVCodecContext* cc = dec ? avcodec_alloc_context3(dec) : nullptr;
  if (!cc || avcodec_parameters_to_context(cc, par) < 0 || avcodec_open2(cc, dec, nullptr) < 0) {
    if (cc) avcodec_free_context(&cc);
    avformat_close_input(&fmt); avio_context_free(&avio);
    return 1;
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
  if (!decoded) {
    avcodec_send_packet(cc, nullptr);
    decoded = (avcodec_receive_frame(cc, frm) >= 0);
  }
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
    // Premultiply alpha for Cairo CAIRO_FORMAT_ARGB32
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
  if (!out_id) return 1;
  *static_cast<uint32_t*>(p32(a[1])) = out_id;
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

uint32_t gp_CreateBitmapFromFile(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 2;
  auto* ws = static_cast<LPCWSTR>(p32(a[0]));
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
  *static_cast<uint32_t*>(p32(a[1])) = id;
  return kGdipOk;
}

uint32_t gp_CreateBitmapFromGdiDib(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1] || !a[2]) return 2;
  const auto* bmi = static_cast<const uint32_t*>(p32(a[0]));
  int32_t w = std::max(1, static_cast<int32_t>(bmi[1]));
  int32_t raw_h = static_cast<int32_t>(bmi[2]);
  int32_t h = std::max(1, std::abs(raw_h));
  uint16_t bpp = static_cast<uint16_t>(bmi[3] >> 16);
  if (!bpp) bpp = 32;
  int32_t src_stride = ((w * bpp + 31) / 32) * 4;
  int32_t dst_stride = w * 4;
  const auto* src = static_cast<const uint8_t*>(p32(a[1]));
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
  *static_cast<uint32_t*>(p32(a[2])) = id;
  return kGdipOk;
}

uint32_t gp_CreateBitmapFromHBITMAP(const uint32_t* a, cpu::Guest32Regs*) {
  // GdipCreateBitmapFromHBITMAP(HBITMAP hbm, HPALETTE hpal, GpBitmap** bitmap)
  if (!a[2]) return 2;
  int32_t w = 64, h = 64, stride = w * 4;
  auto* scan0 = static_cast<uint8_t*>(low32_calloc(1, static_cast<size_t>(stride) * static_cast<size_t>(h)));
  auto* img = new GpImageObj{cairo_image_surface_create_for_data(scan0, CAIRO_FORMAT_ARGB32, w, h, stride),
                             w, h, stride, scan0, true, 0x0026200Au};
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  uint32_t id = st.next_id++;
  st.images[id] = img;
  *static_cast<uint32_t*>(p32(a[2])) = id;
  return kGdipOk;
}

uint32_t gp_SaveImageToFile(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.images.find(a[0]);
  if (it == st.images.end() || !it->second->surf || !a[1]) return 2;
  auto* ws = static_cast<LPCWSTR>(p32(a[1]));
  std::string wp = utf::wstr_to_utf8(ws);
  auto hp = Runtime::instance().vfs.to_host_path(wp, true);
  return (cairo_surface_write_to_png(it->second->surf, hp.c_str()) == CAIRO_STATUS_SUCCESS) ? kGdipOk : 1;
}

uint32_t gp_GetImageEncodersSize(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0]) *static_cast<uint32_t*>(p32(a[0])) = 1;
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 128;
  return kGdipOk;
}

uint32_t gp_GetImageEncoders(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2] || a[1] < 76) return 2;
  std::memset(p32(a[2]), 0, a[1]);
  // PNG encoder CLSID {557CF406-1A04-11D3-9A73-0000F81EF32E}
  static const uint8_t kPngClsid[16] = {0x06,0xF4,0x7C,0x55,0x04,0x1A,0xD3,0x11,0x9A,0x73,0x00,0x00,0xF8,0x1E,0xF3,0x2E};
  std::memcpy(p32(a[2]), kPngClsid, 16);
  return kGdipOk;
}

uint32_t gp_RecordMetafileStream(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[6]) *static_cast<uint32_t*>(p32(a[6])) = 0;
  return 1;
}

} // namespace

void register_gdiplus_text_img() {
  // Regions & Containers (8)
  reg32_custom("gdiplus.dll", "GdipCreateRegionRectI",                        2, gp_CreateRegionRectI);
  reg32_custom("gdiplus.dll", "GdipCombineRegionRectI",                       3, gp_CombineRegionRectI);
  reg32_custom("gdiplus.dll", "GdipGetRegionBounds",                          3, gp_GetRegionBounds);
  reg32_custom("gdiplus.dll", "GdipGetRegionScansCount",                      3, gp_GetRegionScansCount);
  reg32_custom("gdiplus.dll", "GdipGetRegionScans",                           4, gp_GetRegionScans);
  reg32_custom("gdiplus.dll", "GdipSetClipRegion",                            3, gp_SetClipRegion);
  reg32_custom("gdiplus.dll", "GdipBeginContainer2",                          2, gp_BeginContainer2);
  reg32_custom("gdiplus.dll", "GdipEndContainer",                             2, gp_EndContainer);

  // Text & Fonts (14)
  reg32_custom("gdiplus.dll", "GdipNewInstalledFontCollection",               1, gp_NewInstalledFontCollection);
  reg32_custom("gdiplus.dll", "GdipPrivateAddFontFile",                       2, gp_PrivateAddFontFile);
  reg32_custom("gdiplus.dll", "GdipPrivateAddMemoryFont",                     3, gp_PrivateAddMemoryFont);
  reg32_custom("gdiplus.dll", "GdipGetFontCollectionFamilyCount",             2, gp_GetFontCollectionFamilyCount);
  reg32_custom("gdiplus.dll", "GdipGetFontCollectionFamilyList",              4, gp_GetFontCollectionFamilyList);
  reg32_custom("gdiplus.dll", "GdipCloneFontFamily",                          2, gp_CloneFontFamily);
  reg32_custom("gdiplus.dll", "GdipGetFamilyName",                            3, gp_GetFamilyName);
  reg32_custom("gdiplus.dll", "GdipCloneStringFormat",                        2, gp_CloneStringFormat);
  reg32_custom("gdiplus.dll", "GdipStringFormatGetGenericDefault",            1, gp_StringFormatGetGenericDefault);
  reg32_custom("gdiplus.dll", "GdipCreateFontFromDC",                         2, gp_CreateFontFromDC);
  reg32_custom("gdiplus.dll", "GdipCreateFontFromLogfontA",                   3, gp_CreateFontFromLogfontA);
  reg32_custom("gdiplus.dll", "GdipSetStringFormatAlign",                     2, gp_SetStringFormatAlign);
  reg32_custom("gdiplus.dll", "GdipSetStringFormatFlags",                     2, gp_SetStringFormatFlags);
  reg32_custom("gdiplus.dll", "GdipSetStringFormatMeasurableCharacterRanges", 3, gp_SetMeasurableCharRanges);
  reg32_custom("gdiplus.dll", "GdipSetTextRenderingHint",                     2, gp_SetTextRenderingHint);
  reg32_custom("gdiplus.dll", "GdipDrawString",                               7, gp_DrawString);
  reg32_custom("gdiplus.dll", "GdipMeasureString",                            9, gp_MeasureString);
  reg32_custom("gdiplus.dll", "GdipMeasureCharacterRanges",                   8, gp_MeasureCharacterRanges);

  // Images & Codecs (17)
  reg32_custom("gdiplus.dll", "GdipCloneImage",                               2, gp_CloneImage);
  reg32_custom("gdiplus.dll", "GdipCloneBitmapAreaI",                         7, gp_CloneBitmapAreaI);
  reg32_custom("gdiplus.dll", "GdipBitmapGetPixel",                           4, gp_BitmapGetPixel);
  reg32_custom("gdiplus.dll", "GdipGetImageBounds",                           3, gp_GetImageBounds);
  reg32_custom("gdiplus.dll", "GdipGetImageType",                             2, gp_GetImageType);
  reg32_custom("gdiplus.dll", "GdipGetImageFlags",                            2, gp_GetImageFlags);
  reg32_custom("gdiplus.dll", "GdipGetImagePixelFormat",                      2, gp_GetImagePixelFormat);
  reg32_custom("gdiplus.dll", "GdipGetImageHorizontalResolution",             2, gp_GetImageRes);
  reg32_custom("gdiplus.dll", "GdipGetImageVerticalResolution",               2, gp_GetImageRes);
  reg32_custom("gdiplus.dll", "GdipImageRotateFlip",                          2, gp_ImageRotateFlip);
  reg32_custom("gdiplus.dll", "GdipDrawImageRect",                            6, gp_DrawImageRect);
  reg32_custom("gdiplus.dll", "GdipDrawImageRectRect",                       14, gp_DrawImageRectRect);
  reg32_custom("gdiplus.dll", "GdipDrawImagePointsRect",                     12, gp_DrawImagePointsRect);
  reg32_custom("gdiplus.dll", "GdipLoadImageFromStream",                      2, gp_LoadImageFromStream);
  reg32_custom("gdiplus.dll", "GdipLoadImageFromStreamICM",                   2, gp_LoadImageFromStream);
  reg32_custom("gdiplus.dll", "GdipCreateBitmapFromStream",                   2, gp_LoadImageFromStream);
  reg32_custom("gdiplus.dll", "GdipCreateBitmapFromStreamICM",                2, gp_LoadImageFromStream);
  reg32_custom("gdiplus.dll", "GdipCreateBitmapFromFile",                     2, gp_CreateBitmapFromFile);
  reg32_custom("gdiplus.dll", "GdipCreateBitmapFromFileICM",                  2, gp_CreateBitmapFromFile);
  reg32_custom("gdiplus.dll", "GdipLoadImageFromFile",                        2, gp_CreateBitmapFromFile);
  reg32_custom("gdiplus.dll", "GdipLoadImageFromFileICM",                     2, gp_CreateBitmapFromFile);
  reg32_custom("gdiplus.dll", "GdipCreateBitmapFromGdiDib",                   3, gp_CreateBitmapFromGdiDib);
  reg32_custom("gdiplus.dll", "GdipCreateBitmapFromHBITMAP",                  3, gp_CreateBitmapFromHBITMAP);
  reg32_custom("gdiplus.dll", "GdipSaveImageToFile",                          4, gp_SaveImageToFile);
  reg32_custom("gdiplus.dll", "GdipGetImageEncodersSize",                     2, gp_GetImageEncodersSize);
  reg32_custom("gdiplus.dll", "GdipGetImageEncoders",                         3, gp_GetImageEncoders);
  reg32_custom("gdiplus.dll", "GdipRecordMetafileStream",                     7, gp_RecordMetafileStream);
}

} // namespace urn::win32::gp
