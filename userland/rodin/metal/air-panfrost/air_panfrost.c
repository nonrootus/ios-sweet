/*
 * libhakios-air on panfrost: the compute slice of tools/mesa/air/air_metal.h, over Gallium's
 * panfrost on the phone's Mali (through the HakiosMali service: darwin-drm-mali).
 *
 * This is the same contract as air_metal.c, implemented for the Mali. The frontend is the same
 * (air_to_nir, src/compiler/air); what changes is the backend: a pipe_screen from
 * panfrost_create_screen, a compute state made from the translated NIR, buffers bound as SSBOs
 * (`device`) and UBOs (`constant`) at the index the shader declares, textures as sampler views and
 * writable textures as image views, samplers as sampler states (an inline sampler is made once, at
 * compile time, from its word), and launch_grid. Every other
 * rwa_* function is a stub that fails with a sentence and says once that it is not implemented.
 *
 * Not in this slice, and refused by name at compile time (rwa_compute_create): argument buffers,
 * constant tables (air_shader_info.constant_data), threadgroup buffers past
 * index 0, and linked functions (their registration is logged and ignored). Function constants are
 * specialized as in air_metal.c: the registered values are folded by the translator.
 *
 * The NIR chain for a compute stage is the generic part of air_metal.c's finalize_for_gallium
 * (system values, compute system values, kernel input folding); the softpipe and llvmpipe branches
 * and the fragment-only passes are not needed here.
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air_metal.h"

#include "nir.h"
#include "nir_builder.h"
#include "nir_air.h"
#include "compiler/glsl_types.h"
#include "util/macros.h"
#include "util/ralloc.h"
#include "util/simple_mtx.h"

#include "pan_public.h"
#include "pan_resource.h"          /* rodin: the working copies of surfaces */
#include "pipe/p_context.h"
#include "pipe/p_defines.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "util/driconf.h"
#include "util/u_framebuffer.h"
#include "util/u_inlines.h"
#include "util/xmlconfig.h"
#include "xf86drm.h"            /* rodin: rodin-drm's stand-in for libdrm (RodinMaliGPU) */
#include "frontend/winsys_handle.h"
#include "util/format/u_format.h"
#include "util/u_sampler.h"
#include "util/u_gen_mipmap.h"
#include "util/os_time.h"
#include "util/blob.h"
#include "compiler/nir/nir_serialize.h"
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/sysctl.h>

/* ---- the objects ---------------------------------------------------------------------------- */

#define RWA_RAST_CACHE_SIZE 32

struct rwa_rast_entry {
   struct pipe_rasterizer_state key;
   void *cso;
};

/* One stage's resources as the draw binds them: the buffers, the constant buffers, the views,
 * the images and the samplers, at the indices the function declares. */
struct stage_bind {
   struct pipe_resource *realigned[PIPE_MAX_CONSTANT_BUFFERS]; /* UBO copies made for a Metal offset off the GPU's alignment */
   struct pipe_shader_buffer sb[PIPE_MAX_SHADER_BUFFERS];
   unsigned num_sb, writable;
   struct pipe_constant_buffer cb[PIPE_MAX_CONSTANT_BUFFERS];
   unsigned num_cb;
   struct pipe_sampler_view *views[PIPE_MAX_SHADER_SAMPLER_VIEWS];
   unsigned num_views;
   struct pipe_image_view images[PIPE_MAX_SHADER_IMAGES];
   unsigned num_images;
   void *samplers[PIPE_MAX_SAMPLERS];
   unsigned num_samplers;
};

struct rwa_stage_cache {
   bool valid;
   struct pipe_shader_buffer sb[PIPE_MAX_SHADER_BUFFERS];
   unsigned num_sb;
   uint32_t sb_writable;
   struct pipe_constant_buffer cb[PIPE_MAX_CONSTANT_BUFFERS];
   unsigned num_cb;
   struct pipe_sampler_view *views[PIPE_MAX_SHADER_SAMPLER_VIEWS];
   unsigned num_views;
   struct pipe_image_view images[PIPE_MAX_SHADER_IMAGES];
   unsigned num_images;
   void *samplers[PIPE_MAX_SAMPLERS];
   unsigned num_samplers;
};

struct rwa_device {
   struct pipe_screen *screen;
   struct pipe_context *pipe;
   const nir_shader_compiler_options *nir_options;
   unsigned max_threads_per_group;
   unsigned thread_execution_width;
   unsigned ubo_offset_align;
   unsigned ssbo_offset_align;
   /* the framebuffer the pipe has bound, kept between the draws of one pass. Gallium's panfrost starts a
    * new tile batch on every set_framebuffer_state, even an identical one, so a draw that unbinds at its
    * end ends the batch and the next draw's attachments are read back from memory before the pending
    * batch has written them: a framebuffer fetch of an attachment the previous draw wrote reads zero. */
   struct pipe_framebuffer_state fb_bound;
   /* rodin: cached rasterizer CSOs and last-bound graphics CSO/state to avoid per-draw allocs/rebinds */
   struct rwa_rast_entry rast_cache[RWA_RAST_CACHE_SIZE];
   unsigned rast_count;
   void *bound_rast, *bound_blend, *bound_dsa, *bound_velem, *bound_vs, *bound_fs;
   bool vp_valid, sc_valid, sr_valid, vb_valid;
   struct pipe_viewport_state bound_vp;
   struct pipe_scissor_state bound_sc;
   struct pipe_stencil_ref bound_sr;
   struct pipe_vertex_buffer bound_vbs[PIPE_MAX_ATTRIBS];
   unsigned bound_nvb;
   struct rwa_stage_cache stage_cache[2];
   struct stage_bind scratch_bind[2];
   uint32_t dirty_user_ubos[2];
   unsigned sysval_draw[AIR_SYSVAL_BYTES / 4];
};

/* rwa_draw_wait: whether a draw or compute dispatch waits for the GPU before returning (the default) */
static bool draws_wait = true;

static void
rwa_reset_bound_state(struct rwa_device *device)
{
   if (!device)
      return;
   device->bound_rast = NULL;
   device->bound_blend = NULL;
   device->bound_dsa = NULL;
   device->bound_velem = NULL;
   device->bound_vs = NULL;
   device->bound_fs = NULL;
   device->vp_valid = false;
   device->sc_valid = false;
   device->sr_valid = false;
   device->vb_valid = false;
   device->stage_cache[0].valid = false;
   device->stage_cache[1].valid = false;
}

static void
rwa_flush_user_ubos(struct rwa_device *device)
{
   if (!device || !device->pipe)
      return;
   struct pipe_context *pipe = device->pipe;
   static const mesa_shader_stage stages[2] = { MESA_SHADER_VERTEX, MESA_SHADER_FRAGMENT };
   for (unsigned s = 0; s < 2; s++) {
      uint32_t mask = device->dirty_user_ubos[s];
      if (!mask)
         continue;
      struct rwa_stage_cache *c = &device->stage_cache[s];
      while (mask) {
         unsigned i = (unsigned)__builtin_ctz(mask);
         mask &= mask - 1;
         pipe->set_constant_buffer(pipe, stages[s], i, NULL);
         if (i < PIPE_MAX_CONSTANT_BUFFERS)
            memset(&c->cb[i], 0, sizeof(c->cb[i]));
      }
      while (c->num_cb > 0 && !c->cb[c->num_cb - 1].buffer && !c->cb[c->num_cb - 1].user_buffer)
         c->num_cb--;
      device->dirty_user_ubos[s] = 0;
   }
}

static void
rwa_unbind_graphics_resources(struct rwa_device *device)
{
   if (!device || !device->pipe)
      return;
   rwa_flush_user_ubos(device);
   struct pipe_context *pipe = device->pipe;
   static const mesa_shader_stage stages[2] = { MESA_SHADER_VERTEX, MESA_SHADER_FRAGMENT };
   for (unsigned s = 0; s < 2; s++) {
      struct rwa_stage_cache *c = &device->stage_cache[s];
      if (c->num_sb) {
         pipe->set_shader_buffers(pipe, stages[s], 0, c->num_sb, NULL, 0);
         memset(c->sb, 0, c->num_sb * sizeof(c->sb[0]));
         c->num_sb = 0;
         c->sb_writable = 0;
      }
      if (c->num_cb) {
         for (unsigned i = 0; i < c->num_cb; i++)
            if (c->cb[i].buffer || c->cb[i].user_buffer)
               pipe->set_constant_buffer(pipe, stages[s], i, NULL);
         memset(c->cb, 0, c->num_cb * sizeof(c->cb[0]));
         c->num_cb = 0;
      }
      if (c->num_views) {
         pipe->set_sampler_views(pipe, stages[s], 0, 0, c->num_views, NULL);
         memset(c->views, 0, c->num_views * sizeof(c->views[0]));
         c->num_views = 0;
      }
      if (c->num_images) {
         pipe->set_shader_images(pipe, stages[s], 0, 0, c->num_images, NULL);
         memset(c->images, 0, c->num_images * sizeof(c->images[0]));
         c->num_images = 0;
      }
      if (c->num_samplers) {
         pipe->bind_sampler_states(pipe, stages[s], 0, c->num_samplers, NULL);
         memset(c->samplers, 0, c->num_samplers * sizeof(c->samplers[0]));
         c->num_samplers = 0;
      }
      c->valid = false;
      device->dirty_user_ubos[s] = 0;
   }
   if (device->bound_nvb) {
      pipe->set_vertex_buffers(pipe, 0, NULL);
      memset(device->bound_vbs, 0, device->bound_nvb * sizeof(device->bound_vbs[0]));
      device->bound_nvb = 0;
   }
   rwa_reset_bound_state(device);
}

static void
rwa_scrub_buffer(struct rwa_device *device, struct pipe_resource *res,
                 const void *map, size_t size)
{
   if (!device || !device->pipe || (!res && !map))
      return;
   struct pipe_context *pipe = device->pipe;
   static const mesa_shader_stage stages[2] = { MESA_SHADER_VERTEX, MESA_SHADER_FRAGMENT };
   const uint8_t *lo = (const uint8_t *)map;
   const uint8_t *hi = map ? lo + size : NULL;
   for (unsigned s = 0; s < 2; s++) {
      struct rwa_stage_cache *c = &device->stage_cache[s];
      for (unsigned i = 0; i < c->num_sb; i++) {
         if (res && c->sb[i].buffer == res) {
            pipe->set_shader_buffers(pipe, stages[s], i, 1, NULL, 0);
            memset(&c->sb[i], 0, sizeof(c->sb[i]));
            c->sb_writable &= ~(1u << i);
         }
      }
      while (c->num_sb > 0 && !c->sb[c->num_sb - 1].buffer)
         c->num_sb--;

      unsigned max_cb = c->num_cb;
      if (device->dirty_user_ubos[s])
         max_cb = MAX2(max_cb, 32u - (unsigned)__builtin_clz(device->dirty_user_ubos[s]));
      for (unsigned i = 0; i < max_cb && i < PIPE_MAX_CONSTANT_BUFFERS; i++) {
         const uint8_t *ub = (const uint8_t *)c->cb[i].user_buffer;
         bool hit_res = res && c->cb[i].buffer == res;
         bool hit_usr = ub && lo && ub >= lo && ub < hi;
         if (hit_res || hit_usr) {
            pipe->set_constant_buffer(pipe, stages[s], i, NULL);
            memset(&c->cb[i], 0, sizeof(c->cb[i]));
            device->dirty_user_ubos[s] &= ~(1u << i);
         }
      }
      while (c->num_cb > 0 && !c->cb[c->num_cb - 1].buffer && !c->cb[c->num_cb - 1].user_buffer)
         c->num_cb--;
   }
   if (res && device->bound_nvb) {
      bool vb_hit = false;
      for (unsigned k = 0; k < device->bound_nvb; k++) {
         if (device->bound_vbs[k].buffer.resource == res) {
            memset(&device->bound_vbs[k], 0, sizeof(device->bound_vbs[k]));
            vb_hit = true;
         }
      }
      if (vb_hit) {
         while (device->bound_nvb > 0 && !device->bound_vbs[device->bound_nvb - 1].buffer.resource)
            device->bound_nvb--;
         pipe->set_vertex_buffers(pipe, device->bound_nvb,
                                  device->bound_nvb ? device->bound_vbs : NULL);
      }
   }
}

static void
rwa_scrub_sampler_view(struct rwa_device *device, struct pipe_sampler_view *view)
{
   if (!device || !device->pipe || !view)
      return;
   struct pipe_context *pipe = device->pipe;
   static const mesa_shader_stage stages[2] = { MESA_SHADER_VERTEX, MESA_SHADER_FRAGMENT };
   for (unsigned s = 0; s < 2; s++) {
      struct rwa_stage_cache *c = &device->stage_cache[s];
      for (unsigned i = 0; i < c->num_views; i++) {
         if (c->views[i] == view) {
            pipe->set_sampler_views(pipe, stages[s], i, 0, 1, NULL);
            c->views[i] = NULL;
         }
      }
      while (c->num_views > 0 && !c->views[c->num_views - 1])
         c->num_views--;
   }
}

static void
rwa_scrub_texture(struct rwa_device *device, struct pipe_sampler_view *view,
                  struct pipe_resource *res)
{
   if (!device || !device->pipe)
      return;
   struct pipe_context *pipe = device->pipe;
   static const mesa_shader_stage stages[2] = { MESA_SHADER_VERTEX, MESA_SHADER_FRAGMENT };
   rwa_scrub_sampler_view(device, view);
   if (!res)
      return;
   for (unsigned s = 0; s < 2; s++) {
      struct rwa_stage_cache *c = &device->stage_cache[s];
      for (unsigned i = 0; i < c->num_images; i++) {
         if (c->images[i].resource == res) {
            pipe->set_shader_images(pipe, stages[s], i, 0, 1, NULL);
            memset(&c->images[i], 0, sizeof(c->images[i]));
         }
      }
      while (c->num_images > 0 && !c->images[c->num_images - 1].resource)
         c->num_images--;
   }
   bool in_fb = device->fb_bound.zsbuf.texture == res;
   for (unsigned i = 0; i < device->fb_bound.nr_cbufs && i < PIPE_MAX_COLOR_BUFS && !in_fb; i++)
      if (device->fb_bound.cbufs[i].texture == res)
         in_fb = true;
   if (in_fb) {
      struct pipe_framebuffer_state empty = { 0 };
      util_copy_framebuffer_state(&device->fb_bound, NULL);
      pipe->set_framebuffer_state(pipe, &empty);
   }
}

static void
rwa_scrub_sampler_cso(struct rwa_device *device, void *cso1, void *cso2)
{
   if (!device || !device->pipe || (!cso1 && !cso2))
      return;
   struct pipe_context *pipe = device->pipe;
   static const mesa_shader_stage stages[2] = { MESA_SHADER_VERTEX, MESA_SHADER_FRAGMENT };
   for (unsigned s = 0; s < 2; s++) {
      struct rwa_stage_cache *c = &device->stage_cache[s];
      for (unsigned i = 0; i < c->num_samplers; i++) {
         if (c->samplers[i] && (c->samplers[i] == cso1 || c->samplers[i] == cso2)) {
            pipe->bind_sampler_states(pipe, stages[s], i, 1, NULL);
            c->samplers[i] = NULL;
         }
      }
      while (c->num_samplers > 0 && !c->samplers[c->num_samplers - 1])
         c->num_samplers--;
   }
}

static void *
rwa_get_rasterizer(struct rwa_device *device, const struct pipe_rasterizer_state *rst)
{
   for (unsigned i = 0; i < device->rast_count; i++) {
      if (memcmp(&device->rast_cache[i].key, rst, sizeof(*rst)) == 0)
         return device->rast_cache[i].cso;
   }
   void *cso = device->pipe->create_rasterizer_state(device->pipe, rst);
   if (!cso)
      return NULL;
   if (device->rast_count < RWA_RAST_CACHE_SIZE) {
      device->rast_cache[device->rast_count].key = *rst;
      device->rast_cache[device->rast_count].cso = cso;
      device->rast_count++;
      return cso;
   }
   /* evict slot 0 if full */
   if (device->bound_rast == device->rast_cache[0].cso) {
      device->pipe->bind_rasterizer_state(device->pipe, NULL);
      device->bound_rast = NULL;
   }
   device->pipe->delete_rasterizer_state(device->pipe, device->rast_cache[0].cso);
   device->rast_cache[0].key = *rst;
   device->rast_cache[0].cso = cso;
   return cso;
}

/* ---- rodin: the translation cache ---------------------------------------------------------------------------------
 * A fragment function's NIR and air_shader_info, as air_to_nir made them, kept on disk by the SHA-1 of the bitcode
 * (already specialised: the function constants are in it) and the entry point. The build's date and time are in the
 * key, so a library built later does not read what an earlier one wrote. */
#define RODIN_AIR_CACHE "/private/var/tmp/rodin-mesa/air"
static void registered_constants_fold(const void *bitcode, uint64_t *h1, uint64_t *h2);

static void
air_cache_path(char stage_tag, const void *bitcode, size_t size, const char *entry,
               const void *extra, size_t extra_size, char path[256])
{
   /* two 64-bit FNV-1a hashes of different seeds over the build stamp, stage tag, the bitcode, the entry
    * point, optional stage-in layout, and the bitcode's length */
   static const char stamp[] = __DATE__ " " __TIME__ " air-cache 4";
   unsigned char tag = (unsigned char)stage_tag;
   uint64_t h1 = 0xcbf29ce484222325ull, h2 = 0x84222325cbf29ce4ull;
   const unsigned char *parts[5] = {
      (const unsigned char *)stamp, &tag, bitcode,
      (const unsigned char *)entry, (const unsigned char *)extra,
   };
   size_t lens[5] = {
      sizeof(stamp), 1, size,
      entry ? strlen(entry) + 1 : 0, extra ? extra_size : 0,
   };
   for (unsigned k = 0; k < 5; k++)
      for (size_t i = 0; i < lens[k]; i++) {
         h1 = (h1 ^ parts[k][i]) * 0x100000001b3ull;
         h2 = (h2 ^ parts[k][i]) * 0x100000001b3ull;
         h2 ^= h2 >> 29;
      }
   /* and the function constants' values, which are not in the bitcode but registered beside it
    * (rwa_constants_register): without them every specialisation of one module shared one entry, and xnu121
    * drew every CoreAnimation layer with the first one's shader */
   registered_constants_fold(bitcode, &h1, &h2);
   snprintf(path, 256, RODIN_AIR_CACHE "/%c-%016llx%016llx-%zx.nir", stage_tag,
            (unsigned long long)h1, (unsigned long long)h2, size);
}

static void
blob_str(struct blob *b, const char *str)
{
   uint32_t n = str ? (uint32_t)strlen(str) + 1 : 0;
   blob_write_uint32(b, n);
   if (n)
      blob_write_bytes(b, str, n);
}

static const char *
blob_read_str(struct blob_reader *r, void *mem)
{
   uint32_t n = blob_read_uint32(r);
   if (!n)
      return NULL;
   const char *src = blob_read_bytes(r, n);
   return src ? ralloc_strndup(mem, src, n - 1) : NULL;
}

static void
air_cache_store(const char *path, const nir_shader *nir, const struct air_shader_info *info)
{
   struct blob b;
   blob_init(&b);
   blob_write_uint32(&b, 0x52414336);   /* 'RAC6' */
   struct air_shader_info raw = *info;
   raw.entry_point = NULL;
   raw.resources = NULL;
   raw.varyings = NULL;
   raw.vertex_attributes = NULL;
   raw.argbuf_sets = NULL;
   raw.argbuf_values = NULL;
   raw.constant_data = NULL;
   raw.notes = NULL;
   blob_write_bytes(&b, &raw, sizeof(raw));
   blob_str(&b, info->entry_point);
   for (unsigned i = 0; i < info->num_resources; i++) {
      blob_write_bytes(&b, &info->resources[i], sizeof(info->resources[i]));
      blob_str(&b, info->resources[i].name);
      blob_str(&b, info->resources[i].type_name);
   }
   for (unsigned i = 0; i < info->num_varyings; i++) {
      blob_write_bytes(&b, &info->varyings[i], sizeof(info->varyings[i]));
      blob_str(&b, info->varyings[i].name);
   }
   for (unsigned i = 0; i < info->num_vertex_attributes; i++) {
      blob_write_bytes(&b, &info->vertex_attributes[i], sizeof(info->vertex_attributes[i]));
      blob_str(&b, info->vertex_attributes[i].name);
      blob_str(&b, info->vertex_attributes[i].type_name);
      blob_str(&b, info->vertex_attributes[i].function_constant);
   }
   for (unsigned i = 0; i < info->num_argbuf_sets; i++)
      blob_write_bytes(&b, &info->argbuf_sets[i], sizeof(info->argbuf_sets[i]));
   for (unsigned i = 0; i < info->num_argbuf_values; i++) {
      blob_write_bytes(&b, &info->argbuf_values[i], sizeof(info->argbuf_values[i]));
      blob_str(&b, info->argbuf_values[i].name);
   }
   blob_write_uint32(&b, info->constant_data ? info->constant_data_size : 0);
   if (info->constant_data && info->constant_data_size)
      blob_write_bytes(&b, info->constant_data, info->constant_data_size);
   for (unsigned i = 0; i < info->num_notes; i++)
      blob_str(&b, info->notes[i]);
   nir_serialize(&b, nir, false);
   if (b.out_of_memory) {
      blob_finish(&b);
      return;
   }
   mkdir("/private/var/tmp/rodin-mesa", 0755);
   mkdir(RODIN_AIR_CACHE, 0755);
   char tmp[280];
   snprintf(tmp, sizeof(tmp), "%s.%d", path, (int)getpid());
   int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
   if (fd >= 0) {
      bool ok = write(fd, b.data, b.size) == (ssize_t)b.size;
      close(fd);
      if (!ok || rename(tmp, path) != 0)
         unlink(tmp);
   }
   blob_finish(&b);
}

static nir_shader *
air_cache_load(const char *path, void *mem, const nir_shader_compiler_options *options,
               struct air_shader_info *info)
{
   int fd = open(path, O_RDONLY);
   if (fd < 0)
      return NULL;
   struct stat st;
   if (fstat(fd, &st) != 0 || st.st_size < 16 || st.st_size > (64 << 20)) {
      close(fd);
      return NULL;
   }
   void *data = malloc(st.st_size);
   bool ok = data && read(fd, data, st.st_size) == st.st_size;
   close(fd);
   if (!ok) {
      free(data);
      return NULL;
   }
   struct blob_reader r;
   blob_reader_init(&r, data, st.st_size);
   nir_shader *nir = NULL;
   struct air_shader_info in;
   if (blob_read_uint32(&r) != 0x52414336)
      goto out;
   blob_copy_bytes(&r, &in, sizeof(in));
   in.entry_point = blob_read_str(&r, mem);
   in.resources = NULL;
   in.varyings = NULL;
   in.vertex_attributes = NULL;
   in.argbuf_sets = NULL;
   in.argbuf_values = NULL;
   in.constant_data = NULL;
   in.notes = NULL;
   if (in.num_resources) {
      in.resources = ralloc_array(mem, struct air_resource, in.num_resources);
      for (unsigned i = 0; i < in.num_resources; i++) {
         blob_copy_bytes(&r, &in.resources[i], sizeof(in.resources[i]));
         in.resources[i].name = blob_read_str(&r, mem);
         in.resources[i].type_name = blob_read_str(&r, mem);
      }
   }
   if (in.num_varyings) {
      in.varyings = ralloc_array(mem, struct air_varying, in.num_varyings);
      for (unsigned i = 0; i < in.num_varyings; i++) {
         blob_copy_bytes(&r, &in.varyings[i], sizeof(in.varyings[i]));
         in.varyings[i].name = blob_read_str(&r, mem);
      }
   }
   if (in.num_vertex_attributes) {
      in.vertex_attributes = ralloc_array(mem, struct air_vertex_attribute, in.num_vertex_attributes);
      for (unsigned i = 0; i < in.num_vertex_attributes; i++) {
         blob_copy_bytes(&r, &in.vertex_attributes[i], sizeof(in.vertex_attributes[i]));
         in.vertex_attributes[i].name = blob_read_str(&r, mem);
         in.vertex_attributes[i].type_name = blob_read_str(&r, mem);
         in.vertex_attributes[i].function_constant = blob_read_str(&r, mem);
      }
   }
   if (in.num_argbuf_sets) {
      in.argbuf_sets = ralloc_size(mem, sizeof(*in.argbuf_sets) * in.num_argbuf_sets);
      blob_copy_bytes(&r, in.argbuf_sets, sizeof(*in.argbuf_sets) * in.num_argbuf_sets);
   }
   if (in.num_argbuf_values) {
      in.argbuf_values = ralloc_size(mem, sizeof(*in.argbuf_values) * in.num_argbuf_values);
      for (unsigned i = 0; i < in.num_argbuf_values; i++) {
         blob_copy_bytes(&r, &in.argbuf_values[i], sizeof(in.argbuf_values[i]));
         in.argbuf_values[i].name = blob_read_str(&r, mem);
      }
   }
   uint32_t cd = blob_read_uint32(&r);
   in.constant_data = NULL;
   in.constant_data_size = cd;
   if (cd) {
      void *c = ralloc_size(mem, cd);
      blob_copy_bytes(&r, c, cd);
      in.constant_data = c;
   }
   if (in.num_notes) {
      in.notes = ralloc_array(mem, const char *, in.num_notes);
      for (unsigned i = 0; i < in.num_notes; i++)
         in.notes[i] = blob_read_str(&r, mem);
   }
   if (r.overrun)
      goto out;
   nir = nir_deserialize(mem, options, &r);
   if (!nir || r.overrun) {
      nir = NULL;
      goto out;
   }
   if (!nir->constant_data && in.constant_data && in.constant_data_size) {
      nir->constant_data = ralloc_memdup(nir, in.constant_data, in.constant_data_size);
      nir->constant_data_size = in.constant_data_size;
   }
   *info = in;
out:
   free(data);
   return nir;
}

/* rodin: the bit size nir_lower_bit_size is to do an instruction in: a float operation whose result and operands are
 * all 16-bit floats, in 32 (conversions, comparisons and packing are left as they are) */
static unsigned
rodin_widen_half(const nir_instr *instr, UNUSED void *data)
{
   if (instr->type != nir_instr_type_alu)
      return 0;
   const nir_alu_instr *alu = nir_instr_as_alu(instr);
   const nir_op_info *info = &nir_op_infos[alu->op];
   if (alu->def.bit_size != 16 || nir_alu_type_get_base_type(info->output_type) != nir_type_float ||
       nir_alu_type_get_type_size(info->output_type) != 0)
      return 0;
   for (unsigned i = 0; i < info->num_inputs; i++) {
      if (nir_alu_type_get_base_type(info->input_types[i]) != nir_type_float ||
          nir_alu_type_get_type_size(info->input_types[i]) != 0 || nir_src_bit_size(alu->src[i].src) != 16)
         return 0;
   }
   return 32;
}

/* whether two framebuffer states name the same surfaces, so the pipe can keep its batch */
static bool
fb_same(const struct pipe_framebuffer_state *a, const struct pipe_framebuffer_state *b)
{
   if (a->width != b->width || a->height != b->height || a->layers != b->layers ||
       a->samples != b->samples || a->nr_cbufs != b->nr_cbufs)
      return false;
   unsigned ncb = MIN2(a->nr_cbufs, (unsigned)PIPE_MAX_COLOR_BUFS);
   for (unsigned i = 0; i < ncb; i++) {
      const struct pipe_surface *x = &a->cbufs[i], *y = &b->cbufs[i];
      if (x->texture != y->texture || x->format != y->format || x->level != y->level ||
          x->first_layer != y->first_layer || x->last_layer != y->last_layer)
         return false;
   }
   if ((a->zsbuf.texture != b->zsbuf.texture) || (a->zsbuf.texture && (a->zsbuf.level != b->zsbuf.level ||
       a->zsbuf.first_layer != b->zsbuf.first_layer || a->zsbuf.last_layer != b->zsbuf.last_layer)))
      return false;
   return true;
}

struct rwa_buffer {
   struct rwa_device *device;
   struct pipe_resource *res;
   struct pipe_transfer *xfer;
   void *map;
   size_t size;
   bool gpu_written;                /* rodin: a shader has had it to write: `map` may be behind the GPU */
};

/* The MTLPixelFormat subset this slice binds: the common colour formats and the depth ones. A
 * number outside it is refused by name (say_pixel_format). The rows are air_metal.c's
 * rwa_pixel_formats: the same numbers and the same Gallium formats. */
