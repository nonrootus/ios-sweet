/*
 * Copyright © 2026 HakiOS contributors
 * SPDX-License-Identifier: MIT
 */

/*
 * AIR -> NIR: Metal shaders (the LLVM bitcode inside a .metallib) into NIR.
 * See components/metal/docs/air.md for the design and the mapping
 * tables this follows.
 */

#ifndef NIR_AIR_H
#define NIR_AIR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "compiler/shader_enums.h"
#include "nir.h"
#include "nir_builder.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct nir_shader nir_shader;
typedef struct nir_shader_compiler_options nir_shader_compiler_options;

/* -- the .metallib container ---------------------------------------------- */

struct air_metallib_function {
   const char *name;
   int type;               /* the container's TYPE tag, see air_metallib_type_name() */
   const void *bitcode;    /* the module, still in its 0x0B17C0DE wrapper */
   size_t bitcode_size;
};

struct air_metallib {
   unsigned version_major, version_minor;
   unsigned num_functions;
   struct air_metallib_function *functions;
};

bool air_metallib_parse(void *mem_ctx, const void *data, size_t size,
                        struct air_metallib *lib, const char **error);
const char *air_metallib_type_name(int type);

/* -- what the translated shader expects of the runtime ---------------------- */

enum air_resource_kind {
   AIR_RESOURCE_CONSTANT_BUFFER,    /* UBO at .index */
   AIR_RESOURCE_DEVICE_BUFFER,      /* SSBO at .index */
   AIR_RESOURCE_THREADGROUP_BUFFER, /* sized at dispatch */
   AIR_RESOURCE_TEXTURE,            /* sampler view at .index */
   AIR_RESOURCE_IMAGE,              /* storage image at .index */
   AIR_RESOURCE_SAMPLER,            /* sampler state at .index */
};

/* A `constexpr sampler` of the shader's own, its 64-bit state word decoded
 * (air_decode_sampler_state). The layout and the three sources it was read from
 * are in components/metal/docs/air.md (the sampler word's table): address s, t, r at
 * bits 0-8, mag and min filter 9-12, mip filter 13-14, pixel coordinates 15,
 * compare function 16-19 (AIR's numbering: 0 none, 1 less ... 7 always, 8 never,
 * the default), max anisotropy - 1 at 20-23, lod min and max as halves at 24-55,
 * border colour 56-57, reduction 58-59.
 */
enum air_sampler_address {
   AIR_SAMPLER_CLAMP_TO_ZERO = 0,    /* transparent black outside: not a border mode */
   AIR_SAMPLER_CLAMP_TO_EDGE = 1,
   AIR_SAMPLER_REPEAT = 2,
   AIR_SAMPLER_MIRRORED_REPEAT = 3,
   AIR_SAMPLER_CLAMP_TO_BORDER = 4,
};

enum air_sampler_filter {
   AIR_SAMPLER_NEAREST = 0,
   AIR_SAMPLER_LINEAR = 1,
   AIR_SAMPLER_BICUBIC = 2,
};

enum air_sampler_mip_filter {
   AIR_SAMPLER_MIP_NONE = 0,
   AIR_SAMPLER_MIP_NEAREST = 1,
   AIR_SAMPLER_MIP_LINEAR = 2,
};

struct air_sampler_state {
   unsigned address[3];
   unsigned mag_filter, min_filter, mip_filter;
   bool pixel_coord;            /* coordinates in texels, not normalized */
   unsigned compare_func;       /* AIR's numbering, see above */
   unsigned max_anisotropy;     /* 1..16 */
   unsigned lod_min, lod_max;   /* the halves' bits */
   unsigned border_color;
   unsigned reduction;
};

struct air_sampler_state air_decode_sampler_state(uint64_t word);

struct air_resource {
   enum air_resource_kind kind;
   unsigned index;   /* Metal's [[buffer(n)]], [[texture(n)]], [[sampler(n)]] */
   unsigned size;    /* air.buffer_size when given, else 0 */
   bool read, write;
   unsigned param;   /* the entry point's parameter; ~0u for an inline sampler */
   const char *name; /* air.arg_name */
   const char *type_name;

