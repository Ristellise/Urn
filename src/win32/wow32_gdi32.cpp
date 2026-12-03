#include "win32/wow32_bridge.hpp"
#include "win32/lowmem32.hpp"
#include "win32/runtime.hpp"
#include "win32/win32_types.hpp"
#include "cpu/win32_thunk.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_SFNT_NAMES_H
#include FT_TRUETYPE_IDS_H
#include FT_TRUETYPE_TABLES_H

#include <SDL3/SDL.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace urn::win32 {

namespace {

enum class GdiObjKind : uint8_t { Bitmap, Font, Brush, Region };

struct GdiBitmap {
  int32_t width = 0;
  int32_t height = 0;
  int32_t stride = 0;
  uint16_t bpp = 32;
  uint8_t* bits = nullptr; // in low-4GB memory!
};

struct GdiFont {
  std::string face_name;
  int32_t raw_lf_height = -16; // signed LOGFONT.lfHeight (<0 = EM height, >0 = cell height)
  int32_t height = 16;         // computed EM pixel size passed to FT_Set_Pixel_Sizes
  int32_t weight = 400;
  bool italic = false;
  FT_Face ft_face = nullptr;
  std::vector<uint8_t> font_bytes; // kept alive when loaded from memory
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
  uint32_t text_color = 0x00FFFFFFu;
  uint32_t bk_color = 0x00000000u;
  int32_t  bk_mode = 1; // TRANSPARENT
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

struct GLYPHMETRICS32 {
  uint32_t gmBlackBoxX;
  uint32_t gmBlackBoxY;
  int32_t  gmptGlyphOriginX;
  int32_t  gmptGlyphOriginY;
  int16_t  gmCellIncX;
  int16_t  gmCellIncY;
};

std::mutex g_gdi_mtx;
FT_Library g_ft_lib = nullptr;
uint32_t g_next_dc = 0x00DC0100u;
uint32_t g_next_obj = 0x006D0100u;
std::unordered_map<uint32_t, GdiDC*> g_dcs;
std::unordered_map<uint32_t, GdiObj*> g_objs;
struct MemFontEntry {
  uint32_t handle;
  std::string family_orig;
  std::string family_lower;
  std::vector<std::string> aliases_lower; // all localized / full / typographic SFNT names
  int32_t weight = 400;
  std::vector<uint8_t> bytes;
};

void collect_sfnt_aliases(FT_Face face, std::vector<std::string>& out) {
  auto add = [&](const std::string& s) {
    if (s.empty()) return;
    std::string lo = utf::ascii_lower(s);
    if (std::find(out.begin(), out.end(), lo) == out.end()) out.push_back(std::move(lo));
  };
  if (face->family_name) {
    add(face->family_name);
    if (face->style_name) add(std::string(face->family_name) + " " + face->style_name);
  }
  FT_UInt n = FT_Get_Sfnt_Name_Count(face);
  for (FT_UInt i = 0; i < n; ++i) {
    FT_SfntName sn{};
    if (FT_Get_Sfnt_Name(face, i, &sn) != 0) continue;
    // name_id: 1=Family, 4=FullName, 16=TypographicFamily
    if (sn.name_id != 1 && sn.name_id != 4 && sn.name_id != 16) continue;
    if (sn.platform_id == TT_PLATFORM_MICROSOFT &&
        (sn.encoding_id == TT_MS_ID_UNICODE_CS || sn.encoding_id == TT_MS_ID_UCS_4)) {
      std::u16string u16;
      u16.reserve(sn.string_len / 2);
      for (FT_UInt j = 0; j + 1 < sn.string_len; j += 2) {
        u16.push_back(static_cast<char16_t>((static_cast<uint16_t>(sn.string[j]) << 8) | sn.string[j + 1]));
      }
      add(utf::utf16_to_utf8(u16));
    } else if (sn.platform_id == TT_PLATFORM_MACINTOSH && sn.encoding_id == TT_MAC_ID_ROMAN) {
      add(std::string(reinterpret_cast<const char*>(sn.string), sn.string_len));
    }
  }
}
std::vector<MemFontEntry> g_mem_fonts;
std::vector<std::pair<std::string, std::string>> g_disk_fonts; // (family_lower, host_path)

void ensure_ft_init() {
  if (!g_ft_lib) {
    FT_Init_FreeType(&g_ft_lib);
  }
}

std::string find_host_font_file(const std::string& requested_lower) {
  namespace fs = std::filesystem;
  std::error_code ec;
  // Prefer CJK-capable fonts when Japanese/CJK font names are requested or as universal fallback
  static const char* kCandidates[] = {
    "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/noto/NotoSansJP-Regular.ttf",
    "/usr/share/fonts/TTF/VL-PGothic-Regular.ttf",
    "/usr/share/fonts/TTF/ipagp.ttf",
    "/usr/share/fonts/noto/NotoSans-Regular.ttf",
    "/usr/share/fonts/TTF/DejaVuSans.ttf",
    "/usr/share/fonts/dejavu/DejaVuSans.ttf",
    "/system/fonts/NotoSansCJK-Regular.ttc",
    "/system/fonts/NotoSerifCJK-Regular.ttc",
    "/system/fonts/Roboto-Regular.ttf",
    "/system/fonts/DroidSans.ttf",
    "/system/fonts/NotoSansCJK-Regular.ttc",
    "/system/fonts/Roboto-Regular.ttf",
  };
  // Also check Urn's aliased virtual C:\Windows\Fonts directory first!
  fs::path win_fonts = Runtime::instance().vfs.to_host_path("C:\\Windows\\Fonts");
  if (fs::is_directory(win_fonts, ec)) {
    for (const auto& e : fs::directory_iterator(win_fonts, ec)) {
      std::string fn = utf::ascii_lower(e.path().filename().string());
      if (!requested_lower.empty() && fn.find(requested_lower) != std::string::npos) {
        return e.path().string();
      }
    }
  }
  for (const char* p : kCandidates) {
    if (fs::is_regular_file(p, ec)) return p;
  }
  return {};
}

FT_Face get_dc_ft_face(uint32_t hdc) {
  auto it = g_dcs.find(hdc);
  if (it != g_dcs.end() && it->second->selected_font) {
    auto oit = g_objs.find(it->second->selected_font);
    if (oit != g_objs.end() && oit->second->kind == GdiObjKind::Font && oit->second->font.ft_face) {
      return oit->second->font.ft_face;
    }
  }
  // Fallback default 16px face
  ensure_ft_init();
  static FT_Face s_default_face = nullptr;
  if (!s_default_face && g_ft_lib) {
    std::string path = find_host_font_file("");
    if (!path.empty() && FT_New_Face(g_ft_lib, path.c_str(), 0, &s_default_face) == 0) {
      FT_Set_Pixel_Sizes(s_default_face, 0, 16);
    }
  }
  return s_default_face;
}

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
    case 8:  return 1920; // HORZRES
    case 10: return 1080; // VERTRES
    case 12: return 32;   // BITSPIXEL
    case 14: return 1;    // PLANES
    case 88: return 96;   // LOGPIXELSX
    case 90: return 96;   // LOGPIXELSY
    case 116:return 60;   // VREFRESH
    default: return 0;
  }
}