struct rwa_pixel_format {
   unsigned mtl;
   const char *name;
   enum pipe_format pipe;
};

static const struct rwa_pixel_format rwa_pixel_formats[] = {
   {   1, "MTLPixelFormatA8Unorm",         PIPE_FORMAT_A8_UNORM },
   {  10, "MTLPixelFormatR8Unorm",         PIPE_FORMAT_R8_UNORM },
   {  11, "MTLPixelFormatR8Unorm_sRGB",    PIPE_FORMAT_R8_SRGB },
   {  12, "MTLPixelFormatR8Snorm",         PIPE_FORMAT_R8_SNORM },
   {  13, "MTLPixelFormatR8Uint",          PIPE_FORMAT_R8_UINT },
   {  14, "MTLPixelFormatR8Sint",          PIPE_FORMAT_R8_SINT },
   {  20, "MTLPixelFormatR16Unorm",        PIPE_FORMAT_R16_UNORM },
   {  22, "MTLPixelFormatR16Snorm",        PIPE_FORMAT_R16_SNORM },
   {  23, "MTLPixelFormatR16Uint",         PIPE_FORMAT_R16_UINT },
   {  24, "MTLPixelFormatR16Sint",         PIPE_FORMAT_R16_SINT },
   {  25, "MTLPixelFormatR16Float",        PIPE_FORMAT_R16_FLOAT },
   {  30, "MTLPixelFormatRG8Unorm",        PIPE_FORMAT_R8G8_UNORM },
   {  31, "MTLPixelFormatRG8Unorm_sRGB",   PIPE_FORMAT_R8G8_SRGB },
   {  32, "MTLPixelFormatRG8Snorm",        PIPE_FORMAT_R8G8_SNORM },
   {  33, "MTLPixelFormatRG8Uint",         PIPE_FORMAT_R8G8_UINT },
   {  34, "MTLPixelFormatRG8Sint",         PIPE_FORMAT_R8G8_SINT },
   {  40, "MTLPixelFormatB5G6R5Unorm",     PIPE_FORMAT_B5G6R5_UNORM },
   {  41, "MTLPixelFormatA1BGR5Unorm",     PIPE_FORMAT_A1B5G5R5_UNORM },
   {  42, "MTLPixelFormatABGR4Unorm",      PIPE_FORMAT_A4B4G4R4_UNORM },
   {  43, "MTLPixelFormatBGR5A1Unorm",     PIPE_FORMAT_B5G5R5A1_UNORM },
   {  53, "MTLPixelFormatR32Uint",         PIPE_FORMAT_R32_UINT },
   {  54, "MTLPixelFormatR32Sint",         PIPE_FORMAT_R32_SINT },
   {  55, "MTLPixelFormatR32Float",        PIPE_FORMAT_R32_FLOAT },
   {  60, "MTLPixelFormatRG16Unorm",       PIPE_FORMAT_R16G16_UNORM },
   {  62, "MTLPixelFormatRG16Snorm",       PIPE_FORMAT_R16G16_SNORM },
   {  63, "MTLPixelFormatRG16Uint",        PIPE_FORMAT_R16G16_UINT },
   {  64, "MTLPixelFormatRG16Sint",        PIPE_FORMAT_R16G16_SINT },
   {  65, "MTLPixelFormatRG16Float",       PIPE_FORMAT_R16G16_FLOAT },
   {  70, "MTLPixelFormatRGBA8Unorm",      PIPE_FORMAT_R8G8B8A8_UNORM },
   {  71, "MTLPixelFormatRGBA8Unorm_sRGB", PIPE_FORMAT_R8G8B8A8_SRGB },
   {  72, "MTLPixelFormatRGBA8Snorm",      PIPE_FORMAT_R8G8B8A8_SNORM },
   {  73, "MTLPixelFormatRGBA8Uint",       PIPE_FORMAT_R8G8B8A8_UINT },
   {  74, "MTLPixelFormatRGBA8Sint",       PIPE_FORMAT_R8G8B8A8_SINT },
   {  80, "MTLPixelFormatBGRA8Unorm",      PIPE_FORMAT_B8G8R8A8_UNORM },
   {  81, "MTLPixelFormatBGRA8Unorm_sRGB", PIPE_FORMAT_B8G8R8A8_SRGB },
   {  90, "MTLPixelFormatRGB10A2Unorm",    PIPE_FORMAT_R10G10B10A2_UNORM },
   {  91, "MTLPixelFormatRGB10A2Uint",     PIPE_FORMAT_R10G10B10A2_UINT },
   {  92, "MTLPixelFormatRG11B10Float",    PIPE_FORMAT_R11G11B10_FLOAT },
   {  93, "MTLPixelFormatRGB9E5Float",     PIPE_FORMAT_R9G9B9E5_FLOAT },
   {  94, "MTLPixelFormatBGR10A2Unorm",    PIPE_FORMAT_B10G10R10A2_UNORM },
   { 103, "MTLPixelFormatRG32Uint",        PIPE_FORMAT_R32G32_UINT },
   { 104, "MTLPixelFormatRG32Sint",        PIPE_FORMAT_R32G32_SINT },
   { 105, "MTLPixelFormatRG32Float",       PIPE_FORMAT_R32G32_FLOAT },
   { 110, "MTLPixelFormatRGBA16Unorm",     PIPE_FORMAT_R16G16B16A16_UNORM },
   { 112, "MTLPixelFormatRGBA16Snorm",     PIPE_FORMAT_R16G16B16A16_SNORM },
   { 113, "MTLPixelFormatRGBA16Uint",      PIPE_FORMAT_R16G16B16A16_UINT },
   { 114, "MTLPixelFormatRGBA16Sint",      PIPE_FORMAT_R16G16B16A16_SINT },
   { 115, "MTLPixelFormatRGBA16Float",     PIPE_FORMAT_R16G16B16A16_FLOAT },
   { 123, "MTLPixelFormatRGBA32Uint",      PIPE_FORMAT_R32G32B32A32_UINT },
   { 124, "MTLPixelFormatRGBA32Sint",      PIPE_FORMAT_R32G32B32A32_SINT },
   { 125, "MTLPixelFormatRGBA32Float",     PIPE_FORMAT_R32G32B32A32_FLOAT },
   /* EAC and ETC2 compressed formats (MTLPixelFormat 170..183) */
   { 170, "MTLPixelFormatEAC_R11Unorm",    PIPE_FORMAT_ETC2_R11_UNORM },
   { 172, "MTLPixelFormatEAC_R11Snorm",    PIPE_FORMAT_ETC2_R11_SNORM },
   { 174, "MTLPixelFormatEAC_RG11Unorm",   PIPE_FORMAT_ETC2_RG11_UNORM },
   { 176, "MTLPixelFormatEAC_RG11Snorm",   PIPE_FORMAT_ETC2_RG11_SNORM },
   { 178, "MTLPixelFormatEAC_RGBA8",       PIPE_FORMAT_ETC2_RGBA8 },
   { 179, "MTLPixelFormatEAC_RGBA8_sRGB",  PIPE_FORMAT_ETC2_SRGBA8 },
   { 180, "MTLPixelFormatETC2_RGB8",       PIPE_FORMAT_ETC2_RGB8 },
   { 181, "MTLPixelFormatETC2_RGB8_sRGB",  PIPE_FORMAT_ETC2_SRGB8 },
   { 182, "MTLPixelFormatETC2_RGB8A1",     PIPE_FORMAT_ETC2_RGB8A1 },
   { 183, "MTLPixelFormatETC2_RGB8A1_sRGB", PIPE_FORMAT_ETC2_SRGB8A1 },
   /* ASTC 2D sRGB (186..200, skipping Apple-private 191 = ASTC_8x4_sRGB) */
   { 186, "MTLPixelFormatASTC_4x4_sRGB",   PIPE_FORMAT_ASTC_4x4_SRGB },
   { 187, "MTLPixelFormatASTC_5x4_sRGB",   PIPE_FORMAT_ASTC_5x4_SRGB },
   { 188, "MTLPixelFormatASTC_5x5_sRGB",   PIPE_FORMAT_ASTC_5x5_SRGB },
   { 189, "MTLPixelFormatASTC_6x5_sRGB",   PIPE_FORMAT_ASTC_6x5_SRGB },
   { 190, "MTLPixelFormatASTC_6x6_sRGB",   PIPE_FORMAT_ASTC_6x6_SRGB },
   { 192, "MTLPixelFormatASTC_8x5_sRGB",   PIPE_FORMAT_ASTC_8x5_SRGB },
   { 193, "MTLPixelFormatASTC_8x6_sRGB",   PIPE_FORMAT_ASTC_8x6_SRGB },
   { 194, "MTLPixelFormatASTC_8x8_sRGB",   PIPE_FORMAT_ASTC_8x8_SRGB },
   { 195, "MTLPixelFormatASTC_10x5_sRGB",  PIPE_FORMAT_ASTC_10x5_SRGB },
   { 196, "MTLPixelFormatASTC_10x6_sRGB",  PIPE_FORMAT_ASTC_10x6_SRGB },
   { 197, "MTLPixelFormatASTC_10x8_sRGB",  PIPE_FORMAT_ASTC_10x8_SRGB },
   { 198, "MTLPixelFormatASTC_10x10_sRGB", PIPE_FORMAT_ASTC_10x10_SRGB },
   { 199, "MTLPixelFormatASTC_12x10_sRGB", PIPE_FORMAT_ASTC_12x10_SRGB },
   { 200, "MTLPixelFormatASTC_12x12_sRGB", PIPE_FORMAT_ASTC_12x12_SRGB },
   /* ASTC 2D LDR (204..218, skipping Apple-private 209 = ASTC_8x4_LDR) */
   { 204, "MTLPixelFormatASTC_4x4_LDR",    PIPE_FORMAT_ASTC_4x4 },
   { 205, "MTLPixelFormatASTC_5x4_LDR",    PIPE_FORMAT_ASTC_5x4 },
   { 206, "MTLPixelFormatASTC_5x5_LDR",    PIPE_FORMAT_ASTC_5x5 },
   { 207, "MTLPixelFormatASTC_6x5_LDR",    PIPE_FORMAT_ASTC_6x5 },
   { 208, "MTLPixelFormatASTC_6x6_LDR",    PIPE_FORMAT_ASTC_6x6 },
   { 210, "MTLPixelFormatASTC_8x5_LDR",    PIPE_FORMAT_ASTC_8x5 },
   { 211, "MTLPixelFormatASTC_8x6_LDR",    PIPE_FORMAT_ASTC_8x6 },
   { 212, "MTLPixelFormatASTC_8x8_LDR",    PIPE_FORMAT_ASTC_8x8 },
   { 213, "MTLPixelFormatASTC_10x5_LDR",   PIPE_FORMAT_ASTC_10x5 },
   { 214, "MTLPixelFormatASTC_10x6_LDR",   PIPE_FORMAT_ASTC_10x6 },
   { 215, "MTLPixelFormatASTC_10x8_LDR",   PIPE_FORMAT_ASTC_10x8 },
   { 216, "MTLPixelFormatASTC_10x10_LDR",  PIPE_FORMAT_ASTC_10x10 },
   { 217, "MTLPixelFormatASTC_12x10_LDR",  PIPE_FORMAT_ASTC_12x10 },
   { 218, "MTLPixelFormatASTC_12x12_LDR",  PIPE_FORMAT_ASTC_12x12 },
   /* ASTC 2D HDR (222..236, skipping Apple-private 227 = ASTC_8x4_HDR) */
   { 222, "MTLPixelFormatASTC_4x4_HDR",    PIPE_FORMAT_ASTC_4x4_FLOAT },
   { 223, "MTLPixelFormatASTC_5x4_HDR",    PIPE_FORMAT_ASTC_5x4_FLOAT },
   { 224, "MTLPixelFormatASTC_5x5_HDR",    PIPE_FORMAT_ASTC_5x5_FLOAT },
   { 225, "MTLPixelFormatASTC_6x5_HDR",    PIPE_FORMAT_ASTC_6x5_FLOAT },
   { 226, "MTLPixelFormatASTC_6x6_HDR",    PIPE_FORMAT_ASTC_6x6_FLOAT },
   { 228, "MTLPixelFormatASTC_8x5_HDR",    PIPE_FORMAT_ASTC_8x5_FLOAT },
   { 229, "MTLPixelFormatASTC_8x6_HDR",    PIPE_FORMAT_ASTC_8x6_FLOAT },
   { 230, "MTLPixelFormatASTC_8x8_HDR",    PIPE_FORMAT_ASTC_8x8_FLOAT },
   { 231, "MTLPixelFormatASTC_10x5_HDR",   PIPE_FORMAT_ASTC_10x5_FLOAT },
   { 232, "MTLPixelFormatASTC_10x6_HDR",   PIPE_FORMAT_ASTC_10x6_FLOAT },
   { 233, "MTLPixelFormatASTC_10x8_HDR",   PIPE_FORMAT_ASTC_10x8_FLOAT },
   { 234, "MTLPixelFormatASTC_10x10_HDR",  PIPE_FORMAT_ASTC_10x10_FLOAT },
   { 235, "MTLPixelFormatASTC_12x10_HDR",  PIPE_FORMAT_ASTC_12x10_FLOAT },
   { 236, "MTLPixelFormatASTC_12x12_HDR",  PIPE_FORMAT_ASTC_12x12_FLOAT },
   /* Depth and stencil */
   { 250, "MTLPixelFormatDepth16Unorm",    PIPE_FORMAT_Z16_UNORM },
   { 252, "MTLPixelFormatDepth32Float",    PIPE_FORMAT_Z32_FLOAT },
   { 253, "MTLPixelFormatStencil8",        PIPE_FORMAT_S8_UINT },
   { 255, "MTLPixelFormatDepth24Unorm_Stencil8", PIPE_FORMAT_Z24_UNORM_S8_UINT },
   { 260, "MTLPixelFormatDepth32Float_Stencil8", PIPE_FORMAT_Z32_FLOAT_S8X24_UINT },
};

static const struct rwa_pixel_format *
pixel_format(unsigned mtl)
{
   for (unsigned i = 0; i < ARRAY_SIZE(rwa_pixel_formats); i++)
      if (rwa_pixel_formats[i].mtl == mtl)
         return &rwa_pixel_formats[i];
   return NULL;
}

static void say(char *why, size_t why_size, const char *fmt, ...);

static void
say_pixel_format(char *why, size_t why_size, unsigned mtl)
{
   say(why, why_size, "pixel format %u is not one this panfrost slice binds (the common colour "
                      "and depth formats are)", mtl);
}

/* the numbers of air_metal.h's enums (MTLSamplerAddressMode, filters, MTLTextureType and
 * MTLTextureUsage), as air_metal.c has them */
enum {
   RWA_ADDRESS_CLAMP_TO_EDGE = 0, RWA_ADDRESS_MIRROR_CLAMP_TO_EDGE = 1,
   RWA_ADDRESS_REPEAT = 2, RWA_ADDRESS_MIRROR_REPEAT = 3,
   RWA_ADDRESS_CLAMP_TO_ZERO = 4, RWA_ADDRESS_CLAMP_TO_BORDER = 5,
};
enum {
   RWA_FILTER_NEAREST = 0, RWA_FILTER_LINEAR = 1,
   RWA_MIP_NOT_MIPMAPPED = 0, RWA_MIP_NEAREST = 1, RWA_MIP_LINEAR = 2,
};
enum {
   RWA_TYPE_1D = 0, RWA_TYPE_1D_ARRAY = 1,
   RWA_TYPE_2D = 2, RWA_TYPE_2D_ARRAY = 3, RWA_TYPE_2D_MULTISAMPLE = 4,
   RWA_TYPE_CUBE = 5, RWA_TYPE_CUBE_ARRAY = 6,
   RWA_TYPE_3D = 7, RWA_TYPE_2D_MULTISAMPLE_ARRAY = 8, RWA_TYPE_TEXTURE_BUFFER = 9,
};
enum {
   RWA_USAGE_SHADER_READ = 0x1, RWA_USAGE_SHADER_WRITE = 0x2,
   RWA_USAGE_RENDER_TARGET = 0x4,
};

struct rwa_texture {
   struct rwa_device *device;
   struct pipe_resource *res;
   struct pipe_sampler_view *view;  /* what a dispatch samples it through, made on first use */
   const struct rwa_pixel_format *fmt;
   struct rwa_texture_shape shape;
   struct rwa_surface *surface;     /* rodin: the full-screen IOSurface this is, see below */
   bool swizzled;                   /* rodin: Metal's swizzle of the channels, for the sampler view */
   unsigned char swizzle[4];        /* PIPE_SWIZZLE_* for r, g, b, a */
};

/* ---- rodin: the working copy of a full-screen surface --------------------------------------------------------------
 * An IOSurface is linear, and the GPU is slow at linear full-screen targets: CoreAnimation's pass over 1125x2436 took
 * 2.8 ms with the surface as its target and 0.8 ms into an AFBC texture (xnu133's pass times), and there are about three
 * such passes a frame. So the first pass that draws into such a surface makes an AFBC copy of it, every later use
 * of the surface in this process goes to the copy, and the end of a command buffer (rwa_submit, rwa_finish) writes the
 * part that changed to the surface once, for the display and for other processes. The copy lives as long as a texture of
 * the surface does. All under the caller's lock (rwa_set_pipe_lock). Boot-arg metal_shadow=0: none. */
struct rwa_surface {
   struct rwa_surface *next;
   struct rwa_device *device;
   int id;
   unsigned refs;                   /* the textures of it */
   struct pipe_resource *linear;    /* the IOSurface's memory */
   struct pipe_resource *copy;      /* the AFBC working copy, or NULL */
   bool dirty;
   struct pipe_scissor_state area;  /* what of the copy the surface does not have yet */
   bool refused;
};
static struct rwa_surface *surfaces;
static unsigned long long surface_stats[4];

/* since the last call: working copies made, surfaces written, full-screen ones among them, textures of such surfaces */
void
rwa_surface_stats(unsigned long long out[4])
{
   memcpy(out, surface_stats, sizeof(surface_stats));
   memset(surface_stats, 0, sizeof(surface_stats));
}

static struct panfrost_bo *
surface_memory(struct pipe_resource *res)
{
   return pan_resource(res)->bo;
}

static bool
surface_copies_on(void)
{
   static int on = -1;
   if (on < 0) {
      char args[1024] = "";
      size_t size = sizeof(args) - 1;
      on = sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 || strstr(args, "metal_shadow=0") == NULL;
   }
   return on != 0;
}

/* a texture just imported: joined with the others of the same surface */
static void
surface_join(struct rwa_texture *t, int id)
{
   const struct pipe_resource *r = t->res;
   if (!surface_copies_on() || r->width0 < 1000 || r->height0 < 2000 || r->format != PIPE_FORMAT_B8G8R8A8_UNORM)
      return;
   surface_stats[3]++;
   struct rwa_surface *s = surfaces;
   while (s && !(s->device == t->device && s->id == id && s->linear->width0 == r->width0 &&
                 s->linear->height0 == r->height0 && surface_memory(s->linear) == surface_memory(t->res)))
      s = s->next;
   if (!s) {
      s = calloc(1, sizeof(*s));
      if (!s)
         return;
      s->device = t->device;
      s->id = id;
      pipe_resource_reference(&s->linear, t->res);
      s->next = surfaces;
      surfaces = s;
   }
   s->refs++;
   t->surface = s;
}

static void
surface_write(struct rwa_surface *s)
{
   struct pipe_context *pipe = s->device->pipe;
   const unsigned w = s->linear->width0, h = s->linear->height0;
   /* whole tiles (64x64 at most), so that nothing of the surface has to be loaded first */
   const unsigned x0 = s->area.minx & ~63u, y0 = s->area.miny & ~63u;
   const unsigned x1 = MIN2(align(s->area.maxx, 64), w), y1 = MIN2(align(s->area.maxy, 64), h);
   s->dirty = false;
   if (x0 >= x1 || y0 >= y1)
      return;
   surface_stats[1]++;
   surface_stats[2] += x0 == 0 && y0 == 0 && x1 == w && y1 == h;
   struct pipe_blit_info b = { 0 };
   b.src.resource = s->copy;
   b.dst.resource = s->linear;
   b.src.format = b.dst.format = s->linear->format;
   u_box_2d(x0, y0, x1 - x0, y1 - y0, &b.src.box);
   b.dst.box = b.src.box;
   b.mask = PIPE_MASK_RGBA;
   b.filter = PIPE_TEX_FILTER_NEAREST;
   /* the scissor keeps the GPU's job to those tiles */
   b.scissor_enable = true;
   b.scissor = (struct pipe_scissor_state){ .minx = x0, .miny = y0, .maxx = x1, .maxy = y1 };
   BITSET_CLEAR(pan_resource(s->linear)->valid.data, 0);
   pipe->blit(pipe, &b);
}

/* the end of a command buffer: the surfaces get what was drawn into their copies */
static void
surfaces_write(struct rwa_device *device)
{
   for (struct rwa_surface **at = &surfaces, *s = *at; s; s = *at) {
      if (s->device == device && s->dirty)
         surface_write(s);
      if (s->refs == 0 && !s->dirty) {
         *at = s->next;
         pipe_resource_reference(&s->copy, NULL);
         pipe_resource_reference(&s->linear, NULL);
         free(s);
      } else {
         at = &s->next;
      }
   }
}

static void
surface_leave(struct rwa_texture *t)
{
   struct rwa_surface *s = t->surface;
   t->surface = NULL;
   if (!s || --s->refs || s->dirty)
      return;                       /* a dirty one goes once it is written: surfaces_write */
   for (struct rwa_surface **at = &surfaces; *at; at = &(*at)->next) {
      if (*at == s) {
         *at = s->next;
         break;
      }
   }
   pipe_resource_reference(&s->copy, NULL);
   pipe_resource_reference(&s->linear, NULL);
   free(s);
}

/* before a use of t->res: the working copy in its place, if there is one (a texture may be older than the copy) */
static void
surface_use(struct rwa_texture *t)
{
   struct rwa_surface *s = t ? t->surface : NULL;
   if (!s || !s->copy || t->res == s->copy)
      return;
   if (t->view) {
      rwa_scrub_sampler_view(t->device, t->view);
      pipe_sampler_view_reference(&t->view, NULL);
   }
   pipe_resource_reference(&t->res, s->copy);
}

/* t is about to be drawn into: a surface gets its working copy now, with what the surface holds */
static void
surface_target(struct rwa_texture *t)
{
   struct rwa_surface *s = t ? t->surface : NULL;
   if (!s)
      return;
   if (!s->copy && !s->refused) {
      struct pipe_context *pipe = s->device->pipe;
      struct pipe_resource templ = {
         .target = PIPE_TEXTURE_2D, .format = s->linear->format, .width0 = s->linear->width0,
         .height0 = s->linear->height0, .depth0 = 1, .array_size = 1,
         .bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET, .flags = PIPE_RESOURCE_FLAG_FRONTEND_PRIV,
      };
      s->copy = s->device->screen->resource_create(s->device->screen, &templ);
      if (!s->copy) {
         s->refused = true;
      } else {
         struct pipe_blit_info b = { 0 };
         b.src.resource = s->linear;
         b.dst.resource = s->copy;
         b.src.format = b.dst.format = templ.format;
         u_box_2d(0, 0, templ.width0, templ.height0, &b.src.box);
         b.dst.box = b.src.box;
         b.mask = PIPE_MASK_RGBA;
         b.filter = PIPE_TEX_FILTER_NEAREST;
         pipe->blit(pipe, &b);
         rwa_reset_bound_state(s->device);
         surface_stats[0]++;
      }
   }
   surface_use(t);
}

/* this part of t is written */
static void
surface_wrote(struct rwa_texture *t, unsigned minx, unsigned miny, unsigned maxx, unsigned maxy)
{
   struct rwa_surface *s = t ? t->surface : NULL;
   if (!s || !s->copy || t->res != s->copy || minx >= maxx || miny >= maxy)
      return;
   if (!s->dirty) {
      s->area = (struct pipe_scissor_state){ .minx = minx, .miny = miny, .maxx = maxx, .maxy = maxy };
      s->dirty = true;
      return;
   }
   s->area.minx = MIN2(s->area.minx, minx);
   s->area.miny = MIN2(s->area.miny, miny);
   s->area.maxx = MAX2(s->area.maxx, maxx);
   s->area.maxy = MAX2(s->area.maxy, maxy);
}

static void
surface_wrote_all(struct rwa_texture *t)
{
   if (t && t->surface)
      surface_wrote(t, 0, 0, t->res->width0, t->res->height0);
}

/* rodin: a texture's sampler view template, its Metal swizzle composed in */
static void
texture_view_template(struct pipe_sampler_view *tmpl, const struct rwa_texture *t)
{
   u_sampler_view_default_template(tmpl, t->res, t->fmt->pipe);
   if (t->swizzled) {
      tmpl->swizzle_r = t->swizzle[0];
      tmpl->swizzle_g = t->swizzle[1];
      tmpl->swizzle_b = t->swizzle[2];
      tmpl->swizzle_a = t->swizzle[3];
   }
}

/* rodin: MTLTextureSwizzle values (Zero 0, One 1, Red 2, Green 3, Blue 4, Alpha 5) for r, g, b, a */
void
rwa_texture_set_swizzle(struct rwa_texture *t, const unsigned char mtl[4])
{
   static const unsigned char to_pipe[6] = { PIPE_SWIZZLE_0, PIPE_SWIZZLE_1, PIPE_SWIZZLE_X, PIPE_SWIZZLE_Y,
                                             PIPE_SWIZZLE_Z, PIPE_SWIZZLE_W };
   if (!t)
      return;
   bool identity = mtl[0] == 2 && mtl[1] == 3 && mtl[2] == 4 && mtl[3] == 5;
   for (unsigned i = 0; i < 4; i++)
      t->swizzle[i] = mtl[i] < 6 ? to_pipe[mtl[i]] : PIPE_SWIZZLE_X + i;
   t->swizzled = !identity;
   if (t->view) {
      rwa_scrub_sampler_view(t->device, t->view);
      pipe_sampler_view_reference(&t->view, NULL);   /* made again, with the swizzle, at its next use */
   }
}

struct rwa_sampler {
   struct rwa_device *device;
   void *cso;                       /* sample(): no comparison */
   void *cmp_cso;                   /* sample_compare(): the same, comparing to compare_function */
};

struct rwa_compute {
   struct rwa_device *device;
   void *mem_ctx;
   nir_shader *nir;                 /* the translated kernel; cloned for each threadgroup size */
   struct air_shader_info info;
   void *cso;                       /* the compiled state for the key below, made on demand */
   unsigned cso_block[3];
   bool cso_guarded;                /* the partial-group variant (rwa_grid_threads) */
   unsigned cso_tg_len[32];         /* the threadgroup buffer lengths it was folded with */
   unsigned threadgroup_len[32];    /* rwa_threadgroup_memory_at: bytes per buffer index */
   unsigned grid_threads[3];        /* rwa_grid_threads: the threads the next dispatch asks for */
   struct pipe_resource *grid_res;  /* the partial-group count, a constant buffer, made on demand */
   struct pipe_resource *cdata;     /* the module's constant tables, bound at AIR_CONSTANT_DATA_UBO */
   bool sysval_used;                /* the kernel reads a system value, so the table is bound at AIR_SYSVAL_UBO */
   bool cso_sysval_used;            /* lower_kernel_inputs added AIR_SYSVAL_UBO on the compiled variant */
   void *inline_cso[PIPE_MAX_SAMPLERS]; /* the shader's own constexpr samplers, by resource index */
   uint32_t shadow_samplers;        /* one bit per sampler index a shadow (sample_compare) reads */
};

/* ---- helpers -------------------------------------------------------------------------------- */

static void
say(char *why, size_t why_size, const char *fmt, ...)
{
   if (!why || !why_size)
      return;
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(why, why_size, fmt, ap);
   va_end(ap);
}

#define STUB(name)                                                                              \
   do {                                                                                         \
      static bool logged;                                                                       \
      if (!logged) {                                                                            \
         logged = true;                                                                         \
         fprintf(stderr, "libhakios-air (panfrost): %s is not implemented yet\n", name);        \
      }                                                                                         \
   } while (0)

/* ---- the screen ----------------------------------------------------------------------------- */

static const driOptionDescription pan_driconf[] = {
#include "driinfo_panfrost.h"
};

