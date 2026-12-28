#include "runtime/win32_types.hpp"
#include "cpu/exec_backend.hpp"
#include "ashes/kernel/object_table.hpp"
#include "runtime/runtime.hpp"
#include "cpu/win64_ctx.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <SDL3/SDL.h>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace urn::win32 {

namespace {
namespace fs = std::filesystem;

struct OVERLAPPED_EX {
  uintptr_t Internal;
  uintptr_t InternalHigh;
  DWORD Offset;
  DWORD OffsetHigh;
  HANDLE hEvent;
};

URN_MS_ABI BOOL k32_CancelIo(HANDLE /*h*/) { return 1; }
URN_MS_ABI BOOL k32_CancelIoEx(HANDLE /*h*/, OVERLAPPED_EX* /*ov*/) { return 1; }
URN_MS_ABI BOOL k32_GetOverlappedResult(HANDLE /*h*/, OVERLAPPED_EX* ov, DWORD* transferred, BOOL /*wait*/) {
  if (transferred) *transferred = ov ? static_cast<DWORD>(ov->InternalHigh) : 0;
  return 1;
}

URN_MS_ABI BOOL k32_PeekNamedPipe(HANDLE h, void* buf, DWORD sz, DWORD* read_out, DWORD* avail_out, DWORD* left_out) {
  int fd = get_host_fd(h);
  int avail = 0;
  if (fd >= 0) ::ioctl(fd, FIONREAD, &avail);
  if (avail_out) *avail_out = static_cast<DWORD>(std::max(0, avail));
  if (left_out) *left_out = static_cast<DWORD>(std::max(0, avail));
  if (read_out) *read_out = 0;
  if (fd >= 0 && buf && sz > 0 && avail > 0) {
    ssize_t n = ::read(fd, buf, std::min<DWORD>(sz, static_cast<DWORD>(avail)));
    if (n > 0 && read_out) *read_out = static_cast<DWORD>(n);
  }
  return fd >= 0 ? 1 : 0;
}

URN_MS_ABI DWORD k32_GetConsoleProcessList(DWORD* pids, DWORD count) {
  if (pids && count >= 1) pids[0] = static_cast<DWORD>(::getpid());
  return 1u;
}
URN_MS_ABI DWORD k32_GetConsoleTitleW(LPWSTR buf, DWORD nsize) {
  if (!buf || nsize == 0) return 0;
  const char16_t kTitle[] = u"Urn";
  DWORD n = std::min<DWORD>(nsize - 1, 3u);
  std::memcpy(buf, kTitle, n * sizeof(char16_t));
  buf[n] = 0;
  return n;
}
URN_MS_ABI DWORD k32_GetConsoleTitleA(LPSTR buf, DWORD nsize) {
  if (!buf || nsize == 0) return 0;
  DWORD n = std::min<DWORD>(nsize - 1, 3u);
  std::memcpy(buf, "Urn", n);
  buf[n] = '\0';
  return n;
}
URN_MS_ABI BOOL k32_SetConsoleTitleW(LPCWSTR) { return 1; }
URN_MS_ABI BOOL k32_SetConsoleTitleA(LPCSTR)  { return 1; }

URN_MS_ABI BOOL k32_ReadConsoleW(HANDLE /*h*/, void* /*buf*/, DWORD /*n*/, DWORD* read_out, void*) {
  if (read_out) *read_out = 0;
  return 0;
}
URN_MS_ABI uint32_t k32_GetConsoleCP() { return 65001; }

URN_MS_ABI BOOL k32_GetNumberOfConsoleInputEvents(HANDLE /*h*/, DWORD* out_num) {
  if (out_num) *out_num = 0;
  return 1;
}

URN_MS_ABI BOOL k32_PeekConsoleInput(HANDLE /*h*/, void* /*buf*/, DWORD /*len*/, DWORD* out_read) {
  if (out_read) *out_read = 0;
  return 1;
}

URN_MS_ABI BOOL k32_ReadConsoleInput(HANDLE /*h*/, void* /*buf*/, DWORD /*len*/, DWORD* out_read) {
  if (out_read) *out_read = 0;
  return 1;
}
URN_MS_ABI BOOL k32_SetConsoleCtrlHandler(void* /*cb*/, BOOL /*add*/) { return 1; }
URN_MS_ABI void k32_DebugBreak() { URN_WARN("k32", "DebugBreak() called by guest"); }

URN_MS_ABI void k32_RtlUnwind(void* target_frame, void* target_ip, void* rec, void* ret_val) {
  using Fn = void (URN_MS_ABI*)(void*, void*, void*, void*, void*, void*);
  auto* m = Runtime::instance().find_loaded_module("ntdll.dll");
  if (m) {
    if (auto fn = reinterpret_cast<Fn>(Runtime::instance().get_host_proc_address("kernel32.dll", "RtlUnwindEx"))) {
      fn(target_frame, target_ip, rec, ret_val, nullptr, nullptr);
    }
  }
}

URN_MS_ABI int32_t k32_lstrcmpA(LPCSTR s1, LPCSTR s2) {
  if (!s1 || !s2) return (s1 == s2) ? 0 : (s1 ? 1 : -1);
  return std::strcmp(s1, s2);
}

URN_MS_ABI int32_t k32_lstrcmpiA(LPCSTR s1, LPCSTR s2) {
  if (!s1 || !s2) return (s1 == s2) ? 0 : (s1 ? 1 : -1);
  while (*s1 && *s2) {
    int c1 = std::tolower(static_cast<unsigned char>(*s1++));
    int c2 = std::tolower(static_cast<unsigned char>(*s2++));
    if (c1 != c2) return c1 - c2;
  }
  return std::tolower(static_cast<unsigned char>(*s1)) - std::tolower(static_cast<unsigned char>(*s2));
}

URN_MS_ABI int32_t k32_lstrcmpiW(LPCWSTR s1, LPCWSTR s2) {
  if (!s1 || !s2) return (s1 == s2) ? 0 : (s1 ? 1 : -1);
  auto lo = [](char16_t c) -> char16_t { return (c >= 'A' && c <= 'Z') ? static_cast<char16_t>(c + 32) : c; };
  while (*s1 && lo(*s1) == lo(*s2)) { ++s1; ++s2; }
  return static_cast<int32_t>(lo(*s1)) - static_cast<int32_t>(lo(*s2));
}

URN_MS_ABI DWORD k32_GetPrivateProfileStringW(LPCWSTR app, LPCWSTR key, LPCWSTR def,
                                              LPWSTR out, DWORD nsize, LPCWSTR file) {
  if (!out || nsize == 0) return 0;
  std::string result = utf::wstr_to_utf8(def);
  auto trim = [](std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
    size_t p = 0;
    while (p < s.size() && (s[p] == ' ' || s[p] == '\t')) ++p;
    return s.substr(p);
  };
  auto unquote = [](std::string s) {
    if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\''))) {
      return s.substr(1, s.size() - 2);
    }
    return s;
  };
  if (file) {
    std::string fpath = utf::wstr_to_utf8(file);
    fs::path hp = Runtime::instance().vfs.to_host_path(fpath, false);
    std::ifstream ifs(hp, std::ios::binary);
    if (ifs.is_open()) {
      std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
      if (raw.size() >= 2 && static_cast<uint8_t>(raw[0]) == 0xFF && static_cast<uint8_t>(raw[1]) == 0xFE) {
        size_t wlen = (raw.size() - 2) / 2;
        std::u16string u16(wlen, u'\0');
        std::memcpy(u16.data(), raw.data() + 2, wlen * 2);
        raw = utf::utf16_to_utf8(u16);
      } else if (raw.size() >= 3 && static_cast<uint8_t>(raw[0]) == 0xEF &&
                 static_cast<uint8_t>(raw[1]) == 0xBB && static_cast<uint8_t>(raw[2]) == 0xBF) {
        raw.erase(0, 3);
      }
      if (!app || !key) {
        std::string sec_want = utf::wstr_to_lower_utf8(app);
        std::vector<std::u16string> items;
        std::string cur_sec;
        size_t pos = 0;
        while (pos <= raw.size()) {
          size_t nl = raw.find('\n', pos);
          std::string line = trim(raw.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
          pos = (nl == std::string::npos) ? (raw.size() + 1) : (nl + 1);
          if (line.empty() || line[0] == ';' || line[0] == '#') continue;
          if (line.front() == '[' && line.back() == ']') {
            std::string sname = trim(line.substr(1, line.size() - 2));
            cur_sec = utf::ascii_lower(sname);
            if (!app) items.push_back(utf::utf8_to_utf16(sname));
            continue;
          }
          if (app && !key && cur_sec == sec_want) {
            size_t eq = line.find('=');
            if (eq != std::string::npos) items.push_back(utf::utf8_to_utf16(trim(line.substr(0, eq))));
          }
        }
        if (nsize <= 2) { out[0] = 0; if (nsize == 2) out[1] = 0; return 0; }
        DWORD written = 0;
        for (const auto& it : items) {
          for (char16_t ch : it) {
            if (written + 2 >= nsize) { out[written] = 0; out[written + 1] = 0; return nsize - 2; }
            out[written++] = ch;
          }
          if (written + 2 >= nsize) { out[written] = 0; out[written + 1] = 0; return nsize - 2; }
          out[written++] = 0;
        }
        out[written] = 0;
        if (written == 0 && nsize >= 2) out[1] = 0;
        return written > 0 ? (written - 1) : 0;
      }
      std::string sec_want = utf::wstr_to_lower_utf8(app);
      std::string key_want = utf::wstr_to_lower_utf8(key);
      std::string cur_sec;
      size_t pos = 0;
      while (pos <= raw.size()) {
        size_t nl = raw.find('\n', pos);
        std::string line = trim(raw.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
        pos = (nl == std::string::npos) ? (raw.size() + 1) : (nl + 1);
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;
        if (line.front() == '[' && line.back() == ']') {
          cur_sec = utf::ascii_lower(trim(line.substr(1, line.size() - 2)));
          continue;
        }
        if (cur_sec == sec_want) {
          size_t eq = line.find('=');
          if (eq != std::string::npos) {
            std::string k = utf::ascii_lower(trim(line.substr(0, eq)));
            if (k == key_want) {
              result = unquote(trim(line.substr(eq + 1)));
              break;
            }
          }
        }
      }
    }
  }
  std::u16string w = utf::utf8_to_utf16(result);
  DWORD c = static_cast<DWORD>(std::min<size_t>(w.size(), nsize - 1));
  std::memcpy(out, w.data(), c * sizeof(char16_t));
  out[c] = 0;
  return c;
}

URN_MS_ABI DWORD k32_GetPrivateProfileStringA(LPCSTR app, LPCSTR key, LPCSTR def,
                                              LPSTR out, DWORD nsize, LPCSTR file) {
  if (!out || nsize == 0) return 0;
  std::string result = def ? std::string(def) : "";
  auto trim = [](std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
    size_t p = 0;
    while (p < s.size() && (s[p] == ' ' || s[p] == '\t')) ++p;
    return s.substr(p);
  };
  auto unquote = [](std::string s) {
    if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\''))) {
      return s.substr(1, s.size() - 2);
    }
    return s;
  };
  if (file && app && key) {
    fs::path hp = Runtime::instance().vfs.to_host_path(file, false);
    std::ifstream ifs(hp, std::ios::binary);
    if (ifs.is_open()) {
      std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
      if (raw.size() >= 3 && static_cast<uint8_t>(raw[0]) == 0xEF &&
          static_cast<uint8_t>(raw[1]) == 0xBB && static_cast<uint8_t>(raw[2]) == 0xBF) {
        raw.erase(0, 3);
      }
      std::string sec_want = utf::ascii_lower(app);
      std::string key_want = utf::ascii_lower(key);
      std::string cur_sec;
      size_t pos = 0;
      while (pos <= raw.size()) {
        size_t nl = raw.find('\n', pos);
        std::string line = trim(raw.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
        pos = (nl == std::string::npos) ? (raw.size() + 1) : (nl + 1);
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;
        if (line.front() == '[' && line.back() == ']') {
          cur_sec = utf::ascii_lower(trim(line.substr(1, line.size() - 2)));
          continue;
        }
        if (cur_sec == sec_want) {
          size_t eq = line.find('=');
          if (eq != std::string::npos && utf::ascii_lower(trim(line.substr(0, eq))) == key_want) {
            result = unquote(trim(line.substr(eq + 1)));
            break;
          }
        }
      }
    }
    DWORD c = static_cast<DWORD>(std::min<size_t>(result.size(), nsize - 1));
    std::memcpy(out, result.data(), c);
    out[c] = 0;
    return c;
  }
  std::u16string wapp  = app  ? utf::ansi_to_utf16(app)  : std::u16string{};
  std::u16string wkey  = key  ? utf::ansi_to_utf16(key)  : std::u16string{};
  std::u16string wdef  = def  ? utf::ansi_to_utf16(def)  : std::u16string{};
  std::u16string wfile = file ? utf::ansi_to_utf16(file) : std::u16string{};
  std::vector<char16_t> wbuf(std::max<size_t>(nsize * 2, 16), 0);
  k32_GetPrivateProfileStringW(app ? wapp.c_str() : nullptr,
                               key ? wkey.c_str() : nullptr,
                               def ? wdef.c_str() : nullptr,
                               wbuf.data(), static_cast<DWORD>(wbuf.size()),
                               file ? wfile.c_str() : nullptr);
  DWORD written = 0;
  size_t i = 0;
  while (i < wbuf.size() && wbuf[i] != 0) {
    size_t slen = w16len(&wbuf[i]);
    std::string s = utf::utf16_to_utf8(std::u16string_view(&wbuf[i], slen));
    for (char ch : s) {
      if (written + 2 >= nsize) { out[written] = 0; out[written + 1] = 0; return nsize - 2; }
      out[written++] = ch;
    }
    if (written + 2 >= nsize) { out[written] = 0; out[written + 1] = 0; return nsize - 2; }
    out[written++] = 0;
    i += slen + 1;
  }
  out[written] = 0;
  if (written == 0 && nsize >= 2) out[1] = 0;
  return written > 0 ? (written - 1) : 0;
}

