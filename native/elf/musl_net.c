#define __APPLE_USE_RFC_3542 1
#include "ohos_internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

/* --------------------------------------------------------------------------
 * macOS ARM64 Linux/musl BSD Socket & NetDB 兼容层
 * 精准处理：AF_INET6 (10 vs 30), sockaddr (无 sa_len vs 有 sa_len),
 * SOCK_NONBLOCK/CLOEXEC, SOL_SOCKET (1 vs 0xffff), SO_*, MSG_*,
 * struct addrinfo (musl ai_addr@24 / ai_canonname@32 vs Darwin 互换)
 * -------------------------------------------------------------------------- */

#define L_AF_UNIX 1
#define L_AF_INET 2
#define L_AF_INET6 10
#define L_SOCK_NONBLOCK 04000
#define L_SOCK_CLOEXEC 02000000
#define L_SOL_SOCKET 1
#define L_MSG_OOB 0x0001
#define L_MSG_PEEK 0x0002
#define L_MSG_DONTROUTE 0x0004
#define L_MSG_CTRUNC 0x0008
#define L_MSG_TRUNC 0x0020
#define L_MSG_DONTWAIT 0x0040
#define L_MSG_EOR 0x0080
#define L_MSG_WAITALL 0x0100
#define L_MSG_NOSIGNAL 0x4000
#define L_MSG_WAITFORONE 0x10000

static int af_l2d(int af) {
  if (af == L_AF_INET6) return AF_INET6;
  return af;
}
static int af_d2l(int af) {
  if (af == AF_INET6) return L_AF_INET6;
  return af;
}

static int msg_flags_l2d(int f) {
  int d = 0;
  if (f & L_MSG_OOB) d |= MSG_OOB;
  if (f & L_MSG_PEEK) d |= MSG_PEEK;
  if (f & L_MSG_DONTROUTE) d |= MSG_DONTROUTE;
  if (f & L_MSG_DONTWAIT) d |= MSG_DONTWAIT;
  if (f & L_MSG_EOR) d |= MSG_EOR;
  if (f & L_MSG_WAITALL) d |= MSG_WAITALL;
  return d;
}

static int msg_flags_d2l(int f) {
  int l = 0;
  if (f & MSG_OOB) l |= L_MSG_OOB;
  if (f & MSG_PEEK) l |= L_MSG_PEEK;
  if (f & MSG_DONTROUTE) l |= L_MSG_DONTROUTE;
  if (f & MSG_CTRUNC) l |= L_MSG_CTRUNC;
  if (f & MSG_TRUNC) l |= L_MSG_TRUNC;
  if (f & MSG_DONTWAIT) l |= L_MSG_DONTWAIT;
  if (f & MSG_EOR) l |= L_MSG_EOR;
  if (f & MSG_WAITALL) l |= L_MSG_WAITALL;
  return l;
}

typedef struct {
  uint16_t sa_family;
  char sa_data[14];
} LinuxSockaddr;

static socklen_t sockaddr_l2d(const void *src, socklen_t slen, struct sockaddr_storage *dst) {
  if (!src || slen < 2) return 0;
  memset(dst, 0, sizeof *dst);
  uint16_t fam = 0;
  memcpy(&fam, src, 2);
  if (fam == L_AF_INET && slen >= 16) {
    struct sockaddr_in *in = (struct sockaddr_in *)dst;
    in->sin_len = sizeof *in;
    in->sin_family = AF_INET;
    memcpy(&in->sin_port, (const char *)src + 2, 14);
    return sizeof *in;
  }
  if (fam == L_AF_INET6 && slen >= 28) {
    struct sockaddr_in6 *in6 = (struct sockaddr_in6 *)dst;
    in6->sin6_len = sizeof *in6;
    in6->sin6_family = AF_INET6;
    memcpy(&in6->sin6_port, (const char *)src + 2, 26);
    return sizeof *in6;
  }
  if (fam == L_AF_UNIX && slen > 2) {
    struct sockaddr_un *un = (struct sockaddr_un *)dst;
    size_t plen = (size_t)(slen - 2);
    if (plen >= sizeof un->sun_path) plen = sizeof un->sun_path - 1;
    un->sun_family = AF_UNIX;
    memcpy(un->sun_path, (const char *)src + 2, plen);
    un->sun_path[plen] = '\0';
    un->sun_len = (uint8_t)(offsetof(struct sockaddr_un, sun_path) + plen + 1);
    return un->sun_len;
  }
  size_t cp = slen < sizeof *dst ? (size_t)slen : sizeof *dst;
  memcpy(dst, src, cp);
  dst->ss_len = (uint8_t)cp;
  dst->ss_family = (sa_family_t)af_l2d(fam);
  return (socklen_t)cp;
}

static socklen_t sockaddr_d2l(const struct sockaddr *src, socklen_t slen, void *dst, socklen_t *dlen_inout) {
  if (!src || !dst || !dlen_inout) return 0;
  uint8_t tmp[128];
  memset(tmp, 0, sizeof tmp);
  socklen_t actual = 0;
  if (src->sa_family == AF_INET) {
    uint16_t fam = L_AF_INET;
    memcpy(tmp, &fam, 2);
    memcpy(tmp + 2, &((const struct sockaddr_in *)src)->sin_port, 14);
    actual = 16;
  } else if (src->sa_family == AF_INET6) {
    uint16_t fam = L_AF_INET6;
    memcpy(tmp, &fam, 2);
    memcpy(tmp + 2, &((const struct sockaddr_in6 *)src)->sin6_port, 26);
    actual = 28;
  } else if (src->sa_family == AF_UNIX) {
    uint16_t fam = L_AF_UNIX;
    const struct sockaddr_un *un = (const struct sockaddr_un *)src;
    size_t plen = strnlen(un->sun_path, sizeof un->sun_path);
    if (plen > 107) plen = 107;
    memcpy(tmp, &fam, 2);
    memcpy(tmp + 2, un->sun_path, plen + 1);
    actual = (socklen_t)(2 + plen + 1);
  } else {
    uint16_t fam = (uint16_t)af_d2l(src->sa_family);
    actual = slen < sizeof tmp ? slen : (socklen_t)sizeof tmp;
    if (actual >= 2) {
      memcpy(tmp, &fam, 2);
      memcpy(tmp + 2, (const char *)src + 2, actual - 2);
    }
  }
  socklen_t cp = *dlen_inout < actual ? *dlen_inout : actual;
  if (cp > 0) memcpy(dst, tmp, cp);
  *dlen_inout = actual;
  return actual;
}

