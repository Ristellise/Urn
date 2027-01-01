#include "runtime/win32_types.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/wow32_bridge.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace urn::win32 {

namespace {

constexpr uint64_t kInvalidSocket = ~0ULL;
constexpr int32_t  kWinAfInet6    = 23;

thread_local int32_t t_wsa_err = 0;

bool is_offline_mode() {
  static int s_off = -1;
  if (s_off < 0) {
    const char* e = std::getenv("URN_OFFLINE");
    s_off = (e && e[0] == '1') ? 1 : 0;
  }
  return s_off != 0;
}

int32_t errno_to_wsa(int err) {
  switch (err) {
    case 0:               return 0;
    case EINTR:           return 10004; // WSAEINTR
    case EACCES:          return 10013; // WSAEACCES
    case EFAULT:          return 10014; // WSAEFAULT
    case EINVAL:          return 10022; // WSAEINVAL
    case EMFILE:          return 10024; // WSAEMFILE
    case EWOULDBLOCK:     return 10035; // WSAEWOULDBLOCK
#if EAGAIN != EWOULDBLOCK
    case EAGAIN:          return 10035;
#endif
    case EINPROGRESS:     return 10036; // WSAEINPROGRESS
    case EALREADY:        return 10037; // WSAEALREADY
    case EBADF:
    case ENOTSOCK:        return 10038; // WSAENOTSOCK
    case EDESTADDRREQ:    return 10039;
    case EMSGSIZE:        return 10040;
    case EPROTOTYPE:      return 10041;
    case ENOPROTOOPT:     return 10042;
    case EPROTONOSUPPORT: return 10043;
    case EOPNOTSUPP:      return 10045;
    case EAFNOSUPPORT:    return 10047;
    case EADDRINUSE:      return 10048;
    case EADDRNOTAVAIL:   return 10049;
    case ENETDOWN:        return 10050;
    case ENETUNREACH:     return 10051;
    case ECONNABORTED:    return 10053;
    case ECONNRESET:      return 10054;
    case ENOBUFS:         return 10055;
    case EISCONN:         return 10056;
    case ENOTCONN:        return 10057;
    case ETIMEDOUT:       return 10060;
    case ECONNREFUSED:    return 10061;
    case EHOSTDOWN:       return 10064;
    case EHOSTUNREACH:    return 10065;
    default:              return 10022;
  }
}

int win_af_to_posix(int af) {
  if (af == kWinAfInet6) return AF_INET6;
  return af;
}

int posix_af_to_win(int af) {
  if (af == AF_INET6) return kWinAfInet6;
  return af;
}

int sock_to_fd(uint64_t s) {
  return (s == kInvalidSocket) ? -1 : static_cast<int>(s);
}

bool win_sockaddr_to_posix(const void* in_sa, int in_len, sockaddr_storage* out_ss, socklen_t* out_len) {
  if (!in_sa || in_len < 2 || in_len > static_cast<int>(sizeof(sockaddr_storage))) return false;
  std::memset(out_ss, 0, sizeof(*out_ss));
  std::memcpy(out_ss, in_sa, static_cast<size_t>(in_len));
  uint16_t fam = 0;
  std::memcpy(&fam, out_ss, 2);
  uint16_t pfam = static_cast<uint16_t>(win_af_to_posix(fam));
  std::memcpy(out_ss, &pfam, 2);
  *out_len = static_cast<socklen_t>(in_len);
  return true;
}

void posix_sockaddr_to_win(const sockaddr_storage* in_ss, socklen_t in_len, void* out_sa, int* out_len) {
  if (!out_sa || !out_len || *out_len < 2) return;
  int copy = std::min<int>(*out_len, static_cast<int>(in_len));
  std::memcpy(out_sa, in_ss, static_cast<size_t>(copy));
  uint16_t fam = 0;
  std::memcpy(&fam, out_sa, 2);
  uint16_t wfam = static_cast<uint16_t>(posix_af_to_win(fam));
  std::memcpy(out_sa, &wfam, 2);
  *out_len = static_cast<int>(in_len);
}

bool is_loopback_sockaddr(const sockaddr_storage* ss) {
  if (ss->ss_family == AF_INET) {
    const auto* sin = reinterpret_cast<const sockaddr_in*>(ss);
    return (ntohl(sin->sin_addr.s_addr) >> 24) == 127;
  }
  if (ss->ss_family == AF_INET6) {
    const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(ss);
    return IN6_IS_ADDR_LOOPBACK(&sin6->sin6_addr);
  }
  return false;
}

struct WSADATA {
  WORD wVersion;
  WORD wHighVersion;
  WORD iMaxSockets;
  WORD iMaxUdpDg;
  char* lpVendorInfo;
  char szDescription[257];
  char szSystemStatus[129];
};

struct WinFdSet {
  uint32_t fd_count;
  uint64_t fd_array[64];
};

struct WinTimeval {
  int32_t tv_sec;
  int32_t tv_usec;
};

struct WinAddrInfoA {
  int32_t ai_flags;
  int32_t ai_family;
  int32_t ai_socktype;
  int32_t ai_protocol;
  size_t  ai_addrlen;
  char*   ai_canonname;
  void*   ai_addr;
  WinAddrInfoA* ai_next;
};

struct WinAddrInfoW {
  int32_t ai_flags;
  int32_t ai_family;
  int32_t ai_socktype;
  int32_t ai_protocol;
  size_t  ai_addrlen;
  char16_t* ai_canonname;
  void*   ai_addr;
  WinAddrInfoW* ai_next;
};

struct WSABUF {
  uint32_t len;
  char*    buf;
};

struct WSAPOLLFD {
  uint64_t fd;
  int16_t  events;
  int16_t  revents;
};

URN_MS_ABI int32_t ws2_WSAStartup(WORD ver, WSADATA* data) {
  if (data) {
    std::memset(data, 0, sizeof(WSADATA));
    data->wVersion = ver ? ver : 0x0202;
    data->wHighVersion = 0x0202;
    std::strcpy(data->szDescription, "Urn WinSock 2.2 (POSIX)");
    std::strcpy(data->szSystemStatus, "Running");
  }
  return 0;
}

URN_MS_ABI int32_t ws2_WSACleanup() { return 0; }
URN_MS_ABI int32_t ws2_WSAGetLastError() { return t_wsa_err; }
URN_MS_ABI void    ws2_WSASetLastError(int32_t err) { t_wsa_err = err; }

URN_MS_ABI int32_t ws2_gethostname(char* name, int32_t namelen) {
  if (!name || namelen <= 0) { t_wsa_err = 10014; return -1; }
  if (::gethostname(name, static_cast<size_t>(namelen)) != 0) {
    t_wsa_err = errno_to_wsa(errno);
    return -1;
  }
  name[namelen - 1] = '\0';
  return 0;
}

URN_MS_ABI uint64_t ws2_socket(int32_t af, int32_t type, int32_t proto) {
  int fd = ::socket(win_af_to_posix(af), type, proto);
  if (fd < 0) {
    t_wsa_err = errno_to_wsa(errno);
    return kInvalidSocket;
  }
  return static_cast<uint64_t>(fd);
}

URN_MS_ABI uint64_t ws2_WSASocketW(int32_t af, int32_t type, int32_t proto, void*, uint32_t, DWORD) {
  return ws2_socket(af, type, proto);
}

URN_MS_ABI int32_t ws2_closesocket(uint64_t s) {
  int fd = sock_to_fd(s);
  if (fd < 0) { t_wsa_err = 10038; return -1; }
  if (::close(fd) != 0) { t_wsa_err = errno_to_wsa(errno); return -1; }
  return 0;
}

URN_MS_ABI int32_t ws2_bind(uint64_t s, const void* name, int32_t namelen) {
  sockaddr_storage ss{};
  socklen_t slen = 0;
  if (!win_sockaddr_to_posix(name, namelen, &ss, &slen)) { t_wsa_err = 10022; return -1; }
  if (::bind(sock_to_fd(s), reinterpret_cast<sockaddr*>(&ss), slen) != 0) {
    t_wsa_err = errno_to_wsa(errno);
    return -1;
  }
  return 0;
}

URN_MS_ABI int32_t ws2_listen(uint64_t s, int32_t backlog) {
  if (::listen(sock_to_fd(s), backlog) != 0) { t_wsa_err = errno_to_wsa(errno); return -1; }
  return 0;
}

URN_MS_ABI uint64_t ws2_accept(uint64_t s, void* addr, int32_t* addrlen) {
  sockaddr_storage ss{};
  socklen_t slen = sizeof(ss);
  int fd = ::accept(sock_to_fd(s), addr ? reinterpret_cast<sockaddr*>(&ss) : nullptr, addr ? &slen : nullptr);
  if (fd < 0) { t_wsa_err = errno_to_wsa(errno); return kInvalidSocket; }
  if (addr && addrlen) posix_sockaddr_to_win(&ss, slen, addr, addrlen);
  return static_cast<uint64_t>(fd);
}

URN_MS_ABI int32_t ws2_connect(uint64_t s, const void* name, int32_t namelen) {
  sockaddr_storage ss{};
  socklen_t slen = 0;
  if (!win_sockaddr_to_posix(name, namelen, &ss, &slen)) { t_wsa_err = 10022; return -1; }
  if (is_offline_mode() && !is_loopback_sockaddr(&ss)) {
    t_wsa_err = 10051; // WSAENETUNREACH
    return -1;
  }
  if (::connect(sock_to_fd(s), reinterpret_cast<sockaddr*>(&ss), slen) != 0) {
    t_wsa_err = errno_to_wsa(errno);
    return -1;
  }
  return 0;
}

URN_MS_ABI int32_t ws2_shutdown(uint64_t s, int32_t how) {
  if (::shutdown(sock_to_fd(s), how) != 0) { t_wsa_err = errno_to_wsa(errno); return -1; }
  return 0;
}

URN_MS_ABI int32_t ws2_send(uint64_t s, const char* buf, int32_t len, int32_t flags) {
  ssize_t n = ::send(sock_to_fd(s), buf, static_cast<size_t>(std::max(0, len)), flags | MSG_NOSIGNAL);
  if (n < 0) { t_wsa_err = errno_to_wsa(errno); return -1; }
  return static_cast<int32_t>(n);
}

URN_MS_ABI int32_t ws2_recv(uint64_t s, char* buf, int32_t len, int32_t flags) {
  ssize_t n = ::recv(sock_to_fd(s), buf, static_cast<size_t>(std::max(0, len)), flags);
  if (n < 0) { t_wsa_err = errno_to_wsa(errno); return -1; }
  return static_cast<int32_t>(n);
}

URN_MS_ABI int32_t ws2_sendto(uint64_t s, const char* buf, int32_t len, int32_t flags,
                              const void* to, int32_t tolen) {
  sockaddr_storage ss{};
  socklen_t slen = 0;
  sockaddr* psa = nullptr;
  if (to && tolen > 0) {
    if (!win_sockaddr_to_posix(to, tolen, &ss, &slen)) { t_wsa_err = 10022; return -1; }
    if (is_offline_mode() && !is_loopback_sockaddr(&ss)) { t_wsa_err = 10051; return -1; }
    psa = reinterpret_cast<sockaddr*>(&ss);
  }
  ssize_t n = ::sendto(sock_to_fd(s), buf, static_cast<size_t>(std::max(0, len)),
                       flags | MSG_NOSIGNAL, psa, slen);
  if (n < 0) { t_wsa_err = errno_to_wsa(errno); return -1; }
  return static_cast<int32_t>(n);
}

URN_MS_ABI int32_t ws2_recvfrom(uint64_t s, char* buf, int32_t len, int32_t flags,
                                void* from, int32_t* fromlen) {
  sockaddr_storage ss{};
  socklen_t slen = sizeof(ss);
  ssize_t n = ::recvfrom(sock_to_fd(s), buf, static_cast<size_t>(std::max(0, len)), flags,
                         from ? reinterpret_cast<sockaddr*>(&ss) : nullptr, from ? &slen : nullptr);
  if (n < 0) { t_wsa_err = errno_to_wsa(errno); return -1; }
  if (from && fromlen) posix_sockaddr_to_win(&ss, slen, from, fromlen);
  return static_cast<int32_t>(n);
}

URN_MS_ABI int32_t ws2_WSASend(uint64_t s, WSABUF* bufs, DWORD cnt, DWORD* sent, DWORD flags, void*, void*) {
  DWORD total = 0;
  for (DWORD i = 0; i < cnt; ++i) {
    int32_t r = ws2_send(s, bufs[i].buf, static_cast<int32_t>(bufs[i].len), static_cast<int32_t>(flags));
    if (r < 0) return -1;
    total += static_cast<DWORD>(r);
    if (static_cast<uint32_t>(r) < bufs[i].len) break;
  }
  if (sent) *sent = total;
  return 0;
}

URN_MS_ABI int32_t ws2_WSARecv(uint64_t s, WSABUF* bufs, DWORD cnt, DWORD* recvd, DWORD* flags, void*, void*) {
  DWORD fl = flags ? *flags : 0;
  DWORD total = 0;
  for (DWORD i = 0; i < cnt; ++i) {
    int32_t r = ws2_recv(s, bufs[i].buf, static_cast<int32_t>(bufs[i].len), static_cast<int32_t>(fl));
    if (r < 0) return -1;
    total += static_cast<DWORD>(r);
    if (static_cast<uint32_t>(r) < bufs[i].len) break;
  }
  if (recvd) *recvd = total;
  return 0;
}

URN_MS_ABI int32_t ws2_getsockname(uint64_t s, void* name, int32_t* namelen) {
  sockaddr_storage ss{};
  socklen_t slen = sizeof(ss);
  if (::getsockname(sock_to_fd(s), reinterpret_cast<sockaddr*>(&ss), &slen) != 0) {
    t_wsa_err = errno_to_wsa(errno);
    return -1;
  }
  posix_sockaddr_to_win(&ss, slen, name, namelen);
  return 0;
}

URN_MS_ABI int32_t ws2_getpeername(uint64_t s, void* name, int32_t* namelen) {
  sockaddr_storage ss{};
  socklen_t slen = sizeof(ss);
  if (::getpeername(sock_to_fd(s), reinterpret_cast<sockaddr*>(&ss), &slen) != 0) {
    t_wsa_err = errno_to_wsa(errno);
    return -1;
  }
  posix_sockaddr_to_win(&ss, slen, name, namelen);
  return 0;
}

bool translate_sockopt(int32_t wlvl, int32_t wopt, int* plvl, int* popt) {
  if (wlvl == 0xFFFF) { // SOL_SOCKET
    *plvl = SOL_SOCKET;
    switch (wopt) {
      case 0x0004: *popt = SO_REUSEADDR; return true;
      case 0x0008: *popt = SO_KEEPALIVE; return true;
      case 0x0020: *popt = SO_BROADCAST; return true;
      case 0x0080: *popt = SO_LINGER;    return true;
      case 0x1001: *popt = SO_SNDBUF;    return true;
      case 0x1002: *popt = SO_RCVBUF;    return true;
      case 0x1005: *popt = SO_SNDTIMEO;  return true;
      case 0x1006: *popt = SO_RCVTIMEO;  return true;
      case 0x1007: *popt = SO_ERROR;     return true;
      case 0x1008: *popt = SO_TYPE;      return true;
      default: return false;
    }
  }
  if (wlvl == IPPROTO_TCP && wopt == 1) { *plvl = IPPROTO_TCP; *popt = TCP_NODELAY; return true; }
  if (wlvl == IPPROTO_IPV6 && wopt == 27) { *plvl = IPPROTO_IPV6; *popt = IPV6_V6ONLY; return true; }
  *plvl = wlvl;
  *popt = wopt;
  return true;
}

URN_MS_ABI int32_t ws2_setsockopt(uint64_t s, int32_t level, int32_t optname, const char* optval, int32_t optlen) {
  int plvl = 0, popt = 0;
  if (!translate_sockopt(level, optname, &plvl, &popt)) return 0;
  if (plvl == SOL_SOCKET && (popt == SO_SNDTIMEO || popt == SO_RCVTIMEO) && optval && optlen >= 4) {
    uint32_t ms = 0;
    std::memcpy(&ms, optval, 4);
    struct timeval tv{static_cast<time_t>(ms / 1000), static_cast<suseconds_t>((ms % 1000) * 1000)};
    if (::setsockopt(sock_to_fd(s), plvl, popt, &tv, sizeof(tv)) != 0) {
      t_wsa_err = errno_to_wsa(errno);
      return -1;
    }
    return 0;
  }
  if (::setsockopt(sock_to_fd(s), plvl, popt, optval, static_cast<socklen_t>(optlen)) != 0) {
    t_wsa_err = errno_to_wsa(errno);
    return -1;
  }
  return 0;
}

URN_MS_ABI int32_t ws2_getsockopt(uint64_t s, int32_t level, int32_t optname, char* optval, int32_t* optlen) {
  if (!optval || !optlen) { t_wsa_err = 10014; return -1; }
  int plvl = 0, popt = 0;
  if (!translate_sockopt(level, optname, &plvl, &popt)) {
    std::memset(optval, 0, static_cast<size_t>(std::max(0, *optlen)));
    return 0;
  }
  if (plvl == SOL_SOCKET && popt == SO_ERROR && *optlen >= 4) {
    int err = 0;
    socklen_t el = sizeof(err);
    if (::getsockopt(sock_to_fd(s), plvl, popt, &err, &el) != 0) {
      t_wsa_err = errno_to_wsa(errno);
      return -1;
    }
    int32_t werr = errno_to_wsa(err);
    std::memcpy(optval, &werr, 4);
    *optlen = 4;
    return 0;
  }
  socklen_t slen = static_cast<socklen_t>(*optlen);
  if (::getsockopt(sock_to_fd(s), plvl, popt, optval, &slen) != 0) {
    t_wsa_err = errno_to_wsa(errno);
    return -1;
  }
  *optlen = static_cast<int32_t>(slen);
  return 0;
}

URN_MS_ABI int32_t ws2_ioctlsocket(uint64_t s, int32_t cmd, uint32_t* argp) {
  int fd = sock_to_fd(s);
  if (fd < 0 || !argp) { t_wsa_err = 10022; return -1; }
  uint32_t ucmd = static_cast<uint32_t>(cmd);
  if (ucmd == 0x8004667Eu) { // FIONBIO
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0) { t_wsa_err = errno_to_wsa(errno); return -1; }
    fl = (*argp != 0) ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK);
    if (fcntl(fd, F_SETFL, fl) != 0) { t_wsa_err = errno_to_wsa(errno); return -1; }
    return 0;
  }
  if (ucmd == 0x4004667Fu) { // FIONREAD
    int avail = 0;
    if (ioctl(fd, FIONREAD, &avail) != 0) { t_wsa_err = errno_to_wsa(errno); return -1; }
    *argp = static_cast<uint32_t>(avail);
    return 0;
  }
  return 0;
}

