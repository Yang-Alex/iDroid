// Full-system diagnostic: inspect the interface-naming barrier before enumeration.
#import <Foundation/Foundation.h>
#import <SystemConfiguration/SystemConfiguration.h>
#include <IOKit/IOKitLib.h>
#include <signal.h>
#include <unistd.h>
#include <dlfcn.h>

int main(void) {
 @autoreleasepool {
  setbuf(stdout, NULL);
  alarm(15);
  SCDynamicStoreRef (*create)(CFAllocatorRef,CFStringRef,SCDynamicStoreCallBack,SCDynamicStoreContext*)=dlsym(RTLD_DEFAULT,"SCDynamicStoreCreate");
  CFPropertyListRef (*copyValue)(SCDynamicStoreRef,CFStringRef)=dlsym(RTLD_DEFAULT,"SCDynamicStoreCopyValue");
  CFArrayRef (*copyAll)(void)=dlsym(RTLD_DEFAULT,"SCNetworkInterfaceCopyAll");
  if(!create || !copyValue || !copyAll){puts("SystemConfiguration exports absent");return 1;}
  SCDynamicStoreRef store=create(NULL,CFSTR("iDroid interface barrier probe"),NULL,NULL);
  if(!store){printf("store absent error=%d\n",SCError());return 1;}
  CFTypeRef value=copyValue(store,CFSTR("Plugin:InterfaceNamer"));
  printf("InterfaceNamer present=%d dictionary=%d error=%d\n",value!=NULL,
    value && CFGetTypeID(value)==CFDictionaryGetTypeID(),SCError());
  if(value && CFGetTypeID(value)==CFDictionaryGetTypeID()) {
   NSDictionary *dict=(__bridge NSDictionary*)value;
   unsigned count=0;
   for(id key in dict)if([key isKindOfClass:NSString.class] && count++<24)
    printf("barrier-key %.*s\n",160,[key UTF8String]);
  }
  if(value)CFRelease(value);CFRelease(store);
  io_iterator_t iter=0;
  kern_return_t kr=IOServiceGetMatchingServices(kIOMainPortDefault,IOServiceMatching("IONetworkStack"),&iter);
  unsigned count=0;io_object_t object;
  while(kr==KERN_SUCCESS && (object=IOIteratorNext(iter))) {++count;IOObjectRelease(object);}
  if(iter)IOObjectRelease(iter);
  printf("IONetworkStack result=%d count=%u\n",kr,count);
  double start=NSProcessInfo.processInfo.systemUptime;
  puts("SCNetworkInterfaceCopyAll start");
  CFArrayRef interfaces=copyAll();
  printf("SCNetworkInterfaceCopyAll finished count=%ld durationMs=%.3f\n",
    interfaces?CFArrayGetCount(interfaces):-1,(NSProcessInfo.processInfo.systemUptime-start)*1000);
  if(interfaces)CFRelease(interfaces);
  alarm(0);puts("done");return 0;
 }
}
