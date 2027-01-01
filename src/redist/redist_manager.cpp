#include "redist/redist_manager.hpp"

#include "common/log.hpp"
#include "common/utf.hpp"

#if defined(URN_WITH_REDIST_DOWNLOAD)
#include <curl/curl.h>
#include <zip.h>
#endif

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

extern char** environ;

namespace urn::redist {

namespace fs = std::filesystem;

namespace {

constexpr const char* kRequiredX64[] = {
    "vcruntime140.dll",
    "vcruntime140_1.dll",
    "msvcp140.dll",
    "concrt140.dll",
    "ucrtbase.dll",
    "d3dcompiler_47.dll",
};

constexpr const char* kRequiredX86[] = {
    "vcruntime140.dll",
    "msvcp140.dll",
    "concrt140.dll",
    "ucrtbase.dll",
    "d3dcompiler_47.dll",
};

#if defined(URN_WITH_REDIST_DOWNLOAD)
struct RedistPackage {
  const char* name;
  const char* url;
  const char* x64_prefix;
  const char* x86_prefix;
};

// Official NuGet packages containing signed Windows redistributable DLLs.
// NuGet .nupkg files are standard ZIP archives, so libzip extracts them directly.
constexpr RedistPackage kPackages[] = {
    {
        "Microsoft Visual C++ 2015-2022 Runtime (14.x)",
        "https://api.nuget.org/v3-flatcontainer/"
        "thinkgeo.dependency.microsoftvisualcruntime140/15.1.0/"
        "thinkgeo.dependency.microsoftvisualcruntime140.15.1.0.nupkg",
        "runtimes/win-x64/native/",
        "runtimes/win-x86/native/",
    },
};

constexpr const char* kSystemFallbackDlls[] = {
    "ucrtbase.dll",
    "d3dcompiler_47.dll",
};

constexpr const char* kDejaVuZipUrl =
    "https://github.com/dejavu-fonts/dejavu-fonts/releases/download/version_2_37/dejavu-fonts-ttf-2.37.zip";

constexpr const char* kDejaVuWantFiles[] = {
    "DejaVuSans.ttf",
    "DejaVuSans-Bold.ttf",
    "DejaVuSerif.ttf",
    "DejaVuSerif-Bold.ttf",
    "DejaVuSansMono.ttf",
    "DejaVuSansMono-Bold.ttf",
};

struct DirectFontSpec {
  const char* filename;
  const char* url;
};

constexpr DirectFontSpec kDirectFonts[] = {
    {"Arimo-VF.ttf",        "https://github.com/google/fonts/raw/main/ofl/arimo/Arimo%5Bwght%5D.ttf"},
    {"Tinos-Regular.ttf",   "https://github.com/google/fonts/raw/main/ofl/tinos/Tinos-Regular.ttf"},
    {"Tinos-Bold.ttf",      "https://github.com/google/fonts/raw/main/ofl/tinos/Tinos-Bold.ttf"},
    {"Cousine-Regular.ttf", "https://github.com/google/fonts/raw/main/ofl/cousine/Cousine-Regular.ttf"},
    {"Cousine-Bold.ttf",    "https://github.com/google/fonts/raw/main/ofl/cousine/Cousine-Bold.ttf"},
    {"Carlito-Regular.ttf", "https://github.com/google/fonts/raw/main/ofl/carlito/Carlito-Regular.ttf"},
    {"Carlito-Bold.ttf",    "https://github.com/google/fonts/raw/main/ofl/carlito/Carlito-Bold.ttf"},
};

size_t curl_write_to_vec(void* ptr, size_t size, size_t nmemb, void* userdata) {
  auto* buf = static_cast<std::vector<uint8_t>*>(userdata);
  size_t total = size * nmemb;
  auto* bytes = static_cast<const uint8_t*>(ptr);
  buf->insert(buf->end(), bytes, bytes + total);
  return total;
}

bool download_to_memory(const char* url, std::vector<uint8_t>& out, std::string* err_out) {
  CURL* curl = curl_easy_init();
  if (!curl) {
    if (err_out) *err_out = "curl_easy_init() failed";
    return false;
  }

  out.clear();
  curl_easy_setopt(curl, CURLOPT_URL, url);
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, "urn-redist/1.0");
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 120L);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_to_vec);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &out);

  CURLcode res = curl_easy_perform(curl);
  long http_code = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
  curl_easy_cleanup(curl);

  if (res != CURLE_OK) {
    if (err_out) {
      *err_out = std::string("HTTP download failed (") + curl_easy_strerror(res) +
                 ", status=" + std::to_string(http_code) + ")";
    }
    return false;
  }
  return true;
}

