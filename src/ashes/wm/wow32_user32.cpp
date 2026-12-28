#include "runtime/wow32_bridge.hpp"
#include "ashes/wm/wm_core.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/win32_types.hpp"
#include "ashes/input/input_sdl.hpp"
#include "ashes/wm/sdl_icon_cursor.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"
#include "common/win_clock.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <unistd.h>

namespace urn::win32 {

void register_wow32_user32_rect_menu();

void flush_pending_gdi_present();
uint32_t make_window_dc32(uint32_t hwnd);

namespace {

struct WNDCLASSEXW32 {
  uint32_t cbSize, style, lpfnWndProc;
  int32_t  cbClsExtra, cbWndExtra;
  uint32_t hInstance, hIcon, hCursor, hbrBackground, lpszMenuName, lpszClassName, hIconSm;
};

struct WNDCLASSW32 {
  uint32_t style, lpfnWndProc;
  int32_t  cbClsExtra, cbWndExtra;
  uint32_t hInstance, hIcon, hCursor, hbrBackground, lpszMenuName, lpszClassName;
};

struct MSG32 {
  uint32_t hwnd, message, wParam;
  int32_t  lParam;
  uint32_t time;
  int32_t  pt_x, pt_y;
};

struct RECT32 { int32_t left, top, right, bottom; };

std::string resolve_class32(uint32_t ptr_or_atom) {
  if (ptr_or_atom == 0) return {};
  if (ptr_or_atom < 0x10000u) return wm::resolve_atom_class_name(static_cast<uint16_t>(ptr_or_atom));
  auto* ws = static_cast<LPCWSTR>(p32(ptr_or_atom));
  return utf::wstr_to_lower_utf8(ws);
}

std::string resolve_prop_key32(uint32_t ptr_or_atom) {
  if (ptr_or_atom < 0x10000u) return "#" + std::to_string(ptr_or_atom);
  auto* ws = static_cast<LPCWSTR>(p32(ptr_or_atom));
  return utf::wstr_to_lower_utf8(ws);
}

uint32_t u32_32_RegisterClassExW(const uint32_t* a, cpu::Guest32Regs*) {
  auto* wc = static_cast<const WNDCLASSEXW32*>(p32(a[0]));
  if (!wc || !wc->lpszClassName) return 0;
  return wm::register_window_class(resolve_class32(wc->lpszClassName), wc->lpfnWndProc, /*is_32bit=*/true);
}

uint32_t u32_32_RegisterClassW(const uint32_t* a, cpu::Guest32Regs*) {
  auto* wc = static_cast<const WNDCLASSW32*>(p32(a[0]));
  if (!wc || !wc->lpszClassName) return 0;
  return wm::register_window_class(resolve_class32(wc->lpszClassName), wc->lpfnWndProc, /*is_32bit=*/true);
}

uint32_t u32_32_UnregisterClassW(const uint32_t* a, cpu::Guest32Regs*) {
  return wm::unregister_window_class(resolve_class32(a[0])) ? 1u : 0u;
}

uint32_t u32_32_GetClassInfoExW(const uint32_t* a, cpu::Guest32Regs*) {
  uint64_t proc = 0;
  if (!wm::get_window_class_info(resolve_class32(a[1]), &proc)) {
    cpu::set_last_error(1411);
    return 0;
  }
  if (a[2]) {
    auto* wc = static_cast<WNDCLASSEXW32*>(p32(a[2]));
    wc->lpfnWndProc = static_cast<uint32_t>(proc);
    wc->hInstance = a[0];
  }
  return 1;
}

uint32_t u32_32_GetClassInfoExA(const uint32_t* a, cpu::Guest32Regs*) {
  std::string cls;
  if (a[1] != 0) {
    cls = (a[1] < 0x10000u)
        ? wm::resolve_atom_class_name(static_cast<uint16_t>(a[1]))
        : utf::ascii_lower(utf::ansi_to_utf8(static_cast<const char*>(p32(a[1]))));
  }
  uint64_t proc = 0;
  if (!wm::get_window_class_info(cls, &proc)) {
    cpu::set_last_error(1411);
    return 0;
  }
  if (a[2]) {
    auto* wc = static_cast<WNDCLASSEXW32*>(p32(a[2]));
    wc->lpfnWndProc = static_cast<uint32_t>(proc);
    wc->hInstance = a[0];
  }
  return 1;
}

uint32_t u32_32_GetClassNameW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || static_cast<int32_t>(a[2]) <= 0) return 0;
  std::string cname = wm::get_window_class_name(a[0]);
  if (cname.empty() && !wm::is_window(a[0])) return 0;
  std::u16string w = utf::utf8_to_utf16(cname);
  int32_t copy = std::min<int32_t>(static_cast<int32_t>(a[2]) - 1, static_cast<int32_t>(w.size()));
  if (copy > 0) std::memcpy(p32(a[1]), w.data(), static_cast<size_t>(copy) * 2);
  static_cast<char16_t*>(p32(a[1]))[copy] = 0;
  return static_cast<uint32_t>(copy);
}

