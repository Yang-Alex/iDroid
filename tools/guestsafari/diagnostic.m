// Opt-in MobileSafari diagnostics. Reads only counts/geometry for example.com;
// never changes navigation, delegates, DOM, cookies or inspection settings.
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <WebKit/WebKit.h>
#import <QuartzCore/QuartzCore.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include <ptrauth.h>
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>

static const NSTimeInterval durationLimit = 90.0;
static const NSTimeInterval evaluationTimeout = 10.0;
static const NSUInteger nodeLimit = 2048;
static const NSUInteger viewLimit = 4;

static NSNumber *finiteNumber(double value) {
  return isfinite(value) ? @(value) : nil;
}

// Keep only the fixed schema, even if an unexpected WebKit result has other data.
static NSDictionary *safeDOMResult(id result) {
  if (![result isKindOfClass:NSDictionary.class]) return nil;
  NSDictionary *raw = result;
  if (![raw[@"allowed"] isKindOfClass:NSNumber.class] || ![raw[@"allowed"] boolValue]) return nil;
  NSArray *states = @[@"loading", @"interactive", @"complete"];
  NSArray *visibility = @[@"visible", @"hidden", @"prerender"];
  if (![states containsObject:raw[@"ready"]] || ![visibility containsObject:raw[@"visibility"]]) return nil;
  NSMutableDictionary *out = [NSMutableDictionary dictionary];
  out[@"ready"] = raw[@"ready"];
  out[@"visibility"] = raw[@"visibility"];
  if (![raw[@"expectedTitle"] isKindOfClass:NSNumber.class]) return nil;
  out[@"expectedTitle"] = @([raw[@"expectedTitle"] boolValue]);
  for (NSString *key in @[@"children", @"textLength"]) {
    id value = raw[key];
    if (![value isKindOfClass:NSNumber.class] || !isfinite([value doubleValue]) ||
        [value doubleValue] < 0 || [value doubleValue] > 9007199254740991.0 ||
        floor([value doubleValue]) != [value doubleValue]) return nil;
    out[key] = value;
  }
  for (NSString *key in @[@"rect", @"viewport"]) {
    id value = raw[key];
    if ([key isEqualToString:@"rect"] && value == NSNull.null) { out[key] = value; continue; }
    NSUInteger count = [key isEqualToString:@"rect"] ? 4 : 2;
    if (![value isKindOfClass:NSArray.class] || [value count] != count) return nil;
    for (id item in value) {
      if (![item isKindOfClass:NSNumber.class] || !isfinite([item doubleValue])) return nil;
    }
    out[key] = value;
  }
  return out;
}

static BOOL allowedURL(NSURL *url) {
  return [url.host.lowercaseString isEqualToString:@"example.com"] &&
      ([url.scheme.lowercaseString isEqualToString:@"http"] ||
       [url.scheme.lowercaseString isEqualToString:@"https"]);
}

static NSArray *rectNumbers(CGRect rect) {
  return @[finiteNumber(rect.origin.x) ?: NSNull.null, finiteNumber(rect.origin.y) ?: NSNull.null,
           finiteNumber(rect.size.width) ?: NSNull.null, finiteNumber(rect.size.height) ?: NSNull.null];
}

static void report(NSDictionary *event) {
  NSData *data = [NSJSONSerialization dataWithJSONObject:event options:NSJSONWritingSortedKeys error:nil];
  if (!data || data.length > 4096) {
    fputs("iDroidSafari: diagnostic schema/size failure\n", stderr);
    fflush(stderr);
    return;
  }
  // The kernel's write trace preserves only199bytes of each write. Frame bounded
  // ASCII JSON chunks separately so the complete schema survives that trace too.
  static unsigned int message;
  unsigned int serial = ++message;
  size_t count = (data.length + 127) / 128;
  for (size_t part = 0; part < count; ++part) {
    char line[200];
    int prefix = snprintf(line, sizeof line, "iDroidSafariPart %d %u %zu/%zu ",
                          getpid(), serial, part + 1, count);
    size_t offset = part * 128, bytes = MIN((size_t)128, data.length - offset);
    if (prefix < 0 || (size_t)prefix + bytes + 1 >= sizeof line) return;
    memcpy(line + prefix, (const char *)data.bytes + offset, bytes);
    size_t length = (size_t)prefix + bytes;
    line[length++] = '\n';
    for (size_t written = 0; written < length;) {
      ssize_t result = write(STDERR_FILENO, line + written, length - written);
      if (result < 0 && errno == EINTR) continue;
      if (result <= 0) return;
      written += (size_t)result;
    }
  }
}