bool extract_nupkg_dlls(const std::vector<uint8_t>& zip_bytes,
                        const fs::path& sys32_root,
                        std::string_view x64_prefix,
                        std::string_view x86_prefix,
                        size_t* extracted_count,
                        std::string* err_out) {
  zip_error_t zerr;
  zip_error_init(&zerr);

  zip_source_t* src = zip_source_buffer_create(zip_bytes.data(), zip_bytes.size(), 0, &zerr);
  if (!src) {
    if (err_out) *err_out = std::string("zip_source_buffer_create: ") + zip_error_strerror(&zerr);
    zip_error_fini(&zerr);
    return false;
  }

  zip_t* za = zip_open_from_source(src, ZIP_RDONLY, &zerr);
  if (!za) {
    if (err_out) *err_out = std::string("zip_open_from_source: ") + zip_error_strerror(&zerr);
    zip_source_free(src);
    zip_error_fini(&zerr);
    return false;
  }

  std::error_code ec;
  fs::create_directories(sys32_root / "x64", ec);
  fs::create_directories(sys32_root / "x86", ec);

  zip_int64_t num_entries = zip_get_num_entries(za, 0);
  size_t count = 0;

  for (zip_int64_t i = 0; i < num_entries; ++i) {
    const char* raw_name = zip_get_name(za, i, 0);
    if (!raw_name) continue;
    std::string_view name(raw_name);

    fs::path dest_dir;
    std::string_view rel_file;
    if (!x64_prefix.empty() && name.starts_with(x64_prefix)) {
      dest_dir = sys32_root / "x64";
      rel_file = name.substr(x64_prefix.size());
    } else if (!x86_prefix.empty() && name.starts_with(x86_prefix)) {
      dest_dir = sys32_root / "x86";
      rel_file = name.substr(x86_prefix.size());
    } else {
      continue;
    }

    // Only extract top-level .dll files under the target native/ directory
    if (rel_file.empty() || rel_file.find('/') != std::string_view::npos) continue;
    std::string lower_name = utf::ascii_lower(rel_file);
    if (!lower_name.ends_with(".dll")) continue;

    zip_file_t* zf = zip_fopen_index(za, i, 0);
    if (!zf) continue;

    fs::path out_path = dest_dir / lower_name;
    fs::path tmp_path = out_path;
    tmp_path += ".tmp";

    std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
    if (!ofs) {
      zip_fclose(zf);
      continue;
    }

    char buf[16384];
    zip_int64_t n = 0;
    while ((n = zip_fread(zf, buf, sizeof(buf))) > 0) {
      ofs.write(buf, n);
    }
    zip_fclose(zf);
    ofs.close();

    if (n < 0) {
      fs::remove(tmp_path, ec);
      continue;
    }

    fs::rename(tmp_path, out_path, ec);
    ++count;
  }

  zip_close(za);
  zip_error_fini(&zerr);
  if (extracted_count) *extracted_count = count;
  return true;
}

