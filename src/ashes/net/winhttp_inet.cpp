#include "runtime/win32_types.hpp"
#include "omg64/lowmem32.hpp"
#include "runtime/runtime.hpp"
#include "omg64/bridge.hpp"
#include "ashes/kernel/object_table.hpp"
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
// ws2_32.dll WSAEvent (real kernel manual-reset events, interchangeable with WaitFor*!)
// ---------------------------------------------------------------------------
struct WsaEventWatch {
  int watched_fd = -1;
  int32_t watched_events = 0;
};

std::mutex g_wsa_ev_mtx;
std::unordered_map<uint32_t, WsaEventWatch> g_wsa_watches;

struct WSANETWORKEVENTS_W {
  int32_t lNetworkEvents;
  int32_t iErrorCode[10];
};

URN_MS_ABI HANDLE ws_WSACreateEvent() {
  return kernel::create_event(/*manual_reset=*/true, /*initial_state=*/false);
}

URN_MS_ABI BOOL ws_WSACloseEvent(HANDLE h) {
  uint32_t id = kernel::handle_to_id(h);
  if (id != 0) {
    std::lock_guard<std::mutex> lk(g_wsa_ev_mtx);
    g_wsa_watches.erase(id);
  }
  return kernel::close_object_handle(h) ? 1 : 0;
}

URN_MS_ABI BOOL ws_WSASetEvent(HANDLE h) {
  return kernel::set_event(h) ? 1 : 0;
}

URN_MS_ABI BOOL ws_WSAResetEvent(HANDLE h) {
  return kernel::reset_event(h) ? 1 : 0;
}

URN_MS_ABI int32_t ws_WSAEventSelect(HANDLE sock, HANDLE hEvent, int32_t events) {
  uint32_t id = kernel::handle_to_id(hEvent);
  if (id == 0) return -1;
  int fd = static_cast<int>(reinterpret_cast<uintptr_t>(sock));
  {
    std::lock_guard<std::mutex> lk(g_wsa_ev_mtx);
    if (events == 0) g_wsa_watches.erase(id);
    else g_wsa_watches[id] = WsaEventWatch{fd, events};
  }
  // If the socket already satisfies a requested condition (e.g. FD_WRITE on a non-blocking
  // connected socket or FD_READ with queued bytes), signal the event immediately per Win32 semantics.
  if (fd >= 0 && events != 0) {
    short mask = 0;
    if (events & (0x01 | 0x08)) mask |= POLLIN;
    if (events & (0x02 | 0x10)) mask |= POLLOUT;
    if (events & 0x20)          mask |= POLLHUP;
    struct pollfd pfd{fd, mask, 0};
    if (::poll(&pfd, 1, 0) > 0 && pfd.revents != 0) {
      kernel::set_event(hEvent);
    }
  }
  return 0;
}

URN_MS_ABI int32_t ws_WSAEnumNetworkEvents(HANDLE sock, HANDLE hEvent, WSANETWORKEVENTS_W* out) {
  if (!out) return -1;
  std::memset(out, 0, sizeof(*out));
  int fd = static_cast<int>(reinterpret_cast<uintptr_t>(sock));
  struct pollfd pfd{fd, static_cast<short>(POLLIN | POLLOUT | POLLHUP | POLLERR), 0};
  if (fd >= 0 && ::poll(&pfd, 1, 0) > 0) {
    if (pfd.revents & POLLIN)  out->lNetworkEvents |= 0x01 /*FD_READ*/ | 0x08 /*FD_ACCEPT*/;
    if (pfd.revents & POLLOUT) out->lNetworkEvents |= 0x02 /*FD_WRITE*/ | 0x10 /*FD_CONNECT*/;
    if (pfd.revents & (POLLHUP | POLLERR)) out->lNetworkEvents |= 0x20 /*FD_CLOSE*/;
  }
  if (hEvent) ws_WSAResetEvent(hEvent);
  return 0;
}

