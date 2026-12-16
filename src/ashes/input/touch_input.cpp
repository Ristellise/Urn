#include "ashes/input/input_sdl.hpp"
#include "ashes/kernel/object_table.hpp"
#include "ashes/wm/wm_core.hpp"

#include <atomic>
#include <deque>
#include <mutex>

namespace urn::win32 {

namespace {

std::mutex g_inj_mtx;
std::atomic<bool> g_inj_pending{false};
std::deque<VirtualInputEvent> g_inj_queue;

} // namespace

void inject_virtual_key(uint8_t vk, bool pressed) {
  {
    std::lock_guard<std::mutex> lk(g_inj_mtx);
    g_inj_queue.push_back(VirtualInputEvent{VirtualInputEvent::Key, vk, pressed, 0, 0});
  }
  g_inj_pending.store(true, std::memory_order_release);
  kernel::notify_wait_bus();
  wm::wake_sdl_event_loop();
}

void inject_virtual_mouse_button(int button, bool pressed) {
  {
    std::lock_guard<std::mutex> lk(g_inj_mtx);
    g_inj_queue.push_back(VirtualInputEvent{VirtualInputEvent::MouseBtn, 0, pressed, button, 0});
  }
  g_inj_pending.store(true, std::memory_order_release);
  kernel::notify_wait_bus();
  wm::wake_sdl_event_loop();
}

void inject_virtual_mouse_delta(int32_t dx, int32_t dy) {
  {
    std::lock_guard<std::mutex> lk(g_inj_mtx);
    g_inj_queue.push_back(VirtualInputEvent{VirtualInputEvent::MouseDelta, 0, false, dx, dy});
  }
  g_inj_pending.store(true, std::memory_order_release);
  kernel::notify_wait_bus();
  wm::wake_sdl_event_loop();
}

void inject_virtual_mouse_wheel(int16_t delta) {
  {
    std::lock_guard<std::mutex> lk(g_inj_mtx);
    g_inj_queue.push_back(VirtualInputEvent{VirtualInputEvent::MouseWheel, 0, false, delta, 0});
  }
  g_inj_pending.store(true, std::memory_order_release);
  kernel::notify_wait_bus();
  wm::wake_sdl_event_loop();
}

bool drain_virtual_input_events(std::vector<VirtualInputEvent>& out) {
  if (!g_inj_pending.load(std::memory_order_acquire)) return false;
  std::lock_guard<std::mutex> lk(g_inj_mtx);
  if (g_inj_queue.empty()) {
    g_inj_pending.store(false, std::memory_order_relaxed);
    return false;
  }
  out.assign(g_inj_queue.begin(), g_inj_queue.end());
  g_inj_queue.clear();
  g_inj_pending.store(false, std::memory_order_relaxed);
  return true;
}

} // namespace urn::win32
