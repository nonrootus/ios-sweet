#!/usr/bin/env bash
# macOS CI: Mesa 26.2.8 for iOS arm64 with OSMesa (carried over from 25.0.7, with topaz's OpenGL ES profile) and
# panfrost on the panthor kmod over RodinMaliGPU (rodin-drm); sweet's EAGL renderer on it (libSweetEAGL: Mesa
# behind CoreAnimation's OpenGL ES renderer), the rodin loader, the GL test; packed into an HFS+ renderer RAM
# disk (/sweet/lib).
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
# the full-screen targets EAGL reads back: linear (read back faster)
patch -d "$mesa" -p1 --batch < "$here/mesa/rodin-linear-target.patch"
# 0357: IOSurfaces as buffers (rodin-drm), OSMesa makes EGL images of them
patch -d "$mesa" -p1 --batch < "$here/mesa/rodin-surface-import.patch"
# a buffer keeps its mapping while it waits in panfrost's cache
patch -d "$mesa" -p1 --batch < "$here/mesa/rodin-bo-map.patch"
# a Metal pass's scratch attachment is cleared without making the batch cover the whole screen
patch -d "$mesa" -p1 --batch < "$here/mesa/rodin-scratch-clear.patch"
# 0366 joins the submitted framebuffer state to the existing GPU timestamps.
patch -d "$mesa" -p1 --batch < "$here/mesa/rodin-pass-times.patch"
# the last 8 surfaces made into EGL images are kept (no import and VM_BIND of the same surface each time)
patch -d "$mesa" -p1 --batch < "$here/mesa/rodin-surface-cache.patch"
# guard 32-UBO shift in bifrost_nir and avoid NULL tiler heap deref when CSF context re-init is refused
patch -d "$mesa" -p1 --batch < "$here/mesa/rodin-panfrost-ubo-reinit.patch"
# Metal: hakios-klimt's AIR frontend and its panfrost backend (userland/rodin/metal/README.md)
cp -R "$here/metal/air" "$mesa/src/compiler/air"
cp -R "$here/metal/air-panfrost" "$mesa/src/gallium/drivers/panfrost/hakios-air"
patch -d "$mesa" -p1 --batch < "$here/mesa/rodin-metal-air.patch"
cp -R "$here/rodin-drm" "$mesa/src/rodin-drm"

# EAGL, assembled as tools/build-sweet-renderer.sh does it: topaz's EAGL over OSMesa and OSMesa's OpenGL ES
# profile, hakios' function-table generator, sweet's EAGL patches, the b3a8 header of 0177.
topaz=e4772911e116ab4ab6c4ac1f38e6106fefe8b483
hakios=63fc2b4633bac3af8e57dadab9f5a8d4cb940438
stage="$work/eagl"
fetch() {
    mkdir -p "$(dirname "$2")"
    curl --fail --silent --show-error --location --retry 3 "$1" -o "$2"
}
for path in CREDITS.md userland/gpu/{eagl.c,gl_osmesa.c,redwood_gl.h} userland/mesa/osmesa-es-profile.patch; do
    fetch "https://raw.githubusercontent.com/MakrSas/ios-topaz/$topaz/$path" "$stage/$path"
done
for path in userland/mkeagl.py userland/src/eagl_slots.txt; do
    fetch "https://raw.githubusercontent.com/oosexgang/hakios-xnu-kernel/$hakios/$path" "$stage/$path"
done
for p in b3a8 xr-surfaces ca-uniforms readback-probe texture-budget bgra-display share-textures gmem sum-lanes share-targets; do
    git -C "$stage" apply "$repo/userland/gpu/eagl-$p.patch"
done
git -C "$stage" apply --include=iokit/Kernel/arm/sweet_b3a8.h "$repo/xnu/patches/0177-sweet-b3a8-framebuffer.patch"
cp "$stage/iokit/Kernel/arm/sweet_b3a8.h" "$stage/userland/gpu/"
# 0357: Panfrost takes an IOSurface as an EGL image (rodin-surface-import.patch): EAGL shares surfaces, no refusal here.
patch -d "$mesa" -p1 --batch < "$stage/userland/mesa/osmesa-es-profile.patch"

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