URN_MS_ABI DWORD k32_GetPrivateProfileIntW(LPCWSTR app, LPCWSTR key, int32_t def, LPCWSTR file) {
  char16_t buf[64]{};
  if (!app || !key || !file) return static_cast<DWORD>(def);
  char16_t sentinel[] = u"\x01\x02";
  k32_GetPrivateProfileStringW(app, key, sentinel, buf, 64, file);
  if (buf[0] == u'\x01' && buf[1] == u'\x02') return static_cast<DWORD>(def);
  std::string s = utf::wstr_to_utf8(buf);
  if (s.empty()) return 0;
  char* endp = nullptr;
  long v = std::strtol(s.c_str(), &endp, 0);
  return (endp == s.c_str()) ? static_cast<DWORD>(def) : static_cast<DWORD>(v);
}

URN_MS_ABI DWORD k32_GetPrivateProfileIntA(LPCSTR app, LPCSTR key, int32_t def, LPCSTR file) {
  std::u16string wapp  = app  ? utf::utf8_to_utf16(app)  : std::u16string{};
  std::u16string wkey  = key  ? utf::utf8_to_utf16(key)  : std::u16string{};
  std::u16string wfile = file ? utf::utf8_to_utf16(file) : std::u16string{};
  return k32_GetPrivateProfileIntW(app ? wapp.c_str() : nullptr,
                                   key ? wkey.c_str() : nullptr,
                                   def, file ? wfile.c_str() : nullptr);
}