URN_MS_ABI int32_t ws2_WSAIoctl(uint64_t s, DWORD code, void* in_buf, DWORD in_len,
                                void* out_buf, DWORD out_len, DWORD* bytes_ret, void*, void*) {
  if (code == 0x8004667Eu && in_buf && in_len >= 4) {
    return ws2_ioctlsocket(s, static_cast<int32_t>(code), static_cast<uint32_t*>(in_buf));
  }
  if (code == 0x4004667Fu && out_buf && out_len >= 4) {
    if (bytes_ret) *bytes_ret = 4;
    return ws2_ioctlsocket(s, static_cast<int32_t>(code), static_cast<uint32_t*>(out_buf));
  }
  if (code == 0xC8000006u /*SIO_GET_EXTENSION_FUNCTION_POINTER*/) {
    if (out_buf && out_len >= sizeof(void*)) std::memset(out_buf, 0, sizeof(void*));
    if (bytes_ret) *bytes_ret = 0;
    t_wsa_err = 10045; // WSAEOPNOTSUPP
    return -1;
  }
  if (bytes_ret) *bytes_ret = 0;
  return 0;
}

URN_MS_ABI int32_t ws2_WSAFDIsSet(uint64_t fd, WinFdSet* set) {
  if (!set) return 0;
  uint32_t n = std::min<uint32_t>(set->fd_count, 64);
  for (uint32_t i = 0; i < n; ++i) {
    if (set->fd_array[i] == fd) return 1;
  }
  return 0;
}

