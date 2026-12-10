#!/bin/bash
# Stable, independently signed app. Reuse this command for every future update.
set -euo pipefail
case "${1:-}" in
    ''|--package-only) ;;
    -h|--help)
        echo 'Usage: scripts/build-dev-apk.sh [--package-only]'
        echo 'Uses a persistent personal signing key and package dev.idroid.panel.local.'
        exit 0 ;;
    *) echo 'Usage: scripts/build-dev-apk.sh [--package-only]' >&2; exit 2 ;;
esac
[[ $# -le 1 ]] || { echo 'Only one option is supported.' >&2; exit 2; }
cd "$(dirname "$0")/.."
if [[ -f $HOME/.config/idroid/env.sh ]]; then . "$HOME/.config/idroid/env.sh"; fi
SIGNING_DIR="$HOME/.config/idroid/signing"
export IDROID_PACKAGE=${IDROID_PACKAGE:-dev.idroid.panel.local}
export IDROID_APP_LABEL=${IDROID_APP_LABEL:-iDroid Dev}
export IDROID_VERSION_NAME=${IDROID_VERSION_NAME:-0.1-dev}
export IDROID_KEYSTORE=${IDROID_KEYSTORE:-$SIGNING_DIR/idroid-dev.p12}
export IDROID_KEYSTORE_PASSWORD_FILE=${IDROID_KEYSTORE_PASSWORD_FILE:-$SIGNING_DIR/password}
export IDROID_KEY_ALIAS=${IDROID_KEY_ALIAS:-idroid-dev}
if [[ ! -e $IDROID_KEYSTORE ]]; then
    [[ ! -e $IDROID_KEYSTORE_PASSWORD_FILE ]] || {
        echo 'Signing password exists but keystore is missing; restore your key instead of replacing it.' >&2
        exit 1
    }
    umask 077
    mkdir -p "$SIGNING_DIR"
    chmod 700 "$SIGNING_DIR"
    openssl rand -hex 32 > "$IDROID_KEYSTORE_PASSWORD_FILE"
    keytool -genkeypair -storetype PKCS12 -keystore "$IDROID_KEYSTORE" \
        -storepass:file "$IDROID_KEYSTORE_PASSWORD_FILE" -keypass:file "$IDROID_KEYSTORE_PASSWORD_FILE" \
        -alias "$IDROID_KEY_ALIAS" -keyalg RSA -keysize 3072 -validity 10000 -dname 'CN=iDroid Dev'
    chmod 600 "$IDROID_KEYSTORE" "$IDROID_KEYSTORE_PASSWORD_FILE"
fi
scripts/build-camera.sh
# --package-only is for an already completed native build (e.g. during device debugging).
case "${1:-}" in
    '') bash scripts/setup-dev-macos.sh --build-only ;;
    --package-only) scripts/build-apk.sh ;;
esac
cp build/apk/idroid.apk build/apk/idroid-dev.apk
SDK=${ANDROID_HOME:?}
BT="$SDK/build-tools/$(ls "$SDK/build-tools" | sort -V | tail -1)"
"$BT/apksigner" verify --verbose build/apk/idroid-dev.apk
"$BT/zipalign" -c 4 build/apk/idroid-dev.apk
shasum -a 256 build/apk/idroid-dev.apk > build/apk/idroid-dev.apk.sha256
echo "Development APK: $(pwd)/build/apk/idroid-dev.apk"
echo "Keep the signing directory safe for future updates: $SIGNING_DIR"
