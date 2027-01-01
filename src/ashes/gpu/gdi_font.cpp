#include "ashes/gpu/gdi_internal.hpp"
#include "redist/redist_manager.hpp"
#include "runtime/runtime.hpp"
#include "cpu/win32_thunk.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include FT_MULTIPLE_MASTERS_H
#include FT_SFNT_NAMES_H
#include FT_SYNTHESIS_H
#include FT_TRUETYPE_IDS_H
#include FT_TRUETYPE_TABLES_H

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <utility>

namespace urn::win32::gdi32_impl {

namespace {

struct GLYPHMETRICS32 {
  uint32_t gmBlackBoxX;
  uint32_t gmBlackBoxY;
  int32_t  gmptGlyphOriginX;
  int32_t  gmptGlyphOriginY;
  int16_t  gmCellIncX;
  int16_t  gmCellIncY;
};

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
  uint32_t otmsUnderscoreSize;
  int32_t otmsUnderscorePosition;
  uint32_t otmpFamilyName;
  uint32_t otmpFaceName;
  uint32_t otmpStyleName;
  uint32_t otmpFullName;
};
static_assert(sizeof(OUTLINETEXTMETRICW32) == 216);

struct MemFontEntry {
  uint32_t handle;
  std::string family_orig;
  std::string family_lower;
  std::vector<std::string> aliases_lower;
  int32_t weight = 400;
  std::vector<uint8_t> bytes;
};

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

FT_Library g_ft_lib = nullptr;
std::vector<MemFontEntry> g_mem_fonts;
std::vector<std::pair<std::string, std::string>> g_disk_fonts;

struct CachedFtFace {
  FT_Face face = nullptr;
  int32_t em_px = 16;
  bool synth_bold = false;
};
std::unordered_map<std::string, CachedFtFace> g_ft_face_cache;

void clear_ft_face_cache_locked() {
  for (auto& [k, v] : g_ft_face_cache) {
    if (v.face) FT_Done_Face(v.face);
  }
  g_ft_face_cache.clear();
}

void ensure_ft_init() {
  if (!g_ft_lib) FT_Init_FreeType(&g_ft_lib);
}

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

static std::string first_existing_file(std::initializer_list<const char*> paths) {
  namespace fs = std::filesystem;
  std::error_code ec;
  for (const char* p : paths) {
    if (p && fs::is_regular_file(p, ec)) return p;
  }
  return {};
}

static std::string first_cached_font(std::initializer_list<const char*> names) {
  namespace fs = std::filesystem;
  std::error_code ec;
  fs::path dir = urn::redist::default_fonts_dir();
  if (!fs::is_directory(dir, ec)) return {};
  for (const char* n : names) {
    if (!n) continue;
    fs::path p = dir / n;
    if (fs::is_regular_file(p, ec)) return p.string();
  }
  return {};
}

static bool contains_any(const std::string& s, std::initializer_list<const char*> needles) {
  for (const char* n : needles) {
    if (s.find(n) != std::string::npos) return true;
  }
  return false;
}

std::string find_host_font_file(const std::string& requested_lower, bool bold = false) {
  namespace fs = std::filesystem;
  std::error_code ec;
  fs::path win_fonts = Runtime::instance().vfs.to_host_path("C:\\Windows\\Fonts");
  auto search_dir_for_name = [&](const fs::path& dir) -> std::string {
    if (requested_lower.empty() || !fs::is_directory(dir, ec)) return {};
    std::string fallback_match;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
      if (!e.is_regular_file(ec)) continue;
      std::string fn = utf::ascii_lower(e.path().filename().string());
      if (fn.find(requested_lower) == std::string::npos) continue;
      const bool fn_bold = fn.find("bold") != std::string::npos || fn.find("bd.") != std::string::npos;
      if (fn_bold == bold) return e.path().string();
      if (fallback_match.empty()) fallback_match = e.path().string();
    }
    return fallback_match;
  };
  if (std::string m = search_dir_for_name(win_fonts); !m.empty()) return m;
  if (std::string m = search_dir_for_name(urn::redist::default_fonts_dir()); !m.empty()) return m;

  const bool is_cjk = contains_any(requested_lower, {
      "gothic", "meiryo", "mincho", "yu ", "hiragino", "msgothic", "mspgothic",
      "\xe3\x82\xb4\xe3\x82\xb7\xe3\x83\x83\xe3\x82\xaf", // ゴシック
      "\xe3\x83\xa1\xe3\x82\xa4\xe3\x83\xaa\xe3\x82\xaa", // メイリオ
      "\xe6\x98\x8e\xe6\x9c\x9d",                         // 明朝
      "\xe6\xb8\xb8",                                     // 游
  });
  const bool is_serif = contains_any(requested_lower, {
      "serif", "times", "georgia", "cambria", "garamond", "palatino", "mincho",
      "\xe6\x98\x8e\xe6\x9c\x9d", // 明朝
  });
  const bool is_mono = contains_any(requested_lower, {
      "courier", "consolas", "fixedsys", "terminal", "mono", "lucida console",
  });
  const bool is_latin_sans = !is_cjk && !is_serif && !is_mono && contains_any(requested_lower, {
      "verdana", "lucida", "arial", "tahoma", "segoe", "calibri", "helvetica",
      "trebuchet", "candara", "corbel", "impact", "comic", "sans", "roboto",
  });

  if (is_mono) {
    std::string p = bold
        ? first_cached_font({"Cousine-Bold.ttf", "DejaVuSansMono-Bold.ttf", "Cousine-Regular.ttf"})
        : first_cached_font({"Cousine-Regular.ttf", "DejaVuSansMono.ttf"});
    if (!p.empty()) return p;
    p = bold
        ? first_existing_file({
              "/usr/share/fonts/liberation/LiberationMono-Bold.ttf",
              "/usr/share/fonts/TTF/DejaVuSansMono-Bold.ttf",
              "/usr/share/fonts/dejavu/DejaVuSansMono-Bold.ttf",
              "/system/fonts/DroidSansMono.ttf",
          })
        : first_existing_file({
              "/usr/share/fonts/liberation/LiberationMono-Regular.ttf",
              "/usr/share/fonts/TTF/DejaVuSansMono.ttf",
              "/usr/share/fonts/dejavu/DejaVuSansMono.ttf",
              "/system/fonts/DroidSansMono.ttf",
          });
    if (!p.empty()) return p;
  }

  if (is_serif && !is_cjk) {
    std::string p = bold
        ? first_cached_font({"Tinos-Bold.ttf", "DejaVuSerif-Bold.ttf", "Tinos-Regular.ttf"})
        : first_cached_font({"Tinos-Regular.ttf", "DejaVuSerif.ttf"});
    if (!p.empty()) return p;
    p = bold
        ? first_existing_file({
              "/usr/share/fonts/liberation/LiberationSerif-Bold.ttf",
              "/usr/share/fonts/noto/NotoSerif-Bold.ttf",
              "/usr/share/fonts/TTF/DejaVuSerif-Bold.ttf",
              "/usr/share/fonts/noto-cjk/NotoSerifCJK-Bold.ttc",
              "/system/fonts/NotoSerif-Bold.ttf",
              "/system/fonts/NotoSerif-Regular.ttf",
          })
        : first_existing_file({
              "/usr/share/fonts/liberation/LiberationSerif-Regular.ttf",
              "/usr/share/fonts/noto/NotoSerif-Regular.ttf",
              "/usr/share/fonts/TTF/DejaVuSerif.ttf",
              "/usr/share/fonts/noto-cjk/NotoSerifCJK-Regular.ttc",
              "/system/fonts/NotoSerif-Regular.ttf",
              "/system/fonts/NotoSerifCJK-Regular.ttc",
          });
    if (!p.empty()) return p;
  }

  if (is_serif && is_cjk) {
    std::string p = bold
        ? first_existing_file({
              "/usr/share/fonts/noto-cjk/NotoSerifCJK-Bold.ttc",
              "/usr/share/fonts/opentype/noto/NotoSerifCJK-Bold.ttc",
              "/usr/share/fonts/noto-cjk/NotoSerifCJK-Regular.ttc",
              "/system/fonts/NotoSerifCJK-Regular.ttc",
          })
        : first_existing_file({
              "/usr/share/fonts/noto-cjk/NotoSerifCJK-Regular.ttc",
              "/usr/share/fonts/opentype/noto/NotoSerifCJK-Regular.ttc",
              "/system/fonts/NotoSerifCJK-Regular.ttc",
          });
    if (!p.empty()) return p;
  }