static void classCount(NSMutableDictionary *counts, id object) {
  const char *name = object_getClassName(object);
  NSString *key = name ? [NSString stringWithUTF8String:name] : @"none";
  if (key.length > 64) key = @"oversized-class";
  if (!counts[key] && counts.count >= 16) key = @"other";
  counts[key] = @([counts[key] unsignedIntegerValue] + 1);
}

// Metadata inspection never invokes a method. Only the explicit allowlist below
// is called, after the complete effective zero-argument BOOL inventory is emitted.
static char boolGetterKind(Method method) {
  if (!method || method_getNumberOfArguments(method) != 2 ||
      strchr(sel_getName(method_getName(method)), ':')) return 0;
  char *copy = method_copyReturnType(method);
  const char *type = copy;
  while (type && *type && strchr("rnNoORV", *type)) ++type;
  char kind = type && (type[0] == 'B' || type[0] == 'c') && !type[1] ? type[0] : 0;
  free(copy);
  return kind;
}

static BOOL renderingMethodName(NSString *selector) {
  NSString *name = selector.lowercaseString;
  for (NSString *part in @[@"commitlayertree", @"drawingarea", @"remote", @"composit"])
    if ([name containsString:part]) return YES;
  return NO;
}

static void methodMetadata(Method method, Class owner, NSString *scope) {
  const char *name = sel_getName(method_getName(method));
  const char *types = method_getTypeEncoding(method);
  size_t size = types ? strnlen(types, 16384) : 0, kept = MIN(size, (size_t)2048);
  NSString *encoding = types ? [[NSString alloc] initWithBytes:types length:kept encoding:NSUTF8StringEncoding] : nil;
  void *implementation = ptrauth_strip((void *)method_getImplementation(method), ptrauth_key_function_pointer);
  NSMutableDictionary *event = [@{@"event": @"runtimeMethod", @"scope": scope,
      @"owner": NSStringFromClass(owner), @"selector": [NSString stringWithUTF8String:name],
      @"typeEncoding": encoding ?: @"unavailable", @"typeBytesAtLeast": @(size), @"typeTruncated": @(size > kept),
      @"typeAddress": [NSString stringWithFormat:@"%p", types],
      @"arguments": @(method_getNumberOfArguments(method)), @"zeroArgumentBOOL": @(boolGetterKind(method) != 0),
      @"implementation": [NSString stringWithFormat:@"%p", implementation]} mutableCopy];
  Dl_info image;
  if (dladdr(implementation, &image)) {
    event[@"imageBase"] = [NSString stringWithFormat:@"%p", image.dli_fbase];
    if (image.dli_fname) event[@"image"] = [[NSString stringWithUTF8String:image.dli_fname] lastPathComponent];
  }
  report(event);
}

static BOOL runtimeInventory(id object, NSString *scope, BOOL onlyBOOL, NSTimeInterval deadline) {
  Class actual = object_getClass(object), cls = actual;
  NSMutableSet<NSString *> *seen = [NSMutableSet set];
  NSUInteger classes = 0, scanned = 0, emitted = 0;
  BOOL complete = object != nil;
  while (cls) {
    if (++classes > 16) { complete = NO; break; }
    unsigned int count = 0;
    Method *methods = class_copyMethodList(cls, &count);
    if (count > 8192) { free(methods); complete = NO; break; }
    for (unsigned int at = 0; at < count; ++at) {
      if (++scanned > 8192 || emitted >= (onlyBOOL ? 2048 : 256) ||
          NSProcessInfo.processInfo.systemUptime >= deadline) { complete = NO; break; }
      SEL selector = method_getName(methods[at]);
      const char *rawName = sel_getName(selector);
      if (strnlen(rawName, 513) > 512) { complete = NO; break; }
      NSString *name = [NSString stringWithUTF8String:rawName];
      if ([seen containsObject:name]) continue;
      [seen addObject:name];
      Method effective = class_getInstanceMethod(actual, selector);
      if ((onlyBOOL && boolGetterKind(effective)) || (!onlyBOOL && renderingMethodName(name))) {
        methodMetadata(effective, cls, scope);
        ++emitted;
      }
    }
    free(methods);
    if (!complete) break;
    cls = class_getSuperclass(cls);
  }
  report(@{@"event": @"runtimeInventoryFinished", @"scope": scope, @"complete": @(complete),
           @"classes": @(classes), @"scanned": @(scanned), @"emitted": @(emitted),
           @"class": actual ? NSStringFromClass(actual) : @"absent"});
  return complete;
}

