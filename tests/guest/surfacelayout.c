// Public IOSurface block-element layout controls. Never access rejected/unsafe pixels.
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
struct Case {
  const char* name;
  int64_t width, height, bytes, ew, eh, row, allocation, offset, size;
  unsigned planes;
  int reject;
};
static int failures;
static void number(CFMutableDictionaryRef d, CFStringRef key, int64_t value) {
  CFNumberRef n = CFNumberCreate(NULL, kCFNumberSInt64Type, &value);
  CFDictionarySetValue(d, key, n); CFRelease(n);
}
static CFMutableDictionaryRef dictionary(void) {
  return CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
}
static uint64_t rounded(uint64_t value, uint64_t alignment) {
  return ((value + alignment - 1) / alignment) * alignment;
}
static void run(const struct Case* c) {
  CFMutableDictionaryRef d = dictionary();
  number(d, kIOSurfaceWidth, c->width); number(d, kIOSurfaceHeight, c->height);
  number(d, kIOSurfaceBytesPerElement, c->bytes);
  number(d, kIOSurfaceElementWidth, c->ew); number(d, kIOSurfaceElementHeight, c->eh);
  if (!strcmp(c->name, "safari-tile")) number(d, kIOSurfacePixelFormat, 0x26773372);
  if (c->row) number(d, kIOSurfaceBytesPerRow, c->row);
  if (c->allocation) number(d, kIOSurfaceAllocSize, c->allocation);
  if (!c->planes && c->offset) number(d, kIOSurfaceOffset, c->offset);
  if (c->planes) {
    CFMutableArrayRef planes = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
    for (unsigned i = 0; i < c->planes; ++i) {
      CFMutableDictionaryRef p = dictionary();
      number(p, kIOSurfacePlaneWidth, i ? 16 : c->width);
      number(p, kIOSurfacePlaneHeight, i ? 8 : c->height);
      number(p, kIOSurfacePlaneBytesPerElement, i ? 8 : c->bytes);
      number(p, kIOSurfacePlaneElementWidth, i ? 2 : c->ew);
      number(p, kIOSurfacePlaneElementHeight, i ? 2 : c->eh);
      if (c->row || i) number(p, kIOSurfacePlaneBytesPerRow, i ? 256 : c->row);
      if (c->offset || i) number(p, kIOSurfacePlaneOffset, i ? 32768 : c->offset);
      if (c->size || i) number(p, kIOSurfacePlaneSize, i ? 4096 : c->size);
      CFArrayAppendValue(planes, p); CFRelease(p);
    }
    CFDictionarySetValue(d, kIOSurfacePlaneInfo, planes); CFRelease(planes);
  }
  IOSurfaceRef s = IOSurfaceCreate(d); CFRelease(d);
  printf("CASE %s accepted=%d", c->name, s != NULL);
  if (!s) {
    printf("\n");
    if (!c->reject) { printf("FAILED: expected valid layout %s\n", c->name); ++failures; }
    return;
  }
  size_t row = IOSurfaceGetBytesPerRow(s), allocation = IOSurfaceGetAllocSize(s);
  printf(" width=%zu height=%zu row=%zu alloc=%zu bpe=%zu ew=%zu eh=%zu planes=%zu",
      IOSurfaceGetWidth(s), IOSurfaceGetHeight(s), row, allocation, IOSurfaceGetBytesPerElement(s),
      IOSurfaceGetElementWidth(s), IOSurfaceGetElementHeight(s), IOSurfaceGetPlaneCount(s));
  for (size_t i = 0; i < IOSurfaceGetPlaneCount(s); ++i)
    printf(" p%zu={w:%zu,h:%zu,row:%zu,bpe:%zu,ew:%zu,eh:%zu,off:%llu}", i,
        IOSurfaceGetWidthOfPlane(s,i), IOSurfaceGetHeightOfPlane(s,i), IOSurfaceGetBytesPerRowOfPlane(s,i),
        IOSurfaceGetBytesPerElementOfPlane(s,i), IOSurfaceGetElementWidthOfPlane(s,i), IOSurfaceGetElementHeightOfPlane(s,i),
        (unsigned long long)((uintptr_t)IOSurfaceGetBaseAddressOfPlane(s,i) - (uintptr_t)IOSurfaceGetBaseAddress(s)));
  printf("\n");
  if (c->reject) { printf("FAILED: rejected-input control accepted %s\n", c->name); ++failures; }
  else {
    uint64_t expected = c->row ? (uint64_t)c->row : IOSurfaceAlignProperty(
        c->planes ? kIOSurfacePlaneBytesPerRow : kIOSurfaceBytesPerRow,
        ((c->width + c->ew - 1) / c->ew) * c->bytes);
    uint64_t actual = c->planes ? IOSurfaceGetBytesPerRowOfPlane(s, 0) : row;
    if (actual != expected) { printf("FAILED: %s row=%llu expected=%llu\n", c->name,
        (unsigned long long)actual, (unsigned long long)expected); ++failures; }
    // Real Darwin defaults differ: nonplanar allocation uses pixel height;
    // a planar size uses the rounded count of complete element rows.
    uint64_t extent = expected * (c->planes ? ((c->height + c->eh - 1) / c->eh) : c->height);
    if (!c->allocation && !c->size && c->planes < 2) {
      uint64_t required = rounded(extent + c->offset, (uint64_t)sysconf(_SC_PAGESIZE));
      if (allocation != required) { printf("FAILED: %s allocation=%zu expected=%llu\n", c->name, allocation,
          (unsigned long long)required); ++failures; }
    }
    if (c->allocation && allocation != rounded(c->allocation, sysconf(_SC_PAGESIZE))) {
      printf("FAILED: explicit allocation changed for %s\n", c->name); ++failures;
    }
    if (c->planes && c->offset && (uintptr_t)IOSurfaceGetBaseAddressOfPlane(s, 0) -
        (uintptr_t)IOSurfaceGetBaseAddress(s) != (uintptr_t)c->offset) {
      printf("FAILED: explicit plane offset changed for %s\n", c->name); ++failures;
    }
  }
  CFRelease(s);
}
int main(void) {
  setbuf(stdout, NULL);
  printf("align row=%zu planeRow=%zu alloc=%zu page=%ld\n", IOSurfaceGetPropertyAlignment(kIOSurfaceBytesPerRow),
      IOSurfaceGetPropertyAlignment(kIOSurfacePlaneBytesPerRow), IOSurfaceGetPropertyAlignment(kIOSurfaceAllocSize),
      sysconf(_SC_PAGESIZE));
  const struct Case cases[] = {
    {"pixel",64,32,4,1,1,0,0,0,0,0,0},
    {"block16x1-plain",1536,1536,64,16,1,0,0,0,0,0,0},
    {"block16x1-plane",1536,1536,64,16,1,0,0,0,0,1,0},
    {"tile16x16-plain",1536,1536,1024,16,16,0,0,0,0,0,0},
    {"tile16x16-plane",1536,1536,1024,16,16,0,0,0,0,1,0},
    {"safari-tile",1536,1536,1024,16,16,0,0x924000,0,0x924000,1,0},
    {"tile4x4-plain",65,35,16,4,4,0,0,0,0,0,0},
    {"tile4x4-plane",65,35,16,4,4,0,0,0,0,1,0},
    {"explicit-plain",64,32,16,4,4,512,65536,4096,0,0,0},
    {"plain-offset-default",64,32,4,1,1,0,0,16384,0,0,0},
    {"explicit-planes",64,32,16,4,4,512,65536,4096,16384,2,0},
    {"small-row",128,4,4,1,1,64,0,0,0,0,1},
    {"small-allocation",128,128,4,1,1,0,16384,0,0,0,1},
    {"overflow-width",INT64_MAX,1,64,1,1,0,16384,0,0,0,1},
    {"negative-plane-offset",64,32,4,1,1,0,16384,-64,256,1,1},
    {"zero-element-width",64,32,4,0,1,0,0,0,0,0,1},
    {"zero-element-height",64,32,4,1,0,0,0,0,0,0,1},
    {"oversized-element-width",64,32,4,256,1,0,0,0,0,0,1},
    {"small-plane-size",64,32,4,1,1,0,0,0,256,1,1},
    {"oversized-element-bytes",64,32,65536,1,1,0,0,0,0,0,1},
    {"zero-element-bytes",64,32,0,1,1,0,0,0,0,0,1},
    {"overflow-allocation",64,32,4,1,1,0,INT64_MAX,0,0,0,1},
    {"overflow-plane-offset",64,32,4,1,1,0,16384,INT64_MAX,8192,1,1},
  };
  for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; ++i) run(&cases[i]);
  printf("surfacelayout failures=%d\n%s\n", failures, failures ? "FAILED" : "done");
  return failures ? 1 : 0;
}
