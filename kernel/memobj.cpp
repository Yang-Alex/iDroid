// SPDX-License-Identifier: GPL-3.0-or-later

#include "memobj.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <iterator>

#include "ipc.h"
#include "log.h"
#include "path.h"
#include "proc.h"
#include "shm.h"
#include "signals.h"
#include "vm.h"

namespace idroid::memobj {
namespace {

// An entry (a VM object, in XNU's terms) lives while a port names it or a process has it
// mapped. Ports are counted here; mappings are not (they end with munmap and with a
// process's death), so entries no port names are looked for in the processes' maps from
// time to time and the unmapped ones freed (collect()).
struct Entry {
  bool used;
  bool immutable;  // true => CoW snapshot (VM_COPY / vm_copy); clients always map MAP_PRIVATE
  int32_t owner;   // host pid of the process that made it
  int32_t ports;   // kernel-object ports naming it (and 1 while it is being made)
  uint64_t size;
  bool external;    // an already-shared file: never detach its existing aliases
  uint64_t generation;
  uint64_t device, inode, file_offset;
};

constexpr int kEntries = 4096;
constexpr uint64_t kCowMinSize = 64 * 1024;  // minimum size for zero-copy CoW snapshots
constexpr uint64_t kHostPage = 4096;

struct Table {
  shm::Lock lock;
  int32_t used;        // entries in use
  int32_t collect_at;  // collect when `used` reaches this
  uint64_t generation;
  char fd_service[108];
  Entry entries[kEntries];
};

Table* g;

// Android cannot pin a file with a hard link, or reopen another process's memfd
// through /proc. A namespace-local native process holds exported file objects and
// passes descriptors with SCM_RIGHTS. It has no guest code/state transitions and
// dies with the initial ikernel process, whose lifetime owns this namespace.
enum : uint32_t { kFdPut = 1, kFdGet = 2, kFdDrop = 3 };
struct FdRequest { uint32_t operation, index; uint64_t generation; };

ssize_t send_descriptor(int socket, const void* bytes, size_t length, int fd) {
  iovec io{const_cast<void*>(bytes), length};
  alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
  msghdr message{};
  message.msg_iov = &io; message.msg_iovlen = 1;
  if (fd >= 0) {
    message.msg_control = control; message.msg_controllen = sizeof control;
    cmsghdr* c = CMSG_FIRSTHDR(&message);
    c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fd, sizeof fd);
  }
  ssize_t result;
  do { result = sendmsg(socket, &message, MSG_NOSIGNAL); } while (result < 0 && errno == EINTR);
  return result;
}

ssize_t receive_descriptor(int socket, void* bytes, size_t length, int* descriptor) {
  iovec io{bytes, length};
  alignas(cmsghdr) char control[CMSG_SPACE(4 * sizeof(int))] = {};
  msghdr message{};
  message.msg_iov = &io; message.msg_iovlen = 1;
  message.msg_control = control; message.msg_controllen = sizeof control;
  ssize_t result;
  do { result = recvmsg(socket, &message, MSG_CMSG_CLOEXEC); } while (result < 0 && errno == EINTR);
  *descriptor = -1;
  for (cmsghdr* c = CMSG_FIRSTHDR(&message); result >= 0 && c; c = CMSG_NXTHDR(&message, c)) {
    if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS || c->cmsg_len < CMSG_LEN(0)) continue;
    size_t count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
    const int* fds = reinterpret_cast<const int*>(CMSG_DATA(c));
    for (size_t i = 0; i < count; ++i) {
      if (*descriptor < 0 && !(message.msg_flags & (MSG_TRUNC | MSG_CTRUNC))) *descriptor = fds[i];
      else close(fds[i]);
    }
  }
  if (message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) { errno = EINVAL; return -1; }
  return result;
}

socklen_t fd_service_address(sockaddr_un* address) {
  memset(address, 0, sizeof *address);
  address->sun_family = AF_UNIX;
  size_t length = strlen(g->fd_service);
  memcpy(address->sun_path + 1, g->fd_service, length);
  return static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + length);
}

void fd_service_loop(int listener, pid_t parent) {
  if (getppid() != parent) _exit(0);
  prctl(PR_SET_NAME, "iDroid-memfd", 0, 0, 0);
  sigset_t signals;
  sigemptyset(&signals); sigaddset(&signals, kDumpSignal); sigaddset(&signals, kSuspendSignal);
  sigprocmask(SIG_BLOCK, &signals, nullptr);
  for (int fd = 0; fd <= kLogFd; ++fd) if (fd != listener) close(fd);
  int stored[kEntries];
  uint64_t generations[kEntries] = {};
  std::fill(std::begin(stored), std::end(stored), -1);
  while (true) {
    // PDEATHSIG is tied to the creating Linux thread, not its process. A thread
    // ending reparents us to another thread in the same TGID; only namespace
    // process exit changes getppid(). Poll also bounds idle teardown latency.
    if (getppid() != parent) _exit(0);
    pollfd readiness{listener, POLLIN, 0};
    int ready = poll(&readiness, 1, 100);
    if (getppid() != parent) _exit(0);
    if (ready < 0) { if (errno == EINTR) continue; _exit(1); }
    if (!ready) continue;
    if (!(readiness.revents & POLLIN)) _exit(1);
    int socket = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
    if (socket < 0) { if (errno == EINTR) continue; _exit(1); }
    timeval limit{2, 0};
    setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);
    ucred credentials{}; socklen_t size = sizeof credentials;
    if (getsockopt(socket, SOL_SOCKET, SO_PEERCRED, &credentials, &size) != 0 || credentials.uid != getuid()) {
      close(socket); continue;
    }
    FdRequest request{}; int received = -1, outgoing = -1, error = 0;
    ssize_t got = receive_descriptor(socket, &request, sizeof request, &received);
    if (got != sizeof request || !request.index || request.index >= kEntries || !request.generation) error = EINVAL;
    else if (request.operation == kFdPut && received >= 0) {
      if (stored[request.index] >= 0) close(stored[request.index]);
      stored[request.index] = received; received = -1;
      generations[request.index] = request.generation;
    } else if (request.operation == kFdGet && generations[request.index] == request.generation && stored[request.index] >= 0) {
      outgoing = stored[request.index];
    } else if (request.operation == kFdDrop) {
      if (generations[request.index] == request.generation && stored[request.index] >= 0) {
        close(stored[request.index]); stored[request.index] = -1; generations[request.index] = 0;
      }
    } else error = ENOENT;
    if (received >= 0) close(received);
    (void)send_descriptor(socket, &error, sizeof error, error ? -1 : outgoing);
    close(socket);
  }
}

void start_fd_service() {
  if (g->fd_service[0]) return;
  int listener = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (listener < 0) return;
  snprintf(g->fd_service, sizeof g->fd_service - 1, "idroid-mem-%d", getpid());
  sockaddr_un address{};
  socklen_t length = fd_service_address(&address);
  if (bind(listener, reinterpret_cast<sockaddr*>(&address), length) != 0 || listen(listener, 64) != 0) {
    close(listener); g->fd_service[0] = 0; return;
  }
  pid_t parent = getpid(), child = ::fork();
  if (!child) fd_service_loop(listener, parent);
  close(listener);
  if (child < 0) g->fd_service[0] = 0;
  else ILOG(kVm, "memory-entry fd service host pid %d", child);
}