uint32_t gdi32_GetStockObject(const uint32_t* a, cpu::Guest32Regs*) {
  return 0x006D0001u + (a[0] & 0xFFu);
}

uint32_t gdi32_SelectObject(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto dit = g_dcs.find(a[0]);
  if (dit == g_dcs.end()) return 0;
  auto oit = g_objs.find(a[1]);
  if (oit == g_objs.end()) return 0x006D0001u;
  uint32_t prev = 0;
  if (oit->second->kind == GdiObjKind::Bitmap) {
    prev = dit->second->selected_bmp;
    dit->second->selected_bmp = a[1];
  } else if (oit->second->kind == GdiObjKind::Font) {
    prev = dit->second->selected_font;
    dit->second->selected_font = a[1];
  } else if (oit->second->kind == GdiObjKind::Brush) {
    prev = dit->second->selected_brush;
    dit->second->selected_brush = a[1];
  }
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
  int32_t w = static_cast<int32_t>(bmi[1]);
  int32_t h = std::abs(static_cast<int32_t>(bmi[2]));
  uint16_t bpp = static_cast<uint16_t>(bmi[3] >> 16);
  if (w <= 0) w = 1;
  if (h <= 0) h = 1;
  if (bpp == 0) bpp = 32;
  int32_t stride = ((w * bpp + 31) / 32) * 4;
  auto* bits = static_cast<uint8_t*>(low32_calloc(1, static_cast<size_t>(stride) * static_cast<size_t>(h)));
  if (!bits) return 0;

  auto* obj = new GdiObj{};
  obj->kind = GdiObjKind::Bitmap;
  obj->bmp = GdiBitmap{w, h, stride, bpp, bits};
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  uint32_t handle = g_next_obj++;
  g_objs[handle] = obj;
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
  uint32_t handle = g_next_obj++;
  g_objs[handle] = obj;
  return handle;
}

// Win32 GDI vertical metrics helper: computes exact OS/2 usWinAscent/usWinDescent
// metrics matching Windows gdi32.dll (crucial for CJK fonts like Source Han Sans
// whose OS/2 winAscent+winDescent is ~1.45x units_per_EM vs hhea 1.0x).
struct WinFontMetrics {
  int32_t em_px = 16;
  int32_t tm_height = 16;
  int32_t tm_ascent = 13;
  int32_t tm_descent = 3;
  int32_t tm_internal_leading = 0;
  int32_t tm_external_leading = 0;
  int32_t otm_ascent = 13;
  int32_t otm_descent = -3;
  int32_t otm_line_gap = 0;
  int32_t otm_mac_ascent = 13;
  int32_t otm_mac_descent = -3;
  int32_t otm_mac_line_gap = 0;
  uint32_t otm_em_square = 1000;
  int32_t cap_height = 11;
  int32_t x_height = 8;
};

WinFontMetrics compute_win_font_metrics(FT_Face face, int32_t raw_lf_height) {
  WinFontMetrics m{};
  if (!face || face->units_per_EM == 0) {
    int32_t h = std::max(6, std::abs(raw_lf_height ? raw_lf_height : 16));
    m.em_px = h; m.tm_height = h; m.tm_ascent = (h * 4) / 5; m.tm_descent = h - m.tm_ascent;
    m.otm_ascent = m.tm_ascent; m.otm_descent = -m.tm_descent;
    m.otm_mac_ascent = m.tm_ascent; m.otm_mac_descent = -m.tm_descent;
    return m;
  }

  const auto* os2  = static_cast<const TT_OS2*>(FT_Get_Sfnt_Table(face, FT_SFNT_OS2));
  const auto* hhea = static_cast<const TT_HoriHeader*>(FT_Get_Sfnt_Table(face, FT_SFNT_HHEA));
  const double upem = static_cast<double>(face->units_per_EM);
  m.otm_em_square = face->units_per_EM;

  double win_asc = (os2 && (os2->usWinAscent || os2->usWinDescent))
      ? static_cast<double>(os2->usWinAscent)
      : static_cast<double>(face->ascender);
  double win_dsc = (os2 && (os2->usWinAscent || os2->usWinDescent))
      ? static_cast<double>(os2->usWinDescent)
      : static_cast<double>(-face->descender);
  if (win_asc + win_dsc <= 0.0) {
    win_asc = upem * 0.85;
    win_dsc = upem * 0.15;
  }

  int32_t lf = raw_lf_height ? raw_lf_height : -16;
  double scale = 1.0;
  if (lf < 0) {
    // Negative lfHeight = character height (EM height = tmHeight - tmInternalLeading)
    m.em_px = std::max(1, -lf);
    scale = static_cast<double>(m.em_px) / upem;
    m.tm_ascent = std::max(1, static_cast<int32_t>(std::lround(win_asc * scale)));
    m.tm_descent = std::max(1, static_cast<int32_t>(std::lround(win_dsc * scale)));
    m.tm_height = m.tm_ascent + m.tm_descent;
    m.tm_internal_leading = std::max(0, m.tm_height - m.em_px);
  } else {
    // Positive lfHeight = cell height (tmHeight = tmAscent + tmDescent)
    m.tm_height = std::max(2, lf);
    m.em_px = std::max(1, static_cast<int32_t>(std::lround(static_cast<double>(m.tm_height) * upem / (win_asc + win_dsc))));
    scale = static_cast<double>(m.em_px) / upem;
    m.tm_ascent = std::max(1, static_cast<int32_t>(std::lround(win_asc * static_cast<double>(m.tm_height) / (win_asc + win_dsc))));
    m.tm_descent = std::max(1, m.tm_height - m.tm_ascent);
    m.tm_internal_leading = std::max(0, m.tm_height - m.em_px);
  }

  double typo_asc = (os2 && os2->sTypoAscender) ? static_cast<double>(os2->sTypoAscender) : static_cast<double>(face->ascender);
  double typo_dsc = (os2 && os2->sTypoDescender) ? static_cast<double>(os2->sTypoDescender) : static_cast<double>(face->descender);
  double typo_gap = os2 ? static_cast<double>(os2->sTypoLineGap) : 0.0;
  double mac_asc  = hhea ? static_cast<double>(hhea->Ascender) : typo_asc;
  double mac_dsc  = hhea ? static_cast<double>(hhea->Descender) : typo_dsc;
  double mac_gap  = hhea ? static_cast<double>(hhea->Line_Gap) : typo_gap;

  m.otm_ascent      = static_cast<int32_t>(std::lround(typo_asc * scale));
  m.otm_descent     = static_cast<int32_t>(std::lround(typo_dsc * scale));
  m.otm_line_gap    = std::max(0, static_cast<int32_t>(std::lround(typo_gap * scale)));
  m.otm_mac_ascent  = static_cast<int32_t>(std::lround(mac_asc * scale));
  m.otm_mac_descent = static_cast<int32_t>(std::lround(mac_dsc * scale));
  m.otm_mac_line_gap = std::max(0, static_cast<int32_t>(std::lround(mac_gap * scale)));
  m.tm_external_leading = std::max(0, static_cast<int32_t>(std::lround((mac_asc - mac_dsc + mac_gap - win_asc - win_dsc) * scale)));
  m.cap_height = (os2 && os2->version >= 2 && os2->sCapHeight > 0)
      ? static_cast<int32_t>(std::lround(static_cast<double>(os2->sCapHeight) * scale))
      : static_cast<int32_t>(std::lround(m.em_px * 0.72));
  m.x_height = (os2 && os2->version >= 2 && os2->sxHeight > 0)
      ? static_cast<int32_t>(std::lround(static_cast<double>(os2->sxHeight) * scale))
      : static_cast<int32_t>(std::lround(m.em_px * 0.52));
  return m;
}

