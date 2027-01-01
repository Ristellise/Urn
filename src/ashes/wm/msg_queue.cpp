#include "ashes/wm/wm_core.hpp"
#include "ashes/kernel/object_table.hpp"

#include "cpu/exec_backend.hpp"
#include "ashes/input/input_sdl.hpp"
#include "common/log.hpp"
#include "common/stall_trace.hpp"
#include "common/utf.hpp"
#include "common/win_clock.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace urn::wm {

namespace {

struct SentMessageReq {
  uint32_t hwnd = 0;
  uint32_t msg = 0;
  uint64_t wp = 0;
  int64_t  lp = 0;
  int64_t  result = 0;
  bool     done = false;
  std::condition_variable cv;
};

struct TimerEntry {
  uint32_t hwnd = 0;
  uint32_t owner_tid = 0;
  uint64_t id = 0;
  uint32_t interval_ms = 16;
  uint64_t callback_va = 0;
  bool     is_32bit = false;
  uint64_t next_fire_ms = 0;
};

struct ThreadMsgQueue {
  std::deque<UnifiedMsg> posted;
  std::deque<SentMessageReq*> incoming_sent;
};

std::mutex g_mq_mtx;
std::unordered_map<uint32_t, std::unique_ptr<ThreadMsgQueue>> g_tqueues;
std::vector<TimerEntry> g_timers;
std::unordered_map<std::string, uint32_t> g_reg_msgs;
uint32_t g_next_reg_msg = 0xC000u;

uint32_t cur_tid() {
  return static_cast<uint32_t>(cpu::current_teb()->ClientIdUniqueThread);
}

ThreadMsgQueue* get_tq_locked(uint32_t tid) {
  auto& ptr = g_tqueues[tid];
  if (!ptr) ptr = std::make_unique<ThreadMsgQueue>();
  return ptr.get();
}

bool matches_filter(const UnifiedMsg& m, uint32_t fh, uint32_t fmin, uint32_t fmax) {
  if (fh == 0xFFFFFFFFu) {
    if (m.hwnd != 0) return false;
  } else if (fh != 0 && m.hwnd != fh) {
    return false;
  }
  if (fmin != 0 || fmax != 0) {
    uint32_t hi = (fmax >= fmin) ? fmax : 0xFFFFFFFFu;
    if (m.message < fmin || m.message > hi) return false;
  }
  return true;
}

void drain_incoming_sent(uint32_t tid) {
  for (;;) {
    SentMessageReq* req = nullptr;
    {
      std::lock_guard<std::mutex> lk(g_mq_mtx);
      auto it = g_tqueues.find(tid);
      if (it == g_tqueues.end() || it->second->incoming_sent.empty()) break;
      req = it->second->incoming_sent.front();
      it->second->incoming_sent.pop_front();
    }
    int64_t res = invoke_wndproc(req->hwnd, req->msg, req->wp, req->lp);
    {
      std::lock_guard<std::mutex> lk(g_mq_mtx);
      req->result = res;
      req->done = true;
    }
    req->cv.notify_one();
  }
}

void fire_due_timers_for_thread(uint32_t tid) {
  uint64_t now_ms = urn::win_tick_ms64();
  auto& inp = win32::live_input();
  std::lock_guard<std::mutex> lk(g_mq_mtx);
  for (auto& tm : g_timers) {
    if (tm.owner_tid != tid || now_ms < tm.next_fire_ms) continue;
    uint32_t step = std::max<uint32_t>(1u, tm.interval_ms);
    // Preserve periodic timer cadence instead of drifting by (frame_work + wakeup_jitter) every tick!
    tm.next_fire_ms += step;
    if (tm.next_fire_ms + step <= now_ms) tm.next_fire_ms = now_ms + step;
    ThreadMsgQueue* tq = get_tq_locked(tid);
    bool dup = false;
    for (const auto& qm : tq->posted) {
      if (qm.message == 0x0113u && qm.hwnd == tm.hwnd && qm.wParam == tm.id) {
        dup = true;
        break;
      }
    }
    if (!dup) {
      uint32_t late = (now_ms > tm.next_fire_ms - step) ? static_cast<uint32_t>(now_ms - (tm.next_fire_ms - step)) : 0u;
      tq->posted.push_back(UnifiedMsg{
          tm.hwnd, 0x0113u /*WM_TIMER*/, tm.id, static_cast<int64_t>(tm.callback_va),
          static_cast<uint32_t>(now_ms), inp.mouse_x, inp.mouse_y});
      stall_trace::record(stall_trace::Kind::Timer, tm.hwnd, static_cast<uint32_t>(tm.id), step, late);
    }
  }
}

uint32_t clamp_to_next_timer_ms(uint32_t tid, uint32_t max_ms) {
  uint64_t now_ms = urn::win_tick_ms64();
  uint32_t best = max_ms;
  std::lock_guard<std::mutex> lk(g_mq_mtx);
  for (const auto& tm : g_timers) {
    if (tm.owner_tid != tid) continue;
    uint32_t rem = (tm.next_fire_ms > now_ms) ? static_cast<uint32_t>(tm.next_fire_ms - now_ms) : 0u;
    if (rem < best) best = rem;
  }
  return best;
}

void pump_for_thread(uint32_t tid) {
  drain_incoming_sent(tid);
  uint32_t prim = primary_hwnd();
  if (prim == 0 || get_window_owner_tid(prim) == tid) {
    pump_sdl_and_virtual_inputs_for_primary();
  }
  fire_due_timers_for_thread(tid);
}

void sleep_until_activity(uint32_t tid, uint64_t seq, uint32_t max_slice_ms, bool want_kernel_wakes = false) {
  uint32_t wait_ms = clamp_to_next_timer_ms(tid, max_slice_ms);
  if (wait_ms == 0) return;
  {
    std::lock_guard<std::mutex> lk(g_mq_mtx);
    ThreadMsgQueue* tq = get_tq_locked(tid);
    if (!tq->posted.empty() || !tq->incoming_sent.empty()) return;
  }

  uint32_t prim = primary_hwnd();
  bool is_sdl_thread = (prim != 0 && primary_sdl_window() != nullptr && get_window_owner_tid(prim) == tid);
  if (is_sdl_thread) {
    set_sdl_wait_active(true, want_kernel_wakes);
    // Re-check queue & wait sequence after publishing wait flag to guarantee zero missed wakeups!
    bool ready = (kernel::current_wait_seq() != seq);
    if (!ready) {
      std::lock_guard<std::mutex> lk(g_mq_mtx);
      ThreadMsgQueue* tq = get_tq_locked(tid);
      ready = !tq->posted.empty() || !tq->incoming_sent.empty();
    }
    if (!ready) {
      SDL_WaitEventTimeout(nullptr, static_cast<int>(wait_ms));
    }
    set_sdl_wait_active(false, want_kernel_wakes);
  } else {
    kernel::wait_on_bus_until(seq, std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms));
  }
}

} // namespace

