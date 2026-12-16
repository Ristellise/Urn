#include "ashes/input/input_sdl.hpp"

#include <cstring>
#include <mutex>

namespace urn::win32 {

namespace {

LiveInputState g_live_input{};

const HANDLE kRawMouseDev    = reinterpret_cast<HANDLE>(0x7001ULL);
const HANDLE kRawKeyboardDev = reinterpret_cast<HANDLE>(0x7002ULL);

struct RAWINPUTHEADER {
  DWORD    dwType; // 0 = RIM_TYPEMOUSE, 1 = RIM_TYPEKEYBOARD
  DWORD    dwSize;
  HANDLE   hDevice;
  uint64_t wParam;
};
static_assert(sizeof(RAWINPUTHEADER) == 24);

struct RAWMOUSE {
  WORD  usFlags;
  WORD  usPad;
  WORD  usButtonFlags;
  WORD  usButtonData;
  DWORD ulRawButtons;
  LONG  lLastX;
  LONG  lLastY;
  DWORD ulExtraInformation;
};
static_assert(sizeof(RAWMOUSE) == 24);

struct RAWKEYBOARD {
  WORD  MakeCode;
  WORD  Flags; // 0=MAKE, 1=BREAK, 2=E0
  WORD  Reserved;
  WORD  VKey;
  DWORD Message;
  DWORD ExtraInformation;
};
static_assert(sizeof(RAWKEYBOARD) == 16);

struct RAWINPUT_PACKET {
  RAWINPUTHEADER header;
  union {
    RAWMOUSE    mouse;
    RAWKEYBOARD keyboard;
  } data;
};

constexpr size_t kRawRingSize = 256;
std::mutex g_raw_mtx;
RAWINPUT_PACKET g_raw_ring[kRawRingSize]{};
uint64_t g_raw_seq = 1;

} // namespace

LiveInputState& live_input() {
  return g_live_input;
}

uint8_t sdl_scancode_to_vk(SDL_Scancode sc) {
  if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z) return static_cast<uint8_t>('A' + (sc - SDL_SCANCODE_A));
  if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_9) return static_cast<uint8_t>('1' + (sc - SDL_SCANCODE_1));
  if (sc == SDL_SCANCODE_0) return '0';
  if (sc >= SDL_SCANCODE_F1 && sc <= SDL_SCANCODE_F12) return static_cast<uint8_t>(0x70 + (sc - SDL_SCANCODE_F1));
  switch (sc) {
    case SDL_SCANCODE_RETURN:    return 0x0D;
    case SDL_SCANCODE_ESCAPE:    return 0x1B;
    case SDL_SCANCODE_BACKSPACE: return 0x08;
    case SDL_SCANCODE_TAB:       return 0x09;
    case SDL_SCANCODE_SPACE:     return 0x20;
    case SDL_SCANCODE_LEFT:      return 0x25;
    case SDL_SCANCODE_UP:        return 0x26;
    case SDL_SCANCODE_RIGHT:     return 0x27;
    case SDL_SCANCODE_DOWN:      return 0x28;
    case SDL_SCANCODE_LSHIFT:    return 0xA0;
    case SDL_SCANCODE_RSHIFT:    return 0xA1;
    case SDL_SCANCODE_LCTRL:     return 0xA2;
    case SDL_SCANCODE_RCTRL:     return 0xA3;
    case SDL_SCANCODE_LALT:      return 0xA4;
    case SDL_SCANCODE_RALT:      return 0xA5;
    case SDL_SCANCODE_INSERT:    return 0x2D;
    case SDL_SCANCODE_DELETE:    return 0x2E;
    case SDL_SCANCODE_HOME:      return 0x24;
    case SDL_SCANCODE_END:       return 0x23;
    case SDL_SCANCODE_PAGEUP:    return 0x21;
    case SDL_SCANCODE_PAGEDOWN:  return 0x22;
    default:                     return 0;
  }
}