static struct pipe_screen *
create_panfrost_screen(int fd, char *why, size_t why_size)
{
   /* static: the screen keeps the option cache it was given (as hakios_osmesa does) */
   static driOptionCache info, cache;
   static struct pipe_screen_config config;
   static bool parsed;
   if (!parsed) {
      driParseOptionInfo(&info, pan_driconf, ARRAY_SIZE(pan_driconf));
      driConfigFileParseParams params = { .driverName = "panfrost", .kernelDriverName = "panthor" };
      driParseConfigFiles(&cache, &info, &params);
      config.options = &cache;
      config.options_info = &info;
      parsed = true;
   }
   struct pipe_screen *screen = panfrost_create_screen(fd, &config, NULL);
   if (!screen)
      say(why, why_size, "panfrost_create_screen refused RodinMaliGPU");
   return screen;
}

/* ---- device --------------------------------------------------------------------------------- */

struct rwa_device *
rwa_device_open(char *why, size_t why_size)
{
   /* rodin: RodinMaliGPU through rodin-drm, as OSMesa opens it (one connection a process) */
   int fd = drmOpenWithType("panthor", NULL, DRM_NODE_RENDER);
   if (fd < 0) {
      say(why, why_size, "there is no GPU here: the HakiosMali service did not open, which is "
                         "what a kernel booted without gpu=1, or one already holding the "
                         "service, looks like");
      return NULL;
   }

   struct rwa_device *device = calloc(1, sizeof(*device));
   if (!device) {
      say(why, why_size, "out of memory making a device");
      return NULL;
   }
   glsl_type_singleton_init_or_ref();

   device->screen = create_panfrost_screen(fd, why, why_size);
   if (!device->screen)
      goto fail;
   device->nir_options = device->screen->nir_options[MESA_SHADER_COMPUTE];
   if (!device->nir_options) {
      say(why, why_size, "%s takes no NIR, so no Metal shader can be given to it",
          device->screen->get_name(device->screen));
      goto fail;
   }
   device->pipe = device->screen->context_create(device->screen, NULL, 0);
   if (!device->pipe) {
      say(why, why_size, "%s gave no context, so nothing can be dispatched on it",
          device->screen->get_name(device->screen));
      goto fail;
   }

   device->max_threads_per_group = device->screen->compute_caps.max_threads_per_block;
   uint64_t sub = device->screen->compute_caps.subgroup_sizes;
   device->thread_execution_width = sub ? (unsigned)sub : 1;
   device->ubo_offset_align = MAX2(device->screen->caps.constant_buffer_offset_alignment, 1);
   device->ssbo_offset_align = MAX2(device->screen->caps.shader_buffer_offset_alignment, 1);
   return device;

fail:
   if (device->pipe)
      device->pipe->destroy(device->pipe);
   if (device->screen)
      device->screen->destroy(device->screen);
   free(device);
   glsl_type_singleton_decref();
   return NULL;
}

void
rwa_device_close(struct rwa_device *device)
{
   if (!device)
      return;
   rwa_unbind_graphics_resources(device);
   if (device->bound_rast) {
      device->pipe->bind_rasterizer_state(device->pipe, NULL);
      device->bound_rast = NULL;
   }
   for (unsigned i = 0; i < device->rast_count; i++) {
      if (device->rast_cache[i].cso)
         device->pipe->delete_rasterizer_state(device->pipe, device->rast_cache[i].cso);
   }
   device->rast_count = 0;
   util_copy_framebuffer_state(&device->fb_bound, NULL);
   device->pipe->destroy(device->pipe);
   device->screen->destroy(device->screen);
   free(device);
   glsl_type_singleton_decref();
}

const char *
rwa_device_name(struct rwa_device *device)
{
   const char *name = device && device->screen ? device->screen->get_name(device->screen) : NULL;
   return name ? name : "unknown GPU";
}

/* ---- buffers -------------------------------------------------------------------------------- */

struct rwa_buffer *
rwa_buffer_create(struct rwa_device *device, size_t size, char *why, size_t why_size)
{
   if (size == 0 || size > UINT32_MAX) {
      say(why, why_size, "a buffer of %zu bytes: Gallium sizes a buffer in 32 bits and zero is "
                         "not a buffer", size);
      return NULL;
   }
   struct rwa_buffer *buffer = calloc(1, sizeof(*buffer));
   if (!buffer) {
      say(why, why_size, "out of memory making a buffer");
      return NULL;
   }
   buffer->device = device;
   buffer->size = size;
   /* rodin: persistent: `map` is the caller's pointer for the buffer's life. Without the flag panfrost gives a buffer
    * that is written while the GPU still reads it new memory (panfrost_ptr_map), and `map` stays with the old. */
   struct pipe_resource templ = {
      .target = PIPE_BUFFER, .format = PIPE_FORMAT_R8_UNORM, .width0 = (unsigned)size, .height0 = 1, .depth0 = 1,
      .array_size = 1, .bind = PIPE_BIND_SHADER_BUFFER | PIPE_BIND_CONSTANT_BUFFER, .usage = PIPE_USAGE_STAGING,
      .flags = PIPE_RESOURCE_FLAG_MAP_PERSISTENT | PIPE_RESOURCE_FLAG_MAP_COHERENT,
   };
   buffer->res = device->screen->resource_create(device->screen, &templ);
   if (!buffer->res) {
      say(why, why_size, "the GPU driver would not allocate %zu bytes", size);
      free(buffer);
      return NULL;
   }
   /* mapped once for the buffer's life, as air_metal.c does: the contract has no unmap */
   buffer->map = pipe_buffer_map(device->pipe, buffer->res, PIPE_MAP_READ | PIPE_MAP_WRITE,
                                 &buffer->xfer);
   if (!buffer->map) {
      say(why, why_size, "%zu bytes were allocated but could not be mapped for the processor",
          size);
      pipe_resource_reference(&buffer->res, NULL);
      free(buffer);
      return NULL;
   }
   return buffer;
}

void *
rwa_buffer_map(struct rwa_buffer *buffer)
{
   return buffer ? buffer->map : NULL;
}

size_t
rwa_buffer_size(struct rwa_buffer *buffer)
{
   return buffer ? buffer->size : 0;
}

void
rwa_buffer_destroy(struct rwa_buffer *buffer)
{
   if (!buffer)
      return;
   rwa_scrub_buffer(buffer->device, buffer->res, buffer->map, buffer->size);
   struct pipe_context *pipe = buffer->device->pipe;
   pipe_buffer_unmap(pipe, buffer->xfer);
   pipe_resource_reference(&buffer->res, NULL);
   free(buffer);
}

/* ---- compute: the NIR chain ----------------------------------------------------------------- */

/* air_metal.c's fold_buffer_id with no table: a kernel input naming buffer n's slot is n itself,
 * which is what the SSBO and UBO bindings below use. */
static bool
fold_buffer_id(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   if (intr->intrinsic != nir_intrinsic_load_kernel_input ||
       nir_intrinsic_base(intr) != AIR_BUFFER_ID_INPUT || !nir_src_is_const(intr->src[0]))
      return false;
   unsigned w = nir_src_as_uint(intr->src[0]) / 4;
   unsigned v = w & 1 ? 0 : w / 2;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def_replace(&intr->def, nir_imm_int(b, (int)v));
   return true;
}

/* The base of each threadgroup buffer in the threadgroup memory, as air_metal.c: buffer k starts
 * where buffers 0..k-1 end, each rounded up to 16 bytes, after an explicit imageblock. */
struct threadgroup_bases {
   unsigned base[32];
};

static void
threadgroup_bases_for(const struct rwa_compute *compute, const unsigned block[3],
                      struct threadgroup_bases *tb)
{
   tb->base[0] = ALIGN_POT(compute->info.imageblock_pixel_bytes * block[0] * block[1], 16);
   for (unsigned k = 1; k < 32; k++)
      tb->base[k] = tb->base[k - 1] + ALIGN_POT(compute->threadgroup_len[k - 1], 16);
}

static bool
fold_threadgroup_base(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   const struct threadgroup_bases *tb = data;
   if (intr->intrinsic != nir_intrinsic_load_kernel_input ||
       nir_intrinsic_base(intr) != AIR_THREADGROUP_BASE_INPUT ||
       !nir_src_is_const(intr->src[0]))
      return false;
   unsigned k = nir_src_as_uint(intr->src[0]) / 4;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def_replace(&intr->def, nir_imm_int(b, k < 32 ? tb->base[k] : 0));
   return true;
}

/* [[threads_per_grid]]: for a dispatch of whole groups, the groups times their size; for one whose
 * last groups are partial, the count asked for, read from the constant buffer at `slot`. */
static bool
lower_grid_threads(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   const int *slot = data;
   if (intr->intrinsic != nir_intrinsic_load_kernel_input ||
       nir_intrinsic_base(intr) != AIR_GRID_THREADS_INPUT)
      return false;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def *v = *slot < 0
      ? nir_imul(b, nir_load_num_workgroups(b), nir_load_workgroup_size(b))
      : nir_load_ubo(b, 3, 32, nir_imm_int(b, *slot), nir_imm_int(b, 0),
                     .align_mul = 16, .align_offset = 0, .range_base = 0, .range = 12);
   nir_def_replace(&intr->def, v);
   return true;
}

/* The partial-group variant: the whole kernel behind `thread_position_in_grid < threads`. The
 * threads past the edge do not exist, so they read and write nothing (air_metal.c's guard_grid). */
static void
guard_grid(nir_shader *nir, unsigned slot)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_cf_list body;
   nir_cf_extract(&body, nir_before_impl(impl), nir_after_impl(impl));
   nir_builder b = nir_builder_at(nir_before_impl(impl));
   nir_def *limit = nir_load_ubo(&b, 3, 32, nir_imm_int(&b, slot), nir_imm_int(&b, 0),
                                 .align_mul = 16, .align_offset = 0, .range_base = 0,
                                 .range = 12);
   nir_def *in = nir_ball(&b, nir_ult(&b, nir_load_global_invocation_id(&b, 32), limit));
   nir_push_if(&b, in);
   nir_cf_reinsert(&body, b.cursor);
   nir_pop_if(&b, NULL);
   nir_progress(true, impl, nir_metadata_none);
   nir->info.num_ubos = MAX2(nir->info.num_ubos, slot + 1);
}

static void
lower_kernel_inputs(nir_shader *nir, const struct threadgroup_bases *tb, int grid_slot,
                    bool guarded)
{
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, fold_buffer_id, nir_metadata_control_flow, NULL);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, fold_threadgroup_base, nir_metadata_control_flow,
            (void *)tb);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_grid_threads, nir_metadata_control_flow,
            &grid_slot);
   if (guarded)
      guard_grid(nir, (unsigned)grid_slot);
   NIR_PASS(_, nir, nir_lower_system_values);
   /* as air_metal.c: an options struct that is not NULL, so the base workgroup id is removed */
   static const nir_lower_compute_system_values_options cs_options = { 0 };
   NIR_PASS(_, nir, nir_lower_compute_system_values, &cs_options);
   /* the dispatch sizes and threadgroup size the sysval table carries (the grid lowering above adds
    * load_num_workgroups and load_workgroup_size) */
   air_lower_sysvals_for_panfrost(nir);
}

/* The compiled state for one threadgroup size, made on demand and kept (the size is baked in:
 * the same reason as air_metal.c's compute_state_for -- a variable size reads as zero threads on
 * some back ends). The NIR is cloned because Gallium takes the NIR it is given. */
static bool lower_constant_data(nir_shader *nir);

/* A shader the backend would abort on (a deref left after lowering, or an intrinsic outside the
 * backend's list) is refused by name here, at create, instead of reaching the compiler: the
 * phone's "Unhandled intrinsic" abort and the crash after it. */
static bool
refuse_unbacked(nir_shader *nir, const char *name, bool allow_kernel_inputs, char *why, size_t why_size)
{
   unsigned derefs = 0, unhandled = 0;
   nir_intrinsic_op first = 0;
   if (!air_count_refusals(nir, &derefs, &unhandled, &first, allow_kernel_inputs))
      return true;
   if (derefs)
      say(why, why_size, "%s still has %u derefs after lowering, which the panfrost backend does not take",
          name, derefs);
   else
      say(why, why_size, "%s uses intrinsic %s, which the panfrost backend does not take", name,
          nir_intrinsic_infos[first].name);
   return false;
}

static void *
compute_state_for(struct rwa_compute *compute, const unsigned block[3], int grid_slot,
                  bool guarded, char *why, size_t why_size)
{
   struct rwa_device *device = compute->device;
   if (compute->cso && !memcmp(compute->cso_block, block, sizeof(compute->cso_block)) &&
       compute->cso_guarded == guarded &&
       !memcmp(compute->cso_tg_len, compute->threadgroup_len, sizeof(compute->threadgroup_len)))
      return compute->cso;
   if (compute->cso) {
      device->pipe->bind_compute_state(device->pipe, NULL);
      device->pipe->delete_compute_state(device->pipe, compute->cso);
      compute->cso = NULL;
   }

   nir_shader *cs = nir_shader_clone(NULL, compute->nir);
   if (!cs) {
      say(why, why_size, "out of memory compiling the shader");
      return NULL;
   }
   cs->info.workgroup_size[0] = block[0];
   cs->info.workgroup_size[1] = block[1];
   cs->info.workgroup_size[2] = block[2];
   cs->info.workgroup_size_variable = false;
   lower_constant_data(cs);

   struct threadgroup_bases tb;
   threadgroup_bases_for(compute, block, &tb);
   lower_kernel_inputs(cs, &tb, grid_slot, guarded);
   bool cso_sysval_used = cs->info.num_ubos > AIR_SYSVAL_UBO;
   /* strict: no kernel input may reach the backend after its lowering */
   if (!refuse_unbacked(cs, "the kernel", false, why, why_size)) {
      ralloc_free(cs);
      return NULL;
   }

   void *cso = device->pipe->create_compute_state(device->pipe,
      &(struct pipe_compute_state){
         .ir_type = PIPE_SHADER_IR_NIR,
         .prog = cs,
         .static_shared_mem = cs->info.shared_size,
      });
   if (!cso) {
      say(why, why_size, "%s would not make a compute pipeline of %s",
          device->screen->get_name(device->screen),
          compute->info.entry_point ? compute->info.entry_point : "the shader");
      return NULL;
   }
   if (device->pipe->get_compute_state_info) {
      struct pipe_compute_state_object_info si = { 0 };
      device->pipe->get_compute_state_info(device->pipe, cso, &si);
      unsigned threads = block[0] * block[1] * block[2];
      if (si.max_threads && threads > si.max_threads) {
         say(why, why_size, "this dispatch asks for %u threads in a threadgroup and the compiled "
                            "shader takes at most %u", threads, si.max_threads);
         device->pipe->bind_compute_state(device->pipe, NULL);
         device->pipe->delete_compute_state(device->pipe, cso);
         return NULL;
      }
   }
   compute->cso = cso;
   compute->cso_sysval_used = cso_sysval_used;
   memcpy(compute->cso_block, block, sizeof(compute->cso_block));
   compute->cso_guarded = guarded;
   memcpy(compute->cso_tg_len, compute->threadgroup_len, sizeof(compute->threadgroup_len));
   return cso;
}

/* ---- compute: create and destroy ------------------------------------------------------------ */

#define RWA_MAX_TEXTURES 16   /* as air_metal.c: the texture and sampler slots this library binds */

static unsigned module_constants(void *mem_ctx, const void *bitcode, size_t size,
                                 struct air_constant_value **out);

/* An inline sampler (the shader's own constexpr sampler word) as a Gallium state, with the enums
 * of air_metal.c's sampler_state_from_air. What this slice does not bind is refused by name:
 * bicubic filters, and a border colour other than transparent black (the only border Gallium's
 * clamp-to-border gives here). */
static void *
inline_sampler_cso(struct rwa_device *device, const struct air_sampler_state *a, unsigned index,
                   char *why, size_t why_size)
{
   static const unsigned wrap[] = {
      [AIR_SAMPLER_CLAMP_TO_ZERO] = PIPE_TEX_WRAP_CLAMP_TO_BORDER,
      [AIR_SAMPLER_CLAMP_TO_EDGE] = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
      [AIR_SAMPLER_REPEAT] = PIPE_TEX_WRAP_REPEAT,
      [AIR_SAMPLER_MIRRORED_REPEAT] = PIPE_TEX_WRAP_MIRROR_REPEAT,
      [AIR_SAMPLER_CLAMP_TO_BORDER] = PIPE_TEX_WRAP_CLAMP_TO_BORDER,
   };
   /* the shader word's compare_func numbering (nir_air.h): 0 none, 1 less, 2 less_equal,
    * 3 greater, 4 greater_equal, 5 equal, 6 not_equal, 7 always, 8 never (the default). 0 and 8
    * make no comparison, so compare_mode stays off for them. */
   static const unsigned compare[] = {
      PIPE_FUNC_NEVER, PIPE_FUNC_LESS, PIPE_FUNC_LEQUAL, PIPE_FUNC_GREATER, PIPE_FUNC_GEQUAL,
      PIPE_FUNC_EQUAL, PIPE_FUNC_NOTEQUAL, PIPE_FUNC_ALWAYS, PIPE_FUNC_NEVER,
   };
   for (unsigned i = 0; i < 3; i++) {
      if (a->address[i] >= ARRAY_SIZE(wrap)) {
         say(why, why_size, "the shader's own sampler at index %u carries address mode %u, "
                            "which is none of the five its word can hold", index, a->address[i]);
         return NULL;
      }
      if (a->address[i] == AIR_SAMPLER_CLAMP_TO_BORDER && a->border_color != 0) {
         say(why, why_size, "the shader's own sampler at index %u clamps to border colour %u, "
                            "and this slice binds only transparent black", index, a->border_color);
         return NULL;
      }
   }
   if (a->mag_filter == AIR_SAMPLER_BICUBIC || a->min_filter == AIR_SAMPLER_BICUBIC ||
       a->mag_filter > AIR_SAMPLER_BICUBIC || a->min_filter > AIR_SAMPLER_BICUBIC ||
       a->mip_filter > AIR_SAMPLER_MIP_LINEAR) {
      say(why, why_size, "the shader's own sampler at index %u carries filters %u/%u/%u, which "
                         "this slice does not bind (bicubic is neither Metal's nor this GPU's)",
          index, a->mag_filter, a->min_filter, a->mip_filter);
      return NULL;
   }
   if (a->compare_func >= ARRAY_SIZE(compare)) {
      say(why, why_size, "the shader's own sampler at index %u carries compare_func %u, which is "
                         "not one of its word's nine", index, a->compare_func);
      return NULL;
   }
   static const unsigned mip[] = {
      [AIR_SAMPLER_MIP_NONE] = PIPE_TEX_MIPFILTER_NONE,
      [AIR_SAMPLER_MIP_NEAREST] = PIPE_TEX_MIPFILTER_NEAREST,
      [AIR_SAMPLER_MIP_LINEAR] = PIPE_TEX_MIPFILTER_LINEAR,
   };
   struct pipe_sampler_state st = {
      .wrap_s = wrap[a->address[0]],
      .wrap_t = wrap[a->address[1]],
      .wrap_r = wrap[a->address[2]],
      .min_img_filter = a->min_filter == AIR_SAMPLER_LINEAR ? PIPE_TEX_FILTER_LINEAR
                                                            : PIPE_TEX_FILTER_NEAREST,
      .mag_img_filter = a->mag_filter == AIR_SAMPLER_LINEAR ? PIPE_TEX_FILTER_LINEAR
                                                            : PIPE_TEX_FILTER_NEAREST,
      .min_mip_filter = mip[a->mip_filter],
      .max_anisotropy = a->max_anisotropy ? a->max_anisotropy : 1,
      .unnormalized_coords = a->pixel_coord,
      .max_lod = 1000.0f,
   };
   if (a->compare_func >= 1 && a->compare_func <= 7) {
      st.compare_mode = PIPE_TEX_COMPARE_R_TO_TEXTURE;
      st.compare_func = compare[a->compare_func];
   }
   void *cso = device->pipe->create_sampler_state(device->pipe, &st);
   if (!cso)
      say(why, why_size, "%s would not make the shader's own sampler at index %u",
          device->screen->get_name(device->screen), index);
   return cso;
}

/* The module's constant tables (nir->constant_data, read with load_constant), as air_metal.c's
 * constant_data_to_ubo does it: each load reads the constant buffer at AIR_CONSTANT_DATA_UBO, which
 * the stage binds to the module's data, uploaded once per pipeline (upload_constant_data). */
static bool
constant_data_ubo_instr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   (void)data;
   if (intr->intrinsic != nir_intrinsic_load_constant)
      return false;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def *off = nir_iadd_imm(b, intr->src[0].ssa, nir_intrinsic_base(intr));
   nir_def *v = nir_load_ubo(b, intr->def.num_components, intr->def.bit_size,
                             nir_imm_int(b, AIR_CONSTANT_DATA_UBO), off,
                             .align_mul = nir_intrinsic_align_mul(intr),
                             .align_offset = nir_intrinsic_align_offset(intr),
                             .range_base = 0, .range = ~0u);
   nir_def_replace(&intr->def, v);
   return true;
}

static bool
lower_constant_data(nir_shader *nir)
{
   if (!nir->constant_data_size)
      return false;
   /* Only claim the constant-data UBO slot (31) when a load_constant actually survives: a module may
    * carry a constant table that its function-constant specialisation reads nothing out of (CA's
    * fixed_vert_lph_spc keeps a 64-byte table but, specialised, loads none of it). Bumping num_ubos to
    * 32 for an unread table padded the vertex stage's UBO array out to the sysval/constant slots and the
    * IDVS draw rasterised nothing -- the same shape drawn without the table (metal_render_api_test kL)
    * drew. So the bump, the upload and the bind follow real use, not the table's mere presence. */
   bool used = nir_shader_intrinsics_pass(nir, constant_data_ubo_instr, nir_metadata_control_flow, NULL);
   if (used)
      nir->info.num_ubos = MAX2(nir->info.num_ubos, AIR_CONSTANT_DATA_UBO + 1);
   return used;
}

/* the module's constant data, in a buffer the stage binds at AIR_CONSTANT_DATA_UBO */
static struct pipe_resource *
upload_constant_data(struct rwa_device *device, const void *data, unsigned size, char *why,
                     size_t why_size)
{
   struct pipe_resource *res = pipe_buffer_create(device->screen, PIPE_BIND_CONSTANT_BUFFER,
                                                  PIPE_USAGE_DEFAULT, size);
   if (!res) {
      say(why, why_size, "no buffer for a module's %u bytes of constant data", size);
      return NULL;
   }
   device->pipe->buffer_subdata(device->pipe, res, PIPE_MAP_WRITE, 0, size, data);
   return res;
}

struct rwa_compute *
rwa_compute_create(struct rwa_device *device, const void *bitcode, size_t size, const char *entry,
                   struct rwa_compute_info *info, char *why, size_t why_size)
{
   if (!device || !bitcode || size < 4) {
      say(why, why_size, "%zu bytes is not a shader module", size);
      return NULL;
   }
   struct rwa_compute *compute = calloc(1, sizeof(*compute));
   if (!compute) {
      say(why, why_size, "out of memory compiling a shader");
      return NULL;
   }
   compute->device = device;
   compute->mem_ctx = ralloc_context(NULL);

   /* Function constants: the values the driver registered for these bytes (as air_metal.c). Metal's
    * specialization goes through -newFunctionWithConstantValues:, which the driver gets here as
    * registered values, and the translator folds them. Cached on disk as lowered NIR + air_shader_info. */
   char cache_path[256];
   air_cache_path('C', bitcode, size, entry, NULL, 0, cache_path);
   compute->nir = air_cache_load(cache_path, compute->mem_ctx, device->nir_options, &compute->info);
   if (compute->nir && compute->info.stage != MESA_SHADER_COMPUTE) {
      say(why, why_size, "%s is not a compute kernel", compute->info.entry_point
          ? compute->info.entry_point : "the function");
      goto fail;
   }
   if (!compute->nir) {
      struct air_constant_value *constants = NULL;
      unsigned num_constants = module_constants(compute->mem_ctx, bitcode, size, &constants);
      const struct air_to_nir_options options = {
         .constants = constants,
         .num_constants = num_constants,
      };
      const char *error = NULL;
      compute->nir = air_to_nir(compute->mem_ctx, bitcode, size, entry, &options,
                                device->nir_options, &compute->info, &error);
      if (!compute->nir) {
         say(why, why_size, "%s", error ? error : "the module could not be translated");
         goto fail;
      }
      if (compute->info.stage != MESA_SHADER_COMPUTE) {
         say(why, why_size, "%s is not a compute kernel", compute->info.entry_point
             ? compute->info.entry_point : "the function");
         goto fail;
      }
      /* the system values first: the lowering of the I/O below can not see a variable made after it */
      air_lower_sysvals_for_panfrost(compute->nir);
      air_lower_for_panfrost(compute->nir);
      if (!refuse_unbacked(compute->nir, "the kernel", true, why, why_size))
         goto fail;
      air_cache_store(cache_path, compute->nir, &compute->info);
   }
   compute->sysval_used = compute->nir->info.num_ubos > AIR_SYSVAL_UBO;

   /* what this slice cannot bind, refused by name rather than dispatched wrong */
   for (unsigned i = 0; i < compute->info.num_resources; i++) {
      const struct air_resource *r = &compute->info.resources[i];
      if (r->unused)
         continue;
      switch (r->kind) {
      case AIR_RESOURCE_TEXTURE:
      case AIR_RESOURCE_IMAGE:
         if (r->index >= PIPE_MAX_SHADER_SAMPLER_VIEWS || r->index >= PIPE_MAX_SHADER_IMAGES) {
            say(why, why_size, "%s binds a texture at index %u, past the slots Gallium has",
                compute->info.entry_point ? compute->info.entry_point : "the kernel", r->index);
            goto fail;
         }
         break;
      case AIR_RESOURCE_SAMPLER:
         if (r->index >= PIPE_MAX_SAMPLERS) {
            say(why, why_size, "%s binds a sampler at index %u, past the %u Gallium has",
                compute->info.entry_point ? compute->info.entry_point : "the kernel", r->index,
                (unsigned)PIPE_MAX_SAMPLERS);
            goto fail;
         }
         if (r->inline_sampler) {
            compute->inline_cso[r->index] =
               inline_sampler_cso(device, &r->sampler, r->index, why, why_size);
            if (!compute->inline_cso[r->index])
               goto fail;
         }
         break;
      case AIR_RESOURCE_THREADGROUP_BUFFER:
         if (r->index != 0) {
            say(why, why_size, "%s uses threadgroup buffer %u, and only buffer 0 is bound",
                compute->info.entry_point ? compute->info.entry_point : "the kernel", r->index);
            goto fail;
         }
         break;
      default:
         break;
      }
      if (r->argbuf_set != ~0u) {
         say(why, why_size, "%s uses an argument buffer, which the panfrost compute slice does "
                            "not bind yet", compute->info.entry_point ? compute->info.entry_point : "the kernel");
         goto fail;
      }
   }
   if (compute->info.constant_data_size) {
      compute->cdata = upload_constant_data(device, compute->info.constant_data,
                                            compute->info.constant_data_size, why, why_size);
      if (!compute->cdata)
         goto fail;
   }

   /* which samplers the kernel's shadow instructions read: those take the comparing state */
   nir_foreach_function_impl(impl, compute->nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_tex)
               continue;
            nir_tex_instr *tex = nir_instr_as_tex(instr);
            if (tex->is_shadow && tex->sampler_index < PIPE_MAX_SAMPLERS)
               compute->shadow_samplers |= 1u << tex->sampler_index;
         }
      }
   }
   for (unsigned i = 0; i < compute->info.num_resources; i++) {
      const struct air_resource *r = &compute->info.resources[i];
      if (r->unused || r->kind != AIR_RESOURCE_SAMPLER || !r->inline_sampler)
         continue;
      if ((compute->shadow_samplers & (1u << r->index)) &&
          (r->sampler.compare_func < 1 || r->sampler.compare_func > 7)) {
         say(why, why_size, "%s compares through sampler %u, whose own word says compare_func "
                            "%u, which is not a comparison",
             compute->info.entry_point ? compute->info.entry_point : "the kernel", r->index,
             r->sampler.compare_func);
         goto fail;
      }
   }

   if (info) {
      memset(info, 0, sizeof(*info));
      info->max_threads_per_group = device->max_threads_per_group;
      info->thread_execution_width = device->thread_execution_width;
      info->static_shared_bytes = compute->info.threadgroup_bytes;
      for (unsigned i = 0; i < compute->info.num_resources; i++) {
         const struct air_resource *r = &compute->info.resources[i];
         if (r->unused)
            continue;
         if (r->kind == AIR_RESOURCE_CONSTANT_BUFFER || r->kind == AIR_RESOURCE_DEVICE_BUFFER)
            info->buffers = MAX2(info->buffers, r->index + 1);
      }
   }
   return compute;

