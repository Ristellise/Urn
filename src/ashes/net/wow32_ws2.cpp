#include "runtime/wow32_bridge.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/win32_types.hpp"

#include <arpa/inet.h>
#include <netdb.h>
#include <algorithm>
#include <cstring>

namespace urn::win32 {

uint32_t net_getaddrinfo32(const char* node, const char* serv, const void* hints32_raw, uint32_t* out_res32);
uint32_t net_getaddrinfo_w32(LPCWSTR node, LPCWSTR serv, const void* hints32_raw, uint32_t* out_res32);
void     net_freeaddrinfo32(uint32_t head32);

namespace {

#pragma pack(push, 4)
struct WSADATA32 {
  uint16_t wVersion;
  uint16_t wHighVersion;
  char     szDescription[257];
  char     szSystemStatus[129];
  uint16_t iMaxSockets;
  uint16_t iMaxUdpDg;
  uint32_t lpVendorInfo;
};
static_assert(sizeof(WSADATA32) == 400);

struct FD_SET32 {
  uint32_t fd_count;
  uint32_t fd_array[64];
};
#pragma pack(pop)

struct FD_SET64 {
  uint32_t fd_count;
  uint64_t fd_array[64];
};

uint32_t w32_WSAStartup(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) {
    auto* d = static_cast<WSADATA32*>(p32(a[1]));
    std::memset(d, 0, sizeof(*d));
    d->wVersion = static_cast<uint16_t>(a[0] & 0xFFFFu);
    d->wHighVersion = 0x0202;
    std::strncpy(d->szDescription, "Urn Winsock 2.2", sizeof(d->szDescription) - 1);
    std::strncpy(d->szSystemStatus, "Running", sizeof(d->szSystemStatus) - 1);
    d->iMaxSockets = 32767;
    d->iMaxUdpDg = 65467;
  }
  return 0;
}

uint32_t w32_inet_ntoa(const uint32_t* a, cpu::Guest32Regs*) {
  static uint32_t s_buf32 = 0;
  if (!s_buf32) s_buf32 = to32(low32_calloc(1, 32));
  in_addr ia{};
  ia.s_addr = a[0];
  const char* s = ::inet_ntoa(ia);
  if (s && s_buf32) std::strncpy(static_cast<char*>(p32(s_buf32)), s, 31);
  return s_buf32;
}

uint32_t w32_select(const uint32_t* a, cpu::Guest32Regs*) {
  auto to64 = [](uint32_t p, FD_SET64* out) -> FD_SET64* {
    if (!p) return nullptr;
    const auto* s32 = static_cast<const FD_SET32*>(p32(p));
    out->fd_count = std::min<uint32_t>(s32->fd_count, 64);
    for (uint32_t i = 0; i < out->fd_count; ++i) out->fd_array[i] = s32->fd_array[i];
    return out;
  };
  auto to32_set = [](const FD_SET64* s64, uint32_t p) {
    if (!p) return;
    auto* d32 = static_cast<FD_SET32*>(p32(p));
    d32->fd_count = std::min<uint32_t>(s64->fd_count, 64);
    for (uint32_t i = 0; i < d32->fd_count; ++i) d32->fd_array[i] = static_cast<uint32_t>(s64->fd_array[i]);
  };
  FD_SET64 rf{}, wf{}, ef{};
  FD_SET64* pr = to64(a[1], &rf);
  FD_SET64* pw = to64(a[2], &wf);
  FD_SET64* pe = to64(a[3], &ef);
  using Fn = int32_t (URN_MS_ABI *)(int32_t, void*, void*, void*, const void*);
  auto fn = reinterpret_cast<Fn>(dll_host64("ws2_32.dll", "select"));
  if (!fn) return 0xFFFFFFFFu;
  int32_t rc = fn(static_cast<int32_t>(a[0]), pr, pw, pe, p32(a[4]));
  if (rc >= 0) {
    if (pr) to32_set(pr, a[1]);
    if (pw) to32_set(pw, a[2]);
    if (pe) to32_set(pe, a[3]);
  }
  return static_cast<uint32_t>(rc);
}

uint32_t w32_getservbyname(const uint32_t* a, cpu::Guest32Regs*) {
  const char* name  = a[0] ? static_cast<const char*>(p32(a[0])) : nullptr;
  const char* proto = a[1] ? static_cast<const char*>(p32(a[1])) : nullptr;
  struct servent* se = name ? ::getservbyname(name, proto) : nullptr;
  if (!se) return 0;
  struct SERVENT32 { uint32_t s_name, s_aliases; int16_t s_port; int16_t pad; uint32_t s_proto; };
  struct ServentBuf32 { SERVENT32 se; uint32_t alias_null; char name[64]; char proto[16]; };
  thread_local ServentBuf32* t_se = nullptr;
  if (!t_se) t_se = static_cast<ServentBuf32*>(low32_calloc(1, sizeof(ServentBuf32)));
  std::memset(t_se, 0, sizeof(*t_se));
  std::strncpy(t_se->name,  se->s_name  ? se->s_name  : "", sizeof(t_se->name) - 1);
  std::strncpy(t_se->proto, se->s_proto ? se->s_proto : "", sizeof(t_se->proto) - 1);
  t_se->se.s_name    = to32(t_se->name);
  t_se->se.s_aliases = to32(&t_se->alias_null);
  t_se->se.s_port    = static_cast<int16_t>(se->s_port);
  t_se->se.s_proto   = to32(t_se->proto);
  return to32(&t_se->se);
}

uint32_t w32_getservbyport(const uint32_t* a, cpu::Guest32Regs*) {
  const char* proto = a[1] ? static_cast<const char*>(p32(a[1])) : nullptr;
  struct servent* se = ::getservbyport(static_cast<int>(a[0]), proto);
  if (!se) return 0;
  struct SERVENT32 { uint32_t s_name, s_aliases; int16_t s_port; int16_t pad; uint32_t s_proto; };
  struct ServentBuf32 { SERVENT32 se; uint32_t alias_null; char name[64]; char proto[16]; };
  thread_local ServentBuf32* t_se = nullptr;
  if (!t_se) t_se = static_cast<ServentBuf32*>(low32_calloc(1, sizeof(ServentBuf32)));
  std::memset(t_se, 0, sizeof(*t_se));
  std::strncpy(t_se->name,  se->s_name  ? se->s_name  : "", sizeof(t_se->name) - 1);
  std::strncpy(t_se->proto, se->s_proto ? se->s_proto : "", sizeof(t_se->proto) - 1);
  t_se->se.s_name    = to32(t_se->name);
  t_se->se.s_aliases = to32(&t_se->alias_null);
  t_se->se.s_port    = static_cast<int16_t>(se->s_port);
  t_se->se.s_proto   = to32(t_se->proto);
  return to32(&t_se->se);
}

uint32_t w32_getprotobyname(const uint32_t* a, cpu::Guest32Regs*) {
  const char* name = a[0] ? static_cast<const char*>(p32(a[0])) : nullptr;
  struct protoent* pe = name ? ::getprotobyname(name) : nullptr;
  if (!pe) return 0;
  struct PROTOENT32 { uint32_t p_name, p_aliases; int16_t p_proto; int16_t pad; };
  struct ProtoBuf32 { PROTOENT32 pe; uint32_t alias_null; char name[32]; };
  thread_local ProtoBuf32* t_pe = nullptr;
  if (!t_pe) t_pe = static_cast<ProtoBuf32*>(low32_calloc(1, sizeof(ProtoBuf32)));
  std::memset(t_pe, 0, sizeof(*t_pe));
  std::strncpy(t_pe->name, pe->p_name ? pe->p_name : "", sizeof(t_pe->name) - 1);
  t_pe->pe.p_name    = to32(t_pe->name);
  t_pe->pe.p_aliases = to32(&t_pe->alias_null);
  t_pe->pe.p_proto   = static_cast<int16_t>(pe->p_proto);
  return to32(&t_pe->pe);
}

uint32_t w32_getprotobynumber(const uint32_t* a, cpu::Guest32Regs*) {
  struct protoent* pe = ::getprotobynumber(static_cast<int>(a[0]));
  if (!pe) return 0;
  struct PROTOENT32 { uint32_t p_name, p_aliases; int16_t p_proto; int16_t pad; };
  struct ProtoBuf32 { PROTOENT32 pe; uint32_t alias_null; char name[32]; };
  thread_local ProtoBuf32* t_pe = nullptr;
  if (!t_pe) t_pe = static_cast<ProtoBuf32*>(low32_calloc(1, sizeof(ProtoBuf32)));
  std::memset(t_pe, 0, sizeof(*t_pe));
  std::strncpy(t_pe->name, pe->p_name ? pe->p_name : "", sizeof(t_pe->name) - 1);
  t_pe->pe.p_name    = to32(t_pe->name);
  t_pe->pe.p_aliases = to32(&t_pe->alias_null);
  t_pe->pe.p_proto   = static_cast<int16_t>(pe->p_proto);
  return to32(&t_pe->pe);
}

uint32_t w32_gethostbyaddr(const uint32_t*, cpu::Guest32Regs*) { return 0; }

uint32_t w32_getaddrinfo(const uint32_t* a, cpu::Guest32Regs*) {
  return net_getaddrinfo32(a[0] ? static_cast<const char*>(p32(a[0])) : nullptr,
                           a[1] ? static_cast<const char*>(p32(a[1])) : nullptr,
                           a[2] ? p32(a[2]) : nullptr,
                           a[3] ? static_cast<uint32_t*>(p32(a[3])) : nullptr);
}
uint32_t w32_freeaddrinfo(const uint32_t* a, cpu::Guest32Regs*) {
  net_freeaddrinfo32(a[0]);
  return 0;
}

uint32_t w32_WSAFDIsSet(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  const auto* s32 = static_cast<const FD_SET32*>(p32(a[1]));
  uint32_t n = std::min<uint32_t>(s32->fd_count, 64);
  for (uint32_t i = 0; i < n; ++i) {
    if (s32->fd_array[i] == a[0]) return 1;
  }
  return 0;
}

uint32_t w32_gethostbyname(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  const char* name = static_cast<const char*>(p32(a[0]));
  addrinfo hints{}, *res = nullptr;
  hints.ai_family = AF_INET;
  if (::getaddrinfo(name, nullptr, &hints, &res) != 0 || !res) return 0;
  uint32_t ipv4 = reinterpret_cast<sockaddr_in*>(res->ai_addr)->sin_addr.s_addr;
  ::freeaddrinfo(res);

  static uint32_t s_blk32 = 0;
  if (!s_blk32) s_blk32 = to32(low32_calloc(1, 320));
  auto* blk = static_cast<uint8_t*>(p32(s_blk32));
  std::memset(blk, 0, 320);
  uint32_t name32  = s_blk32 + 64;
  uint32_t alias32 = s_blk32 + 32;
  uint32_t list32  = s_blk32 + 40;
  uint32_t addr32  = s_blk32 + 52;
  std::strncpy(reinterpret_cast<char*>(blk + 64), name, 250);
  std::memcpy(blk + 52, &ipv4, 4);
  std::memcpy(blk + 40, &addr32, 4);
  int16_t af = 2, len = 4;
  std::memcpy(blk + 0,  &name32, 4);
  std::memcpy(blk + 4,  &alias32, 4);
  std::memcpy(blk + 8,  &af, 2);
  std::memcpy(blk + 10, &len, 2);
  std::memcpy(blk + 12, &list32, 4);
  return s_blk32;
}

uint32_t w32_WSASend(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || a[2] == 0) return 0;
  using Fn = int32_t (URN_MS_ABI *)(uint64_t, const void*, int32_t, int32_t);
  auto fn = reinterpret_cast<Fn>(dll_host64("ws2_32.dll", "send"));
  const auto* bufs = static_cast<const uint32_t*>(p32(a[1]));
  uint32_t total = 0;
  for (uint32_t i = 0; i < a[2]; ++i) {
    uint32_t len = bufs[i * 2], ptr = bufs[i * 2 + 1];
    int32_t rc = fn ? fn(a[0], p32(ptr), static_cast<int32_t>(len), static_cast<int32_t>(a[4])) : -1;
    if (rc < 0) return 0xFFFFFFFFu;
    total += static_cast<uint32_t>(rc);
  }
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = total;
  return 0;
}