GdiFont* get_dc_font(uint32_t hdc) {
  auto dit = g_dcs.find(hdc);
  if (dit != g_dcs.end() && dit->second->selected_font) {
    auto oit = g_objs.find(dit->second->selected_font);
    if (oit != g_objs.end() && oit->second->kind == GdiObjKind::Font) {
      return &oit->second->font;
    }
  }
  return nullptr;
}

uint32_t gdi32_CreateFontIndirectW(const uint32_t* a, cpu::Guest32Regs*) {
  const auto* lf = static_cast<const LOGFONTW32*>(p32(a[0]));
  if (!lf) return 0;
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  ensure_ft_init();

  auto* obj = new GdiObj{};
  obj->kind = GdiObjKind::Font;
  obj->font.raw_lf_height = lf->lfHeight ? lf->lfHeight : -16;
  obj->font.height = std::max(6, std::abs(obj->font.raw_lf_height));
  obj->font.weight = lf->lfWeight ? lf->lfWeight : 400;
  obj->font.italic = (lf->lfItalic != 0);
  obj->font.face_name = utf::utf16_to_utf8(std::u16string_view(lf->lfFaceName, w16len(lf->lfFaceName)));

  if (g_ft_lib) {
    std::string req_low = utf::ascii_lower(obj->font.face_name);
    // 1. Check custom memory fonts registered via AddFontMemResourceEx (exact alias + best weight match!)
    const MemFontEntry* best_mf = nullptr;
    int best_score = 1000000;
    for (const auto& mf : g_mem_fonts) {
      if (req_low.empty()) continue;
      int match_tier = 99;
      for (const auto& al : mf.aliases_lower) {
        if (al == req_low) { match_tier = 0; break; }
        if (al.find(req_low) != std::string::npos || req_low.find(al) != std::string::npos) {
          match_tier = std::min(match_tier, 1);
        }
      }
      if (match_tier < 99) {
        int score = match_tier * 10000 + std::abs(mf.weight - obj->font.weight);
        if (score < best_score) { best_score = score; best_mf = &mf; }
      }
    }
    if (best_mf) {
      FT_New_Memory_Face(g_ft_lib, best_mf->bytes.data(), static_cast<FT_Long>(best_mf->bytes.size()), 0, &obj->font.ft_face);
    }
    // 2. Check custom disk fonts registered via AddFontResourceExW
    if (!obj->font.ft_face) {
      for (const auto& [fam, fpath] : g_disk_fonts) {
        if (!req_low.empty() && !fam.empty() &&
            (fam == req_low || fam.find(req_low) != std::string::npos || req_low.find(fam) != std::string::npos)) {
          if (FT_New_Face(g_ft_lib, fpath.c_str(), 0, &obj->font.ft_face) == 0) break;
        }
      }
    }
    // 3. Fall back to virtual C:\Windows\Fonts and host system CJK/Latin fonts
    if (!obj->font.ft_face) {
      std::string path = find_host_font_file(req_low);
      if (!path.empty()) {
        FT_New_Face(g_ft_lib, path.c_str(), 0, &obj->font.ft_face);
      }
    }
    if (obj->font.ft_face) {
      auto wm = compute_win_font_metrics(obj->font.ft_face, obj->font.raw_lf_height);
      obj->font.height = wm.em_px;
      FT_Set_Pixel_Sizes(obj->font.ft_face, 0, static_cast<FT_UInt>(wm.em_px));
    }
  }
  uint32_t handle = g_next_obj++;
  g_objs[handle] = obj;
  return handle;
}

