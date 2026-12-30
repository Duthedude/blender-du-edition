/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <algorithm>
#include <cmath>
#include <cstring>

#include "BKE_idprop.hh"
#include "BKE_material.hh"
#include "BKE_object.hh"
#include "BKE_virtual_geometry.hh"

#include "DEG_depsgraph_query.hh"

#include "DNA_material_types.h"
#include "DNA_mesh_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"
#include "DNA_view3d_types.h"

#include "GPU_capabilities.hh"
#include "GPU_debug.hh"
#include "GPU_material.hh"
#include "GPU_shader.hh"
#include "GPU_state.hh"
#include "GPU_storage_buffer.hh"

#include "draw_vg_pool.hh"

#include "eevee_defines.hh"
#include "DRW_post_process.hh"
#include "eevee_instance.hh"
#include "eevee_vg.hh"

namespace blender::eevee {

namespace {

static const IDProperty *vg_get_pp_group(const Scene *scene)
{
  return DRW_post_process_get_effective_group(scene, false);
}

static bool vg_pp_bool(const IDProperty *pp, const char *name, bool fallback)
{
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, name);
  if (!p) {
    return fallback;
  }
  if (p->type == IDP_BOOLEAN) {
    return IDP_bool_get(p) != 0;
  }
  if (p->type == IDP_INT) {
    return IDP_int_get(p) != 0;
  }
  return fallback;
}

static int vg_pp_int(const IDProperty *pp, const char *name, int fallback)
{
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, name);
  return (p && p->type == IDP_INT) ? IDP_int_get(p) : fallback;
}

static float vg_pp_float(const IDProperty *pp, const char *name, float fallback)
{
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, name);
  if (!p) {
    return fallback;
  }
  if (p->type == IDP_FLOAT) {
    return IDP_float_get(p);
  }
  if (p->type == IDP_DOUBLE) {
    return float(IDP_double_get(p));
  }
  return fallback;
}

static int vg_pp_debug_enum(const IDProperty *pp, const char *name)
{
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, name);
  if (!p) {
    return VG_DEBUG_OFF;
  }
  if (p->type == IDP_INT) {
    return IDP_int_get(p);
  }
  if (p->type == IDP_STRING) {
    const char *s = IDP_string_get(p);
    if (!s) {
      return VG_DEBUG_OFF;
    }
    if (STREQ(s, "CLUSTERS")) {
      return VG_DEBUG_CLUSTERS;
    }
    if (STREQ(s, "LOD_LEVEL")) {
      return VG_DEBUG_LOD_LEVEL;
    }
    if (STREQ(s, "TRIANGLES")) {
      return VG_DEBUG_TRIANGLES;
    }
    if (STREQ(s, "RASTER_SW_HW")) {
      return VG_DEBUG_RASTER_SW_HW;
    }
    if (STREQ(s, "OVERDRAW")) {
      return VG_DEBUG_OVERDRAW;
    }
    if (STREQ(s, "MATERIAL_PATH")) {
      return VG_DEBUG_MATERIAL_PATH;
    }
    if (STREQ(s, "WIREFRAME")) {
      return VG_DEBUG_WIREFRAME;
    }
  }
  return VG_DEBUG_OFF;
}

static bool vg_pp_scope_is_auto(const IDProperty *pp, const char *name)
{
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, name);
  if (!p) {
    return true;
  }
  if (p->type == IDP_INT) {
    return IDP_int_get(p) == 0; /* 0 = AUTO_STATIC (default), 1 = MARKED_ONLY */
  }
  if (p->type == IDP_STRING) {
    const char *s = IDP_string_get(p);
    return (s == nullptr) || !STREQ(s, "MARKED_ONLY");
  }
  return true;
}

static void vg_extract_frustum_planes(const float4x4 &persmat, float4 out_planes[6])
{
  const auto row = [&](int r) -> float4 {
    return float4(persmat[0][r], persmat[1][r], persmat[2][r], persmat[3][r]);
  };
  const float4 r0 = row(0);
  const float4 r1 = row(1);
  const float4 r2 = row(2);
  const float4 r3 = row(3);
  /* Standard OpenGL view.winmat() * view.viewmat() clip space: z in [-w, +w]. */
  float4 raw[6] = {
      r3 + r0, /* left */
      r3 - r0, /* right */
      r3 + r1, /* bottom */
      r3 - r1, /* top */
      r3 + r2, /* near (z >= -w) */
      r3 - r2, /* far  (z <= +w) */
  };
  for (int i = 0; i < 6; i++) {
    const float len = math::length(raw[i].xyz());
    out_planes[i] = (len > 1e-8f) ? (raw[i] / len) : float4(0.0f, 0.0f, 1.0f, 1e6f);
  }
}

}  // namespace

VirtualGeometryModule::~VirtualGeometryModule()
{
  clear_viewport_stats();
  free_buffers();
  free_shaders();
}

bool VirtualGeometryModule::want_viewport_stats_readback() const
{
  return inst_.is_viewport() && !inst_.is_viewport_image_render && inst_.draw_ctx != nullptr &&
         inst_.draw_ctx->v3d != nullptr &&
         (inst_.draw_ctx->v3d->overlay.flag & V3D_OVERLAY_STATS) != 0;
}

void VirtualGeometryModule::consume_counters_slot(const int slot)
{
  if (slot < 0 || slot >= kCountersRingLen || !counters_ring_pending_[slot] ||
      counters_ring_[slot] == nullptr)
  {
    return;
  }
  uint32_t raw[16] = {};
  GPU_storagebuf_read(counters_ring_[slot], raw);
  counters_ring_pending_[slot] = false;

  last_gpu_vis_clusters_ = std::min<uint64_t>(raw[0], VG_MAX_VISIBLE_CLUSTERS);
  last_gpu_sw_clusters_ = std::min<uint64_t>(raw[1], VG_MAX_SW_CLUSTERS) +
                          std::min<uint64_t>(raw[4], VG_MAX_SW_CLUSTERS);
  last_gpu_hw_clusters_ = std::min<uint64_t>(raw[2], VG_MAX_HW_CLUSTERS) +
                          std::min<uint64_t>(raw[5], VG_MAX_HW_CLUSTERS);
  last_gpu_tris_ = raw[8];
  last_gpu_verts_ = raw[9];
  stats_has_gpu_readback_ = true;
}

void VirtualGeometryModule::publish_viewport_stats()
{
  if (inst_.scene == nullptr || inst_.draw_ctx == nullptr || inst_.draw_ctx->v3d == nullptr) {
    return;
  }
  const Scene *orig_scene = DEG_get_original(inst_.scene);
  const uint32_t scene_uid = (orig_scene != nullptr) ? orig_scene->id.session_uid :
                                                       inst_.scene->id.session_uid;
  const void *v3d_key = inst_.draw_ctx->v3d;
  last_stats_scene_uid_ = scene_uid;
  last_stats_v3d_key_ = v3d_key;

  bke::vg::VGViewportStats s = {};
  s.active = has_instances() && stats_has_gpu_readback_;
  s.source_verts = vg_source_verts_;
  s.source_edges = vg_source_edges_;
  s.source_faces = vg_source_faces_;
  s.source_tris = vg_source_tris_;
  s.rendered_verts = last_gpu_verts_;
  s.rendered_tris = last_gpu_tris_;
  s.vis_clusters = last_gpu_vis_clusters_;
  s.sw_clusters = last_gpu_sw_clusters_;
  s.hw_clusters = last_gpu_hw_clusters_;
  s.total_clusters = total_scene_clusters_;
  s.vg_instances = uint64_t(cpu_instances_.size());
  BKE_vg_viewport_stats_update(scene_uid, v3d_key, s);
}

