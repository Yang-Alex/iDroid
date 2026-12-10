// Real guest DNS and URLSession probes. Each mode is a separate process so a
// missing resolver service cannot hold a lock needed by a later network test.
#import <Foundation/Foundation.h>
#import <SystemConfiguration/SystemConfiguration.h>
#import <Security/Security.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netdb.h>
#include <dns_sd.h>
#include <dlfcn.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>
#include <objc/runtime.h>

static void error_chain(NSError *error) {
  unsigned depth = 0;
  for (; error && depth < 6; error = error.userInfo[NSUnderlyingErrorKey], ++depth)
    printf("error[%u] %s %ld: %s\n", depth, error.domain.UTF8String,
           (long)error.code, error.localizedDescription.UTF8String);
}

static void trust_diagnostics(NSError *error) {
  printf("trust-diagnostics guest-date=%s unix=%.0f\n", [NSDate date].description.UTF8String,
         [NSDate date].timeIntervalSince1970);
  SecTrustRef trust = NULL;
  unsigned depth = 0;
  for (NSError *current = error; current && depth < 6;
       current = current.userInfo[NSUnderlyingErrorKey], ++depth) {
    for (NSString *key in @[@"_kCFStreamErrorDomainKey", @"_kCFStreamErrorCodeKey"])
      if (current.userInfo[key]) printf("trust-stream %s=%s\n", key.UTF8String,
                                       [current.userInfo[key] description].UTF8String);
    id peer = current.userInfo[NSURLErrorFailingURLPeerTrustErrorKey];
    if (peer && CFGetTypeID((__bridge CFTypeRef)peer) == SecTrustGetTypeID()) {
      trust = (__bridge SecTrustRef)peer; break;
    }
  }
  if (!trust) { puts("trust-diagnostics peer trust absent from NSError"); return; }
  CFErrorRef evaluation_error = NULL;
  Boolean valid = SecTrustEvaluateWithError(trust, &evaluation_error);
  SecTrustResultType result = kSecTrustResultInvalid;
  OSStatus status = SecTrustGetTrustResult(trust, &result);
  printf("trust-evaluation valid=%d status=%d result=%u\n", valid, (int)status, (unsigned)result);
  if (evaluation_error) {
    error_chain((__bridge NSError*)evaluation_error);
    CFRelease(evaluation_error);
  }
  NSDictionary *details = CFBridgingRelease(SecTrustCopyResult(trust));
  for (NSString *key in @[@"TrustResultValue", @"TrustEvaluationDate", @"TrustResultDetails",
                          @"TrustRevocationChecked", @"TrustRevocationValidUntilDate"])
    if (details[key]) printf("trust-result %s=%.*s\n", key.UTF8String, 1600,
                            [details[key] description].UTF8String);
  NSArray *properties = CFBridgingRelease(SecTrustCopyProperties(trust));
  printf("trust-properties %.*s\n", 2400, properties.description.UTF8String ?: "(none)");
  NSArray *chain = CFBridgingRelease(SecTrustCopyCertificateChain(trust));
  printf("trust-chain count=%lu\n", (unsigned long)chain.count);
  for (NSUInteger i = 0; i < chain.count && i < 8; ++i) {
    SecCertificateRef certificate = (__bridge SecCertificateRef)chain[i];
    NSString *subject = CFBridgingRelease(SecCertificateCopySubjectSummary(certificate));
    printf("trust-certificate[%lu] subject=%.*s\n", (unsigned long)i, 256,
           subject.UTF8String ?: "(none)");
  }
}

static const char *plain_type(const char *type) {
  while (*type && strchr("rnNoORV", *type)) ++type;
  return type;
}

