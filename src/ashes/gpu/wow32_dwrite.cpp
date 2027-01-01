#include "ashes/gpu/wow32_dwrite.hpp"
#include "ashes/gpu/wow32_d2d1_internal.hpp"
#include "runtime/wow32_bridge.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/runtime.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <ft2build.h>
#include FT_FREETYPE_H

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

namespace urn::win32 {
namespace {

using d2d32::bits_to_f32;
using d2d32::build_com_vtbl32;
using d2d32::com_AddRef;
using d2d32::com_QI_self;

constexpr uint32_t kSOk = 0x00000000u;
constexpr uint32_t kEInvalidArg = 0x80070057u;
constexpr uint32_t kEPointer = 0x80004003u;

std::mutex& dw_mutex() {
  static std::mutex m;
  return m;
}

FT_Library g_dw_ft = nullptr;
FT_Face g_dw_default_face = nullptr;

std::string find_any_host_font() {
  static const char* kCandidates[] = {
    // Linux desktop CJK / Latin fonts
    "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/truetype/fonts-japanese-gothic.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
    "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
    // Android system CJK / Latin fonts
    "/system/fonts/NotoSansCJK-Regular.ttc",
    "/system/fonts/DroidSansFallback.ttf",
    "/system/fonts/Roboto-Regular.ttf",
    "/system/fonts/NotoSans-Regular.ttf",
  };
  std::error_code ec;
  for (const char* p : kCandidates) {
    if (std::filesystem::exists(p, ec)) return p;
  }
  for (const char* dir : {"/usr/share/fonts", "/system/fonts"}) {
    if (std::filesystem::exists(dir, ec)) {
      for (auto& e : std::filesystem::recursive_directory_iterator(dir, ec)) {
        if (!e.is_regular_file(ec)) continue;
        auto ext = e.path().extension().string();
        if (ext == ".ttf" || ext == ".otf" || ext == ".ttc") {
          return e.path().string();
        }
      }
    }
  }
  return {};
}

FT_Face ensure_dw_face() {
  if (!g_dw_ft) {
    FT_Init_FreeType(&g_dw_ft);
  }
  if (!g_dw_default_face && g_dw_ft) {
    std::string p = find_any_host_font();
    if (!p.empty()) {
      FT_New_Face(g_dw_ft, p.c_str(), 0, &g_dw_default_face);
    }
  }
  return g_dw_default_face;
}

std::vector<uint32_t> utf16_to_codepoints(const std::u16string& s) {
  std::vector<uint32_t> cps;
  cps.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    uint32_t c = s[i];
    if (c >= 0xD800 && c <= 0xDBFF && i + 1 < s.size()) {
      uint32_t lo = s[i + 1];
      if (lo >= 0xDC00 && lo <= 0xDFFF) {
        c = 0x10000u + (((c - 0xD800u) << 10) | (lo - 0xDC00u));
        ++i;
      }
    }
    cps.push_back(c);
  }
  return cps;
}

uint32_t get_vtbl_dw_factory32();
uint32_t get_vtbl_dw_text_format32();
uint32_t get_vtbl_dw_text_layout32();
uint32_t get_vtbl_dw_font_collection32();
uint32_t get_vtbl_dw_font_family32();
uint32_t get_vtbl_dw_font32();
uint32_t get_vtbl_dw_font_face32();
uint32_t get_vtbl_dw_loc_strings32();
uint32_t get_vtbl_dw_font_file32();
uint32_t get_vtbl_dw_rendering_params32();

struct DWFactory32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
};

struct DWTextFormat32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  std::u16string family = u"Sans";
  std::u16string locale = u"en-us";
  float font_size = 16.0f;
  uint32_t weight = 400;
  uint32_t style = 0;
  uint32_t stretch = 5;
  uint32_t text_align = 0;
  uint32_t para_align = 0;
  uint32_t word_wrap = 0;
  // Layout-only fields:
  std::u16string text;
  float max_w = 1000.0f;
  float max_h = 1000.0f;
};

struct DWSimpleObj32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
};

template <typename T>
uint32_t dw_release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* o = static_cast<T*>(p32(a[0]));
  uint32_t r = o->refs.fetch_sub(1) - 1;
  if (r == 0) { o->~T(); low32_free(o); }
  return r;
}