static void renderingPreferenceValues(id preferences, BOOL inventoryComplete, NSTimeInterval deadline) {
  // These getters are documented in WebKit's WKPreferencesPrivate.h and their
  // implementation reads stored preferences. No setter/feature enumeration is called.
  NSArray *names = @[@"_acceleratedDrawingEnabled", @"_acceleratedCompositingEnabled",
      @"_canvasUsesAcceleratedDrawing", @"_displayListDrawingEnabled", @"_compositingBordersVisible",
      @"_compositingRepaintCountersVisible", @"_tiledScrollingIndicatorVisible"];
  for (NSString *name in names) {
    if (NSProcessInfo.processInfo.systemUptime >= deadline) break;
    SEL selector = sel_registerName(name.UTF8String);
    Method method = class_getInstanceMethod(object_getClass(preferences), selector);
    char kind = boolGetterKind(method);
    NSMutableDictionary *event = [@{@"event": @"renderingPreference", @"selector": name,
        @"present": @(method != NULL), @"signatureVerified": @(kind != 0), @"called": @NO} mutableCopy];
    if (inventoryComplete && kind) {
      @try {
        BOOL value = kind == 'B' ? ((BOOL (*)(id, SEL))objc_msgSend)(preferences, selector)
                               : ((signed char (*)(id, SEL))objc_msgSend)(preferences, selector) != 0;
        event[@"called"] = @YES;
        event[@"value"] = @(value);
      } @catch (NSException *exception) {
        (void)exception;
        event[@"raised"] = @YES;
      }
    }
    report(event);
  }
}

static void renderingMetadata(WKWebView *web, NSTimeInterval deadline) {
  id preferences = web.configuration.preferences;
  BOOL complete = runtimeInventory(preferences, @"preferencesZeroArgumentBOOL", YES, deadline);
  // No candidate private view methods are called; these signatures/addresses are
  // evidence for a later, firmware-specific probe only.
  runtimeInventory(web, @"webViewRenderingMethods", NO, deadline);
  NSMutableArray<UIView *> *stack = [NSMutableArray arrayWithObject:web];
  Class contentClass = NSClassFromString(@"WKContentView");
  UIView *content = nil;
  NSUInteger nodes = 0;
  while (stack.count && nodes++ < 256) {
    UIView *view = stack.lastObject;
    [stack removeLastObject];
    if (contentClass && [view isKindOfClass:contentClass]) { content = view; break; }
    for (UIView *child in view.subviews) {
      if (stack.count + nodes >= 256) break;
      [stack addObject:child];
    }
  }
  runtimeInventory(content, @"contentViewRenderingMethods", NO, deadline);
  renderingPreferenceValues(preferences, complete, deadline);
}

static NSDictionary *viewCensus(WKWebView *web) {
  const NSUInteger limit = 256, detailLimit = 4;
  NSMutableArray *stack = [NSMutableArray arrayWithObject:@[web, @NO, @1]];
  NSMutableDictionary *classes = [NSMutableDictionary dictionary];
  NSMutableArray *compositing = [NSMutableArray array];
  Class compositingClass = NSClassFromString(@"WKCompositingView");
  NSUInteger nodes = 0, empty = 0, compositingCount = 0;
  while (stack.count && nodes < limit) {
    NSArray *item = stack.lastObject;
    [stack removeLastObject];
    UIView *view = item[0];
    BOOL hidden = [item[1] boolValue] || view.hidden;
    double alpha = [item[2] doubleValue] * view.alpha;
    ++nodes;
    classCount(classes, view);
    if (CGRectIsEmpty(view.bounds)) ++empty;
    if (compositingClass && [view isKindOfClass:compositingClass]) {
      ++compositingCount;
      if (compositing.count < detailLimit) {
        CGRect inWeb = [view convertRect:view.bounds toView:web];
        BOOL visible = !hidden && isfinite(alpha) && alpha > 0 &&
            isfinite(inWeb.origin.x) && isfinite(inWeb.origin.y) &&
            isfinite(inWeb.size.width) && isfinite(inWeb.size.height) &&
            !CGRectIsEmpty(inWeb) && CGRectIntersectsRect(inWeb, web.bounds);
        [compositing addObject:@{@"bounds": rectNumbers(view.bounds), @"frameInWeb": rectNumbers(inWeb),
            @"hiddenInWebTree": @(hidden), @"alphaInWebTree": finiteNumber(alpha) ?: NSNull.null,
            @"visibleInWeb": @(visible), @"layerHasContents": @(view.layer.contents != nil)}];
      }
    }
    for (UIView *child in view.subviews) {
      if (stack.count + nodes >= limit) break;
      [stack addObject:@[child, @(hidden), finiteNumber(alpha) ?: @0]];
    }
  }
  return @{@"event": @"viewCensus", @"nodes": @(nodes), @"emptyBounds": @(empty),
           @"limitReached": @(nodes >= limit), @"classes": classes,
           @"compositingViews": @(compositingCount), @"compositingDetails": compositing,
           @"compositingDetailsLimited": @(compositingCount > detailLimit)};
}

