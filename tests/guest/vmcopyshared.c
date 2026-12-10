// IconServices writes its index by mach_vm_copy into a MAP_SHARED temporary file,
// remaps that file at the source address, then renames it. Copying must update the
// file and its aliases, including when src is already an immutable CoW snapshot.
#include <fcntl.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

extern kern_return_t mach_vm_copy(vm_map_t, uint64_t, uint64_t, uint64_t);

static int bad;
static void expect(int ok, const char* what) {
  printf("%s: %s\n", what, ok ? "ok" : "FAILED");
  bad += !ok;
}

int main(void) {
  const size_t size = 1024 * 1024;
  uint8_t* src = mmap(NULL, 2 * size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  uint8_t* private_copy = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  char name[] = "/private/var/tmp/idroid-vmcopyshared-XXXXXX";
  int fd = mkstemp(name);
  if (src == MAP_FAILED || private_copy == MAP_FAILED || fd < 0 || ftruncate(fd, size)) {
    puts("FAILED: setup"); return 1;
  }
  unlink(name);
  for (size_t i = 0; i < 2 * size; ++i) src[i] = (uint8_t)(i * 7 + i / 4096 + 1);

  for (int round = 0; round < 2; ++round) {
    // Round 0 exercises the new-snapshot optimization; round 1 its reuse path.
    if (round) {
      expect(mach_vm_copy(mach_task_self(), (uint64_t)src, size, (uint64_t)private_copy) == KERN_SUCCESS,
             "prime a private CoW snapshot");
    }
    uint8_t* dst = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    uint8_t* alias = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (dst == MAP_FAILED || alias == MAP_FAILED) { puts("FAILED: mapping"); return 1; }
    memset(dst, 0, size);
    expect(mach_vm_copy(mach_task_self(), (uint64_t)src, size, (uint64_t)dst) == KERN_SUCCESS,
           "copy into shared file");
    expect(memcmp(dst, src, size) == 0, "destination bytes");
    expect(memcmp(alias, src, size) == 0, "other shared alias sees the copy");
    uint8_t check[4096];
    expect(pread(fd, check, sizeof check, size - sizeof check) == sizeof check &&
               memcmp(check, src + size - sizeof check, sizeof check) == 0,
           "file descriptor sees copied bytes");
    munmap(dst, size);
    dst = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
    expect(dst != MAP_FAILED && memcmp(dst, src, size) == 0, "remapped file retains the index");
    munmap(dst, size);
    munmap(alias, size);
  }

  // A private prefix does not make a destination with a shared suffix private.
  uint8_t* mixed = mmap(NULL, 2 * size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  uint8_t* alias = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (mixed == MAP_FAILED || alias == MAP_FAILED ||
      mmap(mixed + size, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED) {
    puts("FAILED: mixed mapping"); return 1;
  }
  expect(mach_vm_copy(mach_task_self(), (uint64_t)src, 2 * size, (uint64_t)mixed) == KERN_SUCCESS,
         "copy across private and shared VMAs");
  expect(memcmp(mixed, src, 2 * size) == 0 && memcmp(alias, src + size, size) == 0,
         "shared suffix keeps its backing");
  munmap(mixed, 2 * size);
  munmap(alias, size);
  munmap(private_copy, size);
  munmap(src, 2 * size);
  close(fd);
  puts(bad ? "FAILED" : "done");
  return bad != 0;
}