void measure_text_lines(const std::u16string& text, float font_size, float max_w,
                        std::vector<std::vector<uint32_t>>& lines,
                        float& out_w, float& out_h, float& out_line_h) {
  std::lock_guard<std::mutex> lock(dw_mutex());
  FT_Face face = ensure_dw_face();
  int px_sz = std::max(6, static_cast<int>(std::round(font_size)));
  if (face) FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(px_sz));
  out_line_h = font_size * 1.25f;

  auto cps = utf16_to_codepoints(text);
  std::vector<uint32_t> cur_line;
  float cur_w = 0.0f;
  out_w = 0.0f;
  for (size_t i = 0; i < cps.size(); ++i) {
    uint32_t cp = cps[i];
    if (cp == '\r') continue;
    if (cp == '\n') {
      lines.push_back(std::move(cur_line));
      cur_line.clear();
      out_w = std::max(out_w, cur_w);
      cur_w = 0.0f;
      continue;
    }
    float adv = font_size * 0.6f;
    if (face && FT_Load_Char(face, cp, FT_LOAD_DEFAULT) == 0) {
      adv = static_cast<float>(face->glyph->advance.x) / 64.0f;
    }
    if (max_w > 0.0f && !cur_line.empty() && (cur_w + adv) > max_w) {
      lines.push_back(std::move(cur_line));
      cur_line.clear();
      out_w = std::max(out_w, cur_w);
      cur_w = 0.0f;
    }
    cur_line.push_back(cp);
    cur_w += adv;
  }
  lines.push_back(std::move(cur_line));
  out_w = std::max(out_w, cur_w);
  out_h = static_cast<float>(lines.size()) * out_line_h;
}

// --- IDWriteTextFormat & IDWriteTextLayout ---
uint32_t dwtf_SetTextAlignment(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<DWTextFormat32*>(p32(a[0]))->text_align = a[1];
  return kSOk;
}
uint32_t dwtf_SetParagraphAlignment(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<DWTextFormat32*>(p32(a[0]))->para_align = a[1];
  return kSOk;
}
uint32_t dwtf_SetWordWrapping(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<DWTextFormat32*>(p32(a[0]))->word_wrap = a[1];
  return kSOk;
}
uint32_t dwtf_Ok0(const uint32_t*, cpu::Guest32Regs*) { return kSOk; }
uint32_t dwtf_GetTextAlignment(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<DWTextFormat32*>(p32(a[0]))->text_align;
}
uint32_t dwtf_GetParagraphAlignment(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<DWTextFormat32*>(p32(a[0]))->para_align;
}
uint32_t dwtf_GetWordWrapping(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<DWTextFormat32*>(p32(a[0]))->word_wrap;
}
uint32_t dwtf_GetFontCollection(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return kEPointer;
  auto* fc = new (low32_calloc(1, sizeof(DWSimpleObj32))) DWSimpleObj32();
  fc->vtbl32 = get_vtbl_dw_font_collection32();
  *static_cast<uint32_t*>(p32(a[1])) = to32(fc);
  return kSOk;
}
uint32_t dwtf_GetFontFamilyNameLength(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<DWTextFormat32*>(p32(a[0]))->family.size());
}
uint32_t dwtf_GetFontFamilyName(const uint32_t* a, cpu::Guest32Regs*) {
  auto* tf = static_cast<DWTextFormat32*>(p32(a[0]));
  if (!a[1] || a[2] == 0) return kEInvalidArg;
  size_t n = std::min<size_t>(tf->family.size(), a[2] - 1);
  auto* dst = static_cast<char16_t*>(p32(a[1]));
  std::memcpy(dst, tf->family.data(), n * 2);
  dst[n] = 0;
  return kSOk;
}
uint32_t dwtf_GetFontWeight(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<DWTextFormat32*>(p32(a[0]))->weight;
}
uint32_t dwtf_GetFontStyle(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<DWTextFormat32*>(p32(a[0]))->style;
}
uint32_t dwtf_GetFontStretch(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<DWTextFormat32*>(p32(a[0]))->stretch;
}
uint32_t dwtf_GetFontSize(const uint32_t* a, cpu::Guest32Regs*) {
  float sz = static_cast<DWTextFormat32*>(p32(a[0]))->font_size;
  uint32_t bits = 0;
  std::memcpy(&bits, &sz, 4);
  return bits;
}
uint32_t dwtf_GetLocaleNameLength(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<DWTextFormat32*>(p32(a[0]))->locale.size());
}
uint32_t dwtf_GetLocaleName(const uint32_t* a, cpu::Guest32Regs*) {
  auto* tf = static_cast<DWTextFormat32*>(p32(a[0]));
  if (!a[1] || a[2] == 0) return kEInvalidArg;
  size_t n = std::min<size_t>(tf->locale.size(), a[2] - 1);
  auto* dst = static_cast<char16_t*>(p32(a[1]));
  std::memcpy(dst, tf->locale.data(), n * 2);
  dst[n] = 0;
  return kSOk;
}