fail:
   for (unsigned s = 0; s < PIPE_MAX_SAMPLERS; s++)
      if (compute->inline_cso[s])
         device->pipe->delete_sampler_state(device->pipe, compute->inline_cso[s]);
   ralloc_free(compute->mem_ctx);
   free(compute);
   return NULL;
}

void
rwa_compute_destroy(struct rwa_compute *compute)
{
   if (!compute)
      return;
   struct rwa_device *device = compute->device;
   if (compute->cso) {
      device->pipe->bind_compute_state(device->pipe, NULL);
      device->pipe->delete_compute_state(device->pipe, compute->cso);
   }
   pipe_resource_reference(&compute->grid_res, NULL);
   pipe_resource_reference(&compute->cdata, NULL);
   for (unsigned s = 0; s < PIPE_MAX_SAMPLERS; s++)
      if (compute->inline_cso[s])
         device->pipe->delete_sampler_state(device->pipe, compute->inline_cso[s]);
   ralloc_free(compute->mem_ctx);
   free(compute);
}

/* ---- compute: dispatch and fences ----------------------------------------------------------- */

/* rodin: milliseconds in flush and in the fence's wait (the caller holds the pipe lock) */
static double finish_ms[2];
/* and what became of the constant blocks off the GPU's alignment (bind_render_stage) */
static double cb_short, cb_tail, cb_tail_mb;

void
rwa_finish_times(double ms[5])
{
   ms[0] = finish_ms[0];
   ms[1] = finish_ms[1];
   ms[2] = cb_short;
   ms[3] = cb_tail;
   ms[4] = cb_tail_mb;
   finish_ms[0] = finish_ms[1] = cb_short = cb_tail = cb_tail_mb = 0.0;
}

static int
wait_for_gpu(struct rwa_device *device, const char *what, char *why, size_t why_size)
{
   struct pipe_fence_handle *fence = NULL;
   int64_t ft0 = os_time_get_nano();
   device->pipe->flush(device->pipe, &fence, 0);
   int64_t ft1 = os_time_get_nano();
   finish_ms[0] += (ft1 - ft0) / 1e6;
   if (!fence) {
      say(why, why_size, "the GPU driver gave no fence for the %s, so nothing can tell whether it "
                         "finished", what);
      return -1;
   }
   bool done = device->screen->fence_finish(device->screen, NULL, fence, 5000000000ull);
   finish_ms[1] += (os_time_get_nano() - ft1) / 1e6;
   device->screen->fence_reference(device->screen, &fence, NULL);
   if (!done) {
      say(why, why_size, "the GPU did not finish the %s within five seconds", what);
      return -1;
   }
   return 0;
}

int
rwa_dispatch_buffers(struct rwa_compute *compute, const struct rwa_bindings *bindings,
                     const struct rwa_buffer_bind *table, unsigned table_count,
                     const unsigned groups[3], const unsigned group_size[3], char *why,
                     size_t why_size)
{
   struct rwa_device *device = compute->device;
   struct pipe_context *pipe = device->pipe;
   const char *name = compute->info.entry_point ? compute->info.entry_point : "the kernel";

   if (!group_size[0] || !group_size[1] || !group_size[2]) {
      say(why, why_size, "a threadgroup of zero threads");
      return -1;
   }
   /* a threadgroup buffer the kernel takes needs a length, which only the dispatch can give */
   unsigned variable_shared = ALIGN_POT(compute->info.imageblock_pixel_bytes * group_size[0] *
                                        group_size[1], 16);
   for (unsigned k = 0; k < 32; k++) {
      if (!(compute->info.threadgroup_buffers & (1u << k)))
         continue;
      if (compute->threadgroup_len[k] == 0) {
         say(why, why_size, "%s takes a threadgroup buffer at index %u whose size only the "
                            "dispatch can give (Metal's -setThreadgroupMemoryLength:atIndex:), "
                            "and none was given", name, k);
         return -1;
      }
      variable_shared += ALIGN_POT(compute->threadgroup_len[k], 16);
   }

   /* a dispatch of threads the groups do not divide (Metal's -dispatchThreads:): the partial-group
    * variant, its count given in a constant buffer at the first index past every one the kernel
    * binds (as air_metal.c) */
   bool guarded = false;
   int grid_slot = -1;
   for (unsigned i = 0; i < 3; i++)
      if (compute->grid_threads[i] && compute->grid_threads[i] != groups[i] * group_size[i])
         guarded = true;
   if (guarded) {
      for (unsigned i = 0; i < 3; i++) {
         if (compute->grid_threads[i] == 0 || compute->grid_threads[i] > groups[i] * group_size[i] ||
             compute->grid_threads[i] <= (groups[i] - 1) * group_size[i]) {
            say(why, why_size, "%ux%ux%u threads are not covered by %ux%ux%u groups of %ux%ux%u "
                               "with the last one partial", compute->grid_threads[0],
                compute->grid_threads[1], compute->grid_threads[2], groups[0], groups[1],
                groups[2], group_size[0], group_size[1], group_size[2]);
            return -1;
         }
      }
      unsigned slot = 0;
      for (unsigned r = 0; r < compute->info.num_resources; r++)
         if (compute->info.resources[r].kind == AIR_RESOURCE_CONSTANT_BUFFER)
            slot = MAX2(slot, compute->info.resources[r].index + 1);
      /* the module's constant data sits at AIR_CONSTANT_DATA_UBO: the threads' slot must not take it */
      if (slot >= AIR_SYSVAL_UBO) {
         say(why, why_size, "%s binds constant buffers up to index %u, which leaves none of the "
                            "%u for the threads of a dispatch whose last groups are partial",
             name, slot - 1, (unsigned)PIPE_MAX_CONSTANT_BUFFERS);
         return -1;
      }
      grid_slot = (int)slot;
   }

   if (!compute_state_for(compute, group_size, grid_slot, guarded, why, why_size))
      return -1;

   struct pipe_shader_buffer sb[PIPE_MAX_SHADER_BUFFERS] = { 0 };
   unsigned num_ssbo = 0, writable = 0;
   struct pipe_constant_buffer cb[PIPE_MAX_CONSTANT_BUFFERS] = { 0 };
   unsigned num_ubo = 0;
   struct pipe_sampler_view *views[PIPE_MAX_SHADER_SAMPLER_VIEWS] = { 0 };
   struct pipe_image_view images[PIPE_MAX_SHADER_IMAGES] = { 0 };
   void *samplers[PIPE_MAX_SAMPLERS] = { 0 };
   unsigned num_views = 0, num_images = 0, num_samplers = 0;

   for (unsigned i = 0; i < compute->info.num_resources; i++) {
      const struct air_resource *r = &compute->info.resources[i];
      if (r->unused)
         continue;
      if (r->kind != AIR_RESOURCE_DEVICE_BUFFER && r->kind != AIR_RESOURCE_CONSTANT_BUFFER)
         continue;
      struct rwa_buffer *b = r->index < bindings->buffer_count ? bindings->buffers[r->index] : NULL;
      if (!b) {
         say(why, why_size, "%s needs a buffer at index %u, and nothing is bound there", name, r->index);
         return -1;
      }
      size_t off = 0;
      if (table && r->index < table_count && table[r->index].buffer == b)
         off = table[r->index].offset;
      if (r->kind == AIR_RESOURCE_DEVICE_BUFFER) {
         if (r->index >= ARRAY_SIZE(sb)) {
            say(why, why_size, "%s binds a buffer at index %u, past the %u slots", name, r->index,
                (unsigned)ARRAY_SIZE(sb));
            return -1;
         }
         if (off % device->ssbo_offset_align) {
            say(why, why_size, "buffer %u is bound at offset %zu, which the GPU cannot write from "
                               "(a multiple of %u is needed)", r->index, off, device->ssbo_offset_align);
            return -1;
         }
         sb[r->index].buffer = b->res;
         sb[r->index].buffer_offset = (unsigned)off;
         sb[r->index].buffer_size = (unsigned)(b->size - MIN2(b->size, off));
         if (r->write) {
            writable |= 1u << r->index;
            b->gpu_written = true;
         }
         num_ssbo = MAX2(num_ssbo, r->index + 1);
      } else {
         if (r->index >= ARRAY_SIZE(cb)) {
            say(why, why_size, "%s binds a constant buffer at index %u, past the %u slots", name,
                r->index, (unsigned)ARRAY_SIZE(cb));
            return -1;
         }
         if (off % device->ubo_offset_align) {
            say(why, why_size, "constant buffer %u is bound at offset %zu, which the GPU cannot "
                               "read from (a multiple of %u is needed)", r->index, off,
                device->ubo_offset_align);
            return -1;
         }
         cb[r->index].buffer = b->res;
         cb[r->index].buffer_offset = (unsigned)off;
         cb[r->index].buffer_size = (unsigned)(b->size - MIN2(b->size, off));
         num_ubo = MAX2(num_ubo, r->index + 1);
      }
   }

   /* textures, images and samplers, each at the index the shader declares (as bind_stage in
    * air_metal.c): a texture is a sampler view, a writable one an image view, and a sampler is a
    * state the shader's own word made, or the API one bound at that index */
   for (unsigned i = 0; i < compute->info.num_resources; i++) {
      const struct air_resource *r = &compute->info.resources[i];
      if (r->unused)
         continue;
      if (r->kind == AIR_RESOURCE_TEXTURE || r->kind == AIR_RESOURCE_IMAGE) {
         unsigned src = r->alias ? r->alias_of : r->index;
         struct rwa_texture *t = src < bindings->texture_count ? bindings->textures[src] : NULL;
         if (!t) {
            say(why, why_size, "%s reads texture %u, and nothing is bound there", name, src);
            return -1;
         }
         surface_use(t);
         if (r->kind == AIR_RESOURCE_IMAGE && r->write)
            surface_wrote_all(t);
         if (r->kind == AIR_RESOURCE_TEXTURE) {
            /* made once and kept with the texture: a view of it serves every kernel that samples it */
            if (!t->view) {
               struct pipe_sampler_view tmpl = { 0 };
               texture_view_template(&tmpl, t);
               t->view = pipe->create_sampler_view(pipe, t->res, &tmpl);
               if (!t->view) {
                  say(why, why_size, "%s would not make a sampler view of texture %u",
                      device->screen->get_name(device->screen), src);
                  return -1;
               }
            }
            views[r->index] = t->view;
            num_views = MAX2(num_views, r->index + 1);
         } else {
            unsigned access = (r->read ? PIPE_IMAGE_ACCESS_READ : 0) |
                              (r->write ? PIPE_IMAGE_ACCESS_WRITE : 0);
            images[r->index] = (struct pipe_image_view){
               .resource = t->res,
               .format = t->fmt->pipe,
               .access = access,
               .shader_access = access,
               .u.tex.level = 0,
               .u.tex.first_layer = 0,
               .u.tex.last_layer = util_max_layer(t->res, 0),
            };
            num_images = MAX2(num_images, r->index + 1);
         }
      } else if (r->kind == AIR_RESOURCE_SAMPLER) {
         if (r->inline_sampler) {
            samplers[r->index] = compute->inline_cso[r->index];
         } else {
            struct rwa_sampler *sm = r->index < bindings->sampler_count ? bindings->samplers[r->index]
                                                                         : NULL;
            if (!sm) {
               say(why, why_size, "%s samples sampler %u, and nothing is bound there", name, r->index);
               return -1;
            }
            samplers[r->index] = (compute->shadow_samplers & (1u << r->index)) ? sm->cmp_cso : sm->cso;
         }
         num_samplers = MAX2(num_samplers, r->index + 1);
      }
   }

   const uint32_t threads[3] = {
      compute->grid_threads[0], compute->grid_threads[1], compute->grid_threads[2],
   };
   if (grid_slot >= 0) {
      cb[grid_slot].user_buffer = threads;
      cb[grid_slot].buffer_offset = 0;
      cb[grid_slot].buffer_size = sizeof(threads);
      num_ubo = MAX2(num_ubo, (unsigned)grid_slot + 1);
   }
   if (compute->cdata) {
      cb[AIR_CONSTANT_DATA_UBO].buffer = compute->cdata;
      cb[AIR_CONSTANT_DATA_UBO].buffer_offset = 0;
      cb[AIR_CONSTANT_DATA_UBO].buffer_size = compute->info.constant_data_size;
      num_ubo = MAX2(num_ubo, (unsigned)AIR_CONSTANT_DATA_UBO + 1);
   }
   /* the dispatch sizes and the threadgroup size, as a user buffer at AIR_SYSVAL_UBO (kept in this
    * frame until the launch below reads it) */
   unsigned sysval[AIR_SYSVAL_BYTES / 4] = { groups[0], groups[1], groups[2],
                                             group_size[0], group_size[1], group_size[2] };
   if (compute->sysval_used || compute->cso_sysval_used) {   /* only a kernel that reads a sysval binds the table */
      if (cb[AIR_SYSVAL_UBO].buffer) {
         say(why, why_size, "%s binds a constant buffer at index %u, where the system values are",
             compute->info.entry_point ? compute->info.entry_point : "the kernel", AIR_SYSVAL_UBO);
         return -1;
      }
      cb[AIR_SYSVAL_UBO].user_buffer = sysval;
      cb[AIR_SYSVAL_UBO].buffer_size = AIR_SYSVAL_BYTES;
      num_ubo = MAX2(num_ubo, (unsigned)AIR_SYSVAL_UBO + 1);
   }

   pipe->bind_compute_state(pipe, compute->cso);
   if (num_ssbo)
      pipe->set_shader_buffers(pipe, MESA_SHADER_COMPUTE, 0, num_ssbo, sb, writable);
   for (unsigned i = 0; i < num_ubo; i++)
      pipe->set_constant_buffer(pipe, MESA_SHADER_COMPUTE, i,
                                cb[i].buffer || cb[i].user_buffer ? &cb[i] : NULL);
   if (num_views)
      pipe->set_sampler_views(pipe, MESA_SHADER_COMPUTE, 0, num_views, 0, views);
   if (num_images)
      pipe->set_shader_images(pipe, MESA_SHADER_COMPUTE, 0, num_images, 0, images);
   if (num_samplers)
      pipe->bind_sampler_states(pipe, MESA_SHADER_COMPUTE, 0, num_samplers, samplers);

   struct pipe_grid_info grid = {
      .work_dim = 3,
      .block = { group_size[0], group_size[1], group_size[2] },
      .grid = { groups[0], groups[1], groups[2] },
      .variable_shared_mem = variable_shared,
   };
   pipe->launch_grid(pipe, &grid);
   int rc = draws_wait ? wait_for_gpu(device, "dispatch", why, why_size) : 0;
   rwa_reset_bound_state(device);

   /* take the bindings back: nothing bound after the dispatch is read by a later one by accident */
   if (num_ssbo)
      pipe->set_shader_buffers(pipe, MESA_SHADER_COMPUTE, 0, num_ssbo, NULL, 0);
   for (unsigned i = 0; i < num_ubo; i++)
      pipe->set_constant_buffer(pipe, MESA_SHADER_COMPUTE, i, NULL);
   if (num_views)
      pipe->set_sampler_views(pipe, MESA_SHADER_COMPUTE, 0, 0, num_views, NULL);
   if (num_images)
      pipe->set_shader_images(pipe, MESA_SHADER_COMPUTE, 0, 0, num_images, NULL);
   if (num_samplers)
      pipe->bind_sampler_states(pipe, MESA_SHADER_COMPUTE, 0, num_samplers, NULL);
   return rc;
}

int
rwa_dispatch(struct rwa_compute *compute, const struct rwa_bindings *bindings,
             const unsigned groups[3], const unsigned group_size[3], char *why, size_t why_size)
{
   return rwa_dispatch_buffers(compute, bindings, NULL, 0, groups, group_size, why, why_size);
}

int
rwa_finish(struct rwa_device *device, char *why, size_t why_size)
{
   rwa_flush_user_ubos(device);
   surfaces_write(device);
   rwa_unbind_graphics_resources(device);
   return wait_for_gpu(device, "outstanding work", why, why_size);
}

int
rwa_submit(struct rwa_device *device, void **out, char *why, size_t why_size)
{
   struct pipe_fence_handle *fence = NULL;
   int64_t t0 = os_time_get_nano();
   rwa_flush_user_ubos(device);
   surfaces_write(device);
   rwa_unbind_graphics_resources(device);
   device->pipe->flush(device->pipe, &fence, 0);
   finish_ms[0] += (os_time_get_nano() - t0) / 1e6;
   if (!fence) {
      say(why, why_size, "the GPU driver gave no fence for the command buffer");
      return -1;
   }
   *out = fence;
   return 0;
}

/* The screen's side only (panfrost_fence_finish: one syncobj wait), so that the context is free for the next frame. */
int
rwa_submit_wait(struct rwa_device *device, void *handle, char *why, size_t why_size)
{
   struct pipe_fence_handle *fence = handle;
   bool done = device->screen->fence_finish(device->screen, NULL, fence, 5000000000ull);
   device->screen->fence_reference(device->screen, &fence, NULL);
   if (!done) {
      say(why, why_size, "the GPU did not finish the command buffer within five seconds");
      return -1;
   }
   return 0;
}

void
rwa_threadgroup_memory(struct rwa_compute *compute, unsigned bytes)
{
   rwa_threadgroup_memory_at(compute, 0, bytes);
}

void
rwa_threadgroup_memory_at(struct rwa_compute *compute, unsigned index, unsigned bytes)
{
   if (index < 32)
      compute->threadgroup_len[index] = bytes;
}

void
rwa_grid_threads(struct rwa_compute *compute, const unsigned threads[3])
{
   for (unsigned i = 0; i < 3; i++)
      compute->grid_threads[i] = threads ? threads[i] : 0;
}


/* -- function constants: rwa_constants_register ------------------------------------------- */

/* as air_metal.c: the values a driver registered for a module's bytes, looked up when the module is
 * translated (a constant the list does not name is undefined and reads as zero) */
struct registered_constants {
   const uint8_t *bitcode;
   size_t size;
   unsigned count;
   struct rwa_constant *values;
};
static simple_mtx_t registered_lock = SIMPLE_MTX_INITIALIZER;
static struct registered_constants *registered;
static unsigned num_registered;

void
rwa_constants_register(const void *bitcode, size_t size, const struct rwa_constant *values,
                       unsigned count)
{
   if (!bitcode || !size)
      return;
   simple_mtx_lock(&registered_lock);
   struct registered_constants *r = NULL;
   for (unsigned i = 0; i < num_registered && !r; i++)
      if (registered[i].bitcode == bitcode)
         r = &registered[i];
   if (!r) {
      struct registered_constants *grown =
         realloc(registered, (num_registered + 1) * sizeof(*registered));
      if (!grown) {
         simple_mtx_unlock(&registered_lock);
         return;
      }
      registered = grown;
      r = &registered[num_registered++];
   } else {
      free(r->values);
   }
   r->bitcode = bitcode;
   r->size = size;
   r->count = count;
   r->values = count ? malloc(count * sizeof(*values)) : NULL;
   if (count && !r->values)
      r->count = 0;
   else if (count)
      memcpy(r->values, values, count * sizeof(*values));
   simple_mtx_unlock(&registered_lock);
}

/* air_module_function_constants, with the values a driver registered for these bytes put in */
/* rodin: the function constants registered for this bitcode, folded into the translation cache's key */
static void
registered_constants_fold(const void *bitcode, uint64_t *h1, uint64_t *h2)
{
   const uint8_t *p = bitcode;
   simple_mtx_lock(&registered_lock);
   for (unsigned r = 0; r < num_registered; r++) {
      const struct registered_constants *reg = &registered[r];
      if (p < reg->bitcode || p >= reg->bitcode + reg->size)
         continue;
      for (unsigned k = 0; k < reg->count; k++) {
         const struct rwa_constant *c = &reg->values[k];
         uint32_t head[2] = { c->index, c->size };
         const unsigned char *parts[2] = { (const unsigned char *)head, c->bytes };
         size_t lens[2] = { sizeof(head), MIN2(c->size, sizeof(c->bytes)) };
         for (unsigned j = 0; j < 2; j++)
            for (size_t i = 0; i < lens[j]; i++) {
               *h1 = (*h1 ^ parts[j][i]) * 0x100000001b3ull;
               *h2 = (*h2 ^ parts[j][i]) * 0x100000001b3ull;
               *h2 ^= *h2 >> 29;
            }
      }
      *h1 ^= 0x9e3779b97f4a7c15ull * (reg->count + 1);
      break;
   }
   simple_mtx_unlock(&registered_lock);
}

static unsigned
module_constants(void *mem_ctx, const void *bitcode, size_t size,
                 struct air_constant_value **out)
{
   unsigned n = air_module_function_constants(mem_ctx, bitcode, size, out);
   const uint8_t *p = bitcode;
   simple_mtx_lock(&registered_lock);
   for (unsigned r = 0; r < num_registered; r++) {
      const struct registered_constants *reg = &registered[r];
      if (p < reg->bitcode || p >= reg->bitcode + reg->size)
         continue;
      for (unsigned i = 0; i < n; i++) {
         struct air_constant_value *v = &(*out)[i];
         const struct rwa_constant *given = NULL;
         for (unsigned k = 0; k < reg->count; k++)
            if (reg->values[k].index == v->index)
               given = &reg->values[k];
         if (!given) {
            v->undefined = true;
            continue;
         }
         uint64_t words[4] = { 0 };
         memcpy(words, given->bytes, MIN2(given->size, sizeof(words)));
         v->bits = words[0];
         memcpy(v->more, &words[1], sizeof(v->more));
         v->undefined = false;
      }
      break;
   }
   simple_mtx_unlock(&registered_lock);
   return n;
}

void
rwa_linked_register(const void *bitcode, size_t size, const struct rwa_linked_function *fns,
                    unsigned count)
{
   STUB("rwa_linked_register");
}

void
rwa_stage_in_register(const void *bitcode, size_t size, const struct rwa_stage_in *stage_in)
{
   STUB("rwa_stage_in_register");
}

/* ---- stubs: everything the compute slice does not bind yet ---------------------------------- */

/* One texture, made from a descriptor (surface_id 0) or over an IOSurface's memory through the
 * kernel (surface_id > 0: the same import as freedreno's, with the ID where a dmabuf fd goes). */
static struct rwa_texture *
texture_make(struct rwa_device *device, const struct rwa_texture_shape *shape, int surface_id,
             unsigned offset, unsigned row_bytes, char *why, size_t why_size)
{
   if (!shape) {
      say(why, why_size, "a texture with no descriptor");
      return NULL;
   }
   const struct rwa_pixel_format *fmt = pixel_format(shape->pixel_format);
   if (!fmt) {
      say_pixel_format(why, why_size, shape->pixel_format);
      return NULL;
   }
   if (shape->sample_count > 1) {
      say(why, why_size, "a texture of %u samples: the multisample textures of this panfrost "
                         "slice are not bound yet", shape->sample_count);
      return NULL;
   }
   /* a format the GPU cannot sample is refused by name here, not by a failed resource create */
   if (!device->screen->is_format_supported(device->screen, fmt->pipe, PIPE_TEXTURE_2D, 0, 0,
                                            PIPE_BIND_SAMPLER_VIEW)) {
      say(why, why_size, "%s cannot sample %s (%s)", device->screen->get_name(device->screen),
          fmt->name, util_format_short_name(fmt->pipe));
      return NULL;
   }
   unsigned w = shape->width ? shape->width : 1;
   unsigned h = shape->height ? shape->height : 1;
   unsigned d = shape->depth ? shape->depth : 1;
   unsigned layers = shape->array_length ? shape->array_length : 1;
   unsigned mips = shape->mip_levels ? shape->mip_levels : 1;

   enum pipe_texture_target target;
   unsigned array_size = 1;
   switch (shape->type) {
   case RWA_TYPE_1D:
      target = PIPE_TEXTURE_1D;
      h = d = 1;
      break;
   case RWA_TYPE_1D_ARRAY:
      target = PIPE_TEXTURE_1D_ARRAY;
      h = d = 1;
      array_size = layers;
      break;
   case RWA_TYPE_2D:
      target = PIPE_TEXTURE_2D;
      d = 1;
      break;
   case RWA_TYPE_2D_ARRAY:
      target = PIPE_TEXTURE_2D_ARRAY;
      d = 1;
      array_size = layers;
      break;
   case RWA_TYPE_CUBE:
   case RWA_TYPE_CUBE_ARRAY:
      if (w != h || d != 1) {
         say(why, why_size, "a cube texture of %ux%ux%u: a cube's faces are square", w, h, d);
         return NULL;
      }
      target = shape->type == RWA_TYPE_CUBE ? PIPE_TEXTURE_CUBE : PIPE_TEXTURE_CUBE_ARRAY;
      array_size = 6 * (shape->type == RWA_TYPE_CUBE ? 1 : layers);
      break;
   case RWA_TYPE_3D:
      target = PIPE_TEXTURE_3D;
      break;
   default:
      say(why, why_size, "texture type %u is not one this panfrost slice makes (1D, 1D array, "
                         "2D, 2D array and 3D are)", shape->type);
      return NULL;
   }

   struct pipe_resource templ = {
      .target = target,
      .format = fmt->pipe,
      .width0 = w,
      .height0 = h,
      .depth0 = d,
      .array_size = array_size,
      .last_level = mips - 1,
      .bind = PIPE_BIND_SAMPLER_VIEW,
      /* rodin: not one of OSMesa's full-screen targets, which rodin-linear-target.patch makes linear */
      .flags = PIPE_RESOURCE_FLAG_FRONTEND_PRIV,
   };
   if (util_format_is_depth_or_stencil(fmt->pipe)) {
      templ.bind |= PIPE_BIND_DEPTH_STENCIL;
   } else if (!util_format_is_compressed(fmt->pipe)) {
      if ((shape->usage & RWA_USAGE_RENDER_TARGET) ||
          (mips > 1 && surface_id <= 0 && !util_format_is_pure_integer(fmt->pipe) &&
           device->screen->is_format_supported(device->screen, fmt->pipe, target, 0, 0,
                                               PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET)))
         templ.bind |= PIPE_BIND_RENDER_TARGET;
      if (shape->usage & RWA_USAGE_SHADER_WRITE)
         templ.bind |= PIPE_BIND_SHADER_IMAGE;
   }
   if (util_format_is_compressed(fmt->pipe))
      templ.bind &= ~(PIPE_BIND_RENDER_TARGET | PIPE_BIND_SHADER_IMAGE);

   struct rwa_texture *texture = calloc(1, sizeof(*texture));
   if (!texture) {
      say(why, why_size, "out of memory for a texture");
      return NULL;
   }
   texture->device = device;
   texture->fmt = fmt;
   texture->shape = *shape;

   if (surface_id > 0) {
      /* the import takes one plane of one image: the IOSurface's own shape, nothing else */
      if (mips != 1 || layers != 1 || d != 1 || shape->type != RWA_TYPE_2D || row_bytes == 0) {
         say(why, why_size, "an IOSurface is one 2D plane of one mip level, with a row pitch; "
                            "%ux%u %s with %u levels and %u slices is not that", w, h,
             fmt->name, mips, layers);
         free(texture);
         return NULL;
      }
      struct winsys_handle whandle = {
         .type = WINSYS_HANDLE_TYPE_FD,
         .handle = (unsigned)surface_id,
         .offset = offset,
         .stride = row_bytes,
         /* an IOSurface is linear: the modifier says so (DRM_FORMAT_MOD_LINEAR is 0), not AFBC or tiling */
         .modifier = 0,
      };
      texture->res = device->screen->resource_from_handle(device->screen, &templ, &whandle,
                                                          PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE);
      if (!texture->res) {
         say(why, why_size, "the kernel would not give the GPU IOSurface %d as a %ux%u %s with "
                            "%u bytes a row from offset %u", surface_id, w, h, fmt->name,
             row_bytes, offset);
         free(texture);
         return NULL;
      }
      surface_join(texture, surface_id);
      return texture;
   }

   texture->res = device->screen->resource_create(device->screen, &templ);
   if (!texture->res) {
      say(why, why_size, "the GPU driver would not allocate a %ux%ux%u %s of %s", w, h, d,
          target == PIPE_TEXTURE_3D ? "3D texture" : "texture", fmt->name);
      free(texture);
      return NULL;
   }
   return texture;
}

struct rwa_texture *
rwa_texture_create(struct rwa_device *device, const struct rwa_texture_shape *shape, char *why,
                   size_t why_size)
{
   return texture_make(device, shape, 0, 0, 0, why, why_size);
}