   /* A sampler the shader declares itself (Metal's constexpr sampler) rather
    * than one the API binds: the runtime has to create it from this state
    * word and bind it at .index, which the frontend assigns after the API's
    * samplers. The word's layout is not decoded yet -- see docs/air.md.
    */
   bool inline_sampler;
   uint64_t sampler_state;
   struct air_sampler_state sampler;  /* sampler_state decoded, for an inline sampler */

   int raster_order_group;   /* Metal's [[raster_order_group(n)]], -1 for none */

   /* A member of an argument buffer: the Metal buffer index of the buffer that
    * holds it (set) and its [[id(n)]] in it; ~0u for both when the resource is
    * a direct argument, which Metal names by .index. */
   unsigned argbuf_set, argbuf_id;

   /* nothing in the shader, once specialized, reads it: a runtime need not bind it */
   bool unused;

   /* An image the shader writes at one mip level other than the base (Metal's
    * texture.write(value, coord, lod)): the level itself, or -- level_from_buffer -- the
    * level_bytes-byte unsigned word at byte level_offset of the constant buffer bound at
    * Metal index level_buffer, which the runtime reads when it binds the image and binds
    * the view at. The shader writes level 0 of that view. All zero: the base level. */
   unsigned level;
   bool level_from_buffer;
   unsigned level_buffer, level_offset, level_bytes;
   bool level_float;     /* the word is a 32-bit float and the level the whole number below it */
   int level_bias;       /* added to the word (CoreAnimation's variable blur writes at mip - 1) */
   bool level_written;   /* (the translator's: a write has decided the level) */

   /* An image that is another level of the image at slot alias_of: a shader that writes one
    * texture at two mip levels (a mipmap kernel, CoreRE's) gets a slot per level, and a
    * runtime binds the texture bound at alias_of in each, at that slot's level. It counts in
    * no total a driver fills -- the application binds alias_of only. */
   bool alias;
   unsigned alias_of;
};

/* the type a vertex attribute is read as: its format converts to this */
enum air_attribute_base_type {
   AIR_ATTRIB_FLOAT,
   AIR_ATTRIB_INT,
   AIR_ATTRIB_UINT,
};

/* a vertex function's [[stage_in]] attribute */
struct air_vertex_attribute {
   unsigned index;            /* air.location_index: Metal's [[attribute(n)]] */
   unsigned location;         /* gl_vert_attrib: VERT_ATTRIB_GENERIC0 + index */
   unsigned driver_location;  /* the shader's input slot, ~0u when it has none */
   unsigned components;
   unsigned bit_size;         /* as declared; the input itself is 32 bits */
   enum air_attribute_base_type base_type;
   const char *name;          /* air.arg_name */
   const char *type_name;     /* air.arg_type_name */
   bool used;                 /* read once the function constants are applied */
   const char *function_constant;  /* the constant that decides whether it exists, or NULL */
};

struct air_varying {
   const char *name;  /* the AIR name that links vertex to fragment */
   unsigned slot;     /* gl_varying_slot assigned by the translator */
   unsigned components;
   bool flat, centroid, sample, no_perspective;
};

#define AIR_THREADGROUP_BASE_INPUT 0x7a00
/* The threads a dispatch asked for, a uvec3 (Metal's [[threads_per_grid]]): a kernel input at
 * this .base, which a runtime replaces -- with the groups times their size for a dispatch of
 * whole groups, or with the count it was given for one that is not (Metal's
 * -dispatchThreads:threadsPerThreadgroup:, whose last groups are partial). */
#define AIR_GRID_THREADS_INPUT 0x7b00
/* A post-tessellation vertex function's subdivision: the patch is drawn as an N x N grid of
 * quads (N^2 triangles for a triangle patch), N a kernel input at this .base that a runtime
 * folds in when it compiles, and [[position_in_patch]] is the grid point the vertex index
 * names. No tessellator: the factors do not shape the grid (Documentation/metal-glass.md). */
#define AIR_TESS_LEVEL_INPUT 0x7c00

/* Whether two buffer arguments are one buffer (MPS compares its source and destination to
 * work in place): two words per Metal buffer index at this .base, the first equal for two
 * indices bound to the same buffer and the second the byte offset it is bound at, which a
 * runtime folds in when it compiles for a dispatch (air_shader_info.compares_buffers says it
 * has to). */
#define AIR_BUFFER_ID_INPUT 0x7d00

