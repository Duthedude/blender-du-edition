/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Shared Vulkan VK_KHR_ray_query Top-Level Acceleration Structure (TLAS) and hit-shading
 * geometry/material buffer manager for EEVEE Hardware Ray Tracing (RTAO, RT Shadows, RTR, RTGI).
 */

#pragma once

#include <unordered_map>
#include <vector>

#include "DRW_gpu_wrapper.hh"
#include "GPU_framebuffer.hh"
#include "GPU_index_buffer.hh"
#include "GPU_ray_tracing.hh"
#include "GPU_vertex_buffer.hh"

#include "eevee_material.hh"
#include "eevee_rt_scene_shared.hh"

namespace blender::bke::vg {
struct VGFileView;
}

namespace blender::eevee {

class Instance;

struct RTGlobalSettingsBuf : public draw::UniformBuffer<RTGlobalSettingsData> {};

class RTSceneManager {
 private:
  Instance &inst_;

  bool enabled_ = false;
  bool use_rt_settings_ = false;
  bool needs_hit_buffers_ = false;
  bool cull_backfaces_ = false;
  bool rtr_shader_displacement_ = false;
  float ray_bias_ = 0.002f;
  float max_distance_ = 200.0f;
  float gi_clamp_ = 25.0f;
  bool has_settings_hash_ = false;
  uint64_t last_settings_hash_ = 0;

  gpu::TopLevelASPtr tlas_;
  struct PendingTLASInstance {
    const gpu::BottomLevelAS *blas = nullptr;
    float4x4 obmat = float4x4::identity();
    uint8_t mask = 0xFF;
    bool force_opaque = false;
    uint32_t mat_offset = 0;
    uint32_t mat_count = 0;
  };
  std::vector<PendingTLASInstance> prev_tlas_instances_;
  std::vector<PendingTLASInstance> next_tlas_instances_;
  bool any_blas_dirty_ = false;
  bool gpu_work_pending_ = false;
  bool tlas_deferred_ = false;
  uint64_t tri_ssbo_generation_ = 0;
  RTGlobalSettingsBuf settings_buf_;
  draw::StorageVectorBuffer<RTInstanceData, 64> instances_buf_ = {"RTInstances"};
  draw::StorageVectorBuffer<RTTriangleData, 256> triangles_buf_ = {"RTTriangles"};
  draw::StorageVectorBuffer<RTMaterialData, 64> materials_buf_ = {"RTMaterials"};
  draw::StorageVectorBuffer<RTEmissiveTriData, 64> emissive_tris_buf_ = {"RTEmissiveTris"};
  draw::StorageVectorBuffer<RTDecalData, 16> decals_buf_ = {"RTDecals"};
  draw::StorageVectorBuffer<RTMatColorOp, 64> mat_ops_buf_ = {"RTMatOps"};

  struct CutoutDecalBounds {
    float3 bmin;
    float3 bmax;
    uint32_t object_layer_mask;
    uint32_t collection_bit;
    int32_t use_layer_mask;
    int32_t linking_mode;
    int32_t slot;
  };
  std::vector<CutoutDecalBounds> cutout_bounds_;
  std::vector<CutoutDecalBounds> all_decal_bounds_;
  uint32_t active_decal_count_ = 0;
  uint32_t emissive_tri_count_ = 0;
  float emissive_total_power_ = 0.0f;
  uint64_t emissive_hash_ = 0;
  uint64_t scene_geom_hash_ = 0;
  bool triangles_dirty_ = true;
  bool triangles_full_upload_ = true;
  gpu::StorageBuf *uploaded_tri_ssbo_ = nullptr;
  std::vector<uint2> dirty_tri_ranges_;
  bool pending_tri_reset_ = false;
  uint64_t sync_epoch_ = 0;
  uint32_t reclaimable_tris_ = 0;