void
rwa_texture_destroy(struct rwa_texture *texture)
{
   if (!texture)
      return;
   rwa_scrub_texture(texture->device, texture->view, texture->res);
   pipe_sampler_view_reference(&texture->view, NULL);
   pipe_resource_reference(&texture->res, NULL);
   surface_leave(texture);
   free(texture);
}

struct rwa_texture *
rwa_texture_view(struct rwa_texture *of, unsigned mtl_format, char *why, size_t why_size)
{
   const struct rwa_pixel_format *fmt = pixel_format(mtl_format);
   if (!of || !fmt) {
      if (fmt == NULL)
         say_pixel_format(why, why_size, mtl_format);
      else
         say(why, why_size, "a view of no texture");
      return NULL;
   }
   if (util_format_get_blocksize(fmt->pipe) != util_format_get_blocksize(of->res->format) ||
       util_format_get_blockwidth(fmt->pipe) != util_format_get_blockwidth(of->res->format) ||
       util_format_get_blockheight(fmt->pipe) != util_format_get_blockheight(of->res->format)) {
      say(why, why_size, "a view in %s of a texture whose texels are another size", fmt->name);
      return NULL;
   }
   struct rwa_texture *t = calloc(1, sizeof(*t));
   if (!t)
      return NULL;
   *t = *of;
   t->view = NULL;
   t->res = NULL;
   pipe_resource_reference(&t->res, of->res);
   if (t->surface)
      t->surface->refs++;
   t->fmt = fmt;
   t->shape.pixel_format = mtl_format;
   return t;
}

struct rwa_texture *
rwa_texture_from_surface(struct rwa_device *device, const struct rwa_texture_shape *shape,
                         int surface_id, unsigned offset, unsigned row_bytes, char *why,
                         size_t why_size)
{
   if (surface_id <= 0) {
      say(why, why_size, "IOSurface %d is not a surface: an ID of zero is what a surface that "
                         "was never made shareable answers", surface_id);
      return NULL;
   }
   return texture_make(device, shape, surface_id, offset, row_bytes, why, why_size);
}

static bool
region_for_level(const struct pipe_resource *res, unsigned level, const unsigned origin[3],
                 const unsigned size[3], unsigned *out_w, unsigned *out_h,
                 char *why, size_t why_size)
{
   if (level > res->last_level) {
      say(why, why_size, "mip level %u of a texture with %u levels", level, res->last_level + 1);
      return false;
   }
   unsigned mip_w = u_minify(res->width0, level);
   unsigned mip_h = u_minify(res->height0, level);
   unsigned w = size[0], h = size[1];
   if (w == 0 || h == 0) {
      *out_w = *out_h = 0;
      return true;
   }
   if (origin[0] >= mip_w || origin[1] >= mip_h) {
      say(why, why_size, "region at (%u, %u) starts outside %ux%u mip %u", origin[0], origin[1],
          mip_w, mip_h, level);
      return false;
   }
   unsigned bw = util_format_get_blockwidth(res->format);
   unsigned bh = util_format_get_blockheight(res->format);
   if (bw > 1 || bh > 1) {
      if (origin[0] % bw != 0 || origin[1] % bh != 0) {
         say(why, why_size, "compressed region origin (%u, %u) is not %ux%u-block aligned",
             origin[0], origin[1], bw, bh);
         return false;
      }
      unsigned max_w = align(mip_w - origin[0], bw);
      unsigned max_h = align(mip_h - origin[1], bh);
      if (w > max_w || h > max_h) {
         say(why, why_size, "compressed region %ux%u at (%u, %u) exceeds %ux%u mip %u",
             w, h, origin[0], origin[1], mip_w, mip_h, level);
         return false;
      }
      w = MIN2(w, mip_w - origin[0]);
      h = MIN2(h, mip_h - origin[1]);
   } else if (w > mip_w - origin[0] || h > mip_h - origin[1]) {
      say(why, why_size, "region %ux%u at (%u, %u) exceeds %ux%u mip %u",
          w, h, origin[0], origin[1], mip_w, mip_h, level);
      return false;
   }
   *out_w = w;
   *out_h = h;
   return true;
}

/* The texel copy both ways: the transfer box is (origin, size) with the layer as z for an array
 * (Gallium's box for an array is its slice) and the depth as z for a 3D texture. */
static int
texture_copy_texels(struct rwa_texture *texture, unsigned level, unsigned layer,
                    const unsigned origin[3], const unsigned size[3], uint8_t *bytes,
                    size_t stride, bool write, char *why, size_t why_size)
{
   struct pipe_context *pipe = texture->device->pipe;
   surface_use(texture);
   struct pipe_resource *res = texture->res;
   if (res->nr_samples > 1) {
      say(why, why_size, "a multisample texture cannot be read or written by texel");
      return -1;
   }
   if (util_format_is_depth_or_stencil(res->format)) {
      say(why, why_size, "a depth or stencil texture has no texel to give: rwa_depth_read "
                         "answers for it");
      return -1;
   }
   unsigned w = 0, h = 0;
   if (!region_for_level(res, level, origin, size, &w, &h, why, why_size))
      return -1;
   bool is3d = res->target == PIPE_TEXTURE_3D;
   unsigned z = is3d ? origin[2] : layer;
   unsigned depth = is3d ? size[2] : 1;
   if (w == 0 || h == 0 || depth == 0)
      return 0;
   if (write)
      surface_wrote(texture, origin[0], origin[1], origin[0] + w, origin[1] + h);
   size_t row_bytes = util_format_get_stride(res->format, w);
   unsigned rows = util_format_get_nblocksy(res->format, h);
   if (stride == 0)
      stride = row_bytes;
   if (stride < row_bytes) {
      say(why, why_size, "a stride of %zu bytes for a row of %zu", stride, row_bytes);
      return -1;
   }
   size_t image_stride = stride * rows;
   struct pipe_transfer *xfer = NULL;
   uint8_t *map = pipe_texture_map_3d(pipe, res, level, write ? PIPE_MAP_WRITE : PIPE_MAP_READ,
                                      origin[0], origin[1], z, w, h, depth, &xfer);
   if (!map || !xfer) {
      say(why, why_size, "the GPU would not map the texture for a %s", write ? "write" : "read");
      return -1;
   }
   for (unsigned k = 0; k < depth; k++)
      for (unsigned y = 0; y < rows; y++) {
         uint8_t *t = map + (size_t)k * xfer->layer_stride + (size_t)y * xfer->stride;
         uint8_t *b = bytes + (size_t)k * image_stride + (size_t)y * stride;
         if (write)
            memcpy(t, b, row_bytes);
         else
            memcpy(b, t, row_bytes);
      }
   pipe_texture_unmap(pipe, xfer);
   return 0;
}

int
rwa_texture_write(struct rwa_texture *texture, unsigned level, unsigned layer,
                  const unsigned origin[3], const unsigned size[3], const void *bytes,
                  size_t stride, char *why, size_t why_size)
{
   if (!texture) {
      say(why, why_size, "a write to no texture");
      return -1;
   }
   return texture_copy_texels(texture, level, layer, origin, size, (uint8_t *)bytes, stride,
                              true, why, why_size);
}

int
rwa_texture_read(struct rwa_texture *texture, unsigned level, unsigned layer,
                 const unsigned origin[3], const unsigned size[3], void *bytes, size_t stride,
                 char *why, size_t why_size)
{
   if (!texture) {
      say(why, why_size, "a read of no texture");
      return -1;
   }
   return texture_copy_texels(texture, level, layer, origin, size, bytes, stride, false, why,
                              why_size);
}

/* The depth (and stencil) of a texel, unpacked from the four depth formats the panfrost slice
 * reads: Z32_FLOAT, Z32_FLOAT_S8X24_UINT, Z16_UNORM and Z24_UNORM_S8_UINT. Depth is written to
 * `depth` and stencil to `stencil` when it is not NULL, one value per texel, x fastest. */
int
rwa_depth_read(struct rwa_texture *texture, unsigned level, unsigned layer,
               const unsigned origin[3], const unsigned size[3], float *depth, uint8_t *stencil,
               char *why, size_t why_size)
{
   if (!texture) {
      say(why, why_size, "a depth read of no texture");
      return -1;
   }
   struct pipe_context *pipe = texture->device->pipe;
   struct pipe_resource *res = texture->res;
   enum pipe_format f = res->format;
   if (f != PIPE_FORMAT_Z32_FLOAT && f != PIPE_FORMAT_Z32_FLOAT_S8X24_UINT &&
       f != PIPE_FORMAT_Z16_UNORM && f != PIPE_FORMAT_Z24_UNORM_S8_UINT) {
      say(why, why_size, "%s is not one of the depth formats panfrost reads", util_format_short_name(f));
      return -1;
   }
   if (res->nr_samples > 1) {
      say(why, why_size, "a multisample depth texture cannot be read");
      return -1;
   }
   bool is3d = res->target == PIPE_TEXTURE_3D;
   unsigned z = is3d ? origin[2] : layer;
   unsigned depth_n = is3d ? size[2] : 1;
   struct pipe_transfer *xfer = NULL;
   uint8_t *map = pipe_texture_map_3d(pipe, res, level, PIPE_MAP_READ, origin[0], origin[1], z,
                                      size[0], size[1], depth_n, &xfer);
   if (!map || !xfer) {
      say(why, why_size, "the GPU would not map the depth texture for a read");
      return -1;
   }
   unsigned bpt = util_format_get_blocksize(f);
   for (unsigned k = 0; k < depth_n; k++)
      for (unsigned y = 0; y < size[1]; y++)
         for (unsigned x = 0; x < size[0]; x++) {
            const uint8_t *t = map + (size_t)k * xfer->layer_stride + (size_t)y * xfer->stride +
                               (size_t)x * bpt;
            size_t idx = ((size_t)k * size[1] + y) * size[0] + x;
            float d = 0.0f;
            uint8_t s = 0;
            if (f == PIPE_FORMAT_Z32_FLOAT) {
               memcpy(&d, t, 4);
            } else if (f == PIPE_FORMAT_Z32_FLOAT_S8X24_UINT) {
               memcpy(&d, t, 4);
               s = t[4];
            } else if (f == PIPE_FORMAT_Z16_UNORM) {
               uint16_t v;
               memcpy(&v, t, 2);
               d = v / 65535.0f;
            } else {
               uint32_t v;
               memcpy(&v, t, 4);
               d = (v & 0xffffff) / 16777215.0f;
               s = (uint8_t)(v >> 24);
            }
            depth[idx] = d;
            if (stencil)
               stencil[idx] = s;
         }
   pipe_texture_unmap(pipe, xfer);
   return 0;
}

int
rwa_module_textures(struct rwa_device *device, const void *bitcode, size_t size, const char *entry,
                    struct rwa_texture_decl *out, unsigned max, unsigned *count, char *why,
                    size_t why_size)
{
   STUB("rwa_module_textures");
   say(why, why_size, "textures are not implemented on panfrost yet");
   return -1;
}

/* The sample-call sampler: Metal's descriptor as a Gallium state (air_metal.c's
 * sampler_state_from_metal, for the same enums). compare_function only matters to sample_compare,
 * which this slice does not bind, so it is not read here. */
struct rwa_sampler *
rwa_sampler_create(struct rwa_device *device, const struct rwa_sampler_state *state, char *why,
                   size_t why_size)
{
   static const unsigned wrap[] = {
      [RWA_ADDRESS_CLAMP_TO_EDGE] = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
      [RWA_ADDRESS_MIRROR_CLAMP_TO_EDGE] = PIPE_TEX_WRAP_MIRROR_CLAMP_TO_EDGE,
      [RWA_ADDRESS_REPEAT] = PIPE_TEX_WRAP_REPEAT,
      [RWA_ADDRESS_MIRROR_REPEAT] = PIPE_TEX_WRAP_MIRROR_REPEAT,
      [RWA_ADDRESS_CLAMP_TO_ZERO] = PIPE_TEX_WRAP_CLAMP_TO_BORDER,
      [RWA_ADDRESS_CLAMP_TO_BORDER] = PIPE_TEX_WRAP_CLAMP_TO_BORDER,
   };
   static const unsigned mip[] = {
      [RWA_MIP_NOT_MIPMAPPED] = PIPE_TEX_MIPFILTER_NONE,
      [RWA_MIP_NEAREST] = PIPE_TEX_MIPFILTER_NEAREST,
      [RWA_MIP_LINEAR] = PIPE_TEX_MIPFILTER_LINEAR,
   };
   for (unsigned i = 0; i < 3; i++)
      if (state->address[i] >= ARRAY_SIZE(wrap)) {
         say(why, why_size, "address mode %u is not one of MTLSamplerAddressMode's six",
             state->address[i]);
         return NULL;
      }
   if (state->min_filter > RWA_FILTER_LINEAR || state->mag_filter > RWA_FILTER_LINEAR ||
       state->mip_filter > RWA_MIP_LINEAR) {
      say(why, why_size, "a filter of %u, %u or %u that this panfrost slice does not bind",
          state->min_filter, state->mag_filter, state->mip_filter);
      return NULL;
   }
   if (state->max_anisotropy > 16 || !(state->lod_min <= state->lod_max)) {
      say(why, why_size, "a maxAnisotropy of %u or a LOD clamp of [%g, %g] that Metal does not "
                         "allow", state->max_anisotropy, (double)state->lod_min,
          (double)state->lod_max);
      return NULL;
   }

   struct rwa_sampler *sampler = calloc(1, sizeof(*sampler));
   if (!sampler) {
      say(why, why_size, "out of memory for a sampler");
      return NULL;
   }
   sampler->device = device;
   struct pipe_sampler_state st = {
      .wrap_s = wrap[state->address[0]],
      .wrap_t = wrap[state->address[1]],
      .wrap_r = wrap[state->address[2]],
      .min_img_filter = state->min_filter == RWA_FILTER_LINEAR ? PIPE_TEX_FILTER_LINEAR
                                                               : PIPE_TEX_FILTER_NEAREST,
      .mag_img_filter = state->mag_filter == RWA_FILTER_LINEAR ? PIPE_TEX_FILTER_LINEAR
                                                               : PIPE_TEX_FILTER_NEAREST,
      .min_mip_filter = mip[state->mip_filter],
      .min_lod = state->lod_min,
      .max_lod = state->lod_max,
      .max_anisotropy = state->max_anisotropy ? state->max_anisotropy : 1,
      .unnormalized_coords = !state->normalized_coordinates,
   };
   sampler->cso = device->pipe->create_sampler_state(device->pipe, &st);
   /* Gallium puts the comparison in the sampler, Metal in the instruction: the comparing state
    * is the same object with compare_mode on, bound where the shader's shadow instructions sample
    * (rwa_dispatch_buffers picks it). MTLCompareFunction: 0 Never, 1 Less, 2 Equal, 3 LessEqual,
    * 4 Greater, 5 NotEqual, 6 GreaterEqual, 7 Always. */
   static const unsigned compare[] = {
      PIPE_FUNC_NEVER, PIPE_FUNC_LESS, PIPE_FUNC_EQUAL, PIPE_FUNC_LEQUAL, PIPE_FUNC_GREATER,
      PIPE_FUNC_NOTEQUAL, PIPE_FUNC_GEQUAL, PIPE_FUNC_ALWAYS,
   };
   if (state->compare_function >= ARRAY_SIZE(compare)) {
      say(why, why_size, "compare function %u is not one of MTLCompareFunction's eight",
          state->compare_function);
      goto fail;
   }
   st.compare_mode = PIPE_TEX_COMPARE_R_TO_TEXTURE;
   st.compare_func = compare[state->compare_function];
   sampler->cmp_cso = device->pipe->create_sampler_state(device->pipe, &st);
   if (!sampler->cso || !sampler->cmp_cso) {
      say(why, why_size, "the GPU driver would not make the sampler");
      goto fail;
   }
   return sampler;

fail:
   if (sampler->cso)
      device->pipe->delete_sampler_state(device->pipe, sampler->cso);
   if (sampler->cmp_cso)
      device->pipe->delete_sampler_state(device->pipe, sampler->cmp_cso);
   free(sampler);
   return NULL;
}

void
rwa_sampler_destroy(struct rwa_sampler *sampler)
{
   if (!sampler)
      return;
   rwa_scrub_sampler_cso(sampler->device, sampler->cso, sampler->cmp_cso);
   if (sampler->cso)
      sampler->device->pipe->delete_sampler_state(sampler->device->pipe, sampler->cso);
   if (sampler->cmp_cso)
      sampler->device->pipe->delete_sampler_state(sampler->device->pipe, sampler->cmp_cso);
   free(sampler);
}

int
rwa_module_argbufs(struct rwa_device *device, const void *bitcode, size_t size, const char *entry,
                   struct rwa_argbuf_layout *out, unsigned max, unsigned *count, char *why,
                   size_t why_size)
{
   STUB("rwa_module_argbufs");
   say(why, why_size, "argument buffers are not implemented on panfrost yet");
   return -1;
}

int
rwa_argbuf_encode_buffer(struct rwa_buffer *dest, size_t dest_offset, unsigned id,
                         struct rwa_buffer *buffer, size_t offset, char *why, size_t why_size)
{
   STUB("rwa_argbuf_encode_buffer");
   say(why, why_size, "argument buffers are not implemented on panfrost yet");
   return -1;
}

int
rwa_argbuf_encode_texture(struct rwa_buffer *dest, size_t dest_offset, unsigned id,
                          struct rwa_texture *texture, char *why, size_t why_size)
{
   STUB("rwa_argbuf_encode_texture");
   say(why, why_size, "argument buffers are not implemented on panfrost yet");
   return -1;
}

int
rwa_argbuf_encode_sampler(struct rwa_buffer *dest, size_t dest_offset, unsigned id,
                          struct rwa_sampler *sampler, char *why, size_t why_size)
{
   STUB("rwa_argbuf_encode_sampler");
   say(why, why_size, "argument buffers are not implemented on panfrost yet");
   return -1;
}

unsigned
rwa_argbuf_encoded_members(const struct rwa_buffer *dest, size_t dest_offset)
{
   STUB("rwa_argbuf_encoded_members");
   return 0;
}

unsigned
rwa_render_patch_vertices(const struct rwa_render *render)
{
   STUB("rwa_render_patch_vertices");
   return 0;
}

/* Slices are layers (box z) for array and cube textures and depth for 3D ones (air_metal.c). */
static unsigned
layer_or_z(const struct rwa_texture *t, unsigned slice, unsigned z)
{
   return t->res->target == PIPE_TEXTURE_3D ? z : slice;
}

/* Texture to texture: resource_copy_region when the two formats have the same block size (a copy of
 * bits, which is Metal's copy), a blit otherwise or for a multisample resolve. */
int
rwa_texture_copy(struct rwa_texture *src, unsigned src_slice, unsigned src_level,
                 const unsigned src_origin[3], const unsigned size[3], struct rwa_texture *dst,
                 unsigned dst_slice, unsigned dst_level, const unsigned dst_origin[3], char *why,
                 size_t why_size)
{
   struct pipe_context *pipe = src->device->pipe;
   surface_use(src);
   surface_use(dst);
   surface_wrote(dst, dst_origin[0], dst_origin[1], dst_origin[0] + size[0], dst_origin[1] + size[1]);
   enum pipe_format sf = src->res->format, df = dst->res->format;
   struct pipe_box box;

   if (src_level > src->res->last_level || dst_level > dst->res->last_level) {
      say(why, why_size, "a copy from level %u of %u to level %u of %u", src_level,
          src->res->last_level + 1, dst_level, dst->res->last_level + 1);
      return -1;
   }
   u_box_3d(src_origin[0], src_origin[1], layer_or_z(src, src_slice, src_origin[2]),
            size[0], size[1], MAX2(size[2], 1u), &box);
   if (util_format_get_blocksize(sf) == util_format_get_blocksize(df) &&
       util_format_get_blockwidth(sf) == util_format_get_blockwidth(df) &&
       util_format_get_blockheight(sf) == util_format_get_blockheight(df) &&
       MAX2(src->res->nr_samples, 1) == MAX2(dst->res->nr_samples, 1)) {
      pipe->resource_copy_region(pipe, dst->res, dst_level, dst_origin[0], dst_origin[1],
                                 layer_or_z(dst, dst_slice, dst_origin[2]), src->res,
                                 src_level, &box);
      rwa_reset_bound_state(src->device);
      return 0;
   }
   if (util_format_is_compressed(sf) || util_format_is_compressed(df)) {
      say(why, why_size, "a copy between compressed textures of different block shapes (%s and %s)",
          util_format_short_name(sf), util_format_short_name(df));
      return -1;
   }
   struct pipe_blit_info blit = { 0 };
   blit.src.resource = src->res;
   blit.src.format = sf;
   blit.src.level = src_level;
   blit.src.box = box;
   blit.dst.resource = dst->res;
   blit.dst.format = df;
   blit.dst.level = dst_level;
   u_box_3d(dst_origin[0], dst_origin[1], layer_or_z(dst, dst_slice, dst_origin[2]),
            size[0], size[1], MAX2(size[2], 1u), &blit.dst.box);
   blit.mask = PIPE_MASK_RGBA;
   blit.filter = PIPE_TEX_FILTER_NEAREST;
   pipe->blit(pipe, &blit);
   rwa_reset_bound_state(src->device);
   return 0;
}

int
rwa_buffer_copy(struct rwa_buffer *src, size_t src_offset, struct rwa_buffer *dst,
                size_t dst_offset, size_t size, char *why, size_t why_size)
{
   if (src_offset + size > src->size || dst_offset + size > dst->size) {
      say(why, why_size, "a copy of %zu bytes from offset %zu of %zu to offset %zu of %zu", size,
          src_offset, src->size, dst_offset, dst->size);
      return -1;
   }
   /* rodin: the copy is the CPU's (panfrost), in order with the draws before it only once those are done */
   if (wait_for_gpu(src->device, "work before a buffer copy", why, why_size) < 0)
      return -1;
   struct pipe_box box;
   u_box_1d((int)src_offset, (int)size, &box);
   src->device->pipe->resource_copy_region(src->device->pipe, dst->res, 0, (unsigned)dst_offset,
                                           0, 0, src->res, 0, &box);
   rwa_reset_bound_state(src->device);
   return 0;
}

int
rwa_buffer_fill(struct rwa_buffer *dst, size_t offset, size_t size, uint8_t value, char *why,
                size_t why_size)
{
   if (offset + size > dst->size) {
      say(why, why_size, "a fill of %zu bytes at offset %zu of %zu", size, offset, dst->size);
      return -1;
   }
   if (wait_for_gpu(dst->device, "work before a buffer fill", why, why_size) < 0)
      return -1;
   uint32_t word = value * 0x01010101u;
   dst->gpu_written = true;
   dst->device->pipe->clear_buffer(dst->device->pipe, dst->res, (unsigned)offset,
                                   (unsigned)size, &word, 1);
   rwa_reset_bound_state(dst->device);
   return 0;
}

/* Buffer to texture and back, through the processor: Gallium copies with texture_subdata (write)
 * and texture_map (read), whatever row pitch the buffer has. */
int
rwa_buffer_texture_copy(struct rwa_buffer *buffer, size_t offset, size_t bytes_per_row,
                        size_t bytes_per_image, struct rwa_texture *texture, unsigned slice,
                        unsigned level, const unsigned origin[3], const unsigned size[3],
                        int to_texture, char *why, size_t why_size)
{
   struct pipe_context *pipe = buffer->device->pipe;
   struct pipe_box box;
   unsigned depth = MAX2(size[2], 1u);

   surface_use(texture);
   unsigned w = 0, h = 0;
   if (!region_for_level(texture->res, level, origin, size, &w, &h, why, why_size))
      return -1;
   if (w == 0 || h == 0)
      return 0;
   if (to_texture)
      surface_wrote(texture, origin[0], origin[1], origin[0] + w, origin[1] + h);

   size_t row_bytes = util_format_get_stride(texture->res->format, w);
   unsigned rows = util_format_get_nblocksy(texture->res->format, h);
   if (bytes_per_row == 0)
      bytes_per_row = row_bytes;
   if (rows > 1 && bytes_per_row < row_bytes) {
      say(why, why_size, "a stride of %zu bytes for a row of %zu", bytes_per_row, row_bytes);
      return -1;
   }
   if (bytes_per_image == 0)
      bytes_per_image = bytes_per_row * rows;

   size_t copy_row = to_texture ? row_bytes : MIN2(row_bytes, bytes_per_row);
   size_t need = copy_row;
   if (rows > 1)
      need += bytes_per_row * (size_t)(rows - 1);
   if (depth > 1)
      need += bytes_per_image * (size_t)(depth - 1);
   if (!buffer->map || offset > buffer->size || need > buffer->size - offset) {
      say(why, why_size, "a buffer copy past the buffer's %zu bytes", buffer->size);
      return -1;
   }

   u_box_3d(origin[0], origin[1], layer_or_z(texture, slice, origin[2]), w, h, depth, &box);
   /* rodin: the buffer's side is the CPU's: what the GPU still writes to it, or reads from it, first */
   if ((!to_texture || buffer->gpu_written) &&
       wait_for_gpu(buffer->device, "work before a buffer and texture copy", why, why_size) < 0)
      return -1;
   if (to_texture) {
      pipe->texture_subdata(pipe, texture->res, level, PIPE_MAP_WRITE, &box,
                            (const char *)buffer->map + offset, (unsigned)bytes_per_row,
                            (uintptr_t)bytes_per_image);
      return 0;
   }
   struct pipe_transfer *xfer = NULL;
   const uint8_t *from = pipe->texture_map(pipe, texture->res, level, PIPE_MAP_READ, &box, &xfer);
   if (!from) {
      say(why, why_size, "the texture could not be read");
      return -1;
   }
   for (unsigned z = 0; z < depth; z++)
      for (unsigned y = 0; y < rows; y++)
         memcpy((uint8_t *)buffer->map + offset + (size_t)z * bytes_per_image + (size_t)y * bytes_per_row,
                from + (size_t)z * xfer->layer_stride + (size_t)y * xfer->stride, copy_row);
   pipe->texture_unmap(pipe, xfer);
   return 0;
}

/* Every level from the one above, halved with linear filtering (util_gen_mipmap, as air_metal.c). */
int
rwa_texture_generate_mipmaps(struct rwa_texture *texture, char *why, size_t why_size)
{
   if (!texture || !texture->res)
      return 0;
   surface_use(texture);
   struct pipe_resource *res = texture->res;

   if (res->last_level == 0 || util_format_is_compressed(res->format) ||
       util_format_is_pure_integer(res->format) ||
       !texture->device->screen->is_format_supported(texture->device->screen, res->format,
                                                     res->target, res->nr_samples,
                                                     res->nr_storage_samples,
                                                     PIPE_BIND_RENDER_TARGET))
      return 0;
   if (!util_gen_mipmap(texture->device->pipe, res, res->format, 0, res->last_level, 0,
                        res->target == PIPE_TEXTURE_3D ? 0 : util_max_layer(res, 0),
                        PIPE_TEX_FILTER_LINEAR)) {
      say(why, why_size, "the mipmaps of a %ux%u texture could not be made", res->width0,
          res->height0);
      return -1;
   }
   rwa_reset_bound_state(texture->device);
   return 0;
}

/* ---- render: the states, the pipeline, the passes and the draws --------------------------- */

/* A driver that shares the context with another thread gives rwa_set_pipe_lock its enter and leave;
 * every draw and pass takes them around its Gallium calls. Nothing is taken when they are not set. */
static void (*pipe_enter)(void);
static void (*pipe_leave)(void);
static void surface_init(struct pipe_surface *s, struct rwa_texture *t, unsigned level,
                         unsigned layer);
static void clear_attachments(struct rwa_device *device, struct pipe_surface *cs, unsigned count,
                              unsigned clear_mask, const float (*clear_colors)[4],
                              const float *clear_color, struct pipe_surface *zs,
                              const float *clear_depth, const unsigned *clear_stencil);

int
rwa_clear_pass(struct rwa_texture *const *color, unsigned color_count, unsigned clear_mask,
               const float (*clear_colors)[4], struct rwa_texture *depth, const float *clear_depth,
               const unsigned *clear_stencil, char *why, size_t why_size)
{
   static const unsigned zero[16];
   return rwa_clear_pass_levels(color, zero, zero, color_count, clear_mask, clear_colors, depth,
                                clear_depth, clear_stencil, why, why_size);
}

