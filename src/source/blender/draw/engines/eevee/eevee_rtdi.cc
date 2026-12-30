/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <cmath>

#include "BKE_idprop.hh"
#include "DEG_depsgraph_query.hh"
#include "DNA_scene_types.h"
#include "GPU_capabilities.hh"
#include "GPU_debug.hh"
#include "GPU_state.hh"

#include "DRW_post_process.hh"
#include "eevee_instance.hh"
#include "eevee_rtdi.hh"

namespace blender::eevee {

namespace {

static const IDProperty *rtdi_get_pp_group(const Instance &inst)
{
  return DRW_post_process_get_effective_group(inst.scene, inst.is_image_render || inst.is_playback);
}

static bool rtdi_pp_bool(const IDProperty *pp, const char *name, bool fallback)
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

static int rtdi_pp_int(const IDProperty *pp, const char *name, int fallback)
{
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, name);
  return (p && p->type == IDP_INT) ? IDP_int_get(p) : fallback;
}

static float rtdi_pp_float(const IDProperty *pp, const char *name, float fallback)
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

static bool rtdi_matrices_close(const float4x4 &a, const float4x4 &b)
{
  const float *pa = a.base_ptr();
  const float *pb = b.base_ptr();
  for (int i = 0; i < 16; i++) {
    if (std::abs(pa[i] - pb[i]) > 1e-4f) {
      return false;
    }
  }
  return true;
}

}  // namespace

void RayTracedDirectIllum::init()
{
  enabled_ = false;
  bypass_denoise_ = false;

  float4 zero(0.0f);
  dummy_zero_tx_.ensure_2d(
      gpu::TextureFormat::SFLOAT_16_16_16_16, int2(1, 1), GPU_TEXTURE_USAGE_SHADER_READ, zero);
  dummy_res_rw_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_32_32_32_32,
                             int2(1, 1),
                             GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE,
                             zero);

  if (inst_.is_light_bake || !GPU_ray_query_support()) {
    return;
  }

  const IDProperty *pp = rtdi_get_pp_group(inst_);
  if (pp == nullptr) {
    return;
  }

  const bool active = rtdi_pp_bool(pp, "use_rtdi", false);
  const float intensity = rtdi_pp_float(pp, "rtdi_intensity", 1.0f);
  enabled_ = active && (intensity > 1e-4f);
  if (!enabled_) {
    valid_history_ = false;
    restir_valid_history_ = false;
    has_scene_hashes_ = false;
    progressive_count_ = 0;
    history_diff_tx_[0].free();
    history_diff_tx_[1].free();
    history_spec_tx_[0].free();
    history_spec_tx_[1].free();
    moments_diff_tx_[0].free();
    moments_diff_tx_[1].free();
    moments_spec_tx_[0].free();
    moments_spec_tx_[1].free();
    restir_res0_hist_[0].free();
    restir_res0_hist_[1].free();
    restir_res1_hist_[0].free();
    restir_res1_hist_[1].free();
    history_extent_ = int2(0);
    restir_extent_ = int2(0);
  }
}