static int open_url(NSURL *url) {
  Class workspaceClass = NSClassFromString(@"LSApplicationWorkspace");
  if (!workspaceClass) {
    dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_LAZY);
    workspaceClass = NSClassFromString(@"LSApplicationWorkspace");
  }
  SEL factory = NSSelectorFromString(@"defaultWorkspace");
  NSMethodSignature *factorySignature = [workspaceClass methodSignatureForSelector:factory];
  if (!workspaceClass || !factorySignature || factorySignature.numberOfArguments != 2 ||
      *plain_type(factorySignature.methodReturnType) != '@') {
    puts("LaunchServices workspace factory unavailable or incompatible"); return 1;
  }
  NSInvocation *create = [NSInvocation invocationWithMethodSignature:factorySignature];
  create.target = workspaceClass; create.selector = factory; [create invoke];
  __unsafe_unretained id returned = nil; [create getReturnValue:&returned];
  id workspace = returned;
  if (!workspace) { puts("LaunchServices workspace factory returned nil"); return 1; }
  unsigned count = 0, shown = 0;
  Method *methods = class_copyMethodList(object_getClass(workspace), &count);
  for (unsigned i = 0; i < count && shown < 24; ++i) {
    const char *name = sel_getName(method_getName(methods[i]));
    if (!strncmp(name, "openURL:", 8)) {
      printf("LaunchServices runtime method %s encoding=%s\n", name, method_getTypeEncoding(methods[i]));
      ++shown;
    }
  }
  free(methods);
  for (NSString *name in @[@"openURL:withOptions:error:", @"openURL:withOptions:", @"openURL:"]) {
    SEL selector = NSSelectorFromString(name);
    NSMethodSignature *signature = [workspace methodSignatureForSelector:selector];
    if (!signature || ![workspace respondsToSelector:selector]) continue;
    const char *result = plain_type(signature.methodReturnType);
    NSUInteger expected = [name componentsSeparatedByString:@":"].count + 1;
    if ((*result != 'B' && *result != 'c') || signature.methodReturnLength != 1 ||
        signature.numberOfArguments != expected || expected < 3 || expected > 5) continue;
    const char *urlType = plain_type([signature getArgumentTypeAtIndex:2]);
    if (urlType[0] != '@' || urlType[1] == '?') continue;
    if (expected >= 4) {
      const char *optionsType = plain_type([signature getArgumentTypeAtIndex:3]);
      if (optionsType[0] != '@' || optionsType[1] == '?') continue;
    }
    if (expected == 5 && strcmp(plain_type([signature getArgumentTypeAtIndex:4]), "^@")) continue;
    NSInvocation *call = [NSInvocation invocationWithMethodSignature:signature];
    call.target = workspace; call.selector = selector;
    NSDictionary *options = @{};
    NSError *__autoreleasing error = nil;
    NSError *__autoreleasing *errorPointer = &error;
    [call setArgument:&url atIndex:2];
    if (expected >= 4) [call setArgument:&options atIndex:3];
    if (expected == 5) [call setArgument:&errorPointer atIndex:4];
    printf("LaunchServices invoking verified %s for %s\n", name.UTF8String, url.absoluteString.UTF8String);
    @try {
      [call invoke];
    } @catch (NSException *exception) {
      printf("LaunchServices exception %s: %.*s\n", exception.name.UTF8String, 512,
             exception.reason.UTF8String ?: "(none)"); return 1;
    }
    BOOL accepted = NO; [call getReturnValue:&accepted];
    printf("LaunchServices open request accepted=%d (page rendering requires separate observation)\n", accepted);
    if (error) error_chain(error);
    return !accepted;
  }
  puts("LaunchServices has no verified synchronous BOOL URL-opening method");
  return 1;
}

struct dns_result { int complete, count; };
static void dns_callback(DNSServiceRef ref, DNSServiceFlags flags, uint32_t interface,
                         DNSServiceErrorType error, const char *host,
                         const struct sockaddr *address, uint32_t ttl, void *context) {
  (void)ref;
  struct dns_result *result = context;
  char numeric[NI_MAXHOST] = "(none)";
  if (address) getnameinfo(address, address->sa_len, numeric, sizeof numeric, NULL, 0, NI_NUMERICHOST);
  printf("dnssd callback flags=%#x interface=%u error=%d host=%s address=%s ttl=%u\n",
         flags, interface, error, host ?: "(none)", numeric, ttl);
  if (!error && address) ++result->count;
  if (!(flags & kDNSServiceFlagsMoreComing)) result->complete = 1;
}