URN_MS_ABI int32_t ws2_select(int32_t /*nfds*/, WinFdSet* rset, WinFdSet* wset, WinFdSet* eset,
                              const WinTimeval* tv) {
  std::vector<pollfd> pfds;
  auto add_set = [&](WinFdSet* s, short ev) {
    if (!s) return;
    uint32_t n = std::min<uint32_t>(s->fd_count, 64);
    for (uint32_t i = 0; i < n; ++i) {
      int fd = sock_to_fd(s->fd_array[i]);
      if (fd < 0) continue;
      auto it = std::find_if(pfds.begin(), pfds.end(), [fd](const pollfd& p) { return p.fd == fd; });
      if (it != pfds.end()) it->events |= ev;
      else pfds.push_back(pollfd{fd, ev, 0});
    }
  };
  add_set(rset, POLLIN);
  add_set(wset, POLLOUT);
  add_set(eset, POLLPRI);

  int timeout_ms = -1;
  if (tv) {
    timeout_ms = static_cast<int>(tv->tv_sec * 1000LL + (tv->tv_usec + 999) / 1000);
    if (timeout_ms < 0) timeout_ms = 0;
  }
  int rc = ::poll(pfds.data(), pfds.size(), timeout_ms);
  if (rc < 0) { t_wsa_err = errno_to_wsa(errno); return -1; }

  auto filter_set = [&](WinFdSet* s, short mask) {
    if (!s) return;
    uint32_t out = 0;
    uint32_t n = std::min<uint32_t>(s->fd_count, 64);
    for (uint32_t i = 0; i < n; ++i) {
      int fd = sock_to_fd(s->fd_array[i]);
      auto it = std::find_if(pfds.begin(), pfds.end(), [fd](const pollfd& p) { return p.fd == fd; });
      if (it != pfds.end() && (it->revents & mask)) {
        s->fd_array[out++] = s->fd_array[i];
      }
    }
    s->fd_count = out;
  };
  filter_set(rset, POLLIN | POLLHUP | POLLERR);
  filter_set(wset, POLLOUT | POLLERR);
  filter_set(eset, POLLPRI | POLLERR | POLLNVAL);
  return rc;
}