  /* Cached 64x64 max/avg luma grid per emission texture so black/partial emission maps never
   * produce fake white emitters or waste emissive triangle budget. */
  static constexpr int EM_TEX_GRID_RES = 64;
  struct EmissionTexGrid {
    const void *ibuf_ptr = nullptr;
    int width = 0;
    int height = 0;
    float global_max_luma = 0.0f;
    std::vector<float> max_luma;
    std::vector<float> avg_luma;
  };
  mutable std::unordered_map<uint64_t, EmissionTexGrid> emissive_tex_cache_;
  std::vector<blender::Image *> frame_mat_em_images_;
  std::vector<blender::Image *> frame_mat_em_str_images_;

  /* Shared ping-pong linear view depth history across RTAO / RT Shadows / RTR / RTGI. */
  draw::Texture linear_depth_tx_[2] = {{"RT_LinDepth0"}, {"RT_LinDepth1"}};
  int depth_hist_idx_ = 0;
  int2 depth_extent_ = int2(0);
  bool depth_written_this_frame_ = false;
  bool depth_history_valid_ = false;

  /* Persistent cross-frame triangle cache keyed by stable object session_uid (ABA-safe). */
  struct MeshTriCacheEntry {
    int verts_num = 0;
    int faces_num = 0;
    int mat_num = 1;
    uint32_t corner_tris_num = 0;
    uint64_t fingerprint = 0;
    uint64_t last_geom_update = 0;
    uint64_t uv_name_hash = 0;
    uint32_t tri_offset = 0;
    uint32_t tri_count = 0;
    uint32_t tri_capacity = 0;
    uint64_t last_seen_epoch = 0;
    int8_t is_closed = -1;
  };
  std::unordered_map<uint64_t, MeshTriCacheEntry> mesh_tri_cache_;

  /* Per-frame material deduplication cache across both single- and multi-material meshes. */
  struct CachedFrameMaterial {
    int64_t single_slot = -1;
    RTMaterialData data{};
    blender::Image *em_img = nullptr;
    blender::Image *em_str_img = nullptr;
    uint64_t pending_bake_key = 0;
  };
  std::unordered_map<const blender::Material *, CachedFrameMaterial> frame_mat_cache_;

  /* Cross-frame extracted material cache (re-acquires live bindless slots each frame). */
  struct CachedMatTexRef {
    blender::Image *image = nullptr;
    bool repeat = true;
  };
  struct PersistentMaterialEntry {
    uint32_t node_count = 0;
    uint32_t link_count = 0;
    uint32_t mat_decal_flag = 0;
    uint32_t mat_blend_flag = 0;
    uint32_t ntree_changed_flag = 0;
    float base_rgb[3] = {0.0f, 0.0f, 0.0f};
    float roughness = 0.0f;
    float metallic = 0.0f;
    RTMaterialData data{};
    CachedMatTexRef tex_base{};
    CachedMatTexRef tex_rough{};
    CachedMatTexRef tex_metal{};
    CachedMatTexRef tex_em{};
    CachedMatTexRef tex_nrm{};
    CachedMatTexRef tex_alpha{};
    CachedMatTexRef tex_em_str{};
    CachedMatTexRef tex_tri_height{};
    std::vector<RTMatColorOp> color_ops;
    std::vector<CachedMatTexRef> color_op_aux_refs;
    uint8_t base_op_count = 0;
    uint8_t rough_op_count = 0;
    uint8_t metal_op_count = 0;
    blender::Image *em_img = nullptr;
    blender::Image *em_str_img = nullptr;
    uint64_t last_seen_epoch = 0;
  };
  std::unordered_map<uint64_t, PersistentMaterialEntry> persistent_mat_cache_;

  /* Tier 1: GPU-baked Shader Editor material cache (MAT_PIPE_RT_BAKE). */
  struct RTBakedMaterialEntry {
    draw::Texture albedo_alpha_tx = {"RTBake_AlbedoAlpha"};
    draw::Texture normal_rm_tx = {"RTBake_NormalRM"};
    draw::Texture emission_tx = {"RTBake_Emission"};
    uint64_t hash = 0;
    uint64_t last_seen_epoch = 0;
    int res = 0;
    bool has_emission = false;
    bool has_alpha = false;
    bool is_proc_3d = false;
    bool baked_valid = false;
  };
  std::unordered_map<uint64_t, RTBakedMaterialEntry> baked_mat_cache_;