static NSDictionary *layerCensus(WKWebView *web) {
  const NSUInteger limit = 512;
  NSMutableArray *stack = [NSMutableArray arrayWithObject:@[web.layer, @NO, @1, @NO]];
  NSMutableDictionary *classes = [NSMutableDictionary dictionary], *contentsClasses = [NSMutableDictionary dictionary];
  NSUInteger nodes = 0, contentsCount = 0, visibleContents = 0, hiddenCount = 0, zeroBounds = 0;
  NSUInteger compositingNodes = 0, compositingContents = 0;
  Class compositingClass = NSClassFromString(@"WKCompositingView");
  CGRect unionRect = CGRectNull;
  while (stack.count && nodes < limit) {
    NSArray *item = stack.lastObject;
    [stack removeLastObject];
    CALayer *layer = item[0];
    BOOL hidden = [item[1] boolValue] || layer.hidden;
    double opacity = [item[2] doubleValue] * layer.opacity;
    BOOL inCompositing = [item[3] boolValue] ||
        (compositingClass && [layer.delegate isKindOfClass:compositingClass]);
    if (inCompositing) ++compositingNodes;
    ++nodes;
    classCount(classes, layer);
    if (hidden || opacity <= 0) ++hiddenCount;
    if (CGRectIsEmpty(layer.bounds)) ++zeroBounds;
    id contents = layer.contents;
    if (contents) {
      ++contentsCount;
      if (inCompositing) ++compositingContents;
      classCount(contentsClasses, contents);
      CGRect inWeb = [layer convertRect:layer.bounds toLayer:web.layer];
      if (!hidden && opacity > 0 && isfinite(inWeb.origin.x) && isfinite(inWeb.origin.y) &&
          isfinite(inWeb.size.width) && isfinite(inWeb.size.height) && !CGRectIsEmpty(inWeb) &&
          CGRectIntersectsRect(inWeb, web.bounds)) {
        ++visibleContents;
        unionRect = CGRectUnion(unionRect, inWeb);
      }
    }
    for (CALayer *child in layer.sublayers) {
      if (stack.count + nodes >= limit) break;
      [stack addObject:@[child, @(hidden), finiteNumber(opacity) ?: @0, @(inCompositing)]];
    }
  }
  return @{@"event": @"layerCensus", @"nodes": @(nodes), @"limitReached": @(nodes >= limit),
           @"withContents": @(contentsCount), @"visibleContents": @(visibleContents),
           @"hiddenOrZeroOpacity": @(hiddenCount), @"emptyBounds": @(zeroBounds),
           @"visibleContentsRect": CGRectIsNull(unionRect) ? (id)NSNull.null : rectNumbers(unionRect),
           @"layerClasses": classes, @"contentsClasses": contentsClasses,
           @"compositingLayerNodes": @(compositingNodes), @"compositingLayerContents": @(compositingContents)};
}

static void reportCensus(NSDictionary *census, NSUInteger serial, NSString *phase) {
  NSMutableDictionary *event = [census mutableCopy];
  event[@"serial"] = @(serial);
  event[@"phase"] = phase;
  report(event);
}

// Count only validated, complete, expected example.com documents. Failed JS,
// out-of-scope navigation and unrelated titles must not advance late sampling.
static BOOL knownCompleteDOM(NSDictionary *dom) {
  return [dom[@"ready"] isEqualToString:@"complete"] && [dom[@"expectedTitle"] boolValue];
}

static NSUInteger lateSample(NSUInteger successes) {
  return successes == 10 ? 1 : successes == 20 ? 2 : 0;
}