int fd_service(uint32_t operation, uint32_t index, uint64_t generation, int send_fd = -1) {
  if (!g->fd_service[0]) { errno = ENOTSUP; return -1; }
  int socket = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (socket < 0) return -1;
  timeval limit{2, 0};
  setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
  setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);
  sockaddr_un address{};
  socklen_t length = fd_service_address(&address);
  FdRequest request{operation, index, generation};
  int error = 0, received = -1;
  bool ok = connect(socket, reinterpret_cast<sockaddr*>(&address), length) == 0 &&
      send_descriptor(socket, &request, sizeof request, send_fd) == sizeof request &&
      receive_descriptor(socket, &error, sizeof error, &received) == sizeof error && !error;
  int saved = error ? error : errno;
  close(socket);
  if (!ok || (operation == kFdGet && received < 0)) {
    if (received >= 0) close(received);
    errno = saved ? saved : EIO; return -1;
  }
  if (operation == kFdGet) return received;
  if (received >= 0) close(received);
  return 0;
}

// Per-process cache of memory-entry mappings and write-protected CoW snapshot ranges.
// Protected by an async-signal-safe spinlock that is NEVER held across guest memory
// dereferences, so on_write_fault() can safely acquire it from SIGSEGV context.
struct LocalMap {
  uint64_t lo, hi;
  int entry_id;       // > 0: mem-<entry_id>; 0: transient write-guard during snapshot copy
  uint64_t file_off;  // offset into mem-<entry_id>
  int orig_prot;      // logical guest protection
  bool cow_ro;        // true => host mapping is write-protected (orig_prot & ~PROT_WRITE)
  bool shared;        // true => MAP_SHARED on mutable mem-<entry_id>
  bool immutable;     // true => entry_id is an immutable CoW snapshot
};

constexpr int kLocalMaps = 512;
LocalMap g_local[kLocalMaps];
int g_local_used = 0;
std::atomic_flag g_local_lock = ATOMIC_FLAG_INIT;
std::atomic<uint32_t> g_local_count{0};
std::atomic<uint32_t> g_cow_count{0};

struct LocalGuard {
  LocalGuard() { while (g_local_lock.test_and_set(std::memory_order_acquire)) {} }
  ~LocalGuard() { g_local_lock.clear(std::memory_order_release); }
};

inline void erase_slot_locked(int i) {
  if (i < 0 || i >= g_local_used) return;
  if (g_local[i].cow_ro) g_cow_count.fetch_sub(1, std::memory_order_relaxed);
  --g_local_used;
  if (i < g_local_used) g_local[i] = g_local[g_local_used];
  g_local[g_local_used] = {};
  g_local_count.store(static_cast<uint32_t>(g_local_used), std::memory_order_relaxed);
}

bool insert_slot_locked(const LocalMap& m) {
  if (g_local_used >= kLocalMaps) {
    // Evict a non-write-protected entry (safe: only loses fast-path reuse hint).
    int victim = -1;
    for (int i = 0; i < g_local_used; ++i) {
      if (!g_local[i].cow_ro) {
        victim = i;
        break;
      }
    }
    if (victim < 0) return false;
    erase_slot_locked(victim);
  }
  g_local[g_local_used++] = m;
  g_local_count.store(static_cast<uint32_t>(g_local_used), std::memory_order_relaxed);
  if (m.cow_ro) g_cow_count.fetch_add(1, std::memory_order_relaxed);
  return true;
}

// Removes or splits any LocalMap overlapping [lo, hi). If splitting a cow_ro entry cannot
// allocate a slot for the surviving right tail, unprotects that tail so no writable page
// is ever left write-protected without a LocalMap entry.
void remove_overlap_locked(uint64_t lo, uint64_t hi) {
  if (hi <= lo || g_local_used == 0) return;
  for (int i = g_local_used - 1; i >= 0; --i) {
    if (i >= g_local_used) continue;
    LocalMap& m = g_local[i];
    if (m.hi <= lo || m.lo >= hi) continue;
    if (lo <= m.lo && hi >= m.hi) {
      erase_slot_locked(i);
    } else if (lo <= m.lo) {
      uint64_t delta = hi - m.lo;
      m.lo = hi;
      m.file_off += delta;
    } else if (hi >= m.hi) {
      m.hi = lo;
    } else {
      LocalMap right = m;
      right.lo = hi;
      right.file_off += (hi - m.lo);
      m.hi = lo;
      if (!insert_slot_locked(right) && right.cow_ro && (right.orig_prot & PROT_WRITE)) {
        mprotect(reinterpret_cast<void*>(right.lo), right.hi - right.lo, right.orig_prot);
      }
    }
  }
}

void ensure_table() {
  // The first use happens in the first process (launchd) before any fork that needs it;
  // creating it later in a child would not be seen by the others.
  static bool done = false;
  if (done) return;
  done = true;
  if (!g) g = shm::make<Table>();
}

// Entries live in files beside the guest root, so every process can open them by name
// (another process's memfd cannot be reopened through /proc under Android's policy).
void file_of(int i, char* out, size_t cap) {
  snprintf(out, cap, "%s/mem-%d", path::shm_dir(), i);
}

// An fd for entry i in this process.
int fd_for(int i, bool rdonly = false) {
  Entry e;
  {
    shm::Hold h(g->lock);
    e = g->entries[i];
  }
  if (!e.used) return -1;
  if (e.external) return fd_service(kFdGet, i, e.generation);
  char p[path::kMax + 64];
  file_of(i, p, sizeof p);
  int fd = open(p, (rdonly ? O_RDONLY : O_RDWR) | O_CLOEXEC);
  if (fd < 0) logf("ikernel: memory entry %d: open %s: %s", i, p, strerror(errno));
  return fd;
}

// Frees entry i: its file goes; pages still mapped somewhere stay with those mappings.
// Lock held.
void free_entry(int i) {
  if (g->entries[i].external) {
    (void)fd_service(kFdDrop, i, g->entries[i].generation);
    g->entries[i].used = false;
    g->used--;
    return;
  }
  char p[path::kMax + 64];
  file_of(i, p, sizeof p);
  unlink(p);
  g->entries[i].used = false;
  g->used--;
}

