#include "ashes/wm/wm_core.hpp"
#include "cpu/exec_backend.hpp"
#include "common/log.hpp"
#include "common/win_clock.hpp"
#include "tools/tas_driver.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace urn::wm {

void clamp_virtual_display_size(int32_t raw_w, int32_t raw_h, int32_t* out_w, int32_t* out_h) {
  int32_t w = raw_w, h = raw_h;
  if (const char* env = std::getenv("URN_VIRTUAL_HEIGHT"); env && env[0]) {
    int32_t cap_h = std::atoi(env);
    if (cap_h >= 360 && h > cap_h && w > 0) {
      int32_t scaled_w = static_cast<int32_t>((static_cast<int64_t>(w) * cap_h + h / 2) / h);
      scaled_w = (scaled_w + 1) & ~1;
      cap_h    = (cap_h + 1) & ~1;
      if (scaled_w >= 320) {
        w = scaled_w;
        h = cap_h;
      }
    }
  }
  if (out_w) *out_w = w;
  if (out_h) *out_h = h;
}

DisplayMetrics query_display_metrics(SDL_Window* win) {
  static std::mutex s_dm_mtx;
  static DisplayMetrics s_cached_dm{};
  static uint64_t s_cached_ms = 0;
  const uint64_t now_ms = urn::win_tick_ms64();
  if (!win) {
    std::lock_guard<std::mutex> lk(s_dm_mtx);
    if (s_cached_ms != 0 && (now_ms - s_cached_ms) < 250ULL) {
      return s_cached_dm;
    }
  }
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
  // Cap reported VSync/refresh capability to URN_FPS (default 60 Hz; 0 = native panel Hz)
  // so games query a clean 60 Hz display and manage VSync natively without Urn software sleeps!
  static int s_max_hz = -1;
  if (s_max_hz < 0) {
    const char* env = std::getenv("URN_FPS");
    s_max_hz = (env && *env) ? std::atoi(env) : 60;
  }
  if (s_max_hz > 0 && dm.hz > s_max_hz) {
    dm.hz = s_max_hz;
  }
  // Apply optional virtual resolution cap (e.g. URN_VIRTUAL_HEIGHT=1080 or 720 on HiDPI phones)
  int32_t vw = dm.mon_w, vh = dm.mon_h;
  clamp_virtual_display_size(dm.mon_w, dm.mon_h, &vw, &vh);
  if (vw != dm.mon_w || vh != dm.mon_h) {
    dm.mon_x = 0; dm.mon_y = 0; dm.mon_w = vw; dm.mon_h = vh;
    dm.work_x = 0; dm.work_y = 0; dm.work_w = vw; dm.work_h = vh;
  }
  if (!win) {
    std::lock_guard<std::mutex> lk(s_dm_mtx);
    s_cached_dm = dm;
    s_cached_ms = now_ms ? now_ms : 1ULL;
  }
  return dm;
}