/* The constant buffer a load of the shader's constant data becomes on a driver without
 * load_constant (air_shader_info.constant_data): past Metal's 31 buffer indices. */
#define AIR_CONSTANT_DATA_UBO 29

enum air_tess_domain {
   AIR_TESS_NONE = 0,
   AIR_TESS_TRIANGLE,
   AIR_TESS_QUAD,
};

struct air_shader_info {
   mesa_shader_stage stage;     /* MESA_SHADER_NONE for an air.visible function */
   const char *entry_point;
   unsigned num_resources;
   struct air_resource *resources;
   unsigned num_varyings;     /* vertex outputs or fragment inputs */
   struct air_varying *varyings;
   unsigned num_render_targets;
   /* a vertex shader's clip distances (`float clip [[clip_distance]] [N]`): Metal clips by
    * every one written, so a runtime enables that many planes */
   unsigned clip_distances;
   unsigned threadgroup_bytes; /* static threadgroup memory */

   unsigned num_vertex_attributes;
   struct air_vertex_attribute *vertex_attributes;
   uint32_t vertex_attributes_read;  /* a bit per [[attribute(n)]] the shader reads */

   /* Every argument buffer's layout beyond its descriptors: each set's length (Apple's
    * air.buffer_size, which -[MTLArgumentEncoder encodedLength] answers) and the VALUE
    * members in it -- air.indirect_constant, an inline struct's members, an atomic --
    * which are bytes at an offset rather than resources, and which
    * -constantDataAtIndex: hands the application by id. The descriptors are resources
    * (argbuf_set, argbuf_id).
    */
   unsigned num_argbuf_sets;
   struct air_argbuf_set_layout {
      unsigned set;     /* the set's Metal buffer index */
      unsigned size;    /* air.buffer_size */
      unsigned align;   /* air.arg_type_align_size, 0 when the set does not say */
   } *argbuf_sets;
   unsigned num_argbuf_values;
   struct air_argbuf_value {
      unsigned set, id;        /* the set's Metal buffer index and the value's [[id(n)]] */
      unsigned offset, size;   /* bytes, from the start of the set */
      const char *name;
   } *argbuf_values;

   /* A bit per threadgroup buffer index the kernel takes ([[threadgroup(n)]]). Buffer n > 0
    * starts where buffers 0..n-1 end, which only the dispatch knows: its base is
    * `load_kernel_input` at .base AIR_THREADGROUP_BASE_INPUT, byte 4n, which a runtime
    * replaces with the sum of the lengths before n (each rounded up to 16) before it
    * compiles. */
   uint32_t threadgroup_buffers;

   /* A post-tessellation vertex function (air.patch on the entry point): its patch's shape
    * and control points. A runtime draws each patch as an instance of
    * air_tess_vertices(domain, N) vertices, triangles, and [[patch_id]] is the instance. */
   enum air_tess_domain tess_domain;
   unsigned tess_control_points;

   /* A compute kernel's explicit imageblock: the bytes of one pixel's data. The block is a
    * pixel per thread of the threadgroup's x by y, in threadgroup memory after the kernel's own
    * (from its 16-aligned end), so a runtime knows its size only with the group's: the
    * threadgroup buffers after it are placed past width * height * this (the bases of
    * AIR_THREADGROUP_BASE_INPUT, word 0 included), and variable_shared_mem covers it. 0: none. */
   unsigned imageblock_pixel_bytes;

   /* the shader compares two buffer arguments (AIR_BUFFER_ID_INPUT) */
   bool compares_buffers;

   /* The Metal buffer indices that hold visible function tables: a table is a buffer of eight-
    * byte handles, the low word of each one more than the function's place among the functions
    * the pipeline links (air_to_nir_options.linked) and zero for none, which a runtime binds as
    * it binds a buffer at that index. */
   uint32_t function_tables;

   /* The module's constant tables, as the shader's constant data (nir_shader.constant_data, read
    * with load_constant): a copy, for a runtime whose driver does not take load_constant itself
    * -- softpipe -- to bind as the constant buffer at AIR_CONSTANT_DATA_UBO. */
   const void *constant_data;
   unsigned constant_data_size;

   uint32_t raster_order_groups;     /* a bit per raster order group the shader uses */
   uint32_t fbfetch_targets;         /* a bit per colour attachment read back ([[color(n)]] as input) */