static int apply_sock_flags(int fd, int ltype) {
  int one = 1;
  (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
  if ((ltype & L_SOCK_NONBLOCK) && fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) < 0) return -1;
  if ((ltype & L_SOCK_CLOEXEC) && fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) return -1;
  return 0;
}

static int s_socket(int domain, int type, int proto) {
  int btype = type & 0xf;
  /* macOS XNU 不支持 AF_UNIX + SOCK_SEQPACKET(5)，降级为 SOCK_STREAM 保留半关闭 shutdown() 语义 */
  if (domain == L_AF_UNIX && btype == 5) btype = SOCK_STREAM;
  int fd = socket(af_l2d(domain), btype, proto);
  if (fd < 0) {
    ohos_set_errno(errno);
    return -1;
  }
  if (apply_sock_flags(fd, type) != 0) {
    int e = errno;
    close(fd);
    ohos_set_errno(e);
    return -1;
  }
  return fd;
}

static int s_socketpair(int domain, int type, int proto, int sv[2]) {
  int btype = type & 0xf;
  /* 根治微信 libxwebcore.so NWebRenderMain socketpair(AF_UNIX, SOCK_SEQPACKET) + shutdown(SHUT_RD/WR) */
  if (domain == L_AF_UNIX && btype == 5) btype = SOCK_STREAM;
  int r = socketpair(af_l2d(domain), btype, proto, sv);
  if (r < 0) {
    ohos_set_errno(errno);
    return -1;
  }
  if (apply_sock_flags(sv[0], type) || apply_sock_flags(sv[1], type)) {
    int e = errno;
    close(sv[0]);
    close(sv[1]);
    ohos_set_errno(e);
    return -1;
  }
  return 0;
}

static int net_trace_on(void) {
  static int cached = -1;
  if (cached < 0) {
    const char *e = getenv("HAPSIM_NET_TRACE");
    cached = (e && e[0] == '1') ? 1 : 0;
  }
  return cached;
}

static int s_connect(int fd, const void *addr, socklen_t len) {
  struct sockaddr_storage ss;
  socklen_t dl = sockaddr_l2d(addr, len, &ss);
  int r = connect(fd, (const struct sockaddr *)&ss, dl);
  int e = r < 0 ? errno : 0;
  if (r < 0) ohos_set_errno(e);
  if (net_trace_on() && (ss.ss_family == AF_INET || ss.ss_family == AF_INET6)) {
    char ip[INET6_ADDRSTRLEN] = "";
    uint16_t port = 0;
    if (ss.ss_family == AF_INET) {
      const struct sockaddr_in *sin = (const struct sockaddr_in *)&ss;
      inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof ip);
      port = ntohs(sin->sin_port);
    } else {
      const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)&ss;
      inet_ntop(AF_INET6, &sin6->sin6_addr, ip, sizeof ip);
      port = ntohs(sin6->sin6_port);
    }
    fprintf(stderr, "[hapsim-net] connect(fd=%d %s:%u) -> r=%d errno=%d\n", fd, ip, (unsigned)port, r, e);
  }
  return r;
}

static int s_bind(int fd, const void *addr, socklen_t len) {
  struct sockaddr_storage ss;
  socklen_t dl = sockaddr_l2d(addr, len, &ss);
  int r = bind(fd, (const struct sockaddr *)&ss, dl);
  if (r < 0) ohos_set_errno(errno);
  return r;
}

static int s_listen(int fd, int backlog) {
  int r = listen(fd, backlog);
  if (r < 0) ohos_set_errno(errno);
  return r;
}

static int s_accept4(int fd, void *addr, socklen_t *len, int flags) {
  struct sockaddr_storage ss;
  socklen_t sl = sizeof ss;
  int r = accept(fd, addr ? (struct sockaddr *)&ss : NULL, addr ? &sl : NULL);
  if (r < 0) {
    ohos_set_errno(errno);
    return -1;
  }
  apply_sock_flags(r, flags);
  if (addr && len) sockaddr_d2l((const struct sockaddr *)&ss, sl, addr, len);
  return r;
}
static int s_accept(int fd, void *addr, socklen_t *len) { return s_accept4(fd, addr, len, 0); }

static ssize_t s_send(int fd, const void *buf, size_t n, int flags) {
  ssize_t r = send(fd, buf, n, msg_flags_l2d(flags));
  if (r < 0) ohos_set_errno(errno);
  return r;
}

static ssize_t s_sendto(int fd, const void *buf, size_t n, int flags, const void *addr, socklen_t alen) {
  struct sockaddr_storage ss;
  socklen_t dl = addr ? sockaddr_l2d(addr, alen, &ss) : 0;
  ssize_t r = sendto(fd, buf, n, msg_flags_l2d(flags), addr ? (const struct sockaddr *)&ss : NULL, dl);
  if (r < 0) ohos_set_errno(errno);
  return r;
}

static ssize_t s_sendto_chk(int fd, const void *buf, size_t n, size_t buflen, int flags,
                            const void *addr, socklen_t alen) {
  (void)buflen;
  return s_sendto(fd, buf, n, flags, addr, alen);
}

static ssize_t s_recv(int fd, void *buf, size_t n, int flags) {
  ssize_t r = recv(fd, buf, n, msg_flags_l2d(flags));
  if (r < 0) ohos_set_errno(errno);
  return r;
}

static ssize_t s_recv_chk(int fd, void *buf, size_t n, size_t buflen, int flags) {
  (void)buflen;
  return s_recv(fd, buf, n, flags);
}

