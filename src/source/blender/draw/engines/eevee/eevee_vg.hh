/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * GPU-driven Virtual Geometry (Nanite) culling, 2-phase HZB, hybrid SW/HW rasterizer,
 * 16x16 tile-binned native GPUMaterial deferred shading, and debug overlay.
 */

#pragma once

#include <array>
#include <map>

#include "BLI_set.hh"
#include "BLI_vector.hh"
#include "DRW_gpu_wrapper.hh"
#include "draw_pass.hh"

#include "eevee_defines.hh"
#include "eevee_material.hh"
#include "eevee_vg_shared.hh"

namespace blender {
struct Material;
struct Mesh;
struct Object;
struct GPUMaterial;
}  // namespace blender

namespace blender::eevee {

using namespace draw;

class Instance;

class VirtualGeometryModule {
 private:
  struct VGMatBin {
    blender::Material *bl_mat = nullptr;
    GPUMaterial *gpumat = nullptr;
    uint32_t mat_id = 0; /* 1..VG_MAX_MAT_BINS-1 */
    bool ready = false;
  };

  Instance &inst_;

  bool enabled_ = false;
  bool use_hzb_occlusion_ = true;
  bool use_workbench_ = true;
  float pixel_error_ = 1.0f;
  float sw_threshold_px_ = 32.0f;
  int vram_budget_mb_ = 768;
  int debug_mode_ = VG_DEBUG_OFF;
  bool auto_static_ = true;
  int auto_min_tris_ = 4000;
  int rt_lod_tris_ = 8000;
  int shadow_mode_ = 0;
  bool just_uploaded_auto_ = false;
  bool has_fallback_mats_ = false;
  eClosureBits vg_closure_bits_ = CLOSURE_NONE;
  int vg_closure_count_ = 0;

  int2 extent_ = int2(0);
  uint32_t total_scene_clusters_ = 0;
  uint32_t frame_index_ = 0;

  float4x4 prev_persmat_ = float4x4::identity();
  bool has_prev_persmat_ = false;

  Vector<VGInstanceData> cpu_instances_;
  Vector<VGRTMat> cpu_materials_;
  Vector<uint32_t> cpu_mat_map_;
  Vector<VGMatBin> cpu_mat_bins_;
  std::map<const blender::Material *, uint32_t> mat_ptr_to_id_;

  UniformBuffer<VGCullUniforms> uniforms_;
  UniformBuffer<VGCullUniforms> uniforms_post_;
  static constexpr int kCountersRingLen = 3;
  std::array<gpu::StorageBuf *, kCountersRingLen> counters_ring_ = {};
  std::array<bool, kCountersRingLen> counters_ring_pending_ = {};
  int counters_ring_idx_ = 0;
  bool stats_has_gpu_readback_ = false;
  uint64_t vg_source_verts_ = 0;
  uint64_t vg_source_edges_ = 0;
  uint64_t vg_source_faces_ = 0;
  uint64_t vg_source_tris_ = 0;
  Set<const Mesh *> vg_source_meshes_seen_;
  uint64_t last_gpu_vis_clusters_ = 0;
  uint64_t last_gpu_sw_clusters_ = 0;
  uint64_t last_gpu_hw_clusters_ = 0;
  uint64_t last_gpu_tris_ = 0;
  uint64_t last_gpu_verts_ = 0;
  uint32_t last_stats_scene_uid_ = 0;
  const void *last_stats_v3d_key_ = nullptr;
  StorageBuffer<DispatchCommand> sw_dispatch_buf_ = {"VG_SWDispatch"};
  StorageBuffer<DispatchCommand> sw_dispatch_post_buf_ = {"VG_SWDispatchPost"};
  gpu::StorageBuf *vis_buf_ = nullptr;
  gpu::StorageBuf *overdraw_buf_ = nullptr;
  gpu::StorageBuf *instances_buf_ = nullptr;
  gpu::StorageBuf *materials_buf_ = nullptr;
  gpu::StorageBuf *mat_map_buf_ = nullptr;
  gpu::StorageBuf *vis_clusters_buf_ = nullptr;
  gpu::StorageBuf *sw_queue_buf_ = nullptr;
  gpu::StorageBuf *hw_indirect_buf_ = nullptr;
  gpu::StorageBuf *disoccluded_buf_ = nullptr;
  gpu::StorageBuf *cluster_raster_mode_buf_ = nullptr;

  /* 16x16 screen tile material binning buffers for native GPUMaterial shading. */
  gpu::StorageBuf *mat_tile_head_buf_ = nullptr;
  gpu::StorageBuf *mat_tile_nodes_buf_ = nullptr;
  gpu::StorageBuf *mat_tiles_flat_buf_ = nullptr;
  gpu::StorageBuf *mat_draw_indirect_buf_ = nullptr;
  gpu::StorageBuf *mat_draw_count_buf_ = nullptr;

  command::DrawIndirectCountArgs hw_args_ = {};
  command::DrawIndirectCountArgs hw_post_args_ = {};
  Vector<command::DrawIndirectCountArgs> mat_draw_args_;
  Framebuffer hw_fb_ = {"VG_HW_FB"};
  Texture vg_lod_err_tx_ = {"VG_LodErrTx"};
  Texture dummy_zero_tx_ = {"VG_DummyZeroTx"};
  /* Previous-frame HiZ pyramid owned by VG so Phase 0 tests real prior-frame depth even though
   * HiZBuffer::set_source() resets hiz_buffer.back.ref_tx_ to a 1x1 dummy texture each frame. */
  Texture prev_hiz_tx_ = {"VG_PrevHiZ"};
  gpu::Texture *prev_hiz_ref_ = nullptr;
  gpu::Texture *prev_hiz_src_depth_ = nullptr;
  std::array<gpu::Texture *, HIZ_MIP_COUNT> prev_hiz_mips_ = {};
  StorageBuffer<uint4, true> prev_hiz_counter_ = {"VG_PrevHiZCounter"};
  PassSimple prev_hiz_update_ps_ = {"VG.PrevHiZUpdate"};
  int2 prev_hiz_render_extent_ = int2(0);
  float2 prev_hiz_uv_scale_ = float2(1.0f);
  bool prev_hiz_valid_ = false;