int
rwa_clear_pass_levels(struct rwa_texture *const *color, const unsigned *color_level,
                      const unsigned *color_layer, unsigned color_count, unsigned clear_mask,
                      const float (*clear_colors)[4], struct rwa_texture *depth,
                      const float *clear_depth, const unsigned *clear_stencil, char *why,
                      size_t why_size)
{
   struct rwa_device *device = NULL;
   struct pipe_surface cs[PIPE_MAX_COLOR_BUFS] = { 0 }, zs = { 0 };
   if (color_count > PIPE_MAX_COLOR_BUFS) {
      say(why, why_size, "a pass with %u colour attachments, and Metal allows %u",
          color_count, (unsigned)PIPE_MAX_COLOR_BUFS);
      return -1;
   }
   for (unsigned i = 0; i < color_count; i++)
      if (color[i]) {
         device = color[i]->device;
         break;
      }
   if (!device && depth)
      device = depth->device;
   if (!device) {
      say(why, why_size, "a pass with no attachment");
      return -1;
   }
   if (pipe_enter)
      pipe_enter();
   for (unsigned i = 0; i < color_count; i++)
      if (color[i]) {
         surface_target(color[i]);
         if (clear_mask & (1u << i))
            surface_wrote_all(color[i]);
         surface_init(&cs[i], color[i], color_level ? color_level[i] : 0,
                      color_layer ? color_layer[i] : 0);
      }
   if (depth)
      surface_init(&zs, depth, 0, 0);
   clear_attachments(device, cs, color_count, clear_mask, clear_colors, NULL,
                     depth ? &zs : NULL, clear_depth, clear_stencil);
   if (pipe_leave)
      pipe_leave();
   return 0;
}

/* MTLPrimitiveType (0 Point .. 4 TriangleStrip) as mesa_prim */
static bool
mesa_prim_from_metal(unsigned p, enum mesa_prim *out, char *why, size_t why_size)
{
   switch (p) {
   case 0: *out = MESA_PRIM_POINTS; return true;
   case 1: *out = MESA_PRIM_LINES; return true;
   case 2: *out = MESA_PRIM_LINE_STRIP; return true;
   case 3: *out = MESA_PRIM_TRIANGLES; return true;
   case 4: *out = MESA_PRIM_TRIANGLE_STRIP; return true;
   default:
      say(why, why_size, "primitive type %u is not one of MTLPrimitiveType's five", p);
      return false;
   }
}

/* MTLIndexType (UInt16 = 0, UInt32 = 1) as the index size in bytes */
static bool
index_size_from_metal(unsigned type, unsigned *out, char *why, size_t why_size)
{
   if (type > 1) {
      say(why, why_size, "index type %u is neither MTLIndexTypeUInt16 (0) nor UInt32 (1)", type);
      return false;
   }
   *out = type ? 4 : 2;
   return true;
}

/* the viewport: MTLViewport's x, y, width, height (the draw's `viewport`, else the whole
 * attachment) and its znear and zfar (`depth_range`, else 0 and 1), as air_metal.c sets them */
static void
viewport_for(const struct rwa_draw *draw, unsigned w, unsigned h, struct pipe_viewport_state *vp)
{
   float vx = 0, vy = 0, vw = w, vh = h, zn = 0, zf = 1;
   if (draw->viewport) {
      vx = draw->viewport[0];
      vy = draw->viewport[1];
      vw = draw->viewport[2];
      vh = draw->viewport[3];
   }
   if (draw->depth_range) {
      zn = draw->depth_range[0];
      zf = draw->depth_range[1];
   }
   vp->scale[0] = vw / 2.0f;
   vp->scale[1] = -(vh / 2.0f);
   vp->scale[2] = zf - zn;
   vp->translate[0] = vx + vw / 2.0f;
   vp->translate[1] = vy + vh / 2.0f;
   vp->translate[2] = zn;
}

/* the number of buffer, texture and sampler slots a stage's resources use: one past the highest */
static void
count_bindings(const struct air_shader_info *info, unsigned *buffers, unsigned *textures,
               unsigned *samplers)
{
   *buffers = *textures = *samplers = 0;
   for (unsigned i = 0; i < info->num_resources; i++) {
      const struct air_resource *r = &info->resources[i];
      if (r->unused)
         continue;
      if (r->kind == AIR_RESOURCE_DEVICE_BUFFER || r->kind == AIR_RESOURCE_CONSTANT_BUFFER)
         *buffers = MAX2(*buffers, r->index + 1);
      else if (r->kind == AIR_RESOURCE_TEXTURE || r->kind == AIR_RESOURCE_IMAGE)
         *textures = MAX2(*textures, r->index + 1);
      else if (r->kind == AIR_RESOURCE_SAMPLER)
         *samplers = MAX2(*samplers, r->index + 1);
   }
}

struct rwa_depth_stencil {
   struct rwa_device *device;
   void *cso;                 /* the depth/stencil/alpha state, made once */
};

static bool compare_from_metal(unsigned f, unsigned *out, const char *what, char *why,
                               size_t why_size);
static bool stencil_face_from_metal(const struct rwa_stencil_face *in, struct pipe_stencil_state *out,
                                    const char *what, char *why, size_t why_size);

struct rwa_depth_stencil *
rwa_depth_stencil_create(struct rwa_device *device, const struct rwa_depth_stencil_state *state,
                         char *why, size_t why_size)
{
   if (!state) {
      say(why, why_size, "a depth/stencil state with no descriptor");
      return NULL;
   }
   struct pipe_depth_stencil_alpha_state dsa = { 0 };
   unsigned func;
   if (!compare_from_metal(state->depth_compare_function, &func, "the depth compare function",
                           why, why_size))
      return NULL;
   dsa.depth_enabled = 1;
   dsa.depth_func = func;
   dsa.depth_writemask = state->depth_write_enabled != 0;
   if (!stencil_face_from_metal(&state->front, &dsa.stencil[0], "front", why, why_size) ||
       !stencil_face_from_metal(&state->back, &dsa.stencil[1], "back", why, why_size))
      return NULL;
   struct rwa_depth_stencil *ds = calloc(1, sizeof(*ds));
   if (!ds) {
      say(why, why_size, "out of memory for a depth/stencil state");
      return NULL;
   }
   ds->device = device;
   ds->cso = device->pipe->create_depth_stencil_alpha_state(device->pipe, &dsa);
   if (!ds->cso) {
      say(why, why_size, "the GPU driver would not make the depth/stencil state");
      free(ds);
      return NULL;
   }
   return ds;
}

void
rwa_depth_stencil_destroy(struct rwa_depth_stencil *state)
{
   if (!state)
      return;
   if (state->cso) {
      if (state->device->bound_dsa == state->cso) {
         state->device->pipe->bind_depth_stencil_alpha_state(state->device->pipe, NULL);
         state->device->bound_dsa = NULL;
      }
      state->device->pipe->delete_depth_stencil_alpha_state(state->device->pipe, state->cso);
   }
   free(state);
}

/* ---- render: the state mappers and the stages ------------------------------------------------ */

/* MTLVertexFormat as the vertex fetch reads it: Metal's number, the Gallium format it fetches
 * with, the base type the shader must read it as, and its size in bytes. The rows are
 * air_metal.c's rwa_vertex_formats. */
struct rwa_vertex_format {
   unsigned mtl;
   const char *name;
   enum pipe_format pipe;
   enum air_attribute_base_type delivers;
   unsigned size;
};

static const struct rwa_vertex_format rwa_vertex_formats[] = {
   {  1, "MTLVertexFormatUChar2", PIPE_FORMAT_R8G8_UINT, AIR_ATTRIB_UINT, 2 },
   {  2, "MTLVertexFormatUChar3", PIPE_FORMAT_R8G8B8_UINT, AIR_ATTRIB_UINT, 3 },
   {  3, "MTLVertexFormatUChar4", PIPE_FORMAT_R8G8B8A8_UINT, AIR_ATTRIB_UINT, 4 },
   {  4, "MTLVertexFormatChar2", PIPE_FORMAT_R8G8_SINT, AIR_ATTRIB_INT, 2 },
   {  5, "MTLVertexFormatChar3", PIPE_FORMAT_R8G8B8_SINT, AIR_ATTRIB_INT, 3 },
   {  6, "MTLVertexFormatChar4", PIPE_FORMAT_R8G8B8A8_SINT, AIR_ATTRIB_INT, 4 },
   {  7, "MTLVertexFormatUChar2Normalized", PIPE_FORMAT_R8G8_UNORM, AIR_ATTRIB_FLOAT, 2 },
   {  8, "MTLVertexFormatUChar3Normalized", PIPE_FORMAT_R8G8B8_UNORM, AIR_ATTRIB_FLOAT, 3 },
   {  9, "MTLVertexFormatUChar4Normalized", PIPE_FORMAT_R8G8B8A8_UNORM, AIR_ATTRIB_FLOAT, 4 },
   { 10, "MTLVertexFormatChar2Normalized", PIPE_FORMAT_R8G8_SNORM, AIR_ATTRIB_FLOAT, 2 },
   { 11, "MTLVertexFormatChar3Normalized", PIPE_FORMAT_R8G8B8_SNORM, AIR_ATTRIB_FLOAT, 3 },
   { 12, "MTLVertexFormatChar4Normalized", PIPE_FORMAT_R8G8B8A8_SNORM, AIR_ATTRIB_FLOAT, 4 },
   { 13, "MTLVertexFormatUShort2", PIPE_FORMAT_R16G16_UINT, AIR_ATTRIB_UINT, 4 },
   { 14, "MTLVertexFormatUShort3", PIPE_FORMAT_R16G16B16_UINT, AIR_ATTRIB_UINT, 6 },
   { 15, "MTLVertexFormatUShort4", PIPE_FORMAT_R16G16B16A16_UINT, AIR_ATTRIB_UINT, 8 },
   { 16, "MTLVertexFormatShort2", PIPE_FORMAT_R16G16_SINT, AIR_ATTRIB_INT, 4 },
   { 17, "MTLVertexFormatShort3", PIPE_FORMAT_R16G16B16_SINT, AIR_ATTRIB_INT, 6 },
   { 18, "MTLVertexFormatShort4", PIPE_FORMAT_R16G16B16A16_SINT, AIR_ATTRIB_INT, 8 },
   { 19, "MTLVertexFormatUShort2Normalized", PIPE_FORMAT_R16G16_UNORM, AIR_ATTRIB_FLOAT, 4 },
   { 20, "MTLVertexFormatUShort3Normalized", PIPE_FORMAT_R16G16B16_UNORM, AIR_ATTRIB_FLOAT, 6 },
   { 21, "MTLVertexFormatUShort4Normalized", PIPE_FORMAT_R16G16B16A16_UNORM, AIR_ATTRIB_FLOAT, 8 },
   { 22, "MTLVertexFormatShort2Normalized", PIPE_FORMAT_R16G16_SNORM, AIR_ATTRIB_FLOAT, 4 },
   { 23, "MTLVertexFormatShort3Normalized", PIPE_FORMAT_R16G16B16_SNORM, AIR_ATTRIB_FLOAT, 6 },
   { 24, "MTLVertexFormatShort4Normalized", PIPE_FORMAT_R16G16B16A16_SNORM, AIR_ATTRIB_FLOAT, 8 },
   { 25, "MTLVertexFormatHalf2", PIPE_FORMAT_R16G16_FLOAT, AIR_ATTRIB_FLOAT, 4 },
   { 26, "MTLVertexFormatHalf3", PIPE_FORMAT_R16G16B16_FLOAT, AIR_ATTRIB_FLOAT, 6 },
   { 27, "MTLVertexFormatHalf4", PIPE_FORMAT_R16G16B16A16_FLOAT, AIR_ATTRIB_FLOAT, 8 },
   { 28, "MTLVertexFormatFloat", PIPE_FORMAT_R32_FLOAT, AIR_ATTRIB_FLOAT, 4 },
   { 29, "MTLVertexFormatFloat2", PIPE_FORMAT_R32G32_FLOAT, AIR_ATTRIB_FLOAT, 8 },
   { 30, "MTLVertexFormatFloat3", PIPE_FORMAT_R32G32B32_FLOAT, AIR_ATTRIB_FLOAT, 12 },
   { 31, "MTLVertexFormatFloat4", PIPE_FORMAT_R32G32B32A32_FLOAT, AIR_ATTRIB_FLOAT, 16 },
   { 32, "MTLVertexFormatInt", PIPE_FORMAT_R32_SINT, AIR_ATTRIB_INT, 4 },
   { 33, "MTLVertexFormatInt2", PIPE_FORMAT_R32G32_SINT, AIR_ATTRIB_INT, 8 },
   { 34, "MTLVertexFormatInt3", PIPE_FORMAT_R32G32B32_SINT, AIR_ATTRIB_INT, 12 },
   { 35, "MTLVertexFormatInt4", PIPE_FORMAT_R32G32B32A32_SINT, AIR_ATTRIB_INT, 16 },
   { 36, "MTLVertexFormatUInt", PIPE_FORMAT_R32_UINT, AIR_ATTRIB_UINT, 4 },
   { 37, "MTLVertexFormatUInt2", PIPE_FORMAT_R32G32_UINT, AIR_ATTRIB_UINT, 8 },
   { 38, "MTLVertexFormatUInt3", PIPE_FORMAT_R32G32B32_UINT, AIR_ATTRIB_UINT, 12 },
   { 39, "MTLVertexFormatUInt4", PIPE_FORMAT_R32G32B32A32_UINT, AIR_ATTRIB_UINT, 16 },
   { 42, "MTLVertexFormatUChar4Normalized_BGRA", PIPE_FORMAT_B8G8R8A8_UNORM, AIR_ATTRIB_FLOAT, 4 },
   { 45, "MTLVertexFormatUChar", PIPE_FORMAT_R8_UINT, AIR_ATTRIB_UINT, 1 },
   { 46, "MTLVertexFormatChar", PIPE_FORMAT_R8_SINT, AIR_ATTRIB_INT, 1 },
   { 47, "MTLVertexFormatUCharNormalized", PIPE_FORMAT_R8_UNORM, AIR_ATTRIB_FLOAT, 1 },
   { 48, "MTLVertexFormatCharNormalized", PIPE_FORMAT_R8_SNORM, AIR_ATTRIB_FLOAT, 1 },
   { 49, "MTLVertexFormatUShort", PIPE_FORMAT_R16_UINT, AIR_ATTRIB_UINT, 2 },
   { 50, "MTLVertexFormatShort", PIPE_FORMAT_R16_SINT, AIR_ATTRIB_INT, 2 },
   { 51, "MTLVertexFormatUShortNormalized", PIPE_FORMAT_R16_UNORM, AIR_ATTRIB_FLOAT, 2 },
   { 52, "MTLVertexFormatShortNormalized", PIPE_FORMAT_R16_SNORM, AIR_ATTRIB_FLOAT, 2 },
   { 53, "MTLVertexFormatHalf", PIPE_FORMAT_R16_FLOAT, AIR_ATTRIB_FLOAT, 2 },
};

static const struct rwa_vertex_format *
vertex_format(unsigned mtl)
{
   for (unsigned i = 0; i < ARRAY_SIZE(rwa_vertex_formats); i++)
      if (rwa_vertex_formats[i].mtl == mtl)
         return &rwa_vertex_formats[i];
   return NULL;
}

/* MTLCompareFunction (0 Never .. 7 Always) as PIPE_FUNC_x */
static bool
compare_from_metal(unsigned f, unsigned *out, const char *what, char *why, size_t why_size)
{
   static const unsigned funcs[] = {
      PIPE_FUNC_NEVER, PIPE_FUNC_LESS, PIPE_FUNC_EQUAL, PIPE_FUNC_LEQUAL,
      PIPE_FUNC_GREATER, PIPE_FUNC_NOTEQUAL, PIPE_FUNC_GEQUAL, PIPE_FUNC_ALWAYS,
   };
   if (f >= ARRAY_SIZE(funcs)) {
      say(why, why_size, "%s is %u, which is not one of MTLCompareFunction's eight", what, f);
      return false;
   }
   *out = funcs[f];
   return true;
}

/* MTLStencilOperation (0 Keep .. 7 DecrementWrap) as PIPE_STENCIL_OP_x: not the identity, as
 * air_metal.c's stencil_op_from_metal says (Invert is 5 here and PIPE's 7) */
static bool
stencil_op_from_metal(unsigned op, unsigned *out, const char *what, char *why, size_t why_size)
{
   static const unsigned ops[] = {
      PIPE_STENCIL_OP_KEEP, PIPE_STENCIL_OP_ZERO, PIPE_STENCIL_OP_REPLACE,
      PIPE_STENCIL_OP_INCR, PIPE_STENCIL_OP_DECR, PIPE_STENCIL_OP_INVERT,
      PIPE_STENCIL_OP_INCR_WRAP, PIPE_STENCIL_OP_DECR_WRAP,
   };
   if (op >= ARRAY_SIZE(ops)) {
      say(why, why_size, "%s is %u, which is not one of MTLStencilOperation's eight", what, op);
      return false;
   }
   *out = ops[op];
   return true;
}

static bool
stencil_face_from_metal(const struct rwa_stencil_face *in, struct pipe_stencil_state *out,
                        const char *what, char *why, size_t why_size)
{
   char name[64];
   unsigned func, fail, zfail, pass;
   snprintf(name, sizeof(name), "the %s face's compare function", what);
   if (!compare_from_metal(in->compare_function, &func, name, why, why_size))
      return false;
   snprintf(name, sizeof(name), "the %s face's stencil fail operation", what);
   if (!stencil_op_from_metal(in->stencil_fail_operation, &fail, name, why, why_size))
      return false;
   snprintf(name, sizeof(name), "the %s face's depth fail operation", what);
   if (!stencil_op_from_metal(in->depth_fail_operation, &zfail, name, why, why_size))
      return false;
   snprintf(name, sizeof(name), "the %s face's pass operation", what);
   if (!stencil_op_from_metal(in->depth_stencil_pass_operation, &pass, name, why, why_size))
      return false;
   out->enabled = !(func == PIPE_FUNC_ALWAYS && fail == PIPE_STENCIL_OP_KEEP &&
                    zfail == PIPE_STENCIL_OP_KEEP && pass == PIPE_STENCIL_OP_KEEP);
   out->func = func;
   out->fail_op = fail;
   out->zfail_op = zfail;
   out->zpass_op = pass;
   out->valuemask = in->read_mask & 0xff;
   out->writemask = in->write_mask & 0xff;
   return true;
}

/* MTLBlendFactor (0 Zero .. 10 SourceAlphaSaturated, 11..14 the blend colour, 15..18 the second
 * source) as PIPE_BLENDFACTOR_x. The blend colour and the second source need state panfrost is
 * not given by this contract, so they are refused by name; so is any colour factor in the alpha
 * channel, which Metal does not allow either. */
static bool
blend_factor_from_metal(unsigned f, bool alpha, unsigned *out, const char *what, char *why,
                        size_t why_size)
{
   static const unsigned factors[] = {
      PIPE_BLENDFACTOR_ZERO, PIPE_BLENDFACTOR_ONE,
      PIPE_BLENDFACTOR_SRC_COLOR, PIPE_BLENDFACTOR_INV_SRC_COLOR,
      PIPE_BLENDFACTOR_SRC_ALPHA, PIPE_BLENDFACTOR_INV_SRC_ALPHA,
      PIPE_BLENDFACTOR_DST_COLOR, PIPE_BLENDFACTOR_INV_DST_COLOR,
      PIPE_BLENDFACTOR_DST_ALPHA, PIPE_BLENDFACTOR_INV_DST_ALPHA,
   };
   if (f == 10) {
      say(why, why_size, "%s is MTLBlendFactorSourceAlphaSaturated, which panfrost's blend does "
                         "not take yet", what);
      return false;
   }
   if (f >= 11) {
      say(why, why_size, "%s is blend factor %u, which needs a blend colour or a second source "
                         "this slice does not bind", what, f);
      return false;
   }
   if (alpha && (f == 2 || f == 3 || f == 6 || f == 7)) {
      say(why, why_size, "%s is a colour factor in the alpha channel, which Metal does not allow",
          what);
      return false;
   }
   *out = factors[f];
   return true;
}

static uint32_t
shadow_mask_of(nir_shader *nir)
{
   uint32_t mask = 0;
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_tex)
               continue;
            nir_tex_instr *tex = nir_instr_as_tex(instr);
            if (tex->is_shadow && tex->sampler_index < PIPE_MAX_SAMPLERS)
               mask |= 1u << tex->sampler_index;
         }
      }
   }
   return mask;
}

static bool
fragment_writes_depth(nir_shader *fs)
{
   nir_foreach_variable_with_modes(v, fs, nir_var_shader_out) {
      if (v->data.location == FRAG_RESULT_DEPTH || v->data.location == FRAG_RESULT_STENCIL)
         return true;
   }
   return false;
}

/* Push a stage's hardware-section varyings (location below VARYING_SLOT_VAR0: position, point size,
 * layer, clip/cull ...) to driver_locations at or above `first`, so they never share an index with a
 * generic varying. panfrost's varying layout is one array indexed by driver_location across BOTH
 * sections (pan_build_varying_layout places a hardware slot at slots[driver_location]); the generic
 * varyings must stay 0-based and contiguous (the fragment reads generic slot i as descriptor i and the
 * vertex writes the generic buffer by the same packing), so the hardware slots take the indices after
 * them. position sharing generic index 0 overwrote the position slot and the draw rasterised nothing
 * once a fragment read a varying, or, numbered the other way, the value never reached it
 * (metal_render_api_test kM). */
static void
relocate_hw_varyings(nir_shader *s, nir_variable_mode mode, unsigned first)
{
   unsigned next = first;
   nir_foreach_variable_with_modes(v, s, mode) {
      if (v->data.location < VARYING_SLOT_VAR0)
         v->data.driver_location = next++;
   }
}

static bool
link_varyings(nir_shader *vs, nir_shader *fs, char *why, size_t why_size)
{
   /* Generic varyings (VAR0 and up) are numbered 0, 1, 2 ... contiguously, a matched pair taking the
    * same index on both stages so the fragment's descriptor i points at the vertex's generic offset i.
    * The hardware-section varyings (position, point size, frag_coord) are moved above this range
    * afterwards, because air2nir / sysval lowering had handed one of them driver_location 0 -- the index
    * a generic varying needs. */
   unsigned next = 0;
   nir_foreach_variable_with_modes(f, fs, nir_var_shader_in) {
      if (f->data.location < VARYING_SLOT_VAR0)
         continue;
      nir_variable *match = NULL;
      nir_foreach_variable_with_modes(o, vs, nir_var_shader_out) {
         if (o->data.location == f->data.location) {
            match = o;
            break;
         }
      }
      if (!match) {
         say(why, why_size, "the fragment function reads varying %u, which the vertex function "
                            "does not write", f->data.location - VARYING_SLOT_VAR0);
         return false;
      }
      f->data.driver_location = next;
      match->data.driver_location = next;
      next++;
   }
   nir_foreach_variable_with_modes(o, vs, nir_var_shader_out) {
      if (o->data.location < VARYING_SLOT_VAR0)
         continue;
      bool read = false;
      nir_foreach_variable_with_modes(f, fs, nir_var_shader_in)
         read |= f->data.location == o->data.location;
      if (!read)
         o->data.driver_location = next++;
   }
   /* the generic varyings now hold [0, next); the hardware slots follow, on each stage */
   relocate_hw_varyings(vs, nir_var_shader_out, next);
   relocate_hw_varyings(fs, nir_var_shader_in, next);
   fs->num_inputs = next;
   vs->num_outputs = MAX2(vs->num_outputs, next);
   return true;
}

static void
clear_stage_bind(struct stage_bind *st)
{
   if (st->num_sb) {
      memset(st->sb, 0, st->num_sb * sizeof(st->sb[0]));
      st->num_sb = 0;
      st->writable = 0;
   }
   if (st->num_cb) {
      memset(st->cb, 0, st->num_cb * sizeof(st->cb[0]));
      memset(st->realigned, 0, st->num_cb * sizeof(st->realigned[0]));
      st->num_cb = 0;
   }
   if (st->num_views) {
      memset(st->views, 0, st->num_views * sizeof(st->views[0]));
      st->num_views = 0;
   }
   if (st->num_images) {
      memset(st->images, 0, st->num_images * sizeof(st->images[0]));
      st->num_images = 0;
   }
   if (st->num_samplers) {
      memset(st->samplers, 0, st->num_samplers * sizeof(st->samplers[0]));
      st->num_samplers = 0;
   }
}

/* A graphics function's resources that this slice does not bind are refused at create, not at draw:
 * the constant table, threadgroup memory, argument buffers, and constexpr samplers. */
static bool
refuse_graphics_resources(const struct air_shader_info *info, const char *name, char *why,
                          size_t why_size)
{
   if (info->num_argbuf_sets) {
      say(why, why_size, "%s takes an argument buffer, which the panfrost graphics slice does not "
                         "bind yet", name);
      return false;
   }
   for (unsigned i = 0; i < info->num_resources; i++) {
      const struct air_resource *r = &info->resources[i];
      if (r->unused)
         continue;
      if (r->kind == AIR_RESOURCE_THREADGROUP_BUFFER) {
         say(why, why_size, "%s takes threadgroup memory, which only a kernel has", name);
         return false;
      }
   }
   return true;
}

