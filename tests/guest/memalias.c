// Shared-object exports retain existing aliases; COPYTRUE produces a snapshot.
// Uses only a newly created temporary file and its own scratch process namespace.
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/vm_map.h>
#include <stdint.h>
#include <stdio.h>
#include <spawn.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern kern_return_t mach_vm_map(vm_map_t, uint64_t*, uint64_t, uint64_t, int,
                                 mem_entry_name_port_t, uint64_t, boolean_t,
                                 vm_prot_t, vm_prot_t, vm_inherit_t);
extern kern_return_t mach_vm_deallocate(vm_map_t, uint64_t, uint64_t);
static const size_t length = 65536;
static int failures;
extern char** environ;
static void check(int good, const char* name) {
  printf("%s: %s\n", good ? "ok" : "FAILED", name);
  failures += !good;
}
static uint8_t* map_port_range(mach_port_t port, size_t size, uint64_t offset, int copy) {
  uint64_t at = 0;
  kern_return_t kr = mach_vm_map(mach_task_self(), &at, size, 0, VM_FLAGS_ANYWHERE,
      port, offset, copy, VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE);
  if (kr) printf("map entry kr=%d\n", kr);
  return kr ? NULL : (uint8_t*)at;
}
static uint8_t* map_port(mach_port_t port, int copy) { return map_port_range(port, length, 0, copy); }
static void shared_file_export(void) {
  char filename[] = "/private/var/tmp/idroid-memalias-XXXXXX";
  int fd = mkstemp(filename);
  check(fd >= 0 && !ftruncate(fd, length), "shared file fixture");
  if (fd < 0) return;
  uint8_t *owner = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  uint8_t *alias = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (owner == MAP_FAILED || alias == MAP_FAILED) { check(0, "file aliases"); close(fd); unlink(filename); return; }
  memset(owner, 0x31, length);
  int command[2], answer[2];
  if (pipe(command) || pipe(answer)) { check(0, "fork pipes"); return; }
  pid_t child = fork();
  if (!child) {
    close(command[1]); close(answer[0]);
    uint8_t ready = 0, values[2] = {0};
    if (read(command[0], &ready, 1) == 1) { values[0] = owner[19]; values[1] = alias[19]; }
    (void)write(answer[1], values, sizeof values);
    _exit(0);
  }
  close(command[0]); close(answer[1]);
  check(child > 0, "fork shared-alias observer");
  memory_object_size_t size = length;
  mach_port_t port = MACH_PORT_NULL;
  kern_return_t kr = mach_make_memory_entry_64(mach_task_self(), &size, (uint64_t)owner,
      VM_PROT_READ | VM_PROT_WRITE, &port, MACH_PORT_NULL);
  check(!kr, "export existing shared file as memory entry");
  uint8_t* recipient = kr ? NULL : map_port(port, FALSE);
  check(recipient && !memcmp(recipient, owner, length), "export starts with actual source bytes");
  owner[19] = 0xa1;
  check(alias[19] == 0xa1, "existing same-process file alias sees exported owner's later write");
  uint8_t disk = 0;
  check(pread(fd, &disk, 1, 19) == 1 && disk == 0xa1, "original file sees exported owner's later write");
  check(recipient && recipient[19] == 0xa1, "memory-entry recipient sees owner's later write");
  if (child > 0) {
    uint8_t ready = 1, values[2] = {0};
    (void)write(command[1], &ready, 1);
    ssize_t n = read(answer[0], values, sizeof values);
    check(n == sizeof values && values[0] == 0xa1 && values[1] == 0xa1,
          "preexisting forked aliases see owner's later write");
    int status = 0; waitpid(child, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "fork observer exits normally");
  }
  alias[23] = 0xb2;
  check(owner[23] == 0xb2 && recipient && recipient[23] == 0xb2,
        "original file alias writes reach owner and entry recipient");
  if (recipient) mach_vm_deallocate(mach_task_self(), (uint64_t)recipient, length);
  if (port) mach_port_deallocate(mach_task_self(), port);
  close(command[1]); close(answer[0]); munmap(owner, length); munmap(alias, length); close(fd); unlink(filename);
}
static void mutable_entry_copy(void) {
  memory_object_size_t size = length;
  mach_port_t port = MACH_PORT_NULL;
  kern_return_t kr = mach_make_memory_entry_64(mach_task_self(), &size, 0,
      MAP_MEM_NAMED_CREATE | VM_PROT_READ | VM_PROT_WRITE, &port, MACH_PORT_NULL);
  check(!kr, "create mutable named memory entry");
  if (kr) return;
  uint8_t* owner = map_port(port, FALSE);
  if (!owner) { check(0, "map mutable owner"); mach_port_deallocate(mach_task_self(), port); return; }
  memset(owner, 0x41, length);
  uint8_t* snapshot = map_port(port, TRUE);
  check(snapshot && !memcmp(owner, snapshot, length), "COPYTRUE entry starts with source bytes");
  owner[7] = 0xc3;
  check(snapshot && snapshot[7] == 0x41, "COPYTRUE memory-entry snapshot survives later source write");
  if (snapshot) { snapshot[8] = 0xd4; check(owner[8] == 0x41, "COPYTRUE recipient writes stay private"); }
  if (snapshot) mach_vm_deallocate(mach_task_self(), (uint64_t)snapshot, length);
  mach_vm_deallocate(mach_task_self(), (uint64_t)owner, length);
  mach_port_deallocate(mach_task_self(), port);
}
static void shared_file_copy(void) {
  char filename[] = "/private/var/tmp/idroid-remapcopy-XXXXXX";
  int fd = mkstemp(filename);
  if (fd < 0 || ftruncate(fd, length)) { check(0, "remap file fixture"); return; }
  uint8_t* owner = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (owner == MAP_FAILED) { check(0, "remap source"); close(fd); unlink(filename); return; }
  memset(owner, 0x51, length);
  vm_address_t snapshot = 0;
  vm_prot_t current = 0, maximum = 0;
  kern_return_t kr = vm_remap(mach_task_self(), &snapshot, length, 0, VM_FLAGS_ANYWHERE,
      mach_task_self(), (vm_address_t)owner, TRUE, &current, &maximum, VM_INHERIT_NONE);
  check(!kr && !memcmp((void*)snapshot, owner, length), "COPYTRUE shared-file remap starts with source bytes");
  owner[11] = 0xe5;
  check(!kr && ((uint8_t*)snapshot)[11] == 0x51, "COPYTRUE remap snapshot survives later source write");
  if (!kr) { ((uint8_t*)snapshot)[12] = 0xf6; check(owner[12] == 0x51, "COPYTRUE remap recipient writes stay private"); }
  if (!kr) mach_vm_deallocate(mach_task_self(), snapshot, length);
  munmap(owner, length); close(fd); unlink(filename);
}
static void offset_lifetime(void) {
  const size_t page = 16384;
  char filename[] = "/private/var/tmp/idroid-offset-export-XXXXXX", renamed[128];
  int fd = mkstemp(filename);
  if (fd < 0 || ftruncate(fd, 3 * page)) { check(0, "offset fixture"); return; }
  uint8_t* source = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, page);
  if (source == MAP_FAILED) { check(0, "offset mapping"); close(fd); unlink(filename); return; }
  memset(source, 0x61, page); memset(source + page, 0x72, page);
  memory_object_size_t size = 2 * page;
  mach_port_t entry = MACH_PORT_NULL;
  kern_return_t kr = mach_make_memory_entry_64(mach_task_self(), &size, (uint64_t)source,
      VM_PROT_READ | VM_PROT_WRITE, &entry, MACH_PORT_NULL);
  check(!kr, "export nonzero original-file offset");
  snprintf(renamed, sizeof renamed, "%s.renamed", filename);
  check(!rename(filename, renamed) && !unlink(renamed), "rename and unlink original exported file");
  close(fd);
  uint8_t* view = kr ? NULL : map_port_range(entry, page, page, FALSE);
  check(view && view[0] == 0x72 && view[page - 1] == 0x72,
        "entry subrange maps correct offset after rename/unlink/fd close");
  if (entry) mach_port_deallocate(mach_task_self(), entry);
  // Make collection run with the port gone but the source/view still mapped.
  for (int i = 0; i < 1200; ++i) {
    memory_object_size_t n = page; mach_port_t temporary = MACH_PORT_NULL;
    kern_return_t result = mach_make_memory_entry_64(mach_task_self(), &n, 0,
        MAP_MEM_NAMED_CREATE | VM_PROT_READ | VM_PROT_WRITE, &temporary, MACH_PORT_NULL);
    if (result) { check(0, "collector pressure entries"); break; }
    mach_port_deallocate(mach_task_self(), temporary);
  }
  mach_port_t again = MACH_PORT_NULL; size = page;
  kr = view ? mach_make_memory_entry_64(mach_task_self(), &size, (uint64_t)view,
      VM_PROT_READ | VM_PROT_WRITE, &again, MACH_PORT_NULL) : KERN_FAILURE;
  uint8_t* second = kr ? NULL : map_port_range(again, page, 0, FALSE);
  check(second && second[0] == 0x72, "portless mapped view survives collection and re-export");
  if (view) view[99] = 0x83;
  check(second && source[page + 99] == 0x83 && second[99] == 0x83,
        "re-exported nonzero-offset aliases remain live");
  if (second) mach_vm_deallocate(mach_task_self(), (uint64_t)second, page);
  if (again) mach_port_deallocate(mach_task_self(), again);
  if (view) mach_vm_deallocate(mach_task_self(), (uint64_t)view, page);
  munmap(source, 2 * page);
}
struct entry_message { mach_msg_header_t header; mach_msg_body_t body; mach_msg_port_descriptor_t entry; };
static int creator_child(void) {
  char filename[] = "/private/var/tmp/idroid-child-export-XXXXXX";
  int fd = mkstemp(filename);
  if (fd < 0 || ftruncate(fd, length)) return 2;
  uint8_t* source = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (source == MAP_FAILED) return 3;
  memset(source, 0x94, length);
  memory_object_size_t size = length; mach_port_t entry = MACH_PORT_NULL, destination = MACH_PORT_NULL;
  kern_return_t kr = mach_make_memory_entry_64(mach_task_self(), &size, (uint64_t)source,
      VM_PROT_READ | VM_PROT_WRITE, &entry, MACH_PORT_NULL);
  unlink(filename); close(fd); munmap(source, length);
  if (kr || task_get_special_port(mach_task_self(), TASK_BOOTSTRAP_PORT, &destination)) return 4;
  struct entry_message message = {0};
  message.header.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
  message.header.msgh_remote_port = destination; message.header.msgh_id = 901;
  message.header.msgh_size = sizeof message;
  message.body.msgh_descriptor_count = 1;
  message.entry.name = entry; message.entry.disposition = MACH_MSG_TYPE_MOVE_SEND;
  message.entry.type = MACH_MSG_PORT_DESCRIPTOR;
  return mach_msg(&message.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof message, 0,
                  MACH_PORT_NULL, 3000, MACH_PORT_NULL) ? 5 : 0;
}
static void creator_exit(const char* program) {
  mach_port_t port = MACH_PORT_NULL;
  kern_return_t kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
  kr |= mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND);
  if (kr) { check(0, "creator transfer port"); return; }
  posix_spawnattr_t attr; posix_spawnattr_init(&attr);
  posix_spawnattr_setspecialport_np(&attr, port, TASK_BOOTSTRAP_PORT);
  pid_t child = 0; char* arguments[] = {(char*)program, "creator", NULL};
  int result = posix_spawn(&child, program, NULL, &attr, arguments, environ);
  posix_spawnattr_destroy(&attr);
  check(!result, "spawn independent exporting creator");
  struct { struct entry_message message; char trailer[128]; } received = {0};
  kr = result ? KERN_FAILURE : mach_msg(&received.message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT,
      0, sizeof received, port, 5000, MACH_PORT_NULL);
  check(!kr && received.message.body.msgh_descriptor_count == 1, "transfer entry from creator process");
  int status = 0;
  if (!result) waitpid(child, &status, 0);
  check(!result && WIFEXITED(status) && WEXITSTATUS(status) == 0, "creator exits before recipient mapping");
  mach_port_t entry = kr ? MACH_PORT_NULL : received.message.entry.name;
  uint8_t* mapping = entry ? map_port(entry, FALSE) : NULL;
  check(mapping && mapping[0] == 0x94 && mapping[length - 1] == 0x94,
        "file object survives unlink, source unmap and creator process exit");
  if (mapping) mach_vm_deallocate(mach_task_self(), (uint64_t)mapping, length);
  if (entry) mach_port_deallocate(mach_task_self(), entry);
  mach_port_deallocate(mach_task_self(), port);
  mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1);
}
static void cache_full_offset(void) {
  const size_t page = 16384;
  memory_object_size_t size = 2 * page;
  mach_port_t original = MACH_PORT_NULL, subrange = MACH_PORT_NULL;
  kern_return_t kr = mach_make_memory_entry_64(mach_task_self(), &size, 0,
      MAP_MEM_NAMED_CREATE | VM_PROT_READ | VM_PROT_WRITE, &original, MACH_PORT_NULL);
  uint8_t* owner = kr ? NULL : map_port_range(original, 2 * page, 0, FALSE);
  if (!owner) { check(0, "cache-full original entry"); return; }
  memset(owner, 0xa5, page); memset(owner + page, 0xb6, page);
  uint8_t* aliases[514] = {0};
  int mapped = 0;
  for (; mapped < 514; ++mapped) {
    aliases[mapped] = map_port_range(original, page, 0, FALSE);
    if (!aliases[mapped]) break;
  }
  check(mapped == 514, "fill and evict memory-entry mapping cache");
  size = page;
  kr = mach_make_memory_entry_64(mach_task_self(), &size, (uint64_t)(owner + page),
      VM_PROT_READ | VM_PROT_WRITE, &subrange, MACH_PORT_NULL);
  uint8_t* view = kr ? NULL : map_port_range(subrange, page, 0, FALSE);
  check(view && view[0] == 0xb6 && view[page - 1] == 0xb6,
        "cache-full named-entry subrange retains second-page offset");
  if (view) view[55] = 0xc7;
  check(view && owner[page + 55] == 0xc7 && owner[55] == 0xa5,
        "cache-full exported write reaches correct source page only");
  if (view) mach_vm_deallocate(mach_task_self(), (uint64_t)view, page);
  if (subrange) mach_port_deallocate(mach_task_self(), subrange);
  for (int i = 0; i < mapped; ++i) mach_vm_deallocate(mach_task_self(), (uint64_t)aliases[i], page);
  mach_vm_deallocate(mach_task_self(), (uint64_t)owner, 2 * page);
  mach_port_deallocate(mach_task_self(), original);
}
static void partial_eof_at(size_t file_offset) {
  size_t bytes = length - 2048;
  char filename[] = "/private/var/tmp/idroid-partial-eof-XXXXXX";
  int fd = mkstemp(filename);
  if (fd < 0 || ftruncate(fd, file_offset + bytes)) { check(0, "partial EOF file"); return; }
  uint8_t* source = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, file_offset);
  if (source == MAP_FAILED) { check(0, "partial EOF source"); close(fd); unlink(filename); return; }
  memset(source, 0x73, bytes);
  check(source[bytes] == 0 && source[length - 1] == 0, "original mmap has a legal zero-filled EOF tail");
  memory_object_size_t size = length; mach_port_t entry = MACH_PORT_NULL;
  kern_return_t kr = mach_make_memory_entry_64(mach_task_self(), &size, (uint64_t)source,
      MAP_MEM_VM_SHARE | MAP_MEM_USE_DATA_ADDR | VM_PROT_READ | VM_PROT_WRITE, &entry, MACH_PORT_NULL);
  check(!kr, "export non-page-aligned file with VM_SHARE and USE_DATA_ADDR");
  uint8_t* shared = kr ? NULL : map_port(entry, FALSE);
  check(shared && shared[0] == 0x73 && shared[bytes - 1] == 0x73 &&
        shared[bytes] == 0 && shared[length - 1] == 0, "shared entry retains head, last data byte and zero-filled tail");
  uint8_t* snapshot = kr ? NULL : map_port(entry, TRUE);
  check(snapshot && snapshot[0] == 0x73 && snapshot[bytes - 1] == 0x73 &&
        snapshot[bytes] == 0 && snapshot[length - 1] == 0, "COPYTRUE retains head, last data byte and zero-filled EOF tail");
  source[17] = 0x84; source[bytes - 1] = 0x95;
  check(snapshot && snapshot[17] == 0x73 && snapshot[bytes - 1] == 0x73,
        "partial-EOF COPYTRUE stays frozen after original file writes");
  struct stat info = {0};
  check(!fstat(fd, &info) && info.st_size == (off_t)(file_offset + bytes), "snapshot never grows the original nonaligned file");
  if (snapshot) mach_vm_deallocate(mach_task_self(), (uint64_t)snapshot, length);
  if (shared) mach_vm_deallocate(mach_task_self(), (uint64_t)shared, length);
  if (entry) mach_port_deallocate(mach_task_self(), entry);
  munmap(source, length); close(fd); unlink(filename);
}
static void partial_eof(void) { partial_eof_at(0); partial_eof_at(16384); }
static void shared_anonymous(void) {
  const size_t page = 16384;
  // The exact IconServices allocation flags/tag seen before its failed MIG4817.
  uint8_t* source = mmap(NULL, length, PROT_READ | PROT_WRITE,
      MAP_ANON | MAP_SHARED | MAP_NOCACHE, VM_MAKE_TAG(73), 0);
  if (source == MAP_FAILED) { check(0, "tag73 shared anonymous allocation"); return; }
  memset(source, 0x26, length);
  int command[2], answer[2];
  if (pipe(command) || pipe(answer)) { check(0, "anonymous observer pipes"); return; }
  pid_t child = fork();
  if (!child) {
    close(command[1]); close(answer[0]); uint8_t go = 0, values[2] = {0};
    if (read(command[0], &go, 1) == 1) { values[0] = source[17]; values[1] = source[page + 29]; }
    (void)write(answer[1], values, 2); _exit(0);
  }
  close(command[0]); close(answer[1]); check(child > 0, "fork existing shared anonymous observer");
  memory_object_size_t size = length; mach_port_t entry = MACH_PORT_NULL;
  kern_return_t kr = mach_make_memory_entry_64(mach_task_self(), &size, (uint64_t)source,
      MAP_MEM_VM_SHARE | VM_PROT_READ | VM_PROT_WRITE, &entry, MACH_PORT_NULL);
  check(!kr, "export actual tag73 shared anonymous object");
  uint8_t* view = kr ? NULL : map_port(entry, FALSE);
  source[17] = 0x37;
  if (view) view[page + 29] = 0x48;
  check(view && view[17] == 0x37 && source[page + 29] == 0x48,
        "shared anonymous owner and exported view retain the same object");
  if (child > 0) {
    uint8_t go = 1, values[2] = {0}; (void)write(command[1], &go, 1);
    ssize_t got = read(answer[0], values, 2);
    check(got == 2 && values[0] == 0x37 && values[1] == (view ? 0x48 : 0x26),
          "preexisting fork mapping observes real shared anonymous writes");
    int status = 0; waitpid(child, &status, 0);
  }
  close(command[1]); close(answer[0]);
  if (entry) mach_port_deallocate(mach_task_self(), entry);
  size = page; entry = MACH_PORT_NULL;
  kr = view ? mach_make_memory_entry_64(mach_task_self(), &size, (uint64_t)(view + page),
      MAP_MEM_VM_SHARE | VM_PROT_READ | VM_PROT_WRITE, &entry, MACH_PORT_NULL) : KERN_FAILURE;
  uint8_t* again = kr ? NULL : map_port_range(entry, page, 0, FALSE);
  check(again && again[29] == 0x48, "portless shared anonymous mapping re-exports correct subrange");
  if (again) again[45] = 0x59;
  check(again && source[page + 45] == 0x59 && view[page + 45] == 0x59,
        "shared anonymous re-export preserves live aliases");
  if (again) mach_vm_deallocate(mach_task_self(), (uint64_t)again, page);
  if (entry) mach_port_deallocate(mach_task_self(), entry);
  if (view) mach_vm_deallocate(mach_task_self(), (uint64_t)view, length);
  munmap(source, length);
  uint8_t* sparse = mmap(NULL, length, PROT_READ | PROT_WRITE,
      MAP_ANON | MAP_SHARED | MAP_NOCACHE | MAP_NORESERVE, VM_MAKE_TAG(73), 0);
  check(sparse != MAP_FAILED && sparse[0] == 0 && sparse[length - 1] == 0,
        "shared anonymous NORESERVE allocation retains zero initialization");
  if (sparse != MAP_FAILED) munmap(sparse, length);
}
static int churn(int anonymous) {
  for (int i = 0; i < 2600; ++i) {
    char filename[] = "/private/var/tmp/idroid-export-churn-XXXXXX";
    int fd = anonymous ? -1 : mkstemp(filename);
    if (!anonymous && (fd < 0 || ftruncate(fd, 16384))) { check(0, "churn file"); break; }
    int flags = MAP_SHARED | (anonymous ? MAP_ANON | MAP_NOCACHE | ((i & 1) ? MAP_NORESERVE : 0) : 0);
    uint8_t* source = mmap(NULL, 16384, PROT_READ | PROT_WRITE, flags, anonymous ? VM_MAKE_TAG(73) : fd, 0);
    if (source == MAP_FAILED) { check(0, "churn source"); if (fd >= 0) { close(fd); unlink(filename); } break; }
    source[0] = (uint8_t)i;
    memory_object_size_t size = 16384; mach_port_t entry = MACH_PORT_NULL;
    kern_return_t kr = mach_make_memory_entry_64(mach_task_self(), &size, (uint64_t)source,
        VM_PROT_READ | VM_PROT_WRITE, &entry, MACH_PORT_NULL);
    if (fd >= 0) { unlink(filename); close(fd); }
    uint8_t* view = kr ? NULL : map_port_range(entry, size, 0, FALSE);
    if (!view || view[0] != (uint8_t)i) { check(0, "churn retained source bytes"); break; }
    mach_vm_deallocate(mach_task_self(), (uint64_t)view, size);
    mach_port_deallocate(mach_task_self(), entry);
    munmap(source, 16384);
    if (!(i % 650)) { printf("churn checkpoint=%d\n", i); sleep(1); }
  }
  printf("churn finished failures=%d\n", failures); sleep(1);
  return failures ? 1 : 0;
}
static void* after_main_exit(void* unused) {
  (void)unused;
  usleep(200000);
  check(!pthread_main_np(), "worker continues after guest main pthread_exit");
  partial_eof();
  printf("failures=%d\n%s\n", failures, failures ? "FAILED" : "done");
  _exit(failures ? 1 : 0);
}
int main(int argc, char** argv) {
  setbuf(stdout, NULL);
  if (argc > 1 && !strcmp(argv[1], "creator")) return creator_child();
  if (argc > 1 && !strcmp(argv[1], "churn")) return churn(0);
  if (argc > 1 && !strcmp(argv[1], "churn-anon")) return churn(1);
  if (argc > 1 && !strcmp(argv[1], "cold-cache")) {
    cache_full_offset(); printf("failures=%d\n%s\n", failures, failures ? "FAILED" : "done"); return failures ? 1 : 0;
  }
  if (argc > 1 && !strcmp(argv[1], "partial-eof")) {
    partial_eof(); printf("failures=%d\n%s\n", failures, failures ? "FAILED" : "done"); return failures ? 1 : 0;
  }
  if (argc > 1 && !strcmp(argv[1], "main-exit")) {
    pthread_t worker;
    if (pthread_create(&worker, NULL, after_main_exit, NULL)) return 2;
    pthread_exit(NULL);
  }
  if (argc > 1 && !strcmp(argv[1], "shared-anon")) {
    shared_anonymous(); printf("failures=%d\n%s\n", failures, failures ? "FAILED" : "done"); return failures ? 1 : 0;
  }
  shared_file_export();
  mutable_entry_copy();
  shared_file_copy();
  offset_lifetime();
  creator_exit(argv[0]);
  cache_full_offset();
  partial_eof();
  shared_anonymous();
  printf("failures=%d\n%s\n", failures, failures ? "FAILED" : "done");
  return failures ? 1 : 0;
}