uint32_t w32_WSASendTo(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || a[2] == 0) return 0;
  using Fn = int32_t (URN_MS_ABI *)(uint64_t, const void*, int32_t, int32_t, const void*, int32_t);
  auto fn = reinterpret_cast<Fn>(dll_host64("ws2_32.dll", "sendto"));
  const auto* bufs = static_cast<const uint32_t*>(p32(a[1]));
  int32_t rc = fn ? fn(a[0], p32(bufs[1]), static_cast<int32_t>(bufs[0]), static_cast<int32_t>(a[4]),
                       p32(a[5]), static_cast<int32_t>(a[6])) : -1;
  if (rc < 0) return 0xFFFFFFFFu;
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = static_cast<uint32_t>(rc);
  return 0;
}

uint32_t w32_WSARecv(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || a[2] == 0) return 0;
  using Fn = int32_t (URN_MS_ABI *)(uint64_t, void*, int32_t, int32_t);
  auto fn = reinterpret_cast<Fn>(dll_host64("ws2_32.dll", "recv"));
  const auto* bufs = static_cast<const uint32_t*>(p32(a[1]));
  uint32_t flags = a[4] ? *static_cast<const uint32_t*>(p32(a[4])) : 0;
  int32_t rc = fn ? fn(a[0], p32(bufs[1]), static_cast<int32_t>(bufs[0]), static_cast<int32_t>(flags)) : -1;
  if (rc < 0) return 0xFFFFFFFFu;
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = static_cast<uint32_t>(rc);
  return 0;
}

