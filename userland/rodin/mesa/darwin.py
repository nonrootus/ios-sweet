"""Mesa 26.2.8 (+ mesa-26.2.8-osmesa.patch) for iOS on rodin: panfrost on the panthor kmod over RodinMaliGPU.
Run inside the Mesa tree; tools/build-rodin-mesa.sh does, then copies userland/rodin/rodin-drm to src/rodin-drm.
  - no DRM here: libdrm is src/rodin-drm (xf86drm.h, rodin_drm.c, built into panfrost's kmod library)
  - BO and LATEST_FLUSH_ID mappings through rodin_drm_mmap / rodin_drm_munmap (no mmap() on a device)
  - OSMesa makes a panfrost screen on RodinMaliGPU when it is there (OSMESA_SOFTWARE=1: softpipe)
  - u_endian.h: the iOS SDK has no <endian.h> of glibc's shape (as the HakiOS project's darwin-sdk.patch)
  - panthor only: the JM kmod (panfrost_kmod.c: eventfd, timerfd) is left out
  - fences without sync files: a sync object of their own, the context's fence transferred into it
"""


def edit(path, old, new, count=1):
    s = open(path).read()
    assert s.count(old) == count, (path, old[:70], s.count(old))
    open(path, 'w').write(s.replace(old, new))


edit('meson.build', '''else
  # We should prevent libdrm from being available when the target doesn't have it to avoid transitive
  # dependencies (such as vk-runtime) linking to it
  dep_libdrm = null_dep
endif''', '''elif host_machine.system() == 'darwin' and with_gallium_panfrost
  # Darwin (rodin): no DRM; panfrost's requests go to RodinMaliGPU through a stand-in for libdrm
  # (src/rodin-drm: xf86drm.h, and rodin_drm.c built into panfrost's kmod library)
  dep_libdrm = declare_dependency(include_directories : include_directories('src/rodin-drm'))
else
  # We should prevent libdrm from being available when the target doesn't have it to avoid transitive
  # dependencies (such as vk-runtime) linking to it
  dep_libdrm = null_dep
endif''')

edit('src/panfrost/lib/kmod/meson.build', '''  'pan_kmod.c',
  'panfrost_kmod.c',
  'panthor_kmod.c',
)
''', '''  'pan_kmod.c',
  'panthor_kmod.c',
)
if host_machine.system() == 'darwin'
  # rodin: panthor only (the JM kmod, panfrost_kmod.c, needs eventfd and timerfd); libdrm is the stand-in
  libpankmod_lib_files += files('../../../rodin-drm/rodin_drm.c')
else
  libpankmod_lib_files += files('panfrost_kmod.c')
endif
''')
edit('src/panfrost/lib/kmod/pan_kmod.c', '''extern const struct pan_kmod_ops panfrost_kmod_ops;
''', '''#if !defined(__APPLE__)
extern const struct pan_kmod_ops panfrost_kmod_ops;
#endif
''')
edit('src/panfrost/lib/kmod/pan_kmod.c', '''} drivers[] = {
   {
      "panfrost",
      &panfrost_kmod_ops,
   },
''', '''} drivers[] = {
#if !defined(__APPLE__)
   {
      "panfrost",
      &panfrost_kmod_ops,
   },
#endif
''')

edit('src/panfrost/lib/kmod/pan_kmod.h', '''#include "util/os_mman.h"
''', '''#include "util/os_mman.h"
#ifdef __APPLE__
#include <xf86drm.h>    /* rodin_drm_mmap / rodin_drm_munmap */
#endif
''')
edit('src/panfrost/lib/kmod/pan_kmod.h', '''   host_addr =
      os_mmap(host_addr, bo->size, prot, flags, bo->dev->fd, mmap_offset);''', '''#ifdef __APPLE__
   host_addr =
      rodin_drm_mmap(host_addr, bo->size, prot, flags, bo->dev->fd, mmap_offset);
#else
   host_addr =
      os_mmap(host_addr, bo->size, prot, flags, bo->dev->fd, mmap_offset);
#endif''')

edit('src/panfrost/lib/kmod/panthor_kmod.c', '''   panthor_dev->flush_id = os_mmap(0, getpagesize(), PROT_READ, MAP_SHARED, fd,
                                   DRM_PANTHOR_USER_FLUSH_ID_MMIO_OFFSET);''', '''#ifdef __APPLE__
   panthor_dev->flush_id = rodin_drm_mmap(0, getpagesize(), PROT_READ, MAP_SHARED, fd,
                                          DRM_PANTHOR_USER_FLUSH_ID_MMIO_OFFSET);
#else
   panthor_dev->flush_id = os_mmap(0, getpagesize(), PROT_READ, MAP_SHARED, fd,
                                   DRM_PANTHOR_USER_FLUSH_ID_MMIO_OFFSET);
#endif''')
edit('src/panfrost/lib/kmod/panthor_kmod.c', '''   os_munmap(panthor_dev->flush_id, getpagesize());''', '''#ifdef __APPLE__
   rodin_drm_munmap(panthor_dev->flush_id, getpagesize());
#else
   os_munmap(panthor_dev->flush_id, getpagesize());
#endif''')

