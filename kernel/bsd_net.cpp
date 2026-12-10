// Darwin sockets backed by the Android application's real network. Addresses,
// flags, socket options and ancillary headers use the guest ABI, not Linux's.
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/uio.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>
#include "darwin.h"
#include "log.h"
#include "memobj.h"
#include "path.h"
#include "proc.h"
#include "trap.h"
#include "vm.h"
#include "gen/trap_names.inc"

namespace idroid::trap {
namespace {
namespace d = idroid::darwin;
using namespace idroid::gen;
constexpr int kGuestSocket = 0xffff, kGuestIPv6 = 30;
constexpr size_t kMaxControl = 65536;
struct GuestMessage {
  uint64_t name; uint32_t name_len, pad0;
  uint64_t iov; int32_t iov_len; uint32_t pad1;
  uint64_t control; uint32_t control_len; int32_t flags;
};
static_assert(sizeof(GuestMessage) == 48);
struct GuestControl { uint32_t length; int32_t level, type; };
static_assert(sizeof(GuestControl) == 12);
struct GuestEndpoints {
  uint32_t source_interface, pad0; uint64_t source;
  uint32_t source_len, pad1; uint64_t destination;
  uint32_t destination_len, pad2;
};
static_assert(sizeof(GuestEndpoints) == 40);
struct GuestTimeval { int64_t seconds; int32_t microseconds; int32_t pad; };

bool valid(uint64_t address, uint64_t size) { return !size || (address && vm::range_in_guest(address, size)); }
template<class T> T* guest(uint64_t p) { return reinterpret_cast<T*>(p); }
Sys result(ssize_t n) { return n < 0 ? Sys::fail(d::err(errno)) : Sys::ok(static_cast<uint64_t>(n)); }
int domain(int fd) { int value = -1; socklen_t n = sizeof value; return getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &value, &n) ? -1 : value; }

int address_in(uint64_t p, uint32_t size, sockaddr_storage* storage, socklen_t* length, bool connecting = false) {
  if (size < 2 || size > 255) return d::EINVAL_;
  if (!valid(p, size)) return d::EFAULT_;
  auto* b = guest<const uint8_t>(p);
  // sa_len may be zero for conventional callers, but cannot claim more than supplied.
  if (b[0] && b[0] > size) return d::EINVAL_;
  memset(storage, 0, sizeof *storage);
  if (b[1] == AF_INET) {
    if (size < 16) return d::EINVAL_;
    auto* sa = reinterpret_cast<sockaddr_in*>(storage);
    sa->sin_family = AF_INET;
    memcpy(&sa->sin_port, b + 2, 2); memcpy(&sa->sin_addr, b + 4, 4);
    *length = sizeof *sa;
  } else if (b[1] == kGuestIPv6) {
    if (size < 28) return d::EINVAL_;
    auto* sa = reinterpret_cast<sockaddr_in6*>(storage);
    sa->sin6_family = AF_INET6;
    memcpy(&sa->sin6_port, b + 2, 2); memcpy(&sa->sin6_flowinfo, b + 4, 4);
    memcpy(&sa->sin6_addr, b + 8, 16); memcpy(&sa->sin6_scope_id, b + 24, 4);
    *length = sizeof *sa;
  } else if (b[1] == AF_UNIX) {
    size_t n = strnlen(reinterpret_cast<const char*>(b + 2), size - 2);
    if (!n) { storage->ss_family = AF_UNIX; *length = offsetof(sockaddr_un, sun_path); return 0; }
    if (n >= 104) return d::ENAMETOOLONG_;
    char name[105]{}, resolved[path::kMax]; memcpy(name, b + 2, n);
    // iOS builds of libsystem_dnssd use this fixed path even when
    // DNSSD_UDS_PATH is set. Redirect only an explicitly configured client
    // connection; leave the guest daemon's bind and other Unix sockets alone.
    const char* target = name;
    if (connecting && (!strcmp(name, "/var/run/mDNSResponder") ||
                       !strcmp(name, "/private/var/run/mDNSResponder"))) {
      constexpr char prefix[] = "IDROID_DNS_PROXY_PATH=";
      for (int i = 0; i < proc::g_nguest_env; ++i) {
        const char* setting = proc::g_guest_env[i];
        if (!strncmp(setting, prefix, sizeof(prefix) - 1) && setting[sizeof(prefix) - 1] == '/')
          target = setting + sizeof(prefix) - 1;
      }
    }
    int e = path::resolve(target, true, resolved);
    if (e) return e;
    ILOG(kTrap, "  network Unix address %s -> %s", name, resolved);
    auto* sa = reinterpret_cast<sockaddr_un*>(storage);
    if (strlen(resolved) >= sizeof sa->sun_path) return d::ENAMETOOLONG_;
    sa->sun_family = AF_UNIX; strcpy(sa->sun_path, resolved);
    *length = offsetof(sockaddr_un, sun_path) + strlen(sa->sun_path) + 1;
  } else if (!b[1]) { storage->ss_family = AF_UNSPEC; *length = sizeof(sa_family_t); }
  else return d::EAFNOSUPPORT_;
  return 0;
}

std::vector<uint8_t> address_out(const sockaddr* sa, socklen_t length) {
  std::vector<uint8_t> bytes;
  if (sa->sa_family == AF_INET && length >= sizeof(sockaddr_in)) {
    bytes.resize(16); bytes[0] = 16; bytes[1] = AF_INET;
    auto* v = reinterpret_cast<const sockaddr_in*>(sa);
    memcpy(bytes.data()+2, &v->sin_port, 2); memcpy(bytes.data()+4, &v->sin_addr, 4);
  } else if (sa->sa_family == AF_INET6 && length >= sizeof(sockaddr_in6)) {
    bytes.resize(28); bytes[0] = 28; bytes[1] = kGuestIPv6;
    auto* v = reinterpret_cast<const sockaddr_in6*>(sa);
    memcpy(bytes.data()+2, &v->sin6_port, 2); memcpy(bytes.data()+4, &v->sin6_flowinfo, 4);
    memcpy(bytes.data()+8, &v->sin6_addr, 16); memcpy(bytes.data()+24, &v->sin6_scope_id, 4);
  } else if (sa->sa_family == AF_UNIX) {
    auto* v = reinterpret_cast<const sockaddr_un*>(sa);
    size_t cap = length > offsetof(sockaddr_un, sun_path) ? std::min<size_t>(length - offsetof(sockaddr_un, sun_path), sizeof v->sun_path) : 0;
    size_t n = strnlen(v->sun_path, cap); const char* name = v->sun_path;
    if (n >= path::root_len() && !strncmp(name, path::root(), path::root_len())) { name += path::root_len(); n -= path::root_len(); }
    n = std::min<size_t>(n, 103); bytes.resize(n ? n + 3 : 2);
    bytes[0] = static_cast<uint8_t>(bytes.size()); bytes[1] = AF_UNIX;
    if (n) memcpy(bytes.data()+2, name, n);
  } else { bytes.resize(2); bytes[0] = 2; }
  return bytes;
}
int write_address(uint64_t output, uint64_t length_pointer, const sockaddr* sa, socklen_t length) {
  if (!output) return 0;
  if (!valid(length_pointer, 4)) return d::EFAULT_;
  uint32_t capacity; memcpy(&capacity, guest<void>(length_pointer), 4);
  auto bytes = address_out(sa, length);
  size_t n = std::min<size_t>(capacity, bytes.size());
  if (!valid(output, n)) return d::EFAULT_;
  memobj::prepare_write(output, n); memobj::prepare_write(length_pointer, 4);
  if (n) memcpy(guest<void>(output), bytes.data(), n);
  uint32_t actual = static_cast<uint32_t>(bytes.size()); memcpy(guest<void>(length_pointer), &actual, 4);
  return 0;
}
int message_flags(int flags) {
  int out = flags & (MSG_OOB | MSG_PEEK | MSG_DONTROUTE);
  if (flags & 0x8) out |= MSG_EOR;
  if (flags & 0x10) out |= MSG_TRUNC;
  if (flags & 0x40) out |= MSG_WAITALL;
  if (flags & 0x80) out |= MSG_DONTWAIT;
  return out;
}
int guest_flags(int flags) {
  int out = flags & (MSG_OOB | MSG_PEEK | MSG_DONTROUTE);
  if (flags & MSG_EOR) out |= 0x8;
  if (flags & MSG_TRUNC) out |= 0x10;
  if (flags & MSG_CTRUNC) out |= 0x20;
  return out;
}
int read_iovecs(uint64_t address, int count, bool receiving, std::vector<iovec>* out) {
  if (count < 0 || count > 1024) return d::EINVAL_;
  if (!valid(address, static_cast<size_t>(count) * sizeof(iovec))) return d::EFAULT_;
  out->resize(count);
  if (count) memcpy(out->data(), guest<void>(address), count * sizeof(iovec));
  uint64_t total = 0;
  for (auto& v : *out) {
    if (v.iov_len > static_cast<uint64_t>(SSIZE_MAX) - total) return d::EINVAL_;
    uint64_t p = reinterpret_cast<uint64_t>(v.iov_base);
    if (!valid(p, v.iov_len)) return d::EFAULT_;
    if (receiving) memobj::prepare_write(p, v.iov_len);
    total += v.iov_len;
  }
  return 0;
}
int control_in(const GuestMessage& g, std::vector<uint8_t>* buffer) {
  if (g.control_len > kMaxControl) return d::EINVAL_;
  if (!valid(g.control, g.control_len)) return d::EFAULT_;
  for (size_t at = 0; at < g.control_len;) {
    if (g.control_len - at < sizeof(GuestControl)) return d::EINVAL_;
    GuestControl h; memcpy(&h, guest<uint8_t>(g.control) + at, sizeof h);
    if (h.length < sizeof h || h.length > g.control_len - at) return d::EINVAL_;
    size_t n = h.length - sizeof h;
    int level = h.level, type = h.type;
    if (level == kGuestSocket && type == 1) {
      if (n % sizeof(int)) return d::EINVAL_;
      level = SOL_SOCKET; type = SCM_RIGHTS;
    } else if (level == IPPROTO_IP && type == 26) { level = IPPROTO_IP; type = IP_PKTINFO; }
    else if (level == IPPROTO_IPV6 && type == 46) { level = IPPROTO_IPV6; type = IPV6_PKTINFO; }
    else return d::ENOTSUP_;
    size_t start = buffer->size(); buffer->resize(start + CMSG_SPACE(n));
    auto* c = reinterpret_cast<cmsghdr*>(buffer->data() + start);
    c->cmsg_len = CMSG_LEN(n); c->cmsg_level = level; c->cmsg_type = type;
    if (n) memcpy(CMSG_DATA(c), guest<uint8_t>(g.control) + at + sizeof h, n);
    size_t step = (h.length + 3u) & ~size_t{3};
    if (step > g.control_len - at) { if (h.length != g.control_len - at) return d::EINVAL_; break; }
    at += step;
  }
  return 0;
}
void control_out(const msghdr& message, GuestMessage* g, int* flags) {
  uint32_t used = 0, capacity = g->control_len;
  for (auto* c = CMSG_FIRSTHDR(&message); c; c = CMSG_NXTHDR(const_cast<msghdr*>(&message), const_cast<cmsghdr*>(c))) {
    if (c->cmsg_len < CMSG_LEN(0)) { *flags |= 0x20; break; }
    size_t n = c->cmsg_len - CMSG_LEN(0); int level = c->cmsg_level, type = c->cmsg_type;
    bool rights = level == SOL_SOCKET && type == SCM_RIGHTS;
    if (rights) { level = kGuestSocket; type = 1; }
    else if (level == IPPROTO_IP && type == IP_PKTINFO) { type = 26; }
    else if (level == IPPROTO_IPV6 && type == IPV6_PKTINFO) { type = 46; }
    else { *flags |= 0x20; continue; }
    size_t available = capacity - used;
    size_t copy = available >= sizeof(GuestControl) ? std::min(n, available - sizeof(GuestControl)) : 0;
    if (rights) copy -= copy % sizeof(int);
    if (copy != n) *flags |= 0x20;
    if (rights && copy < n) {
      for (size_t i = copy; i + sizeof(int) <= n; i += sizeof(int)) { int fd; memcpy(&fd, reinterpret_cast<uint8_t*>(CMSG_DATA(c)) + i, 4); close(fd); }
    }
    if (available < sizeof(GuestControl) || (rights && !copy && n)) continue;
    GuestControl header{static_cast<uint32_t>(sizeof(GuestControl) + copy), level, type};
    memcpy(guest<uint8_t>(g->control) + used, &header, sizeof header);
    if (copy) memcpy(guest<uint8_t>(g->control) + used + sizeof header, CMSG_DATA(c), copy);
    used += std::min<size_t>((header.length + 3u) & ~size_t{3}, available);
  }
  g->control_len = used;
}

// Options with different numeric values in the two kernels.
int option(int level, int name) {
  if (level == kGuestSocket) {
    switch (name) {
      case 1: return SO_DEBUG; case 2: return SO_ACCEPTCONN; case 4: return SO_REUSEADDR;
      case 8: return SO_KEEPALIVE; case 0x10: return SO_DONTROUTE; case 0x20: return SO_BROADCAST;
      case 0x80: case 0x1080: return SO_LINGER; case 0x100: return SO_OOBINLINE;
      case 0x200: return SO_REUSEPORT; case 0x400: return SO_TIMESTAMP;
      case 0x1001: return SO_SNDBUF; case 0x1002: return SO_RCVBUF;
      case 0x1003: return SO_SNDLOWAT; case 0x1004: return SO_RCVLOWAT;
      case 0x1005: return SO_SNDTIMEO; case 0x1006: return SO_RCVTIMEO;
      case 0x1007: return SO_ERROR; case 0x1008: return SO_TYPE;
    }
  } else if (level == IPPROTO_TCP) {
    switch (name) { case 1: return TCP_NODELAY; case 0x10: return TCP_KEEPIDLE; case 0x101: return TCP_KEEPINTVL; case 0x102: return TCP_KEEPCNT; }
  } else if (level == IPPROTO_IP) {
    switch (name) {
      case 2: return IP_HDRINCL; case 3: return IP_TOS; case 4: return IP_TTL;
      case 7: case 20: case 26: return IP_PKTINFO; case 9: return IP_MULTICAST_IF;
      case 10: return IP_MULTICAST_TTL; case 11: return IP_MULTICAST_LOOP;
      case 12: return IP_ADD_MEMBERSHIP; case 13: return IP_DROP_MEMBERSHIP;
      case 24: return IP_RECVTTL; case 27: return IP_RECVTOS;
    }
  } else if (level == IPPROTO_IPV6) {
    switch (name) {
      case 4: return IPV6_UNICAST_HOPS; case 9: return IPV6_MULTICAST_IF;
      case 10: return IPV6_MULTICAST_HOPS; case 11: return IPV6_MULTICAST_LOOP;
      case 12: return IPV6_JOIN_GROUP; case 13: return IPV6_LEAVE_GROUP;
      case 27: return IPV6_V6ONLY; case 35: return IPV6_RECVTCLASS;
      case 36: return IPV6_TCLASS; case 37: return IPV6_RECVHOPLIMIT;
      case 46: case 61: return IPV6_RECVPKTINFO;
    }
  }
  return -1;
}
Sys socket_option(bool setting, const uint64_t* a) {
  int fd = static_cast<int>(a[0]), level = static_cast<int>(a[1]), name = static_cast<int>(a[2]);
  uint32_t size = static_cast<uint32_t>(a[4]);
  if (!setting) { if (!valid(a[4], 4)) return Sys::fail(d::EFAULT_); memcpy(&size, guest<void>(a[4]), 4); }
  if (size > kMaxControl) return Sys::fail(d::EINVAL_);
  if (!valid(a[3], size)) return Sys::fail(d::EFAULT_);
  auto put = [&](const void* p, size_t n) -> Sys {
    size_t take = std::min<size_t>(n, size);
    memobj::prepare_write(a[3], take); memobj::prepare_write(a[4], 4);
    if (take) memcpy(guest<void>(a[3]), p, take);
    uint32_t actual = static_cast<uint32_t>(take); memcpy(guest<void>(a[4]), &actual, 4); return Sys::ok();
  };
  if (level == kGuestSocket && (name == 0x1020 || name == 0x1024) && !setting) {
    int value = 0; if (ioctl(fd, name == 0x1020 ? FIONREAD : TIOCOUTQ, &value)) return result(-1);
    return put(&value, sizeof value);
  }
  if (level == kGuestSocket && name == 0x1022) { int one = 1; return setting ? Sys::ok() : put(&one, 4); }
  // These Darwin hints do not change transport semantics; Linux already chooses
  // randomized ephemeral ports and suppresses SIGPIPE in the send wrappers.
  if (level == kGuestSocket && (name == 0x1082 || name == 0x1083 || name == 0x1116)) {
    int zero = 0; return setting ? Sys::ok() : put(&zero, 4);
  }
  // Guest en0 is the Android default network. Privileged device binding is not
  // needed: the actual socket still follows Android's routing and VPN policy.
  if ((level == IPPROTO_IP && name == 25) || (level == IPPROTO_IPV6 && name == 125)) {
    int index = 0;
    if (setting) {
      if (size < 4) return Sys::fail(d::EINVAL_); memcpy(&index, guest<void>(a[3]), 4);
      return index == 0 || index == 2 ? Sys::ok() : Sys::fail(6 /*ENXIO*/);
    }
    return put(&index, 4);
  }
  int mapped = option(level, name);
  if (mapped < 0) { ILOG(kMissing, "network %ssockopt level %d option %#x", setting ? "set" : "get", level, name); return Sys::fail(42 /*ENOPROTOOPT*/); }
  int host_level = level == kGuestSocket ? SOL_SOCKET : level;
  if (level == kGuestSocket && (name == 0x1005 || name == 0x1006)) {
    timeval tv{};
    if (setting) {
      if (size < sizeof(GuestTimeval)) return Sys::fail(d::EINVAL_);
      GuestTimeval t; memcpy(&t, guest<void>(a[3]), sizeof t);
      if (t.seconds < 0 || t.microseconds < 0 || t.microseconds >= 1000000) return Sys::fail(d::EINVAL_);
      tv.tv_sec = t.seconds; tv.tv_usec = t.microseconds;
      return result(setsockopt(fd, host_level, mapped, &tv, sizeof tv));
    }
    socklen_t n = sizeof tv; if (getsockopt(fd, host_level, mapped, &tv, &n)) return result(-1);
    GuestTimeval t{tv.tv_sec, static_cast<int32_t>(tv.tv_usec), 0}; return put(&t, sizeof t);
  }
  if (setting) return result(setsockopt(fd, host_level, mapped, guest<void>(a[3]), size));
  std::vector<uint8_t> value(size); socklen_t n = size;
  if (getsockopt(fd, host_level, mapped, value.data(), &n)) return result(-1);
  if (level == kGuestSocket && name == 0x1007 && n == sizeof(int)) {
    int e; memcpy(&e, value.data(), 4); e = e ? d::err(e) : 0; memcpy(value.data(), &e, 4);
  }
  return put(value.data(), n);
}
}  // namespace

