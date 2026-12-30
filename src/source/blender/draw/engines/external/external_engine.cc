/* SPDX-FileCopyrightText: 2017 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup draw_engine
 *
 * Base engine for external render engines.
 * We use it for depth and non-mesh objects.
 */

#include "BKE_material.hh"
#include "BKE_node_runtime.hh"
#include "BKE_paint.hh"
#include "DEG_depsgraph_query.hh"
#include "DRW_engine.hh"
#include "DRW_render.hh"

#include "BLI_map.hh"
#include "BLI_string.hh"

#include "BLT_translation.hh"

#include "DNA_material_types.h"
#include "DNA_node_types.h"
#include "DNA_particle_types.h"
#include "DNA_screen_types.h"
#include "DNA_view3d_types.h"

#include "ED_image.hh"
#include "ED_render.hh"
#include "ED_screen.hh"
#include "ED_view3d.hh"

#include "GPU_debug.hh"
#include "GPU_material.hh"
#include "GPU_matrix.hh"
#include "GPU_state.hh"

#include "RE_engine.h"
#include "RE_pipeline.h"

#include "../eevee/eevee_defines.hh"
#include "../eevee/eevee_sampling_shared.hh"
#include "../eevee/eevee_shader.hh"
#include "../eevee/eevee_uniform_shared.hh"

#include "draw_cache.hh"
#include "draw_cache_impl.hh"
#include "draw_command.hh"
#include "draw_common.hh"
#include "draw_pass.hh"
#include "draw_sculpt.hh"
#include "draw_view.hh"
#include "draw_view_data.hh"
#include "du_core_fx/du_core_host.hh"

#include "external_engine.h" /* own include */

namespace blender {

/* Shaders */

namespace draw::external {

/**
 * A depth pass that write surface depth when it is needed.
 * Used only when grease pencil needs correct depth in the viewport.
 * Should ultimately be replaced by render engine depth output.
 */
class Prepass {
 private:
  PassMain ps_ = {"prepass"};
  PassMain::Sub *mesh_ps_ = nullptr;
  PassMain::Sub *curves_ps_ = nullptr;
  PassMain::Sub *pointcloud_ps_ = nullptr;
  PassMain::Sub *gsplat_ps_ = nullptr;

  /* Reuse overlay shaders. */
  gpu::StaticShader depth_mesh = {"overlay_depth_mesh"};
  gpu::StaticShader depth_curves = {"overlay_depth_curves"};
  gpu::StaticShader depth_pointcloud = {"overlay_depth_pointcloud"};
  gpu::StaticShader depth_gsplat = {"overlay_depth_gsplat"};

  draw::UniformBuffer<float4> dummy_buf;

 public:
  void begin_sync()
  {
    dummy_buf.push_update();

    ps_.init();
    ps_.state_set(DRW_STATE_WRITE_DEPTH | DRW_STATE_DEPTH_LESS_EQUAL);
    /* Dummy binds. They are unused in the variant we use.
     * Just avoid validation layers complaining. */
    ps_.bind_ubo(OVERLAY_GLOBALS_SLOT, &dummy_buf);
    ps_.bind_ubo(DRW_CLIPPING_UBO_SLOT, &dummy_buf);
    {
      auto &sub = ps_.sub("Mesh");
      sub.shader_set(depth_mesh.get());
      mesh_ps_ = &sub;
    }
    {
      auto &sub = ps_.sub("Curves");
      sub.shader_set(depth_curves.get());
      curves_ps_ = &sub;
    }
    {
      auto &sub = ps_.sub("PointCloud");
      sub.shader_set(depth_pointcloud.get());
      pointcloud_ps_ = &sub;
    }
    {
      auto &sub = ps_.sub("GSplat");
      sub.shader_set(depth_gsplat.get());
      gsplat_ps_ = &sub;
    }
  }

  void particle_sync(Manager &manager, const ObjectRef &ob_ref)
  {
    Object *ob = ob_ref.object;

    ResourceHandleRange handle = {};

    for (ParticleSystem &psys : ob->particlesystem) {
      if (!DRW_object_is_visible_psys_in_active_context(ob, &psys)) {
        continue;
      }

      const ParticleSettings *part = psys.part;
      const int draw_as = (part->draw_as == PART_DRAW_REND) ? part->ren_as : part->draw_as;
      if (draw_as == PART_DRAW_PATH && part->draw_as == PART_DRAW_REND) {
        /* Case where the render engine should have rendered it, but we need to draw it for
         * selection purpose. */
        if (!handle.is_valid()) {
          handle = manager.resource_handle_for_psys(ob_ref, ob_ref.particles_matrix());
        }

        gpu::Batch *geom = DRW_cache_particles_get_hair(ob, &psys, nullptr);
        mesh_ps_->draw(geom, handle);
        break;
      }
    }
  }