uint32_t w32_WSARecvFrom(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || a[2] == 0) return 0;
  using Fn = int32_t (URN_MS_ABI *)(uint64_t, void*, int32_t, int32_t, void*, int32_t*);
  auto fn = reinterpret_cast<Fn>(dll_host64("ws2_32.dll", "recvfrom"));
  const auto* bufs = static_cast<const uint32_t*>(p32(a[1]));
  uint32_t flags = a[4] ? *static_cast<const uint32_t*>(p32(a[4])) : 0;
  int32_t rc = fn ? fn(a[0], p32(bufs[1]), static_cast<int32_t>(bufs[0]), static_cast<int32_t>(flags),
                       p32(a[5]), static_cast<int32_t*>(p32(a[6]))) : -1;
  if (rc < 0) return 0xFFFFFFFFu;
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = static_cast<uint32_t>(rc);
  return 0;
}

uint32_t w32_WSAGetOverlappedResult(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = 0;
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = 0;
  return 1;
}

} // namespace

void register_wow32_ws2() {
  auto reg_ws = [](const char* nm, const char* ord, uint32_t n) {
    if (nm)  reg32_fwd("ws2_32.dll", nm,  n);
    if (ord) reg32_fwd("ws2_32.dll", ord, n);
  };
  auto reg_ws_c = [](const char* nm, const char* ord, uint32_t n, Custom32Fn f) {
    if (nm)  reg32_custom("ws2_32.dll", nm,  n, f);
    if (ord) reg32_custom("ws2_32.dll", ord, n, f);
  };
  reg_ws("accept",          "ord_1",   3);
  reg_ws("bind",            "ord_2",   3);
  reg_ws("closesocket",     "ord_3",   1);
  reg_ws("connect",         "ord_4",   3);
  reg_ws("getpeername",     "ord_5",   3);
  reg_ws("getsockname",     "ord_6",   3);
  reg_ws("getsockopt",      "ord_7",   5);
  reg_ws("htonl",           "ord_8",   1);
  reg_ws("htons",           "ord_9",   1);
  reg_ws("ioctlsocket",     "ord_10",  3);
  reg_ws("inet_addr",       "ord_11",  1);
  reg_ws_c("inet_ntoa",     "ord_12",  1, w32_inet_ntoa);
  reg_ws("listen",          "ord_13",  2);
  reg_ws("ntohl",           "ord_14",  1);
  reg_ws("ntohs",           "ord_15",  1);
  reg_ws("recv",            "ord_16",  4);
  reg_ws("recvfrom",        "ord_17",  6);
  reg_ws_c("select",        "ord_18",  5, w32_select);
  reg_ws("send",            "ord_19",  4);
  reg_ws("sendto",          "ord_20",  6);
  reg_ws("setsockopt",      "ord_21",  5);
  reg_ws("shutdown",        "ord_22",  2);
  reg_ws("socket",          "ord_23",  3);
  reg_ws_c("gethostbyaddr",    "ord_51", 3, w32_gethostbyaddr);
  reg_ws_c("gethostbyname",    "ord_52", 1, w32_gethostbyname);
  reg_ws_c("getprotobyname",   "ord_53", 1, w32_getprotobyname);
  reg_ws_c("getprotobynumber", "ord_54", 1, w32_getprotobynumber);
  reg_ws_c("getservbyname",    "ord_55", 2, w32_getservbyname);
  reg_ws_c("getservbyport",    "ord_56", 2, w32_getservbyport);
  reg_ws("gethostname",     "ord_57",  2);
  reg_ws("WSAGetLastError", "ord_111", 0);
  reg_ws("WSASetLastError", "ord_112", 1);
  reg_ws_c("WSACancelBlockingCall", "ord_113", 0, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 0; });
  reg_ws_c("WSAIsBlocking",         "ord_114", 0, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 0; });
  reg_ws_c("WSAStartup",    "ord_115", 2, w32_WSAStartup);
  reg_ws("WSACleanup",      "ord_116", 0);
  reg_ws_c("WSACancelBlockingCall", "ord_113", 0, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 0u; });
  reg_ws_c("WSAIsBlocking",         "ord_114", 0, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 0u; });
  reg_ws_c("__WSAFDIsSet",  "ord_151", 2, w32_WSAFDIsSet);
  reg_ws("inet_pton",       nullptr,   3);
  reg_ws("inet_ntop",       nullptr,   4);
  reg_ws("getnameinfo",     nullptr,   7);
  reg_ws("WSASocketW",      nullptr,   6);
  reg_ws("WSASocketA",      nullptr,   6);
  reg_ws("WSAIoctl",        nullptr,   9);
  reg_ws_c("getaddrinfo",   nullptr,   4, w32_getaddrinfo);
  reg_ws_c("freeaddrinfo",  nullptr,   1, w32_freeaddrinfo);
  reg_ws_c("GetAddrInfoW",  nullptr,   4, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    if (!a[3]) return 10014u;
    uint32_t head = 0;
    uint32_t rc = net_getaddrinfo_w32(static_cast<LPCWSTR>(p32(a[0])), static_cast<LPCWSTR>(p32(a[1])), p32(a[2]), &head);
    *static_cast<uint32_t*>(p32(a[3])) = head;
    return rc;
  });
  reg_ws_c("FreeAddrInfoW", nullptr,   1, w32_freeaddrinfo);
  reg_ws_c("WSALookupServiceBeginW", nullptr, 3, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = 0;
    using SetErrFn = void (URN_MS_ABI *)(int32_t);
    if (auto fn = reinterpret_cast<SetErrFn>(dll_host64("ws2_32.dll", "WSASetLastError"))) fn(10108);
    return 0xFFFFFFFFu;
  });
  reg_ws_c("WSASend",                nullptr, 7, w32_WSASend);
  reg_ws_c("WSASendTo",              nullptr, 9, w32_WSASendTo);
  reg_ws_c("WSARecv",                nullptr, 7, w32_WSARecv);
  reg_ws_c("WSARecvFrom",            nullptr, 9, w32_WSARecvFrom);
  reg_ws_c("WSAGetOverlappedResult", nullptr, 5, w32_WSAGetOverlappedResult);

  reg32_fwd("iphlpapi.dll", "if_nametoindex", 1);
  reg32_fwd("iphlpapi.dll", "if_indextoname", 2);

  auto inet_fail0 = [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t {
    cpu::set_last_error(12007u /*ERROR_INTERNET_NAME_NOT_RESOLVED*/);
    return 0u;
  };
  reg32_custom("wininet.dll", "InternetOpenA",              5, inet_fail0);
  reg32_custom("wininet.dll", "InternetOpenW",              5, inet_fail0);
  reg32_custom("wininet.dll", "InternetOpenUrlA",           6, inet_fail0);
  reg32_custom("wininet.dll", "InternetOpenUrlW",           6, inet_fail0);
  reg32_custom("wininet.dll", "InternetCloseHandle",        1, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 1u; });
  reg32_custom("wininet.dll", "InternetQueryDataAvailable", 4, inet_fail0);
  reg32_custom("wininet.dll", "InternetReadFile",           4, inet_fail0);
  reg32_custom("wininet.dll", "InternetSetFilePointer",     5, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 0xFFFFFFFFu; });
}

} // namespace urn::win32