disk="$out/disk"
mkdir -p "$disk"
if [ -n "${RODIN_MESA_FROM:-}" ]; then
    # quick path: reuse Mesa and, if available, AIR. Build the Objective-C driver from this checkout.
    cp "$RODIN_MESA_FROM/libOSMesa.8.dylib" "$disk/libOSMesa.8.dylib"
    echo "libOSMesa.8.dylib from $RODIN_MESA_FROM: $(shasum -a 256 "$disk/libOSMesa.8.dylib")"
    # A driver-only comparison needs the same AIR library: its build time keys the shader cache.
    if [ -f "$RODIN_MESA_FROM/libhakios-air.dylib" ]; then
        grep -v 'HakiosAudio.driver' "$RODIN_MESA_FROM/../SHA256SUMS" > "$work/prev.sums"
        (cd "$RODIN_MESA_FROM/.." && shasum -a 256 -c "$work/prev.sums")
        cp "$RODIN_MESA_FROM/libhakios-air.dylib" "$RODIN_MESA_FROM/../metal_compute_test" "$RODIN_MESA_FROM/../metal_render_test" "$out/"
        echo "libhakios-air from $RODIN_MESA_FROM: $(shasum -a 256 "$out/libhakios-air.dylib")"
    fi
else
meson setup "$work/build" "$mesa" --cross-file "$work/ios-arm64.ini" --wrap-mode=nofallback \
    --prefix=/sweet --libdir=lib --buildtype=release -Db_ndebug=true \
    -Dplatforms= -Dgallium-drivers=softpipe,panfrost -Dvulkan-drivers= -Dglx=disabled -Degl=disabled \
    -Dgbm=disabled -Dosmesa=true -Dllvm=disabled -Dmesa-clc=system -Dprecomp-compiler=system \
    -Dgles1=disabled -Dgles2=enabled -Dopengl=true -Dzstd=disabled -Dxmlconfig=disabled -Dexpat=disabled \
    -Dshader-cache=enabled -Dvalgrind=disabled -Dlibunwind=disabled -Dglvnd=disabled -Dvideo-codecs= \
    -Dtools= -Dgallium-va=disabled -Dlmsensors=disabled -Dbuild-tests=false
# -k 0: every compile error of a run at once
ninja -k 0 -C "$work/build" src/gallium/targets/osmesa/libOSMesa.8.dylib
# Metal's shader library and its tests (not yet required: a failure is logged and the GL renderer is built anyway)
air="src/gallium/drivers/panfrost/hakios-air"
if ninja -k 0 -C "$work/build" "$air/libhakios-air.dylib" "$air/metal_compute_test" "$air/metal_render_test" \
    > "$out/air-build.log" 2>&1; then
    # names for the kernel's sampler (rodinprof=1), the static functions with them
    xcrun nm -n -U "$work/build/$air/libhakios-air.dylib" | gzip -9 > "$out/libhakios-air.symbols.txt.gz"
    xcrun strip -x -o "$out/libhakios-air.dylib" "$work/build/$air/libhakios-air.dylib"
    for t in metal_compute_test metal_render_test; do
        xcrun strip -o "$out/$t" "$work/build/$air/$t"
    done
    echo "libhakios-air: built ($(stat -f %z "$out/libhakios-air.dylib") bytes)"
else
    echo "libhakios-air: NOT built:"; grep -E "error|FAILED" "$out/air-build.log" | head -40