uint32_t gdi32_GetTextMetricsW(const uint32_t* a, cpu::Guest32Regs*) {
  auto* tm = static_cast<TEXTMETRICW32*>(p32(a[1]));
  if (!tm) return 0;
  std::memset(tm, 0, sizeof(*tm));
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  GdiFont* gf = get_dc_font(a[0]);
  FT_Face face = get_dc_ft_face(a[0]);
  auto wm = compute_win_font_metrics(face, gf ? gf->raw_lf_height : -16);
  tm->tmHeight          = wm.tm_height;
  tm->tmAscent          = wm.tm_ascent;
  tm->tmDescent         = wm.tm_descent;
  tm->tmInternalLeading = wm.tm_internal_leading;
  tm->tmExternalLeading = wm.tm_external_leading;
  tm->tmAveCharWidth    = std::max(4, wm.em_px / 2);
  tm->tmMaxCharWidth    = std::max(4, wm.em_px);
  tm->tmWeight          = gf ? gf->weight : 400;
  tm->tmItalic          = (gf && gf->italic) ? 1 : 0;
  tm->tmDigitizedAspectX = 96;
  tm->tmDigitizedAspectY = 96;
  tm->tmFirstChar = 32;
  tm->tmLastChar = 0xFFFD;
  tm->tmDefaultChar = '?';
  tm->tmBreakChar = ' ';
  tm->tmPitchAndFamily = 0x04; // TMPF_TRUETYPE
  tm->tmCharSet = 128; // SHIFTJIS_CHARSET
  return 1;
}

uint32_t gdi32_GetTextExtentPoint32W(const uint32_t* a, cpu::Guest32Regs*) {
  auto* sz = static_cast<int32_t*>(p32(a[3]));
  if (!sz) return 0;
  const auto* str = static_cast<LPCWSTR>(p32(a[1]));
  int32_t count = static_cast<int32_t>(a[2]);
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  FT_Face face = get_dc_ft_face(a[0]);
  int32_t total_w = 0;
  int32_t line_h = (face && face->size) ? std::max<int32_t>(8, static_cast<int32_t>(face->size->metrics.height >> 6)) : 16;
  if (face && str && count > 0) {
    for (int32_t i = 0; i < count; ++i) {
      if (FT_Load_Char(face, str[i], FT_LOAD_DEFAULT) == 0) {
        total_w += static_cast<int32_t>(face->glyph->advance.x >> 6);
      } else {
        total_w += line_h / 2;
      }
    }
  }
  sz[0] = total_w;
  sz[1] = line_h;
  return 1;
}

uint32_t gdi32_GetGlyphOutlineW(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t hdc = a[0], uChar = a[1], uFormat = a[2], gm32 = a[3], cbBuf = a[4], lpBuf = a[5];
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  FT_Face face = get_dc_ft_face(hdc);
  if (!face) return 0xFFFFFFFFu;
  if (FT_Load_Char(face, uChar, FT_LOAD_RENDER) != 0) return 0xFFFFFFFFu;

  FT_GlyphSlot g = face->glyph;
  const FT_Bitmap& bm = g->bitmap;
  if (gm32) {
    auto* gm = static_cast<GLYPHMETRICS32*>(p32(gm32));
    gm->gmBlackBoxX = bm.width;
    gm->gmBlackBoxY = bm.rows;
    gm->gmptGlyphOriginX = g->bitmap_left;
    gm->gmptGlyphOriginY = g->bitmap_top;
    gm->gmCellIncX = static_cast<int16_t>(g->advance.x >> 6);
    gm->gmCellIncY = static_cast<int16_t>(g->advance.y >> 6);
  }

  uint32_t fmt = uFormat & 0xFFu;
  if (fmt == 0 /*GGO_METRICS*/) return 0;

  // GGO_GRAY8_BITMAP (6, values 0..64), GGO_GRAY4_BITMAP (5, 0..16), GGO_GRAY2_BITMAP (4, 0..4)
  uint32_t pitch = (bm.width + 3u) & ~3u;
  uint32_t needed = pitch * bm.rows;
  if (!lpBuf || cbBuf == 0) return needed;
  if (cbBuf < needed) return 0xFFFFFFFFu;

  auto* dst = static_cast<uint8_t*>(p32(lpBuf));
  std::memset(dst, 0, needed);
  uint32_t max_lvl = (fmt == 6) ? 64u : (fmt == 5) ? 16u : (fmt == 4) ? 4u : 64u;
  for (uint32_t y = 0; y < bm.rows; ++y) {
    const uint8_t* src_row = bm.buffer + y * static_cast<uint32_t>(std::abs(bm.pitch));
    uint8_t* dst_row = dst + y * pitch;
    for (uint32_t x = 0; x < bm.width; ++x) {
      dst_row[x] = static_cast<uint8_t>((static_cast<uint32_t>(src_row[x]) * max_lvl + 127u) / 255u);
    }
  }
  return needed;
}

uint32_t gdi32_AddFontMemResourceEx(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || a[1] == 0) return 0;
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  ensure_ft_init();
  std::vector<uint8_t> bytes(a[1]);
  std::memcpy(bytes.data(), p32(a[0]), a[1]);
  std::string fam_orig, fam;
  std::vector<std::string> aliases;
  int32_t weight = 400;
  if (g_ft_lib) {
    FT_Face probe = nullptr;
    if (FT_New_Memory_Face(g_ft_lib, bytes.data(), static_cast<FT_Long>(bytes.size()), 0, &probe) == 0) {
      if (probe->family_name) {
        fam_orig = probe->family_name;
        fam = utf::ascii_lower(fam_orig);
      }
      if (const auto* os2 = static_cast<const TT_OS2*>(FT_Get_Sfnt_Table(probe, FT_SFNT_OS2))) {
        if (os2->usWeightClass > 0) weight = os2->usWeightClass;
      }
      collect_sfnt_aliases(probe, aliases);
      FT_Done_Face(probe);
    }
  }
  uint32_t h = static_cast<uint32_t>(0x00F00001u + g_mem_fonts.size());
  g_mem_fonts.push_back(MemFontEntry{h, fam_orig, fam, std::move(aliases), weight, std::move(bytes)});
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = 1;
  URN_INFO("gdi32", "AddFontMemResourceEx registered family='%s' w=%d aliases=%zu (%u bytes, handle=0x%x)",
           fam.c_str(), weight, g_mem_fonts.back().aliases_lower.size(), a[1], h);
  return h;
}