uint32_t dwtl_SetMaxWidth(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<DWTextFormat32*>(p32(a[0]))->max_w = bits_to_f32(a[1]);
  return kSOk;
}
uint32_t dwtl_SetMaxHeight(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<DWTextFormat32*>(p32(a[0]))->max_h = bits_to_f32(a[1]);
  return kSOk;
}
uint32_t dwtl_GetMetrics(const uint32_t* a, cpu::Guest32Regs*) {
  auto* tl = static_cast<DWTextFormat32*>(p32(a[0]));
  if (!a[1]) return kEPointer;
  std::vector<std::vector<uint32_t>> lines;
  float w = 0, h = 0, lh = 0;
  measure_text_lines(tl->text, tl->font_size, tl->word_wrap == 1 ? 0.0f : tl->max_w, lines, w, h, lh);
  struct DWMetrics {
    float left, top, width, widthInclTrailing, height, layoutWidth, layoutHeight;
    uint32_t maxBidiDepth, lineCount;
  };
  DWMetrics m{0.0f, 0.0f, w, w, h, tl->max_w, tl->max_h, 1, static_cast<uint32_t>(lines.size())};
  std::memcpy(p32(a[1]), &m, sizeof(m));
  return kSOk;
}
uint32_t dwtl_GetLineMetrics(const uint32_t* a, cpu::Guest32Regs*) {
  auto* tl = static_cast<DWTextFormat32*>(p32(a[0]));
  std::vector<std::vector<uint32_t>> lines;
  float w = 0, h = 0, lh = 0;
  measure_text_lines(tl->text, tl->font_size, tl->word_wrap == 1 ? 0.0f : tl->max_w, lines, w, h, lh);
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = static_cast<uint32_t>(lines.size());
  if (a[1] && a[2] > 0) {
    struct DWLineMetrics { uint32_t length, trailingWs, newlineLen; float height, baseline; uint32_t isTrimmed; };
    uint32_t cnt = std::min<uint32_t>(a[2], static_cast<uint32_t>(lines.size()));
    auto* out = static_cast<DWLineMetrics*>(p32(a[1]));
    for (uint32_t i = 0; i < cnt; ++i) {
      out[i] = DWLineMetrics{static_cast<uint32_t>(lines[i].size()), 0, 0, lh, tl->font_size, 0};
    }
  }
  return (a[1] && a[2] >= lines.size()) ? kSOk : 0x8007007Au /*ERROR_INSUFFICIENT_BUFFER*/;
}
uint32_t dwtl_GetOverhangMetrics(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) std::memset(p32(a[1]), 0, 16);
  return kSOk;
}
uint32_t dwtl_DetermineMinWidth(const uint32_t* a, cpu::Guest32Regs*) {
  auto* tl = static_cast<DWTextFormat32*>(p32(a[0]));
  std::vector<std::vector<uint32_t>> lines;
  float w = 0, h = 0, lh = 0;
  measure_text_lines(tl->text, tl->font_size, 0.0f, lines, w, h, lh);
  if (a[1]) std::memcpy(p32(a[1]), &w, 4);
  return kSOk;
}