int64_t send_message(uint32_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) {
  if (!is_window(hwnd)) return 0;
  uint32_t ctid = cur_tid();
  uint32_t target_tid = get_window_owner_tid(hwnd);
  if (target_tid == 0 || target_tid == ctid) {
    return invoke_wndproc(hwnd, msg, wp, lp);
  }

  SentMessageReq req{hwnd, msg, wp, lp, 0, false, {}};
  {
    std::lock_guard<std::mutex> lk(g_mq_mtx);
    get_tq_locked(target_tid)->incoming_sent.push_back(&req);
  }
  kernel::notify_wait_bus();
  wake_sdl_event_loop();

  std::unique_lock<std::mutex> lk(g_mq_mtx);
  if (!req.cv.wait_for(lk, std::chrono::milliseconds(2000), [&] { return req.done; })) {
    auto& q = get_tq_locked(target_tid)->incoming_sent;
    q.erase(std::remove(q.begin(), q.end(), &req), q.end());
    return 0;
  }
  return req.result;
}

bool post_message(uint32_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) {
  uint32_t tid = hwnd ? get_window_owner_tid(hwnd) : cur_tid();
  int32_t sx = 0, sy = 0;
  get_cursor_screen_pos(&sx, &sy);
  uint32_t q_len = 0;
  {
    std::lock_guard<std::mutex> lk(g_mq_mtx);
    auto* tq = get_tq_locked(tid);
    tq->posted.push_back(
        UnifiedMsg{hwnd, msg, wp, lp, urn::win_tick_ms32(), sx, sy});
    q_len = static_cast<uint32_t>(tq->posted.size());
  }
  stall_trace::record(stall_trace::Kind::Post, hwnd, msg, tid, q_len);
  kernel::notify_wait_bus();
  wake_sdl_event_loop();
  return true;
}

bool post_thread_message(uint32_t tid, uint32_t msg, uint64_t wp, int64_t lp) {
  if (tid == 0) tid = cur_tid();
  auto& inp = win32::live_input();
  {
    std::lock_guard<std::mutex> lk(g_mq_mtx);
    get_tq_locked(tid)->posted.push_back(
        UnifiedMsg{0, msg, wp, lp, urn::win_tick_ms32(), inp.mouse_x, inp.mouse_y});
  }
  kernel::notify_wait_bus();
  wake_sdl_event_loop();
  return true;
}

