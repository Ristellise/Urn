#include "redist/redist_manager.hpp"

#include "common/log.hpp"

#if defined(URN_WITH_REDIST_DOWNLOAD)
#include <curl/curl.h>
#include <zip.h>
#endif

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <vector>

namespace urn::redist {

namespace fs = std::filesystem;

namespace {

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

constexpr const char* kSystemFallbackDlls[] = {
    "ucrtbase.dll",
    "d3dcompiler_47.dll",
};

std::string to_lower_ascii(std::string_view s) {
  std::string out(s);
  std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return out;
}

#if defined(URN_WITH_REDIST_DOWNLOAD)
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
    std::string lower_name = to_lower_ascii(rel_file);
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
      {"/usr/lib/wine/x86_64-windows", "/usr/lib/x86_64-linux-gnu/wine/x86_64-windows", "/usr/lib/wine64/x86_64-windows"},
      {"/usr/lib/wine/i386-windows", "/usr/lib/i386-linux-gnu/wine/i386-windows", "/usr/lib/wine/i386-windows"},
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

} // namespace urn::redist