int main(int argc, char **argv) {
  setbuf(stdout, NULL);
  printf("process uid=%u euid=%u gid=%u egid=%u issetugid=%d DNSSD_UDS_PATH=%s\n",
         getuid(), geteuid(), getgid(), getegid(), issetugid(),
         getenv("DNSSD_UDS_PATH") ?: "(unset)");
  @autoreleasepool {
    const char *mode = argc > 1 ? argv[1] : "url";
    const char *target = argc > 2 ? argv[2] : "https://example.com/";
    if (!strcmp(mode, "locale")) {
      NSUInteger iterations = argc > 2 ? strtoul(argv[2], NULL, 10) : 100;
      if (!iterations || iterations > 1000) return 2;
      NSDate *started = [NSDate date];
      puts("locale reading preferredLanguages/currentLocale/defaults");
      NSArray *languages = NSLocale.preferredLanguages;
      printf("locale preferredLanguages=%.*s current=%s\n", 1800, languages.description.UTF8String,
             NSLocale.currentLocale.localeIdentifier.UTF8String);
      NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
      for (NSString *key in @[@"AppleLanguages", @"AppleLocale", @"AppleKeyboards", @"AppleSelectedInputModes"])
        printf("locale preference %s=%.*s\n", key.UTF8String, 1800,
               [[defaults objectForKey:key] description].UTF8String ?: "(absent)");
      NSBundle *assistant = [NSBundle bundleWithPath:@"/System/Library/PrivateFrameworks/AssistantServices.framework"];
      NSArray *available = assistant.localizations;
      if (!available.count) {
        available = @[@"en", @"en-GB", @"zh-Hans", @"zh-Hant", @"fr", @"de", @"ja"];
        puts("locale AssistantServices localizations absent; explicit diagnostic input list used");
      }
      printf("locale available=%.*s setup-seconds=%.6f iterations=%lu\n", 2400,
             available.description.UTF8String, -started.timeIntervalSinceNow, (unsigned long)iterations);
      started = [NSDate date];
      NSArray *selected = nil;
      for (NSUInteger i = 0; i < iterations; ++i) {
        @autoreleasepool {
          selected = [NSBundle preferredLocalizationsFromArray:available forPreferences:languages];
        }
      }
      printf("locale preferredLocalizations=%.*s elapsed=%.6f\n", 1800,
             selected.description.UTF8String, -started.timeIntervalSinceNow);
      puts("locale-complete"); return 0;
    }
    if (!strcmp(mode, "sandbox")) {
      void *library = dlopen("/usr/lib/system/libsystem_sandbox.dylib", RTLD_LAZY);
      int (*check)(pid_t, const char *, int, ...) = library ? dlsym(library, "sandbox_check") : NULL;
      if (!check) { printf("sandbox_check unavailable: %s\n", dlerror()); return 1; }
      int dns = check(getpid(), "mach-lookup", 2, "com.apple.dnssd.service");
      int other = check(getpid(), "mach-lookup", 2, "com.apple.logd");
      printf("sandbox mach-lookup dnssd=%d other=%d\n", dns, other);
      dlclose(library);
      return dns != 1 || other != 0;
    }
    if (!strcmp(mode, "dnssd") || !strcmp(mode, "dnssd-shared")) {
      if (argc < 3) target = "example.com";
      DNSServiceRef ref = NULL, shared = NULL;
      DNSServiceFlags flags = kDNSServiceFlagsReturnIntermediates;
      DNSServiceErrorType r = 0;
      if (!strcmp(mode, "dnssd-shared")) {
        r = DNSServiceCreateConnection(&shared);
        printf("DNSServiceCreateConnection: %d\n", r);
        if (r) return 1;
        ref = shared;
        flags |= kDNSServiceFlagsShareConnection;
      }
      struct dns_result result = {0};
      r = DNSServiceGetAddrInfo(&ref, flags, 0,
          kDNSServiceProtocol_IPv4 | kDNSServiceProtocol_IPv6, target, dns_callback, &result);
      printf("DNSServiceGetAddrInfo %s: %d\n", target, r);
      if (!r) {
        DNSServiceRef reader = shared ?: ref;
        NSDate *end = [NSDate dateWithTimeIntervalSinceNow:15];
        while (!result.complete && end.timeIntervalSinceNow > 0) {
          struct pollfd fd = {DNSServiceRefSockFD(reader), POLLIN, 0};
          int n = poll(&fd, 1, (int)(end.timeIntervalSinceNow * 1000));
          if (n <= 0) break;
          r = DNSServiceProcessResult(reader);
          if (r) { printf("DNSServiceProcessResult: %d\n", r); break; }
        }
      }
      if (ref && ref != shared) DNSServiceRefDeallocate(ref);
      if (shared) DNSServiceRefDeallocate(shared);
      printf("dnssd-complete complete=%d count=%d\n", result.complete, result.count);
      return r || !result.complete || !result.count;
    }
    if (!strcmp(mode, "dns")) {
      if (argc < 3) target = "example.com";
      alarm(12);
      struct addrinfo hint = {0}, *result = NULL;
      hint.ai_socktype = SOCK_STREAM;
      int r = getaddrinfo(target, "443", &hint, &result);
      printf("getaddrinfo %s: %d (%s)\n", target, r, gai_strerror(r));
      unsigned count = 0;
      for (struct addrinfo *p = result; p; p = p->ai_next) {
        char host[NI_MAXHOST];
        if (!getnameinfo(p->ai_addr, p->ai_addrlen, host, sizeof host, NULL, 0, NI_NUMERICHOST)) {
          printf("address[%u] family=%d %s\n", count, p->ai_family, host);
          ++count;
        }
      }
      if (result) freeaddrinfo(result);
      printf("dns-complete count=%u\n", count);
      return r || !count;
    }
    if (!strcmp(mode, "reach")) {
      if (argc < 3) target = "example.com";
      SCNetworkReachabilityRef reach = SCNetworkReachabilityCreateWithName(NULL, target);
      SCNetworkReachabilityFlags flags = 0;
      Boolean ok = reach && SCNetworkReachabilityGetFlags(reach, &flags);
      printf("reachability %s: ok=%d flags=%#x\n", target, ok, flags);
      if (reach) CFRelease(reach);
      struct ifaddrs *interfaces = NULL;
      int r = getifaddrs(&interfaces);
      printf("getifaddrs: result=%d errno=%d\n", r, errno);
      unsigned count = 0;
      for (struct ifaddrs *p = interfaces; p; p = p->ifa_next) {
        printf("interface[%u] %s flags=%#x family=%d\n", count++, p->ifa_name,
               p->ifa_flags, p->ifa_addr ? p->ifa_addr->sa_family : -1);
      }
      if (interfaces) freeifaddrs(interfaces);
      return !ok || r;
    }
    if (strcmp(mode, "url") && strcmp(mode, "open")) {
      fprintf(stderr, "Usage: neturl dns HOST | dnssd HOST | dnssd-shared HOST | sandbox | locale [COUNT] | reach HOST | url URL | open URL\n");
      return 2;
    }
    NSURL *url = [NSURL URLWithString:[NSString stringWithUTF8String:target]];
    if (!url || !url.host || !([url.scheme isEqualToString:@"http"] ||
                              [url.scheme isEqualToString:@"https"])) return 2;
    if (!strcmp(mode, "open")) return open_url(url);
    NSURLSessionConfiguration *configuration = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    configuration.timeoutIntervalForRequest = 8;
    configuration.timeoutIntervalForResource = 12;
    configuration.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
    NSURLSession *session = [NSURLSession sessionWithConfiguration:configuration];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block BOOL passed = NO;
    printf("URLSession requesting %s\n", url.absoluteString.UTF8String);
    NSDate *started = [NSDate date];
    NSURLSessionDataTask *task = [session dataTaskWithURL:url completionHandler:
      ^(NSData *data, NSURLResponse *response, NSError *error) {
        NSInteger status = [response isKindOfClass:NSHTTPURLResponse.class]
            ? ((NSHTTPURLResponse *)response).statusCode : 0;
        printf("URLSession completion status=%ld bytes=%lu elapsed=%.3f mime=%s\n",
               (long)status, (unsigned long)data.length, -started.timeIntervalSinceNow,
               response.MIMEType.UTF8String ?: "(none)");
        if (error) { error_chain(error); trust_diagnostics(error); }
        // A server response counts as networking; only 2xx/3xx is a successful fetch.
        passed = !error && status >= 200 && status < 400 && data.length > 0;
        dispatch_semaphore_signal(done);
      }];
    [task resume];
    long timed = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 18 * NSEC_PER_SEC));
    if (timed) printf("URLSession timed out after 18s without a completion callback\n");
    [session invalidateAndCancel];
    printf("url-complete passed=%d\n", passed);
    return timed || !passed;
  }
}
