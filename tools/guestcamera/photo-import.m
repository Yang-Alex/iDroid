// Import only explicit new captures queued by CameraPhotos.java. Never scans the
// existing camera roll or edits Photos databases. Linked into the Camera-only bridge.
#import <Foundation/Foundation.h>
#import <Photos/Photos.h>
#import <UIKit/UIKit.h>

static NSString *const captureDirectory = @"/private/var/mobile/Media/iDroidCamera";
static NSString *const queueDirectory = @"/private/var/mobile/Media/iDroidCamera/import-queue";
static BOOL importing;
static dispatch_source_t scanTimer;
static id foregroundObserver;

static void report(NSString *working, NSString *state, NSString *identifier, NSError *error) {
  NSMutableDictionary *result = [@{@"state":state} mutableCopy];
  if (identifier) result[@"assetIdentifier"] = identifier;
  if (error) {
    result[@"errorDomain"] = error.domain;
    result[@"errorCode"] = @(error.code);
    result[@"error"] = error.localizedDescription;
  }
  NSString *suffix = [state isEqualToString:@"imported"] ? @"done" : @"failed";
  NSString *destination = [[working stringByDeletingPathExtension] stringByAppendingPathExtension:suffix];
  NSData *data = [NSJSONSerialization dataWithJSONObject:result options:0 error:nil];
  if ([data writeToFile:destination options:NSDataWritingAtomic error:nil]) {
    [NSFileManager.defaultManager removeItemAtPath:working error:nil];
  }
  NSLog(@"iDroidCamera: PhotoKit %@%@", state, error ? [@": " stringByAppendingString:error.localizedDescription] : @"");
}

static NSError *importError(NSInteger code, NSString *message) {
  return [NSError errorWithDomain:@"dev.idroid.camera.import" code:code
                        userInfo:@{NSLocalizedDescriptionKey:message}];
}

static void importPhoto(NSString *working, NSString *filename) {
  NSString *path = [captureDirectory stringByAppendingPathComponent:filename];
  NSDictionary *attributes = [NSFileManager.defaultManager attributesOfItemAtPath:path error:nil];
  if (![attributes[NSFileType] isEqual:NSFileTypeRegular] || [attributes[NSFileSize] unsignedLongLongValue] < 4) {
    report(working, @"invalid-source", nil, importError(1, @"New capture is missing or not a regular JPEG file"));
    importing = NO;
    return;
  }
  __block NSString *assetIdentifier;
  [PHPhotoLibrary.sharedPhotoLibrary performChanges:^{
    PHAssetCreationRequest *request = PHAssetCreationRequest.creationRequestForAsset;
    PHAssetResourceCreationOptions *options = [PHAssetResourceCreationOptions new];
    options.shouldMoveFile = NO;  // Keep both the Android original and guest-visible copy.
    options.originalFilename = filename;
    [request addResourceWithType:PHAssetResourceTypePhoto fileURL:[NSURL fileURLWithPath:path] options:options];
    assetIdentifier = request.placeholderForCreatedAsset.localIdentifier;
  } completionHandler:^(BOOL success, NSError *error) {
    dispatch_async(dispatch_get_main_queue(), ^{
      report(working, success ? @"imported" : @"import-failed", success ? assetIdentifier : nil,
             error ?: (success ? nil : importError(2, @"PhotoKit did not complete the import")));
      importing = NO;
    });
  }];
}