static ssize_t s_recvfrom(int fd, void *buf, size_t n, int flags, void *addr, socklen_t *alen) {
  struct sockaddr_storage ss;
  socklen_t sl = sizeof ss;
  ssize_t r = recvfrom(fd, buf, n, msg_flags_l2d(flags), addr ? (struct sockaddr *)&ss : NULL, addr ? &sl : NULL);
  if (r < 0) {
    ohos_set_errno(errno);
    return -1;
  }
  if (addr && alen) sockaddr_d2l((const struct sockaddr *)&ss, sl, addr, alen);
  return r;
}

static ssize_t s_recvfrom_chk(int fd, void *buf, size_t n, size_t buflen, int flags,
                              void *addr, socklen_t *alen) {
  (void)buflen;
  return s_recvfrom(fd, buf, n, flags, addr, alen);
}

static const char *s_hstrerror(int err) { return hstrerror(err); }

static int s_shutdown(int fd, int how) {
  int r = shutdown(fd, how);
  if (r < 0) ohos_set_errno(errno);
  return r;
}

static int s_getsockname(int fd, void *addr, socklen_t *len) {
  struct sockaddr_storage ss;
  socklen_t sl = sizeof ss;
  int r = getsockname(fd, (struct sockaddr *)&ss, &sl);
  if (r < 0) {
    ohos_set_errno(errno);
    return -1;
  }
  if (addr && len) sockaddr_d2l((const struct sockaddr *)&ss, sl, addr, len);
  return 0;
}

static int s_getpeername(int fd, void *addr, socklen_t *len) {
  struct sockaddr_storage ss;
  socklen_t sl = sizeof ss;
  int r = getpeername(fd, (struct sockaddr *)&ss, &sl);
  if (r < 0) {
    ohos_set_errno(errno);
    return -1;
  }
  if (addr && len) sockaddr_d2l((const struct sockaddr *)&ss, sl, addr, len);
  return 0;
}

static int map_sockopt(int llevel, int lopt, int *dlevel, int *dopt) {
  if (llevel == L_SOL_SOCKET) {
    *dlevel = SOL_SOCKET;
    switch (lopt) {
      case 1: *dopt = SO_DEBUG; return 1;
      case 2: *dopt = SO_REUSEADDR; return 1;
      case 3: *dopt = SO_TYPE; return 1;
      case 4: *dopt = SO_ERROR; return 1;
      case 5: *dopt = SO_DONTROUTE; return 1;
      case 6: *dopt = SO_BROADCAST; return 1;
      case 7: *dopt = SO_SNDBUF; return 1;
      case 8: *dopt = SO_RCVBUF; return 1;
      case 9: *dopt = SO_KEEPALIVE; return 1;
      case 10: *dopt = SO_OOBINLINE; return 1;
      case 13: *dopt = SO_LINGER; return 1;
      case 15: *dopt = SO_REUSEPORT; return 1;
      case 18: *dopt = SO_RCVLOWAT; return 1;
      case 19: *dopt = SO_SNDLOWAT; return 1;
      case 20: case 66: *dopt = SO_RCVTIMEO; return 1;
      case 21: case 67: *dopt = SO_SNDTIMEO; return 1;
      case 29: case 63: *dopt = SO_TIMESTAMP; return 1;
      case 30: *dopt = SO_ACCEPTCONN; return 1;
      default: return 0;
    }
  }
  if (llevel == IPPROTO_TCP) {
    *dlevel = IPPROTO_TCP;
    switch (lopt) {
      case 1: *dopt = TCP_NODELAY; return 1;
      case 2: *dopt = TCP_MAXSEG; return 1;
      case 3: *dopt = TCP_NOPUSH; return 1;
      case 4: *dopt = TCP_KEEPALIVE; return 1;
      case 5: *dopt = TCP_KEEPINTVL; return 1;
      case 6: *dopt = TCP_KEEPCNT; return 1;
      case 23: *dopt = TCP_FASTOPEN; return 1;
      default: return 0;
    }
  }
  if (llevel == IPPROTO_IP) {
    *dlevel = IPPROTO_IP;
    switch (lopt) {
      case 1: *dopt = IP_TOS; return 1;
      case 2: *dopt = IP_TTL; return 1;
      case 8: *dopt = IP_RECVPKTINFO; return 1;
      case 13: *dopt = IP_RECVTOS; return 1;
      case 33: *dopt = IP_MULTICAST_TTL; return 1;
      case 34: *dopt = IP_MULTICAST_LOOP; return 1;
      default: return 0;
    }
  }
  if (llevel == IPPROTO_IPV6) {
    *dlevel = IPPROTO_IPV6;
    switch (lopt) {
      case 16: *dopt = IPV6_UNICAST_HOPS; return 1;
      case 26: *dopt = IPV6_V6ONLY; return 1;
      case 49: *dopt = IPV6_RECVPKTINFO; return 1;
      case 66: *dopt = IPV6_RECVTCLASS; return 1;
      case 67: *dopt = IPV6_TCLASS; return 1;
      default: return 0;
    }
  }
  return 0;
}

static int s_setsockopt(int fd, int level, int optname, const void *optval, socklen_t optlen) {
  int dl = 0, dn = 0;
  if (!map_sockopt(level, optname, &dl, &dn)) {
    if (net_trace_on()) fprintf(stderr, "[hapsim-net] setsockopt(fd=%d lvl=%d opt=%d) IGNORED->0\n", fd, level, optname);
    return 0; /* 忽略非关键 Linux 专有选项 (SO_MARK/BINDTODEVICE/IP_RECVERR等) */
  }
  if (dl == SOL_SOCKET && (dn == SO_RCVTIMEO || dn == SO_SNDTIMEO) && optval && optlen >= 16) {
    int64_t ltv[2];
    memcpy(ltv, optval, 16);
    struct timeval dtv = {(time_t)ltv[0], (suseconds_t)ltv[1]};
    int r = setsockopt(fd, dl, dn, &dtv, sizeof dtv);
    if (r < 0) ohos_set_errno(errno);
    return r;
  }
  int r = setsockopt(fd, dl, dn, optval, optlen);
  if (r < 0) {
    int e = errno;
    if (net_trace_on()) fprintf(stderr, "[hapsim-net] setsockopt(fd=%d lvl=%d/%d opt=%d/%d) FAIL errno=%d\n", fd, level, dl, optname, dn, e);
    ohos_set_errno(e);
  }
  return r;
}

