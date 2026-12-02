#include "win32/win32_types.hpp"

#include <cstring>

namespace urn::win32 {

namespace {

thread_local int32_t t_wsa_err = 0;

struct WSADATA {
  WORD wVersion;
  WORD wHighVersion;
  WORD iMaxSockets;
  WORD iMaxUdpDg;
  char* lpVendorInfo;
  char szDescription[257];
  char szSystemStatus[129];
};

URN_MS_ABI int32_t ws2_WSAStartup(WORD ver, WSADATA* data) {
  if (data) {
    std::memset(data, 0, sizeof(WSADATA));
    data->wVersion = ver ? ver : 0x0202;
    data->wHighVersion = 0x0202;
    std::strcpy(data->szDescription, "Urn WinSock 2.2");
    std::strcpy(data->szSystemStatus, "Running");
  }
  return 0;
}

URN_MS_ABI int32_t ws2_WSACleanup() { return 0; }
URN_MS_ABI int32_t ws2_WSAGetLastError() { return t_wsa_err; }
URN_MS_ABI void    ws2_WSASetLastError(int32_t err) { t_wsa_err = err; }

URN_MS_ABI int32_t ws2_gethostname(char* name, int32_t namelen) {
  const char* host = "urn-device";
  if (!name || namelen <= 10) return -1;
  std::strcpy(name, host);
  return 0;
}

URN_MS_ABI uint64_t ws2_socket(int32_t, int32_t, int32_t) {
  t_wsa_err = 10047; // WSAEAFNOSUPPORT (offline stub)
  return ~0ULL;      // INVALID_SOCKET
}

URN_MS_ABI int32_t ws2_closesocket(uint64_t) { return 0; }
URN_MS_ABI int32_t ws2_getaddrinfo(const char*, const char*, const void*, void** res) {
  if (res) *res = nullptr;
  t_wsa_err = 11001; // WSAHOST_NOT_FOUND
  return 11001;
}
URN_MS_ABI void ws2_freeaddrinfo(void*) {}
URN_MS_ABI int32_t ws2_GetAddrInfoW(LPCWSTR, LPCWSTR, const void*, void** res) {
  if (res) *res = nullptr;
  t_wsa_err = 11001;
  return 11001;
}
URN_MS_ABI void ws2_FreeAddrInfoW(void*) {}

} // namespace

void register_ws2_apis(Runtime& rt) {
  auto reg = [&](const char* name, const char* ord, void* fn) {
    rt.register_api("ws2_32.dll", name, fn);
    if (ord) rt.register_api("ws2_32.dll", ord, fn);
  };
  reg("WSAStartup",      "ord_115", reinterpret_cast<void*>(&ws2_WSAStartup));
  reg("WSACleanup",      "ord_116", reinterpret_cast<void*>(&ws2_WSACleanup));
  reg("WSAGetLastError", "ord_111", reinterpret_cast<void*>(&ws2_WSAGetLastError));
  reg("WSASetLastError", "ord_112", reinterpret_cast<void*>(&ws2_WSASetLastError));
  reg("gethostname",     "ord_57",  reinterpret_cast<void*>(&ws2_gethostname));
  reg("socket",          "ord_23",  reinterpret_cast<void*>(&ws2_socket));
  reg("closesocket",     "ord_3",   reinterpret_cast<void*>(&ws2_closesocket));
  reg("getaddrinfo",     nullptr,   reinterpret_cast<void*>(&ws2_getaddrinfo));
  reg("freeaddrinfo",    nullptr,   reinterpret_cast<void*>(&ws2_freeaddrinfo));
  reg("GetAddrInfoW",    nullptr,   reinterpret_cast<void*>(&ws2_GetAddrInfoW));
  reg("FreeAddrInfoW",   nullptr,   reinterpret_cast<void*>(&ws2_FreeAddrInfoW));
}

} // namespace urn::win32