bool extract_selected_zip_files(const std::vector<uint8_t>& zip_bytes,
                                const fs::path& dst_dir,
                                const char* const* want_names,
                                size_t want_count,
                                size_t* extracted_count,
                                std::string* err_out) {
  zip_error_t zerr;
  zip_error_init(&zerr);
  zip_source_t* src = zip_source_buffer_create(zip_bytes.data(), zip_bytes.size(), 0, &zerr);
  if (!src) {
    if (err_out) *err_out = zip_error_strerror(&zerr);
    zip_error_fini(&zerr);
    return false;
  }
  zip_t* za = zip_open_from_source(src, ZIP_RDONLY, &zerr);
  if (!za) {
    zip_source_free(src);
    if (err_out) *err_out = zip_error_strerror(&zerr);
    zip_error_fini(&zerr);
    return false;
  }
  std::error_code ec;
  fs::create_directories(dst_dir, ec);
  size_t count = 0;
  zip_int64_t nentries = zip_get_num_entries(za, 0);
  for (zip_int64_t i = 0; i < nentries; ++i) {
    const char* name = zip_get_name(za, i, 0);
    if (!name) continue;
    std::string_view sv(name);
    size_t slash = sv.find_last_of('/');
    std::string_view base = (slash != std::string_view::npos) ? sv.substr(slash + 1) : sv;
    bool wanted = false;
    for (size_t w = 0; w < want_count; ++w) {
      if (base == want_names[w]) { wanted = true; break; }
    }
    if (!wanted) continue;
    fs::path out_path = dst_dir / std::string(base);
    if (fs::is_regular_file(out_path, ec)) continue;
    zip_file_t* zf = zip_fopen_index(za, i, 0);
    if (!zf) continue;
    fs::path tmp_path = out_path;
    tmp_path += ".tmp";
    std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
    if (!ofs) { zip_fclose(zf); continue; }
    char buf[65536];
    zip_int64_t n = 0;
    while ((n = zip_fread(zf, buf, sizeof(buf))) > 0) ofs.write(buf, n);
    zip_fclose(zf);
    ofs.close();
    if (n < 0) { fs::remove(tmp_path, ec); continue; }
    fs::rename(tmp_path, out_path, ec);
    ++count;
  }
  zip_close(za);
  zip_error_fini(&zerr);
  if (extracted_count) *extracted_count = count;
  return true;
}
#endif // URN_WITH_REDIST_DOWNLOAD

} // namespace

fs::path default_sys32_dir() {
  if (const char* env = std::getenv("URN_SYS32_DIR"); env && env[0]) {
    return fs::path(env);
  }
  if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && xdg[0]) {
    return fs::path(xdg) / "urn" / "sys32";
  }
  if (const char* home = std::getenv("HOME"); home && home[0]) {
    return fs::path(home) / ".local" / "share" / "urn" / "sys32";
  }
  return fs::temp_directory_path() / "urn_sys32";
}

bool is_redist_dll(std::string_view dll_name_lower) {
  return dll_name_lower == "vcruntime140.dll" ||
         dll_name_lower == "vcruntime140_1.dll" ||
         dll_name_lower == "msvcp140.dll" ||
         dll_name_lower == "msvcp140_1.dll" ||
         dll_name_lower == "msvcp140_2.dll" ||
         dll_name_lower == "concrt140.dll" ||
         dll_name_lower == "vccorlib140.dll" ||
         dll_name_lower == "ucrtbase.dll" ||
         dll_name_lower == "d3dcompiler_47.dll" ||
         dll_name_lower == "rgss202e.dll" ||
         dll_name_lower == "rgss202j.dll" ||
         dll_name_lower == "rgss300.dll" ||
         dll_name_lower == "rgss301.dll" ||
         dll_name_lower.starts_with("api-ms-win-crt-");
}

fs::path resolve_sys32_dll(std::string_view dll_name_lower, bool is_32bit) {
  // Windows API-set forwarders `api-ms-win-crt-*-l1-1-0.dll` all forward to `ucrtbase.dll`.
  std::string_view target = dll_name_lower.starts_with("api-ms-win-crt-")
      ? std::string_view("ucrtbase.dll")
      : dll_name_lower;

  std::error_code ec;
  fs::path candidate = default_sys32_dir() / (is_32bit ? "x86" : "x64") / target;
  if (fs::is_regular_file(candidate, ec)) {
    return candidate;
  }
  return {};
}

