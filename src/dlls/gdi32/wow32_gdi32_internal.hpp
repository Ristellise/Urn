#pragma once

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

namespace urn::win32::gdi32_impl {

enum class GdiObjKind : uint8_t { Bitmap, Font, Brush, Pen, Palette, Region };

struct GdiBitmap {
  int32_t width = 0;
  int32_t height = 0;
  int32_t stride = 0;
  uint16_t bpp = 32;
  uint8_t* bits = nullptr;
  bool bottom_up = false;
};

struct GdiFont {
  std::string face_name;
  int32_t raw_lf_height = -16;
  int32_t height = 16;
  int32_t weight = 400;
  bool italic = false;
  FT_Face ft_face = nullptr;
  std::vector<uint8_t> font_bytes;
};

struct GdiObj {
  GdiObjKind kind;
  GdiBitmap bmp;
  GdiFont font;
  uint32_t brush_color = 0x00FFFFFFu;
};

struct GdiDC {
  uint32_t selected_bmp = 0;
  uint32_t selected_font = 0;
  uint32_t selected_brush = 0;
  uint32_t selected_pen = 0;
  uint32_t text_color = 0x00FFFFFFu;
  uint32_t bk_color = 0x00000000u;
  int32_t  bk_mode = 1;
  int32_t  rop2 = 13;
  int32_t  stretch_mode = 1;
  int32_t  cur_x = 0, cur_y = 0;
  int32_t  org_x = 0, org_y = 0;
  int32_t  vp_x = 0, vp_y = 0;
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

void register_wow32_gdi32_font();
void register_wow32_gdi32_draw();
uint32_t gdi32_create_font_indirect_w_impl(const LOGFONTW32* lf);
uint32_t gdi32_get_text_metrics_w_impl(uint32_t hdc, TEXTMETRICW32* tm);
uint32_t gdi32_get_text_extent_w_impl(uint32_t hdc, const char16_t* s, int32_t count, int32_t* out_wh);

} // namespace urn::win32::gdi32_impl