URN_MS_ABI DWORD ws_WSAWaitForMultipleEvents(DWORD count, const HANDLE* events, BOOL wait_all,
                                             DWORD timeout_ms, BOOL /*alertable*/) {
  if (count == 0 || !events) return 0xFFFFFFFFu;
  std::vector<struct pollfd> pfds;
  std::vector<DWORD> pfd_idx;
  {
    std::lock_guard<std::mutex> lk(g_wsa_ev_mtx);
    for (DWORD i = 0; i < count; ++i) {
      uint32_t id = kernel::handle_to_id(events[i]);
      if (auto it = g_wsa_watches.find(id); it != g_wsa_watches.end() && it->second.watched_fd >= 0) {
        short mask = 0;
        if (it->second.watched_events & (0x01 | 0x08)) mask |= POLLIN;
        if (it->second.watched_events & (0x02 | 0x10)) mask |= POLLOUT;
        if (it->second.watched_events & 0x20)          mask |= POLLHUP;
        pfds.push_back(pollfd{it->second.watched_fd, mask, 0});
        pfd_idx.push_back(i);
      }
    }
  }
  if (!pfds.empty()) {
    if (::poll(pfds.data(), pfds.size(), 0) > 0) {
      for (size_t k = 0; k < pfds.size(); ++k) {
        if (pfds[k].revents != 0) {
          kernel::set_event(events[pfd_idx[k]]);
          return pfd_idx[k];
        }
      }
    }
  }
  uint32_t r = kernel::wait_multiple(count, events, wait_all != 0, pfds.empty() ? timeout_ms : 0u);
  if (r != 0x00000102u || pfds.empty() || timeout_ms == 0) return r;
  int t = (timeout_ms == 0xFFFFFFFFu) ? 50 : static_cast<int>(std::min<DWORD>(timeout_ms, 50u));
  if (::poll(pfds.data(), pfds.size(), t) > 0) {
    for (size_t k = 0; k < pfds.size(); ++k) {
      if (pfds[k].revents != 0) {
        kernel::set_event(events[pfd_idx[k]]);
        return pfd_idx[k];
      }
    }
  }
  return kernel::wait_multiple(count, events, wait_all != 0, 0u);
}

uint32_t w32_WSAWaitForMultipleEvents(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] == 0 || !a[1]) return 0xFFFFFFFFu;
  uint32_t n = std::min<uint32_t>(a[0], 64u);
  const auto* evs32 = static_cast<const uint32_t*>(p32(a[1]));
  HANDLE evs64[64]{};
  for (uint32_t i = 0; i < n; ++i) evs64[i] = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(evs32[i]));
  return ws_WSAWaitForMultipleEvents(n, evs64, static_cast<BOOL>(a[2]), a[3], static_cast<BOOL>(a[4]));
}

URN_MS_ABI int32_t ws_WSASendDisconnect(HANDLE sock, void* /*out_data*/) {
  return (::shutdown(static_cast<int>(reinterpret_cast<uintptr_t>(sock)), SHUT_WR) == 0) ? 0 : -1;
}
URN_MS_ABI int32_t ws_WSACancelBlockingCall() { return 0; }
URN_MS_ABI BOOL ws_WSAIsBlocking() { return 0; }
URN_MS_ABI BOOL ws_WSAGetOverlappedResult(HANDLE, void*, DWORD* xfer, BOOL, DWORD* flags) {
  if (xfer) *xfer = 0;
  if (flags) *flags = 0;
  return 1;
}
URN_MS_ABI int32_t ws_WSASendTo64(uintptr_t s, void* bufs, DWORD count, DWORD* sent, DWORD flags,
                                  const void* to, int32_t tolen, void*, void*) {
  if (!bufs || count == 0) { if (sent) *sent = 0; return 0; }
  struct WSABUF64 { ULONG len; char* buf; };
  auto* b = static_cast<const WSABUF64*>(bufs);
  ssize_t rc = ::sendto(static_cast<int>(s), b[0].buf, b[0].len, static_cast<int>(flags),
                        static_cast<const sockaddr*>(to), static_cast<socklen_t>(tolen));
  if (rc < 0) return -1;
  if (sent) *sent = static_cast<DWORD>(rc);
  return 0;
}
URN_MS_ABI int32_t ws_WSARecvFrom64(uintptr_t s, void* bufs, DWORD count, DWORD* recvd, DWORD* flags,
                                    void* from, int32_t* fromlen, void*, void*) {
  if (!bufs || count == 0) { if (recvd) *recvd = 0; return 0; }
  struct WSABUF64 { ULONG len; char* buf; };
  auto* b = static_cast<WSABUF64*>(bufs);
  socklen_t fl = (fromlen && *fromlen > 0) ? static_cast<socklen_t>(*fromlen) : 0;
  ssize_t rc = ::recvfrom(static_cast<int>(s), b[0].buf, b[0].len, flags ? static_cast<int>(*flags) : 0,
                          static_cast<sockaddr*>(from), fromlen ? &fl : nullptr);
  if (rc < 0) return -1;
  if (fromlen) *fromlen = static_cast<int32_t>(fl);
  if (recvd) *recvd = static_cast<DWORD>(rc);
  return 0;
}
URN_MS_ABI void* ws_getprotobynumber(int num) { return ::getprotobynumber(num); }
URN_MS_ABI void* ws_getservbyname(const char* name, const char* proto) {
  return name ? ::getservbyname(name, proto) : nullptr;
}
URN_MS_ABI void* ws_getservbyport(int port, const char* proto) {
  return ::getservbyport(port, proto);
}

