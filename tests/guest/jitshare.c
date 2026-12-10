// JSC's separated W/X heap writes machine code only AFTER making a shared
// alias of an initially blank executable arena. COPY=TRUE must stay independent.
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/vm_map.h>
#include <mach/vm_region.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
extern kern_return_t mach_vm_region(vm_map_t, mach_vm_address_t*, mach_vm_size_t*,
    vm_region_flavor_t, vm_region_info_t, mach_msg_type_number_t*, memory_object_name_t*);
static int bad;
static void expect(int good, const char *label) {
  printf("%s: %s\n", good ? "ok" : "FAILED", label); bad += !good;
}
static int protection(uintptr_t pointer) {
  mach_vm_address_t at = pointer; mach_vm_size_t size = 0;
  vm_region_basic_info_data_64_t info = {0};
  mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
  memory_object_name_t object = MACH_PORT_NULL;
  kern_return_t kr = mach_vm_region(mach_task_self(), &at, &size, VM_REGION_BASIC_INFO_64,
                                   (vm_region_info_t)&info, &count, &object);
  if (object) mach_port_deallocate(mach_task_self(), object);
  return !kr && at <= pointer && pointer < at + size ? info.protection : -1;
}
static uint64_t execute(uintptr_t code) {
  register uint64_t result __asm__("x0");
  __asm__ volatile("blr %1" : "=r"(result) : "r"(code) : "x30", "memory", "cc");
  return result;
}
int main(void) {
  setbuf(stdout, NULL);
  size_t page = getpagesize();
  size_t length = 2 * page;
  unsigned char *source = mmap(NULL, length, PROT_READ | PROT_WRITE | PROT_EXEC,
                               MAP_PRIVATE | MAP_ANON, 0x40000000, 0);
  if (source == MAP_FAILED) { perror("RWX arena"); return 1; }
  source[page + 32] = 0x3c; // Exercise both sparse zero and populated backing pages.
  vm_address_t alias = 0, snapshot = 0;
  vm_prot_t current = 0, maximum = 0;
  kern_return_t kr = vm_remap(mach_task_self(), &alias, length, 0, VM_FLAGS_ANYWHERE,
      mach_task_self(), (vm_address_t)source, FALSE, &current, &maximum, VM_INHERIT_DEFAULT);
  expect(!kr && alias != (vm_address_t)source, "create a distinct shared executable alias");
  if (kr) return 1;
  kr = vm_remap(mach_task_self(), &snapshot, length, 0, VM_FLAGS_ANYWHERE,
      mach_task_self(), (vm_address_t)source, TRUE, &current, &maximum, VM_INHERIT_COPY);
  expect(!kr, "create an independent COPY=TRUE control mapping");
  if (kr) return 1;
  expect(source[page + 32] == 0x3c && ((unsigned char*)alias)[page + 32] == 0x3c &&
         ((unsigned char*)snapshot)[page + 32] == 0x3c, "sharing preserves preexisting populated bytes");
  expect(!vm_protect(mach_task_self(), (vm_address_t)source, length, FALSE, VM_PROT_READ | VM_PROT_EXECUTE),
         "executable arena becomes RX");
  expect(!vm_protect(mach_task_self(), alias, length, FALSE, VM_PROT_READ | VM_PROT_WRITE),
         "writable alias becomes RW");
  expect(protection((uintptr_t)source) == (VM_PROT_READ | VM_PROT_EXECUTE), "actual executable mapping is RX");
  expect(protection(alias) == (VM_PROT_READ | VM_PROT_WRITE), "actual writable alias is RW");
  uint32_t code[] = {0xd503245f, 0xd28003e0, 0xd65f03c0}; //BTI c; MOV x0,#31; RET.
  memcpy((void*)alias, code, sizeof code);
  sys_icache_invalidate(source, sizeof code);
  int visible = !memcmp(source, code, sizeof code);
  expect(visible, "late code write through RW alias reaches RX mapping");
  if (visible) expect(execute((uintptr_t)source) == 31, "execute code written after remap");
  unsigned char zero[sizeof code] = {0};
  expect(!memcmp((void*)snapshot, zero, sizeof zero), "COPY=TRUE does not observe later source writes");
  code[1] = 0xd2800540; //MOV x0,#42.
  memcpy((void*)alias, code, sizeof code); sys_icache_invalidate(source, sizeof code);
  visible = !memcmp(source, code, sizeof code);
  expect(visible, "second code patch reaches RX mapping");
  if (visible) expect(execute((uintptr_t)source) == 42, "execute rewritten code after cache invalidation");
  expect(!vm_protect(mach_task_self(), snapshot, length, FALSE, VM_PROT_READ | VM_PROT_WRITE),
         "COPY=TRUE control becomes writable independently");
  memset((void*)snapshot, 0x5a, sizeof code);
  expect(!memcmp((void*)alias, code, sizeof code) && (!visible || !memcmp(source, code, sizeof code)),
         "writing COPY=TRUE control leaves shared aliases unchanged");
  expect(!munmap((void*)alias, length) && !munmap((void*)snapshot, length) && !munmap(source, length),
         "executable and writable aliases release cleanly");
  if (!bad) puts("done");
  return bad != 0;
}