void RayTracedDirectIllum::sync()
{
  if (!enabled_ || inst_.rt_scene.tlas() == nullptr) {
    enabled_ = false;
    return;
  }

  bypass_denoise_ = inst_.dlss_rr.bypass_rt_denoisers();
  emissive_lights_ = false;

  const IDProperty *pp = rtdi_get_pp_group(inst_);
  if (pp == nullptr) {
    enabled_ = false;
    return;
  }

  const float intensity = math::clamp(rtdi_pp_float(pp, "rtdi_intensity", 1.0f), 0.0f, 4.0f);
  float max_dist = math::clamp(rtdi_pp_float(pp, "rtdi_max_distance", 200.0f), 0.1f, 5000.0f);
  float normal_bias = math::clamp(rtdi_pp_float(pp, "rtdi_normal_bias", 0.004f), 1e-4f, 0.2f);
  const float radius_scale = math::clamp(
      rtdi_pp_float(pp, "rtdi_source_radius_scale", 1.0f), 0.0f, 5.0f);
  const float denoiser_rad = math::clamp(
      rtdi_pp_float(pp, "rtdi_denoiser_radius", 0.6f), 0.0f, 2.0f);
  const int svgf_iters = math::clamp(rtdi_pp_int(pp, "rtdi_svgf_iterations", 4), 1, SVGF_MAX_ITERS);
  const float clamp_val = math::clamp(rtdi_pp_float(pp, "rtdi_clamp_value", 50.0f), 1.0f, 5000.0f);
  const int sample_count = math::clamp(rtdi_pp_int(pp, "rtdi_sample_count", 2), 1, 16);
  const int emissive_samples = math::clamp(rtdi_pp_int(pp, "rtdi_emissive_samples", 2), 1, 16);
  const bool emissive_lights = rtdi_pp_bool(pp, "rtdi_emissive_lights", true);
  emissive_lights_ = emissive_lights && (inst_.rt_scene.emissive_tri_count() > 0);
  use_restir_ = rtdi_pp_bool(pp, "rtdi_restir", true);
  active_restir_ = use_restir_ && emissive_lights_;
  if (!active_restir_) {
    restir_valid_history_ = false;
    restir_res0_hist_[0].free();
    restir_res0_hist_[1].free();
    restir_res1_hist_[0].free();
    restir_res1_hist_[1].free();
    restir_extent_ = int2(0);
  }
  const bool full_res = bypass_denoise_ ? true : rtdi_pp_bool(pp, "rtdi_full_resolution", true);
  const bool denoise = bypass_denoise_ ? false : rtdi_pp_bool(pp, "rtdi_denoise", true);
  const bool temporal = bypass_denoise_ ? false :
                                          rtdi_pp_bool(pp, "rtdi_temporal_accumulation", true);
  const bool progressive = bypass_denoise_ ? false : rtdi_pp_bool(pp, "rtdi_progressive", true);
  const bool cull_back = rtdi_pp_bool(pp, "rt_cull_backfaces", false);
  if (inst_.rt_scene.use_rt_settings()) {
    max_dist = math::min(max_dist, inst_.rt_scene.max_distance());
    normal_bias = math::max(normal_bias, inst_.rt_scene.ray_bias());
  }

  svgf_iterations_ = (denoise && denoiser_rad > 1e-3f) ? svgf_iters : 0;
  const int res_scale = full_res ? 1 : 2;
  int flags = 0;
  if (denoise && denoiser_rad > 1e-3f) {
    flags |= RTDI_FLAG_DENOISE;
  }
  if (temporal) {
    flags |= RTDI_FLAG_TEMPORAL;
  }
  if (cull_back) {
    flags |= RTDI_FLAG_CULL_BACKFACES;
  }
  if (emissive_lights) {
    flags |= RTDI_FLAG_EMISSIVE_LIGHTS;
  }
  if (progressive) {
    flags |= RTDI_FLAG_PROGRESSIVE;
  }
  if (active_restir_) {
    flags |= RTDI_FLAG_RESTIR;
  }
  if (bypass_denoise_) {
    flags |= RTDI_FLAG_BYPASS_DENOISE;
  }

  data_.params0 = float4(intensity, max_dist, normal_bias, radius_scale);
  data_.params1 = float4(denoiser_rad, 0.90f, 1.0f, clamp_val);
  data_.config = int4(sample_count, emissive_samples, int(frame_counter_), flags);
  data_.extra = int4(res_scale, int(inst_.rt_scene.emissive_tri_count()), progressive_count_, 0);

  hist_diff_read_ptr_ = history_diff_tx_[hist_idx_];
  hist_diff_write_ptr_ = history_diff_tx_[hist_idx_ ^ 1];
  hist_spec_read_ptr_ = history_spec_tx_[hist_idx_];
  hist_spec_write_ptr_ = history_spec_tx_[hist_idx_ ^ 1];
  mom_diff_read_ptr_ = moments_diff_tx_[hist_idx_];
  mom_diff_write_ptr_ = moments_diff_tx_[hist_idx_ ^ 1];
  mom_spec_read_ptr_ = moments_spec_tx_[hist_idx_];
  mom_spec_write_ptr_ = moments_spec_tx_[hist_idx_ ^ 1];
  res0_prev_ptr_ = active_restir_ ? restir_res0_hist_[restir_hist_idx_] : dummy_res_rw_tx_;
  res1_prev_ptr_ = active_restir_ ? restir_res1_hist_[restir_hist_idx_] : dummy_res_rw_tx_;
  res0_out_ptr_ = active_restir_ ? restir_res0_hist_[restir_hist_idx_ ^ 1] : dummy_res_rw_tx_;
  res1_out_ptr_ = active_restir_ ? restir_res1_hist_[restir_hist_idx_ ^ 1] : dummy_res_rw_tx_;
  res0_tmp_ptr_ = dummy_res_rw_tx_;
  res1_tmp_ptr_ = dummy_res_rw_tx_;
  depth_prev_ptr_ = inst_.rt_scene.prev_linear_depth_tx();
  depth_curr_ptr_ = inst_.rt_scene.curr_linear_depth_tx();
  guide_closure_ptr_ = dummy_zero_tx_;

  const GPUSamplerState nearest_clamp = GPUSamplerState::default_sampler();
  const GPUSamplerState linear_clamp = {GPU_SAMPLER_FILTERING_LINEAR,
                                        GPU_SAMPLER_EXTEND_MODE_EXTEND,
                                        GPU_SAMPLER_EXTEND_MODE_EXTEND};

  trace_ps_.init();
  trace_ps_.shader_set(inst_.shaders.static_shader_get(RTDI_TRACE));
  trace_ps_.push_constant("band_y", &band_y_);
  trace_ps_.bind_ubo("rtdi", &data_);
  trace_ps_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest_clamp);
  trace_ps_.bind_texture(
      "prepass_normal_tx", &inst_.render_buffers.prepass_normal_tx, nearest_clamp);
  trace_ps_.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
  trace_ps_.bind_texture("prev_res0_tx", &res0_prev_ptr_, nearest_clamp);
  trace_ps_.bind_texture("prev_res1_tx", &res1_prev_ptr_, nearest_clamp);
  trace_ps_.bind_texture("vector_tx", &inst_.render_buffers.vector_tx, nearest_clamp);
  trace_ps_.bind_ubo("ve", &inst_.visual_env.ubo_data());
  trace_ps_.bind_texture("cloud_shadow_tx",
                         inst_.visual_env.cloud_shadow_tx(),
                         GPUSamplerState{GPU_SAMPLER_FILTERING_LINEAR,
                                         GPU_SAMPLER_EXTEND_MODE_EXTEND,
                                         GPU_SAMPLER_EXTEND_MODE_EXTEND});
  trace_ps_.bind_tlas("scene_tlas", inst_.rt_scene.tlas());
  trace_ps_.bind_ssbo("rt_instances", &inst_.rt_scene.instances_buf());
  trace_ps_.bind_ssbo("rt_triangles", &inst_.rt_scene.triangles_buf());
  trace_ps_.bind_ssbo("rt_materials", &inst_.rt_scene.materials_buf());
  trace_ps_.bind_ssbo("rt_decals", &inst_.rt_scene.decals_buf());
  trace_ps_.bind_ssbo("rt_mat_ops", &inst_.rt_scene.mat_ops_buf());
  trace_ps_.bind_ssbo("rt_emissive_tris", &inst_.rt_scene.emissive_tris_buf());
  trace_ps_.bind_resources(inst_.lights);
  inst_.gbuffer.bind_resources(trace_ps_);
  trace_ps_.bind_image("raw_diff_img", &raw_diff_tx_);
  trace_ps_.bind_image("raw_spec_img", &raw_spec_tx_);
  trace_ps_.bind_image("tmp_res0_img", &res0_tmp_ptr_);
  trace_ps_.bind_image("tmp_res1_img", &res1_tmp_ptr_);
  trace_ps_.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  trace_ps_.dispatch(&trace_dispatch_);

  if (active_restir_) {
    restir_spatial_ps_.init();
    restir_spatial_ps_.shader_set(inst_.shaders.static_shader_get(RTDI_RESTIR_SPATIAL));
    restir_spatial_ps_.push_constant("band_y", &band_y_);
    restir_spatial_ps_.bind_ubo("rtdi", &data_);
    restir_spatial_ps_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest_clamp);
    restir_spatial_ps_.bind_texture(
        "prepass_normal_tx", &inst_.render_buffers.prepass_normal_tx, nearest_clamp);
    restir_spatial_ps_.bind_texture("tmp_res0_tx", &res0_tmp_ptr_, nearest_clamp);
    restir_spatial_ps_.bind_texture("tmp_res1_tx", &res1_tmp_ptr_, nearest_clamp);
    restir_spatial_ps_.bind_tlas("scene_tlas", inst_.rt_scene.tlas());
    restir_spatial_ps_.bind_ssbo("rt_instances", &inst_.rt_scene.instances_buf());
    restir_spatial_ps_.bind_ssbo("rt_triangles", &inst_.rt_scene.triangles_buf());
    restir_spatial_ps_.bind_ssbo("rt_materials", &inst_.rt_scene.materials_buf());
    restir_spatial_ps_.bind_ssbo("rt_decals", &inst_.rt_scene.decals_buf());
    restir_spatial_ps_.bind_ssbo("rt_mat_ops", &inst_.rt_scene.mat_ops_buf());
    restir_spatial_ps_.bind_ssbo("rt_emissive_tris", &inst_.rt_scene.emissive_tris_buf());
    restir_spatial_ps_.bind_resources(inst_.lights);
    inst_.gbuffer.bind_resources(restir_spatial_ps_);
    restir_spatial_ps_.bind_image("raw_diff_img", &raw_diff_tx_);
    restir_spatial_ps_.bind_image("raw_spec_img", &raw_spec_tx_);
    restir_spatial_ps_.bind_image("out_res0_img", &res0_out_ptr_);
    restir_spatial_ps_.bind_image("out_res1_img", &res1_out_ptr_);
    restir_spatial_ps_.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
    restir_spatial_ps_.dispatch(&trace_dispatch_);
  }

  temporal_ps_.init();
  temporal_ps_.shader_set(inst_.shaders.static_shader_get(RTDI_TEMPORAL));
  temporal_ps_.bind_ubo("rtdi", &data_);
  temporal_ps_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest_clamp);
  temporal_ps_.bind_texture(
      "prepass_normal_tx", &inst_.render_buffers.prepass_normal_tx, nearest_clamp);
  inst_.gbuffer.bind_resources(temporal_ps_);
  temporal_ps_.bind_texture("raw_diff_tx", &raw_diff_tx_, nearest_clamp);
  temporal_ps_.bind_texture("raw_spec_tx", &raw_spec_tx_, nearest_clamp);
  temporal_ps_.bind_texture("hist_diff_tx", &hist_diff_read_ptr_, linear_clamp);
  temporal_ps_.bind_texture("hist_spec_tx", &hist_spec_read_ptr_, linear_clamp);
  temporal_ps_.bind_texture("history_depth_tx", &depth_prev_ptr_, nearest_clamp);
  temporal_ps_.bind_texture("hist_moments_diff_tx", &mom_diff_read_ptr_, linear_clamp);
  temporal_ps_.bind_texture("hist_moments_spec_tx", &mom_spec_read_ptr_, linear_clamp);
  temporal_ps_.bind_texture("vector_tx", &inst_.render_buffers.vector_tx, nearest_clamp);
  temporal_ps_.bind_image("accum_diff_img", &hist_diff_write_ptr_);
  temporal_ps_.bind_image("accum_spec_img", &hist_spec_write_ptr_);
  temporal_ps_.bind_image("out_lin_depth_img", &depth_curr_ptr_);
  temporal_ps_.bind_image("out_moments_diff_img", &mom_diff_write_ptr_);
  temporal_ps_.bind_image("out_moments_spec_img", &mom_spec_write_ptr_);
  temporal_ps_.bind_image("init_svgf_diff_img", &atrous_diff_init_ptr_);
  temporal_ps_.bind_image("init_svgf_spec_img", &atrous_spec_init_ptr_);
  temporal_ps_.bind_image("out_guide_img", &guide_closure_tx_);
  temporal_ps_.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  temporal_ps_.dispatch(&full_dispatch_);

  const int num_passes = math::max(svgf_iterations_, 1);
  for (int k = 0; k < num_passes; k++) {
    spatial_ps_[k].init();
    spatial_ps_[k].shader_set(inst_.shaders.static_shader_get(RTDI_SPATIAL));
    spatial_ps_[k].bind_ubo("rtdi", &data_iter_[k]);
    spatial_ps_[k].bind_texture("lin_depth_tx", &depth_curr_ptr_, nearest_clamp);
    spatial_ps_[k].bind_texture("guide_closure_tx", &guide_closure_ptr_, nearest_clamp);
    spatial_ps_[k].bind_texture("src_diff_tx", &atrous_diff_src_ptr_[k], nearest_clamp);
    spatial_ps_[k].bind_texture("src_spec_tx", &atrous_spec_src_ptr_[k], nearest_clamp);
    spatial_ps_[k].bind_image("out_diff_img", &atrous_diff_dst_ptr_[k]);
    spatial_ps_[k].bind_image("out_spec_img", &atrous_spec_dst_ptr_[k]);
    spatial_ps_[k].barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
    spatial_ps_[k].dispatch(&full_dispatch_);
    spatial_ps_[k].barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  }
}

