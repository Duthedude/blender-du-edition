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
#include "GPU_ray_tracing.hh"

#include "eevee_material.hh"
#include "eevee_rt_scene_shared.hh"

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
  };
  std::vector<PendingTLASInstance> prev_tlas_instances_;
  std::vector<PendingTLASInstance> next_tlas_instances_;
  bool any_blas_dirty_ = false;
  RTGlobalSettingsBuf settings_buf_;
  draw::StorageVectorBuffer<RTInstanceData, 64> instances_buf_ = {"RTInstances"};
  draw::StorageVectorBuffer<RTTriangleData, 256> triangles_buf_ = {"RTTriangles"};
  draw::StorageVectorBuffer<RTMaterialData, 64> materials_buf_ = {"RTMaterials"};
  draw::StorageVectorBuffer<RTEmissiveTriData, 64> emissive_tris_buf_ = {"RTEmissiveTris"};
  draw::StorageVectorBuffer<RTDecalData, 16> decals_buf_ = {"RTDecals"};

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
    blender::Image *em_img = nullptr;
    blender::Image *em_str_img = nullptr;
    uint64_t last_seen_epoch = 0;
  };
  std::unordered_map<uint64_t, PersistentMaterialEntry> persistent_mat_cache_;

  bool any_rt_override_enabled() const;
  bool any_hit_shading_override_enabled() const;
  uint32_t append_mesh_triangles(const Object *ob,
                                 const Mesh &mesh,
                                 uint32_t &r_tri_count,
                                 uint64_t &r_cache_key);
  bool is_mesh_closed_cached(uint64_t cache_key, const Mesh &mesh);
  CachedFrameMaterial &get_cached_material_value(const blender::Material *bl_mat);
  uint32_t get_or_add_material(const blender::Material *bl_mat, RTMaterialData &r_mat);
  const EmissionTexGrid *get_emission_tex_grid(blender::Image *ima, int flags = 8) const;

 public:
  RTSceneManager(Instance &inst) : inst_(inst) {}

  RTMaterialData extract_material_data(const blender::Material *bl_mat,
                                       blender::Image *&r_em_image,
                                       blender::Image *&r_em_str_image,
                                       PersistentMaterialEntry *r_cache_out = nullptr) const;

  void init();
  void begin_sync();
  void sync_mesh(const ObjectRef &ob_ref, const MaterialArray &mat_array);
  void end_sync();

  /* Shared linear depth lifecycle (called once per DeferredLayer::render). */
  void begin_render_frame(int2 extent);
  bool claim_linear_depth_write();
  void end_render_frame();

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