uint32_t gdi32_AddFontResourceExW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* ws = static_cast<LPCWSTR>(p32(a[0]));
  std::string wp = utf::utf16_to_utf8(std::u16string_view(ws, w16len(ws)));
  auto hp = Runtime::instance().vfs.to_host_path(wp);
  std::error_code ec;
  if (!std::filesystem::is_regular_file(hp, ec)) return 0;
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  ensure_ft_init();
  std::string fam;
  if (g_ft_lib) {
    FT_Face probe = nullptr;
    if (FT_New_Face(g_ft_lib, hp.c_str(), 0, &probe) == 0) {
      if (probe->family_name) fam = utf::ascii_lower(probe->family_name);
      FT_Done_Face(probe);
    }
  }
  g_disk_fonts.emplace_back(fam, hp.string());
  URN_INFO("gdi32", "AddFontResourceExW registered '%s' (family='%s')", hp.filename().string().c_str(), fam.c_str());
  return 1;
}

uint32_t gdi32_RemoveFontResourceExW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* ws = static_cast<LPCWSTR>(p32(a[0]));
  std::string wp = utf::utf16_to_utf8(std::u16string_view(ws, w16len(ws)));
  auto hp = Runtime::instance().vfs.to_host_path(wp).string();
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  std::erase_if(g_disk_fonts, [&](const auto& p) { return p.second == hp; });
  return 1;
}

uint32_t gdi32_RemoveFontMemResourceEx(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  std::erase_if(g_mem_fonts, [&](const auto& e) { return e.handle == a[0]; });
  return 1;
}
uint32_t gdi32_SetBkMode(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto it = g_dcs.find(a[0]);
  if (it == g_dcs.end()) return 1;
  uint32_t prev = static_cast<uint32_t>(it->second->bk_mode);
  it->second->bk_mode = static_cast<int32_t>(a[1]);
  return prev;
}
uint32_t gdi32_SetTextColor(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto it = g_dcs.find(a[0]);
  if (it == g_dcs.end()) return 0;
  uint32_t prev = it->second->text_color;
  it->second->text_color = a[1];
  return prev;
}
uint32_t gdi32_SetBkColor(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto it = g_dcs.find(a[0]);
  if (it == g_dcs.end()) return 0;
  uint32_t prev = it->second->bk_color;
  it->second->bk_color = a[1];
  return prev;
}
uint32_t gdi32_CreateSolidBrush(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* obj = new GdiObj{};
  obj->kind = GdiObjKind::Brush;
  obj->brush_color = a ? a[0] : 0x00FFFFFFu;
  uint32_t h = g_next_obj++;
  g_objs[h] = obj;
  return h;
}
uint32_t gdi32_CreateRectRgn(const uint32_t*, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto* obj = new GdiObj{};
  obj->kind = GdiObjKind::Region;
  uint32_t h = g_next_obj++;
  g_objs[h] = obj;
  return h;
}
uint32_t gdi32_CombineRgn(const uint32_t*, cpu::Guest32Regs*) { return 2; /* SIMPLEREGION */ }
uint32_t gdi32_ExtCreateRegion(const uint32_t*, cpu::Guest32Regs*) {
  return gdi32_CreateRectRgn(nullptr, nullptr);
}