static int s_getsockopt(int fd, int level, int optname, void *optval, socklen_t *optlen) {
  /* Linux 专有可查询项：SO_DOMAIN(39) / SO_PROTOCOL(38) / TCP_INFO(11) */
  if (level == L_SOL_SOCKET && optname == 39 /* SO_DOMAIN */ && optval && optlen && *optlen >= 4) {
    struct sockaddr_storage ss;
    socklen_t sl = sizeof ss;
    if (getsockname(fd, (struct sockaddr *)&ss, &sl) != 0) { ohos_set_errno(errno); return -1; }
    int dom = af_d2l(ss.ss_family);
    memcpy(optval, &dom, 4);
    *optlen = 4;
    return 0;
  }
  if (level == L_SOL_SOCKET && optname == 38 /* SO_PROTOCOL */ && optval && optlen && *optlen >= 4) {
    int stype = 0;
    socklen_t sl = sizeof stype;
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &stype, &sl) != 0) { ohos_set_errno(errno); return -1; }
    int proto = (stype == SOCK_DGRAM) ? IPPROTO_UDP : IPPROTO_TCP;
    memcpy(optval, &proto, 4);
    *optlen = 4;
    return 0;
  }
  if (level == IPPROTO_TCP && optname == 11 /* TCP_INFO */ && optval && optlen) {
    memset(optval, 0, *optlen);
    if (*optlen >= 1) ((uint8_t *)optval)[0] = 1; /* TCP_ESTABLISHED */
    return 0;
  }
  int dl = 0, dn = 0;
  if (!map_sockopt(level, optname, &dl, &dn)) {
    ohos_set_errno(ENOPROTOOPT);
    return -1;
  }
  if (dl == SOL_SOCKET && (dn == SO_RCVTIMEO || dn == SO_SNDTIMEO) && optval && optlen && *optlen >= 16) {
    struct timeval dtv = {0, 0};
    socklen_t hl = sizeof dtv;
    int r = getsockopt(fd, dl, dn, &dtv, &hl);
    if (r < 0) { ohos_set_errno(errno); return -1; }
    int64_t ltv[2] = {(int64_t)dtv.tv_sec, (int64_t)dtv.tv_usec};
    memcpy(optval, ltv, 16);
    *optlen = 16;
    return 0;
  }
  int r = getsockopt(fd, dl, dn, optval, optlen);
  if (r < 0) {
    ohos_set_errno(errno);
    return -1;
  }
  if (dl == SOL_SOCKET && dn == SO_ERROR && optval && optlen && *optlen >= 4) {
    int he = 0;
    memcpy(&he, optval, 4);
    int le = ohos_errno_to_linux(he);
    memcpy(optval, &le, 4);
    if (net_trace_on()) fprintf(stderr, "[hapsim-net] getsockopt(fd=%d SO_ERROR) -> host=%d linux=%d\n", fd, he, le);
  }
  return 0;
}

/* --------------------------------------------------------------------------
 * sendmsg / recvmsg / sendmmsg / recvmmsg（精准 56B musl msghdr <-> 48B Darwin msghdr）
 * -------------------------------------------------------------------------- */
typedef struct {
  void *msg_name;
  socklen_t msg_namelen;
  struct iovec *msg_iov;
  int msg_iovlen;
  int __pad1;
  void *msg_control;
  socklen_t msg_controllen;
  int __pad2;
  int msg_flags;
} LinuxMsghdr;
_Static_assert(sizeof(LinuxMsghdr) == 56 && offsetof(LinuxMsghdr, msg_control) == 32 &&
                   offsetof(LinuxMsghdr, msg_controllen) == 40 && offsetof(LinuxMsghdr, msg_flags) == 48,
               "musl ARM64 struct msghdr layout");

typedef struct {
  socklen_t cmsg_len;
  int __pad1;
  int cmsg_level;
  int cmsg_type;
} LinuxCmsghdr;
_Static_assert(sizeof(LinuxCmsghdr) == 16, "musl ARM64 struct cmsghdr layout");

typedef struct {
  LinuxMsghdr msg_hdr;
  unsigned int msg_len;
} LinuxMmsghdr;
_Static_assert(sizeof(LinuxMmsghdr) == 64, "musl ARM64 struct mmsghdr layout");

static size_t l_cmsg_align(size_t n) { return (n + 7u) & ~(size_t)7u; }

static int cmsg_type_l2d(int ll, int lt, int *dl, int *dt) {
  if (ll == L_SOL_SOCKET) {
    *dl = SOL_SOCKET;
    if (lt == 1) { *dt = SCM_RIGHTS; return 1; }
    if (lt == 29 || lt == 63) { *dt = SCM_TIMESTAMP; return 1; }
    return 0;
  }
  if (ll == IPPROTO_IP) {
    *dl = IPPROTO_IP;
    if (lt == 8) { *dt = IP_PKTINFO; return 1; }
    if (lt == 1) { *dt = IP_TOS; return 1; }
    if (lt == 2) { *dt = IP_TTL; return 1; }
    return 0;
  }
  if (ll == IPPROTO_IPV6) {
    *dl = IPPROTO_IPV6;
    if (lt == 50) { *dt = IPV6_PKTINFO; return 1; }
    if (lt == 67) { *dt = IPV6_TCLASS; return 1; }
    if (lt == 52) { *dt = IPV6_HOPLIMIT; return 1; }
    return 0;
  }
  return 0;
}