// wininet.dll (dual-ABI offline network handlers)
URN_MS_ABI DWORD inet_AttemptConnect(DWORD) { return 0; }
URN_MS_ABI HANDLE inet_OpenA(LPCSTR, DWORD, LPCSTR, LPCSTR, DWORD) {
  cpu::set_last_error(12007u /*ERROR_INTERNET_NAME_NOT_RESOLVED*/);
  return nullptr;
}
URN_MS_ABI HANDLE inet_OpenW(LPCWSTR, DWORD, LPCWSTR, LPCWSTR, DWORD) {
  cpu::set_last_error(12007u);
  return nullptr;
}
URN_MS_ABI HANDLE inet_OpenUrlA(HANDLE, LPCSTR, LPCSTR, DWORD, DWORD, DWORD) {
  cpu::set_last_error(12007u);
  return nullptr;
}
URN_MS_ABI HANDLE inet_OpenUrlW(HANDLE, LPCWSTR, LPCWSTR, DWORD, DWORD, DWORD) {
  cpu::set_last_error(12007u);
  return nullptr;
}
URN_MS_ABI BOOL inet_CloseHandle(HANDLE) { return 1; }
URN_MS_ABI BOOL inet_QueryDataAvailable(HANDLE, DWORD* avail, DWORD, DWORD) {
  if (avail) *avail = 0;
  cpu::set_last_error(12007u);
  return 0;
}
URN_MS_ABI BOOL inet_ReadFile(HANDLE, void*, DWORD, DWORD* read_out) {
  if (read_out) *read_out = 0;
  cpu::set_last_error(12007u);
  return 0;
}
URN_MS_ABI DWORD inet_SetFilePointer(HANDLE, LONG, void*, DWORD, DWORD) { return 0xFFFFFFFFu; }

// mpr.dll (dual-ABI WNet handlers)
URN_MS_ABI DWORD mpr_WNetGetUniversalNameA(LPCSTR, DWORD, void*, DWORD*) { return 2250u; /*ERROR_NOT_CONNECTED*/ }
URN_MS_ABI DWORD mpr_WNetGetUniversalNameW(LPCWSTR, DWORD, void*, DWORD*) { return 2250u; }
URN_MS_ABI DWORD mpr_WNetOpenEnumA(DWORD, DWORD, DWORD, void*, HANDLE* out) {
  if (out) *out = nullptr;
  return 1222u; // ERROR_NO_NETWORK
}
URN_MS_ABI DWORD mpr_WNetEnumResourceA(HANDLE, DWORD*, void*, DWORD*) { return 259u; /*ERROR_NO_MORE_ITEMS*/ }
URN_MS_ABI DWORD mpr_WNetCloseEnum(HANDLE) { return 0u; }