// Frees the entries that no port names and no process maps. Lock held.
void collect() {
  static bool mapped[kEntries];
  memset(mapped, 0, sizeof mapped);
  int32_t pids[1024];
  int n = proc::host_pids(pids, 1024);
  static thread_local char chunk[64 << 10];
  static thread_local char line[1024];
  bool complete = true;
  // External objects retain their original inode, not a mem-<id> pathname.
  // Sort once per collection; each VMA lookup is logarithmic, not entries*VMAs.
  struct FileRef { uint64_t device, inode; int index; };
  static FileRef files[kEntries];
  int nfiles = 0;
  for (int i = 1; i < kEntries; ++i)
    if (g->entries[i].used && g->entries[i].external)
      files[nfiles++] = {g->entries[i].device, g->entries[i].inode, i};
  auto less = [](const FileRef& a, const FileRef& b) {
    return a.device < b.device || (a.device == b.device && a.inode < b.inode);
  };
  std::sort(files, files + nfiles, less);
  auto note_mapping = [&](const char* record) {
    if (const char* m = strstr(record, "/.ikernel-shm/mem-")) {
      int id = atoi(m + strlen("/.ikernel-shm/mem-"));
      if (id > 0 && id < kEntries) mapped[id] = true;
    }
    if (!nfiles) return;
    unsigned major = 0, minor = 0;
    unsigned long long inode = 0;
    if (sscanf(record, "%*s %*s %*s %x:%x %llu", &major, &minor, &inode) != 3) return;
    FileRef key{static_cast<uint64_t>(makedev(major, minor)), inode, 0};
    for (auto* f = std::lower_bound(files, files + nfiles, key, less);
         f != files + nfiles && f->device == key.device && f->inode == key.inode; ++f)
      mapped[f->index] = true;
  };
  for (int k = 0; k < n && complete; ++k) {
    char p[64];
    snprintf(p, sizeof p, "/proc/%d/maps", pids[k]);
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
      // Gone is fine; a process that cannot be looked at may map anything.
      if (errno != ENOENT && errno != ESRCH) complete = false;
      continue;
    }
    size_t ll = 0;
    ssize_t got;
    while ((got = read(fd, chunk, sizeof chunk)) > 0) {
      for (ssize_t j = 0; j < got; ++j) {
        if (chunk[j] != '\n') {
          if (ll < sizeof line - 1) line[ll++] = chunk[j];
          continue;
        }
        line[ll] = 0;
        ll = 0;
        note_mapping(line);
      }
    }
    if (ll > 0) {
      line[ll] = 0;
      note_mapping(line);
    }
    close(fd);
  }
  int freed = 0;
  if (complete)
    for (int i = 1; i < kEntries; ++i)
      if (g->entries[i].used && __atomic_load_n(&g->entries[i].ports, __ATOMIC_ACQUIRE) <= 0 && !mapped[i]) {
        free_entry(i);
        ++freed;
      }
  // Next time when as many again have been made (a scan reads every process's maps).
  g->collect_at = g->used * 2 < 1024 ? 1024 : g->used * 2;
  if (g->collect_at > kEntries - 64) g->collect_at = kEntries - 64;
  ILOG(kVm, "memory entries: %d freed, %d in use%s", freed, g->used, complete ? "" : " (a process could not be read)");
}

// One more port names entry i. False if there is no such entry (any more).
bool retain(int i, bool* is_immutable = nullptr) {
  shm::Hold h(g->lock);
  if (i <= 0 || i >= kEntries || !g->entries[i].used) return false;
  __atomic_add_fetch(&g->entries[i].ports, 1, __ATOMIC_ACQ_REL);
  if (is_immutable) *is_immutable = g->entries[i].immutable;
  return true;
}

uint32_t port_for(int i) { return ipc::kobject_port(mig::Kobj::kMemEntry, static_cast<uint64_t>(i)); }

int new_backing(uint64_t len, int* index, bool immutable, int external_fd = -1, uint64_t file_offset = 0) {
  struct stat external{};
  if (external_fd >= 0 && fstat(external_fd, &external) != 0) return -1;
  int idx;
  {
    shm::Hold h(g->lock);
    if (g->collect_at == 0) g->collect_at = 1024;
    if (g->used >= g->collect_at) collect();
    idx = -1;
    for (int pass = 0; pass < 2 && idx < 0; ++pass) {
      for (int i = 1; i < kEntries; ++i)
        if (!g->entries[i].used) {
          Entry e{};
          e.used = true; e.immutable = immutable; e.owner = getpid(); e.ports = 1; e.size = len;
          e.external = external_fd >= 0; e.generation = ++g->generation;
          e.device = external.st_dev; e.inode = external.st_ino; e.file_offset = file_offset;
          g->entries[i] = e;
          idx = i;
          break;
        }
      if (idx < 0 && pass == 0) collect();
    }
    if (idx >= 0) g->used++;
  }
  if (idx < 0) {
    logf("ikernel: out of memory entries");
    errno = ENOMEM;
    return -1;
  }
  if (external_fd >= 0) {
    int fd = -1;
    if (fd_service(kFdPut, idx, g->entries[idx].generation, external_fd) == 0)
      fd = fcntl(external_fd, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) { shm::Hold h(g->lock); free_entry(idx); return -1; }
    *index = idx;
    return fd;
  }
  char p[path::kMax + 64];
  mkdir(path::shm_dir(), 0777);
  file_of(idx, p, sizeof p);
  int fd = open(p, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0 || ftruncate(fd, static_cast<off_t>(len)) != 0) {
    int error = errno;
    logf("ikernel: memory entry %d of %llu bytes: %s", idx, (unsigned long long)len, strerror(errno));
    if (fd >= 0) close(fd);
    shm::Hold h(g->lock);
    free_entry(idx);
    errno = error;
    return -1;
  }
  *index = idx;
  return fd;
}

// Bulk copy from guest memory into a zeroed destination buffer via process_vm_readv:
// readable contiguous spans copy in a single syscall; any unreadable page (e.g. a file
// mapping past its EOF) is skipped and stays zero without faulting the kernel.
void safe_copy_from_guest(void* dst, uint64_t src, uint64_t len, int log_idx) {
  const pid_t self = getpid();
  uint64_t off = 0;
  while (off < len) {
    uint64_t rem = len - off;
    struct iovec local{static_cast<uint8_t*>(dst) + off, rem};
    struct iovec remote{reinterpret_cast<void*>(src + off), rem};
    ssize_t got = process_vm_readv(self, &local, 1, &remote, 1, 0);
    if (got > 0) {
      off += static_cast<uint64_t>(got);
      if (off < len) {
        // Partial read stopped at an unreadable host page; advance past it.
        uint64_t skip = kHostPage - (off & (kHostPage - 1));
        if (skip > len - off) skip = len - off;
        ILOG(kVm, "memory entry %d: page %#llx unreadable, left zero", log_idx,
             (unsigned long long)(src + off));
        off += skip;
      }
    } else {
      uint64_t skip = kHostPage - (off & (kHostPage - 1));
      if (skip > len - off) skip = len - off;
      ILOG(kVm, "memory entry %d: page %#llx unreadable, left zero", log_idx,
           (unsigned long long)(src + off));
      off += skip;
    }
  }
}

// One line of /proc/self/maps: the host mapping containing an address.
struct MapInfo {
  uint64_t lo, hi, offset;
  uint64_t device, inode;
  int prot;
  bool shared;
  char path[path::kMax];
};