   /* what was done other than exactly what the shader asked for, one line each,
    * for a runtime or a harness to say */
   unsigned num_notes;
   const char **notes;
};

/* the vertices a patch is drawn with at a subdivision of n: two triangles a cell of an n x n
 * grid for a quad, n^2 triangles for a triangle */
static inline unsigned
air_tess_vertices(enum air_tess_domain domain, unsigned n)
{
   return domain == AIR_TESS_QUAD ? 6 * n * n : domain == AIR_TESS_TRIANGLE ? 3 * n * n : 0;
}

/* -- the translator --------------------------------------------------------- */

struct air_constant_value {
   unsigned index;     /* the function constant's index */
   uint64_t bits;      /* its value, as the bits of its type (the first 64) */
   uint64_t more[3];   /* the rest of a vector constant: component i at bit i*width */
   bool undefined;     /* not given: reads as zero, is_function_constant_defined() false */
};

/* A function linked into a pipeline (MTLLinkedFunctions, or a stitched
 * function): a module of its own that the shader calls by name. */
struct air_linked_function {
   const char *name;         /* the name the shader calls it by */
   const void *bitcode;
   size_t size;
   const char *entry;        /* the function in that module, or NULL for its one function with a body */
   const struct air_constant_value *constants;
   unsigned num_constants;
};

/* A compute pipeline's stage-in (MTLComputePipelineDescriptor.stageInputDescriptor): what a kernel's
 * [[stage_in]] attributes are read out of. Metal's own numbers: a format is MTLAttributeFormat, a step
 * function MTLStepFunction, the index type MTLIndexType (0 uint16, 1 uint32). A format of 0 is an
 * attribute the descriptor does not describe. */
struct air_stage_in {
   struct { unsigned format, offset, buffer_index; } attribute[31];
   struct { unsigned stride, step_function, step_rate; } layout[31];
   unsigned index_buffer_index, index_type;
};

struct air_to_nir_options {
   const struct air_constant_value *constants;
   unsigned num_constants;

   /* a compute pipeline's stage-in, or NULL: then a [[stage_in]] attribute n is read as the layout a
    * sweep compiles with -- buffer 30 - n, packed at its own type's size, one per thread along x */
   const struct air_stage_in *stage_in;

   /* Translate an air.visible library function by generating an entry point
    * that calls it: argument i read from device buffer 0 at byte 16*i, the
    * return value written to device buffer 1 at offset 0, one thread. Metal's
    * own way of using these functions is to stitch them into a caller at
    * pipeline time (air.stitching_info in their metadata), which this frontend
    * does not implement; the wrapper exists so that a library function's body
    * can be run and compared at all. A shader produced this way is not an
    * entry point of the corpus and is counted separately.
    */
   bool library_wrapper;

   /* the functions the pipeline links, which the shader may call */
   const struct air_linked_function *linked;
   unsigned num_linked;

   /* a render pipeline's sample count, what air.get_num_samples answers; 0 is one */
   unsigned sample_count;
};

/* Translates one AIR module (one function of a .metallib). entry_point may
 * be NULL: the module's own entry point is taken. On failure returns NULL
 * and sets *error (allocated under mem_ctx) to "<category>: <what>", where
 * the category is one of
 *
 *    reader       the bitcode could not be read
 *    stage        no entry point, or not one this translator knows
 *    interface    an entry-point metadata key not handled yet
 *    instruction  an LLVM instruction or form not handled yet
 *    intrinsic    an air.* (or llvm.*) function not handled yet
 *
 * so the corpus report can count them. *info, when non-NULL, describes what
 * the shader expects to be bound (allocated under mem_ctx).
 */
nir_shader *air_to_nir(void *mem_ctx, const void *bitcode, size_t size,
                       const char *entry_point,
                       const struct air_to_nir_options *options,
                       const nir_shader_compiler_options *nir_options,
                       struct air_shader_info *info, const char **error);

/* The function constants the module declares, with .bits zero: a caller
 * fills in the values it will specialize with. Returns how many there are.
 */
unsigned air_module_function_constants(void *mem_ctx, const void *bitcode, size_t size,
                                       struct air_constant_value **out);

