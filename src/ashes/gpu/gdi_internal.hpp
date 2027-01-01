#pragma once

#include "runtime/runtime.hpp"
#include "runtime/wow32_bridge.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/win32_types.hpp"

#include <ft2build.h>
#include FT_FREETYPE_H

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace urn::win32 {
void flush_pending_gdi_present();
}

namespace urn::win32::gdi32_impl {

enum class GdiObjKind : uint8_t { Bitmap, Font, Brush, Pen, Palette, Region };

struct GdiBitmap {
  int32_t width = 0;
  int32_t height = 0;
  int32_t stride = 0;
  uint16_t bpp = 32;
  uint8_t* bits = nullptr;
  bool bottom_up = false;
  bool external_bits = false;
};

struct GdiFont {
  std::string face_name;
  int32_t raw_lf_height = -16;
  int32_t height = 16;
  int32_t weight = 400;
  bool italic = false;
  bool synth_bold = false;
  FT_Face ft_face = nullptr;
  std::vector<uint8_t> font_bytes;
};

struct GdiObj {
  GdiObjKind kind;
  GdiBitmap bmp;
  GdiFont font;
  uint32_t brush_color = 0x00FFFFFFu;
  int32_t rgn_rect[4] = {0, 0, 0, 0};
};

struct GdiDC {
  uint32_t selected_bmp = 0;
  uint32_t selected_font = 0;
  uint32_t selected_brush = 0;
  uint32_t selected_pen = 0;
  uint32_t selected_pal = 0;
  uint32_t clip_rgn = 0;
  uint32_t text_color = 0x00FFFFFFu;
  uint32_t bk_color = 0x00000000u;
  int32_t  bk_mode = 1;
  uint32_t text_align = 0;
  int32_t  rop2 = 13;
  int32_t  stretch_mode = 1;
  int32_t  map_mode = 1; // MM_TEXT
  int32_t  graphics_mode = 1; // GM_COMPATIBLE
  int32_t  cur_x = 0, cur_y = 0;
  int32_t  org_x = 0, org_y = 0;
  int32_t  vp_x = 0, vp_y = 0;
  int32_t  win_ext_x = 1, win_ext_y = 1;
  int32_t  vp_ext_x = 1, vp_ext_y = 1;
};

struct LOGFONTW32 {
  int32_t lfHeight;
  int32_t lfWidth;
  int32_t lfEscapement;
  int32_t lfOrientation;
  int32_t lfWeight;
  uint8_t lfItalic;
  uint8_t lfUnderline;
  uint8_t lfStrikeOut;
  uint8_t lfCharSet;
  uint8_t lfOutPrecision;
  uint8_t lfClipPrecision;
  uint8_t lfQuality;
  uint8_t lfPitchAndFamily;
  char16_t lfFaceName[32];
};

struct TEXTMETRICW32 {
  int32_t tmHeight, tmAscent, tmDescent, tmInternalLeading, tmExternalLeading;
  int32_t tmAveCharWidth, tmMaxCharWidth, tmWeight, tmOverhang;
  int32_t tmDigitizedAspectX, tmDigitizedAspectY;
  char16_t tmFirstChar, tmLastChar, tmDefaultChar, tmBreakChar;
  uint8_t tmItalic, tmUnderlined, tmStruckOut, tmPitchAndFamily, tmCharSet;
  uint8_t pad[3];
};

std::mutex& gdi_mutex();
uint32_t    alloc_gdi_obj(GdiObj* obj);
GdiObj*     find_gdi_obj_locked(uint32_t handle);
GdiDC*      find_gdi_dc_locked(uint32_t hdc);
uint32_t    create_external_surface_dc(uint8_t* bgra_bits, int32_t width, int32_t height,
                                       int32_t stride, uint32_t* out_hbmp);
void        destroy_external_surface_dc(uint32_t hdc, uint32_t hbmp);

// ABI-neutral GDI32 Host Core APIs (shared by PE64 and PE32 adapters)
uint32_t gdi_create_compatible_dc_core();
bool     gdi_delete_dc_core(uint32_t hdc);
int32_t  gdi_get_device_caps_core(uint32_t hdc, int32_t idx);
uint32_t gdi_get_stock_object_core(int32_t idx);
uint32_t gdi_select_object_core(uint32_t hdc, uint32_t obj);
bool     gdi_delete_object_core(uint32_t obj);
uint32_t gdi_get_current_object_core(uint32_t hdc, uint32_t obj_type);
uint32_t gdi_get_object_type_core(uint32_t h);
uint32_t gdi_create_solid_brush_core(uint32_t color);
uint32_t gdi_create_pen_core(int32_t style, int32_t width, uint32_t color);
uint32_t gdi_create_rect_rgn_core(int32_t l, int32_t t, int32_t r, int32_t b);
uint32_t gdi_create_compatible_bitmap_core(int32_t w, int32_t h);
uint32_t gdi_create_bitmap_core(int32_t w, int32_t h, uint32_t planes, uint32_t bits_per_pixel, const uint8_t* bits_src);
uint32_t gdi_create_dib_section_core(const uint32_t* bmi, uint8_t** out_bits);
int32_t  gdi_set_bk_mode_core(uint32_t hdc, int32_t mode);
int32_t  gdi_get_bk_mode_core(uint32_t hdc);
uint32_t gdi_set_text_color_core(uint32_t hdc, uint32_t color);
uint32_t gdi_get_text_color_core(uint32_t hdc);
uint32_t gdi_set_bk_color_core(uint32_t hdc, uint32_t color);
uint32_t gdi_get_bk_color_core(uint32_t hdc);
uint32_t gdi_set_text_align_core(uint32_t hdc, uint32_t align);
uint32_t gdi_get_text_align_core(uint32_t hdc);
bool     gdi_bitblt_core(uint32_t hdc_dst, int32_t dx, int32_t dy, int32_t w, int32_t h,
                         uint32_t hdc_src, int32_t sx, int32_t sy);
bool     gdi_alpha_blend_core(uint32_t hdc_dst, int32_t dx, int32_t dy, int32_t dw, int32_t dh,
                              uint32_t hdc_src, int32_t sx, int32_t sy, int32_t sw, int32_t sh, uint32_t blend_fn);

inline uint32_t gdi_h32(HANDLE h) { return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(h)); }
inline HANDLE   gdi_to_h(uint32_t id) { return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(id)); }

void register_gdi32_font(Runtime& rt);
void register_gdi32_draw(Runtime& rt);
void register_gdi32_core_extra(Runtime& rt);
uint32_t gdi32_create_font_indirect_w_impl(const LOGFONTW32* lf);
uint32_t gdi32_get_text_metrics_w_impl(uint32_t hdc, TEXTMETRICW32* tm);
uint32_t gdi32_get_text_extent_w_impl(uint32_t hdc, const char16_t* s, int32_t count, int32_t* out_wh);
uint32_t gdi32_get_text_face_w_impl(uint32_t hdc, int32_t cch, char16_t* out);
uint32_t gdi32_add_font_file_w_impl(const char16_t* path);
FT_Face  resolve_ft_face_for_family(const std::string& family);

} // namespace urn::win32::gdi32_impl