static int cmsg_type_d2l(int dl, int dt, int *ll, int *lt) {
  if (dl == SOL_SOCKET) {
    *ll = L_SOL_SOCKET;
    if (dt == SCM_RIGHTS) { *lt = 1; return 1; }
    if (dt == SCM_TIMESTAMP) { *lt = 29; return 1; }
    return 0;
  }
  if (dl == IPPROTO_IP) {
    *ll = IPPROTO_IP;
    if (dt == IP_PKTINFO || dt == IP_RECVPKTINFO) { *lt = 8; return 1; }
    if (dt == IP_TOS || dt == IP_RECVTOS) { *lt = 1; return 1; }
    if (dt == IP_TTL) { *lt = 2; return 1; }
    return 0;
  }
  if (dl == IPPROTO_IPV6) {
    *ll = IPPROTO_IPV6;
    if (dt == IPV6_PKTINFO) { *lt = 50; return 1; }
    if (dt == IPV6_TCLASS) { *lt = 67; return 1; }
    if (dt == IPV6_HOPLIMIT) { *lt = 52; return 1; }
    return 0;
  }
  return 0;
}

static ssize_t s_sendmsg(int fd, const LinuxMsghdr *lmsg, int flags) {
  if (!lmsg) { ohos_set_errno(EFAULT); return -1; }
  struct msghdr dm;
  memset(&dm, 0, sizeof dm);
  struct sockaddr_storage ss;
  if (lmsg->msg_name && lmsg->msg_namelen >= 2) {
    dm.msg_namelen = sockaddr_l2d(lmsg->msg_name, lmsg->msg_namelen, &ss);
    dm.msg_name = &ss;
  }
  dm.msg_iov = lmsg->msg_iov;
  dm.msg_iovlen = lmsg->msg_iovlen;

  uint8_t ctrl_buf[1024];
  if (lmsg->msg_control && lmsg->msg_controllen >= sizeof(LinuxCmsghdr)) {
    size_t lpos = 0, dpos = 0;
    const uint8_t *lc = (const uint8_t *)lmsg->msg_control;
    while (lpos + sizeof(LinuxCmsghdr) <= lmsg->msg_controllen) {
      const LinuxCmsghdr *lh = (const LinuxCmsghdr *)(lc + lpos);
      if (lh->cmsg_len < sizeof(LinuxCmsghdr) || lpos + lh->cmsg_len > lmsg->msg_controllen) break;
      size_t payload = lh->cmsg_len - sizeof(LinuxCmsghdr);
      int dl = 0, dt = 0;
      if (cmsg_type_l2d(lh->cmsg_level, lh->cmsg_type, &dl, &dt)) {
        size_t space = CMSG_SPACE((unsigned int)payload);
        if (dpos + space <= sizeof ctrl_buf) {
          struct cmsghdr *dh = (struct cmsghdr *)(ctrl_buf + dpos);
          memset(dh, 0, space);
          dh->cmsg_len = (socklen_t)CMSG_LEN((unsigned int)payload);
          dh->cmsg_level = dl;
          dh->cmsg_type = dt;
          if (payload > 0) memcpy(CMSG_DATA(dh), lc + lpos + sizeof(LinuxCmsghdr), payload);
          dpos += space;
        }
      }
      lpos += l_cmsg_align(lh->cmsg_len);
    }
    if (dpos > 0) {
      dm.msg_control = ctrl_buf;
      dm.msg_controllen = (socklen_t)dpos;
    }
  }

  ssize_t r = sendmsg(fd, &dm, msg_flags_l2d(flags));
  if (r < 0) {
    int e = errno;
    if (net_trace_on() && e != EAGAIN && e != EWOULDBLOCK) {
      fprintf(stderr, "[hapsim-net] sendmsg(fd=%d) FAIL errno=%d\n", fd, e);
    }
    ohos_set_errno(e);
  }
  return r;
}

static ssize_t s_recvmsg(int fd, LinuxMsghdr *lmsg, int flags) {
  if (!lmsg) { ohos_set_errno(EFAULT); return -1; }
  struct msghdr dm;
  memset(&dm, 0, sizeof dm);
  struct sockaddr_storage ss;
  if (lmsg->msg_name && lmsg->msg_namelen > 0) {
    dm.msg_name = &ss;
    dm.msg_namelen = sizeof ss;
  }
  dm.msg_iov = lmsg->msg_iov;
  dm.msg_iovlen = lmsg->msg_iovlen;

  uint8_t ctrl_buf[1024];
  if (lmsg->msg_control && lmsg->msg_controllen > 0) {
    dm.msg_control = ctrl_buf;
    dm.msg_controllen = sizeof ctrl_buf;
  }

  ssize_t r = recvmsg(fd, &dm, msg_flags_l2d(flags));
  if (r < 0) {
    ohos_set_errno(errno);
    return -1;
  }
  if (lmsg->msg_name && dm.msg_namelen > 0) {
    socklen_t inout = lmsg->msg_namelen;
    sockaddr_d2l((const struct sockaddr *)&ss, dm.msg_namelen, lmsg->msg_name, &inout);
    lmsg->msg_namelen = inout;
  } else if (!lmsg->msg_name) {
    lmsg->msg_namelen = 0;
  }
  lmsg->msg_flags = msg_flags_d2l(dm.msg_flags);

  if (lmsg->msg_control && lmsg->msg_controllen > 0) {
    size_t lpos = 0;
    uint8_t *lout = (uint8_t *)lmsg->msg_control;
    for (struct cmsghdr *dh = CMSG_FIRSTHDR(&dm); dh != NULL; dh = CMSG_NXTHDR(&dm, dh)) {
      int ll = 0, lt = 0;
      if (!cmsg_type_d2l(dh->cmsg_level, dh->cmsg_type, &ll, &lt)) continue;
      size_t hdr_off = (size_t)(CMSG_DATA(dh) - (unsigned char *)dh);
      size_t payload = (dh->cmsg_len > hdr_off) ? (size_t)(dh->cmsg_len - hdr_off) : 0;
      size_t lneed = l_cmsg_align(sizeof(LinuxCmsghdr) + payload);
      if (lpos + lneed > lmsg->msg_controllen) {
        lmsg->msg_flags |= L_MSG_CTRUNC;
        break;
      }
      LinuxCmsghdr *lh = (LinuxCmsghdr *)(lout + lpos);
      memset(lh, 0, lneed);
      lh->cmsg_len = (socklen_t)(sizeof(LinuxCmsghdr) + payload);
      lh->cmsg_level = ll;
      lh->cmsg_type = lt;
      if (payload > 0) memcpy(lout + lpos + sizeof(LinuxCmsghdr), CMSG_DATA(dh), payload);
      lpos += lneed;
    }
    lmsg->msg_controllen = (socklen_t)lpos;
  }
  return r;
}