uint32_t get_vtbl_dw_text_format32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("dwrite.dll", "IDWriteTextFormat", 28, {
      {0,  {3, com_QI_self}},
      {1,  {1, com_AddRef}},
      {2,  {1, dw_release<DWTextFormat32>}},
      {3,  {2, dwtf_SetTextAlignment}},
      {4,  {2, dwtf_SetParagraphAlignment}},
      {5,  {2, dwtf_SetWordWrapping}},
      {6,  {2, dwtf_Ok0}},
      {7,  {2, dwtf_Ok0}},
      {8,  {2, dwtf_Ok0}},
      {9,  {3, dwtf_Ok0}},
      {10, {4, dwtf_Ok0}},
      {11, {1, dwtf_GetTextAlignment}},
      {12, {1, dwtf_GetParagraphAlignment}},
      {13, {1, dwtf_GetWordWrapping}},
      {19, {2, dwtf_GetFontCollection}},
      {20, {1, dwtf_GetFontFamilyNameLength}},
      {21, {3, dwtf_GetFontFamilyName}},
      {22, {1, dwtf_GetFontWeight}},
      {23, {1, dwtf_GetFontStyle}},
      {24, {1, dwtf_GetFontStretch}},
      {25, {1, dwtf_GetFontSize}},
      {26, {1, dwtf_GetLocaleNameLength}},
      {27, {3, dwtf_GetLocaleName}},
    });
  }
  return s_v;
}

uint32_t get_vtbl_dw_text_layout32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("dwrite.dll", "IDWriteTextLayout", 68, {
      {0,  {3, com_QI_self}},
      {1,  {1, com_AddRef}},
      {2,  {1, dw_release<DWTextFormat32>}},
      {3,  {2, dwtf_SetTextAlignment}},
      {4,  {2, dwtf_SetParagraphAlignment}},
      {5,  {2, dwtf_SetWordWrapping}},
      {6,  {2, dwtf_Ok0}},
      {7,  {2, dwtf_Ok0}},
      {8,  {2, dwtf_Ok0}},
      {9,  {3, dwtf_Ok0}},
      {10, {4, dwtf_Ok0}},
      {11, {1, dwtf_GetTextAlignment}},
      {12, {1, dwtf_GetParagraphAlignment}},
      {13, {1, dwtf_GetWordWrapping}},
      {19, {2, dwtf_GetFontCollection}},
      {20, {1, dwtf_GetFontFamilyNameLength}},
      {21, {3, dwtf_GetFontFamilyName}},
      {22, {1, dwtf_GetFontWeight}},
      {23, {1, dwtf_GetFontStyle}},
      {24, {1, dwtf_GetFontStretch}},
      {25, {1, dwtf_GetFontSize}},
      {26, {1, dwtf_GetLocaleNameLength}},
      {27, {3, dwtf_GetLocaleName}},
      {28, {2, dwtl_SetMaxWidth}},
      {29, {2, dwtl_SetMaxHeight}},
      {59, {4, dwtl_GetLineMetrics}},
      {60, {2, dwtl_GetMetrics}},
      {61, {2, dwtl_GetOverhangMetrics}},
      {63, {2, dwtl_DetermineMinWidth}},
    });
  }
  return s_v;
}

// --- Font collection / family / font / strings stubs ---
uint32_t dwfc_GetCount(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t dwfc_GetFontFamily(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return kEPointer;
  auto* ff = new (low32_calloc(1, sizeof(DWSimpleObj32))) DWSimpleObj32();
  ff->vtbl32 = get_vtbl_dw_font_family32();
  *static_cast<uint32_t*>(p32(a[2])) = to32(ff);
  return kSOk;
}
uint32_t dwfc_FindFamilyName(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = 0;
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = 1;
  return kSOk;
}
uint32_t dwfc_GetFontFromFace(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return kEPointer;
  auto* f = new (low32_calloc(1, sizeof(DWSimpleObj32))) DWSimpleObj32();
  f->vtbl32 = get_vtbl_dw_font32();
  *static_cast<uint32_t*>(p32(a[2])) = to32(f);
  return kSOk;
}
uint32_t get_vtbl_dw_font_collection32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("dwrite.dll", "IDWriteFontCollection", 7, {
      {0, {3, com_QI_self}},
      {1, {1, com_AddRef}},
      {2, {1, dw_release<DWSimpleObj32>}},
      {3, {1, dwfc_GetCount}},
      {4, {3, dwfc_GetFontFamily}},
      {5, {4, dwfc_FindFamilyName}},
      {6, {3, dwfc_GetFontFromFace}},
    });
  }
  return s_v;
}