  struct PendingMatBake {
    uint64_t mat_key = 0;
    uint64_t hash = 0;
    GPUMaterial *gpumat = nullptr;
    float proc_scale = 1.0f;
    int res = 512;
    bool is_proc_3d = false;
    bool disable_decals = false;
    bool opaque_shadow = false;
  };
  std::vector<PendingMatBake> pending_mat_bakes_;
  struct PendingBakeSlotPatch {
    uint64_t mat_key = 0;
    uint32_t mat_slot = 0;
    bool disable_decals = false;
    bool opaque_shadow = false;
  };
  std::vector<PendingBakeSlotPatch> pending_bake_slot_patches_;
  draw::Framebuffer bake_fb_ = {"RTBake_FB"};
  draw::View bake_view_ = {"RTBake_View"};
  draw::PassSimple bake_ps_ = {"RTBake_Pass"};

  /* Phase 3: GPU shader-displaced BLAS cache (MAT_PIPE_RT_DISP). */
  struct DisplacedBLASCacheEntry {
    gpu::VertBufPtr disp_pos_vbo;
    gpu::BottomLevelASPtr blas;
    uint64_t hash = 0;
    uint64_t last_normals_tri_gen = 0;
    uint64_t last_seen_epoch = 0;
    uint32_t vert_count = 0;
    bool valid = false;
  };
  std::unordered_map<uint64_t, DisplacedBLASCacheEntry> disp_blas_cache_;

  struct PendingDispBLAS {
    uint64_t disp_key = 0;
    uint64_t disp_hash = 0;
    Object *ob = nullptr;
    draw::ResourceHandle res_handle = {};
    uint32_t tlas_inst_idx = 0;
    uint32_t tri_offset = 0;
    uint32_t tri_count = 0;
    std::vector<GPUMaterial *> slot_gpumats;
  };
  std::vector<PendingDispBLAS> pending_disp_blas_;
  draw::Texture disp_dummy_tx_ = {"RTDisp_Dummy"};
  draw::Framebuffer disp_dummy_fb_ = {"RTDisp_DummyFB"};
  draw::PassSimple disp_ps_ = {"RTDisp_Capture"};
  draw::PassSimple disp_normals_ps_ = {"RTDisp_Normals"};

  /* Cached multi-material BLAS built from explicit Virtual Geometry .vgbin rt_lod slices. */
  struct VGRtLodBLASCacheEntry {
    gpu::VertBufPtr pos_vbo;
    gpu::IndexBufPtr ibo;
    gpu::BottomLevelASPtr blas;
    uint64_t content_hash = 0;
    uint32_t tri_count = 0;
    uint64_t last_seen_epoch = 0;
  };
  std::unordered_map<uint64_t, VGRtLodBLASCacheEntry> vg_rt_lod_blas_cache_;

  bool any_rt_override_enabled() const;
  bool any_hit_shading_override_enabled() const;
  gpu::BottomLevelAS *get_or_build_vg_rt_lod_blas(const bke::vg::VGFileView &vg_view);
  uint32_t append_vg_rt_lod_triangles(const bke::vg::VGFileView &vg_view,
                                      int mat_num,
                                      uint32_t &r_tri_count,
                                      uint64_t &r_cache_key);
  uint32_t append_mesh_triangles(const Object *ob,
                                 const Mesh &mesh,
                                 uint32_t &r_tri_count,
                                 uint64_t &r_cache_key,
                                 bool force_unique_slice = false,
                                 uint32_t unique_inst_salt = 0u);
  bool is_mesh_closed_cached(uint64_t cache_key, const Mesh &mesh);
  CachedFrameMaterial &get_cached_material_value(const blender::Material *bl_mat);
  uint32_t get_or_add_material(const blender::Material *bl_mat, RTMaterialData &r_mat);
  const EmissionTexGrid *get_emission_tex_grid(blender::Image *ima, int flags = 8) const;
  void apply_baked_entry_to_mat(const RTBakedMaterialEntry &entry,
                                bool disable_decals,
                                bool opaque_shadow,
                                RTMaterialData &r_md) const;
  void finalize_tlas_build();
  void free_disp_and_bake_caches();