uint32_t u32_32_CreateWindowExW(const uint32_t* a, cpu::Guest32Regs*) {
  wm::WindowCreateSpec spec{};
  spec.is_32bit     = true;
  spec.ex_style     = a[0];
  spec.raw_class32  = a[1];
  spec.class_lower  = resolve_class32(a[1]);
  spec.raw_title32  = a[2];
  if (a[2]) {
    auto* ts = static_cast<LPCWSTR>(p32(a[2]));
    spec.title_utf8 = utf::wstr_to_utf8(ts);
  }
  spec.style        = a[3];
  spec.x            = static_cast<int32_t>(a[4]);
  spec.y            = static_cast<int32_t>(a[5]);
  spec.width        = static_cast<int32_t>(a[6]);
  spec.height       = static_cast<int32_t>(a[7]);
  spec.parent_hwnd  = a[8];
  spec.menu         = a[9];
  spec.hinstance    = a[10];
  spec.create_param = a[11];
  return wm::create_window(spec);
}

uint32_t u32_32_DestroyWindow(const uint32_t* a, cpu::Guest32Regs*) {
  wm::destroy_window(a[0]);
  return 1;
}

uint32_t u32_32_GetWindowTextW(const uint32_t* a, cpu::Guest32Regs*);

uint32_t u32_32_DefWindowProcW(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1] == 0x000Cu /*WM_SETTEXT*/) {
    auto* ws = a[3] ? static_cast<LPCWSTR>(p32(a[3])) : nullptr;
    wm::set_window_text(a[0], utf::wstr_to_utf8(ws));
    return 1;
  }
  if (a[1] == 0x000Du /*WM_GETTEXT*/) {
    uint32_t ga[3] = {a[0], a[3], a[2]};
    return u32_32_GetWindowTextW(ga, nullptr);
  }
  if (a[1] == 0x000Eu /*WM_GETTEXTLENGTH*/) {
    return static_cast<uint32_t>(utf::utf8_to_utf16(wm::get_window_text(a[0])).size());
  }
  return static_cast<uint32_t>(wm::def_window_proc(a[0], a[1], a[2], static_cast<int32_t>(a[3])));
}

uint32_t u32_32_CallWindowProcW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return u32_32_DefWindowProcW(a + 1, nullptr);
  uint32_t args[4] = {a[1], a[2], a[3], a[4]};
  return cpu::call_guest32(a[0], args, 4);
}

uint32_t u32_32_SendMessageW(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(wm::send_message(a[0], a[1], a[2], static_cast<int32_t>(a[3])));
}
uint32_t u32_32_PostMessageW(const uint32_t* a, cpu::Guest32Regs*) {
  return wm::post_message(a[0], a[1], a[2], static_cast<int32_t>(a[3])) ? 1u : 0u;
}
uint32_t u32_32_PostQuitMessage(const uint32_t* a, cpu::Guest32Regs*) {
  int32_t code = static_cast<int32_t>(a[0]);
  wm::post_quit_message(code);
  wm::arm_exit_watchdog(code);
  return 0;
}

void to_msg32(const wm::UnifiedMsg& um, MSG32* out) {
  if (!out) return;
  out->hwnd    = um.hwnd;
  out->message = um.message;
  out->wParam  = static_cast<uint32_t>(um.wParam);
  out->lParam  = static_cast<int32_t>(um.lParam);
  out->time    = um.time;
  out->pt_x    = um.pt_x;
  out->pt_y    = um.pt_y;
}

uint32_t u32_32_PeekMessageW(const uint32_t* a, cpu::Guest32Regs*) {
  wm::UnifiedMsg um{};
  if (!wm::peek_message(&um, a[1], a[2], a[3], a[4])) return 0;
  if (a[0]) to_msg32(um, static_cast<MSG32*>(p32(a[0])));
  return 1;
}