URN_MS_ABI int32_t ws2_WSAPoll(WSAPOLLFD* fds, uint32_t count, int32_t timeout_ms) {
  if (!fds || count == 0) return 0;
  std::vector<pollfd> pfds(count);
  for (uint32_t i = 0; i < count; ++i) {
    pfds[i].fd = sock_to_fd(fds[i].fd);
    short ev = 0;
    if (fds[i].events & (0x0100 | 0x0200)) ev |= POLLIN;
    if (fds[i].events & 0x0010)            ev |= POLLOUT;
    if (fds[i].events & 0x0400)            ev |= POLLPRI;
    pfds[i].events = ev;
    pfds[i].revents = 0;
  }
  int rc = ::poll(pfds.data(), count, timeout_ms);
  if (rc < 0) { t_wsa_err = errno_to_wsa(errno); return -1; }
  for (uint32_t i = 0; i < count; ++i) {
    int16_t rev = 0;
    if (pfds[i].revents & POLLIN)   rev |= 0x0100; // POLLRDNORM
    if (pfds[i].revents & POLLOUT)  rev |= 0x0010; // POLLWRNORM
    if (pfds[i].revents & POLLPRI)  rev |= 0x0400; // POLLRDBAND
    if (pfds[i].revents & POLLERR)  rev |= 0x0001; // POLLERR
    if (pfds[i].revents & POLLHUP)  rev |= 0x0002; // POLLHUP
    if (pfds[i].revents & POLLNVAL) rev |= 0x0004; // POLLNVAL
    fds[i].revents = rev;
  }
  return rc;
}