void VirtualGeometryModule::clear_viewport_stats()
{
  if (last_stats_scene_uid_ != 0u) {
    BKE_vg_viewport_stats_clear(last_stats_scene_uid_, last_stats_v3d_key_);
    last_stats_scene_uid_ = 0u;
    last_stats_v3d_key_ = nullptr;
  }
  if (inst_.scene != nullptr) {
    const Scene *orig_scene = DEG_get_original(inst_.scene);
    const uint32_t scene_uid = (orig_scene != nullptr) ? orig_scene->id.session_uid :
                                                         inst_.scene->id.session_uid;
    const void *v3d_key = (inst_.draw_ctx != nullptr) ? inst_.draw_ctx->v3d : nullptr;
    BKE_vg_viewport_stats_clear(scene_uid, v3d_key);
  }
}

void VirtualGeometryModule::init()
{
  const bool was_enabled = enabled_;
  enabled_ = false;
  ensure_dummy_textures();
  if (!GPU_shader_int64_atomics_support()) {
    return;
  }
  const IDProperty *pp = vg_get_pp_group(inst_.scene);
  if (pp != nullptr) {
    enabled_ = vg_pp_bool(pp, "use_virtual_geometry", false);
    pixel_error_ = std::clamp(vg_pp_float(pp, "vg_pixel_error", 1.0f), 0.25f, 8.0f);
    sw_threshold_px_ = std::clamp(vg_pp_float(pp, "vg_sw_threshold_px", 32.0f), 4.0f, 128.0f);
    vram_budget_mb_ = std::clamp(vg_pp_int(pp, "vg_vram_budget_mb", 768), 128, 8192);
    use_hzb_occlusion_ = vg_pp_bool(pp, "vg_hzb_occlusion", true);
    use_workbench_ = vg_pp_bool(pp, "vg_use_workbench", true);
    auto_static_ = vg_pp_scope_is_auto(pp, "vg_scope");
    auto_min_tris_ = std::clamp(vg_pp_int(pp, "vg_auto_min_tris", 4000), 256, 1000000);
    rt_lod_tris_ = std::clamp(vg_pp_int(pp, "vg_rt_lod_tris", 8000), 1000, 65000);
    debug_mode_ = vg_pp_debug_enum(pp, "vg_debug_view");
  }
  if (!enabled_ && (was_enabled || draw::vg::vg_paged_pool_get().needs_gpu_free())) {
    /* Immediately release all VG GPU buffers & paged cluster pool when disabled. */
    clear_viewport_stats();
    free_buffers();
    has_prev_persmat_ = false;
    frame_index_ = 0;
    draw::vg::vg_paged_pool_get().free_buffers();
    ensure_dummy_textures();
  }
  else if (!enabled_) {
    clear_viewport_stats();
  }
}

void VirtualGeometryModule::ensure_shaders()
{
  if (clear_sh_ == nullptr) {
    clear_sh_ = GPU_shader_create_from_info_name("eevee_vg_clear");
  }
  if (cull_sh_ == nullptr) {
    cull_sh_ = GPU_shader_create_from_info_name("eevee_vg_cull");
  }
  if (raster_sw_sh_ == nullptr) {
    raster_sw_sh_ = GPU_shader_create_from_info_name("eevee_vg_raster_sw");
  }
  if (raster_hw_sh_ == nullptr) {
    raster_hw_sh_ = GPU_shader_create_from_info_name("eevee_vg_raster_hw");
  }
  if (mat_bin_sh_ == nullptr) {
    mat_bin_sh_ = GPU_shader_create_from_info_name("eevee_vg_mat_bin");
  }
  if (mat_compact_sh_ == nullptr) {
    mat_compact_sh_ = GPU_shader_create_from_info_name("eevee_vg_mat_compact");
  }
  if (prepass_write_sh_ == nullptr) {
    prepass_write_sh_ = GPU_shader_create_from_info_name("eevee_vg_prepass_write");
  }
  if (gbuffer_write_sh_ == nullptr) {
    gbuffer_write_sh_ = GPU_shader_create_from_info_name("eevee_vg_gbuffer_write");
  }
  if (debug_sh_ == nullptr) {
    debug_sh_ = GPU_shader_create_from_info_name("eevee_vg_debug");
  }
}

void VirtualGeometryModule::free_shaders()
{
  GPU_SHADER_FREE_SAFE(clear_sh_);
  GPU_SHADER_FREE_SAFE(cull_sh_);
  GPU_SHADER_FREE_SAFE(raster_sw_sh_);
  GPU_SHADER_FREE_SAFE(raster_hw_sh_);
  GPU_SHADER_FREE_SAFE(mat_bin_sh_);
  GPU_SHADER_FREE_SAFE(mat_compact_sh_);
  GPU_SHADER_FREE_SAFE(prepass_write_sh_);
  GPU_SHADER_FREE_SAFE(gbuffer_write_sh_);
  GPU_SHADER_FREE_SAFE(debug_sh_);
}

void VirtualGeometryModule::reload_shaders()
{
  free_shaders();
  if (enabled_) {
    ensure_shaders();
  }
}

void VirtualGeometryModule::ensure_dummy_textures()
{
  if (!dummy_zero_tx_.is_valid()) {
    const float z = 0.0f;
    dummy_zero_tx_.ensure_2d(
        gpu::TextureFormat::SFLOAT_16, int2(1), GPU_TEXTURE_USAGE_SHADER_READ, &z);
  }
}

void VirtualGeometryModule::free_buffers()
{
  vg_lod_err_tx_.free();
  dummy_zero_tx_.free();
  prev_hiz_tx_.free();
  prev_hiz_ref_ = nullptr;
  prev_hiz_src_depth_ = nullptr;
  prev_hiz_mips_.fill(nullptr);
  prev_hiz_render_extent_ = int2(0);
  prev_hiz_uv_scale_ = float2(1.0f);
  prev_hiz_valid_ = false;
  auto free_ssbo = [](gpu::StorageBuf *&buf) {
    if (buf != nullptr) {
      GPU_storagebuf_free(buf);
      buf = nullptr;
    }
  };
  for (int i = 0; i < kCountersRingLen; i++) {
    free_ssbo(counters_ring_[i]);
    counters_ring_pending_[i] = false;
  }
  counters_ring_idx_ = 0;
  stats_has_gpu_readback_ = false;
  free_ssbo(vis_buf_);
  vis_buf_pixels_ = 0;
  free_ssbo(overdraw_buf_);
  free_ssbo(instances_buf_);
  instances_capacity_ = 0;
  free_ssbo(materials_buf_);
  materials_capacity_ = 0;
  free_ssbo(mat_map_buf_);
  mat_map_capacity_ = 0;
  free_ssbo(vis_clusters_buf_);
  free_ssbo(sw_queue_buf_);
  free_ssbo(hw_indirect_buf_);
  free_ssbo(disoccluded_buf_);
  free_ssbo(cluster_raster_mode_buf_);
  free_ssbo(mat_tile_head_buf_);
  free_ssbo(mat_tile_nodes_buf_);
  free_ssbo(mat_tiles_flat_buf_);
  free_ssbo(mat_draw_indirect_buf_);
  free_ssbo(mat_draw_count_buf_);
}