uint32_t u32_32_GetMessageW(const uint32_t* a, cpu::Guest32Regs*) {
  wm::UnifiedMsg um{};
  bool cont = wm::get_message(&um, a[1], a[2], a[3]);
  if (a[0]) to_msg32(um, static_cast<MSG32*>(p32(a[0])));
  return cont ? 1u : 0u;
}

uint32_t u32_32_TranslateMessage(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t u32_32_DispatchMessageW(const uint32_t* a, cpu::Guest32Regs*) {
  const auto* m = static_cast<const MSG32*>(p32(a[0]));
  if (!m) return 0;
  wm::UnifiedMsg um{m->hwnd, m->message, m->wParam, m->lParam, m->time, m->pt_x, m->pt_y};
  return static_cast<uint32_t>(wm::dispatch_message(um, /*is_32bit_caller=*/true));
}

uint32_t u32_32_WaitMessage(const uint32_t*, cpu::Guest32Regs*) {
  wm::wait_message();
  return 1;
}

uint32_t msg_wait32_common(uint32_t count, uint32_t h32_va, bool wait_all, uint32_t ms) {
  void* h64[64]{};
  if (count > 0 && count <= 64 && h32_va) {
    const auto* raw = static_cast<const uint32_t*>(p32(h32_va));
    for (uint32_t i = 0; i < count; ++i) h64[i] = unwrap_h32(raw[i]);
  }
  return wm::msg_wait_multiple(std::min<uint32_t>(count, 64u), h64, wait_all, ms);
}

uint32_t u32_32_MsgWaitForMultipleObjects(const uint32_t* a, cpu::Guest32Regs*) {
  return msg_wait32_common(a[0], a[1], a[2] != 0, a[3]);
}
uint32_t u32_32_MsgWaitForMultipleObjectsEx(const uint32_t* a, cpu::Guest32Regs*) {
  return msg_wait32_common(a[0], a[1], (a[4] & 1u) != 0, a[2]);
}

uint32_t u32_32_ShowWindow(const uint32_t* a, cpu::Guest32Regs*) {
  wm::show_window(a[0], static_cast<int32_t>(a[1]));
  return 1;
}
uint32_t u32_32_GetWindowLongW(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(wm::get_window_long_ptr(a[0], static_cast<int32_t>(a[1])));
}
uint32_t u32_32_SetWindowLongW(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(wm::set_window_long_ptr(a[0], static_cast<int32_t>(a[1]), a[2]));
}
uint32_t u32_32_GetClientRect(const uint32_t* a, cpu::Guest32Regs*) {
  auto* r = static_cast<RECT32*>(p32(a[1]));
  if (!r) return 0;
  int32_t w = 1280, h = 720;
  wm::get_client_rect(a[0], &w, &h);
  *r = RECT32{0, 0, w, h};
  return 1;
}
uint32_t u32_32_GetWindowRect(const uint32_t* a, cpu::Guest32Regs*) {
  auto* r = static_cast<RECT32*>(p32(a[1]));
  if (!r) return 0;
  int32_t l = 0, t = 0, rr = 1280, b = 720;
  wm::get_window_rect(a[0], &l, &t, &rr, &b);
  *r = RECT32{l, t, rr, b};
  return 1;
}
uint32_t u32_32_SetWindowPos(const uint32_t* a, cpu::Guest32Regs*) {
  wm::set_window_pos(a[0], static_cast<int32_t>(a[2]), static_cast<int32_t>(a[3]),
                     static_cast<int32_t>(a[4]), static_cast<int32_t>(a[5]), a[6]);
  return 1;
}
uint32_t u32_32_MoveWindow(const uint32_t* a, cpu::Guest32Regs*) {
  wm::set_window_pos(a[0], static_cast<int32_t>(a[1]), static_cast<int32_t>(a[2]),
                     static_cast<int32_t>(a[3]), static_cast<int32_t>(a[4]), 0);
  return 1;
}
uint32_t u32_32_SetWindowTextW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 1;
  auto* ws = static_cast<LPCWSTR>(p32(a[1]));
  std::string s = utf::wstr_to_utf8(ws);
  if (!wm::set_window_text(a[0], s) && !s.empty()) {
    URN_INFO("user32", "DialogControl SetWindowTextW(hwnd=0x%x): %s", a[0], s.c_str());
    wm::dlg_note_control_text(a[0], s);
  }
  return 1;
}
uint32_t u32_32_GetWindowTextW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || static_cast<int32_t>(a[2]) <= 0 || !wm::is_window(a[0])) return 0;
  std::u16string w = utf::utf8_to_utf16(wm::get_window_text(a[0]));
  int32_t copy = std::min<int32_t>(static_cast<int32_t>(a[2]) - 1, static_cast<int32_t>(w.size()));
  if (copy > 0) std::memcpy(p32(a[1]), w.data(), static_cast<size_t>(copy) * 2);
  static_cast<char16_t*>(p32(a[1]))[copy] = 0;
  return static_cast<uint32_t>(copy);
}