 public:
  RTSceneManager(Instance &inst) : inst_(inst) {}

  RTMaterialData extract_material_data(
      const blender::Material *bl_mat,
      blender::Image *&r_em_image,
      blender::Image *&r_em_str_image,
      PersistentMaterialEntry *r_cache_out = nullptr,
      std::vector<RTMatColorOp> *r_ops_out = nullptr,
      std::vector<CachedMatTexRef> *r_op_aux_out = nullptr) const;

  void init();
  void begin_sync();
  void sync_mesh(const ObjectRef &ob_ref,
                 const MaterialArray &mat_array,
                 draw::ResourceHandleRange res_handle = {});
  void end_sync();
  void prepare_gpu_frame(draw::View &render_view);

  /* Shared linear depth lifecycle (called once per DeferredLayer::render). */
  struct AnimHistory {
    draw::Texture linear_depth_tx[2] = {{"RT_AnimLinDepth0"}, {"RT_AnimLinDepth1"}};
    int depth_hist_idx = 0;
    int2 depth_extent = int2(0);
    bool depth_history_valid = false;
    void free()
    {
      linear_depth_tx[0].free();
      linear_depth_tx[1].free();
      depth_hist_idx = 0;
      depth_extent = int2(0);
      depth_history_valid = false;
    }
  };
  void begin_render_frame(int2 extent);
  bool claim_linear_depth_write();
  void end_render_frame();
  void free_render_buffers();
  void swap_anim_history(AnimHistory &h);

  draw::Texture &prev_linear_depth_tx()
  {
    return linear_depth_tx_[depth_hist_idx_];
  }
  draw::Texture &curr_linear_depth_tx()
  {
    return linear_depth_tx_[depth_hist_idx_ ^ 1];
  }
  bool depth_history_valid() const
  {
    return depth_history_valid_;
  }

  bool enabled() const
  {
    return enabled_;
  }

  bool use_rt_settings() const
  {
    return use_rt_settings_;
  }

  bool needs_hit_buffers() const
  {
    return needs_hit_buffers_;
  }

  bool cull_backfaces() const
  {
    return cull_backfaces_;
  }

  bool shader_displacement_enabled() const
  {
    return rtr_shader_displacement_;
  }

  float ray_bias() const
  {
    return ray_bias_;
  }

  float max_distance() const
  {
    return max_distance_;
  }

  float gi_clamp() const
  {
    return gi_clamp_;
  }

  gpu::TopLevelAS *tlas() const
  {
    return tlas_.get();
  }

  RTGlobalSettingsBuf &settings_buf()
  {
    return settings_buf_;
  }

  draw::StorageVectorBuffer<RTInstanceData, 64> &instances_buf()
  {
    return instances_buf_;
  }

  draw::StorageVectorBuffer<RTTriangleData, 256> &triangles_buf()
  {
    return triangles_buf_;
  }

  draw::StorageVectorBuffer<RTMaterialData, 64> &materials_buf()
  {
    return materials_buf_;
  }

  draw::StorageVectorBuffer<RTEmissiveTriData, 64> &emissive_tris_buf()
  {
    return emissive_tris_buf_;
  }

  draw::StorageVectorBuffer<RTDecalData, 16> &decals_buf()
  {
    return decals_buf_;
  }

  draw::StorageVectorBuffer<RTMatColorOp, 64> &mat_ops_buf()
  {
    return mat_ops_buf_;
  }

  uint32_t emissive_tri_count() const
  {
    return emissive_tri_count_;
  }

  float emissive_total_power() const
  {
    return emissive_total_power_;
  }

  uint64_t emissive_hash() const
  {
    return emissive_hash_;
  }

  uint64_t scene_geom_hash() const
  {
    return scene_geom_hash_;
  }
};

}  // namespace blender::eevee
