#include "ashes/gpu/wow32_dwrite.hpp"
#include "omg64/bridge.hpp"
#include "omg64/com.hpp"
#include "omg64/lowmem32.hpp"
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

constexpr int32_t kSOk        = 0;
constexpr int32_t kEInvalidArg = static_cast<int32_t>(0x80070057u);
constexpr int32_t kEPointer    = static_cast<int32_t>(0x80004003u);

std::mutex& dw_mutex() {
  static std::mutex m;
  return m;
}

FT_Library g_dw_ft = nullptr;
FT_Face    g_dw_default_face = nullptr;

std::string find_any_host_font() {
  static const char* kCandidates[] = {
    "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/truetype/fonts-japanese-gothic.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
    "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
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
  if (!g_dw_ft) FT_Init_FreeType(&g_dw_ft);
  if (!g_dw_default_face && g_dw_ft) {
    std::string p = find_any_host_font();
    if (!p.empty()) FT_New_Face(g_dw_ft, p.c_str(), 0, &g_dw_default_face);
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

const omg64::ComVtblDual& get_vtbl_dw_factory();
const omg64::ComVtblDual& get_vtbl_dw_text_format();
const omg64::ComVtblDual& get_vtbl_dw_text_layout();
const omg64::ComVtblDual& get_vtbl_dw_font_collection();
const omg64::ComVtblDual& get_vtbl_dw_font_family();
const omg64::ComVtblDual& get_vtbl_dw_font();
const omg64::ComVtblDual& get_vtbl_dw_font_face();
const omg64::ComVtblDual& get_vtbl_dw_loc_strings();
const omg64::ComVtblDual& get_vtbl_dw_font_file();
const omg64::ComVtblDual& get_vtbl_dw_rendering_params();

struct DWBase {
  omg64::ComHeader vt{};
  std::atomic<uint32_t> refs{1};
};

struct DWFactory : DWBase {};
struct DWSimpleObj : DWBase {};

struct DWTextFormat : DWBase {
  std::u16string family = u"Sans";
  std::u16string locale = u"en-us";
  float font_size = 16.0f;
  uint32_t weight = 400;
  uint32_t style = 0;
  uint32_t stretch = 5;
  uint32_t text_align = 0;
  uint32_t para_align = 0;
  uint32_t word_wrap = 0;
  std::u16string text;
  float max_w = 1000.0f;
  float max_h = 1000.0f;
};

template <typename T>
T* alloc_dw(const omg64::ComVtblDual& vt) {
  auto* o = new (low32_calloc(1, sizeof(T))) T();
  vt.bind(&o->vt, Runtime::instance().is_32bit_process());
  return o;
}

URN_MS_ABI int32_t dw_QI_self(DWBase* self, const void*, void** ppv) {
  if (!ppv) return kEPointer;
  self->refs.fetch_add(1);
  *ppv = self;
  return kSOk;
}
URN_MS_ABI uint32_t dw_AddRef(DWBase* self) {
  return self->refs.fetch_add(1) + 1;
}
URN_MS_ABI uint32_t dw_ReleaseSimple(DWSimpleObj* self) {
  uint32_t r = self->refs.fetch_sub(1) - 1;
  if (r == 0) { self->~DWSimpleObj(); low32_free(self); }
  return r;
}
URN_MS_ABI uint32_t dw_ReleaseFactory(DWFactory* self) {
  uint32_t r = self->refs.fetch_sub(1) - 1;
  if (r == 0) { self->~DWFactory(); low32_free(self); }
  return r;
}
URN_MS_ABI uint32_t dw_ReleaseTextFormat(DWTextFormat* self) {
  uint32_t r = self->refs.fetch_sub(1) - 1;
  if (r == 0) { self->~DWTextFormat(); low32_free(self); }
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
  for (uint32_t cp : cps) {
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
URN_MS_ABI int32_t dwtf_SetTextAlignment(DWTextFormat* self, uint32_t v) { self->text_align = v; return kSOk; }
URN_MS_ABI int32_t dwtf_SetParagraphAlignment(DWTextFormat* self, uint32_t v) { self->para_align = v; return kSOk; }
URN_MS_ABI int32_t dwtf_SetWordWrapping(DWTextFormat* self, uint32_t v) { self->word_wrap = v; return kSOk; }
URN_MS_ABI int32_t dwtf_Ok2u(DWBase*, uint32_t) { return kSOk; }
URN_MS_ABI int32_t dwtf_Ok2p(DWBase*, void*) { return kSOk; }
URN_MS_ABI int32_t dwtf_OkFloat(DWBase*, float) { return kSOk; }
URN_MS_ABI int32_t dwtf_OkTrimming(DWBase*, const void*, void*) { return kSOk; }
URN_MS_ABI int32_t dwtf_OkLineSpacing(DWBase*, uint32_t, float, float) { return kSOk; }
URN_MS_ABI uint32_t dwtf_GetTextAlignment(DWTextFormat* self) { return self->text_align; }
URN_MS_ABI uint32_t dwtf_GetParagraphAlignment(DWTextFormat* self) { return self->para_align; }
URN_MS_ABI uint32_t dwtf_GetWordWrapping(DWTextFormat* self) { return self->word_wrap; }
URN_MS_ABI int32_t dwtf_GetFontCollection(DWTextFormat*, void** out) {
  if (!out) return kEPointer;
  *out = alloc_dw<DWSimpleObj>(get_vtbl_dw_font_collection());
  return kSOk;
}
URN_MS_ABI uint32_t dwtf_GetFontFamilyNameLength(DWTextFormat* self) {
  return static_cast<uint32_t>(self->family.size());
}
URN_MS_ABI int32_t dwtf_GetFontFamilyName(DWTextFormat* self, char16_t* dst, uint32_t sz) {
  if (!dst || sz == 0) return kEInvalidArg;
  size_t n = std::min<size_t>(self->family.size(), sz - 1);
  std::memcpy(dst, self->family.data(), n * 2);
  dst[n] = 0;
  return kSOk;
}
URN_MS_ABI uint32_t dwtf_GetFontWeight(DWTextFormat* self) { return self->weight; }
URN_MS_ABI uint32_t dwtf_GetFontStyle(DWTextFormat* self) { return self->style; }
URN_MS_ABI uint32_t dwtf_GetFontStretch(DWTextFormat* self) { return self->stretch; }
URN_MS_ABI float dwtf_GetFontSize64(DWTextFormat* self) { return self->font_size; }
uint32_t dwtf32_GetFontSize(const uint32_t* a, cpu::Guest32Regs*) {
  float sz = static_cast<DWTextFormat*>(p32(a[0]))->font_size;
  uint32_t bits = 0;
  std::memcpy(&bits, &sz, 4);
  return bits;
}
URN_MS_ABI uint32_t dwtf_GetLocaleNameLength(DWTextFormat* self) {
  return static_cast<uint32_t>(self->locale.size());
}
URN_MS_ABI int32_t dwtf_GetLocaleName(DWTextFormat* self, char16_t* dst, uint32_t sz) {
  if (!dst || sz == 0) return kEInvalidArg;
  size_t n = std::min<size_t>(self->locale.size(), sz - 1);
  std::memcpy(dst, self->locale.data(), n * 2);
  dst[n] = 0;
  return kSOk;
}

URN_MS_ABI int32_t dwtl_SetMaxWidth(DWTextFormat* self, float w) { self->max_w = w; return kSOk; }
URN_MS_ABI int32_t dwtl_SetMaxHeight(DWTextFormat* self, float h) { self->max_h = h; return kSOk; }
URN_MS_ABI int32_t dwtl_GetMetrics(DWTextFormat* tl, void* out_raw) {
  if (!out_raw) return kEPointer;
  std::vector<std::vector<uint32_t>> lines;
  float w = 0, h = 0, lh = 0;
  measure_text_lines(tl->text, tl->font_size, tl->word_wrap == 1 ? 0.0f : tl->max_w, lines, w, h, lh);
  struct DWMetrics {
    float left, top, width, widthInclTrailing, height, layoutWidth, layoutHeight;
    uint32_t maxBidiDepth, lineCount;
  };
  DWMetrics m{0.0f, 0.0f, w, w, h, tl->max_w, tl->max_h, 1, static_cast<uint32_t>(lines.size())};
  std::memcpy(out_raw, &m, sizeof(m));
  return kSOk;
}
URN_MS_ABI int32_t dwtl_GetLineMetrics(DWTextFormat* tl, void* out_raw, uint32_t max_cnt, uint32_t* actual_cnt) {
  std::vector<std::vector<uint32_t>> lines;
  float w = 0, h = 0, lh = 0;
  measure_text_lines(tl->text, tl->font_size, tl->word_wrap == 1 ? 0.0f : tl->max_w, lines, w, h, lh);
  if (actual_cnt) *actual_cnt = static_cast<uint32_t>(lines.size());
  if (out_raw && max_cnt > 0) {
    struct DWLineMetrics { uint32_t length, trailingWs, newlineLen; float height, baseline; uint32_t isTrimmed; };
    uint32_t cnt = std::min<uint32_t>(max_cnt, static_cast<uint32_t>(lines.size()));
    auto* out = static_cast<DWLineMetrics*>(out_raw);
    for (uint32_t i = 0; i < cnt; ++i) {
      out[i] = DWLineMetrics{static_cast<uint32_t>(lines[i].size()), 0, 0, lh, tl->font_size, 0};
    }
  }
  return (out_raw && max_cnt >= lines.size()) ? kSOk : static_cast<int32_t>(0x8007007Au);
}
URN_MS_ABI int32_t dwtl_GetOverhangMetrics(DWTextFormat*, void* out_raw) {
  if (out_raw) std::memset(out_raw, 0, 16);
  return kSOk;
}
URN_MS_ABI int32_t dwtl_DetermineMinWidth(DWTextFormat* tl, float* min_w) {
  std::vector<std::vector<uint32_t>> lines;
  float w = 0, h = 0, lh = 0;
  measure_text_lines(tl->text, tl->font_size, 0.0f, lines, w, h, lh);
  if (min_w) *min_w = w;
  return kSOk;
}

const omg64::ComVtblDual& get_vtbl_dw_text_format() {
  static omg64::ComVtblDual s_v = omg64::build_com_vtbl_dual("dwrite.dll", "IDWriteTextFormat", 28, {
    {0,  omg64::com_slot_dual<&dw_QI_self>()},
    {1,  omg64::com_slot_dual<&dw_AddRef>()},
    {2,  omg64::com_slot_dual<&dw_ReleaseTextFormat>()},
    {3,  omg64::com_slot_dual<&dwtf_SetTextAlignment>()},
    {4,  omg64::com_slot_dual<&dwtf_SetParagraphAlignment>()},
    {5,  omg64::com_slot_dual<&dwtf_SetWordWrapping>()},
    {6,  omg64::com_slot_dual<&dwtf_Ok2u>()},
    {7,  omg64::com_slot_dual<&dwtf_Ok2u>()},
    {8,  omg64::com_slot_dual<&dwtf_OkFloat>()},
    {9,  omg64::com_slot_dual<&dwtf_OkTrimming>()},
    {10, omg64::com_slot_dual<&dwtf_OkLineSpacing>()},
    {11, omg64::com_slot_dual<&dwtf_GetTextAlignment>()},
    {12, omg64::com_slot_dual<&dwtf_GetParagraphAlignment>()},
    {13, omg64::com_slot_dual<&dwtf_GetWordWrapping>()},
    {19, omg64::com_slot_dual<&dwtf_GetFontCollection>()},
    {20, omg64::com_slot_dual<&dwtf_GetFontFamilyNameLength>()},
    {21, omg64::com_slot_dual<&dwtf_GetFontFamilyName>()},
    {22, omg64::com_slot_dual<&dwtf_GetFontWeight>()},
    {23, omg64::com_slot_dual<&dwtf_GetFontStyle>()},
    {24, omg64::com_slot_dual<&dwtf_GetFontStretch>()},
    {25, omg64::com_slot_dual_custom<&dwtf_GetFontSize64>(1, dwtf32_GetFontSize)},
    {26, omg64::com_slot_dual<&dwtf_GetLocaleNameLength>()},
    {27, omg64::com_slot_dual<&dwtf_GetLocaleName>()},
  });
  return s_v;
}

const omg64::ComVtblDual& get_vtbl_dw_text_layout() {
  static omg64::ComVtblDual s_v = omg64::build_com_vtbl_dual("dwrite.dll", "IDWriteTextLayout", 68, {
    {0,  omg64::com_slot_dual<&dw_QI_self>()},
    {1,  omg64::com_slot_dual<&dw_AddRef>()},
    {2,  omg64::com_slot_dual<&dw_ReleaseTextFormat>()},
    {3,  omg64::com_slot_dual<&dwtf_SetTextAlignment>()},
    {4,  omg64::com_slot_dual<&dwtf_SetParagraphAlignment>()},
    {5,  omg64::com_slot_dual<&dwtf_SetWordWrapping>()},
    {6,  omg64::com_slot_dual<&dwtf_Ok2u>()},
    {7,  omg64::com_slot_dual<&dwtf_Ok2u>()},
    {8,  omg64::com_slot_dual<&dwtf_OkFloat>()},
    {9,  omg64::com_slot_dual<&dwtf_OkTrimming>()},
    {10, omg64::com_slot_dual<&dwtf_OkLineSpacing>()},
    {11, omg64::com_slot_dual<&dwtf_GetTextAlignment>()},
    {12, omg64::com_slot_dual<&dwtf_GetParagraphAlignment>()},
    {13, omg64::com_slot_dual<&dwtf_GetWordWrapping>()},
    {19, omg64::com_slot_dual<&dwtf_GetFontCollection>()},
    {20, omg64::com_slot_dual<&dwtf_GetFontFamilyNameLength>()},
    {21, omg64::com_slot_dual<&dwtf_GetFontFamilyName>()},
    {22, omg64::com_slot_dual<&dwtf_GetFontWeight>()},
    {23, omg64::com_slot_dual<&dwtf_GetFontStyle>()},
    {24, omg64::com_slot_dual<&dwtf_GetFontStretch>()},
    {25, omg64::com_slot_dual_custom<&dwtf_GetFontSize64>(1, dwtf32_GetFontSize)},
    {26, omg64::com_slot_dual<&dwtf_GetLocaleNameLength>()},
    {27, omg64::com_slot_dual<&dwtf_GetLocaleName>()},
    {28, omg64::com_slot_dual<&dwtl_SetMaxWidth>()},
    {29, omg64::com_slot_dual<&dwtl_SetMaxHeight>()},
    {59, omg64::com_slot_dual<&dwtl_GetLineMetrics>()},
    {60, omg64::com_slot_dual<&dwtl_GetMetrics>()},
    {61, omg64::com_slot_dual<&dwtl_GetOverhangMetrics>()},
    {63, omg64::com_slot_dual<&dwtl_DetermineMinWidth>()},
  });
  return s_v;
}

// --- Font collection / family / font / strings ---
URN_MS_ABI uint32_t dwfc_GetFontFamilyCount(DWSimpleObj*) { return 1; }
URN_MS_ABI int32_t dwfc_GetFontFamily(DWSimpleObj*, uint32_t, void** out) {
  if (!out) return kEPointer;
  *out = alloc_dw<DWSimpleObj>(get_vtbl_dw_font_family());
  return kSOk;
}
URN_MS_ABI int32_t dwfc_FindFamilyName(DWSimpleObj*, const char16_t*, uint32_t* idx, int32_t* exists) {
  if (idx) *idx = 0;
  if (exists) *exists = 1;
  return kSOk;
}
URN_MS_ABI int32_t dwfc_GetFontFromFontFace(DWSimpleObj*, void*, void** out) {
  if (!out) return kEPointer;
  *out = alloc_dw<DWSimpleObj>(get_vtbl_dw_font());
  return kSOk;
}
const omg64::ComVtblDual& get_vtbl_dw_font_collection() {
  static omg64::ComVtblDual s_v = omg64::build_com_vtbl_dual("dwrite.dll", "IDWriteFontCollection", 7, {
    {0, omg64::com_slot_dual<&dw_QI_self>()},
    {1, omg64::com_slot_dual<&dw_AddRef>()},
    {2, omg64::com_slot_dual<&dw_ReleaseSimple>()},
    {3, omg64::com_slot_dual<&dwfc_GetFontFamilyCount>()},
    {4, omg64::com_slot_dual<&dwfc_GetFontFamily>()},
    {5, omg64::com_slot_dual<&dwfc_FindFamilyName>()},
    {6, omg64::com_slot_dual<&dwfc_GetFontFromFontFace>()},
  });
  return s_v;
}

URN_MS_ABI uint32_t dwls_GetCount(DWSimpleObj*) { return 1; }
URN_MS_ABI int32_t dwls_FindLocaleName(DWSimpleObj*, const char16_t*, uint32_t* idx, int32_t* exists) {
  if (idx) *idx = 0;
  if (exists) *exists = 1;
  return kSOk;
}
URN_MS_ABI int32_t dwls_GetStringLength(DWSimpleObj*, uint32_t, uint32_t* len) {
  if (len) *len = 4;
  return kSOk;
}
URN_MS_ABI int32_t dwls_GetLocaleNameLength(DWSimpleObj* s, uint32_t i, uint32_t* len) {
  return dwls_GetStringLength(s, i, len);
}
URN_MS_ABI int32_t dwls_GetString(DWSimpleObj*, uint32_t, char16_t* dst, uint32_t sz) {
  if (!dst || sz == 0) return kEInvalidArg;
  const char16_t s[] = u"Sans";
  size_t n = std::min<size_t>(4, sz - 1);
  std::memcpy(dst, s, n * 2);
  dst[n] = 0;
  return kSOk;
}
URN_MS_ABI int32_t dwls_GetLocaleName(DWSimpleObj* s, uint32_t i, char16_t* dst, uint32_t sz) {
  return dwls_GetString(s, i, dst, sz);
}
const omg64::ComVtblDual& get_vtbl_dw_loc_strings() {
  static omg64::ComVtblDual s_v = omg64::build_com_vtbl_dual("dwrite.dll", "IDWriteLocalizedStrings", 9, {
    {0, omg64::com_slot_dual<&dw_QI_self>()},
    {1, omg64::com_slot_dual<&dw_AddRef>()},
    {2, omg64::com_slot_dual<&dw_ReleaseSimple>()},
    {3, omg64::com_slot_dual<&dwls_GetCount>()},
    {4, omg64::com_slot_dual<&dwls_FindLocaleName>()},
    {5, omg64::com_slot_dual<&dwls_GetLocaleNameLength>()},
    {6, omg64::com_slot_dual<&dwls_GetLocaleName>()},
    {7, omg64::com_slot_dual<&dwls_GetStringLength>()},
    {8, omg64::com_slot_dual<&dwls_GetString>()},
  });
  return s_v;
}

URN_MS_ABI uint32_t dwff_GetFontCount(DWSimpleObj*) { return 1; }
URN_MS_ABI int32_t dwff_GetFont(DWSimpleObj*, uint32_t, void** out) {
  if (!out) return kEPointer;
  *out = alloc_dw<DWSimpleObj>(get_vtbl_dw_font());
  return kSOk;
}
URN_MS_ABI int32_t dwff_GetFamilyNames(DWSimpleObj*, void** out) {
  if (!out) return kEPointer;
  *out = alloc_dw<DWSimpleObj>(get_vtbl_dw_loc_strings());
  return kSOk;
}
URN_MS_ABI int32_t dwff_GetFirstMatchingFont(DWSimpleObj*, uint32_t, uint32_t, uint32_t, void** out) {
  if (!out) return kEPointer;
  *out = alloc_dw<DWSimpleObj>(get_vtbl_dw_font());
  return kSOk;
}
const omg64::ComVtblDual& get_vtbl_dw_font_family() {
  static omg64::ComVtblDual s_v = omg64::build_com_vtbl_dual("dwrite.dll", "IDWriteFontFamily", 9, {
    {0, omg64::com_slot_dual<&dw_QI_self>()},
    {1, omg64::com_slot_dual<&dw_AddRef>()},
    {2, omg64::com_slot_dual<&dw_ReleaseSimple>()},
    {4, omg64::com_slot_dual<&dwff_GetFontCount>()},
    {5, omg64::com_slot_dual<&dwff_GetFont>()},
    {6, omg64::com_slot_dual<&dwff_GetFamilyNames>()},
    {7, omg64::com_slot_dual<&dwff_GetFirstMatchingFont>()},
  });
  return s_v;
}

URN_MS_ABI int32_t dwfont_GetFaceNames(DWSimpleObj*, void** out) {
  if (!out) return kEPointer;
  *out = alloc_dw<DWSimpleObj>(get_vtbl_dw_loc_strings());
  return kSOk;
}
URN_MS_ABI int32_t dwfont_CreateFontFace(DWSimpleObj*, void** out) {
  if (!out) return kEPointer;
  *out = alloc_dw<DWSimpleObj>(get_vtbl_dw_font_face());
  return kSOk;
}
URN_MS_ABI void dwfont_GetMetrics(DWSimpleObj*, uint16_t* m) {
  if (m) {
    m[0] = 1000; m[1] = 800; m[2] = 200; m[3] = 0; m[4] = 800; m[5] = 400;
    m[6] = 80; m[7] = 300; m[8] = 80; m[9] = 0;
  }
}
const omg64::ComVtblDual& get_vtbl_dw_font() {
  static omg64::ComVtblDual s_v = omg64::build_com_vtbl_dual("dwrite.dll", "IDWriteFont", 14, {
    {0,  omg64::com_slot_dual<&dw_QI_self>()},
    {1,  omg64::com_slot_dual<&dw_AddRef>()},
    {2,  omg64::com_slot_dual<&dw_ReleaseSimple>()},
    {8,  omg64::com_slot_dual<&dwfont_GetFaceNames>()},
    {11, omg64::com_slot_dual<&dwfont_GetMetrics>()},
    {13, omg64::com_slot_dual<&dwfont_CreateFontFace>()},
  });
  return s_v;
}

const omg64::ComVtblDual& get_vtbl_dw_font_face() {
  static omg64::ComVtblDual s_v = omg64::build_com_vtbl_dual("dwrite.dll", "IDWriteFontFace", 20, {
    {0, omg64::com_slot_dual<&dw_QI_self>()},
    {1, omg64::com_slot_dual<&dw_AddRef>()},
    {2, omg64::com_slot_dual<&dw_ReleaseSimple>()},
  });
  return s_v;
}
const omg64::ComVtblDual& get_vtbl_dw_font_file() {
  static omg64::ComVtblDual s_v = omg64::build_com_vtbl_dual("dwrite.dll", "IDWriteFontFile", 7, {
    {0, omg64::com_slot_dual<&dw_QI_self>()},
    {1, omg64::com_slot_dual<&dw_AddRef>()},
    {2, omg64::com_slot_dual<&dw_ReleaseSimple>()},
  });
  return s_v;
}

URN_MS_ABI float dwrp_GetGamma64(DWSimpleObj*) { return 2.2f; }
URN_MS_ABI float dwrp_GetHalf64(DWSimpleObj*)  { return 0.5f; }
uint32_t dwrp32_GetGamma(const uint32_t*, cpu::Guest32Regs*) { return 0x400CCCCDu; }
uint32_t dwrp32_GetEnhancedContrast(const uint32_t*, cpu::Guest32Regs*) { return 0x3F000000u; }
uint32_t dwrp32_GetClearTypeLevel(const uint32_t*, cpu::Guest32Regs*) { return 0x3F000000u; }
URN_MS_ABI uint32_t dwrp_GetPixelGeometry(DWSimpleObj*) { return 1u; }
URN_MS_ABI uint32_t dwrp_GetRenderingMode(DWSimpleObj*) { return 0u; }
const omg64::ComVtblDual& get_vtbl_dw_rendering_params() {
  static omg64::ComVtblDual s_v = omg64::build_com_vtbl_dual("dwrite.dll", "IDWriteRenderingParams", 8, {
    {0, omg64::com_slot_dual<&dw_QI_self>()},
    {1, omg64::com_slot_dual<&dw_AddRef>()},
    {2, omg64::com_slot_dual<&dw_ReleaseSimple>()},
    {3, omg64::com_slot_dual_custom<&dwrp_GetGamma64>(1, dwrp32_GetGamma)},
    {4, omg64::com_slot_dual_custom<&dwrp_GetHalf64>(1, dwrp32_GetEnhancedContrast)},
    {5, omg64::com_slot_dual_custom<&dwrp_GetHalf64>(1, dwrp32_GetClearTypeLevel)},
    {6, omg64::com_slot_dual<&dwrp_GetPixelGeometry>()},
    {7, omg64::com_slot_dual<&dwrp_GetRenderingMode>()},
  });
  return s_v;
}

// --- IDWriteFactory ---
URN_MS_ABI int32_t dwfac_QI(DWFactory* self, const uint32_t* g, void** ppv) {
  if (!ppv) return kEPointer;
  if (g && g[0] != 0x00000000u && g[0] != 0xb859ee5au) {
    *ppv = nullptr;
    return static_cast<int32_t>(0x80004002u); // E_NOINTERFACE for IDWriteFactory1/2/3+
  }
  return dw_QI_self(self, g, ppv);
}
URN_MS_ABI int32_t dwfac_GetSystemFontCollection(DWFactory*, void** out, int32_t) {
  if (!out) return kEPointer;
  *out = alloc_dw<DWSimpleObj>(get_vtbl_dw_font_collection());
  return kSOk;
}
URN_MS_ABI int32_t dwfac_CreateCustomFontCollection(DWFactory*, void*, const void*, uint32_t, void** out) {
  if (!out) return kEPointer;
  *out = alloc_dw<DWSimpleObj>(get_vtbl_dw_font_collection());
  return kSOk;
}
URN_MS_ABI int32_t dwfac_CreateFontFileReference(DWFactory*, const char16_t*, const void*, void** out) {
  if (!out) return kEPointer;
  *out = alloc_dw<DWSimpleObj>(get_vtbl_dw_font_file());
  return kSOk;
}
URN_MS_ABI int32_t dwfac_CreateCustomFontFileReference(DWFactory*, const void*, uint32_t, void*, void** out) {
  if (!out) return kEPointer;
  *out = alloc_dw<DWSimpleObj>(get_vtbl_dw_font_file());
  return kSOk;
}
URN_MS_ABI int32_t dwfac_CreateFontFace(DWFactory*, uint32_t, uint32_t, const void*, uint32_t, uint32_t, void** out) {
  if (!out) return kEPointer;
  *out = alloc_dw<DWSimpleObj>(get_vtbl_dw_font_face());
  return kSOk;
}
URN_MS_ABI int32_t dwfac_CreateRenderingParams(DWFactory*, void** out) {
  if (!out) return kEPointer;
  *out = alloc_dw<DWSimpleObj>(get_vtbl_dw_rendering_params());
  return kSOk;
}
URN_MS_ABI int32_t dwfac_CreateMonitorRenderingParams(DWFactory*, void*, void** out) {
  return dwfac_CreateRenderingParams(nullptr, out);
}
URN_MS_ABI int32_t dwfac_CreateCustomRenderingParams(DWFactory*, float, float, float, uint32_t, uint32_t, void** out) {
  return dwfac_CreateRenderingParams(nullptr, out);
}
URN_MS_ABI int32_t dwfac_CreateTextFormat(DWFactory*, const char16_t* family, void*,
                                          uint32_t weight, uint32_t style, uint32_t stretch,
                                          float font_size, const char16_t* locale, void** out) {
  if (!out) return kEPointer;
  auto* tf = alloc_dw<DWTextFormat>(get_vtbl_dw_text_format());
  if (family) tf->family = family;
  tf->weight = weight;
  tf->style = style;
  tf->stretch = stretch;
  tf->font_size = (font_size > 0.0f) ? font_size : 16.0f;
  if (locale) tf->locale = locale;
  *out = tf;
  return kSOk;
}
URN_MS_ABI int32_t dwfac_CreateTextLayout(DWFactory*, const char16_t* str, uint32_t len,
                                          DWTextFormat* src, float max_w, float max_h, void** out) {
  if (!out) return kEPointer;
  auto* tl = alloc_dw<DWTextFormat>(get_vtbl_dw_text_layout());
  if (src) {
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
  if (str && len > 0) tl->text.assign(str, str + len);
  tl->max_w = max_w;
  tl->max_h = max_h;
  *out = tl;
  return kSOk;
}
URN_MS_ABI int32_t dwfac_CreateGdiCompatibleTextLayout(DWFactory* f, const char16_t* str, uint32_t len,
                                                       DWTextFormat* src, float max_w, float max_h,
                                                       float, const void*, int32_t, void** out) {
  return dwfac_CreateTextLayout(f, str, len, src, max_w, max_h, out);
}

const omg64::ComVtblDual& get_vtbl_dw_factory() {
  static omg64::ComVtblDual s_v = omg64::build_com_vtbl_dual("dwrite.dll", "IDWriteFactory", 24, {
    {0,  omg64::com_slot_dual<&dwfac_QI>()},
    {1,  omg64::com_slot_dual<&dw_AddRef>()},
    {2,  omg64::com_slot_dual<&dw_ReleaseFactory>()},
    {3,  omg64::com_slot_dual<&dwfac_GetSystemFontCollection>()},
    {4,  omg64::com_slot_dual<&dwfac_CreateCustomFontCollection>()},
    {5,  omg64::com_slot_dual<&dwtf_Ok2p>()},
    {6,  omg64::com_slot_dual<&dwtf_Ok2p>()},
    {7,  omg64::com_slot_dual<&dwfac_CreateFontFileReference>()},
    {8,  omg64::com_slot_dual<&dwfac_CreateCustomFontFileReference>()},
    {9,  omg64::com_slot_dual<&dwfac_CreateFontFace>()},
    {10, omg64::com_slot_dual<&dwfac_CreateRenderingParams>()},
    {11, omg64::com_slot_dual<&dwfac_CreateMonitorRenderingParams>()},
    {12, omg64::com_slot_dual<&dwfac_CreateCustomRenderingParams>()},
    {13, omg64::com_slot_dual<&dwtf_Ok2p>()},
    {14, omg64::com_slot_dual<&dwtf_Ok2p>()},
    {15, omg64::com_slot_dual<&dwfac_CreateTextFormat>()},
    {18, omg64::com_slot_dual<&dwfac_CreateTextLayout>()},
    {19, omg64::com_slot_dual<&dwfac_CreateGdiCompatibleTextLayout>()},
  }, 0x80004001u);
  return s_v;
}

URN_MS_ABI int32_t dw_DWriteCreateFactory(uint32_t factory_type, const uint32_t* iid, void** ppv) {
  if (!ppv) return kEPointer;
  if (iid && iid[0] != 0x00000000u && iid[0] != 0xb859ee5au) {
    *ppv = nullptr;
    return static_cast<int32_t>(0x80004002u);
  }
  auto* fac = alloc_dw<DWFactory>(get_vtbl_dw_factory());
  *ppv = fac;
  URN_INFO("dwrite", "DWriteCreateFactory(type=%u) -> %p", factory_type, static_cast<void*>(fac));
  return kSOk;
}

} // namespace

void register_dwrite64_apis(Runtime& rt) {
  rt.register_api_both<&dw_DWriteCreateFactory>("dwrite.dll", "DWriteCreateFactory");
}

void register_wow32_dwrite() {
  // Registered dual-ABI via register_dwrite64_apis(rt).
}

bool dwrite_render_text_pbgra(const void* format_or_layout,
                              const char16_t* text, uint32_t text_len,
                              float max_w, float max_h,
                              uint8_t r, uint8_t g, uint8_t b, uint8_t a,
                              uint32_t& out_w, uint32_t& out_h,
                              std::vector<uint8_t>& out_pbgra) {
  if (!format_or_layout || a == 0) return false;
  auto* tf = static_cast<const DWTextFormat*>(format_or_layout);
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
          out_pbgra[idx + 3] = static_cast<uint32_t>(std::min<uint32_t>(255, out_pbgra[idx + 3] + pa));
        }
      }
      pen_x += static_cast<int>(gs->advance.x >> 6);
    }
  }
  return true;
}

} // namespace urn::win32
