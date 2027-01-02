#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"

SDK=$(xcrun --sdk macosx --show-sdk-path)
echo "Using SDK: $SDK"

STAGE="build/stage"
BUNDLE="$STAGE/NT01AudioHAL.driver"
rm -rf build
mkdir -p "$BUNDLE/Contents/MacOS"
cp Info.plist "$BUNDLE/Contents/Info.plist"

CFLAGS=(-arch arm64 -mmacosx-version-min=13.0 -isysroot "$SDK" -Wall -Wextra -Wno-multichar -Wno-unused-parameter -O2 -fvisibility=default)

echo "=== Compiling HAL bundle ==="
clang -bundle "${CFLAGS[@]}" src/NT01AudioHAL.c \
  -framework CoreAudio -framework CoreFoundation -framework IOKit \
  -o "$BUNDLE/Contents/MacOS/NT01AudioHAL"

echo "=== Compiling AudioHALProbe ==="
clang "${CFLAGS[@]}" src/AudioHALProbe.c \
  -framework CoreAudio -framework CoreFoundation -lm \
  -o "$STAGE/AudioHALProbe"

echo "=== Checking exported factory symbol ==="
nm -gU "$BUNDLE/Contents/MacOS/NT01AudioHAL" | grep "AudioServerPlugIn_Initialize"
ls -la "$BUNDLE/Contents/MacOS/NT01AudioHAL" "$STAGE/AudioHALProbe"

echo "=== Running host unit tests ==="
TEST_CFLAGS=(-mmacosx-version-min=13.0 -isysroot "$SDK" -Wall -Wextra -Werror -Wno-multichar -Wno-unused-parameter -Wno-unused-function -O2)
clang "${TEST_CFLAGS[@]}" -Isrc src/test_nt01_hal_formats.c \
  -framework CoreAudio -framework CoreFoundation -framework IOKit \
  -o build/test_nt01_hal_formats
./build/test_nt01_hal_formats
clang "${TEST_CFLAGS[@]}" -Isrc src/test_nt01_hal_timing.c -lm \
  -o build/test_nt01_hal_timing
./build/test_nt01_hal_timing