// Streaming /proc/self/maps lookup with early exit once lo > addr (no 4 MiB mmap).
bool map_info(uint64_t addr, MapInfo* out) {
  int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  static thread_local char chunk[64 << 10];
  static thread_local char line[1024];
  size_t ll = 0;
  bool found = false, past = false;
  ssize_t got;
  auto parse_line = [&]() {
    line[ll] = 0;
    ll = 0;
    unsigned long long lo = 0, hi = 0, off = 0;
    char perms[8] = {};
    int pos = 0; unsigned major = 0, minor = 0; unsigned long long inode = 0;
    if (sscanf(line, "%llx-%llx %7s %llx %x:%x %llu%n", &lo, &hi, perms, &off, &major, &minor, &inode, &pos) < 7) return;
    if (lo > addr) { past = true; return; }
    if (addr >= lo && addr < hi) {
      out->lo = lo;
      out->hi = hi;
      out->offset = off;
      out->device = makedev(major, minor); out->inode = inode;
      out->prot = (perms[0] == 'r' ? PROT_READ : 0) | (perms[1] == 'w' ? PROT_WRITE : 0) |
                  (perms[2] == 'x' ? PROT_EXEC : 0);
      out->shared = perms[3] == 's';
      const char* p = line + pos;
      while (*p == ' ') ++p;
      snprintf(out->path, sizeof out->path, "%s", p);
      found = true;
    }
  };
  while (!found && !past && (got = read(fd, chunk, sizeof chunk)) > 0) {
    for (ssize_t i = 0; i < got && !found && !past; ++i) {
      if (chunk[i] != '\n') {
        if (ll < sizeof line - 1) line[ll++] = chunk[i];
        continue;
      }
      parse_line();
    }
  }
  if (!found && !past && ll > 0) parse_line();
  close(fd);
  return found;
}

// Pin the actual shared file, including an unlinked file whose descriptor is
// still open here. Never replace a live shared mapping with a copied object.
int fd_of_mapping(const MapInfo& mapping) {
  auto matches = [&](int fd) {
    struct stat st{};
    return fd >= 0 && fstat(fd, &st) == 0 && static_cast<uint64_t>(st.st_dev) == mapping.device &&
        static_cast<uint64_t>(st.st_ino) == mapping.inode &&
        (!(mapping.prot & PROT_WRITE) || (fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDWR);
  };
  {
    shm::Hold hold(g->lock);
    for (int i = 1; i < kEntries; ++i) {
      const Entry& e = g->entries[i];
      if (!e.used || !e.external || e.device != mapping.device || e.inode != mapping.inode) continue;
      int fd = fd_service(kFdGet, i, e.generation);
      if (matches(fd)) return fd;
      if (fd >= 0) close(fd);
    }
  }
  if (mapping.path[0] == '/') {
    int fd = open(mapping.path, ((mapping.prot & PROT_WRITE) ? O_RDWR : O_RDONLY) | O_CLOEXEC);
    if (matches(fd)) return fd;
    if (fd >= 0) close(fd);
  }
  if (DIR* directory = opendir("/proc/self/fd")) {
    int found = -1;
    while (dirent* entry = readdir(directory)) {
      char* end = nullptr;
      long fd = strtol(entry->d_name, &end, 10);
      if (*end || fd < 0 || fd > INT_MAX || fd == dirfd(directory)) continue;
      if (matches(static_cast<int>(fd))) { found = fcntl(fd, F_DUPFD_CLOEXEC, 0); if (found >= 0) break; }
    }
    closedir(directory);
    if (found >= 0) return found;
  }
  char file[96];
  snprintf(file, sizeof file, "/proc/self/map_files/%llx-%llx",
           (unsigned long long)mapping.lo, (unsigned long long)mapping.hi);
  int fd = open(file, ((mapping.prot & PROT_WRITE) ? O_RDWR : O_RDONLY) | O_CLOEXEC);
  if (matches(fd)) return fd;
  if (fd >= 0) close(fd);
  return -1;
}

// A Linux MAP_PRIVATE view of a mutable shared file is not a Mach COPYTRUE
// snapshot: writes through other shared aliases can still change clean pages.
// Freeze the bytes in a distinct immutable object, retaining sparse zero pages.
int snapshot_file(int source, uint64_t offset, uint64_t len, int* index) {
  struct stat information{};
  if (fstat(source, &information) != 0 || information.st_size < 0) return -1;
  const uint64_t file_size = static_cast<uint64_t>(information.st_size);
  const uint64_t last_page = vm::round_up(file_size);
  // A valid file mapping includes zero-fill after EOF in its final page. Those
  // bytes are not readable with pread, and must not be added to the source file.
  // Do not treat an arbitrary missing page or real read error as such a tail.
  if (offset > last_page || len > last_page - offset) { errno = EINVAL; return -1; }
  int fd = new_backing(len, index, true);
  if (fd < 0) return -1;
  alignas(16) uint8_t bytes[vm::kPage];
  static const uint8_t zeros[vm::kPage] = {};
  bool good = true;
  for (uint64_t at = 0; good && at < len; at += sizeof bytes) {
    size_t count = std::min<uint64_t>(sizeof bytes, len - at), read_at = 0;
    uint64_t source_at = offset + at;
    size_t data = source_at < file_size ? std::min<uint64_t>(count, file_size - source_at) : 0;
    memset(bytes, 0, count);
    while (read_at < data) {
      ssize_t got = pread(source, bytes + read_at, data - read_at, source_at + read_at);
      if (got < 0 && errno == EINTR) continue;
      if (got <= 0) { if (!got) errno = EIO; good = false; break; }
      read_at += static_cast<size_t>(got);
    }
    if (!good || !memcmp(bytes, zeros, count)) continue;
    size_t written = 0;
    while (written < count) {
      ssize_t n = pwrite(fd, bytes + written, count - written, at + written);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) { if (!n) errno = EIO; good = false; break; }
      written += static_cast<size_t>(n);
    }
  }
  if (good) return fd;
  int error = errno;
  ILOG(kMissing, "memory-entry COPYTRUE snapshot failed: file %#llx offset %#llx size %#llx errno %d",
       (unsigned long long)file_size, (unsigned long long)offset, (unsigned long long)len, error);
  close(fd);
  port_gone(*index);
  errno = error;
  return -1;
}

// Fast lookup of a local memory-entry mapping covering [addr, addr + len).
bool find_local_covering(uint64_t addr, uint64_t len, LocalMap* out) {
  if (g_local_count.load(std::memory_order_relaxed) == 0) return false;
  LocalGuard lg;
  for (int i = 0; i < g_local_used; ++i) {
    const LocalMap& m = g_local[i];
    if (m.entry_id > 0 && m.lo <= addr && addr + len <= m.hi) {
      *out = m;
      return true;
    }
  }
  return false;
}

// Atomically registers a transient write-guard for [addr, addr + len) so any concurrent
// write while snapshotting flips the guard off (via on_write_fault). Returns true if the
// guard was installed and the range is now read-only.
bool begin_cow_guard(uint64_t addr, uint64_t len, int orig_prot) {
  LocalGuard lg;
  remove_overlap_locked(addr, addr + len);
  LocalMap m{addr, addr + len, 0, 0, orig_prot, true, false, true};
  if (!insert_slot_locked(m)) return false;
  if (orig_prot & PROT_WRITE) {
    if (mprotect(reinterpret_cast<void*>(addr), len, orig_prot & ~PROT_WRITE) != 0) {
      remove_overlap_locked(addr, addr + len);
      return false;
    }
  }
  return true;
}