static int
bind_render_stage(struct rwa_device *device, const struct air_shader_info *info,
                  const struct rwa_bindings *b, uint32_t shadows, void *const *inline_cso,
                  struct pipe_resource *cdata, const unsigned *reach,
                  const struct rwa_buffer_bind *table, unsigned table_count,
                  struct stage_bind *out,
                  const char *name, char *why, size_t why_size)
{
   struct pipe_context *pipe = device->pipe;
   clear_stage_bind(out);
   if (cdata) {
      out->cb[AIR_CONSTANT_DATA_UBO] = (struct pipe_constant_buffer){ .buffer = cdata,
                                                                      .buffer_size = info->constant_data_size };
      out->num_cb = MAX2(out->num_cb, AIR_CONSTANT_DATA_UBO + 1);
   }
   if (b->buffer_count && !b->buffers) {
      say(why, why_size, "%s was given buffers without a table", name);
      return -1;
   }
   for (unsigned i = 0; i < info->num_resources; i++) {
      const struct air_resource *r = &info->resources[i];
      if (r->unused)
         continue;
      if (r->kind == AIR_RESOURCE_DEVICE_BUFFER || r->kind == AIR_RESOURCE_CONSTANT_BUFFER) {
         struct rwa_buffer *buf = r->index < b->buffer_count ? b->buffers[r->index] : NULL;
         if (!buf) {
            say(why, why_size, "%s needs a buffer at index %u, and nothing is bound there", name,
                r->index);
            return -1;
         }
         /* Metal's offset: the table names this index's buffer and offset (the compute path reads it the
          * same way). The buffer and the table must agree on which buffer this is. */
         size_t off = 0;
         if (table && r->index < table_count && table[r->index].buffer) {
            if (table[r->index].buffer != buf) {
               say(why, why_size, "%s: the buffer table and the bindings disagree about index %u", name, r->index);
               return -1;
            }
            off = table[r->index].offset;
         }
         if (off > buf->size) {
            say(why, why_size, "%s reads index %u at offset %zu, past its %zu bytes", name, r->index, off, buf->size);
            return -1;
         }
         size_t remaining = buf->size - off;
         if (r->kind == AIR_RESOURCE_DEVICE_BUFFER) {
            if (r->index >= PIPE_MAX_SHADER_BUFFERS) {
               say(why, why_size, "%s writes buffer %u, past the shader buffers Gallium has",
                   name, r->index);
               return -1;
            }
            if (off % device->ssbo_offset_align) {
               say(why, why_size, "%s writes index %u at offset %zu, which is not a multiple of %u",
                   name, r->index, off, device->ssbo_offset_align);
               return -1;
            }
            out->sb[r->index] = (struct pipe_shader_buffer){ .buffer = buf->res, .buffer_offset = (unsigned)off,
                                                             .buffer_size = (unsigned)remaining };
            out->num_sb = MAX2(out->num_sb, r->index + 1);
            if (r->write) {
               out->writable |= 1u << r->index;
               buf->gpu_written = true;
            }
         } else {
            if (r->index >= PIPE_MAX_CONSTANT_BUFFERS) {
               say(why, why_size, "%s binds constant buffer %u, past the slots Gallium has",
                   name, r->index);
               return -1;
            }
            size_t wanted = reach[r->index] == ~0u ? remaining : MIN2((size_t)ALIGN_POT(reach[r->index], 16), remaining);
            if (off % device->ubo_offset_align && !buf->gpu_written && buf->map && remaining && wanted <= 16384) {
               /* rodin: the GPU wants 16-byte offsets for a UBO, and CoreAnimation's are not all of them. The bytes
                * the shader reads, a few hundred, go into the batch's own memory with the draw (panfrost uploads a
                * user buffer). The copy below takes the whole rest of the buffer, on the CPU (panfrost has no other
                * resource_copy_region), into a buffer made for this one draw (xnu124: CoreAnimation took 2-3 thousand
                * buffers a second from panfrost's cache, each mapped, faulted in and unmapped). */
               out->cb[r->index] = (struct pipe_constant_buffer){ .user_buffer = (const uint8_t *)buf->map + off,
                                                                  .buffer_size = (unsigned)MAX2(wanted, MIN2((size_t)16, remaining)) };
               cb_short++;
            } else if (off % device->ubo_offset_align) {
               /* the GPU wants 16-byte offsets for a UBO, and CoreAnimation's are not all of them: the
                * tail from the offset is copied into a buffer that starts at 0.
                * A constant buffer is never written, so the copy is the same data. */
               cb_tail++;
               cb_tail_mb += remaining / 1048576.0;
               struct pipe_resource *t = pipe_buffer_create(device->screen, PIPE_BIND_CONSTANT_BUFFER,
                                                            PIPE_USAGE_DEFAULT, (unsigned)remaining);
               if (!t) {
                  say(why, why_size, "%s: no buffer for the %zu bytes at offset %zu of index %u",
                      name, remaining, off, r->index);
                  return -1;
               }
               struct pipe_box box = { .x = (int)off, .y = 0, .z = 0, .width = (int)remaining, .height = 1, .depth = 1 };
               pipe->resource_copy_region(pipe, t, 0, 0, 0, 0, buf->res, 0, &box);
               out->realigned[r->index] = t;
               out->cb[r->index] = (struct pipe_constant_buffer){ .buffer = t, .buffer_size = (unsigned)remaining };
            } else {
               out->cb[r->index] = (struct pipe_constant_buffer){ .buffer = buf->res, .buffer_offset = (unsigned)off,
                                                                  .buffer_size = (unsigned)remaining };
            }
            out->num_cb = MAX2(out->num_cb, r->index + 1);
         }
         continue;
      }
      if (r->kind == AIR_RESOURCE_TEXTURE || r->kind == AIR_RESOURCE_IMAGE) {
         unsigned src = r->alias ? r->alias_of : r->index;
         struct rwa_texture *t = src < b->texture_count ? b->textures[src] : NULL;
         if (!t) {
            say(why, why_size, "%s reads texture %u, and nothing is bound there", name, src);
            return -1;
         }
         surface_use(t);
         if (r->kind == AIR_RESOURCE_IMAGE && r->write)
            surface_wrote_all(t);
         if (r->kind == AIR_RESOURCE_TEXTURE) {
            if (r->index >= PIPE_MAX_SHADER_SAMPLER_VIEWS) {
               say(why, why_size, "%s samples texture slot %u, past the views Gallium has", name,
                   r->index);
               return -1;
            }
            if (!t->view) {
               struct pipe_sampler_view tmpl = { 0 };
               texture_view_template(&tmpl, t);
               t->view = pipe->create_sampler_view(pipe, t->res, &tmpl);
               if (!t->view) {
                  say(why, why_size, "%s would not make a sampler view of texture %u", name, src);
                  return -1;
               }
            }
            out->views[r->index] = t->view;
            out->num_views = MAX2(out->num_views, r->index + 1);
         } else {
            if (r->index >= PIPE_MAX_SHADER_IMAGES) {
               say(why, why_size, "%s writes image slot %u, past the images Gallium has", name,
                   r->index);
               return -1;
            }
            unsigned access = (r->read ? PIPE_IMAGE_ACCESS_READ : 0) |
                              (r->write ? PIPE_IMAGE_ACCESS_WRITE : 0);
            out->images[r->index] = (struct pipe_image_view){
               .resource = t->res,
               .format = t->fmt->pipe,
               .access = access,
               .shader_access = access,
               .u.tex.level = 0,
               .u.tex.first_layer = 0,
               .u.tex.last_layer = util_max_layer(t->res, 0),
            };
            out->num_images = MAX2(out->num_images, r->index + 1);
         }
         continue;
      }
      if (r->kind == AIR_RESOURCE_SAMPLER && r->inline_sampler) {
         /* the shader's own constexpr sampler: its state object was made at pipeline create */
         if (r->index >= PIPE_MAX_SAMPLERS || !inline_cso[r->index]) {
            say(why, why_size, "%s has constexpr sampler %u with no state", name, r->index);
            return -1;
         }
         out->samplers[r->index] = inline_cso[r->index];
         out->num_samplers = MAX2(out->num_samplers, r->index + 1);
         continue;
      }
      if (r->kind == AIR_RESOURCE_SAMPLER) {
         unsigned src = r->alias ? r->alias_of : r->index;
         struct rwa_sampler *sm = src < b->sampler_count ? b->samplers[src] : NULL;
         if (!sm || r->index >= PIPE_MAX_SAMPLERS) {
            say(why, why_size, "%s samples sampler %u, and nothing is bound there", name, src);
            return -1;
         }
         out->samplers[r->index] = (shadows & (1u << r->index)) ? sm->cmp_cso : sm->cso;
         out->num_samplers = MAX2(out->num_samplers, r->index + 1);
      }
   }
   return 0;
}

static void
apply_stage_cached(struct rwa_device *device, unsigned idx, mesa_shader_stage stage, struct stage_bind *st)
{
   struct pipe_context *pipe = device->pipe;
   struct rwa_stage_cache *c = &device->stage_cache[idx];

   if (!c->valid || st->num_sb != c->num_sb || st->writable != c->sb_writable ||
       (st->num_sb && memcmp(st->sb, c->sb, st->num_sb * sizeof(st->sb[0])) != 0)) {
      if (st->num_sb) {
         pipe->set_shader_buffers(pipe, stage, 0, st->num_sb, st->sb, st->writable);
         memcpy(c->sb, st->sb, st->num_sb * sizeof(st->sb[0]));
      }
      if (c->num_sb > st->num_sb) {
         pipe->set_shader_buffers(pipe, stage, st->num_sb, c->num_sb - st->num_sb, NULL, 0);
         memset(&c->sb[st->num_sb], 0, (c->num_sb - st->num_sb) * sizeof(c->sb[0]));
      }
      c->num_sb = st->num_sb;
      c->sb_writable = st->writable;
   }

   unsigned ncb = MAX2(st->num_cb, c->num_cb);
   for (unsigned i = 0; i < ncb; i++) {
      const struct pipe_constant_buffer *nw = i < st->num_cb ? &st->cb[i] : NULL;
      bool has_new = nw && (nw->buffer || nw->user_buffer);
      bool has_old = i < c->num_cb && (c->cb[i].buffer || c->cb[i].user_buffer);
      if (c->valid && !has_new && !has_old)
         continue;
      if (c->valid && has_new && has_old &&
          nw->user_buffer == NULL && c->cb[i].user_buffer == NULL &&
          nw->buffer == c->cb[i].buffer &&
          nw->buffer_offset == c->cb[i].buffer_offset &&
          nw->buffer_size == c->cb[i].buffer_size)
         continue;
      pipe->set_constant_buffer(pipe, stage, i, has_new ? nw : NULL);
      if (has_new) {
         c->cb[i] = *nw;
         if (nw->user_buffer)
            device->dirty_user_ubos[idx] |= 1u << i;
         else
            device->dirty_user_ubos[idx] &= ~(1u << i);
      } else {
         memset(&c->cb[i], 0, sizeof(c->cb[i]));
         device->dirty_user_ubos[idx] &= ~(1u << i);
      }
   }
   c->num_cb = st->num_cb;

   if (!c->valid || st->num_views != c->num_views ||
       (st->num_views && memcmp(st->views, c->views, st->num_views * sizeof(st->views[0])) != 0)) {
      unsigned unbind = c->num_views > st->num_views ? c->num_views - st->num_views : 0;
      if (st->num_views || unbind)
         pipe->set_sampler_views(pipe, stage, 0, st->num_views, unbind, st->num_views ? st->views : NULL);
      if (st->num_views)
         memcpy(c->views, st->views, st->num_views * sizeof(st->views[0]));
      if (unbind)
         memset(&c->views[st->num_views], 0, unbind * sizeof(c->views[0]));
      c->num_views = st->num_views;
   }

   if (!c->valid || st->num_images != c->num_images ||
       (st->num_images && memcmp(st->images, c->images, st->num_images * sizeof(st->images[0])) != 0)) {
      unsigned unbind = c->num_images > st->num_images ? c->num_images - st->num_images : 0;
      if (st->num_images || unbind)
         pipe->set_shader_images(pipe, stage, 0, st->num_images, unbind, st->num_images ? st->images : NULL);
      if (st->num_images)
         memcpy(c->images, st->images, st->num_images * sizeof(st->images[0]));
      if (unbind)
         memset(&c->images[st->num_images], 0, unbind * sizeof(c->images[0]));
      c->num_images = st->num_images;
   }

   if (!c->valid || st->num_samplers != c->num_samplers ||
       (st->num_samplers && memcmp(st->samplers, c->samplers, st->num_samplers * sizeof(st->samplers[0])) != 0)) {
      unsigned ns = MAX2(st->num_samplers, c->num_samplers);
      if (ns) {
         void *tmp[PIPE_MAX_SAMPLERS];
         for (unsigned i = 0; i < ns; i++)
            tmp[i] = i < st->num_samplers ? st->samplers[i] : NULL;
         pipe->bind_sampler_states(pipe, stage, 0, ns, tmp);
      }
      if (st->num_samplers)
         memcpy(c->samplers, st->samplers, st->num_samplers * sizeof(st->samplers[0]));
      if (c->num_samplers > st->num_samplers)
         memset(&c->samplers[st->num_samplers], 0, (c->num_samplers - st->num_samplers) * sizeof(c->samplers[0]));
      c->num_samplers = st->num_samplers;
   }
   c->valid = true;
}

/* rodin: a pass's load actions, the framebuffer bound: panfrost clears in the tile buffer when the batch has no draw
 * yet (a full-screen quad otherwise). clear_attachments, which a pass with no draw still uses, draws a full screen into
 * each attachment in a batch of its own, and the pass then loaded them back from memory. */
static void
clear_bound(struct rwa_device *device, struct pipe_context *pipe, const struct rwa_draw *draw, const struct pipe_surface *cs,
            const struct pipe_surface *zs, const struct pipe_scissor_state *drawn)
{
   bool cleared = false;
   unsigned ncb = MIN2(draw->color_count, (unsigned)PIPE_MAX_COLOR_BUFS);
   for (unsigned i = 0; i < ncb; i++) {
      const float *c = NULL;
      if (draw->clear_colors && (draw->clear_mask & (1u << i)))
         c = draw->clear_colors[i];
      else if (!draw->clear_colors && draw->clear_color)
         c = draw->clear_color;
      if (!c || !cs[i].texture)
         continue;
      union pipe_color_union col;
      for (unsigned k = 0; k < 4; k++)
         col.f[k] = c[k];
      bool scratch = (draw->scratch_mask & (1u << i)) && drawn->minx < drawn->maxx && drawn->miny < drawn->maxy;
      pipe->clear(pipe, PIPE_CLEAR_COLOR0 << i, ~0u, 0xff, scratch ? drawn : NULL, &col, 0.0, 0);
      cleared = true;
   }
   if (draw->depth && (draw->clear_depth || draw->clear_stencil)) {
      const struct util_format_description *desc = util_format_description(zs->texture->format);
      unsigned flags = 0;
      if (draw->clear_depth && util_format_has_depth(desc))
         flags |= PIPE_CLEAR_DEPTH;
      if (draw->clear_stencil && util_format_has_stencil(desc))
         flags |= PIPE_CLEAR_STENCIL;
      if (flags) {
         union pipe_color_union none = { 0 };
         pipe->clear(pipe, flags, ~0u, 0xff, NULL, &none, draw->clear_depth ? *draw->clear_depth : 0.0,
                     draw->clear_stencil ? *draw->clear_stencil : 0);
         cleared = true;
      }
   }
   if (cleared)
      rwa_reset_bound_state(device);
}

static void
release_ephemeral_stage(struct rwa_device *device, unsigned idx, mesa_shader_stage stage, struct stage_bind *st)
{
   /* rodin: user_buffer UBOs stay bound across draws (tracked in dirty_user_ubos) and are unbound once at
    * rwa_submit / rwa_finish, saving ~85,000 per-draw set_constant_buffer(NULL) calls per 5s; only temporary
    * realigned BOs (>16 KiB unaligned UBO tails) are unbound and released here. */
   struct pipe_context *pipe = device->pipe;
   struct rwa_stage_cache *c = &device->stage_cache[idx];
   for (unsigned i = 0; i < st->num_cb; i++) {
      if (st->realigned[i]) {
         pipe->set_constant_buffer(pipe, stage, i, NULL);
         if (i < c->num_cb)
            memset(&c->cb[i], 0, sizeof(c->cb[i]));
         device->dirty_user_ubos[idx] &= ~(1u << i);
         pipe_resource_reference(&st->realigned[i], NULL);
      }
   }
   clear_stage_bind(st);
}

/* A one-level view of a texture for a colour or depth attachment. This Gallium has no surface
 * factory: a pipe_surface is a plain struct the caller holds for the length of the call. */
static void
surface_init(struct pipe_surface *s, struct rwa_texture *t, unsigned level, unsigned layer)
{
   memset(s, 0, sizeof(*s));
   s->format = t->res->format;
   s->texture = t->res;
   s->level = level;
   s->first_layer = layer;
   s->last_layer = layer;
}

/* The load actions of a pass, as the draw states them: clear_colors[i] on attachment i when bit i
 * of clear_mask is set, else clear_color on every attachment when it is given (the older form),
 * and the depth and stencil clears when their values are given. */
/* cs[i].texture NULL is an attachment that is not there; zs NULL is no depth attachment */
static void
clear_attachments(struct rwa_device *device, struct pipe_surface *cs, unsigned count,
                  unsigned clear_mask, const float (*clear_colors)[4], const float *clear_color,
                  struct pipe_surface *zs, const float *clear_depth, const unsigned *clear_stencil)
{
   struct pipe_context *pipe = device->pipe;
   unsigned ncb = MIN2(count, (unsigned)PIPE_MAX_COLOR_BUFS);
   for (unsigned i = 0; i < ncb; i++) {
      if (!cs[i].texture)
         continue;
      const float *c = NULL;
      if (clear_colors && (clear_mask & (1u << i)))
         c = clear_colors[i];
      else if (!clear_colors && clear_color)
         c = clear_color;
      if (!c)
         continue;
      union pipe_color_union col;
      for (unsigned k = 0; k < 4; k++)
         col.f[k] = c[k];
      pipe->clear_render_target(pipe, &cs[i], &col, 0, 0,
                                u_minify(cs[i].texture->width0, cs[i].level),
                                u_minify(cs[i].texture->height0, cs[i].level), false);
      rwa_reset_bound_state(device);
   }
   if (!zs || !zs->texture || (!clear_depth && !clear_stencil))
      return;
   const struct util_format_description *desc = util_format_description(zs->texture->format);
   unsigned flags = 0;
   if (clear_depth && util_format_has_depth(desc))
      flags |= PIPE_CLEAR_DEPTH;
   if (clear_stencil && util_format_has_stencil(desc))
      flags |= PIPE_CLEAR_STENCIL;
   if (flags) {
      pipe->clear_depth_stencil(pipe, zs, flags, clear_depth ? *clear_depth : 0.0,
                                clear_stencil ? *clear_stencil & 0xff : 0, 0, 0,
                                u_minify(zs->texture->width0, zs->level),
                                u_minify(zs->texture->height0, zs->level), false);
      rwa_reset_bound_state(device);
   }
}

/* rodin: how many bytes of each constant buffer a shader reads, from its start: 0 none, ~0 not known (a load at an
 * offset the shader computes) */
static void
constant_reach(nir_shader *nir, unsigned reach[PIPE_MAX_CONSTANT_BUFFERS])
{
   memset(reach, 0, PIPE_MAX_CONSTANT_BUFFERS * sizeof(*reach));
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            if (in->intrinsic == nir_intrinsic_load_ubo && nir_src_is_const(in->src[0]) &&
                nir_src_as_uint(in->src[0]) < PIPE_MAX_CONSTANT_BUFFERS) {
               unsigned *to = &reach[nir_src_as_uint(in->src[0])];
               if (*to != ~0u && nir_src_is_const(in->src[1]) && nir_src_as_uint(in->src[1]) < (1u << 20))
                  *to = MAX2(*to, (unsigned)nir_src_as_uint(in->src[1]) +
                                     in->def.num_components * in->def.bit_size / 8);
               else
                  *to = ~0u;
            } else if (in->intrinsic == nir_intrinsic_load_ubo || in->intrinsic == nir_intrinsic_load_ubo_vec4 ||
                       in->intrinsic == nir_intrinsic_load_deref) {
               /* a buffer the shader chooses, or a form not read here: nothing is known of any */
               if (in->intrinsic != nir_intrinsic_load_deref ||
                   nir_deref_mode_may_be(nir_src_as_deref(in->src[0]), nir_var_mem_ubo)) {
                  for (unsigned i = 0; i < PIPE_MAX_CONSTANT_BUFFERS; i++)
                     reach[i] = ~0u;
                  return;
               }
            }
         }
      }
   }
}

struct rwa_render {
   unsigned reach[2][PIPE_MAX_CONSTANT_BUFFERS];   /* rodin: constant_reach of the vertex and the fragment function */
   struct rwa_device *device;
   void *mem_ctx;                   /* the translated functions; their CSOs are clones */
   struct air_shader_info vinfo, finfo;
   void *vs_cso, *fs_cso, *velem, *blend, *dsa_none;
   uint32_t vs_shadow, fs_shadow;   /* the samplers each function takes through sample_compare */
   unsigned color_count;
   void *inline_cso[2][PIPE_MAX_SAMPLERS]; /* constexpr samplers: [0] the vertex's, [1] the fragment's */
   struct pipe_resource *cdata[2];  /* the module's constant tables of each stage, at AIR_CONSTANT_DATA_UBO */
   bool sysval_used[2];             /* each stage reads a system value (the table at AIR_SYSVAL_UBO) */
   unsigned stride[RWA_MAX_VERTEX_BUFFERS];
   unsigned blend_enabled_mask, color_write_masks, writes_depth;
   double times_ms[RWA_RENDER_TIMES];
};

struct rwa_render *
rwa_render_create(struct rwa_device *device, const void *vertex_bitcode, size_t vertex_size,
                  const char *vertex_entry, const void *fragment_bitcode, size_t fragment_size,
                  const char *fragment_entry, const struct rwa_render_shape *shape,
                  struct rwa_render_info *info, char *why, size_t why_size)
{
   if (!vertex_bitcode || vertex_size < 4) {
      say(why, why_size, "a render pipeline with no vertex function: the generated quad stage is "
                         "not built on panfrost yet");
      return NULL;
   }
   if (!fragment_bitcode || fragment_size < 4) {
      say(why, why_size, "%zu bytes is not a fragment shader module", fragment_size);
      return NULL;
   }
   if (!shape || shape->color_count > PIPE_MAX_COLOR_BUFS || shape->color_blend_count < shape->color_count) {
      say(why, why_size, "a pipeline with %u colour attachments and blend state for %u",
          shape ? shape->color_count : 0, shape ? shape->color_blend_count : 0);
      return NULL;
   }
   if (shape->sample_count > 1) {
      say(why, why_size, "%u samples per pixel: multisampled attachments are not implemented on "
                         "panfrost yet", shape->sample_count);
      return NULL;
   }
   if (shape->depth_format && shape->stencil_format &&
       shape->depth_format != shape->stencil_format) {
      say(why, why_size, "separate depth and stencil formats: panfrost takes one combined format");
      return NULL;
   }
   struct pipe_screen *screen = device->screen;
   struct pipe_context *pipe = device->pipe;
   struct rwa_render *render = calloc(1, sizeof(*render));
   if (!render) {
      say(why, why_size, "out of memory for a render pipeline");
      return NULL;
   }
   render->device = device;
   render->mem_ctx = ralloc_context(NULL);
   render->color_count = shape->color_count;

   for (unsigned i = 0; i < shape->color_count; i++) {
      const struct rwa_pixel_format *fmt = pixel_format(shape->color_format[i]);
      if (!fmt) {
         say_pixel_format(why, why_size, shape->color_format[i]);
         goto fail;
      }
      if (!screen->is_format_supported(screen, fmt->pipe, PIPE_TEXTURE_2D, 0, 0,
                                       PIPE_BIND_RENDER_TARGET)) {
         say(why, why_size, "%s cannot render to %s", screen->get_name(screen),
             util_format_short_name(fmt->pipe));
         goto fail;
      }
   }
   unsigned zs_mtl = shape->depth_format ? shape->depth_format : shape->stencil_format;
   if (zs_mtl) {
      const struct rwa_pixel_format *fmt = pixel_format(zs_mtl);
      if (!fmt) {
         say_pixel_format(why, why_size, zs_mtl);
         goto fail;
      }
      if (!screen->is_format_supported(screen, fmt->pipe, PIPE_TEXTURE_2D, 0, 0,
                                       PIPE_BIND_DEPTH_STENCIL)) {
         say(why, why_size, "%s cannot render depth to %s", screen->get_name(screen),
             util_format_short_name(fmt->pipe));
         goto fail;
      }
   }

   /* rodin: where a pipeline's time goes, in times_ms: fragment translated, vertex translated, the passes between,
    * vertex compiled, fragment compiled (rwa_render_times; the driver prints them for a slow pipeline) */
   int64_t rt0 = os_time_get_nano();
   /* the fragment function, then the vertex function, both through the frontend the kernels use */
   const char *error = NULL;
   /* rodin: from the translation cache when it is there (a millisecond, against 50-70 for CoreAnimation's) */
   char cache_path[256];
   air_cache_path('F', fragment_bitcode, fragment_size, fragment_entry, NULL, 0, cache_path);
   nir_shader *fs = air_cache_load(cache_path, render->mem_ctx, device->nir_options, &render->finfo);
   if (!fs) {
      struct air_constant_value *ffc = NULL;
      unsigned nfc = module_constants(render->mem_ctx, fragment_bitcode, fragment_size, &ffc);
      const struct air_to_nir_options fopts = { .constants = ffc, .num_constants = nfc };
      fs = air_to_nir(render->mem_ctx, fragment_bitcode, fragment_size, fragment_entry,
                      &fopts, device->nir_options, &render->finfo, &error);
      if (fs && render->finfo.stage == MESA_SHADER_FRAGMENT)
         air_cache_store(cache_path, fs, &render->finfo);
   }
   if (!fs) {
      say(why, why_size, "%s", error ? error : "the fragment module could not be translated");
      goto fail;
   }
   if (render->finfo.stage != MESA_SHADER_FRAGMENT) {
      say(why, why_size, "%s is not a fragment function",
          fragment_entry ? fragment_entry : "the function");
      goto fail;
   }

   /* the vertex function reads its [[stage_in]] attributes from the descriptor's layouts */
   struct air_stage_in si = { 0 };
   for (unsigned i = 0; i < RWA_MAX_VERTEX_ATTRIBUTES; i++) {
      si.attribute[i].format = shape->vertex_attribute[i].format;
      si.attribute[i].offset = shape->vertex_attribute[i].offset;
      si.attribute[i].buffer_index = shape->vertex_attribute[i].buffer_index;
   }
   for (unsigned k = 0; k < RWA_MAX_VERTEX_BUFFERS; k++) {
      si.layout[k].stride = shape->vertex_layout[k].stride;
      si.layout[k].step_function = shape->vertex_layout[k].step_function;
      si.layout[k].step_rate = shape->vertex_layout[k].step_rate;
   }
   int64_t rt1 = os_time_get_nano();
   render->times_ms[0] = (rt1 - rt0) / 1e6;
   air_cache_path('V', vertex_bitcode, vertex_size, vertex_entry, &si, sizeof(si), cache_path);
   nir_shader *vs = air_cache_load(cache_path, render->mem_ctx, device->nir_options, &render->vinfo);
   if (!vs) {
      struct air_constant_value *vfc = NULL;
      unsigned nvfc = module_constants(render->mem_ctx, vertex_bitcode, vertex_size, &vfc);
      const struct air_to_nir_options vopts = { .constants = vfc, .num_constants = nvfc,
                                                .stage_in = &si };
      vs = air_to_nir(render->mem_ctx, vertex_bitcode, vertex_size, vertex_entry, &vopts,
                      device->nir_options, &render->vinfo, &error);
      if (vs && render->vinfo.stage == MESA_SHADER_VERTEX)
         air_cache_store(cache_path, vs, &render->vinfo);
   }
   int64_t rt2 = os_time_get_nano();
   render->times_ms[1] = (rt2 - rt1) / 1e6;
   if (!vs) {
      say(why, why_size, "%s", error ? error : "the vertex module could not be translated");
      goto fail;
   }
   if (render->vinfo.stage != MESA_SHADER_VERTEX) {
      say(why, why_size, "%s is not a vertex function", vertex_entry ? vertex_entry : "the function");
      goto fail;
   }

   if (!refuse_graphics_resources(&render->vinfo, "the vertex function", why, why_size) ||
       !refuse_graphics_resources(&render->finfo, "the fragment function", why, why_size))
      goto fail;
   air_lower_sysvals_for_panfrost(vs);
   air_lower_sysvals_for_panfrost(fs);
   /* Metal lets a vertex function write varyings the fragment function does not read (CA's
    * fixed_vert_lph_spc writes a colour the attachment-clear fragment ignores). Left in, the extra
    * generic varying desynced the IDVS position/varying layout and the whole draw rasterised nothing
    * (metal_render_api_test kK: one unread half4 out and the triangle vanished). Drop the vertex outputs
    * the fragment does not read, as a GL/VK linker does; the pass skips everything below VARYING_SLOT_VAR0,
    * so gl_Position and the point size are kept. Run after sysval lowering gave the fragment its
    * frag_coord position input, so a fragment that samples it still pins the slot. */
   nir_remove_unused_varyings(vs, fs);
   air_lower_for_panfrost(vs);
   air_lower_for_panfrost(fs);
   render->sysval_used[0] = vs->info.num_ubos > AIR_SYSVAL_UBO;
   render->sysval_used[1] = fs->info.num_ubos > AIR_SYSVAL_UBO;
   bool cdata_used[2];
   cdata_used[0] = lower_constant_data(vs);
   cdata_used[1] = lower_constant_data(fs);
   if (!refuse_unbacked(vs, "the vertex function", false, why, why_size) ||
       !refuse_unbacked(fs, "the fragment function", false, why, why_size))
      goto fail;
   /* each stage's module constant data, uploaded once, bound at AIR_CONSTANT_DATA_UBO at draw -- but
    * only when a load_constant actually survived specialisation (cdata_used). Uploading and binding it
    * for an unread table padded the stage's constant-buffer array to slot 31 and the draw drew nothing. */
   for (unsigned s = 0; s < 2; s++) {
      const struct air_shader_info *si = s == 0 ? &render->vinfo : &render->finfo;
      if (!cdata_used[s] || !si->constant_data_size)
         continue;
      render->cdata[s] = upload_constant_data(device, si->constant_data, si->constant_data_size,
                                              why, why_size);
      if (!render->cdata[s])
         goto fail;
   }
   /* each stage's constexpr samplers: one state object per declared sampler, made now */
   for (unsigned s = 0; s < 2; s++) {
      const struct air_shader_info *si = s == 0 ? &render->vinfo : &render->finfo;
      for (unsigned i = 0; i < si->num_resources; i++) {
         const struct air_resource *r = &si->resources[i];
         if (r->unused || r->kind != AIR_RESOURCE_SAMPLER || !r->inline_sampler)
            continue;
         if (r->index >= PIPE_MAX_SAMPLERS) {
            say(why, why_size, "%s constexpr sampler %u is past the samplers Gallium has",
                s == 0 ? "the vertex function" : "the fragment function", r->index);
            goto fail;
         }
         render->inline_cso[s][r->index] = inline_sampler_cso(device, &r->sampler, r->index, why, why_size);
         if (!render->inline_cso[s][r->index])
            goto fail;
      }
   }
   if (!link_varyings(vs, fs, why, why_size))
      goto fail;
   render->vs_shadow = shadow_mask_of(vs);
   render->fs_shadow = shadow_mask_of(fs);
   render->writes_depth = fragment_writes_depth(fs) ? 1 : 0;