uint32_t dwls_GetCount(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t dwls_FindLocaleName(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = 0;
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = 1;
  return kSOk;
}
uint32_t dwls_GetStringLength(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = 4;
  return kSOk;
}
uint32_t dwls_GetString(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2] || a[3] == 0) return kEInvalidArg;
  const char16_t s[] = u"Sans";
  size_t n = std::min<size_t>(4, a[3] - 1);
  std::memcpy(p32(a[2]), s, n * 2);
  static_cast<char16_t*>(p32(a[2]))[n] = 0;
  return kSOk;
}
uint32_t get_vtbl_dw_loc_strings32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("dwrite.dll", "IDWriteLocalizedStrings", 9, {
      {0, {3, com_QI_self}},
      {1, {1, com_AddRef}},
      {2, {1, dw_release<DWSimpleObj32>}},
      {3, {1, dwls_GetCount}},
      {4, {4, dwls_FindLocaleName}},
      {5, {3, dwls_GetStringLength}},
      {6, {4, dwls_GetString}},
      {7, {3, dwls_GetStringLength}},
      {8, {4, dwls_GetString}},
    });
  }
  return s_v;
}

uint32_t dwff_GetFont(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return kEPointer;
  auto* f = new (low32_calloc(1, sizeof(DWSimpleObj32))) DWSimpleObj32();
  f->vtbl32 = get_vtbl_dw_font32();
  *static_cast<uint32_t*>(p32(a[2])) = to32(f);
  return kSOk;
}
uint32_t dwff_GetFamilyNames(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return kEPointer;
  auto* ls = new (low32_calloc(1, sizeof(DWSimpleObj32))) DWSimpleObj32();
  ls->vtbl32 = get_vtbl_dw_loc_strings32();
  *static_cast<uint32_t*>(p32(a[1])) = to32(ls);
  return kSOk;
}
uint32_t dwff_GetFirstMatchingFont(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[4]) return kEPointer;
  auto* f = new (low32_calloc(1, sizeof(DWSimpleObj32))) DWSimpleObj32();
  f->vtbl32 = get_vtbl_dw_font32();
  *static_cast<uint32_t*>(p32(a[4])) = to32(f);
  return kSOk;
}
uint32_t get_vtbl_dw_font_family32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("dwrite.dll", "IDWriteFontFamily", 9, {
      {0, {3, com_QI_self}},
      {1, {1, com_AddRef}},
      {2, {1, dw_release<DWSimpleObj32>}},
      {4, {1, dwfc_GetCount}},
      {5, {3, dwff_GetFont}},
      {6, {2, dwff_GetFamilyNames}},
      {7, {5, dwff_GetFirstMatchingFont}},
    });
  }
  return s_v;
}

uint32_t dwfont_GetFaceNames(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return kEPointer;
  auto* ls = new (low32_calloc(1, sizeof(DWSimpleObj32))) DWSimpleObj32();
  ls->vtbl32 = get_vtbl_dw_loc_strings32();
  *static_cast<uint32_t*>(p32(a[1])) = to32(ls);
  return kSOk;
}
uint32_t dwfont_CreateFontFace(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return kEPointer;
  auto* ff = new (low32_calloc(1, sizeof(DWSimpleObj32))) DWSimpleObj32();
  ff->vtbl32 = get_vtbl_dw_font_face32();
  *static_cast<uint32_t*>(p32(a[1])) = to32(ff);
  return kSOk;
}
uint32_t dwfont_GetMetrics(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) {
    auto* m = static_cast<uint16_t*>(p32(a[1]));
    m[0] = 1000; m[1] = 800; m[2] = 200; m[3] = 0; m[4] = 800; m[5] = 400;
    m[6] = 80; m[7] = 300; m[8] = 80; m[9] = 0;
  }
  return kSOk;
}
uint32_t get_vtbl_dw_font32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("dwrite.dll", "IDWriteFont", 14, {
      {0,  {3, com_QI_self}},
      {1,  {1, com_AddRef}},
      {2,  {1, dw_release<DWSimpleObj32>}},
      {8,  {2, dwfont_GetFaceNames}},
      {11, {2, dwfont_GetMetrics}},
      {13, {2, dwfont_CreateFontFace}},
    });
  }
  return s_v;
}

