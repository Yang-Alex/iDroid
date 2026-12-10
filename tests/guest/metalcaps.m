// Read the real adapter's capability selectors without changing state.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <stdio.h>
#include <string.h>
int main(void) {
  @autoreleasepool {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) { puts("Metal device unavailable"); return 2; }
    printf("Metal device class=%s name=%s\n", object_getClassName(device), device.name.UTF8String);
    const char *names[] = {"areRasterOrderGroupsSupported", "supportsRasterOrderGroups", "supportsRasterOrderGroupsColorAttachment"};
    for (unsigned i=0; i<sizeof names/sizeof names[0]; ++i) {
      SEL sel=sel_registerName(names[i]);
      Method method=class_getInstanceMethod(object_getClass(device),sel);
      if (!method) { printf("%s unavailable\n",names[i]); continue; }
      char *type=method_copyReturnType(method);
      BOOL valid=type && (!strcmp(type,"B") || !strcmp(type,"c")) && method_getNumberOfArguments(method)==2;
      if (valid) printf("%s=%d encoding=%s\n",names[i], ((BOOL(*)(id,SEL))objc_msgSend)(device,sel) ? 1 : 0,method_getTypeEncoding(method));
      else printf("%s unsupported signature=%s\n",names[i],method_getTypeEncoding(method));
      free(type);
    }
    puts("done");
  }
  return 0;
}