// Finalizes a cow_guard into a real MAP_PRIVATE | PROT_READ mapping on mem-<idx> if no
// concurrent write invalidated the guard during the snapshot copy.
void commit_cow_guard(uint64_t addr, uint64_t len, int idx, int fd, int orig_prot) {
  LocalGuard lg;
  int slot = -1;
  for (int i = 0; i < g_local_used; ++i) {
    if (g_local[i].lo == addr && g_local[i].hi == addr + len && g_local[i].entry_id == 0 && g_local[i].cow_ro) {
      slot = i;
      break;
    }
  }
  if (slot < 0) return;  // Concurrent writer already dirtied and unprotected the range.
  int ro_prot = orig_prot & ~PROT_WRITE;
  void* r = mmap(reinterpret_cast<void*>(addr), len, ro_prot, MAP_PRIVATE | MAP_FIXED, fd, 0);
  if (r == MAP_FAILED) {
    erase_slot_locked(slot);
    if (orig_prot & PROT_WRITE) mprotect(reinterpret_cast<void*>(addr), len, orig_prot);
    return;
  }
  g_local[slot].entry_id = idx;
  g_local[slot].file_off = 0;
  g_local[slot].immutable = true;
}

void abort_cow_guard(uint64_t addr, uint64_t len) {
  LocalGuard lg;
  for (int i = 0; i < g_local_used; ++i) {
    if (g_local[i].lo == addr && g_local[i].hi == addr + len && g_local[i].entry_id == 0 && g_local[i].cow_ro) {
      int orig = g_local[i].orig_prot;
      erase_slot_locked(i);
      if (orig & PROT_WRITE) mprotect(reinterpret_cast<void*>(addr), len, orig);
      return;
    }
  }
}

// Fallback /proc/self/maps check for a shared mem-* mapping (only needed if LocalMap
// missed, e.g. after eviction on an unusually huge process).
int entry_backing_maps(uint64_t addr, uint64_t len) {
  MapInfo mi;
  if (!map_info(addr, &mi)) return -1;
  // Returning only an object id is valid solely at that object's offset zero.
  // Subrange exports need a retained view with their actual file offset below.
  if (!mi.shared || len > mi.hi - addr || mi.offset + (addr - mi.lo) != 0) return -1;
  const char* m = strstr(mi.path, "/.ikernel-shm/mem-");
  return m && !strstr(m, "(deleted)") ? atoi(m + strlen("/.ikernel-shm/mem-")) : -1;
}

}  // namespace

void init() { ensure_table(); start_fd_service(); }

void* map_shared_anonymous(uint64_t addr, uint64_t len, int prot, bool no_reserve) {
  if (!len || (addr & (vm::kPage - 1)) || (len & (vm::kPage - 1)) || !vm::range_allocatable(addr, len)) {
    errno = EINVAL;
    return MAP_FAILED;
  }
  ensure_table();
  int index = -1;
  int fd = new_backing(len, &index, false);
  if (fd < 0) return MAP_FAILED;
  // An implicit Linux MAP_SHARED|ANONYMOUS object has no recoverable descriptor
  // under Android's /proc policy. Own the backing from creation, before any
  // inherited alias or Mach entry names it; never replace it with a copy later.
  void* result = mmap(reinterpret_cast<void*>(addr), len, prot,
      MAP_FIXED | MAP_SHARED | (no_reserve ? MAP_NORESERVE : 0), fd, 0);
  int error = errno;
  close(fd);
  if (result != MAP_FAILED) {
    LocalGuard guard;
    remove_overlap_locked(addr, addr + len);
    insert_slot_locked({addr, addr + len, index, 0, prot, false, true, false});
  }
  {
    // A collector that scanned maps before this mmap must still see our pin.
    // Drop it only after that locked scan completes, with the VMA now visible.
    shm::Hold hold(g->lock);
    port_gone(index); // no Mach port yet; live mappings keep the object through collect()
  }
  if (result == MAP_FAILED) errno = error;
  return result;
}

// Called with the IPC lock held: takes no lock of its own (an entry a port names is not
// freed under it, so the count is all that changes).
void port_gone(uint64_t index) {
  if (!g || index == 0 || index >= kEntries) return;
  __atomic_sub_fetch(&g->entries[index].ports, 1, __ATOMIC_ACQ_REL);
}

bool on_write_fault(uint64_t addr) {
  if (g_cow_count.load(std::memory_order_relaxed) == 0) return false;
  LocalGuard lg;
  for (int i = 0; i < g_local_used; ++i) {
    LocalMap& m = g_local[i];
    if (m.cow_ro && addr >= m.lo && addr < m.hi) {
      if (!(m.orig_prot & PROT_WRITE)) return false;
      uint64_t lo = m.lo, hi = m.hi;
      int prot = m.orig_prot;
      erase_slot_locked(i);
      mprotect(reinterpret_cast<void*>(lo), hi - lo, prot);
      return true;
    }
  }
  return false;
}

bool prepare_write(uint64_t addr, uint64_t len) {
  if (!len || g_cow_count.load(std::memory_order_relaxed) == 0) return false;
  uint64_t hi = addr + len;
  if (hi < addr) return false;
  bool changed = false;
  LocalGuard lg;
  for (int i = g_local_used - 1; i >= 0; --i) {
    LocalMap& m = g_local[i];
    if (m.cow_ro && (m.orig_prot & PROT_WRITE) && m.lo < hi && m.hi > addr) {
      uint64_t mlo = m.lo, mhi = m.hi;
      int prot = m.orig_prot;
      erase_slot_locked(i);
      mprotect(reinterpret_cast<void*>(mlo), mhi - mlo, prot);
      changed = true;
    }
  }
  return changed;
}

void on_unmap(uint64_t addr, uint64_t len) {
  if (!len || g_local_count.load(std::memory_order_relaxed) == 0) return;
  LocalGuard lg;
  remove_overlap_locked(addr, addr + len);
}

void on_protect(uint64_t addr, uint64_t len, int new_prot) {
  if (!len || g_local_count.load(std::memory_order_relaxed) == 0) return;
  uint64_t lo = addr, hi = addr + len;
  LocalGuard lg;
  if ((new_prot & PROT_WRITE) || !(new_prot & PROT_READ)) {
    // Becoming writable (may be dirtied without faulting) or unreadable: drop CoW/shared tracking.
    remove_overlap_locked(lo, hi);
    return;
  }
  // Remaining read-only (PROT_READ or PROT_READ|PROT_EXEC): keep cow_ro clean, update orig_prot.
  for (int i = g_local_used - 1; i >= 0; --i) {
    if (i >= g_local_used) continue;
    LocalMap& m = g_local[i];
    if (m.hi <= lo || m.lo >= hi) continue;
    if (lo <= m.lo && hi >= m.hi) {
      m.orig_prot = new_prot;
    } else {
      // Partial protect: remove and re-insert split pieces with updated orig_prot.
      LocalMap orig = m;
      erase_slot_locked(i);
      if (orig.lo < lo) {
        LocalMap left = orig;
        left.hi = lo;
        if (!insert_slot_locked(left) && left.cow_ro && (left.orig_prot & PROT_WRITE))
          mprotect(reinterpret_cast<void*>(left.lo), left.hi - left.lo, left.orig_prot);
      }
      LocalMap mid = orig;
      mid.lo = std::max(orig.lo, lo);
      mid.hi = std::min(orig.hi, hi);
      mid.file_off += (mid.lo - orig.lo);
      mid.orig_prot = new_prot;
      insert_slot_locked(mid);
      if (hi < orig.hi) {
        LocalMap right = orig;
        right.lo = hi;
        right.file_off += (hi - orig.lo);
        if (!insert_slot_locked(right) && right.cow_ro && (right.orig_prot & PROT_WRITE))
          mprotect(reinterpret_cast<void*>(right.lo), right.hi - right.lo, right.orig_prot);
      }
    }
  }
}