uint32_t u32_32_GetSystemMetrics(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(wm::get_system_metric(static_cast<int32_t>(a[0])));
}
uint32_t u32_32_GetSysColor(const uint32_t* a, cpu::Guest32Regs*)      { return wm::get_sys_color(a[0]); }
uint32_t u32_32_GetSysColorBrush(const uint32_t* a, cpu::Guest32Regs*) { return 0x006D0080u + (a[0] & 0x3Fu); }

uint32_t u32_32_MessageBoxW(const uint32_t* a, cpu::Guest32Regs*) {
  std::string text = wstr32_to_utf8(a[1]);
  std::string cap  = wstr32_to_utf8(a[2]);
  return static_cast<uint32_t>(wm::show_message_box(a[0], text, cap, a[3]));
}

uint32_t u32_32_GetKeyState(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t vk = a[0];
  return (vk < 256u && (live_input().keys[vk] & 0x80)) ? 0x8000u : 0u;
}
uint32_t u32_32_GetAsyncKeyState(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t vk = a[0];
  if (vk >= 256u) return 0u;
  auto& inp = live_input();
  uint32_t res = (inp.keys[vk] & 0x80u) ? 0x8000u : 0u;
  if (__atomic_exchange_n(&inp.async_pressed[vk], 0u, __ATOMIC_ACQ_REL)) res |= 0x0001u;
  return res;
}
uint32_t u32_32_GetKeyboardState(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0]) std::memcpy(p32(a[0]), live_input().keys, 256);
  return 1;
}
uint32_t u32_32_GetCursorPos(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0]) {
    auto* pt = static_cast<int32_t*>(p32(a[0]));
    wm::get_cursor_screen_pos(&pt[0], &pt[1]);
  }
  return 1;
}
uint32_t u32_32_SetCursorPos(const uint32_t* a, cpu::Guest32Regs*) {
  wm::set_cursor_screen_pos(static_cast<int32_t>(a[0]), static_cast<int32_t>(a[1]));
  return 1;
}
uint32_t u32_32_ScreenToClient(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  int32_t ox = 0, oy = 0;
  wm::get_window_screen_origin(a[0], &ox, &oy);
  auto* pt = static_cast<int32_t*>(p32(a[1]));
  pt[0] -= ox;
  pt[1] -= oy;
  return 1;
}
uint32_t u32_32_ClientToScreen(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  int32_t ox = 0, oy = 0;
  wm::get_window_screen_origin(a[0], &ox, &oy);
  auto* pt = static_cast<int32_t*>(p32(a[1]));
  pt[0] += ox;
  pt[1] += oy;
  return 1;
}
uint32_t u32_32_MapWindowPoints(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2] || a[3] == 0) return 0;
  int32_t fx = 0, fy = 0, tx = 0, ty = 0;
  if (a[0]) wm::get_window_screen_origin(a[0], &fx, &fy);
  if (a[1]) wm::get_window_screen_origin(a[1], &tx, &ty);
  int32_t dx = fx - tx, dy = fy - ty;
  auto* pts = static_cast<int32_t*>(p32(a[2]));
  for (uint32_t i = 0; i < a[3]; ++i) {
    pts[i * 2 + 0] += dx;
    pts[i * 2 + 1] += dy;
  }
  return (static_cast<uint32_t>(static_cast<int16_t>(dx)) & 0xFFFFu) |
         ((static_cast<uint32_t>(static_cast<int16_t>(dy)) & 0xFFFFu) << 16);
}

uint32_t u32_32_LoadCursorW(const uint32_t* a, cpu::Guest32Regs*) { return load_system_cursor_handle(a[1]); }
uint32_t u32_32_LoadIconW(const uint32_t*, cpu::Guest32Regs*)     { return 0x00003002u; }
uint32_t u32_32_LoadImageW(const uint32_t*, cpu::Guest32Regs*)    { return 0x00003003u; }
uint32_t u32_32_SetCursor(const uint32_t* a, cpu::Guest32Regs*)   { return apply_cursor_handle(a[0]); }
uint32_t u32_32_ShowCursor(const uint32_t* a, cpu::Guest32Regs*)  { return static_cast<uint32_t>(wm::show_cursor(a[0] != 0)); }
uint32_t u32_32_GetDC(const uint32_t* a, cpu::Guest32Regs*)       { return make_window_dc32(a[0]); }
uint32_t u32_32_ReleaseDC(const uint32_t*, cpu::Guest32Regs*)     { return 1; }
uint32_t u32_32_GetDesktopWindow(const uint32_t*, cpu::Guest32Regs*) { return 0x0000DE50u; }

