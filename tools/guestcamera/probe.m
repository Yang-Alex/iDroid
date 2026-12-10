// Read-only AVFoundation discovery probe. Does not request permission, start a
// capture session, display a camera, or take a photo.
#import <Foundation/Foundation.h>
#import <AVFoundation/AVFoundation.h>
#include <signal.h>
#include <stdio.h>
#include <unistd.h>

static void expired(int sig) {
  (void)sig;
  static const char text[] = "camera probe: discovery timed out after 15 seconds\n";
  write(STDERR_FILENO, text, sizeof(text) - 1);
  _exit(124);
}

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  signal(SIGALRM, expired);
  alarm(15);
  @autoreleasepool {
    printf("camera probe: AVFoundation discovery only; no session/capture\n");
    AVAuthorizationStatus authorization = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo];
    printf("video authorization = %ld (0 not determined, 1 restricted, 2 denied, 3 authorized)\n",
           (long)authorization);
    printf("discovering physical wide-angle cameras...\n");
    AVCaptureDeviceDiscoverySession *discovery = [AVCaptureDeviceDiscoverySession
        discoverySessionWithDeviceTypes:@[AVCaptureDeviceTypeBuiltInWideAngleCamera]
        mediaType:AVMediaTypeVideo position:AVCaptureDevicePositionUnspecified];
    NSArray<AVCaptureDevice *> *devices = discovery.devices;
    printf("discovery count = %lu\n", (unsigned long)devices.count);
    for (AVCaptureDevice *device in devices) {
      printf("device: name=%s type=%s position=%ld connected=%d suspended=%d formats=%lu\n",
             device.localizedName.UTF8String, device.deviceType.UTF8String, (long)device.position,
             device.connected, device.suspended, (unsigned long)device.formats.count);
    }
    alarm(0);
    printf("camera probe: finished; discovery is not proof of working capture\n");
  }
  return 0;
}
