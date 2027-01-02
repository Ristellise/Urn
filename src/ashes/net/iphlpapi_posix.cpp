#include "runtime/win32_types.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/runtime.hpp"
#include "runtime/wow32_bridge.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <arpa/inet.h>
#include <cstring>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <unordered_map>
#include <vector>

namespace urn::win32 {

namespace {

constexpr uint16_t kWinAfInet6 = 23;

struct HostIf {
  std::string name;
  unsigned index = 0;
  bool up = false;
  bool loopback = false;
  std::vector<std::vector<uint8_t>> addrs;
};

bool collect_host_interfaces(ULONG family, std::vector<HostIf>* out_ifs) {
  struct ifaddrs* ifa = nullptr;
  if (::getifaddrs(&ifa) != 0 || !ifa) return false;
  std::unordered_map<std::string, size_t> by_name;
  for (auto* p = ifa; p; p = p->ifa_next) {
    if (!p->ifa_name) continue;
    auto it = by_name.find(p->ifa_name);
    if (it == by_name.end()) {
      HostIf hi;
      hi.name = p->ifa_name;
      hi.index = ::if_nametoindex(p->ifa_name);
      hi.up = (p->ifa_flags & IFF_UP) != 0;
      hi.loopback = (p->ifa_flags & IFF_LOOPBACK) != 0;
      by_name[hi.name] = out_ifs->size();
      out_ifs->push_back(std::move(hi));
      it = by_name.find(p->ifa_name);
    }
    if (!p->ifa_addr) continue;
    int af = p->ifa_addr->sa_family;
    bool want_v4 = (family == 0 || family == AF_INET);
    bool want_v6 = (family == 0 || family == kWinAfInet6);
    if (af == AF_INET && want_v4) {
      std::vector<uint8_t> sa(sizeof(sockaddr_in));
      std::memcpy(sa.data(), p->ifa_addr, sa.size());
      (*out_ifs)[it->second].addrs.push_back(std::move(sa));
    } else if (af == AF_INET6 && want_v6) {
      std::vector<uint8_t> sa(sizeof(sockaddr_in6));
      std::memcpy(sa.data(), p->ifa_addr, sa.size());
      uint16_t wfam = kWinAfInet6;
      std::memcpy(sa.data(), &wfam, 2);
      (*out_ifs)[it->second].addrs.push_back(std::move(sa));
    }
  }
  ::freeifaddrs(ifa);
  return !out_ifs->empty();
}

inline uint64_t make_if_luid(uint32_t if_type, uint32_t if_index) {
  return (static_cast<uint64_t>(if_type & 0xFFFFu) << 48) |
         (static_cast<uint64_t>(if_index & 0xFFFFFFu) << 24);
}

URN_MS_ABI ULONG iphlp_if_nametoindex(LPCSTR ifname) {
  if (!ifname) return 0;
  return static_cast<ULONG>(::if_nametoindex(ifname));
}

URN_MS_ABI LPSTR iphlp_if_indextoname(ULONG idx, LPSTR name_buf) {
  if (!name_buf) return nullptr;
  return ::if_indextoname(idx, name_buf);
}

URN_MS_ABI DWORD iphlp_ConvertInterfaceIndexToLuid(ULONG if_index, uint64_t* out_luid) {
  if (!out_luid) return 87; // ERROR_INVALID_PARAMETER
  char name[IF_NAMESIZE]{};
  uint32_t if_type = 6u; // IF_TYPE_ETHERNET_CSMACD
  if (::if_indextoname(if_index, name) && std::strcmp(name, "lo") == 0) {
    if_type = 24u; // IF_TYPE_SOFTWARE_LOOPBACK
  }
  *out_luid = make_if_luid(if_type, if_index ? if_index : 1u);
  return 0;
}

URN_MS_ABI DWORD iphlp_ConvertInterfaceLuidToNameW(const uint64_t* luid, LPWSTR out_name, SIZE_T cch) {
  if (!luid || !out_name || cch == 0) return 87;
  uint32_t idx = static_cast<uint32_t>((*luid >> 24) & 0xFFFFFFu);
  char name[IF_NAMESIZE]{};
  const char* nm = ::if_indextoname(idx, name);
  if (!nm) nm = ((*luid >> 48) == 24u) ? "lo" : "eth0";
  std::u16string w = utf::utf8_to_utf16(nm);
  if (cch <= w.size()) return 122; // ERROR_INSUFFICIENT_BUFFER
  std::memcpy(out_name, w.data(), (w.size() + 1) * sizeof(char16_t));
  return 0;
}

// Win64 IP_ADAPTER_UNICAST_ADDRESS_LH + IP_ADAPTER_ADDRESSES_LH
struct WinSockAddrRef64 {
  void*   lpSockaddr;
  int32_t iSockaddrLength;
};

struct WinUnicastAddr64 {
  ULONG             Length;
  DWORD             Flags;
  WinUnicastAddr64* Next;
  WinSockAddrRef64  Address;
  DWORD             PrefixOrigin;
  DWORD             SuffixOrigin;
  DWORD             DadState;
  ULONG             ValidLifetime;
  ULONG             PreferredLifetime;
  ULONG             LeaseLifetime;
  BYTE              OnLinkPrefixLength;
  BYTE              Pad[7];
};

struct WinAdapterAddresses64 {
  ULONG                  Length;
  DWORD                  IfIndex;
  WinAdapterAddresses64* Next;
  char*                  AdapterName;
  WinUnicastAddr64*      FirstUnicastAddress;
  void*                  FirstAnycastAddress;
  void*                  FirstMulticastAddress;
  void*                  FirstDnsServerAddress;
  char16_t*              DnsSuffix;
  char16_t*              Description;
  char16_t*              FriendlyName;
  BYTE                   PhysicalAddress[8];
  DWORD                  PhysicalAddressLength;
  DWORD                  Flags;
  DWORD                  Mtu;
  DWORD                  IfType;
  DWORD                  OperStatus;
  DWORD                  Ipv6IfIndex;
  DWORD                  ZoneIndices[16];
  void*                  FirstPrefix;
  uint64_t               TransmitLinkSpeed;
  uint64_t               ReceiveLinkSpeed;
  void*                  FirstWinsServerAddress;
  void*                  FirstGatewayAddress;
  ULONG                  Ipv4Metric;
  ULONG                  Ipv6Metric;
  uint64_t               Luid;
  uint8_t                TailZeros[192];
};

URN_MS_ABI ULONG iphlp_GetAdaptersAddresses(ULONG family, ULONG /*flags*/, void* /*reserved*/,
                                            void* out_buf, ULONG* size_ptr) {
  if (!size_ptr) return kErrorInvalidParameter;
  std::vector<HostIf> ifs;
  if (!collect_host_interfaces(family, &ifs)) {
    *size_ptr = 0;
    return 232; // ERROR_NO_DATA
  }

  auto align8 = [](size_t v) { return (v + 7u) & ~7u; };
  size_t needed = 0;
  for (const auto& hi : ifs) {
    needed += align8(sizeof(WinAdapterAddresses64));
    needed += align8(hi.name.size() + 1);
    needed += align8((hi.name.size() + 1) * 2) * 2 + 8;
    for (const auto& sa : hi.addrs) {
      needed += align8(sizeof(WinUnicastAddr64)) + align8(sa.size());
    }
  }
  if (!out_buf || *size_ptr < needed) {
    *size_ptr = static_cast<ULONG>(needed);
    return 111; // ERROR_BUFFER_OVERFLOW
  }

  auto* base = static_cast<uint8_t*>(out_buf);
  std::memset(base, 0, needed);
  size_t cur = 0;
  auto alloc = [&](size_t n) -> uint8_t* {
    uint8_t* r = base + cur;
    cur += align8(n);
    return r;
  };

  WinAdapterAddresses64* prev_adp = nullptr;
  for (const auto& hi : ifs) {
    auto* adp = reinterpret_cast<WinAdapterAddresses64*>(alloc(sizeof(WinAdapterAddresses64)));
    adp->Length = sizeof(WinAdapterAddresses64);
    adp->IfIndex = hi.index;
    adp->Ipv6IfIndex = hi.index;
    adp->IfType = hi.loopback ? 24u : 6u;
    adp->OperStatus = hi.up ? 1u : 2u;
    adp->Mtu = hi.loopback ? 65536u : 1500u;
    adp->TransmitLinkSpeed = 1000000000ULL;
    adp->ReceiveLinkSpeed  = 1000000000ULL;
    adp->Luid = make_if_luid(adp->IfType, hi.index);

    char* aname = reinterpret_cast<char*>(alloc(hi.name.size() + 1));
    std::memcpy(aname, hi.name.c_str(), hi.name.size() + 1);
    adp->AdapterName = aname;

    std::u16string wname = utf::utf8_to_utf16(hi.name);
    auto* fname = reinterpret_cast<char16_t*>(alloc((wname.size() + 1) * 2));
    std::memcpy(fname, wname.data(), (wname.size() + 1) * 2);
    adp->FriendlyName = fname;
    adp->Description = fname;
    adp->DnsSuffix = reinterpret_cast<char16_t*>(alloc(4));

    WinUnicastAddr64* prev_ua = nullptr;
    for (const auto& sa : hi.addrs) {
      auto* ua = reinterpret_cast<WinUnicastAddr64*>(alloc(sizeof(WinUnicastAddr64)));
      ua->Length = sizeof(WinUnicastAddr64);
      uint8_t* sadst = alloc(sa.size());
      std::memcpy(sadst, sa.data(), sa.size());
      ua->Address.lpSockaddr = sadst;
      ua->Address.iSockaddrLength = static_cast<int32_t>(sa.size());
      ua->DadState = 4;
      ua->OnLinkPrefixLength = (sa.size() == sizeof(sockaddr_in)) ? 24 : 64;
      if (!adp->FirstUnicastAddress) adp->FirstUnicastAddress = ua;
      if (prev_ua) prev_ua->Next = ua;
      prev_ua = ua;
    }
    if (prev_adp) prev_adp->Next = adp;
    prev_adp = adp;
  }

  *size_ptr = static_cast<ULONG>(cur);
  return 0;
}

// 32-bit IP_ADAPTER_UNICAST_ADDRESS_LH (48B) + IP_ADAPTER_ADDRESSES_LH (376B)
#pragma pack(push, 8)
struct WinUnicastAddr32 {
  uint32_t Length;
  uint32_t Flags;
  uint32_t Next;
  uint32_t lpSockaddr;
  int32_t  iSockaddrLength;
  uint32_t PrefixOrigin;
  uint32_t SuffixOrigin;
  uint32_t DadState;
  uint32_t ValidLifetime;
  uint32_t PreferredLifetime;
  uint32_t LeaseLifetime;
  uint8_t  OnLinkPrefixLength;
  uint8_t  Pad[3];
};
static_assert(sizeof(WinUnicastAddr32) == 48);

struct WinAdapterAddresses32 {
  uint64_t Alignment; // Length (low 32) | IfIndex (high 32), forces 8B alignment on x86!
  uint32_t Next;
  uint32_t AdapterName;
  uint32_t FirstUnicastAddress;
  uint32_t FirstAnycastAddress;
  uint32_t FirstMulticastAddress;
  uint32_t FirstDnsServerAddress;
  uint32_t DnsSuffix;
  uint32_t Description;
  uint32_t FriendlyName;
  uint8_t  PhysicalAddress[8];
  uint32_t PhysicalAddressLength;
  uint32_t Flags;
  uint32_t Mtu;
  uint32_t IfType;
  uint32_t OperStatus;
  uint32_t Ipv6IfIndex;
  uint32_t ZoneIndices[16];
  uint32_t FirstPrefix;
  uint64_t TransmitLinkSpeed;
  uint64_t ReceiveLinkSpeed;
  uint32_t FirstWinsServerAddress;
  uint32_t FirstGatewayAddress;
  uint32_t Ipv4Metric;
  uint32_t Ipv6Metric;
  uint64_t Luid;
  uint8_t  TailZeros[192];
};
#pragma pack(pop)

uint32_t w32_GetAdaptersAddresses(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[4]) return kErrorInvalidParameter;
  auto* size_ptr = static_cast<uint32_t*>(p32(a[4]));
  std::vector<HostIf> ifs;
  if (!collect_host_interfaces(a[0], &ifs)) {
    *size_ptr = 0;
    return 232;
  }
  auto align8 = [](size_t v) { return (v + 7u) & ~7u; };
  size_t needed = 0;
  for (const auto& hi : ifs) {
    needed += align8(sizeof(WinAdapterAddresses32));
    needed += align8(hi.name.size() + 1);
    needed += align8((hi.name.size() + 1) * 2) * 2 + 8;
    for (const auto& sa : hi.addrs) {
      needed += align8(sizeof(WinUnicastAddr32)) + align8(sa.size());
    }
  }
  if (!a[3] || *size_ptr < needed) {
    *size_ptr = static_cast<uint32_t>(needed);
    return 111; // ERROR_BUFFER_OVERFLOW
  }
  uint32_t base_va = a[3];
  auto* base = static_cast<uint8_t*>(p32(base_va));
  std::memset(base, 0, needed);
  size_t cur = 0;
  auto alloc32 = [&](size_t n, uint32_t* out_va) -> uint8_t* {
    uint8_t* r = base + cur;
    *out_va = base_va + static_cast<uint32_t>(cur);
    cur += align8(n);
    return r;
  };