uint32_t u32_32_IsWindow(const uint32_t* a, cpu::Guest32Regs*)        { return wm::is_window(a[0]) ? 1u : 0u; }
uint32_t u32_32_IsWindowVisible(const uint32_t* a, cpu::Guest32Regs*) { return wm::is_window_visible(a[0]) ? 1u : 0u; }
uint32_t u32_32_IsWindowEnabled(const uint32_t* a, cpu::Guest32Regs*) { return wm::is_window_enabled(a[0]) ? 1u : 0u; }
uint32_t u32_32_EnableWindow(const uint32_t* a, cpu::Guest32Regs*)    { return wm::enable_window(a[0], a[1] != 0) ? 1u : 0u; }
uint32_t u32_32_IsIconic(const uint32_t* a, cpu::Guest32Regs*)        { return wm::is_window_iconic(a[0]) ? 1u : 0u; }
uint32_t u32_32_IsZoomed(const uint32_t* a, cpu::Guest32Regs*)        { return wm::is_window_zoomed(a[0]) ? 1u : 0u; }

uint32_t u32_32_GetActiveWindow(const uint32_t*, cpu::Guest32Regs*)   { return wm::get_focus_hwnd(); }
uint32_t u32_32_SetFocus(const uint32_t* a, cpu::Guest32Regs*)        { return wm::set_focus_hwnd(a[0]); }
uint32_t u32_32_BringWindowToTop(const uint32_t* a, cpu::Guest32Regs*){ wm::set_focus_hwnd(a[0]); return 1; }
uint32_t u32_32_GetCapture(const uint32_t*, cpu::Guest32Regs*)        { return wm::get_capture_hwnd(); }
uint32_t u32_32_SetCapture(const uint32_t* a, cpu::Guest32Regs*)      { return wm::set_capture_hwnd(a[0]); }
uint32_t u32_32_ReleaseCapture(const uint32_t*, cpu::Guest32Regs*)    { wm::release_capture_hwnd(); return 1; }
uint32_t u32_32_WindowFromPoint(const uint32_t* a, cpu::Guest32Regs*) {
  int32_t px = 0, py = 0;
  wm::get_window_screen_origin(wm::primary_hwnd(), &px, &py);
  return wm::hit_test_mouse_target(static_cast<int32_t>(a[0]) - px,
                                   static_cast<int32_t>(a[1]) - py, nullptr, nullptr);
}
uint32_t u32_32_GetParent(const uint32_t* a, cpu::Guest32Regs*)       { return wm::get_parent(a[0]); }
uint32_t u32_32_GetWindow(const uint32_t*, cpu::Guest32Regs*)         { return 0; }
uint32_t u32_32_GetLastActivePopup(const uint32_t* a, cpu::Guest32Regs*) { return a[0]; }

uint32_t u32_32_UpdateWindow(const uint32_t* a, cpu::Guest32Regs*)   { wm::update_window_now(a[0]); return 1; }
uint32_t u32_32_InvalidateRect(const uint32_t* a, cpu::Guest32Regs*) { wm::invalidate_window(a[0]); return 1; }
uint32_t u32_32_RedrawWindow(const uint32_t* a, cpu::Guest32Regs*) {
  wm::invalidate_window(a[0]);
  if (a[3] & 0x0100u /*RDW_UPDATENOW*/) wm::update_window_now(a[0]);
  return 1;
}
uint32_t u32_32_BeginPaint(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t hdc = make_window_dc32(a[0]);
  if (a[1]) {
    auto* ps = static_cast<uint32_t*>(p32(a[1]));
    std::memset(ps, 0, 64);
    int32_t w = 1280, h = 720;
    wm::get_client_rect(a[0], &w, &h);
    ps[0] = hdc; // hdc
    ps[1] = 1u;  // fErase
    ps[2] = 0u;  // rcPaint.left
    ps[3] = 0u;  // rcPaint.top
    ps[4] = static_cast<uint32_t>(std::max(1, w)); // rcPaint.right
    ps[5] = static_cast<uint32_t>(std::max(1, h)); // rcPaint.bottom
  }
  return hdc;
}
uint32_t u32_32_EndPaint(const uint32_t*, cpu::Guest32Regs*) {
  flush_pending_gdi_present();
  return 1;
}