static int s_sendmmsg(int fd, LinuxMmsghdr *vec, unsigned int vlen, unsigned int flags) {
  unsigned int sent = 0;
  for (unsigned int i = 0; i < vlen; i++) {
    ssize_t n = s_sendmsg(fd, &vec[i].msg_hdr, (int)flags);
    if (n < 0) return sent > 0 ? (int)sent : -1;
    vec[i].msg_len = (unsigned int)n;
    sent++;
  }
  return (int)sent;
}

static int s_recvmmsg(int fd, LinuxMmsghdr *vec, unsigned int vlen, unsigned int flags, struct timespec *timeout) {
  (void)timeout;
  unsigned int got = 0;
  int cur_flags = (int)flags;
  for (unsigned int i = 0; i < vlen; i++) {
    ssize_t n = s_recvmsg(fd, &vec[i].msg_hdr, cur_flags);
    if (n < 0) return got > 0 ? (int)got : -1;
    vec[i].msg_len = (unsigned int)n;
    got++;
    if (flags & L_MSG_WAITFORONE) cur_flags |= L_MSG_DONTWAIT;
  }
  return (int)got;
}

/* musl ARM64 struct addrinfo (ai_addr 在 offset 24, ai_canonname 在 offset 32) */
typedef struct LinuxAddrinfo {
  int ai_flags;
  int ai_family;
  int ai_socktype;
  int ai_protocol;
  socklen_t ai_addrlen;
  uint32_t _pad;
  void *ai_addr;
  char *ai_canonname;
  struct LinuxAddrinfo *ai_next;
} LinuxAddrinfo;
_Static_assert(sizeof(LinuxAddrinfo) == 48 && offsetof(LinuxAddrinfo, ai_addr) == 24 &&
                   offsetof(LinuxAddrinfo, ai_canonname) == 32,
               "musl ARM64 struct addrinfo layout");

static int eai_d2l(int e) {
  switch (e) {
    case 0: return 0;
    case EAI_BADFLAGS: return -1;
    case EAI_NONAME: return -2;
    case EAI_AGAIN: return -3;
    case EAI_FAIL: return -4;
    case EAI_FAMILY: return -6;
    case EAI_SOCKTYPE: return -7;
    case EAI_SERVICE: return -8;
    case EAI_MEMORY: return -10;
    case EAI_SYSTEM: return -11;
    case EAI_OVERFLOW: return -12;
    default: return -2;
  }
}

int ohos_net_getaddrinfo(const char *node, const char *service, const void *lhints_v, void **res_out) {
  if (!res_out) return -1;
  *res_out = NULL;
  const LinuxAddrinfo *lh = (const LinuxAddrinfo *)lhints_v;
  struct addrinfo hh;
  memset(&hh, 0, sizeof hh);
  if (lh) {
    hh.ai_family = af_l2d(lh->ai_family);
    hh.ai_socktype = lh->ai_socktype;
    hh.ai_protocol = lh->ai_protocol;
    if (lh->ai_flags & 0x0001) hh.ai_flags |= AI_PASSIVE;
    if (lh->ai_flags & 0x0002) hh.ai_flags |= AI_CANONNAME;
    if (lh->ai_flags & 0x0004) hh.ai_flags |= AI_NUMERICHOST;
    if (lh->ai_flags & 0x0008) hh.ai_flags |= AI_V4MAPPED;
    if (lh->ai_flags & 0x0010) hh.ai_flags |= AI_ALL;
    if (lh->ai_flags & 0x0020) hh.ai_flags |= AI_ADDRCONFIG;
    if (lh->ai_flags & 0x0400) hh.ai_flags |= AI_NUMERICSERV;
  }
  struct addrinfo *hres = NULL;
  int r = getaddrinfo(node, service, lh ? &hh : NULL, &hres);
  if (r != 0) return eai_d2l(r);

  LinuxAddrinfo *head = NULL, **tail = &head;
  for (struct addrinfo *p = hres; p; p = p->ai_next) {
    LinuxAddrinfo *n = calloc(1, sizeof *n + 128);
    if (!n) continue;
    n->ai_flags = lh ? lh->ai_flags : 0;
    n->ai_family = af_d2l(p->ai_family);
    n->ai_socktype = p->ai_socktype;
    n->ai_protocol = p->ai_protocol;
    n->ai_addr = (char *)(n + 1);
    socklen_t cap = 128;
    n->ai_addrlen = p->ai_addr ? sockaddr_d2l(p->ai_addr, p->ai_addrlen, n->ai_addr, &cap) : 0;
    n->ai_canonname = p->ai_canonname ? strdup(p->ai_canonname) : NULL;
    *tail = n;
    tail = &n->ai_next;
  }
  freeaddrinfo(hres);
  *res_out = head;
  return 0;
}

void ohos_net_freeaddrinfo(void *res_v) {
  LinuxAddrinfo *p = (LinuxAddrinfo *)res_v;
  while (p) {
    LinuxAddrinfo *nx = p->ai_next;
    free(p->ai_canonname);
    free(p);
    p = nx;
  }
}

static const char *s_gai_strerror(int e) {
  if (e == 0) return "Success";
  if (e == -2) return "Name does not resolve";
  if (e == -3) return "Try again";
  if (e == -10) return "Out of memory";
  return "DNS resolution error";
}