uint32_t get_vtbl_dw_font_face32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("dwrite.dll", "IDWriteFontFace", 20, {
      {0, {3, com_QI_self}},
      {1, {1, com_AddRef}},
      {2, {1, dw_release<DWSimpleObj32>}},
    });
  }
  return s_v;
}
uint32_t get_vtbl_dw_font_file32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("dwrite.dll", "IDWriteFontFile", 7, {
      {0, {3, com_QI_self}},
      {1, {1, com_AddRef}},
      {2, {1, dw_release<DWSimpleObj32>}},
    });
  }
  return s_v;
}
uint32_t dwrp_GetGamma(const uint32_t*, cpu::Guest32Regs*) { return 0x400CCCCDu; }
uint32_t dwrp_GetHalf(const uint32_t*, cpu::Guest32Regs*) { return 0x3F000000u; }
uint32_t dwrp_GetPixelGeometry(const uint32_t*, cpu::Guest32Regs*) { return 1u; }
uint32_t dwrp_GetRenderingMode(const uint32_t*, cpu::Guest32Regs*) { return 0u; }
uint32_t get_vtbl_dw_rendering_params32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("dwrite.dll", "IDWriteRenderingParams", 8, {
      {0, {3, com_QI_self}},
      {1, {1, com_AddRef}},
      {2, {1, dw_release<DWSimpleObj32>}},
      {3, {1, dwrp_GetGamma}},
      {4, {1, dwrp_GetHalf}},
      {5, {1, dwrp_GetHalf}},
      {6, {1, dwrp_GetPixelGeometry}},
      {7, {1, dwrp_GetRenderingMode}},
    });
  }
  return s_v;
}

// --- IDWriteFactory ---
uint32_t dwfac_GetSystemFontCollection(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return kEPointer;
  auto* fc = new (low32_calloc(1, sizeof(DWSimpleObj32))) DWSimpleObj32();
  fc->vtbl32 = get_vtbl_dw_font_collection32();
  *static_cast<uint32_t*>(p32(a[1])) = to32(fc);
  return kSOk;
}
uint32_t dwfac_CreateCustomFontCollection(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[4]) return kEPointer;
  auto* fc = new (low32_calloc(1, sizeof(DWSimpleObj32))) DWSimpleObj32();
  fc->vtbl32 = get_vtbl_dw_font_collection32();
  *static_cast<uint32_t*>(p32(a[4])) = to32(fc);
  return kSOk;
}
uint32_t dwfac_CreateFontFileReference(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[3]) return kEPointer;
  auto* ff = new (low32_calloc(1, sizeof(DWSimpleObj32))) DWSimpleObj32();
  ff->vtbl32 = get_vtbl_dw_font_file32();
  *static_cast<uint32_t*>(p32(a[3])) = to32(ff);
  return kSOk;
}
uint32_t dwfac_CreateCustomFontFileReference(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[4]) return kEPointer;
  auto* ff = new (low32_calloc(1, sizeof(DWSimpleObj32))) DWSimpleObj32();
  ff->vtbl32 = get_vtbl_dw_font_file32();
  *static_cast<uint32_t*>(p32(a[4])) = to32(ff);
  return kSOk;
}
uint32_t dwfac_CreateFontFace(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[6]) return kEPointer;
  auto* ff = new (low32_calloc(1, sizeof(DWSimpleObj32))) DWSimpleObj32();
  ff->vtbl32 = get_vtbl_dw_font_face32();
  *static_cast<uint32_t*>(p32(a[6])) = to32(ff);
  return kSOk;
}
uint32_t dwfac_CreateRenderingParams(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return kEPointer;
  auto* rp = new (low32_calloc(1, sizeof(DWSimpleObj32))) DWSimpleObj32();
  rp->vtbl32 = get_vtbl_dw_rendering_params32();
  *static_cast<uint32_t*>(p32(a[1])) = to32(rp);
  return kSOk;
}
uint32_t dwfac_CreateCustomRenderingParams(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[6]) return kEPointer;
  auto* rp = new (low32_calloc(1, sizeof(DWSimpleObj32))) DWSimpleObj32();
  rp->vtbl32 = get_vtbl_dw_rendering_params32();
  *static_cast<uint32_t*>(p32(a[6])) = to32(rp);
  return kSOk;
}
uint32_t dwfac_CreateTextFormat(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[8]) return kEPointer;
  auto* tf = new (low32_calloc(1, sizeof(DWTextFormat32))) DWTextFormat32();
  tf->vtbl32 = get_vtbl_dw_text_format32();
  if (a[1]) tf->family = static_cast<const char16_t*>(p32(a[1]));
  tf->weight = a[3];
  tf->style = a[4];
  tf->stretch = a[5];
  tf->font_size = bits_to_f32(a[6]);
  if (tf->font_size <= 0.0f) tf->font_size = 16.0f;
  if (a[7]) tf->locale = static_cast<const char16_t*>(p32(a[7]));
  *static_cast<uint32_t*>(p32(a[8])) = to32(tf);
  return kSOk;
}
uint32_t dwfac_CreateTextLayout(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[6]) return kEPointer;
  auto* tl = new (low32_calloc(1, sizeof(DWTextFormat32))) DWTextFormat32();
  if (a[3]) {
    auto* src = static_cast<const DWTextFormat32*>(p32(a[3]));
    tl->family = src->family;
    tl->locale = src->locale;
    tl->font_size = src->font_size;
    tl->weight = src->weight;
    tl->style = src->style;
    tl->stretch = src->stretch;
    tl->text_align = src->text_align;
    tl->para_align = src->para_align;
    tl->word_wrap = src->word_wrap;
  }
  tl->vtbl32 = get_vtbl_dw_text_layout32();
  if (a[1] && a[2] > 0) {
    const auto* w = static_cast<const char16_t*>(p32(a[1]));
    tl->text.assign(w, w + a[2]);
  }
  tl->max_w = bits_to_f32(a[4]);
  tl->max_h = bits_to_f32(a[5]);
  *static_cast<uint32_t*>(p32(a[6])) = to32(tl);
  return kSOk;
}
uint32_t dwfac_CreateGdiTextLayout(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[9]) return kEPointer;
  uint32_t fwd[7] = {a[0], a[1], a[2], a[3], a[4], a[5], a[9]};
  return dwfac_CreateTextLayout(fwd, nullptr);
}

