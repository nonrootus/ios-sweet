# Copyright © 2026 HakiOS contributors
# SPDX-License-Identifier: MIT

# libhakios-air on panfrost (air_panfrost.c): the compute slice of air_metal.h over Gallium's
# panfrost, and metal_compute_test. This directory is copied to
# src/gallium/drivers/panfrost/hakios-air by tools/mk-mesa-panfrost.sh, and
# tools/mesa-panfrost/air-panfrost.patch is the one line of panfrost's meson that reaches it.
# The AIR frontend it links is src/compiler/air (air-frontend.patch), and its header is there.
#
# Built only for darwin: the Metal driver dlopens /hakios/lib/libhakios-air.dylib by that install name.

if host_machine.system() == 'darwin'
  hakios_air_frontend_inc = include_directories('../../../../compiler/air')

  libhakios_air_pan = shared_library(
    'hakios-air',
    files('air_panfrost.c'),
    include_directories : [panfrost_includes, hakios_air_frontend_inc],
    c_args : [compile_args_panfrost],
    dependencies : [dep_m, idep_air, idep_nir, idep_mesautil, driver_panfrost, panfrost_deps,
                    idep_xmlconfig, dep_libdrm],
    link_with : [libgallium],
    # rodin: the renderer RAM disk; rodin-drm (in libpankmod) calls IOKit
    link_args : ['-Wl,-install_name,/sweet/lib/libhakios-air.dylib', '-framework', 'IOKit', '-framework', 'CoreFoundation'],
    build_by_default : false,
    install : false,
  )

  metal_compute_test = executable(
    'metal_compute_test',
    files('metal_compute_test.c'),
    include_directories : [hakios_air_frontend_inc],
    link_with : [libhakios_air_pan],
    build_by_default : false,
    install : false,
  )

  metal_render_test = executable(
    'metal_render_test',
    files('metal_render_test.c'),
    include_directories : [hakios_air_frontend_inc],
    link_with : [libhakios_air_pan],
    build_by_default : false,
    install : false,
  )
endif