void VirtualGeometryModule::ensure_buffers(int2 extent, size_t instance_count)
{
  const size_t pixels = std::max<size_t>(1u, size_t(extent.x) * size_t(extent.y));
  if (vis_buf_ == nullptr || vis_buf_pixels_ < pixels) {
    if (vis_buf_) {
      GPU_storagebuf_free(vis_buf_);
    }
    if (overdraw_buf_) {
      GPU_storagebuf_free(overdraw_buf_);
    }
    vis_buf_pixels_ = pixels;
    vis_buf_ = GPU_storagebuf_create_ex(
        pixels * sizeof(uint64_t), nullptr, GPU_USAGE_DEVICE_ONLY, "VG_VisBuf");
    overdraw_buf_ = GPU_storagebuf_create_ex(
        pixels * sizeof(uint32_t), nullptr, GPU_USAGE_DEVICE_ONLY, "VG_Overdraw");
  }
  vg_lod_err_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16,
                           extent,
                           GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE);
  if (counters_ring_[0] == nullptr) {
    for (int i = 0; i < kCountersRingLen; i++) {
      counters_ring_[i] = GPU_storagebuf_create_ex(
          16 * sizeof(uint32_t), nullptr, GPU_USAGE_DEVICE_ONLY, "VG_Counters");
      counters_ring_pending_[i] = false;
    }
    counters_ring_idx_ = 0;
    stats_has_gpu_readback_ = false;
    sw_dispatch_buf_.push_update();
    sw_dispatch_post_buf_.push_update();
  }
  if (vis_clusters_buf_ == nullptr) {
    vis_clusters_buf_ = GPU_storagebuf_create_ex(size_t(VG_MAX_VISIBLE_CLUSTERS) *
                                                     sizeof(VGVisibleCluster),
                                                 nullptr,
                                                 GPU_USAGE_DEVICE_ONLY,
                                                 "VG_VisClusters");
    sw_queue_buf_ = GPU_storagebuf_create_ex(
        size_t(VG_MAX_SW_CLUSTERS) * sizeof(uint32_t), nullptr, GPU_USAGE_DEVICE_ONLY, "VG_SWQ");
    hw_indirect_buf_ = GPU_storagebuf_create_ex(size_t(VG_MAX_HW_CLUSTERS) *
                                                    sizeof(VGDrawIndirectCmd),
                                                nullptr,
                                                GPU_USAGE_DEVICE_ONLY,
                                                "VG_HWIndirect");
    disoccluded_buf_ = GPU_storagebuf_create_ex(size_t(VG_MAX_DISOCCLUDED_CLUSTERS) *
                                                    sizeof(VGVisibleCluster),
                                                nullptr,
                                                GPU_USAGE_DEVICE_ONLY,
                                                "VG_Disoccluded");
    cluster_raster_mode_buf_ = GPU_storagebuf_create_ex(size_t(VG_MAX_VISIBLE_CLUSTERS) *
                                                            sizeof(uint32_t),
                                                        nullptr,
                                                        GPU_USAGE_DEVICE_ONLY,
                                                        "VG_RasterMode");
    mat_tile_head_buf_ = GPU_storagebuf_create_ex(size_t(VG_MAX_MAT_BINS) * sizeof(uint32_t),
                                                  nullptr,
                                                  GPU_USAGE_DEVICE_ONLY,
                                                  "VG_MatTileHead");
    mat_tile_nodes_buf_ = GPU_storagebuf_create_ex(size_t(VG_MAX_MAT_TILE_NODES) * sizeof(uint2),
                                                   nullptr,
                                                   GPU_USAGE_DEVICE_ONLY,
                                                   "VG_MatTileNodes");
    mat_tiles_flat_buf_ = GPU_storagebuf_create_ex(size_t(VG_MAX_MAT_TILE_NODES) *
                                                       sizeof(uint32_t),
                                                   nullptr,
                                                   GPU_USAGE_DEVICE_ONLY,
                                                   "VG_MatTilesFlat");
    mat_draw_indirect_buf_ = GPU_storagebuf_create_ex(
        size_t(VG_MAX_MAT_BINS) * sizeof(VGDrawIndirectCmd),
        nullptr,
        GPU_USAGE_DEVICE_ONLY,
        "VG_MatDrawIndirect");
    mat_draw_count_buf_ = GPU_storagebuf_create_ex(size_t(VG_MAX_MAT_BINS) * sizeof(uint32_t),
                                                   nullptr,
                                                   GPU_USAGE_DEVICE_ONLY,
                                                   "VG_MatDrawCount");
  }
  const size_t need_inst = std::max<size_t>(16u, instance_count);
  if (instances_buf_ == nullptr || instances_capacity_ < need_inst) {
    if (instances_buf_) {
      GPU_storagebuf_free(instances_buf_);
    }
    instances_capacity_ = std::max(need_inst, instances_capacity_ * 2);
    instances_buf_ = GPU_storagebuf_create_ex(instances_capacity_ * sizeof(VGInstanceData),
                                                nullptr,
                                                GPU_USAGE_DYNAMIC,
                                                "VG_Instances");
  }
  const size_t need_mats = std::max<size_t>(16u, cpu_materials_.size());
  if (materials_buf_ == nullptr || materials_capacity_ < need_mats) {
    if (materials_buf_) {
      GPU_storagebuf_free(materials_buf_);
    }
    materials_capacity_ = std::max(need_mats, materials_capacity_ * 2);
    materials_buf_ = GPU_storagebuf_create_ex(
        materials_capacity_ * sizeof(VGRTMat), nullptr, GPU_USAGE_DYNAMIC, "VG_Materials");
  }
  const size_t need_map = std::max<size_t>(16u, cpu_mat_map_.size());
  if (mat_map_buf_ == nullptr || mat_map_capacity_ < need_map) {
    if (mat_map_buf_) {
      GPU_storagebuf_free(mat_map_buf_);
    }
    mat_map_capacity_ = std::max(need_map, mat_map_capacity_ * 2);
    mat_map_buf_ = GPU_storagebuf_create_ex(
        mat_map_capacity_ * sizeof(uint32_t), nullptr, GPU_USAGE_DYNAMIC, "VG_MatMap");
  }
}

void VirtualGeometryModule::begin_sync()
{
  cpu_instances_.clear();
  cpu_materials_.clear();
  cpu_mat_map_.clear();
  cpu_mat_bins_.clear();
  mat_ptr_to_id_.clear();
  total_scene_clusters_ = 0;
  vg_source_verts_ = 0;
  vg_source_edges_ = 0;
  vg_source_faces_ = 0;
  vg_source_tris_ = 0;
  vg_source_meshes_seen_.clear();
  just_uploaded_auto_ = false;
  has_fallback_mats_ = false;
  vg_closure_bits_ = CLOSURE_NONE;
  vg_closure_count_ = 0;
  if (!enabled_) {
    return;
  }
  draw::vg::VGPagedPool &pool = draw::vg::vg_paged_pool_get();
  pool.begin_frame(size_t(vram_budget_mb_) * 1024ull * 1024ull);
  just_uploaded_auto_ = pool.consume_newly_ready();
}

int VirtualGeometryModule::pending_auto_builds() const
{
  if (!enabled_ || !auto_static_) {
    return 0;
  }
  return draw::vg::vg_paged_pool_get().pending_auto_builds();
}

uint32_t VirtualGeometryModule::register_native_material(blender::Material *bl_mat)
{
  blender::Material *mat_eff = (bl_mat != nullptr) ? bl_mat : inst_.materials.default_surface;
  if (mat_eff == nullptr) {
    has_fallback_mats_ = true;
    return 0u;
  }
  auto it = mat_ptr_to_id_.find(mat_eff);
  if (it != mat_ptr_to_id_.end()) {
    return it->second;
  }
  if (cpu_mat_bins_.size() + 1 >= int64_t(VG_MAX_MAT_BINS)) {
    has_fallback_mats_ = true;
    return 0u;
  }

  bNodeTree *ntree = (mat_eff->nodetree != nullptr) ? mat_eff->nodetree :
                                                      inst_.materials.default_surface->nodetree;
  const bool use_deferred_compile = inst_.is_viewport() && !inst_.is_viewport_image_render;
  GPUMaterial *gpumat = inst_.shaders.material_shader_get(
      mat_eff, ntree, MAT_PIPE_DEFERRED_VG, MAT_GEOM_WORLD, use_deferred_compile, nullptr);

  VGMatBin bin = {};
  bin.bl_mat = mat_eff;
  bin.gpumat = gpumat;
  bin.mat_id = uint32_t(cpu_mat_bins_.size()) + 1u;

  if (gpumat != nullptr && GPU_material_status(gpumat) == GPU_MAT_SUCCESS) {
    bin.ready = true;
    eClosureBits cb = shader_closure_bits_from_flag(gpumat);
    if (cb == CLOSURE_NONE) {
      cb |= CLOSURE_EMISSION;
    }
    vg_closure_bits_ |= cb;
    vg_closure_count_ = max_ii(vg_closure_count_, count_bits_i(cb));
    cpu_mat_bins_.append(bin);
    mat_ptr_to_id_[mat_eff] = bin.mat_id;
    return bin.mat_id;
  }

  if (gpumat != nullptr && GPU_material_status(gpumat) == GPU_MAT_QUEUED) {
    inst_.materials.queued_shaders_count++;
  }
  has_fallback_mats_ = true;
  mat_ptr_to_id_[mat_eff] = 0u;
  return 0u;
}