  void sculpt_sync(Manager &manager, const ObjectRef &ob_ref)
  {
    ResourceHandleRange handle = manager.unique_handle_for_sculpt(ob_ref);

    for (SculptBatch &batch : sculpt_batches_get(ob_ref.object, SCULPT_BATCH_DEFAULT)) {
      mesh_ps_->draw(batch.batch, handle);
    }
  }

  void object_sync(Manager &manager, const ObjectRef &ob_ref, const DRWContext &draw_ctx)
  {
    bool is_solid = ob_ref.object->dt >= OB_SOLID ||
                    !(ob_ref.object->visibility_flag & OB_HIDE_CAMERA);

    if (!is_solid) {
      return;
    }

    particle_sync(manager, ob_ref);

    const bool use_sculpt_pbvh = BKE_sculptsession_use_pbvh_draw(ob_ref.object, draw_ctx.rv3d);

    if (use_sculpt_pbvh) {
      sculpt_sync(manager, ob_ref);
      return;
    }

    gpu::Batch *geom_single = nullptr;
    Span<gpu::Batch *> geom_list(&geom_single, 1);

    ResourceHandleRange res_handle = manager.unique_handle(ob_ref);

    PassMain::Sub *pass = nullptr;
    switch (ob_ref.object->type) {
      case OB_MESH:
        geom_single = DRW_cache_mesh_surface_get(ob_ref.object);
        pass = mesh_ps_;
        break;
      case OB_POINTCLOUD:
        pass = pointcloud_is_gsplat(ob_ref.object) ? gsplat_ps_ : pointcloud_ps_;
        geom_single = pointcloud_sub_pass_setup(*pass, ob_ref, res_handle);
        break;
      case OB_CURVES: {
        const char *error = nullptr;
        /* We choose to ignore the error here as the external engine can display them properly.
         * The overlays can still be broken but it should be detected in solid mode. */
        geom_single = curves_sub_pass_setup(*curves_ps_, draw_ctx.scene, ob_ref.object, error);
        pass = curves_ps_;
        break;
      }
      default:
        break;
    }

    if (pass == nullptr) {
      return;
    }

    for (int material_id : geom_list.index_range()) {
      pass->draw(geom_list[material_id], res_handle);
    }
  }

  void submit(Manager &manager, View &view)
  {
    manager.submit(ps_, view);
  }
};

static bool aux_material_has_true_displacement(const blender::Material *mat)
{
  if (mat == nullptr || mat->nodetree == nullptr ||
      mat->displacement_method == MA_DISPLACEMENT_BUMP)
  {
    return false;
  }
  mat->nodetree->ensure_topology_cache();
  for (const bNode *node : mat->nodetree->all_nodes()) {
    if (!node->is_type("ShaderNodeOutputMaterial"_ustr)) {
      continue;
    }
    if ((node->flag & NODE_DO_OUTPUT) == 0) {
      continue;
    }
    if (const bNodeSocket *disp_sock = bke::node_find_socket(
            *const_cast<bNode *>(node), SOCK_IN, "Displacement"_ustr))
    {
      if (disp_sock->link != nullptr) {
        return true;
      }
    }
  }
  return false;
}

class AuxPrepass {
 private:
  PassMain ps_ = {"cycles_aux_prepass"};
  PassMain::Sub *mesh_ps_ = nullptr;
  Map<GPUMaterial *, PassMain::Sub *> disp_subs_;
  gpu::StaticShader aux_mesh_sh = {"draw_external_aux_prepass"};
  draw::UniformBuffer<eevee::UniformData> dummy_uniform_;
  draw::UniformBuffer<eevee::PipelineInfoData> dummy_pipeline_;
  draw::UniformBuffer<eevee::RayTraceData> dummy_raytrace_;
  draw::StorageBuffer<eevee::SamplingData> dummy_sampling_;
  draw::StorageArrayBuffer<float4, 32> dummy_decal_ssbo_;
  draw::Texture dummy_util_tx_ = {"cycles_aux_dummy_util_tx"};
  Framebuffer fb_ = {"cycles_aux_fb"};
  draw::Texture depth_tx_ = {"cycles_aux_depth_tx"};
  draw::Texture normal_tx_ = {"cycles_aux_normal_tx"};
  draw::Texture id_tx_ = {"cycles_aux_id_tx"};
  int2 cached_extent_ = int2(0);
  float4x4 cached_viewmat_ = float4x4::identity();
  float4x4 cached_winmat_ = float4x4::identity();
  uint64_t cached_deg_update_ = 0;
  uint64_t cached_mat_compile_ts_ = 0;
  float cached_frame_ = -1.0f;
  bool cache_valid_ = false;
  bool has_pending_disp_compile_ = false;
  bool has_animated_disp_ = false;
  bool dummies_initialized_ = false;
  bool sync_skipped_ = false;