// urlmon.dll
URN_MS_ABI LONG urlmon_CoInternetGetSession(DWORD, void** out, DWORD) {
  if (out) *out = nullptr;
  return static_cast<LONG>(0x80004001u); // E_NOTIMPL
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
URN_MS_ABI int32_t ws_WSAAsyncSelect(void*, HANDLE, uint32_t, int32_t) {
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

std::atomic<uint32_t> g_next_wh_h{0x05B00001u};

LPWSTR alloc_global_u16(const char* u8) {
  if (!u8 || !*u8) return nullptr;
  std::u16string w = utf::utf8_to_utf16(u8);
  size_t bytes = (w.size() + 1) * sizeof(char16_t);
  auto* p = static_cast<char16_t*>(Runtime::instance().is_32bit_process() ? low32_malloc(bytes) : std::malloc(bytes));
  if (p) std::memcpy(p, w.data(), bytes);
  return p;
}

URN_MS_ABI HANDLE wh_WinHttpOpen(LPCWSTR, DWORD, LPCWSTR, LPCWSTR, DWORD) {
  return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(g_next_wh_h.fetch_add(1)));
}

URN_MS_ABI BOOL wh_WinHttpCloseHandle(HANDLE h) {
  return h ? 1 : 0;
}

URN_MS_ABI BOOL wh_WinHttpSetTimeouts(HANDLE, int32_t, int32_t, int32_t, int32_t) { return 1; }
URN_MS_ABI HANDLE wh_WinHttpConnect(HANDLE, LPCWSTR, uint32_t, DWORD) {
  return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(g_next_wh_h.fetch_add(1)));
}
URN_MS_ABI HANDLE wh_WinHttpOpenRequest(HANDLE, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, void*, DWORD) {
  return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(g_next_wh_h.fetch_add(1)));
}
URN_MS_ABI BOOL wh_WinHttpAddRequestHeaders(HANDLE, LPCWSTR, DWORD, DWORD) { return 1; }
URN_MS_ABI BOOL wh_WinHttpSendRequest(HANDLE, LPCWSTR, DWORD, void*, DWORD, DWORD, HANDLE) {
  cpu::set_last_error(12007 /*ERROR_WINHTTP_NAME_NOT_RESOLVED*/);
  return 0;
}
URN_MS_ABI BOOL wh_WinHttpReceiveResponse(HANDLE, void*) { return 0; }
URN_MS_ABI BOOL wh_WinHttpQueryHeaders(HANDLE, DWORD, LPCWSTR, void*, DWORD* cb, DWORD*) {
  if (cb) *cb = 0;
  return 0;
}
URN_MS_ABI BOOL wh_WinHttpReadData(HANDLE, void*, DWORD, DWORD* read_out) {
  if (read_out) *read_out = 0;
  return 1;
}
URN_MS_ABI BOOL wh_WinHttpWriteData(HANDLE, const void*, DWORD, DWORD* written_out) {
  if (written_out) *written_out = 0;
  return 1;
}
URN_MS_ABI BOOL wh_WinHttpCrackUrl(LPCWSTR, DWORD, DWORD, void* comp) {
  if (!comp) return 0;
  return 0;
}

uint32_t w32_WinHttpGetIEProxyConfig(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* cfg = static_cast<uint32_t*>(p32(a[0]));
  std::memset(cfg, 0, 16);
  const char* p = std::getenv("https_proxy");
  if (!p || !*p) p = std::getenv("http_proxy");
  if (p && *p) cfg[2] = to32(alloc_global_u16(p));
  if (const char* bp = std::getenv("no_proxy"); bp && *bp) cfg[3] = to32(alloc_global_u16(bp));
  return 1;
}

uint32_t w32_WinHttpGetProxyForUrl(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[3]) return 0;
  auto* out = static_cast<uint32_t*>(p32(a[3]));
  std::memset(out, 0, 12);
  const char* p = std::getenv("https_proxy");
  if (!p || !*p) p = std::getenv("http_proxy");
  if (p && *p) {
    out[0] = 3;
    out[1] = to32(alloc_global_u16(p));
    if (const char* bp = std::getenv("no_proxy"); bp && *bp) out[2] = to32(alloc_global_u16(bp));
  } else {
    out[0] = 1;
  }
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