void reset_local() {
  // Called during exec (single-threaded after fork): clear the spinlock directly in case
  // another parent thread held it at the moment of fork(), matching vm::reset().
  g_local_lock.clear(std::memory_order_relaxed);
  memset(g_local, 0, sizeof g_local);
  g_local_used = 0;
  g_local_count.store(0, std::memory_order_relaxed);
  g_cow_count.store(0, std::memory_order_relaxed);
}

void reset_lock_after_fork() {
  g_local_lock.clear(std::memory_order_relaxed);
}

int logical_prot(uint64_t addr, int host_prot) {
  if (g_cow_count.load(std::memory_order_relaxed) == 0) return host_prot;
  LocalGuard lg;
  for (int i = 0; i < g_local_used; ++i) {
    const LocalMap& m = g_local[i];
    if (m.cow_ro && addr >= m.lo && addr < m.hi) return m.orig_prot;
  }
  return host_prot;
}

int vm_copy(uint64_t src, uint64_t size, uint64_t dst) {
  if (!size) return 0;
  if (!vm::range_in_guest(src, size) || !vm::range_in_guest(dst, size)) return 1;
  if (!vm::range_allocatable(dst, size)) return 2;

  // Small, unaligned, or overlapping copies go straight to memmove.
  if (size < kCowMinSize || (src & (vm::kPage - 1)) || (dst & (vm::kPage - 1)) ||
      (size & (vm::kPage - 1)) || (src < dst + size && dst < src + size)) {
    prepare_write(dst, size);
    memmove(reinterpret_cast<void*>(dst), reinterpret_cast<void*>(src), size);
    return 0;
  }

  // Replacing dst with a private snapshot is only equivalent to writing its bytes
  // when the entire destination is private writable memory. In particular, a
  // MAP_SHARED file must keep its backing: IconServices copies a new store.index
  // into a mapped temporary file, then remaps that file and renames it in place.
  // A private replacement loses the file write (and updates to its other aliases).
  // Require one covering VMA as well, so a later shared/protected span is not lost.
  MapInfo destination;
  if (!map_info(dst, &destination) || destination.hi < dst + size || destination.shared ||
      logical_prot(dst, destination.prot) != (PROT_READ | PROT_WRITE)) {
    prepare_write(dst, size);
    memmove(reinterpret_cast<void*>(dst), reinterpret_cast<void*>(src), size);
    return 0;
  }

  ensure_table();

  // Fast path 1: src is already backed by a clean immutable CoW snapshot in LocalMap.
  LocalMap sm;
  if (find_local_covering(src, size, &sm) && sm.cow_ro && sm.immutable) {
    bool imm = false;
    if (retain(sm.entry_id, &imm) && imm) {
      int fd = fd_for(sm.entry_id, /*rdonly=*/true);
      if (fd >= 0) {
        uint64_t foff = sm.file_off + (src - sm.lo);
        bool mapped_ok = false;
        {
          LocalGuard lg;
          remove_overlap_locked(dst, dst + size);
          LocalMap dm{dst, dst + size, sm.entry_id, foff, PROT_READ | PROT_WRITE, true, false, true};
          if (insert_slot_locked(dm)) {
            vm::note_ro_cache_write(dst, size);
            void* r = mmap(reinterpret_cast<void*>(dst), size, PROT_READ, MAP_PRIVATE | MAP_FIXED,
                           fd, static_cast<off_t>(foff));
            if (r != MAP_FAILED) {
              mapped_ok = true;
            } else {
              remove_overlap_locked(dst, dst + size);
            }
          }
        }
        close(fd);
        port_gone(static_cast<uint64_t>(sm.entry_id));
        if (mapped_ok) {
          ILOG(kVm, "vm_copy zero-copy %#llx+%#llx -> %#llx (entry %d)",
               (unsigned long long)src, (unsigned long long)size, (unsigned long long)dst, sm.entry_id);
          return 0;
        }
      } else {
        port_gone(static_cast<uint64_t>(sm.entry_id));
      }
    }
  }

  // Fast path 2: first large copy of a private readable mapping -> create ONE immutable
  // snapshot entry, remap both src (if private) and dst as MAP_PRIVATE|PROT_READ CoW.
  MapInfo mi;
  if (map_info(src, &mi) && mi.lo <= src && src + size <= mi.hi && (mi.prot & PROT_READ)) {
    int idx = -1;
    int fd = new_backing(size, &idx, /*immutable=*/true);
    if (fd >= 0) {
      bool guarded = !mi.shared && begin_cow_guard(src, size, mi.prot);
      void* tmp = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
      if (tmp != MAP_FAILED) {
        safe_copy_from_guest(tmp, src, size, idx);
        munmap(tmp, size);

        if (guarded) commit_cow_guard(src, size, idx, fd, mi.prot);

        bool dst_ok = false;
        {
          LocalGuard lg;
          remove_overlap_locked(dst, dst + size);
          LocalMap dm{dst, dst + size, idx, 0, PROT_READ | PROT_WRITE, true, false, true};
          if (insert_slot_locked(dm)) {
            vm::note_ro_cache_write(dst, size);
            void* r = mmap(reinterpret_cast<void*>(dst), size, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, 0);
            if (r != MAP_FAILED) {
              dst_ok = true;
            } else {
              remove_overlap_locked(dst, dst + size);
            }
          }
        }
        close(fd);
        port_gone(static_cast<uint64_t>(idx));
        if (dst_ok) {
          ILOG(kVm, "vm_copy snapshot %#llx+%#llx -> %#llx (new entry %d)",
               (unsigned long long)src, (unsigned long long)size, (unsigned long long)dst, idx);
          return 0;
        }
      } else {
        if (guarded) abort_cow_guard(src, size);
        close(fd);
        port_gone(static_cast<uint64_t>(idx));
      }
    }
  }

  prepare_write(dst, size);
  memmove(reinterpret_cast<void*>(dst), reinterpret_cast<void*>(src), size);
  return 0;
}

