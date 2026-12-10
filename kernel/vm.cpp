// SPDX-License-Identifier: GPL-3.0-or-later

#include "vm.h"

#include <atomic>
#include <cerrno>
#include <climits>
#include <cstring>
#include <cstdio>
#include <fcntl.h>
#include <linux/futex.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <mutex>

#include "log.h"
#include "memobj.h"
#include "shm.h"

namespace idroid::vm {
namespace {

constexpr uint64_t kPages = (kGuestHi - kGuestLo) / kPage;
uint64_t g_bits[kPages / 64];  // 1 = used
static_assert(kPages % 64 == 0);
static_assert(kCommpageAreaLo < kCommpageRo && kCommpage + kPage <= kCommpageAreaHi);
static_assert(kCommpageAreaHi < kNestingStart && kNestingStart < kGuestHi);
std::atomic_flag g_lock = ATOMIC_FLAG_INIT;
uint64_t g_alloc_cur = 0;  // next-fit page cursor for kAllocHint
uint64_t g_heap_cur = 0;   // next-fit page cursor for kHeapRangeLo

constexpr int kMaxRoRanges = 256;
Range g_ro_ranges[kMaxRoRanges];
int g_nro_ranges = 0;
uint64_t g_ro_lo = 0, g_ro_hi = 0;
std::atomic<bool> g_ro_dirty{false};

bool overlaps_ro_cache(uint64_t addr, uint64_t len) {
  int n = g_nro_ranges;
  if (!n || !len) return false;
  uint64_t end = addr + len;
  if (end <= g_ro_lo || addr >= g_ro_hi) return false;
  int lo = 0, hi = n;
  while (lo < hi) {
    int mid = (lo + hi) >> 1;
    if (g_ro_ranges[mid].hi <= addr) lo = mid + 1;
    else hi = mid;
  }
  return lo < n && g_ro_ranges[lo].lo < end;
}

bool any_used(uint64_t lo_addr, uint64_t hi_addr) {
  if (hi_addr <= lo_addr) return false;
  uint64_t p = (lo_addr - kGuestLo) / kPage;
  uint64_t end = (hi_addr - kGuestLo) / kPage;
  uint64_t w = p >> 6, w_end = end >> 6;
  if (w == w_end) {
    uint64_t mask = ((1ull << (end - p)) - 1) << (p & 63);
    return (g_bits[w] & mask) != 0;
  }
  if (p & 63) {
    if (g_bits[w] & (~0ull << (p & 63))) return true;
    ++w;
  }
  for (; w < w_end; ++w)
    if (g_bits[w]) return true;
  if (end & 63) {
    if (g_bits[w_end] & ((1ull << (end & 63)) - 1)) return true;
  }
  return false;
}

struct Guard {
  Guard() { while (g_lock.test_and_set(std::memory_order_acquire)) {} }
  ~Guard() { g_lock.clear(std::memory_order_release); }
};

// Returns the first used page index in [p, p + n), or UINT64_MAX if all n pages are free.
uint64_t first_used_in_range(uint64_t p, uint64_t n) {
  uint64_t end = p + n;
  uint64_t w = p >> 6, w_end = end >> 6;
  if (w == w_end) {
    uint64_t mask = ((1ull << n) - 1) << (p & 63);
    uint64_t v = g_bits[w] & mask;
    return v ? (w << 6) + static_cast<uint64_t>(__builtin_ctzll(v)) : UINT64_MAX;
  }
  if (p & 63) {
    uint64_t mask = ~0ull << (p & 63);
    uint64_t v = g_bits[w] & mask;
    if (v) return (w << 6) + static_cast<uint64_t>(__builtin_ctzll(v));
    ++w;
  }
  for (; w < w_end; ++w) {
    if (g_bits[w]) return (w << 6) + static_cast<uint64_t>(__builtin_ctzll(g_bits[w]));
  }
  if (end & 63) {
    uint64_t mask = (1ull << (end & 63)) - 1;
    uint64_t v = g_bits[w_end] & mask;
    if (v) return (w_end << 6) + static_cast<uint64_t>(__builtin_ctzll(v));
  }
  return UINT64_MAX;
}

void set_range_bits(uint64_t p, uint64_t n, bool v) {
  if (!n) return;
  uint64_t end = p + n;
  uint64_t w = p >> 6, w_end = end >> 6;
  if (w == w_end) {
    uint64_t mask = ((1ull << (end - p)) - 1) << (p & 63);
    if (v) { if ((g_bits[w] & mask) != mask) g_bits[w] |= mask; }
    else { if (g_bits[w] & mask) g_bits[w] &= ~mask; }
    return;
  }
  if (p & 63) {
    uint64_t mask = ~0ull << (p & 63);
    if (v) { if ((g_bits[w] & mask) != mask) g_bits[w] |= mask; }
    else { if (g_bits[w] & mask) g_bits[w] &= ~mask; }
    ++w;
  }
  const uint64_t fill = v ? ~0ull : 0ull;
  for (; w < w_end; ++w)
    if (g_bits[w] != fill) g_bits[w] = fill;
  if (end & 63) {
    uint64_t mask = (1ull << (end & 63)) - 1;
    if (v) { if ((g_bits[w_end] & mask) != mask) g_bits[w_end] |= mask; }
    else { if (g_bits[w_end] & mask) g_bits[w_end] &= ~mask; }
  }
}

void set_range(uint64_t p, uint64_t n, bool v) { set_range_bits(p, n, v); }

void reserve_fixed_areas() {
  set_range((kCommpageAreaLo - kGuestLo) / kPage, (kCommpageAreaHi - kCommpageAreaLo) / kPage, true);
  set_range((kNestingStart - kGuestLo) / kPage, (kGuestHi - kNestingStart) / kPage, true);
}

void report_protect_failure_impl(uint64_t addr, uint64_t len, int prot, int error) {
  // A failing protection change can mean an unmapped address OR Linux's VMA
  // limit. Preserve the real error, and inspect only this process's map bounds.
  int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
  unsigned count = 0; uint64_t found_lo = 0, found_hi = 0;
  char permissions[5] = "----", line[160], buffer[4096]; size_t used = 0;
  if (fd >= 0) {
    ssize_t n;
    while ((n = read(fd, buffer, sizeof buffer)) > 0) {
      for (ssize_t i = 0; i < n; ++i) {
        if (buffer[i] != '\n') {
          if (used + 1 < sizeof line) line[used++] = buffer[i];
          continue;
        }
        ++count; line[used] = 0; used = 0;
        unsigned long long lo, hi; char p[5] = {};
        if (sscanf(line, "%llx-%llx %4s", &lo, &hi, p) == 3 && addr >= lo && addr < hi) {
          found_lo = lo; found_hi = hi; memcpy(permissions, p, sizeof permissions);
        }
      }
    }
    close(fd);
  }
  logf("VM protect failed addr %#llx len %#llx prot %#x host_errno %d vmas %u mapping %#llx..%#llx %s",
       static_cast<unsigned long long>(addr), static_cast<unsigned long long>(len), prot, error,
       count, static_cast<unsigned long long>(found_lo), static_cast<unsigned long long>(found_hi), permissions);
}

}  // namespace

void report_protect_failure(uint64_t addr, uint64_t len, int prot, int error) {
  int saved = errno;
  report_protect_failure_impl(addr, len, prot, error);
  errno = saved;
}

void reserve_all() {
  void* r = mmap(reinterpret_cast<void*>(kGuestLo), kGuestHi - kGuestLo, PROT_NONE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
  if (r != reinterpret_cast<void*>(kGuestLo))
    fatal("cannot reserve the guest range %#llx..%#llx: %s", (unsigned long long)kGuestLo,
          (unsigned long long)kGuestHi, strerror(errno));
  reserve_fixed_areas();
}

void reset() {
  memobj::reset_local();
  mmap(reinterpret_cast<void*>(kGuestLo), kGuestHi - kGuestLo, PROT_NONE,
       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
  // (Not memset: untouched pages of the map stay shared with the parent.)
  set_range(0, (kNestingStart - kGuestLo) / kPage, false);
  reserve_fixed_areas();
  g_alloc_cur = 0;
  g_heap_cur = 0;
  g_lock.clear();
}

void reset_keeping(const Range* kept, int nkept) {
  uint64_t previous = kGuestLo;
  for (int i = 0; i < nkept; ++i) {
    if (kept[i].lo < previous || kept[i].hi < kept[i].lo ||
        !range_in_guest(kept[i].lo, kept[i].hi - kept[i].lo) ||
        ((kept[i].lo | kept[i].hi) & (kPage - 1))) fatal("invalid kept guest VM range");
    previous = kept[i].hi;
  }
  memobj::reset_local();
  uint64_t cur = kGuestLo;
  for (int i = 0; i < nkept; ++i) {
    if (kept[i].lo > cur) {
      if (any_used(cur, kept[i].lo)) {
        mmap(reinterpret_cast<void*>(cur), kept[i].lo - cur, PROT_NONE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
      }
      uint64_t clr_hi = kept[i].lo < kNestingStart ? kept[i].lo : kNestingStart;
      if (clr_hi > cur) set_range((cur - kGuestLo) / kPage, (clr_hi - cur) / kPage, false);
    }
    if (kept[i].hi > cur) cur = kept[i].hi;
  }
  if (cur < kGuestHi) {
    if (any_used(cur, kGuestHi)) {
      mmap(reinterpret_cast<void*>(cur), kGuestHi - cur, PROT_NONE,
           MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
    }
    if (cur < kNestingStart)
      set_range((cur - kGuestLo) / kPage, (kNestingStart - cur) / kPage, false);
  }
  g_alloc_cur = 0;
  g_heap_cur = 0;
  g_lock.clear();
  reserve_fixed_areas();
  for (int i = 0; i < nkept; ++i)
    set_range((kept[i].lo - kGuestLo) / kPage, (kept[i].hi - kept[i].lo) / kPage, true);
}

void set_ro_cache_ranges(const Range* ranges, int nranges) {
  g_nro_ranges = nranges > kMaxRoRanges ? 0 : nranges;
  for (int i = 0; i < g_nro_ranges; ++i) g_ro_ranges[i] = ranges[i];
  g_ro_lo = g_nro_ranges ? g_ro_ranges[0].lo : 0;
  g_ro_hi = g_nro_ranges ? g_ro_ranges[g_nro_ranges - 1].hi : 0;
  g_ro_dirty.store(false, std::memory_order_relaxed);
}

void note_ro_cache_write(uint64_t addr, uint64_t len) {
  if (overlaps_ro_cache(addr, len)) g_ro_dirty.store(true, std::memory_order_relaxed);
}

bool ro_cache_dirty() { return g_ro_dirty.load(std::memory_order_relaxed); }
void clear_ro_cache_dirty() { g_ro_dirty.store(false, std::memory_order_relaxed); }

void mark(uint64_t addr, uint64_t len, bool v) {
  if ((addr & (kPage - 1)) || len > kGuestHi - kGuestLo ||
      !range_in_guest(addr, round_up(len))) return;
  Guard g;
  uint64_t p = (addr - kGuestLo) / kPage, n = round_up(len) / kPage;
  set_range(p, n, v);
  if (!v && !range_allocatable(addr, n * kPage)) reserve_fixed_areas();
  if (!v) {
    if (g_alloc_cur == p + n) g_alloc_cur = p;
    if (g_heap_cur == p + n) g_heap_cur = p;
  }
}

bool is_free(uint64_t addr, uint64_t len) {
  if ((addr & (kPage - 1)) || len > kGuestHi - kGuestLo ||
      !range_allocatable(addr, round_up(len))) return false;
  Guard g;
  uint64_t p = (addr - kGuestLo) / kPage, n = round_up(len) / kPage;
  return n == 0 || first_used_in_range(p, n) == UINT64_MAX;
}

uint64_t allocate(uint64_t len, uint64_t hint, uint64_t align) {
  if (!len || len > kGuestHi - kGuestLo || align < kPage ||
      align > kGuestHi || (align & (align - 1))) return 0;
  uint64_t n = round_up(len) / kPage;
  if (n == 0) return 0;
  uint64_t step = align / kPage;
  Guard g;
  auto search = [&](uint64_t from, uint64_t to) -> uint64_t {
    // Alignment is in absolute guest addresses, not relative to the4GiB base.
    const uint64_t base_pages = kGuestLo / kPage;
    auto aligned = [&](uint64_t index) { return step == 1 ? index :
        (index + base_pages + step - 1) / step * step - base_pages; };
    uint64_t p = aligned(from);
    while (p + n <= to) {
      uint64_t w = p >> 6;
      uint64_t bit = p & 63;
      uint64_t rem = g_bits[w] >> bit;
      if (rem == (~0ull >> bit)) {
        uint64_t next_p = (w + 1) << 6;
        while (next_p + n <= to && g_bits[next_p >> 6] == ~0ull) next_p += 64;
        p = aligned(next_p);
        continue;
      }
      if (rem & 1) {
        uint64_t next_p = p + static_cast<uint64_t>(__builtin_ctzll(~rem));
        p = aligned(next_p);
        continue;
      }
      uint64_t hit = first_used_in_range(p, n);
      if (hit == UINT64_MAX) {
        set_range(p, n, true);
        return kGuestLo + p * kPage;
      }
      uint64_t next_p = hit + 1;
      p = aligned(next_p);
    }
    return UINT64_MAX;
  };
  uint64_t h = hint < kGuestLo ? 0 : (round_down(hint) - kGuestLo) / kPage;
  uint64_t top = (kNestingStart - kGuestLo) / kPage;
  if (n > top) return 0;
  if (h > top) h = top;
  uint64_t* cur = hint == kAllocHint ? &g_alloc_cur : (hint == kHeapRangeLo ? &g_heap_cur : nullptr);
  // Keep default-range allocations in [kAllocHint, kDefaultRangeEnd) before spilling above,
  // and heap-range allocations in [kHeapRangeLo, kHeapRangeHi) before spilling.
  uint64_t pref_hi = hint == kAllocHint ? (kDefaultRangeEnd - kGuestLo) / kPage
                   : (hint == kHeapRangeLo ? (kHeapRangeHi - kGuestLo) / kPage : top);
  uint64_t r = UINT64_MAX;
  if (cur && *cur >= h && *cur < pref_hi) {
    r = search(*cur, pref_hi);
    if (r == UINT64_MAX && *cur > h) {
      uint64_t wrap_hi = *cur + n < pref_hi ? *cur + n : pref_hi;
      r = search(h, wrap_hi);
    }
  } else {
    r = search(h, pref_hi);
  }
  if (r == UINT64_MAX && pref_hi < top) r = search(pref_hi, top);
  if (r == UINT64_MAX && h) r = search(0, h + n < top ? h + n : top);
  if (r == UINT64_MAX) return 0;
  if (cur) {
    uint64_t end_p = (r - kGuestLo) / kPage + n;
    if (end_p >= h && end_p <= pref_hi) *cur = end_p;
  }
  return r;
}

void release(uint64_t addr, uint64_t len) {
  if ((addr & (kPage - 1)) || len > kGuestHi - kGuestLo ||
      !range_allocatable(addr, round_up(len))) return;
  len = round_up(len);
  memobj::on_unmap(addr, len);
  note_ro_cache_write(addr, len);
  ILOG(kVm, "release %#llx+%#llx", (unsigned long long)addr, (unsigned long long)len);
  mmap(reinterpret_cast<void*>(addr), len, PROT_NONE,
       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
  mark(addr, len, false);
}

bool is_heap_tag(uint32_t tag) {
  switch (tag) {
    case 2: case 3: case 4: case 7: case 9: case 12: case 13: case 42: case 43: case 45:
    case 51: case 53: case 70: case 88: case 89: case 100:
      return true;
    default:
      return false;
  }
}

int map_anon(uint64_t* addr_io, uint64_t size, uint64_t mask, uint32_t flags, int prot) {
  if (size > kGuestHi - kGuestLo || mask == UINT64_MAX || (mask & (mask + 1))) return 4;
  uint64_t len = round_up(size);
  if (!len) return 4;  // KERN_INVALID_ARGUMENT
  uint64_t addr = *addr_io;
  uint64_t align = kPage;
  if (mask >= kPage) align = mask + 1;
  if (flags & 1) {  // VM_FLAGS_ANYWHERE
    bool heap = is_heap_tag(flags >> 24);
    uint64_t lo = heap ? kHeapRangeLo : kGuestLo, hi = heap ? kHeapRangeHi : kDefaultRangeEnd;
    uint64_t hint = (addr >= lo && addr < hi) ? addr : (heap ? kHeapRangeLo : kAllocHint);
    addr = allocate(len, hint, align);
    if (addr && (addr < lo || addr + len > hi)) {  // spilled out of its range
      mark(addr, len, false);
      addr = 0;
    }
    if (!addr) return 3;  // KERN_NO_SPACE
  } else if (!range_allocatable(addr, len) || (addr & (kPage - 1))) {
    return 1;  // KERN_INVALID_ADDRESS
  } else if (!(flags & 0x4000) && !is_free(addr, len)) {
    return 3;
  }
  if (!(flags & 1)) note_ro_cache_write(addr, len);
  memobj::on_unmap(addr, len);
  if (mmap(reinterpret_cast<void*>(addr), len, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) {
    if (flags & 1) mark(addr, len, false);
    return 3;
  }
  mark(addr, len, true);
  *addr_io = addr;
  ILOG(kVm, "vm_map anon %#llx+%#llx flags %#x prot %d", (unsigned long long)addr,
       (unsigned long long)len, flags, prot);
  return 0;
}

int protect(uint64_t a, uint64_t size, int prot) {
  if (!size) return 0;
  if (!range_in_guest(a, size)) return 1;
  uint64_t addr = round_down(a), len = round_up(a + size - addr);
  if (!len) return 0;
  if (!range_allocatable(addr, len)) return 2;
  if (prot & PROT_WRITE) note_ro_cache_write(addr, len);
  memobj::on_protect(addr, len, prot);
  if (mprotect(reinterpret_cast<void*>(addr), len, prot) == 0) return 0;
  int error = errno;
  report_protect_failure(addr, len, prot, error);
  errno = error;
  return 2; // KERN_PROTECTION_FAILURE, preserving the actual failure.
}

int deallocate(uint64_t a, uint64_t size) {
  if (!size) return 0;
  if (!range_in_guest(a, size)) return 1;
  uint64_t addr = round_down(a), len = round_up(a + size - addr);
  if (!range_allocatable(addr, len)) return 2;
  if (len) release(addr, len);
  return 0;
}

bool write_code(uint64_t addr, const void* bytes, size_t n) {
  if (!range_allocatable(addr, n)) return false;
  uint64_t page = round_down(addr), len = round_up(addr + n) - page;
  memobj::prepare_write(page, len);
  note_ro_cache_write(page, len);
  void* at = reinterpret_cast<void*>(page);
  if (mprotect(at, len, PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
    memcpy(reinterpret_cast<void*>(addr), bytes, n);
    mprotect(at, len, PROT_READ | PROT_EXEC);
  } else {
    void* copy = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (copy == MAP_FAILED) return false;
    memcpy(copy, at, len);
    memcpy(static_cast<char*>(copy) + (addr - page), bytes, n);
    if (mprotect(copy, len, PROT_READ | PROT_EXEC) != 0 ||
        mremap(copy, len, len, MREMAP_MAYMOVE | MREMAP_FIXED, at) == MAP_FAILED) {
      munmap(copy, len);
      return false;
    }
  }
  __builtin___clear_cache(reinterpret_cast<char*>(addr), reinterpret_cast<char*>(addr + n));
  return true;
}

// ---- memory mapped twice -------------------------------------------------------------------------

namespace {

// The range whose writers make_shareable holds, and when it let them go: a write fault
// taken while it held may reach its handler after.
std::mutex g_share_lock;  // one make_shareable at a time
std::atomic<uint64_t> g_held_lo{0}, g_held_hi{0};
std::atomic<uint32_t> g_holding{0};  // 1 while the range is held
std::atomic<int64_t> g_released_ns{0};

int64_t monotonic_ns() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

}  // namespace

bool make_shareable(uint64_t addr, uint64_t len, int prot) {
  if (!range_allocatable(addr, len)) return false;
  memobj::prepare_write(addr, len);
  note_ro_cache_write(addr, len);
  int fd = static_cast<int>(syscall(SYS_memfd_create, "ikernel-twice", 1 /*MFD_CLOEXEC*/));
  if (fd < 0) return false;
  if (ftruncate(fd, static_cast<off_t>(len)) != 0) {
    close(fd);
    return false;
  }
  void* at = reinterpret_cast<void*>(addr);
  std::lock_guard<std::mutex> hold(g_share_lock);
  g_held_lo = addr;
  g_held_hi = addr + len;
  g_holding = 1;
  // Hold writers while the backing changes, preserving execution for any thread
  // already running here. The old and replacement mappings contain identical code.
  bool copied = mprotect(at, len, PROT_READ | (prot & PROT_EXEC)) == 0;
  if (copied && (prot & PROT_EXEC)) {
    // JSC aliases a large, mostly empty JIT reservation before emitting code.
    // Preserve every populated byte, but keep zero pages as sparse file holes
    // rather than physically committing the whole executable pool.
    static const uint8_t zeros[kPage] = {};
    const auto* bytes = reinterpret_cast<const uint8_t*>(at);
    for (uint64_t offset = 0; copied && offset < len; offset += kPage) {
      size_t count = len - offset < kPage ? len - offset : kPage;
      if (!memcmp(bytes + offset, zeros, count)) continue;
      size_t written = 0;
      while (written < count) {
        ssize_t n = pwrite(fd, bytes + offset + written, count - written,
                           static_cast<off_t>(offset + written));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { copied = false; break; }
        written += static_cast<size_t>(n);
      }
    }
  } else if (copied && pwrite(fd, at, len, 0) != static_cast<ssize_t>(len)) {
    // Some of it cannot be read: page by page, and such a page stays zero.
    for (uint64_t o = 0; o < len; o += kPage)
      (void)!pwrite(fd, reinterpret_cast<void*>(addr + o), kPage, static_cast<off_t>(o));
  }
  const bool ok = copied && mmap(at, len, prot, MAP_SHARED | MAP_FIXED, fd, 0) != MAP_FAILED;
  if (!ok) mprotect(at, len, prot);
  close(fd);
  g_released_ns = monotonic_ns();
  g_holding = 0;
  syscall(SYS_futex, &g_holding, FUTEX_WAKE, INT_MAX, nullptr, nullptr, 0);
  return ok;
}

bool share_at(uint64_t src, uint64_t len, uint64_t dst) {
  if (!range_allocatable(dst, len)) return false;
  memobj::on_unmap(dst, len);
  note_ro_cache_write(dst, len);
  // An old size of 0 maps a shared mapping's pages again and leaves the mapping where it is.
  return mremap(reinterpret_cast<void*>(src), 0, len, MREMAP_MAYMOVE | MREMAP_FIXED,
                reinterpret_cast<void*>(dst)) != MAP_FAILED;
}

bool write_held(uint64_t addr) {
  if (addr < g_held_lo.load() || addr >= g_held_hi.load()) return false;
  while (g_holding.load() == 1) shm::wait(&g_holding, 1, 100 * 1000000ll);
  // One taken while the range was held; a fault there long after it is another matter.
  return monotonic_ns() - g_released_ns.load() < 2 * 1000000000ll;
}

}  // namespace idroid::vm