URN_MS_ABI int32_t ws2_getaddrinfo(const char* node, const char* service,
                                   const WinAddrInfoA* hints, WinAddrInfoA** res) {
  if (!res) return 10014;
  *res = nullptr;
  if (is_offline_mode() && node && std::strcmp(node, "localhost") != 0 &&
      std::strcmp(node, "127.0.0.1") != 0 && std::strcmp(node, "::1") != 0) {
    t_wsa_err = 11001;
    return 11001;
  }
  addrinfo phints{};
  if (hints) {
    phints.ai_flags    = hints->ai_flags;
    phints.ai_family   = win_af_to_posix(hints->ai_family);
    phints.ai_socktype = hints->ai_socktype;
    phints.ai_protocol = hints->ai_protocol;
  }
  addrinfo* pres = nullptr;
  int rc = ::getaddrinfo(node, service, hints ? &phints : nullptr, &pres);
  if (rc != 0) {
    t_wsa_err = 11001;
    return 11001;
  }
  WinAddrInfoA* head = nullptr;
  WinAddrInfoA** tail = &head;
  for (addrinfo* p = pres; p; p = p->ai_next) {
    auto* w = new WinAddrInfoA{};
    w->ai_flags    = p->ai_flags;
    w->ai_family   = posix_af_to_win(p->ai_family);
    w->ai_socktype = p->ai_socktype;
    w->ai_protocol = p->ai_protocol;
    w->ai_addrlen  = p->ai_addrlen;
    if (p->ai_addr && p->ai_addrlen > 0) {
      w->ai_addr = std::malloc(p->ai_addrlen);
      std::memcpy(w->ai_addr, p->ai_addr, p->ai_addrlen);
      uint16_t wfam = static_cast<uint16_t>(w->ai_family);
      std::memcpy(w->ai_addr, &wfam, 2);
    }
    if (p->ai_canonname) {
      w->ai_canonname = strdup(p->ai_canonname);
    }
    *tail = w;
    tail = &w->ai_next;
  }
  ::freeaddrinfo(pres);
  *res = head;
  return 0;
}