static int s_getnameinfo(const void *sa, socklen_t salen, char *host, socklen_t hlen,
                         char *serv, socklen_t slen, int flags) {
  struct sockaddr_storage ss;
  socklen_t dl = sockaddr_l2d(sa, salen, &ss);
  int df = 0;
  if (flags & 1) df |= NI_NUMERICHOST;
  if (flags & 2) df |= NI_NUMERICSERV;
  if (flags & 4) df |= NI_NOFQDN;
  if (flags & 8) df |= NI_NAMEREQD;
  if (flags & 16) df |= NI_DGRAM;
  return eai_d2l(getnameinfo((const struct sockaddr *)&ss, dl, host, hlen, serv, slen, df));
}

static const char *s_inet_ntop(int af, const void *src, char *dst, socklen_t size) {
  const char *r = inet_ntop(af_l2d(af), src, dst, size);
  if (!r) ohos_set_errno(errno);
  return r;
}

static int s_inet_pton(int af, const char *src, void *dst) {
  int r = inet_pton(af_l2d(af), src, dst);
  if (r < 0) ohos_set_errno(errno);
  return r;
}

static uint16_t s_htons(uint16_t v) { return htons(v); }
static uint16_t s_ntohs(uint16_t v) { return ntohs(v); }
static uint32_t s_htonl(uint32_t v) { return htonl(v); }
static uint32_t s_ntohl(uint32_t v) { return ntohl(v); }

static short poll_ev_l2d(short e) {
  short d = (short)(e & (POLLIN | POLLPRI | POLLOUT | POLLRDNORM | POLLRDBAND | POLLWRBAND));
  if (e & 0x0100) d |= POLLOUT; /* Linux POLLWRNORM */
  if (e & 0x2000) d |= POLLIN;  /* Linux POLLRDHUP -> 监听读事件 */
  return d;
}

static short poll_rev_d2l(short r, short req) {
  short l = (short)(r & (POLLIN | POLLPRI | POLLOUT | POLLERR | POLLHUP | POLLNVAL | POLLRDNORM));
  if ((r & POLLOUT) && (req & 0x0100)) l |= 0x0100;
  if ((r & POLLHUP) && (req & 0x2000)) l |= 0x2000;
  return l;
}

static int s_poll(struct pollfd *fds, nfds_t nfds, int timeout) {
  struct pollfd stackbuf[64];
  struct pollfd *dfds = nfds <= 64 ? stackbuf : malloc(nfds * sizeof *dfds);
  if (!dfds) { ohos_set_errno(ENOMEM); return -1; }
  for (nfds_t i = 0; i < nfds; i++) {
    dfds[i].fd = fds[i].fd;
    dfds[i].events = poll_ev_l2d(fds[i].events);
    dfds[i].revents = 0;
  }
  int r = poll(dfds, nfds, timeout);
  if (r < 0) {
    ohos_set_errno(errno);
  } else {
    for (nfds_t i = 0; i < nfds; i++) {
      fds[i].revents = poll_rev_d2l(dfds[i].revents, fds[i].events);
    }
  }
  if (dfds != stackbuf) free(dfds);
  return r;
}

static int s_ppoll(struct pollfd *fds, nfds_t nfds, const struct timespec *tmo, const void *sigmask) {
  (void)sigmask;
  int ms = -1;
  if (tmo) {
    int64_t v = (int64_t)tmo->tv_sec * 1000 + (tmo->tv_nsec + 999999) / 1000000;
    ms = v > INT32_MAX ? INT32_MAX : (v < 0 ? 0 : (int)v);
  }
  return s_poll(fds, nfds, ms);
}

static ssize_t s_send_chk(int fd, const void *buf, size_t n, size_t buflen, int flags) {
  (void)buflen;
  return s_send(fd, buf, n, flags);
}
static const struct in6_addr g_ohos_in6addr_any = IN6ADDR_ANY_INIT;
static const struct in6_addr g_ohos_in6addr_loopback = IN6ADDR_LOOPBACK_INIT;

static int s_poll_chk(struct pollfd *fds, nfds_t nfds, int timeout, size_t fdslen) {
  (void)fdslen;
  return s_poll(fds, nfds, timeout);
}

static int s_ppoll_chk(struct pollfd *fds, nfds_t nfds, const struct timespec *tmo, const void *sigmask, size_t fdslen) {
  (void)fdslen;
  return s_ppoll(fds, nfds, tmo, sigmask);
}

static int s_select(int nfds, fd_set *rfds, fd_set *wfds, fd_set *efds, int64_t *ltv) {
  struct timeval dtv, *ptv = NULL;
  if (ltv) {
    dtv.tv_sec = (time_t)ltv[0];
    dtv.tv_usec = (suseconds_t)ltv[1];
    ptv = &dtv;
  }
  int r = select(nfds, rfds, wfds, efds, ptv);
  if (r < 0) ohos_set_errno(errno);
  else if (ltv) {
    ltv[0] = (int64_t)dtv.tv_sec;
    ltv[1] = (int64_t)dtv.tv_usec;
  }
  return r;
}

static int s_pselect(int nfds, fd_set *rfds, fd_set *wfds, fd_set *efds, const struct timespec *ts, const void *sig) {
  (void)sig;
  int64_t ltv[2];
  int64_t *p = NULL;
  if (ts) {
    ltv[0] = (int64_t)ts->tv_sec;
    ltv[1] = (int64_t)(ts->tv_nsec / 1000);
    p = ltv;
  }
  return s_select(nfds, rfds, wfds, efds, p);
}

/* getifaddrs / freeifaddrs（转换 sockaddr 格式） */
typedef struct LinuxIfaddrs {
  struct LinuxIfaddrs *ifa_next;
  char *ifa_name;
  unsigned int ifa_flags;
  void *ifa_addr;
  void *ifa_netmask;
  void *ifa_broadaddr;
  void *ifa_data;
} LinuxIfaddrs;

static void *clone_sa_d2l(const struct sockaddr *sa) {
  if (!sa) return NULL;
  void *buf = calloc(1, 128);
  if (!buf) return NULL;
  socklen_t cap = 128;
  sockaddr_d2l(sa, sa->sa_len, buf, &cap);
  return buf;
}