void VirtualGeometryModule::accumulate_closures(eClosureBits &r_closure_bits,
                                                int &r_closure_count) const
{
  if (!has_instances()) {
    return;
  }
  if (vg_closure_bits_ != CLOSURE_NONE) {
    r_closure_bits |= vg_closure_bits_;
    r_closure_count = max_ii(r_closure_count, vg_closure_count_);
  }
  if (has_fallback_mats_ || r_closure_count == 0) {
    r_closure_bits |= (CLOSURE_DIFFUSE | CLOSURE_REFLECTION);
    r_closure_count = max_ii(r_closure_count, 2);
  }
}

bool VirtualGeometryModule::sync_object(const ObjectHandle &ob_handle,
                                        const int inst_i,
                                        Mesh *mesh,
                                        const bool allow_auto,
                                        const bool force_vg)
{
  Object *ob = ob_handle.object;
  if (!enabled_ || ob == nullptr || mesh == nullptr) {
    return false;
  }
  const uint32_t resource_id = ob_handle.res_handle.sub_handle(inst_i).index();
  const float4x4 &obmat = ob_handle.object_to_world(inst_i);
  draw::vg::VGPagedPool &pool = draw::vg::vg_paged_pool_get();
  std::optional<draw::vg::VGPoolEntry> entry;
  if (BKE_mesh_vg_is_enabled(mesh)) {
    entry = pool.ensure_mesh(DEG_get_bmain(inst_.depsgraph), mesh);
  }
  else if (force_vg) {
    if (mesh->corner_tris().size() > 0) {
      entry = pool.ensure_auto_mesh(mesh, inst_.is_image_render);
    }
  }
  else if (auto_static_ && allow_auto) {
    if (mesh->corner_tris().size() >= int64_t(auto_min_tris_)) {
      entry = pool.ensure_auto_mesh(mesh, inst_.is_image_render);
    }
  }
  if (!entry.has_value() || entry->cluster_count == 0) {
    return false;
  }

  const uint32_t mat_base = uint32_t(cpu_mat_map_.size());
  const int mat_count = std::max(BKE_object_material_used_with_fallback_eval(*ob), 1);
  for (int slot = 0; slot < mat_count; slot++) {
    blender::Material *bl_mat = inst_.materials.material_override ?
                                    inst_.materials.material_override :
                                    BKE_object_material_get_eval(ob, slot + 1);
    const uint32_t native_id = register_native_material(bl_mat);
    uint32_t mat_map_entry = native_id & VG_MAT_MAP_ID_MASK;
    if (bl_mat != nullptr && (bl_mat->blend_flag & MA_BL_CULL_BACKFACE) != 0) {
      mat_map_entry |= VG_MAT_MAP_CULL_BACKFACE;
    }
    cpu_mat_map_.append(mat_map_entry);

    VGRTMat vm = {};
    if (native_id == 0u) {
      blender::Image *em_img = nullptr;
      blender::Image *em_str_img = nullptr;
      const RTMaterialData md = inst_.rt_scene.extract_material_data(bl_mat, em_img, em_str_img);
      static_assert(sizeof(VGRTMat) == sizeof(RTMaterialData));
      std::memcpy(&vm, &md, sizeof(VGRTMat));
      if (bl_mat != nullptr && (bl_mat->decal_flag & MA_DECAL_DISABLE_RECEIVE) != 0) {
        const uint32_t fbits = uint32_t(vm.normal_params.z + 0.5f) | 128u;
        vm.normal_params.z = float(fbits);
      }
    }
    cpu_materials_.append(vm);
  }

  float4x4 prev_obmat = obmat;
  float4x4 next_obmat = obmat;
  const bool obj_has_motion = inst_.velocity.get_object_motion(
      ob_handle, inst_i, obmat, prev_obmat, next_obmat);

  const float sx = math::length(obmat[0].xyz());
  const float sy = math::length(obmat[1].xyz());
  const float sz = math::length(obmat[2].xyz());
  const float max_scale = std::max({sx, sy, sz, 1e-4f});
  const bool neg_scale = (math::determinant(float3x3(obmat)) < 0.0f);

  VGInstanceData idata = {};
  idata.obmat = obmat;
  idata.prev_obmat = prev_obmat;
  idata.next_obmat = next_obmat;
  uint32_t inst_flags = 0u;
  if (neg_scale) {
    inst_flags |= VG_INST_FLAG_NEG_SCALE;
  }
  if (obj_has_motion) {
    inst_flags |= VG_INST_FLAG_HAS_MOTION;
  }
  idata.cluster_info = uint4(entry->cluster_base,
                             entry->cluster_count,
                             resource_id & 0x7FFFFFFFu,
                             inst_flags);
  float ms = max_scale;
  uint32_t ms_bits = 0;
  std::memcpy(&ms_bits, &ms, sizeof(uint32_t));
  /* mat_info.z stores scene-wide cluster prefix offset for O(log N) binary search in cull CS. */
  idata.mat_info = uint4(mat_base, uint32_t(mat_count), total_scene_clusters_, ms_bits);

  cpu_instances_.append(idata);
  total_scene_clusters_ += entry->cluster_count;

  const Mesh *mesh_key = BKE_object_get_evaluated_mesh_no_subsurf(ob);
  if (mesh_key == nullptr) {
    mesh_key = mesh;
  }
  if (vg_source_meshes_seen_.add(mesh_key)) {
    const int64_t fnum = std::max<int64_t>(0, mesh->faces_num);
    const int64_t cnum = std::max<int64_t>(0, mesh->corners_num);
    vg_source_verts_ += uint64_t(std::max(0, mesh->verts_num));
    vg_source_edges_ += uint64_t(std::max(0, mesh->edges_num));
    vg_source_faces_ += uint64_t(fnum);
    vg_source_tris_ += uint64_t((cnum >= fnum * 2) ? (cnum - fnum * 2) : 0);
  }
  return true;
}

void VirtualGeometryModule::end_sync()
{
  if (!enabled_) {
    prev_hiz_valid_ = false;
    has_prev_persmat_ = false;
    stats_has_gpu_readback_ = false;
    clear_viewport_stats();
    return;
  }
  draw::vg::VGPagedPool &pool = draw::vg::vg_paged_pool_get();
  if (cpu_instances_.is_empty()) {
    prev_hiz_valid_ = false;
    has_prev_persmat_ = false;
    stats_has_gpu_readback_ = false;
    clear_viewport_stats();
    pool.end_frame();
    return;
  }
  pool.end_frame();
  pool.flush_uploads();
  if (want_viewport_stats_readback() && stats_has_gpu_readback_) {
    publish_viewport_stats();
  }
}