  if (is_latin_sans) {
    const bool is_wide_sans = contains_any(requested_lower, {"verdana", "tahoma", "lucida"});
    const bool is_calibri   = requested_lower.find("calibri") != std::string::npos;
    std::string p;
    if (is_calibri) {
      p = bold ? first_cached_font({"Carlito-Bold.ttf", "Carlito-Regular.ttf", "DejaVuSans-Bold.ttf"})
               : first_cached_font({"Carlito-Regular.ttf", "DejaVuSans.ttf"});
    } else if (is_wide_sans) {
      p = bold ? first_cached_font({"DejaVuSans-Bold.ttf", "DejaVuSans.ttf", "Arimo-VF.ttf"})
               : first_cached_font({"DejaVuSans.ttf", "Arimo-VF.ttf"});
    } else {
      p = bold ? first_cached_font({"Arimo-VF.ttf", "DejaVuSans-Bold.ttf"})
               : first_cached_font({"Arimo-VF.ttf", "DejaVuSans.ttf"});
    }
    if (!p.empty()) return p;
    p = bold
        ? first_existing_file({
              "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
              "/usr/share/fonts/dejavu/DejaVuSans-Bold.ttf",
              "/usr/share/fonts/liberation/LiberationSans-Bold.ttf",
              "/usr/share/fonts/noto/NotoSans-Bold.ttf",
              "/system/fonts/Roboto-Bold.ttf",
              is_wide_sans ? "/system/fonts/RobotoFlex-Regular.ttf" : "/system/fonts/Roboto-Regular.ttf",
              "/system/fonts/Roboto-Regular.ttf",
              "/system/fonts/RobotoStatic-Regular.ttf",
          })
        : first_existing_file({
              "/usr/share/fonts/TTF/DejaVuSans.ttf",
              "/usr/share/fonts/dejavu/DejaVuSans.ttf",
              "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
              "/usr/share/fonts/noto/NotoSans-Regular.ttf",
              is_wide_sans ? "/system/fonts/RobotoFlex-Regular.ttf" : "/system/fonts/Roboto-Regular.ttf",
              "/system/fonts/Roboto-Regular.ttf",
              "/system/fonts/RobotoStatic-Regular.ttf",
          });
    if (!p.empty()) return p;
  }

  if (bold) {
    std::string p = first_existing_file({
        "/usr/share/fonts/noto-cjk/NotoSansCJK-Bold.ttc",
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Bold.ttc",
    });
    if (!p.empty()) return p;
  }

  return first_existing_file({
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
  });
}

// Configure Variable Font axes (wght / wdth) when available (e.g. Android Roboto-Regular / RobotoFlex).
// Returns true if synthetic bold (FT_GlyphSlot_Embolden) is still needed (static Regular face with lfWeight >= 600).
static bool configure_ft_face_weight(FT_Face face, int32_t weight, const std::string& req_low) {
  if (!face) return false;
  const int32_t req_wt = (weight > 0) ? weight : 400;
  bool applied_var_wght = false;

  if (g_ft_lib && FT_HAS_MULTIPLE_MASTERS(face)) {
    FT_MM_Var* mm = nullptr;
    if (FT_Get_MM_Var(face, &mm) == 0 && mm) {
      std::vector<FT_Fixed> coords(mm->num_axis);
      bool changed = false;
      const bool is_verdana = req_low.find("verdana") != std::string::npos;
      const bool is_tahoma  = !is_verdana && contains_any(req_low, {"tahoma", "lucida"});
      for (FT_UInt i = 0; i < mm->num_axis; ++i) {
        coords[i] = mm->axis[i].def;
        const FT_ULong tag = mm->axis[i].tag;
        if (tag == FT_MAKE_TAG('w', 'g', 'h', 't')) {
          FT_Fixed want = static_cast<FT_Fixed>(std::clamp(req_wt, 100, 900)) << 16;
          coords[i] = std::clamp(want, mm->axis[i].minimum, mm->axis[i].maximum);
          applied_var_wght = true;
          changed = true;
        } else if (tag == FT_MAKE_TAG('w', 'd', 't', 'h') && (is_verdana || is_tahoma)) {
          FT_Fixed want = static_cast<FT_Fixed>(is_verdana ? 140 : 115) << 16;
          coords[i] = std::clamp(want, mm->axis[i].minimum, mm->axis[i].maximum);
          changed = true;
        } else if (tag == FT_MAKE_TAG('Y', 'T', 'L', 'C') && (is_verdana || is_tahoma)) {
          FT_Fixed want = static_cast<FT_Fixed>(is_verdana ? 548 : 535) << 16;
          coords[i] = std::clamp(want, mm->axis[i].minimum, mm->axis[i].maximum);
          changed = true;
        } else if (tag == FT_MAKE_TAG('Y', 'T', 'U', 'C') && is_verdana) {
          FT_Fixed want = static_cast<FT_Fixed>(730) << 16;
          coords[i] = std::clamp(want, mm->axis[i].minimum, mm->axis[i].maximum);
          changed = true;
        }
      }
      if (changed) {
        FT_Set_Var_Design_Coordinates(face, mm->num_axis, coords.data());
      }
      FT_Done_MM_Var(g_ft_lib, mm);
    }
  }

  if (req_wt >= 600 && !applied_var_wght && !(face->style_flags & FT_STYLE_FLAG_BOLD)) {
    return true;
  }
  return false;
}

static FT_Face get_cjk_fallback_face_locked(int32_t em_px, bool bold, bool* out_synth_bold = nullptr) {
  ensure_ft_init();
  if (!g_ft_lib) return nullptr;
  static FT_Face s_cjk_reg = nullptr;
  static FT_Face s_cjk_bold = nullptr;
  static bool s_cjk_bold_synth = false;
  FT_Face& slot = bold ? s_cjk_bold : s_cjk_reg;
  if (!slot) {
    std::string p = find_host_font_file("ms gothic", bold);
    if (!p.empty() && FT_New_Face(g_ft_lib, p.c_str(), 0, &slot) == 0 && bold) {
      s_cjk_bold_synth = configure_ft_face_weight(slot, 700, "ms gothic");
    }
  }
  if (slot) {
    FT_UInt sz = static_cast<FT_UInt>(std::max(1, em_px));
    if (!slot->size || slot->size->metrics.y_ppem != sz) {
      FT_Set_Pixel_Sizes(slot, 0, sz);
    }
  }
  if (out_synth_bold) *out_synth_bold = bold && s_cjk_bold_synth;
  return slot;
}

GdiFont* get_dc_font_locked(uint32_t hdc) {
  if (auto* dc = find_gdi_dc_locked(hdc); dc && dc->selected_font) {
    if (auto* o = find_gdi_obj_locked(dc->selected_font); o && o->kind == GdiObjKind::Font) {
      return &o->font;
    }
  }
  return nullptr;
}

