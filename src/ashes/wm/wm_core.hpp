#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

struct SDL_Window;

namespace urn::wm {

struct OverlayWindowInfo {
  uint32_t hwnd = 0;
  int32_t rel_x = 0, rel_y = 0;
  int32_t width = 0, height = 0;
  uint64_t z_order = 0;
};

struct DisplayMetrics {
  int32_t mon_x = 0, mon_y = 0, mon_w = 1920, mon_h = 1080;
  int32_t work_x = 0, work_y = 0, work_w = 1920, work_h = 1080;
  int32_t hz = 60;
};

struct UnifiedMsg {
  uint32_t hwnd = 0;
  uint32_t message = 0;
  uint64_t wParam = 0;
  int64_t  lParam = 0;
  uint32_t time = 0;
  int32_t  pt_x = 0;
  int32_t  pt_y = 0;
};

struct WindowCreateSpec {
  bool is_32bit = false;
  uint32_t ex_style = 0;
  std::string class_lower;
  uint32_t raw_class32 = 0;
  uint64_t raw_class64 = 0;
  std::string title_utf8;
  uint32_t raw_title32 = 0;
  uint64_t raw_title64 = 0;
  uint32_t style = 0;
  int32_t x = 0, y = 0, width = 1280, height = 720;
  uint32_t parent_hwnd = 0;
  uint64_t menu = 0;
  uint64_t hinstance = 0;
  uint64_t create_param = 0;
};

inline void* hwnd_to_handle(uint32_t id) {
  return reinterpret_cast<void*>(static_cast<uintptr_t>(id));
}

inline uint32_t handle_to_hwnd(const void* h) {
  return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(h));
}

// SDL video init & wake hook
void ensure_sdl_video();
void set_sdl_wait_active(bool waiting, bool want_kernel_wakes = false);
void wake_sdl_event_loop();

// Class & Window management (`window_mgr.cpp`)
uint16_t    register_window_class(std::string_view class_lower, uint64_t wndproc_va, bool is_32bit);
bool        unregister_window_class(std::string_view class_lower);
bool        get_window_class_info(std::string_view class_lower, uint64_t* out_wndproc);
std::string resolve_atom_class_name(uint16_t atom);

uint32_t    create_window(const WindowCreateSpec& spec);
bool        destroy_window(uint32_t hwnd);
bool        show_window(uint32_t hwnd, int32_t cmd);
bool        is_window(uint32_t hwnd);
bool        is_window_visible(uint32_t hwnd);
bool        is_window_enabled(uint32_t hwnd);
bool        enable_window(uint32_t hwnd, bool enable);
bool        is_window_iconic(uint32_t hwnd);
bool        is_window_zoomed(uint32_t hwnd);
bool        set_window_pos(uint32_t hwnd, int32_t x, int32_t y, int32_t cx, int32_t cy, uint32_t flags);
bool        set_window_text(uint32_t hwnd, const std::string& utf8_title);
std::string get_window_text(uint32_t hwnd);
std::string get_window_class_name(uint32_t hwnd);
bool        get_client_rect(uint32_t hwnd, int32_t* out_w, int32_t* out_h);
bool        get_window_rect(uint32_t hwnd, int32_t* out_l, int32_t* out_t, int32_t* out_r, int32_t* out_b);
bool        get_window_screen_origin(uint32_t hwnd, int32_t* out_x, int32_t* out_y);
uint32_t    root_toplevel_hwnd(uint32_t hwnd);
void        get_child_offset_in_toplevel(uint32_t hwnd, int32_t* out_dx, int32_t* out_dy);
std::vector<OverlayWindowInfo> get_visible_overlay_windows();
uint32_t    hit_test_mouse_target(int32_t primary_rel_x, int32_t primary_rel_y,
                                  int32_t* out_client_x, int32_t* out_client_y);
int64_t     get_window_long_ptr(uint32_t hwnd, int32_t idx);
int64_t     set_window_long_ptr(uint32_t hwnd, int32_t idx, int64_t val);
uint32_t    get_window_owner_tid(uint32_t hwnd);
uint32_t    find_window_by_class(std::string_view class_lower);
void        enum_all_windows(bool is_32bit, uint64_t cb_va, uint64_t lparam);

uint32_t    get_parent(uint32_t hwnd);
uint32_t    set_parent(uint32_t hwnd, uint32_t new_parent);
bool        is_child(uint32_t parent, uint32_t child);
uint64_t    get_prop(uint32_t hwnd, const std::string& key);
bool        set_prop(uint32_t hwnd, const std::string& key, uint64_t val);
uint64_t    remove_prop(uint32_t hwnd, const std::string& key);

