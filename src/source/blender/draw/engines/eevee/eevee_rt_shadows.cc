/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "BKE_idprop.hh"
#include "DEG_depsgraph_query.hh"
#include "DNA_scene_types.h"
#include "GPU_capabilities.hh"
#include "GPU_debug.hh"
#include "GPU_state.hh"

#include "DRW_post_process.hh"
#include "eevee_instance.hh"
#include "eevee_rt_shadows.hh"

namespace blender::eevee {

namespace {

static const IDProperty *rts_get_pp_group(const Instance &inst)
{
  return DRW_post_process_get_effective_group(inst.scene, inst.is_image_render || inst.is_playback);
}

static bool rts_pp_bool(const IDProperty *pp, const char *name, bool fallback)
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

static int rts_pp_int(const IDProperty *pp, const char *name, int fallback)
{
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, name);
  return (p && p->type == IDP_INT) ? IDP_int_get(p) : fallback;
}

static float rts_pp_float(const IDProperty *pp, const char *name, float fallback)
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

}  // namespace

void RayTracedShadows::init()
{
  enabled_ = false;
  affect_mask_ = 0;

  float4 white(1.0f);
  dummy_white_tx_.ensure_2d(
      gpu::TextureFormat::SFLOAT_16, int2(1, 1), GPU_TEXTURE_USAGE_SHADER_READ, white);
  constexpr eGPUTextureUsage dummy_rw_usage = GPU_TEXTURE_USAGE_SHADER_READ |
                                             GPU_TEXTURE_USAGE_SHADER_WRITE;
  if (dummy_rw_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16, int2(1, 1), dummy_rw_usage)) {
    dummy_rw_tx_.clear(float4(1.0f));
  }
  primary_light_buf_.x = -1;
  primary_light_buf_.y = 0;
  primary_light_buf_.z = 0;
  primary_light_buf_.w = 0;
  primary_light_buf_.push_update();

  if (inst_.is_light_bake || !GPU_ray_query_support()) {
    return;
  }

  bypass_denoise_ = inst_.dlss_rr.bypass_rt_denoisers();

  const IDProperty *pp = rts_get_pp_group(inst_);
  if (pp == nullptr) {
    return;
  }

  if (!rts_pp_bool(pp, "use_rt_shadows", false)) {
    valid_history_ = false;
    history_tx_[0].free();
    history_tx_[1].free();
    history_extent_ = int2(0);
    return;
  }

  int mask = 0;
  if (rts_pp_bool(pp, "rts_affect_sun", true)) {
    mask |= RTS_AFFECT_SUN;
  }
  if (rts_pp_bool(pp, "rts_affect_punctual", true)) {
    mask |= RTS_AFFECT_PUNCTUAL;
  }
  if (rts_pp_bool(pp, "rts_affect_area", true)) {
    mask |= RTS_AFFECT_AREA;
  }
  affect_mask_ = mask;
  enabled_ = (mask != 0);
  if (!enabled_) {
    valid_history_ = false;
    history_tx_[0].free();
    history_tx_[1].free();
    history_extent_ = int2(0);
  }
}