FT_Face get_dc_ft_face_locked(uint32_t hdc) {
  if (GdiFont* gf = get_dc_font_locked(hdc); gf && gf->ft_face) return gf->ft_face;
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

  double typo_asc = (os2 && os2->sTypoAscender) ? static_cast<double>(os2->sTypoAscender) : static_cast<double>(face->ascender);
  double typo_dsc = (os2 && os2->sTypoDescender) ? static_cast<double>(os2->sTypoDescender) : static_cast<double>(face->descender);
  double typo_gap = os2 ? static_cast<double>(os2->sTypoLineGap) : 0.0;

  double win_asc = (os2 && (os2->usWinAscent || os2->usWinDescent))
      ? static_cast<double>(os2->usWinAscent) : static_cast<double>(face->ascender);
  double win_dsc = (os2 && (os2->usWinAscent || os2->usWinDescent))
      ? static_cast<double>(os2->usWinDescent) : static_cast<double>(-face->descender);
  // Pan-Unicode / variable fallback fonts (e.g. NotoSansCJK, Android Roboto-Regular, RobotoFlex)
  // inflate usWinAscent+usWinDescent (and sometimes sTypoAscender) to ~1.32..1.50*UPEM, shrinking
  // positive lfHeight (cell-height) GDI fonts compared to Windows Arial/Verdana/DejaVuSans (~1.15..1.21*UPEM).
  // Proportionally scale the cell height back to 1.17*UPEM so offline system fonts match Linux/Windows.
  if (win_asc + win_dsc > upem * 1.28) {
    const double ratio = (upem * 1.17) / (win_asc + win_dsc);
    win_asc *= ratio;
    win_dsc *= ratio;
  }
  if (win_asc + win_dsc <= 0.0) { win_asc = upem * 0.85; win_dsc = upem * 0.15; }

  int32_t lf = raw_lf_height ? raw_lf_height : -16;
  double scale = 1.0;
  if (lf < 0) {
    m.em_px = std::max(1, -lf);
    scale = static_cast<double>(m.em_px) / upem;
    m.tm_ascent = std::max(1, static_cast<int32_t>(std::lround(win_asc * scale)));
    m.tm_descent = std::max(1, static_cast<int32_t>(std::lround(win_dsc * scale)));
    m.tm_height = m.tm_ascent + m.tm_descent;
    m.tm_internal_leading = std::max(0, m.tm_height - m.em_px);
  } else {
    m.tm_height = std::max(2, lf);
    m.em_px = std::max(1, static_cast<int32_t>(std::lround(static_cast<double>(m.tm_height) * upem / (win_asc + win_dsc))));
    scale = static_cast<double>(m.em_px) / upem;
    m.tm_ascent = std::max(1, static_cast<int32_t>(std::lround(win_asc * static_cast<double>(m.tm_height) / (win_asc + win_dsc))));
    m.tm_descent = std::max(1, m.tm_height - m.tm_ascent);
    m.tm_internal_leading = std::max(0, m.tm_height - m.em_px);
  }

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

static bool font_trace_enabled() {
  static int v = []() {
    const char* e = std::getenv("URN_FONT_TRACE");
    return (e && *e && *e != '0') ? 1 : 0;
  }();
  return v != 0;
}

uint32_t gdi32_CreateFontIndirectW(const uint32_t* a, cpu::Guest32Regs*) {
  const auto* lf = static_cast<const LOGFONTW32*>(p32(a[0]));
  if (!lf) return 0;
  std::lock_guard<std::mutex> lock(gdi_mutex());
  ensure_ft_init();

  auto* obj = new GdiObj{};
  obj->kind = GdiObjKind::Font;
  obj->font.raw_lf_height = lf->lfHeight ? lf->lfHeight : -16;
  obj->font.height = std::max(6, std::abs(obj->font.raw_lf_height));
  obj->font.weight = lf->lfWeight ? lf->lfWeight : 400;
  obj->font.italic = (lf->lfItalic != 0);
  obj->font.face_name = utf::wstr_to_utf8(lf->lfFaceName);

  if (g_ft_lib) {
    std::string req_low = utf::ascii_lower(obj->font.face_name);
    // Fast path: reuse ref-counted FT_Face from RAM cache (avoids 5-15ms disk stat + FT_New_Face re-parse!)
    std::string cache_key = req_low + "|" + std::to_string(obj->font.weight) + "|" + std::to_string(obj->font.raw_lf_height);
    if (auto it = g_ft_face_cache.find(cache_key); it != g_ft_face_cache.end() && it->second.face) {
      FT_Reference_Face(it->second.face);
      obj->font.ft_face    = it->second.face;
      obj->font.height     = it->second.em_px;
      obj->font.synth_bold = it->second.synth_bold;
      return alloc_gdi_obj(obj);
    }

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
    if (!obj->font.ft_face) {
      for (const auto& [fam, fpath] : g_disk_fonts) {
        if (!req_low.empty() && !fam.empty() &&
            (fam == req_low || fam.find(req_low) != std::string::npos || req_low.find(fam) != std::string::npos)) {
          if (FT_New_Face(g_ft_lib, fpath.c_str(), 0, &obj->font.ft_face) == 0) break;
        }
      }
    }
    if (!obj->font.ft_face) {
      std::string path = find_host_font_file(req_low, obj->font.weight >= 600);
      if (!path.empty()) FT_New_Face(g_ft_lib, path.c_str(), 0, &obj->font.ft_face);
    }
    if (obj->font.ft_face) {
      obj->font.synth_bold = configure_ft_face_weight(obj->font.ft_face, obj->font.weight, req_low);
      auto wm = compute_win_font_metrics(obj->font.ft_face, obj->font.raw_lf_height);
      obj->font.height = wm.em_px;
      FT_Set_Pixel_Sizes(obj->font.ft_face, 0, static_cast<FT_UInt>(wm.em_px));
      if (font_trace_enabled()) {
        URN_INFO("font", "CreateFont face='%s' -> '%s' raw_h=%d w=%d wt=%d it=%d cs=%u sb=%d | em=%d tmH=%d asc=%d dsc=%d",
                 obj->font.face_name.c_str(),
                 obj->font.ft_face->family_name ? obj->font.ft_face->family_name : "?",
                 obj->font.raw_lf_height, lf->lfWidth, obj->font.weight, obj->font.italic ? 1 : 0,
                 static_cast<unsigned>(lf->lfCharSet), obj->font.synth_bold ? 1 : 0,
                 wm.em_px, wm.tm_height, wm.tm_ascent, wm.tm_descent);
      }
      if (g_ft_face_cache.size() < 256) {
        FT_Reference_Face(obj->font.ft_face);
        g_ft_face_cache.emplace(std::move(cache_key), CachedFtFace{obj->font.ft_face, wm.em_px, obj->font.synth_bold});
      }
    }
  }
  return alloc_gdi_obj(obj);
}

uint32_t gdi32_GetTextMetricsW(const uint32_t* a, cpu::Guest32Regs*) {
  auto* tm = static_cast<TEXTMETRICW32*>(p32(a[1]));
  if (!tm) return 0;
  std::memset(tm, 0, sizeof(*tm));
  std::lock_guard<std::mutex> lock(gdi_mutex());
  GdiFont* gf = get_dc_font_locked(a[0]);
  FT_Face face = get_dc_ft_face_locked(a[0]);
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
  tm->tmPitchAndFamily = 0x04;
  tm->tmCharSet = 128;
  return 1;
}

uint32_t gdi32_GetTextExtentPoint32W(const uint32_t* a, cpu::Guest32Regs*) {
  auto* sz = static_cast<int32_t*>(p32(a[3]));
  if (!sz) return 0;
  const auto* str = static_cast<LPCWSTR>(p32(a[1]));
  int32_t count = static_cast<int32_t>(a[2]);
  std::lock_guard<std::mutex> lock(gdi_mutex());
  GdiFont* gf = get_dc_font_locked(a[0]);
  FT_Face face = get_dc_ft_face_locked(a[0]);
  int32_t total_w = 0;
  auto wm = compute_win_font_metrics(face, gf ? gf->raw_lf_height : -16);
  int32_t line_h = std::max<int32_t>(8, wm.tm_height);
  if (face && str && count > 0) {
    const bool bold = gf && gf->weight >= 600;
    const bool primary_synth = gf && gf->synth_bold;
    const bool has_kern = FT_HAS_KERNING(face) != 0;
    FT_UInt prev_gid = 0;
    for (int32_t i = 0; i < count; ++i) {
      uint32_t cp = str[i];
      FT_Face use_face = face;
      bool use_synth = primary_synth;
      FT_UInt gid = FT_Get_Char_Index(face, cp);
      if (gid == 0 && cp >= 0x80u) {
        bool fb_synth = false;
        if (FT_Face fb = get_cjk_fallback_face_locked(wm.em_px, bold, &fb_synth)) {
          FT_UInt fb_gid = FT_Get_Char_Index(fb, cp);
          if (fb_gid != 0) { use_face = fb; gid = fb_gid; use_synth = fb_synth; }
        }
      }
      if (use_face == face && has_kern && prev_gid && gid) {
        FT_Vector delta{};
        if (FT_Get_Kerning(face, prev_gid, gid, FT_KERNING_DEFAULT, &delta) == 0) {
          total_w += static_cast<int32_t>((delta.x + 32) >> 6);
        }
      }
      int32_t adv = line_h / 2;
      const FT_Int32 load_fl = use_synth ? FT_LOAD_DEFAULT : FT_LOAD_ADVANCE_ONLY;
      bool loaded = gid ? (FT_Load_Glyph(use_face, gid, load_fl) == 0)
                        : (FT_Load_Char(use_face, cp, load_fl) == 0);
      if (loaded) {
        if (use_synth) FT_GlyphSlot_Embolden(use_face->glyph);
        adv = static_cast<int32_t>((use_face->glyph->advance.x + 32) >> 6);
      }
      total_w += adv;
      prev_gid = (use_face == face) ? gid : 0;
    }
  }
  sz[0] = total_w;
  sz[1] = line_h;
  return 1;
}

uint32_t gdi32_AddFontResourceExW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* ws = static_cast<LPCWSTR>(p32(a[0]));
  std::string wp = utf::wstr_to_utf8(ws);
  auto hp = Runtime::instance().vfs.to_host_path(wp);
  std::error_code ec;
  if (!std::filesystem::is_regular_file(hp, ec)) return 0;
  std::lock_guard<std::mutex> lock(gdi_mutex());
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
  clear_ft_face_cache_locked();
  URN_INFO("gdi32", "AddFontResourceExW registered '%s' (family='%s')", hp.filename().string().c_str(), fam.c_str());
  return 1;
}

uint32_t gdi32_RemoveFontResourceExW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* ws = static_cast<LPCWSTR>(p32(a[0]));
  std::string wp = utf::wstr_to_utf8(ws);
  auto hp = Runtime::instance().vfs.to_host_path(wp).string();
  std::lock_guard<std::mutex> lock(gdi_mutex());
  std::erase_if(g_disk_fonts, [&](const auto& p) { return p.second == hp; });
  clear_ft_face_cache_locked();
  return 1;
}