URN_MS_ABI void ws2_freeaddrinfo(WinAddrInfoA* ai) {
  while (ai) {
    auto* nxt = ai->ai_next;
    std::free(ai->ai_addr);
    std::free(ai->ai_canonname);
    delete ai;
    ai = nxt;
  }
}

URN_MS_ABI int32_t ws2_GetAddrInfoW(LPCWSTR node, LPCWSTR service,
                                    const WinAddrInfoW* hints, WinAddrInfoW** res) {
  if (!res) return 10014;
  *res = nullptr;
  std::string n8 = utf::wstr_to_utf8(node);
  std::string s8 = utf::wstr_to_utf8(service);
  WinAddrInfoA ha{};
  if (hints) {
    ha.ai_flags    = hints->ai_flags;
    ha.ai_family   = hints->ai_family;
    ha.ai_socktype = hints->ai_socktype;
    ha.ai_protocol = hints->ai_protocol;
  }
  WinAddrInfoA* resa = nullptr;
  int32_t rc = ws2_getaddrinfo(node ? n8.c_str() : nullptr, service ? s8.c_str() : nullptr,
                               hints ? &ha : nullptr, &resa);
  if (rc != 0) return rc;
  WinAddrInfoW* head = nullptr;
  WinAddrInfoW** tail = &head;
  for (WinAddrInfoA* a = resa; a; a = a->ai_next) {
    auto* w = new WinAddrInfoW{};
    w->ai_flags    = a->ai_flags;
    w->ai_family   = a->ai_family;
    w->ai_socktype = a->ai_socktype;
    w->ai_protocol = a->ai_protocol;
    w->ai_addrlen  = a->ai_addrlen;
    if (a->ai_addr && a->ai_addrlen > 0) {
      w->ai_addr = std::malloc(a->ai_addrlen);
      std::memcpy(w->ai_addr, a->ai_addr, a->ai_addrlen);
    }
    if (a->ai_canonname) {
      std::u16string c16 = utf::utf8_to_utf16(a->ai_canonname);
      w->ai_canonname = static_cast<char16_t*>(std::malloc((c16.size() + 1) * sizeof(char16_t)));
      std::memcpy(w->ai_canonname, c16.data(), (c16.size() + 1) * sizeof(char16_t));
    }
    *tail = w;
    tail = &w->ai_next;
  }
  ws2_freeaddrinfo(resa);
  *res = head;
  return 0;
}

URN_MS_ABI void ws2_FreeAddrInfoW(WinAddrInfoW* ai) {
  while (ai) {
    auto* nxt = ai->ai_next;
    std::free(ai->ai_addr);
    std::free(ai->ai_canonname);
    delete ai;
    ai = nxt;
  }
}

URN_MS_ABI int32_t ws2_getnameinfo(const void* sa, int32_t salen, char* host, DWORD hostlen,
                                   char* serv, DWORD servlen, int32_t flags) {
  sockaddr_storage ss{};
  socklen_t slen = 0;
  if (!win_sockaddr_to_posix(sa, salen, &ss, &slen)) { t_wsa_err = 10022; return -1; }
  int rc = ::getnameinfo(reinterpret_cast<sockaddr*>(&ss), slen, host, hostlen, serv, servlen, flags);
  if (rc != 0) { t_wsa_err = 11001; return -1; }
  return 0;
}

URN_MS_ABI int32_t ws2_GetNameInfoW(const void* sa, int32_t salen, LPWSTR host, DWORD hostlen,
                                    LPWSTR serv, DWORD servlen, int32_t flags) {
  char hbuf[1025]{};
  char sbuf[64]{};
  int32_t rc = ws2_getnameinfo(sa, salen,
                               (host && hostlen > 0) ? hbuf : nullptr,
                               (host && hostlen > 0) ? static_cast<DWORD>(sizeof(hbuf)) : 0,
                               (serv && servlen > 0) ? sbuf : nullptr,
                               (serv && servlen > 0) ? static_cast<DWORD>(sizeof(sbuf)) : 0,
                               flags);
  if (rc != 0) return rc;
  if (host && hostlen > 0) {
    std::u16string w = utf::utf8_to_utf16(hbuf);
    size_t c = std::min<size_t>(w.size(), hostlen - 1);
    std::memcpy(host, w.data(), c * 2);
    host[c] = 0;
  }
  if (serv && servlen > 0) {
    std::u16string w = utf::utf8_to_utf16(sbuf);
    size_t c = std::min<size_t>(w.size(), servlen - 1);
    std::memcpy(serv, w.data(), c * 2);
    serv[c] = 0;
  }
  return 0;
}

URN_MS_ABI int32_t ws2_WSADuplicateSocketW(HANDLE s_raw, DWORD /*pid*/, void* proto_info) {
  if (!proto_info) { t_wsa_err = 10014; return -1; }
  std::memset(proto_info, 0, 628); // sizeof(WSAPROTOCOL_INFOW)
  uint64_t s = reinterpret_cast<uintptr_t>(s_raw);
  int fd = sock_to_fd(s);
  int dup_fd = (fd >= 0) ? ::dup(fd) : -1;
  auto* d = static_cast<uint32_t*>(proto_info);
  d[18] = static_cast<uint32_t>(dup_fd >= 0 ? dup_fd : static_cast<int>(s)); // dwProviderReserved
  d[19] = 2;  // iAddressFamily = AF_INET
  d[22] = 1;  // iSocketType = SOCK_STREAM
  d[23] = 6;  // iProtocol = IPPROTO_TCP
  return 0;
}