uint32_t    primary_hwnd();
uint32_t    primary_mouse_target_hwnd();
SDL_Window* primary_sdl_window();
SDL_Window* sdl_window_for_hwnd(uint32_t hwnd);
SDL_Window* ensure_sdl_window_for_gl(uint32_t hwnd);
void        notify_swapchain_size(int32_t w, int32_t h);
void        get_effective_target_size(int32_t* out_w, int32_t* out_h);
void        get_cursor_screen_pos(int32_t* out_x, int32_t* out_y);
void        set_cursor_screen_pos(int32_t screen_x, int32_t screen_y);

uint32_t    get_focus_hwnd();
uint32_t    set_focus_hwnd(uint32_t hwnd);
uint32_t    get_capture_hwnd();
uint32_t    set_capture_hwnd(uint32_t hwnd);
void        release_capture_hwnd();
int32_t     show_cursor(bool show);
bool        clip_cursor(const int32_t* rect4_or_null);
bool        is_relative_mouse_active();
bool        get_window_placement(uint32_t hwnd, uint32_t* wp11);
bool        set_window_placement(uint32_t hwnd, const uint32_t* wp11);

int64_t     invoke_wndproc(uint32_t hwnd, uint32_t msg, uint64_t wp, int64_t lp);
int64_t     def_window_proc(uint32_t hwnd, uint32_t msg, uint64_t wp, int64_t lp);
void        arm_exit_watchdog(int exit_code);
bool        peek_paint_needed(uint32_t caller_tid, uint32_t filter_hwnd, bool consume, uint32_t* out_hwnd);
void        invalidate_window(uint32_t hwnd);
void        update_window_now(uint32_t hwnd);

// Per-thread Message Queues, Timers & MsgWait (`msg_queue.cpp`)
int64_t     send_message(uint32_t hwnd, uint32_t msg, uint64_t wp, int64_t lp);
bool        post_message(uint32_t hwnd, uint32_t msg, uint64_t wp, int64_t lp);
bool        post_thread_message(uint32_t tid, uint32_t msg, uint64_t wp, int64_t lp);
void        post_quit_message(int32_t exit_code);
bool        peek_message(UnifiedMsg* out_msg, uint32_t filter_hwnd,
                         uint32_t filter_min, uint32_t filter_max, uint32_t remove_flags);
bool        get_message(UnifiedMsg* out_msg, uint32_t filter_hwnd,
                        uint32_t filter_min, uint32_t filter_max);
int64_t     dispatch_message(const UnifiedMsg& msg, bool is_32bit_caller);
void        wait_message();
bool        has_queued_messages();
uint64_t    set_timer(uint32_t hwnd, uint64_t id, uint32_t elapse_ms, uint64_t cb_va, bool is_32bit);
bool        kill_timer(uint32_t hwnd, uint64_t id);
uint32_t    msg_wait_multiple(uint32_t count, void* const* kernel_handles,
                              bool wait_all, uint32_t timeout_ms);
uint32_t    register_window_message(std::string_view name);

// SDL3 + Virtual Touch Input Pump (`sdl_pump.cpp`)
void        pump_sdl_and_virtual_inputs_for_primary();
void        inject_tas_mouse_move(int32_t x, int32_t y);
void        inject_tas_mouse_button(int button, bool down);
void        inject_tas_key(uint8_t vk, bool down);

// Display Metrics, Clipboard & Native File Dialogs (`display_clip_dlg.cpp`)
void           clamp_virtual_display_size(int32_t raw_w, int32_t raw_h, int32_t* out_w, int32_t* out_h);
DisplayMetrics query_display_metrics(SDL_Window* win = nullptr);
int32_t        get_system_metric(int32_t idx);
bool           query_enum_display_mode(uint32_t mode_num, uint32_t* out_w, uint32_t* out_h, uint32_t* out_hz);
uint32_t       get_sys_color(uint32_t idx);

// Modal Dialog, MessageBox & Dialog Control Host Core (`display_clip_dlg.cpp`)
int32_t        show_message_box(uint32_t owner_hwnd, const std::string& text,
                                const std::string& caption, uint32_t type);
int64_t        run_modal_dialog(uint32_t parent_hwnd, uint64_t dlgproc_va, int64_t init_param, bool is_32bit);
bool           end_modal_dialog(uint32_t hdlg, int64_t result);
void           dlg_set_def_id(uint32_t hdlg, uint32_t id);
void           dlg_note_control_text(uint32_t target_hwnd, const std::string& utf8_text);
bool           dlg_check_button(uint32_t hdlg, int32_t ctrl_id, uint32_t state);
bool           dlg_check_radio_button(uint32_t hdlg, int32_t first_id, int32_t last_id, int32_t check_id);
uint32_t       dlg_is_button_checked(uint32_t hdlg, int32_t ctrl_id);
int64_t        dlg_send_item_message(uint32_t hdlg, int32_t ctrl_id, uint32_t msg, uint64_t wp, int64_t lp);

} // namespace urn::wm