static int s_getifaddrs(LinuxIfaddrs **ifap) {
  if (!ifap) return -1;
  *ifap = NULL;
  struct ifaddrs *hlist = NULL;
  if (getifaddrs(&hlist) != 0) {
    ohos_set_errno(errno);
    return -1;
  }
  LinuxIfaddrs *head = NULL, **tail = &head;
  for (struct ifaddrs *p = hlist; p; p = p->ifa_next) {
    if (!p->ifa_addr || (p->ifa_addr->sa_family != AF_INET && p->ifa_addr->sa_family != AF_INET6)) continue;
    LinuxIfaddrs *n = calloc(1, sizeof *n);
    if (!n) continue;
    n->ifa_name = p->ifa_name ? strdup(p->ifa_name) : strdup("wlan0");
    n->ifa_flags = p->ifa_flags;
    n->ifa_addr = clone_sa_d2l(p->ifa_addr);
    n->ifa_netmask = clone_sa_d2l(p->ifa_netmask);
    n->ifa_broadaddr = clone_sa_d2l(p->ifa_broadaddr);
    *tail = n;
    tail = &n->ifa_next;
  }
  freeifaddrs(hlist);
  *ifap = head;
  return 0;
}

static void s_freeifaddrs(LinuxIfaddrs *p) {
  while (p) {
    LinuxIfaddrs *nx = p->ifa_next;
    free(p->ifa_name);
    free(p->ifa_addr);
    free(p->ifa_netmask);
    free(p->ifa_broadaddr);
    free(p);
    p = nx;
  }
}

static int *s_h_errno_location(void) { return &h_errno; }

static struct hostent *s_gethostbyname(const char *name) {
  struct hostent *he = gethostbyname(name);
  if (he) he->h_addrtype = af_d2l(he->h_addrtype);
  return he;
}
static struct hostent *s_gethostbyaddr(const void *addr, socklen_t len, int type) {
  struct hostent *he = gethostbyaddr(addr, len, af_l2d(type));
  if (he) he->h_addrtype = af_d2l(he->h_addrtype);
  return he;
}
static int s_gethostbyname_r(const char *name, struct hostent *ret, char *buf, size_t buflen,
                             struct hostent **result, int *h_errnop) {
  (void)buf; (void)buflen;
  struct hostent *he = s_gethostbyname(name);
  if (!he) {
    if (result) *result = NULL;
    if (h_errnop) *h_errnop = h_errno;
    return -1;
  }
  if (ret) *ret = *he;
  if (result) *result = ret ? ret : he;
  if (h_errnop) *h_errnop = 0;
  return 0;
}

typedef struct {
  const char *name;
  void *addr;
} NetSym;

void *ohos_net_lookup(const char *name) {
  static const NetSym tbl[] = {
      {"socket", (void *)s_socket},
      {"socketpair", (void *)s_socketpair},
      {"connect", (void *)s_connect},
      {"bind", (void *)s_bind},
      {"listen", (void *)s_listen},
      {"accept", (void *)s_accept},
      {"accept4", (void *)s_accept4},
      {"send", (void *)s_send},
      {"sendto", (void *)s_sendto},
      {"sendmsg", (void *)s_sendmsg},
      {"sendmmsg", (void *)s_sendmmsg},
      {"recv", (void *)s_recv},
      {"recvfrom", (void *)s_recvfrom},
      {"recvmsg", (void *)s_recvmsg},
      {"recvmmsg", (void *)s_recvmmsg},
      {"shutdown", (void *)s_shutdown},
      {"getsockname", (void *)s_getsockname},
      {"getpeername", (void *)s_getpeername},
      {"setsockopt", (void *)s_setsockopt},
      {"getsockopt", (void *)s_getsockopt},
      {"getaddrinfo", (void *)ohos_net_getaddrinfo},
      {"freeaddrinfo", (void *)ohos_net_freeaddrinfo},
      {"gai_strerror", (void *)s_gai_strerror},
      {"getnameinfo", (void *)s_getnameinfo},
      {"inet_ntop", (void *)s_inet_ntop},
      {"inet_pton", (void *)s_inet_pton},
      {"inet_addr", (void *)inet_addr},
      {"inet_aton", (void *)inet_aton},
      {"inet_ntoa", (void *)inet_ntoa},
      {"htons", (void *)s_htons},
      {"ntohs", (void *)s_ntohs},
      {"htonl", (void *)s_htonl},
      {"ntohl", (void *)s_ntohl},
      {"poll", (void *)s_poll},
      {"__poll_chk", (void *)s_poll_chk},
      {"ppoll", (void *)s_ppoll},
      {"__ppoll_chk", (void *)s_ppoll_chk},
      {"__send_chk", (void *)s_send_chk},
      {"__sendto_chk", (void *)s_sendto_chk},
      {"__recv_chk", (void *)s_recv_chk},
      {"__recvfrom_chk", (void *)s_recvfrom_chk},
      {"hstrerror", (void *)s_hstrerror},
      {"in6addr_any", (void *)&g_ohos_in6addr_any},
      {"in6addr_loopback", (void *)&g_ohos_in6addr_loopback},
      {"select", (void *)s_select},
      {"pselect", (void *)s_pselect},
      {"getifaddrs", (void *)s_getifaddrs},
      {"freeifaddrs", (void *)s_freeifaddrs},
      {"if_nametoindex", (void *)if_nametoindex},
      {"if_indextoname", (void *)if_indextoname},
      {"getprotobyname", (void *)getprotobyname},
      {"getservbyname", (void *)getservbyname},
      {"gethostbyname", (void *)s_gethostbyname},
      {"gethostbyaddr", (void *)s_gethostbyaddr},
      {"gethostbyname_r", (void *)s_gethostbyname_r},
      {"__h_errno_location", (void *)s_h_errno_location},
  };
  for (size_t i = 0; i < sizeof tbl / sizeof tbl[0]; i++) {
    if (!strcmp(tbl[i].name, name)) return tbl[i].addr;
  }
  return NULL;
}