// Re-rasterize only into a bounded temporary RGBA buffer; emit aggregate counts, never pixels.
static NSDictionary *snapshotCounts(CGImageRef image) {
  if (!image) return @{@"imageAbsent": @YES};
  size_t originalWidth = CGImageGetWidth(image), originalHeight = CGImageGetHeight(image);
  if (!originalWidth || !originalHeight || originalWidth > 4096 || originalHeight > 4096 ||
      originalWidth > 1048576 / originalHeight) return @{@"imageSizeRejected": @YES};
  size_t width = MIN(originalWidth, 512), height = MIN(originalHeight, 512);
  unsigned char *pixels = calloc(width * height, 4);
  CGColorSpaceRef colors = CGColorSpaceCreateDeviceRGB();
  CGContextRef context = pixels && colors ? CGBitmapContextCreate(pixels, width, height, 8, width * 4,
      colors, kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big) : NULL;
  if (colors) CGColorSpaceRelease(colors);
  if (!context) { free(pixels); return @{@"bitmapUnavailable": @YES}; }
  CGContextDrawImage(context, CGRectMake(0, 0, width, height), image);
  NSUInteger transparent = 0, nonWhite = 0, dark = 0;
  size_t minX = width, minY = height, maxX = 0, maxY = 0;
  for (size_t y = 0; y < height; ++y) for (size_t x = 0; x < width; ++x) {
    const unsigned char *pixel = pixels + (y * width + x) * 4;
    if (!pixel[3]) { ++transparent; continue; }
    if (pixel[0] < 248 || pixel[1] < 248 || pixel[2] < 248) ++nonWhite;
    if (pixel[0] < 128 && pixel[1] < 128 && pixel[2] < 128 && pixel[3] >= 128) {
      ++dark;
      minX = MIN(minX, x); minY = MIN(minY, y); maxX = MAX(maxX, x); maxY = MAX(maxY, y);
    }
  }
  CGContextRelease(context);
  free(pixels);
  return @{@"imageSize": @[@(originalWidth), @(originalHeight)], @"sampleSize": @[@(width), @(height)],
           @"transparentPixels": @(transparent), @"nonWhitePixels": @(nonWhite), @"darkPixels": @(dark),
           @"darkBounds": dark ? (id)@[@(minX), @(minY), @(maxX - minX + 1), @(maxY - minY + 1)] : NSNull.null};
}

static NSDictionary *pdfCounts(NSData *data) {
  if (!data.length) return @{@"pdfAbsent": @YES};
  if (data.length > 4 * 1024 * 1024) return @{@"pdfSizeRejected": @YES};
  CGDataProviderRef provider = CGDataProviderCreateWithCFData((__bridge CFDataRef)data);
  CGPDFDocumentRef document = provider ? CGPDFDocumentCreateWithProvider(provider) : NULL;
  if (provider) CGDataProviderRelease(provider);
  if (!document) return @{@"pdfParseFailed": @YES};
  size_t pages = CGPDFDocumentGetNumberOfPages(document);
  CGPDFPageRef page = pages ? CGPDFDocumentGetPage(document, 1) : NULL;
  CGRect box = page ? CGPDFPageGetBoxRect(page, kCGPDFCropBox) : CGRectZero;
  if (!page || !isfinite(box.origin.x) || !isfinite(box.origin.y) ||
      !isfinite(box.size.width) || !isfinite(box.size.height) ||
      box.size.width <= 0 || box.size.height <= 0 || box.size.width > 16384 || box.size.height > 16384) {
    CGPDFDocumentRelease(document); return @{@"pdfGeometryRejected": @YES};
  }
  double scale = MIN(256.0 / box.size.width, 512.0 / box.size.height);
  size_t width = MAX(1, (size_t)floor(box.size.width * scale));
  size_t height = MAX(1, (size_t)floor(box.size.height * scale));
  unsigned char *pixels = calloc(width * height, 4);
  CGColorSpaceRef colors = CGColorSpaceCreateDeviceRGB();
  CGContextRef context = pixels && colors ? CGBitmapContextCreate(pixels, width, height, 8, width * 4,
      colors, kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big) : NULL;
  if (colors) CGColorSpaceRelease(colors);
  if (!context) { free(pixels); CGPDFDocumentRelease(document); return @{@"bitmapUnavailable": @YES}; }
  CGContextSetRGBFillColor(context, 1, 1, 1, 1);
  CGContextFillRect(context, CGRectMake(0, 0, width, height));
  CGContextConcatCTM(context, CGPDFPageGetDrawingTransform(page, kCGPDFCropBox,
      CGRectMake(0, 0, width, height), 0, true));
  CGContextDrawPDFPage(context, page);
  CGImageRef image = CGBitmapContextCreateImage(context);
  NSDictionary *counts = snapshotCounts(image);
  if (image) CGImageRelease(image);
  CGContextRelease(context);
  free(pixels);
  CGPDFDocumentRelease(document);
  return @{@"bytes": @(data.length), @"pages": @(pages), @"pageRect": rectNumbers(box), @"pixels": counts};
}

@interface IDroidSafariDiagnostics : NSObject
- (void)start;
@end

