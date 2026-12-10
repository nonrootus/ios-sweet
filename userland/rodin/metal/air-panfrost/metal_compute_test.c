/*
 * metal_compute_test: libhakios-air on panfrost, driven the way metal_driver.m drives it. A compute
 * kernel (tools/air/buffer_compare.ll, assembled to bitcode) writes two words into a buffer it is
 * given, and the result is read back through the processor's mapping of that buffer.
 *
 *   metal_compute_test [MODULE.bc]     default: buffer_compare.bc in the working directory
 *
 * buffer_compare takes dst (read_write) and src (read) and writes dst[0] = (dst == src ? 1 : 2) and
 * dst[1] = (dst + 1 == src ? 3 : 4). With src a separate allocation both are 2 and 4 regardless of
 * the addresses, so the verdict is ok=1 exactly when dst[0] == 2 and dst[1] == 4.
 *
 * The verdict line is "mali-metal: ok=1 ..." (or ok=0 with the reason), as hakios_pan_test prints.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air_metal.h"

static void *
read_file(const char *path, size_t *size)
{
   FILE *f = fopen(path, "rb");
   if (!f)
      return NULL;
   fseek(f, 0, SEEK_END);
   long n = ftell(f);
   fseek(f, 0, SEEK_SET);
   void *p = n > 0 ? malloc((size_t)n) : NULL;
   if (p && fread(p, 1, (size_t)n, f) != (size_t)n) {
      free(p);
      p = NULL;
   }
   fclose(f);
   *size = n > 0 ? (size_t)n : 0;
   return p;
}

int
main(int argc, char **argv)
{
   setvbuf(stdout, NULL, _IONBF, 0);
   const char *path = argc > 1 ? argv[1] : "buffer_compare.bc";
   char why[512] = "";

   size_t bc_size = 0;
   void *bc = read_file(path, &bc_size);
   if (!bc) {
      printf("mali-metal: ok=0 cannot read %s\n", path);
      return 1;
   }

   struct rwa_device *device = rwa_device_open(why, sizeof why);
   if (!device) {
      printf("mali-metal: ok=0 device: %s\n", why);
      return 1;
   }
   printf("mali-metal: device %s\n", rwa_device_name(device));

   struct rwa_compute_info info = { 0 };
   struct rwa_compute *compute = rwa_compute_create(device, bc, bc_size, "bc", &info, why, sizeof why);
   if (!compute) {
      printf("mali-metal: ok=0 compile: %s\n", why);
      rwa_device_close(device);
      return 1;
   }
   printf("mali-metal: compiled, buffers=%u textures=%u samplers=%u max_threads=%u width=%u\n",
          info.buffers, info.textures, info.samplers, info.max_threads_per_group,
          info.thread_execution_width);

   struct rwa_buffer *dst = rwa_buffer_create(device, 64, why, sizeof why);
   struct rwa_buffer *src = rwa_buffer_create(device, 64, why, sizeof why);
   if (!dst || !src) {
      printf("mali-metal: ok=0 buffer: %s\n", why);
      return 1;
   }
   uint32_t *d = rwa_buffer_map(dst);
   memset(d, 0, 64);
   memset(rwa_buffer_map(src), 0, 64);

   struct rwa_buffer *bufs[2] = { dst, src };
   struct rwa_bindings bindings = { .buffers = bufs, .buffer_count = 2 };
   unsigned groups[3] = { 1, 1, 1 }, group_size[3] = { 1, 1, 1 };
   int rc = rwa_dispatch(compute, &bindings, groups, group_size, why, sizeof why);
   if (rc != 0) {
      printf("mali-metal: ok=0 dispatch: %s\n", why);
      return 1;
   }
   int ok = d[0] == 2 && d[1] == 4;
   printf("mali-metal: ok=%d dst=%u,%u expected 2,4\n", ok, d[0], d[1]);

   rwa_buffer_destroy(src);
   rwa_buffer_destroy(dst);
   rwa_compute_destroy(compute);
   rwa_device_close(device);
   free(bc);
   return ok ? 0 : 1;
}
