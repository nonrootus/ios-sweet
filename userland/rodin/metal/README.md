# Metal on the Mali: hakios-klimt's AIR frontend and its panfrost backend

Copied from github.com/emptinens/hakios-klimt, branch `klimt-metal` at 8396d3d (2026-12-07),
`components/metal/tools/mesa/air` and `components/metal/tools/mesa/air-panfrost`. MIT (each file's
SPDX line; Copyright 2026 HakiOS contributors).

- `air/`: Apple's shader bitcode (AIR, the contents of a `.metallib`) read without LLVM and translated to NIR
  (`air_to_nir.c`), with `air_metal.h`, the contract a Metal driver calls. Copied into Mesa's `src/compiler/air`.
- `air-panfrost/`: `air_panfrost.c`, that contract over Gallium's panfrost (compute, render pipelines, textures,
  samplers, IOSurfaces through `resource_from_handle`), built as `libhakios-air.dylib`; and their
  `metal_compute_test` / `metal_render_test`. Copied into `src/gallium/drivers/panfrost/hakios-air`.

What rodin changes, each marked `rodin:` in the file: the GPU is opened through rodin-drm (RodinMaliGPU), and the
library is `/sweet/lib/libhakios-air.dylib`.

`driver/`: the Metal device itself, from the same commit: `components/metal/src/metal_driver.m`, `metal_plugin.plist`
(the bundle's Info.plist), `metal_props.c` (puts Metal's two discovery properties on IOAcceleratorES),
`metal_drv_test.m`, `rw_null.ll`/`.metal` (the stand-in fragment shader, turned into `rw_null_air.h` at build time), and
`userland/userland/src/drawable.m` with `board/drawable.h` (a texture over an IOSurface). These keep HakiOS's licence,
APSL 2.0 (`driver/LICENSE-APSL-2.0`). rodin changes: libhakios-air from `/sweet/lib`, drawable.h next to the file.
Built as `HakiosMetal.bundle` (the executable, Info.plist).

`tests/`: from the same commit, `components/metal/tools/air/{buffer_compare,rast_tri,rast_frag}.ll` and `mkmetallib.py`
(MIT), and `userland/userland/src/metal_compute_test.m` as `rodin_metal_test.m` (APSL): the compute kernel through
Metal.framework, the program the device is shown to (boot-arg metal_procs=rodin_metal_test). On the phone with boot-arg
rodinmetaltest=1 the renderer loader runs metal_compute_test, metal_render_test and rodin_metal_test one after the other;
each prints "mali-metal: ok=1" or "ok=0" with the step that failed.