/* What the module is, without translating it: the stage from its metadata
 * (MESA_SHADER_NONE for visible functions, -1 when unknown) and the air.*
 * functions it calls, NUL-separated in *calls.
 */
int air_module_stage(void *mem_ctx, const void *bitcode, size_t size, const char **calls,
                     const char **error);

/* Intrinsics panfrost's compiler takes: every nir_intrinsic label under src/panfrost/compiler (120 names, from
 * `grep -rho "case nir_intrinsic_[a-z_0-9]*"`). Anything else is "Unhandled intrinsic" and an abort there.
 * Shared by air2nir (the host check) and air_panfrost.c (the driver refuses such a shader by name). */
static inline bool
air_panfrost_takes_intrinsic(nir_intrinsic_op op)
{
   switch (op) {
   case nir_intrinsic_as_uniform:
   case nir_intrinsic_atest_pan:
   case nir_intrinsic_ballot:
   case nir_intrinsic_ballot_relaxed:
   case nir_intrinsic_barrier:
   case nir_intrinsic_blend2_pan:
   case nir_intrinsic_blend_pan:
   case nir_intrinsic_blend_return_pan:
   /* rodin: not in Mesa 26.2.8: case nir_intrinsic_cmat_muladd_pan: */
   case nir_intrinsic_cubeface_pan:
   case nir_intrinsic_cube_ssel_pan:
   case nir_intrinsic_cube_tsel_pan:
   case nir_intrinsic_ddx:
   case nir_intrinsic_ddx_coarse:
   case nir_intrinsic_ddx_fine:
   case nir_intrinsic_ddy:
   case nir_intrinsic_ddy_coarse:
   case nir_intrinsic_ddy_fine:
   case nir_intrinsic_decl_reg:
   case nir_intrinsic_demote:
   case nir_intrinsic_demote_if:
   case nir_intrinsic_global_atomic:
   case nir_intrinsic_global_atomic_swap:
   case nir_intrinsic_image_atomic:
   case nir_intrinsic_image_atomic_swap:
   case nir_intrinsic_image_deref_load:
   case nir_intrinsic_image_deref_store:
   case nir_intrinsic_image_load:
   case nir_intrinsic_image_samples:
   case nir_intrinsic_image_size:
   case nir_intrinsic_image_store:
   case nir_intrinsic_image_texel_address:
   case nir_intrinsic_is_helper_invocation:
   case nir_intrinsic_lea_attr_pan:
   case nir_intrinsic_lea_buf_pan:
   case nir_intrinsic_lea_tex_pan:
   /* rodin: not in Mesa 26.2.8: case nir_intrinsic_load_attr_pan: */
   case nir_intrinsic_load_barycentric_at_offset:
   case nir_intrinsic_load_barycentric_at_sample:
   case nir_intrinsic_load_barycentric_centroid:
   case nir_intrinsic_load_barycentric_pixel:
   case nir_intrinsic_load_barycentric_sample:
   case nir_intrinsic_load_blend_descriptor_pan:
   case nir_intrinsic_load_blend_input_pan:
   case nir_intrinsic_load_constant_base_ptr:
   case nir_intrinsic_load_core_count_arm:
   case nir_intrinsic_load_core_id:
   case nir_intrinsic_load_cumulative_coverage_pan:
   case nir_intrinsic_load_draw_id:
   /* panfrost lowers load_frag_coord to load_pixel_coord + frag_coord_z/w in its own CSO preprocess
    * (bifrost_nir.c, nir_lower_frag_coord_to_pixel_coord) before the backend, so the gate must take it;
    * rejecting it here failed every CA shadow/blur pipeline and SpringBoard crash-looped (respring). */
   case nir_intrinsic_load_frag_coord:
   case nir_intrinsic_load_frag_coord_w:
   case nir_intrinsic_load_frag_coord_z:
   /* rodin: not in Mesa 26.2.8: case nir_intrinsic_load_frame_arg_pan: */
   case nir_intrinsic_load_front_face:
   case nir_intrinsic_load_global:
   case nir_intrinsic_load_global_constant:
   case nir_intrinsic_load_global_cvt_pan:
   case nir_intrinsic_load_global_invocation_id:
   case nir_intrinsic_load_helper_invocation:
   case nir_intrinsic_load_idvs_output_buf_index_pan:
   case nir_intrinsic_load_input:
   case nir_intrinsic_load_instance_id:
   case nir_intrinsic_load_interpolated_input:
   case nir_intrinsic_load_local_invocation_id:
   case nir_intrinsic_load_num_subgroups:
   case nir_intrinsic_load_output:
   case nir_intrinsic_load_pixel_coord:
   case nir_intrinsic_load_point_coord:
   case nir_intrinsic_load_primitive_id:
   case nir_intrinsic_load_push_constant:
   case nir_intrinsic_load_raw_output_pan:
   /* rodin: not in Mesa 26.2.8: case nir_intrinsic_load_raw_vertex_id: */
   case nir_intrinsic_load_reg:
   /* rodin: not in Mesa 26.2.8: case nir_intrinsic_load_sample_centroid_pan: */
   case nir_intrinsic_load_sample_id:
   case nir_intrinsic_load_sample_mask:
   case nir_intrinsic_load_sample_mask_in:
   case nir_intrinsic_load_sample_positions_pan:
   case nir_intrinsic_load_scratch:
   case nir_intrinsic_load_shader_output_pan:
   case nir_intrinsic_load_shared:
   case nir_intrinsic_load_ssbo:
   case nir_intrinsic_store_ssbo: /* lowered by the backend's own nir_lower_ssbo (bifrost_nir.c) */
   case nir_intrinsic_load_ssbo_address:
   case nir_intrinsic_load_subgroup_id:
   case nir_intrinsic_load_subgroup_invocation:
   case nir_intrinsic_load_subgroup_size:
   case nir_intrinsic_load_tex_pan:
   case nir_intrinsic_load_tile_pan:
   case nir_intrinsic_load_tile_res_pan:
   case nir_intrinsic_load_ubo:
   case nir_intrinsic_load_var_buf_flat_pan:
   case nir_intrinsic_load_var_buf_pan:
   case nir_intrinsic_load_var_flat_pan:
   case nir_intrinsic_load_var_pan:
   case nir_intrinsic_load_var_special_pan:
   case nir_intrinsic_load_vertex_id:
   case nir_intrinsic_load_view_index:
   case nir_intrinsic_load_warp_id_arm:
   case nir_intrinsic_load_warp_max_id_arm:
   case nir_intrinsic_load_workgroup_id:
   case nir_intrinsic_read_invocation:
   case nir_intrinsic_shader_clock:
   case nir_intrinsic_shared_atomic:
   case nir_intrinsic_shared_atomic_swap:
   case nir_intrinsic_ssbo_atomic:
   case nir_intrinsic_ssbo_atomic_swap:
   case nir_intrinsic_store_combined_output_pan:
   case nir_intrinsic_store_global:
   case nir_intrinsic_store_global_cvt_pan:
   case nir_intrinsic_store_global_psiz_pan:
   case nir_intrinsic_store_output:
   case nir_intrinsic_store_per_view_output:
   case nir_intrinsic_store_raw_output_pan:
   case nir_intrinsic_store_reg:
   case nir_intrinsic_store_scratch:
   case nir_intrinsic_store_shared:
   case nir_intrinsic_store_tile_pan:
   case nir_intrinsic_terminate:
   case nir_intrinsic_terminate_if:
   case nir_intrinsic_texc0_pan:
   case nir_intrinsic_texc1_pan:
   case nir_intrinsic_texc2_pan:
   case nir_intrinsic_texs_2d_pan:
   case nir_intrinsic_texs_cube_pan:
   case nir_intrinsic_vote_all:
   case nir_intrinsic_vote_any:
   case nir_intrinsic_zs_emit_pan:
      return true;
   default:
      return false;
   }
}

