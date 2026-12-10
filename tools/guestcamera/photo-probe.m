// Read-only PhotoKit authorization probe. Never requests permission or imports assets.
#import <Foundation/Foundation.h>
#import <Photos/Photos.h>
#include <signal.h>
#include <stdio.h>
#include <unistd.h>

static void expired(int signal) {
  (void)signal;
  static const char message[] = "PhotoKit authorization probe timed out\n";
  write(STDERR_FILENO, message, sizeof message - 1);
  _exit(124);
}
int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  signal(SIGALRM, expired);
  alarm(15);
  @autoreleasepool {
    printf("PhotoKit: authorization only; no prompt, capture, import, or library enumeration\n");
    printf("probe bundle=%s\n", NSBundle.mainBundle.bundleIdentifier.UTF8String ?: "(none)");
    printf("status: 0 notDetermined, 1 restricted, 2 denied, 3 authorized, 4 limited\n");
    printf("add-only=%ld\n", (long)[PHPhotoLibrary authorizationStatusForAccessLevel:PHAccessLevelAddOnly]);
    printf("read-write=%ld\n", (long)[PHPhotoLibrary authorizationStatusForAccessLevel:PHAccessLevelReadWrite]);
    printf("CLI identity differs from Camera.app; Camera bridge logs its own authorization on a new shutter request\n");
  }
  alarm(0);
  return 0;
}