fi
# names for the kernel's sampler (rodinprof=1), which reports addresses in the stripped file
xcrun nm -n -U "$work/build/src/gallium/targets/osmesa/libOSMesa.8.dylib" | gzip -9 > "$out/libOSMesa.symbols.txt.gz"
xcrun strip -x -o "$disk/libOSMesa.8.dylib" "$work/build/src/gallium/targets/osmesa/libOSMesa.8.dylib"
xcrun install_name_tool -id /sweet/lib/libOSMesa.8.dylib "$disk/libOSMesa.8.dylib"
fi
if [ -z "${RODIN_MESA_FROM:-}" ] || [ -f "$out/libhakios-air.dylib" ]; then
# Metal: the device (HakiosMetal.bundle: metal_driver.m, drawable.m), its stand-in shader rw_null.ll as bitcode
# (llvmlite's assembler: no llvm-as on the runner)
drv="$here/metal/driver"
mg="$work/metalgen"
mkdir -p "$mg" "$out/HakiosMetal.bundle"
# rw_null.ll as bitcode: llvmlite as a wheel (no wheel of its newest for Intel macOS: no source build), else Xcode's clang,
# else an empty stand-in (the shader is only CoreAnimation's generic uber shader's, and CoreAnimation stays on OpenGL ES)
{ "$work/venv/bin/python" -m pip -q install --only-binary=:all: llvmlite ||
  "$work/venv/bin/python" -m pip -q install --only-binary=:all: 'llvmlite==0.44.0' ||
  "$work/venv/bin/python" -m pip -q install --only-binary=:all: 'llvmlite==0.43.0'; } > "$out/metal-build.log" 2>&1 || true
if ! "$work/venv/bin/python" -c 'import llvmlite' 2>/dev/null; then
    "$cc" -c -emit-llvm -x ir "$drv/rw_null.ll" -o "$mg/rw_null.bc" >> "$out/metal-build.log" 2>&1 || : > "$mg/rw_null.bc"
fi
if "$work/venv/bin/python" - "$drv/rw_null.ll" "$mg/rw_null_air.h" "$mg/rw_null.bc" >> "$out/metal-build.log" 2>&1 <<'PY' &&
import os
import sys
try:
    import llvmlite.binding as llvm
    b = llvm.parse_assembly(open(sys.argv[1]).read()).as_bitcode()
    how = 'llvmlite, LLVM %s' % (llvm.llvm_version_info,)
except ImportError:
    b = open(sys.argv[3], 'rb').read() if os.path.exists(sys.argv[3]) else b''
    how = 'clang' if b else 'NONE: an empty stand-in'
rows = [', '.join('0x%02x' % x for x in b[i:i + 16]) for i in range(0, len(b), 16)]
with open(sys.argv[2], 'w') as f:
    f.write('/* made from rw_null.ll by tools/build-rodin-mesa.sh (llvmlite) */\n')
    f.write('static const unsigned char rw_null_air[] = {\n\t' + ',\n\t'.join(rows) + '\n};\n')
    f.write('static const unsigned int rw_null_air_len = %d;\n' % len(b))
print('rw_null_air.h:', len(b), 'bytes of bitcode by', how)
PY
    "$cc" -target arm64-apple-ios16.0 -isysroot "$sdk" -bundle -O1 -framework Foundation -framework IOKit -framework Metal -framework IOSurface -lobjc \
        -I "$mg" -I "$drv" -o "$out/HakiosMetal.bundle/HakiosMetal" "$drv/metal_driver.m" "$drv/drawable.m" \
        >> "$out/metal-build.log" 2>&1; then
    cp "$drv/metal_plugin.plist" "$out/HakiosMetal.bundle/Info.plist"
    codesign --force --sign - --timestamp=none "$out/HakiosMetal.bundle/HakiosMetal"
    echo "HakiosMetal.bundle: built ($(stat -f %z "$out/HakiosMetal.bundle/HakiosMetal") bytes)"
else
    echo "HakiosMetal.bundle: NOT built:"; grep -E "error|rw_null_air" "$out/metal-build.log" | head -40
    if [ -n "${RODIN_MESA_FROM:-}" ]; then exit 1; fi
