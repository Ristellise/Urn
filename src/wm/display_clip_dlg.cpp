#include "wm/wm_core.hpp"

#include <SDL3/SDL.h>

#include <utility>
#include <vector>

namespace urn::wm {

DisplayMetrics query_display_metrics(SDL_Window* win) {
  ensure_sdl_video();
  DisplayMetrics dm{};
  SDL_Window* target = win ? win : primary_sdl_window();
  SDL_DisplayID did = target ? SDL_GetDisplayForWindow(target) : 0;
  if (!did) did = SDL_GetPrimaryDisplay();
  if (did) {
    if (const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(did)) {
      if (mode->w > 0 && mode->h > 0) {
        dm.mon_w = mode->w;
        dm.mon_h = mode->h;
      }
      if (mode->refresh_rate > 1.0f) {
        dm.hz = static_cast<int32_t>(mode->refresh_rate + 0.5f);
      }
    }
    SDL_Rect bounds{}, usable{};
    if (SDL_GetDisplayBounds(did, &bounds) && bounds.w > 0 && bounds.h > 0) {
      dm.mon_x = bounds.x;
      dm.mon_y = bounds.y;
      dm.mon_w = bounds.w;
      dm.mon_h = bounds.h;
    }
    if (SDL_GetDisplayUsableBounds(did, &usable) && usable.w > 0 && usable.h > 0) {
      dm.work_x = usable.x;
      dm.work_y = usable.y;
      dm.work_w = usable.w;
      dm.work_h = usable.h;
    } else {
      dm.work_x = dm.mon_x;
      dm.work_y = dm.mon_y;
      dm.work_w = dm.mon_w;
      dm.work_h = dm.mon_h;
    }
  }
  return dm;
}

int32_t get_system_metric(int32_t idx) {
  auto dm = query_display_metrics();
  switch (idx) {
    case 0:  return dm.mon_w;  // SM_CXSCREEN
    case 1:  return dm.mon_h;  // SM_CYSCREEN
    // OS decorations live outside SDL3's client surface; keep non-client frame metrics 0
    // to match AdjustWindowRect[Ex], GetWindowRect, ScreenToClient, and SetWindowPos!
    case 4:  return 0;         // SM_CYCAPTION
    case 15: return 0;         // SM_CYMENU
    case 16: return dm.work_w; // SM_CXFULLSCREEN
    case 17: return dm.work_h; // SM_CYFULLSCREEN
    case 32: case 33: return 0; // SM_CXFRAME / SM_CYFRAME
    case 43: return 3;         // SM_CMOUSEBUTTONS
    case 75: return 1;         // SM_MOUSEWHEELPRESENT
    case 76: return dm.mon_x;  // SM_XVIRTUALSCREEN
    case 77: return dm.mon_y;  // SM_YVIRTUALSCREEN
    case 78: return dm.mon_w;  // SM_CXVIRTUALSCREEN
    case 79: return dm.mon_h;  // SM_CYVIRTUALSCREEN
    case 80: return 1;         // SM_CMONITORS
    default: return 0;
  }
}

bool query_enum_display_mode(uint32_t mode_num, uint32_t* out_w, uint32_t* out_h, uint32_t* out_hz) {
  auto dm = query_display_metrics();
  if (mode_num == 0xFFFFFFFFu || mode_num == 0xFFFFFFFEu) {
    *out_w = static_cast<uint32_t>(dm.mon_w);
    *out_h = static_cast<uint32_t>(dm.mon_h);
    *out_hz = static_cast<uint32_t>(dm.hz);
    return true;
  }
  std::vector<std::pair<int32_t, int32_t>> modes;
  modes.emplace_back(dm.mon_w, dm.mon_h);
  static constexpr std::pair<int32_t, int32_t> kStdModes[] = {
    {3840, 2160}, {2560, 1600}, {2560, 1440}, {1920, 1200}, {1920, 1080},
    {1600, 900},  {1440, 900},  {1366, 768},  {1280, 800},  {1280, 720},
  };
  for (const auto& [sw, sh] : kStdModes) {
    if (sw <= dm.mon_w && sh <= dm.mon_h && (sw != dm.mon_w || sh != dm.mon_h)) {
      modes.emplace_back(sw, sh);
    }
  }
  if (mode_num >= modes.size()) return false;
  *out_w = static_cast<uint32_t>(modes[mode_num].first);
  *out_h = static_cast<uint32_t>(modes[mode_num].second);
  *out_hz = static_cast<uint32_t>(dm.hz);
  return true;
}

uint32_t get_sys_color(uint32_t idx) {
  static constexpr uint32_t kSysColors[31] = {
    0x00C8C8C8, 0x00000000, 0x00D1B499, 0x00DBCDDF, 0x00F0F0F0, 0x00FFFFFF,
    0x00646464, 0x00000000, 0x00000000, 0x00000000, 0x00B4B4B4, 0x00FCF7F4,
    0x00ABABAB, 0x00D77800, 0x00FFFFFF, 0x00F0F0F0, 0x00A0A0A0, 0x006D6D6D,
    0x00000000, 0x00000000, 0x00FFFFFF, 0x00696969, 0x00E3E3E3, 0x00000000,
    0x00E1FFFF, 0x00000000, 0x00CC6600, 0x00EAD1B9, 0x00F2E4D7, 0x00FF9933,
    0x00F0F0F0,
  };
  return (idx < 31u) ? kSysColors[idx] : 0x00FFFFFFu;
}

} // namespace urn::wm