bool net_call(Ctx&, int call, const uint64_t* a, Sys* out) {
  int e = 0, fd = static_cast<int>(a[0]);
  sockaddr_storage sa{}; socklen_t length = sizeof sa;
  switch (call) {
    case B_socket: {
      int family = fd == kGuestIPv6 ? AF_INET6 : fd;
      if (family != AF_INET && family != AF_INET6 && family != AF_UNIX) return false;
      int type = static_cast<int>(a[1]);
      if (type < SOCK_STREAM || type > SOCK_SEQPACKET) { *out = Sys::fail(d::EINVAL_); return true; }
      *out = result(socket(family, type, static_cast<int>(a[2]))); return true;
    }
    case B_connect: case B_connect_nocancel: case B_bind: {
      if (valid(a[1], 2) && guest<const uint8_t>(a[1])[1] == 32) return false;
      if ((e = address_in(a[1], static_cast<uint32_t>(a[2]), &sa, &length, call != B_bind))) { *out = Sys::fail(e); return true; }
      *out = result(call == B_bind ? bind(fd, reinterpret_cast<sockaddr*>(&sa), length) : connect(fd, reinterpret_cast<sockaddr*>(&sa), length)); return true;
    }
    case B_listen: *out = result(listen(fd, static_cast<int>(a[1]))); return true;
    case B_accept: case B_accept_nocancel: {
      int accepted = accept(fd, reinterpret_cast<sockaddr*>(&sa), &length);
      if (accepted < 0) { *out = result(-1); return true; }
      if ((e = write_address(a[1], a[2], reinterpret_cast<sockaddr*>(&sa), length))) { close(accepted); *out = Sys::fail(e); }
      else *out = Sys::ok(accepted);
      return true;
    }
    case B_getsockname: case B_getpeername: {
      int r = call == B_getsockname ? getsockname(fd, reinterpret_cast<sockaddr*>(&sa), &length) : getpeername(fd, reinterpret_cast<sockaddr*>(&sa), &length);
      if (r < 0) { *out = result(-1); return true; }
      e = write_address(a[1], a[2], reinterpret_cast<sockaddr*>(&sa), length);
      *out = e ? Sys::fail(e) : Sys::ok(); return true;
    }
    case B_shutdown: *out = result(shutdown(fd, static_cast<int>(a[1]))); return true;
    case B_sendto: case B_sendto_nocancel: {
      if (!valid(a[1], a[2])) { *out = Sys::fail(d::EFAULT_); return true; }
      if (a[4] && (e = address_in(a[4], static_cast<uint32_t>(a[5]), &sa, &length))) { *out = Sys::fail(e); return true; }
      *out = result(sendto(fd, guest<void>(a[1]), a[2], message_flags(a[3]) | MSG_NOSIGNAL,
                         a[4] ? reinterpret_cast<sockaddr*>(&sa) : nullptr, a[4] ? length : 0)); return true;
    }
    case B_recvfrom: case B_recvfrom_nocancel: {
      if (!valid(a[1], a[2])) { *out = Sys::fail(d::EFAULT_); return true; }
      memobj::prepare_write(a[1], a[2]);
      ssize_t r = recvfrom(fd, guest<void>(a[1]), a[2], message_flags(a[3]), reinterpret_cast<sockaddr*>(&sa), &length);
      if (r < 0) { *out = result(-1); return true; }
      e = write_address(a[4], a[5], reinterpret_cast<sockaddr*>(&sa), length);
      *out = e ? Sys::fail(e) : Sys::ok(r); return true;
    }
    case B_sendmsg: case B_sendmsg_nocancel: case B_recvmsg: case B_recvmsg_nocancel: {
      bool receiving = call == B_recvmsg || call == B_recvmsg_nocancel;
      if (!valid(a[1], sizeof(GuestMessage))) { *out = Sys::fail(d::EFAULT_); return true; }
      GuestMessage g; memcpy(&g, guest<void>(a[1]), sizeof g);
      std::vector<iovec> iov;
      if ((e = read_iovecs(g.iov, g.iov_len, receiving, &iov))) { *out = Sys::fail(e); return true; }
      if (g.control_len > kMaxControl) { *out = Sys::fail(d::EINVAL_); return true; }
      if (!valid(g.control, g.control_len) || (g.name && !valid(g.name, g.name_len))) { *out = Sys::fail(d::EFAULT_); return true; }
      std::vector<uint8_t> control;
      msghdr m{}; m.msg_iov = iov.data(); m.msg_iovlen = iov.size();
      if (receiving) {
        control.resize(g.control_len ? g.control_len * 2 + 32 : 0);
        m.msg_name = g.name ? &sa : nullptr; m.msg_namelen = sizeof sa;
      } else {
        if (g.name && (e = address_in(g.name, g.name_len, &sa, &length))) { *out = Sys::fail(e); return true; }
        m.msg_name = g.name ? &sa : nullptr; m.msg_namelen = g.name ? length : 0;
        if ((e = control_in(g, &control))) { *out = Sys::fail(e); return true; }
      }
      m.msg_control = control.empty() ? nullptr : control.data(); m.msg_controllen = control.size();
      ssize_t r = receiving ? recvmsg(fd, &m, message_flags(a[2])) : sendmsg(fd, &m, message_flags(a[2]) | MSG_NOSIGNAL);
      if (r < 0) { *out = result(-1); return true; }
      if (receiving) {
        memobj::prepare_write(a[1], sizeof g); memobj::prepare_write(g.control, g.control_len);
        if (g.name) { auto bytes = address_out(reinterpret_cast<sockaddr*>(&sa), m.msg_namelen); size_t n = std::min<size_t>(g.name_len, bytes.size()); memobj::prepare_write(g.name,n); if(n)memcpy(guest<void>(g.name),bytes.data(),n); g.name_len = bytes.size(); }
        g.flags = guest_flags(m.msg_flags); control_out(m, &g, &g.flags); memcpy(guest<void>(a[1]), &g, sizeof g);
      }
      *out = Sys::ok(r); return true;
    }
    case B_getsockopt: case B_setsockopt: {
      int host_domain = domain(fd);
      if (host_domain < 0 || (host_domain == AF_UNIX && option(static_cast<int>(a[1]), static_cast<int>(a[2])) < 0)) return false;
      *out = socket_option(call == B_setsockopt, a); return true;
    }
    case B_connectx: {
      if (!valid(a[1], sizeof(GuestEndpoints))) { *out = Sys::fail(d::EFAULT_); return true; }
      GuestEndpoints endpoints; memcpy(&endpoints, guest<void>(a[1]), sizeof endpoints);
      if (endpoints.source_interface && endpoints.source_interface != 2) { *out = Sys::fail(6); return true; }
      if (endpoints.source) {
        if ((e = address_in(endpoints.source, endpoints.source_len, &sa, &length))) { *out = Sys::fail(e); return true; }
        if (bind(fd, reinterpret_cast<sockaddr*>(&sa), length)) { *out = result(-1); return true; }
      }
      if ((e = address_in(endpoints.destination, endpoints.destination_len, &sa, &length))) { *out = Sys::fail(e); return true; }
      if (connect(fd, reinterpret_cast<sockaddr*>(&sa), length)) { *out = result(-1); return true; }
      size_t sent = 0;
      if (a[5]) {
        std::vector<iovec> iov; if ((e = read_iovecs(a[4], static_cast<int>(a[5]), false, &iov))) { *out = Sys::fail(e); return true; }
        msghdr m{}; m.msg_iov=iov.data(); m.msg_iovlen=iov.size(); ssize_t r=sendmsg(fd,&m,MSG_NOSIGNAL);
        if(r<0){*out=result(-1);return true;} sent=r;
      }
      if (a[6]) { if(!valid(a[6],8)){*out=Sys::fail(d::EFAULT_);return true;} memobj::prepare_write(a[6],8); memcpy(guest<void>(a[6]),&sent,8); }
      if (a[7]) { if(!valid(a[7],4)){*out=Sys::fail(d::EFAULT_);return true;} uint32_t id=1; memobj::prepare_write(a[7],4); memcpy(guest<void>(a[7]),&id,4); }
      *out = Sys::ok(); return true;
    }
    default: return false;
  }
}
}  // namespace idroid::trap