URN_MS_ABI BOOL k32_WritePrivateProfileStringW(LPCWSTR app, LPCWSTR key, LPCWSTR val, LPCWSTR file) {
  if (!app || !file) return 1;
  std::string sec_name = utf::wstr_to_utf8(app);
  std::string sec_want = utf::ascii_lower(sec_name);
  std::string key_name = utf::wstr_to_utf8(key);
  std::string key_want = utf::ascii_lower(key_name);
  std::string val_str  = utf::wstr_to_utf8(val);
  std::string fpath    = utf::wstr_to_utf8(file);

  fs::path rd_path = Runtime::instance().vfs.to_host_path(fpath, false);
  fs::path wr_path = Runtime::instance().vfs.to_host_path(fpath, true);
  std::vector<std::string> lines;
  if (std::ifstream ifs(rd_path); ifs.is_open()) {
    std::string ln;
    while (std::getline(ifs, ln)) {
      if (!ln.empty() && ln.back() == '\r') ln.pop_back();
      lines.push_back(ln);
    }
  }
  auto trim = [](std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
    size_t p = 0;
    while (p < s.size() && (s[p] == ' ' || s[p] == '\t')) ++p;
    return s.substr(p);
  };
  bool sec_found = false, key_done = false;
  size_t sec_end_idx = lines.size();
  std::string cur_sec;
  for (size_t i = 0; i < lines.size(); ++i) {
    std::string t = trim(lines[i]);
    if (!t.empty() && t.front() == '[' && t.back() == ']') {
      if (cur_sec == sec_want && !key_done) sec_end_idx = i;
      cur_sec = utf::ascii_lower(trim(t.substr(1, t.size() - 2)));
      if (cur_sec == sec_want) sec_found = true;
      continue;
    }
    if (cur_sec == sec_want && key) {
      size_t eq = t.find('=');
      if (eq != std::string::npos && utf::ascii_lower(trim(t.substr(0, eq))) == key_want) {
        if (val) lines[i] = key_name + "=" + val_str;
        else lines.erase(lines.begin() + static_cast<ptrdiff_t>(i));
        key_done = true;
        break;
      }
    }
  }
  if (key && val && !key_done) {
    if (!sec_found) {
      lines.push_back("[" + sec_name + "]");
      lines.push_back(key_name + "=" + val_str);
    } else {
      lines.insert(lines.begin() + static_cast<ptrdiff_t>(sec_end_idx), key_name + "=" + val_str);
    }
  }
  std::error_code ec;
  fs::create_directories(wr_path.parent_path(), ec);
  std::ofstream ofs(wr_path, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) return 0;
  for (const auto& l : lines) ofs << l << "\r\n";
  return 1;
}

