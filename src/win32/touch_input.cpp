#include "win32/input_sdl.hpp"
#include "kernel/object_table.hpp"

#include <atomic>
#include <deque>
#include <mutex>

namespace urn::win32 {

namespace {

std::mutex g_inj_mtx;
std::atomic<bool> g_inj_pending{false};
std::deque<VirtualInputEvent> g_inj_queue;

} // namespace

uint16_t vk_to_ps2_scancode(uint8_t vk, bool* is_e0) {
  if (is_e0) *is_e0 = false;
  switch (vk) {
    case 0x1B: return 0x01; // Esc
    case '1': return 0x02; case '2': return 0x03; case '3': return 0x04; case '4': return 0x05;
    case '5': return 0x06; case '6': return 0x07; case '7': return 0x08; case '8': return 0x09;
    case '9': return 0x0A; case '0': return 0x0B; case 0xBD: return 0x0C; case 0xBB: return 0x0D;
    case 0x08: return 0x0E; case 0x09: return 0x0F;
    case 'Q': return 0x10; case 'W': return 0x11; case 'E': return 0x12; case 'R': return 0x13;
    case 'T': return 0x14; case 'Y': return 0x15; case 'U': return 0x16; case 'I': return 0x17;
    case 'O': return 0x18; case 'P': return 0x19; case 0xDB: return 0x1A; case 0xDD: return 0x1B;
    case 0x0D: return 0x1C;
    case 0x11: case 0xA2: return 0x1D;
    case 0xA3: if (is_e0) *is_e0 = true; return 0x1D;
    case 'A': return 0x1E; case 'S': return 0x1F; case 'D': return 0x20; case 'F': return 0x21;
    case 'G': return 0x22; case 'H': return 0x23; case 'J': return 0x24; case 'K': return 0x25;
    case 'L': return 0x26; case 0xBA: return 0x27; case 0xDE: return 0x28; case 0xC0: return 0x29;
    case 0x10: case 0xA0: return 0x2A;
    case 0xDC: return 0x2B;
    case 'Z': return 0x2C; case 'X': return 0x2D; case 'C': return 0x2E; case 'V': return 0x2F;
    case 'B': return 0x30; case 'N': return 0x31; case 'M': return 0x32;
    case 0xBC: return 0x33; case 0xBE: return 0x34; case 0xBF: return 0x35;
    case 0xA1: return 0x36;
    case 0x12: case 0xA4: return 0x38;
    case 0xA5: if (is_e0) *is_e0 = true; return 0x38;
    case 0x20: return 0x39;
    case 0x70: return 0x3B; case 0x71: return 0x3C; case 0x72: return 0x3D; case 0x73: return 0x3E;
    case 0x74: return 0x3F; case 0x75: return 0x40; case 0x76: return 0x41; case 0x77: return 0x42;
    case 0x78: return 0x43; case 0x79: return 0x44; case 0x7A: return 0x57; case 0x7B: return 0x58;
    case 0x26: if (is_e0) *is_e0 = true; return 0x48;
    case 0x25: if (is_e0) *is_e0 = true; return 0x4B;
    case 0x27: if (is_e0) *is_e0 = true; return 0x4D;
    case 0x28: if (is_e0) *is_e0 = true; return 0x50;
    case 0x24: if (is_e0) *is_e0 = true; return 0x47;
    case 0x21: if (is_e0) *is_e0 = true; return 0x49;
    case 0x23: if (is_e0) *is_e0 = true; return 0x4F;
    case 0x22: if (is_e0) *is_e0 = true; return 0x51;
    case 0x2D: if (is_e0) *is_e0 = true; return 0x52;
    case 0x2E: if (is_e0) *is_e0 = true; return 0x53;
    default: return 0;
  }
}

void inject_virtual_key(uint8_t vk, bool pressed) {
  {
    std::lock_guard<std::mutex> lk(g_inj_mtx);
    g_inj_queue.push_back(VirtualInputEvent{VirtualInputEvent::Key, vk, pressed, 0, 0});
  }
  g_inj_pending.store(true, std::memory_order_release);
  kernel::notify_wait_bus();
}

void inject_virtual_mouse_button(int button, bool pressed) {
  {
    std::lock_guard<std::mutex> lk(g_inj_mtx);
    g_inj_queue.push_back(VirtualInputEvent{VirtualInputEvent::MouseBtn, 0, pressed, button, 0});
  }
  g_inj_pending.store(true, std::memory_order_release);
  kernel::notify_wait_bus();
}

void inject_virtual_mouse_delta(int32_t dx, int32_t dy) {
  {
    std::lock_guard<std::mutex> lk(g_inj_mtx);
    g_inj_queue.push_back(VirtualInputEvent{VirtualInputEvent::MouseDelta, 0, false, dx, dy});
  }
  g_inj_pending.store(true, std::memory_order_release);
  kernel::notify_wait_bus();
}

void inject_virtual_mouse_wheel(int16_t delta) {
  {
    std::lock_guard<std::mutex> lk(g_inj_mtx);
    g_inj_queue.push_back(VirtualInputEvent{VirtualInputEvent::MouseWheel, 0, false, delta, 0});
  }
  g_inj_pending.store(true, std::memory_order_release);
  kernel::notify_wait_bus();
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
