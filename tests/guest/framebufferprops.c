// SPDX-License-Identifier: GPL-3.0-or-later

// Existing registry.bin files must expose the same single-plane framebuffer
// answer as newly prepared firmware, without changing the file on disk.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <stdio.h>

int main(void) {
  io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault,
                                                     IOServiceMatching("IOMobileFramebufferShim"));
  if (!service) { puts("framebuffer missing"); return 1; }
  CFTypeRef value = IORegistryEntryCreateCFProperty(service, CFSTR("IOMFBRGBMultiPlaneSupportKey"),
                                                    kCFAllocatorDefault, 0);
  int bad = !value || CFGetTypeID(value) != CFBooleanGetTypeID() || CFBooleanGetValue((CFBooleanRef)value);
  if (value) CFRelease(value);
  IOObjectRelease(service);
  puts(bad ? "single-plane framebuffer: FAILED" : "single-plane framebuffer: ok");
  if (!bad) puts("done");
  return bad;
}
