// Real IOSurface pixels/seed across independent processes and Mach descriptors.
// Uses public IOSurface APIs and inherited registered-port rendezvous; preserves bootstrap.
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>
#include <mach/mach.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;
enum { kWidth = 37, kHeight = 19 };
static int failures;
static void check(int good, const char* what) {
  printf("%s: %s\n", good ? "ok" : "FAILED", what);
  failures += !good;
}
struct SurfaceMessage {
  mach_msg_header_t header;
  mach_msg_body_t body;
  mach_msg_port_descriptor_t surface;
  uint32_t seed, id;
};
struct Control { mach_msg_header_t header; uint32_t stage, seed; };
static kern_return_t receive(void* buffer, size_t size, mach_port_t port) {
  memset(buffer, 0, size);
  return mach_msg(buffer, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, (mach_msg_size_t)size,
                  port, 5000, MACH_PORT_NULL);
}
static kern_return_t control(mach_port_t port, uint32_t stage, uint32_t seed) {
  struct Control c = {0};
  c.header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
  c.header.msgh_remote_port = port; c.header.msgh_id = 902;
  c.header.msgh_size = sizeof c; c.stage = stage; c.seed = seed;
  return mach_msg(&c.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof c, 0,
                  MACH_PORT_NULL, 5000, MACH_PORT_NULL);
}
static uint32_t pixel(size_t x, size_t y, uint32_t salt) {
  return 0xff000000u | (((uint32_t)x * 7 + salt) & 255) << 16 |
      (((uint32_t)y * 11 + salt) & 255) << 8 | (((uint32_t)x ^ (uint32_t)y ^ salt) & 255);
}
static int pixels(IOSurfaceRef s, uint32_t salt, int write) {
  uint32_t seed = 0;
  if (IOSurfaceLock(s, write ? 0 : kIOSurfaceLockReadOnly, &seed)) return 0;
  size_t row = IOSurfaceGetBytesPerRow(s);
  uint8_t* base = IOSurfaceGetBaseAddress(s); int good = base != NULL && row >= kWidth * 4;
  if (good) for (size_t y = 0; y < kHeight; ++y) {
    uint32_t* line = (uint32_t*)(base + y * row);
    for (size_t x = 0; x < kWidth; ++x) {
      if (write) line[x] = pixel(x, y, salt);
      else if (line[x] != pixel(x, y, salt)) good = 0;
    }
  }
  if (IOSurfaceUnlock(s, write ? 0 : kIOSurfaceLockReadOnly, &seed)) good = 0;
  return good;
}
static IOSurfaceRef create_surface(void) {
  const void* keys[] = {kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement, kIOSurfacePixelFormat};
  int32_t values[] = {kWidth, kHeight, 4, (int32_t)0x42475241};
  CFNumberRef numbers[4];
  for (int i = 0; i < 4; ++i) numbers[i] = CFNumberCreate(NULL, kCFNumberSInt32Type, &values[i]);
  CFDictionaryRef properties = CFDictionaryCreate(NULL, keys, (const void**)numbers, 4,
      &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  IOSurfaceRef surface = IOSurfaceCreate(properties);
  CFRelease(properties);
  for (int i = 0; i < 4; ++i) CFRelease(numbers[i]);
  return surface;
}
static int creator(int move) {
  IOSurfaceRef s = create_surface();
  check(s != NULL, "creator surface"); if (!s) return 1;
  check(pixels(s, 17, 1), "creator writes asymmetric full image");
  mach_port_t endpoint = MACH_PORT_NULL, rendezvous = MACH_PORT_NULL;
  kern_return_t kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &endpoint);
  mach_port_array_t inherited = NULL; mach_msg_type_number_t inherited_count = 0;
  kr |= mach_ports_lookup(mach_task_self(), &inherited, &inherited_count);
  if (!kr && inherited_count) rendezvous = inherited[0];
  if (inherited) vm_deallocate(mach_task_self(), (vm_address_t)inherited, inherited_count * sizeof(mach_port_t));
  if (!rendezvous) kr = KERN_INVALID_NAME;
  mach_port_t exported = IOSurfaceCreateMachPort(s);
  check(!kr && exported != MACH_PORT_NULL, "creator creates surface port and rendezvous");
  if (kr || !exported) { CFRelease(s); return 1; }
  struct SurfaceMessage m = {0};
  m.header.msgh_bits = MACH_MSGH_BITS_COMPLEX |
      MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND);
  m.header.msgh_remote_port = rendezvous; m.header.msgh_local_port = endpoint;
  m.header.msgh_size = sizeof m; m.header.msgh_id = 901;
  m.body.msgh_descriptor_count = 1; m.surface.name = exported;
  m.surface.disposition = move ? MACH_MSG_TYPE_MOVE_SEND : MACH_MSG_TYPE_COPY_SEND;
  m.surface.type = MACH_MSG_PORT_DESCRIPTOR;
  m.seed = IOSurfaceGetSeed(s); m.id = IOSurfaceGetID(s);
  kr = mach_msg(&m.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof m, 0,
      MACH_PORT_NULL, 5000, MACH_PORT_NULL);
  check(!kr, "creator sends actual Mach port descriptor");
  mach_port_urefs_t refs = 0;
  kern_return_t refs_kr = mach_port_get_refs(mach_task_self(), exported, MACH_PORT_RIGHT_SEND, &refs);
  check(move ? (refs_kr == KERN_INVALID_NAME || (!refs_kr && !refs)) : (!refs_kr && refs > 0),
        move ? "MOVE_SEND removes creator's surface port name" : "COPY_SEND retains creator's send right");
  struct { struct Control message; char trailer[128]; } ack;
  kr = receive(&ack, sizeof ack, endpoint);
  check(!kr && ack.message.stage == 1, "creator receives receiver-write acknowledgement");
  if (!kr) {
    check(pixels(s, 43, 0), "receiver writes reach creator's original mapping");
    check(IOSurfaceGetSeed(s) == ack.message.seed && ack.message.seed != m.seed,
          "creator sees receiver's changed shared seed");
  }
  if (!move) mach_port_deallocate(mach_task_self(), exported);
  CFRelease(s); // Receiver alone must keep the surface alive from this point.
  check(!control(rendezvous, failures ? 99 : 2, 0), "creator publishes final release acknowledgement");
  mach_port_mod_refs(mach_task_self(), endpoint, MACH_PORT_RIGHT_RECEIVE, -1);
  mach_port_deallocate(mach_task_self(), rendezvous);
  return failures ? 1 : 0;
}
static void scenario(const char* program, int move) {
  printf("scenario=%s\n", move ? "MOVE_SEND" : "COPY_SEND");
  mach_port_t port = MACH_PORT_NULL;
  kern_return_t kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
  if (!kr) kr = mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND);
  check(!kr, "receiver rendezvous endpoint"); if (kr) return;
  posix_spawnattr_t attr; posix_spawnattr_init(&attr);
  mach_port_array_t saved = NULL; mach_msg_type_number_t saved_count = 0;
  kr = mach_ports_lookup(mach_task_self(), &saved, &saved_count);
  if (!kr) kr = mach_ports_register(mach_task_self(), &port, 1);
  check(!kr, "register child rendezvous while preserving system bootstrap");
  if (kr) return;
  char* args[] = {(char*)program, move ? "creator-move" : "creator-copy", NULL};
  pid_t child = 0; int result = posix_spawn(&child, program, NULL, &attr, args, environ);
  mach_ports_register(mach_task_self(), saved, saved_count);
  for (mach_msg_type_number_t i = 0; i < saved_count; ++i)
    if (saved[i]) mach_port_deallocate(mach_task_self(), saved[i]);
  if (saved) vm_deallocate(mach_task_self(), (vm_address_t)saved, saved_count * sizeof(mach_port_t));
  posix_spawnattr_destroy(&attr);
  printf("creator_pid=%d\n", child);
  check(!result, "spawn independent surface creator");
  struct { struct SurfaceMessage message; char trailer[128]; } received;
  kr = result ? KERN_FAILURE : receive(&received, sizeof received, port);
  check(!kr && received.message.header.msgh_id == 901 &&
      received.message.body.msgh_descriptor_count == 1 &&
      received.message.surface.type == MACH_MSG_PORT_DESCRIPTOR &&
      received.message.surface.disposition == MACH_MSG_TYPE_PORT_SEND,
      "receiver gets a translated send-right descriptor");
  IOSurfaceRef s = kr ? NULL : IOSurfaceLookupFromMachPort(received.message.surface.name);
  check(s != NULL, "lookup transferred IOSurface port");
  if (s) {
    check(IOSurfaceGetID(s) == received.message.id && IOSurfaceGetWidth(s) == kWidth &&
        IOSurfaceGetHeight(s) == kHeight && IOSurfaceGetPixelFormat(s) == 0x42475241,
        "transferred surface identity and layout");
    mach_port_deallocate(mach_task_self(), received.message.surface.name);
    check(pixels(s, 17, 0), "real pixels survive received port-name deallocation");
    check(IOSurfaceGetSeed(s) == received.message.seed, "receiver observes creator's exact seed");
    check(pixels(s, 43, 1), "receiver writes full image through shared mapping");
  }
  if (!kr) {
    check(!control(received.message.header.msgh_remote_port, 1, s ? IOSurfaceGetSeed(s) : 0),
          "receiver acknowledges shared write and seed");
    mach_port_deallocate(mach_task_self(), received.message.header.msgh_remote_port);
  }
  struct { struct Control message; char trailer[128]; } ack;
  kr = result ? KERN_FAILURE : receive(&ack, sizeof ack, port);
  check(!kr && ack.message.stage == 2, "creator released original object and surface right");
  int status = 0;
  if (!result) waitpid(child, &status, 0);
  check(!result && WIFEXITED(status) && !WEXITSTATUS(status), "creator exits successfully before final alias checks");
  if (s) {
    check(pixels(s, 43, 0), "alias survives original creator process and port names disappearing");
    mach_port_t again = IOSurfaceCreateMachPort(s);
    CFRelease(s); s = NULL;
    IOSurfaceRef last = again ? IOSurfaceLookupFromMachPort(again) : NULL;
    check(last != NULL, "re-export alone retains surface after last prior CF object release");
    if (again) mach_port_deallocate(mach_task_self(), again);
    if (last) { check(pixels(last, 43, 0), "re-exported alias retains exact final pixels without port name"); CFRelease(last); }
  }
  mach_port_deallocate(mach_task_self(), port);
  mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1);
}
int main(int argc, char** argv) {
  setbuf(stdout, NULL);
  if (argc > 1 && !strcmp(argv[1], "creator-copy")) return creator(0);
  if (argc > 1 && !strcmp(argv[1], "creator-move")) return creator(1);
  scenario(argv[0], 0); scenario(argv[0], 1);
  printf("surfaceipc failures=%d\n%s\n", failures, failures ? "FAILED" : "done");
  return failures ? 1 : 0;
}