int make_entry(uint64_t* size, uint64_t offset, uint32_t permission, uint32_t parent, uint32_t* name) {
  if (*size > vm::kGuestHi - vm::kGuestLo) return 4;
  ensure_table();
  uint64_t len = vm::round_up(*size);
  if (!len) return 4;
  if (parent) {
    uint64_t pidx = 0;
    if (ipc::kobject_of(parent, &pidx) != mig::Kobj::kMemEntry || !retain(static_cast<int>(pidx))) return 4;
    // A sub-range of an existing entry: share its object (offsets are applied at map).
    *name = port_for(static_cast<int>(pidx));
    return 0;
  }

  const bool named_create = (permission & 0x020000 /*NAMED_CREATE*/) != 0;
  const bool want_copy = (permission & 0x200000 /*VM_COPY*/) != 0;
  uint64_t addr = 0;

  if (!named_create) {
    addr = vm::round_down(offset);
    if (!vm::range_in_guest(addr, len)) return 1;
    if (!vm::range_allocatable(addr, len)) return 2;

    // Check LocalMap FIRST (O(1), no /proc/self/maps scan, no throwaway backing file!).
    LocalMap lm;
    if (find_local_covering(addr, len, &lm) && lm.lo == addr && lm.file_off == 0) {
      if (want_copy && lm.cow_ro && lm.immutable) {
        bool imm = false;
        if (retain(lm.entry_id, &imm) && imm) {
          *size = len;
          *name = port_for(lm.entry_id);
          ILOG(kVm, "memory entry from %#llx: zero-copy shares immutable entry %d",
               (unsigned long long)offset, lm.entry_id);
          return 0;
        }
      } else if (!want_copy && lm.shared && !lm.immutable) {
        bool imm = false;
        if (retain(lm.entry_id, &imm) && !imm) {
          *size = len;
          *name = port_for(lm.entry_id);
          ILOG(kVm, "memory entry from %#llx: shares entry %d", (unsigned long long)offset, lm.entry_id);
          return 0;
        }
      }
    }

    // Fallback check only when creating a shared entry from an existing shared entry not in LocalMap.
    if (!want_copy && g_local_count.load(std::memory_order_relaxed) >= kLocalMaps) {
      int shared_id = entry_backing_maps(addr, len);
      bool imm = false;
      if (shared_id > 0 && retain(shared_id, &imm)) {
        if (!imm) {
          *size = len;
          *name = port_for(shared_id);
          ILOG(kVm, "memory entry from %#llx: shares entry %d", (unsigned long long)offset, shared_id);
          return 0;
        }
        port_gone(static_cast<uint64_t>(shared_id));
      }
    }

    if (!want_copy) {
      MapInfo mapping;
      if (map_info(addr, &mapping) && mapping.shared) {
        if (len > mapping.hi - addr) return 4;
        uint64_t file_offset = mapping.offset + (addr - mapping.lo);
        int existing = -1;
        {
          shm::Hold hold(g->lock);
          for (int i = 1; i < kEntries; ++i) {
            const Entry& e = g->entries[i];
            if (e.used && e.external && e.device == mapping.device && e.inode == mapping.inode &&
                e.file_offset == file_offset && e.size >= len) {
              __atomic_add_fetch(&g->entries[i].ports, 1, __ATOMIC_ACQ_REL);
              existing = i; break;
            }
          }
        }
        if (existing > 0) {
          *size = len; *name = port_for(existing);
          return 0;
        }
        int original = fd_of_mapping(mapping);
        if (original < 0) {
          ILOG(kMissing, "memory entry cannot retain shared mapping %#llx size %#llx file offset %#llx errno %d",
               (unsigned long long)addr, (unsigned long long)len, (unsigned long long)file_offset, errno);
          return 6;
        }
        int index = -1;
        int fd = new_backing(len, &index, false, original, file_offset);
        close(original);
        if (fd < 0) return 6;
        close(fd);
        {
          LocalGuard guard;
          remove_overlap_locked(addr, addr + len);
          insert_slot_locked({addr, addr + len, index, 0, mapping.prot, false, true, false});
        }
        *size = len;
        *name = port_for(index);
        ILOG(kVm, "memory entry %d: retains shared file at %#llx offset %#llx size %#llx", index,
             (unsigned long long)addr, (unsigned long long)file_offset, (unsigned long long)len);
        return 0;
      }
    }
  }

  int idx = -1;
  int fd = new_backing(len, &idx, /*immutable=*/!named_create && want_copy);
  if (fd < 0) return 6;  // KERN_RESOURCE_SHORTAGE

  if (!named_create) {
    // If making a large VM_COPY snapshot from a private mapping, also CoW-guard src so any
    // repeat VM_COPY on the same unmodified buffer hits zero-copy too.
    bool guarded = false;
    int orig_prot = PROT_READ | PROT_WRITE;
    if (want_copy && len >= kCowMinSize) {
      MapInfo mi;
      if (map_info(addr, &mi) && mi.lo <= addr && addr + len <= mi.hi && !mi.shared && (mi.prot & PROT_READ)) {
        orig_prot = mi.prot;
        guarded = begin_cow_guard(addr, len, orig_prot);
      }
    }

    void* tmp = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (tmp == MAP_FAILED) {
      if (guarded) abort_cow_guard(addr, len);
      close(fd);
      port_gone(static_cast<uint64_t>(idx));
      return 6;
    }
    safe_copy_from_guest(tmp, addr, len, idx);
    munmap(tmp, len);

    if (want_copy) {
      if (guarded) commit_cow_guard(addr, len, idx, fd, orig_prot);
    } else {
      // Shared extract (VM_SHARE or plain named entry): replace owner's mapping with MAP_SHARED
      // so both sides see the same pages, and record it in LocalMap.
      vm::note_ro_cache_write(addr, len);
      {
        LocalGuard lg;
        remove_overlap_locked(addr, addr + len);
      }
      if (mmap(reinterpret_cast<void*>(addr), len, PROT_READ | PROT_WRITE,
               MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED) {
        close(fd);
        port_gone(static_cast<uint64_t>(idx));
        return 1;
      }
      LocalGuard lg;
      insert_slot_locked({addr, addr + len, idx, 0, PROT_READ | PROT_WRITE, false, true, false});
    }
  }

  close(fd);
  *size = len;
  *name = port_for(idx);  // takes over the reference the entry was made with
  ILOG(kVm, "memory entry %d: %#llx bytes (flags %#x) from %#llx", idx, (unsigned long long)len, permission,
       (unsigned long long)offset);
  return 0;
}

int map_entry(uint64_t index, uint64_t* addr_io, uint64_t size, uint64_t mask, uint32_t flags,
              uint64_t offset, bool copy, int cur_prot) {
  ensure_table();
  Entry e{};
  {
    shm::Hold h(g->lock);
    if (index == 0 || index >= kEntries) return 4;
    e = g->entries[index];
  }
  if (!e.used) return 4;
  if (!size) size = e.size > offset ? e.size - offset : 0;
  if (size > vm::kGuestHi - vm::kGuestLo) return 4;
  uint64_t len = vm::round_up(size);
  if (!len) return 4;
  if (offset > UINT64_MAX - len || e.file_offset > UINT64_MAX - offset - len) return 4;
  if (e.external && offset + len > e.size) return 4;
  uint64_t file_offset = e.file_offset + offset;

  const bool use_private = copy || e.immutable;
  const bool need_grow = offset + len > e.size;
  int fd = fd_for(static_cast<int>(index), /*rdonly=*/use_private && !need_grow);
  if (fd < 0) return 4;
  // The mapping may reach past the object's end (rounded sizes, offsets into it): grow
  // the file so those pages read as zeros instead of raising SIGBUS.
  if (need_grow) {
    struct stat st;
    if (fstat(fd, &st) == 0 && static_cast<uint64_t>(st.st_size) < offset + len)
      (void)ftruncate(fd, static_cast<off_t>(offset + len));
  }
  if (copy && !e.immutable) {
    int frozen = -1;
    int snapshot = snapshot_file(fd, file_offset, len, &frozen);
    close(fd);
    if (snapshot < 0) {
      ILOG(kMissing, "memory entry %llu COPYTRUE failed offset %#llx size %#llx errno %d",
           (unsigned long long)index, (unsigned long long)file_offset, (unsigned long long)len, errno);
      return 6;
    }
    close(snapshot);
    int kr = map_entry(frozen, addr_io, len, mask, flags, 0, false, cur_prot);
    port_gone(frozen);
    return kr;
  }
  uint64_t addr = *addr_io;
  // Reserve the range like an anonymous allocation, then put the object there.
  int kr = vm::map_anon(&addr, len, mask, flags, PROT_NONE);
  if (kr) { close(fd); return kr; }
  int prot = cur_prot ? cur_prot : PROT_READ;
  // For immutable CoW snapshots >= kCowMinSize, map write-protected initially and track in
  // LocalMap so immediate client `mach_vm_copy` (e.g. CSStore moving into a tagged heap
  // range) stays zero-copy; any guest write transparently unprotects via on_write_fault().
  bool track_cow = e.immutable && len >= kCowMinSize && (prot & PROT_READ);
  int map_prot = track_cow ? (prot & ~PROT_WRITE) : prot;
  bool tracked = false;
  if (track_cow) {
    LocalGuard lg;
    remove_overlap_locked(addr, addr + len);
    tracked = insert_slot_locked({addr, addr + len, static_cast<int>(index), offset, prot, true, false, true});
    if (!tracked) map_prot = prot;
  }
  void* r = mmap(reinterpret_cast<void*>(addr), len, map_prot,
                 (use_private ? MAP_PRIVATE : MAP_SHARED) | MAP_FIXED, fd, static_cast<off_t>(file_offset));
  close(fd);
  if (r == MAP_FAILED) {
    if (tracked) on_unmap(addr, len);
    vm::release(addr, len);
    return 3;
  }
  if (!tracked) {
    LocalGuard lg;
    remove_overlap_locked(addr, addr + len);
    if (!use_private) {
      insert_slot_locked({addr, addr + len, static_cast<int>(index), offset, prot, false, true, false});
    } else if (e.immutable && !(prot & PROT_WRITE)) {
      insert_slot_locked({addr, addr + len, static_cast<int>(index), offset, prot, true, false, true});
    }
  }
  *addr_io = addr;
  ILOG(kVm, "map memory entry %llu at %#llx+%#llx", (unsigned long long)index, (unsigned long long)addr,
       (unsigned long long)len);
  return 0;
}

namespace {

// mach_vm_remap without copy: the pages at [start, start + len) at dst too, so that a
// write at either address is read at the other (AttributeGraph grows its table so and keeps
// using pointers into the old one: with a copy, every SwiftUI program stopped at
// "attribute failed to set an initial value" once its table had grown). Shared memory is
// mapped again; private anonymous memory first becomes shared memory of this process. False,
// with dst to be filled another way, where part of the range is neither.
bool share_range(uint64_t start, uint64_t len, uint64_t dst, const MapInfo* first_mi) {
  for (uint64_t p = start; p < start + len;) {
    MapInfo mi;
    if (p == start && first_mi) {
      mi = *first_mi;
    } else if (!map_info(p, &mi)) {
      return false;
    }
    const uint64_t n = (mi.hi < start + len ? mi.hi : start + len) - p;
    if (!mi.shared) {
      const bool anonymous = mi.path[0] == 0 || mi.path[0] == '[';
      if (!anonymous || !vm::make_shareable(p, n, mi.prot)) return false;
    }
    if (!vm::share_at(p, n, dst + (p - start))) return false;
    p += n;
  }
  return true;
}

}  // namespace

int remap(uint64_t* addr_io, uint64_t size, uint64_t mask, uint32_t flags, uint64_t src, bool copy,
          int* cur, int* max) {
  if (size > vm::kGuestHi - vm::kGuestLo) return 1;
  uint64_t off_in_page = src & (vm::kPage - 1);
  uint64_t start = vm::round_down(src);
  uint64_t len = vm::round_up(size + off_in_page);
  if (!vm::range_in_guest(start, len)) return 1;
  if (!copy && !vm::range_allocatable(start, len)) return 2;
  // Unprotect CoW src before shared remap so share_range sees the real private/shared state,
  // and preserve logical guest protection for both copy and shared paths.
  if (!copy) prepare_write(start, len);
  MapInfo mi;
  if (!map_info(start, &mi)) return 1;
  mi.prot = logical_prot(start, mi.prot);
  uint64_t addr = *addr_io;
  int kr = vm::map_anon(&addr, len, mask, flags, PROT_NONE);
  if (kr) return kr;
  bool whole = start + len <= mi.hi;
  bool done = false;
  const bool shared = !copy && share_range(start, len, addr, &mi);
  if (!copy && !shared && (mi.prot & PROT_EXEC)) {
    // A separate private copy cannot implement JSC's shared W/X aliases: code
    // written later would leave the executable view blank. Fail honestly if
    // the host cannot make this executable mapping shareable.
    vm::release(addr, len);
    return 3;
  }
  if (shared) {
    done = true;
  } else if (copy && whole && mi.shared) {
    int source = fd_of_mapping(mi);
    if (source >= 0) {
      int index = -1;
      int snapshot = snapshot_file(source, mi.offset + (start - mi.lo), len, &index);
      close(source);
      if (snapshot >= 0) {
        close(snapshot);
        done = map_entry(index, &addr, len, 0, 0x4000 /*OVERWRITE*/, 0, false, mi.prot) == 0;
        port_gone(index);
      }
    }
  } else if (whole && mi.path[0] == '/') {
    // File-backed (shared cache, a memory entry): map the same file pages, shared for a
    // memory entry without copy, private otherwise; code stays executable.
    int fd = open(mi.path, (mi.prot & PROT_WRITE) && mi.shared ? O_RDWR | O_CLOEXEC : O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
      int mf = (mi.shared && !copy ? MAP_SHARED : MAP_PRIVATE) | MAP_FIXED;
      int prot = mi.prot;
      if (!mi.shared) prot |= mi.prot & PROT_WRITE;
      void* r = mmap(reinterpret_cast<void*>(addr), len, prot, mf, fd,
                     static_cast<off_t>(mi.offset + (start - mi.lo)));
      close(fd);
      done = r != MAP_FAILED;
      // Private writable data may differ from the file: copy the current bytes.
      if (done && !mi.shared && (mi.prot & PROT_WRITE)) {
        safe_copy_from_guest(reinterpret_cast<void*>(addr), start, len, -1);
      }
    }
  }
  if (!done) {
    // Anonymous memory: a copy (sharing would need the source moved into a file).
    if (!copy) ILOG(kMissing, "mach_vm_remap %#llx: shared remap of anonymous memory done as a copy",
                    (unsigned long long)src);
    mmap(reinterpret_cast<void*>(addr), len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    safe_copy_from_guest(reinterpret_cast<void*>(addr), start, len, -1);
    mprotect(reinterpret_cast<void*>(addr), len, mi.prot);
  }
  *addr_io = addr + off_in_page;
  *cur = mi.prot;
  *max = 7;
  ILOG(kVm, "remap %#llx+%#llx -> %#llx (%s)", (unsigned long long)src, (unsigned long long)size,
       (unsigned long long)*addr_io, shared ? "the same pages" : done ? mi.path : "copy");
  return 0;
}

}  // namespace idroid::memobj
