/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * An instance contains all structures needed to do a complete render.
 */

#include "CLG_log.h"

#include "BKE_camera.h"
#include "BKE_decal_projector.hh"
#include "BKE_global.hh"
#include "BKE_object.hh"
#include "BKE_scene.hh"

#include "BLI_rect.hh"
#include "BLI_threads.hh"
#include "BLI_time.hh"
#include "BLI_timecode.hh"
#ifdef _WIN32
#  include "BLI_winstuff.hh"
#endif

#include "BLT_translation.hh"

#include "DEG_depsgraph_query.hh"

#include "DNA_camera_types.h"
#include "DNA_lightprobe_types.h"
#include "DNA_modifier_types.h"

#include "ED_screen.hh"
#include "ED_view3d.hh"
#include "GPU_context.hh"
#include "GPU_pass.hh"
#include "GPU_state.hh"
#include "GPU_work_in_flight.hh"
#include "IMB_imbuf_types.hh"

#include "RE_pipeline.h"

#include "DRW_post_process.hh"
#include "eevee_instance.hh"

#include "DNA_particle_types.h"

#include "draw_context_private.hh"
#include "draw_debug.hh"
#include "draw_view_data.hh"

namespace blender::eevee {

CLG_LogRef Instance::log = {"eevee"};

void *Instance::debug_scope_render_frame = nullptr;
void *Instance::debug_scope_render_sample = nullptr;
void *Instance::debug_scope_irradiance_setup = nullptr;
void *Instance::debug_scope_irradiance_sample = nullptr;

namespace {

struct EEVEEAnimationHistoryCache {
  bool valid = false;
  uint32_t scene_uid = 0;
  const Object *camera = nullptr;
  int last_cfra = 0;
  int2 extent = int2(0);
  bool is_persp = true;
  float proj_scale = 0.0f;
  float3 cam_pos = float3(0.0f);
  float3 cam_fwd = float3(0.0f, 0.0f, -1.0f);
  float3 cam_up = float3(0.0f, 1.0f, 0.0f);
  float4x4 cam_persmat = float4x4::identity();
  RTSceneManager::AnimHistory rt_scene;
  DLSSRayReconstruction::AnimHistory dlss_rr;
  RayTracedDirectIllum::AnimHistory rtdi;
  RayTracedGI::AnimHistory rtgi;
  RayTracedReflections::AnimHistory rtr;