void RayTracedDirectIllum::render(View &view, int2 extent)
{
  if (!enabled_) {
    return;
  }

  const int res_scale = math::max(data_.extra.x, 1);
  const int2 trace_ext = math::max(int2(1, 1), math::divide_ceil(extent, int2(res_scale)));

  constexpr eGPUTextureUsage rw_usage = GPU_TEXTURE_USAGE_SHADER_READ |
                                        GPU_TEXTURE_USAGE_SHADER_WRITE;

  if (!bypass_denoise_) {
    const bool r0 = history_diff_tx_[0].ensure_2d(
        gpu::TextureFormat::SFLOAT_16_16_16_16, extent, rw_usage);
    const bool r1 = history_diff_tx_[1].ensure_2d(
        gpu::TextureFormat::SFLOAT_16_16_16_16, extent, rw_usage);
    const bool s0 = history_spec_tx_[0].ensure_2d(
        gpu::TextureFormat::SFLOAT_16_16_16_16, extent, rw_usage);
    const bool s1 = history_spec_tx_[1].ensure_2d(
        gpu::TextureFormat::SFLOAT_16_16_16_16, extent, rw_usage);
    const bool md0 = moments_diff_tx_[0].ensure_2d(
        gpu::TextureFormat::SFLOAT_16_16_16_16, extent, rw_usage);
    const bool md1 = moments_diff_tx_[1].ensure_2d(
        gpu::TextureFormat::SFLOAT_16_16_16_16, extent, rw_usage);
    const bool ms0 = moments_spec_tx_[0].ensure_2d(
        gpu::TextureFormat::SFLOAT_16_16_16_16, extent, rw_usage);
    const bool ms1 = moments_spec_tx_[1].ensure_2d(
        gpu::TextureFormat::SFLOAT_16_16_16_16, extent, rw_usage);
    if (r0 || r1 || s0 || s1 || md0 || md1 || ms0 || ms1 || history_extent_ != extent) {
      history_diff_tx_[0].clear(float4(0.0f));
      history_diff_tx_[1].clear(float4(0.0f));
      history_spec_tx_[0].clear(float4(0.0f));
      history_spec_tx_[1].clear(float4(0.0f));
      moments_diff_tx_[0].clear(float4(0.0f));
      moments_diff_tx_[1].clear(float4(0.0f));
      moments_spec_tx_[0].clear(float4(0.0f));
      moments_spec_tx_[1].clear(float4(0.0f));
      valid_history_ = false;
      progressive_count_ = 0;
      history_extent_ = extent;
    }
  }

  if (active_restir_) {
    const bool rr0 = restir_res0_hist_[0].ensure_2d(
        gpu::TextureFormat::SFLOAT_32_32_32_32, trace_ext, rw_usage);
    const bool rr1 = restir_res0_hist_[1].ensure_2d(
        gpu::TextureFormat::SFLOAT_32_32_32_32, trace_ext, rw_usage);
    const bool rm0 = restir_res1_hist_[0].ensure_2d(
        gpu::TextureFormat::SFLOAT_32_32_32_32, trace_ext, rw_usage);
    const bool rm1 = restir_res1_hist_[1].ensure_2d(
        gpu::TextureFormat::SFLOAT_32_32_32_32, trace_ext, rw_usage);
    if (rr0 || rr1 || rm0 || rm1 || restir_extent_ != trace_ext) {
      restir_res0_hist_[0].clear(float4(0.0f));
      restir_res0_hist_[1].clear(float4(0.0f));
      restir_res1_hist_[0].clear(float4(0.0f));
      restir_res1_hist_[1].clear(float4(0.0f));
      restir_valid_history_ = false;
      restir_extent_ = trace_ext;
    }
  }

  const float4x4 curr_unjittered_persmat = inst_.camera.data_get().persmat;
  const float4x4 curr_persmat = view.persmat();
  const uint64_t cur_em_hash = inst_.rt_scene.emissive_hash();
  const uint64_t cur_geom_hash = inst_.rt_scene.scene_geom_hash();
  const uint64_t cur_light_hash = inst_.lights.state_hash();
  bool scene_dynamic = false;
  if (inst_.anim_cut_or_start()) {
    valid_history_ = false;
    restir_valid_history_ = false;
    progressive_count_ = 0;
  }
  else if (has_scene_hashes_) {
    if (cur_em_hash != last_emissive_hash_ || cur_light_hash != last_lights_hash_ ||
        cur_geom_hash != last_scene_geom_hash_)
    {
      /* Keep temporal reservoirs and SVGF history alive across dynamic light/emissive/object
       * updates and rely on visibility verification + M-capping + fast blend instead of wiping
       * every frame (prevents animation boiling / blotches). */
      progressive_count_ = 0;
      scene_dynamic = true;
    }
  }
  if (inst_.rt_scene.emissive_tri_count() == 0) {
    restir_valid_history_ = false;
  }
  last_emissive_hash_ = cur_em_hash;
  last_scene_geom_hash_ = cur_geom_hash;
  last_lights_hash_ = cur_light_hash;
  has_scene_hashes_ = true;

  const bool is_static_cam = valid_history_ && !scene_dynamic && !inst_.depth_of_field.enabled() &&
                             rtdi_matrices_close(history_unjittered_persmat_,
                                                 curr_unjittered_persmat);
  if (!is_static_cam) {
    progressive_count_ = 0;
  }

  hist_diff_read_ptr_ = history_diff_tx_[hist_idx_];
  hist_diff_write_ptr_ = history_diff_tx_[hist_idx_ ^ 1];
  hist_spec_read_ptr_ = history_spec_tx_[hist_idx_];
  hist_spec_write_ptr_ = history_spec_tx_[hist_idx_ ^ 1];
  mom_diff_read_ptr_ = moments_diff_tx_[hist_idx_];
  mom_diff_write_ptr_ = moments_diff_tx_[hist_idx_ ^ 1];
  mom_spec_read_ptr_ = moments_spec_tx_[hist_idx_];
  mom_spec_write_ptr_ = moments_spec_tx_[hist_idx_ ^ 1];
  depth_prev_ptr_ = inst_.rt_scene.prev_linear_depth_tx();
  depth_curr_ptr_ = inst_.rt_scene.curr_linear_depth_tx();
  guide_closure_ptr_ = dummy_zero_tx_;

  if (!bypass_denoise_ && valid_history_ && inst_.rt_scene.depth_history_valid()) {
    data_.config.w |= RTDI_FLAG_VALID_HISTORY;
  }
  else {
    data_.config.w &= ~RTDI_FLAG_VALID_HISTORY;
  }
  if (active_restir_ && restir_valid_history_) {
    data_.config.w |= RTDI_FLAG_RESTIR_VALID_HIST;
  }
  else {
    data_.config.w &= ~RTDI_FLAG_RESTIR_VALID_HIST;
  }
  if (is_static_cam) {
    data_.config.w |= RTDI_FLAG_STATIC_CAMERA;
  }
  else {
    data_.config.w &= ~RTDI_FLAG_STATIC_CAMERA;
  }
  if (scene_dynamic) {
    data_.config.w |= RTDI_FLAG_SCENE_DYNAMIC;
  }
  else {
    data_.config.w &= ~RTDI_FLAG_SCENE_DYNAMIC;
  }
  if (!bypass_denoise_ && inst_.rt_scene.claim_linear_depth_write()) {
    data_.config.w |= RTDI_FLAG_WRITE_LIN_DEPTH;
  }
  else {
    data_.config.w &= ~RTDI_FLAG_WRITE_LIN_DEPTH;
  }
  data_.config.z = int(frame_counter_++);
  data_.extra.y = int(inst_.rt_scene.emissive_tri_count());
  data_.extra.z = progressive_count_;
  /* Use unjittered persmat so TAA sub-pixel jitter does not introduce recursive bilinear blur. */
  data_.history_persmat = history_unjittered_persmat_;
  data_.screen = int4(trace_ext.x, trace_ext.y, extent.x, extent.y);
  data_.push_update();

  trace_dispatch_ = int3(math::divide_ceil(trace_ext, int2(8)), 1);
  full_dispatch_ = int3(math::divide_ceil(extent, int2(8)), 1);

  raw_diff_tx_.acquire_2d(trace_ext, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);
  raw_spec_tx_.acquire_2d(trace_ext, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);
  if (active_restir_) {
    restir_res0_tmp_.acquire_2d(trace_ext, gpu::TextureFormat::SFLOAT_32_32_32_32, rw_usage);
    restir_res1_tmp_.acquire_2d(trace_ext, gpu::TextureFormat::SFLOAT_32_32_32_32, rw_usage);
    res0_prev_ptr_ = restir_res0_hist_[restir_hist_idx_];
    res1_prev_ptr_ = restir_res1_hist_[restir_hist_idx_];
    res0_out_ptr_ = restir_res0_hist_[restir_hist_idx_ ^ 1];
    res1_out_ptr_ = restir_res1_hist_[restir_hist_idx_ ^ 1];
    res0_tmp_ptr_ = restir_res0_tmp_;
    res1_tmp_ptr_ = restir_res1_tmp_;
  }
  else {
    res0_prev_ptr_ = dummy_res_rw_tx_;
    res1_prev_ptr_ = dummy_res_rw_tx_;
    res0_out_ptr_ = dummy_res_rw_tx_;
    res1_out_ptr_ = dummy_res_rw_tx_;
    res0_tmp_ptr_ = dummy_res_rw_tx_;
    res1_tmp_ptr_ = dummy_res_rw_tx_;
  }

  GPU_debug_group_begin("EEVEE Ray-Traced Direct Illumination");
  inst_.tdr_submit_banded(trace_ps_, view, trace_dispatch_, band_y_, trace_ext);
  if (active_restir_) {
    inst_.tdr_submit_banded(restir_spatial_ps_, view, trace_dispatch_, band_y_, trace_ext);
    restir_res0_tmp_.release();
    restir_res1_tmp_.release();
    restir_hist_idx_ ^= 1;
    restir_valid_history_ = true;
  }

  if (bypass_denoise_) {
    resolved_diff_tx_.acquire_2d(extent, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);
    resolved_spec_tx_.acquire_2d(extent, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);
    depth_curr_ptr_ = inst_.rt_scene.curr_linear_depth_tx();
    guide_closure_ptr_ = dummy_zero_tx_;
    atrous_diff_src_ptr_[0] = raw_diff_tx_;
    atrous_diff_dst_ptr_[0] = resolved_diff_tx_;
    atrous_spec_src_ptr_[0] = raw_spec_tx_;
    atrous_spec_dst_ptr_[0] = resolved_spec_tx_;
    static_cast<RTDIData &>(data_iter_[0]) = static_cast<const RTDIData &>(data_);
    data_iter_[0].extra.w = 0;
    data_iter_[0].config.w |= RTDI_FLAG_FINAL_PASS | RTDI_FLAG_BYPASS_DENOISE;
    data_iter_[0].push_update();
    inst_.manager->submit(spatial_ps_[0], view);
    raw_diff_tx_.release();
    raw_spec_tx_.release();
  }
  else {
    guide_closure_tx_.acquire_2d(extent, gpu::TextureFormat::SFLOAT_32_32, rw_usage);
    guide_closure_ptr_ = guide_closure_tx_;
    atrous_diff_tmp_.acquire_2d(extent, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);
    atrous_spec_tmp_.acquire_2d(extent, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);
    resolved_diff_tx_.acquire_2d(extent, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);
    resolved_spec_tx_.acquire_2d(extent, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);

    const int rtdi_res_scale = math::max(data_.extra.x, 1);
    const uint64_t total_taa = inst_.sampling.sample_count();
    int eff_svgf_iters = svgf_iterations_;
    if (inst_.is_image_render && !inst_.is_viewport_image_render && is_static_cam &&
        (data_.config.w & RTDI_FLAG_TEMPORAL) != 0 && svgf_iterations_ > 0)
    {
      if (total_taa >= 4 && !inst_.sampling.finished() && progressive_count_ >= 1) {
        eff_svgf_iters = 1;
      }
      else if (progressive_count_ >= 48 && rtdi_res_scale == 1) {
        eff_svgf_iters = 0;
      }
      else if (progressive_count_ >= 24) {
        eff_svgf_iters = math::min(svgf_iterations_, 1);
      }
      else if (progressive_count_ >= 8) {
        eff_svgf_iters = math::min(svgf_iterations_, 2);
      }
    }

    const int num_passes = math::max(eff_svgf_iters, 1);
    const bool start_in_resolved = (eff_svgf_iters > 0 && (eff_svgf_iters % 2 == 0));
    gpu::Texture *d_tmp = atrous_diff_tmp_;
    gpu::Texture *d_res = resolved_diff_tx_;
    gpu::Texture *s_tmp = atrous_spec_tmp_;
    gpu::Texture *s_res = resolved_spec_tx_;
    atrous_diff_init_ptr_ = start_in_resolved ? d_res : d_tmp;
    atrous_spec_init_ptr_ = start_in_resolved ? s_res : s_tmp;

    gpu::Texture *cur_d_src = atrous_diff_init_ptr_;
    gpu::Texture *cur_d_dst = start_in_resolved ? d_tmp : d_res;
    gpu::Texture *cur_s_src = atrous_spec_init_ptr_;
    gpu::Texture *cur_s_dst = start_in_resolved ? s_tmp : s_res;
    for (int k = 0; k < num_passes; k++) {
      atrous_diff_src_ptr_[k] = cur_d_src;
      atrous_diff_dst_ptr_[k] = cur_d_dst;
      atrous_spec_src_ptr_[k] = cur_s_src;
      atrous_spec_dst_ptr_[k] = cur_s_dst;
      static_cast<RTDIData &>(data_iter_[k]) = static_cast<const RTDIData &>(data_);
      data_iter_[k].extra.w = (eff_svgf_iters > 0) ? (1 << k) : 0;
      if (k + 1 == num_passes) {
        data_iter_[k].config.w |= RTDI_FLAG_FINAL_PASS;
      }
      else {
        data_iter_[k].config.w &= ~RTDI_FLAG_FINAL_PASS;
      }
      data_iter_[k].push_update();
      std::swap(cur_d_src, cur_d_dst);
      std::swap(cur_s_src, cur_s_dst);
    }

    inst_.manager->submit(temporal_ps_, view);
    for (int k = 0; k < num_passes; k++) {
      inst_.manager->submit(spatial_ps_[k], view);
    }
    atrous_diff_tmp_.release();
    atrous_spec_tmp_.release();
    guide_closure_tx_.release();
    raw_diff_tx_.release();
    raw_spec_tx_.release();
    hist_idx_ ^= 1;
    valid_history_ = true;
    progressive_count_ = math::min(progressive_count_ + 1, 4096);
  }

  history_persmat_ = curr_persmat;
  history_unjittered_persmat_ = curr_unjittered_persmat;
  GPU_debug_group_end();
}