struct IP_ADDR_STRING32 {
  uint32_t Next;
  char IpAddress[16];
  char IpMask[16];
  DWORD Context;
};
struct FIXED_INFO32 {
  char HostName[132];
  char DomainName[132];
  uint32_t CurrentDnsServer;
  IP_ADDR_STRING32 DnsServerList;
  uint32_t NodeType;
  char ScopeId[260];
  uint32_t EnableRouting, EnableProxy, EnableDns;
};
uint32_t w32_GetNetworkParams(const uint32_t* a, cpu::Guest32Regs*) {
  auto* out_len = static_cast<uint32_t*>(p32(a[1]));
  if (!out_len) return 87;
  if (!a[0] || *out_len < sizeof(FIXED_INFO32)) {
    *out_len = sizeof(FIXED_INFO32);
    return 111;
  }
  FIXED_INFO_W fi64{};
  ULONG sz64 = sizeof(fi64);
  DWORD rc = ip_GetNetworkParams(&fi64, &sz64);
  if (rc != 0) return rc;
  auto* fi32 = static_cast<FIXED_INFO32*>(p32(a[0]));
  std::memset(fi32, 0, sizeof(FIXED_INFO32));
  std::memcpy(fi32->HostName, fi64.HostName, sizeof(fi32->HostName));
  std::memcpy(fi32->DomainName, fi64.DomainName, sizeof(fi32->DomainName));
  std::memcpy(fi32->DnsServerList.IpAddress, fi64.DnsServerList.IpAddress, 16);
  std::memcpy(fi32->DnsServerList.IpMask, fi64.DnsServerList.IpMask, 16);
  fi32->NodeType = fi64.NodeType;
  fi32->EnableRouting = fi64.EnableRouting;
  fi32->EnableProxy = fi64.EnableProxy;
  fi32->EnableDns = fi64.EnableDns;
  return 0;
}

} // namespace