  static float current_scene_frame(const DRWContext &draw_ctx)
  {
    return draw_ctx.scene ? (float(draw_ctx.scene->r.cfra) + draw_ctx.scene->r.subframe) : 1.0f;
  }

  bool is_cache_valid_for(const DRWContext &draw_ctx, const View &view, int2 &r_extent) const
  {
    DefaultTextureList *txl = draw_ctx.viewport_texture_list_get();
    if (!txl || !txl->color) {
      return false;
    }
    r_extent = int2(GPU_texture_width(txl->color), GPU_texture_height(txl->color));
    if (r_extent.x < 1 || r_extent.y < 1) {
      return false;
    }
    if (!cache_valid_ || has_pending_disp_compile_ ||
        static_cast<gpu::Texture *>(depth_tx_) == nullptr ||
        static_cast<gpu::Texture *>(normal_tx_) == nullptr ||
        static_cast<gpu::Texture *>(id_tx_) == nullptr)
    {
      return false;
    }
    const float cur_frame = current_scene_frame(draw_ctx);
    if (has_animated_disp_ && cur_frame != cached_frame_) {
      return false;
    }
    const uint64_t cur_deg_update = draw_ctx.depsgraph ?
                                        DEG_get_update_count(draw_ctx.depsgraph) :
                                        0ULL;
    const uint64_t cur_mat_compile_ts = GPU_pass_global_compilation_count();
    const float4x4 viewmat = view.viewmat();
    const float4x4 winmat = view.winmat();
    return cached_extent_ == r_extent && cached_deg_update_ == cur_deg_update &&
           cached_mat_compile_ts_ == cur_mat_compile_ts &&
           std::memcmp(cached_viewmat_.ptr(), viewmat.ptr(), sizeof(float4x4)) == 0 &&
           std::memcmp(cached_winmat_.ptr(), winmat.ptr(), sizeof(float4x4)) == 0;
  }

 public:
  void invalidate_cache()
  {
    cache_valid_ = false;
    sync_skipped_ = false;
  }

  void begin_sync(const DRWContext &draw_ctx)
  {
    int2 extent = int2(0);
    if (is_cache_valid_for(draw_ctx, View::default_get(), extent)) {
      sync_skipped_ = true;
      return;
    }

    sync_skipped_ = false;
    disp_subs_.clear();
    has_pending_disp_compile_ = false;
    has_animated_disp_ = false;

    if (!dummies_initialized_) {
      std::memset(dummy_uniform_.data(), 0, sizeof(eevee::UniformData));
      std::memset(dummy_pipeline_.data(), 0, sizeof(eevee::PipelineInfoData));
      std::memset(dummy_raytrace_.data(), 0, sizeof(eevee::RayTraceData));
      std::memset(dummy_sampling_.data(), 0, sizeof(eevee::SamplingData));
      dummy_uniform_.push_update();
      dummy_pipeline_.ray_type = eevee::RAY_TYPE_CAMERA;
      dummy_pipeline_.decal_cutout_head = -1;
      dummy_pipeline_.push_update();
      dummy_raytrace_.push_update();
      dummy_sampling_.push_update();
      dummy_decal_ssbo_.resize(32);
      std::memset(dummy_decal_ssbo_.data(), 0, dummy_decal_ssbo_.size() * sizeof(float4));
      dummy_decal_ssbo_.push_update();
      dummy_util_tx_.ensure_2d_array(
          gpu::TextureFormat::UNORM_8_8_8_8, int2(1), 1, GPU_TEXTURE_USAGE_SHADER_READ);
      dummies_initialized_ = true;
    }

    ps_.init();
    ps_.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_WRITE_DEPTH | DRW_STATE_DEPTH_GREATER_EQUAL);
    ps_.bind_ubo(UNIFORM_BUF_SLOT, &dummy_uniform_);
    ps_.bind_ubo(PIPELINE_BUF_SLOT, &dummy_pipeline_);
    ps_.bind_ubo(RAYTRACE_BUF_SLOT, &dummy_raytrace_);
    ps_.bind_ssbo(SAMPLING_BUF_SLOT, &dummy_sampling_);
    ps_.bind_ssbo(DECAL_BUF_SLOT, &dummy_decal_ssbo_);
    ps_.bind_texture(RBUFS_UTILITY_TEX_SLOT, &dummy_util_tx_);
    auto &sub = ps_.sub("Mesh");
    sub.shader_set(aux_mesh_sh.get());
    mesh_ps_ = &sub;
  }