void VirtualGeometryModule::render_prepass(View &view,
                                           int2 extent,
                                           gpu::Texture *depth_tx,
                                           Framebuffer &prepass_fb)
{
  if (!has_instances()) {
    return;
  }
  draw::vg::VGPagedPool &pool = draw::vg::vg_paged_pool_get();
  if (pool.clusters_buf() == nullptr || pool.data_buf() == nullptr) {
    return;
  }

  ensure_shaders();
  if (!clear_sh_ || !cull_sh_ || !raster_sw_sh_ || !raster_hw_sh_ || !prepass_write_sh_) {
    return;
  }
  ensure_buffers(extent, cpu_instances_.size());
  extent_ = extent;

  /* Consume the 3-frames-old readback slot before reusing it (0.0 ms GPU stall). */
  if (counters_ring_pending_[counters_ring_idx_]) {
    consume_counters_slot(counters_ring_idx_);
    if (want_viewport_stats_readback()) {
      publish_viewport_stats();
    }
  }
  gpu::StorageBuf *counters = active_counters_buf();

  {
    Vector<VGInstanceData> inst_pad(instances_capacity_, VGInstanceData{});
    std::memcpy(inst_pad.data(),
                cpu_instances_.data(),
                size_t(cpu_instances_.size()) * sizeof(VGInstanceData));
    GPU_storagebuf_update(instances_buf_, inst_pad.data());
  }
  {
    Vector<uint32_t> map_pad(mat_map_capacity_, 0u);
    if (!cpu_mat_map_.is_empty()) {
      std::memcpy(
          map_pad.data(), cpu_mat_map_.data(), size_t(cpu_mat_map_.size()) * sizeof(uint32_t));
    }
    GPU_storagebuf_update(mat_map_buf_, map_pad.data());
  }
  if (has_fallback_mats_) {
    Vector<VGRTMat> mat_pad(materials_capacity_, VGRTMat{});
    if (!cpu_materials_.is_empty()) {
      std::memcpy(mat_pad.data(),
                  cpu_materials_.data(),
                  size_t(cpu_materials_.size()) * sizeof(VGRTMat));
    }
    GPU_storagebuf_update(materials_buf_, mat_pad.data());
  }

  const float4x4 viewmat = view.viewmat();
  const float4x4 winmat = view.winmat();
  const float4x4 persmat = winmat * viewmat;
  const float4x4 viewinv = math::invert(viewmat);
  const float3 cam_pos = viewinv[3].xyz();
  const bool is_ortho = (winmat[3][3] != 0.0f);
  const float proj_scale = 0.5f * float(extent.y) * std::abs(winmat[1][1]);
  const bool hzb_ready = use_hzb_occlusion_ && has_prev_persmat_ && prev_hiz_valid_ &&
                         prev_hiz_tx_.is_valid() && (prev_hiz_render_extent_ == extent);

  VGCullUniforms u = {};
  u.persmat = persmat;
  u.viewmat = viewmat;
  u.winmat = winmat;
  u.prev_persmat = has_prev_persmat_ ? prev_persmat_ : persmat;
  u.next_persmat = persmat;
  const eVelocityStep vel_next_step = inst_.velocity.next_step_get();
  const CameraData &cam_prev = *inst_.velocity.camera_steps[STEP_PREVIOUS];
  const CameraData &cam_curr = *inst_.velocity.camera_steps[STEP_CURRENT];
  const CameraData &cam_next = *inst_.velocity.camera_steps[vel_next_step];
  const bool is_panoramic = inst_.camera.is_panoramic();
  if (is_panoramic) {
    /* Match eevee_velocity.bsl.hh surface_velocity_local(): project into the active cubeface's
     * local NDC space instead of the unused panoramic perspective matrix. */
    const float4x4 face_mat = viewmat * cam_curr.viewinv;
    u.vel_cam_curr_persmat = winmat * viewmat;
    u.vel_cam_prev_persmat = winmat * (face_mat * cam_prev.viewmat);
    u.vel_cam_next_persmat = winmat * (face_mat * cam_next.viewmat);
  }
  else {
    u.vel_cam_prev_persmat = cam_prev.persmat;
    u.vel_cam_curr_persmat = cam_curr.persmat;
    u.vel_cam_next_persmat = cam_next.persmat;
  }
  u.cam_pos_proj = float4(cam_pos, proj_scale);
  u.screen_params = float4(
      float(extent.x), float(extent.y), 1.0f / std::max(1, extent.x), 1.0f / std::max(1, extent.y));
  vg_extract_frustum_planes(persmat, u.frustum_planes);
  u.lod_params = float4(pixel_error_,
                        sw_threshold_px_,
                        is_ortho ? 1.0f : 0.0f,
                        hzb_ready ? 1.0f : 0.0f);
  u.counts_flags = int4(int(cpu_instances_.size()),
                        int(VG_MAX_VISIBLE_CLUSTERS),
                        0,
                        debug_mode_);
  u.hzb_params = int4(extent.x, extent.y, HIZ_MIP_COUNT, int(total_scene_clusters_));
  uint32_t u_flags = inst_.velocity.camera_has_motion() ? VG_UNIFORM_FLAG_CAM_MOTION : 0u;
  if (is_panoramic) {
    u_flags |= (1u << 1);
  }
  u.pool_params = uint4(
      pool.total_data_words(), uint32_t(cpu_mat_map_.size()), pool.total_clusters(), u_flags);
  u.hzb_uv_scale = float4(hzb_ready ? prev_hiz_uv_scale_ : float2(1.0f), 0.0f, 0.0f);
  uniforms_ = u;
  uniforms_.push_update();

  prev_persmat_ = persmat;
  has_prev_persmat_ = true;
  frame_index_++;

  GPU_debug_group_begin("VirtualGeometry");

  /* 1. Clear visibility buffer, counters, SW dispatch args, and material tile bins. */
  const int total_pixels = extent.x * extent.y;
  const int clear_elems = std::max(total_pixels, int(VG_MAX_MAT_BINS));
  const int clear_groups = (clear_elems + 63) / 64;
  clear_ps_.init();
  clear_ps_.shader_set(clear_sh_);
  clear_ps_.push_constant("vg_clear_params",
                          int4(total_pixels, debug_mode_ == VG_DEBUG_OVERDRAW ? 1 : 0, 0, 0));
  clear_ps_.bind_ssbo(0, vis_buf_);
  clear_ps_.bind_ssbo(1, counters);
  clear_ps_.bind_ssbo(2, overdraw_buf_);
  clear_ps_.bind_ssbo(3, sw_dispatch_buf_);
  clear_ps_.bind_ssbo(4, sw_dispatch_post_buf_);
  clear_ps_.bind_ssbo(5, mat_tile_head_buf_);
  clear_ps_.bind_ssbo(6, mat_draw_indirect_buf_);
  clear_ps_.bind_ssbo(7, mat_draw_count_buf_);
  clear_ps_.dispatch(int3(clear_groups, 1, 1));
  clear_ps_.barrier(GPU_BARRIER_SHADER_STORAGE);
  inst_.manager->submit(clear_ps_, view);

  /* 2. GPU DAG Culling (Phase 0 — Main Pass against previous-frame HZB). */
  ensure_dummy_textures();
  prev_hiz_ref_ = hzb_ready ? static_cast<gpu::Texture *>(prev_hiz_tx_) :
                              static_cast<gpu::Texture *>(dummy_zero_tx_);
  const int cull_groups = (int(total_scene_clusters_) + 63) / 64;
  cull_main_ps_.init();
  cull_main_ps_.shader_set(cull_sh_);
  cull_main_ps_.bind_ubo(0, uniforms_);
  cull_main_ps_.bind_ssbo(0, pool.clusters_buf());
  cull_main_ps_.bind_ssbo(1, instances_buf_);
  cull_main_ps_.bind_ssbo(2, counters);
  cull_main_ps_.bind_ssbo(3, vis_clusters_buf_);
  cull_main_ps_.bind_ssbo(4, sw_queue_buf_);
  cull_main_ps_.bind_ssbo(5, hw_indirect_buf_);
  cull_main_ps_.bind_ssbo(6, disoccluded_buf_);
  cull_main_ps_.bind_ssbo(7, cluster_raster_mode_buf_);
  cull_main_ps_.bind_ssbo(8, sw_dispatch_buf_);
  cull_main_ps_.bind_ssbo(9, mat_map_buf_);
  cull_main_ps_.bind_texture(0, &prev_hiz_ref_);
  cull_main_ps_.dispatch(int3(std::max(1, cull_groups), 1, 1));
  cull_main_ps_.barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_COMMAND);
  inst_.manager->submit(cull_main_ps_, view);

  /* 3. Software micro-triangle rasterizer (Main). */
  raster_sw_main_ps_.init();
  raster_sw_main_ps_.shader_set(raster_sw_sh_);
  raster_sw_main_ps_.bind_ubo(0, uniforms_);
  raster_sw_main_ps_.bind_ssbo(0, pool.clusters_buf());
  raster_sw_main_ps_.bind_ssbo(1, pool.data_buf());
  raster_sw_main_ps_.bind_ssbo(2, instances_buf_);
  raster_sw_main_ps_.bind_ssbo(3, vis_clusters_buf_);
  raster_sw_main_ps_.bind_ssbo(4, sw_queue_buf_);
  raster_sw_main_ps_.bind_ssbo(5, vis_buf_);
  raster_sw_main_ps_.bind_ssbo(6, overdraw_buf_);
  raster_sw_main_ps_.bind_ssbo(7, mat_map_buf_);
  raster_sw_main_ps_.dispatch(sw_dispatch_buf_);
  raster_sw_main_ps_.barrier(GPU_BARRIER_SHADER_STORAGE);
  inst_.manager->submit(raster_sw_main_ps_, view);

  /* 4. Hardware large-cluster rasterizer (Main, vkCmdDrawIndirectCount). */
  if (depth_tx != nullptr) {
    hw_args_.indirect_buf = hw_indirect_buf_;
    hw_args_.count_buf = counters;
    hw_args_.count_offset = 2u * sizeof(uint32_t);
    hw_args_.max_draw_count = VG_MAX_HW_CLUSTERS;
    hw_args_.stride = sizeof(VGDrawIndirectCmd);
    hw_args_.indirect_offset = 0;

    hw_fb_.ensure(GPU_ATTACHMENT_TEXTURE(depth_tx));
    raster_hw_main_ps_.init();
    raster_hw_main_ps_.state_set(DRW_STATE_DEPTH_GREATER | DRW_STATE_CLIP_CONTROL_UNIT_RANGE);
    raster_hw_main_ps_.framebuffer_set(&hw_fb_);
    raster_hw_main_ps_.shader_set(raster_hw_sh_);
    raster_hw_main_ps_.bind_ubo(0, uniforms_);
    raster_hw_main_ps_.bind_ssbo(0, pool.clusters_buf());
    raster_hw_main_ps_.bind_ssbo(1, pool.data_buf());
    raster_hw_main_ps_.bind_ssbo(2, instances_buf_);
    raster_hw_main_ps_.bind_ssbo(3, vis_clusters_buf_);
    raster_hw_main_ps_.bind_ssbo(4, vis_buf_);
    raster_hw_main_ps_.bind_ssbo(5, overdraw_buf_);
    raster_hw_main_ps_.bind_ssbo(6, mat_map_buf_);
    raster_hw_main_ps_.draw_procedural_indirect_count(GPU_PRIM_TRIS, hw_args_);
    raster_hw_main_ps_.barrier(GPU_BARRIER_SHADER_STORAGE);
    inst_.manager->submit(raster_hw_main_ps_, view);
  }

  /* 5. Resolve Visibility Buffer (Main) -> EEVEE prepass_fb. */
  prepass_write_ps_.init();
  prepass_write_ps_.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_WRITE_DEPTH |
                              DRW_STATE_DEPTH_GREATER | DRW_STATE_WRITE_STENCIL |
                              DRW_STATE_STENCIL_ALWAYS);
  prepass_write_ps_.state_stencil(0x0u, 0x0u, 0xFFu);
  prepass_write_ps_.framebuffer_set(&prepass_fb);
  prepass_write_ps_.shader_set(prepass_write_sh_);
  prepass_write_ps_.bind_ubo(0, uniforms_);
  prepass_write_ps_.bind_ssbo(0, pool.clusters_buf());
  prepass_write_ps_.bind_ssbo(1, pool.data_buf());
  prepass_write_ps_.bind_ssbo(2, instances_buf_);
  prepass_write_ps_.bind_ssbo(3, vis_clusters_buf_);
  prepass_write_ps_.bind_ssbo(4, vis_buf_);
  prepass_write_ps_.draw_procedural(GPU_PRIM_TRIS, 1, 3);
  prepass_write_ps_.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  inst_.manager->submit(prepass_write_ps_, view);
  inst_.tdr_split_point();

  /* 6. 2-Phase HZB Post-Pass: only run when Phase 0 actually tested previous-frame HZB.
   * Rebuilds current-frame HiZ and recovers disoccluded clusters so fast camera pans/rotations
   * never exhibit 1-frame occlusion pop-in. */
  if (hzb_ready && depth_tx != nullptr) {
    inst_.hiz_buffer.set_dirty();
    inst_.hiz_buffer.update();

    if (inst_.hiz_buffer.front.ref_tx_ != nullptr) {
      VGCullUniforms u_post = u;
      u_post.counts_flags.z = 1; /* Phase 1 = Post Pass */
      u_post.hzb_params.z = HIZ_MIP_COUNT;
      u_post.hzb_uv_scale = float4(inst_.uniform_data.data.hiz.uv_scale, 0.0f, 0.0f);
      uniforms_post_ = u_post;
      uniforms_post_.push_update();

      const int post_groups = (int(std::min<uint32_t>(total_scene_clusters_,
                                                      VG_MAX_DISOCCLUDED_CLUSTERS)) +
                               63) /
                              64;
      cull_post_ps_.init();
      cull_post_ps_.shader_set(cull_sh_);
      cull_post_ps_.bind_ubo(0, uniforms_post_);
      cull_post_ps_.bind_ssbo(0, pool.clusters_buf());
      cull_post_ps_.bind_ssbo(1, instances_buf_);
      cull_post_ps_.bind_ssbo(2, counters);
      cull_post_ps_.bind_ssbo(3, vis_clusters_buf_);
      cull_post_ps_.bind_ssbo(4, sw_queue_buf_);
      cull_post_ps_.bind_ssbo(5, hw_indirect_buf_);
      cull_post_ps_.bind_ssbo(6, disoccluded_buf_);
      cull_post_ps_.bind_ssbo(7, cluster_raster_mode_buf_);
      cull_post_ps_.bind_ssbo(8, sw_dispatch_post_buf_);
      cull_post_ps_.bind_ssbo(9, mat_map_buf_);
      cull_post_ps_.bind_texture(0, &inst_.hiz_buffer.front.ref_tx_);
      cull_post_ps_.dispatch(int3(std::max(1, post_groups), 1, 1));
      cull_post_ps_.barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_COMMAND);
      inst_.manager->submit(cull_post_ps_, view);

      raster_sw_post_ps_.init();
      raster_sw_post_ps_.shader_set(raster_sw_sh_);
      raster_sw_post_ps_.bind_ubo(0, uniforms_post_);
      raster_sw_post_ps_.bind_ssbo(0, pool.clusters_buf());
      raster_sw_post_ps_.bind_ssbo(1, pool.data_buf());
      raster_sw_post_ps_.bind_ssbo(2, instances_buf_);
      raster_sw_post_ps_.bind_ssbo(3, vis_clusters_buf_);
      raster_sw_post_ps_.bind_ssbo(4, sw_queue_buf_);
      raster_sw_post_ps_.bind_ssbo(5, vis_buf_);
      raster_sw_post_ps_.bind_ssbo(6, overdraw_buf_);
      raster_sw_post_ps_.bind_ssbo(7, mat_map_buf_);
      raster_sw_post_ps_.dispatch(sw_dispatch_post_buf_);
      raster_sw_post_ps_.barrier(GPU_BARRIER_SHADER_STORAGE);
      inst_.manager->submit(raster_sw_post_ps_, view);

      hw_post_args_.indirect_buf = hw_indirect_buf_;
      hw_post_args_.count_buf = counters;
      hw_post_args_.count_offset = 5u * sizeof(uint32_t);
      hw_post_args_.max_draw_count = VG_MAX_HW_CLUSTERS;
      hw_post_args_.stride = sizeof(VGDrawIndirectCmd);
      hw_post_args_.indirect_offset = 0;

      raster_hw_post_ps_.init();
      raster_hw_post_ps_.state_set(DRW_STATE_DEPTH_GREATER | DRW_STATE_CLIP_CONTROL_UNIT_RANGE);
      raster_hw_post_ps_.framebuffer_set(&hw_fb_);
      raster_hw_post_ps_.shader_set(raster_hw_sh_);
      raster_hw_post_ps_.bind_ubo(0, uniforms_post_);
      raster_hw_post_ps_.bind_ssbo(0, pool.clusters_buf());
      raster_hw_post_ps_.bind_ssbo(1, pool.data_buf());
      raster_hw_post_ps_.bind_ssbo(2, instances_buf_);
      raster_hw_post_ps_.bind_ssbo(3, vis_clusters_buf_);
      raster_hw_post_ps_.bind_ssbo(4, vis_buf_);
      raster_hw_post_ps_.bind_ssbo(5, overdraw_buf_);
      raster_hw_post_ps_.bind_ssbo(6, mat_map_buf_);
      raster_hw_post_ps_.draw_procedural_indirect_count(GPU_PRIM_TRIS, hw_post_args_);
      raster_hw_post_ps_.barrier(GPU_BARRIER_SHADER_STORAGE);
      inst_.manager->submit(raster_hw_post_ps_, view);

      prepass_write_post_ps_.init();
      prepass_write_post_ps_.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_WRITE_DEPTH |
                                       DRW_STATE_DEPTH_GREATER | DRW_STATE_WRITE_STENCIL |
                                       DRW_STATE_STENCIL_ALWAYS);
      prepass_write_post_ps_.state_stencil(0x0u, 0x0u, 0xFFu);
      prepass_write_post_ps_.framebuffer_set(&prepass_fb);
      prepass_write_post_ps_.shader_set(prepass_write_sh_);
      prepass_write_post_ps_.bind_ubo(0, uniforms_post_);
      prepass_write_post_ps_.bind_ssbo(0, pool.clusters_buf());
      prepass_write_post_ps_.bind_ssbo(1, pool.data_buf());
      prepass_write_post_ps_.bind_ssbo(2, instances_buf_);
      prepass_write_post_ps_.bind_ssbo(3, vis_clusters_buf_);
      prepass_write_post_ps_.bind_ssbo(4, vis_buf_);
      prepass_write_post_ps_.draw_procedural(GPU_PRIM_TRIS, 1, 3);
      prepass_write_post_ps_.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
      inst_.manager->submit(prepass_write_post_ps_, view);
      inst_.tdr_split_point();
    }
  }

  GPU_debug_group_end();
}

