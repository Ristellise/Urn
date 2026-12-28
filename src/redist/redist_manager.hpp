#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace urn::redist {

// Returns the root directory where bootstrapped Windows redistributable DLLs
// are cached (subdirectories `x64/` and `x86/`).
// Resolution order:
//   1. $URN_SYS32_DIR (if set and non-empty)
//   2. $XDG_DATA_HOME/urn/sys32 (if set and non-empty)
//   3. $HOME/.local/share/urn/sys32
//   4. <temp_dir>/urn_sys32
std::filesystem::path default_sys32_dir();

// Returns true if `dll_name_lower` is a known Windows redistributable DLL
// (e.g. msvcp140.dll, vcruntime140.dll, vcruntime140_1.dll, concrt140.dll).
bool is_redist_dll(std::string_view dll_name_lower);

// Looks up `dll_name_lower` inside `<sys32_dir>/{x86|x64}/`.
// Returns an empty path if not present on disk.
std::filesystem::path resolve_sys32_dll(std::string_view dll_name_lower, bool is_32bit);

// Returns true if any required redistributable DLL for the target architecture
// is missing from `<sys32_dir>/{x86|x64}/`.
bool needs_bootstrap(bool is_32bit);

// Downloads and extracts missing redistributable packages into `<sys32_dir>/`
// using libcurl + libzip (no shell scripts or external CLI tools required).
// Returns true on success (or if already up to date).
bool ensure_bootstrapped(bool is_32bit, std::string* err_out = nullptr);

// Returns the directory where preloaded metric-compatible Windows replacement
// fonts (DejaVu, Arimo/Arial, Tinos/Times, Cousine/Courier, Carlito/Calibri)
// are cached.
// Resolution order:
//   1. $URN_FONTS_DIR (if set and non-empty)
//   2. $XDG_DATA_HOME/urn/fonts (if set and non-empty)
//   3. $HOME/.local/share/urn/fonts
//   4. <temp_dir>/urn_fonts
std::filesystem::path default_fonts_dir();

// Returns true if any core preloaded font is missing from `default_fonts_dir()`.
bool needs_fonts();

// Downloads missing metric-compatible open-source Windows replacement fonts
// into `default_fonts_dir()` (non-fatal if offline).
bool ensure_fonts(std::string* err_out = nullptr);

// RPG Maker Runtime Package (RTP) support:
enum class RtpKind {
  RpgVx,
  RpgVxAce,
};

// Resolution order for cached RTP packs:
//   1. $URN_RTP_DIR (if set and non-empty)
//   2. $XDG_DATA_HOME/urn/rtp (if set and non-empty)
//   3. $HOME/.local/share/urn/rtp
//   4. <temp_dir>/urn_rtp
std::filesystem::path default_rtp_dir();
std::filesystem::path rtp_dir_for(RtpKind kind);
bool is_rtp_installed(RtpKind kind);
bool ensure_rtp(RtpKind kind, std::string* err_out = nullptr);

} // namespace urn::redist