  void object_sync(Manager &manager, const ObjectRef &ob_ref, const DRWContext &draw_ctx)
  {
    if (sync_skipped_) {
      return;
    }
    if (ob_ref.object->type != OB_MESH) {
      return;
    }
    const bool is_visible = (ob_ref.object->visibility_flag & OB_HIDE_CAMERA) == 0 &&
                            ob_ref.object->dt >= OB_SOLID;
    if (!is_visible) {
      return;
    }
    if (BKE_sculptsession_use_pbvh_draw(ob_ref.object, draw_ctx.rv3d)) {
      ResourceHandleRange handle = manager.unique_handle_for_sculpt(ob_ref);
      for (SculptBatch &batch : sculpt_batches_get(ob_ref.object, SCULPT_BATCH_DEFAULT)) {
        mesh_ps_->draw(batch.batch, handle);
      }
      return;
    }

    Object *ob = ob_ref.object;
    const int materials_len = BKE_object_material_used_with_fallback_eval(*ob);
    bool any_disp = false;
    for (int i = 0; i < materials_len; i++) {
      blender::Material *bl_mat = BKE_object_material_get_eval(ob, i + 1);
      if (aux_material_has_true_displacement(bl_mat)) {
        any_disp = true;
        break;
      }
    }

    if (!any_disp) {
      gpu::Batch *geom = DRW_cache_mesh_surface_get(ob);
      if (geom) {
        ResourceHandleRange res_handle = manager.unique_handle(ob_ref);
        mesh_ps_->draw(geom, res_handle);
      }
      return;
    }

    eevee::ShaderModule *sh_mod = eevee::ShaderModule::module_get();
    Vector<const GPUMaterial *> slot_gpumats(materials_len, nullptr);
    Vector<GPUMaterial *> slot_ready(materials_len, nullptr);
    bool any_ready = false;

    for (int i = 0; i < materials_len; i++) {
      blender::Material *bl_mat = BKE_object_material_get_eval(ob, i + 1);
      if (!aux_material_has_true_displacement(bl_mat) || sh_mod == nullptr) {
        continue;
      }
      GPUMaterial *gm = sh_mod->material_shader_get(bl_mat,
                                                    bl_mat->nodetree,
                                                    eevee::MAT_PIPE_EXTERNAL_AUX,
                                                    eevee::MAT_GEOM_MESH,
                                                    true,
                                                    nullptr);
      if (gm == nullptr) {
        continue;
      }
      const GPUMaterialStatus status = GPU_material_status(gm);
      if (status == GPU_MAT_SUCCESS) {
        manager.register_layer_attributes(gm);
        slot_gpumats[i] = gm;
        slot_ready[i] = gm;
        any_ready = true;
        if (GPU_material_flag_get(gm, GPU_MATFLAG_SCENE_TIME)) {
          has_animated_disp_ = true;
        }
      }
      else if (status == GPU_MAT_QUEUED) {
        has_pending_disp_compile_ = true;
      }
    }

    if (!any_ready) {
      gpu::Batch *geom = DRW_cache_mesh_surface_get(ob);
      if (geom) {
        ResourceHandleRange res_handle = manager.unique_handle(ob_ref);
        mesh_ps_->draw(geom, res_handle);
      }
      return;
    }

    Span<gpu::Batch *> batches = DRW_cache_mesh_surface_shaded_get(ob, slot_gpumats);
    ResourceHandleRange res_handle = manager.unique_handle(ob_ref);
    for (int i : batches.index_range()) {
      gpu::Batch *batch = batches[i];
      if (batch == nullptr) {
        continue;
      }
      GPUMaterial *gm = (i < slot_ready.size()) ? slot_ready[i] : nullptr;
      if (gm != nullptr) {
        PassMain::Sub *disp_sub = disp_subs_.lookup_or_add_cb(gm, [&]() {
          auto &sub = ps_.sub(GPU_material_get_name(gm));
          sub.material_set(manager, gm, false);
          return &sub;
        });
        disp_sub->draw(batch, res_handle);
      }
      else {
        mesh_ps_->draw(batch, res_handle);
      }
    }
  }