static IDroidSafariDiagnostics *diagnostics;

@implementation IDroidSafariDiagnostics {
  NSTimer *_timer;
  NSTimeInterval _started, _pendingSince;
  NSUInteger _serial, _nextView, _successfulEvaluations;
  BOOL _active, _pending, _timeoutReported, _snapshotAttempted;
  NSString *_pendingPhase;
}

- (NSTimeInterval)elapsed { return NSProcessInfo.processInfo.systemUptime - _started; }

- (void)stop {
  if (!_active) return;
  _active = NO;
  [_timer invalidate];
  _timer = nil;
  report(@{@"event": @"stopped", @"pending": @(_pending), @"evaluations": @(_serial)});
  diagnostics = nil;
}

- (void)start {
  _active = YES;
  _started = NSProcessInfo.processInfo.systemUptime;
  report(@{@"event": @"started", @"durationSeconds": @(durationLimit), @"evaluationTimeoutSeconds": @(evaluationTimeout)});
  _timer = [NSTimer timerWithTimeInterval:3.0 target:self selector:@selector(tick:) userInfo:nil repeats:YES];
  [NSRunLoop.mainRunLoop addTimer:_timer forMode:NSRunLoopCommonModes];
  __weak IDroidSafariDiagnostics *weakSelf = self;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(durationLimit * NSEC_PER_SEC)),
                 dispatch_get_main_queue(), ^{ [weakSelf stop]; });
}

- (void)snapshot:(WKWebView *)web serial:(NSUInteger)serial phase:(NSString *)phase {
  _snapshotAttempted = YES;
  if (!_active || _pending || !allowedURL(web.URL)) return;
  if ([self elapsed] >= durationLimit) { [self stop]; return; }
  reportCensus(viewCensus(web), serial, phase);
  reportCensus(layerCensus(web), serial, phase);
  CGRect bounds = web.bounds;
  if (!isfinite(bounds.size.width) || !isfinite(bounds.size.height) ||
      bounds.size.width < 1 || bounds.size.height < 1) {
    report(@{@"event": @"snapshotSkipped", @"serial": @(serial), @"phase": phase, @"invalidBounds": @YES}); return;
  }
  CGFloat width = MIN(bounds.size.width, 512), height = MIN(MIN(bounds.size.height, 512), width * 2);
  WKSnapshotConfiguration *configuration = [WKSnapshotConfiguration new];
  configuration.rect = CGRectMake(bounds.origin.x, bounds.origin.y, width, height);
  configuration.snapshotWidth = @128;
  // iOS snapshots use CA's current presentation path. Do not wait for its next presentation.
  configuration.afterScreenUpdates = NO;
  _pending = YES;
  _timeoutReported = NO;
  _pendingSince = [self elapsed];
  _pendingPhase = phase;
  report(@{@"event": @"snapshotStarted", @"serial": @(serial), @"phase": phase, @"rect": rectNumbers(configuration.rect), @"widthPoints": @128});
  __weak IDroidSafariDiagnostics *weakSelf = self;
  __weak WKWebView *weakWeb = web;
  [web takeSnapshotWithConfiguration:configuration completionHandler:^(UIImage *image, NSError *error) {
    dispatch_async(dispatch_get_main_queue(), ^{
      IDroidSafariDiagnostics *strongSelf = weakSelf;
      if (!strongSelf || !strongSelf->_active) return;
      if ([strongSelf elapsed] >= durationLimit) { [strongSelf stop]; return; }
      strongSelf->_pending = NO;
      if (!allowedURL(weakWeb.URL)) { report(@{@"event": @"snapshotSkipped", @"serial": @(serial), @"phase": phase}); return; }
      NSMutableDictionary *event = [@{@"event": @"snapshotFinished", @"serial": @(serial), @"phase": phase,
          @"late": @(strongSelf->_timeoutReported), @"durationMs": @(([strongSelf elapsed] - strongSelf->_pendingSince) * 1000.0)} mutableCopy];
      if (error) {
        event[@"errorDomain"] = error.domain.length <= 80 ? error.domain : @"oversized-domain";
        event[@"errorCode"] = @(error.code);
      } else {
        event[@"pixels"] = snapshotCounts(image.CGImage);
      }
      report(event);
      reportCensus(viewCensus(weakWeb), serial, phase);
      reportCensus(layerCensus(weakWeb), serial, phase);
    });
  }];
}