bool needs_bootstrap(bool is_32bit) {
  if (is_32bit) {
    for (const char* dll : kRequiredX86) {
      if (resolve_sys32_dll(dll, true).empty()) return true;
    }
    return false;
  }
  for (const char* dll : kRequiredX64) {
    if (resolve_sys32_dll(dll, false).empty()) return true;
  }
  return false;
}

bool ensure_bootstrapped(bool is_32bit, std::string* err_out) {
  if (!needs_bootstrap(is_32bit)) {
    return true;
  }

#if !defined(URN_WITH_REDIST_DOWNLOAD)
  if (err_out) *err_out = "Built without libcurl/libzip redist downloader";
  URN_WARN("redist", "Missing redistributable DLLs in %s (built without libcurl/libzip)",
           default_sys32_dir().string().c_str());
  return false;
#else
  fs::path sys32 = default_sys32_dir();
  std::error_code ec;
  fs::create_directories(sys32 / "x64", ec);
  fs::create_directories(sys32 / "x86", ec);

  // 1. Copy ucrtbase.dll / d3dcompiler_47.dll from system Wine PE dirs if installed locally
  const fs::path wine_dirs[2][3] = {
      {"/usr/lib/wine/x86_64-windows", "/usr/lib/x86_64-linux-gnu/wine/x86_64-windows", "/usr/lib64/wine/x86_64-windows"},
      {"/usr/lib/wine/i386-windows", "/usr/lib/i386-linux-gnu/wine/i386-windows", "/usr/lib/x86_64-linux-gnu/wine/i386-windows"},
  };
  const char* arch_dirs[2] = {"x64", "x86"};
  for (int a = 0; a < 2; ++a) {
    for (const char* dll : kSystemFallbackDlls) {
      fs::path dst = sys32 / arch_dirs[a] / dll;
      if (fs::is_regular_file(dst, ec)) continue;
      for (const fs::path& dir : wine_dirs[a]) {
        fs::path src = dir / dll;
        if (fs::is_regular_file(src, ec)) {
          fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
          if (!ec) {
            URN_INFO("redist", "Seeded %s/%s from %s", arch_dirs[a], dll, src.string().c_str());
          }
          break;
        }
      }
    }
  }

  // 2. Download VC++ 2015-2022 Runtime NuGet package if msvcp140/vcruntime140 are missing
  bool need_vc = resolve_sys32_dll("msvcp140.dll", is_32bit).empty() ||
                 resolve_sys32_dll("vcruntime140.dll", is_32bit).empty();
  if (!need_vc) {
    return !needs_bootstrap(is_32bit);
  }

  URN_INFO("redist", "Bootstrapping Windows redistributable DLLs into %s ...",
           sys32.string().c_str());

  for (const auto& pkg : kPackages) {
    URN_INFO("redist", "Downloading %s ...", pkg.name);
    std::vector<uint8_t> zip_bytes;
    std::string dl_err;
    if (!download_to_memory(pkg.url, zip_bytes, &dl_err)) {
      URN_WARN("redist", "Failed to download %s: %s", pkg.name, dl_err.c_str());
      if (err_out) *err_out = dl_err;
      return false;
    }

    size_t count = 0;
    std::string ex_err;
    if (!extract_nupkg_dlls(zip_bytes, sys32, pkg.x64_prefix, pkg.x86_prefix, &count, &ex_err)) {
      URN_WARN("redist", "Failed to extract %s: %s", pkg.name, ex_err.c_str());
      if (err_out) *err_out = ex_err;
      return false;
    }
    URN_INFO("redist", "Extracted %zu DLLs from %s (%.2f MB)",
             count, pkg.name, static_cast<double>(zip_bytes.size()) / (1024.0 * 1024.0));
  }

  return !needs_bootstrap(is_32bit);
#endif
}

fs::path default_fonts_dir() {
  if (const char* env = std::getenv("URN_FONTS_DIR"); env && env[0]) {
    return fs::path(env);
  }
  if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && xdg[0]) {
    return fs::path(xdg) / "urn" / "fonts";
  }
  if (const char* home = std::getenv("HOME"); home && home[0]) {
    return fs::path(home) / ".local" / "share" / "urn" / "fonts";
  }
  return fs::temp_directory_path() / "urn_fonts";
}