static void authorizedImport(NSString *working, NSString *filename) {
  PHAuthorizationStatus authorization = [PHPhotoLibrary authorizationStatusForAccessLevel:PHAccessLevelAddOnly];
  NSLog(@"iDroidCamera: new-capture PhotoKit add authorization=%ld usageDescription=%d", (long)authorization,
        [NSBundle.mainBundle objectForInfoDictionaryKey:@"NSPhotoLibraryAddUsageDescription"] != nil);
  if (authorization == PHAuthorizationStatusAuthorized || authorization == PHAuthorizationStatusLimited) {
    importPhoto(working, filename);
    return;
  }
  if (authorization == PHAuthorizationStatusNotDetermined &&
      [NSBundle.mainBundle objectForInfoDictionaryKey:@"NSPhotoLibraryAddUsageDescription"]) {
    // This function is reached only from a new explicit shutter request. Merely
    // loading Camera or running the read-only probe never asks for permission.
    [PHPhotoLibrary requestAuthorizationForAccessLevel:PHAccessLevelAddOnly handler:^(PHAuthorizationStatus answer) {
      dispatch_async(dispatch_get_main_queue(), ^{
        if (answer == PHAuthorizationStatusAuthorized || answer == PHAuthorizationStatusLimited)
          importPhoto(working, filename);
        else {
          report(working, @"authorization-denied", nil, importError(3, @"Photo library add permission was not granted"));
          importing = NO;
        }
      });
    }];
    return;
  }
  report(working, @"authorization-unavailable", nil,
         importError(4, [NSString stringWithFormat:@"Photo library add authorization=%ld; Camera usage description=%d",
                        (long)authorization, [NSBundle.mainBundle objectForInfoDictionaryKey:@"NSPhotoLibraryAddUsageDescription"] != nil]));
  importing = NO;
}

static void scanNewCaptures(void) {
  if (importing || UIApplication.sharedApplication.applicationState != UIApplicationStateActive ||
      ![NSBundle.mainBundle.bundleIdentifier isEqualToString:@"com.apple.camera"]) return;
  NSArray<NSString *> *entries = [NSFileManager.defaultManager contentsOfDirectoryAtPath:queueDirectory error:nil];
  NSRegularExpression *valid = [NSRegularExpression regularExpressionWithPattern:
      @"^IDROID_[0-9]{8}_[0-9]{6}_[0-9]{3}_[0-9a-f]{8}\\.jpg$" options:0 error:nil];
  for (NSString *entry in [entries sortedArrayUsingSelector:@selector(compare:)]) {
    if (![entry hasSuffix:@".request"]) continue;
    NSString *filename = [entry stringByDeletingPathExtension];
    if ([valid numberOfMatchesInString:filename options:0 range:NSMakeRange(0, filename.length)] != 1) continue;
    NSString *request = [queueDirectory stringByAppendingPathComponent:entry];
    NSDictionary *attributes = [NSFileManager.defaultManager attributesOfItemAtPath:request error:nil];
    if (![attributes[NSFileType] isEqual:NSFileTypeRegular] || [attributes[NSFileSize] unsignedLongLongValue] > 160) continue;
    NSString *data = [NSString stringWithContentsOfFile:request encoding:NSUTF8StringEncoding error:nil];
    if (![data isEqualToString:[NSString stringWithFormat:@"IDPHOTO1 %@\n", filename]]) continue;
    NSString *base = [request stringByDeletingPathExtension];
    // Persisted outcomes avoid duplicates across Camera restarts. An interrupted
    // .working import remains unresolved instead of blindly duplicating an asset.
    if ([NSFileManager.defaultManager fileExistsAtPath:[base stringByAppendingPathExtension:@"done"]] ||
        [NSFileManager.defaultManager fileExistsAtPath:[base stringByAppendingPathExtension:@"working"]] ||
        [NSFileManager.defaultManager fileExistsAtPath:[base stringByAppendingPathExtension:@"failed"]]) continue;
    NSString *working = [base stringByAppendingPathExtension:@"working"];
    if (![NSFileManager.defaultManager moveItemAtPath:request toPath:working error:nil]) continue;
    importing = YES;
    authorizedImport(working, filename);
    break;
  }
}

void IDroidPhotoImporterStart(void) {
  dispatch_async(dispatch_get_main_queue(), ^{
    if (scanTimer || ![NSBundle.mainBundle.bundleIdentifier isEqualToString:@"com.apple.camera"]) return;
    foregroundObserver = [NSNotificationCenter.defaultCenter addObserverForName:UIApplicationDidBecomeActiveNotification
        object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *notification) {
          (void)notification;
          scanNewCaptures();
        }];
    scanTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    dispatch_source_set_timer(scanTimer, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), NSEC_PER_SEC, NSEC_PER_SEC / 4);
    dispatch_source_set_event_handler(scanTimer, ^{ scanNewCaptures(); });
    dispatch_resume(scanTimer);
    NSLog(@"iDroidCamera: explicit-capture PhotoKit queue ready");
  });
}