- (void)paint:(WKWebView *)web serial:(NSUInteger)serial {
  _snapshotAttempted = YES;
  if (!allowedURL(web.URL)) return;
  renderingMetadata(web, _started + durationLimit);
  if ([self elapsed] >= durationLimit) { [self stop]; return; }
  reportCensus(viewCensus(web), serial, @"initial");
  reportCensus(layerCensus(web), serial, @"initial");
  CGSize size = web.bounds.size;
  if (!isfinite(size.width) || !isfinite(size.height) || size.width < 1 || size.height < 1) {
    report(@{@"event": @"pdfSkipped", @"invalidBounds": @YES}); return;
  }
  // Public PDF drawing exercises WebPage painting, separately from iOS's CA snapshot path.
  WKPDFConfiguration *configuration = [WKPDFConfiguration new];
  configuration.rect = CGRectMake(0, 0, MIN(size.width, 512), MIN(size.height, 512));
  configuration.allowTransparentBackground = NO;
  _pending = YES;
  _timeoutReported = NO;
  _pendingSince = [self elapsed];
  _pendingPhase = @"pdf";
  report(@{@"event": @"pdfStarted", @"serial": @(serial), @"rect": rectNumbers(configuration.rect)});
  __weak IDroidSafariDiagnostics *weakSelf = self;
  __weak WKWebView *weakWeb = web;
  [web createPDFWithConfiguration:configuration completionHandler:^(NSData *data, NSError *error) {
    dispatch_async(dispatch_get_main_queue(), ^{
      IDroidSafariDiagnostics *strongSelf = weakSelf;
      if (!strongSelf || !strongSelf->_active) return;
      if ([strongSelf elapsed] >= durationLimit) { [strongSelf stop]; return; }
      strongSelf->_pending = NO;
      if (!allowedURL(weakWeb.URL)) { report(@{@"event": @"pdfSkipped", @"serial": @(serial)}); return; }
      NSMutableDictionary *event = [@{@"event": @"pdfFinished", @"serial": @(serial),
          @"late": @(strongSelf->_timeoutReported), @"durationMs": @(([strongSelf elapsed] - strongSelf->_pendingSince) * 1000.0)} mutableCopy];
      if (error) {
        event[@"errorDomain"] = error.domain.length <= 80 ? error.domain : @"oversized-domain";
        event[@"errorCode"] = @(error.code);
      } else {
        event[@"paint"] = pdfCounts(data);
      }
      report(event);
      [strongSelf snapshot:weakWeb serial:serial phase:@"initial"];
    });
  }];
}

