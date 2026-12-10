/*
 * metal_render_test: libhakios-air on panfrost, the render path as metal_driver.m drives it. A 64x64
 * RGBA8 target is cleared to opaque black and one triangle is drawn into it. The module is
 * two modules, each assembled to bitcode: tools/air/rast_tri.ll has rv (vertex), which reads its
 * corners from a constant buffer at buffer(0), and tools/air/rast_frag.ll has rf (fragment), which
 * writes red. The target is read back through the processor's mapping of it.
 *
 *   metal_render_test [VERTEX.bc [FRAGMENT.bc]]
 *                                     defaults: rast_tri.bc and rast_frag.bc in the working directory
 *
 * The corners are three of rv's six, in NDC: a triangle whose top point sits at the middle of the
 * top edge and whose base spans nearly the whole width, so the centre pixel is inside it and the
 * top-left pixel is not.
 *
 * The verdict is "mali-metal: render ok=1 center=... corner=..." (or ok=0 with the reason). center
 * must be red (0xff0000ff, RGBA8 read as a little-endian word) and corner must be the clear colour
 * (0xff000000).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air_metal.h"

#define RENDER_W 64
#define RENDER_H 64
#define MTL_PIXEL_RGBA8_UNORM 70   /* MTLPixelFormatRGBA8Unorm */
#define MTL_TEXTURE_2D 2           /* MTLTextureType2D */
#define MTL_USAGE_RENDER_TARGET 4  /* MTLTextureUsageRenderTarget */
#define MTL_PRIMITIVE_TRIANGLE 3   /* MTLPrimitiveTypeTriangle */
#define MTL_COLOR_WRITE_ALL 0xf    /* MTLColorWriteMaskAll */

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
   *size = p ? (size_t)n : 0;
   return p;
}

int
main(int argc, char **argv)
{
   setvbuf(stdout, NULL, _IONBF, 0);
   const char *vpath = argc > 1 ? argv[1] : "rast_tri.bc";
   const char *fpath = argc > 2 ? argv[2] : "rast_frag.bc";
   char why[512] = "";

   size_t vsize = 0, fsize = 0;
   void *vbc = read_file(vpath, &vsize);
   void *fbc = read_file(fpath, &fsize);
   if (!vbc || !fbc) {
      printf("mali-metal: render ok=0 cannot read %s\n", !vbc ? vpath : fpath);
      return 1;
   }

   struct rwa_device *device = rwa_device_open(why, sizeof why);
   if (!device) {
      printf("mali-metal: render ok=0 device: %s\n", why);
      return 1;
   }
   printf("mali-metal: device %s\n", rwa_device_name(device));

   /* rv's [[buffer(0)]] is six float4 corners (96 bytes, as its metadata says); the triangle uses
    * the first three */
   static const float corners[6][4] = {
      { -0.9f, -0.9f, 0.0f, 1.0f },
      {  0.9f, -0.9f, 0.0f, 1.0f },
      {  0.0f,  0.9f, 0.0f, 1.0f },
      {  0.0f,  0.0f, 0.0f, 1.0f },
      {  0.0f,  0.0f, 0.0f, 1.0f },
      {  0.0f,  0.0f, 0.0f, 1.0f },
   };
   struct rwa_buffer *cbuf = rwa_buffer_create(device, sizeof corners, why, sizeof why);
   if (!cbuf) {
      printf("mali-metal: render ok=0 buffer: %s\n", why);
      return 1;
   }
   memcpy(rwa_buffer_map(cbuf), corners, sizeof corners);

   struct rwa_texture_shape shape = {
      .pixel_format = MTL_PIXEL_RGBA8_UNORM,
      .type = MTL_TEXTURE_2D,
      .width = RENDER_W, .height = RENDER_H, .depth = 1,
      .array_length = 1, .mip_levels = 1, .sample_count = 1,
      .usage = MTL_USAGE_RENDER_TARGET,
   };
   struct rwa_texture *target = rwa_texture_create(device, &shape, why, sizeof why);
   if (!target) {
      printf("mali-metal: render ok=0 target: %s\n", why);
      return 1;
   }

   struct rwa_render_shape rs = { 0 };
   rs.color_format[0] = MTL_PIXEL_RGBA8_UNORM;
   rs.color_count = 1;
   rs.color_blend[0].write_mask = MTL_COLOR_WRITE_ALL;
   rs.color_blend_count = 1;

   struct rwa_render_info info = { 0 };
   struct rwa_render *render = rwa_render_create(device, vbc, vsize, "rv", fbc, fsize, "rf", &rs,
                                                 &info, why, sizeof why);
   if (!render) {
      printf("mali-metal: render ok=0 pipeline: %s\n", why);
      return 1;
   }

   struct rwa_texture *colors[1] = { target };
   struct rwa_buffer *vbufs[1] = { cbuf };
   static const float clear[1][4] = { { 0.0f, 0.0f, 0.0f, 1.0f } };
   struct rwa_bindings vertex = { .buffers = vbufs, .buffer_count = 1 };
   struct rwa_draw draw = { 0 };
   draw.color = colors;
   draw.color_count = 1;
   draw.clear_colors = clear;
   draw.clear_mask = 1;
   draw.vertex = vertex;
   draw.primitive = MTL_PRIMITIVE_TRIANGLE;
   draw.vertex_start = 0;
   draw.vertex_count = 3;
   draw.instance_count = 1;

   int rc = rwa_render_draw(render, &draw, why, sizeof why);
   if (rc != 0) {
      printf("mali-metal: render ok=0 draw: %s\n", why);
      return 1;
   }

   static uint32_t px[RENDER_W * RENDER_H];
   const unsigned origin[3] = { 0, 0, 0 };
   const unsigned size[3] = { RENDER_W, RENDER_H, 1 };
   rc = rwa_texture_read(target, 0, 0, origin, size, px, RENDER_W * 4, why, sizeof why);
   if (rc != 0) {
      printf("mali-metal: render ok=0 readback: %s\n", why);
      return 1;
   }
   uint32_t center = px[(RENDER_H / 2) * RENDER_W + RENDER_W / 2];
   uint32_t corner = px[0];
   int ok = center == 0xff0000ffu && corner == 0xff000000u;
   printf("mali-metal: render ok=%d center=%08x corner=%08x\n", ok, center, corner);

   rwa_render_destroy(render);
   rwa_texture_destroy(target);
   rwa_buffer_destroy(cbuf);
   rwa_device_close(device);
   free(vbc);
   free(fbc);
   return ok ? 0 : 1;
}