uint32_t gdi32_GetOutlineTextMetricsW(const uint32_t* a, cpu::Guest32Regs*) {
  constexpr uint32_t kOtmSize = sizeof(OUTLINETEXTMETRICW32);
  if (!a[2] || a[1] == 0) return kOtmSize;
  OUTLINETEXTMETRICW32 otm{};
  otm.otmSize = kOtmSize;
  {
    std::lock_guard<std::mutex> lock(gdi_mutex());
    GdiFont* gf = get_dc_font_locked(a[0]);
    FT_Face face = get_dc_ft_face_locked(a[0]);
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
    std::lock_guard<std::mutex> lock(gdi_mutex());
    for (const auto& mf : g_mem_fonts) {
      if (!mf.family_lower.empty()) names.emplace_back(utf::utf8_to_utf16(mf.family_orig), mf.weight);
    }
    for (const auto& [fam, fpath] : g_disk_fonts) {
      if (!fam.empty()) names.emplace_back(utf::utf8_to_utf16(fam), 400);
    }
  }
  static const struct { const char16_t* name; bool fixed; } kDefaults[] = {
    {u"ＭＳ ゴシック", true},  {u"ＭＳ Ｐゴシック", false},
    {u"ＭＳ 明朝",     true},  {u"ＭＳ Ｐ明朝",     false},
    {u"メイリオ",      false}, {u"游ゴシック",      false},
    {u"MS Gothic",     true},  {u"MS PGothic",      false},
    {u"MS Mincho",     true},  {u"MS PMincho",      false},
    {u"VL Gothic",     true},  {u"VL PGothic",      false},
    {u"Meiryo",        false}, {u"Yu Gothic",       false},
    {u"Arial",         false}, {u"Segoe UI",        false},
    {u"Tahoma",        false}, {u"Verdana",         false},
    {u"Times New Roman", false},
  };
  std::vector<std::tuple<std::u16string, int32_t, bool>> entries;
  for (const auto& [nm, w] : names) entries.emplace_back(nm, w, false);
  for (const auto& d : kDefaults)   entries.emplace_back(d.name, 400, d.fixed);

  auto* elf = static_cast<uint8_t*>(low32_calloc(1, 348));
  auto* ntm = static_cast<uint8_t*>(low32_calloc(1, 100));
  for (const auto& [nm, w, fixed] : entries) {
    if (!filter_low.empty()) {
      std::string nl = utf::ascii_lower(utf::utf16_to_utf8(nm));
      if (nl != filter_low && nl.find(filter_low) == std::string::npos && filter_low.find(nl) == std::string::npos) {
        continue;
      }
    }
    std::memset(elf, 0, 348);
    std::memset(ntm, 0, 100);
    auto* lf = reinterpret_cast<LOGFONTW32*>(elf);
    lf->lfHeight = 16;
    lf->lfWidth  = 8;
    lf->lfWeight = w;
    lf->lfCharSet = 128; // SHIFTJIS_CHARSET
    lf->lfOutPrecision = 3;
    lf->lfClipPrecision = 2;
    lf->lfQuality = 1;
    lf->lfPitchAndFamily = fixed ? 0x31u /*FIXED_PITCH|FF_MODERN*/ : 0x32u /*VARIABLE_PITCH|FF_MODERN*/;
    size_t len = std::min<size_t>(31, nm.size());
    std::memcpy(lf->lfFaceName, nm.data(), len * 2);
    std::memcpy(elf + sizeof(LOGFONTW32), nm.data(), len * 2);
    static const char16_t kRegW[] = u"Regular";
    static const char16_t kJpW[]  = u"Japanese";
    std::memcpy(elf + 220, kRegW, sizeof(kRegW));
    std::memcpy(elf + 284, kJpW,  sizeof(kJpW));
    auto* tm = reinterpret_cast<TEXTMETRICW32*>(ntm);
    tm->tmHeight = 16; tm->tmAscent = 13; tm->tmDescent = 3;
    tm->tmAveCharWidth = 8; tm->tmMaxCharWidth = 16; tm->tmWeight = w;
    tm->tmDigitizedAspectX = 96; tm->tmDigitizedAspectY = 96;
    tm->tmFirstChar = 32; tm->tmLastChar = 0xFFFD; tm->tmDefaultChar = '?'; tm->tmBreakChar = ' ';
    tm->tmPitchAndFamily = fixed ? 0x06u /*TMPF_TRUETYPE|TMPF_VECTOR*/ : 0x07u /*+VARIABLE*/;
    tm->tmCharSet = 128;
    uint32_t ntm_extra[4] = {0x40u /*NTM_REGULAR*/, 2048u, 2048u, 1024u};
    std::memcpy(ntm + 60, ntm_extra, sizeof(ntm_extra));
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

uint32_t gdi32_GetOutlineTextMetricsA(const uint32_t* a, cpu::Guest32Regs*) {
  constexpr uint32_t kOtmASize = 212;
  if (!a[2] || a[1] == 0) return kOtmASize;
  uint8_t otmw[216]{};
  void* tmp = low32_calloc(1, 216);
  if (!tmp) return 0;
  uint32_t wa[3] = {a[0], 216, to32(tmp)};
  if (!gdi32_GetOutlineTextMetricsW(wa, nullptr)) { low32_free(tmp); return 0; }
  std::memcpy(otmw, tmp, 216);
  low32_free(tmp);

  uint8_t otma[kOtmASize]{};
  uint32_t sz_field = kOtmASize;
  std::memcpy(otma + 0,  &sz_field, 4);
  std::memcpy(otma + 4,  otmw + 4,  44); // 11 int32_t TEXTMETRIC fields
  otma[48] = 32; otma[49] = 255; otma[50] = '?'; otma[51] = ' ';
  std::memcpy(otma + 52, otmw + 56, 8);  // tmItalic..tmCharSet + pad + otmFiller
  std::memcpy(otma + 60, otmw + 64, 152);
  uint32_t out_n = std::min<uint32_t>(a[1], kOtmASize);
  std::memcpy(p32(a[2]), otma, out_n);
  return out_n;
}

uint32_t gdi32_EnumFontFamiliesExA(const uint32_t* a, cpu::Guest32Regs*) {
  // INT EnumFontFamiliesExA(HDC, LPLOGFONTA, FONTENUMPROCA, LPARAM, DWORD)
  uint32_t lpLogfont = a[1], cb32 = a[2], lparam = a[3];
  if (!cb32) return 1;
  std::string filter_low;
  if (lpLogfont) {
    const char* req_face = reinterpret_cast<const char*>(p32(lpLogfont)) + 28;
    if (*req_face) filter_low = utf::ascii_lower(utf::ansi_to_utf8(req_face));
  }
  static const struct { const char* name; bool fixed; } kFaces[] = {
    {"\x82\x6c\x82\x72 \x83\x53\x83\x56\x83\x62\x83\x4e", true},             // ＭＳ ゴシック (CP932)
    {"\x82\x6c\x82\x72 \x82\x6f\x83\x53\x83\x56\x83\x62\x83\x4e", false},    // ＭＳ Ｐゴシック (CP932)
    {"\x82\x6c\x82\x72 \x96\xbe\x92\xa9", true},                             // ＭＳ 明朝 (CP932)
    {"\x82\x6c\x82\x72 \x82\x6f\x96\xbe\x92\xa9", false},                    // ＭＳ Ｐ明朝 (CP932)
    {"\x83\x81\x83\x43\x83\x8a\x83\x49", false},                             // メイリオ (CP932)
    {"MS Gothic",  true},  {"MS PGothic", false},
    {"MS Mincho",  true},  {"MS PMincho", false},
    {"VL Gothic",  true},  {"Meiryo",     false},
    {"Yu Gothic",  false}, {"Arial",      false},
    {"Segoe UI",   false}, {"Tahoma",     false},
  };
  auto* elfa = static_cast<uint8_t*>(low32_calloc(1, 188)); // ENUMLOGFONTEXA
  auto* ntma = static_cast<uint8_t*>(low32_calloc(1, 76));  // NEWTEXTMETRICA
  for (const auto& f : kFaces) {
    std::string nl = utf::ascii_lower(utf::ansi_to_utf8(f.name));
    if (!filter_low.empty() && nl != filter_low && nl.find(filter_low) == std::string::npos) continue;
    std::memset(elfa, 0, 188);
    std::memset(ntma, 0, 76);
    int32_t h = 16, wd = 8, wt = 400;
    std::memcpy(elfa + 0,  &h,  4);
    std::memcpy(elfa + 4,  &wd, 4);
    std::memcpy(elfa + 16, &wt, 4);
    elfa[23] = 128; // SHIFTJIS_CHARSET
    elfa[24] = 3;   // OUT_STROKE_PRECIS
    elfa[25] = 2;   // CLIP_STROKE_PRECIS
    elfa[26] = 1;   // DRAFT_QUALITY
    elfa[27] = f.fixed ? 0x31u /*FIXED_PITCH|FF_MODERN*/ : 0x32u /*VARIABLE_PITCH|FF_MODERN*/;
    std::strncpy(reinterpret_cast<char*>(elfa + 28),  f.name, 31);
    std::strncpy(reinterpret_cast<char*>(elfa + 60),  f.name, 63);
    std::strncpy(reinterpret_cast<char*>(elfa + 124), "Regular", 31);
    std::strncpy(reinterpret_cast<char*>(elfa + 156), "Japanese", 31);
    // Populate NEWTEXTMETRICA (exact Win32 i686 layout: 11 LONGs + 9 BYTEs + pad + 4 DWORDs)
    int32_t tml[11] = {16, 13, 3, 0, 0, 8, 16, 400, 0, 96, 96};
    std::memcpy(ntma + 0, tml, sizeof(tml));
    ntma[44] = 32;  // tmFirstChar
    ntma[45] = 255; // tmLastChar
    ntma[46] = '?'; // tmDefaultChar
    ntma[47] = ' '; // tmBreakChar
    ntma[51] = f.fixed ? 0x06u /*TMPF_TRUETYPE|TMPF_VECTOR*/ : 0x07u /*+VARIABLE*/;
    ntma[52] = 128; // SHIFTJIS_CHARSET
    uint32_t ntm_extra[4] = {0x40u /*NTM_REGULAR*/, 2048u, 2048u, 1024u};
    std::memcpy(ntma + 56, ntm_extra, sizeof(ntm_extra));
    uint32_t cb_args[4] = {to32(elfa), to32(ntma), 4 /*TRUETYPE_FONTTYPE*/, lparam};
    if (cpu::call_guest32(cb32, cb_args, 4) == 0) break;
  }
  low32_free(elfa);
  low32_free(ntma);
  return 1;
}

uint32_t gdi32_EnumFontsA(const uint32_t* a, cpu::Guest32Regs*) {
  // INT EnumFontsA(HDC, LPCSTR lpFaceName, FONTENUMPROCA, LPARAM)
  uint32_t lf_va = 0;
  if (a[1]) {
    auto* lfa = static_cast<char*>(low32_calloc(1, 60));
    std::strncpy(lfa + 28, static_cast<const char*>(p32(a[1])), 31);
    lf_va = to32(lfa);
  }
  uint32_t ex[5] = {a[0], lf_va, a[2], a[3], 0};
  uint32_t r = gdi32_EnumFontFamiliesExA(ex, nullptr);
  if (lf_va) low32_free(p32(lf_va));
  return r;
}

inline void gdi_blend_pixel(uint8_t* drow, int32_t dx, uint16_t bpp,
                            uint8_t tr, uint8_t tg, uint8_t tb, uint8_t a) {
  if (bpp == 32) {
    uint8_t* px = drow + dx * 4;
    px[0] = static_cast<uint8_t>((px[0] * (255u - a) + tb * a) / 255u);
    px[1] = static_cast<uint8_t>((px[1] * (255u - a) + tg * a) / 255u);
    px[2] = static_cast<uint8_t>((px[2] * (255u - a) + tr * a) / 255u);
    px[3] = 0xFFu;
  } else if (bpp == 24) {
    uint8_t* px = drow + dx * 3;
    px[0] = static_cast<uint8_t>((px[0] * (255u - a) + tb * a) / 255u);
    px[1] = static_cast<uint8_t>((px[1] * (255u - a) + tg * a) / 255u);
    px[2] = static_cast<uint8_t>((px[2] * (255u - a) + tr * a) / 255u);
  } else if (bpp == 16) {
    uint16_t cur = 0;
    std::memcpy(&cur, drow + dx * 2, 2);
    uint8_t dr = static_cast<uint8_t>(((cur >> 11) & 0x1Fu) * 255u / 31u);
    uint8_t dg = static_cast<uint8_t>(((cur >> 5)  & 0x3Fu) * 255u / 63u);
    uint8_t db = static_cast<uint8_t>(( cur        & 0x1Fu) * 255u / 31u);
    uint8_t nr = static_cast<uint8_t>((dr * (255u - a) + tr * a) / 255u);
    uint8_t ng = static_cast<uint8_t>((dg * (255u - a) + tg * a) / 255u);
    uint8_t nb = static_cast<uint8_t>((db * (255u - a) + tb * a) / 255u);
    uint16_t out = static_cast<uint16_t>(((nr >> 3) << 11) | ((ng >> 2) << 5) | (nb >> 3));
    std::memcpy(drow + dx * 2, &out, 2);
  } else if (bpp == 8) {
    uint8_t lum = static_cast<uint8_t>((tr * 77u + tg * 150u + tb * 29u) >> 8);
    drow[dx] = static_cast<uint8_t>((drow[dx] * (255u - a) + lum * a) / 255u);
  }
}

void draw_w16_on_dc_locked(uint32_t hdc, int32_t x, int32_t y, const char16_t* str, int32_t count) {
  if (!str || count <= 0) return;
  auto* dc = find_gdi_dc_locked(hdc);
  if (!dc || !dc->selected_bmp) return;
  auto* bo = find_gdi_obj_locked(dc->selected_bmp);
  if (!bo || bo->kind != GdiObjKind::Bitmap || !bo->bmp.bits) return;
  if (bo->bmp.bpp != 32 && bo->bmp.bpp != 24 && bo->bmp.bpp != 16 && bo->bmp.bpp != 8) return;
  FT_Face face = get_dc_ft_face_locked(hdc);
  if (!face) return;

  GdiFont* gf = nullptr;
  if (auto* fo = find_gdi_obj_locked(dc->selected_font); fo && fo->kind == GdiObjKind::Font) gf = &fo->font;
  WinFontMetrics wm = compute_win_font_metrics(face, gf ? gf->raw_lf_height : -16);
  int32_t baseline_y = y + wm.tm_ascent;
  int32_t pen_x = x;

  uint8_t tr = static_cast<uint8_t>(dc->text_color & 0xFFu);
  uint8_t tg = static_cast<uint8_t>((dc->text_color >> 8) & 0xFFu);
  uint8_t tb = static_cast<uint8_t>((dc->text_color >> 16) & 0xFFu);

  if (font_trace_enabled()) {
    static int s_to_cnt = 0;
    if (++s_to_cnt <= 40) {
      std::string u8 = utf::utf16_to_utf8(std::u16string_view(str, static_cast<size_t>(count)));
      URN_INFO("font", "TextOutW(x=%d,y=%d,cnt=%d) dib=%dx%d@%dbpp(bu=%d) raw_h=%d em=%d tmH=%d asc=%d dsc=%d '%s'",
               x, y, count, bo->bmp.width, bo->bmp.height, bo->bmp.bpp, bo->bmp.bottom_up ? 1 : 0,
               gf ? gf->raw_lf_height : 0, wm.em_px, wm.tm_height, wm.tm_ascent, wm.tm_descent, u8.c_str());
    }
  }
  const bool bold = gf && gf->weight >= 600;
  const bool primary_synth = gf && gf->synth_bold;
  const bool has_kern = FT_HAS_KERNING(face) != 0;
  FT_UInt prev_gid = 0;

  for (int32_t i = 0; i < count; ++i) {
    uint32_t cp = str[i];
    FT_Face use_face = face;
    bool use_synth = primary_synth;
    FT_UInt gid = FT_Get_Char_Index(face, cp);
    if (gid == 0 && cp >= 0x80u) {
      bool fb_synth = false;
      if (FT_Face fb = get_cjk_fallback_face_locked(wm.em_px, bold, &fb_synth)) {
        FT_UInt fb_gid = FT_Get_Char_Index(fb, cp);
        if (fb_gid != 0) { use_face = fb; gid = fb_gid; use_synth = fb_synth; }
      }
    }
    if (use_face == face && has_kern && prev_gid && gid) {
      FT_Vector delta{};
      if (FT_Get_Kerning(face, prev_gid, gid, FT_KERNING_DEFAULT, &delta) == 0) {
        pen_x += static_cast<int32_t>((delta.x + 32) >> 6);
      }
    }
    const FT_Int32 load_fl = use_synth ? FT_LOAD_DEFAULT : FT_LOAD_RENDER;
    if (gid ? (FT_Load_Glyph(use_face, gid, load_fl) != 0)
            : (FT_Load_Char(use_face, cp, load_fl) != 0)) {
      prev_gid = 0;
      continue;
    }
    if (use_synth) {
      FT_GlyphSlot_Embolden(use_face->glyph);
      if (FT_Render_Glyph(use_face->glyph, FT_RENDER_MODE_NORMAL) != 0) {
        prev_gid = 0;
        continue;
      }
    }
    FT_GlyphSlot g = use_face->glyph;
    int32_t adv = static_cast<int32_t>((g->advance.x + 32) >> 6);
    if (dc->bk_mode == 2 /*OPAQUE*/ && adv > 0) {
      uint8_t br = static_cast<uint8_t>(dc->bk_color & 0xFFu);
      uint8_t bg = static_cast<uint8_t>((dc->bk_color >> 8) & 0xFFu);
      uint8_t bb = static_cast<uint8_t>((dc->bk_color >> 16) & 0xFFu);
      int32_t bx0 = std::clamp(pen_x, 0, bo->bmp.width);
      int32_t bx1 = std::clamp(pen_x + adv, 0, bo->bmp.width);
      int32_t by0 = std::clamp(y, 0, bo->bmp.height);
      int32_t by1 = std::clamp(y + wm.tm_height, 0, bo->bmp.height);
      for (int32_t dy = by0; dy < by1; ++dy) {
        int32_t row_idx = bo->bmp.bottom_up ? (bo->bmp.height - 1 - dy) : dy;
        uint8_t* drow = bo->bmp.bits + row_idx * bo->bmp.stride;
        for (int32_t dx = bx0; dx < bx1; ++dx) gdi_blend_pixel(drow, dx, bo->bmp.bpp, br, bg, bb, 255u);
      }
    }
    int32_t gx0 = pen_x + g->bitmap_left;
    int32_t gy0 = baseline_y - g->bitmap_top;
    for (uint32_t ry = 0; ry < g->bitmap.rows; ++ry) {
      int32_t dy = gy0 + static_cast<int32_t>(ry);
      if (dy < 0 || dy >= bo->bmp.height) continue;
      int32_t row_idx = bo->bmp.bottom_up ? (bo->bmp.height - 1 - dy) : dy;
      uint8_t* drow = bo->bmp.bits + row_idx * bo->bmp.stride;
      const uint8_t* srow = g->bitmap.buffer + ry * g->bitmap.pitch;
      for (uint32_t rx = 0; rx < g->bitmap.width; ++rx) {
        int32_t dx = gx0 + static_cast<int32_t>(rx);
        if (dx < 0 || dx >= bo->bmp.width) continue;
        uint8_t a = (g->bitmap.pixel_mode == FT_PIXEL_MODE_MONO)
            ? ((srow[rx >> 3] & (0x80u >> (rx & 7u))) ? 255u : 0u)
            : srow[rx];
        if (!a) continue;
        gdi_blend_pixel(drow, dx, bo->bmp.bpp, tr, tg, tb, a);
      }
    }
    pen_x += adv;
    prev_gid = (use_face == face) ? gid : 0;
  }
}

} // namespace

uint32_t gdi32_create_font_indirect_w_impl(const LOGFONTW32* lf) {
  if (!lf) return 0;
  void* tmp = low32_malloc(sizeof(LOGFONTW32));
  if (!tmp) return 0;
  std::memcpy(tmp, lf, sizeof(LOGFONTW32));
  uint32_t a[1] = {to32(tmp)};
  uint32_t h = gdi32_CreateFontIndirectW(a, nullptr);
  low32_free(tmp);
  return h;
}
uint32_t gdi32_get_text_metrics_w_impl(uint32_t hdc, TEXTMETRICW32* tm) {
  if (!tm) return 0;
  void* tmp = low32_calloc(1, sizeof(TEXTMETRICW32));
  if (!tmp) return 0;
  uint32_t a[2] = {hdc, to32(tmp)};
  uint32_t r = gdi32_GetTextMetricsW(a, nullptr);
  if (r) std::memcpy(tm, tmp, sizeof(TEXTMETRICW32));
  low32_free(tmp);
  return r;
}
uint32_t gdi32_get_text_extent_w_impl(uint32_t hdc, const char16_t* s, int32_t count, int32_t* out_wh) {
  if (!out_wh) return 0;
  size_t n = (count > 0 && s) ? static_cast<size_t>(count) : 0;
  void* tmp_s = n ? low32_malloc((n + 1) * 2) : nullptr;
  void* tmp_o = low32_calloc(2, 4);
  if (tmp_s) { std::memcpy(tmp_s, s, n * 2); static_cast<char16_t*>(tmp_s)[n] = 0; }
  uint32_t a[4] = {hdc, to32(tmp_s), static_cast<uint32_t>(count), to32(tmp_o)};
  uint32_t r = gdi32_GetTextExtentPoint32W(a, nullptr);
  if (tmp_o) std::memcpy(out_wh, tmp_o, 8);
  low32_free(tmp_s);
  low32_free(tmp_o);
  return r;
}

uint32_t gdi32_get_text_face_w_impl(uint32_t hdc, int32_t cch, char16_t* out) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  std::string name = "MS Gothic";
  if (auto* dc = find_gdi_dc_locked(hdc); dc && dc->selected_font) {
    if (auto* fo = find_gdi_obj_locked(dc->selected_font); fo && fo->kind == GdiObjKind::Font && !fo->font.face_name.empty()) {
      name = fo->font.face_name;
    }
  }
  std::u16string w = utf::utf8_to_utf16(name);
  if (!out || cch <= 0) return static_cast<uint32_t>(w.size() + 1);
  int32_t copy = std::min<int32_t>(cch - 1, static_cast<int32_t>(w.size()));
  if (copy > 0) std::memcpy(out, w.data(), static_cast<size_t>(copy) * 2);
  out[copy] = 0;
  return static_cast<uint32_t>(copy + 1);
}