uint32_t dwfac_QI(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return kEPointer;
  if (a[1]) {
    const auto* g = static_cast<const uint32_t*>(p32(a[1]));
    // Accept IUnknown {00000000-...} and IDWriteFactory {b859ee5a-d838-4b5b-a2e8-1adc7d93db48} only;
    // reject IDWriteFactory1/2/3+ with E_NOINTERFACE so callers don't index past slot 23!
    if (g[0] != 0x00000000u && g[0] != 0xb859ee5au) {
      *static_cast<uint32_t*>(p32(a[2])) = 0;
      return 0x80004002u; // E_NOINTERFACE
    }
  }
  return com_QI_self(a, nullptr);
}

uint32_t get_vtbl_dw_factory32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("dwrite.dll", "IDWriteFactory", 24, {
      {0,  {3, dwfac_QI}},
      {1,  {1, com_AddRef}},
      {2,  {1, dw_release<DWFactory32>}},
      {3,  {3, dwfac_GetSystemFontCollection}},
      {4,  {5, dwfac_CreateCustomFontCollection}},
      {5,  {2, dwtf_Ok0}},
      {6,  {2, dwtf_Ok0}},
      {7,  {4, dwfac_CreateFontFileReference}},
      {8,  {5, dwfac_CreateCustomFontFileReference}},
      {9,  {7, dwfac_CreateFontFace}},
      {10, {2, dwfac_CreateRenderingParams}},
      {11, {3, dwfac_CreateRenderingParams}},
      {12, {7, dwfac_CreateCustomRenderingParams}},
      {13, {2, dwtf_Ok0}},
      {14, {2, dwtf_Ok0}},
      {15, {9, dwfac_CreateTextFormat}},
      {18, {7, dwfac_CreateTextLayout}},
      {19, {10, dwfac_CreateGdiTextLayout}},
    });
  }
  return s_v;
}

uint32_t w32_DWriteCreateFactory(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return kEPointer;
  auto* fac = new (low32_calloc(1, sizeof(DWFactory32))) DWFactory32();
  fac->vtbl32 = get_vtbl_dw_factory32();
  *static_cast<uint32_t*>(p32(a[2])) = to32(fac);
  URN_INFO("dwrite", "DWriteCreateFactory(type=%u) -> 0x%08x", a[0], to32(fac));
  return kSOk;
}

} // namespace