uint32_t u32_32_SetTimer(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(wm::set_timer(a[0], a[1], a[2], a[3], /*is_32bit=*/true));
}
uint32_t u32_32_KillTimer(const uint32_t* a, cpu::Guest32Regs*) {
  return wm::kill_timer(a[0], a[1]) ? 1u : 0u;
}

uint32_t u32_32_GetWindowThreadProcessId(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = static_cast<uint32_t>(getpid());
  return wm::get_window_owner_tid(a[0]);
}
uint32_t u32_32_GetMessageTime(const uint32_t*, cpu::Guest32Regs*) { return urn::win_tick_ms32(); }
uint32_t u32_32_GetMessagePos(const uint32_t*, cpu::Guest32Regs*) {
  int32_t x = 0, y = 0;
  wm::get_cursor_screen_pos(&x, &y);
  return (static_cast<uint32_t>(x) & 0xFFFFu) | ((static_cast<uint32_t>(y) & 0xFFFFu) << 16);
}

uint32_t u32_32_GetPropW(const uint32_t* a, cpu::Guest32Regs*) {
  return a[1] ? static_cast<uint32_t>(wm::get_prop(a[0], resolve_prop_key32(a[1]))) : 0u;
}
uint32_t u32_32_SetPropW(const uint32_t* a, cpu::Guest32Regs*) {
  return (a[1] && wm::set_prop(a[0], resolve_prop_key32(a[1]), a[2])) ? 1u : 0u;
}
uint32_t u32_32_RemovePropW(const uint32_t* a, cpu::Guest32Regs*) {
  return a[1] ? static_cast<uint32_t>(wm::remove_prop(a[0], resolve_prop_key32(a[1]))) : 0u;
}

uint32_t u32_32_EnumWindows(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  wm::enum_all_windows(/*is_32bit=*/true, a[0], a[1]);
  return 1;
}
uint32_t u32_32_FindWindowW(const uint32_t* a, cpu::Guest32Regs*) {
  return a[0] ? wm::find_window_by_class(resolve_class32(a[0])) : 0u;
}
uint32_t u32_32_RegisterWindowMessageW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* ws = static_cast<LPCWSTR>(p32(a[0]));
  return wm::register_window_message(utf::wstr_to_utf8(ws));
}
uint32_t u32_32_GetWindowPlacement(const uint32_t* a, cpu::Guest32Regs*) {
  return wm::get_window_placement(a[0], static_cast<uint32_t*>(p32(a[1]))) ? 1u : 0u;
}
uint32_t u32_32_SetWindowPlacement(const uint32_t* a, cpu::Guest32Regs*) {
  return wm::set_window_placement(a[0], static_cast<const uint32_t*>(p32(a[1]))) ? 1u : 0u;
}
uint32_t u32_32_Ret0(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t u32_32_Ret1(const uint32_t*, cpu::Guest32Regs*) { return 1; }

} // namespace

void* get_primary_sdl_window32() { return wm::primary_sdl_window(); }
void  post_wow32_message(uint32_t hwnd, uint32_t msg, uint32_t wp, int32_t lp) { wm::post_message(hwnd, msg, wp, lp); }
void  post_wow32_thread_message(uint32_t tid, uint32_t msg, uint32_t wp, int32_t lp) { wm::post_thread_message(tid, msg, wp, lp); }
bool  has_wow32_queued_messages() { return wm::has_queued_messages(); }