URN_MS_ABI BOOL k32_WritePrivateProfileStringA(LPCSTR app, LPCSTR key, LPCSTR val, LPCSTR file) {
  std::u16string wapp  = app  ? utf::utf8_to_utf16(app)  : std::u16string{};
  std::u16string wkey  = key  ? utf::utf8_to_utf16(key)  : std::u16string{};
  std::u16string wval  = val  ? utf::utf8_to_utf16(val)  : std::u16string{};
  std::u16string wfile = file ? utf::utf8_to_utf16(file) : std::u16string{};
  return k32_WritePrivateProfileStringW(app ? wapp.c_str() : nullptr,
                                        key ? wkey.c_str() : nullptr,
                                        val ? wval.c_str() : nullptr,
                                        file ? wfile.c_str() : nullptr);
}

URN_MS_ABI BOOL k32_AllocConsole() { return 1; }
URN_MS_ABI BOOL k32_FreeConsole()  { return 1; }

uint16_t atom_from_ptr_a(LPCSTR s) {
  auto v = reinterpret_cast<uintptr_t>(s);
  if (v == 0) return 0;
  if (v < 0x10000ULL) return static_cast<uint16_t>(v);
  return kernel::add_atom(s);
}
uint16_t atom_from_ptr_w(LPCWSTR s) {
  auto v = reinterpret_cast<uintptr_t>(s);
  if (v == 0) return 0;
  if (v < 0x10000ULL) return static_cast<uint16_t>(v);
  return kernel::add_atom(utf::wstr_to_utf8(s));
}