/* The reserved constant buffer that carries the system values the backend has no intrinsic for:
 * the vertex stage's base instance (offset 0), and the compute stage's dispatch sizes: the groups
 * (offset 0, three uints) and the threadgroup size (offset 12, three uints). Bound at draw and at
 * dispatch as a user buffer, so the values need no upload. */
#define AIR_SYSVAL_UBO 28
#define AIR_SYSVAL_BASE_INSTANCE 0
#define AIR_SYSVAL_NUM_WORKGROUPS 0
#define AIR_SYSVAL_WORKGROUP_SIZE 12
#define AIR_SYSVAL_BYTES 24

static inline bool
air_lower_sysval_intrinsic(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   (void)data;
   unsigned offset, comps;
   switch (intr->intrinsic) {
   case nir_intrinsic_load_base_instance:
      offset = AIR_SYSVAL_BASE_INSTANCE, comps = 1;
      break;
   case nir_intrinsic_load_num_workgroups:
      offset = AIR_SYSVAL_NUM_WORKGROUPS, comps = 3;
      break;
   case nir_intrinsic_load_workgroup_size:
      offset = AIR_SYSVAL_WORKGROUP_SIZE, comps = 3;
      break;
   default:
      return false;
   }
   nir_def *v = nir_load_ubo(b, comps, 32, nir_imm_int(b, AIR_SYSVAL_UBO), nir_imm_int(b, offset),
                             .align_mul = 4, .align_offset = 0, .range_base = offset,
                             .range = comps * 4);
   /* the table is read only where a sysval is: a shader without one keeps its UBO count */
   b->shader->info.num_ubos = MAX2(b->shader->info.num_ubos, AIR_SYSVAL_UBO + 1);
   nir_def_replace(&intr->def, v);
   return true;
}