  WinAdapterAddresses32* prev_adp = nullptr;
  for (const auto& hi : ifs) {
    uint32_t adp_va = 0;
    auto* adp = reinterpret_cast<WinAdapterAddresses32*>(alloc32(sizeof(WinAdapterAddresses32), &adp_va));
    uint32_t len32 = sizeof(WinAdapterAddresses32);
    adp->Alignment = (static_cast<uint64_t>(hi.index) << 32) | len32;
    adp->Ipv6IfIndex = hi.index;
    adp->IfType = hi.loopback ? 24u : 6u;
    adp->OperStatus = hi.up ? 1u : 2u;
    adp->Mtu = hi.loopback ? 65536u : 1500u;
    adp->TransmitLinkSpeed = 1000000000ULL;
    adp->ReceiveLinkSpeed  = 1000000000ULL;
    adp->Luid = make_if_luid(adp->IfType, hi.index);

    uint32_t aname_va = 0, fname_va = 0, dns_va = 0;
    auto* aname = reinterpret_cast<char*>(alloc32(hi.name.size() + 1, &aname_va));
    std::memcpy(aname, hi.name.c_str(), hi.name.size() + 1);
    adp->AdapterName = aname_va;

    std::u16string wname = utf::utf8_to_utf16(hi.name);
    auto* fname = reinterpret_cast<char16_t*>(alloc32((wname.size() + 1) * 2, &fname_va));
    std::memcpy(fname, wname.data(), (wname.size() + 1) * 2);
    adp->FriendlyName = fname_va;
    adp->Description = fname_va;
    (void)alloc32(4, &dns_va);
    adp->DnsSuffix = dns_va;

    WinUnicastAddr32* prev_ua = nullptr;
    for (const auto& sa : hi.addrs) {
      uint32_t ua_va = 0, sa_va = 0;
      auto* ua = reinterpret_cast<WinUnicastAddr32*>(alloc32(sizeof(WinUnicastAddr32), &ua_va));
      ua->Length = sizeof(WinUnicastAddr32);
      uint8_t* sadst = alloc32(sa.size(), &sa_va);
      std::memcpy(sadst, sa.data(), sa.size());
      ua->lpSockaddr = sa_va;
      ua->iSockaddrLength = static_cast<int32_t>(sa.size());
      ua->DadState = 4;
      ua->OnLinkPrefixLength = (sa.size() == sizeof(sockaddr_in)) ? 24 : 64;
      if (!adp->FirstUnicastAddress) adp->FirstUnicastAddress = ua_va;
      if (prev_ua) prev_ua->Next = ua_va;
      prev_ua = ua;
    }
    if (prev_adp) prev_adp->Next = adp_va;
    prev_adp = adp;
  }
  *size_ptr = static_cast<uint32_t>(cur);
  return 0;
}

URN_MS_ABI DWORD iphlp_GetIfTable2(void** out_table) {
  if (!out_table) return 87;
  void* tbl = Runtime::instance().is_32bit_process() ? low32_calloc(1, 16) : std::calloc(1, 16);
  *out_table = tbl;
  return tbl ? 0u : 8u;
}
uint32_t w32_GetIfTable2(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 87;
  void* tbl = low32_calloc(1, 16); // NumEntries = 0
  *static_cast<uint32_t*>(p32(a[0])) = to32(tbl);
  return tbl ? 0u : 8u;
}

URN_MS_ABI void iphlp_FreeMibTable(void* mem) {
  if (!mem) return;
  if (is_low32_ptr(mem)) low32_free(mem);
  else std::free(mem);
}

URN_MS_ABI DWORD iphlp_GetInterfaceInfo(void* info, ULONG* out_len) {
  if (!out_len) return 87;
  if (!info || *out_len < 4) { *out_len = 4; return 122; }
  *static_cast<int32_t*>(info) = 0; // NumAdapters = 0
  *out_len = 4;
  return 0;
}

URN_MS_ABI DWORD iphlp_IpReleaseAddress(void*) { return 0; }
URN_MS_ABI DWORD iphlp_IpRenewAddress(void*)   { return 0; }

URN_MS_ABI DWORD iphlp_NotifyAddrChange(HANDLE* out_h, void* /*ov*/) {
  if (out_h) *out_h = nullptr;
  return 997; // ERROR_IO_PENDING
}
uint32_t w32_NotifyAddrChange(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0]) *static_cast<uint32_t*>(p32(a[0])) = 0;
  return 997;
}
URN_MS_ABI BOOL iphlp_CancelIPChangeNotify(void*) { return 1; }

