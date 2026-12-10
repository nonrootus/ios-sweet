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
