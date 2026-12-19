/*
 * Copyright © 2016 Red Hat.
 * Copyright © 2016 Bas Nieuwenhuizen
 * SPDX-License-Identifier: MIT
 *
 * based in part on anv driver which is:
 * Copyright © 2015 Intel Corporation
 */

#ifndef TU_SHADER_H
#define TU_SHADER_H

#include "tu_common.h"

#include "tu_cs.h"
#include "tu_descriptor_set.h"
#include "tu_mesh.h"
#include "tu_suballoc.h"

struct tu_inline_ubo
{
   /* Push the data at BINDLESS_BASE[base] + offset */
   unsigned base;
   unsigned offset;

   /* If true, push the base address instead */
   bool push_address;

   /* Push the mesh shading ring address instead of descriptor data */
   bool mesh_ring;

   /* Push it to this location in the const file, in vec4s */
   unsigned const_offset_vec4;

   /* How much to push */
   unsigned size_vec4;
};

/* The meaning of the range depends on "type". If it's
 * IR3_PUSH_CONSTS_PER_STAGE, then it's the range used by this shader. If
 * it's IR3_PUSH_CONSTS_SHARED then it's the overall range as provided by
 * the pipeline layout and must match between shaders where it's non-zero.
 */
struct tu_push_constant_range
{
   uint32_t lo_dwords;
   uint32_t dwords;
   enum ir3_push_consts_type type;
};

struct tu_const_state
{
   struct tu_push_constant_range push_consts;
   uint32_t dynamic_offset_loc;
   unsigned num_inline_ubos;
   struct tu_inline_ubo ubos[MAX_INLINE_UBOS + 1];
   uint32_t num_bindless_base_addresses;
   uint32_t bindless_base_const_offset_vec4;

   struct ir3_driver_ubo fdm_ubo;
   struct ir3_driver_ubo dynamic_offsets_ubo;
   struct ir3_driver_ubo inline_uniforms_ubo;
   struct ir3_driver_ubo bindless_base_addrs_ubo;
};

#define TU_MESH_LAYOUT_NONE_8  0xff
#define TU_MESH_LAYOUT_NONE_16 0xffff

/* Output layout of a native mesh shader. Outputs are written both to
 * workgroup shared memory and to the AQE buffers; the byte offsets below
 * are in shared memory unless noted otherwise. The command stream and the
 * passthrough vertex stage read the per-vertex record layout from here.
 */
struct tu_mesh_layout {
   uint32_t idx_base;          /* primitive index records */
   uint32_t idx_shared_base;
   uint32_t idx_stride;        /* bytes per primitive index record */
   uint32_t vtx_base;          /* per-vertex records */
   uint32_t vtx_stride;        /* bytes per vertex */
   uint32_t prim_base;         /* per-primitive records */
   uint32_t prim_stride;       /* bytes per primitive */
   uint32_t layer_base;        /* u32 per primitive */
   uint32_t viewport_base;     /* u32 per primitive */
   uint32_t cull_base;         /* u32 per primitive */
   uint32_t shading_rate_base; /* u32 per primitive */
   uint32_t counts_base;       /* {vertex count, primitive count} */
   uint32_t shared_size;
   uint32_t max_vertices;
   uint32_t max_primitives;
   uint32_t vertex_count;      /* SetMeshOutputs with constant arguments */
   uint32_t primitive_count;

   uint8_t verts_per_prim;
   uint8_t num_vtx_regs;
   uint8_t num_prim_attrs;
   uint8_t num_vtx_regs_no_pos_psiz;
   uint8_t primid_extra_regs;
   uint8_t layer_reg;
   uint8_t viewport_reg;
   uint8_t clip_mask;
   uint8_t cull_mask;
   uint8_t writes_layer;
   uint8_t layer_from_view;
   uint8_t writes_viewport;
   uint8_t writes_cull_primitive;
   uint8_t writes_shading_rate;
   uint8_t writes_primitive_id;
   uint8_t reads_draw_id;
   uint8_t reads_num_workgroups;
   uint8_t dynamic_counts;
   uint8_t counts_emitted;

   /* Indexed by gl_varying_slot. */
   uint8_t vtx_comps[64];
   uint8_t prim_comps[64];
   uint8_t vtx_reg[64];        /* vec4 register of the output in a vertex */
   uint8_t vtx_comp[64];       /* first component inside that register */
   uint16_t vtx_off[64];       /* byte offset in a vertex record */
   uint16_t prim_off[64];      /* byte offset in a primitive record */
};