FT_Face resolve_ft_face_for_family(const std::string& family) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  ensure_ft_init();
  if (!g_ft_lib) return nullptr;
  static std::unordered_map<std::string, FT_Face> s_cache;
  std::string key = utf::ascii_lower(family);
  if (auto it = s_cache.find(key); it != s_cache.end()) return it->second;

  FT_Face face = nullptr;
  for (const auto& mf : g_mem_fonts) {
    bool match = (!key.empty() && (mf.family_lower == key ||
                  std::find(mf.aliases_lower.begin(), mf.aliases_lower.end(), key) != mf.aliases_lower.end()));
    if (match && !mf.bytes.empty()) {
      if (FT_New_Memory_Face(g_ft_lib, mf.bytes.data(), static_cast<FT_Long>(mf.bytes.size()), 0, &face) == 0) {
        break;
      }
      face = nullptr;
    }
  }
  if (!face) {
    std::string path = find_host_font_file(key);
    if (!path.empty()) {
      if (FT_New_Face(g_ft_lib, path.c_str(), 0, &face) != 0) face = nullptr;
    }
  }
  s_cache[key] = face;
  return face;
}

uint32_t gdi32_add_font_file_w_impl(const char16_t* path) {
  if (!path || !*path) return 0;
  std::string wp = utf::wstr_to_utf8(path);
  auto hp = Runtime::instance().vfs.to_host_path(wp);
  std::error_code ec;
  if (!std::filesystem::is_regular_file(hp, ec)) return 0;
  std::lock_guard<std::mutex> lock(gdi_mutex());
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
  clear_ft_face_cache_locked();
  URN_INFO("gdi32", "AddFontResource registered '%s' (family='%s')", hp.filename().string().c_str(), fam.c_str());
  return 1;
}

