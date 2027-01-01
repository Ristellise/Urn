#pragma once

#include "runtime/runtime.hpp"
#include "runtime/wow32_bridge.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/win32_types.hpp"
#include "common/utf.hpp"

#include <cairo/cairo.h>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace urn::win32::gp {

constexpr uint32_t kGdipOk = 0;

inline float f32(uint32_t bits) {
  float v = 0.0f;
  std::memcpy(&v, &bits, 4);
  return v;
}

inline void set_cairo_argb(cairo_t* cr, uint32_t argb) {
  double a = ((argb >> 24) & 0xFFu) / 255.0;
  double r = ((argb >> 16) & 0xFFu) / 255.0;
  double g = ((argb >> 8)  & 0xFFu) / 255.0;
  double b = ( argb        & 0xFFu) / 255.0;
  cairo_set_source_rgba(cr, r, g, b, a);
}

struct GpImageObj {
  cairo_surface_t* surf = nullptr;
  int32_t width = 0;
  int32_t height = 0;
  int32_t stride = 0;
  uint8_t* scan0 = nullptr;
  bool owns_scan0 = false;
  uint32_t pixel_format = 0x0026200Au; // PixelFormat32bppARGB
  // Active LockBits conversion state (for 24bppRGB / straight ARGB / sub-rect locks)
  uint8_t* lock_buf = nullptr;
  bool lock_owns_buf = false;
  int32_t lock_x = 0, lock_y = 0, lock_w = 0, lock_h = 0;
  int32_t lock_stride = 0;
  uint32_t lock_flags = 0;
  uint32_t lock_fmt = 0;
  uint8_t* guest_scan0 = nullptr; // non-null when wrapping negative-stride or 24bpp guest scan0
  int32_t  guest_stride = 0;
};

struct GpGraphicsObj {
  cairo_t* cr = nullptr;
  GpImageObj* target = nullptr;
  int32_t text_hint = 0;
  int32_t interp_mode = 0;
};

inline cairo_filter_t cairo_filter_for_interp(int32_t mode) {
  switch (mode) {
    case 5: return CAIRO_FILTER_NEAREST;   // InterpolationModeNearestNeighbor
    case 6:
    case 7: return CAIRO_FILTER_BEST;      // HighQualityBilinear / HighQualityBicubic
    case 1: return CAIRO_FILTER_FAST;      // Low
    default: return CAIRO_FILTER_BILINEAR;
  }
}

enum class BrushKind : uint8_t { Solid, LinearGrad, RadialGrad, Texture, Hatch };

struct GpBrushObj {
  BrushKind kind = BrushKind::Solid;
  uint32_t argb = 0xFFFFFFFFu;
  uint32_t argb2 = 0xFF000000u;
  float x1 = 0, y1 = 0, x2 = 1, y2 = 1;
  float cx = 0, cy = 0, radius = 1;
  uint32_t wrap_mode = 0;
  uint32_t tex_image_id = 0;
  std::vector<std::pair<float, uint32_t>> stops;
  std::vector<std::pair<float, float>> path_pts;
};

struct GpPenObj {
  uint32_t argb = 0xFFFFFFFFu;
  uint32_t brush_id = 0;
  float width = 1.0f;
  int32_t line_join = 0;
  float miter_limit = 10.0f;
  int32_t start_cap = 0;
  int32_t end_cap = 0;
  int32_t dash_style = 0;
  float dash_offset = 0.0f;
  std::vector<float> dashes;
};

struct GpMatrixObj {
  cairo_matrix_t m;
};

struct GpPathCmd {
  uint8_t kind; // 0=move, 1=line, 2=curve, 3=close, 4=rect, 5=ellipse, 6=arc, 7=pie
  float x1, y1, x2, y2, x3, y3;
};

struct GpPathObj {
  std::vector<GpPathCmd> cmds;
  bool has_cur = false;
};

struct GpFontFamilyObj {
  std::string name;
};

struct GpFontObj {
  std::string family;
  float size = 16.0f;
  int32_t style = 0;
};

struct GpStringFormatObj {
  uint32_t flags = 0;
  int32_t align = 0;
  int32_t line_align = 0;
  std::vector<std::pair<int32_t, int32_t>> char_ranges;
};

struct GpRegionObj {
  float x = 0, y = 0, w = 0, h = 0;
  bool empty = true;
};

struct GpFontCollectionObj {
  std::vector<std::string> families;
};

struct GpCustomCapObj {
  float width = 4.0f, height = 4.0f, inset = 0.0f;
  bool filled = true;
};

struct GpState {
  std::mutex mtx;
  uint32_t next_id = 0x00600100u;
  std::unordered_map<uint32_t, GpImageObj*>          images;
  std::unordered_map<uint32_t, GpGraphicsObj*>       graphics;
  std::unordered_map<uint32_t, GpBrushObj*>          brushes;
  std::unordered_map<uint32_t, GpPenObj*>            pens;
  std::unordered_map<uint32_t, GpMatrixObj*>         matrices;
  std::unordered_map<uint32_t, GpPathObj*>           paths;
  std::unordered_map<uint32_t, GpFontFamilyObj*>     families;
  std::unordered_map<uint32_t, GpFontObj*>           fonts;
  std::unordered_map<uint32_t, GpStringFormatObj*>   sfs;
  std::unordered_map<uint32_t, GpRegionObj*>         regions;
  std::unordered_map<uint32_t, GpFontCollectionObj*> fcolls;
  std::unordered_map<uint32_t, GpCustomCapObj*>      caps;
};

GpState& state();
void apply_brush(cairo_t* cr, const GpBrushObj& b);
void apply_pen(cairo_t* cr, const GpPenObj& p);
void replay_path(cairo_t* cr, const GpPathObj& path);
void sync_image_to_guest(GpImageObj* img);
void apply_font(cairo_t* cr, const GpFontObj& font);
std::string read_u16(uint32_t str32, int32_t len);
bool gdiplus_trace_enabled();

inline uint32_t h32(const void* h) { return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(h)); }
inline void*    to_h(uint32_t id)  { return reinterpret_cast<void*>(static_cast<uintptr_t>(id)); }
inline std::string read_u16_ptr(LPCWSTR ws, int32_t len) {
  if (!ws) return {};
  if (len < 0) return utf::wstr_to_utf8(ws);
  std::u16string tmp(ws, ws + len);
  return utf::wstr_to_utf8(tmp.c_str());
}

void register_gdiplus_paths(Runtime& rt);
void register_gdiplus_brushes(Runtime& rt);
void register_gdiplus_text_img(Runtime& rt);

} // namespace urn::win32::gp