uint16_t sdl_scancode_to_ps2(SDL_Scancode sc, bool* is_e0) {
  if (is_e0) *is_e0 = false;
  switch (sc) {
    case SDL_SCANCODE_ESCAPE:    return 0x01;
    case SDL_SCANCODE_1:         return 0x02;
    case SDL_SCANCODE_2:         return 0x03;
    case SDL_SCANCODE_3:         return 0x04;
    case SDL_SCANCODE_4:         return 0x05;
    case SDL_SCANCODE_5:         return 0x06;
    case SDL_SCANCODE_6:         return 0x07;
    case SDL_SCANCODE_7:         return 0x08;
    case SDL_SCANCODE_8:         return 0x09;
    case SDL_SCANCODE_9:         return 0x0A;
    case SDL_SCANCODE_0:         return 0x0B;
    case SDL_SCANCODE_BACKSPACE: return 0x0E;
    case SDL_SCANCODE_TAB:       return 0x0F;
    case SDL_SCANCODE_Q:         return 0x10;
    case SDL_SCANCODE_W:         return 0x11;
    case SDL_SCANCODE_E:         return 0x12;
    case SDL_SCANCODE_R:         return 0x13;
    case SDL_SCANCODE_T:         return 0x14;
    case SDL_SCANCODE_Y:         return 0x15;
    case SDL_SCANCODE_U:         return 0x16;
    case SDL_SCANCODE_I:         return 0x17;
    case SDL_SCANCODE_O:         return 0x18;
    case SDL_SCANCODE_P:         return 0x19;
    case SDL_SCANCODE_RETURN:    return 0x1C;
    case SDL_SCANCODE_LCTRL:     return 0x1D;
    case SDL_SCANCODE_RCTRL:     if (is_e0) *is_e0 = true; return 0x1D;
    case SDL_SCANCODE_A:         return 0x1E;
    case SDL_SCANCODE_S:         return 0x1F;
    case SDL_SCANCODE_D:         return 0x20;
    case SDL_SCANCODE_F:         return 0x21;
    case SDL_SCANCODE_G:         return 0x22;
    case SDL_SCANCODE_H:         return 0x23;
    case SDL_SCANCODE_J:         return 0x24;
    case SDL_SCANCODE_K:         return 0x25;
    case SDL_SCANCODE_L:         return 0x26;
    case SDL_SCANCODE_LSHIFT:    return 0x2A;
    case SDL_SCANCODE_Z:         return 0x2C;
    case SDL_SCANCODE_X:         return 0x2D;
    case SDL_SCANCODE_C:         return 0x2E;
    case SDL_SCANCODE_V:         return 0x2F;
    case SDL_SCANCODE_B:         return 0x30;
    case SDL_SCANCODE_N:         return 0x31;
    case SDL_SCANCODE_M:         return 0x32;
    case SDL_SCANCODE_RSHIFT:    return 0x36;
    case SDL_SCANCODE_LALT:      return 0x38;
    case SDL_SCANCODE_RALT:      if (is_e0) *is_e0 = true; return 0x38;
    case SDL_SCANCODE_SPACE:     return 0x39;
    case SDL_SCANCODE_F1:        return 0x3B;
    case SDL_SCANCODE_F2:        return 0x3C;
    case SDL_SCANCODE_F3:        return 0x3D;
    case SDL_SCANCODE_F4:        return 0x3E;
    case SDL_SCANCODE_F5:        return 0x3F;
    case SDL_SCANCODE_F6:        return 0x40;
    case SDL_SCANCODE_F7:        return 0x41;
    case SDL_SCANCODE_F8:        return 0x42;
    case SDL_SCANCODE_F9:        return 0x43;
    case SDL_SCANCODE_F10:       return 0x44;
    case SDL_SCANCODE_F11:       return 0x57;
    case SDL_SCANCODE_F12:       return 0x58;
    case SDL_SCANCODE_UP:        if (is_e0) *is_e0 = true; return 0x48;
    case SDL_SCANCODE_LEFT:      if (is_e0) *is_e0 = true; return 0x4B;
    case SDL_SCANCODE_RIGHT:     if (is_e0) *is_e0 = true; return 0x4D;
    case SDL_SCANCODE_DOWN:      if (is_e0) *is_e0 = true; return 0x50;
    case SDL_SCANCODE_INSERT:    if (is_e0) *is_e0 = true; return 0x52;
    case SDL_SCANCODE_DELETE:    if (is_e0) *is_e0 = true; return 0x53;
    case SDL_SCANCODE_HOME:      if (is_e0) *is_e0 = true; return 0x47;
    case SDL_SCANCODE_END:       if (is_e0) *is_e0 = true; return 0x4F;
    case SDL_SCANCODE_PAGEUP:    if (is_e0) *is_e0 = true; return 0x49;
    case SDL_SCANCODE_PAGEDOWN:  if (is_e0) *is_e0 = true; return 0x51;
    default:                     return 0;
  }
}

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