struct tu_shader
{
   struct vk_pipeline_cache_object base;

   const struct ir3_shader_variant *variant;

   const struct ir3_shader_variant *safe_const_variant;

   struct tu_suballoc_bo bo;
   struct tu_cs cs;
   struct tu_bo *pvtmem_bo;

   struct tu_draw_state state;
   struct tu_draw_state safe_const_state;
   struct tu_draw_state binning_state;
   struct tu_draw_state safe_const_binning_state;

   struct tu_const_state const_state;
   uint32_t view_mask;
   uint8_t active_desc_sets;

   /* The dynamic buffer descriptor size for descriptor sets that we know
    * about. This is used when linking to piece together the sizes and from
    * there calculate the offsets. It's -1 if we don't know because the
    * descriptor set layout is NULL.
    */
   int dynamic_descriptor_sizes[MAX_SETS];

   /* For all shader types other than FS, store whether the viewport was
    * rewritten to equal the layer.
    */
   bool per_layer_viewport;

   union {
      struct {
         unsigned patch_type;
         enum a6xx_tess_output tess_output_upper_left, tess_output_lower_left;
         enum a6xx_tess_spacing tess_spacing;
      } tes;

      struct {
         /* Set if the FS should be run at sample rate instead of pixel rate (by
          * sample-rate variable usage, or
          * VkPipelineMultisampleStateCreateInfo->sampleShadingEnable.
          */
         bool sample_shading;
         bool has_fdm;
         /* The shader uses VK_EXT_fragment_shader_interlock. */
         bool uses_interlock;

         uint16_t dynamic_input_attachments_used;
         bool reads_input_attachments;

         struct {
            uint32_t status;
            bool force_late_z;
         } lrz;

         /* If per_layer_viewport is true, the maximum number of layers written to.
          */
         uint8_t max_fdm_layers;

         /* Whether there are read-only input attachments, i.e. input
          * attachments that are not patched to read from GMEM. Only used for
          * dynamic rendering.
          */
         bool read_only_input_attachments;
      } fs;
   };

   /* Mesh and task shaders compiled to compute. */
   struct tu_mesh_state cmesh;

   /* Output layout of a native mesh shader. */
   struct tu_mesh_layout aqe_layout;
};

/* Whether a mesh shader runs on the hardware mesh pipeline. Mesh and task
 * shaders compiled for the compute path are compute variants instead.
 */
static inline bool
tu_shader_is_native_mesh(const struct tu_shader *shader)
{
   return shader && shader->variant &&
          shader->variant->type == MESA_SHADER_MESH;
}

struct tu_shader_key {
   unsigned multiview_mask;
   uint16_t read_only_input_attachments;
   uint8_t max_fdm_layers;
   uint8_t unscaled_input_fragcoord;

   bool force_sample_interp : 1; /* Set when VkPipelineMultisampleStateCreateInfo->sampleShadingEnable */
   bool fragment_density_map : 1;
   bool fdm_per_layer : 1;
   bool dynamic_renderpass : 1;
   bool robust_storage_access2 : 1;
   bool robust_uniform_access2 : 1;
   bool lower_view_index_to_device_index : 1;
   bool custom_resolve : 1;
   bool emulate_alpha_to_coverage : 1;
   /* Fragment shaders on a8xx linked from a library: the provoking vertex is
    * the last vertex, and the vertices per primitive (0 if unknown).
    */
   bool provoking_vtx_last : 1;
   uint32_t verts_per_prim : 2;
   uint32_t padding : 20;

   enum ir3_wavesize_option api_wavesize, real_wavesize;

   /* Shader version to force recompilation when TU_BUILD_ID_OVERRIDE is used. */
   uint8_t version;
};

/* Information needed for tu_shader creation that is gathered during NIR
 * lowering.
 */
struct tu_shader_info {
   bool per_layer_viewport;
   /* The shader used cooperative matrices before tu_lower_nir(). */
   bool has_cooperative_matrix;
   struct tu_mesh_state mesh;
   struct tu_mesh_layout aqe_layout;
};

extern const struct vk_pipeline_cache_object_ops tu_shader_ops;

void
tu_destroy_softfloat(struct tu_device *device);

bool
tu_nir_lower_multiview(nir_shader *nir, uint32_t mask, struct tu_device *dev,
                       bool last_stage);

bool
tu_nir_lower_multiview_sw_vs(nir_shader *nir);