void register_net_extra(Runtime& rt) {
  rt.register_api_both("ws2_32.dll", "WSACreateEvent",       &ws_WSACreateEvent);
  rt.register_api_both("ws2_32.dll", "WSACloseEvent",        &ws_WSACloseEvent);
  rt.register_api_both("ws2_32.dll", "WSASetEvent",          &ws_WSASetEvent);
  rt.register_api_both("ws2_32.dll", "WSAResetEvent",        &ws_WSAResetEvent);
  rt.register_api_both("ws2_32.dll", "WSAEventSelect",       &ws_WSAEventSelect);
  rt.register_api_both("ws2_32.dll", "WSAEnumNetworkEvents", &ws_WSAEnumNetworkEvents);
  rt.register_api_with_32("ws2_32.dll", "WSAWaitForMultipleEvents", &ws_WSAWaitForMultipleEvents, 5, w32_WSAWaitForMultipleEvents);
  rt.register_api_both("ws2_32.dll", "WSASendDisconnect",    &ws_WSASendDisconnect);
  rt.register_api_both("ws2_32.dll", "WSACancelBlockingCall",&ws_WSACancelBlockingCall);
  rt.register_api_both("ws2_32.dll", "ord_113",              &ws_WSACancelBlockingCall);
  rt.register_api_both("ws2_32.dll", "WSAIsBlocking",        &ws_WSAIsBlocking);
  rt.register_api_both("ws2_32.dll", "ord_114",              &ws_WSAIsBlocking);
  rt.register_api_both("ws2_32.dll", "WSAGetOverlappedResult",&ws_WSAGetOverlappedResult);
  rt.register_api("ws2_32.dll",      "WSASendTo",            &ws_WSASendTo64);
  rt.register_api("ws2_32.dll",      "WSARecvFrom",          &ws_WSARecvFrom64);
  rt.register_api("ws2_32.dll",      "ord_51",               &ws_gethostbyaddr);
  rt.register_api("ws2_32.dll",      "gethostbyaddr",        &ws_gethostbyaddr);
  rt.register_api("ws2_32.dll",      "ord_52",               &ws_gethostbyname);
  rt.register_api("ws2_32.dll",      "gethostbyname",        &ws_gethostbyname);
  rt.register_api("ws2_32.dll",      "ord_53",               &ws_getprotobyname);
  rt.register_api("ws2_32.dll",      "getprotobyname",       &ws_getprotobyname);
  rt.register_api("ws2_32.dll",      "ord_54",               &ws_getprotobynumber);
  rt.register_api("ws2_32.dll",      "getprotobynumber",     &ws_getprotobynumber);
  rt.register_api("ws2_32.dll",      "ord_55",               &ws_getservbyname);
  rt.register_api("ws2_32.dll",      "getservbyname",        &ws_getservbyname);
  rt.register_api("ws2_32.dll",      "ord_56",               &ws_getservbyport);
  rt.register_api("ws2_32.dll",      "getservbyport",        &ws_getservbyport);
  rt.register_api_both<&ws_WSAAsyncGetHostByName>("ws2_32.dll", "WSAAsyncGetHostByName");
  rt.register_api_both<&ws_WSAAsyncGetHostByName>("ws2_32.dll", "ord_103");
  rt.register_api_both<&ws_WSAAsyncSelect>("ws2_32.dll",        "WSAAsyncSelect");
  rt.register_api_both<&ws_WSAAsyncSelect>("ws2_32.dll",        "ord_108");
  rt.register_api_both("iphlpapi.dll",    "GetIfEntry",      &ip_GetIfEntry);
  rt.register_api_with_32("iphlpapi.dll", "GetNetworkParams",&ip_GetNetworkParams, 2, w32_GetNetworkParams);
  rt.register_api_both("wininet.dll","InternetAttemptConnect",     &inet_AttemptConnect);
  rt.register_api_both("wininet.dll","InternetOpenA",              &inet_OpenA);
  rt.register_api_both("wininet.dll","InternetOpenW",              &inet_OpenW);
  rt.register_api_both("wininet.dll","InternetOpenUrlA",           &inet_OpenUrlA);
  rt.register_api_both("wininet.dll","InternetOpenUrlW",           &inet_OpenUrlW);
  rt.register_api_both("wininet.dll","InternetCloseHandle",        &inet_CloseHandle);
  rt.register_api_both("wininet.dll","InternetQueryDataAvailable", &inet_QueryDataAvailable);
  rt.register_api_both("wininet.dll","InternetReadFile",           &inet_ReadFile);
  rt.register_api_both("wininet.dll","InternetSetFilePointer",     &inet_SetFilePointer);
  rt.register_api_both("mpr.dll",    "WNetGetUniversalNameA",      &mpr_WNetGetUniversalNameA);
  rt.register_api_both("mpr.dll",    "WNetGetUniversalNameW",      &mpr_WNetGetUniversalNameW);
  rt.register_api_both<&mpr_WNetOpenEnumA>("mpr.dll",             "WNetOpenEnumA");
  rt.register_api_both("mpr.dll",    "WNetEnumResourceA",          &mpr_WNetEnumResourceA);
  rt.register_api_both("mpr.dll",    "WNetCloseEnum",              &mpr_WNetCloseEnum);
  rt.register_api_both<&urlmon_CoInternetGetSession>("urlmon.dll", "CoInternetGetSession");
  rt.register_api_both("winhttp.dll","WinHttpOpen",          &wh_WinHttpOpen);
  rt.register_api_both("winhttp.dll","WinHttpCloseHandle",   &wh_WinHttpCloseHandle);
  rt.register_api_both("winhttp.dll","WinHttpSetTimeouts",   &wh_WinHttpSetTimeouts);
  rt.register_api_both("winhttp.dll","WinHttpConnect",       &wh_WinHttpConnect);
  rt.register_api_both("winhttp.dll","WinHttpOpenRequest",   &wh_WinHttpOpenRequest);
  rt.register_api_both("winhttp.dll","WinHttpAddRequestHeaders", &wh_WinHttpAddRequestHeaders);
  rt.register_api_both("winhttp.dll","WinHttpSendRequest",   &wh_WinHttpSendRequest);
  rt.register_api_both("winhttp.dll","WinHttpReceiveResponse",&wh_WinHttpReceiveResponse);
  rt.register_api_both("winhttp.dll","WinHttpQueryHeaders",  &wh_WinHttpQueryHeaders);
  rt.register_api_both("winhttp.dll","WinHttpReadData",      &wh_WinHttpReadData);
  rt.register_api_both("winhttp.dll","WinHttpWriteData",     &wh_WinHttpWriteData);
  rt.register_api_both("winhttp.dll","WinHttpCrackUrl",      &wh_WinHttpCrackUrl);
  rt.register_api("winhttp.dll",     "WinHttpGetIEProxyConfigForCurrentUser", &wh_WinHttpGetIEProxyConfigForCurrentUser);
  rt.register_api("winhttp.dll",     "WinHttpGetProxyForUrl",&wh_WinHttpGetProxyForUrl);
  reg32_custom("winhttp.dll", "WinHttpGetIEProxyConfigForCurrentUser", 1, w32_WinHttpGetIEProxyConfig);
  reg32_custom("winhttp.dll", "WinHttpGetProxyForUrl",                 4, w32_WinHttpGetProxyForUrl);
}

} // namespace urn::win32