  void free_all()
  {
    rt_scene.free();
    dlss_rr.reset();
    rtdi.free();
    rtgi.free();
    rtr.free();
    valid = false;
    scene_uid = 0;
    camera = nullptr;
    last_cfra = 0;
    extent = int2(0);
  }
};

static EEVEEAnimationHistoryCache &anim_history_cache()
{
  static EEVEEAnimationHistoryCache *cache = new EEVEEAnimationHistoryCache();
  return *cache;
}

static bool extract_camera_pose(const Object *cam_ob,
                                bool &r_is_persp,
                                float &r_proj_scale,
                                float3 &r_pos,
                                float3 &r_fwd,
                                float3 &r_up)
{
  if (cam_ob == nullptr || cam_ob->type != OB_CAMERA || cam_ob->data == nullptr) {
    r_is_persp = true;
    r_proj_scale = 50.0f;
    r_pos = float3(0.0f);
    r_fwd = float3(0.0f, 0.0f, -1.0f);
    r_up = float3(0.0f, 1.0f, 0.0f);
    return false;
  }
  const float4x4 obmat = cam_ob->object_to_world();
  r_pos = obmat.location();
  r_fwd = math::normalize(-obmat.z_axis());
  r_up = math::normalize(obmat.y_axis());
  const blender::Camera *cam = reinterpret_cast<const blender::Camera *>(cam_ob->data);
  r_is_persp = (cam->type == CAM_PERSP);
  r_proj_scale = r_is_persp ? cam->lens : cam->ortho_scale;
  return true;
}

static bool is_animation_cut_or_start(const EEVEEAnimationHistoryCache &cache,
                                      const Scene *scene,
                                      const Object *cam_orig_ob,
                                      const Object *cam_eval_ob,
                                      int2 extent)
{
  if (!cache.valid || scene == nullptr || cache.scene_uid != scene->id.session_uid) {
    return true;
  }
  const int cfra = scene->r.cfra;
  const int sfra = scene->r.sfra;
  const int step = std::max(scene->r.frame_step, 1);
  if (cfra == sfra || cfra != cache.last_cfra + step) {
    return true;
  }
  if (cache.camera != cam_orig_ob || cache.extent != extent) {
    return true;
  }
  bool is_persp = true;
  float proj_scale = 0.0f;
  float3 pos, fwd, up;
  if (!extract_camera_pose(cam_eval_ob, is_persp, proj_scale, pos, fwd, up)) {
    return true;
  }
  if (is_persp != cache.is_persp) {
    return true;
  }
  const float scale_rel = std::abs(proj_scale - cache.proj_scale) /
                          std::max(std::abs(cache.proj_scale), 1e-4f);
  if (scale_rel > 0.15f) {
    return true;
  }
  if (math::dot(fwd, cache.cam_fwd) < 0.88f || math::dot(up, cache.cam_up) < 0.82f) {
    return true;
  }
  const float pos_jump = math::distance(pos, cache.cam_pos);
  if (pos_jump > 1.5f) {
    const float3 p_ref = cache.cam_pos + cache.cam_fwd * 5.0f;
    const float3 rel = p_ref - pos;
    const float ref_z = math::dot(rel, fwd);
    if (ref_z <= 0.1f) {
      return true;
    }
    const float3 right = math::normalize(math::cross(fwd, up));
    const float sx = std::abs(math::dot(rel, right)) / ref_z;
    const float sy = std::abs(math::dot(rel, up)) / ref_z;
    if (std::max(sx, sy) > 0.65f) {
      return true;
    }
  }
  return false;
}

}  // namespace

void Instance::free_animation_history_cache()
{
  anim_history_cache().free_all();
}

/* -------------------------------------------------------------------- */
/** \name Initialization
 *
 * Initialization functions need to be called once at the start of a frame.
 * Active camera, render extent and enabled render passes are immutable until next init.
 * This takes care of resizing output buffers and view in case a parameter changed.
 * IMPORTANT: xxx.init() functions are NOT meant to acquire and allocate DRW resources.
 * Any attempt to do so will likely produce use after free situations.
 * \{ */

void Instance::init()
{
  this->draw_ctx = DRW_context_get();

  Depsgraph *depsgraph = draw_ctx->depsgraph;
  Scene *scene = draw_ctx->scene;
  View3D *v3d = draw_ctx->v3d;
  ARegion *region = draw_ctx->region;
  RegionView3D *rv3d = draw_ctx->rv3d;

  DefaultTextureList *dtxl = draw_ctx->viewport_texture_list_get();
  int2 size = int2(GPU_texture_width(dtxl->color), GPU_texture_height(dtxl->color));

  draw::View &default_view = draw::View::default_get();

  Object *camera = nullptr;
  /* Get render borders. */
  rcti rect;
  BLI_rcti_init(&rect, 0, size[0], 0, size[1]);
  rcti visible_rect = rect;
  if (v3d) {
    if (rv3d && (rv3d->persp == RV3D_CAMOB)) {
      camera = v3d->camera;
    }
    /* Panoramic camera need the full film, none of the border resize below apply.
     * TODO: passepartout crop is unsupported for panoramic camera.
     * Could reuse the uv_scale/uv_bias remap already used for camera shift (see Camera::sync). */
    const bool is_panoramic_camera =
        camera && camera->type == OB_CAMERA &&
        reinterpret_cast<const blender::Camera *>(camera->data)->type == CAM_PANO;

    if (draw_ctx->is_viewport_image_render() || draw_ctx->is_viewport_xr()) {
      if (camera) {
        if (!is_panoramic_camera && (scene->r.mode & R_BORDER)) {
          rect.xmin = scene->r.border.xmin * size[0];
          rect.ymin = scene->r.border.ymin * size[1];
          rect.xmax = scene->r.border.xmax * size[0];
          rect.ymax = scene->r.border.ymax * size[1];
        }
      }
      else if (v3d->flag2 & V3D_RENDER_BORDER) {
        rect.xmin = v3d->render_border.xmin * size[0];
        rect.ymin = v3d->render_border.ymin * size[1];
        rect.xmax = v3d->render_border.xmax * size[0];
        rect.ymax = v3d->render_border.ymax * size[1];
      }
    }
    else {
      rctf border;
      if (rv3d && !is_panoramic_camera &&
          BKE_camera_view_render_border(
              scene, depsgraph, v3d, rv3d, size[0], size[1], &border, nullptr))
      {
        BLI_rcti_rctf_copy_floor(&rect, &border);
      }
    }
    /* Clamp it to the viewport area. */
    rect.xmin = max(rect.xmin, 0);
    rect.ymin = max(rect.ymin, 0);
    rect.xmax = min(rect.xmax, size.x);
    rect.ymax = min(rect.ymax, size.y);

    if (draw_ctx->is_viewport_image_render() || draw_ctx->is_viewport_xr()) {
      const float2 vp_size = draw_ctx->viewport_size_get();
      visible_rect.xmax = vp_size[0];
      visible_rect.ymax = vp_size[1];
      visible_rect.xmin = visible_rect.ymin = 0;
    }
    else {
      visible_rect = *ED_region_visible_rect(region);
    }
  }

  init(size, &rect, &visible_rect, nullptr, depsgraph, camera, nullptr, &default_view, v3d, rv3d);
}

void Instance::init(const int2 &output_res,
                    const rcti *output_rect,
                    const rcti *visible_rect,
                    RenderEngine *render_,
                    Depsgraph *depsgraph_,
                    Object *camera_object_,
                    const RenderLayer *render_layer_,
                    View *drw_view_,
                    const View3D *v3d_,
                    const RegionView3D *rv3d_)
{
  this->draw_ctx = DRW_context_get();

  render = render_;
  depsgraph = depsgraph_;
  camera_orig_object = camera_object_;
  render_layer = render_layer_;
  drw_view = drw_view_;
  v3d = v3d_;
  rv3d = rv3d_;
  manager = DRW_manager_get();
  update_eval_members();

  info_ = "";

  if (is_viewport()) {
    is_image_render = draw_ctx->is_image_render();
    is_viewport_image_render = draw_ctx->is_viewport_image_render();
    is_playback = draw_ctx->is_playback();
    is_navigating = draw_ctx->is_navigating();
    is_painting = draw_ctx->is_painting();
    is_transforming = draw_ctx->is_transforming();
    draw_overlays = v3d && (v3d->flag2 & V3D_HIDE_OVERLAYS) == 0;

    /* Note: Do not update the value here as we use it during sync for checking ID updates. */
    if (depsgraph_last_update_ != DEG_get_update_count(depsgraph)) {
      sampling.reset();
    }
    if (assign_if_different(is_viewport_compositor_used, draw_ctx->is_viewport_compositor_used()))
    {
      sampling.reset();
    }
    if (assign_if_different(debug_mode, eDebugMode(G.debug_value))) {
      sampling.reset();
    }
    if (output_res != film.display_extent_get()) {
      sampling.reset();
    }
    if (output_rect) {
      int2 offset = int2(output_rect->xmin, output_rect->ymin);
      int2 extent = int2(BLI_rcti_size_x(output_rect), BLI_rcti_size_y(output_rect));
      if (offset != film.get_data().offset || extent != film.get_data().extent) {
        sampling.reset();
      }
    }
    if (assign_if_different(overlays_enabled_, v3d && !(v3d->flag2 & V3D_HIDE_OVERLAYS))) {
      sampling.reset();
    }
    if (is_painting) {
      sampling.reset();
    }
    if (is_navigating && scene->eevee.flag & SCE_EEVEE_SHADOW_JITTERED_VIEWPORT) {
      sampling.reset();
    }
    if (is_playback) {
      sampling.reset();
    }
  }
  else {
    is_image_render = true;
  }

  tdr_settings_update();

  rcti lookdev_rect = *visible_rect;
  if (is_viewport() && v3d && rv3d && rv3d->persp == RV3D_CAMOB && v3d->camera &&
      !draw_ctx->is_viewport_image_render() && !draw_ctx->is_viewport_xr())
  {
    /* Anchor reference spheres to camera border. */
    const rctf camera_border = BKE_camera_view_border(scene,
                                                      depsgraph,
                                                      v3d,
                                                      rv3d,
                                                      draw_ctx->region->winx,
                                                      draw_ctx->region->winy,
                                                      false,
                                                      false,
                                                      false);
    BLI_rcti_rctf_copy(&lookdev_rect, &camera_border);
  }

  anisotropic_filtering = GPU_anisotropic_filtering_flags(scene->r.anisotropic_filter);

  sampling.init(scene);
  camera.init();
  /* Evaluate Local/Global Post-Processing Volumes before RT/DLSS/FX modules run init() so F12
   * renders pick up Volume-only overrides (e.g. RTDI/RTGI/RTR/DLSS-RR enabled via Volume). */
  if (is_image_render && !is_viewport_image_render) {
    float3 pp_cam_pos(0.0f);
    if (camera_eval_object != nullptr) {
      pp_cam_pos = camera_eval_object->object_to_world().location();
    }
    DRW_post_process_begin_view(depsgraph, scene, &pp_cam_pos.x, true);
  }
  dlss_rr.init();
  film.init(output_res, output_rect);
  render_buffers.init();
  ambient_occlusion.init();
  raytracing.init();
  depth_of_field.init();
  edge_detection.init();
  edge_fusion.init();
  rt_scene.init();
  rtao.init();
  ssao.init();
  rt_shadows.init();
  rtdi.init();
  rtr.init();
  ssr.init();
  rtgi.init();
  is_f12_animation = (render != nullptr && (render->flag & RE_ENGINE_ANIMATION) != 0);
  anim_cut_or_start_flag = false;
  anim_history_swapped_in = false;
  if (is_f12_animation_with_temporal()) {
    EEVEEAnimationHistoryCache &cache = anim_history_cache();
    const int2 anim_ext = film.render_extent_get();
    anim_cut_or_start_flag = is_animation_cut_or_start(
        cache, scene, camera_orig_object, camera_eval_object, anim_ext);
    if (anim_cut_or_start_flag) {
      cache.free_all();
    }
    rt_scene.swap_anim_history(cache.rt_scene);
    dlss_rr.swap_anim_history(cache.dlss_rr);
    rtdi.swap_anim_history(cache.rtdi);
    rtgi.swap_anim_history(cache.rtgi);
    rtr.swap_anim_history(cache.rtr);
    anim_history_swapped_in = true;
    if (anim_cut_or_start_flag) {
      dlss_rr.reset_history();
      rtdi.reset_for_camera_cut();
      rtgi.reset_for_camera_cut();
      rtr.reset_for_camera_cut();
    }
  }
  else if (render != nullptr && !is_viewport_image_render && !is_baking()) {
    anim_history_cache().free_all();
  }
  velocity.init();
  visual_env.init();
  perf_volumetric.init();
  vg.init();
  custom_passes.init();
  shadows.init();
  motion_blur.init();
  main_view.init();
  light_probes.init();
  planar_probes.init();
  /* Irradiance Cache needs reflection probes to be initialized. */
  sphere_probes.init();
  volume_probes.init();
  volume.init();
  lookdev.init(&lookdev_rect);

  /* Request static shaders */
  ShaderGroups shader_request = DEFERRED_LIGHTING_SHADERS | SHADOW_SHADERS | FILM_SHADERS |
                                HIZ_SHADERS | SPHERE_PROBE_SHADERS | VOLUME_PROBE_SHADERS |
                                LIGHT_CULLING_SHADERS;
  SET_FLAG_FROM_TEST(shader_request, depth_of_field.enabled(), DEPTH_OF_FIELD_SHADERS);
  SET_FLAG_FROM_TEST(shader_request, edge_detection.enabled(), EDGE_DETECTION_SHADERS);
  SET_FLAG_FROM_TEST(shader_request, rtao.enabled(), RTAO_SHADERS);
  SET_FLAG_FROM_TEST(shader_request, ssao.enabled(), SSAO_SHADERS);
  SET_FLAG_FROM_TEST(shader_request, rt_shadows.enabled(), RT_SHADOWS_SHADERS);
  SET_FLAG_FROM_TEST(shader_request, rtdi.enabled(), RTDI_SHADERS);
  SET_FLAG_FROM_TEST(shader_request, rtr.enabled(), RTR_SHADERS);
  SET_FLAG_FROM_TEST(shader_request, ssr.enabled(), SSR_SHADERS);
  SET_FLAG_FROM_TEST(shader_request, rtgi.enabled(), RTGI_SHADERS);
  SET_FLAG_FROM_TEST(shader_request, dlss_rr.enabled(), DLSS_RR_SHADERS);
  SET_FLAG_FROM_TEST(shader_request, edge_fusion.enabled(), EDGE_FUSION_SHADERS);
  SET_FLAG_FROM_TEST(shader_request, visual_env.enabled(), VISUAL_ENV_SHADERS);
  SET_FLAG_FROM_TEST(shader_request, visual_env.vol_fog_rt_enabled(), VISUAL_ENV_RT_SHADERS);
  SET_FLAG_FROM_TEST(shader_request, perf_volumetric.enabled(), PERF_VOLUMETRIC_SHADERS);
  SET_FLAG_FROM_TEST(shader_request, needs_planar_probe_passes(), DEFERRED_PLANAR_SHADERS);
  SET_FLAG_FROM_TEST(shader_request, needs_lightprobe_sphere_passes(), DEFERRED_CAPTURE_SHADERS);
  SET_FLAG_FROM_TEST(shader_request, motion_blur.postfx_enabled(), MOTION_BLUR_SHADERS);
  SET_FLAG_FROM_TEST(shader_request, raytracing.use_fast_gi(), FAST_GI_SHADERS);
  SET_FLAG_FROM_TEST(shader_request, raytracing.use_raytracing(), RAYTRACING_SHADERS);

  loaded_shaders = ShaderGroups::NONE;
  loaded_shaders |= shaders.static_shaders_load_async(shader_request);
  loaded_shaders |= materials.default_materials_load_async();

  if (is_image_render) {
    /* Ensure all deferred shaders have been compiled to kick-start asynchronous specialization. */
    loaded_shaders |= shaders.static_shaders_wait_ready(DEFERRED_LIGHTING_SHADERS);
  }

  if (loaded_shaders & DEFERRED_LIGHTING_SHADERS) {
    bool ready = shaders.request_specializations(
        is_image_render,
        render_buffers.data.shadow_id,
        shadows.get_data().ray_count,
        shadows.get_data().step_count,
        DeferredLayer::do_split_direct_indirect_radiance(*this),
        DeferredLayer::do_merge_direct_indirect_eval(*this));
    if (DeferredLayer::bypass_opaque_raytracing(*this)) {
      ready &= shaders.request_specializations(is_image_render,
                                               render_buffers.data.shadow_id,
                                               shadows.get_data().ray_count,
                                               shadows.get_data().step_count,
                                               DeferredLayer::do_modify_radiance(*this),
                                               true);
    }
    SET_FLAG_FROM_TEST(loaded_shaders, ready, DEFERRED_LIGHTING_SHADERS);
  }

  if (is_image_render) {
    loaded_shaders |= shaders.static_shaders_wait_ready(shader_request);
    loaded_shaders |= materials.default_materials_wait_ready();
  }

  /* Needed bits to be able to display something to the screen. */
  needed_shaders = shader_request | DEFAULT_MATERIALS;

  skip_render_ = !is_loaded(needed_shaders) || !film.is_valid_render_extent();

  if (!samples_in_flight) {
    /** Allow up to 3 samples in flight on the GPU. */
    samples_in_flight = gpu::WorkInFlight::create(3);
  }
}

void Instance::init_light_bake(Depsgraph *depsgraph, draw::Manager *manager)
{
  this->depsgraph = depsgraph;
  this->manager = manager;
  camera_orig_object = nullptr;
  render = nullptr;
  render_layer = nullptr;
  drw_view = nullptr;
  v3d = nullptr;
  rv3d = nullptr;
  update_eval_members();

  is_light_bake = true;
  debug_mode = eDebugMode(G.debug_value);
  info_ = "";

  sampling.init(scene);
  camera.init();
  dlss_rr.init();
  /* Film isn't used but init to avoid side effects in other module. */
  rcti empty_rect{0, 0, 0, 0};
  film.init(int2(1), &empty_rect);
  render_buffers.init();
  ambient_occlusion.init();
  velocity.init();
  raytracing.init();
  depth_of_field.init();
  edge_detection.init();
  edge_fusion.init();
  rt_scene.init();
  rtao.init();
  ssao.init();
  rt_shadows.init();
  rtdi.init();
  rtr.init();
  ssr.init();
  rtgi.init();
  visual_env.init();
  perf_volumetric.init();
  vg.init();
  custom_passes.init();
  shadows.init();
  motion_blur.init();
  main_view.init();
  light_probes.init();
  planar_probes.init();
  /* Irradiance Cache needs reflection probes to be initialized. */
  sphere_probes.init();
  volume_probes.init();
  volume.init();
  lookdev.init(&empty_rect);

  needed_shaders = IRRADIANCE_BAKE_SHADERS | SHADOW_SHADERS | SURFEL_SHADERS;
  if (visual_env.enabled()) {
    needed_shaders |= VISUAL_ENV_SHADERS;
  }
  shaders.static_shaders_load_async(needed_shaders);
  shaders.static_shaders_wait_ready(needed_shaders);
}

void Instance::set_time(float time)
{
  if (render == nullptr) {
    return;
  }
  DRW_render_set_time(render, depsgraph, floorf(time), fractf(time));
  update_eval_members();
}

void Instance::update_eval_members()
{
  scene = DEG_get_evaluated_scene(depsgraph);
  view_layer = DEG_get_evaluated_view_layer(depsgraph);
  camera_eval_object = (camera_orig_object) ? DEG_get_evaluated(depsgraph, camera_orig_object) :
                                              nullptr;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Sync
 *
 * Sync will gather data from the scene that can change over a time step (i.e: motion steps).
 * IMPORTANT: xxx.sync() functions area responsible for creating DRW resources as
 * well as querying temp texture pool. All DRWPasses should be ready by the end end_sync().
 * \{ */

void Instance::begin_sync()
{
  BKE_decal_clear_active_context();
  /* Needs to be first for sun light parameters.
   * Also not skipped to be able to request world shader.
   * If engine shaders are not ready, will skip the pipeline sync. */
  world.sync();

  if (skip_render_) {
    return;
  }

  GPU_bindless_textures_begin_frame();
  materials.begin_sync();
  velocity.begin_sync(); /* NOTE: Also syncs camera. */
  {
    const float3 pp_cam_pos = camera.position();
    DRW_post_process_begin_view(depsgraph, scene, &pp_cam_pos.x, is_image_render || is_playback);
  }
  lights.begin_sync();
  shadows.begin_sync();
  volume.begin_sync();
  pipelines.begin_sync();
  cryptomatte.begin_sync();
  sphere_probes.begin_sync();
  light_probes.begin_sync();

  depth_of_field.sync();
  edge_fusion.sync();
  rt_scene.begin_sync();
  visual_env.sync();
  perf_volumetric.begin_sync();
  vg.begin_sync();
  raytracing.sync();
  motion_blur.sync();
  hiz_buffer.sync();
  main_view.sync();
  film.sync();
  ambient_occlusion.sync();
  volume_probes.sync();
  lookdev.sync();

  use_surfaces = (view_layer->layflag & SCE_LAY_SOLID) != 0;
  use_curves = (view_layer->layflag & SCE_LAY_STRAND) != 0;
  use_volumes = (view_layer->layflag & SCE_LAY_VOLUMES) != 0;

  if (is_light_bake) {
    /* Do not use render layer visibility during bake.
     * NOTE: This is arbitrary and could be changed if needed. */
    use_surfaces = use_curves = use_volumes = true;
  }

  if (is_viewport() && velocity.camera_has_motion()) {
    sampling.reset();
  }
}

void Instance::object_sync(ObjectRef &ob_ref, Manager & /*manager*/)
{
  if (skip_render_) {
    return;
  }

  Object *ob = ob_ref.object;
  const bool is_renderable_type = ELEM(ob->type,
                                       OB_CURVES,
                                       OB_GREASE_PENCIL,
                                       OB_MESH,
                                       OB_POINTCLOUD,
                                       OB_VOLUME,
                                       OB_LAMP,
                                       OB_LIGHTPROBE);
  const int ob_visibility = DRW_object_visibility_in_active_context(ob);
  const bool partsys_is_visible = (ob_visibility & OB_VISIBLE_PARTICLES) != 0 &&
                                  (ob->type == OB_MESH);
  const bool object_is_visible = DRW_object_is_renderable(ob) &&
                                 (ob_visibility & OB_VISIBLE_SELF) != 0;

  if (!is_renderable_type || (!partsys_is_visible && !object_is_visible)) {
    return;
  }

  if (partsys_is_visible && ob != draw_ctx->object_edit) {
    auto sync_hair = [&](const HairParticleInfo &info) { sync.sync_curves(ob_ref, &info); };
    foreach_hair_particle(*this, ob_ref, sync_hair);
  }

  if (object_is_visible) {
    switch (ob->type) {
      case OB_LAMP:
        lights.sync_light(ob_ref);
        break;
      case OB_MESH:
        if (!sync.sync_sculpt(ob_ref)) {
          sync.sync_mesh(ob_ref);
        }
        break;
      case OB_POINTCLOUD:
        sync.sync_pointcloud(ob_ref);
        break;
      case OB_VOLUME:
        sync.sync_volume(ob_ref);
        break;
      case OB_CURVES:
        sync.sync_curves(ob_ref);
        break;
      case OB_LIGHTPROBE:
        light_probes.sync_probe(ob_ref);
        break;
      default:
        break;
    }
  }
}

void Instance::end_sync()
{
  if (skip_render_) {
    BKE_decal_clear_active_context();
    /* We might run in the case where the next check sets skip_render_ to false after the
     * begin_sync was skipped, which would call `end_sync` function with invalid data. */
    return;
  }

  bool use_sss = (pipelines.deferred.closure_bits_get() & CLOSURE_SSS) || vg.has_sss();
  bool use_volume = volume.will_enable();

  ShaderGroups request_bits = NONE;
  SET_FLAG_FROM_TEST(request_bits, use_sss, SUBSURFACE_SHADERS);
  SET_FLAG_FROM_TEST(request_bits, use_volume, VOLUME_EVAL_SHADERS);
  loaded_shaders |= shaders.static_shaders_load_async(request_bits);
  needed_shaders |= request_bits;

  if (is_image_render) {
    loaded_shaders |= shaders.static_shaders_wait_ready(request_bits);
  }

  /* Reset temporal accumulation if new textures or Auto-VG clusters loaded this frame. */
  if (is_viewport() && (manager->has_deferred_textures() || vg.just_uploaded_auto())) {
    sampling.reset();
  }

  velocity.end_sync();
  volume.end_sync();  /* Needs to be before shadows. */
  shadows.end_sync(); /* Needs to be before lights. */
  lights.end_sync();
  perf_volumetric.end_sync();
  sampling.end_sync();
  film.end_sync();
  cryptomatte.end_sync();
  rt_scene.end_sync();
  vg.end_sync();
  rtao.sync();
  ssao.sync();
  rtdi.sync();
  rtgi.sync();
  rt_shadows.sync();
  rtr.sync();
  visual_env.end_sync();
  dlss_rr.sync();
  ssr.sync();
  /* Pipelines must finalize closures (including VG-only SSS closures) before subsurface sync. */
  pipelines.end_sync();
  subsurface.end_sync();
  edge_detection.sync();
  custom_passes.end_sync();
  light_probes.end_sync();
  sphere_probes.end_sync();
  planar_probes.end_sync();

  depsgraph_last_update_ = DEG_get_update_count(depsgraph);
  BKE_decal_clear_active_context();
}

void Instance::render_sync()
{
  manager->begin_sync();

  begin_sync();

  DRW_render_object_iter(
      render, depsgraph, [this](draw::ObjectRef &ob_ref, RenderEngine *, Depsgraph *) {
        this->object_sync(ob_ref, *this->manager);
      });

  velocity.geometry_steps_fill();

  end_sync();

  manager->end_sync();
  BKE_decal_clear_active_context();
}

bool Instance::needs_lightprobe_sphere_passes() const
{
  return sphere_probes.update_probes_this_sample_;
}

bool Instance::do_lightprobe_sphere_sync() const
{
  return (materials.queued_shaders_count == 0) && (materials.queued_textures_count == 0) &&
         needs_lightprobe_sphere_passes();
}

bool Instance::needs_planar_probe_passes() const
{
  return planar_probes.update_probes_;
}

bool Instance::do_planar_probe_sync() const
{
  return (materials.queued_shaders_count == 0) && (materials.queued_textures_count == 0) &&
         needs_planar_probe_passes();
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Rendering
 * \{ */

void Instance::render_sample()
{
  if (sampling.finished_viewport()) {
    DRW_submission_start();
    uniform_data.push_update();
    film.display();
    lookdev.display();
    DRW_submission_end();
    return;
  }

  /* Motion blur may need to do re-sync after a certain number of sample. */
  if (!is_viewport() && sampling.do_render_sync()) {
    render_sync();
    while (materials.queued_shaders_count > 0 || materials.queued_textures_count > 0) {
      GPU_pass_cache_wait_for_all();
      /** WORKAROUND: Re-sync now that all shaders are compiled. */
      /* This may need to happen more than once, since actual materials may require more passes
       * (eg. volume ones) than the fallback material used for queued passes. */
      /* TODO(@pragma37): There seems to be an issue where multiple `step_object_sync` calls on the
       * same step can cause mismatching `has_motion` values between sync. */
      render_sync();
    }
    /* Isolate cold BLAS/TLAS builds and SSBO uploads from Sample #1 shading to prevent TDR. */
    if (tdr.enabled && !tdr.viewport_light_tdr) {
      GPU_flush();
      if (tdr.gpu_wait) {
        GPU_finish();
      }
    }
  }

  DebugScope debug_scope(debug_scope_render_sample, "EEVEE.render_sample");

  if (tdr.viewport_light_tdr) {
    tdr.viewport_splits_since_flush = 0;
    tdr.last_viewport_flush_time = BLI_time_now_seconds();
  }

  {
    /* Critical section. Potential gpu::Shader concurrent usage. */
    DRW_submission_start();

    sampling.step();
    film.update_sample_table();
    uniform_data.push_update();

    capture_view.render_world();
    lookdev.rotate_world();
    capture_view.render_probes();

    main_view.render();

    lookdev_view.render();

    DRW_submission_end();
  }
  motion_blur.step();
}

void Instance::render_read_result(RenderLayer *render_layer, const char *view_name)
{
  eViewLayerEEVEEPassType pass_bits = film.enabled_passes_get();

  for (auto i : IndexRange(EEVEE_RENDER_PASS_MAX_BIT + 1)) {
    eViewLayerEEVEEPassType pass_type = eViewLayerEEVEEPassType(pass_bits & (1 << i));
    if (pass_type == 0) {
      continue;
    }

    Vector<std::string> pass_names = Film::pass_to_render_pass_names(pass_type, view_layer);
    for (int64_t pass_offset : IndexRange(pass_names.size())) {
      RenderPass *rp = RE_pass_find_by_name(
          render_layer, pass_names[pass_offset].c_str(), view_name);
      if (!rp) {
        continue;
      }
      float *result = film.read_pass(pass_type, pass_offset);

      if (result) {
        BLI_mutex_lock(&render->update_render_passes_mutex);
        /* WORKAROUND: We use texture read to avoid using a frame-buffer to get the render result.
         * However, on some implementation, we need a buffer with a few extra bytes for the read to
         * happen correctly (see #GLTexture::read()). So we need a custom memory allocation. */
        /* Avoid `memcpy()`, replace the pointer directly. */
        RE_pass_set_buffer_data(rp, result);
        BLI_mutex_unlock(&render->update_render_passes_mutex);
      }
    }
  }

  /* AOVs. */
  for (ViewLayerAOV &aov : view_layer->aovs) {
    if ((aov.flag & AOV_CONFLICT) != 0) {
      continue;
    }
    RenderPass *rp = RE_pass_find_by_name(render_layer, aov.name, view_name);
    if (!rp) {
      continue;
    }
    float *result = film.read_aov(&aov);

    if (result) {
      BLI_mutex_lock(&render->update_render_passes_mutex);
      /* WORKAROUND: We use texture read to avoid using a frame-buffer to get the render result.
       * However, on some implementation, we need a buffer with a few extra bytes for the read to
       * happen correctly (see #GLTexture::read()). So we need a custom memory allocation. */
      /* Avoid #memcpy(), replace the pointer directly. */
      RE_pass_set_buffer_data(rp, result);
      BLI_mutex_unlock(&render->update_render_passes_mutex);
    }
  }

  /* The vector pass is initialized to weird values. Set it to neutral value if not rendered. */
  if ((pass_bits & EEVEE_RENDER_PASS_VECTOR) == 0) {
    for (const std::string &vector_pass_name :
         Film::pass_to_render_pass_names(EEVEE_RENDER_PASS_VECTOR, view_layer))
    {
      RenderPass *vector_rp = RE_pass_find_by_name(
          render_layer, vector_pass_name.c_str(), view_name);
      if (vector_rp) {
        memset(vector_rp->ibuf->float_data_for_write(),
               0,
               sizeof(float) * 4 * vector_rp->rectx * vector_rp->recty);
      }
    }
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name TDR Protection
 * \{ */

void Instance::tdr_settings_update()
{
  tdr = TDRSettings();
  if (scene == nullptr) {
    return;
  }
  const SceneEEVEE &ee = scene->eevee;
  const int packed = ee.tdr_packed;
  const int flag = packed & 0x3F;
  if ((flag & SCE_EEVEE_TDR_DISABLE) != 0) {
    return;
  }
  if (render == nullptr || is_baking()) {
    /* Lightweight zero-sleep TDR shield for 3D Viewport, Viewport Render, and Light Baking:
     * keeps Vulkan command buffers split (GPU_flush) and bands heavy 4K/8K RT/Fog/Cloud passes
     * without adding any synchronous GPU_finish() stalls or OS sleeps. */
    tdr.enabled = true;
    tdr.viewport_light_tdr = true;
    tdr.split_passes = true;
    tdr.gpu_wait = false;
    tdr.live_preview = false;
    tdr.keep_partial = false;
    tdr.pacing_mode = SCE_EEVEE_TDR_PACING_OFF;
    tdr.rt_bands = 0;
    return;
  }
  tdr.enabled = true;
  tdr.split_passes = (flag & SCE_EEVEE_TDR_NO_SPLIT_PASSES) == 0;
  tdr.gpu_wait = (flag & SCE_EEVEE_TDR_NO_GPU_WAIT) == 0;
  /* Readback + merge is useless without an interface to display it. */
  tdr.live_preview = (flag & SCE_EEVEE_TDR_NO_LIVE_PREVIEW) == 0 && !G.background;
  tdr.keep_partial = (flag & SCE_EEVEE_TDR_NO_KEEP_PARTIAL) == 0;
  tdr.pacing_mode = math::clamp((packed >> 6) & 0x3,
                                int(SCE_EEVEE_TDR_PACING_ADAPTIVE),
                                int(SCE_EEVEE_TDR_PACING_OFF));
  const int raw_delay = (packed >> 8) & 0x1FF;
  tdr.delay_ms = (raw_delay > 0) ? math::clamp(raw_delay, 1, 500) : 100;
  const int raw_bands = (packed >> 17) & 0xF;
  if (raw_bands == 15) {
    tdr.rt_bands = 16;
  }
  else {
    tdr.rt_bands = ELEM(raw_bands, 1, 2, 4, 8) ? raw_bands : 0;
  }
}

void Instance::tdr_split_point()
{
  if (!tdr.enabled || !tdr.split_passes) {
    return;
  }
  if (tdr.aborted) {
    return;
  }
  if (tdr.viewport_light_tdr) {
    /* Batch lightweight 3D Viewport submissions: flush every 6 split points (or once >= 40 ms
     * has elapsed since the previous flush) so interactive viewport frames submit ~2-4 Vulkan
     * command buffers instead of ~20 while still staying ~50x below Windows' 2000 ms TDR limit. */
    tdr.viewport_splits_since_flush++;
    const double now = BLI_time_now_seconds();
    const double since_ms = (tdr.last_viewport_flush_time > 0.0) ?
                                ((now - tdr.last_viewport_flush_time) * 1000.0) :
                                0.0;
    if (tdr.viewport_splits_since_flush < 6 && since_ms < 40.0) {
      return;
    }
    tdr.viewport_splits_since_flush = 0;
    tdr.last_viewport_flush_time = now;
    GPU_flush();
    return;
  }
  /* Always split the Vulkan command buffer into small submissions (zero stall, prevents TDR). */
  GPU_flush();

  if (tdr.engine != nullptr && RE_engine_test_break(tdr.engine)) {
    tdr.aborted = true;
    return;
  }

  /* Adaptive mid-sample GPU breather: always flush to keep Vulkan command buffers small, but only
   * perform synchronous mid-sample GPU_finish() + DWM yield when samples are genuinely heavy
   * (>= 100 ms GPU time, e.g. 4K/8K RT) or wall-clock time since last sync hit the budget.
   * Fast samples (< 100 ms, e.g. 1080p) stay at 100% boost clocks with zero mid-sample stalls. */
  if (tdr.gpu_wait && tdr.pacing_mode != SCE_EEVEE_TDR_PACING_OFF) {
    tdr.submits_since_sync++;
    const double now = BLI_time_now_seconds();
    const double since_ms = (tdr.last_sync_time > 0.0) ? ((now - tdr.last_sync_time) * 1000.0) :
                                                         0.0;
    const double budget_ms = (tdr.pacing_mode == SCE_EEVEE_TDR_PACING_FIXED) ? 150.0 : 60.0;
    const int2 render_ext = film.render_extent_get();
    const int64_t render_px = int64_t(math::max(render_ext.x, 1)) *
                              int64_t(math::max(render_ext.y, 1));
    const bool cold_heavy = (!tdr.viewport_light_tdr && tdr.completed_samples == 0 &&
                             (render_px >= 3500000 || rt_scene.enabled()));
    const bool heavy_samples = (tdr.smooth_gpu_ms >= 100.0) || cold_heavy;
    if ((heavy_samples && tdr.submits_since_sync >= 4) || since_ms >= budget_ms) {
      GPU_finish();
      tdr.submits_since_sync = 0;
      const double after_finish = BLI_time_now_seconds();
      if (tdr.engine != nullptr && RE_engine_test_break(tdr.engine)) {
        tdr.aborted = true;
        tdr.last_sync_time = after_finish;
        return;
      }
      const double burst_ms = (tdr.last_sync_time > 0.0) ?
                                  ((after_finish - tdr.last_sync_time) * 1000.0) :
                                  0.0;
      if (burst_ms >= budget_ms) {
        const int yield_ms = (tdr.pacing_mode == SCE_EEVEE_TDR_PACING_ADAPTIVE) ?
                                 int(math::clamp(burst_ms * 0.15, 10.0, 25.0)) :
                                 15;
        const double y0 = BLI_time_now_seconds();
        BLI_time_sleep_ms(yield_ms);
        tdr.sample_yield_ms += (BLI_time_now_seconds() - y0) * 1000.0;
        tdr.last_sync_time = BLI_time_now_seconds();
      }
    }
  }
}

int Instance::tdr_rt_band_count(int2 trace_extent) const
{
  if (!tdr.enabled) {
    return 1;
  }
  if (tdr.rt_bands != 0) {
    return tdr.rt_bands;
  }
  const int64_t px = int64_t(math::max(trace_extent.x, 1)) * int64_t(math::max(trace_extent.y, 1));
  if (px <= 2500000) { /* Up to ~1080p: single dispatch is fast, avoid band overhead. */
    return 1;
  }
  if (px <= 5000000) { /* ~1440p. */
    return 2;
  }
  if (px <= 10000000) { /* ~4K UHD. */
    return 4;
  }
  return 8; /* 6K / 8K (16 bands available manually). */
}

void Instance::tdr_submit_banded(PassSimple &ps,
                                 View &view,
                                 int3 &dispatch,
                                 int &band_y,
                                 int2 extent,
                                 int group_size,
                                 int min_bands)
{
  const int3 full_dispatch = int3(math::divide_ceil(extent, int2(group_size)), 1);
  const int base_bands = tdr_rt_band_count(extent);
  const int target_bands = tdr.enabled ? math::max(base_bands, math::max(min_bands, 1)) : 1;
  const int band_count = math::min(target_bands, math::max(full_dispatch.y, 1));
  band_y = 0;
  dispatch = full_dispatch;
  if (tdr.aborted) {
    return;
  }
  if (band_count <= 1) {
    manager->submit(ps, view);
    return;
  }
  const int groups_per_band = (full_dispatch.y + band_count - 1) / band_count;
  for (int g0 = 0; g0 < full_dispatch.y; g0 += groups_per_band) {
    if (tdr.aborted) {
      break;
    }
    band_y = g0 * group_size;
    dispatch = int3(full_dispatch.x, math::min(groups_per_band, full_dispatch.y - g0), 1);
    manager->submit(ps, view);
    /* Drain GPU + yield brief DWM breather between bands so no single RT burst stalls the OS.
     * For heavy 1440p/4K/8K viewport passes (band_count > 1), flush every band directly instead
     * of coalescing through the 6-split viewport batcher. */
    if (tdr.viewport_light_tdr) {
      tdr.viewport_splits_since_flush = 0;
      tdr.last_viewport_flush_time = BLI_time_now_seconds();
      GPU_flush();
    }
    else if (tdr.split_passes) {
      tdr_split_point();
    }
    else if (tdr.gpu_wait) {
      GPU_finish();
    }
    else {
      GPU_flush();
    }
  }
  band_y = 0;
  dispatch = full_dispatch;
}

void Instance::render_read_preview(RenderEngine *engine,
                                   RenderLayer *render_layer,
                                   const char *view_name)
{
  RenderPass *rp = RE_pass_find_by_name(render_layer, RE_PASSNAME_COMBINED, view_name);
  RenderResult *rr = engine->fullresult.last();
  if (rp == nullptr || rr == nullptr) {
    return;
  }
  float *result = film.read_pass(EEVEE_RENDER_PASS_COMBINED, 0);
  if (result == nullptr) {
    return;
  }
  BLI_mutex_lock(&render->update_render_passes_mutex);
  RE_pass_set_buffer_data(rp, result);
  BLI_mutex_unlock(&render->update_render_passes_mutex);
  RE_engine_update_result(engine, rr);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Interface
 * \{ */

void Instance::render_frame(RenderEngine *engine, RenderLayer *render_layer, const char *view_name)
{
  auto release_rt_and_anim_history = [&]() {
    rtao.free_history();
    rt_shadows.free_history();
    if (anim_history_swapped_in) {
      anim_history_cache().free_all();
      anim_history_swapped_in = false;
    }
    rtgi.free_history();
    rtr.free_history();
    rtdi.free_history();
    rt_scene.free_render_buffers();
    dlss_rr.release_f12_feature();
    GPU_render_step(true);
  };

  skip_render_ = skip_render_ || !is_loaded(needed_shaders);

  if (skip_render_) {
    if (!info_.empty()) {
      RE_engine_set_error_message(engine, info_.c_str());
      info_ = "";
    }
    motion_blur.restore_initial_frame();
    release_rt_and_anim_history();
    DRW_post_process_end_view();
    return;
  }

  DebugScope debug_scope(debug_scope_render_frame, "EEVEE.render_frame");

  const bool use_tdr = tdr.enabled;
  tdr.engine = engine;
  tdr.aborted = false;
  tdr.smooth_gpu_ms = 0.0;
  tdr.completed_samples = 0;

#ifdef _WIN32
  /* Lower render worker thread priority during interactive TDR renders so Windows UI, mouse,
   * audio, and Blender's main UI thread never starve on CPU. */
  struct ScopedBelowNormalPriority {
    HANDLE thr = nullptr;
    int prev_prio = THREAD_PRIORITY_NORMAL;
    bool changed = false;
    explicit ScopedBelowNormalPriority(bool enable)
    {
      if (enable) {
        thr = GetCurrentThread();
        prev_prio = GetThreadPriority(thr);
        if (prev_prio != THREAD_PRIORITY_ERROR_RETURN && prev_prio > THREAD_PRIORITY_BELOW_NORMAL)
        {
          changed = SetThreadPriority(thr, THREAD_PRIORITY_BELOW_NORMAL) != 0;
        }
      }
    }
    ~ScopedBelowNormalPriority()
    {
      if (changed && thr != nullptr) {
        SetThreadPriority(thr, prev_prio);
      }
    }
  } prio_guard(use_tdr && !G.background);
#endif

  double start_time = BLI_time_now_seconds();
  double last_preview_time = start_time;
  const int2 display_extent = film.display_extent_get();
  const int64_t display_px = int64_t(display_extent.x) * int64_t(display_extent.y);
  /* Readback of large frames is expensive; keep preview updates crisp without stalling GPU. */
  const double preview_interval = (display_px > 8300000) ? 6.0 : 3.0;
  bool cancelled = false;
  int completed_samples = 0;
  double smooth_sample_ms = 0.0;

  while (!sampling.finished()) {
    if ((use_tdr && tdr.aborted) || (engine != nullptr && RE_engine_test_break(engine))) {
      cancelled = true;
      break;
    }

    const double sample_start = BLI_time_now_seconds();
    tdr.last_sync_time = sample_start;
    tdr.sample_yield_ms = 0.0;
    tdr.submits_since_sync = 0;
    const bool use_work_in_flight = !(use_tdr && tdr.gpu_wait);
    if (use_work_in_flight) {
      samples_in_flight->begin_work();
    }
    this->render_sample();

    if (!use_tdr && ((sampling.sample_index() == 1) || ((sampling.sample_index() % 25) == 0) ||
                     sampling.finished()))
    {
      /* TODO: Use `fmt`. */
      std::string re_info = "Rendering " + std::to_string(sampling.sample_index()) + " / " +
                            std::to_string(sampling.sample_count()) + " samples";
      RE_engine_update_stats(engine, nullptr, re_info.c_str());
    }

    if (use_work_in_flight) {
      samples_in_flight->end_work();
    }
    GPU_render_step();
    if (use_tdr && tdr.gpu_wait) {
      /* Pipeline fast samples (<45 ms) by skipping synchronous GPU_finish() on odd samples
       * while keeping GPU_flush() inside GPU_render_step() so command buffers stay bounded. */
      const bool skip_sync = (completed_samples >= 2 && tdr.smooth_gpu_ms > 0.0 &&
                              tdr.smooth_gpu_ms < 45.0 && !sampling.finished() &&
                              (completed_samples & 1) == 1);
      if (!skip_sync) {
        GPU_finish();
      }
    }
    sampling.update_time();

    if (use_tdr && tdr.aborted) {
      cancelled = true;
      break;
    }
    completed_samples++;
    tdr.completed_samples = completed_samples;

    if (use_tdr) {
      const double total_sample_ms = (BLI_time_now_seconds() - sample_start) * 1000.0;
      const double gpu_work_ms = std::max(0.0, total_sample_ms - tdr.sample_yield_ms);
      smooth_sample_ms = (smooth_sample_ms <= 0.0) ?
                             total_sample_ms :
                             (smooth_sample_ms * 0.7 + total_sample_ms * 0.3);
      /* Skip sample #1 (often includes one-time probe bake / cold cache) when tracking steady-state
       * GPU sample cost for mid-sample TDR splitting. */
      if (completed_samples >= 2) {
        tdr.smooth_gpu_ms = (tdr.smooth_gpu_ms <= 0.0) ?
                                gpu_work_ms :
                                (tdr.smooth_gpu_ms * 0.7 + gpu_work_ms * 0.3);
      }

      int delay_ms = 0;
      if (tdr.pacing_mode == SCE_EEVEE_TDR_PACING_FIXED) {
        delay_ms = tdr.delay_ms;
      }
      else if (tdr.pacing_mode == SCE_EEVEE_TDR_PACING_ADAPTIVE && gpu_work_ms >= 90.0) {
        delay_ms = int(math::clamp(gpu_work_ms * 0.12, 12.0, 50.0));
      }

      const int done = completed_samples;
      const int total = int(std::max<uint64_t>(uint64_t(sampling.sample_count()), 1));
      const double eta = double(math::max(total - done, 0)) * (smooth_sample_ms + delay_ms) /
                         1000.0;
      const std::string re_info = fmt::format(
          "Rendering {} / {} samples | {:.0f} ms GPU (+{:.0f} ms yield) | TDR Shield ({} bands) | ETA {:.0f}s",
          done,
          total,
          gpu_work_ms,
          tdr.sample_yield_ms + delay_ms,
          tdr_rt_band_count(film.render_extent_get()),
          eta);
      RE_engine_update_stats(engine, nullptr, re_info.c_str());
      RE_engine_update_progress(engine, float(done) / float(total));

      if (tdr.live_preview && !sampling.finished()) {
        const double now = BLI_time_now_seconds();
        if (done == 1 || (done + 2 < total && (now - last_preview_time) >= preview_interval)) {
          this->render_read_preview(engine, render_layer, view_name);
          last_preview_time = BLI_time_now_seconds();
        }
      }

      /* Release render GPU context while sleeping so Blender's UI / Image Editor redraws freely
       * and Windows DWM gets completely uncontended GPU time. */
      if (delay_ms > 0 && !sampling.finished()) {
        const bool release_ctx = !G.background && !BLI_thread_is_main() && render != nullptr &&
                                 render->re != nullptr;
        if (release_ctx) {
          DRW_render_context_disable(render->re);
        }
        while (delay_ms > 0) {
          const int slice = math::min(delay_ms, 10);
          BLI_time_sleep_ms(slice);
          delay_ms -= slice;
          if (RE_engine_test_break(engine)) {
            tdr.aborted = true;
            break;
          }
        }
        if (release_ctx) {
          DRW_render_context_enable(render->re);
        }
      }
    }

#if 0
    /* TODO(fclem) print progression. */
    RE_engine_update_progress(engine, float(sampling.sample_index()) / float(sampling.sample_count()));
    /* TODO(fclem): Does not currently work. But would be better to just display to 2D view like
     * cycles does. */
    if (G.background == false && first_read) {
      /* Allow to preview the first sample. */
      /* TODO(fclem): Might want to not do this during animation render to avoid too much stall. */
      this->render_read_result(render_layer, view_name);
      first_read = false;
      DRW_render_context_disable(render->re);
      /* Allow the 2D viewport to grab the ticket mutex to display the render. */
      DRW_render_context_enable(render->re);
    }
#endif
  }

  if (cancelled) {
    tdr.engine = nullptr;
    motion_blur.restore_initial_frame();
    if (!tdr.keep_partial || completed_samples == 0) {
      release_rt_and_anim_history();
      DRW_post_process_end_view();
      return;
    }
    CLOG_INFO(&Instance::log,
              "Render cancelled, keeping %d accumulated samples.",
              completed_samples);
  }
  tdr.engine = nullptr;
  motion_blur.restore_initial_frame();

  /* Release persistent RT temporal/ReSTIR history buffers before cryptomatte sort, final
   * readback, and Compositor. During F12 animations with temporal RT/DLSS-RR, swap them back
   * into the cross-frame cache so frame N+1 reuses history without wiping between frames. */
  rtao.free_history();
  rt_shadows.free_history();
  if (!cancelled && anim_history_swapped_in && is_f12_animation_with_temporal()) {
    EEVEEAnimationHistoryCache &cache = anim_history_cache();
    rt_scene.swap_anim_history(cache.rt_scene);
    dlss_rr.swap_anim_history(cache.dlss_rr);
    rtdi.swap_anim_history(cache.rtdi);
    rtgi.swap_anim_history(cache.rtgi);
    rtr.swap_anim_history(cache.rtr);
    cache.valid = true;
    cache.scene_uid = scene->id.session_uid;
    cache.camera = camera_orig_object;
    cache.last_cfra = scene->r.cfra;
    cache.extent = film.render_extent_get();
    extract_camera_pose(camera_eval_object,
                        cache.is_persp,
                        cache.proj_scale,
                        cache.cam_pos,
                        cache.cam_fwd,
                        cache.cam_up);
    cache.cam_persmat = camera.data_get().persmat;
    anim_history_swapped_in = false;
  }
  else {
    if (anim_history_swapped_in) {
      anim_history_cache().free_all();
      anim_history_swapped_in = false;
    }
    rtgi.free_history();
    rtr.free_history();
    rtdi.free_history();
    rt_scene.free_render_buffers();
    dlss_rr.release_f12_feature();
  }
  GPU_render_step(true);

  this->film.cryptomatte_sort();

  this->render_read_result(render_layer, view_name);
  DRW_post_process_end_view();

  if (!is_viewport()) {
    double time_elapsed = BLI_time_now_seconds() - start_time;
    std::string message = fmt::format(
        "Rendered {} samples in {:.6f} seconds", sampling.sample_index(), time_elapsed);
    CLOG_INFO(&Instance::log, "%s", message.c_str());
  }

  if (!info_.empty()) {
    RE_engine_set_error_message(
        engine, RPT_("Errors during render. See the System Console for more info."));
    printf("%s", info_.c_str());
    info_ = "";
  }
}

void Instance::draw_viewport()
{
  if (skip_render_ || !is_loaded(needed_shaders)) {
    DefaultFramebufferList *dfbl = draw_ctx->viewport_framebuffer_list_get();
    GPU_framebuffer_clear_color_depth(dfbl->default_fb, double4(0.0), 1.0f);
    if (!is_loaded(needed_shaders & ~WORLD_SHADERS)) {
      info_append_i18n("Compiling EEVEE engine shaders");
      DRW_viewport_request_redraw();
    }
    /* Do not swap if the velocity module didn't go through a full sync cycle. */
    if (!is_loaded(needed_shaders)) {
      /* The velocity module can reference some gpu::Batch. Calling this function
       * make sure we release these references and don't de-reference them later as
       * they might have been freed. */
      velocity.step_swap();
    }
    return;
  }

  render_sample();
  velocity.step_swap();

  if (is_viewport_compositor_used) {
    this->film.write_viewport_compositor_passes();
  }

  /* Do not request redraw during viewport animation to lock the frame-rate to the animation
   * playback rate. This is in order to preserve motion blur aspect and also to avoid TAA reset
   * that can show flickering. */
  if (!sampling.finished_viewport() && !is_playback) {
    DRW_viewport_request_redraw();
  }

  if (vg.pending_auto_builds() > 0) {
    info_append_i18n("Building Virtual Geometry ({} remaining)", vg.pending_auto_builds());
    DRW_viewport_request_redraw();
  }

  if (materials.queued_shaders_count > 0 || materials.queued_textures_count > 0) {
    if (materials.queued_textures_count > 0) {
      info_append_i18n("Loading textures ({} remaining)", materials.queued_textures_count);
    }
    if (materials.queued_shaders_count > 0) {
      info_append_i18n("Compiling shaders ({} remaining)", materials.queued_shaders_count);
      if (GPU_backend_get_type() == GPU_BACKEND_OPENGL && !GPU_use_subprocess_compilation() &&
          /* Only recommend subprocesses when there is known gain. */
          (GPU_type_matches(GPU_DEVICE_NVIDIA, GPU_OS_ANY, GPU_DRIVER_ANY) ||
           GPU_type_matches(GPU_DEVICE_INTEL, GPU_OS_WIN, GPU_DRIVER_ANY) ||
           GPU_type_matches(GPU_DEVICE_ATI, GPU_OS_ANY, GPU_DRIVER_OFFICIAL)))
      {
        info_append_i18n(
            "Setting Preferences > System > Shader Compilation Method to Subprocess might improve "
            "compilation time.");
      }
    }
    DRW_viewport_request_redraw();
  }
  else if (materials.queued_optimize_shaders_count > 0) {
    info_append_i18n("Optimizing shaders ({} remaining)", materials.queued_optimize_shaders_count);
  }
}

void Instance::draw_viewport_image_render()
{
  if (skip_render_) {
    return;
  }

  do {
    /* Render at least once to blit the finished image. */
    samples_in_flight->begin_work();
    this->render_sample();
    samples_in_flight->end_work();
    sampling.update_time();
  } while (!sampling.finished_viewport());
  velocity.step_swap();

  if (is_viewport_compositor_used) {
    this->film.write_viewport_compositor_passes();
  }
}

void Instance::draw(Manager & /*manager*/)
{
  if (is_viewport_image_render) {
    draw_viewport_image_render();
  }
  else {
    draw_viewport();
  }
  STRNCPY(info, info_get());
  DefaultFramebufferList *dfbl = draw_ctx->viewport_framebuffer_list_get();
  GPU_framebuffer_viewport_reset(dfbl->default_fb);
}

void Instance::store_metadata(RenderResult *render_result)
{
  if (skip_render_) {
    return;
  }
  cryptomatte.store_metadata(render_result);
}

void Instance::update_passes(RenderEngine *engine, Scene *scene, ViewLayer *view_layer)
{
  RE_engine_register_pass(engine, scene, view_layer, RE_PASSNAME_COMBINED, 4, "RGBA", SOCK_RGBA);

#define CHECK_PASS_LEGACY(name, type, channels, chanid) \
  if (view_layer->passflag & (SCE_PASS_##name)) { \
    RE_engine_register_pass( \
        engine, scene, view_layer, RE_PASSNAME_##name, channels, chanid, type); \
  } \
  ((void)0)
#define CHECK_PASS_EEVEE(name, type, channels, chanid) \
  if (view_layer->eevee.render_passes & (EEVEE_RENDER_PASS_##name)) { \
    RE_engine_register_pass( \
        engine, scene, view_layer, RE_PASSNAME_##name, channels, chanid, type); \
  } \
  ((void)0)
#define CHECK_PASS_DENOISING(name, type, channels, chanid) \
  if (view_layer->eevee.denoising_pass_flags & (EEVEE_DENOISING_PASS_STORE)) { \
    RE_engine_register_pass( \
        engine, scene, view_layer, RE_PASSNAME_##name, channels, chanid, type); \
  } \
  ((void)0)

  CHECK_PASS_LEGACY(DEPTH, SOCK_FLOAT, 1, "Z");
  CHECK_PASS_LEGACY(MIST, SOCK_FLOAT, 1, "Z");
  CHECK_PASS_LEGACY(NORMAL, SOCK_VECTOR, 3, "XYZ");
  CHECK_PASS_LEGACY(POSITION, SOCK_VECTOR, 3, "XYZ");
  CHECK_PASS_LEGACY(VECTOR, SOCK_VECTOR, 4, "XYZW");
  CHECK_PASS_LEGACY(DIFFUSE_DIRECT, SOCK_RGBA, 3, "RGB");
  CHECK_PASS_LEGACY(DIFFUSE_COLOR, SOCK_RGBA, 3, "RGB");
  CHECK_PASS_LEGACY(GLOSSY_DIRECT, SOCK_RGBA, 3, "RGB");
  CHECK_PASS_LEGACY(GLOSSY_COLOR, SOCK_RGBA, 3, "RGB");
  CHECK_PASS_EEVEE(VOLUME_LIGHT, SOCK_RGBA, 3, "RGB");
  CHECK_PASS_LEGACY(EMIT, SOCK_RGBA, 3, "RGB");
  CHECK_PASS_LEGACY(ENVIRONMENT, SOCK_RGBA, 3, "RGB");
  CHECK_PASS_LEGACY(SHADOW, SOCK_RGBA, 3, "RGB");
  CHECK_PASS_LEGACY(AO, SOCK_RGBA, 3, "RGB");
  CHECK_PASS_EEVEE(TRANSPARENT, SOCK_RGBA, 4, "RGBA");
  CHECK_PASS_DENOISING(DENOISING_DEPTH, SOCK_FLOAT, 1, "X");
  CHECK_PASS_DENOISING(DENOISING_NORMAL, SOCK_VECTOR, 3, "XYZ");
  CHECK_PASS_DENOISING(DENOISING_ROUGHNESS, SOCK_FLOAT, 1, "X");
  CHECK_PASS_DENOISING(DENOISING_DIFFUSE_ALBEDO, SOCK_RGBA, 3, "RGB");
  CHECK_PASS_DENOISING(DENOISING_SPECULAR_ALBEDO, SOCK_RGBA, 3, "RGB");

  for (ViewLayerAOV &aov : view_layer->aovs) {
    if ((aov.flag & AOV_CONFLICT) != 0) {
      continue;
    }
    switch (aov.type) {
      case AOV_TYPE_COLOR:
        RE_engine_register_pass(engine, scene, view_layer, aov.name, 4, "RGBA", SOCK_RGBA);
        break;
      case AOV_TYPE_VALUE:
        RE_engine_register_pass(engine, scene, view_layer, aov.name, 1, "X", SOCK_FLOAT);
        break;
      default:
        break;
    }
  }

  /* NOTE: Name channels lowercase `rgba` so that compression rules check in OpenEXR DWA code uses
   * lossless compression. Reportedly this naming is the only one which works good from the
   * interoperability point of view. Using `xyzw` naming is not portable. */
  auto register_cryptomatte_passes = [&](eViewLayerCryptomatteFlags cryptomatte_layer,
                                         eViewLayerEEVEEPassType eevee_pass) {
    if (view_layer->cryptomatte_flag & cryptomatte_layer) {
      for (const std::string &pass_name : Film::pass_to_render_pass_names(eevee_pass, view_layer))
      {
        RE_engine_register_pass(
            engine, scene, view_layer, pass_name.c_str(), 4, "rgba", SOCK_RGBA);
      }
    }
  };
  register_cryptomatte_passes(VIEW_LAYER_CRYPTOMATTE_OBJECT, EEVEE_RENDER_PASS_CRYPTOMATTE_OBJECT);
  register_cryptomatte_passes(VIEW_LAYER_CRYPTOMATTE_ASSET, EEVEE_RENDER_PASS_CRYPTOMATTE_ASSET);
  register_cryptomatte_passes(VIEW_LAYER_CRYPTOMATTE_MATERIAL,
                              EEVEE_RENDER_PASS_CRYPTOMATTE_MATERIAL);
}

void Instance::light_bake_irradiance(
    Object &probe,
    FunctionRef<void()> context_enable,
    FunctionRef<void()> context_disable,
    FunctionRef<bool()> stop,
    FunctionRef<void(LightProbeGridCacheFrame *, float progress)> result_update)
{
  BLI_assert(is_baking());

  DRWContext draw_ctx(DRWContext::CUSTOM, depsgraph);
  this->draw_ctx = &draw_ctx;

  auto custom_pipeline_wrapper = [&](FunctionRef<void()> callback) {
    context_enable();
    DRW_custom_pipeline_begin(draw_ctx, depsgraph);
    callback();
    DRW_custom_pipeline_end(draw_ctx);
    context_disable();
  };

  auto context_wrapper = [&](FunctionRef<void()> callback) {
    context_enable();
    callback();
    context_disable();
  };

  volume_probes.bake.init(probe);

  custom_pipeline_wrapper([&]() {
    drw_debug_clear();
    this->render_sync();
    while ((materials.queued_shaders_count > 0) || (materials.queued_textures_count > 0)) {
      GPU_pass_cache_wait_for_all();
      /** WORKAROUND: Re-sync now that all shaders are compiled. */
      /* This may need to happen more than once, since actual materials may require more passes
       * (eg. volume ones) than the fallback material used for queued passes. */
      /* TODO(@pragma37): There seems to be an issue where multiple `step_object_sync` calls on the
       * same step can cause mismatching `has_motion` values between sync. */
      render_sync();
    }
    /* Sampling module needs to be initialized to computing lighting. */
    sampling.init(probe);
    sampling.step();
    uniform_data.push_update();

    {
      /* Critical section. Potential gpu::Shader concurrent usage. */
      DRW_submission_start();

      DebugScope debug_scope(debug_scope_irradiance_setup, "EEVEE.irradiance_setup");

      capture_view.render_world();

      volume_probes.bake.surfels_create(probe);

      if (volume_probes.bake.should_break()) {
        DRW_submission_end();
        return;
      }

      volume_probes.bake.surfels_lights_eval();

      volume_probes.bake.clusters_build();
      volume_probes.bake.irradiance_offset();

      DRW_submission_end();
    }

    /* Avoid big setup job to be queued with the sampling commands. */
    GPU_flush();
  });

  if (volume_probes.bake.should_break()) {
    return;
  }

  sampling.init(probe);

  /* Start with 1 sample and progressively ramp up. */
  float time_per_sample_ms_smooth = 16.0f;
  double last_update_timestamp = BLI_time_now_seconds();
  while (!sampling.finished()) {
    context_wrapper([&]() {
      DebugScope debug_scope(debug_scope_irradiance_sample, "EEVEE.irradiance_sample");

      int remaining_samples = sampling.sample_count() - sampling.sample_index();
      /* In background mode, assume we don't need as much interactivity. */
      int time_budget_ms = G.background ? 32 : 16;
      /* Batch ray cast. Avoids too much overhead of the context switch. */
      int sample_count_in_batch = ceilf(time_budget_ms / max(0.1f, time_per_sample_ms_smooth));
      /* Avoid batching too many rays, keep system responsive in case of bad values. */
      sample_count_in_batch = std::min({32, sample_count_in_batch, remaining_samples});

      CLOG_INFO(&Instance::log, "IrradianceBake: Casting %d rays.", sample_count_in_batch);

      double time_it_begin_ms = BLI_time_now_seconds() * 1000.0;
      for (int i = 0; i < sample_count_in_batch && !sampling.finished(); i++) {
        sampling.step();
        {
          /* Critical section. Potential gpu::Shader concurrent usage. */
          DRW_submission_start();

          volume_probes.bake.raylists_build();
          volume_probes.bake.propagate_light();
          volume_probes.bake.irradiance_capture();

          DRW_submission_end();
        }
      };
      /* We use GPU_finish to take into account the GPU processing time. */
      /* TODO(fclem): Could use timer queries to keep pipelining of GPU commands if that become a
       * real bottleneck. */
      GPU_finish();
      double time_it_end_ms = BLI_time_now_seconds() * 1000.0;

      float time_per_sample_ms = float(time_it_end_ms - time_it_begin_ms) / sample_count_in_batch;
      /* Exponential average. */
      time_per_sample_ms_smooth = interpolate(time_per_sample_ms_smooth, time_per_sample_ms, 0.7f);

      if (sampling.finished()) {
        result_update(volume_probes.bake.read_result_packed(), 1.0f);
      }
      else {
        double time_since_last_update_ms = BLI_time_now_seconds() - last_update_timestamp;
        /* Only readback every 1 second. This readback is relatively expensive. */
        if (time_since_last_update_ms > 1.0) {
          float progress = sampling.sample_index() / float(sampling.sample_count());
          result_update(volume_probes.bake.read_result_unpacked(), progress);
          last_update_timestamp = BLI_time_now_seconds();
        }
      }
    });

    if (stop()) {
      return;
    }
  }
}

/** \} */

}  // namespace blender::eevee
