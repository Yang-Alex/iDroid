// SPDX-License-Identifier: GPL-3.0-or-later

// Darwin interface/route metadata over the Android app's default network.
// Wire sizes are those of the iOS 27.2 SDK: if_msghdr=112, if_msghdr2=160,
// ifa_msghdr=20, ifreq=32, ifconf=12. sockaddr entries align to 4 bytes.
#include "bsd_net_state.h"
#include "darwin.h"
#include "gen/trap_names.inc"
#include "log.h"
#include "memobj.h"
#include "vm.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/eventfd.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <unistd.h>
#include <fcntl.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

namespace idroid::trap {
namespace {
namespace d = idroid::darwin;
using Bytes = std::vector<uint8_t>;
constexpr uint32_t kLoopFlags = 0x1 | 0x8 | 0x40 | 0x8000;
constexpr uint32_t kNetFlags = 0x1 | 0x40 | 0x80 | 0x8000;
constexpr uint32_t kMinMtu = 1280;
constexpr size_t kMaxParameters = 65536;
struct Route {
  bool v4 = false, v6 = false;
  std::array<uint8_t, 4> ip4{};
  std::array<uint8_t, 16> ip6{};
  uint32_t mtu = 1500;
};

template<class T> T load(const void* p) { T value; memcpy(&value, p, sizeof value); return value; }
template<class T> void put(Bytes& b, size_t at, T v) { memcpy(b.data() + at, &v, sizeof v); }
bool readable(uint64_t p, size_t n) { return !n || (p && vm::range_in_guest(p, n)); }
bool writable(uint64_t p, size_t n) {
  if (!readable(p, n)) return false;
  memobj::prepare_write(p, n);
  return true;
}
Sys copyout(const Bytes& bytes, uint64_t oldp, uint64_t lenp) {
  if (!writable(lenp, 8)) return Sys::fail(d::EFAULT_);
  uint64_t cap = load<uint64_t>(reinterpret_cast<void*>(lenp));
  uint64_t needed = bytes.size();
  memcpy(reinterpret_cast<void*>(lenp), &needed, 8);
  if (!oldp) return Sys::ok();
  size_t copy = std::min<uint64_t>(cap, needed);
  if (!writable(oldp, copy)) return Sys::fail(d::EFAULT_);
  if (copy) memcpy(reinterpret_cast<void*>(oldp), bytes.data(), copy);
  return cap < needed ? Sys::fail(d::ENOMEM_) : Sys::ok();
}
Route route() {
  Route r;
  int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (fd >= 0) {
    sockaddr_in to{}; to.sin_family = AF_INET; to.sin_port = htons(53);
    inet_pton(AF_INET, "1.1.1.1", &to.sin_addr);
    sockaddr_in from{}; socklen_t size = sizeof from;
    if (connect(fd, reinterpret_cast<sockaddr*>(&to), sizeof to) == 0 &&
        getsockname(fd, reinterpret_cast<sockaddr*>(&from), &size) == 0 && from.sin_addr.s_addr) {
      r.v4 = true; memcpy(r.ip4.data(), &from.sin_addr, 4);
      int mtu = 0; size = sizeof mtu;
      if (!getsockopt(fd, IPPROTO_IP, IP_MTU, &mtu, &size) && mtu >= int(kMinMtu)) r.mtu = mtu;
    }
    close(fd);
  }
  fd = socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (fd >= 0) {
    sockaddr_in6 to{}; to.sin6_family = AF_INET6; to.sin6_port = htons(53);
    inet_pton(AF_INET6, "2606:4700:4700::1111", &to.sin6_addr);
    sockaddr_in6 from{}; socklen_t size = sizeof from;
    if (connect(fd, reinterpret_cast<sockaddr*>(&to), sizeof to) == 0 &&
        getsockname(fd, reinterpret_cast<sockaddr*>(&from), &size) == 0 &&
        !IN6_IS_ADDR_UNSPECIFIED(&from.sin6_addr)) {
      r.v6 = true; memcpy(r.ip6.data(), &from.sin6_addr, 16);
    }
    close(fd);
  }
  return r;
}
Bytes ip4(const uint8_t* address) {
  Bytes b(16); b[0] = 16; b[1] = 2; memcpy(b.data() + 4, address, 4); return b;
}
Bytes ip6(const uint8_t* address) {
  Bytes b(28); b[0] = 28; b[1] = 30; memcpy(b.data() + 8, address, 16); return b;
}
Bytes link(unsigned index) {
  const char* name = index == 1 ? "lo0" : "en0";
  size_t n = strlen(name);
  Bytes b(8 + n); b[0] = b.size(); b[1] = 18;
  put<uint16_t>(b, 2, index); b[4] = index == 1 ? 24 : 6; b[5] = n;
  memcpy(b.data() + 8, name, n); return b;
}
void append_sa(Bytes& bytes, const Bytes& sa) {
  size_t offset = bytes.size(), padded = (sa.size() + 3) & ~size_t(3);
  bytes.resize(offset + padded); memcpy(bytes.data() + offset, sa.data(), sa.size());
}
void interface(Bytes& out, unsigned index, bool extended, const Route& r) {
  size_t header = extended ? 160 : 112, data = extended ? 32 : 16;
  Bytes bytes(header);
  bytes[2] = 5; bytes[3] = extended ? 0x12 : 0x0e;
  put<uint32_t>(bytes, 4, 0x10); // RTA_IFP
  put<uint32_t>(bytes, 8, index == 1 ? kLoopFlags : kNetFlags);
  put<uint16_t>(bytes, 12, index);
  bytes[data] = index == 1 ? 24 : 6;
  put<uint32_t>(bytes, data + 8, index == 1 ? 16384 : r.mtu);
  append_sa(bytes, link(index));
  put<uint16_t>(bytes, 0, bytes.size());
  out.insert(out.end(), bytes.begin(), bytes.end());
}
void address(Bytes& out, unsigned index, const Bytes& address, const Bytes& mask) {
  Bytes bytes(20);
  bytes[2] = 5; bytes[3] = 0x0c; // RTM_NEWADDR
  bool ipv4 = address.size() > 1 && address[1] == 2;
  put<uint32_t>(bytes, 4, 0x04 | 0x20 | (ipv4 ? 0x80 : 0)); // NETMASK, IFA, BRD
  put<uint16_t>(bytes, 12, index);
  append_sa(bytes, mask); append_sa(bytes, address);
  // Darwin exports ifa_dstaddr as RTAX_BRD even without IFF_BROADCAST.
  // Loopback's destination is itself; virtual en0's /32 broadcast is itself.
  // configd legitimately reads this field for every non-point-to-point IPv4.
  if (ipv4) append_sa(bytes, address);
  put<uint16_t>(bytes, 0, bytes.size());
  out.insert(out.end(), bytes.begin(), bytes.end());
}
Bytes iflist(unsigned family, unsigned selected, bool extended, const Route& r) {
  Bytes out;
  const uint8_t loop4[4] = {127, 0, 0, 1}, loopmask[4] = {255, 0, 0, 0};
  const uint8_t full4[4] = {255, 255, 255, 255};
  const uint8_t loop6[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
  uint8_t full6[16]; memset(full6, 255, sizeof full6);
  for (unsigned i : {1u, kInterfaceIndex}) {
    if (selected && selected != i) continue;
    if (i == kInterfaceIndex && !r.v4 && !r.v6) continue;
    interface(out, i, extended, r);
    if ((!family || family == 2) && (i == 1 || r.v4))
      address(out, i, ip4(i == 1 ? loop4 : r.ip4.data()), ip4(i == 1 ? loopmask : full4));
    if ((!family || family == 30) && (i == 1 || r.v6))
      address(out, i, ip6(i == 1 ? loop6 : r.ip6.data()), ip6(full6));
  }
  return out;
}
unsigned interface_index(const char name[16]) {
  if (!strncmp(name, "lo0", 16)) return 1;
  if (!strncmp(name, "en0", 16)) return kInterfaceIndex;
  return 0;
}

struct Client {
  std::array<uint8_t, 16> id{};
  Bytes parameters;
  std::vector<std::array<uint8_t, 16>> flows;
  bool unread = true;
};
struct Policy {
  std::vector<Client> clients;
  uint64_t guard = 0;
  uint32_t guard_flags = 0;
  bool close_on_fork = false;
};
// Darwin NECP readability is a property of the current client set, rather
// than a count of historical updates. In particular, removing the last unread
// client must remove readiness even though no COPY_RESULT consumed its update.
void sync_policy_readiness(int fd, const Policy& policy) {
  uint64_t pending;
  (void)read(fd, &pending, sizeof pending);
  if (std::any_of(policy.clients.begin(), policy.clients.end(),
                  [](const Client& client) { return client.unread; })) {
    uint64_t one = 1;
    (void)write(fd, &one, sizeof one);
  }
}
struct Registry {
  pid_t owner = getpid();
  std::mutex lock;
  std::map<int, Policy> policies;
};
std::atomic<Registry*> current_registry{nullptr};
Registry& registry() {
  Registry* value = current_registry.load(std::memory_order_acquire);
  // NECP clients belong to a process. A fork may inherit a locked native mutex,
  // so the child starts a fresh registry without inspecting the parent's map.
  if (!value || value->owner != getpid()) {
    Registry* fresh = new Registry;
    while (!current_registry.compare_exchange_weak(value, fresh,
            std::memory_order_release, std::memory_order_acquire)) {
      if (value && value->owner == getpid()) { delete fresh; return *value; }
    }
    value = fresh;
  }
  return *value;
}

// Network.framework guards its NECP descriptor before adding any clients. Keep
// those guard identities meaningful, rather than treating change_fdguard as a
// blanket success. Other descriptor types remain with the normal BSD handlers.
bool descriptor_guard(int n, const uint64_t* a, Sys* out) {
  using namespace idroid::gen;
  if (n != B_change_fdguard_np && n != B_guarded_close_np && n != B_close &&
      n != B_close_nocancel && n != B_dup && n != B_dup2 &&
      n != B_fcntl && n != B_fcntl_nocancel) return false;
  Registry& state = registry();
  std::lock_guard<std::mutex> lock(state.lock);
  int fd = static_cast<int>(a[0]);
  auto p = state.policies.find(fd);
  if (n == B_dup2) {
    auto target = state.policies.find(static_cast<int>(a[1]));
    if (target != state.policies.end() && (target->second.guard_flags & 1)) {
      *out = Sys::fail(d::EPERM_); return true;
    }
  }
  if (p == state.policies.end()) return false;
  Policy& policy = p->second;
  if (n == B_change_fdguard_np) {
    if ((a[1] && !readable(a[1], 8)) || (a[3] && !readable(a[3], 8)) ||
        (a[5] && !writable(a[5], 4))) { *out = Sys::fail(d::EFAULT_); return true; }
    uint64_t old = a[1] ? load<uint64_t>(reinterpret_cast<void*>(a[1])) : 0;
    uint64_t next = a[3] ? load<uint64_t>(reinterpret_cast<void*>(a[3])) : 0;
    uint32_t flags = static_cast<uint32_t>(a[4]);
    int wanted = a[5] ? load<int>(reinterpret_cast<void*>(a[5])) : 0;
    if (policy.guard_flags ? (!a[1] || !a[2]) : (a[1] || a[2])) {
      *out = Sys::fail(d::EINVAL_); return true;
    }
    if (policy.guard_flags && (old != policy.guard || a[2] != policy.guard_flags)) {
      *out = Sys::fail(d::EPERM_); return true;
    }
    if (a[3] ? (!next || !(flags & 2) || (flags & ~31u)) : flags != 0) {
      *out = Sys::fail(d::EINVAL_); return true;
    }
    int native = fcntl(fd, F_GETFD);
    if (native < 0) { *out = Sys::fail(d::err(errno)); return true; }
    int previous = (native & FD_CLOEXEC ? 1 : 0) | (policy.close_on_fork ? 2 : 0);
    int after = a[3] ? FD_CLOEXEC : (wanted & 1 ? FD_CLOEXEC : 0);
    if (fcntl(fd, F_SETFD, after) < 0) { *out = Sys::fail(d::err(errno)); return true; }
    policy.guard = next; policy.guard_flags = flags;
    policy.close_on_fork = !!((flags & 1) || (wanted & 2));
    if (a[5]) memcpy(reinterpret_cast<void*>(a[5]), &previous, 4);
    *out = Sys::ok(); return true;
  }
  if (n == B_guarded_close_np) {
    if (!a[1] || !readable(a[1], 8)) { *out = Sys::fail(d::EFAULT_); return true; }
    if (!policy.guard_flags || load<uint64_t>(reinterpret_cast<void*>(a[1])) != policy.guard) {
      *out = Sys::fail(d::EPERM_); return true;
    }
    int r = close(fd), error = errno;
    if (!r) state.policies.erase(p);
    *out = r ? Sys::fail(d::err(error)) : Sys::ok(); return true;
  }
  if ((n == B_close || n == B_close_nocancel) && (policy.guard_flags & 1)) {
    *out = Sys::fail(d::EPERM_); return true;
  }
  if ((n == B_dup || n == B_dup2) && (policy.guard_flags & 2)) {
    *out = Sys::fail(d::EPERM_); return true;
  }
  if (n == B_fcntl || n == B_fcntl_nocancel) {
    unsigned cmd = a[1];
    if ((cmd == 0 || cmd == 67) && (policy.guard_flags & 2)) {
      *out = Sys::fail(d::EPERM_); return true;
    }
    if (cmd == 1) {
      int flags = fcntl(fd, F_GETFD);
      *out = flags < 0 ? Sys::fail(d::err(errno)) : Sys::ok((flags & FD_CLOEXEC ? 1 : 0) | (policy.close_on_fork ? 2 : 0));
      return true;
    }
    if (cmd == 2) {
      if (policy.guard_flags && (!(a[2] & 1) || ((policy.guard_flags & 1) && !(a[2] & 2)))) {
        *out = Sys::fail(d::EPERM_); return true;
      }
      int r = fcntl(fd, F_SETFD, a[2] & 1 ? FD_CLOEXEC : 0);
      if (!r) policy.close_on_fork = !!(a[2] & 2);
      *out = r ? Sys::fail(d::err(errno)) : Sys::ok(); return true;
    }
  }
  return false;
}

void tlv(Bytes& result, uint8_t type, const void* value, uint32_t size) {
  size_t at = result.size(); result.resize(at + 5 + size);
  result[at] = type; put<uint32_t>(result, at + 1, size);
  if (size) memcpy(result.data() + at + 5, value, size);
}
template<class T> void tlv(Bytes& result, uint8_t type, const T& value) { tlv(result, type, &value, sizeof value); }
Bytes policy_result(const Client& client, const Route& r) {
  Bytes b;
  uint32_t flags = (r.v4 ? 4 : 0) | (r.v6 ? 8 : 0) | ((r.v4 || r.v6) ? 0x20 : 0);
  uint32_t pass = 1, index = (r.v4 || r.v6) ? kInterfaceIndex : 0, reason = 0;
  tlv(b, 1, client.id.data(), 16); tlv(b, 2, pass); tlv(b, 7, flags);
  if (index) {
    tlv(b, 5, index);
    uint32_t iface[] = {1, index}; tlv(b, 8, iface);
    tlv(b, 10, r.mtu);
  }
  tlv(b, 18, reason);
  return b;
}
Sys action(const uint64_t* a) {
  int fd = static_cast<int>(a[0]); unsigned op = a[1];
  uint64_t idp = a[2], idlen = a[3], buffer = a[4], length = a[5];
  if (log_on(Log::kTrap)) logf("  NECP action fd %d op %u idlen %llu bufferlen %llu",
      fd, op, static_cast<unsigned long long>(idlen), static_cast<unsigned long long>(length));
  Registry& state = registry();
  std::lock_guard<std::mutex> guard(state.lock);
  auto p = state.policies.find(fd);
  if (p == state.policies.end()) return Sys::fail(d::EBADF_);
  if (length > kMaxParameters || idlen > 16) return Sys::fail(d::EINVAL_);
  if (idlen && idp && !readable(idp, idlen)) return Sys::fail(d::EFAULT_);
  if (op == 9) { // COPY_INTERFACE uses a uint32 index, not a client UUID.
    if (!idp || idlen != 4 || length < 116) return Sys::fail(d::EINVAL_);
    unsigned index = load<uint32_t>(reinterpret_cast<void*>(idp));
    Route r = route();
    if ((index != 1 && index != kInterfaceIndex) || (index == kInterfaceIndex && !r.v4 && !r.v6)) return Sys::fail(d::ENOENT_);
    if (!writable(buffer, 116)) return Sys::fail(d::EFAULT_);
    // XNU necp_interface_details: IFXNAMSIZ=24, signatures are 21 bytes,
    // trailing scalar fields aligned to uint32. No hardware capabilities invented.
    Bytes details(116);
    strcpy(reinterpret_cast<char*>(details.data()), index == 1 ? "lo0" : "en0");
    put<uint32_t>(details, 24, index); put<uint32_t>(details, 28, 1);
    put<uint32_t>(details, 32, index == 1 ? 1 : 0); // Loopback or unknown physical type.
    uint32_t flags = 0x200; // The virtual interfaces advertise IFF_MULTICAST.
    if (index == 1 || r.v4) flags |= 0x80;
    if (index == kInterfaceIndex) flags |= (r.v4 ? 0x1000 : 0) | (r.v6 ? 0x2000 : 0);
    put<uint32_t>(details, 40, flags);
    put<uint32_t>(details, 44, index == 1 ? 16384 : r.mtu);
    const uint8_t mask[4] = {255, index == 1 ? uint8_t(0) : uint8_t(255),
                            index == 1 ? uint8_t(0) : uint8_t(255), index == 1 ? uint8_t(0) : uint8_t(255)};
    if (index == 1 || r.v4) memcpy(details.data() + 92, mask, 4);
    memcpy(reinterpret_cast<void*>(buffer), details.data(), details.size());
    return Sys::ok();
  }
  Client* client = nullptr;
  bool flow_id = false;
  if (idp && idlen == 16) for (auto& c : p->second.clients) {
    if (!memcmp(c.id.data(), reinterpret_cast<void*>(idp), 16)) { client = &c; break; }
    if (std::any_of(c.flows.begin(), c.flows.end(), [&](const auto& f) {
        return !memcmp(f.data(), reinterpret_cast<void*>(idp), 16); })) {
      client = &c; flow_id = true; break;
    }
  }
  if ((op == 4 || op == 16 || op == 26) && (!idp || (idlen == 16 &&
      std::all_of(reinterpret_cast<uint8_t*>(idp), reinterpret_cast<uint8_t*>(idp) + 16,
                  [](uint8_t v) { return v == 0; })))) {
    for (auto& c : p->second.clients) if (c.unread) { client = &c; break; }
  }
  if (op == 1) {
    if (idlen != 16 || !writable(idp, 16) || !readable(buffer, length)) return Sys::fail(d::EINVAL_);
    if (p->second.clients.size() >= 128) return Sys::fail(d::ENOMEM_);
    Client c;
    if (getrandom(c.id.data(), 16, 0) != 16) return Sys::fail(d::EIO_);
    c.id[9] &= ~uint8_t(1); // XNU reserves bit0 of byte9 for flow IDs.
    if (length) c.parameters.assign(reinterpret_cast<uint8_t*>(buffer), reinterpret_cast<uint8_t*>(buffer) + length);
    memcpy(reinterpret_cast<void*>(idp), c.id.data(), 16);
    p->second.clients.push_back(std::move(c));
    sync_policy_readiness(fd, p->second);
    return Sys::ok();
  }
  if (op == 5) {
    Bytes b(4 + p->second.clients.size() * 16);
    put<uint32_t>(b, 0, p->second.clients.size());
    size_t at = 4; for (const auto& c : p->second.clients) { memcpy(b.data() + at, c.id.data(), 16); at += 16; }
    if (length < b.size()) return Sys::fail(d::EINVAL_);
    if (!writable(buffer, b.size())) return Sys::fail(d::EFAULT_);
    memcpy(reinterpret_cast<void*>(buffer), b.data(), b.size()); return Sys::ok(b.size());
  }
  if (!client) return Sys::fail(d::ENOENT_);
  if (op == 11) { // COPY_ROUTE_STATISTICS, struct necp_stat_counts is 72 bytes.
    if (length < 72) return Sys::fail(d::EINVAL_);
    if (!writable(buffer, 72)) return Sys::fail(d::EFAULT_);
    // Android owns the actual route and provides no per-client rt_stats object.
    // Match XNU's explicit zero-initialized result for an absent rt_stats;
    // never invent counters, connection successes, route flags, or RTT samples.
    memset(reinterpret_cast<void*>(buffer), 0, 72);
    return Sys::ok();
  }
  if (op == 17) { // Ordinary socket flow registration; no nexus/agent emulation.
    if (flow_id || length < 36 || length > 240) return Sys::fail(d::EINVAL_);
    if (!writable(buffer, length)) return Sys::fail(d::EFAULT_);
    auto* request = reinterpret_cast<uint8_t*>(buffer);
    uint16_t flags = load<uint16_t>(request + 32), stats = load<uint16_t>(request + 34);
    if (stats > (length - 36) / 24 || (flags & ~0x7fu)) return Sys::fail(d::EINVAL_);
    if (std::any_of(request, request + 16, [](uint8_t v) { return v != 0; }) || (flags & 0x7c))
      return Sys::fail(d::ENOTSUP_); // Agent/override/delegated flows need their actual provider.
    if (client->flows.size() >= 128) return Sys::fail(d::ENOMEM_);
    std::array<uint8_t, 16> registration{};
    if (getrandom(registration.data(), registration.size(), 0) != 16) return Sys::fail(d::EIO_);
    registration[9] |= 1;
    client->flows.push_back(registration);
    memcpy(request + 16, registration.data(), registration.size());
    uint16_t no_statistics = 0; memcpy(request + 34, &no_statistics, 2);
    if (length > 36) memset(request + 36, 0, length - 36);
    // Registration does not claim an assigned or connected transport. Android
    // socket operations determine that separately; optional kernel stats absent.
    return Sys::ok();
  }
  if (op == 18) {
    if (!flow_id) return Sys::fail(d::ENOENT_);
    auto& all = client->flows;
    all.erase(std::remove_if(all.begin(), all.end(), [&](const auto& f) {
      return !memcmp(f.data(), reinterpret_cast<void*>(idp), 16); }), all.end());
    return Sys::ok();
  }
  if (op == 2) {
    auto& all = p->second.clients;
    all.erase(std::remove_if(all.begin(), all.end(), [&](const Client& c) { return &c == client; }), all.end());
    sync_policy_readiness(fd, p->second);
    return Sys::ok();
  }
  Bytes result;
  if (op == 3) result = client->parameters;
  else if (op == 4 || op == 16 || op == 26) {
    if (op != 4 && !client->unread) return Sys::ok();
    result = policy_result(*client, route());
  } else return Sys::fail(d::ENOTSUP_);
  if (length < result.size()) return Sys::fail(d::EINVAL_);
  if (!writable(buffer, result.size())) return Sys::fail(d::EFAULT_);
  if (!result.empty()) memcpy(reinterpret_cast<void*>(buffer), result.data(), result.size());
  if (op == 4 || op == 16 || op == 26) {
    client->unread = false;
    sync_policy_readiness(fd, p->second);
  }
  return Sys::ok(result.size());
}
} // namespace

void net_state_closed(int fd) {
  Registry& state = registry();
  std::lock_guard<std::mutex> guard(state.lock);
  state.policies.erase(fd);
}

bool net_state_sysctl(const int* name, unsigned n, uint64_t oldp, uint64_t oldlenp,
                      uint64_t newp, uint64_t newlen, Sys* out) {
  if (n < 2 || name[0] != 4) return false;
  if (name[1] == 17 && n >= 6) { // CTL_NET, PF_ROUTE, protocol, AF, operation, ifindex
    if (newp || newlen) { *out = Sys::fail(d::EPERM_); return true; }
    if (name[4] == 3 || name[4] == 6) {
      *out = copyout(iflist(name[3], name[5], name[4] == 6, route()), oldp, oldlenp);
      return true;
    }
    // No user-owned route table exists: actual routing remains with Android.
    if (name[4] == 1 || name[4] == 2 || name[4] == 7) {
      *out = copyout({}, oldp, oldlenp); return true;
    }
  }
  return false;
}

bool net_state_call(Ctx&, int n, const uint64_t* a, Sys* out) {
  using namespace idroid::gen;
  if (descriptor_guard(n, a, out)) return true;
  if (n == B_necp_open) {
    int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (fd < 0) *out = Sys::fail(d::err(errno));
    else { Registry& state = registry(); std::lock_guard<std::mutex> guard(state.lock); state.policies[fd] = Policy{}; *out = Sys::ok(fd); }
    return true;
  }
  if (n == B_necp_client_action) { *out = action(a); return true; }
  if (n != B_ioctl) return false;
  uint32_t request = a[1]; uint64_t p = a[2];
  if (request == 0xc00c6924u) { // SIOCGIFCONF, {int len; void* buf} packed4
    if (!writable(p, 12)) { *out = Sys::fail(d::EFAULT_); return true; }
    uint32_t cap = load<uint32_t>(reinterpret_cast<void*>(p));
    uint64_t buffer = load<uint64_t>(reinterpret_cast<void*>(p + 4));
    Route r = route(); Bytes bytes;
    for (unsigned i : {1u, kInterfaceIndex}) {
      if (i == kInterfaceIndex && !r.v4) continue;
      size_t at = bytes.size(); bytes.resize(at + 32);
      strcpy(reinterpret_cast<char*>(bytes.data() + at), i == 1 ? "lo0" : "en0");
      const uint8_t loop[4] = {127, 0, 0, 1}; auto sa = ip4(i == 1 ? loop : r.ip4.data());
      memcpy(bytes.data() + at + 16, sa.data(), sa.size());
    }
    uint32_t count = buffer ? std::min<size_t>(cap / 32 * 32, bytes.size()) : bytes.size();
    if (buffer && !writable(buffer, count)) { *out = Sys::fail(d::EFAULT_); return true; }
    if (buffer && count) memcpy(reinterpret_cast<void*>(buffer), bytes.data(), count);
    memcpy(reinterpret_cast<void*>(p), &count, 4); *out = Sys::ok(); return true;
  }
  switch (request) {
    case 0xc0206911u: // SIOCGIFFLAGS
    case 0xc0206921u: // SIOCGIFADDR
    case 0xc0206922u: // SIOCGIFDSTADDR
    case 0xc0206923u: // SIOCGIFBRDADDR
    case 0xc0206925u: // SIOCGIFNETMASK
    case 0xc0206933u: { // SIOCGIFMTU
      if (!writable(p, 32)) { *out = Sys::fail(d::EFAULT_); return true; }
      unsigned index = interface_index(reinterpret_cast<char*>(p));
      Route r = route();
      if (!index || (index == kInterfaceIndex && !r.v4 && !r.v6)) { *out = Sys::fail(d::ENXIO_); return true; }
      if (request == 0xc0206911u) {
        uint16_t flags = index == 1 ? kLoopFlags : kNetFlags;
        memcpy(reinterpret_cast<void*>(p + 16), &flags, 2);
      } else if (request == 0xc0206933u) {
        uint32_t mtu = index == 1 ? 16384 : r.mtu;
        memcpy(reinterpret_cast<void*>(p + 16), &mtu, 4);
      } else if (request == 0xc0206921u || request == 0xc0206925u) {
        if (index == kInterfaceIndex && !r.v4) { *out = Sys::fail(d::err(EADDRNOTAVAIL)); return true; }
        const uint8_t loop[4] = {127, 0, 0, 1}, loopmask[4] = {255, 0, 0, 0}, full[4] = {255, 255, 255, 255};
        auto bytes = ip4(request == 0xc0206925u ? (index == 1 ? loopmask : full) : (index == 1 ? loop : r.ip4.data()));
        memcpy(reinterpret_cast<void*>(p + 16), bytes.data(), bytes.size());
      } else { *out = Sys::fail(d::err(EADDRNOTAVAIL)); return true; }
      *out = Sys::ok(); return true;
    }
  }
  return false;
}
} // namespace idroid::trap