// dhcpcsvc.dll
URN_MS_ABI DWORD dhcp_CApiInitialize(DWORD* ver) {
  if (ver) *ver = 2;
  return 0;
}
URN_MS_ABI DWORD dhcp_RequestParams(DWORD, void*, LPCWSTR, void*, uint64_t, uint64_t, void*, DWORD* sz, LPCWSTR) {
  if (sz) *sz = 0;
  return 2; // ERROR_FILE_NOT_FOUND (no DHCP options configured)
}
uint32_t w32_DhcpRequestParams(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[9]) *static_cast<uint32_t*>(p32(a[9])) = 0;
  return 2;
}

// netapi32.dll
URN_MS_ABI DWORD net_NetApiBufferFree(void* buf) {
  if (!buf) return 0;
  if (is_low32_ptr(buf)) low32_free(buf);
  else std::free(buf);
  return 0; // NERR_Success
}
URN_MS_ABI DWORD net_NetGetJoinInformation(LPCWSTR /*server*/, char16_t** name_buf, DWORD* buf_type) {
  if (!name_buf || !buf_type) return 87u; // ERROR_INVALID_PARAMETER
  static constexpr char16_t kWorkgroup[] = u"WORKGROUP";
  auto* s = static_cast<char16_t*>(low32_calloc(sizeof(kWorkgroup) / 2, sizeof(char16_t)));
  if (!s) return 8u; // ERROR_NOT_ENOUGH_MEMORY
  std::memcpy(s, kWorkgroup, sizeof(kWorkgroup));
  *name_buf = s;
  *buf_type = 2u; // NetSetupWorkgroupName
  return 0u; // NERR_Success
}
URN_MS_ABI DWORD net_NetUserGetInfo(LPCWSTR /*server*/, LPCWSTR username, DWORD level, uint8_t** buf_out) {
  if (!buf_out) return 87u;
  *buf_out = nullptr;
  std::u16string u = (username && *username) ? std::u16string(username) : std::u16string(u"urn");
  if (level == 0 || level == 1 || level == 10 || level == 11) {
    // USER_INFO_0/1/10/11: first field is LPWSTR usri*_name; allocate struct + trailing string in lowmem32
    size_t hdr_sz = 64;
    size_t str_bytes = (u.size() + 1) * sizeof(char16_t);
    auto* mem = static_cast<uint8_t*>(low32_calloc(1, hdr_sz + str_bytes));
    if (!mem) return 8u;
    auto* wstr = reinterpret_cast<char16_t*>(mem + hdr_sz);
    std::memcpy(wstr, u.data(), str_bytes);
    if (Runtime::instance().is_32bit_process()) {
      uint32_t p = to32(wstr);
      std::memcpy(mem, &p, 4);
      if (level == 1) {
        uint32_t priv = 1u; // USER_PRIV_USER
        std::memcpy(mem + 12, &priv, 4);
      }
    } else {
      std::memcpy(mem, &wstr, sizeof(wstr));
      if (level == 1) {
        uint32_t priv = 1u;
        std::memcpy(mem + 20, &priv, 4);
      }
    }
    *buf_out = mem;
    return 0u;
  }
  return 124u; // ERROR_INVALID_LEVEL
}

