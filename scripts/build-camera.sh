#!/bin/sh
# The opt-in guest Camera foreground bridge, separate from AVFoundation emulation.
set -e
cd "$(dirname "$0")/.."
O=build/guest-camera
mkdir -p "$O"
xcrun -sdk iphoneos clang -arch arm64e -miphoneos-version-min=27.0 -O1 -g -Wall -Wextra \
  -fobjc-arc -dynamiclib -framework Foundation -framework UIKit -framework Photos \
  -install_name /private/var/idroid/iDroidCameraBridge.dylib \
  tools/guestcamera/bridge.m tools/guestcamera/photo-import.m -o "$O/iDroidCameraBridge.dylib"
codesign -f -s - "$O/iDroidCameraBridge.dylib"
ls -l "$O/iDroidCameraBridge.dylib"