uint32_t gdi32_CreateFontW(const uint32_t* a, cpu::Guest32Regs*) {
  LOGFONTW32 lf{};
  lf.lfHeight = static_cast<int32_t>(a[0]);
  lf.lfWidth  = static_cast<int32_t>(a[1]);
  lf.lfEscapement = static_cast<int32_t>(a[2]);
  lf.lfOrientation = static_cast<int32_t>(a[3]);
  lf.lfWeight = static_cast<int32_t>(a[4]);
  lf.lfItalic = static_cast<uint8_t>(a[5] != 0);
  lf.lfUnderline = static_cast<uint8_t>(a[6] != 0);
  lf.lfStrikeOut = static_cast<uint8_t>(a[7] != 0);
  lf.lfCharSet = static_cast<uint8_t>(a[8]);
  lf.lfOutPrecision = static_cast<uint8_t>(a[9]);
  lf.lfClipPrecision = static_cast<uint8_t>(a[10]);
  lf.lfQuality = static_cast<uint8_t>(a[11]);
  lf.lfPitchAndFamily = static_cast<uint8_t>(a[12]);
  if (a[13]) {
    auto* ws = static_cast<const char16_t*>(p32(a[13]));
    size_t n = std::min<size_t>(31, w16len(ws));
    std::memcpy(lf.lfFaceName, ws, n * 2);
  }
  return gdi32_create_font_indirect_w_impl(&lf);
}