const char* ps2_lparam_to_key_name(uint32_t lparam) {
  uint32_t sc = (lparam >> 16) & 0xFFu;
  bool ext = (lparam & (1u << 24)) != 0;
  if (ext) {
    switch (sc) {
      case 0x1C: return "Num Enter";
      case 0x1D: return "Right Ctrl";
      case 0x35: return "Num /";
      case 0x37: return "Prnt Scrn";
      case 0x38: return "Right Alt";
      case 0x45: return "Num Lock";
      case 0x46: return "Break";
      case 0x47: return "Home";
      case 0x48: return "Up";
      case 0x49: return "Page Up";
      case 0x4B: return "Left";
      case 0x4D: return "Right";
      case 0x4F: return "End";
      case 0x50: return "Down";
      case 0x51: return "Page Down";
      case 0x52: return "Insert";
      case 0x53: return "Delete";
      case 0x5B: return "Left Windows";
      case 0x5C: return "Right Windows";
      case 0x5D: return "Application";
      default: break;
    }
  }
  switch (sc) {
    case 0x01: return "Esc";
    case 0x02: return "1";   case 0x03: return "2";   case 0x04: return "3";
    case 0x05: return "4";   case 0x06: return "5";   case 0x07: return "6";
    case 0x08: return "7";   case 0x09: return "8";   case 0x0A: return "9";
    case 0x0B: return "0";   case 0x0C: return "-";   case 0x0D: return "=";
    case 0x0E: return "Backspace";
    case 0x0F: return "Tab";
    case 0x10: return "Q";   case 0x11: return "W";   case 0x12: return "E";
    case 0x13: return "R";   case 0x14: return "T";   case 0x15: return "Y";
    case 0x16: return "U";   case 0x17: return "I";   case 0x18: return "O";
    case 0x19: return "P";   case 0x1A: return "[";   case 0x1B: return "]";
    case 0x1C: return "Enter";
    case 0x1D: return "Ctrl";
    case 0x1E: return "A";   case 0x1F: return "S";   case 0x20: return "D";
    case 0x21: return "F";   case 0x22: return "G";   case 0x23: return "H";
    case 0x24: return "J";   case 0x25: return "K";   case 0x26: return "L";
    case 0x27: return ";";   case 0x28: return "'";   case 0x29: return "`";
    case 0x2A: return "Shift";
    case 0x2B: return "\\";
    case 0x2C: return "Z";   case 0x2D: return "X";   case 0x2E: return "C";
    case 0x2F: return "V";   case 0x30: return "B";   case 0x31: return "N";
    case 0x32: return "M";   case 0x33: return ",";   case 0x34: return ".";
    case 0x35: return "/";
    case 0x36: return "Right Shift";
    case 0x37: return "Num *";
    case 0x38: return "Alt";
    case 0x39: return "Space";
    case 0x3A: return "Caps Lock";
    case 0x3B: return "F1";  case 0x3C: return "F2";  case 0x3D: return "F3";
    case 0x3E: return "F4";  case 0x3F: return "F5";  case 0x40: return "F6";
    case 0x41: return "F7";  case 0x42: return "F8";  case 0x43: return "F9";
    case 0x44: return "F10";
    case 0x45: return "Pause";
    case 0x46: return "Scroll Lock";
    case 0x47: return "Num 7"; case 0x48: return "Num 8"; case 0x49: return "Num 9";
    case 0x4A: return "Num -";
    case 0x4B: return "Num 4"; case 0x4C: return "Num 5"; case 0x4D: return "Num 6";
    case 0x4E: return "Num +";
    case 0x4F: return "Num 1"; case 0x50: return "Num 2"; case 0x51: return "Num 3";
    case 0x52: return "Num 0"; case 0x53: return "Num Del";
    case 0x57: return "F11"; case 0x58: return "F12";
    default: return nullptr;
  }
}