void RayTracedDirectIllum::release_frame()
{
  if (raw_diff_tx_.is_valid()) {
    raw_diff_tx_.release();
  }
  if (raw_spec_tx_.is_valid()) {
    raw_spec_tx_.release();
  }
  if (resolved_diff_tx_.is_valid()) {
    resolved_diff_tx_.release();
  }
  if (resolved_spec_tx_.is_valid()) {
    resolved_spec_tx_.release();
  }
}

void RayTracedDirectIllum::free_history()
{
  valid_history_ = false;
  restir_valid_history_ = false;
  has_scene_hashes_ = false;
  progressive_count_ = 0;
  history_diff_tx_[0].free();
  history_diff_tx_[1].free();
  history_spec_tx_[0].free();
  history_spec_tx_[1].free();
  moments_diff_tx_[0].free();
  moments_diff_tx_[1].free();
  moments_spec_tx_[0].free();
  moments_spec_tx_[1].free();
  restir_res0_hist_[0].free();
  restir_res0_hist_[1].free();
  restir_res1_hist_[0].free();
  restir_res1_hist_[1].free();
  history_extent_ = int2(0);
  restir_extent_ = int2(0);
}

void RayTracedDirectIllum::swap_anim_history(AnimHistory &h)
{
  std::swap(valid_history_, h.valid_history);
  std::swap(restir_valid_history_, h.restir_valid_history);
  std::swap(hist_idx_, h.hist_idx);
  std::swap(restir_hist_idx_, h.restir_hist_idx);
  std::swap(history_extent_, h.history_extent);
  std::swap(restir_extent_, h.restir_extent);
  std::swap(frame_counter_, h.frame_counter);
  std::swap(progressive_count_, h.progressive_count);
  std::swap(has_scene_hashes_, h.has_scene_hashes);
  std::swap(last_emissive_hash_, h.last_emissive_hash);
  std::swap(last_scene_geom_hash_, h.last_scene_geom_hash);
  std::swap(last_lights_hash_, h.last_lights_hash);
  std::swap(history_persmat_, h.history_persmat);
  std::swap(history_unjittered_persmat_, h.history_unjittered_persmat);
  auto swap_tex = [](Texture &a, Texture &b) {
    Texture tmp;
    tmp = std::move(a);
    a = std::move(b);
    b = std::move(tmp);
  };
  for (int i = 0; i < 2; i++) {
    swap_tex(history_diff_tx_[i], h.history_diff_tx[i]);
    swap_tex(history_spec_tx_[i], h.history_spec_tx[i]);
    swap_tex(moments_diff_tx_[i], h.moments_diff_tx[i]);
    swap_tex(moments_spec_tx_[i], h.moments_spec_tx[i]);
    swap_tex(restir_res0_hist_[i], h.restir_res0_hist[i]);
    swap_tex(restir_res1_hist_[i], h.restir_res1_hist[i]);
  }
}

void RayTracedDirectIllum::reset_for_camera_cut()
{
  valid_history_ = false;
  restir_valid_history_ = false;
  has_scene_hashes_ = false;
  progressive_count_ = 0;
}

}  // namespace blender::eevee