void RayTracedShadows::sync()
{
  if (!enabled_ || inst_.rt_scene.tlas() == nullptr) {
    enabled_ = false;
    affect_mask_ = 0;
    return;
  }

  bypass_denoise_ = inst_.dlss_rr.bypass_rt_denoisers();

  const IDProperty *pp = rts_get_pp_group(inst_);
  if (pp == nullptr) {
    enabled_ = false;
    affect_mask_ = 0;
    return;
  }

  const int sample_count = math::clamp(rts_pp_int(pp, "rts_sample_count", 2), 1, 16);
  const float radius_scale = math::clamp(
      rts_pp_float(pp, "rts_source_radius_scale", 1.0f), 0.0f, 5.0f);
  const bool denoise = bypass_denoise_ ? false : rts_pp_bool(pp, "rts_denoise", true);
  const float denoiser_rad = math::clamp(rts_pp_float(pp, "rts_denoiser_radius", 0.6f), 0.0f, 2.0f);
  const bool temporal = bypass_denoise_ ? false : rts_pp_bool(pp, "rts_temporal_accumulation", true);
  const bool progressive = bypass_denoise_ ? false : rts_pp_bool(pp, "rts_progressive", true);
  use_temporal_ = temporal;
  if (!use_temporal_ || bypass_denoise_) {
    valid_history_ = false;
    progressive_count_ = 0;
    history_tx_[0].free();
    history_tx_[1].free();
    history_extent_ = int2(0);
  }
  float normal_bias = math::clamp(rts_pp_float(pp, "rts_normal_bias", 0.006f), 1e-4f, 0.2f);
  float max_dist = math::clamp(rts_pp_float(pp, "rts_max_distance", 200.0f), 0.05f, 2000.0f);
  const bool cull_back = rts_pp_bool(pp, "rt_cull_backfaces", false);
  if (inst_.rt_scene.use_rt_settings()) {
    max_dist = math::min(max_dist, inst_.rt_scene.max_distance());
    normal_bias = math::max(normal_bias, inst_.rt_scene.ray_bias());
  }

  int flags = 0;
  if (denoise) {
    flags |= RTS_FLAG_DENOISE;
  }
  if (temporal) {
    flags |= RTS_FLAG_TEMPORAL;
  }
  if (cull_back) {
    flags |= RTS_FLAG_CULL_BACKFACES;
  }
  if (progressive) {
    flags |= RTS_FLAG_PROGRESSIVE;
  }

  data_.params0 = float4(radius_scale, normal_bias, max_dist, denoiser_rad);
  data_.params1 = float4(0.85f, 0.0f, 0.0f, 0.0f);
  data_.config = int4(sample_count, affect_mask_, flags, 0);

  const GPUSamplerState nearest_clamp = GPUSamplerState::default_sampler();
  const GPUSamplerState linear_clamp = {GPU_SAMPLER_FILTERING_LINEAR,
                                        GPU_SAMPLER_EXTEND_MODE_EXTEND,
                                        GPU_SAMPLER_EXTEND_MODE_EXTEND};

  hist_read_ptr_ = use_temporal_ ? static_cast<gpu::Texture *>(history_tx_[hist_idx_]) :
                                   static_cast<gpu::Texture *>(dummy_rw_tx_);
  hist_write_ptr_ = use_temporal_ ? static_cast<gpu::Texture *>(history_tx_[hist_idx_ ^ 1]) :
                                    static_cast<gpu::Texture *>(dummy_rw_tx_);
  src_shadow_ptr_ = use_temporal_ ? hist_write_ptr_ : static_cast<gpu::Texture *>(raw_shadow_tx_);
  depth_prev_ptr_ = inst_.rt_scene.prev_linear_depth_tx();
  depth_curr_ptr_ = inst_.rt_scene.curr_linear_depth_tx();

  trace_ps_.init();
  trace_ps_.shader_set(inst_.shaders.static_shader_get(RT_SHADOWS_TRACE));
  trace_ps_.push_constant("band_y", &band_y_);
  trace_ps_.bind_ubo("rts", &data_);
  trace_ps_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest_clamp);
  trace_ps_.bind_texture(
      "prepass_normal_tx", &inst_.render_buffers.prepass_normal_tx, nearest_clamp);
  trace_ps_.bind_resources(inst_.lights);
  trace_ps_.bind_tlas("scene_tlas", inst_.rt_scene.tlas());
  trace_ps_.bind_ssbo("rt_instances", &inst_.rt_scene.instances_buf());
  trace_ps_.bind_ssbo("rt_triangles", &inst_.rt_scene.triangles_buf());
  trace_ps_.bind_ssbo("rt_materials", &inst_.rt_scene.materials_buf());
  trace_ps_.bind_ssbo("rt_decals", &inst_.rt_scene.decals_buf());
  trace_ps_.bind_ssbo("rt_mat_ops", &inst_.rt_scene.mat_ops_buf());
  trace_ps_.bind_image("raw_shadow_img", &raw_shadow_tx_);
  trace_ps_.bind_ssbo("rts_primary_light_buf", &primary_light_buf_);
  trace_ps_.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS |
                    GPU_BARRIER_SHADER_STORAGE);
  trace_ps_.dispatch(&trace_dispatch_);

  if (use_temporal_) {
    temporal_ps_.init();
    temporal_ps_.shader_set(inst_.shaders.static_shader_get(RT_SHADOWS_TEMPORAL));
    temporal_ps_.bind_ubo("rts", &data_);
    temporal_ps_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest_clamp);
    temporal_ps_.bind_texture(
        "prepass_normal_tx", &inst_.render_buffers.prepass_normal_tx, nearest_clamp);
    temporal_ps_.bind_texture("raw_shadow_tx", &raw_shadow_tx_, nearest_clamp);
    temporal_ps_.bind_texture("history_shadow_tx", &hist_read_ptr_, linear_clamp);
    temporal_ps_.bind_texture("history_depth_tx", &depth_prev_ptr_, nearest_clamp);
    temporal_ps_.bind_image("accum_shadow_img", &hist_write_ptr_);
    temporal_ps_.bind_image("out_lin_depth_img", &depth_curr_ptr_);
    temporal_ps_.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
    temporal_ps_.dispatch(&full_dispatch_);
  }

  spatial_ps_.init();
  spatial_ps_.shader_set(inst_.shaders.static_shader_get(RT_SHADOWS_SPATIAL));
  spatial_ps_.bind_ubo("rts", &data_);
  spatial_ps_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest_clamp);
  spatial_ps_.bind_texture(
      "prepass_normal_tx", &inst_.render_buffers.prepass_normal_tx, nearest_clamp);
  spatial_ps_.bind_texture("accum_shadow_tx", &src_shadow_ptr_, nearest_clamp);
  spatial_ps_.bind_image("out_shadow_img", &resolved_shadow_tx_);
  spatial_ps_.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  spatial_ps_.dispatch(&full_dispatch_);
  spatial_ps_.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
}

