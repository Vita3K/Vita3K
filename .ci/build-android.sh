#!/usr/bin/env bash
set -euo pipefail

source "$(dirname "$0")/common.sh"

OUTPUT_DIR="${1:-}"
if [[ -z "$OUTPUT_DIR" ]]; then
    echo "Usage: $0 <output-dir>" >&2
    exit 1
fi

mkdir -p android/app/assets
rm -rf android/app/assets/data android/app/assets/shaders-builtin
cp -r data android/app/assets/data
cp -r vita3k/shaders-builtin android/app/assets/shaders-builtin

download_android_strings android/app/src/main/res

chmod +x android/gradlew

# Signing availability must not decide whether the native code is optimized.
# Release is the default for distributable APKs; opt into Reldebug explicitly
# when debugging native code is more important than runtime performance.
BUILD_TYPE="${VITA3K_BUILD_TYPE:-Release}"
if [[ "$BUILD_TYPE" != "Release" && "$BUILD_TYPE" != "Reldebug" ]]; then
    echo "Unsupported VITA3K_BUILD_TYPE: $BUILD_TYPE (use Release or Reldebug)" >&2
    exit 1
fi

pushd android > /dev/null
./gradlew --stacktrace ":app:assemble${BUILD_TYPE}"
popd > /dev/null

APK_PATH="android/app/build/outputs/apk/${BUILD_TYPE,,}/app-${BUILD_TYPE,,}.apk"
mkdir -p "$OUTPUT_DIR"
cp "$APK_PATH" "$OUTPUT_DIR/app.apk"
