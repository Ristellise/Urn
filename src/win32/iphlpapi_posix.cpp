#include "win32/win32_types.hpp"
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

URN_MS_ABI ULONG iphlp_if_nametoindex(LPCSTR ifname) {
  if (!ifname) return 0;
  return static_cast<ULONG>(::if_nametoindex(ifname));
}

URN_MS_ABI LPSTR iphlp_if_indextoname(ULONG idx, LPSTR name_buf) {
  if (!name_buf) return nullptr;
  return ::if_indextoname(idx, name_buf);
}

// Win64 IP_ADAPTER_UNICAST_ADDRESS_LH + IP_ADAPTER_ADDRESSES_LH minimal layout
struct WinSockAddrRef {
  void*   lpSockaddr;
  int32_t iSockaddrLength;
};

struct WinUnicastAddr64 {
  ULONG             Length;
  DWORD             Flags;
  WinUnicastAddr64* Next;
  WinSockAddrRef    Address;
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
};

URN_MS_ABI ULONG iphlp_GetAdaptersAddresses(ULONG family, ULONG /*flags*/, void* /*reserved*/,
                                            void* out_buf, ULONG* size_ptr) {
  if (!size_ptr) return kErrorInvalidParameter;

  struct ifaddrs* ifa = nullptr;
  if (::getifaddrs(&ifa) != 0 || !ifa) {
    *size_ptr = 0;
    return 232; // ERROR_NO_DATA
  }

  struct HostIf {
    std::string name;
    unsigned index = 0;
    bool up = false;
    bool loopback = false;
    std::vector<std::vector<uint8_t>> addrs;
  };
  std::unordered_map<std::string, size_t> by_name;
  std::vector<HostIf> ifs;

  for (auto* p = ifa; p; p = p->ifa_next) {
    if (!p->ifa_name) continue;
    auto it = by_name.find(p->ifa_name);
    if (it == by_name.end()) {
      HostIf hi;
      hi.name = p->ifa_name;
      hi.index = ::if_nametoindex(p->ifa_name);
      hi.up = (p->ifa_flags & IFF_UP) != 0;
      hi.loopback = (p->ifa_flags & IFF_LOOPBACK) != 0;
      by_name[hi.name] = ifs.size();
      ifs.push_back(std::move(hi));
      it = by_name.find(p->ifa_name);
    }
    if (!p->ifa_addr) continue;
    int af = p->ifa_addr->sa_family;
    bool want_v4 = (family == 0 || family == AF_INET);
    bool want_v6 = (family == 0 || family == kWinAfInet6);
    if (af == AF_INET && want_v4) {
      std::vector<uint8_t> sa(sizeof(sockaddr_in));
      std::memcpy(sa.data(), p->ifa_addr, sa.size());
      ifs[it->second].addrs.push_back(std::move(sa));
    } else if (af == AF_INET6 && want_v6) {
      std::vector<uint8_t> sa(sizeof(sockaddr_in6));
      std::memcpy(sa.data(), p->ifa_addr, sa.size());
      uint16_t wfam = kWinAfInet6;
      std::memcpy(sa.data(), &wfam, 2);
      ifs[it->second].addrs.push_back(std::move(sa));
    }
  }
  ::freeifaddrs(ifa);

  auto align8 = [](size_t v) { return (v + 7u) & ~7u; };
  size_t needed = 0;
  for (const auto& hi : ifs) {
    needed += align8(sizeof(WinAdapterAddresses64));
    needed += align8(hi.name.size() + 1);
    needed += align8((hi.name.size() + 1) * 2) * 2 + 8; // FriendlyName + Description + DnsSuffix
    for (const auto& sa : hi.addrs) {
      needed += align8(sizeof(WinUnicastAddr64)) + align8(sa.size());
    }
  }
  if (needed == 0) {
    *size_ptr = 0;
    return 232; // ERROR_NO_DATA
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
    adp->IfType = hi.loopback ? 24u /*IF_TYPE_SOFTWARE_LOOPBACK*/ : 6u /*IF_TYPE_ETHERNET_CSMACD*/;
    adp->OperStatus = hi.up ? 1u /*IfOperStatusUp*/ : 2u /*IfOperStatusDown*/;
    adp->Mtu = hi.loopback ? 65536u : 1500u;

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
      ua->DadState = 4; // IpDadStatePreferred
      ua->OnLinkPrefixLength = (sa.size() == sizeof(sockaddr_in)) ? 24 : 64;
      if (!adp->FirstUnicastAddress) adp->FirstUnicastAddress = ua;
      if (prev_ua) prev_ua->Next = ua;
      prev_ua = ua;
    }
    if (prev_adp) prev_adp->Next = adp;
    prev_adp = adp;
  }

  *size_ptr = static_cast<ULONG>(cur);
  return 0; // ERROR_SUCCESS
}

} // namespace

void register_iphlpapi_apis(Runtime& rt) {
  rt.register_api("iphlpapi.dll", "if_nametoindex",       reinterpret_cast<void*>(&iphlp_if_nametoindex));
  rt.register_api("iphlpapi.dll", "if_indextoname",       reinterpret_cast<void*>(&iphlp_if_indextoname));
  rt.register_api("iphlpapi.dll", "GetAdaptersAddresses", reinterpret_cast<void*>(&iphlp_GetAdaptersAddresses));
}

} // namespace urn::win32