/* The system values panfrost's gallium path lowers (pan_nir_lower_sysvals.c), in the forms this
 * driver can give: frag_coord as a position varying (as air_metal.c does for a screen without
 * fs_position_is_sysval), the compute local index from the workgroup size, the dispatch sizes and
 * the base instance from the reserved table, and subgroup reductions as shuffles at the Mali warp
 * size (16). Call before air_lower_for_panfrost: the position varying needs its I/O lowering. */
static inline void
air_lower_sysvals_for_panfrost(nir_shader *nir)
{
   NIR_PASS(_, nir, nir_lower_system_values);
   /* frag_coord is left as the SYSTEM_VALUE_FRAG_COORD sysval, NOT lowered to a position varying.
    * panfrost reads it natively: pan_compiler sets fs.reads_frag_coord from system_values_read, the
    * command stream adds the PAN_VARY_FRAGCOORD special varying, and bifrost lowers load_frag_coord to
    * load_pixel_coord. Lowering it to a VARYING_SLOT_POS read here instead made the fragment fetch POS
    * from the generic varying buffer, where the vertex never writes it (position goes to the position
    * unit), so gl_FragCoord read as zero and every screen-space effect -- CA's shadows and blurs --
    * came out black (metal_render_api_test kN centre=ff000000). */
   if (nir->info.stage == MESA_SHADER_COMPUTE) {
      static const nir_lower_compute_system_values_options cs = { .lower_local_invocation_index = true };
      NIR_PASS(_, nir, nir_lower_compute_system_values, &cs);
   }
   /* a walk with an explicit builder per implementation (nir_shader_intrinsics_pass's builder crashed
    * the host check on the vertex functions with load_base_instance) */
   nir_foreach_function_impl(impl, nir) {
      nir_builder b = nir_builder_create(impl);
      bool progress = false;
      nir_foreach_block_safe(block, impl) {
         nir_foreach_instr_safe(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            b.cursor = nir_before_instr(instr);
            progress |= air_lower_sysval_intrinsic(&b, nir_instr_as_intrinsic(instr), NULL);
         }
      }
      nir_progress(progress, impl, nir_metadata_control_flow);
   }
   {
      /* bifrost_nir.c's option set (its lower_subgroup_opts), at the Mali warp size of 16: the
       * subgroup ops it would lower are lowered here, before the gate, so the gate sees what it gets */
      static const nir_lower_subgroups_options sub = {
         .subgroup_size = 16,
         .ballot_bit_size = 32,
         .ballot_components = 1,
         .lower_to_scalar = true,
         .lower_vote_feq = true,
         .lower_vote_ieq = true,
         .lower_vote_bool_eq = true,
         .lower_first_invocation_to_ballot = true,
         .lower_read_first_invocation = true,
         .lower_subgroup_masks = true,
         .lower_relative_shuffle = true,
         .lower_shuffle = true,
         .lower_quad = true,
         .lower_quad_broadcast_dynamic = true,
         .lower_quad_vote = true,
         .lower_elect = true,
         .lower_rotate_to_shuffle = true,
         .lower_rotate_clustered_to_shuffle = true,
         .lower_inverse_ballot = true,
         .lower_reduce = true,
         .lower_boolean_reduce = true,
         .lower_boolean_shuffle = true,
      };
      NIR_PASS(_, nir, nir_lower_subgroups, &sub);
   }
}