int64_t push_raw_key_event(uint8_t vk, uint16_t makecode, bool is_e0, bool down) {
  std::lock_guard<std::mutex> lock(g_raw_mtx);
  uint64_t seq = ++g_raw_seq;
  auto& pkt = g_raw_ring[seq % kRawRingSize];
  std::memset(&pkt, 0, sizeof(pkt));
  pkt.header.dwType  = 1; // RIM_TYPEKEYBOARD
  pkt.header.dwSize  = sizeof(RAWINPUTHEADER) + sizeof(RAWKEYBOARD);
  pkt.header.hDevice = kRawKeyboardDev;
  pkt.header.wParam  = 0;
  pkt.data.keyboard.MakeCode = makecode;
  pkt.data.keyboard.Flags    = (down ? 0u : 1u) | (is_e0 ? 2u : 0u);
  pkt.data.keyboard.VKey     = vk;
  pkt.data.keyboard.Message  = down ? 0x0100u : 0x0101u;
  return static_cast<int64_t>(seq);
}

int64_t push_raw_mouse_event(int32_t dx, int32_t dy, uint16_t button_flags, int16_t wheel_delta) {
  std::lock_guard<std::mutex> lock(g_raw_mtx);
  uint64_t seq = ++g_raw_seq;
  auto& pkt = g_raw_ring[seq % kRawRingSize];
  std::memset(&pkt, 0, sizeof(pkt));
  pkt.header.dwType  = 0; // RIM_TYPEMOUSE
  pkt.header.dwSize  = sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE);
  pkt.header.hDevice = kRawMouseDev;
  pkt.header.wParam  = 0;
  pkt.data.mouse.usFlags       = 0; // MOUSE_MOVE_RELATIVE
  pkt.data.mouse.usButtonFlags = button_flags;
  pkt.data.mouse.usButtonData  = static_cast<WORD>(wheel_delta);
  pkt.data.mouse.lLastX        = dx;
  pkt.data.mouse.lLastY        = dy;
  return static_cast<int64_t>(seq);
}

uint32_t copy_raw_input_packet(uint64_t seq, bool header_only, void* out_buf, uint32_t* inout_size) {
  if (!inout_size || seq == 0) return 0xFFFFFFFFu;
  std::lock_guard<std::mutex> lock(g_raw_mtx);
  const auto& pkt = g_raw_ring[seq % kRawRingSize];
  uint32_t need = header_only ? static_cast<uint32_t>(sizeof(RAWINPUTHEADER)) : pkt.header.dwSize;
  if (!out_buf) {
    *inout_size = need;
    return 0;
  }
  if (*inout_size < need) {
    *inout_size = need;
    return 0xFFFFFFFFu;
  }
  std::memcpy(out_buf, &pkt, need);
  *inout_size = need;
  return need;
}

void fill_dinput_keyboard_state(uint8_t* dst256) {
  if (!dst256) return;
  std::memset(dst256, 0, 256);
  const auto& inp = g_live_input;
  for (uint32_t vk = 1; vk < 255; ++vk) {
    if (!(inp.keys[vk] & 0x80u)) continue;
    bool e0 = false;
    uint16_t sc = vk_to_ps2_scancode(static_cast<uint8_t>(vk), &e0);
    if (sc > 0 && sc < 0x80) {
      dst256[e0 ? (sc | 0x80u) : sc] = 0x80u;
    }
  }
}

void fill_dinput_mouse_state(void* dst, uint32_t cb, bool abs_axis,
                             bool* io_has_last, int32_t* io_last_x, int32_t* io_last_y) {
  if (!dst || cb < 16) return;
  std::memset(dst, 0, cb);
  const auto& inp = g_live_input;
  auto* st = static_cast<int32_t*>(dst);
  int32_t cx = inp.mouse_x;
  int32_t cy = inp.mouse_y;
  if (abs_axis) {
    st[0] = cx;
    st[1] = cy;
  } else if (io_has_last && io_last_x && io_last_y) {
    st[0] = *io_has_last ? (cx - *io_last_x) : 0;
    st[1] = *io_has_last ? (cy - *io_last_y) : 0;
    *io_last_x = cx;
    *io_last_y = cy;
    *io_has_last = true;
  }
  st[2] = 0; // lZ
  auto* btns = static_cast<uint8_t*>(dst) + 12;
  btns[0] = (inp.keys[0x01] & 0x80u) ? 0x80u : 0u;
  btns[1] = (inp.keys[0x02] & 0x80u) ? 0x80u : 0u;
  btns[2] = (inp.keys[0x04] & 0x80u) ? 0x80u : 0u;
  btns[3] = (inp.keys[0x05] & 0x80u) ? 0x80u : 0u;
}

} // namespace urn::win32