void register_wow32_dwrite() {
  reg32_custom("dwrite.dll", "DWriteCreateFactory", 3, w32_DWriteCreateFactory);
}

bool dwrite_render_text_pbgra(uint32_t format_or_layout32,
                              const char16_t* text, uint32_t text_len,
                              float max_w, float max_h,
                              uint8_t r, uint8_t g, uint8_t b, uint8_t a,
                              uint32_t& out_w, uint32_t& out_h,
                              std::vector<uint8_t>& out_pbgra) {
  if (!format_or_layout32 || a == 0) return false;
  auto* tf = static_cast<const DWTextFormat32*>(p32(format_or_layout32));
  std::u16string s = text ? std::u16string(text, text + text_len) : tf->text;
  if (s.empty()) return false;
  float wrap_w = (max_w > 0.0f) ? max_w : tf->max_w;
  if (tf->word_wrap == 1) wrap_w = 0.0f;

  std::vector<std::vector<uint32_t>> lines;
  float mw = 0.0f, mh = 0.0f, lh = 0.0f;
  measure_text_lines(s, tf->font_size, wrap_w, lines, mw, mh, lh);
  out_w = static_cast<uint32_t>(std::max(1, static_cast<int>(std::ceil(max_w > 0.0f ? std::min(mw + 2.0f, max_w) : mw + 2.0f))));
  out_h = static_cast<uint32_t>(std::max(1, static_cast<int>(std::ceil(max_h > 0.0f ? std::min(mh + 2.0f, max_h) : mh + 2.0f))));
  out_pbgra.assign(static_cast<size_t>(out_w) * out_h * 4u, 0);

  std::lock_guard<std::mutex> lock(dw_mutex());
  FT_Face face = ensure_dw_face();
  if (!face) return false;
  int px_sz = std::max(6, static_cast<int>(std::round(tf->font_size)));
  FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(px_sz));

  int baseline = static_cast<int>(std::round(tf->font_size));
  for (size_t li = 0; li < lines.size(); ++li) {
    int pen_x = 0;
    int pen_y = baseline + static_cast<int>(std::round(li * lh));
    for (uint32_t cp : lines[li]) {
      if (FT_Load_Char(face, cp, FT_LOAD_RENDER) != 0) continue;
      FT_GlyphSlot gs = face->glyph;
      int gx = pen_x + gs->bitmap_left;
      int gy = pen_y - gs->bitmap_top;
      for (unsigned row = 0; row < gs->bitmap.rows; ++row) {
        int dy = gy + static_cast<int>(row);
        if (dy < 0 || static_cast<uint32_t>(dy) >= out_h) continue;
        for (unsigned col = 0; col < gs->bitmap.width; ++col) {
          int dx = gx + static_cast<int>(col);
          if (dx < 0 || static_cast<uint32_t>(dx) >= out_w) continue;
          uint8_t cov = gs->bitmap.buffer[row * gs->bitmap.pitch + col];
          if (cov == 0) continue;
          uint32_t pa = (static_cast<uint32_t>(a) * cov + 127u) / 255u;
          uint32_t pr = (static_cast<uint32_t>(r) * pa + 127u) / 255u;
          uint32_t pg = (static_cast<uint32_t>(g) * pa + 127u) / 255u;
          uint32_t pb = (static_cast<uint32_t>(b) * pa + 127u) / 255u;
          size_t idx = (static_cast<size_t>(dy) * out_w + static_cast<size_t>(dx)) * 4u;
          out_pbgra[idx + 0] = static_cast<uint8_t>(std::min<uint32_t>(255, out_pbgra[idx + 0] + pb));
          out_pbgra[idx + 1] = static_cast<uint8_t>(std::min<uint32_t>(255, out_pbgra[idx + 1] + pg));
          out_pbgra[idx + 2] = static_cast<uint8_t>(std::min<uint32_t>(255, out_pbgra[idx + 2] + pr));
          out_pbgra[idx + 3] = static_cast<uint8_t>(std::min<uint32_t>(255, out_pbgra[idx + 3] + pa));
        }
      }
      pen_x += static_cast<int>(gs->advance.x >> 6);
    }
  }
  return true;
}

} // namespace urn::win32
