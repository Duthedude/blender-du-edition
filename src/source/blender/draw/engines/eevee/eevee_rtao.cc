/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <cmath>
#include <utility>

#include "BKE_idprop.hh"
#include "DEG_depsgraph_query.hh"
#include "DNA_scene_types.h"
#include "GPU_capabilities.hh"
#include "GPU_debug.hh"
#include "GPU_state.hh"

#include "DRW_post_process.hh"
#include "eevee_instance.hh"
#include "eevee_rtao.hh"

namespace blender::eevee {

namespace {

static const IDProperty *get_pp_group(const Instance &inst)
{
  return DRW_post_process_get_effective_group(inst.scene, inst.is_image_render || inst.is_playback);
}

static bool pp_bool(const IDProperty *pp, const char *name, bool fallback)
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

static int pp_int(const IDProperty *pp, const char *name, int fallback)
{
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, name);
  return (p && p->type == IDP_INT) ? IDP_int_get(p) : fallback;
}

static float pp_float(const IDProperty *pp, const char *name, float fallback)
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

static bool rtao_matrices_close(const float4x4 &a, const float4x4 &b)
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

void RayTracedAO::init()
{
  enabled_ = false;

  float4 white(1.0f, 1.0f, 1.0f, 1.0f);
  dummy_white_tx_.ensure_2d(
      gpu::TextureFormat::SFLOAT_16_16_16_16, int2(1, 1), GPU_TEXTURE_USAGE_SHADER_READ, white);
  constexpr eGPUTextureUsage dummy_rw_usage = GPU_TEXTURE_USAGE_SHADER_READ |
                                             GPU_TEXTURE_USAGE_SHADER_WRITE;
  if (dummy_rw_tx_.ensure_2d(
          gpu::TextureFormat::SFLOAT_16_16_16_16, int2(1, 1), dummy_rw_usage))
  {
    dummy_rw_tx_.clear(float4(1.0f, 1.0f, 1.0f, 0.0f));
  }
  if (dummy_bent_rw_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16, int2(1, 1), dummy_rw_usage)) {
    dummy_bent_rw_tx_.clear(float4(0.0f));
  }

  AOData &ao_uni = inst_.uniform_data.data.ao;
  ao_uni._pad0 = 0.0f;
  ao_uni._pad1 = 0.0f;
  ao_uni._pad2 = 0.0f;

  if (inst_.is_light_bake || !GPU_ray_query_support()) {
    return;
  }

  bypass_denoise_ = inst_.dlss_rr.bypass_rt_denoisers();

  const IDProperty *pp = get_pp_group(inst_);
  if (pp == nullptr) {
    return;
  }

  const bool active = pp_bool(pp, "use_rtao", false);
  const float intensity = pp_float(pp, "rtao_intensity", 1.0f);
  enabled_ = active && (intensity > 1e-4f);
  if (!enabled_) {
    valid_history_ = false;
    history_tx_[0].free();
    history_tx_[1].free();
    history_bent_tx_[0].free();
    history_bent_tx_[1].free();
    history_extent_ = int2(0);
  }
}