uint32_t gdi32_AddFontResourceW(const uint32_t* a, cpu::Guest32Regs* r) {
  uint32_t ex[3] = {a[0], 0, 0};
  return gdi32_AddFontResourceExW(ex, r);
}
uint32_t gdi32_AddFontResourceA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  std::u16string w = utf::ansi_to_utf16(static_cast<const char*>(p32(a[0])));
  return gdi32_add_font_file_w_impl(w.c_str());
}
uint32_t gdi32_GetTextFaceW(const uint32_t* a, cpu::Guest32Regs*) {
  return gdi32_get_text_face_w_impl(a[0], static_cast<int32_t>(a[1]),
                                    a[2] ? static_cast<char16_t*>(p32(a[2])) : nullptr);
}
uint32_t gdi32_GetTextFaceA(const uint32_t* a, cpu::Guest32Regs*) {
  char16_t wbuf[64]{};
  gdi32_get_text_face_w_impl(a[0], 64, wbuf);
  std::string s = utf::wstr_to_utf8(wbuf);
  if (!a[2] || static_cast<int32_t>(a[1]) <= 0) return static_cast<uint32_t>(s.size() + 1);
  int32_t copy = std::min<int32_t>(static_cast<int32_t>(a[1]) - 1, static_cast<int32_t>(s.size()));
  if (copy > 0) std::memcpy(p32(a[2]), s.data(), static_cast<size_t>(copy));
  static_cast<char*>(p32(a[2]))[copy] = '\0';
  return static_cast<uint32_t>(copy + 1);
}
URN_MS_ABI BOOL g64_GetCharWidth32W(HANDLE hdc, uint32_t first, uint32_t last, int32_t* out) {
  if (!out || last < first || (last - first) > 65535u) return 0;
  for (uint32_t c = first; c <= last; ++c) {
    char16_t ch = static_cast<char16_t>(c);
    int32_t wh[2]{};
    gdi32_get_text_extent_w_impl(gdi_h32(hdc), &ch, 1, wh);
    out[c - first] = std::max(1, wh[0]);
  }
  return 1;
}
URN_MS_ABI BOOL g64_GetCharABCWidthsW(HANDLE hdc, uint32_t first, uint32_t last, int32_t* out) {
  if (!out || last < first || (last - first) > 65535u) return 0;
  for (uint32_t c = first; c <= last; ++c) {
    char16_t ch = static_cast<char16_t>(c);
    int32_t wh[2]{};
    gdi32_get_text_extent_w_impl(gdi_h32(hdc), &ch, 1, wh);
    size_t idx = (c - first) * 3;
    out[idx + 0] = 0; out[idx + 1] = std::max(1, wh[0]); out[idx + 2] = 0;
  }
  return 1;
}
URN_MS_ABI BOOL g64_GetCharABCWidthsFloatW(HANDLE hdc, uint32_t first, uint32_t last, float* out) {
  if (!out || last < first || (last - first) > 65535u) return 0;
  for (uint32_t c = first; c <= last; ++c) {
    char16_t ch = static_cast<char16_t>(c);
    int32_t wh[2]{};
    gdi32_get_text_extent_w_impl(gdi_h32(hdc), &ch, 1, wh);
    size_t idx = (c - first) * 3;
    out[idx + 0] = 0.0f; out[idx + 1] = static_cast<float>(std::max(1, wh[0])); out[idx + 2] = 0.0f;
  }
  return 1;
}
URN_MS_ABI int32_t g64_GetTextCharset(HANDLE) { return 128; /*SHIFTJIS_CHARSET*/ }
URN_MS_ABI int32_t g64_GetTextCharsetInfo(HANDLE, void* lpSig, DWORD) {
  if (lpSig) std::memset(lpSig, 0, 24);
  return 128;
}
URN_MS_ABI BOOL g64_ExtTextOutW(HANDLE hdc, int32_t x, int32_t y, uint32_t opts, const int32_t* rc,
                                LPCWSTR str, uint32_t c, const int32_t*) {
  uint32_t hd = gdi_h32(hdc);
  if ((opts & 2u /*ETO_OPAQUE*/) && rc) {
    std::lock_guard<std::mutex> lock(gdi_mutex());
    if (auto* dc = find_gdi_dc_locked(hd); dc && dc->selected_bmp) {
      if (auto* bo = find_gdi_obj_locked(dc->selected_bmp); bo && bo->kind == GdiObjKind::Bitmap && bo->bmp.bits && bo->bmp.bpp == 32) {
        int32_t x0 = std::clamp(rc[0], 0, bo->bmp.width),  y0 = std::clamp(rc[1], 0, bo->bmp.height);
        int32_t x1 = std::clamp(rc[2], 0, bo->bmp.width),  y1 = std::clamp(rc[3], 0, bo->bmp.height);
        uint8_t br = static_cast<uint8_t>(dc->bk_color & 0xFFu);
        uint8_t bg = static_cast<uint8_t>((dc->bk_color >> 8) & 0xFFu);
        uint8_t bb = static_cast<uint8_t>((dc->bk_color >> 16) & 0xFFu);
        for (int32_t yy = y0; yy < y1; ++yy) {
          int32_t r = bo->bmp.bottom_up ? (bo->bmp.height - 1 - yy) : yy;
          uint8_t* p = bo->bmp.bits + r * bo->bmp.stride + x0 * 4;
          for (int32_t xx = x0; xx < x1; ++xx, p += 4) { p[0] = bb; p[1] = bg; p[2] = br; p[3] = 0xFFu; }
        }
      }
    }
  }
  if (str && static_cast<int32_t>(c) > 0) {
    std::lock_guard<std::mutex> lock(gdi_mutex());
    draw_w16_on_dc_locked(hd, x, y, str, static_cast<int32_t>(c));
  }
  return 1;
}
URN_MS_ABI BOOL g64_ExtTextOutA(HANDLE hdc, int32_t x, int32_t y, uint32_t opts, const int32_t* rc,
                                LPCSTR str, uint32_t c, const int32_t* dx) {
  std::u16string w;
  if (str && static_cast<int32_t>(c) > 0) w = utf::ansi_to_utf16(std::string_view(str, c));
  return g64_ExtTextOutW(hdc, x, y, opts, rc, w.empty() ? nullptr : w.data(), static_cast<uint32_t>(w.size()), dx);
}
URN_MS_ABI BOOL g64_TextOutW(HANDLE hdc, int32_t x, int32_t y, LPCWSTR str, int32_t c) {
  if (str && c > 0) {
    std::lock_guard<std::mutex> lock(gdi_mutex());
    draw_w16_on_dc_locked(gdi_h32(hdc), x, y, str, c);
  }
  return 1;
}
URN_MS_ABI BOOL g64_TextOutA(HANDLE hdc, int32_t x, int32_t y, LPCSTR str, int32_t c) {
  if (str && c > 0) {
    std::u16string w = utf::ansi_to_utf16(std::string_view(str, static_cast<size_t>(c)));
    std::lock_guard<std::mutex> lock(gdi_mutex());
    draw_w16_on_dc_locked(gdi_h32(hdc), x, y, w.data(), static_cast<int32_t>(w.size()));
  }
  return 1;
}
URN_MS_ABI DWORD g64_GetGlyphOutlineW(HANDLE hdc, uint32_t uChar, uint32_t uFormat,
                                      GLYPHMETRICS32* gm, DWORD cbBuf, void* lpBuf, const void*) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  GdiFont* gf = get_dc_font_locked(gdi_h32(hdc));
  FT_Face face = get_dc_ft_face_locked(gdi_h32(hdc));
  if (!face) return 0xFFFFFFFFu;
  if (gf && gf->synth_bold) {
    if (FT_Load_Char(face, uChar, FT_LOAD_DEFAULT) != 0) return 0xFFFFFFFFu;
    FT_GlyphSlot_Embolden(face->glyph);
    if (FT_Render_Glyph(face->glyph, FT_RENDER_MODE_NORMAL) != 0) return 0xFFFFFFFFu;
  } else {
    if (FT_Load_Char(face, uChar, FT_LOAD_RENDER) != 0) return 0xFFFFFFFFu;
  }
  FT_GlyphSlot g = face->glyph;
  const FT_Bitmap& bm = g->bitmap;
  if (gm) {
    gm->gmBlackBoxX = bm.width; gm->gmBlackBoxY = bm.rows;
    gm->gmptGlyphOriginX = g->bitmap_left; gm->gmptGlyphOriginY = g->bitmap_top;
    gm->gmCellIncX = static_cast<int16_t>(g->advance.x >> 6);
    gm->gmCellIncY = static_cast<int16_t>(g->advance.y >> 6);
  }
  uint32_t fmt = uFormat & 0xFFu;
  if (fmt == 0) return 0;
  uint32_t pitch = (bm.width + 3u) & ~3u;
  uint32_t needed = pitch * bm.rows;
  if (!lpBuf || cbBuf == 0) return needed;
  if (cbBuf < needed) return 0xFFFFFFFFu;
  auto* dst = static_cast<uint8_t*>(lpBuf);
  std::memset(dst, 0, needed);
  uint32_t max_lvl = (fmt == 6) ? 64u : (fmt == 5) ? 16u : (fmt == 4) ? 4u : 64u;
  for (uint32_t row = 0; row < bm.rows; ++row) {
    const uint8_t* sr = bm.buffer + row * static_cast<uint32_t>(std::abs(bm.pitch));
    uint8_t* dr = dst + row * pitch;
    for (uint32_t col = 0; col < bm.width; ++col) {
      dr[col] = static_cast<uint8_t>((static_cast<uint32_t>(sr[col]) * max_lvl + 127u) / 255u);
    }
  }
  return needed;
}
URN_MS_ABI DWORD g64_GetGlyphOutlineA(HANDLE hdc, uint32_t uChar, uint32_t uFormat,
                                      GLYPHMETRICS32* gm, DWORD cbBuf, void* lpBuf, const void* mat) {
  return g64_GetGlyphOutlineW(hdc, utf::cp932_char_to_u16(uChar), uFormat, gm, cbBuf, lpBuf, mat);
}
URN_MS_ABI HANDLE g64_AddFontMemResourceEx(const void* pFileView, DWORD cjSize, void*, DWORD* pNumFonts) {
  if (!pFileView || cjSize == 0) return nullptr;
  std::lock_guard<std::mutex> lock(gdi_mutex());
  ensure_ft_init();
  std::vector<uint8_t> bytes(cjSize);
  std::memcpy(bytes.data(), pFileView, cjSize);
  std::string fam_orig, fam;
  std::vector<std::string> aliases;
  int32_t weight = 400;
  if (g_ft_lib) {
    FT_Face probe = nullptr;
    if (FT_New_Memory_Face(g_ft_lib, bytes.data(), static_cast<FT_Long>(bytes.size()), 0, &probe) == 0) {
      if (probe->family_name) { fam_orig = probe->family_name; fam = utf::ascii_lower(fam_orig); }
      if (const auto* os2 = static_cast<const TT_OS2*>(FT_Get_Sfnt_Table(probe, FT_SFNT_OS2))) {
        if (os2->usWeightClass > 0) weight = os2->usWeightClass;
      }
      collect_sfnt_aliases(probe, aliases);
      FT_Done_Face(probe);
    }
  }
  uint32_t h = static_cast<uint32_t>(0x00F00001u + g_mem_fonts.size());
  g_mem_fonts.push_back(MemFontEntry{h, fam_orig, fam, std::move(aliases), weight, std::move(bytes)});
  clear_ft_face_cache_locked();
  if (pNumFonts) *pNumFonts = 1;
  return gdi_to_h(h);
}
URN_MS_ABI BOOL g64_RemoveFontMemResourceEx(HANDLE fh) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  clear_ft_face_cache_locked();
  std::erase_if(g_mem_fonts, [&](const auto& e) { return e.handle == gdi_h32(fh); });
  return 1;
}
URN_MS_ABI DWORD g64_GetFontData(HANDLE hdc, DWORD dwTable, DWORD dwOffset, void* lpvBuf, DWORD cbData) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  FT_Face face = get_dc_ft_face_locked(gdi_h32(hdc));
  if (!face) return 0xFFFFFFFFu;
  FT_ULong tag = 0;
  if (dwTable != 0) {
    tag = ((dwTable & 0xFFu) << 24) | (((dwTable >> 8) & 0xFFu) << 16) |
          (((dwTable >> 16) & 0xFFu) << 8) | ((dwTable >> 24) & 0xFFu);
  }
  FT_ULong len = 0;
  if (FT_Load_Sfnt_Table(face, tag, dwOffset, nullptr, &len) != 0) return 0xFFFFFFFFu;
  if (!lpvBuf || cbData == 0) return static_cast<DWORD>(len);
  FT_ULong read_len = std::min<FT_ULong>(len, cbData);
  if (FT_Load_Sfnt_Table(face, tag, dwOffset, static_cast<FT_Byte*>(lpvBuf), &read_len) != 0) return 0xFFFFFFFFu;
  return static_cast<DWORD>(read_len);
}
URN_MS_ABI uint32_t g64_GetOutlineTextMetricsW(HANDLE hdc, uint32_t cb, void* out) {
  uint32_t a[3] = {gdi_h32(hdc), cb, 0};
  if (!out || cb == 0) return gdi32_GetOutlineTextMetricsW(a, nullptr);
  OUTLINETEXTMETRICW32 otm{};
  void* tmp = low32_calloc(1, sizeof(otm));
  a[1] = sizeof(otm); a[2] = to32(tmp);
  uint32_t sz = gdi32_GetOutlineTextMetricsW(a, nullptr);
  uint32_t copy = std::min<uint32_t>(cb, sz);
  if (tmp && copy > 0) std::memcpy(out, tmp, copy);
  low32_free(tmp);
  return copy;
}
URN_MS_ABI uint32_t g64_GetOutlineTextMetricsA(HANDLE hdc, uint32_t cb, void* out) {
  uint32_t a[3] = {gdi_h32(hdc), cb, 0};
  if (!out || cb == 0) return gdi32_GetOutlineTextMetricsA(a, nullptr);
  void* tmp = low32_calloc(1, std::max<uint32_t>(cb, 256));
  a[2] = to32(tmp);
  uint32_t sz = gdi32_GetOutlineTextMetricsA(a, nullptr);
  uint32_t copy = std::min<uint32_t>(cb, sz);
  if (tmp && copy > 0) std::memcpy(out, tmp, copy);
  low32_free(tmp);
  return copy;
}
URN_MS_ABI int32_t g64_EnumFontFamiliesExW(HANDLE, const LOGFONTW32*, void* cb, uint64_t lparam, DWORD) {
  if (!cb) return 1;
  LOGFONTW32 lf{};
  lf.lfHeight = -16; lf.lfWeight = 400; lf.lfCharSet = 128;
  const char16_t kDef[] = u"MS Gothic";
  std::memcpy(lf.lfFaceName, kDef, sizeof(kDef));
  TEXTMETRICW32 tm{};
  tm.tmHeight = 16; tm.tmAscent = 13; tm.tmDescent = 3; tm.tmAveCharWidth = 8; tm.tmMaxCharWidth = 16;
  tm.tmWeight = 400; tm.tmCharSet = 128;
  return static_cast<int32_t>(cpu::backend().call_guest64(
      reinterpret_cast<uint64_t>(cb), reinterpret_cast<uint64_t>(&lf),
      reinterpret_cast<uint64_t>(&tm), 4ULL /*TRUETYPE_FONTTYPE*/, lparam, 0ULL));
}
URN_MS_ABI int32_t g64_EnumFontFamiliesExA(HANDLE, const void*, void* cb, uint64_t lparam, DWORD) {
  if (!cb) return 1;
  uint8_t lf[60]{};
  int32_t h = -16, wt = 400;
  std::memcpy(lf + 0, &h, 4); std::memcpy(lf + 16, &wt, 4); lf[23] = 128;
  std::strcpy(reinterpret_cast<char*>(lf + 28), "MS Gothic");
  uint8_t tm[56]{};
  int32_t th = 16, ta = 13, td = 3;
  std::memcpy(tm + 0, &th, 4); std::memcpy(tm + 4, &ta, 4); std::memcpy(tm + 8, &td, 4);
  return static_cast<int32_t>(cpu::backend().call_guest64(
      reinterpret_cast<uint64_t>(cb), reinterpret_cast<uint64_t>(lf),
      reinterpret_cast<uint64_t>(tm), 4ULL, lparam, 0ULL));
}
URN_MS_ABI int32_t g64_EnumFontsW(HANDLE hdc, LPCWSTR, void* cb, uint64_t lparam) {
  return g64_EnumFontFamiliesExW(hdc, nullptr, cb, lparam, 0);
}
URN_MS_ABI int32_t g64_EnumFontsA(HANDLE hdc, LPCSTR, void* cb, uint64_t lparam) {
  return g64_EnumFontFamiliesExA(hdc, nullptr, cb, lparam, 0);
}

