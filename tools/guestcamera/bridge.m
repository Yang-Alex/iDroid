// Camera.app-only foreground hand-off. Does not alter the firmware executable,
// start AVFoundation, or make a request during prewarming/background launch.
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/clock.h>
#include <mach/mach.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static id activeObserver;
static unsigned long sequence;
static const char directory[] = "/private/var/idroid/camera-requests";
extern void IDroidPhotoImporterStart(void);

static void requestHostCamera(void) {
  if (![NSBundle.mainBundle.bundleIdentifier isEqualToString:@"com.apple.camera"] ||
      UIApplication.sharedApplication.applicationState != UIApplicationStateActive) return;
  // ikernel's clock service returns host CLOCK_MONOTONIC (mig.cpp). Guest
  // mach_absolute_time/clock_gettime can instead use the emulated boot offset.
  // This explicit service matches Android System.nanoTime without wall-clock drift.
  clock_serv_t clock = MACH_PORT_NULL;
  mach_timespec_t now;
  if (host_get_clock_service(mach_host_self(), SYSTEM_CLOCK, &clock) != KERN_SUCCESS) return;
  kern_return_t result = clock_get_time(clock, &now);
  mach_port_deallocate(mach_task_self(), clock);
  if (result != KERN_SUCCESS) return;
  unsigned long long ns = (unsigned long long)now.tv_sec * 1000000000ull + now.tv_nsec;
  char pending[256], target[256], data[160];
  unsigned long serial = ++sequence;
  snprintf(pending, sizeof pending, "%s/.request-%d-%llu-%lu", directory, getpid(), ns, serial);
  snprintf(target, sizeof target, "%s/camera-request", directory);
  int count = snprintf(data, sizeof data, "IDCAM1 %llu %d %lu\n", ns, getpid(), serial);
  int fd = open(pending, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0644);
  if (fd < 0) { NSLog(@"iDroidCamera: cannot create foreground request: %s", strerror(errno)); return; }
  ssize_t written = write(fd, data, (size_t)count);
  bool good = written == count;
  if (close(fd) != 0) good = false;
  if (good && rename(pending, target) == 0) {
    NSLog(@"iDroidCamera: foreground request %llu-%lu", ns, serial);
  } else {
    unlink(pending);
    NSLog(@"iDroidCamera: cannot publish foreground request: %s", strerror(errno));
  }
}

__attribute__((constructor)) static void installCameraBridge(void) {
  @autoreleasepool {
    if (![NSBundle.mainBundle.bundleIdentifier isEqualToString:@"com.apple.camera"]) return;
    IDroidPhotoImporterStart();
    // Camera remains an ordinary guest app. Only its actual transition to active
    // asks the foreground Android panel to open its clearly labelled camera UI.
    activeObserver = [NSNotificationCenter.defaultCenter
        addObserverForName:UIApplicationDidBecomeActiveNotification object:nil
        queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *notification) {
          (void)notification;
          requestHostCamera();
        }];
    NSLog(@"iDroidCamera: foreground bridge loaded");
  }
}
