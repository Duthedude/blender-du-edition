/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * A view is either:
 * - The entire main view.
 * - A fragment of the main view (for panoramic projections).
 * - A shadow map view.
 * - A light-probe view (either planar, cube-map, irradiance grid).
 *
 * A pass is a container for scene data. It is view agnostic but has specific logic depending on
 * its type. Passes are shared between views.
 */

#include "DRW_render.hh"

#include "draw_common.hh"

#include "GPU_debug.hh"
#include "GPU_texture.hh"

#include "du_core_fx/du_core_host.hh"
#include "du_core_fx/du_core_host.hh"
#include "eevee_instance.hh"

#include "eevee_view.hh"

namespace blender::eevee {

/* -------------------------------------------------------------------- */
/** \name ShadingView
 * \{ */

void ShadingView::init() {}

void ShadingView::sync()
{
  output_extent_ = inst_.film.render_extent_get();
  extent_ = inst_.dlss_rr.is_upscaling() ?
                inst_.dlss_rr.scaled_render_extent(output_extent_) :
                output_extent_;
  const CameraData &cam = inst_.camera.data_get();

  if (inst_.camera.is_panoramic()) {
    is_enabled_ = (cam.panoramic_view_mask & (1u << uint(face_id_))) != 0u;
  }
  else {
    /* Only enable -Z view. */
    is_enabled_ = (face_id_ == PANORAMIC_FACE_NEG_Z);
  }

  if (!is_enabled_) {
    return;
  }

  /* Create views. */
  float4x4 viewmat, winmat;
  if (inst_.camera.is_panoramic()) {
    /* panoramic_view_overscan has included the 5% overscan (see Camera::sync). */
    float side = cam.clip_near * cam.panoramic_view_overscan;
    if (face_id_ == PANORAMIC_FACE_NEG_Z) {
      side *= cam.panoramic_front_face_extent;
    }
    float near = cam.clip_near;
    float far = cam.clip_far;
    winmat = math::projection::perspective(-side, side, -side, side, near, far);
    viewmat = face_matrix_ * cam.viewmat;
  }
  else {
    viewmat = cam.viewmat;
    winmat = cam.winmat;
  }

  main_view_.sync(viewmat, winmat);

  inst_.uniform_data.pipeline.is_main_view_inverted = main_view_.is_inverted();
}

void ShadingView::render()
{
  if (!is_enabled_) {
    return;
  }

  update_view();
  inst_.shadows.set_view(render_view_, extent_);
  inst_.volume.set_view(main_view_, extent_);
  inst_.visual_env.set_view(render_view_, extent_);
  inst_.visual_env.render_cloud_shadows(render_view_);
  inst_.visual_env.render_cloud_refl(render_view_, false);
  inst_.perf_volumetric.set_view(render_view_, extent_);
  inst_.uniform_data.data.push_update();
  /* Need to be set early for planar probe rendering (if using ray-cast node) and ray-cast nodes in
   * deferred / forward pipelines. */
  inst_.raytracing.thickness_parameters_setup(render_view_.winmat(), extent_);
  inst_.uniform_data.raytrace.push_update();

  GPU_debug_group_begin(name_);

  /* Needs to be before anything else because it query its own gbuffer. */
  inst_.planar_probes.set_view(render_view_, extent_);

  /* Hand off gsplat compute workload for the current view before draws. */
  DRW_gsplat_ensure_radiance(*inst_.manager, render_view_);

  RenderBuffers &rbufs = inst_.render_buffers;
  rbufs.acquire(extent_);

  combined_fb_.ensure(GPU_ATTACHMENT_TEXTURE(rbufs.depth_tx),
                      GPU_ATTACHMENT_TEXTURE(rbufs.combined_tx));

  const bool with_raycast = inst_.pipelines.has_raycast;
  const bool with_object_id = with_raycast || !inst_.uniform_data.decal_projectors.is_empty() ||
                              inst_.edge_fusion.enabled() || inst_.custom_passes.needs_gbuffer() ||
                              inst_.vg.has_instances();
  const bool with_prepass_normal = with_object_id || inst_.edge_detection.enabled() ||
                                   inst_.rtao.enabled() || inst_.ssao.enabled() ||
                                   inst_.rt_shadows.enabled() || inst_.rtdi.enabled() ||
                                   inst_.rtr.enabled() || inst_.ssr.enabled() ||
                                   inst_.rtgi.enabled() || inst_.dlss_rr.enabled();
  prepass_fb_.ensure(
      GPU_ATTACHMENT_TEXTURE(rbufs.depth_tx),
      with_prepass_normal ? GPU_ATTACHMENT_TEXTURE(rbufs.prepass_normal_tx) : GPU_ATTACHMENT_NONE,
      with_object_id ? GPU_ATTACHMENT_TEXTURE(rbufs.object_id_tx) : GPU_ATTACHMENT_NONE,
      GPU_ATTACHMENT_TEXTURE(rbufs.vector_tx));

  decal_depth_fb_.ensure(GPU_ATTACHMENT_TEXTURE(rbufs.depth_tx));

  GBuffer &gbuf = inst_.gbuffer;
  gbuf.acquire(extent_,
               inst_.pipelines.deferred.header_layer_count(),
               inst_.pipelines.deferred.closure_layer_count(),
               inst_.pipelines.deferred.normal_layer_count());

  gbuffer_fb_.ensure(GPU_ATTACHMENT_TEXTURE(rbufs.depth_tx),
                     GPU_ATTACHMENT_TEXTURE(rbufs.combined_tx),
                     GPU_ATTACHMENT_TEXTURE_LAYER(gbuf.header_tx.layer_view(0), 0),
                     GPU_ATTACHMENT_TEXTURE_LAYER(gbuf.normal_tx.layer_view(0), 0),
                     GPU_ATTACHMENT_TEXTURE_LAYER(gbuf.closure_tx.layer_view(0), 0),
                     GPU_ATTACHMENT_TEXTURE_LAYER(gbuf.closure_tx.layer_view(1), 0));

  /* If camera has any motion, compute motion vector in the film pass. Otherwise, we avoid float
   * precision issue by setting the motion of all static geometry to 0. */
  /* TODO: Clear using GPU_framebuffer. */
  float4 clear_velocity = float4(inst_.velocity.camera_has_motion() ? VELOCITY_INVALID : 0.0f);
  GPU_texture_clear(rbufs.vector_tx, GPU_DATA_FLOAT, &clear_velocity);
  if (with_object_id) {
    rbufs.object_id_tx.clear(uint4(0));
  }
  if (with_prepass_normal) {
    rbufs.prepass_normal_tx.clear(float4(0.0f));
  }

  inst_.materials.render_pending_decal_alpha_bakes();

  GPU_framebuffer_bind(combined_fb_);
  /* Alpha stores transmittance. So start at 1. */
  GPU_framebuffer_clear_color_depth(
      combined_fb_, {0.0, 0.0, 0.0, 1.0}, inst_.film.depth.clear_value);
  inst_.pipelines.background.clear(render_view_);

  /* TODO(fclem): Move it after the first prepass (and hiz update) once pipeline is stabilized. */
  inst_.lights.set_view(render_view_, extent_);

  inst_.hiz_buffer.set_source(&inst_.render_buffers.depth_tx);

  inst_.volume.draw_prepass(main_view_);

  inst_.rt_scene.prepare_gpu_frame(render_view_);

  inst_.pipelines.deferred.render(main_view_,
                                  render_view_,
                                  prepass_fb_,
                                  combined_fb_,
                                  gbuffer_fb_,
                                  decal_depth_fb_,
                                  extent_,
                                  rt_buffer_opaque_,
                                  rt_buffer_refract_);

  if (inst_.vg.has_instances() && inst_.vg.debug_mode() != VG_DEBUG_OFF) {
    inst_.vg.render_debug(render_view_, extent_, rbufs.combined_tx);
  }

  inst_.pipelines.background.render(render_view_, combined_fb_);
  inst_.tdr_split_point();

  inst_.visual_env.render_pbr_sky(render_view_, extent_);
  inst_.tdr_split_point();

  inst_.visual_env.render_clouds(render_view_, extent_);
  inst_.tdr_split_point();

  inst_.edge_fusion.render(render_view_, extent_);

  if (inst_.ssr.enabled()) {
    inst_.ssr.capture_scene_color(render_view_, extent_, rbufs.combined_tx);
  }

  if (inst_.dlss_rr.enabled()) {
    if (!inst_.dlss_rr.is_upscaling()) {
      /* Guides were already packed in DeferredPipeline::render() before refraction_layer_ clears
       * gbuffer.header_tx, so evaluate native DLAA directly without repacking over cleared data. */
      gpu::Texture *out_tx = inst_.dlss_rr.evaluate_upscale(
          render_view_, extent_, extent_, rbufs.combined_tx);
      if (out_tx != nullptr && out_tx != rbufs.combined_tx) {
        GPU_texture_copy(rbufs.combined_tx, out_tx);
      }
      inst_.dlss_rr.release_frame();
    }
    inst_.rtr.release_hit_dist();
    inst_.tdr_split_point();
  }

  inst_.custom_passes.render(CustomPassStage::AFTER_OPAQUE, render_view_, extent_);

  const bool keep_gbuf_for_after_fog = inst_.edge_detection.enabled() ||
                                       inst_.custom_passes.needs_gbuffer() ||
                                       inst_.dlss_rr.enabled();
  if (!keep_gbuf_for_after_fog) {
    inst_.gbuffer.release();
  }

  inst_.volume.draw_compute(main_view_, extent_);
  inst_.tdr_split_point();

  inst_.volume.draw_resolve(main_view_);

  if (!inst_.rtao.enabled() && !inst_.ssao.enabled()) {
    inst_.ambient_occlusion.render_pass(render_view_);
  }

  inst_.pipelines.forward.render(
      render_view_, rbufs.depth_tx, prepass_fb_, transparent_fb_, combined_fb_, extent_);
  inst_.tdr_split_point();

  inst_.visual_env.render_fog(render_view_, extent_);
  inst_.tdr_split_point();

  inst_.perf_volumetric.render(render_view_, extent_);
  inst_.tdr_split_point();

  inst_.edge_detection.render(render_view_, extent_);
  inst_.tdr_split_point();

  if (du_core_host::is_pass_debug_enabled(inst_.scene, inst_.is_image_render || inst_.is_playback))
  {
    DuFrameAuxContext dbg_aux{};
    const float4x4 winmat = render_view_.winmat();
    const float4x4 wininv = render_view_.wininv();
    const float4x4 viewmat = render_view_.viewmat();
    const float4x4 viewinv = render_view_.viewinv();
    std::memcpy(dbg_aux.winmat, winmat.ptr(), sizeof(dbg_aux.winmat));
    std::memcpy(dbg_aux.wininv, wininv.ptr(), sizeof(dbg_aux.wininv));
    std::memcpy(dbg_aux.viewmat, viewmat.ptr(), sizeof(dbg_aux.viewmat));
    std::memcpy(dbg_aux.viewinv, viewinv.ptr(), sizeof(dbg_aux.viewinv));
    const float3 cam_pos = viewinv.location();
    dbg_aux.camera_pos[0] = cam_pos.x;
    dbg_aux.camera_pos[1] = cam_pos.y;
    dbg_aux.camera_pos[2] = cam_pos.z;
    dbg_aux.camera_pos[3] = (winmat[3][3] == 0.0f) ? 1.0f : 0.0f;
    dbg_aux.width = extent_.x;
    dbg_aux.height = extent_.y;
    dbg_aux.frame = inst_.scene ? inst_.scene->r.cfra : 1;
    dbg_aux.is_cycles = false;
    dbg_aux.is_image_render = inst_.is_image_render;
    dbg_aux.is_playback = inst_.is_playback;
    dbg_aux.depth_tx = reinterpret_cast<DuGpuTexture *>(
        static_cast<gpu::Texture *>(inst_.render_buffers.depth_tx));
    dbg_aux.prepass_normal_tx = reinterpret_cast<DuGpuTexture *>(
        static_cast<gpu::Texture *>(inst_.render_buffers.prepass_normal_tx));
    dbg_aux.prepass_normal_is_signed = false;
    if (inst_.gbuffer.header_tx.is_valid() && inst_.gbuffer.normal_tx.is_valid()) {
      dbg_aux.gbuf_header_tx = reinterpret_cast<DuGpuTexture *>(
          static_cast<gpu::Texture *>(inst_.gbuffer.header_tx));
      dbg_aux.gbuf_normal_tx = reinterpret_cast<DuGpuTexture *>(
          static_cast<gpu::Texture *>(inst_.gbuffer.normal_tx));
      dbg_aux.gbuf_closure_tx = reinterpret_cast<DuGpuTexture *>(
          static_cast<gpu::Texture *>(inst_.gbuffer.closure_tx));
    }
    dbg_aux.velocity_tx = reinterpret_cast<DuGpuTexture *>(
        static_cast<gpu::Texture *>(inst_.render_buffers.vector_tx));
    dbg_aux.object_id_tx = reinterpret_cast<DuGpuTexture *>(
        static_cast<gpu::Texture *>(inst_.render_buffers.object_id_tx));
    dbg_aux.opq_header_tx = reinterpret_cast<DuGpuTexture *>(
        inst_.custom_passes.opaque_header_ptr());
    dbg_aux.opq_normal_tx = reinterpret_cast<DuGpuTexture *>(
        inst_.custom_passes.opaque_normal_ptr());
    gpu::Texture *bent_dbg_tx = inst_.rtao.enabled() ?
                                    *inst_.rtao.resolved_bent_tx() :
                                    (inst_.ssao.enabled() ? *inst_.ssao.resolved_bent_tx() :
                                                            nullptr);
    dbg_aux.bent_normal_tx = reinterpret_cast<DuGpuTexture *>(bent_dbg_tx);
    du_core_host::capture_eevee_debug_aov(inst_.scene, &dbg_aux, extent_.x, extent_.y);
  }
  inst_.rtao.release_frame();
  inst_.ssao.release_frame();

  inst_.custom_passes.render(CustomPassStage::AFTER_FOG, render_view_, extent_);

  if (keep_gbuf_for_after_fog) {
    inst_.custom_passes.release_opaque_gbuffer();
    inst_.gbuffer.release();
  }

  inst_.lights.shape_display_draw(render_view_, combined_fb_);

  inst_.lights.debug_draw(render_view_, combined_fb_);
  inst_.hiz_buffer.debug_draw(render_view_, combined_fb_);
  inst_.shadows.debug_draw(render_view_, combined_fb_);
  inst_.volume_probes.viewport_draw(render_view_, combined_fb_);
  inst_.sphere_probes.viewport_draw(render_view_, combined_fb_);
  inst_.planar_probes.viewport_draw(render_view_, combined_fb_);

  gpu::Texture *combined_final_tx = render_postfx(rbufs.combined_tx);
  inst_.tdr_split_point();
  const bool dlss_upscale = inst_.dlss_rr.is_upscaling();
  if (dlss_upscale) {
    combined_final_tx = inst_.dlss_rr.evaluate_upscale(
        render_view_, extent_, output_extent_, combined_final_tx);
  }
  inst_.custom_passes.render(
      CustomPassStage::POST_FX, render_view_, output_extent_, combined_final_tx);
  if (!inst_.tdr.aborted) {
    inst_.film.accumulate(jitter_view_, combined_final_tx);
  }
  if (dlss_upscale) {
    inst_.dlss_rr.release_frame();
  }

  rbufs.release();
  postfx_tx_.release();

  GPU_debug_group_end();
}

gpu::Texture *ShadingView::render_postfx(gpu::Texture *input_tx)
{
  const bool do_static_mbv = du_core_host::has_active_motion_blur_volumes(inst_.scene,
                                                                          inst_.depsgraph);
  if (!inst_.depth_of_field.postfx_enabled() && !inst_.motion_blur.postfx_enabled() &&
      !do_static_mbv)
  {
    return input_tx;
  }
  postfx_tx_.acquire_2d(extent_, gpu::TextureFormat::SFLOAT_16_16_16_16);

  /* Fix a sync bug on AMD + Mesa when volume + motion blur create artifacts
   * except if there is a clear event between them. */
  if (inst_.volume.enabled() && inst_.motion_blur.postfx_enabled() &&
      !inst_.depth_of_field.postfx_enabled() &&
      GPU_type_matches_ex(GPU_DEVICE_ATI, GPU_OS_UNIX, GPU_DRIVER_OFFICIAL, GPU_BACKEND_OPENGL))
  {
    postfx_tx_.clear(float4(0.0f));
  }

  gpu::Texture *output_tx = postfx_tx_;

  /* Swapping is done internally. Actual output is set to the next input. */
  inst_.motion_blur.render(render_view_, &input_tx, &output_tx);
  if (do_static_mbv) {
    du_core_host::apply_static_motion_blur(inst_.depsgraph,
                                           inst_.scene,
                                           input_tx,
                                           static_cast<gpu::Texture *>(
                                               inst_.render_buffers.depth_tx),
                                           render_view_.winmat().base_ptr(),
                                           render_view_.viewmat().base_ptr(),
                                           render_view_.viewinv().base_ptr(),
                                           extent_.x,
                                           extent_.y);
  }
  inst_.depth_of_field.render(render_view_, &input_tx, &output_tx, dof_buffer_);

  return input_tx;
}

void ShadingView::update_view()
{
  const Film &film = inst_.film;

  float4x4 viewmat = main_view_.viewmat();
  float4x4 winmat = main_view_.winmat();

  if (film.scaling_factor_get() > 1) {
    /* This whole section ensures that the render target pixel grid will match the film pixel grid.
     * Otherwise the weight computation inside the film accumulation will be wrong. */

    float left, right, bottom, top, near, far;
    projmat_dimensions(winmat.ptr(), &left, &right, &bottom, &top, &near, &far);
    const float2 bottom_left_with_overscan = float2(left, bottom);
    const float2 top_right_with_overscan = float2(right, top);
    const float2 render_size_with_overscan = top_right_with_overscan - bottom_left_with_overscan;

    float2 bottom_left = bottom_left_with_overscan;
    float2 top_right = top_right_with_overscan;
    float2 render_size = render_size_with_overscan;

    float overscan = inst_.camera.overscan();
    if (overscan > 0.0f) {
      /* Size of overscan on the screen. */
      const float max_size_with_overscan = math::reduce_max(render_size);
      const float max_size_original = max_size_with_overscan / (1.0f + 2.0f * overscan);
      const float overscan_size = (max_size_with_overscan - max_size_original) / 2.0f;
      /* Undo overscan to get the initial dimension of the screen. */
      bottom_left = bottom_left_with_overscan + overscan_size;
      top_right = top_right_with_overscan - overscan_size;
      /* Render target size on the screen (without overscan). */
      render_size = top_right - bottom_left;
    }

    /* Final pixel size on the screen. */
    const float2 pixel_size = render_size / float2(film.film_extent_get());

    /* Render extent in final film pixel unit. */
    const int2 render_extent = film.render_extent_original_get() * film.scaling_factor_get();
    const int overscan_pixels = film.render_overscan_get() * film.scaling_factor_get();

    const float2 render_bottom_left = bottom_left - pixel_size * float(overscan_pixels);
    const float2 render_top_right = render_bottom_left + pixel_size * float2(render_extent);

    if (main_view_.is_persp()) {
      winmat = math::projection::perspective(render_bottom_left.x,
                                             render_top_right.x,
                                             render_bottom_left.y,
                                             render_top_right.y,
                                             near,
                                             far);
    }
    else {
      winmat = math::projection::orthographic(render_bottom_left.x,
                                              render_top_right.x,
                                              render_bottom_left.y,
                                              render_top_right.y,
                                              near,
                                              far);
    }
  }

  /* Anti-Aliasing / Super-Sampling jitter. */
  float2 jitter = inst_.film.pixel_jitter_get() / float2(extent_);
  /* Transform to NDC space. */
  jitter *= 2.0f;

  window_translate_m4(winmat.ptr(), winmat.ptr(), UNPACK2(jitter));
  jitter_view_.sync(viewmat, winmat);

  /* FIXME(fclem): The offset may be noticeably large and the culling might make object pop
   * out of the blurring radius. To fix this, use custom enlarged culling matrix. */
  inst_.depth_of_field.jitter_apply(winmat, viewmat);
  render_view_.sync(viewmat, winmat);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Capture View
 * \{ */

void CaptureView::render_world()
{
  const auto update_info = inst_.sphere_probes.world_update_info_pop();
  if (!update_info.has_value()) {
    return;
  }

  View view = {"Capture.View"};
  GPU_debug_group_begin("World.Capture");

  if (update_info->do_render) {
    if (inst_.visual_env.any_clouds_enabled()) {
      inst_.visual_env.render_cloud_refl(view, true);
    }
    inst_.sphere_probes.ensure_cubemap_render_target(update_info->cube_target_extent);

    auto render_cubemap = [&](RayPipelineType ray_type) {
      if (assign_if_different(inst_.pipelines.data.ray_type, ray_type)) {
        inst_.uniform_data.pipeline.push_update();
      }

      for (int face : IndexRange(6)) {
        float4x4 view_m4 = cubeface_mat(face);
        float4x4 win_m4 = math::projection::perspective(-update_info->clipping_distances.x,
                                                        update_info->clipping_distances.x,
                                                        -update_info->clipping_distances.x,
                                                        update_info->clipping_distances.x,
                                                        update_info->clipping_distances.x,
                                                        update_info->clipping_distances.y);
        view.sync(view_m4, win_m4);

        combined_fb_.ensure(
            GPU_ATTACHMENT_NONE,
            GPU_ATTACHMENT_TEXTURE_CUBEFACE(inst_.sphere_probes.cubemap_tx_, face));
        inst_.materials.render_pending_decal_alpha_bakes();

  GPU_framebuffer_bind(combined_fb_);
        if (inst_.visual_env.pbr_sky_enabled()) {
          /* Bake World Probe directly from exact Unity HDRP Physically Based Sky shader so
           * indirect diffuse, reflections and crevices match the visible sky 1-to-1 and update
           * live as Directional Lights move (zero VE_Nishita mismatch). */
          inst_.visual_env.render_pbr_sky_probe(view);
        }
        else {
          inst_.pipelines.world.render(view);
          if (inst_.visual_env.any_clouds_enabled()) {
            inst_.visual_env.render_clouds_probe_overlay(view);
          }
        }
      }
    };

    if (inst_.pipelines.world.use_lightpath_node()) {
      render_cubemap(RAY_TYPE_DIFFUSE);
      inst_.sphere_probes.remap_to_octahedral_projection(
          update_info->atlas_coord, false, true, WORLD_SUN_DIFFUSE);

      render_cubemap(RAY_TYPE_GLOSSY);
      inst_.sphere_probes.remap_to_octahedral_projection(
          update_info->atlas_coord, true, false, WORLD_SUN_GLOSSY);
    }
    else {
      render_cubemap(RAY_TYPE_GLOSSY);
      inst_.sphere_probes.remap_to_octahedral_projection(
          update_info->atlas_coord, true, true, WORLD_SUN_COMBINED);
    }

    /* All volume probe that needs to composite the world probe need to be updated. */
    inst_.volume_probes.update_world_irradiance();
  }

  inst_.sphere_probes.release_render_target();

  if (assign_if_different(inst_.pipelines.data.ray_type, RAY_TYPE_CAMERA)) {
    inst_.uniform_data.pipeline.push_update();
  }

  GPU_debug_group_end();
}

void CaptureView::render_probes()
{
  Framebuffer prepass_fb;
  View view = {"Capture.View"};

  /* Any 90 degree FOV view will do it. */
  float4x4 win_m4 = math::projection::perspective(-0.1f, 0.1f, -0.1f, 0.1f, 0.1f, 10.0f);
  /* Check if uniform_data needs to be updated. */
  int prev_extent = 0;

  while (const auto update_info = inst_.sphere_probes.probe_update_info_pop()) {
    GPU_debug_group_begin("Probe.Capture");

    inst_.sphere_probes.ensure_cubemap_render_target(update_info->cube_target_extent);

    if (assign_if_different(inst_.pipelines.data.ray_type, RAY_TYPE_GLOSSY)) {
      inst_.uniform_data.pipeline.push_update();
    }
    if (prev_extent != update_info->cube_target_extent) {
      /* Set correct thickness for raycast node in probe pipelines. */
      inst_.raytracing.thickness_parameters_setup(win_m4, int2(update_info->cube_target_extent));
      inst_.uniform_data.raytrace.push_update();
    }

    prev_extent = update_info->cube_target_extent;

    int2 extent = int2(update_info->cube_target_extent);
    RenderBuffers &rbufs = inst_.render_buffers;
    rbufs.acquire(extent);

    const bool with_raycast = inst_.pipelines.has_raycast;
    prepass_fb.ensure(
        GPU_ATTACHMENT_TEXTURE(rbufs.depth_tx),
        with_raycast ? GPU_ATTACHMENT_TEXTURE(rbufs.prepass_normal_tx) : GPU_ATTACHMENT_NONE,
        with_raycast ? GPU_ATTACHMENT_TEXTURE(rbufs.object_id_tx) : GPU_ATTACHMENT_NONE,
        GPU_ATTACHMENT_NONE /* Motion vectors not supported. */);

    inst_.gbuffer.acquire(extent,
                          inst_.pipelines.probe.header_layer_count(),
                          inst_.pipelines.probe.closure_layer_count(),
                          inst_.pipelines.probe.normal_layer_count());

    for (int face : IndexRange(6)) {
      float4x4 view_m4 = cubeface_mat(face);
      view_m4 = math::translate(view_m4, -update_info->probe_pos);
      float4x4 win_m4 = math::projection::perspective(-update_info->clipping_distances.x,
                                                      update_info->clipping_distances.x,
                                                      -update_info->clipping_distances.x,
                                                      update_info->clipping_distances.x,
                                                      update_info->clipping_distances.x,
                                                      update_info->clipping_distances.y);
      view.sync(view_m4, win_m4);

      /* Hand off gsplat compute workload for the capture before draws. */
      DRW_gsplat_ensure_radiance(*inst_.manager, view);

      inst_.shadows.set_view(view, extent);
      inst_.volume.set_view(view, extent);
      inst_.visual_env.disable_tag_for_probe();
  inst_.perf_volumetric.disable_tag_for_probe();
      inst_.uniform_data.data.push_update();

      combined_fb_.ensure(GPU_ATTACHMENT_TEXTURE(inst_.render_buffers.depth_tx),
                          GPU_ATTACHMENT_TEXTURE_CUBEFACE(inst_.sphere_probes.cubemap_tx_, face));

      gbuffer_fb_.ensure(GPU_ATTACHMENT_TEXTURE(inst_.render_buffers.depth_tx),
                         GPU_ATTACHMENT_TEXTURE_CUBEFACE(inst_.sphere_probes.cubemap_tx_, face),
                         GPU_ATTACHMENT_TEXTURE_LAYER(inst_.gbuffer.header_tx.layer_view(0), 0),
                         GPU_ATTACHMENT_TEXTURE_LAYER(inst_.gbuffer.normal_tx.layer_view(0), 0),
                         GPU_ATTACHMENT_TEXTURE_LAYER(inst_.gbuffer.closure_tx.layer_view(0), 0),
                         GPU_ATTACHMENT_TEXTURE_LAYER(inst_.gbuffer.closure_tx.layer_view(1), 0));

      /* TODO: Clear from gbuffer.bind ? */
      inst_.materials.render_pending_decal_alpha_bakes();

  GPU_framebuffer_bind(combined_fb_);
      /* Alpha stores transmittance. So start at 1. */
      GPU_framebuffer_clear_color(combined_fb_, {0.0, 0.0, 0.0, 1.0});
      inst_.pipelines.probe.render(view, prepass_fb, combined_fb_, gbuffer_fb_, extent);
    }

    inst_.render_buffers.release();
    inst_.gbuffer.release();
    GPU_debug_group_end();
    inst_.sphere_probes.remap_to_octahedral_projection(update_info->atlas_coord, true, false);
  }

  inst_.sphere_probes.release_render_target();

  if (assign_if_different(inst_.pipelines.data.ray_type, RAY_TYPE_CAMERA)) {
    inst_.uniform_data.pipeline.push_update();
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Lookdev View
 * \{ */

void LookdevView::render()
{
  if (!inst_.lookdev.use_reference_spheres_) {
    return;
  }
  GPU_debug_group_begin("Lookdev");

  const float radius = inst_.lookdev.sphere_radius_;
  const float clip = inst_.camera.data_get().clip_near;
  const float4x4 win_m4 = math::projection::orthographic_infinite(
      -radius, radius, -radius, radius, clip);
  const float4x4 &view_m4 = inst_.camera.data_get().viewmat;
  view_.sync(view_m4, win_m4);

  inst_.lookdev.draw(view_);
  inst_.lookdev.display();

  GPU_debug_group_end();
}

/** \} */

}  // namespace blender::eevee
