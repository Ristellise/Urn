#include "win32/win32_types.hpp"
#include "win32/runtime.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <mutex>
#include <net/if.h>
#include <netdb.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace urn::win32 {

namespace {

// ---------------------------------------------------------------------------
// ws2_32.dll WSAEvent + legacy Winsock ordinals (12 functions)
// ---------------------------------------------------------------------------
struct WsaEventObj {
  std::mutex mtx;
  std::condition_variable cv;
  bool signaled = false;
  int watched_fd = -1;
  int32_t watched_events = 0;
};

struct WSANETWORKEVENTS_W {
  int32_t lNetworkEvents;
  int32_t iErrorCode[10];
};

URN_MS_ABI HANDLE ws_WSACreateEvent() {
  return new WsaEventObj{};
}

URN_MS_ABI BOOL ws_WSACloseEvent(HANDLE h) {
  if (!h) return 0;
  delete static_cast<WsaEventObj*>(h);
  return 1;
}

URN_MS_ABI BOOL ws_WSAResetEvent(HANDLE h) {
  if (!h) return 0;
  auto* ev = static_cast<WsaEventObj*>(h);
  std::lock_guard<std::mutex> lock(ev->mtx);
  ev->signaled = false;
  return 1;
}

URN_MS_ABI int32_t ws_WSAEventSelect(uintptr_t sock, HANDLE hEvent, int32_t events) {
  if (!hEvent) return -1;
  auto* ev = static_cast<WsaEventObj*>(hEvent);
  std::lock_guard<std::mutex> lock(ev->mtx);
  ev->watched_fd = static_cast<int>(sock);
  ev->watched_events = events;
  return 0;
}

URN_MS_ABI int32_t ws_WSAEnumNetworkEvents(uintptr_t sock, HANDLE hEvent, WSANETWORKEVENTS_W* out) {
  if (!out) return -1;
  std::memset(out, 0, sizeof(*out));
  int fd = static_cast<int>(sock);
  struct pollfd pfd{fd, static_cast<short>(POLLIN | POLLOUT | POLLHUP | POLLERR), 0};
  if (fd >= 0 && ::poll(&pfd, 1, 0) > 0) {
    if (pfd.revents & POLLIN)  out->lNetworkEvents |= 0x01 /*FD_READ*/ | 0x08 /*FD_ACCEPT*/;
    if (pfd.revents & POLLOUT) out->lNetworkEvents |= 0x02 /*FD_WRITE*/ | 0x10 /*FD_CONNECT*/;
    if (pfd.revents & (POLLHUP | POLLERR)) out->lNetworkEvents |= 0x20 /*FD_CLOSE*/;
  }
  if (hEvent) ws_WSAResetEvent(hEvent);
  return 0;
}

URN_MS_ABI DWORD ws_WSAWaitForMultipleEvents(DWORD count, const HANDLE* events, BOOL /*wait_all*/,
                                             DWORD timeout_ms, BOOL /*alertable*/) {
  if (count == 0 || !events) return 0xFFFFFFFFu;
  std::vector<struct pollfd> pfds;
  std::vector<DWORD> pfd_idx;
  for (DWORD i = 0; i < count; ++i) {
    auto* ev = static_cast<WsaEventObj*>(events[i]);
    if (!ev) continue;
    std::lock_guard<std::mutex> lock(ev->mtx);
    if (ev->signaled) return i;
    if (ev->watched_fd >= 0) {
      short mask = 0;
      if (ev->watched_events & (0x01 | 0x08)) mask |= POLLIN;
      if (ev->watched_events & (0x02 | 0x10)) mask |= POLLOUT;
      if (ev->watched_events & 0x20)          mask |= POLLHUP;
      pfds.push_back(pollfd{ev->watched_fd, mask, 0});
      pfd_idx.push_back(i);
    }
  }
  if (!pfds.empty()) {
    int t = (timeout_ms == 0xFFFFFFFFu) ? 50 : static_cast<int>(std::min<DWORD>(timeout_ms, 50u));
    if (::poll(pfds.data(), pfds.size(), t) > 0) {
      for (size_t k = 0; k < pfds.size(); ++k) {
        if (pfds[k].revents != 0) return pfd_idx[k];
      }
    }
  } else if (timeout_ms > 0) {
    auto* ev0 = static_cast<WsaEventObj*>(events[0]);
    std::unique_lock<std::mutex> lock(ev0->mtx);
    auto dur = std::chrono::milliseconds(std::min<DWORD>(timeout_ms, 50u));
    if (ev0->cv.wait_for(lock, dur, [&] { return ev0->signaled; })) return 0;
  }
  return 0x00000102u; // WSA_WAIT_TIMEOUT
}

URN_MS_ABI int32_t ws_WSASendDisconnect(uintptr_t sock, void* /*out_data*/) {
  return (::shutdown(static_cast<int>(sock), SHUT_WR) == 0) ? 0 : -1;
}

// Legacy Winsock ordinals: ord_51=gethostbyaddr, ord_52=gethostbyname, ord_53=getprotobyname,
// ord_103=WSAAsyncGetHostByName, ord_108=WSAAsyncSelect
URN_MS_ABI void* ws_gethostbyaddr(const char* addr, int len, int type) {
  return ::gethostbyaddr(addr, static_cast<socklen_t>(len), type);
}
URN_MS_ABI void* ws_gethostbyname(const char* name) {
  return name ? ::gethostbyname(name) : nullptr;
}
URN_MS_ABI void* ws_getprotobyname(const char* name) {
  return name ? ::getprotobyname(name) : nullptr;
}
URN_MS_ABI HANDLE ws_WSAAsyncGetHostByName(HANDLE, uint32_t, const char*, char*, int) {
  return nullptr;
}
URN_MS_ABI int32_t ws_WSAAsyncSelect(uintptr_t, HANDLE, uint32_t, int32_t) {
  return 0;
}

// ---------------------------------------------------------------------------
// iphlpapi.dll: GetIfEntry + GetNetworkParams (2 functions)
// ---------------------------------------------------------------------------
struct MIB_IFROW_W {
  char16_t wszName[256];
  DWORD dwIndex, dwType, dwMtu, dwSpeed, dwPhysAddrLen;
  uint8_t bPhysAddr[8];
  DWORD dwAdminStatus, dwOperStatus, dwLastChange;
  DWORD dwInOctets, dwInUcastPkts, dwInNUcastPkts, dwInDiscards, dwInErrors, dwInUnknownProtos;
  DWORD dwOutOctets, dwOutUcastPkts, dwOutNUcastPkts, dwOutDiscards, dwOutErrors, dwOutQLen;
  DWORD dwDescrLen;
  uint8_t bDescr[256];
};

URN_MS_ABI DWORD ip_GetIfEntry(MIB_IFROW_W* row) {
  if (!row) return 87;
  char ifname[IF_NAMESIZE]{};
  if (!::if_indextoname(row->dwIndex, ifname)) return 2;
  std::u16string wn = utf::utf8_to_utf16(ifname);
  size_t c = std::min<size_t>(wn.size(), 255);
  std::memcpy(row->wszName, wn.data(), c * 2);
  row->wszName[c] = 0;
  row->dwType = (std::strcmp(ifname, "lo") == 0) ? 24u : 6u;
  row->dwMtu = 1500;
  row->dwSpeed = 1000000000u;
  row->dwAdminStatus = 1;
  row->dwOperStatus = 5; // IF_OPER_STATUS_OPERATIONAL
  auto read_u32 = [&](const std::string& p, DWORD def) -> DWORD {
    std::ifstream f(p);
    uint64_t v = def;
    if (f >> v) return static_cast<DWORD>(v);
    return def;
  };
  std::string base = std::string("/sys/class/net/") + ifname + "/";
  row->dwMtu = read_u32(base + "mtu", 1500);
  row->dwInOctets  = read_u32(base + "statistics/rx_bytes", 0);
  row->dwOutOctets = read_u32(base + "statistics/tx_bytes", 0);
  row->dwDescrLen = static_cast<DWORD>(std::strlen(ifname));
  std::memcpy(row->bDescr, ifname, std::min<size_t>(row->dwDescrLen + 1, 256));
  return 0;
}

struct IP_ADDR_STRING_W {
  IP_ADDR_STRING_W* Next;
  char IpAddress[16];
  char IpMask[16];
  DWORD Context;
};

struct FIXED_INFO_W {
  char HostName[132];
  char DomainName[132];
  IP_ADDR_STRING_W* CurrentDnsServer;
  IP_ADDR_STRING_W  DnsServerList;
  uint32_t NodeType;
  char ScopeId[260];
  uint32_t EnableRouting, EnableProxy, EnableDns;
};

URN_MS_ABI DWORD ip_GetNetworkParams(FIXED_INFO_W* info, ULONG* out_len) {
  if (!out_len) return 87;
  if (!info || *out_len < sizeof(FIXED_INFO_W)) {
    *out_len = sizeof(FIXED_INFO_W);
    return 111; // ERROR_BUFFER_OVERFLOW
  }
  std::memset(info, 0, sizeof(FIXED_INFO_W));
  ::gethostname(info->HostName, sizeof(info->HostName) - 1);
  info->NodeType = 1; // BROADCAST_NODETYPE
  info->EnableDns = 1;
  std::strcpy(info->DnsServerList.IpAddress, "1.1.1.1");
  std::ifstream f("/etc/resolv.conf");
  std::string line;
  while (std::getline(f, line)) {
    if (line.starts_with("nameserver ")) {
      std::string ip = line.substr(11);
      while (!ip.empty() && (ip.front() == ' ' || ip.front() == '\t')) ip.erase(0, 1);
      size_t sp = ip.find_first_of(" \t\r\n");
      if (sp != std::string::npos) ip.resize(sp);
      if (!ip.empty() && ip.size() < 16) {
        std::strcpy(info->DnsServerList.IpAddress, ip.c_str());
        break;
      }
    }
  }
  info->CurrentDnsServer = &info->DnsServerList;
  *out_len = sizeof(FIXED_INFO_W);
  return 0;
}

// ---------------------------------------------------------------------------
// winhttp.dll: Proxy discovery from POSIX env vars (4 functions)
// ---------------------------------------------------------------------------
struct WinHttpSession { uint32_t magic = 0x57485450u; };

struct WINHTTP_CURRENT_USER_IE_PROXY_CONFIG {
  BOOL   fAutoDetect;
  LPWSTR lpszAutoConfigUrl;
  LPWSTR lpszProxy;
  LPWSTR lpszProxyBypass;
};

struct WINHTTP_PROXY_INFO {
  DWORD  dwAccessType;
  LPWSTR lpszProxy;
  LPWSTR lpszProxyBypass;
};

LPWSTR alloc_global_u16(const char* u8) {
  if (!u8 || !*u8) return nullptr;
  std::u16string w = utf::utf8_to_utf16(u8);
  auto* p = static_cast<char16_t*>(std::malloc((w.size() + 1) * sizeof(char16_t)));
  if (p) std::memcpy(p, w.data(), (w.size() + 1) * sizeof(char16_t));
  return p;
}

URN_MS_ABI HANDLE wh_WinHttpOpen(LPCWSTR, DWORD, LPCWSTR, LPCWSTR, DWORD) {
  return new WinHttpSession{};
}

URN_MS_ABI BOOL wh_WinHttpCloseHandle(HANDLE h) {
  if (!h) return 0;
  delete static_cast<WinHttpSession*>(h);
  return 1;
}

URN_MS_ABI BOOL wh_WinHttpGetIEProxyConfigForCurrentUser(WINHTTP_CURRENT_USER_IE_PROXY_CONFIG* cfg) {
  if (!cfg) return 0;
  std::memset(cfg, 0, sizeof(*cfg));
  const char* p = std::getenv("https_proxy");
  if (!p || !*p) p = std::getenv("http_proxy");
  if (p && *p) cfg->lpszProxy = alloc_global_u16(p);
  if (const char* bp = std::getenv("no_proxy"); bp && *bp) cfg->lpszProxyBypass = alloc_global_u16(bp);
  return 1;
}

URN_MS_ABI BOOL wh_WinHttpGetProxyForUrl(HANDLE, LPCWSTR, const void*, WINHTTP_PROXY_INFO* out) {
  if (!out) return 0;
  std::memset(out, 0, sizeof(*out));
  const char* p = std::getenv("https_proxy");
  if (!p || !*p) p = std::getenv("http_proxy");
  if (p && *p) {
    out->dwAccessType = 3; // WINHTTP_ACCESS_TYPE_NAMED_PROXY
    out->lpszProxy = alloc_global_u16(p);
    if (const char* bp = std::getenv("no_proxy"); bp && *bp) out->lpszProxyBypass = alloc_global_u16(bp);
  } else {
    out->dwAccessType = 1; // WINHTTP_ACCESS_TYPE_NO_PROXY
  }
  return 1;
}

} // namespace