fi
# Metal's tests on the RAM disk: their modules as bitcode (llvmlite, else Xcode's clang), the .metallib for the
# Metal.framework test, and the programs; libhakios-air and the bundle beside EAGL in /sweet/lib
mt="$here/metal/tests"
mkdir -p "$disk/metal"
for m in buffer_compare rast_tri rast_frag fb_write1 fb_fetch1 fb_swap0; do
    if "$work/venv/bin/python" -c 'import llvmlite' 2>/dev/null; then
        "$work/venv/bin/python" -c 'import sys, llvmlite.binding as l; open(sys.argv[2], "wb").write(l.parse_assembly(open(sys.argv[1]).read()).as_bitcode())' \
            "$mt/$m.ll" "$disk/metal/$m.bc" >> "$out/metal-build.log" 2>&1
    else
        "$cc" -c -emit-llvm -x ir "$mt/$m.ll" -o "$disk/metal/$m.bc" >> "$out/metal-build.log" 2>&1
    fi
done
python3 "$mt/mkmetallib.py" "$disk/metal/buffer_compare.metallib" bc "$disk/metal/buffer_compare.bc" >> "$out/metal-build.log" 2>&1 || true
# rodin: CoreAnimation's attachment-1 framebuffer fetch in small, for mtest
python3 "$mt/mkmetallib.py" "$disk/metal/fetch.metallib" rv=vertex "$disk/metal/rast_tri.bc" fbw=fragment "$disk/metal/fb_write1.bc" \
    fbf=fragment "$disk/metal/fb_fetch1.bc" rf=fragment "$disk/metal/rast_frag.bc" fbs=fragment "$disk/metal/fb_swap0.bc" \
    >> "$out/metal-build.log" 2>&1 || true
"$cc" -target arm64-apple-ios16.0 -isysroot "$sdk" -O1 -fobjc-arc -framework Foundation -framework Metal \
    -o "$disk/mtest" "$mt/rodin_metal_test.m" >> "$out/metal-build.log" 2>&1 || true
[ -f "$out/libhakios-air.dylib" ] && cp "$out/libhakios-air.dylib" "$out/metal_compute_test" "$out/metal_render_test" "$disk/"
[ -f "$out/HakiosMetal.bundle/HakiosMetal" ] && cp -R "$out/HakiosMetal.bundle" "$disk/"
for f in "$disk/metal_compute_test" "$disk/metal_render_test" "$disk/mtest"; do
    if [ -f "$f" ]; then
        # The CI artifact download resets modes to 0644, including reused test executables.
        chmod 0755 "$f"
        codesign --force --sign - --timestamp=none "$f"
        codesign --verify "$f"
        test -x "$f"
        # Downloaded tests must match the signed programs in the image.
        if [ "$f" != "$disk/mtest" ]; then cp "$f" "$out/"; fi
    fi
done
echo "Metal on the disk: $(cd "$disk" && ls -d libhakios-air.dylib HakiosMetal.bundle metal_compute_test metal_render_test mtest metal/* 2>/dev/null | tr '\n' ' ')"
fi
target=(-target arm64-apple-ios16.0 -isysroot "$sdk" -O2 -dynamiclib)
# EAGL: the function table from the GL functions libOSMesa exports; sweet_k6a's direct panel output off
# (its panel geometry; rodin's kernel shows the frames), the GPU-call timing of SweetAdreno stubbed out
xcrun nm -gU "$disk/libOSMesa.8.dylib" | awk '$3 ~ /^_gl/ { print substr($3, 2) }' > "$work/exported-gl.txt"
gpu="$stage/userland/gpu"
python3 "$stage/userland/mkeagl.py" "$stage/userland/src/eagl_slots.txt" "$mesa/src/mesa/glapi/glapi/registry/gl.xml" \
    "$work/exported-gl.txt" "$gpu/eagl.c" > "$work/eagl_gen.h"