edit('src/gallium/drivers/panfrost/pan_bo.c', '''   if (os_munmap((void *)(uintptr_t)bo->ptr.cpu, panfrost_bo_size(bo))) {''', '''#ifdef __APPLE__
   if (rodin_drm_munmap((void *)(uintptr_t)bo->ptr.cpu, panfrost_bo_size(bo))) {
#else
   if (os_munmap((void *)(uintptr_t)bo->ptr.cpu, panfrost_bo_size(bo))) {
#endif''')

edit('src/util/u_endian.h', '#ifdef HAVE_ENDIAN_H\n', '#if defined(HAVE_ENDIAN_H) && !defined(__APPLE__)\n')

# OSMesa: a panfrost screen on RodinMaliGPU first
edit('src/gallium/targets/osmesa/osmesa_target.c', '''#include "sw/null/null_sw_winsys.h"
''', '''#include "sw/null/null_sw_winsys.h"

#if defined(GALLIUM_PANFROST) && defined(__APPLE__)
#include "panfrost/drm/panfrost_drm_public.h"
#include "util/driconf.h"
#include "util/u_debug.h"
#include "util/xmlconfig.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <xf86drm.h>

static const driOptionDescription panfrost_options[] = {
#include "panfrost/driinfo_panfrost.h"
};

/* The Mali, where the kernel serves it (RodinMaliGPU); NULL: none, and softpipe draws as before. */
static struct pipe_screen *
osmesa_create_gpu_screen(void)
{
   static driOptionCache info, cache;
   static struct pipe_screen_config config;

   if (debug_get_bool_option("OSMESA_SOFTWARE", false))
      return NULL;
   int fd = drmOpenWithType("panthor", NULL, DRM_NODE_RENDER);
   if (fd < 0) {
      fprintf(stderr, "RODIN OSMESA: no GPU (%s): softpipe\\n", strerror(errno));
      return NULL;
   }
   /* as pipe_loader does: the option table, then the cache from it (defaults; no XML here) */
   driParseOptionInfo(&info, panfrost_options, ARRAY_SIZE(panfrost_options));
   driParseConfigFiles(&cache, &info, &(driConfigFileParseParams){ .driverName = "panfrost" });
   config.options = &cache;
   config.options_info = &info;
   struct pipe_screen *screen = panfrost_drm_screen_create(fd, &config);
   fprintf(stderr, "RODIN OSMESA: panfrost screen on fd %d: %s\\n", fd, screen ? "made" : "failed: softpipe");
   return screen ? debug_screen_wrap(screen) : NULL;
}
#endif
''')
edit('src/gallium/targets/osmesa/osmesa_target.c', '''   struct sw_winsys *winsys;
   struct pipe_screen *screen;
''', '''   struct sw_winsys *winsys;
   struct pipe_screen *screen;

#if defined(GALLIUM_PANFROST) && defined(__APPLE__)
   screen = osmesa_create_gpu_screen();
   if (screen)
      return screen;
#endif
''')
edit('src/gallium/targets/osmesa/meson.build', '''    dep_ws2_32, dep_thread, dep_clock, dep_unwind, driver_swrast, idep_mesautil,''',
     '''    dep_ws2_32, dep_thread, dep_clock, dep_unwind, driver_swrast, idep_mesautil, driver_panfrost, idep_xmlconfig,''')
edit('src/gallium/targets/osmesa/meson.build', '''osmesa_link_args = []
''', '''osmesa_link_args = []
if host_machine.system() == 'darwin'
  # ld64 has no --gc-sections (Mesa's ld_args_gc_sections stays empty here): dead-strip instead
  osmesa_link_args += ['-framework', 'IOKit', '-framework', 'CoreFoundation', '-Wl,-dead_strip']
endif
''')

# panfrost's fences: no sync files here (xnu41: "export failed", then glFinish never came back). A fence
# is a sync object of its own, the context's fence transferred into it (RodinMaliGPU's transfers carry
# fences, kernel patch 0332).
edit('src/gallium/drivers/panfrost/pan_fence.c', '''   struct panfrost_device *dev = pan_device(ctx->base.screen);
   int fd = -1, ret;

   /* Snapshot the last rendering out fence.''', '''   struct panfrost_device *dev = pan_device(ctx->base.screen);
#ifdef __APPLE__
   struct pipe_fence_handle *af = calloc(1, sizeof(*af));
   if (!af)
      return NULL;
   if (drmSyncobjCreate(panfrost_device_fd(dev), 0, &af->syncobj)) {
      free(af);
      return NULL;
   }
   if (drmSyncobjTransfer(panfrost_device_fd(dev), af->syncobj, 0, ctx->syncobj, 0, 0)) {
      mesa_loge("fence transfer failed\\n");
      drmSyncobjDestroy(panfrost_device_fd(dev), af->syncobj);
      free(af);
      return NULL;
   }
   pipe_reference_init(&af->reference, 1);
   return af;
#endif
   int fd = -1, ret;

   /* Snapshot the last rendering out fence.''')
print('darwin ok')