bool needs_fonts() {
  std::error_code ec;
  fs::path dir = default_fonts_dir();
  if (!fs::is_regular_file(dir / "DejaVuSans.ttf", ec)) return true;
  if (!fs::is_regular_file(dir / "DejaVuSans-Bold.ttf", ec)) return true;
  if (!fs::is_regular_file(dir / "Arimo-VF.ttf", ec)) return true;
  if (!fs::is_regular_file(dir / "Tinos-Regular.ttf", ec)) return true;
  if (!fs::is_regular_file(dir / "Cousine-Regular.ttf", ec)) return true;
  if (!fs::is_regular_file(dir / "Carlito-Regular.ttf", ec)) return true;
  return false;
}

bool ensure_fonts(std::string* err_out) {
  if (!needs_fonts()) return true;
#if !defined(URN_WITH_REDIST_DOWNLOAD)
  if (err_out) *err_out = "Built without libcurl/libzip downloader";
  return false;
#else
  fs::path dir = default_fonts_dir();
  std::error_code ec;
  fs::create_directories(dir, ec);

  bool need_dejavu = false;
  for (const char* fn : kDejaVuWantFiles) {
    if (!fs::is_regular_file(dir / fn, ec)) { need_dejavu = true; break; }
  }
  if (need_dejavu) {
    URN_INFO("redist", "Downloading metric-compatible core fonts (DejaVu) into %s ...",
             dir.string().c_str());
    std::vector<uint8_t> zip_bytes;
    std::string dl_err;
    if (download_to_memory(kDejaVuZipUrl, zip_bytes, &dl_err)) {
      size_t count = 0;
      std::string ex_err;
      if (extract_selected_zip_files(zip_bytes, dir, kDejaVuWantFiles,
                                     std::size(kDejaVuWantFiles), &count, &ex_err)) {
        URN_INFO("redist", "Extracted %zu DejaVu font files", count);
      } else if (err_out) {
        *err_out = ex_err;
      }
    } else {
      URN_WARN("redist", "Failed to download DejaVu fonts: %s", dl_err.c_str());
      if (err_out) *err_out = dl_err;
    }
  }

  for (const auto& f : kDirectFonts) {
    fs::path dst = dir / f.filename;
    if (fs::is_regular_file(dst, ec)) continue;
    std::vector<uint8_t> bytes;
    std::string dl_err;
    if (!download_to_memory(f.url, bytes, &dl_err) || bytes.empty()) {
      URN_WARN("redist", "Failed to download font %s: %s", f.filename, dl_err.c_str());
      if (err_out && err_out->empty()) *err_out = dl_err;
      continue;
    }
    fs::path tmp = dst;
    tmp += ".tmp";
    std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
    if (ofs) {
      ofs.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
      ofs.close();
      fs::rename(tmp, dst, ec);
    }
  }
  return !needs_fonts();
#endif
}

fs::path default_rtp_dir() {
  if (const char* env = std::getenv("URN_RTP_DIR"); env && env[0]) {
    return fs::path(env);
  }
  if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && xdg[0]) {
    return fs::path(xdg) / "urn" / "rtp";
  }
  if (const char* home = std::getenv("HOME"); home && home[0]) {
    return fs::path(home) / ".local" / "share" / "urn" / "rtp";
  }
  return fs::temp_directory_path() / "urn_rtp";
}

fs::path rtp_dir_for(RtpKind kind) {
  switch (kind) {
    case RtpKind::RpgVx:    return default_rtp_dir() / "RPGVX";
    case RtpKind::RpgVxAce: return default_rtp_dir() / "RPGVXAce";
  }
  return default_rtp_dir();
}

bool is_rtp_installed(RtpKind kind) {
  std::error_code ec;
  fs::path dir = rtp_dir_for(kind);
  return fs::is_directory(dir / "Graphics", ec) && fs::is_directory(dir / "Audio", ec);
}

