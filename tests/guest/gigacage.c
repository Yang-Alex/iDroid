// JavaScriptCore reserves 32 GiB to carve a 16 GiB aligned Gigacage.
// This only touches two pages; the reservation is virtual, not 32 GiB of RAM.
#include <errno.h>
#include <mach/mach.h>
#include <mach/vm_map.h>
#include <libkern/OSCacheControl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
int main(void) {
  setbuf(stdout, NULL);
  const uint64_t alignment = UINT64_C(0x400000000), total = 2 * alignment;
  void *p = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON,
                 0x3f000000, 0); // Actual JSC VM tag and flags.
  printf("gigacage reserve=%p length=%#llx errno=%d\n", p, (unsigned long long)total, errno);
  if (p == MAP_FAILED || !p) return 1;
  uintptr_t base = ((uintptr_t)p + alignment - 1) & ~(alignment - 1);
  if (base < (uintptr_t)p || base + alignment > (uintptr_t)p + total) return 1;
  size_t page = (size_t)getpagesize();
  volatile unsigned char *first = (unsigned char*)base;
  volatile unsigned char *last = (unsigned char*)(base + alignment - page);
  *first = 0x31; *last = 0x72;
  int bad = *first != 0x31 || *last != 0x72;
  printf("gigacage aligned=%#llx touched=2pages checks=%s\n", (unsigned long long)base,
         bad ? "FAILED" : "ok");
  const uintptr_t hole = UINT64_C(0xfc0000000), comm = UINT64_C(0xfffff4000);
  unsigned char signature[16]; memcpy(signature, (void*)comm, sizeof signature);
  int checks = 0, passed = 0;
#define CHECK(condition, label) do { int good = !!(condition); ++checks; passed += good; \
  printf("%s: %s\n", good ? "ok" : "FAILED", label); bad |= !good; } while(0)
  CHECK(mmap((void*)hole, page, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0) == MAP_FAILED,
        "fixed mmap cannot enter original commpage/nesting hole");
  CHECK(mprotect((void*)comm, page, PROT_READ) == -1, "guest mprotect cannot change commpage mapping");
  CHECK(munmap((void*)hole, page) == -1, "guest munmap preserves reserved hole");
  vm_address_t target = hole;
  CHECK(vm_allocate(mach_task_self(), &target, page, VM_FLAGS_FIXED) != KERN_SUCCESS,
        "Mach fixed allocation preserves original nesting hole");
  CHECK(vm_protect(mach_task_self(), comm, page, FALSE, VM_PROT_READ) != KERN_SUCCESS,
        "Mach protection preserves commpage");
  CHECK(vm_deallocate(mach_task_self(), hole, page) != KERN_SUCCESS,
        "Mach deallocation preserves reserved hole");
  vm_prot_t current = 0, maximum = 0; target = hole;
  CHECK(vm_remap(mach_task_self(), &target, page, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                     mach_task_self(), base, TRUE, &current, &maximum, VM_INHERIT_COPY) != KERN_SUCCESS,
        "memory alias cannot overwrite reserved hole");
  CHECK(!memcmp(signature, (void*)comm, sizeof signature), "commpage header survives mapping requests");
  CHECK(mmap(NULL, SIZE_MAX, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0) == MAP_FAILED,
        "overflowing mmap size is rejected");
  target = 0;
  CHECK(vm_map(mach_task_self(), &target, page, UINT64_MAX, VM_FLAGS_ANYWHERE,
                   MACH_PORT_NULL, 0, FALSE, VM_PROT_READ, VM_PROT_READ, VM_INHERIT_COPY) != KERN_SUCCESS,
        "overflowing Mach alignment mask is rejected");
  // Execute a harmless getpid stub above64 GiB. Set Linux's x8=getpid too, so
  // a broken seccomp ceiling would only return the host PID and fail the check.
  vm_address_t high = UINT64_C(0x1e00000000); //120 GiB, below reserved127 GiB tail.
  kern_return_t kr = vm_allocate(mach_task_self(), &high, page, VM_FLAGS_FIXED);
  CHECK(kr == KERN_SUCCESS, "explicit high guest mapping is available");
  if (!kr) {
    const uint32_t code[] = {0xd503245f, 0xd2801588, 0xd2800290, 0xd4001001, 0xd65f03c0};
    memcpy((void*)high, code, sizeof code); sys_icache_invalidate((void*)high, sizeof code);
    int executable = mprotect((void*)high, page, PROT_READ | PROT_EXEC) == 0;
    CHECK(executable, "high guest code can become executable");
    if (executable) {
      register uint64_t pid __asm__("x0");
      __asm__ volatile("blr %1" : "=r"(pid) : "r"(high) : "x8", "x16", "x30", "memory", "cc");
      CHECK(pid == (uint64_t)getpid(), "seccomp traps Darwin syscall from above64 GiB");
    }
    CHECK(!vm_deallocate(mach_task_self(), high, page), "high guest mapping releases cleanly");
  }
  CHECK(!munmap(p, total), "large sparse reservation releases cleanly");
  printf("gigacage checks=%d/%d\n", passed, checks);
  if (!bad) puts("done");
  return bad;
}