// IP_ADAPTER_INFO (640 bytes on Win32, 704 bytes on Win64)
URN_MS_ABI DWORD iphlp_GetAdaptersInfo(void* out_buf, DWORD* pOutBufLen) {
  if (!pOutBufLen) return 87u; // ERROR_INVALID_PARAMETER
  std::vector<HostIf> ifs;
  if (!collect_host_interfaces(AF_INET, &ifs)) {
    *pOutBufLen = 0;
    return 232u; // ERROR_NO_DATA
  }
  const bool is32 = Runtime::instance().is_32bit_process();
  const size_t rec_sz = is32 ? 640u : 704u;
  const DWORD need = static_cast<DWORD>(ifs.size() * rec_sz);
  if (!out_buf || *pOutBufLen < need) {
    *pOutBufLen = need;
    return 111u; // ERROR_BUFFER_OVERFLOW
  }
  auto* base = static_cast<uint8_t*>(out_buf);
  std::memset(base, 0, need);
  for (size_t i = 0; i < ifs.size(); ++i) {
    uint8_t* rec = base + i * rec_sz;
    if (i + 1 < ifs.size()) {
      uint8_t* nxt = base + (i + 1) * rec_sz;
      if (is32) { uint32_t np = to32(nxt); std::memcpy(rec, &np, 4); }
      else      { std::memcpy(rec, &nxt, 8); }
    }
    const size_t off_combo = is32 ? 4u : 8u;
    uint32_t idx = ifs[i].index;
    std::memcpy(rec + off_combo, &idx, 4);
    std::snprintf(reinterpret_cast<char*>(rec + off_combo + 4), 260, "%s", ifs[i].name.c_str());
    std::snprintf(reinterpret_cast<char*>(rec + off_combo + 264), 132, "%s", ifs[i].name.c_str());
    const size_t off_addr_len = off_combo + 396;
    uint32_t mac_len = 6;
    std::memcpy(rec + off_addr_len, &mac_len, 4);
    std::memcpy(rec + off_addr_len + 12, &idx, 4);
    uint32_t if_type = ifs[i].loopback ? 24u : 6u;
    std::memcpy(rec + off_addr_len + 16, &if_type, 4);
    const size_t off_ip_str = is32 ? (off_addr_len + 28 + 4) : (off_addr_len + 32 + 8);
    if (!ifs[i].addrs.empty() && ifs[i].addrs[0].size() >= sizeof(sockaddr_in)) {
      const auto* sin = reinterpret_cast<const sockaddr_in*>(ifs[i].addrs[0].data());
      char ip_s[16]{};
      if (::inet_ntop(AF_INET, &sin->sin_addr, ip_s, sizeof(ip_s))) {
        std::snprintf(reinterpret_cast<char*>(rec + off_ip_str), 16, "%s", ip_s);
        std::snprintf(reinterpret_cast<char*>(rec + off_ip_str + 16), 16, "255.255.255.0");
      }
    }
  }
  *pOutBufLen = need;
  return 0u; // ERROR_SUCCESS
}

} // namespace

