#include "tools/tas_driver.hpp"
#include "common/log.hpp"
#include "common/perf_stats.hpp"
#include "common/utf.hpp"
#include "ashes/gpu/dxvk_capture.hpp"
#include "ashes/wm/user32_win.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <vector>

namespace urn::tas {

namespace {

enum class Op {
  WaitFrames,
  Shot,
  Move,
  MouseDown,
  MouseUp,
  KeyDown,
  KeyUp,
  Quit,
};

struct Step {
  Op op;
  int32_t a = 0;
  int32_t b = 0;
  std::string text;
};

std::mutex g_tas_mtx;
std::vector<Step> g_steps;
size_t g_cursor = 0;
int32_t g_wait_rem = 0;
bool g_active = false;

uint8_t parse_vk(std::string_view tok) {
  std::string k = utf::ascii_lower(tok);
  if (k == "enter" || k == "return") return 0x0D;
  if (k == "esc" || k == "escape")   return 0x1B;
  if (k == "space")                  return 0x20;
  if (k == "up")                     return 0x26;
  if (k == "down")                   return 0x28;
  if (k == "left")                   return 0x25;
  if (k == "right")                  return 0x27;
  if (k == "tab")                    return 0x09;
  if (k == "ctrl")                   return 0x11;
  if (k == "shift")                  return 0x10;
  if (k == "alt")                    return 0x12;
  if (k.size() >= 2 && k[0] == 'f') {
    int fn = std::atoi(k.c_str() + 1);
    if (fn >= 1 && fn <= 12) return static_cast<uint8_t>(0x70 + fn - 1);
  }
  if (k.size() == 1) {
    char c = k[0];
    if (c >= 'a' && c <= 'z') return static_cast<uint8_t>('A' + (c - 'a'));
    if (c >= '0' && c <= '9') return static_cast<uint8_t>(c);
  }
  return static_cast<uint8_t>(std::strtoul(k.c_str(), nullptr, 0));
}

void parse_line(const std::string& raw) {
  std::string line = raw;
  auto hash = line.find('#');
  if (hash != std::string::npos) line.resize(hash);
  std::istringstream iss(line);
  std::string cmd;
  if (!(iss >> cmd)) return;
  cmd = utf::ascii_lower(cmd);

  if (cmd == "wait") {
    int32_t n = 1;
    iss >> n;
    g_steps.push_back(Step{Op::WaitFrames, n, 0, {}});
  } else if (cmd == "shot" || cmd == "screenshot") {
    std::string path;
    iss >> path;
    if (!path.empty()) g_steps.push_back(Step{Op::Shot, 0, 0, path});
  } else if (cmd == "move") {
    int32_t x = 0, y = 0;
    iss >> x >> y;
    g_steps.push_back(Step{Op::Move, x, y, {}});
  } else if (cmd == "click") {
    std::string btn = "left";
    iss >> btn;
    int b = (utf::ascii_lower(btn) == "right") ? 2 : 1;
    g_steps.push_back(Step{Op::MouseDown, b, 0, {}});
    g_steps.push_back(Step{Op::WaitFrames, 3, 0, {}});
    g_steps.push_back(Step{Op::MouseUp, b, 0, {}});
  } else if (cmd == "key") {
    std::string k;
    iss >> k;
    uint8_t vk = parse_vk(k);
    if (vk) {
      g_steps.push_back(Step{Op::KeyDown, vk, 0, {}});
      g_steps.push_back(Step{Op::WaitFrames, 3, 0, {}});
      g_steps.push_back(Step{Op::KeyUp, vk, 0, {}});
    }
  } else if (cmd == "quit" || cmd == "exit") {
    g_steps.push_back(Step{Op::Quit, 0, 0, {}});
  }
}

} // namespace

bool load_script(std::string_view file_or_inline) {
  std::lock_guard<std::mutex> lock(g_tas_mtx);
  g_steps.clear();
  g_cursor = 0;
  g_wait_rem = 0;

  std::string content;
  std::error_code ec;
  if (std::filesystem::is_regular_file(file_or_inline, ec)) {
    std::ifstream f{std::string(file_or_inline)};
    std::ostringstream oss;
    oss << f.rdbuf();
    content = oss.str();
  } else {
    content = std::string(file_or_inline);
  }

  std::string cur;
  for (char c : content) {
    if (c == '\n' || c == ';') {
      parse_line(cur);
      cur.clear();
    } else if (c != '\r') {
      cur.push_back(c);
    }
  }
  if (!cur.empty()) parse_line(cur);

  g_active = !g_steps.empty();
  URN_INFO("tas", "Loaded %zu TAS steps", g_steps.size());
  return g_active;
}

bool is_active() {
  return g_active;
}

void on_frame_presented_impl(void* real_swapchain, uint64_t frame_num,
                             void (*shot_cb)(void*, const char*), void* shot_ctx) {
  if (!g_active) return;
  std::lock_guard<std::mutex> lock(g_tas_mtx);
  if (g_wait_rem > 0) {
    --g_wait_rem;
    if (g_wait_rem > 0) return;
  }

  while (g_cursor < g_steps.size()) {
    const Step& s = g_steps[g_cursor++];
    switch (s.op) {
      case Op::WaitFrames:
        if (s.a > 0) {
          g_wait_rem = s.a;
          return;
        }
        break;
      case Op::Shot:
        URN_INFO("tas", "Frame #%llu: capturing screenshot -> %s",
                 static_cast<unsigned long long>(frame_num), s.text.c_str());
        if (shot_cb) shot_cb(shot_ctx, s.text.c_str());
        else gpu::save_swapchain_png(real_swapchain, s.text);
        break;
      case Op::Move:
        URN_INFO("tas", "Frame #%llu: mouse move (%d, %d)",
                 static_cast<unsigned long long>(frame_num), s.a, s.b);
        win32::inject_mouse_move(s.a, s.b);
        break;
      case Op::MouseDown:
        win32::inject_mouse_button(s.a, true);
        break;
      case Op::MouseUp:
        win32::inject_mouse_button(s.a, false);
        break;
      case Op::KeyDown:
        win32::inject_key(static_cast<uint8_t>(s.a), true);
        break;
      case Op::KeyUp:
        win32::inject_key(static_cast<uint8_t>(s.a), false);
        break;
      case Op::Quit:
        URN_INFO("tas", "Frame #%llu: TAS quit reached, exiting cleanly.",
                 static_cast<unsigned long long>(frame_num));
        gpu::stop_video_recording();
        if (urn::perf::is_deep_profile_enabled()) urn::perf::dump_profile_report();
        std::_Exit(0);
    }
  }
}

void on_frame_presented(void* real_swapchain, uint64_t frame_num) {
  on_frame_presented_impl(real_swapchain, frame_num, nullptr, nullptr);
}

void on_frame_presented_sdl(uint64_t frame_num, void (*shot_cb)(void* ctx, const char* path), void* ctx) {
  on_frame_presented_impl(nullptr, frame_num, shot_cb, ctx);
}

} // namespace urn::tas
