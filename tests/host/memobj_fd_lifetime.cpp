// Uses the actual descriptor-keeper implementation, with unreachable VM/IPC
// sections discarded at link time. No production command-line test switch.
#include "../../kernel/memobj.cpp"
#include <pthread.h>
#include <stdarg.h>

namespace idroid {
uint32_t g_log_mask = static_cast<uint32_t>(Log::kVm);
void logf(const char* format, ...) {
  va_list arguments; va_start(arguments, format); vfprintf(stderr, format, arguments); va_end(arguments);
  fputc('\n', stderr);
}
[[noreturn]] void fatal(const char* format, ...) {
  va_list arguments; va_start(arguments, format); vfprintf(stderr, format, arguments); va_end(arguments);
  _exit(99);
}
}

static void* initialize(void*) {
  idroid::shm::init();
  idroid::memobj::init();
  return nullptr;
}
int main() {
  setbuf(stdout, nullptr);
  pthread_t initializer;
  if (pthread_create(&initializer, nullptr, initialize, nullptr) || pthread_join(initializer, nullptr)) return 2;
  // The creating host thread is truly dead; the process and its main thread live.
  usleep(200000);
  int fd = static_cast<int>(syscall(SYS_memfd_create, "memobj-lifetime", 1));
  if (fd < 0 || write(fd, "kept", 4) != 4) return 3;
  int put = idroid::memobj::fd_service(idroid::memobj::kFdPut, 1, 1, fd);
  close(fd);
  int got = idroid::memobj::fd_service(idroid::memobj::kFdGet, 1, 1);
  char bytes[4] = {};
  bool good = !put && got >= 0 && pread(got, bytes, sizeof bytes, 0) == sizeof bytes && !memcmp(bytes, "kept", 4);
  if (got >= 0) close(got);
  if (!put) idroid::memobj::fd_service(idroid::memobj::kFdDrop, 1, 1);
  printf("%s: descriptor keeper survives creating host thread exit\n", good ? "ok" : "FAILED");
  puts(good ? "done" : "FAILED");
  return good ? 0 : 1;
}