uint32_t gdi32_SetPixel(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t hdc = a[0];
  int32_t x = static_cast<int32_t>(a[1]), y = static_cast<int32_t>(a[2]);
  uint32_t color = a[3]; // COLORREF = 0x00BBGGRR
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto dit = g_dcs.find(hdc);
  if (dit != g_dcs.end() && dit->second->selected_bmp) {
    auto oit = g_objs.find(dit->second->selected_bmp);
    if (oit != g_objs.end() && oit->second->kind == GdiObjKind::Bitmap) {
      const auto& b = oit->second->bmp;
      if (b.bits && x >= 0 && x < b.width && y >= 0 && y < b.height && b.bpp == 32) {
        uint8_t* px = b.bits + y * b.stride + x * 4;
        px[0] = static_cast<uint8_t>((color >> 16) & 0xFF); // B
        px[1] = static_cast<uint8_t>((color >> 8) & 0xFF);  // G
        px[2] = static_cast<uint8_t>(color & 0xFF);         // R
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
  auto dit = g_dcs.find(hdc);
  if (dit != g_dcs.end() && dit->second->selected_bmp) {
    auto oit = g_objs.find(dit->second->selected_bmp);
    if (oit != g_objs.end() && oit->second->kind == GdiObjKind::Bitmap) {
      const auto& b = oit->second->bmp;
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
  uint32_t handle = g_next_obj++;
  g_objs[handle] = obj;
  return handle;
}

uint32_t gdi32_CreateDIBitmap(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  uint32_t args[6] = {a[0], a[1], 0, 0, 0, 0};
  return gdi32_CreateDIBSection(args, nullptr);
}

uint32_t gdi32_GetObjectW(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto it = g_objs.find(a[0]);
  if (it == g_objs.end()) return 0;
  if (it->second->kind == GdiObjKind::Bitmap) {
    struct BITMAP32 { int32_t bmType, bmWidth, bmHeight, bmWidthBytes; uint16_t bmPlanes, bmBitsPixel; uint32_t bmBits; };
    if (!a[2]) return sizeof(BITMAP32);
    BITMAP32 bm{0, it->second->bmp.width, it->second->bmp.height, it->second->bmp.stride,
                1, it->second->bmp.bpp, to32(it->second->bmp.bits)};
    uint32_t n = std::min<uint32_t>(a[1], sizeof(BITMAP32));
    std::memcpy(p32(a[2]), &bm, n);
    return n;
  }
  if (it->second->kind == GdiObjKind::Font) {
    if (!a[2]) return sizeof(LOGFONTW32);
    LOGFONTW32 lf{};
    lf.lfHeight = -it->second->font.height;
    lf.lfWeight = it->second->font.weight;
    lf.lfItalic = it->second->font.italic ? 1 : 0;
    lf.lfCharSet = 128;
    std::u16string w = utf::utf8_to_utf16(it->second->font.face_name);
    size_t c = std::min<size_t>(31, w.size());
    std::memcpy(lf.lfFaceName, w.data(), c * 2);
    uint32_t n = std::min<uint32_t>(a[1], sizeof(LOGFONTW32));
    std::memcpy(p32(a[2]), &lf, n);
    return n;
  }
  return 0;
}

struct OUTLINETEXTMETRICW32 {
  uint32_t otmSize;
  TEXTMETRICW32 otmTextMetrics;
  uint8_t otmFiller;
  uint8_t otmPanoseNumber[10];
  uint8_t pad_panose;
  uint32_t otmfsSelection;
  uint32_t otmfsType;
  int32_t otmsCharSlopeRise;
  int32_t otmsCharSlopeRun;
  int32_t otmItalicAngle;
  uint32_t otmEMSquare;
  int32_t otmAscent;
  int32_t otmDescent;
  uint32_t otmLineGap;
  uint32_t otmsCapEmHeight;
  uint32_t otmsXHeight;
  int32_t otmrcFontBox[4];
  int32_t otmMacAscent;
  int32_t otmMacDescent;
  uint32_t otmMacLineGap;
  uint32_t otmusMinimumPPEM;
  int32_t otmptSubscriptSize[2];
  int32_t otmptSubscriptOffset[2];
  int32_t otmptSuperscriptSize[2];
  int32_t otmptSuperscriptOffset[2];
  uint32_t otmsStrikeoutSize;
  int32_t otmsStrikeoutPosition;
  int32_t otmsUnderscoreSize;
  int32_t otmsUnderscorePosition;
  uint32_t otmpFamilyName;
  uint32_t otmpFaceName;
  uint32_t otmpStyleName;
  uint32_t otmpFullName;
};
static_assert(sizeof(OUTLINETEXTMETRICW32) == 216);

uint32_t gdi32_GetOutlineTextMetricsW(const uint32_t* a, cpu::Guest32Regs*) {
  constexpr uint32_t kOtmSize = sizeof(OUTLINETEXTMETRICW32);
  if (!a[2] || a[1] == 0) return kOtmSize;
  OUTLINETEXTMETRICW32 otm{};
  otm.otmSize = kOtmSize;
  {
    std::lock_guard<std::mutex> lock(g_gdi_mtx);
    GdiFont* gf = get_dc_font(a[0]);
    FT_Face face = get_dc_ft_face(a[0]);
    auto wm = compute_win_font_metrics(face, gf ? gf->raw_lf_height : -16);
    otm.otmTextMetrics.tmHeight          = wm.tm_height;
    otm.otmTextMetrics.tmAscent          = wm.tm_ascent;
    otm.otmTextMetrics.tmDescent         = wm.tm_descent;
    otm.otmTextMetrics.tmInternalLeading = wm.tm_internal_leading;
    otm.otmTextMetrics.tmExternalLeading = wm.tm_external_leading;
    otm.otmTextMetrics.tmAveCharWidth    = std::max(4, wm.em_px / 2);
    otm.otmTextMetrics.tmMaxCharWidth    = std::max(4, wm.em_px);
    otm.otmTextMetrics.tmWeight          = gf ? gf->weight : 400;
    otm.otmTextMetrics.tmDigitizedAspectX = 96;
    otm.otmTextMetrics.tmDigitizedAspectY = 96;
    otm.otmTextMetrics.tmFirstChar = 32;
    otm.otmTextMetrics.tmLastChar = 0xFFFD;
    otm.otmTextMetrics.tmDefaultChar = '?';
    otm.otmTextMetrics.tmBreakChar = ' ';
    otm.otmTextMetrics.tmPitchAndFamily = 0x04;
    otm.otmTextMetrics.tmCharSet = 128;
    otm.otmsCharSlopeRise = 1;
    otm.otmEMSquare       = wm.otm_em_square;
    otm.otmAscent         = wm.otm_ascent;
    otm.otmDescent        = wm.otm_descent;
    otm.otmLineGap        = static_cast<uint32_t>(wm.otm_line_gap);
    otm.otmsCapEmHeight   = static_cast<uint32_t>(wm.cap_height);
    otm.otmsXHeight       = static_cast<uint32_t>(wm.x_height);
    otm.otmMacAscent      = wm.otm_mac_ascent;
    otm.otmMacDescent     = wm.otm_mac_descent;
    otm.otmMacLineGap     = static_cast<uint32_t>(wm.otm_mac_line_gap);
    otm.otmsStrikeoutSize = std::max(1, wm.em_px / 14);
    otm.otmsStrikeoutPosition = wm.x_height / 2;
    otm.otmsUnderscoreSize = std::max(1, wm.em_px / 14);
    otm.otmsUnderscorePosition = -std::max(1, wm.tm_descent / 2);
  }
  uint32_t sz = std::min<uint32_t>(a[1], kOtmSize);
  std::memcpy(p32(a[2]), &otm, sz);
  return sz;
}

uint32_t gdi32_GetFontData(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t hdc = a[0], dwTable = a[1], dwOffset = a[2], lpvBuf = a[3], cbData = a[4];
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  FT_Face face = get_dc_ft_face(hdc);
  if (!face) return 0xFFFFFFFFu;
  // Win32 dwTable is little-endian tag; FreeType FT_ULong tag is big-endian!
  FT_ULong tag = 0;
  if (dwTable != 0) {
    tag = ((dwTable & 0xFFu) << 24) | (((dwTable >> 8) & 0xFFu) << 16) |
          (((dwTable >> 16) & 0xFFu) << 8) | ((dwTable >> 24) & 0xFFu);
  }
  FT_ULong len = 0;
  if (FT_Load_Sfnt_Table(face, tag, dwOffset, nullptr, &len) != 0) return 0xFFFFFFFFu;
  if (!lpvBuf || cbData == 0) return static_cast<uint32_t>(len);
  FT_ULong read_len = std::min<FT_ULong>(len, cbData);
  if (FT_Load_Sfnt_Table(face, tag, dwOffset, static_cast<FT_Byte*>(p32(lpvBuf)), &read_len) != 0) {
    return 0xFFFFFFFFu;
  }
  return static_cast<uint32_t>(read_len);
}

uint32_t gdi32_EnumFontFamiliesExW(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t lpLogfont = a[1], cb32 = a[2], lparam = a[3];
  if (!cb32) return 1;
  std::string filter_low;
  if (lpLogfont) {
    const auto* req = static_cast<const LOGFONTW32*>(p32(lpLogfont));
    size_t flen = w16len(req->lfFaceName);
    if (flen > 0) filter_low = utf::ascii_lower(utf::utf16_to_utf8(std::u16string_view(req->lfFaceName, flen)));
  }

  std::vector<std::pair<std::u16string, int32_t>> names;
  {
    std::lock_guard<std::mutex> lock(g_gdi_mtx);
    for (const auto& mf : g_mem_fonts) {
      if (!mf.family_lower.empty()) {
        names.emplace_back(utf::utf8_to_utf16(mf.family_orig), mf.weight);
      }
    }
    for (const auto& [fam, fpath] : g_disk_fonts) {
      if (!fam.empty()) names.emplace_back(utf::utf8_to_utf16(fam), 400);
    }
  }
  static const char16_t* kDefaults[] = {u"MS Gothic", u"MS PGothic", u"Meiryo", u"Yu Gothic", u"Arial", u"Segoe UI"};
  for (const char16_t* nm : kDefaults) names.emplace_back(nm, 400);

  auto* elf = static_cast<uint8_t*>(low32_calloc(1, 348)); // ENUMLOGFONTEXW
  auto* ntm = static_cast<uint8_t*>(low32_calloc(1, 100)); // NEWTEXTMETRICEXW
  for (const auto& [nm, w] : names) {
    if (!filter_low.empty()) {
      std::string nl = utf::ascii_lower(utf::utf16_to_utf8(nm));
      if (nl != filter_low && nl.find(filter_low) == std::string::npos && filter_low.find(nl) == std::string::npos) {
        continue;
      }
    }
    std::memset(elf, 0, 348);
    auto* lf = reinterpret_cast<LOGFONTW32*>(elf);
    lf->lfHeight = 16;
    lf->lfWeight = w;
    lf->lfCharSet = 128;
    size_t len = std::min<size_t>(31, nm.size());
    std::memcpy(lf->lfFaceName, nm.data(), len * 2);
    std::memcpy(elf + sizeof(LOGFONTW32), nm.data(), len * 2); // elfFullName
    uint32_t cb_args[4] = {to32(elf), to32(ntm), 4 /*TRUETYPE_FONTTYPE*/, lparam};
    if (cpu::call_guest32(cb32, cb_args, 4) == 0) break;
  }
  low32_free(elf);
  low32_free(ntm);
  return 1;
}

uint32_t gdi32_EnumFontsW(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t ex_args[5] = {a[0], 0, a[2], a[3], 0};
  return gdi32_EnumFontFamiliesExW(ex_args, nullptr);
}

void present_bgra32_to_sdl_window(const uint8_t* bits, int32_t bw, int32_t bh, int32_t stride,
                                  int32_t src_x, int32_t src_y, int32_t dst_x, int32_t dst_y,
                                  int32_t w, int32_t h, bool bottom_up) {
  auto* win = static_cast<SDL_Window*>(get_primary_sdl_window32());
  if (!win || !bits || bw <= 0 || bh <= 0 || w <= 0 || h <= 0) return;

  static SDL_Renderer* s_ren = nullptr;
  static SDL_Texture*  s_tex = nullptr;
  static int32_t s_tex_w = 0, s_tex_h = 0;
  static uint64_t s_presents = 0;

  if (!s_ren) {
    s_ren = SDL_CreateRenderer(win, nullptr);
    if (!s_ren) {
      URN_WARN("gdi32", "SDL_CreateRenderer failed: %s", SDL_GetError());
      return;
    }
  }
  if (!s_tex || s_tex_w != bw || s_tex_h != bh) {
    if (s_tex) SDL_DestroyTexture(s_tex);
    s_tex = SDL_CreateTexture(s_ren, SDL_PIXELFORMAT_XRGB8888, SDL_TEXTUREACCESS_STREAMING, bw, bh);
    s_tex_w = bw; s_tex_h = bh;
  }
  if (!s_tex) return;

  if (!bottom_up) {
    SDL_UpdateTexture(s_tex, nullptr, bits, stride);
  } else {
    void* pixels = nullptr;
    int pitch = 0;
    if (SDL_LockTexture(s_tex, nullptr, &pixels, &pitch)) {
      for (int32_t y = 0; y < bh; ++y) {
        std::memcpy(static_cast<uint8_t*>(pixels) + y * pitch,
                    bits + (bh - 1 - y) * stride,
                    static_cast<size_t>(std::min(pitch, stride)));
      }
      SDL_UnlockTexture(s_tex);
    }
  }

  SDL_FRect sr{static_cast<float>(src_x), static_cast<float>(src_y), static_cast<float>(w), static_cast<float>(h)};
  SDL_FRect dr{static_cast<float>(dst_x), static_cast<float>(dst_y), static_cast<float>(w), static_cast<float>(h)};
  SDL_RenderTexture(s_ren, s_tex, &sr, &dr);
  SDL_RenderPresent(s_ren);
  ++s_presents;
  if (s_presents <= 5 || (s_presents % 60) == 0) {
    URN_INFO("gdi32", "Presented GDI frame #%llu (%dx%d)",
             static_cast<unsigned long long>(s_presents), bw, bh);
  }
}

uint32_t gdi32_BitBlt(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t hdc_dst = a[0], hdc_src = a[5];
  int32_t dx = static_cast<int32_t>(a[1]), dy = static_cast<int32_t>(a[2]);
  int32_t w  = static_cast<int32_t>(a[3]), h  = static_cast<int32_t>(a[4]);
  int32_t sx = static_cast<int32_t>(a[6]), sy = static_cast<int32_t>(a[7]);
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  auto sit = g_dcs.find(hdc_src);
  if (sit == g_dcs.end() || !sit->second->selected_bmp) return 1;
  auto so = g_objs.find(sit->second->selected_bmp);
  if (so == g_objs.end() || so->second->kind != GdiObjKind::Bitmap || !so->second->bmp.bits) return 1;
  const auto& sb = so->second->bmp;

  if (hdc_dst == 0x00DC0001u) {
    present_bgra32_to_sdl_window(sb.bits, sb.width, sb.height, sb.stride, sx, sy, dx, dy, w, h, false);
    return 1;
  }
  auto dit = g_dcs.find(hdc_dst);
  if (dit != g_dcs.end() && dit->second->selected_bmp) {
    auto dob = g_objs.find(dit->second->selected_bmp);
    if (dob != g_objs.end() && dob->second->kind == GdiObjKind::Bitmap && dob->second->bmp.bits) {
      auto& db = dob->second->bmp;
      int32_t cw = std::min({w, sb.width - sx, db.width - dx});
      int32_t ch = std::min({h, sb.height - sy, db.height - dy});
      if (cw > 0 && ch > 0 && sb.bpp == 32 && db.bpp == 32) {
        for (int32_t y = 0; y < ch; ++y) {
          std::memcpy(db.bits + (dy + y) * db.stride + dx * 4,
                      sb.bits + (sy + y) * sb.stride + sx * 4,
                      static_cast<size_t>(cw) * 4);
        }
      }
    }
  }
  return 1;
}

uint32_t gdi32_SetDIBitsToDevice(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] == 0x00DC0001u && a[9] && a[10]) {
    const auto* bmi = static_cast<const uint32_t*>(p32(a[10]));
    int32_t bw = static_cast<int32_t>(bmi[1]);
    int32_t raw_h = static_cast<int32_t>(bmi[2]);
    int32_t bh = std::abs(raw_h);
    present_bgra32_to_sdl_window(static_cast<const uint8_t*>(p32(a[9])),
                                 bw, bh, bw * 4,
                                 static_cast<int32_t>(a[5]), static_cast<int32_t>(a[6]),
                                 static_cast<int32_t>(a[1]), static_cast<int32_t>(a[2]),
                                 static_cast<int32_t>(a[3]), static_cast<int32_t>(a[4]),
                                 raw_h > 0);
  }
  return a[8];
}

uint32_t gdi32_StretchDIBits(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] == 0x00DC0001u && a[9] && a[10]) {
    const auto* bmi = static_cast<const uint32_t*>(p32(a[10]));
    int32_t bw = static_cast<int32_t>(bmi[1]);
    int32_t raw_h = static_cast<int32_t>(bmi[2]);
    int32_t bh = std::abs(raw_h);
    present_bgra32_to_sdl_window(static_cast<const uint8_t*>(p32(a[9])),
                                 bw, bh, bw * 4,
                                 static_cast<int32_t>(a[5]), static_cast<int32_t>(a[6]),
                                 static_cast<int32_t>(a[1]), static_cast<int32_t>(a[2]),
                                 static_cast<int32_t>(a[7]), static_cast<int32_t>(a[8]),
                                 raw_h > 0);
  }
  return a[8];
}

} // namespace

