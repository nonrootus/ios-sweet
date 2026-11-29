#!/usr/bin/env bash
# macOS CI: build userland/rodin/malitest.c as a signed ARM64 iOS dylib named like sweet's renderer loader
# (the GPU root's backboardd wrapper injects /sweet/lib/libSweetRendererLoader.dylib when booted with
# sweetcagpu=1) and pack it into a 4 MiB HFS+ image for mkpayload.py --renderer-disk (mounted at /sweet/lib).
#   usage: bash tools/build-rodin-malitest.sh OUTPUT_DIRECTORY
set -euo pipefail
repo=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$1"
out=$(cd "$1" && pwd)
sdk=$(xcrun --sdk iphoneos --show-sdk-path)
cc=$(xcrun --sdk iphoneos --find clang)
disk="$out/disk"
mkdir -p "$disk"
"$cc" -target arm64-apple-ios16.0 -isysroot "$sdk" -O2 -dynamiclib -Wall \
    "$repo/userland/rodin/malitest.c" -framework IOKit -framework CoreFoundation \
    -install_name /sweet/lib/libSweetRendererLoader.dylib -o "$disk/libSweetRendererLoader.dylib"
codesign --force --sign - --timestamp=none "$disk/libSweetRendererLoader.dylib"
codesign --verify "$disk/libSweetRendererLoader.dylib"
[ "$(xcrun lipo -archs "$disk/libSweetRendererLoader.dylib")" = arm64 ]
# a bare HFS+ volume (no partition map), raw: the kernel mounts /dev/md1 as it is
hdiutil create -size 4m -fs HFS+ -volname RodinMaliTest -layout NONE -srcfolder "$disk" -ov "$out/rodin-malitest"
hdiutil convert "$out/rodin-malitest.dmg" -format UDTO -ov -o "$out/rodin-malitest-raw"
mv "$out/rodin-malitest-raw.cdr" "$out/rodin-malitest.hfs"
size=$(stat -f %z "$out/rodin-malitest.hfs")
echo "rodin-malitest.hfs: $size bytes"
[ $((size % 16384)) -eq 0 ] && [ "$size" -ge 1048576 ] && [ "$size" -le 25165824 ]
dd if="$out/rodin-malitest.hfs" bs=1 skip=1024 count=2 2>/dev/null | xxd
(cd "$out" && shasum -a 256 rodin-malitest.hfs disk/libSweetRendererLoader.dylib > SHA256SUMS)