bool
tu_nir_lower_cooperative_matrix(nir_shader *nir);

bool
tu_nir_lower_multiview_sw_fs(nir_shader *nir);

bool
tu_nir_lower_ray_queries(nir_shader *nir);

bool
tu_nir_lower_demote_samples(nir_shader *nir);

bool
tu_nir_prepare_task_aqe(nir_shader *nir);

bool
tu_nir_prepare_mesh_aqe(nir_shader *nir);

bool
tu_nir_lower_task_aqe(nir_shader *nir);

bool
tu_nir_lower_mesh_aqe(nir_shader *nir, struct tu_mesh_layout *layout,
                      bool no_fs, uint32_t fs_per_vertex_var_mask);

void
tu_nir_mesh_aqe_link_fs(nir_shader *mesh, const nir_shader *fs,
                        uint32_t *fs_per_vertex_var_mask);

void
tu_mesh_aqe_fs_key(const struct tu_mesh_layout *layout,
                   struct ir3_shader_key *key);

uint32_t
tu_fs_sysval_regs(const struct ir3_shader_variant *fs);

nir_shader *
tu_spirv_to_nir(struct tu_device *dev,
                void *mem_ctx,
                VkPipelineCreateFlags2KHR pipeline_flags,
                const VkPipelineShaderStageCreateInfo *stage_info,
                const struct tu_shader_key *key,
                mesa_shader_stage stage);

template <chip CHIP>
void
tu6_emit_xs(struct tu_crb &crb,
            struct tu_device *device,
            mesa_shader_stage stage,
            const struct ir3_shader_variant *xs,
            const struct tu_pvtmem_config *pvtmem,
            uint64_t binary_iova);

void
tu6_emit_xs_constants(struct tu_cs *cs,
                      mesa_shader_stage stage,
                      const struct ir3_shader_variant *xs,
                      uint64_t binary_iova);

template <chip CHIP>
void
tu6_emit_vs(struct tu_cs *cs, const struct ir3_shader_variant *vs,
            uint32_t view_mask);

template <chip CHIP>
void
tu6_emit_hs(struct tu_cs *cs, const struct ir3_shader_variant *hs);

template <chip CHIP>
void
tu6_emit_ds(struct tu_cs *cs, const struct ir3_shader_variant *hs);

template <chip CHIP>
void
tu6_emit_gs(struct tu_cs *cs, const struct ir3_shader_variant *hs);

template <chip CHIP>
void
tu6_emit_fs(struct tu_cs *cs, const struct ir3_shader_variant *fs);

void
tu_lower_nir(struct tu_device *dev,
             nir_shader *nir,
             const struct tu_shader_key *key,
             const struct ir3_shader_key *ir3_key,
             struct tu_shader_info *info);

VkResult
tu_shader_create(struct tu_device *dev,
                 struct tu_shader **shader_out,
                 nir_shader *nir,
                 const struct tu_shader_key *key,
                 const struct tu_shader_info *shader_info,
                 const struct ir3_shader_key *ir3_key,
                 const void *key_data,
                 size_t key_size,
                 struct tu_pipeline_layout *layout,
                 bool executable_info);

void
tu_shader_key_subgroup_size(struct tu_shader_key *key,
                            bool allow_varying_subgroup_size,
                            bool require_full_subgroups,
                            const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo *subgroup_info,
                            struct tu_device *dev);

void
tu_shader_key_robustness(struct tu_shader_key *key,
                         const struct vk_pipeline_robustness_state *rs);

VkResult
tu_compile_shaders(struct tu_device *device,
                   VkPipelineCreateFlags2KHR pipeline_flags,
                   const VkPipelineShaderStageCreateInfo **stage_infos,
                   nir_shader **nir,
                   const struct tu_shader_key *keys,
                   struct tu_pipeline_layout *layout,
                   const unsigned char *pipeline_blake3,
                   struct tu_shader **shaders,
                   char **nir_initial_disasm,
                   void *nir_initial_disasm_mem_ctx,
                   nir_shader **nir_out,
                   const bool *lib_per_layer_viewport,
                   VkPipelineCreationFeedback *stage_feedbacks);

VkResult
tu_init_empty_shaders(struct tu_device *device);

void
tu_destroy_empty_shaders(struct tu_device *device);

VkResult
tu_init_mesh_shading(struct tu_device *device);

void
tu_shader_destroy(struct tu_device *dev,
                  struct tu_shader *shader);

#endif /* TU_SHADER_H */