URN_MS_ABI int32_t ws2_WSALookupServiceBeginW(void*, DWORD, HANDLE* out_h) {
  if (out_h) *out_h = nullptr;
  t_wsa_err = 10108; // WSASERVICE_NOT_FOUND
  return -1;
}
URN_MS_ABI int32_t ws2_WSALookupServiceNextW(HANDLE, DWORD, DWORD*, void*) {
  t_wsa_err = 10108;
  return -1;
}
URN_MS_ABI int32_t ws2_WSALookupServiceEnd(HANDLE) { return 0; }
URN_MS_ABI int32_t ws2_WSASetServiceW(void*, int32_t, DWORD) { return 0; }

URN_MS_ABI uint16_t ws2_htons(uint16_t v) { return htons(v); }
URN_MS_ABI uint16_t ws2_ntohs(uint16_t v) { return ntohs(v); }
URN_MS_ABI uint32_t ws2_htonl(uint32_t v) { return htonl(v); }
URN_MS_ABI uint32_t ws2_ntohl(uint32_t v) { return ntohl(v); }

URN_MS_ABI uint32_t ws2_inet_addr(const char* cp) {
  return cp ? static_cast<uint32_t>(::inet_addr(cp)) : 0xFFFFFFFFu;
}
URN_MS_ABI char* ws2_inet_ntoa(uint32_t in_addr_val) {
  in_addr ia{};
  ia.s_addr = in_addr_val;
  return ::inet_ntoa(ia);
}
URN_MS_ABI int32_t ws2_inet_pton(int32_t af, const char* src, void* dst) {
  int rc = ::inet_pton(win_af_to_posix(af), src, dst);
  if (rc < 0) t_wsa_err = errno_to_wsa(errno);
  return rc;
}
URN_MS_ABI const char* ws2_inet_ntop(int32_t af, const void* src, char* dst, size_t sz) {
  const char* r = ::inet_ntop(win_af_to_posix(af), src, dst, static_cast<socklen_t>(sz));
  if (!r) t_wsa_err = errno_to_wsa(errno);
  return r;
}

} // namespace

struct ADDRINFOA32 {
  int32_t  ai_flags, ai_family, ai_socktype, ai_protocol;
  uint32_t ai_addrlen, ai_canonname, ai_addr, ai_next;
};

uint32_t net_getaddrinfo32(const char* node, const char* serv, const void* hints32_raw, uint32_t* out_res32) {
  if (!out_res32) return 10014u;
  *out_res32 = 0;
  struct addrinfo hints{};
  struct addrinfo* phints = nullptr;
  if (hints32_raw) {
    const auto* h32 = static_cast<const ADDRINFOA32*>(hints32_raw);
    hints.ai_flags    = h32->ai_flags;
    hints.ai_family   = (h32->ai_family == 2) ? AF_INET : (h32->ai_family == 23) ? AF_INET6 : AF_UNSPEC;
    hints.ai_socktype = h32->ai_socktype;
    hints.ai_protocol = h32->ai_protocol;
    phints = &hints;
  }
  struct addrinfo* res = nullptr;
  if (::getaddrinfo(node, serv, phints, &res) != 0 || !res) return 11001u;
  uint32_t head = 0, tail = 0;
  for (struct addrinfo* cur = res; cur; cur = cur->ai_next) {
    if (cur->ai_family != AF_INET && cur->ai_family != AF_INET6) continue;
    auto* n = static_cast<ADDRINFOA32*>(low32_calloc(1, sizeof(ADDRINFOA32)));
    if (!n) break;
    n->ai_flags = cur->ai_flags;
    n->ai_family = (cur->ai_family == AF_INET) ? 2 : 23;
    n->ai_socktype = cur->ai_socktype;
    n->ai_protocol = cur->ai_protocol;
    if (cur->ai_addr && cur->ai_addrlen > 0) {
      void* sa = low32_calloc(1, cur->ai_addrlen);
      std::memcpy(sa, cur->ai_addr, cur->ai_addrlen);
      uint16_t wf = static_cast<uint16_t>(n->ai_family);
      std::memcpy(sa, &wf, 2);
      n->ai_addr = to32(sa);
      n->ai_addrlen = cur->ai_addrlen;
    }
    if (cur->ai_canonname) {
      size_t cl = std::strlen(cur->ai_canonname) + 1;
      void* cn = low32_malloc(cl);
      std::memcpy(cn, cur->ai_canonname, cl);
      n->ai_canonname = to32(cn);
    }
    uint32_t n32 = to32(n);
    if (!head) head = n32;
    else static_cast<ADDRINFOA32*>(p32(tail))->ai_next = n32;
    tail = n32;
  }
  ::freeaddrinfo(res);
  *out_res32 = head;
  return head ? 0u : 11001u;
}

void net_freeaddrinfo32(uint32_t head32) {
  while (head32) {
    auto* n = static_cast<ADDRINFOA32*>(p32(head32));
    uint32_t next = n->ai_next;
    if (n->ai_addr)      low32_free(p32(n->ai_addr));
    if (n->ai_canonname) low32_free(p32(n->ai_canonname));
    low32_free(n);
    head32 = next;
  }
}