URN_MS_ABI WORD k32_AddAtomA(LPCSTR s)  { return atom_from_ptr_a(s); }
URN_MS_ABI WORD k32_AddAtomW(LPCWSTR s) { return atom_from_ptr_w(s); }
URN_MS_ABI WORD k32_FindAtomA(LPCSTR s) {
  auto v = reinterpret_cast<uintptr_t>(s);
  if (v == 0) return 0;
  if (v < 0x10000ULL) return static_cast<uint16_t>(v);
  uint16_t a = kernel::find_atom(s);
  if (!a) cpu::set_last_error(kErrorFileNotFound);
  return a;
}
URN_MS_ABI WORD k32_FindAtomW(LPCWSTR s) {
  auto v = reinterpret_cast<uintptr_t>(s);
  if (v == 0) return 0;
  if (v < 0x10000ULL) return static_cast<uint16_t>(v);
  uint16_t a = kernel::find_atom(utf::wstr_to_utf8(s));
  if (!a) cpu::set_last_error(kErrorFileNotFound);
  return a;
}
URN_MS_ABI DWORD k32_GetAtomNameA(WORD atom, LPSTR buf, int32_t size) {
  if (!buf || size <= 0) return 0;
  std::string s = kernel::get_atom_name(atom);
  if (s.empty()) { cpu::set_last_error(kErrorInvalidHandle); return 0; }
  size_t n = std::min<size_t>(s.size(), static_cast<size_t>(size - 1));
  std::memcpy(buf, s.data(), n);
  buf[n] = '\0';
  return static_cast<DWORD>(n);
}
URN_MS_ABI DWORD k32_GetAtomNameW(WORD atom, LPWSTR buf, int32_t size) {
  if (!buf || size <= 0) return 0;
  std::string s = kernel::get_atom_name(atom);
  if (s.empty()) { cpu::set_last_error(kErrorInvalidHandle); return 0; }
  std::u16string w = utf::utf8_to_utf16(s);
  size_t n = std::min<size_t>(w.size(), static_cast<size_t>(size - 1));
  std::memcpy(buf, w.data(), n * sizeof(char16_t));
  buf[n] = 0;
  return static_cast<DWORD>(n);
}
URN_MS_ABI WORD k32_DeleteAtom(WORD a) { kernel::delete_atom(a); return 0; }