#if defined(URN_WITH_REDIST_DOWNLOAD)
namespace {

size_t curl_file_write_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
  auto* ofs = static_cast<std::ofstream*>(userdata);
  size_t total = size * nmemb;
  ofs->write(ptr, static_cast<std::streamsize>(total));
  return ofs->good() ? total : 0;
}

bool download_to_file(const char* url, const fs::path& dst, std::string* err_out) {
  std::ofstream ofs(dst, std::ios::binary | std::ios::trunc);
  if (!ofs) {
    if (err_out) *err_out = "failed to open output file " + dst.string();
    return false;
  }
  CURL* curl = curl_easy_init();
  if (!curl) {
    if (err_out) *err_out = "curl_easy_init failed";
    return false;
  }
  curl_easy_setopt(curl, CURLOPT_URL, url);
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 8L);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, "urn-bootstrap/0.1");
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 300L);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &curl_file_write_cb);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ofs);
  CURLcode res = curl_easy_perform(curl);
  long http_code = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
  curl_easy_cleanup(curl);
  ofs.close();
  if (res != CURLE_OK) {
    if (err_out) *err_out = std::string("curl error: ") + curl_easy_strerror(res);
    return false;
  }
  if (http_code < 200 || http_code >= 300) {
    if (err_out) *err_out = "HTTP status " + std::to_string(http_code) + " for " + url;
    return false;
  }
  return true;
}

bool extract_zip_all(const fs::path& zip_path, const fs::path& out_dir, std::string* err_out) {
  int zerr_code = 0;
  zip_t* za = zip_open(zip_path.c_str(), ZIP_RDONLY, &zerr_code);
  if (!za) {
    zip_error_t ze;
    zip_error_init_with_code(&ze, zerr_code);
    if (err_out) *err_out = zip_error_strerror(&ze);
    zip_error_fini(&ze);
    return false;
  }
  std::error_code ec;
  fs::create_directories(out_dir, ec);
  zip_int64_t nentries = zip_get_num_entries(za, 0);
  for (zip_int64_t i = 0; i < nentries; ++i) {
    const char* name = zip_get_name(za, i, 0);
    if (!name || !name[0]) continue;
    std::string rel(name);
    if (rel.find("..") != std::string::npos || rel[0] == '/') continue;
    fs::path dst = out_dir / rel;
    if (rel.back() == '/') {
      fs::create_directories(dst, ec);
      continue;
    }
    fs::create_directories(dst.parent_path(), ec);
    zip_file_t* zf = zip_fopen_index(za, i, 0);
    if (!zf) continue;
    std::ofstream ofs(dst, std::ios::binary | std::ios::trunc);
    char buf[65536];
    zip_int64_t n = 0;
    while (ofs && (n = zip_fread(zf, buf, sizeof(buf))) > 0) ofs.write(buf, n);
    zip_fclose(zf);
  }
  zip_close(za);
  return true;
}

bool run_innoextract(const fs::path& setup_exe, const fs::path& out_dir, std::string* err_out) {
  std::string cmd = "innoextract";
  std::string arg_s = "-s";
  std::string arg_d = "-d";
  std::string dir_s = out_dir.string();
  std::string exe_s = setup_exe.string();
  char* argv[] = {cmd.data(), arg_s.data(), arg_d.data(), dir_s.data(), exe_s.data(), nullptr};
  pid_t pid = 0;
  int rc = ::posix_spawnp(&pid, "innoextract", nullptr, nullptr, argv, environ);
  if (rc != 0) {
    if (err_out) {
      *err_out = "failed to run 'innoextract' (install it via your package manager, e.g. pacman -S innoextract / apt install innoextract)";
    }
    return false;
  }
  int status = 0;
  ::waitpid(pid, &status, 0);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    if (err_out) *err_out = "innoextract exited with status " + std::to_string(WEXITSTATUS(status));
    return false;
  }
  return true;
}

} // namespace
#endif