void VirtualGeometryModule::render_gbuffer(View &view, Framebuffer &gbuffer_fb)
{
  if (!has_instances()) {
    return;
  }
  ensure_shaders();
  draw::vg::VGPagedPool &pool = draw::vg::vg_paged_pool_get();
  gpu::StorageBuf *counters = active_counters_buf();
  if (!vis_buf_ || !counters || !pool.clusters_buf() || !pool.data_buf() || !mat_map_buf_) {
    return;
  }

  GPU_debug_group_begin("VG.GBuffer");

  /* 1. Native GPUMaterial 16x16 tiled deferred shading (100% Blender Shader Editor parity)
   * + per-pixel LOD shadow error map for self-shadow-free VSM on simplified clusters. */
  if (mat_bin_sh_ && mat_compact_sh_) {
    const int tiles_x = (extent_.x + 15) / 16;
    const int tiles_y = (extent_.y + 15) / 16;

    mat_bin_ps_.init();
    mat_bin_ps_.shader_set(mat_bin_sh_);
    mat_bin_ps_.bind_ubo(0, uniforms_);
    mat_bin_ps_.bind_ssbo(0, pool.clusters_buf());
    mat_bin_ps_.bind_ssbo(1, instances_buf_);
    mat_bin_ps_.bind_ssbo(2, vis_clusters_buf_);
    mat_bin_ps_.bind_ssbo(3, vis_buf_);
    mat_bin_ps_.bind_ssbo(4, mat_map_buf_);
    mat_bin_ps_.bind_ssbo(5, counters);
    mat_bin_ps_.bind_ssbo(6, mat_tile_head_buf_);
    mat_bin_ps_.bind_ssbo(7, mat_tile_nodes_buf_);
    mat_bin_ps_.bind_ssbo(8, mat_draw_indirect_buf_);
    mat_bin_ps_.bind_texture(0, &inst_.hiz_buffer.front.ref_tx_);
    mat_bin_ps_.bind_image(0, &vg_lod_err_tx_);
    mat_bin_ps_.dispatch(int3(std::max(1, tiles_x), std::max(1, tiles_y), 1));
    mat_bin_ps_.barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_TEXTURE_FETCH);
    inst_.manager->submit(mat_bin_ps_, view);

    if (!cpu_mat_bins_.is_empty()) {
      mat_compact_ps_.init();
      mat_compact_ps_.shader_set(mat_compact_sh_);
      mat_compact_ps_.bind_ssbo(0, counters);
      mat_compact_ps_.bind_ssbo(1, mat_tile_head_buf_);
      mat_compact_ps_.bind_ssbo(2, mat_tile_nodes_buf_);
      mat_compact_ps_.bind_ssbo(3, mat_tiles_flat_buf_);
      mat_compact_ps_.bind_ssbo(4, mat_draw_indirect_buf_);
      mat_compact_ps_.bind_ssbo(5, mat_draw_count_buf_);
      mat_compact_ps_.dispatch(int3((int(VG_MAX_MAT_BINS) + 63) / 64, 1, 1));
      mat_compact_ps_.barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_COMMAND);
      inst_.manager->submit(mat_compact_ps_, view);

      mat_draw_args_.resize(cpu_mat_bins_.size());
      mat_native_ps_.init();
      mat_native_ps_.framebuffer_set(&gbuffer_fb);
      inst_.gbuffer.bind_optional_layers(mat_native_ps_);
      mat_native_ps_.bind_image(RBUFS_COLOR_SLOT, &inst_.render_buffers.rp_color_tx);
      mat_native_ps_.bind_image(RBUFS_VALUE_SLOT, &inst_.render_buffers.rp_value_tx);
      mat_native_ps_.bind_image(RBUFS_CRYPTOMATTE_SLOT, &inst_.render_buffers.cryptomatte_tx);
      mat_native_ps_.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
      mat_native_ps_.bind_resources(inst_.uniform_data);
      mat_native_ps_.bind_resources(inst_.sampling);
      mat_native_ps_.bind_resources(inst_.hiz_buffer.front);
      mat_native_ps_.bind_resources(inst_.cryptomatte);
      mat_native_ps_.bind_ubo(VG_UNIFORM_BUF_SLOT, uniforms_);
      mat_native_ps_.bind_ssbo(VG_CLUSTERS_BUF_SLOT, pool.clusters_buf());
      mat_native_ps_.bind_ssbo(VG_DATA_BUF_SLOT, pool.data_buf());
      mat_native_ps_.bind_ssbo(VG_INSTANCES_BUF_SLOT, instances_buf_);
      mat_native_ps_.bind_ssbo(VG_VIS_CLUSTERS_BUF_SLOT, vis_clusters_buf_);
      mat_native_ps_.bind_ssbo(VG_VIS_BUF_SLOT, vis_buf_);
      mat_native_ps_.bind_ssbo(VG_MAT_MAP_BUF_SLOT, mat_map_buf_);
      mat_native_ps_.bind_ssbo(VG_MAT_TILES_BUF_SLOT, mat_tiles_flat_buf_);

      for (int64_t bi = 0; bi < cpu_mat_bins_.size(); bi++) {
        const VGMatBin &bin = cpu_mat_bins_[bi];
        if (!bin.ready || bin.gpumat == nullptr) {
          continue;
        }
        command::DrawIndirectCountArgs &args = mat_draw_args_[bi];
        args.indirect_buf = mat_draw_indirect_buf_;
        args.count_buf = mat_draw_count_buf_;
        args.count_offset = bin.mat_id * sizeof(uint32_t);
        args.max_draw_count = 1u;
        args.stride = sizeof(VGDrawIndirectCmd);
        args.indirect_offset = bin.mat_id * sizeof(VGDrawIndirectCmd);

        PassSimple::Sub &sub = mat_native_ps_.sub("VG.NativeMat");
        sub.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_WRITE_STENCIL | DRW_STATE_STENCIL_ALWAYS |
                      DRW_STATE_CLIP_CONTROL_UNIT_RANGE);
        uint8_t stencil_bits = 0u;
        if (bin.bl_mat && (bin.bl_mat->blend_flag & MA_BL_THICKNESS_FROM_SHADOW)) {
          /* Matches DeferredLayerBase::StencilBits::THICKNESS_FROM_SHADOW (1u << 3u). */
          stencil_bits |= uint8_t(1u << 3u);
        }
        sub.state_stencil(0xFFu, stencil_bits, 0xFFu);
        sub.material_set(*inst_.manager, bin.gpumat, false, inst_.anisotropic_filtering);
        sub.push_constant("vg_target_mat_id", int(bin.mat_id));
        sub.draw_procedural_indirect_count(GPU_PRIM_TRIS, args);
      }
      mat_native_ps_.barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_SHADER_IMAGE_ACCESS |
                             GPU_BARRIER_TEXTURE_FETCH);
      inst_.manager->submit(mat_native_ps_, view);
    }
  }

  /* 2. Temporary Bindless Fallback ONLY for materials whose native VG shader is still compiling. */
  if (has_fallback_mats_ && gbuffer_write_sh_ && materials_buf_) {
    gbuffer_write_ps_.init();
    gbuffer_write_ps_.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_DEPTH_EQUAL);
    gbuffer_write_ps_.framebuffer_set(&gbuffer_fb);
    gbuffer_write_ps_.shader_set(gbuffer_write_sh_);
    gbuffer_write_ps_.bind_ubo(0, uniforms_);
    gbuffer_write_ps_.bind_ssbo(0, pool.clusters_buf());
    gbuffer_write_ps_.bind_ssbo(1, pool.data_buf());
    gbuffer_write_ps_.bind_ssbo(2, instances_buf_);
    gbuffer_write_ps_.bind_ssbo(3, vis_clusters_buf_);
    gbuffer_write_ps_.bind_ssbo(4, vis_buf_);
    gbuffer_write_ps_.bind_ssbo(5, materials_buf_);
    gbuffer_write_ps_.bind_ssbo(6, mat_map_buf_);
    gbuffer_write_ps_.draw_procedural(GPU_PRIM_TRIS, 1, 3);
    gbuffer_write_ps_.barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_SHADER_IMAGE_ACCESS |
                              GPU_BARRIER_TEXTURE_FETCH);
    inst_.manager->submit(gbuffer_write_ps_, view);
  }

  /* 3. Capture complete current-frame HiZ pyramid (non-VG + VG) for next frame's Phase 0 HZB. */
  if (use_hzb_occlusion_ && inst_.render_buffers.depth_tx.is_valid() && extent_.x > 0 &&
      extent_.y > 0)
  {
    const int2 hiz_extent = math::ceil_to_multiple(extent_, int2(1u << (HIZ_MIP_COUNT - 1)));
    const int2 dispatch_size = math::divide_ceil(hiz_extent, int2(HIZ_GROUP_SIZE) * 2);
    prev_hiz_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_32,
                           hiz_extent,
                           GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE,
                           nullptr,
                           HIZ_MIP_COUNT);
    prev_hiz_tx_.ensure_mip_views();
    GPU_texture_mipmap_mode(prev_hiz_tx_, true, false);
    for (int i = 0; i < HIZ_MIP_COUNT; i++) {
      prev_hiz_mips_[i] = prev_hiz_tx_.mip_view(i);
    }
    prev_hiz_src_depth_ = inst_.render_buffers.depth_tx;
    prev_hiz_counter_.clear_to_zero();

    gpu::Shader *hiz_sh = inst_.shaders.static_shader_get(HIZ_UPDATE);
    prev_hiz_update_ps_.init();
    prev_hiz_update_ps_.specialize_constant(hiz_sh, "update_mip_0", true);
    prev_hiz_update_ps_.shader_set(hiz_sh);
    prev_hiz_update_ps_.bind_ssbo("finished_tile_counter", prev_hiz_counter_);
    prev_hiz_update_ps_.bind_texture("depth_tx", &prev_hiz_src_depth_);
    prev_hiz_update_ps_.bind_image("out_mip_0", &prev_hiz_mips_[0]);
    prev_hiz_update_ps_.bind_image("out_mip_1", &prev_hiz_mips_[1]);
    prev_hiz_update_ps_.bind_image("out_mip_2", &prev_hiz_mips_[2]);
    prev_hiz_update_ps_.bind_image("out_mip_3", &prev_hiz_mips_[3]);
    prev_hiz_update_ps_.bind_image("out_mip_4", &prev_hiz_mips_[4]);
    prev_hiz_update_ps_.bind_image("out_mip_5", &prev_hiz_mips_[5]);
    prev_hiz_update_ps_.bind_image("out_mip_6", &prev_hiz_mips_[6]);
    prev_hiz_update_ps_.dispatch(int3(dispatch_size, 1));
    prev_hiz_update_ps_.barrier(GPU_BARRIER_TEXTURE_FETCH);
    inst_.manager->submit(prev_hiz_update_ps_);

    prev_hiz_render_extent_ = extent_;
    prev_hiz_uv_scale_ = float2(extent_) / float2(hiz_extent);
    prev_hiz_valid_ = true;
  }
  else {
    prev_hiz_valid_ = false;
  }

  /* 4. Zero-stall async GPU readback of visible VG cluster/triangle counters when the
   * 3D Viewport Statistics overlay is active. */
  if (want_viewport_stats_readback() && counters != nullptr) {
    GPU_storagebuf_sync_to_host(counters);
    counters_ring_pending_[counters_ring_idx_] = true;
    if (!stats_has_gpu_readback_) {
      /* Prime frame 0 immediately so even 1-SPP viewports display live VG stats on first draw. */
      consume_counters_slot(counters_ring_idx_);
      publish_viewport_stats();
    }
    counters_ring_idx_ = (counters_ring_idx_ + 1) % kCountersRingLen;
  }

  GPU_debug_group_end();
}