URN_MS_ABI WORD  k32_GetSystemDefaultLangID() { return 0x0411u; }
URN_MS_ABI WORD  k32_GetUserDefaultLangID()   { return 0x0411u; }
URN_MS_ABI DWORD k32_GetProfileStringA(LPCSTR app, LPCSTR key, LPCSTR def, LPSTR out, DWORD size) {
  return k32_GetPrivateProfileStringA(app, key, def, out, size, "win.ini");
}
URN_MS_ABI DWORD k32_GetPrivateProfileSectionNamesW(LPWSTR out, DWORD nsize, LPCWSTR file) {
  return k32_GetPrivateProfileStringW(nullptr, nullptr, nullptr, out, nsize, file);
}
URN_MS_ABI DWORD k32_GetPrivateProfileSectionNamesA(LPSTR out, DWORD nsize, LPCSTR file) {
  return k32_GetPrivateProfileStringA(nullptr, nullptr, nullptr, out, nsize, file);
}
URN_MS_ABI DWORD k32_GetPrivateProfileSectionW(LPCWSTR app, LPWSTR out, DWORD nsize, LPCWSTR file) {
  if (!app || !out || nsize == 0) return 0;
  if (nsize <= 2) { out[0] = 0; if (nsize == 2) out[1] = 0; return 0; }
  std::string sec_want = utf::wstr_to_lower_utf8(app);
  std::vector<std::u16string> items;
  if (file) {
    std::string fpath = utf::wstr_to_utf8(file);
    fs::path hp = Runtime::instance().vfs.to_host_path(fpath, false);
    std::ifstream ifs(hp, std::ios::binary);
    if (ifs.is_open()) {
      std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
      if (raw.size() >= 2 && static_cast<uint8_t>(raw[0]) == 0xFF && static_cast<uint8_t>(raw[1]) == 0xFE) {
        size_t wlen = (raw.size() - 2) / 2;
        std::u16string u16(wlen, u'\0');
        std::memcpy(u16.data(), raw.data() + 2, wlen * 2);
        raw = utf::utf16_to_utf8(u16);
      } else if (raw.size() >= 3 && static_cast<uint8_t>(raw[0]) == 0xEF &&
                 static_cast<uint8_t>(raw[1]) == 0xBB && static_cast<uint8_t>(raw[2]) == 0xBF) {
        raw.erase(0, 3);
      }
      auto trim = [](std::string s) {
        while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
        size_t p = 0;
        while (p < s.size() && (s[p] == ' ' || s[p] == '\t')) ++p;
        return s.substr(p);
      };
      std::string cur_sec;
      size_t pos = 0;
      while (pos <= raw.size()) {
        size_t nl = raw.find('\n', pos);
        std::string line = trim(raw.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
        pos = (nl == std::string::npos) ? (raw.size() + 1) : (nl + 1);
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;
        if (line.front() == '[' && line.back() == ']') {
          cur_sec = utf::ascii_lower(trim(line.substr(1, line.size() - 2)));
          continue;
        }
        if (cur_sec == sec_want && line.find('=') != std::string::npos) {
          items.push_back(utf::utf8_to_utf16(line));
        }
      }
    }
  }
  DWORD written = 0;
  for (const auto& it : items) {
    for (char16_t ch : it) {
      if (written + 2 >= nsize) { out[written] = 0; out[written + 1] = 0; return nsize - 2; }
      out[written++] = ch;
    }
    if (written + 2 >= nsize) { out[written] = 0; out[written + 1] = 0; return nsize - 2; }
    out[written++] = 0;
  }
  out[written] = 0;
  return written;
}
URN_MS_ABI DWORD k32_GetPrivateProfileSectionA(LPCSTR app, LPSTR out, DWORD nsize, LPCSTR file) {
  if (!app || !out || nsize == 0) return 0;
  std::u16string wapp = utf::ansi_to_utf16(app);
  std::u16string wfile = file ? utf::ansi_to_utf16(file) : u"";
  std::vector<char16_t> wbuf(nsize + 2, 0);
  DWORD wn = k32_GetPrivateProfileSectionW(wapp.c_str(), wbuf.data(), nsize, file ? wfile.c_str() : nullptr);
  if (nsize <= 2) { out[0] = 0; if (nsize == 2) out[1] = 0; return 0; }
  DWORD written = 0;
  size_t p = 0;
  while (p < wn) {
    size_t len = w16len(wbuf.data() + p);
    std::string u8 = utf::utf16_to_utf8(std::u16string_view(wbuf.data() + p, len));
    for (char c : u8) {
      if (written + 2 >= nsize) { out[written] = 0; out[written + 1] = 0; return nsize - 2; }
      out[written++] = c;
    }
    if (written + 2 >= nsize) { out[written] = 0; out[written + 1] = 0; return nsize - 2; }
    out[written++] = 0;
    p += len + 1;
  }
  out[written] = 0;
  return written;
}

URN_MS_ABI DWORD k32_GetShortPathNameA(LPCSTR src, LPSTR dst, DWORD cch) {
  if (!src) return 0;
  size_t n = std::strlen(src);
  if (!dst || cch <= n) return static_cast<DWORD>(n + 1);
  std::memcpy(dst, src, n + 1);
  return static_cast<DWORD>(n);
}
URN_MS_ABI DWORD k32_WinExec(LPCSTR, DWORD) { return 33u; }
URN_MS_ABI BOOL  k32_CreateProcessA(LPCSTR, LPSTR, void*, void*, BOOL, DWORD, void*, LPCSTR, void*, void*) {
  cpu::set_last_error(kErrorFileNotFound);
  return 0;
}

} // namespace