   /* the vertex elements: each used attribute is fetched in the format its descriptor names, from
    * the buffer the descriptor names, at the step the layout gives */
   struct pipe_vertex_element elems[PIPE_MAX_ATTRIBS] = { 0 };
   unsigned count = 0;
   for (unsigned i = 0; i < render->vinfo.num_vertex_attributes; i++) {
      const struct air_vertex_attribute *a = &render->vinfo.vertex_attributes[i];
      if (!a->used || a->driver_location == ~0u)
         continue;
      if (a->index >= RWA_MAX_VERTEX_ATTRIBUTES || a->driver_location >= PIPE_MAX_ATTRIBS) {
         say(why, why_size, "vertex attribute %u is out of range", a->index);
         goto fail;
      }
      const struct rwa_vertex_attribute *d = &shape->vertex_attribute[a->index];
      const char *shown = a->type_name ? a->type_name : (a->name ? a->name : "unnamed");
      if (d->format == 0) {
         say(why, why_size, "vertex attribute %u (%s) is read, and the vertex descriptor configures "
                            "no format for it", a->index, shown);
         goto fail;
      }
      const struct rwa_vertex_format *f = vertex_format(d->format);
      if (!f) {
         say(why, why_size, "vertex attribute %u: MTLVertexFormat %u is not one this panfrost "
                            "slice fetches", a->index, d->format);
         goto fail;
      }
      if (f->delivers != a->base_type) {
         say(why, why_size, "vertex attribute %u (%s) is read as a different base type from %s, "
                            "which delivers one", a->index, shown, f->name);
         goto fail;
      }
      if (d->buffer_index >= RWA_MAX_VERTEX_BUFFERS || d->offset > 0xffff) {
         say(why, why_size, "vertex attribute %u: buffer %u at offset %u is out of range",
             a->index, d->buffer_index, d->offset);
         goto fail;
      }
      const struct rwa_vertex_layout *l = &shape->vertex_layout[d->buffer_index];
      unsigned divisor;
      if (l->step_function == 1)            /* MTLVertexStepFunctionPerVertex */
         divisor = 0;
      else if (l->step_function == 2)       /* MTLVertexStepFunctionPerInstance */
         divisor = l->step_rate ? l->step_rate : 1;
      else {
         say(why, why_size, "buffer %u steps by MTLVertexStepFunction %u, and panfrost binds "
                            "per-vertex and per-instance steps only", d->buffer_index,
             l->step_function);
         goto fail;
      }
      elems[a->driver_location] = (struct pipe_vertex_element){
         .src_format = f->pipe,
         .src_offset = d->offset,
         .src_stride = l->stride,
         .vertex_buffer_index = d->buffer_index,
         .instance_divisor = divisor,
      };
      render->stride[d->buffer_index] = l->stride;
      count = MAX2(count, a->driver_location + 1);
   }
   render->velem = pipe->create_vertex_elements_state(pipe, count, elems);
   if (!render->velem) {
      say(why, why_size, "the GPU driver would not make the vertex elements");
      goto fail;
   }

   /* the blend state of each colour attachment, as air_metal.c's blend_state_from_metal reads it */
   static const unsigned ops[] = {
      PIPE_BLEND_ADD, PIPE_BLEND_SUBTRACT, PIPE_BLEND_REVERSE_SUBTRACT, PIPE_BLEND_MIN,
      PIPE_BLEND_MAX,
   };
   struct pipe_blend_state blend = { 0 };
   blend.independent_blend_enable = shape->color_count > 1;
   blend.max_rt = shape->color_count ? shape->color_count - 1 : 0;
   for (unsigned i = 0; i < shape->color_count; i++) {
      const struct rwa_color_blend *b = &shape->color_blend[i];
      struct pipe_rt_blend_state *rt = &blend.rt[i];
      char what[96];
      if (b->write_mask > 0xf) {
         say(why, why_size, "colour attachment %u writes with mask 0x%x, and MTLColorWriteMask is "
                            "four bits", i, b->write_mask);
         goto fail;
      }
      /* MTLColorWriteMask has Red at bit 3 and Alpha at bit 0; Gallium's PIPE_MASK_R is 0x1 and
       * PIPE_MASK_A is 0x8. The info keeps Metal's order, as air_metal.h's color_write_masks does. */
      rt->colormask = ((b->write_mask & 8) >> 3) | ((b->write_mask & 4) >> 1) |
                      ((b->write_mask & 2) << 1) | ((b->write_mask & 1) << 3);
      render->color_write_masks |= b->write_mask << (4 * i);
      /* rodin: an attachment this pipeline does not write (MTLColorWriteMaskNone), kept by blending (src * 0 +
       * dst * 1) under a full mask instead. A colormask of 0 turns the render target off for the draw on
       * Valhall, and a framebuffer fetch of it then reads zero: xnu106's mtest, draw 2 fetching colour 1 with
       * colour 1 masked off -- which is how CoreAnimation draws every shadow, mask and rounded corner. */
      if (b->write_mask == 0 && shape->color_count > 1) {
         rt->colormask = PIPE_MASK_RGBA;
         rt->blend_enable = 1;
         rt->rgb_func = PIPE_BLEND_ADD;
         rt->rgb_src_factor = PIPE_BLENDFACTOR_ZERO;
         rt->rgb_dst_factor = PIPE_BLENDFACTOR_ONE;
         rt->alpha_func = PIPE_BLEND_ADD;
         rt->alpha_src_factor = PIPE_BLENDFACTOR_ZERO;
         rt->alpha_dst_factor = PIPE_BLENDFACTOR_ONE;
         continue;
      }
      if (!b->blending_enabled)
         continue;
      unsigned sf, df, asf, adf;
      if (b->rgb_blend_operation >= ARRAY_SIZE(ops) || b->alpha_blend_operation >= ARRAY_SIZE(ops)) {
         say(why, why_size, "colour attachment %u blends with an operation past MTLBlendOperation's "
                            "five", i);
         goto fail;
      }
      snprintf(what, sizeof(what), "colour attachment %u's source colour factor", i);
      if (!blend_factor_from_metal(b->source_rgb_blend_factor, false, &sf, what, why, why_size))
         goto fail;
      snprintf(what, sizeof(what), "colour attachment %u's destination colour factor", i);
      if (!blend_factor_from_metal(b->destination_rgb_blend_factor, false, &df, what, why, why_size))
         goto fail;
      snprintf(what, sizeof(what), "colour attachment %u's source alpha factor", i);
      if (!blend_factor_from_metal(b->source_alpha_blend_factor, true, &asf, what, why, why_size))
         goto fail;
      snprintf(what, sizeof(what), "colour attachment %u's destination alpha factor", i);
      if (!blend_factor_from_metal(b->destination_alpha_blend_factor, true, &adf, what, why,
                                   why_size))
         goto fail;
      rt->blend_enable = 1;
      rt->rgb_func = ops[b->rgb_blend_operation];
      rt->rgb_src_factor = sf;
      rt->rgb_dst_factor = df;
      rt->alpha_func = ops[b->alpha_blend_operation];
      rt->alpha_src_factor = asf;
      rt->alpha_dst_factor = adf;
      render->blend_enabled_mask |= 1u << i;
   }
   render->blend = pipe->create_blend_state(pipe, &blend);
   if (!render->blend) {
      say(why, why_size, "the GPU driver would not make the blend state");
      goto fail;
   }
   /* a draw that names no depth/stencil state is given this one: no test, no write */
   render->dsa_none = pipe->create_depth_stencil_alpha_state(pipe,
      &(struct pipe_depth_stencil_alpha_state){ 0 });
   if (!render->dsa_none) {
      say(why, why_size, "the GPU driver would not make the depth/stencil state");
      goto fail;
   }

   /* the shaders: the CSOs take their own clones, and the translated functions stay with mem_ctx.
    * rodin: their half-precision float arithmetic done in 32 bits (rodin_widen_half). CoreAnimation's "lph" shaders
    * place a shape's inner part and its anti-aliased rim with half arithmetic; on the Mali, true fp16, the two did
    * not meet and left one-pixel gaps the wallpaper showed through (xnu115: Control Center's platters outlined in
    * dashed light lines, diagonal ticks at the corners). */
   constant_reach(vs, render->reach[0]);
   constant_reach(fs, render->reach[1]);
   nir_shader *vs_clone = nir_shader_clone(NULL, vs), *fs_clone = nir_shader_clone(NULL, fs);
   NIR_PASS(_, vs_clone, nir_lower_bit_size, rodin_widen_half, NULL);
   NIR_PASS(_, fs_clone, nir_lower_bit_size, rodin_widen_half, NULL);
   int64_t rt3 = os_time_get_nano();
   render->times_ms[2] = (rt3 - rt2) / 1e6;
   render->vs_cso = pipe->create_vs_state(pipe, &(struct pipe_shader_state){
      .type = PIPE_SHADER_IR_NIR, .ir.nir = vs_clone });
   int64_t rt4 = os_time_get_nano();
   render->times_ms[3] = (rt4 - rt3) / 1e6;
   render->fs_cso = pipe->create_fs_state(pipe, &(struct pipe_shader_state){
      .type = PIPE_SHADER_IR_NIR, .ir.nir = fs_clone });
   render->times_ms[4] = (os_time_get_nano() - rt4) / 1e6;
   if (!render->vs_cso || !render->fs_cso) {
      say(why, why_size, "the GPU driver would not compile the pipeline's %s",
          !render->vs_cso ? "vertex function" : "fragment function");
      goto fail;
   }

   if (info) {
      memset(info, 0, sizeof(*info));
      unsigned vtex, vsmp;
      count_bindings(&render->vinfo, &info->vertex_buffers, &vtex, &vsmp);
      count_bindings(&render->finfo, &info->fragment_buffers, &info->fragment_textures,
                     &info->fragment_samplers);
      info->generated_vertex_stage = 0;
      info->fragment_writes_depth = render->writes_depth;
      info->blend_enabled_mask = render->blend_enabled_mask;
      info->color_write_masks = render->color_write_masks;
      info->vertex_attribute_count = 0;
      for (unsigned i = 0; i < render->vinfo.num_vertex_attributes; i++) {
         const struct air_vertex_attribute *a = &render->vinfo.vertex_attributes[i];
         if (!a->used)
            continue;
         info->vertex_attribute_count++;
         if (a->driver_location < 16)
            info->vertex_attribute_index[a->driver_location] = a->index;
         info->vertex_streams = MAX2(info->vertex_streams,
                                     shape->vertex_attribute[a->index].buffer_index + 1);
         info->vertex_stream_mask |= 1u << shape->vertex_attribute[a->index].buffer_index;
      }
      info->vertex_buffers = MAX2(info->vertex_buffers, info->vertex_streams);
   }
   return render;

fail:
   rwa_render_destroy(render);
   return NULL;
}

void
rwa_render_destroy(struct rwa_render *render)
{
   if (!render)
      return;
   struct rwa_device *device = render->device;
   struct pipe_context *pipe = device->pipe;
   /* unbind only the states this pipeline currently owns on the context */
   if (render->vs_cso) {
      if (device->bound_vs == render->vs_cso) {
         pipe->bind_vs_state(pipe, NULL);
         device->bound_vs = NULL;
      }
      pipe->delete_vs_state(pipe, render->vs_cso);
   }
   if (render->fs_cso) {
      if (device->bound_fs == render->fs_cso) {
         pipe->bind_fs_state(pipe, NULL);
         device->bound_fs = NULL;
      }
      pipe->delete_fs_state(pipe, render->fs_cso);
   }
   if (render->velem) {
      if (device->bound_velem == render->velem) {
         pipe->bind_vertex_elements_state(pipe, NULL);
         device->bound_velem = NULL;
      }
      pipe->delete_vertex_elements_state(pipe, render->velem);
   }
   if (render->blend) {
      if (device->bound_blend == render->blend) {
         pipe->bind_blend_state(pipe, NULL);
         device->bound_blend = NULL;
      }
      pipe->delete_blend_state(pipe, render->blend);
   }
   if (render->dsa_none) {
      if (device->bound_dsa == render->dsa_none) {
         pipe->bind_depth_stencil_alpha_state(pipe, NULL);
         device->bound_dsa = NULL;
      }
      pipe->delete_depth_stencil_alpha_state(pipe, render->dsa_none);
   }
   for (unsigned s = 0; s < 2; s++) {
      if (render->cdata[s]) {
         rwa_scrub_buffer(device, render->cdata[s], NULL, 0);
         pipe_resource_reference(&render->cdata[s], NULL);
      }
      for (unsigned i = 0; i < PIPE_MAX_SAMPLERS; i++) {
         if (render->inline_cso[s][i]) {
            rwa_scrub_sampler_cso(device, render->inline_cso[s][i], NULL);
            pipe->delete_sampler_state(pipe, render->inline_cso[s][i]);
         }
      }
   }
   ralloc_free(render->mem_ctx);
   free(render);
}

void
rwa_set_pipe_lock(void (*enter)(void), void (*leave)(void))
{
   pipe_enter = enter;
   pipe_leave = leave;
}

void
rwa_render_times(const struct rwa_render *render, double ms[RWA_RENDER_TIMES])
{
   /* the translation times are not measured on panfrost: each reads as zero */
   for (unsigned i = 0; i < RWA_RENDER_TIMES; i++)
      ms[i] = render ? render->times_ms[i] : 0.0;
}

void
rwa_draw_wait(int wait)
{
   draws_wait = wait != 0;
}

int
rwa_render_draw(struct rwa_render *render, const struct rwa_draw *draw, char *why, size_t why_size)
{
   struct rwa_device *device = render->device;
   struct pipe_context *pipe = device->pipe;
   struct pipe_surface cs[PIPE_MAX_COLOR_BUFS] = { 0 }, zs = { 0 };
   struct stage_bind *vst = &device->scratch_bind[0], *fst = &device->scratch_bind[1];
   bool vbound = false, fbound = false;
   enum mesa_prim prim;
   unsigned index_size = 0;
   int rc = -1;

   if (!draw) {
      say(why, why_size, "a draw with no description");
      return -1;
   }
   if (draw->color_count > PIPE_MAX_COLOR_BUFS) {
      say(why, why_size, "a draw with %u colour attachments, and Metal allows %u",
          draw->color_count, (unsigned)PIPE_MAX_COLOR_BUFS);
      return -1;
   }
   if (draw->color_count != render->color_count) {
      say(why, why_size, "this draw has %u colour attachments and the pipeline has %u",
          draw->color_count, render->color_count);
      return -1;
   }
   unsigned nr_cbufs = MIN2(draw->color_count, (unsigned)PIPE_MAX_COLOR_BUFS);
   if (!mesa_prim_from_metal(draw->primitive, &prim, why, why_size))
      return -1;
   if (draw->index_buffer) {
      if (!index_size_from_metal(draw->index_type, &index_size, why, why_size))
         return -1;
      if (draw->index_buffer_offset % index_size) {
         say(why, why_size, "an index buffer offset of %zu is not a multiple of the %u-byte index",
             draw->index_buffer_offset, index_size);
         return -1;
      }
      if (draw->vertex_start) {
         say(why, why_size, "an indexed draw starts at vertex %u, and must start at zero",
             draw->vertex_start);
         return -1;
      }
   } else if (draw->base_vertex) {
      say(why, why_size, "a non-indexed draw with base vertex %d, which must be zero", draw->base_vertex);
      return -1;
   }

   struct rwa_texture *first = draw->color_count ? draw->color[0] : draw->depth;
   if (!first) {
      say(why, why_size, "a draw with no attachment");
      return -1;
   }
   unsigned level0 = draw->color_count && draw->color_level ? draw->color_level[0] : 0;
   unsigned w = u_minify(first->res->width0, level0);
   unsigned h = u_minify(first->res->height0, level0);

   for (unsigned i = 0; i < nr_cbufs; i++) {
      if (!draw->color[i]) {
         say(why, why_size, "colour attachment %u has no texture", i);
         return -1;
      }
   }
   if (pipe_enter)
      pipe_enter();
   for (unsigned i = 0; i < nr_cbufs; i++) {
      surface_target(draw->color[i]);
      surface_init(&cs[i], draw->color[i], draw->color_level ? draw->color_level[i] : 0,
                   draw->color_layer ? draw->color_layer[i] : 0);
   }
   if (draw->depth)
      surface_init(&zs, draw->depth, 0, 0);

   struct pipe_framebuffer_state fb = { 0 };
   fb.width = w;
   fb.height = h;
   fb.layers = 1;
   fb.nr_cbufs = nr_cbufs;
   for (unsigned i = 0; i < nr_cbufs; i++)
      fb.cbufs[i] = cs[i];
   if (draw->depth)
      fb.zsbuf = zs;
   /* bound only when it changes: the batch of the previous draw of this pass stays open (see fb_bound) */
   if (!fb_same(&device->fb_bound, &fb)) {
      util_copy_framebuffer_state(&device->fb_bound, &fb);
      pipe->set_framebuffer_state(pipe, &fb);
   }

   struct pipe_viewport_state vp = { 0 };
   viewport_for(draw, w, h, &vp);
   struct pipe_scissor_state sc = { .minx = 0, .miny = 0, .maxx = w, .maxy = h };
   if (draw->scissor) {
      sc.minx = MIN2(draw->scissor[0], w);
      sc.miny = MIN2(draw->scissor[1], h);
      sc.maxx = MIN2(draw->scissor[0] + draw->scissor[2], w);
      sc.maxy = MIN2(draw->scissor[1] + draw->scissor[3], h);
   }
   for (unsigned i = 0; i < nr_cbufs; i++) {
      if (draw->clear_colors ? (draw->clear_mask & (1u << i)) != 0 : draw->clear_color != NULL)
         surface_wrote_all(draw->color[i]);
      else
         surface_wrote(draw->color[i], sc.minx, sc.miny, sc.maxx, sc.maxy);
   }
   /* the load actions run before the draw, as Metal's do at the start of the pass */
   clear_bound(device, pipe, draw, cs, &zs, &sc);
   if (!device->vp_valid || memcmp(&device->bound_vp, &vp, sizeof(vp)) != 0) {
      pipe->set_viewport_states(pipe, 0, 1, &vp);
      device->bound_vp = vp;
      device->vp_valid = true;
   }
   if (!device->sc_valid || memcmp(&device->bound_sc, &sc, sizeof(sc)) != 0) {
      pipe->set_scissor_states(pipe, 0, 1, &sc);
      device->bound_sc = sc;
      device->sc_valid = true;
   }

   if (device->bound_blend != render->blend) {
      pipe->bind_blend_state(pipe, render->blend);
      device->bound_blend = render->blend;
   }
   void *dsa = draw->depth_stencil ? draw->depth_stencil->cso : render->dsa_none;
   if (device->bound_dsa != dsa) {
      pipe->bind_depth_stencil_alpha_state(pipe, dsa);
      device->bound_dsa = dsa;
   }
   struct pipe_stencil_ref sr = {
      .ref_value = { (uint8_t)draw->stencil_reference[0], (uint8_t)draw->stencil_reference[1] }
   };
   if (!device->sr_valid || sr.ref_value[0] != device->bound_sr.ref_value[0] ||
       sr.ref_value[1] != device->bound_sr.ref_value[1]) {
      pipe->set_stencil_ref(pipe, sr);
      device->bound_sr = sr;
      device->sr_valid = true;
   }

   /* rodin: look up or cache the rasterizer CSO instead of allocating/freeing one on every draw */
   struct pipe_rasterizer_state rst = { 0 };
   rst.cull_face = draw->cull_mode == 1 ? PIPE_FACE_FRONT
                   : draw->cull_mode == 2 ? PIPE_FACE_BACK : PIPE_FACE_NONE;
   rst.front_ccw = draw->winding == 1;
   rst.fill_front = rst.fill_back = draw->fill_mode == 1 ? PIPE_POLYGON_MODE_LINE
                                                          : PIPE_POLYGON_MODE_FILL;
   rst.depth_clip_near = rst.depth_clip_far = draw->depth_clamp ? 0 : 1;
   rst.offset_tri = draw->depth_bias != 0 || draw->depth_slope_scale != 0;
   rst.offset_units = draw->depth_bias;
   rst.offset_scale = draw->depth_slope_scale;
   rst.offset_clamp = draw->depth_bias_clamp;
   rst.half_pixel_center = 1;
   rst.bottom_edge_rule = 1;
   /* rodin: the scissor set above is only applied with this on. Without it every -setScissorRect: was ignored:
    * an opening or closing app's content ran past its card to the bottom of the screen (xnu112's video) */
   rst.scissor = 1;
   /* rodin: Metal's lines are one pixel wide and its points take their size from the vertex function; the rasterizer
    * state left them at 0. CoreAnimation draws lines (its "...Lln..." pipelines) along shapes' edges, and at width 0
    * they came out as dashes: the dashed outlines of Control Center's platters (xnu115/116). */
   rst.line_width = 1.0f;
   rst.point_size = 1.0f;
   rst.point_size_per_vertex = 1;
   void *rast = rwa_get_rasterizer(device, &rst);
   if (!rast) {
      say(why, why_size, "the GPU driver would not make the rasterizer state");
      goto out;
   }
   if (device->bound_rast != rast) {
      pipe->bind_rasterizer_state(pipe, rast);
      device->bound_rast = rast;
   }

   struct pipe_vertex_buffer vbs[PIPE_MAX_ATTRIBS];
   unsigned nvb = MIN2(draw->vertex_stream_count, (unsigned)PIPE_MAX_ATTRIBS);
   if (nvb)
      memset(vbs, 0, nvb * sizeof(vbs[0]));
   for (unsigned k = 0; k < nvb; k++) {
      const struct rwa_vertex_stream *s = &draw->vertex_streams[k];
      if (!s->buffer)
         continue;
      vbs[k].buffer.resource = s->buffer->res;
      vbs[k].buffer_offset = (unsigned)s->offset;
   }
   if (!device->vb_valid || nvb != device->bound_nvb ||
       (nvb && memcmp(vbs, device->bound_vbs, nvb * sizeof(vbs[0])) != 0)) {
      pipe->set_vertex_buffers(pipe, nvb, nvb ? vbs : NULL);
      if (nvb)
         memcpy(device->bound_vbs, vbs, nvb * sizeof(vbs[0]));
      if (device->bound_nvb > nvb)
         memset(&device->bound_vbs[nvb], 0, (device->bound_nvb - nvb) * sizeof(device->bound_vbs[0]));
      device->bound_nvb = nvb;
      device->vb_valid = true;
   }
   if (device->bound_velem != render->velem) {
      pipe->bind_vertex_elements_state(pipe, render->velem);
      device->bound_velem = render->velem;
   }

   if (bind_render_stage(device, &render->vinfo, &draw->vertex, render->vs_shadow, render->inline_cso[0], render->cdata[0],
                         render->reach[0],
                         draw->vertex_buffer_table, draw->vertex_buffer_table_count,
                         vst, "the vertex function", why, why_size) < 0)
      goto out;
   vbound = true;
   if (bind_render_stage(device, &render->finfo, &draw->fragment, render->fs_shadow, render->inline_cso[1], render->cdata[1],
                         render->reach[1],
                         draw->fragment_buffer_table, draw->fragment_buffer_table_count,
                         fst, "the fragment function", why, why_size) < 0)
      goto out;
   fbound = true;
   /* the vertex stage's base instance, in device->sysval_draw at AIR_SYSVAL_UBO */
   if (render->sysval_used[0] || render->sysval_used[1]) {
      memset(device->sysval_draw, 0, sizeof(device->sysval_draw));
      device->sysval_draw[0] = draw->base_instance;
   }
   if (render->sysval_used[0]) {   /* only a vertex function that reads a sysval binds the table */
      if (vst->cb[AIR_SYSVAL_UBO].buffer) {
         say(why, why_size, "%s binds a constant buffer at index %u, where the system values are",
             "the vertex function", AIR_SYSVAL_UBO);
         goto out;
      }
      vst->cb[AIR_SYSVAL_UBO].user_buffer = device->sysval_draw;
      vst->cb[AIR_SYSVAL_UBO].buffer_size = AIR_SYSVAL_BYTES;
      vst->num_cb = MAX2(vst->num_cb, AIR_SYSVAL_UBO + 1);
   }
   if (render->sysval_used[1]) {
      if (fst->cb[AIR_SYSVAL_UBO].buffer) {
         say(why, why_size, "%s binds a constant buffer at index %u, where the system values are",
             "the fragment function", AIR_SYSVAL_UBO);
         goto out;
      }
      fst->cb[AIR_SYSVAL_UBO].user_buffer = device->sysval_draw;
      fst->cb[AIR_SYSVAL_UBO].buffer_size = AIR_SYSVAL_BYTES;
      fst->num_cb = MAX2(fst->num_cb, AIR_SYSVAL_UBO + 1);
   }
   apply_stage_cached(device, 0, MESA_SHADER_VERTEX, vst);
   apply_stage_cached(device, 1, MESA_SHADER_FRAGMENT, fst);
   if (device->bound_vs != render->vs_cso) {
      pipe->bind_vs_state(pipe, render->vs_cso);
      device->bound_vs = render->vs_cso;
   }
   if (device->bound_fs != render->fs_cso) {
      pipe->bind_fs_state(pipe, render->fs_cso);
      device->bound_fs = render->fs_cso;
   }

   struct pipe_draw_info info = { 0 };
   info.mode = prim;
   info.index_size = index_size;
   info.instance_count = draw->instance_count ? draw->instance_count : 1;
   info.start_instance = draw->base_instance;
   info.max_index = ~0u;
   if (draw->index_buffer)
      info.index.resource = draw->index_buffer->res;
   struct pipe_draw_start_count_bias dr = {
      .start = index_size ? (unsigned)(draw->index_buffer_offset / index_size) : draw->vertex_start,
      .count = draw->vertex_count,
      .index_bias = index_size ? draw->base_vertex : 0,
   };
   pipe->draw_vbo(pipe, &info, 0, NULL, &dr, 1);

   if (draws_wait) {
      rc = wait_for_gpu(device, "draw", why, why_size);
      rwa_flush_user_ubos(device);
   } else {
      /* rodin: no flush here. A flush after each draw ended the tile batch each time, so every draw of a
       * pass was a pass of its own over the whole framebuffer (its attachments loaded and stored again),
       * and the GPU's 4-deep queue kept the committing thread waiting: xnu111, 2.5-5 s of every 5 in
       * -commit for 40-130 frames, 0.4 ms a draw. The draws of a pass are one batch now; the command
       * buffer's rwa_finish flushes, and panfrost flushes a batch whose output a later one reads. */
      rc = 0;
      /* rodin: the pass is over and these attachments' contents with it (MTLStoreActionDontCare): CoreAnimation's
       * scratch, 11 MB a full-screen pass, is not written to memory */
      for (unsigned i = 0; i < nr_cbufs; i++)
         if (draw->discard_mask & (1u << i))
            pipe->invalidate_resource(pipe, draw->color[i]->res);
   }

out:
   if (vbound) {
      release_ephemeral_stage(device, 0, MESA_SHADER_VERTEX, vst);
   } else {
      for (unsigned i = 0; i < vst->num_cb; i++)
         pipe_resource_reference(&vst->realigned[i], NULL);
      clear_stage_bind(vst);
   }
   if (fbound) {
      release_ephemeral_stage(device, 1, MESA_SHADER_FRAGMENT, fst);
   } else {
      for (unsigned i = 0; i < fst->num_cb; i++)
         pipe_resource_reference(&fst->realigned[i], NULL);
      clear_stage_bind(fst);
   }
   if (pipe_leave)
      pipe_leave();
   return rc;
}

int
rwa_ir3_cost(const void *bitcode, size_t size, const char *entry, unsigned chip_id,
             struct rwa_ir3_cost *cost, char *why, size_t why_size)
{
   STUB("rwa_ir3_cost (an Adreno cost model; there is none for panfrost)");
   say(why, why_size, "the Adreno cost model does not apply to panfrost");
   return -1;
}

int
rwa_ir3_pair_cost(const void *vertex_bitcode, size_t vertex_size, const char *vertex_entry,
                  const void *fragment_bitcode, size_t fragment_size, const char *fragment_entry,
                  unsigned chip_id, struct rwa_ir3_cost *vcost, struct rwa_ir3_cost *fcost,
                  unsigned *linked, unsigned *inputs, char *why, size_t why_size)
{
   STUB("rwa_ir3_pair_cost (an Adreno cost model; there is none for panfrost)");
   say(why, why_size, "the Adreno cost model does not apply to panfrost");
   return -1;
}