bool fill_wow32_gdi_rect(uint32_t hdc, const int32_t* rect4, uint32_t hbrush) {
  if (!rect4) return false;
  uint32_t color = 0x00FFFFFFu;
  if (hbrush > 0 && hbrush <= 31) {
    uint32_t ca[1] = {hbrush - 1};
    color = invoke_wow32_user32_w("GetSysColor", ca, nullptr);
  }
  std::lock_guard<std::mutex> lock(g_gdi_mtx);
  if (hbrush > 31) {
    if (auto bit = g_objs.find(hbrush); bit != g_objs.end() && bit->second->kind == GdiObjKind::Brush) {
      color = bit->second->brush_color;
    }
  }
  auto dit = g_dcs.find(hdc);
  if (dit == g_dcs.end() || !dit->second->selected_bmp) return true;
  auto oit = g_objs.find(dit->second->selected_bmp);
  if (oit == g_objs.end() || oit->second->kind != GdiObjKind::Bitmap || !oit->second->bmp.bits) return true;
  const auto& b = oit->second->bmp;
  if (b.bpp != 32) return true;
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
  reg32_custom("gdi32.dll", "CreateCompatibleDC",      1, gdi32_CreateCompatibleDC);
  reg32_custom("gdi32.dll", "DeleteDC",                1, gdi32_DeleteDC);
  reg32_custom("gdi32.dll", "GetDeviceCaps",           2, gdi32_GetDeviceCaps);
  reg32_custom("gdi32.dll", "GetStockObject",          1, gdi32_GetStockObject);
  reg32_custom("gdi32.dll", "SelectObject",            2, gdi32_SelectObject);
  reg32_custom("gdi32.dll", "DeleteObject",            1, gdi32_DeleteObject);
  reg32_custom("gdi32.dll", "CreateDIBSection",        6, gdi32_CreateDIBSection);
  reg32_custom("gdi32.dll", "CreateCompatibleBitmap",  3, gdi32_CreateCompatibleBitmap);
  reg32_custom("gdi32.dll", "CreateFontIndirectW",     1, gdi32_CreateFontIndirectW);
  reg32_custom("gdi32.dll", "GetTextMetricsW",         2, gdi32_GetTextMetricsW);
  reg32_custom("gdi32.dll", "GetTextExtentPoint32W",   4, gdi32_GetTextExtentPoint32W);
  reg32_custom("gdi32.dll", "GetGlyphOutlineW",        7, gdi32_GetGlyphOutlineW);
  reg32_custom("gdi32.dll", "AddFontMemResourceEx",    4, gdi32_AddFontMemResourceEx);
  reg32_custom("gdi32.dll", "AddFontResourceExW",      3, gdi32_AddFontResourceExW);
  reg32_custom("gdi32.dll", "RemoveFontResourceExW",   3, gdi32_RemoveFontResourceExW);
  reg32_custom("gdi32.dll", "RemoveFontMemResourceEx", 1, gdi32_RemoveFontMemResourceEx);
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
  reg32_custom("gdi32.dll", "GetOutlineTextMetricsW",  3, gdi32_GetOutlineTextMetricsW);
  reg32_custom("gdi32.dll", "GetFontData",             5, gdi32_GetFontData);
  reg32_custom("gdi32.dll", "EnumFontFamiliesExW",     5, gdi32_EnumFontFamiliesExW);
  reg32_custom("gdi32.dll", "EnumFontsW",              4, gdi32_EnumFontsW);
  reg32_custom("gdi32.dll", "BitBlt",                  9, gdi32_BitBlt);
  reg32_custom("gdi32.dll", "SetDIBitsToDevice",      12, gdi32_SetDIBitsToDevice);
  reg32_custom("gdi32.dll", "StretchDIBits",          13, gdi32_StretchDIBits);
}

} // namespace urn::win32