void register_k32_atom_ini_io(Runtime& rt) {
  URN_REG_K32(rt, "CancelIo",                       k32_CancelIo);
  URN_REG_K32(rt, "CancelIoEx",                     k32_CancelIoEx);
  URN_REG_K32(rt, "GetOverlappedResult",            k32_GetOverlappedResult);
  URN_REG_K32(rt, "PeekNamedPipe",                  k32_PeekNamedPipe);
  URN_REG_K32(rt, "GetConsoleProcessList",          k32_GetConsoleProcessList);
  URN_REG_K32(rt, "GetConsoleTitleW",               k32_GetConsoleTitleW);
  URN_REG_K32(rt, "GetConsoleTitleA",               k32_GetConsoleTitleA);
  URN_REG_K32(rt, "GetNumberOfConsoleInputEvents",  k32_GetNumberOfConsoleInputEvents);
  URN_REG_K32(rt, "PeekConsoleInputA",              k32_PeekConsoleInput);
  URN_REG_K32(rt, "PeekConsoleInputW",              k32_PeekConsoleInput);
  URN_REG_K32(rt, "ReadConsoleInputA",              k32_ReadConsoleInput);
  URN_REG_K32(rt, "ReadConsoleInputW",              k32_ReadConsoleInput);
  URN_REG_K32(rt, "SetConsoleTitleW",               k32_SetConsoleTitleW);
  URN_REG_K32(rt, "SetConsoleTitleA",               k32_SetConsoleTitleA);
  URN_REG_K32(rt, "ReadConsoleW",                   k32_ReadConsoleW);
  URN_REG_K32(rt, "GetConsoleCP",                   k32_GetConsoleCP);
  URN_REG_K32(rt, "SetConsoleCtrlHandler",          k32_SetConsoleCtrlHandler);
  URN_REG_K32(rt, "DebugBreak",                     k32_DebugBreak);
  URN_REG_K32(rt, "RtlUnwind",                      k32_RtlUnwind);
  URN_REG_K32(rt, "lstrcmpA",                       k32_lstrcmpA);
  URN_REG_K32(rt, "lstrcmpiA",                      k32_lstrcmpiA);
  URN_REG_K32(rt, "lstrcmpiW",                      k32_lstrcmpiW);
  URN_REG_K32(rt, "GetPrivateProfileStringW",       k32_GetPrivateProfileStringW);
  URN_REG_K32(rt, "GetPrivateProfileStringA",       k32_GetPrivateProfileStringA);
  URN_REG_K32(rt, "GetPrivateProfileIntW",          k32_GetPrivateProfileIntW);
  URN_REG_K32(rt, "GetPrivateProfileIntA",          k32_GetPrivateProfileIntA);
  URN_REG_K32(rt, "WritePrivateProfileStringW",     k32_WritePrivateProfileStringW);
  URN_REG_K32(rt, "WritePrivateProfileStringA",     k32_WritePrivateProfileStringA);
  URN_REG_K32(rt, "GetPrivateProfileSectionW",      k32_GetPrivateProfileSectionW);
  URN_REG_K32(rt, "GetPrivateProfileSectionA",      k32_GetPrivateProfileSectionA);
  URN_REG_K32(rt, "GetPrivateProfileSectionNamesW", k32_GetPrivateProfileSectionNamesW);
  URN_REG_K32(rt, "GetPrivateProfileSectionNamesA", k32_GetPrivateProfileSectionNamesA);
  URN_REG_K32(rt, "AllocConsole",                   k32_AllocConsole);
  URN_REG_K32(rt, "FreeConsole",                    k32_FreeConsole);
  URN_REG_K32(rt, "AddAtomA",                       k32_AddAtomA);
  URN_REG_K32(rt, "AddAtomW",                       k32_AddAtomW);
  URN_REG_K32(rt, "FindAtomA",                      k32_FindAtomA);
  URN_REG_K32(rt, "FindAtomW",                      k32_FindAtomW);
  URN_REG_K32(rt, "GetAtomNameA",                   k32_GetAtomNameA);
  URN_REG_K32(rt, "GetAtomNameW",                   k32_GetAtomNameW);
  URN_REG_K32(rt, "DeleteAtom",                     k32_DeleteAtom);
  URN_REG_K32(rt, "GlobalAddAtomA",                 k32_AddAtomA);
  URN_REG_K32(rt, "GlobalAddAtomW",                 k32_AddAtomW);
  URN_REG_K32(rt, "GlobalFindAtomA",                k32_FindAtomA);
  URN_REG_K32(rt, "GlobalFindAtomW",                k32_FindAtomW);
  URN_REG_K32(rt, "GlobalGetAtomNameA",             k32_GetAtomNameA);
  URN_REG_K32(rt, "GlobalGetAtomNameW",             k32_GetAtomNameW);
  URN_REG_K32(rt, "GlobalDeleteAtom",               k32_DeleteAtom);
  URN_REG_K32(rt, "GetSystemDefaultLangID",         k32_GetSystemDefaultLangID);
  URN_REG_K32(rt, "GetUserDefaultLangID",           k32_GetUserDefaultLangID);
  URN_REG_K32(rt, "GetProfileStringA",              k32_GetProfileStringA);
  URN_REG_K32(rt, "GetShortPathNameA",              k32_GetShortPathNameA);
  URN_REG_K32(rt, "GetLongPathNameA",               k32_GetShortPathNameA);
  URN_REG_K32(rt, "WinExec",                        k32_WinExec);
  URN_REG_K32(rt, "CreateProcessA",                 k32_CreateProcessA);
}

} // namespace urn::win32