  size_t vis_buf_pixels_ = 0;
  size_t instances_capacity_ = 0;
  size_t materials_capacity_ = 0;
  size_t mat_map_capacity_ = 0;

  gpu::Shader *clear_sh_ = nullptr;
  gpu::Shader *cull_sh_ = nullptr;
  gpu::Shader *raster_sw_sh_ = nullptr;
  gpu::Shader *raster_hw_sh_ = nullptr;
  gpu::Shader *mat_bin_sh_ = nullptr;
  gpu::Shader *mat_compact_sh_ = nullptr;
  gpu::Shader *prepass_write_sh_ = nullptr;
  gpu::Shader *gbuffer_write_sh_ = nullptr;
  gpu::Shader *debug_sh_ = nullptr;

  PassSimple clear_ps_ = {"VG.Clear"};
  PassSimple cull_main_ps_ = {"VG.CullMain"};
  PassSimple raster_sw_main_ps_ = {"VG.RasterSWMain"};
  PassSimple raster_hw_main_ps_ = {"VG.RasterHWMain"};
  PassSimple prepass_write_ps_ = {"VG.PrepassWrite"};
  PassSimple cull_post_ps_ = {"VG.CullPost"};
  PassSimple raster_sw_post_ps_ = {"VG.RasterSWPost"};
  PassSimple raster_hw_post_ps_ = {"VG.RasterHWPost"};
  PassSimple prepass_write_post_ps_ = {"VG.PrepassWritePost"};
  PassSimple mat_bin_ps_ = {"VG.MatTileBin"};
  PassSimple mat_compact_ps_ = {"VG.MatTileCompact"};
  PassSimple mat_native_ps_ = {"VG.MatNative"};
  PassSimple gbuffer_write_ps_ = {"VG.GBufferFallback"};
  PassSimple debug_ps_ = {"VG.Debug"};

  void ensure_shaders();
  void free_shaders();
  void ensure_buffers(int2 extent, size_t instance_count);
  void free_buffers();
  uint32_t register_native_material(blender::Material *bl_mat);
  gpu::StorageBuf *active_counters_buf() const
  {
    return counters_ring_[counters_ring_idx_];
  }
  bool want_viewport_stats_readback() const;
  void consume_counters_slot(int slot);
  void publish_viewport_stats();
  void clear_viewport_stats();

 public:
  VirtualGeometryModule(Instance &inst) : inst_(inst) {}
  ~VirtualGeometryModule();

  void init();
  void begin_sync();
  /** Returns true if this object was captured by Virtual Geometry (skip normal prepass/gbuffer). */
  bool sync_object(const ObjectHandle &ob_handle,
                   int inst_i,
                   Mesh *mesh,
                   bool allow_auto,
                   bool force_vg = false);
  void end_sync();

  void accumulate_closures(eClosureBits &r_closure_bits, int &r_closure_count) const;

  /** Execute 2-phase HZB GPU culling, hybrid SW/HW rasterization, and PrepassWrite. */
  void render_prepass(View &view, int2 extent, gpu::Texture *depth_tx, Framebuffer &prepass_fb);

  /** Resolve Visibility Buffer into EEVEE's native gbuffer_fb using 16x16 tiled GPUMaterials. */
  void render_gbuffer(View &view, Framebuffer &gbuffer_fb);

  /** Render optional debug overlay (CLUSTERS / LOD_LEVEL / TRIANGLES / RASTER_SW_HW / OVERDRAW). */
  void render_debug(View &view, int2 extent, gpu::Texture *combined_tx);

  void reload_shaders();

  bool enabled() const
  {
    return enabled_;
  }
  bool has_instances() const
  {
    return enabled_ && !cpu_instances_.is_empty();
  }
  bool has_sss() const
  {
    return enabled_ && ((vg_closure_bits_ & CLOSURE_SSS) != 0);
  }
  int pending_auto_builds() const;
  bool just_uploaded_auto() const
  {
    return just_uploaded_auto_;
  }
  bool auto_static_enabled() const
  {
    return enabled_ && auto_static_;
  }
  int auto_min_tris() const
  {
    return auto_min_tris_;
  }
  int debug_mode() const
  {
    return debug_mode_;
  }
  int rt_lod_tris() const
  {
    return rt_lod_tris_;
  }
  gpu::StorageBuf *vis_buf() const
  {
    return vis_buf_;
  }
  gpu::StorageBuf *vis_clusters_buf() const
  {
    return vis_clusters_buf_;
  }
  gpu::StorageBuf *instances_buf() const
  {
    return instances_buf_;
  }
  gpu::Texture **lod_err_tx()
  {
    return &vg_lod_err_tx_;
  }
  gpu::Texture **dummy_zero_tx()
  {
    ensure_dummy_textures();
    return &dummy_zero_tx_;
  }
  void ensure_dummy_textures();
};

}  // namespace blender::eevee