void RayTracedAO::sync()
{
  AOData &ao_uni = inst_.uniform_data.data.ao;
  if (!enabled_ || inst_.rt_scene.tlas() == nullptr) {
    enabled_ = false;
    ao_uni._pad0 = 0.0f;
    ao_uni._pad1 = 0.0f;
    ao_uni._pad2 = 0.0f;
    return;
  }

  bypass_denoise_ = inst_.dlss_rr.bypass_rt_denoisers();

  const IDProperty *pp = get_pp_group(inst_);
  if (pp == nullptr) {
    enabled_ = false;
    ao_uni._pad0 = 0.0f;
    return;
  }

  const float intensity = math::clamp(pp_float(pp, "rtao_intensity", 1.0f), 0.0f, 4.0f);
  const bool ssbn_on = pp_bool(pp, "use_ssbn", false);
  const float cone_intensity = ssbn_on ?
                                   math::max(intensity,
                                             math::clamp(pp_float(pp, "ssbn_power", 1.0f), 0.25f, 4.0f)) :
                                   intensity;
  float max_length = math::clamp(pp_float(pp, "rtao_max_length", 2.5f), 0.01f, 500.0f);
  const int sample_count = math::clamp(pp_int(pp, "rtao_sample_count", 2), 1, 32);
  float direct_str = math::clamp(
      pp_float(pp, "rtao_direct_lighting_strength", 0.0f), 0.0f, 1.0f);
  float spec_str = math::clamp(pp_float(pp, "rtao_specular_occlusion", 0.65f), 0.0f, 1.0f);
  if (ssbn_on) {
    direct_str = math::max(
        direct_str, math::clamp(pp_float(pp, "ssbn_direct_micro_shadows", 0.25f), 0.0f, 1.0f));
    spec_str = math::max(spec_str,
                         math::clamp(pp_float(pp, "ssbn_specular_occlusion", 0.75f), 0.0f, 1.0f));
  }
  const bool full_res = bypass_denoise_ ? true : pp_bool(pp, "rtao_full_resolution", true);
  const bool denoise = bypass_denoise_ ? false : pp_bool(pp, "rtao_denoise", true);
  const float denoiser_rad = math::clamp(pp_float(pp, "rtao_denoiser_radius", 0.6f), 0.0f, 2.0f);
  const int svgf_iters = math::clamp(pp_int(pp, "rtao_svgf_iterations", 4), 1, SVGF_MAX_ITERS);
  const bool temporal = bypass_denoise_ ? false : pp_bool(pp, "rtao_temporal_accumulation", true);
  const bool progressive = bypass_denoise_ ? false : pp_bool(pp, "rtao_progressive", true);
  const int max_accum = math::clamp(pp_int(pp, "rtao_max_accum", 64), 8, 4096);
  use_temporal_ = temporal;
  if (!use_temporal_) {
    valid_history_ = false;
    history_tx_[0].free();
    history_tx_[1].free();
    history_bent_tx_[0].free();
    history_bent_tx_[1].free();
    history_extent_ = int2(0);
  }
  float normal_bias = math::clamp(pp_float(pp, "rtao_normal_bias", 0.005f), 1e-4f, 0.2f);
  const float falloff_power = math::clamp(pp_float(pp, "rtao_power", 1.0f), 0.25f, 4.0f);
  const bool cull_back = pp_bool(pp, "rt_cull_backfaces", false);
  if (inst_.rt_scene.use_rt_settings()) {
    max_length = math::min(max_length, inst_.rt_scene.max_distance());
    normal_bias = math::max(normal_bias, inst_.rt_scene.ray_bias());
  }

  const int res_scale = full_res ? 1 : 2;
  const int ao_pass_id = inst_.render_buffers.data.ambient_occlusion_id;
  const bool write_ao_pass = (ao_pass_id >= 0);

  int flags = 0;
  if (denoise && denoiser_rad > 1e-3f) {
    flags |= RTAO_FLAG_DENOISE;
  }
  if (temporal) {
    flags |= RTAO_FLAG_TEMPORAL;
    if (progressive) {
      flags |= RTAO_FLAG_PROGRESSIVE;
    }
  }
  if (cull_back) {
    flags |= RTAO_FLAG_CULL_BACKFACES;
  }
  if (write_ao_pass) {
    flags |= RTAO_FLAG_WRITE_AO_PASS;
  }
  if (inst_.rtdi.enabled() || inst_.rt_shadows.enabled()) {
    flags |= RTAO_FLAG_DIRECT_MICRO_ONLY;
  }

  svgf_iterations_ = (denoise && denoiser_rad > 1e-3f) ? svgf_iters : 0;
  intensity_ = intensity;
  max_length_ = max_length;
  falloff_power_ = falloff_power;
  direct_strength_ = direct_str;
  specular_occlusion_ = spec_str;

  const int cone_int_fp = math::max(1, int(std::round(cone_intensity * 1000.0f)));
  data_.params0 = float4(intensity, max_length, normal_bias, falloff_power);
  data_.params1 = float4(denoiser_rad, direct_str, spec_str, 0.90f);
  data_.config = int4(sample_count, int(frame_counter_), flags, res_scale);
  data_.pass_ids = int4(ao_pass_id, 0, max_accum, cone_int_fp);

  ao_uni._pad0 = 1.0f;
  ao_uni._pad1 = direct_str;
  ao_uni._pad2 = spec_str;

  const GPUSamplerState nearest_clamp = GPUSamplerState::default_sampler();
  const GPUSamplerState linear_clamp = {GPU_SAMPLER_FILTERING_LINEAR,
                                        GPU_SAMPLER_EXTEND_MODE_EXTEND,
                                        GPU_SAMPLER_EXTEND_MODE_EXTEND};

  trace_ps_.init();
  trace_ps_.shader_set(inst_.shaders.static_shader_get(RTAO_TRACE));
  trace_ps_.push_constant("band_y", &band_y_);
  trace_ps_.bind_ubo("rtao", &data_);
  trace_ps_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest_clamp);
  trace_ps_.bind_texture(
      "prepass_normal_tx", &inst_.render_buffers.prepass_normal_tx, nearest_clamp);
  trace_ps_.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
  inst_.gbuffer.bind_resources(trace_ps_);
  trace_ps_.bind_tlas("scene_tlas", inst_.rt_scene.tlas());
  trace_ps_.bind_ssbo("rt_instances", &inst_.rt_scene.instances_buf());
  trace_ps_.bind_ssbo("rt_triangles", &inst_.rt_scene.triangles_buf());
  trace_ps_.bind_ssbo("rt_materials", &inst_.rt_scene.materials_buf());
  trace_ps_.bind_ssbo("rt_decals", &inst_.rt_scene.decals_buf());
  trace_ps_.bind_ssbo("rt_mat_ops", &inst_.rt_scene.mat_ops_buf());
  trace_ps_.bind_image("raw_ao_img", &raw_ao_tx_);
  trace_ps_.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  trace_ps_.dispatch(&trace_dispatch_);

  hist_read_ptr_ = use_temporal_ ? static_cast<gpu::Texture *>(history_tx_[hist_idx_]) :
                                   static_cast<gpu::Texture *>(dummy_rw_tx_);
  hist_write_ptr_ = use_temporal_ ? static_cast<gpu::Texture *>(history_tx_[hist_idx_ ^ 1]) :
                                    static_cast<gpu::Texture *>(dummy_rw_tx_);
  hist_bent_read_ptr_ = use_temporal_ ? static_cast<gpu::Texture *>(history_bent_tx_[hist_idx_]) :
                                        static_cast<gpu::Texture *>(dummy_bent_rw_tx_);
  hist_bent_write_ptr_ = use_temporal_ ?
                             static_cast<gpu::Texture *>(history_bent_tx_[hist_idx_ ^ 1]) :
                             static_cast<gpu::Texture *>(dummy_bent_rw_tx_);
  depth_prev_ptr_ = inst_.rt_scene.prev_linear_depth_tx();
  depth_curr_ptr_ = inst_.rt_scene.curr_linear_depth_tx();

  temporal_ps_.init();
  temporal_ps_.shader_set(inst_.shaders.static_shader_get(RTAO_TEMPORAL));
  temporal_ps_.bind_ubo("rtao", &data_);
  temporal_ps_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest_clamp);
  temporal_ps_.bind_texture(
      "prepass_normal_tx", &inst_.render_buffers.prepass_normal_tx, nearest_clamp);
  inst_.gbuffer.bind_resources(temporal_ps_);
  temporal_ps_.bind_texture("raw_ao_tx", &raw_ao_tx_, nearest_clamp);
  temporal_ps_.bind_texture("history_ao_tx", &hist_read_ptr_, linear_clamp);
  temporal_ps_.bind_texture("history_depth_tx", &depth_prev_ptr_, nearest_clamp);
  temporal_ps_.bind_texture("history_bent_tx", &hist_bent_read_ptr_, nearest_clamp);
  temporal_ps_.bind_image("accum_ao_img", &hist_write_ptr_);
  temporal_ps_.bind_image("out_lin_depth_img", &depth_curr_ptr_);
  temporal_ps_.bind_image("init_svgf_img", &atrous_init_ptr_);
  temporal_ps_.bind_image("out_guide_ns_img", &guide_ns_tx_);
  temporal_ps_.bind_image("accum_bent_img", &hist_bent_write_ptr_);
  temporal_ps_.bind_image("init_bent_img", &bent_init_ptr_);
  temporal_ps_.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  temporal_ps_.dispatch(&full_dispatch_);

  const int num_passes = math::max(svgf_iterations_, 1);
  for (int k = 0; k < num_passes; k++) {
    spatial_ps_[k].init();
    spatial_ps_[k].shader_set(inst_.shaders.static_shader_get(RTAO_SPATIAL));
    spatial_ps_[k].bind_ubo("rtao", &data_iter_[k]);
    spatial_ps_[k].bind_texture("lin_depth_tx", &depth_curr_ptr_, nearest_clamp);
    spatial_ps_[k].bind_texture("guide_ns_tx", &guide_ns_tx_, nearest_clamp);
    spatial_ps_[k].bind_texture("accum_ao_tx", &atrous_src_ptr_[k], nearest_clamp);
    spatial_ps_[k].bind_texture("accum_bent_tx", &bent_src_ptr_[k], nearest_clamp);
    spatial_ps_[k].bind_resources(inst_.lights);
    spatial_ps_[k].bind_image("out_ao_img", &atrous_dst_ptr_[k]);
    spatial_ps_[k].bind_image("out_bent_img", &bent_dst_ptr_[k]);
    spatial_ps_[k].bind_image(RBUFS_VALUE_SLOT, &inst_.render_buffers.rp_value_tx);
    spatial_ps_[k].barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
    spatial_ps_[k].dispatch(&full_dispatch_);
    spatial_ps_[k].barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  }
}

