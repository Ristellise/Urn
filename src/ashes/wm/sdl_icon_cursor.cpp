#include "ashes/wm/sdl_icon_cursor.hpp"
#include "runtime/runtime.hpp"
#include "pe/pe_image.hpp"
#include "common/log.hpp"

#include <cairo/cairo.h>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace urn::win32 {

namespace {

struct PngReadState {
  const uint8_t* data;
  size_t size;
  size_t pos;
};

cairo_status_t png_read_cb(void* closure, unsigned char* out, unsigned int length) {
  auto* st = static_cast<PngReadState*>(closure);
  if (st->pos + length > st->size) return CAIRO_STATUS_READ_ERROR;
  std::memcpy(out, st->data + st->pos, length);
  st->pos += length;
  return CAIRO_STATUS_SUCCESS;
}

SDL_Surface* decode_icon_payload_to_surface(const pe::IconPayload& icon) {
  if (icon.bytes.empty()) return nullptr;

  if (icon.is_png) {
    PngReadState st{icon.bytes.data(), icon.bytes.size(), 0};
    cairo_surface_t* cs = cairo_image_surface_create_from_png_stream(png_read_cb, &st);
    if (!cs || cairo_surface_status(cs) != CAIRO_STATUS_SUCCESS) {
      if (cs) cairo_surface_destroy(cs);
      return nullptr;
    }
    int w = cairo_image_surface_get_width(cs);
    int h = cairo_image_surface_get_height(cs);
    int pitch = cairo_image_surface_get_stride(cs);
    const uint8_t* src = cairo_image_surface_get_data(cs);
    SDL_Surface* surf = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_ARGB8888);
    if (surf && src) {
      for (int y = 0; y < h; ++y) {
        std::memcpy(static_cast<uint8_t*>(surf->pixels) + y * surf->pitch,
                    src + y * pitch, static_cast<size_t>(w) * 4);
      }
    }
    cairo_surface_destroy(cs);
    return surf;
  }

  // DIB icon payload (may be wrapped in a 22-byte single-entry .ico header from extract_best_icon)
  size_t dib_off = 0;
  if (icon.bytes.size() >= 62 && icon.bytes[0] == 0 && icon.bytes[1] == 0 &&
      icon.bytes[2] == 1 && icon.bytes[3] == 0) {
    dib_off = 22;
  }
  if (icon.bytes.size() < dib_off + 40) return nullptr;
  const uint8_t* dib = icon.bytes.data() + dib_off;
  size_t dib_sz = icon.bytes.size() - dib_off;
  uint32_t hdr_sz = 0;
  int32_t w = 0, raw_h = 0;
  uint16_t bpp = 0;
  std::memcpy(&hdr_sz, dib + 0, 4);
  std::memcpy(&w,      dib + 4, 4);
  std::memcpy(&raw_h,  dib + 8, 4);
  std::memcpy(&bpp,    dib + 14, 2);
  int32_t h = (raw_h > 0) ? (raw_h / 2) : (-raw_h / 2); // ICO DIB height includes AND mask
  if (w <= 0 || h <= 0 || w > 512 || h > 512 || hdr_sz < 40 || hdr_sz >= dib_sz) {
    return nullptr;
  }
  if (bpp != 32 && bpp != 24) return nullptr;

  int32_t xor_stride = ((w * bpp + 31) / 32) * 4;
  int32_t and_stride = ((w + 31) / 32) * 4;
  size_t xor_off = hdr_sz;
  size_t and_off = xor_off + static_cast<size_t>(xor_stride) * static_cast<size_t>(h);
  if (and_off > dib_sz) return nullptr;
  bool has_and = (and_off + static_cast<size_t>(and_stride) * static_cast<size_t>(h) <= dib_sz);

  SDL_Surface* surf = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_ARGB8888);
  if (!surf) return nullptr;

  const uint8_t* xor_ptr = dib + xor_off;
  const uint8_t* and_ptr = dib + and_off;
  for (int32_t y = 0; y < h; ++y) {
    int32_t sy = (raw_h > 0) ? (h - 1 - y) : y;
    const uint8_t* srow = xor_ptr + sy * xor_stride;
    const uint8_t* arow = and_ptr + sy * and_stride;
    auto* drow = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(surf->pixels) + y * surf->pitch);
    for (int32_t x = 0; x < w; ++x) {
      uint8_t b = 0, g = 0, r = 0, a = 255;
      if (bpp == 32) {
        b = srow[x * 4 + 0]; g = srow[x * 4 + 1]; r = srow[x * 4 + 2]; a = srow[x * 4 + 3];
      } else {
        b = srow[x * 3 + 0]; g = srow[x * 3 + 1]; r = srow[x * 3 + 2];
        if (has_and && (arow[x >> 3] & (0x80u >> (x & 7)))) a = 0;
      }
      drow[x] = (static_cast<uint32_t>(a) << 24) | (static_cast<uint32_t>(r) << 16) |
                (static_cast<uint32_t>(g) << 8)  | static_cast<uint32_t>(b);
    }
  }
  return surf;
}