bool ensure_rtp(RtpKind kind, std::string* err_out) {
  if (is_rtp_installed(kind)) return true;
#if !defined(URN_WITH_REDIST_DOWNLOAD)
  if (err_out) *err_out = "Built without libcurl/libzip downloader (extract RTP into " + rtp_dir_for(kind).string() + ")";
  return false;
#else
  const char* url = (kind == RtpKind::RpgVx)
      ? "https://assets.rpgmakerweb.com/vx_rtp102e.zip"
      : "https://assets.rpgmakerweb.com/RPGVXAce_RTP.zip";
  const char* tag = (kind == RtpKind::RpgVx) ? "rpgvx" : "rpgvxace";

  std::error_code ec;
  fs::path tmp_root = fs::temp_directory_path() / ("urn_rtp_dl_" + std::string(tag) + "_" + std::to_string(::getpid()));
  fs::path zip_path = tmp_root / "rtp.zip";
  fs::path unzip_dir = tmp_root / "unzip";
  fs::path inno_dir  = tmp_root / "inno";
  fs::create_directories(tmp_root, ec);

  auto cleanup = [&]() { fs::remove_all(tmp_root, ec); };

  URN_INFO("redist", "Downloading %s from %s ...", tag, url);
  if (!download_to_file(url, zip_path, err_out)) {
    cleanup();
    return false;
  }
  if (!extract_zip_all(zip_path, unzip_dir, err_out)) {
    cleanup();
    return false;
  }

  // Locate Setup.exe inside extracted zip
  fs::path setup_exe;
  for (const auto& entry : fs::recursive_directory_iterator(unzip_dir, ec)) {
    if (!entry.is_regular_file(ec)) continue;
    std::string fn = entry.path().filename().string();
    for (char& c : fn) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (fn == "setup.exe") {
      setup_exe = entry.path();
      break;
    }
  }
  if (setup_exe.empty()) {
    if (err_out) *err_out = "Setup.exe not found inside RTP zip";
    cleanup();
    return false;
  }

  fs::create_directories(inno_dir, ec);
  if (!run_innoextract(setup_exe, inno_dir, err_out)) {
    cleanup();
    return false;
  }

  fs::path src_app = fs::is_directory(inno_dir / "app", ec) ? (inno_dir / "app") : inno_dir;
  fs::path dst_dir = rtp_dir_for(kind);
  fs::remove_all(dst_dir, ec);
  fs::create_directories(dst_dir.parent_path(), ec);
  fs::rename(src_app, dst_dir, ec);
  if (ec) {
    ec.clear();
    fs::create_directories(dst_dir, ec);
    fs::copy(src_app, dst_dir, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    if (ec) {
      if (err_out) *err_out = "failed to copy RTP files to " + dst_dir.string() + ": " + ec.message();
      cleanup();
      return false;
    }
  }

  // Stage any RGSS*.dll into sys32/x86 and *.ttf fonts into fonts cache automatically!
  fs::path x86_dir = default_sys32_dir() / "x86";
  fs::path fnt_dir = default_fonts_dir();
  fs::create_directories(x86_dir, ec);
  fs::create_directories(fnt_dir, ec);
  auto stage_extras = [&](const fs::path& root) {
    if (!fs::is_directory(root, ec)) return;
    for (const auto& entry : fs::recursive_directory_iterator(root, ec)) {
      if (!entry.is_regular_file(ec)) continue;
      std::string fn = entry.path().filename().string();
      std::string low = fn;
      for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      if (low.starts_with("rgss") && low.ends_with(".dll")) {
        fs::copy_file(entry.path(), x86_dir / low, fs::copy_options::overwrite_existing, ec);
      } else if (low.ends_with(".ttf") || low.ends_with(".otf")) {
        fs::copy_file(entry.path(), fnt_dir / fn, fs::copy_options::skip_existing, ec);
      }
    }
  };
  stage_extras(inno_dir);
  stage_extras(dst_dir);

  cleanup();
  if (!is_rtp_installed(kind)) {
    if (err_out) *err_out = "extracted RTP is missing expected Graphics/Audio directories";
    return false;
  }
  return true;
#endif
}

} // namespace urn::redist