  void render_and_apply(Manager &manager, View &view, const DRWContext &draw_ctx)
  {
    DefaultTextureList *txl = draw_ctx.viewport_texture_list_get();
    if (!txl || !txl->color) {
      return;
    }
    const int2 extent = int2(GPU_texture_width(txl->color), GPU_texture_height(txl->color));
    if (extent.x < 1 || extent.y < 1) {
      return;
    }
    const float4x4 winmat = view.winmat();
    const float4x4 wininv = view.wininv();
    const float4x4 viewmat = view.viewmat();
    const float4x4 viewinv = view.viewinv();
    const uint64_t cur_deg_update = draw_ctx.depsgraph ?
                                        DEG_get_update_count(draw_ctx.depsgraph) :
                                        0ULL;
    const uint64_t cur_mat_compile_ts = GPU_pass_global_compilation_count();
    const float cur_frame = current_scene_frame(draw_ctx);

    const bool resized = depth_tx_.ensure_2d(
                             gpu::TextureFormat::SFLOAT_32_DEPTH,
                             extent,
                             GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_ATTACHMENT) |
                         normal_tx_.ensure_2d(
                             gpu::TextureFormat::UNORM_10_10_10_2,
                             extent,
                             GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_ATTACHMENT) |
                         id_tx_.ensure_2d(
                             gpu::TextureFormat::UINT_16,
                             extent,
                             GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_ATTACHMENT);

    int2 check_extent = int2(0);
    const bool cache_hit = !resized && is_cache_valid_for(draw_ctx, view, check_extent);

    if (!cache_hit) {
      if (sync_skipped_) {
        cache_valid_ = false;
      }
      else {
        if (draw_ctx.scene) {
          const double fps = (draw_ctx.scene->r.frs_sec_base > 0.0f &&
                              draw_ctx.scene->r.frs_sec > 0) ?
                                 (double(draw_ctx.scene->r.frs_sec) /
                                  double(draw_ctx.scene->r.frs_sec_base)) :
                                 24.0;
          dummy_uniform_.scene.frame = cur_frame;
          dummy_uniform_.scene.time = float(double(cur_frame) / fps);
        }
        dummy_uniform_.camera.viewmat = viewmat;
        dummy_uniform_.camera.viewinv = viewinv;
        dummy_uniform_.camera.winmat = winmat;
        dummy_uniform_.camera.wininv = wininv;
        dummy_uniform_.camera.shading_viewmat = viewmat;
        dummy_uniform_.camera.shading_viewinv = viewinv;
        dummy_uniform_.push_update();

        fb_.ensure(GPU_ATTACHMENT_TEXTURE(depth_tx_),
                   GPU_ATTACHMENT_TEXTURE(normal_tx_),
                   GPU_ATTACHMENT_TEXTURE(id_tx_));
        fb_.bind();
        GPU_framebuffer_clear_depth(fb_, 0.0f);
        const double4 clear_col[2] = {double4(0.0), double4(0.0)};
        GPU_framebuffer_multi_clear(fb_, Span<double4>(clear_col, 2));
        manager.submit(ps_, view);
        GPU_memory_barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_TEXTURE_UPDATE |
                           GPU_BARRIER_SHADER_IMAGE_ACCESS);
        cached_extent_ = extent;
        cached_viewmat_ = viewmat;
        cached_winmat_ = winmat;
        cached_deg_update_ = cur_deg_update;
        cached_mat_compile_ts_ = cur_mat_compile_ts;
        cached_frame_ = cur_frame;
        cache_valid_ = true;
      }
    }

    DuFrameAuxContext aux{};
    std::memcpy(aux.winmat, winmat.ptr(), sizeof(aux.winmat));
    std::memcpy(aux.wininv, wininv.ptr(), sizeof(aux.wininv));
    std::memcpy(aux.viewmat, viewmat.ptr(), sizeof(aux.viewmat));
    std::memcpy(aux.viewinv, viewinv.ptr(), sizeof(aux.viewinv));
    const float3 cam_pos = viewinv.location();
    aux.camera_pos[0] = cam_pos.x;
    aux.camera_pos[1] = cam_pos.y;
    aux.camera_pos[2] = cam_pos.z;
    aux.camera_pos[3] = (winmat[3][3] == 0.0f) ? 1.0f : 0.0f;
    aux.width = extent.x;
    aux.height = extent.y;
    aux.frame = draw_ctx.scene ? draw_ctx.scene->r.cfra : 1;
    aux.is_cycles = true;
    aux.is_image_render = false;
    aux.is_playback = draw_ctx.is_playback();
    aux.use_evaluated = draw_ctx.is_playback();
    aux.view_key = reinterpret_cast<uint64_t>(draw_ctx.rv3d);
    aux.depth_tx = reinterpret_cast<DuGpuTexture *>(static_cast<gpu::Texture *>(depth_tx_));
    aux.prepass_normal_tx = reinterpret_cast<DuGpuTexture *>(
        static_cast<gpu::Texture *>(normal_tx_));
    aux.prepass_normal_is_signed = false;
    aux.object_id_tx = reinterpret_cast<DuGpuTexture *>(static_cast<gpu::Texture *>(id_tx_));

    const DefaultFramebufferList *dfbl = draw_ctx.viewport_framebuffer_list_get();
    GPU_framebuffer_bind(dfbl->default_fb);

    if (du_core_host::is_ed_decal_albedo_needed(draw_ctx.scene, aux.use_evaluated)) {
      gpu::Texture *da_tx = du_core_host::render_decal_albedo(
          draw_ctx.depsgraph,
          aux.winmat,
          aux.viewmat,
          aux.viewinv,
          static_cast<gpu::Texture *>(depth_tx_),
          static_cast<gpu::Texture *>(normal_tx_),
          false,
          extent.x,
          extent.y);
      aux.decal_albedo_tx = reinterpret_cast<DuGpuTexture *>(da_tx);
    }

