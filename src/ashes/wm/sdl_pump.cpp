#include "ashes/wm/wm_core.hpp"
#include "ashes/kernel/object_table.hpp"
#include "runtime/runtime.hpp"

#include "ashes/input/input_sdl.hpp"
#include "ashes/wm/sdl_icon_cursor.hpp"
#include "common/utf.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <chrono>
#include <deque>
#include <utility>
#include <vector>

namespace urn::win32 { void flush_pending_gdi_present(); }

namespace urn::wm {

namespace {

int64_t pack_xy(int32_t x, int32_t y) {
  return static_cast<int64_t>((static_cast<uint32_t>(y & 0xFFFF) << 16) |
                              static_cast<uint32_t>(x & 0xFFFF));
}

uint64_t mouse_wparam(const win32::LiveInputState& inp) {
  uint64_t wp = 0;
  if (inp.keys[0x01] & 0x80) wp |= 0x0001u; // MK_LBUTTON
  if (inp.keys[0x02] & 0x80) wp |= 0x0002u; // MK_RBUTTON
  if (inp.keys[0x10] & 0x80) wp |= 0x0004u; // MK_SHIFT
  if (inp.keys[0x11] & 0x80) wp |= 0x0008u; // MK_CONTROL
  if (inp.keys[0x04] & 0x80) wp |= 0x0010u; // MK_MBUTTON
  return wp;
}

void set_vk_with_lr(win32::LiveInputState& inp, uint8_t vk, bool down) {
  auto set_one = [&](uint8_t k) {
    if (down) {
      if (!(inp.keys[k] & 0x80u)) __atomic_store_n(&inp.async_pressed[k], 1u, __ATOMIC_RELEASE);
      inp.keys[k] = static_cast<uint8_t>((inp.keys[k] ^ 0x01u) | 0x80u);
    } else {
      inp.keys[k] &= static_cast<uint8_t>(~0x80u);
    }
  };
  set_one(vk);
  if (vk == 0xA0 || vk == 0xA1) set_one(0x10);
  else if (vk == 0x10) set_one(0xA0);
  else if (vk == 0xA2 || vk == 0xA3) set_one(0x11);
  else if (vk == 0x11) set_one(0xA2);
  else if (vk == 0xA4 || vk == 0xA5) set_one(0x12);
  else if (vk == 0x12) set_one(0xA4);
}

std::pair<int32_t, int32_t> map_sdl_coords(SDL_Window* win, SDL_Event& ev, float raw_x, float raw_y) {
  if (win) {
    if (SDL_Renderer* ren = SDL_GetRenderer(win)) {
      SDL_ConvertEventToRenderCoordinates(ren, &ev);
      if (ev.type == SDL_EVENT_MOUSE_MOTION) {
        return {static_cast<int32_t>(ev.motion.x), static_cast<int32_t>(ev.motion.y)};
      }
      if (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN || ev.type == SDL_EVENT_MOUSE_BUTTON_UP) {
        return {static_cast<int32_t>(ev.button.x), static_cast<int32_t>(ev.button.y)};
      }
    }
    int lw = 0, lh = 0;
    SDL_GetWindowSize(win, &lw, &lh);
    int32_t tw = 0, th = 0;
    get_effective_target_size(&tw, &th);
    if (lw > 0 && lh > 0 && tw > 0 && th > 0) {
      float sx = static_cast<float>(tw) / static_cast<float>(lw);
      float sy = static_cast<float>(th) / static_cast<float>(lh);
      return {static_cast<int32_t>(raw_x * sx), static_cast<int32_t>(raw_y * sy)};
    }
  }
  return {static_cast<int32_t>(raw_x), static_cast<int32_t>(raw_y)};
}

struct DeferredMouseUp {
  uint8_t  vk = 0;
  uint32_t wm = 0;
  uint16_t raw_bf = 0;
  int32_t  x = 0, y = 0;
  std::chrono::steady_clock::time_point due{};
};
std::deque<DeferredMouseUp> g_deferred_ups;
std::chrono::steady_clock::time_point g_last_lbtn_down{};

} // namespace

void pump_sdl_and_virtual_inputs_for_primary() {
  ensure_sdl_video();
  win32::flush_pending_gdi_present();
  auto& inp = win32::live_input();
  SDL_Window* win = primary_sdl_window();
  uint32_t hwnd = primary_hwnd();

  // Flush any deferred quick-tap button releases once the guest has had >=1 frame to poll them.
  if (hwnd && !g_deferred_ups.empty()) {
    auto now = std::chrono::steady_clock::now();
    if (g_deferred_ups.front().due <= now) {
      auto du = g_deferred_ups.front();
      g_deferred_ups.pop_front();
      inp.mouse_x = du.x;
      inp.mouse_y = du.y;
      if (du.vk) inp.keys[du.vk] &= static_cast<uint8_t>(~0x80u);
      int32_t cx = du.x, cy = du.y;
      uint32_t target = hit_test_mouse_target(du.x, du.y, &cx, &cy);
      if (du.wm && target) post_message(target, du.wm, mouse_wparam(inp), pack_xy(cx, cy));
      if (du.raw_bf) post_message(hwnd, 0x00FFu /*WM_INPUT*/, 0, win32::push_raw_mouse_event(0, 0, du.raw_bf, 0));
      return;
    }
  }

  SDL_Event ev{};
  bool posted_close_this_pump = false;
  while (SDL_WasInit(SDL_INIT_EVENTS) && SDL_PollEvent(&ev)) {
    if (ev.type == SDL_EVENT_USER) continue;
    if (!hwnd) continue;

    switch (ev.type) {
      case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        if (!posted_close_this_pump) {
          post_message(hwnd, 0x0010u /*WM_CLOSE*/, 0, 0);
          posted_close_this_pump = true;
        }
        break;
      case SDL_EVENT_QUIT:
        if (!posted_close_this_pump) {
          post_message(hwnd, 0x0010u /*WM_CLOSE*/, 0, 0);
          posted_close_this_pump = true;
        }
        break;
      case SDL_EVENT_WINDOW_MOUSE_LEAVE:
      case SDL_EVENT_WINDOW_FOCUS_LOST:
        win32::restore_default_cursor();
        break;
      case SDL_EVENT_MOUSE_MOTION: {
        auto [x, y] = map_sdl_coords(win, ev, ev.motion.x, ev.motion.y);
        inp.mouse_x = x;
        inp.mouse_y = y;
        int32_t cx = x, cy = y;
        uint32_t target = hit_test_mouse_target(x, y, &cx, &cy);
        if (target) post_message(target, 0x0200u /*WM_MOUSEMOVE*/, mouse_wparam(inp), pack_xy(cx, cy));
        int64_t rseq = win32::push_raw_mouse_event(
            static_cast<int32_t>(ev.motion.xrel), static_cast<int32_t>(ev.motion.yrel), 0, 0);
        post_message(hwnd, 0x00FFu /*WM_INPUT*/, 0, rseq);
        break;
      }
      case SDL_EVENT_MOUSE_BUTTON_DOWN:
      case SDL_EVENT_MOUSE_BUTTON_UP: {
        bool down = (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
        auto [x, y] = map_sdl_coords(win, ev, ev.button.x, ev.button.y);
        int32_t prev_x = inp.mouse_x, prev_y = inp.mouse_y;
        inp.mouse_x = x;
        inp.mouse_y = y;
        uint32_t wm = 0;
        uint8_t vk = 0;
        uint16_t raw_bf = 0;
        if (ev.button.button == SDL_BUTTON_LEFT) {
          vk = 0x01; wm = down ? 0x0201u : 0x0202u; raw_bf = down ? 0x0001u : 0x0002u;
        } else if (ev.button.button == SDL_BUTTON_RIGHT) {
          vk = 0x02; wm = down ? 0x0204u : 0x0205u; raw_bf = down ? 0x0004u : 0x0008u;
        } else if (ev.button.button == SDL_BUTTON_MIDDLE) {
          vk = 0x04; wm = down ? 0x0207u : 0x0208u; raw_bf = down ? 0x0010u : 0x0020u;
        }
        auto now = std::chrono::steady_clock::now();
        // Flush any stale deferred release before processing a new button press
        if (down && !g_deferred_ups.empty()) {
          while (!g_deferred_ups.empty()) {
            auto du = g_deferred_ups.front();
            g_deferred_ups.pop_front();
            if (du.vk) inp.keys[du.vk] &= static_cast<uint8_t>(~0x80u);
            int32_t ucx = du.x, ucy = du.y;
            uint32_t utgt = hit_test_mouse_target(du.x, du.y, &ucx, &ucy);
            if (du.wm && utgt) post_message(utgt, du.wm, mouse_wparam(inp), pack_xy(ucx, ucy));
            if (du.raw_bf) post_message(hwnd, 0x00FFu /*WM_INPUT*/, 0, win32::push_raw_mouse_event(0, 0, du.raw_bf, 0));
          }
        }
        // If UP arrives within <32ms of DOWN (e.g. touchscreen tap drained inside `while (PeekMessage)`),
        // defer UP briefly so polling games (`DirectInput8::GetDeviceState`, `GetAsyncKeyState`) see DOWN!
        if (!down && vk == 0x01 && (now - g_last_lbtn_down) < std::chrono::milliseconds(32)) {
          g_deferred_ups.push_back(DeferredMouseUp{vk, wm, raw_bf, x, y, g_last_lbtn_down + std::chrono::milliseconds(32)});
          return;
        }
        if (down && vk == 0x01) {
          g_last_lbtn_down = now;
        }
        int32_t cx = x, cy = y;
        uint32_t target = hit_test_mouse_target(x, y, &cx, &cy);
        if (down && target && (x != prev_x || y != prev_y)) {
          post_message(target, 0x0200u /*WM_MOUSEMOVE*/, mouse_wparam(inp), pack_xy(cx, cy));
        }
        if (vk) {
          if (down) {
            if (!(inp.keys[vk] & 0x80u)) __atomic_store_n(&inp.async_pressed[vk], 1u, __ATOMIC_RELEASE);
            inp.keys[vk] |= 0x80u;
          } else {
            inp.keys[vk] &= static_cast<uint8_t>(~0x80u);
          }
        }
        if (wm && target) post_message(target, wm, mouse_wparam(inp), pack_xy(cx, cy));
        if (raw_bf) post_message(hwnd, 0x00FFu /*WM_INPUT*/, 0, win32::push_raw_mouse_event(0, 0, raw_bf, 0));
        return;
      }
      case SDL_EVENT_MOUSE_WHEEL: {
        int16_t delta = static_cast<int16_t>(ev.wheel.y * 120.0f);
        uint64_t wp = (static_cast<uint64_t>(static_cast<uint16_t>(delta)) << 16) | mouse_wparam(inp);
        post_message(hwnd, 0x020Au /*WM_MOUSEWHEEL*/, wp, pack_xy(inp.mouse_x, inp.mouse_y));
        post_message(hwnd, 0x00FFu /*WM_INPUT*/, 0, win32::push_raw_mouse_event(0, 0, 0x0400u, delta));
        break;
      }
      case SDL_EVENT_KEY_DOWN:
      case SDL_EVENT_KEY_UP: {
        bool down = (ev.type == SDL_EVENT_KEY_DOWN);
        uint8_t vk = win32::sdl_scancode_to_vk(ev.key.scancode);
        if (vk) {
          set_vk_with_lr(inp, vk, down);
          bool is_e0 = false;
          uint16_t ps2 = win32::sdl_scancode_to_ps2(ev.key.scancode, &is_e0);
          int64_t lp = 1LL | (static_cast<int64_t>(ps2) << 16) |
                       (is_e0 ? (1LL << 24) : 0LL) |
                       (ev.key.repeat ? (1LL << 30) : 0LL) |
                       (down ? 0LL : ((1LL << 30) | (1LL << 31)));
          post_message(hwnd, down ? 0x0100u : 0x0101u, vk, lp);
          post_message(hwnd, 0x00FFu /*WM_INPUT*/, 0, win32::push_raw_key_event(vk, ps2, is_e0, down));
          return;
        }
        break;
      }
      case SDL_EVENT_TEXT_INPUT: {
        if (ev.text.text) {
          std::u16string u16 = utf::utf8_to_utf16(ev.text.text);
          for (char16_t ch : u16) {
            post_message(hwnd, 0x0102u /*WM_CHAR*/, static_cast<uint64_t>(ch), 1);
          }
        }
        break;
      }
      case SDL_EVENT_GAMEPAD_ADDED:
      case SDL_EVENT_GAMEPAD_REMOVED:
        win32::xinput_refresh_gamepads();
        post_message(hwnd, 0x0219u /*WM_DEVICECHANGE*/, 0x0007u, 0);
        break;
      case SDL_EVENT_WINDOW_FOCUS_GAINED:
        post_message(hwnd, 0x001Cu /*WM_ACTIVATEAPP*/, 1, 0);
        post_message(hwnd, 0x0006u /*WM_ACTIVATE*/, 1, 0);
        post_message(hwnd, 0x0007u /*WM_SETFOCUS*/, 0, 0);
        break;
      case SDL_EVENT_WINDOW_RESIZED:
      case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED: {
        if (win) {
          uint32_t style = static_cast<uint32_t>(get_window_long_ptr(hwnd, -16));
          bool has_logical_ren = (SDL_GetRenderer(win) != nullptr);
          bool is_fs = (SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN) != 0;
          // Preserve fixed-size 32-bit VN client rects (SDL_Renderer OR non-resizable D3D9/D3D11)
          // so `GetClientRect` and `map_sdl_coords` match the game's backbuffer 1:1 on Android fullscreen!
          bool fixed_vn32 = win32::Runtime::instance().is_32bit_process() && ((style & 0x00040000u) == 0);
          if ((!has_logical_ren && is_fs && !fixed_vn32) || (style & 0x00040000u)) {
            int pw = ev.window.data1, ph = ev.window.data2;
            SDL_GetWindowSizeInPixels(win, &pw, &ph);
            int32_t vw = pw, vh = ph;
            clamp_virtual_display_size(pw, ph, &vw, &vh);
            if (vw >= 160 && vh >= 120) {
              set_window_pos(hwnd, 0, 0, vw, vh, 0x0002u /*SWP_NOMOVE*/);
              post_message(hwnd, 0x0005u /*WM_SIZE*/, 0, pack_xy(vw, vh));
              post_message(hwnd, 0x0232u /*WM_EXITSIZEMOVE*/, 0, 0);
            }
          }
        }
        break;
      }
      default:
        break;
    }
  }

  // Drain decoupled Android touch buttons, 2-finger RMB/wheel & PC Mini-Keyboard for BOTH PE64 and PE32!
  static std::vector<win32::VirtualInputEvent> s_vraw;
  static std::deque<win32::VirtualInputEvent>  s_vq;
  if (win32::drain_virtual_input_events(s_vraw)) {
    for (const auto& e : s_vraw) s_vq.push_back(e);
  }
  if (hwnd && !s_vq.empty()) {
    int32_t tw = 1280, th = 720;
    get_effective_target_size(&tw, &th);
    while (!s_vq.empty()) {
      auto iv = s_vq.front();
      s_vq.pop_front();
      if (iv.kind == win32::VirtualInputEvent::Key) {
        uint8_t vk = iv.vk;
        set_vk_with_lr(inp, vk, iv.pressed);
        bool e0 = false;
        uint16_t sc = win32::vk_to_ps2_scancode(vk, &e0);
        int64_t lp = 1LL | (static_cast<int64_t>(sc) << 16) |
                     (e0 ? (1LL << 24) : 0LL) | (iv.pressed ? 0LL : (3LL << 30));
        post_message(hwnd, iv.pressed ? 0x0100u : 0x0101u, vk, lp);
        if (iv.pressed && ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9') ||
                           vk == 0x20 || vk == 0x0D || vk == 0x08)) {
          bool shift = (inp.keys[0x10] & 0x80) != 0;
          uint32_t ch = (vk >= 'A' && vk <= 'Z' && !shift) ? (vk + 32u) : vk;
          post_message(hwnd, 0x0102u /*WM_CHAR*/, ch, lp);
        }
        post_message(hwnd, 0x00FFu /*WM_INPUT*/, 0, win32::push_raw_key_event(vk, sc, e0, iv.pressed));
        if (!s_vq.empty()) { kernel::notify_wait_bus(); wake_sdl_event_loop(); }
        return;
      } else if (iv.kind == win32::VirtualInputEvent::MouseBtn) {
        uint8_t vk = (iv.a == 1) ? 0x01 : (iv.a == 2) ? 0x02 : 0x04;
        if (iv.pressed) {
          if (!(inp.keys[vk] & 0x80u)) __atomic_store_n(&inp.async_pressed[vk], 1u, __ATOMIC_RELEASE);
          inp.keys[vk] |= 0x80u;
        } else {
          inp.keys[vk] &= static_cast<uint8_t>(~0x80u);
        }
        uint32_t wm = (iv.a == 1) ? (iv.pressed ? 0x0201u : 0x0202u)
                    : (iv.a == 2) ? (iv.pressed ? 0x0204u : 0x0205u)
                                  : (iv.pressed ? 0x0207u : 0x0208u);
        uint16_t bf = (iv.a == 1) ? (iv.pressed ? 0x0001u : 0x0002u)
                    : (iv.a == 2) ? (iv.pressed ? 0x0004u : 0x0008u)
                                  : (iv.pressed ? 0x0010u : 0x0020u);
        int32_t cx = inp.mouse_x, cy = inp.mouse_y;
        uint32_t target = hit_test_mouse_target(inp.mouse_x, inp.mouse_y, &cx, &cy);
        if (target) post_message(target, wm, mouse_wparam(inp), pack_xy(cx, cy));
        post_message(hwnd, 0x00FFu /*WM_INPUT*/, 0, win32::push_raw_mouse_event(0, 0, bf, 0));
        if (!s_vq.empty()) { kernel::notify_wait_bus(); wake_sdl_event_loop(); }
        return;
      } else if (iv.kind == win32::VirtualInputEvent::MouseDelta) {
        inp.mouse_x = std::clamp(inp.mouse_x + iv.a, 0, std::max(1, tw - 1));
        inp.mouse_y = std::clamp(inp.mouse_y + iv.b, 0, std::max(1, th - 1));
        int32_t cx = inp.mouse_x, cy = inp.mouse_y;
        uint32_t target = hit_test_mouse_target(inp.mouse_x, inp.mouse_y, &cx, &cy);
        if (target) post_message(target, 0x0200u /*WM_MOUSEMOVE*/, mouse_wparam(inp), pack_xy(cx, cy));
        post_message(hwnd, 0x00FFu /*WM_INPUT*/, 0, win32::push_raw_mouse_event(iv.a, iv.b, 0, 0));
      } else if (iv.kind == win32::VirtualInputEvent::MouseWheel) {
        uint64_t wp = (static_cast<uint64_t>(static_cast<uint16_t>(iv.a)) << 16) | mouse_wparam(inp);
        post_message(hwnd, 0x020Au /*WM_MOUSEWHEEL*/, wp, pack_xy(inp.mouse_x, inp.mouse_y));
        post_message(hwnd, 0x00FFu /*WM_INPUT*/, 0, win32::push_raw_mouse_event(0, 0, 0x0400u, static_cast<int16_t>(iv.a)));
      }
    }
  }
}

void inject_tas_mouse_move(int32_t x, int32_t y) {
  auto& inp = win32::live_input();
  inp.mouse_x = x;
  inp.mouse_y = y;
  int32_t cx = x, cy = y;
  if (uint32_t target = hit_test_mouse_target(x, y, &cx, &cy)) {
    post_message(target, 0x0200u /*WM_MOUSEMOVE*/, mouse_wparam(inp), pack_xy(cx, cy));
  }
}

void inject_tas_mouse_button(int button, bool down) {
  win32::inject_virtual_mouse_button(button, down);
}

void inject_tas_key(uint8_t vk, bool down) {
  win32::inject_virtual_key(vk, down);
}

} // namespace urn::wm