void RayTracedAO::render(View &view, int2 extent)
{
  if (!enabled_) {
    return;
  }
  release_frame();

  const int res_scale = math::max(data_.config.w, 1);
  const int2 trace_ext = math::max(int2(1, 1), math::divide_ceil(extent, int2(res_scale)));

  constexpr eGPUTextureUsage rw_usage = GPU_TEXTURE_USAGE_SHADER_READ |
                                        GPU_TEXTURE_USAGE_SHADER_WRITE;

  if (use_temporal_) {
    const bool r0 = history_tx_[0].ensure_2d(
        gpu::TextureFormat::SFLOAT_16_16_16_16, extent, rw_usage);
    const bool r1 = history_tx_[1].ensure_2d(
        gpu::TextureFormat::SFLOAT_16_16_16_16, extent, rw_usage);
    const bool rb0 = history_bent_tx_[0].ensure_2d(
        gpu::TextureFormat::SFLOAT_16_16, extent, rw_usage);
    const bool rb1 = history_bent_tx_[1].ensure_2d(
        gpu::TextureFormat::SFLOAT_16_16, extent, rw_usage);
    if (r0 || r1 || rb0 || rb1 || history_extent_ != extent) {
      history_tx_[0].clear(float4(1.0f, 1.0f, 1.0f, 0.0f));
      history_tx_[1].clear(float4(1.0f, 1.0f, 1.0f, 0.0f));
      history_bent_tx_[0].clear(float4(0.0f));
      history_bent_tx_[1].clear(float4(0.0f));
      valid_history_ = false;
      progressive_count_ = 0;
      history_extent_ = extent;
    }
  }

  const uint64_t cur_geom_hash = inst_.rt_scene.scene_geom_hash();
  bool scene_dynamic = false;
  if (has_scene_hash_ && cur_geom_hash != last_scene_geom_hash_) {
    progressive_count_ = 0;
    scene_dynamic = true;
  }
  last_scene_geom_hash_ = cur_geom_hash;
  has_scene_hash_ = true;

  const float4x4 curr_unjittered_persmat = inst_.camera.data_get().persmat;
  const bool is_static_cam = use_temporal_ && valid_history_ && !scene_dynamic &&
                             !inst_.depth_of_field.enabled() &&
                             rtao_matrices_close(history_unjittered_persmat_,
                                                 curr_unjittered_persmat);
  if (!is_static_cam) {
    progressive_count_ = 0;
  }

  hist_read_ptr_ = use_temporal_ ? static_cast<gpu::Texture *>(history_tx_[hist_idx_]) :
                                   static_cast<gpu::Texture *>(dummy_rw_tx_);
  hist_write_ptr_ = use_temporal_ ? static_cast<gpu::Texture *>(history_tx_[hist_idx_ ^ 1]) :
                                    static_cast<gpu::Texture *>(dummy_rw_tx_);
  hist_bent_read_ptr_ = use_temporal_ ? static_cast<gpu::Texture *>(history_bent_tx_[hist_idx_]) :
                                        static_cast<gpu::Texture *>(dummy_bent_rw_tx_);
  hist_bent_write_ptr_ = use_temporal_ ?
                             static_cast<gpu::Texture *>(history_bent_tx_[hist_idx_ ^ 1]) :
                             static_cast<gpu::Texture *>(dummy_bent_rw_tx_);
  depth_prev_ptr_ = inst_.rt_scene.prev_linear_depth_tx();
  depth_curr_ptr_ = inst_.rt_scene.curr_linear_depth_tx();

  if (valid_history_ && inst_.rt_scene.depth_history_valid()) {
    data_.config.z |= RTAO_FLAG_VALID_HISTORY;
  }
  else {
    data_.config.z &= ~RTAO_FLAG_VALID_HISTORY;
  }
  if (is_static_cam) {
    data_.config.z |= RTAO_FLAG_STATIC_CAMERA;
  }
  else {
    data_.config.z &= ~RTAO_FLAG_STATIC_CAMERA;
  }
  if (inst_.rt_scene.claim_linear_depth_write()) {
    data_.config.z |= RTAO_FLAG_WRITE_LIN_DEPTH;
  }
  else {
    data_.config.z &= ~RTAO_FLAG_WRITE_LIN_DEPTH;
  }
  data_.config.y = int(frame_counter_++);
  data_.history_persmat = history_unjittered_persmat_;
  data_.screen = int4(trace_ext.x, trace_ext.y, extent.x, extent.y);
  data_.pass_ids.y = 0;
  data_.push_update();

  trace_dispatch_ = int3(math::divide_ceil(trace_ext, int2(RTAO_GROUP_SIZE)), 1);
  full_dispatch_ = int3(math::divide_ceil(extent, int2(RTAO_GROUP_SIZE)), 1);

  int eff_svgf_iters = svgf_iterations_;
  if (inst_.is_image_render && !inst_.is_viewport_image_render && is_static_cam && use_temporal_ &&
      svgf_iterations_ > 0)
  {
    if (progressive_count_ >= 48 && res_scale == 1) {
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
  raw_ao_tx_.acquire_2d(trace_ext, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);
  guide_ns_tx_.acquire_2d(extent, gpu::TextureFormat::SFLOAT_16_16, rw_usage);
  atrous_tmp_tx_.acquire_2d(extent, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);
  bent_tmp_tx_.acquire_2d(extent, gpu::TextureFormat::SFLOAT_16_16, rw_usage);
  resolved_bent_tx_.acquire_2d(extent, gpu::TextureFormat::SFLOAT_16_16, rw_usage);
  resolved_ao_tx_.acquire_2d(extent, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);

  const bool start_in_resolved = (num_passes % 2 == 0);
  gpu::Texture *t_tmp = atrous_tmp_tx_;
  gpu::Texture *t_res = resolved_ao_tx_;
  gpu::Texture *t_btmp = bent_tmp_tx_;
  gpu::Texture *t_bres = resolved_bent_tx_;
  atrous_init_ptr_ = start_in_resolved ? t_res : t_tmp;
  bent_init_ptr_ = start_in_resolved ? t_bres : t_btmp;

  gpu::Texture *cur_src = atrous_init_ptr_;
  gpu::Texture *cur_dst = start_in_resolved ? t_tmp : t_res;
  gpu::Texture *cur_bsrc = bent_init_ptr_;
  gpu::Texture *cur_bdst = start_in_resolved ? t_btmp : t_bres;
  for (int k = 0; k < num_passes; k++) {
    atrous_src_ptr_[k] = cur_src;
    atrous_dst_ptr_[k] = cur_dst;
    bent_src_ptr_[k] = cur_bsrc;
    bent_dst_ptr_[k] = cur_bdst;
    static_cast<RTAOData &>(data_iter_[k]) = static_cast<const RTAOData &>(data_);
    data_iter_[k].pass_ids.y = (eff_svgf_iters > 0) ? (1 << k) : 0;
    if (k + 1 == num_passes) {
      data_iter_[k].config.z |= RTAO_FLAG_FINAL_PASS;
    }
    else {
      data_iter_[k].config.z &= ~RTAO_FLAG_FINAL_PASS;
    }
    data_iter_[k].push_update();
    std::swap(cur_src, cur_dst);
    std::swap(cur_bsrc, cur_bdst);
  }

  GPU_debug_group_begin("EEVEE Ray-Traced AO (SVGF)");
  inst_.tdr_submit_banded(trace_ps_, view, trace_dispatch_, band_y_, trace_ext, RTAO_GROUP_SIZE);
  inst_.manager->submit(temporal_ps_, view);
  for (int k = 0; k < num_passes; k++) {
    inst_.manager->submit(spatial_ps_[k], view);
  }

  bent_tmp_tx_.release();
  atrous_tmp_tx_.release();
  guide_ns_tx_.release();
  raw_ao_tx_.release();

  hist_idx_ ^= 1;
  history_persmat_ = view.persmat();
  history_unjittered_persmat_ = curr_unjittered_persmat;
  valid_history_ = true;
  if (use_temporal_) {
    progressive_count_ = math::min(progressive_count_ + 1, 4096);
  }
  GPU_debug_group_end();
}

void RayTracedAO::release_ao_frame()
{
  if (resolved_ao_tx_.is_valid()) {
    resolved_ao_tx_.release();
  }
}

void RayTracedAO::release_frame()
{
  release_ao_frame();
  if (resolved_bent_tx_.is_valid()) {
    resolved_bent_tx_.release();
  }
}

void RayTracedAO::free_history()
{
  valid_history_ = false;
  progressive_count_ = 0;
  history_tx_[0].free();
  history_tx_[1].free();
  history_bent_tx_[0].free();
  history_bent_tx_[1].free();
  history_extent_ = int2(0);
}

}  // namespace blender::eevee