    if (du_core_host::is_ed_ao_shadow_needed(draw_ctx.scene, aux.use_evaluated)) {
      gpu::Texture *as_tx = du_core_host::render_cycles_ed_ao_shadow(
          draw_ctx.depsgraph,
          draw_ctx.scene,
          aux.winmat,
          aux.wininv,
          aux.viewmat,
          aux.viewinv,
          static_cast<gpu::Texture *>(depth_tx_),
          static_cast<gpu::Texture *>(normal_tx_),
          false,
          extent.x,
          extent.y);
      aux.ed_ao_shadow_tx = reinterpret_cast<DuGpuTexture *>(as_tx);
    }

    if (du_core_host::has_active_cycles_ve_fog(draw_ctx.scene)) {
      du_core_host::apply_cycles_ve_fog(draw_ctx.depsgraph,
                                        draw_ctx.scene,
                                        txl->color,
                                        static_cast<gpu::Texture *>(depth_tx_),
                                        aux.winmat,
                                        aux.viewmat,
                                        aux.viewinv,
                                        extent.x,
                                        extent.y);
    }

    if (du_core_host::has_active_perf_volumetrics(draw_ctx.scene, draw_ctx.depsgraph)) {
      du_core_host::apply_cycles_perf_volumetrics(draw_ctx.depsgraph,
                                                  draw_ctx.scene,
                                                  txl->color,
                                                  static_cast<gpu::Texture *>(depth_tx_),
                                                  aux.winmat,
                                                  aux.viewmat,
                                                  aux.viewinv,
                                                  extent.x,
                                                  extent.y);
    }

    if (du_core_host::has_active_motion_blur_volumes(draw_ctx.scene, draw_ctx.depsgraph)) {
      du_core_host::apply_static_motion_blur(draw_ctx.depsgraph,
                                             draw_ctx.scene,
                                             txl->color,
                                             static_cast<gpu::Texture *>(depth_tx_),
                                             aux.winmat,
                                             aux.viewmat,
                                             aux.viewinv,
                                             extent.x,
                                             extent.y);
    }

    du_core_host::run_cycles_custom_passes(draw_ctx.scene, txl->color, &aux);
    if (du_core_host::is_pass_debug_enabled(draw_ctx.scene, aux.use_evaluated)) {
      du_core_host::capture_eevee_debug_aov(draw_ctx.scene, &aux, extent.x, extent.y);
    }
    du_core_host::set_active_frame_aux(&aux);
  }
};

class Instance : public DrawEngine {
  const DRWContext *draw_ctx = nullptr;

  Prepass prepass;
  AuxPrepass aux_prepass;
  /* Only do prepass if there is a need for it.
   * This is only needed for GPencil integration. */
  bool do_prepass = false;
  bool do_aux_prepass = false;

  StringRefNull name_get() final
  {
    return "External";
  }

  bool uses_render_border() const final
  {
    return true;
  }

  void init() final
  {
    draw_ctx = DRW_context_get();
    const bool engine_provides_depth =
        draw_ctx->v3d != nullptr &&
        (ED_view3d_engine_type(draw_ctx->scene, draw_ctx->v3d->shading.type)->flag &
         RE_WRITE_VIEWPORT_DEPTH);
    do_prepass = !engine_provides_depth &&
                 DRW_render_check_grease_pencil(draw_ctx->depsgraph, draw_ctx->v3d);
    do_aux_prepass = draw_ctx->v3d != nullptr && draw_ctx->v3d->shading.type == OB_RENDER &&
                     du_core_host::needs_cycles_aux_buffers(draw_ctx->scene,
                                                            draw_ctx->is_playback());
    if (!do_aux_prepass) {
      aux_prepass.invalidate_cache();
    }
  }

  void begin_sync() final
  {
    if (do_prepass) {
      prepass.begin_sync();
    }
    if (do_aux_prepass) {
      aux_prepass.begin_sync(*draw_ctx);
    }
  }

  void object_sync(draw::ObjectRef &ob_ref, draw::Manager &manager) final
  {
    if (do_prepass) {
      prepass.object_sync(manager, ob_ref, *draw_ctx);
    }
    if (do_aux_prepass) {
      aux_prepass.object_sync(manager, ob_ref, *draw_ctx);
    }
  }

  void end_sync() final {}