void RayTracedShadows::render(View &view, int2 extent)
{
  if (!enabled_) {
    return;
  }

  constexpr eGPUTextureUsage rw_usage = GPU_TEXTURE_USAGE_SHADER_READ |
                                        GPU_TEXTURE_USAGE_SHADER_WRITE;

  const float4x4 curr_unjittered_persmat = inst_.camera.data_get().persmat;
  const uint64_t cur_geom_hash = inst_.rt_scene.scene_geom_hash();
  const uint64_t cur_light_hash = inst_.lights.state_hash();
  bool scene_dynamic = false;
  if (has_scene_hashes_) {
    if (cur_light_hash != last_lights_hash_) {
      valid_history_ = false;
      progressive_count_ = 0;
      scene_dynamic = true;
    }
    if (cur_geom_hash != last_scene_geom_hash_) {
      progressive_count_ = 0;
      scene_dynamic = true;
    }
  }
  last_scene_geom_hash_ = cur_geom_hash;
  last_lights_hash_ = cur_light_hash;
  has_scene_hashes_ = true;

  auto matrices_close = [](const float4x4 &a, const float4x4 &b) -> bool {
    for (int c = 0; c < 4; c++) {
      for (int r = 0; r < 4; r++) {
        if (std::abs(a[c][r] - b[c][r]) > 1e-4f) {
          return false;
        }
      }
    }
    return true;
  };

  bool is_static_cam = false;
  if (use_temporal_) {
    const bool r0 = history_tx_[0].ensure_2d(gpu::TextureFormat::SFLOAT_16_16, extent, rw_usage);
    const bool r1 = history_tx_[1].ensure_2d(gpu::TextureFormat::SFLOAT_16_16, extent, rw_usage);
    if (r0 || r1 || history_extent_ != extent) {
      history_tx_[0].clear(float4(1.0f));
      history_tx_[1].clear(float4(1.0f));
      valid_history_ = false;
      progressive_count_ = 0;
      history_extent_ = extent;
    }

    is_static_cam = valid_history_ && !scene_dynamic && !inst_.depth_of_field.enabled() &&
                    matrices_close(history_unjittered_persmat_, curr_unjittered_persmat);
    if (!is_static_cam) {
      progressive_count_ = 0;
    }

    hist_read_ptr_ = history_tx_[hist_idx_];
    hist_write_ptr_ = history_tx_[hist_idx_ ^ 1];
    depth_prev_ptr_ = inst_.rt_scene.prev_linear_depth_tx();
    depth_curr_ptr_ = inst_.rt_scene.curr_linear_depth_tx();

    if (valid_history_ && inst_.rt_scene.depth_history_valid()) {
      data_.config.z |= RTS_FLAG_VALID_HISTORY;
    }
    else {
      data_.config.z &= ~RTS_FLAG_VALID_HISTORY;
    }
    if (is_static_cam) {
      data_.config.z |= RTS_FLAG_STATIC_CAMERA;
    }
    else {
      data_.config.z &= ~RTS_FLAG_STATIC_CAMERA;
    }
    if (inst_.rt_scene.claim_linear_depth_write()) {
      data_.config.z |= RTS_FLAG_WRITE_LIN_DEPTH;
    }
    else {
      data_.config.z &= ~RTS_FLAG_WRITE_LIN_DEPTH;
    }
  }
  else {
    progressive_count_ = 0;
    hist_read_ptr_ = dummy_rw_tx_;
    hist_write_ptr_ = dummy_rw_tx_;
    data_.config.z &=
        ~(RTS_FLAG_VALID_HISTORY | RTS_FLAG_WRITE_LIN_DEPTH | RTS_FLAG_STATIC_CAMERA);
  }
  data_.history_persmat = history_unjittered_persmat_;
  data_.screen = int4(extent.x, extent.y, int(frame_counter_++), progressive_count_);
  data_.push_update();

  full_dispatch_ = int3(math::divide_ceil(extent, int2(8)), 1);

  raw_shadow_tx_.acquire_2d(extent, gpu::TextureFormat::SFLOAT_16_16, rw_usage);
  resolved_shadow_tx_.acquire_2d(extent, gpu::TextureFormat::SFLOAT_16, rw_usage);
  src_shadow_ptr_ = use_temporal_ ? hist_write_ptr_ : static_cast<gpu::Texture *>(raw_shadow_tx_);

  GPU_debug_group_begin("EEVEE Ray-Traced Shadows");
  inst_.tdr_submit_banded(trace_ps_, view, trace_dispatch_, band_y_, extent);
  if (use_temporal_) {
    inst_.manager->submit(temporal_ps_, view);
    hist_idx_ ^= 1;
    valid_history_ = true;
    if (is_static_cam && (data_.config.z & RTS_FLAG_PROGRESSIVE) != 0) {
      progressive_count_ = math::min(progressive_count_ + 1, 512);
    }
  }
  inst_.manager->submit(spatial_ps_, view);

  raw_shadow_tx_.release();

  history_persmat_ = view.persmat();
  history_unjittered_persmat_ = curr_unjittered_persmat;
  GPU_debug_group_end();
}

void RayTracedShadows::release_frame()
{
  if (resolved_shadow_tx_.is_valid()) {
    resolved_shadow_tx_.release();
  }
}

void RayTracedShadows::free_history()
{
  history_tx_[0].free();
  history_tx_[1].free();
  history_extent_ = int2(0);
  valid_history_ = false;
  progressive_count_ = 0;
}

}  // namespace blender::eevee