void register_wow32_user32() {
  register_wow32_user32_rect_menu();
  reg32_custom("user32.dll", "RegisterClassExW",           1, u32_32_RegisterClassExW);
  reg32_custom("user32.dll", "RegisterClassW",             1, u32_32_RegisterClassW);
  reg32_custom("user32.dll", "UnregisterClassW",           2, u32_32_UnregisterClassW);
  reg32_custom("user32.dll", "GetClassInfoExW",            3, u32_32_GetClassInfoExW);
  reg32_custom("user32.dll", "GetClassInfoW",              3, u32_32_GetClassInfoExW);
  reg32_custom("user32.dll", "GetClassInfoExA",            3, u32_32_GetClassInfoExA);
  reg32_custom("user32.dll", "GetClassInfoA",              3, u32_32_GetClassInfoExA);
  reg32_fwd("user32.dll",    "EnumDisplayDevicesA",        4);
  reg32_fwd("user32.dll",    "EnumDisplayDevicesW",        4);
  reg32_custom("user32.dll", "GetGuiResources",            2, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 16u; });
  reg32_custom("user32.dll", "GetClassNameW",              3, u32_32_GetClassNameW);
  reg32_custom("user32.dll", "GetClassLongW",              2, u32_32_Ret0);
  reg32_custom("user32.dll", "SetClassLongW",              3, u32_32_Ret0);
  reg32_custom("user32.dll", "CreateWindowExW",           12, u32_32_CreateWindowExW);
  reg32_custom("user32.dll", "DestroyWindow",              1, u32_32_DestroyWindow);
  reg32_custom("user32.dll", "DefWindowProcW",             4, u32_32_DefWindowProcW);
  reg32_custom("user32.dll", "CallWindowProcW",            5, u32_32_CallWindowProcW);
  reg32_custom("user32.dll", "SendMessageW",               4, u32_32_SendMessageW);
  reg32_custom("user32.dll", "PostMessageW",               4, u32_32_PostMessageW);
  reg32_custom("user32.dll", "PostQuitMessage",            1, u32_32_PostQuitMessage);
  reg32_custom("user32.dll", "PeekMessageW",               5, u32_32_PeekMessageW);
  reg32_custom("user32.dll", "GetMessageW",                4, u32_32_GetMessageW);
  reg32_custom("user32.dll", "TranslateMessage",           1, u32_32_TranslateMessage);
  reg32_custom("user32.dll", "DispatchMessageW",           1, u32_32_DispatchMessageW);
  reg32_custom("user32.dll", "WaitMessage",                0, u32_32_WaitMessage);
  reg32_custom("user32.dll", "MsgWaitForMultipleObjects",  5, u32_32_MsgWaitForMultipleObjects);
  reg32_custom("user32.dll", "MsgWaitForMultipleObjectsEx",5, u32_32_MsgWaitForMultipleObjectsEx);
  reg32_custom("user32.dll", "ShowWindow",                 2, u32_32_ShowWindow);
  reg32_custom("user32.dll", "GetWindowLongW",             2, u32_32_GetWindowLongW);
  reg32_custom("user32.dll", "SetWindowLongW",             3, u32_32_SetWindowLongW);
  reg32_custom("user32.dll", "GetClientRect",              2, u32_32_GetClientRect);
  reg32_custom("user32.dll", "GetWindowRect",              2, u32_32_GetWindowRect);
  reg32_custom("user32.dll", "SetWindowPos",               7, u32_32_SetWindowPos);
  reg32_custom("user32.dll", "MoveWindow",                 6, u32_32_MoveWindow);
  reg32_custom("user32.dll", "SetWindowTextW",             2, u32_32_SetWindowTextW);
  reg32_custom("user32.dll", "GetWindowTextW",             3, u32_32_GetWindowTextW);
  reg32_custom("user32.dll", "GetSystemMetrics",           1, u32_32_GetSystemMetrics);
  reg32_custom("user32.dll", "GetSysColor",                1, u32_32_GetSysColor);
  reg32_custom("user32.dll", "GetSysColorBrush",           1, u32_32_GetSysColorBrush);
  reg32_custom("user32.dll", "MessageBoxW",                4, u32_32_MessageBoxW);
  reg32_custom("user32.dll", "MessageBoxExW",              5, u32_32_MessageBoxW);
  reg32_custom("user32.dll", "GetKeyState",                1, u32_32_GetKeyState);
  reg32_custom("user32.dll", "GetAsyncKeyState",           1, u32_32_GetAsyncKeyState);
  reg32_custom("user32.dll", "GetKeyboardState",           1, u32_32_GetKeyboardState);
  reg32_custom("user32.dll", "GetCursorPos",               1, u32_32_GetCursorPos);
  reg32_custom("user32.dll", "SetCursorPos",               2, u32_32_SetCursorPos);
  reg32_custom("user32.dll", "ScreenToClient",             2, u32_32_ScreenToClient);
  reg32_custom("user32.dll", "ClientToScreen",             2, u32_32_ClientToScreen);
  reg32_custom("user32.dll", "GetDC",                      1, u32_32_GetDC);
  reg32_custom("user32.dll", "GetWindowDC",                1, u32_32_GetDC);
  reg32_custom("user32.dll", "ReleaseDC",                  2, u32_32_ReleaseDC);
  reg32_custom("user32.dll", "LoadCursorW",                2, u32_32_LoadCursorW);
  reg32_custom("user32.dll", "LoadIconW",                  2, u32_32_LoadIconW);
  reg32_custom("user32.dll", "LoadImageW",                 6, u32_32_LoadImageW);
  reg32_custom("user32.dll", "SetCursor",                  1, u32_32_SetCursor);
  reg32_custom("user32.dll", "ShowCursor",                 1, u32_32_ShowCursor);
  reg32_custom("user32.dll", "IsWindow",                   1, u32_32_IsWindow);
  reg32_custom("user32.dll", "IsWindowVisible",            1, u32_32_IsWindowVisible);
  reg32_custom("user32.dll", "IsWindowEnabled",            1, u32_32_IsWindowEnabled);
  reg32_custom("user32.dll", "EnableWindow",               2, u32_32_EnableWindow);
  reg32_custom("user32.dll", "IsIconic",                   1, u32_32_IsIconic);
  reg32_custom("user32.dll", "IsZoomed",                   1, u32_32_IsZoomed);
  reg32_custom("user32.dll", "GetDesktopWindow",           0, u32_32_GetDesktopWindow);
  reg32_custom("user32.dll", "GetActiveWindow",            0, u32_32_GetActiveWindow);
  reg32_custom("user32.dll", "GetForegroundWindow",        0, u32_32_GetActiveWindow);
  reg32_custom("user32.dll", "GetFocus",                   0, u32_32_GetActiveWindow);
  reg32_custom("user32.dll", "SetFocus",                   1, u32_32_SetFocus);
  reg32_custom("user32.dll", "SetActiveWindow",            1, u32_32_SetFocus);
  reg32_custom("user32.dll", "SetForegroundWindow",        1, u32_32_BringWindowToTop);
  reg32_custom("user32.dll", "BringWindowToTop",           1, u32_32_BringWindowToTop);
  reg32_custom("user32.dll", "GetCapture",                 0, u32_32_GetCapture);
  reg32_custom("user32.dll", "SetCapture",                 1, u32_32_SetCapture);
  reg32_custom("user32.dll", "ReleaseCapture",             0, u32_32_ReleaseCapture);
  reg32_custom("user32.dll", "WindowFromPoint",            2, u32_32_WindowFromPoint);
  reg32_custom("user32.dll", "MapWindowPoints",            4, u32_32_MapWindowPoints);
  reg32_custom("user32.dll", "GetParent",                  1, u32_32_GetParent);
  reg32_custom("user32.dll", "GetWindow",                  2, u32_32_GetWindow);
  reg32_custom("user32.dll", "GetLastActivePopup",         1, u32_32_GetLastActivePopup);
  reg32_custom("user32.dll", "UpdateWindow",               1, u32_32_UpdateWindow);
  reg32_custom("user32.dll", "InvalidateRect",             3, u32_32_InvalidateRect);
  reg32_custom("user32.dll", "RedrawWindow",               4, u32_32_RedrawWindow);
  reg32_custom("user32.dll", "BeginPaint",                 2, u32_32_BeginPaint);
  reg32_custom("user32.dll", "EndPaint",                   2, u32_32_EndPaint);
  reg32_custom("user32.dll", "SetTimer",                   4, u32_32_SetTimer);
  reg32_custom("user32.dll", "KillTimer",                  2, u32_32_KillTimer);
  reg32_custom("user32.dll", "GetWindowThreadProcessId",   2, u32_32_GetWindowThreadProcessId);
  reg32_custom("user32.dll", "GetMessageTime",             0, u32_32_GetMessageTime);
  reg32_custom("user32.dll", "GetMessagePos",              0, u32_32_GetMessagePos);
  reg32_custom("user32.dll", "GetPropW",                   2, u32_32_GetPropW);
  reg32_custom("user32.dll", "SetPropW",                   3, u32_32_SetPropW);
  reg32_custom("user32.dll", "RemovePropW",                2, u32_32_RemovePropW);
  reg32_custom("user32.dll", "EnumWindows",                2, u32_32_EnumWindows);
  reg32_custom("user32.dll", "FindWindowW",                2, u32_32_FindWindowW);
  reg32_custom("user32.dll", "RegisterWindowMessageW",     1, u32_32_RegisterWindowMessageW);
  reg32_custom("user32.dll", "GetWindowPlacement",         2, u32_32_GetWindowPlacement);
  reg32_custom("user32.dll", "SetWindowPlacement",         2, u32_32_SetWindowPlacement);
  reg32_custom("user32.dll", "SetWindowRgn",               3, u32_32_Ret1);
}

} // namespace urn::win32