"$cc" "${target[@]}" -Wno-deprecated-declarations -DSWEET_DIRECT_PANEL_FRAMES=0 -DSWEET_DIRECT_CHECKS=0 \
    -I "$work" -I "$repo/userland/gpu" -I "$gpu" \
    "$gpu/eagl.c" "$gpu/gl_osmesa.c" "$repo/userland/gpu/sweet-ca-uniforms.c" "$here/mesa/rodin-gpu-calls-stub.c" \
    "$disk/libOSMesa.8.dylib" -lobjc -framework IOSurface -framework CoreFoundation -framework OpenGLES \
    -framework IOKit -install_name /sweet/lib/libSweetEAGL.dylib -o "$disk/libSweetEAGL.dylib"
"$cc" "${target[@]}" -Wall -framework IOKit -framework CoreFoundation -framework IOSurface -lobjc \
    "$here/mesa/rodin-renderer-loader.c" "$here/mesa/rodin_cam_ios.c" \
    -install_name /sweet/lib/libSweetRendererLoader.dylib -o "$disk/libSweetRendererLoader.dylib"
"$cc" "${target[@]}" -Wall -I "$mesa/include" \
    "$here/mesa/gltest.c" "$disk/libOSMesa.8.dylib" -framework IOKit -framework CoreFoundation \
    -install_name /sweet/lib/libRodinGLTest.dylib -o "$disk/libRodinGLTest.dylib"
# Audio: HakiosAudio.driver (MIT AudioServerPlugIn for mediaserverd, installed into /System/Library/Audio/Plug-Ins/HAL by kernel)
mkdir -p "$out/HakiosAudio.driver" "$disk/HakiosAudio.driver"
"$cc" -target arm64-apple-ios16.0 -isysroot "$sdk" -bundle -O2 -Wall \
    -framework CoreFoundation -lm -I "$here/audio" \
    "$here/audio/audio_plugin.c" -o "$out/HakiosAudio.driver/HakiosAudio"
cp "$here/audio/audio_plugin.plist" "$out/HakiosAudio.driver/Info.plist"
codesign --force --sign - --timestamp=none "$out/HakiosAudio.driver/HakiosAudio"
codesign --verify "$out/HakiosAudio.driver/HakiosAudio"
[ "$(xcrun lipo -archs "$out/HakiosAudio.driver/HakiosAudio")" = arm64 ]
cp "$out/HakiosAudio.driver/HakiosAudio" "$disk/HakiosAudio.driver/HakiosAudio"
cp "$out/HakiosAudio.driver/Info.plist" "$disk/HakiosAudio.driver/Info.plist"
echo "HakiosAudio.driver: built ($(stat -f %z "$out/HakiosAudio.driver/HakiosAudio") bytes)"
for f in "$disk"/*.dylib; do
    if [ -z "${RODIN_MESA_FROM:-}" ] || ! cmp -s "$RODIN_MESA_FROM/${f##*/}" "$f"; then
        codesign --force --sign - --timestamp=none "$f"
    fi
    codesign --verify "$f"
    [ "$(xcrun lipo -archs "$f")" = arm64 ]
done
xcrun otool -L "$disk/libSweetEAGL.dylib" | grep -F /sweet/lib/libOSMesa.8.dylib
xcrun otool -L "$disk/libRodinGLTest.dylib" | grep -F /sweet/lib/libOSMesa.8.dylib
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
cp "$stage/CREDITS.md" "$out/CREDITS-topaz.md"
printf 'ios-topaz %s\nhakios %s\nMesa %s %s\n' "$topaz" "$hakios" "$mesa_version" "$mesa_sha" > "$out/SOURCES.txt"
(cd "$out" && {
    shasum -a 256 rodin-mesa.hfs disk/*.dylib
    for f in HakiosMetal.bundle/HakiosMetal HakiosAudio.driver/HakiosAudio metal_compute_test metal_render_test; do
        if [ -f "$f" ]; then shasum -a 256 "$f"; fi
    done
} > SHA256SUMS)
