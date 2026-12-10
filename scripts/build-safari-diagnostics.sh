#!/bin/sh
# Optional diagnostic dylib only; not included in default APK assets.
set -eu
cd "$(dirname "$0")/.."
O=build/guest-safari
mkdir -p "$O"
xcrun -sdk iphoneos clang -arch arm64e -miphoneos-version-min=27.0 -O1 -g -Wall -Wextra -Werror \
  -fobjc-arc -dynamiclib -framework Foundation -framework UIKit -framework WebKit -framework QuartzCore -framework CoreGraphics \
  -install_name /private/var/idroid/iDroidSafariDiagnostics.dylib \
  tools/guestsafari/diagnostic.m -o "$O/iDroidSafariDiagnostics.dylib"
codesign -f -s - "$O/iDroidSafariDiagnostics.dylib"
shasum -a 256 "$O/iDroidSafariDiagnostics.dylib"
