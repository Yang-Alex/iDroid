// The guest network state must agree across getifaddrs, ioctls and NECP.
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <stdint.h>
#include <sys/sysctl.h>
#include <unistd.h>
static long bsd_call(unsigned number, uint64_t a0, uint64_t a1, uint64_t a2,
                     uint64_t a3, uint64_t a4, uint64_t a5) {
  register uint64_t x0 __asm__("x0") = a0, x1 __asm__("x1") = a1;
  register uint64_t x2 __asm__("x2") = a2, x3 __asm__("x3") = a3;
  register uint64_t x4 __asm__("x4") = a4, x5 __asm__("x5") = a5;
  register uint64_t x16 __asm__("x16") = number;
  unsigned carry;
  __asm__ volatile("svc #0x80\n\tcset %w1, cs" : "+r"(x0), "=r"(carry)
      : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x16) : "memory", "cc");
  if (carry) { errno = (int)x0; return -1; }
  return (long)x0;
}
static long policy_action(int fd, unsigned operation, void *id, size_t id_length,
                          void *buffer, size_t length) {
  return bsd_call(502, fd, operation, (uintptr_t)id, id_length, (uintptr_t)buffer, length);
}
static int failures;
static void expect(int value, const char *message) {
  printf("%s: %s (errno=%d)\n", value ? "ok" : "FAILED", message, errno);
  failures += !value;
}
static void readiness_tests(void) {
  int fd = (int)bsd_call(501, 0, 0, 0, 0, 0, 0);
  expect(fd >= 0, "NECP readiness descriptor");
  if (fd < 0) return;
  struct pollfd p = {fd, POLLIN, 0};
  unsigned char first[16], second[16], a[1024], b[1024];
  expect(poll(&p, 1, 20) == 0, "empty NECP descriptor is not readable");
  expect(!policy_action(fd, 1, first, 16, NULL, 0), "readiness registers first client");
  p.revents = 0;
  expect(poll(&p, 1, 20) == 1 && (p.revents & POLLIN), "new unread result makes NECP readable");
  long n = policy_action(fd, 4, first, 16, a, sizeof a);
  long m = policy_action(fd, 4, first, 16, b, sizeof b);
  expect(n > 0 && n == m && !memcmp(a, b, (size_t)n), "unchanged NECP result bytes remain stable");
  p.revents = 0;
  expect(poll(&p, 1, 20) == 0, "copying last unread result drains NECP readiness");
  expect(policy_action(fd, 16, first, 16, b, sizeof b) == 0,
         "explicit unchanged client has no updated result");
  expect(!policy_action(fd, 2, first, 16, NULL, 0), "remove read client");
  expect(!policy_action(fd, 1, first, 16, NULL, 0) &&
         !policy_action(fd, 1, second, 16, NULL, 0), "readiness registers two unread clients");
  expect(policy_action(fd, 16, first, 16, a, sizeof a) > 0, "copy first of two unread results");
  p.revents = 0;
  expect(poll(&p, 1, 20) == 1 && (p.revents & POLLIN), "second unread result preserves readiness");
  expect(!policy_action(fd, 2, second, 16, NULL, 0), "remove last unread client");
  p.revents = 0;
  expect(poll(&p, 1, 20) == 0, "removing last unread client drains NECP readiness");
  expect(!policy_action(fd, 2, first, 16, NULL, 0), "remove remaining read client");
  close(fd);
}
int main(void) {
  setbuf(stdout, NULL);
  readiness_tests();
  struct ifaddrs *interfaces = NULL;
  int r = getifaddrs(&interfaces), loop = 0, external = 0;
  expect(!r, "getifaddrs understands the Darwin route dump");
  if (!r) {
    for (struct ifaddrs *p = interfaces; p; p = p->ifa_next) {
      printf("interface %s flags=%#x family=%d\n", p->ifa_name, p->ifa_flags,
             p->ifa_addr ? p->ifa_addr->sa_family : -1);
      loop |= !strcmp(p->ifa_name, "lo0") && !!(p->ifa_flags & IFF_LOOPBACK);
      external |= !strcmp(p->ifa_name, "en0");
      if (p->ifa_addr && p->ifa_addr->sa_family == AF_INET && !(p->ifa_flags & IFF_POINTOPOINT))
        expect(p->ifa_broadaddr && p->ifa_broadaddr->sa_family == AF_INET,
               "IPv4 has the Darwin destination/broadcast field configd requires");
    }
    freeifaddrs(interfaces);
  }
  expect(loop, "loopback is enumerated");
  expect(if_nametoindex("lo0") == 1, "loopback index is stable");
  if (external) expect(if_nametoindex("en0") == 2, "default-route index is stable");
  char name[IF_NAMESIZE];
  expect(if_indextoname(1, name) && !strcmp(name, "lo0"), "index-to-name roundtrip");
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  expect(fd >= 0, "create ioctl socket");
  if (fd >= 0) {
    struct ifreq req = {0}; strcpy(req.ifr_name, "lo0");
    expect(!ioctl(fd, SIOCGIFFLAGS, &req) && (req.ifr_flags & IFF_LOOPBACK), "interface ioctl flags");
    strcpy(req.ifr_name, "missing0"); errno = 0;
    expect(ioctl(fd, SIOCGIFFLAGS, &req) == -1 && errno == ENXIO, "unknown interface is not invented");
    close(fd);
  }
  int mib[] = {CTL_NET, PF_ROUTE, 0, 0, NET_RT_IFLIST, 0};
  size_t required = 0;
  expect(!sysctl(mib, 6, NULL, &required, NULL, 0) && required >= 112, "route dump sizing");
  unsigned char guarded[10]; memset(guarded, 0xA5, sizeof guarded);
  size_t short_size = 4; errno = 0;
  r = sysctl(mib, 6, guarded + 3, &short_size, NULL, 0);
  expect(r == -1 && errno == ENOMEM && short_size == required && guarded[2] == 0xA5 && guarded[7] == 0xA5,
         "short route dump reports full size and preserves guard bytes");
  int policy = (int)bsd_call(501, 0, 0, 0, 0, 0, 0);
  expect(policy >= 0, "NECP policy descriptor");
  if (policy >= 0) {
    uint64_t cookie = 0x1020304050607080, wrong = cookie + 1;
    int saved_flags = 0;
    expect(!bsd_call(444, policy, 0, 0, (uintptr_t)&cookie, 3, (uintptr_t)&saved_flags),
           "Network.framework can guard its NECP descriptor");
    errno = 0;
    expect(close(policy) == -1 && errno == EPERM, "guard prevents accidental NECP close");
    errno = 0;
    expect(bsd_call(442, policy, (uintptr_t)&wrong, 0, 0, 0, 0) == -1 && errno == EPERM,
           "wrong NECP guard cannot close the descriptor");
    errno = 0;
    expect(dup(policy) == -1 && errno == EPERM, "guard prevents NECP duplication");
    expect(!bsd_call(444, policy, (uintptr_t)&cookie, 3, 0, 0, (uintptr_t)&saved_flags),
           "NECP guard removal restores descriptor flags");
    unsigned char uuid[16] = {0}, result[1024];
    r = (int)policy_action(policy, 1, uuid, sizeof uuid, NULL, 0);
    expect(!r, "NECP registers a client");
    expect(!(uuid[9] & 1), "client UUID uses the Darwin client discriminator");
    unsigned char wildcard[16] = {0};
    expect(policy_action(policy, 16, wildcard, sizeof wildcard, result, sizeof result) > 0,
           "zero UUID selects an unread NECP client");
    errno = 0;
    expect(policy_action(policy, 16, wildcard, sizeof wildcard, result, sizeof result) == -1 && errno == ENOENT,
           "empty wildcard queue does not invent an update");
    unsigned char statistics[76]; memset(statistics, 0xA5, sizeof statistics);
    expect(!policy_action(policy, 11, uuid, sizeof uuid, statistics, 72) && statistics[72] == 0xA5,
           "route statistics use the bounded native ABI");
    int any_stat = 0; for (unsigned i = 0; i < 72; ++i) any_stat |= statistics[i];
    expect(!any_stat, "absent Android per-client route counters do not fabricate measurements");
    uint32_t index = external ? 2 : 1;
    unsigned char details[120]; memset(details, 0xA5, sizeof details);
    expect(!policy_action(policy, 9, &index, sizeof index, details, 116) &&
           !strcmp((char*)details, external ? "en0" : "lo0") && details[116] == 0xA5,
           "NECP interface details are bounded and name the actual virtual interface");
    uint32_t copied_index; memcpy(&copied_index, details + 24, 4);
    expect(copied_index == index, "NECP interface detail index agrees with getifaddrs");
    index = 999;
    errno = 0;
    expect(policy_action(policy, 9, &index, sizeof index, details, 116) == -1 && errno == ENOENT,
           "NECP does not invent an unknown interface");
    unsigned char flow[36] = {0}, flowid[16];
    expect(!policy_action(policy, 17, uuid, sizeof uuid, flow, sizeof flow), "NECP registers an ordinary socket flow");
    memcpy(flowid, flow + 16, 16);
    expect((flowid[9] & 1) && memcmp(flowid, uuid, 16), "flow UUID is distinct with the Darwin flow discriminator");
    expect(policy_action(policy, 4, flowid, sizeof flowid, result, sizeof result) > 0,
           "registered flow can read its parent policy");
    expect(!policy_action(policy, 18, flowid, sizeof flowid, NULL, 0), "NECP removes a registered flow");
    errno = 0;
    expect(policy_action(policy, 4, flowid, sizeof flowid, result, sizeof result) == -1 && errno == ENOENT,
           "removed flow cannot read stale policy");
    r = (int)policy_action(policy, 4, uuid, sizeof uuid, result, sizeof result);
    expect(r > 0 && r < (int)sizeof result, "NECP returns a bounded TLV result");
    unsigned flags = 0; int found = 0;
    for (size_t at = 0; r > 0 && at + 5 <= (size_t)r;) {
      unsigned length; memcpy(&length, result + at + 1, 4);
      if (length > (size_t)r - at - 5) { expect(0, "NECP TLV bounds"); break; }
      if (result[at] == 7 && length == 4) { memcpy(&flags, result + at + 5, 4); found = 1; }
      at += 5 + length;
    }
    expect(found && !!(flags & 0x20) == !!external, "NECP satisfied state matches actual default route");
    expect(!(flags & 0x100000), "route state does not pretend to have verified Internet access");
    expect(!policy_action(policy, 2, uuid, sizeof uuid, NULL, 0), "NECP removes a client");
    errno = 0;
    expect(policy_action(policy, 4, uuid, sizeof uuid, result, sizeof result) == -1 && errno == ENOENT,
           "removed client cannot return stale results");
    expect(!bsd_call(444, policy, 0, 0, (uintptr_t)&cookie, 3, 0), "NECP guard can be reapplied");
    expect(!bsd_call(442, policy, (uintptr_t)&cookie, 0, 0, 0, 0), "matching guard closes NECP descriptor");
  }
  if (!failures) puts("done");
  return failures != 0;
}