uint32_t net_getaddrinfo_w32(LPCWSTR node, LPCWSTR serv, const void* hints32_raw, uint32_t* out_res32) {
  if (!out_res32) return 10014u;
  *out_res32 = 0;
  std::string n8 = node ? utf::wstr_to_utf8(node) : std::string{};
  std::string s8 = serv ? utf::wstr_to_utf8(serv) : std::string{};
  uint32_t head = 0;
  uint32_t rc = net_getaddrinfo32(node ? n8.c_str() : nullptr, serv ? s8.c_str() : nullptr, hints32_raw, &head);
  if (rc != 0) return rc;
  // Convert narrow ai_canonname strings to UTF-16 in-place for ADDRINFOW32
  for (uint32_t cur = head; cur != 0;) {
    auto* n = static_cast<ADDRINFOA32*>(p32(cur));
    if (n->ai_canonname) {
      std::u16string w = utf::utf8_to_utf16(static_cast<const char*>(p32(n->ai_canonname)));
      low32_free(p32(n->ai_canonname));
      void* wn = low32_malloc((w.size() + 1) * 2);
      if (wn) std::memcpy(wn, w.data(), (w.size() + 1) * 2);
      n->ai_canonname = to32(wn);
    }
    cur = n->ai_next;
  }
  *out_res32 = head;
  return 0;
}

void register_ws2_apis(Runtime& rt) {
  auto reg = [&](const char* name, const char* ord, auto fn) {
    if (name) rt.register_api("ws2_32.dll", name, fn);
    if (ord)  rt.register_api("ws2_32.dll", ord,  fn);
  };
  reg("accept",          "ord_1",   &ws2_accept);
  reg("bind",            "ord_2",   &ws2_bind);
  reg("closesocket",     "ord_3",   &ws2_closesocket);
  reg("connect",         "ord_4",   &ws2_connect);
  reg("getpeername",     "ord_5",   &ws2_getpeername);
  reg("getsockname",     "ord_6",   &ws2_getsockname);
  reg("getsockopt",      "ord_7",   &ws2_getsockopt);
  reg("htonl",           "ord_8",   &ws2_htonl);
  reg("htons",           "ord_9",   &ws2_htons);
  reg("ioctlsocket",     "ord_10",  &ws2_ioctlsocket);
  reg("inet_addr",       "ord_11",  &ws2_inet_addr);
  reg("inet_ntoa",       "ord_12",  &ws2_inet_ntoa);
  reg("listen",          "ord_13",  &ws2_listen);
  reg("ntohl",           "ord_14",  &ws2_ntohl);
  reg("ntohs",           "ord_15",  &ws2_ntohs);
  reg("recv",            "ord_16",  &ws2_recv);
  reg("recvfrom",        "ord_17",  &ws2_recvfrom);
  reg("select",          "ord_18",  &ws2_select);
  reg("send",            "ord_19",  &ws2_send);
  reg("sendto",          "ord_20",  &ws2_sendto);
  reg("setsockopt",      "ord_21",  &ws2_setsockopt);
  reg("shutdown",        "ord_22",  &ws2_shutdown);
  reg("socket",          "ord_23",  &ws2_socket);
  reg("gethostname",     "ord_57",  &ws2_gethostname);
  reg("WSAGetLastError", "ord_111", &ws2_WSAGetLastError);
  reg("WSASetLastError", "ord_112", &ws2_WSASetLastError);
  reg("WSAStartup",      "ord_115", &ws2_WSAStartup);
  reg("WSACleanup",      "ord_116", &ws2_WSACleanup);
  reg("__WSAFDIsSet",    "ord_151", &ws2_WSAFDIsSet);
  reg("WSASocketW",      nullptr,   &ws2_WSASocketW);
  reg("WSASocketA",      nullptr,   &ws2_WSASocketW);
  reg("WSASend",         nullptr,   &ws2_WSASend);
  reg("WSARecv",         nullptr,   &ws2_WSARecv);
  reg("WSAIoctl",        nullptr,   &ws2_WSAIoctl);
  reg("WSAPoll",         nullptr,   &ws2_WSAPoll);
  reg("getaddrinfo",     nullptr,   &ws2_getaddrinfo);
  reg("freeaddrinfo",    nullptr,   &ws2_freeaddrinfo);
  reg("GetAddrInfoW",    nullptr,   &ws2_GetAddrInfoW);
  reg("FreeAddrInfoW",   nullptr,   &ws2_FreeAddrInfoW);
  reg("getnameinfo",     nullptr,   &ws2_getnameinfo);
  rt.register_api_both("ws2_32.dll", "GetNameInfoW",          &ws2_GetNameInfoW);
  rt.register_api_both("ws2_32.dll", "WSADuplicateSocketW",   &ws2_WSADuplicateSocketW);
  reg("WSALookupServiceBeginW", nullptr, &ws2_WSALookupServiceBeginW);
  rt.register_api_both("ws2_32.dll", "WSALookupServiceNextW", &ws2_WSALookupServiceNextW);
  rt.register_api_both("ws2_32.dll", "WSALookupServiceEnd",   &ws2_WSALookupServiceEnd);
  rt.register_api_both("ws2_32.dll", "WSASetServiceW",        &ws2_WSASetServiceW);
  reg("inet_pton",       nullptr,   &ws2_inet_pton);
  reg("inet_ntop",       nullptr,   &ws2_inet_ntop);
}

} // namespace urn::win32