/* panfrost's gallium path lowers derefs and shader I/O before its backend (pan_shader.c: nir_lower_io,
 * vars to SSA); the backend itself lowers SSBO access (bifrost_nir.c). The driver and the host check
 * both run this chain, so a deref the phone's compiler would see is removed the same way on the host. */
static inline unsigned
air_lower_type_size(const struct glsl_type *type, bool bindless)
{
   (void)bindless;
   return glsl_count_attribute_slots(type, false);
}

static inline void
air_lower_for_panfrost(nir_shader *nir)
{
   /* shader in/out is NOT lowered here: gallium's panfrost path does it (pan_shader.c, unless
    * io_lowered is set), as it did before this chain. Lowering it here changed the outputs the
    * driver handed gallium (store_deref -> store_output, io_lowered) and the triangle stopped drawing. */
   NIR_PASS(_, nir, nir_split_var_copies);
   NIR_PASS(_, nir, nir_lower_var_copies);
   NIR_PASS(_, nir, nir_lower_global_vars_to_local);
   NIR_PASS(_, nir, nir_lower_vars_to_ssa);
   NIR_PASS(_, nir, nir_opt_dce);
   NIR_PASS(_, nir, nir_remove_dead_variables, nir_var_function_temp, NULL);
   NIR_PASS(_, nir, nir_opt_constant_folding);
   NIR_PASS(_, nir, nir_lower_vars_to_ssa);
   NIR_PASS(_, nir, nir_opt_dce);
   /* no nir_lower_ssbo here: the backend lowers SSBO access itself (bifrost_nir.c). Lowering it early
    * turned store_ssbo into store_global through load_ssbo_address, which the driver never binds. */
   /* frag_coord, kept as a sysval rather than a varying, reaches here as load_frag_coord. panfrost lowers
    * it to load_pixel_coord + frag_coord_z/w inside the CSO compile (bifrost_nir.c), but that runs after
    * this driver's refuse_unbacked gate, which does not take plain load_frag_coord and rejected the whole
    * pipeline -- CA's shadow and blur fragments then failed to build and SpringBoard crash-looped. Run the
    * same lowering here so only the forms the gate accepts survive; panfrost's later pass is then a no-op. */
   if (nir->info.stage == MESA_SHADER_FRAGMENT)
      NIR_PASS(_, nir, nir_lower_frag_coord_to_pixel_coord);
}

/* Counts what the backend would refuse: derefs left in the NIR, and intrinsics outside the
 * backend's list (air_panfrost_takes_intrinsic). Returns the number of refusals. */
static inline unsigned
air_count_refusals(nir_shader *nir, unsigned *derefs, unsigned *unhandled, nir_intrinsic_op *first,
                   bool allow_kernel_inputs)
{
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            /* shader in/out derefs are gallium's to lower (pan_shader.c); only the others refuse */
            if (instr->type == nir_instr_type_deref) {
               if (!(nir_instr_as_deref(instr)->modes & (nir_var_shader_in | nir_var_shader_out)))
                  (*derefs)++;
               continue;
            }
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            if (in->intrinsic == nir_intrinsic_load_deref || in->intrinsic == nir_intrinsic_store_deref ||
                in->intrinsic == nir_intrinsic_copy_deref) {
               nir_deref_instr *d = nir_src_as_deref(in->src[0]);
               if (!d || !(d->modes & (nir_var_shader_in | nir_var_shader_out)))
                  (*derefs)++;
            } else if (allow_kernel_inputs && in->intrinsic == nir_intrinsic_load_kernel_input) {
               /* lowered per threadgroup size by the clone (air_panfrost.c lower_kernel_inputs), which
                * is checked strictly after that lowering */
            } else if (!air_panfrost_takes_intrinsic(in->intrinsic)) {
               if (*unhandled == 0 && first)
                  *first = in->intrinsic;
               (*unhandled)++;
            }
         }
      }
   }
   return *derefs + *unhandled;
}

#ifdef __cplusplus
}
#endif

#endif /* NIR_AIR_H */