std::mutex g_cur_mtx;
std::unordered_map<uint32_t, SDL_Cursor*> g_sdl_cursors;
uint32_t g_current_hcursor = 0x00003000u + 32512u; // IDC_ARROW

SDL_SystemCursor idc_to_sdl_cursor(uint32_t idc) {
  switch (idc) {
    case 32512: return SDL_SYSTEM_CURSOR_DEFAULT;     // IDC_ARROW
    case 32513: return SDL_SYSTEM_CURSOR_TEXT;        // IDC_IBEAM
    case 32514: return SDL_SYSTEM_CURSOR_WAIT;        // IDC_WAIT
    case 32515: return SDL_SYSTEM_CURSOR_CROSSHAIR;   // IDC_CROSS
    case 32642: return SDL_SYSTEM_CURSOR_NWSE_RESIZE; // IDC_SIZENWSE
    case 32643: return SDL_SYSTEM_CURSOR_NESW_RESIZE; // IDC_SIZENESW
    case 32644: return SDL_SYSTEM_CURSOR_EW_RESIZE;   // IDC_SIZEWE
    case 32645: return SDL_SYSTEM_CURSOR_NS_RESIZE;   // IDC_SIZENS
    case 32646: return SDL_SYSTEM_CURSOR_MOVE;        // IDC_SIZEALL
    case 32648: return SDL_SYSTEM_CURSOR_NOT_ALLOWED; // IDC_NO
    case 32649: return SDL_SYSTEM_CURSOR_POINTER;     // IDC_HAND
    case 32650: return SDL_SYSTEM_CURSOR_PROGRESS;    // IDC_APPSTARTING
    default:    return SDL_SYSTEM_CURSOR_DEFAULT;
  }
}

} // namespace

void apply_main_exe_window_icon(SDL_Window* win) {
  if (!win) return;
  auto* main_mod = Runtime::instance().main_module();
  if (!main_mod || main_mod->host_path.empty()) return;
  auto icon = pe::extract_best_icon(main_mod->host_path);
  if (!icon) return;
  SDL_Surface* surf = decode_icon_payload_to_surface(*icon);
  if (!surf) return;
  if (SDL_SetWindowIcon(win, surf)) {
    URN_INFO("user32", "Applied PE .rsrc window icon (%dx%d, %s)",
             surf->w, surf->h, icon->is_png ? "PNG" : "DIB");
  } else {
    URN_INFO("user32", "Decoded PE .rsrc window icon (%dx%d, %s); compositor note: %s",
             surf->w, surf->h, icon->is_png ? "PNG" : "DIB", SDL_GetError());
  }
  SDL_DestroySurface(surf);
}

uint32_t load_system_cursor_handle(uint32_t resource_id) {
  if (resource_id >= 32512u && resource_id <= 32700u) {
    return 0x00030000u | (resource_id & 0xFFFFu);
  }
  return 0x00030000u | 32512u; // IDC_ARROW
}

uint32_t apply_cursor_handle(uint32_t hcursor) {
  std::lock_guard<std::mutex> lock(g_cur_mtx);
  uint32_t prev = g_current_hcursor;
  g_current_hcursor = hcursor;

  // Only modify the OS cursor when our SDL window currently owns mouse focus
  if (!SDL_GetMouseFocus()) {
    return prev;
  }
  if (hcursor == 0) {
    SDL_HideCursor();
    return prev;
  }
  SDL_ShowCursor();
  uint32_t idc = ((hcursor & 0xFFFF0000u) == 0x00030000u) ? (hcursor & 0xFFFFu) : 32512u;
  SDL_Cursor* cur = nullptr;
  if (auto it = g_sdl_cursors.find(idc); it != g_sdl_cursors.end()) {
    cur = it->second;
  } else {
    cur = SDL_CreateSystemCursor(idc_to_sdl_cursor(idc));
    if (cur) g_sdl_cursors[idc] = cur;
  }
  if (cur) {
    SDL_SetCursor(cur);
  }
  return prev;
}

void restore_default_cursor() {
  std::lock_guard<std::mutex> lock(g_cur_mtx);
  SDL_ShowCursor();
  SDL_Cursor* cur = nullptr;
  if (auto it = g_sdl_cursors.find(32512u); it != g_sdl_cursors.end()) {
    cur = it->second;
  } else {
    cur = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_DEFAULT);
    if (cur) g_sdl_cursors[32512u] = cur;
  }
  if (cur) SDL_SetCursor(cur);
}

} // namespace urn::win32