int32_t get_system_metric(int32_t idx) {
  // Fast constant path avoids touching SDL3 / display metrics mutex for non-screen metrics
  switch (idx) {
    case 4:  return 0; // SM_CYCAPTION
    case 15: return 0; // SM_CYMENU
    case 32: case 33: return 0; // SM_CXFRAME / SM_CYFRAME
    case 43: return 3; // SM_CMOUSEBUTTONS
    case 75: return 1; // SM_MOUSEWHEELPRESENT
    case 80: return 1; // SM_CMONITORS
    case 0: case 1: case 16: case 17: case 76: case 77: case 78: case 79: break;
    default: return 0;
  }
  auto dm = query_display_metrics();
  switch (idx) {
    case 0:  return dm.mon_w;  // SM_CXSCREEN
    case 1:  return dm.mon_h;  // SM_CYSCREEN
    case 16: return dm.work_w; // SM_CXFULLSCREEN
    case 17: return dm.work_h; // SM_CYFULLSCREEN
    case 76: return dm.mon_x;  // SM_XVIRTUALSCREEN
    case 77: return dm.mon_y;  // SM_YVIRTUALSCREEN
    case 78: return dm.mon_w;  // SM_CXVIRTUALSCREEN
    case 79: return dm.mon_h;  // SM_CYVIRTUALSCREEN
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

namespace {

struct DlgCtrlState {
  uint32_t check_state = 0;
  int32_t  sel_index = 0;
  int32_t  slider_pos = 0;
  std::vector<int64_t> item_data;
};

struct ModalDialogState {
  bool ended = false;
  int64_t result = 1; // IDOK
  uint32_t def_id = 1u; // DM_SETDEFID override (default IDOK)
  std::vector<std::string> ctrl_texts;
  std::unordered_map<int32_t, DlgCtrlState> ctrls;
};

std::mutex g_dlg_mtx;
std::unordered_map<uint32_t, ModalDialogState*> g_dlgs;
thread_local uint32_t t_active_modal_hdlg = 0;

int64_t invoke_dlgproc(uint64_t dlgproc_va, bool is_32bit, uint32_t hdlg,
                       uint32_t msg, uint64_t wp, int64_t lp) {
  if (!dlgproc_va) return 0;
  if (is_32bit) {
    uint32_t args[4] = {hdlg, msg, static_cast<uint32_t>(wp), static_cast<uint32_t>(lp)};
    return static_cast<int32_t>(cpu::backend().call_guest32(static_cast<uint32_t>(dlgproc_va), args, 4));
  }
  return static_cast<int64_t>(cpu::backend().call_guest64(
      dlgproc_va, reinterpret_cast<uint64_t>(hwnd_to_handle(hdlg)), msg, wp, static_cast<uint64_t>(lp)));
}

} // namespace

int64_t run_modal_dialog(uint32_t parent_hwnd, uint64_t dlgproc_va, int64_t init_param, bool is_32bit) {
  WindowCreateSpec spec{};
  spec.is_32bit = is_32bit;
  spec.class_lower = "#32770";
  spec.title_utf8 = "Dialog";
  spec.parent_hwnd = parent_hwnd;
  spec.width = 320;
  spec.height = 200;
  uint32_t hdlg = create_window(spec);

  auto* st = new ModalDialogState{};
  {
    std::lock_guard<std::mutex> lk(g_dlg_mtx);
    g_dlgs[hdlg] = st;
  }

  URN_INFO("wm", "DialogBoxParam(hdlg=0x%x, dlgproc=0x%llx, init=0x%llx) -> WM_INITDIALOG + IDOK",
           hdlg, static_cast<unsigned long long>(dlgproc_va), static_cast<unsigned long long>(init_param));

  uint32_t prev_modal = t_active_modal_hdlg;
  t_active_modal_hdlg = hdlg;

  if (dlgproc_va) {
    invoke_dlgproc(dlgproc_va, is_32bit, hdlg, 0x0110u /*WM_INITDIALOG*/, 0, init_param);
    bool ended = false;
    uint32_t ok_id = 1u;
    std::string body;
    {
      std::lock_guard<std::mutex> lk(g_dlg_mtx);
      ended = st->ended;
      ok_id = st->def_id;
      for (const auto& t : st->ctrl_texts) {
        if (!body.empty()) body += "\n";
        body += t;
      }
    }
    uint32_t chosen_cmd = ok_id;
    if (!ended && !body.empty()) {
      std::string title = get_window_text(hdlg);
      if (title.empty()) title = "Dialog";
      int32_t mb_res = show_message_box(parent_hwnd, body, title, 0x00000001u /*MB_OKCANCEL*/ | 0x00000030u /*MB_ICONWARNING*/);
      if (mb_res == 2 /*IDCANCEL*/) chosen_cmd = 2u;
    }
    if (!ended) {
      invoke_dlgproc(dlgproc_va, is_32bit, hdlg, 0x0111u /*WM_COMMAND*/, chosen_cmd, 0);
      std::lock_guard<std::mutex> lk(g_dlg_mtx);
      ended = st->ended;
    }
    if (!ended && chosen_cmd != 1u) {
      invoke_dlgproc(dlgproc_va, is_32bit, hdlg, 0x0111u /*WM_COMMAND*/, 1u /*IDOK*/, 0);
    }
  }

  t_active_modal_hdlg = prev_modal;

  int64_t res = 1;
  {
    std::lock_guard<std::mutex> lk(g_dlg_mtx);
    res = st->ended ? st->result : 1;
    g_dlgs.erase(hdlg);
  }
  delete st;
  destroy_window(hdlg);
  return res;
}

bool end_modal_dialog(uint32_t hdlg, int64_t result) {
  std::lock_guard<std::mutex> lk(g_dlg_mtx);
  auto it = g_dlgs.find(hdlg);
  if (it == g_dlgs.end()) return true;
  it->second->ended = true;
  it->second->result = result;
  return true;
}

void dlg_set_def_id(uint32_t hdlg, uint32_t id) {
  std::lock_guard<std::mutex> lk(g_dlg_mtx);
  if (auto it = g_dlgs.find(hdlg); it != g_dlgs.end() && id != 0) {
    it->second->def_id = id;
  }
}

void dlg_note_control_text(uint32_t target_hwnd, const std::string& utf8_text) {
  if (utf8_text.empty()) return;
  uint32_t hdlg = t_active_modal_hdlg;
  if (!hdlg) return;
  if (target_hwnd == hdlg) return;
  std::lock_guard<std::mutex> lk(g_dlg_mtx);
  auto it = g_dlgs.find(hdlg);
  if (it == g_dlgs.end()) return;
  for (const auto& existing : it->second->ctrl_texts) {
    if (existing == utf8_text) return;
  }
  if (it->second->ctrl_texts.size() < 16) {
    it->second->ctrl_texts.push_back(utf8_text);
  }
}

bool dlg_check_button(uint32_t hdlg, int32_t ctrl_id, uint32_t state) {
  std::lock_guard<std::mutex> lk(g_dlg_mtx);
  if (auto it = g_dlgs.find(hdlg); it != g_dlgs.end()) {
    it->second->ctrls[ctrl_id].check_state = state;
  }
  return true;
}

bool dlg_check_radio_button(uint32_t hdlg, int32_t first_id, int32_t last_id, int32_t check_id) {
  std::lock_guard<std::mutex> lk(g_dlg_mtx);
  if (auto it = g_dlgs.find(hdlg); it != g_dlgs.end()) {
    if (first_id <= last_id && (last_id - first_id) <= 256) {
      for (int32_t id = first_id; id <= last_id; ++id) {
        it->second->ctrls[id].check_state = (id == check_id) ? 1u : 0u;
      }
    } else {
      it->second->ctrls[check_id].check_state = 1u;
    }
  }
  return true;
}

uint32_t dlg_is_button_checked(uint32_t hdlg, int32_t ctrl_id) {
  std::lock_guard<std::mutex> lk(g_dlg_mtx);
  if (auto it = g_dlgs.find(hdlg); it != g_dlgs.end()) {
    if (auto cit = it->second->ctrls.find(ctrl_id); cit != it->second->ctrls.end()) {
      return cit->second.check_state;
    }
  }
  return 0u;
}

int64_t dlg_send_item_message(uint32_t hdlg, int32_t ctrl_id, uint32_t msg, uint64_t wp, int64_t lp) {
  std::lock_guard<std::mutex> lk(g_dlg_mtx);
  auto it = g_dlgs.find(hdlg);
  if (it == g_dlgs.end()) return 0;
  auto& c = it->second->ctrls[ctrl_id];
  switch (msg) {
    case 0x00F0u /*BM_GETCHECK*/: return c.check_state;
    case 0x00F1u /*BM_SETCHECK*/: c.check_state = static_cast<uint32_t>(wp); return 0;
    case 0x0143u /*CB_ADDSTRING*/:
    case 0x0180u /*LB_ADDSTRING*/:
      c.item_data.push_back(0);
      return static_cast<int64_t>(c.item_data.size() - 1);
    case 0x014Au /*CB_INSERTSTRING*/: {
      int32_t idx = static_cast<int32_t>(wp);
      if (idx < 0 || static_cast<size_t>(idx) >= c.item_data.size()) {
        c.item_data.push_back(0);
        return static_cast<int64_t>(c.item_data.size() - 1);
      }
      c.item_data.insert(c.item_data.begin() + idx, 0);
      return idx;
    }
    case 0x014Bu /*CB_RESETCONTENT*/:
    case 0x0184u /*LB_RESETCONTENT*/:
      c.item_data.clear(); c.sel_index = 0; return 0;
    case 0x0146u /*CB_GETCOUNT*/:
    case 0x018Bu /*LB_GETCOUNT*/:
      return static_cast<int64_t>(c.item_data.size());
    case 0x0147u /*CB_GETCURSEL*/:
    case 0x0188u /*LB_GETCURSEL*/:
      return c.sel_index;
    case 0x014Eu /*CB_SETCURSEL*/:
    case 0x0186u /*LB_SETCURSEL*/:
      c.sel_index = static_cast<int32_t>(wp);
      return c.sel_index;
    case 0x0150u /*CB_GETITEMDATA*/:
    case 0x0199u /*LB_GETITEMDATA*/:
      return (wp < c.item_data.size()) ? c.item_data[wp] : 0;
    case 0x0151u /*CB_SETITEMDATA*/:
    case 0x019Au /*LB_SETITEMDATA*/:
      if (wp < c.item_data.size()) c.item_data[wp] = lp;
      return 0;
    case 0x0400u /*TBM_GETPOS*/: return c.slider_pos;
    case 0x0405u /*TBM_SETPOS*/: c.slider_pos = static_cast<int32_t>(lp); return 0;
    default: return 0;
  }
}

int32_t show_message_box(uint32_t owner_hwnd, const std::string& text,
                         const std::string& caption, uint32_t type) {
  constexpr int32_t kIDOK       = 1;
  constexpr int32_t kIDCANCEL   = 2;
  constexpr int32_t kIDABORT    = 3;
  constexpr int32_t kIDRETRY    = 4;
  constexpr int32_t kIDIGNORE   = 5;
  constexpr int32_t kIDYES      = 6;
  constexpr int32_t kIDNO       = 7;
  constexpr int32_t kIDTRYAGAIN = 10;
  constexpr int32_t kIDCONTINUE = 11;

  const std::string title = caption.empty() ? "Urn" : caption;
  URN_INFO("msgbox", "[%s] (type=0x%x): %s", title.c_str(), type, text.c_str());

  std::array<SDL_MessageBoxButtonData, 3> btns{};
  int num_btns = 0;
  int escape_idx = -1;

  auto add_btn = [&](int32_t id, const char* label, bool is_escape = false) {
    if (is_escape) escape_idx = num_btns;
    btns[static_cast<size_t>(num_btns++)] = SDL_MessageBoxButtonData{0, id, label};
  };

  switch (type & 0x0Fu) {
    case 0x00u: // MB_OK
      add_btn(kIDOK, "OK", true);
      break;
    case 0x01u: // MB_OKCANCEL
      add_btn(kIDOK, "OK");
      add_btn(kIDCANCEL, "Cancel", true);
      break;
    case 0x02u: // MB_ABORTRETRYIGNORE
      add_btn(kIDABORT, "Abort");
      add_btn(kIDRETRY, "Retry");
      add_btn(kIDIGNORE, "Ignore");
      break;
    case 0x03u: // MB_YESNOCANCEL
      add_btn(kIDYES, "Yes");
      add_btn(kIDNO, "No");
      add_btn(kIDCANCEL, "Cancel", true);
      break;
    case 0x04u: // MB_YESNO
      add_btn(kIDYES, "Yes");
      add_btn(kIDNO, "No", true);
      break;
    case 0x05u: // MB_RETRYCANCEL
      add_btn(kIDRETRY, "Retry");
      add_btn(kIDCANCEL, "Cancel", true);
      break;
    case 0x06u: // MB_CANCELTRYCONTINUE
      add_btn(kIDCANCEL, "Cancel", true);
      add_btn(kIDTRYAGAIN, "Try Again");
      add_btn(kIDCONTINUE, "Continue");
      break;
    default:
      add_btn(kIDOK, "OK", true);
      break;
  }

  int def_idx = static_cast<int>((type >> 8) & 0x0Fu);
  if (def_idx < 0 || def_idx >= num_btns) def_idx = 0;
  btns[static_cast<size_t>(def_idx)].flags |= SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT;
  if (escape_idx >= 0 && escape_idx < num_btns) {
    btns[static_cast<size_t>(escape_idx)].flags |= SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT;
  }

  const int32_t fallback_id = btns[static_cast<size_t>(def_idx)].buttonID;
  if (tas::is_active()) return fallback_id;

  SDL_MessageBoxFlags flags = SDL_MESSAGEBOX_BUTTONS_LEFT_TO_RIGHT;
  switch (type & 0xF0u) {
    case 0x10u: flags |= SDL_MESSAGEBOX_ERROR;       break; // MB_ICONERROR / MB_ICONHAND
    case 0x30u: flags |= SDL_MESSAGEBOX_WARNING;     break; // MB_ICONWARNING / MB_ICONEXCLAMATION
    default:    flags |= SDL_MESSAGEBOX_INFORMATION; break; // MB_ICONINFORMATION / MB_ICONQUESTION / none
  }

  SDL_Window* parent = owner_hwnd ? sdl_window_for_hwnd(owner_hwnd) : nullptr;
  if (!parent) parent = primary_sdl_window();

  SDL_MessageBoxData data{};
  data.flags       = flags;
  data.window      = parent;
  data.title       = title.c_str();
  data.message     = text.c_str();
  data.numbuttons  = num_btns;
  data.buttons     = btns.data();
  data.colorScheme = nullptr;

  int clicked = 0;
  if (!SDL_ShowMessageBox(&data, &clicked)) {
    URN_WARN("msgbox", "SDL_ShowMessageBox failed (%s); returning default button %d",
             SDL_GetError(), fallback_id);
    return fallback_id;
  }
  if (clicked <= 0) {
    // Window closed via X button: Win32 returns IDCANCEL if a Cancel button exists, else IDOK/default.
    return (escape_idx >= 0 && btns[static_cast<size_t>(escape_idx)].buttonID == kIDCANCEL)
               ? kIDCANCEL
               : fallback_id;
  }
  return static_cast<int32_t>(clicked);
}

} // namespace urn::wm