  void draw_scene_do_v3d(draw::Manager &manager, draw::View &view)
  {
    RegionView3D *rv3d = draw_ctx->rv3d;
    ARegion *region = draw_ctx->region;
    RenderEngineType *engine_type = ED_view3d_engine_type(draw_ctx->scene,
                                                          draw_ctx->v3d->shading.type);

    if (engine_type->flag & RE_WRITE_VIEWPORT_DEPTH) {
      draw::command::StateSet::set(DRW_STATE_WRITE_COLOR | DRW_STATE_WRITE_DEPTH |
                                   DRW_STATE_DEPTH_LESS_EQUAL);
    }
    else {
      draw::command::StateSet::set(DRW_STATE_WRITE_COLOR);
    }

    /* The external engine can use the OpenGL rendering API directly, so make sure the state is
     * already applied.
     * We should only need this before view_draw, but we do it here for compatibility
     * (matching previous Blender versions) */
    GPU_apply_state();

    /* Create render engine. */
    RenderEngine *render_engine = nullptr;
    if (!rv3d->view_render) {
      if (!(engine_type->view_update && engine_type->view_draw)) {
        return;
      }

      rv3d->view_render = RE_NewViewRender(engine_type);
      render_engine = RE_view_engine_get(rv3d->view_render);

      if (ScrArea *area = CTX_wm_area(draw_ctx->evil_C)) {
        ED_area_tag_redraw_regiontype(area, RGN_TYPE_HEADER);
      }

      engine_type->view_update(render_engine, draw_ctx->evil_C, draw_ctx->depsgraph);
    }
    else {
      render_engine = RE_view_engine_get(rv3d->view_render);
    }

    /* Rendered draw. */
    GPU_matrix_push_projection();
    GPU_matrix_push();
    ED_region_pixelspace(region);

    /* Render result draw. */
    engine_type->view_draw(render_engine, draw_ctx->evil_C, draw_ctx->depsgraph);

    GPU_matrix_pop();
    GPU_matrix_pop_projection();

    if (do_prepass) {
      prepass.submit(manager, view);
    }
    if (do_aux_prepass) {
      aux_prepass.render_and_apply(manager, view, *draw_ctx);
    }

    /* Set render info. */
    if (render_engine->text[0] != '\0') {
      STRNCPY(info, render_engine->text);
    }
    else {
      info[0] = '\0';
    }
  }

  /* Configure current matrix stack so that the external engine can use the same drawing code for
   * both viewport and image editor drawing.
   *
   * The engine draws result in the pixel space, and is applying render offset. For image editor we
   * need to switch from normalized space to pixel space, and "un-apply" offset. */
  void external_image_space_matrix_set(const RenderEngine *engine)
  {
    BLI_assert(engine != nullptr);

    SpaceImage *space_image = reinterpret_cast<SpaceImage *>(draw_ctx->space_data);

    /* Apply current view as transformation matrix.
     * This will configure drawing for normalized space with current zoom and pan applied. */

    float4x4 view_matrix = draw::View::default_get().viewmat();
    float4x4 projection_matrix = draw::View::default_get().winmat();

    GPU_matrix_projection_set(projection_matrix.ptr());
    GPU_matrix_set(view_matrix.ptr());

    /* Switch from normalized space to pixel space. */
    {
      int width, height;
      ED_space_image_get_size(space_image, &width, &height);

      const float width_inv = width ? 1.0f / width : 0.0f;
      const float height_inv = height ? 1.0f / height : 0.0f;
      GPU_matrix_scale_2f(width_inv, height_inv);
    }

    /* Un-apply render offset. */
    {
      Render *render = engine->re;
      rctf view_rect;
      rcti render_rect;
      RE_GetViewPlane(render, &view_rect, &render_rect);

      GPU_matrix_translate_2f(-render_rect.xmin, -render_rect.ymin);
    }
  }

  void draw_scene_do_image()
  {
    /* Get scene from the render job, to show progress for scenes render as part
     * of compositor or sequencer. */
    Scene *scene = ED_render_job_get_current_scene(draw_ctx->evil_C);
    if (scene == nullptr) {
      scene = draw_ctx->scene;
    }

    Render *re = RE_GetSceneRender(scene);
    RenderEngine *engine = RE_engine_get(re);

    /* Is tested before enabling the drawing engine. */
    BLI_assert(re != nullptr);
    BLI_assert(engine != nullptr);

    draw::command::StateSet::set(DRW_STATE_WRITE_COLOR);

    /* The external engine can use the OpenGL rendering API directly, so make sure the state is
     * already applied. */
    GPU_apply_state();

    const DefaultFramebufferList *dfbl = draw_ctx->viewport_framebuffer_list_get();

    /* Clear the depth buffer to the value used by the background overlay so that the overlay is
     * not happening outside of the drawn image.
     *
     * NOTE: The external engine only draws color. The depth is taken care of using the depth pass
     * which initialized the depth to the values expected by the background overlay. */
    GPU_framebuffer_clear_depth(dfbl->default_fb, 1.0f);

    GPU_matrix_push_projection();
    GPU_matrix_push();

    external_image_space_matrix_set(engine);

    GPU_debug_group_begin("External Engine");

    const RenderEngineType *engine_type = engine->type;
    BLI_assert(engine_type != nullptr);
    BLI_assert(engine_type->draw != nullptr);

    engine_type->draw(engine, draw_ctx->evil_C, draw_ctx->depsgraph);

    GPU_debug_group_end();

    GPU_matrix_pop();
    GPU_matrix_pop_projection();

    draw::command::StateSet::set();

    RE_engine_draw_release(re);
  }

