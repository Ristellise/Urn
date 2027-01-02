#pragma once

#include "common/utf.hpp"
#include "cpu/win32_thunk.hpp"

#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace urn::win32 {

class Runtime;

using Custom32Fn = uint32_t (*)(const uint32_t* args, cpu::Guest32Regs* regs);

// Helpers for modular wow32_*.cpp domain registrars:
void reg32_custom(std::string_view dll, std::string_view fn, uint32_t nargs, Custom32Fn impl);
void reg32_fwd(std::string_view dll, std::string_view fn, uint32_t nargs, bool ret64 = false);
void reg32_data(std::string_view dll, std::string_view fn, uint32_t data_va32);
void* dll_host64(std::string_view dll_lower, const char* name);

// 32-bit <-> 64-bit HANDLE table (bridges 64-bit host HANDLEs safely into 32-bit guest values)
uint32_t wrap_h32(void* h64);
void*    unwrap_h32(uint32_t h32);
void     release_h32(uint32_t h32);

inline void* p32(uint32_t addr) { return reinterpret_cast<void*>(static_cast<uintptr_t>(addr)); }
inline uint32_t to32(const void* p) { return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p)); }

// Null-safe 32-bit guest string decoders (UTF-16LE `*W` and CP932/UTF-8 `*A` -> host UTF-8):
inline std::string wstr32_to_utf8(uint32_t addr32) {
  return addr32 ? utf::wstr_to_utf8(static_cast<const char16_t*>(p32(addr32))) : std::string{};
}
inline std::string cstr32_to_utf8(uint32_t addr32) {
  return addr32 ? utf::ansi_to_utf8(static_cast<const char*>(p32(addr32))) : std::string{};
}

// Initializes the 32-bit WoW32 API bridge (low-4GB trampolines + 32->64 Win32 dispatch table).
void init_wow32_bridge(Runtime& rt);

// Unified registrar for all 32-bit subsystem tables (defined in src/ashes/register_all.cpp).
void register_all_wow32_apis();

bool try_read_guest_hooked_nt_file32(std::string_view win_path, std::vector<uint8_t>* out_bytes);
void bind_wow32_ki_dispatcher_thunk();

// Initializes WoW32 API tables without booting a guest (for urn-inspect --check-missing on PE32).
void init_wow32_for_audit();
bool has_wow32_api(std::string_view dll, std::string_view fn);
bool has_wow32_dll(std::string_view dll);
void wow32_cs_enter(void* cs32_raw);
void wow32_cs_leave(void* cs32_raw);

// Cross-module 32-bit user32 / gdi32 helpers:
void     post_wow32_message(uint32_t hwnd, uint32_t msg, uint32_t wp, int32_t lp);
void     post_wow32_thread_message(uint32_t tid, uint32_t msg, uint32_t wp, int32_t lp);
bool     has_wow32_queued_messages();
uint32_t invoke_wow32_user32_w(std::string_view fn_name, const uint32_t* args, cpu::Guest32Regs* regs);
bool     fill_wow32_gdi_rect(uint32_t hdc, const int32_t* rect4, uint32_t hbrush);

// Shared PE .rsrc lookup helper (used by FindResourceW and LoadStringW on both PE64 & PE32)
bool find_pe_rsrc_data(void* hmod, uint32_t type_id, uint32_t name_id,
                       const uint8_t** out_data, uint32_t* out_size);
inline bool find_pe_rsrc_data(uint32_t hmod32, uint32_t type_id, uint32_t name_id,
                              const uint8_t** out_data, uint32_t* out_size) {
  return find_pe_rsrc_data(p32(hmod32), type_id, name_id, out_data, out_size);
}
uint32_t make_window_dc32(uint32_t hwnd);
void     flush_pending_gdi_present();

// Returns the primary 32-bit guest SDL_Window* (for GDI32 BitBlt / D3D9 presentation).
void* get_primary_sdl_window32();

// Creates a 32-bit DirectShow CLSID_FilterGraph / VMR / EVR COM object backed by FFmpeg.
uint32_t create_dshow_filter_graph32(uint32_t riid32, uint32_t ppv32);
uint32_t create_dshow_renderer_filter32(uint32_t clsid_d1, uint32_t riid32, uint32_t ppv32);
bool     present_d3d9_video_frame_bgra(const uint8_t* bgra, int w, int h);
void     present_gdi_video_frame_bgra(uint32_t hwnd, const uint8_t* bgra, int w, int h);
void     clear_gdi_video_overlay();
uint32_t create_ddraw7_instance32(uint32_t ppv32);
uint32_t create_dsound_instance32(uint32_t ppv32);

// Resolves a 32-bit import `(dll_lower, func_name)` into a `< 2 GB` 32-bit trampoline address.
// If `allow_stub` is true and the API is not yet implemented, returns a 32-bit diagnostic trap stub.
void* resolve_wow32_import(std::string_view dll_lower,
                           std::string_view func_name,
                           uint16_t ordinal,
                           bool by_ordinal,
                           bool allow_stub);

// Runs static `.tls` callbacks and `DllMain(DLL_PROCESS_ATTACH)` for a loaded 32-bit PE32 module.
bool run_pe32_module_entry(uint8_t* base, bool is_dll, uint32_t entry_rva, uint32_t tls_callbacks_va);

// Enumerates all live registered 32-bit Win32 APIs (dll_lower, func_name) for parity audits.
std::vector<std::pair<std::string, std::string>> list_wow32_apis();

} // namespace urn::win32