void register_iphlpapi_apis(Runtime& rt) {
  rt.register_api("iphlpapi.dll",      "if_nametoindex",              &iphlp_if_nametoindex);
  rt.register_api("iphlpapi.dll",      "if_indextoname",              &iphlp_if_indextoname);
  rt.register_api("iphlpapi.dll",      "GetAdaptersAddresses",        &iphlp_GetAdaptersAddresses);
  reg32_custom("iphlpapi.dll",         "GetAdaptersAddresses",        5, w32_GetAdaptersAddresses);
  rt.register_api_both<&iphlp_GetAdaptersInfo>("iphlpapi.dll",        "GetAdaptersInfo");
  rt.register_api_both("iphlpapi.dll", "ConvertInterfaceIndexToLuid", &iphlp_ConvertInterfaceIndexToLuid);
  rt.register_api("iphlpapi.dll",      "ConvertInterfaceLuidToNameW", &iphlp_ConvertInterfaceLuidToNameW);
  reg32_fwd("iphlpapi.dll",            "ConvertInterfaceLuidToNameW", 3);
  rt.register_api("iphlpapi.dll",      "GetIfTable2",                 &iphlp_GetIfTable2);
  reg32_custom("iphlpapi.dll",         "GetIfTable2",                 1, w32_GetIfTable2);
  rt.register_api_both("iphlpapi.dll", "FreeMibTable",                &iphlp_FreeMibTable);
  rt.register_api_both("iphlpapi.dll", "GetInterfaceInfo",            &iphlp_GetInterfaceInfo);
  rt.register_api_both("iphlpapi.dll", "IpReleaseAddress",            &iphlp_IpReleaseAddress);
  rt.register_api_both("iphlpapi.dll", "IpRenewAddress",              &iphlp_IpRenewAddress);
  rt.register_api("iphlpapi.dll",      "NotifyAddrChange",            &iphlp_NotifyAddrChange);
  reg32_custom("iphlpapi.dll",         "NotifyAddrChange",            2, w32_NotifyAddrChange);
  rt.register_api_both("iphlpapi.dll", "CancelIPChangeNotify",        &iphlp_CancelIPChangeNotify);

  rt.register_api_both("dhcpcsvc.dll", "DhcpCApiInitialize",          &dhcp_CApiInitialize);
  rt.register_api("dhcpcsvc.dll",      "DhcpRequestParams",           &dhcp_RequestParams);
  reg32_custom("dhcpcsvc.dll",         "DhcpRequestParams",           11, w32_DhcpRequestParams);

  rt.register_api_both<&net_NetApiBufferFree>("netapi32.dll",         "NetApiBufferFree");
  rt.register_api_both<&net_NetGetJoinInformation>("netapi32.dll",    "NetGetJoinInformation");
  rt.register_api_both<&net_NetUserGetInfo>("netapi32.dll",           "NetUserGetInfo");
}

} // namespace urn::win32
