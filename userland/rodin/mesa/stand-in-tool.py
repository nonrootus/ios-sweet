#!/usr/bin/env python3
"""mesa_clc / panfrost_compile / vtn_bindgen2 for the iOS cross build: Panfrost's precompiled libpan kernels
come from a native build (tools/mesa-port/libpan.sh in the rodin repo, LLVM 18 + clang + libclc, Mesa 26.2.8),
packed in libpan-26.2.8.tar.gz; this copies the file the build asks for out of RODIN_LIBPAN. The outputs do
not depend on the build host (SPIR-V, Mali binaries, C++ sources of Mesa's OpenCL code, MIT)."""
import os
import shutil
import sys

tool = os.path.basename(sys.argv[0])
a = sys.argv[1:]
src = os.environ['RODIN_LIBPAN']


def take(name, out):
    shutil.copyfile(os.path.join(src, name), out)


if tool == 'mesa_clc':
    out = a[a.index('-o') + 1]
    arch = next(x[len('-DPAN_ARCH='):] for x in a if x.startswith('-DPAN_ARCH='))
    take(f'libpan_v{arch}.spv', out)
    if '--depfile' in a:
        open(a[a.index('--depfile') + 1], 'w').write(out + ':\n')
elif tool == 'panfrost_compile':
    # panfrost_compile libpan_shaders VER INPUT.spv OUT.h OUT.c
    ver, out_h, out_c = a[1], a[3], a[4]
    take(f'libpan_shaders_v{ver}.h', out_h)
    take(f'libpan_shaders_v{ver}.c', out_c)
elif tool == 'vtn_bindgen2':
    # vtn_bindgen2 INPUT.spv OUT.cpp OUT.h
    spv, out_cpp, out_h = a[0], a[1], a[2]
    base = os.path.basename(spv)[:-len('.spv')]
    take(base + '.cpp', out_cpp)
    take(base + '.h', out_h)
else:
    sys.exit(f'stand-in-tool: unknown tool {tool}')