void register_net_extra(Runtime& rt) {
  rt.register_api("ws2_32.dll",   "WSACreateEvent",             reinterpret_cast<void*>(&ws_WSACreateEvent));
  rt.register_api("ws2_32.dll",   "WSACloseEvent",              reinterpret_cast<void*>(&ws_WSACloseEvent));
  rt.register_api("ws2_32.dll",   "WSAResetEvent",              reinterpret_cast<void*>(&ws_WSAResetEvent));
  rt.register_api("ws2_32.dll",   "WSAEventSelect",             reinterpret_cast<void*>(&ws_WSAEventSelect));
  rt.register_api("ws2_32.dll",   "WSAEnumNetworkEvents",       reinterpret_cast<void*>(&ws_WSAEnumNetworkEvents));
  rt.register_api("ws2_32.dll",   "WSAWaitForMultipleEvents",   reinterpret_cast<void*>(&ws_WSAWaitForMultipleEvents));
  rt.register_api("ws2_32.dll",   "WSASendDisconnect",          reinterpret_cast<void*>(&ws_WSASendDisconnect));
  rt.register_api("ws2_32.dll",   "ord_51",                     reinterpret_cast<void*>(&ws_gethostbyaddr));
  rt.register_api("ws2_32.dll",   "gethostbyaddr",              reinterpret_cast<void*>(&ws_gethostbyaddr));
  rt.register_api("ws2_32.dll",   "ord_52",                     reinterpret_cast<void*>(&ws_gethostbyname));
  rt.register_api("ws2_32.dll",   "gethostbyname",              reinterpret_cast<void*>(&ws_gethostbyname));
  rt.register_api("ws2_32.dll",   "ord_53",                     reinterpret_cast<void*>(&ws_getprotobyname));
  rt.register_api("ws2_32.dll",   "getprotobyname",             reinterpret_cast<void*>(&ws_getprotobyname));
  rt.register_api("ws2_32.dll",   "ord_103",                    reinterpret_cast<void*>(&ws_WSAAsyncGetHostByName));
  rt.register_api("ws2_32.dll",   "ord_108",                    reinterpret_cast<void*>(&ws_WSAAsyncSelect));
  rt.register_api("iphlpapi.dll", "GetIfEntry",                 reinterpret_cast<void*>(&ip_GetIfEntry));
  rt.register_api("iphlpapi.dll", "GetNetworkParams",           reinterpret_cast<void*>(&ip_GetNetworkParams));
  rt.register_api("winhttp.dll",  "WinHttpOpen",                reinterpret_cast<void*>(&wh_WinHttpOpen));
  rt.register_api("winhttp.dll",  "WinHttpCloseHandle",         reinterpret_cast<void*>(&wh_WinHttpCloseHandle));
  rt.register_api("winhttp.dll",  "WinHttpGetIEProxyConfigForCurrentUser", reinterpret_cast<void*>(&wh_WinHttpGetIEProxyConfigForCurrentUser));
  rt.register_api("winhttp.dll",  "WinHttpGetProxyForUrl",      reinterpret_cast<void*>(&wh_WinHttpGetProxyForUrl));
}

} // namespace urn::win32