  void draw_scene_do(draw::Manager &manager, View &view)
  {
    if (draw_ctx->v3d != nullptr) {
      draw_scene_do_v3d(manager, view);
      return;
    }

    if (draw_ctx->space_data == nullptr) {
      return;
    }

    const eSpace_Type space_type = eSpace_Type(draw_ctx->space_data->spacetype);
    if (space_type == SPACE_IMAGE) {
      draw_scene_do_image();
      return;
    }
  }

  void draw(draw::Manager &manager) final
  {
    /* TODO(fclem): Remove global access. */
    View &view = View::default_get();

    const DefaultFramebufferList *dfbl = draw_ctx->viewport_framebuffer_list_get();

    /* Will be nullptr during OpenGL render.
     * OpenGL render is used for quick preview (thumbnails or sequencer preview)
     * where using the rendering engine to preview doesn't make so much sense. */
    if (draw_ctx->evil_C) {
      /* This is to keep compatibility with external engine. */
      /* TODO(fclem): remove it eventually. */
      GPU_framebuffer_bind(dfbl->default_fb);
      GPU_framebuffer_clear_color(dfbl->default_fb, {0.0, 0.0, 0.0, 0.0});

      DRW_submission_start();
      draw_scene_do(manager, view);
      DRW_submission_end();
    }
  }
};

DrawEngine *Engine::create_instance()
{
  return new Instance();
}

}  // namespace draw::external

/* Functions */

/* NOTE: currently unused,
 * we should not register unless we want to see this when debugging the view. */

RenderEngineType DRW_engine_viewport_external_type = {
    /*next*/ nullptr,
    /*prev*/ nullptr,
    /*idname*/ "BLENDER_EXTERNAL",
    /*name*/ N_("External"),
    /*flag*/ RE_INTERNAL | RE_USE_STEREO_VIEWPORT,
    /*update*/ nullptr,
    /*render*/ nullptr,
    /*render_frame_finish*/ nullptr,
    /*draw*/ nullptr,
    /*bake*/ nullptr,
    /*view_update*/ nullptr,
    /*view_draw*/ nullptr,
    /*view_pause*/ nullptr,
    /*view_resume*/ nullptr,
    /*update_script_node*/ nullptr,
    /*update_render_passes*/ nullptr,
    /*update_custom_camera*/ nullptr,
    /*rna_ext*/
    {
        /*data*/ nullptr,
        /*srna*/ nullptr,
        /*call*/ nullptr,
    },
};

bool DRW_engine_external_acquire_for_image_editor(const DRWContext *draw_ctx)
{
  /* Get scene from the render job, to show progress for scenes render as part
   * of compositor or sequencer. */
  Scene *scene = ED_render_job_get_current_scene(draw_ctx->evil_C);
  if (scene == nullptr) {
    scene = draw_ctx->scene;
  }

  const SpaceLink *space_data = draw_ctx->space_data;
  if (space_data == nullptr) {
    return false;
  }

  const eSpace_Type space_type = eSpace_Type(draw_ctx->space_data->spacetype);
  if (space_type != SPACE_IMAGE) {
    return false;
  }

  SpaceImage *space_image = reinterpret_cast<SpaceImage *>(const_cast<SpaceLink *>(space_data));
  const Image *image = ED_space_image(space_image);
  if (image == nullptr || image->type != IMA_TYPE_R_RESULT) {
    return false;
  }

  if (image->render_slot != image->last_render_slot) {
    return false;
  }

  /* Render is allocated on main thread, so it is safe to access it from here. */
  Render *re = RE_GetSceneRender(scene);

  if (re == nullptr) {
    return false;
  }

  return RE_engine_draw_acquire(re);
}

void DRW_engine_external_free(RegionView3D *rv3d)
{
  if (rv3d->view_render) {
    /* Free engine with DRW context enabled, as this may clean up per-context
     * resources like VAOs. */
    bool swap_context = !DRW_gpu_context_is_enabled();
    if (swap_context) {
      DRW_gpu_context_enable_ex(true);
    }
    RE_FreeViewRender(rv3d->view_render);
    rv3d->view_render = nullptr;
    if (swap_context) {
      DRW_gpu_context_disable_ex(true);
    }
  }
}

}  // namespace blender