void post_quit_message(int32_t exit_code) {
  post_thread_message(cur_tid(), 0x0012u /*WM_QUIT*/, static_cast<uint64_t>(exit_code), 0);
}

bool peek_message(UnifiedMsg* out_msg, uint32_t filter_hwnd,
                  uint32_t filter_min, uint32_t filter_max, uint32_t remove_flags) {
  uint32_t tid = cur_tid();
  pump_for_thread(tid);

  {
    std::lock_guard<std::mutex> lk(g_mq_mtx);
    ThreadMsgQueue* tq = get_tq_locked(tid);
    for (auto it = tq->posted.begin(); it != tq->posted.end(); ++it) {
      if (matches_filter(*it, filter_hwnd, filter_min, filter_max)) {
        if (out_msg) *out_msg = *it;
        if (remove_flags & 1u /*PM_REMOVE*/) tq->posted.erase(it);
        return true;
      }
    }
  }

  // Synthesize WM_PAINT on BOTH PM_NOREMOVE and PM_REMOVE (Delphi/VCL/Kirikiri peeks with PM_NOREMOVE
  // before popping with PM_REMOVE!). Only clear needs_paint when PM_REMOVE is set.
  if (filter_max == 0 || (0x000Fu >= filter_min && 0x000Fu <= filter_max)) {
    uint32_t paint_hwnd = 0;
    bool consume = (remove_flags & 1u /*PM_REMOVE*/) != 0;
    if (peek_paint_needed(tid, filter_hwnd, consume, &paint_hwnd)) {
      auto& inp = win32::live_input();
      UnifiedMsg pm{paint_hwnd, 0x000Fu /*WM_PAINT*/, 0, 0,
                    urn::win_tick_ms32(), inp.mouse_x, inp.mouse_y};
      if (out_msg) *out_msg = pm;
      return true;
    }
  }
  return false;
}

bool get_message(UnifiedMsg* out_msg, uint32_t filter_hwnd, uint32_t filter_min, uint32_t filter_max) {
  uint32_t tid = cur_tid();
  for (;;) {
    uint64_t seq = kernel::current_wait_seq();
    if (peek_message(out_msg, filter_hwnd, filter_min, filter_max, 1u /*PM_REMOVE*/)) {
      return !out_msg || out_msg->message != 0x0012u /*WM_QUIT*/;
    }
    sleep_until_activity(tid, seq, 50u);
  }
}

int64_t dispatch_message(const UnifiedMsg& msg, bool is_32bit_caller) {
  // Per Win32 DispatchMessage semantics: when WM_TIMER has a non-null lParam (TIMERPROC),
  // invoke TIMERPROC(hwnd, WM_TIMER, idEvent, dwTime) instead of the window procedure.
  if (msg.message == 0x0113u /*WM_TIMER*/ && msg.lParam != 0) {
    uint64_t cb = static_cast<uint64_t>(msg.lParam);
    if (is_32bit_caller) {
      uint32_t a[4] = {msg.hwnd, msg.message, static_cast<uint32_t>(msg.wParam), msg.time};
      return static_cast<int32_t>(cpu::backend().call_guest32(static_cast<uint32_t>(cb), a, 4));
    }
    return static_cast<int64_t>(cpu::backend().call_guest64(
        cb, reinterpret_cast<uint64_t>(hwnd_to_handle(msg.hwnd)), msg.message, msg.wParam, msg.time));
  }
  return invoke_wndproc(msg.hwnd, msg.message, msg.wParam, msg.lParam);
}

void wait_message() {
  uint32_t tid = cur_tid();
  const bool trace = stall_trace::is_enabled();
  const uint64_t t0 = trace ? stall_trace::now_ns() : 0;
  uint32_t iters = 0;
  // Faithful Win32 WaitMessage(): block until a posted message, WM_TIMER, WM_PAINT,
  // or cross-thread SendMessage arrives (never return early on an empty queue!).
  for (;;) {
    ++iters;
    uint64_t seq = kernel::current_wait_seq();
    pump_for_thread(tid);
    uint32_t woke_msg = 0, q_len = 0;
    {
      std::lock_guard<std::mutex> lk(g_mq_mtx);
      auto* tq = get_tq_locked(tid);
      if (!tq->posted.empty()) {
        woke_msg = tq->posted.front().message;
        q_len = static_cast<uint32_t>(tq->posted.size());
      }
    }
    if (q_len > 0) {
      if (trace) {
        uint64_t dt_us = (stall_trace::now_ns() - t0) / 1000ULL;
        if (dt_us >= 500ULL) {
          stall_trace::record(stall_trace::Kind::WmWait, static_cast<uint32_t>(dt_us), woke_msg, q_len, iters);
        }
      }
      return;
    }
    if (peek_paint_needed(tid, 0, false, nullptr)) {
      if (trace) {
        uint64_t dt_us = (stall_trace::now_ns() - t0) / 1000ULL;
        if (dt_us >= 500ULL) {
          stall_trace::record(stall_trace::Kind::WmWait, static_cast<uint32_t>(dt_us), 0x000Fu, 0, iters);
        }
      }
      return;
    }
    sleep_until_activity(tid, seq, 50u);
  }
}