void register_gdi32_font(Runtime& rt) {
  reg32_custom("gdi32.dll", "CreateFontW",            14, gdi32_CreateFontW);
  reg32_custom("gdi32.dll", "CreateFontIndirectW",     1, gdi32_CreateFontIndirectW);
  reg32_custom("gdi32.dll", "GetTextMetricsW",         2, gdi32_GetTextMetricsW);
  reg32_custom("gdi32.dll", "GetTextExtentPoint32W",   4, gdi32_GetTextExtentPoint32W);
  reg32_custom("gdi32.dll", "GetTextExtentPointW",     4, gdi32_GetTextExtentPoint32W);
  reg32_custom("gdi32.dll", "GetTextFaceW",            3, gdi32_GetTextFaceW);
  reg32_custom("gdi32.dll", "GetTextFaceA",            3, gdi32_GetTextFaceA);
  rt.register_api_both<&g64_GetCharWidth32W>("gdi32.dll",         "GetCharWidth32W");
  rt.register_api_both<&g64_GetCharWidth32W>("gdi32.dll",         "GetCharWidth32A");
  rt.register_api_both<&g64_GetCharWidth32W>("gdi32.dll",         "GetCharWidthW");
  rt.register_api_both<&g64_GetCharWidth32W>("gdi32.dll",         "GetCharWidthA");
  rt.register_api_both<&g64_GetCharABCWidthsW>("gdi32.dll",       "GetCharABCWidthsW");
  rt.register_api_both<&g64_GetCharABCWidthsW>("gdi32.dll",       "GetCharABCWidthsA");
  rt.register_api_both<&g64_GetCharABCWidthsFloatW>("gdi32.dll",  "GetCharABCWidthsFloatW");
  rt.register_api_both<&g64_GetCharABCWidthsFloatW>("gdi32.dll",  "GetCharABCWidthsFloatA");
  rt.register_api_both<&g64_GetTextCharset>("gdi32.dll",          "GetTextCharset");
  rt.register_api_both<&g64_GetTextCharsetInfo>("gdi32.dll",      "GetTextCharsetInfo");
  rt.register_api_both<&g64_TextOutW>("gdi32.dll",                "TextOutW");
  rt.register_api_both<&g64_TextOutA>("gdi32.dll",                "TextOutA");
  rt.register_api_both<&g64_ExtTextOutW>("gdi32.dll",             "ExtTextOutW");
  rt.register_api_both<&g64_ExtTextOutA>("gdi32.dll",             "ExtTextOutA");
  rt.register_api_both<&g64_GetGlyphOutlineW>("gdi32.dll",        "GetGlyphOutlineW");
  rt.register_api_both<&g64_GetGlyphOutlineA>("gdi32.dll",        "GetGlyphOutlineA");
  rt.register_api_both<&g64_AddFontMemResourceEx>("gdi32.dll",    "AddFontMemResourceEx");
  reg32_custom("gdi32.dll", "AddFontResourceW",        1, gdi32_AddFontResourceW);
  reg32_custom("gdi32.dll", "AddFontResourceA",        1, gdi32_AddFontResourceA);
  reg32_custom("gdi32.dll", "AddFontResourceExW",      3, gdi32_AddFontResourceExW);
  reg32_custom("gdi32.dll", "AddFontResourceExA",      3, gdi32_AddFontResourceA);
  reg32_custom("gdi32.dll", "RemoveFontResourceW",     1, gdi32_RemoveFontResourceExW);
  reg32_custom("gdi32.dll", "RemoveFontResourceA",     1, gdi32_RemoveFontResourceExW);
  reg32_custom("gdi32.dll", "RemoveFontResourceExW",   3, gdi32_RemoveFontResourceExW);
  reg32_custom("gdi32.dll", "RemoveFontResourceExA",   3, gdi32_RemoveFontResourceExW);
  rt.register_api_both<&g64_RemoveFontMemResourceEx>("gdi32.dll", "RemoveFontMemResourceEx");
  rt.register_api_with_32("gdi32.dll", "GetOutlineTextMetricsW",  &g64_GetOutlineTextMetricsW, 3, gdi32_GetOutlineTextMetricsW);
  rt.register_api_with_32("gdi32.dll", "GetOutlineTextMetricsA",  &g64_GetOutlineTextMetricsA, 3, gdi32_GetOutlineTextMetricsA);
  rt.register_api_both<&g64_GetFontData>("gdi32.dll",             "GetFontData");
  rt.register_api_with_32("gdi32.dll", "EnumFontFamiliesExW",     &g64_EnumFontFamiliesExW,    5, gdi32_EnumFontFamiliesExW);
  rt.register_api_with_32("gdi32.dll", "EnumFontFamiliesExA",     &g64_EnumFontFamiliesExA,    5, gdi32_EnumFontFamiliesExA);
  rt.register_api_with_32("gdi32.dll", "EnumFontFamiliesW",       &g64_EnumFontsW,             4, gdi32_EnumFontsW);
  rt.register_api_with_32("gdi32.dll", "EnumFontFamiliesA",       &g64_EnumFontsA,             4, gdi32_EnumFontsA);
  rt.register_api_with_32("gdi32.dll", "EnumFontsW",              &g64_EnumFontsW,             4, gdi32_EnumFontsW);
  rt.register_api_with_32("gdi32.dll", "EnumFontsA",              &g64_EnumFontsA,             4, gdi32_EnumFontsA);
}

} // namespace urn::win32::gdi32_impl
