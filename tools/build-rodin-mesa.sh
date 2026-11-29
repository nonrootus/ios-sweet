#!/usr/bin/env bash
# macOS CI: Mesa 26.2.8 for iOS arm64 with OSMesa (carried over from 25.0.7) and panfrost on the panthor kmod
# over RodinMaliGPU (rodin-drm), plus the GL test; packed into an HFS+ renderer RAM disk (/sweet/lib).
#   usage: bash tools/build-rodin-mesa.sh OUTPUT_DIRECTORY
# No LLVM: Panfrost's precompiled libpan kernels come prebuilt (userland/rodin/mesa/libpan-26.2.8.tar.gz)
# through stand-in mesa_clc / panfrost_compile / vtn_bindgen2.
set -euo pipefail
repo=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$1"
out=$(cd "$1" && pwd)
work=$(mktemp -d "$out/.build.XXXXXX")
mesa_version=26.2.8
mesa_sha=58878dbad3a4bf7ec29639f5db8e2905631a52169729282a2f2614adf3cecbcf
sdk=$(xcrun --sdk iphoneos --show-sdk-path)
cc=$(xcrun --sdk iphoneos --find clang)
cxx=$(xcrun --sdk iphoneos --find clang++)
here="$repo/userland/rodin"

tarball="$work/mesa-$mesa_version.tar.xz"
curl --fail --silent --show-error --location --retry 3 "https://archive.mesa3d.org/mesa-$mesa_version.tar.xz" -o "$tarball"
printf '%s  %s\n' "$mesa_sha" "$tarball" | shasum -a 256 -c -
tar -xf "$tarball" -C "$work"
mesa="$work/mesa-$mesa_version"
patch -d "$mesa" -p1 --batch < "$here/mesa/mesa-26.2.8-osmesa.patch"
patch -d "$mesa" -p1 --batch < "$here/mesa/rodin-darwin.patch"
cp -R "$here/rodin-drm" "$mesa/src/rodin-drm"

mkdir -p "$work/libpan" "$work/bin"
tar -xzf "$here/mesa/libpan-26.2.8.tar.gz" -C "$work/libpan"
for t in mesa_clc panfrost_compile vtn_bindgen2; do
    cp "$here/mesa/stand-in-tool.py" "$work/bin/$t"
    chmod +x "$work/bin/$t"
done
export RODIN_LIBPAN="$work/libpan"

python3 -m venv "$work/venv"
"$work/venv/bin/python" -m pip -q install 'Mako==1.3.10' 'PyYAML==6.0.2' 'packaging==25.0'
export PATH="$work/bin:$work/venv/bin:$(brew --prefix bison)/bin:$(brew --prefix flex)/bin:$PATH"
cat > "$work/ios-arm64.ini" <<EOF
[binaries]
c = ['$cc', '-target', 'arm64-apple-ios16.0', '-isysroot', '$sdk']
cpp = ['$cxx', '-target', 'arm64-apple-ios16.0', '-isysroot', '$sdk', '-fuse-cxa-atexit']
objc = ['$cc', '-target', 'arm64-apple-ios16.0', '-isysroot', '$sdk']
ar = '$(xcrun --find ar)'
ranlib = '$(xcrun --find ranlib)'
strip = '$(xcrun --find strip)'
pkg-config = 'false'

[host_machine]
system = 'darwin'
subsystem = 'ios'
cpu_family = 'aarch64'
cpu = 'arm64'
endian = 'little'

[properties]
needs_exe_wrapper = true
EOF

meson setup "$work/build" "$mesa" --cross-file "$work/ios-arm64.ini" --wrap-mode=nofallback \
    --prefix=/sweet --libdir=lib --buildtype=release -Db_ndebug=true \
    -Dplatforms= -Dgallium-drivers=softpipe,panfrost -Dvulkan-drivers= -Dglx=disabled -Degl=disabled \
    -Dgbm=disabled -Dosmesa=true -Dllvm=disabled -Dmesa-clc=system -Dprecomp-compiler=system \
    -Dgles1=disabled -Dgles2=enabled -Dopengl=true -Dzstd=disabled -Dxmlconfig=disabled -Dexpat=disabled \
    -Dshader-cache=disabled -Dvalgrind=disabled -Dlibunwind=disabled -Dglvnd=disabled -Dvideo-codecs= \
    -Dtools= -Dgallium-va=disabled -Dlmsensors=disabled -Dbuild-tests=false
# -k 0: every compile error of a run at once
ninja -k 0 -C "$work/build" src/gallium/targets/osmesa/libOSMesa.8.dylib

disk="$out/disk"
mkdir -p "$disk"
xcrun strip -x -o "$disk/libOSMesa.8.dylib" "$work/build/src/gallium/targets/osmesa/libOSMesa.8.dylib"
xcrun install_name_tool -id /sweet/lib/libOSMesa.8.dylib "$disk/libOSMesa.8.dylib"
"$cc" -target arm64-apple-ios16.0 -isysroot "$sdk" -O2 -dynamiclib -Wall -I "$mesa/include" \
    "$here/mesa/gltest.c" "$disk/libOSMesa.8.dylib" -framework IOKit -framework CoreFoundation \
    -install_name /sweet/lib/libSweetRendererLoader.dylib -o "$disk/libSweetRendererLoader.dylib"
for f in "$disk"/*.dylib; do
    codesign --force --sign - --timestamp=none "$f"
    codesign --verify "$f"
    [ "$(xcrun lipo -archs "$f")" = arm64 ]
done
xcrun otool -L "$disk/libSweetRendererLoader.dylib" | grep -F /sweet/lib/libOSMesa.8.dylib
ls -l "$disk"
mb=$(( ($(du -sk "$disk" | cut -f1) / 1024) + 4 ))
hdiutil create -size "${mb}m" -fs HFS+ -volname RodinMesa -layout NONE -srcfolder "$disk" -ov "$out/rodin-mesa"
hdiutil convert "$out/rodin-mesa.dmg" -format UDTO -ov -o "$out/rodin-mesa-raw"
mv "$out/rodin-mesa-raw.cdr" "$out/rodin-mesa.hfs"
size=$(stat -f %z "$out/rodin-mesa.hfs")
pad=$(( (16384 - size % 16384) % 16384 ))
[ "$pad" -eq 0 ] || dd if=/dev/zero bs=1 count="$pad" >> "$out/rodin-mesa.hfs" 2>/dev/null
echo "rodin-mesa.hfs: $(stat -f %z "$out/rodin-mesa.hfs") bytes"
cp "$mesa/docs/license.rst" "$out/Mesa-license.rst"
(cd "$out" && shasum -a 256 rodin-mesa.hfs disk/libOSMesa.8.dylib disk/libSweetRendererLoader.dylib > SHA256SUMS)