bool has_queued_messages() {
  uint32_t tid = cur_tid();
  pump_for_thread(tid);
  {
    std::lock_guard<std::mutex> lk(g_mq_mtx);
    if (!get_tq_locked(tid)->posted.empty()) return true;
  }
  return peek_paint_needed(tid, 0, false, nullptr);
}

uint64_t set_timer(uint32_t hwnd, uint64_t id, uint32_t elapse_ms, uint64_t cb_va, bool is_32bit) {
  uint64_t real_id = id ? id : 1u;
  uint32_t step = std::max<uint32_t>(1u, elapse_ms);
  uint64_t now = urn::win_tick_ms64();
  uint32_t owner = hwnd ? get_window_owner_tid(hwnd) : cur_tid();
  {
    std::lock_guard<std::mutex> lk(g_mq_mtx);
    for (auto& tm : g_timers) {
      if (tm.hwnd == hwnd && tm.id == real_id) {
        tm.owner_tid = owner;
        tm.interval_ms = step;
        tm.callback_va = cb_va;
        tm.is_32bit = is_32bit;
        tm.next_fire_ms = now + step;
        kernel::notify_wait_bus();
        wake_sdl_event_loop();
        return real_id;
      }
    }
    g_timers.push_back(TimerEntry{hwnd, owner, real_id, step, cb_va, is_32bit, now + step});
  }
  kernel::notify_wait_bus();
  wake_sdl_event_loop();
  return real_id;
}

bool kill_timer(uint32_t hwnd, uint64_t id) {
  std::lock_guard<std::mutex> lk(g_mq_mtx);
  size_t n = std::erase_if(g_timers, [&](const TimerEntry& t) {
    return t.hwnd == hwnd && t.id == id;
  });
  return n > 0;
}

uint32_t msg_wait_multiple(uint32_t count, void* const* kernel_handles,
                           bool wait_all, uint32_t timeout_ms) {
  uint32_t tid = cur_tid();
  const auto deadline = std::chrono::steady_clock::now() +
      std::chrono::milliseconds(timeout_ms == 0xFFFFFFFFu ? 0 : timeout_ms);

  for (;;) {
    uint64_t seq = kernel::current_wait_seq();

    // 1. Check sync handles first (matches Windows MsgWaitForMultipleObjects priority!)
    if (count > 0 && kernel_handles) {
      uint32_t hr = kernel::wait_multiple(count, kernel_handles, wait_all, 0);
      if (hr != 0x00000102u /*WAIT_TIMEOUT*/) return hr;
    }

    // 2. Pump sent messages / SDL / virtual touch / timers and check posted queue
    pump_for_thread(tid);
    {
      std::lock_guard<std::mutex> lk(g_mq_mtx);
      if (!get_tq_locked(tid)->posted.empty()) {
        return count; // WAIT_OBJECT_0 + nCount
      }
    }
    if (peek_paint_needed(tid, 0, false, nullptr)) {
      return count;
    }

    if (timeout_ms == 0) return 0x00000102u;
    auto now = std::chrono::steady_clock::now();
    if (timeout_ms != 0xFFFFFFFFu && now >= deadline) return 0x00000102u;

    uint32_t slice = 50u;
    if (timeout_ms != 0xFFFFFFFFu) {
      auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
      slice = static_cast<uint32_t>(std::clamp<int64_t>(rem, 1, slice));
    }
    sleep_until_activity(tid, seq, slice, count > 0);
  }
}

uint32_t register_window_message(std::string_view name) {
  if (name.empty()) return 0;
  std::string key = utf::ascii_lower(name);
  std::lock_guard<std::mutex> lk(g_mq_mtx);
  auto [it, ins] = g_reg_msgs.emplace(key, g_next_reg_msg);
  if (ins) ++g_next_reg_msg;
  return it->second;
}

} // namespace urn::wm