- (void)tick:(NSTimer *)timer {
  (void)timer;
  @autoreleasepool {
    if (!_active) return;
    NSTimeInterval elapsed = [self elapsed];
    if (elapsed >= durationLimit) { [self stop]; return; }
    if (_pending) {
      if (!_timeoutReported && elapsed - _pendingSince >= evaluationTimeout) {
        _timeoutReported = YES;
        report(@{@"event": @"evaluationTimeout", @"serial": @(_serial), @"phase": _pendingPhase ?: @"unknown"});
      }
      // Public WebKit has no evaluation cancellation. Never queue another while this is pending.
      return;
    }
    if (UIApplication.sharedApplication.applicationState != UIApplicationStateActive) return;
    NSMutableArray<UIView *> *stack = [NSMutableArray array];
    NSUInteger scenes = 0, windows = 0;
    for (UIScene *scene in UIApplication.sharedApplication.connectedScenes) {
      if (++scenes > 16) break;
      if (![scene isKindOfClass:UIWindowScene.class] || scene.activationState != UISceneActivationStateForegroundActive) continue;
      for (UIWindow *window in ((UIWindowScene *)scene).windows) {
        if (++windows > 32) break;
        if (!window.hidden && window.alpha > 0) [stack addObject:window];
      }
    }
    NSMutableArray<WKWebView *> *eligible = [NSMutableArray array];
    NSUInteger nodes = 0, webViews = 0;
    while (stack.count && nodes < nodeLimit) {
      UIView *view = stack.lastObject;
      [stack removeLastObject];
      ++nodes;
      if ([view isKindOfClass:WKWebView.class]) {
        ++webViews;
        WKWebView *web = (WKWebView *)view;
        if (eligible.count < viewLimit && allowedURL(web.URL)) [eligible addObject:web];
      }
      for (UIView *child in view.subviews) {
        if (stack.count + nodes >= nodeLimit) break;
        [stack addObject:child];
      }
    }
    report(@{@"event": @"sweep", @"nodes": @(nodes), @"webViews": @(webViews),
             @"eligible": @(eligible.count), @"limitReached": @(nodes >= nodeLimit)});
    if (!eligible.count) return;
    WKWebView *web = eligible[_nextView++ % eligible.count];
    BOOL hidden = NO;
    double alpha = 1;
    for (UIView *ancestor = web; ancestor; ancestor = ancestor.superview) {
      hidden |= ancestor.hidden;
      alpha *= ancestor.alpha;
    }
    NSUInteger serial = ++_serial;
    report(@{@"event": @"evaluationStarted", @"serial": @(serial),
             @"bounds": rectNumbers(web.bounds), @"frameInWindow": rectNumbers([web convertRect:web.bounds toView:web.window]),
             @"window": rectNumbers(web.window.bounds), @"hiddenInTree": @(hidden), @"alphaInTree": finiteNumber(alpha) ?: NSNull.null,
             @"contentSize": @[finiteNumber(web.scrollView.contentSize.width) ?: NSNull.null, finiteNumber(web.scrollView.contentSize.height) ?: NSNull.null],
             @"loading": @(web.loading), @"progress": finiteNumber(web.estimatedProgress) ?: NSNull.null});
    _pending = YES;
    _pendingPhase = @"javascript";
    _timeoutReported = NO;
    _pendingSince = elapsed;
    __weak IDroidSafariDiagnostics *weakSelf = self;
    __weak WKWebView *weakWeb = web;
    NSString *script = @"(()=>{if(location.hostname!=='example.com'||(location.protocol!=='https:'&&location.protocol!=='http:'))return {allowed:false};"
        "const b=document.body,r=b?b.getBoundingClientRect():null;return {allowed:true,ready:document.readyState,"
        "expectedTitle:document.title==='Example Domain',children:b?b.childElementCount:0,textLength:b?(b.textContent||'').length:0,"
        "rect:r?[r.x,r.y,r.width,r.height]:null,viewport:[innerWidth,innerHeight],visibility:document.visibilityState}})()";
    [web evaluateJavaScript:script completionHandler:^(id result, NSError *error) {
      dispatch_async(dispatch_get_main_queue(), ^{
        IDroidSafariDiagnostics *strongSelf = weakSelf;
        if (!strongSelf || !strongSelf->_active) return;
        if ([strongSelf elapsed] >= durationLimit) { [strongSelf stop]; return; }
        strongSelf->_pending = NO;
        // A navigation between dispatch and completion must not broaden the target scope.
        if (!allowedURL(weakWeb.URL)) { report(@{@"event": @"evaluationSkipped", @"serial": @(serial)}); return; }
        NSMutableDictionary *event = [@{@"event": @"evaluationFinished", @"serial": @(serial),
            @"late": @(strongSelf->_timeoutReported), @"durationMs": @(([strongSelf elapsed] - strongSelf->_pendingSince) * 1000.0)} mutableCopy];
        if (error) {
          event[@"errorDomain"] = error.domain.length <= 80 ? error.domain : @"oversized-domain";
          event[@"errorCode"] = @(error.code);
        } else {
          NSDictionary *safe = safeDOMResult(result);
          if (safe) event[@"dom"] = safe;
          else if ([result isKindOfClass:NSDictionary.class] &&
                   [result[@"allowed"] isKindOfClass:NSNumber.class] && ![result[@"allowed"] boolValue])
            event[@"documentOutOfScope"] = @YES;
          else event[@"resultRejected"] = @YES;
        }
        NSDictionary *dom = event[@"dom"];
        BOOL knownComplete = knownCompleteDOM(dom);
        if (knownComplete) ++strongSelf->_successfulEvaluations;
        event[@"successfulEvaluations"] = @(strongSelf->_successfulEvaluations);
        report(event);
        if (!knownComplete) return;
        if (!strongSelf->_snapshotAttempted) {
          [strongSelf paint:weakWeb serial:serial];
        } else if (lateSample(strongSelf->_successfulEvaluations) == 1) {
          reportCensus(viewCensus(weakWeb), serial, @"late10");
          reportCensus(layerCensus(weakWeb), serial, @"late10");
        } else if (lateSample(strongSelf->_successfulEvaluations) == 2) {
          [strongSelf snapshot:weakWeb serial:serial phase:@"late20"];
        }
      });
    }];
  }
}
@end

__attribute__((constructor)) static void installSafariDiagnostics(void) {
  @autoreleasepool {
    if (![NSBundle.mainBundle.bundleIdentifier isEqualToString:@"com.apple.mobilesafari"]) return;
    dispatch_async(dispatch_get_main_queue(), ^{
      if (diagnostics) return;
      diagnostics = [IDroidSafariDiagnostics new];
      [diagnostics start];
    });
  }
}