void VirtualGeometryModule::render_debug(View &view, int2 extent, gpu::Texture *combined_tx)
{
  if (!has_instances() || debug_mode_ == VG_DEBUG_OFF || combined_tx == nullptr) {
    return;
  }
  ensure_shaders();
  draw::vg::VGPagedPool &pool = draw::vg::vg_paged_pool_get();
  if (!debug_sh_ || !vis_buf_ || !pool.clusters_buf() || !pool.data_buf() || !vis_clusters_buf_ ||
      !overdraw_buf_ || !cluster_raster_mode_buf_ || !instances_buf_ || !mat_map_buf_)
  {
    return;
  }
  debug_ps_.init();
  debug_ps_.shader_set(debug_sh_);
  debug_ps_.bind_ubo(0, uniforms_);
  debug_ps_.bind_ssbo(0, pool.clusters_buf());
  debug_ps_.bind_ssbo(1, vis_clusters_buf_);
  debug_ps_.bind_ssbo(2, vis_buf_);
  debug_ps_.bind_ssbo(3, overdraw_buf_);
  debug_ps_.bind_ssbo(4, cluster_raster_mode_buf_);
  debug_ps_.bind_ssbo(5, instances_buf_);
  debug_ps_.bind_ssbo(6, mat_map_buf_);
  debug_ps_.bind_ssbo(7, pool.data_buf());
  debug_ps_.bind_texture(0, &inst_.hiz_buffer.front.ref_tx_);
  debug_ps_.bind_image(0, combined_tx);
  debug_ps_.dispatch(int3((extent.x + 7) / 8, (extent.y + 7) / 8, 1));
  debug_ps_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS);
  inst_.manager->submit(debug_ps_, view);
}

}  // namespace blender::eevee
