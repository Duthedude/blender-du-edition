/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <cstring>

#include "BKE_idprop.hh"
#include "DEG_depsgraph_query.hh"
#include "DNA_scene_types.h"
#include "GPU_capabilities.hh"
#include "GPU_debug.hh"
#include "GPU_state.hh"
#include "GPU_texture.hh"

#include "DRW_post_process.hh"
#include "eevee_instance.hh"
#include "eevee_rtr.hh"

namespace blender::eevee {

namespace {

static const IDProperty *rtr_get_pp_group(const Instance &inst)
{
  return DRW_post_process_get_effective_group(inst.scene, inst.is_image_render || inst.is_playback);
}

static bool rtr_pp_bool(const IDProperty *pp, const char *name, bool fallback)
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

static int rtr_pp_int(const IDProperty *pp, const char *name, int fallback)
{
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, name);
  return (p && p->type == IDP_INT) ? IDP_int_get(p) : fallback;
}

static float rtr_pp_float(const IDProperty *pp, const char *name, float fallback)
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

static int rtr_pp_mode(const IDProperty *pp)
{
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, "rtr_mode");
  if (!p) {
    return RTR_MODE_MIXED;
  }
  if (p->type == IDP_INT) {
    return math::clamp(IDP_int_get(p), 0, 2);
  }
  if (p->type == IDP_STRING) {
    const char *s = IDP_string_get(p);
    if (STREQ(s, "PERFORMANCE")) {
      return RTR_MODE_PERFORMANCE;
    }
    if (STREQ(s, "QUALITY")) {
      return RTR_MODE_QUALITY;
    }
    return RTR_MODE_MIXED;
  }
  return RTR_MODE_MIXED;
}

static bool rtr_matrices_close(const float4x4 &a, const float4x4 &b)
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

void RayTracedReflections::init()
{
  enabled_ = false;

  float4 zero(0.0f);
  dummy_zero_tx_.ensure_2d(
      gpu::TextureFormat::SFLOAT_16_16_16_16, int2(1, 1), GPU_TEXTURE_USAGE_SHADER_READ, zero);
  dummy_res_f32_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_32_32_32_32,
                              int2(1, 1),
                              GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE,
                              zero);
  dummy_res_f16_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16_16_16,
                              int2(1, 1),
                              GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE,
                              zero);

  if (inst_.is_light_bake || !GPU_ray_query_support()) {
    return;
  }

  bypass_denoise_ = inst_.dlss_rr.bypass_rt_denoisers();

  const IDProperty *pp = rtr_get_pp_group(inst_);
  if (pp == nullptr) {
    return;
  }

  const bool active = rtr_pp_bool(pp, "use_rtr", false);
  const float intensity = rtr_pp_float(pp, "rtr_intensity", 1.0f);
  mode_ = rtr_pp_mode(pp);
  enabled_ = active && (intensity > 1e-4f);
  if (!enabled_) {
    valid_history_ = false;
    restir_valid_history_ = false;
    progressive_count_ = 0;
    history_tx_[0].free();
    history_tx_[1].free();
    moments_tx_[0].free();
    moments_tx_[1].free();
    restir_pos_hist_[0].free();
    restir_pos_hist_[1].free();
    restir_rad_hist_[0].free();
    restir_rad_hist_[1].free();
    restir_meta_hist_[0].free();
    restir_meta_hist_[1].free();
    history_extent_ = int2(0);
    restir_extent_ = int2(0);
  }
}

void RayTracedReflections::sync()
{
  if (!enabled_ || inst_.rt_scene.tlas() == nullptr) {
    enabled_ = false;
    return;
  }

  bypass_denoise_ = inst_.dlss_rr.bypass_rt_denoisers();

  const IDProperty *pp = rtr_get_pp_group(inst_);
  if (pp == nullptr) {
    enabled_ = false;
    return;
  }

  const int mode = rtr_pp_mode(pp);
  mode_ = mode;
  const float intensity = math::clamp(rtr_pp_float(pp, "rtr_intensity", 1.0f), 0.0f, 4.0f);
  const float max_rough = math::clamp(rtr_pp_float(pp, "rtr_max_roughness", 0.65f), 0.05f, 1.0f);
  float max_len = math::clamp(rtr_pp_float(pp, "rtr_max_length", 100.0f), 0.5f, 2000.0f);
  float clamp_val = math::clamp(rtr_pp_float(pp, "rtr_clamp_value", 25.0f), 0.5f, 500.0f);
  const int sample_count = math::clamp(rtr_pp_int(pp, "rtr_sample_count", 1), 1, 16);
  const int max_bounces = math::clamp(rtr_pp_int(pp, "rtr_bounce_count", 1), 1, 2);
  const bool full_res = bypass_denoise_ ? true : rtr_pp_bool(pp, "rtr_full_resolution", true);
  const bool denoise = bypass_denoise_ ? false : rtr_pp_bool(pp, "rtr_denoise", true);
  const float denoiser_rad = math::clamp(rtr_pp_float(pp, "rtr_denoiser_radius", 0.6f), 0.0f, 2.0f);
  const int svgf_iters = math::clamp(rtr_pp_int(pp, "rtr_svgf_iterations", 4), 1, SVGF_MAX_ITERS);
  const bool temporal = bypass_denoise_ ? false : rtr_pp_bool(pp, "rtr_temporal_accumulation", true);
  use_temporal_ = temporal;
  if (!use_temporal_) {
    valid_history_ = false;
    progressive_count_ = 0;
    history_tx_[0].free();
    history_tx_[1].free();
    moments_tx_[0].free();
    moments_tx_[1].free();
    history_extent_ = int2(0);
  }
  const bool progressive = bypass_denoise_ ? false : rtr_pp_bool(pp, "rtr_progressive", true);
  use_restir_ = rtr_pp_bool(pp, "rtr_restir", true);
  if (!use_restir_) {
    restir_valid_history_ = false;
    restir_pos_hist_[0].free();
    restir_pos_hist_[1].free();
    restir_rad_hist_[0].free();
    restir_rad_hist_[1].free();
    restir_meta_hist_[0].free();
    restir_meta_hist_[1].free();
    restir_extent_ = int2(0);
  }
  float normal_bias = math::clamp(rtr_pp_float(pp, "rtr_normal_bias", 0.005f), 1e-4f, 0.2f);
  const float amb_dimmer = math::clamp(
      rtr_pp_float(pp, "rtr_ambient_probe_dimmer", 1.0f), 0.0f, 2.0f);
  const bool cull_back = rtr_pp_bool(pp, "rt_cull_backfaces", false);
  if (inst_.rt_scene.use_rt_settings()) {
    max_len = math::min(max_len, inst_.rt_scene.max_distance());
    clamp_val = math::min(clamp_val, inst_.rt_scene.gi_clamp());
    normal_bias = math::max(normal_bias, inst_.rt_scene.ray_bias());
  }

  svgf_iterations_ = (denoise && denoiser_rad > 1e-3f) ? svgf_iters : 0;
  const int res_scale = (full_res || mode == RTR_MODE_QUALITY) ? 1 : 2;

  int flags = 0;
  if (denoise && denoiser_rad > 1e-3f) {
    flags |= RTR_FLAG_DENOISE;
  }
  if (temporal) {
    flags |= RTR_FLAG_TEMPORAL;
  }
  if (cull_back) {
    flags |= RTR_FLAG_CULL_BACKFACES;
  }
  if (progressive) {
    flags |= RTR_FLAG_PROGRESSIVE;
  }

  const bool use_rtao = inst_.rtao.enabled();
  const bool use_rtgi = inst_.rtgi.enabled();
  const bool use_rtdi = inst_.rtdi.enabled();
  const bool use_rtdi_emissive = inst_.rtdi.emissive_lights_enabled();
  const bool allow_screen_rt = (mode_ == RTR_MODE_MIXED);
  if (use_rtao) {
    flags |= RTR_FLAG_USE_RTAO;
  }
  if (use_rtgi) {
    flags |= RTR_FLAG_USE_RTGI;
  }
  if (use_rtdi) {
    flags |= RTR_FLAG_USE_RTDI;
  }
  if (use_rtdi_emissive) {
    flags |= RTR_FLAG_USE_RTDI_EMISSIVE;
  }
  if (use_restir_) {
    flags |= RTR_FLAG_RESTIR;
  }

  data_.params0 = float4(intensity, max_rough, max_len, clamp_val);
  data_.params1 = float4(denoiser_rad, normal_bias, 0.90f, amb_dimmer);
  data_.rtao_params = use_rtao ? float4(inst_.rtao.intensity(),
                                        inst_.rtao.max_length(),
                                        inst_.rtao.falloff_power(),
                                        inst_.rtao.direct_strength()) :
                                 float4(0.0f, 1.0f, 1.0f, 0.0f);
  data_.rtgi_params = float4(use_rtgi ? inst_.rtgi.intensity() : 0.0f,
                             use_rtgi ? inst_.rtgi.max_length() : 1.0f,
                             use_rtgi ? inst_.rtgi.ambient_dimmer() : 0.0f,
                             use_rtao ? inst_.rtao.specular_occlusion() : 0.0f);
  data_.rtdi_params = use_rtdi ? float4(inst_.rtdi.intensity(),
                                        inst_.rtdi.max_distance(),
                                        inst_.rtdi.clamp_value(),
                                        1.0f) :
                                 float4(1.0f, 200.0f, 50.0f, 0.0f);
  data_.rtdi_config = int4(use_rtdi_emissive ? int(inst_.rt_scene.emissive_tri_count()) : 0,
                           use_rtdi_emissive ? inst_.rtdi.emissive_samples() : 0,
                           0,
                           0);
  data_.config = int4(mode, sample_count, int(frame_counter_), flags);
  data_.extra = int4(res_scale, max_bounces, progressive_count_, 0);

  hist_read_ptr_ = use_temporal_ ? static_cast<gpu::Texture *>(history_tx_[hist_idx_]) :
                                   static_cast<gpu::Texture *>(dummy_res_f16_tx_);
  hist_write_ptr_ = use_temporal_ ? static_cast<gpu::Texture *>(history_tx_[hist_idx_ ^ 1]) :
                                    static_cast<gpu::Texture *>(dummy_res_f16_tx_);
  mom_read_ptr_ = use_temporal_ ? static_cast<gpu::Texture *>(moments_tx_[hist_idx_]) :
                                  static_cast<gpu::Texture *>(dummy_res_f16_tx_);
  mom_write_ptr_ = use_temporal_ ? static_cast<gpu::Texture *>(moments_tx_[hist_idx_ ^ 1]) :
                                   static_cast<gpu::Texture *>(dummy_res_f16_tx_);
  res_pos_prev_ptr_ = dummy_res_f32_tx_;
  res_rad_prev_ptr_ = dummy_res_f16_tx_;
  res_meta_prev_ptr_ = dummy_res_f32_tx_;
  res_pos_tmp_ptr_ = dummy_res_f32_tx_;
  res_rad_tmp_ptr_ = dummy_res_f16_tx_;
  res_meta_tmp_ptr_ = dummy_res_f32_tx_;
  res_pos_out_ptr_ = dummy_res_f32_tx_;
  res_rad_out_ptr_ = dummy_res_f16_tx_;
  res_meta_out_ptr_ = dummy_res_f32_tx_;
  depth_prev_ptr_ = inst_.rt_scene.prev_linear_depth_tx();
  depth_curr_ptr_ = inst_.rt_scene.curr_linear_depth_tx();
  feedback_ptr_ = dummy_zero_tx_;
  rtao_ptr_ = (allow_screen_rt && use_rtao) ? *inst_.rtao.resolved_tx() :
                                              *inst_.rtao.dummy_white_tx();
  rtgi_ptr_ = (allow_screen_rt && use_rtgi) ? *inst_.rtgi.resolved_tx() :
                                              *inst_.rtgi.dummy_zero_tx();
  rtdi_diff_ptr_ = (allow_screen_rt && use_rtdi) ? *inst_.rtdi.resolved_diff_tx() :
                                                   *inst_.rtdi.dummy_zero_tx();

  const GPUSamplerState nearest_clamp = GPUSamplerState::default_sampler();
  const GPUSamplerState linear_clamp = {GPU_SAMPLER_FILTERING_LINEAR,
                                        GPU_SAMPLER_EXTEND_MODE_EXTEND,
                                        GPU_SAMPLER_EXTEND_MODE_EXTEND};

  trace_ps_.init();
  trace_ps_.shader_set(inst_.shaders.static_shader_get(RTR_TRACE));
  trace_ps_.push_constant("band_y", &band_y_);
  trace_ps_.bind_ubo("rtr", &data_);
  trace_ps_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest_clamp);
  trace_ps_.bind_texture(
      "prepass_normal_tx", &inst_.render_buffers.prepass_normal_tx, nearest_clamp);
  trace_ps_.bind_texture("feedback_tx", &feedback_ptr_, linear_clamp);
  trace_ps_.bind_texture("rtao_tx", &rtao_ptr_, nearest_clamp);
  trace_ps_.bind_texture("rtgi_tx", &rtgi_ptr_, nearest_clamp);
  trace_ps_.bind_texture("rtdi_diff_tx", &rtdi_diff_ptr_, nearest_clamp);
  trace_ps_.bind_texture("prev_res_pos_tx", &res_pos_prev_ptr_, nearest_clamp);
  trace_ps_.bind_texture("prev_res_rad_tx", &res_rad_prev_ptr_, nearest_clamp);
  trace_ps_.bind_texture("prev_res_meta_tx", &res_meta_prev_ptr_, nearest_clamp);
  trace_ps_.bind_texture("vector_tx", &inst_.render_buffers.vector_tx, nearest_clamp);
  trace_ps_.bind_ubo("ve", &inst_.visual_env.ubo_data());
  trace_ps_.bind_texture("cloud_shadow_tx", inst_.visual_env.cloud_shadow_tx(), linear_clamp);
  trace_ps_.bind_texture("cloud_refl_tx", inst_.visual_env.cloud_refl_tx(), linear_clamp);
  trace_ps_.bind_tlas("scene_tlas", inst_.rt_scene.tlas());
  trace_ps_.bind_ssbo("rt_instances", &inst_.rt_scene.instances_buf());
  trace_ps_.bind_ssbo("rt_triangles", &inst_.rt_scene.triangles_buf());
  trace_ps_.bind_ssbo("rt_materials", &inst_.rt_scene.materials_buf());
  trace_ps_.bind_ssbo("rt_decals", &inst_.rt_scene.decals_buf());
  trace_ps_.bind_ssbo("rt_mat_ops", &inst_.rt_scene.mat_ops_buf());
  trace_ps_.bind_ssbo("rt_emissive_tris", &inst_.rt_scene.emissive_tris_buf());
  trace_ps_.bind_resources(inst_.lights);
  trace_ps_.bind_resources(inst_.sphere_probes);
  trace_ps_.bind_resources(inst_.volume_probes);
  inst_.gbuffer.bind_resources(trace_ps_);
  trace_ps_.bind_image("raw_rtr_img", &raw_rtr_tx_);
  trace_ps_.bind_image("raw_weight_img", &raw_weight_tx_);
  trace_ps_.bind_image("tmp_res_pos_img", &res_pos_tmp_ptr_);
  trace_ps_.bind_image("tmp_res_rad_img", &res_rad_tmp_ptr_);
  trace_ps_.bind_image("tmp_res_meta_img", &res_meta_tmp_ptr_);
  trace_ps_.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  trace_ps_.dispatch(&trace_dispatch_);

  if (use_restir_) {
    restir_spatial_ps_.init();
    restir_spatial_ps_.shader_set(inst_.shaders.static_shader_get(RTR_RESTIR_SPATIAL));
    restir_spatial_ps_.push_constant("band_y", &band_y_);
    restir_spatial_ps_.bind_ubo("rtr", &data_);
    restir_spatial_ps_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest_clamp);
    restir_spatial_ps_.bind_texture(
        "prepass_normal_tx", &inst_.render_buffers.prepass_normal_tx, nearest_clamp);
    restir_spatial_ps_.bind_texture("raw_weight_tx", &raw_weight_tx_, nearest_clamp);
    restir_spatial_ps_.bind_texture("tmp_res_pos_tx", &res_pos_tmp_ptr_, nearest_clamp);
    restir_spatial_ps_.bind_texture("tmp_res_rad_tx", &res_rad_tmp_ptr_, nearest_clamp);
    restir_spatial_ps_.bind_texture("tmp_res_meta_tx", &res_meta_tmp_ptr_, nearest_clamp);
    restir_spatial_ps_.bind_tlas("scene_tlas", inst_.rt_scene.tlas());
    restir_spatial_ps_.bind_ssbo("rt_instances", &inst_.rt_scene.instances_buf());
    restir_spatial_ps_.bind_ssbo("rt_triangles", &inst_.rt_scene.triangles_buf());
    restir_spatial_ps_.bind_ssbo("rt_materials", &inst_.rt_scene.materials_buf());
    restir_spatial_ps_.bind_ssbo("rt_decals", &inst_.rt_scene.decals_buf());
    restir_spatial_ps_.bind_ssbo("rt_mat_ops", &inst_.rt_scene.mat_ops_buf());
    inst_.gbuffer.bind_resources(restir_spatial_ps_);
    restir_spatial_ps_.bind_image("raw_rtr_img", &raw_rtr_tx_);
    restir_spatial_ps_.bind_image("out_res_pos_img", &res_pos_out_ptr_);
    restir_spatial_ps_.bind_image("out_res_rad_img", &res_rad_out_ptr_);
    restir_spatial_ps_.bind_image("out_res_meta_img", &res_meta_out_ptr_);
    restir_spatial_ps_.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
    restir_spatial_ps_.dispatch(&trace_dispatch_);
  }

  if (!bypass_denoise_) {
    temporal_ps_.init();
    temporal_ps_.shader_set(inst_.shaders.static_shader_get(RTR_TEMPORAL));
    temporal_ps_.bind_ubo("rtr", &data_);
    temporal_ps_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest_clamp);
    temporal_ps_.bind_texture(
        "prepass_normal_tx", &inst_.render_buffers.prepass_normal_tx, nearest_clamp);
    temporal_ps_.bind_texture("raw_rtr_tx", &raw_rtr_tx_, nearest_clamp);
    temporal_ps_.bind_texture("raw_weight_tx", &raw_weight_tx_, nearest_clamp);
    temporal_ps_.bind_texture("history_rtr_tx", &hist_read_ptr_, linear_clamp);
    temporal_ps_.bind_texture("history_depth_tx", &depth_prev_ptr_, nearest_clamp);
    temporal_ps_.bind_texture("history_moments_tx", &mom_read_ptr_, linear_clamp);
    temporal_ps_.bind_texture("vector_tx", &inst_.render_buffers.vector_tx, nearest_clamp);
    temporal_ps_.bind_image("accum_rtr_img", &hist_write_ptr_);
    temporal_ps_.bind_image("out_lin_depth_img", &depth_curr_ptr_);
    temporal_ps_.bind_image("out_moments_img", &mom_write_ptr_);
    temporal_ps_.bind_image("init_svgf_img", &atrous_init_ptr_);
    temporal_ps_.bind_image("init_var_img", &atrous_var_init_ptr_);
    temporal_ps_.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
    temporal_ps_.dispatch(&full_dispatch_);
  }

  const int num_passes = math::max(svgf_iterations_, 1);
  for (int k = 0; k < num_passes; k++) {
    spatial_ps_[k].init();
    spatial_ps_[k].shader_set(inst_.shaders.static_shader_get(RTR_SPATIAL));
    spatial_ps_[k].bind_ubo("rtr", &data_iter_[k]);
    spatial_ps_[k].bind_texture("lin_depth_tx", &depth_curr_ptr_, nearest_clamp);
    spatial_ps_[k].bind_texture("accum_rtr_tx", &atrous_src_ptr_[k], nearest_clamp);
    spatial_ps_[k].bind_texture("raw_weight_tx", &raw_weight_tx_, nearest_clamp);
    spatial_ps_[k].bind_texture("src_var_tx", &atrous_var_src_ptr_[k], nearest_clamp);
    spatial_ps_[k].bind_image("out_rtr_img", &atrous_dst_ptr_[k]);
    spatial_ps_[k].bind_image("out_var_img", &atrous_var_dst_ptr_[k]);
    spatial_ps_[k].barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
    spatial_ps_[k].dispatch(&full_dispatch_);
    spatial_ps_[k].barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  }
}

void RayTracedReflections::render(View &view, int2 extent, gpu::Texture *prev_radiance_tx)
{
  if (!enabled_) {
    return;
  }

  const int res_scale = math::max(data_.extra.x, 1);
  const int2 trace_ext = math::max(int2(1, 1), math::divide_ceil(extent, int2(res_scale)));

  constexpr eGPUTextureUsage rw_usage = GPU_TEXTURE_USAGE_SHADER_READ |
                                        GPU_TEXTURE_USAGE_SHADER_WRITE;

  if (use_temporal_) {
    const bool r0 = history_tx_[0].ensure_2d(
        gpu::TextureFormat::SFLOAT_16_16_16_16, extent, rw_usage);
    const bool r1 = history_tx_[1].ensure_2d(
        gpu::TextureFormat::SFLOAT_16_16_16_16, extent, rw_usage);
    const bool m0 = moments_tx_[0].ensure_2d(
        gpu::TextureFormat::SFLOAT_16_16_16_16, extent, rw_usage);
    const bool m1 = moments_tx_[1].ensure_2d(
        gpu::TextureFormat::SFLOAT_16_16_16_16, extent, rw_usage);
    if (r0 || r1 || m0 || m1 || history_extent_ != extent) {
      history_tx_[0].clear(float4(0.0f, 0.0f, 0.0f, -1.0f));
      history_tx_[1].clear(float4(0.0f, 0.0f, 0.0f, -1.0f));
      moments_tx_[0].clear(float4(0.0f));
      moments_tx_[1].clear(float4(0.0f));
      valid_history_ = false;
      progressive_count_ = 0;
      history_extent_ = extent;
    }
  }

  if (use_restir_) {
    const bool rp0 = restir_pos_hist_[0].ensure_2d(
        gpu::TextureFormat::SFLOAT_32_32_32_32, trace_ext, rw_usage);
    const bool rp1 = restir_pos_hist_[1].ensure_2d(
        gpu::TextureFormat::SFLOAT_32_32_32_32, trace_ext, rw_usage);
    const bool rr0 = restir_rad_hist_[0].ensure_2d(
        gpu::TextureFormat::SFLOAT_16_16_16_16, trace_ext, rw_usage);
    const bool rr1 = restir_rad_hist_[1].ensure_2d(
        gpu::TextureFormat::SFLOAT_16_16_16_16, trace_ext, rw_usage);
    const bool rm0 = restir_meta_hist_[0].ensure_2d(
        gpu::TextureFormat::SFLOAT_32_32_32_32, trace_ext, rw_usage);
    const bool rm1 = restir_meta_hist_[1].ensure_2d(
        gpu::TextureFormat::SFLOAT_32_32_32_32, trace_ext, rw_usage);
    if (rp0 || rp1 || rr0 || rr1 || rm0 || rm1 || restir_extent_ != trace_ext) {
      restir_pos_hist_[0].clear(float4(0.0f));
      restir_pos_hist_[1].clear(float4(0.0f));
      restir_rad_hist_[0].clear(float4(0.0f));
      restir_rad_hist_[1].clear(float4(0.0f));
      restir_meta_hist_[0].clear(float4(0.0f));
      restir_meta_hist_[1].clear(float4(0.0f));
      restir_valid_history_ = false;
      restir_extent_ = trace_ext;
    }
  }

  /* Compare unjittered camera persmat so TAA sub-pixel jitter does not reset Progressive count. */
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
      progressive_count_ = 0;
      scene_dynamic = true;
    }
  }
  last_emissive_hash_ = cur_em_hash;
  last_scene_geom_hash_ = cur_geom_hash;
  last_lights_hash_ = cur_light_hash;
  has_scene_hashes_ = true;

  const bool is_static_cam = use_temporal_ && valid_history_ && !scene_dynamic &&
                             !inst_.depth_of_field.enabled() &&
                             rtr_matrices_close(history_unjittered_persmat_,
                                                curr_unjittered_persmat);
  if (!is_static_cam) {
    progressive_count_ = 0;
  }

  const bool allow_screen_rt = (mode_ == RTR_MODE_MIXED);
  rtao_ptr_ = (allow_screen_rt && inst_.rtao.enabled()) ? *inst_.rtao.resolved_tx() :
                                                          *inst_.rtao.dummy_white_tx();
  rtgi_ptr_ = (allow_screen_rt && inst_.rtgi.enabled()) ? *inst_.rtgi.resolved_tx() :
                                                          *inst_.rtgi.dummy_zero_tx();
  rtdi_diff_ptr_ = (allow_screen_rt && inst_.rtdi.enabled()) ? *inst_.rtdi.resolved_diff_tx() :
                                                               *inst_.rtdi.dummy_zero_tx();
  data_.rtdi_config.x = inst_.rtdi.emissive_lights_enabled() ?
                            int(inst_.rt_scene.emissive_tri_count()) :
                            0;

  hist_read_ptr_ = use_temporal_ ? static_cast<gpu::Texture *>(history_tx_[hist_idx_]) :
                                   static_cast<gpu::Texture *>(dummy_res_f16_tx_);
  hist_write_ptr_ = use_temporal_ ? static_cast<gpu::Texture *>(history_tx_[hist_idx_ ^ 1]) :
                                    static_cast<gpu::Texture *>(dummy_res_f16_tx_);
  mom_read_ptr_ = use_temporal_ ? static_cast<gpu::Texture *>(moments_tx_[hist_idx_]) :
                                  static_cast<gpu::Texture *>(dummy_res_f16_tx_);
  mom_write_ptr_ = use_temporal_ ? static_cast<gpu::Texture *>(moments_tx_[hist_idx_ ^ 1]) :
                                   static_cast<gpu::Texture *>(dummy_res_f16_tx_);
  depth_prev_ptr_ = inst_.rt_scene.prev_linear_depth_tx();
  depth_curr_ptr_ = inst_.rt_scene.curr_linear_depth_tx();
  const bool has_feedback = (prev_radiance_tx != nullptr) &&
                            (GPU_texture_width(prev_radiance_tx) == extent.x) &&
                            (GPU_texture_height(prev_radiance_tx) == extent.y);
  feedback_ptr_ = has_feedback ? prev_radiance_tx : dummy_zero_tx_;

  if (use_temporal_ && valid_history_ && inst_.rt_scene.depth_history_valid()) {
    data_.config.w |= RTR_FLAG_VALID_HISTORY;
  }
  else {
    data_.config.w &= ~RTR_FLAG_VALID_HISTORY;
  }
  if (use_restir_ && restir_valid_history_) {
    data_.config.w |= RTR_FLAG_RESTIR_VALID_HIST;
  }
  else {
    data_.config.w &= ~RTR_FLAG_RESTIR_VALID_HIST;
  }
  if (is_static_cam) {
    data_.config.w |= RTR_FLAG_STATIC_CAMERA;
  }
  else {
    data_.config.w &= ~RTR_FLAG_STATIC_CAMERA;
  }
  if (scene_dynamic) {
    data_.config.w |= RTR_FLAG_SCENE_DYNAMIC;
  }
  else {
    data_.config.w &= ~RTR_FLAG_SCENE_DYNAMIC;
  }
  if (has_feedback) {
    data_.config.w |= RTR_FLAG_VALID_FEEDBACK;
  }
  else {
    data_.config.w &= ~RTR_FLAG_VALID_FEEDBACK;
  }
  if (!bypass_denoise_ && inst_.rt_scene.claim_linear_depth_write()) {
    data_.config.w |= RTR_FLAG_WRITE_LIN_DEPTH;
  }
  else {
    data_.config.w &= ~RTR_FLAG_WRITE_LIN_DEPTH;
  }
  data_.config.z = int(frame_counter_++);
  data_.extra.z = progressive_count_;
  data_.extra.w = 0;
  /* Use unjittered persmat so TAA sub-pixel jitter does not blur reflection history. */
  data_.history_persmat = history_unjittered_persmat_;
  data_.screen = int4(trace_ext.x, trace_ext.y, extent.x, extent.y);
  data_.push_update();

  trace_dispatch_ = int3(math::divide_ceil(trace_ext, int2(8)), 1);
  full_dispatch_ = int3(math::divide_ceil(extent, int2(8)), 1);

  raw_rtr_tx_.acquire_2d(trace_ext, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);
  raw_weight_tx_.acquire_2d(trace_ext, gpu::TextureFormat::SFLOAT_16_16, rw_usage);
  if (use_restir_) {
    restir_pos_tmp_.acquire_2d(trace_ext, gpu::TextureFormat::SFLOAT_32_32_32_32, rw_usage);
    restir_rad_tmp_.acquire_2d(trace_ext, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);
    restir_meta_tmp_.acquire_2d(trace_ext, gpu::TextureFormat::SFLOAT_32_32_32_32, rw_usage);
    res_pos_prev_ptr_ = restir_pos_hist_[restir_hist_idx_];
    res_rad_prev_ptr_ = restir_rad_hist_[restir_hist_idx_];
    res_meta_prev_ptr_ = restir_meta_hist_[restir_hist_idx_];
    res_pos_out_ptr_ = restir_pos_hist_[restir_hist_idx_ ^ 1];
    res_rad_out_ptr_ = restir_rad_hist_[restir_hist_idx_ ^ 1];
    res_meta_out_ptr_ = restir_meta_hist_[restir_hist_idx_ ^ 1];
    res_pos_tmp_ptr_ = restir_pos_tmp_;
    res_rad_tmp_ptr_ = restir_rad_tmp_;
    res_meta_tmp_ptr_ = restir_meta_tmp_;
  }
  else {
    res_pos_prev_ptr_ = dummy_res_f32_tx_;
    res_rad_prev_ptr_ = dummy_res_f16_tx_;
    res_meta_prev_ptr_ = dummy_res_f32_tx_;
    res_pos_out_ptr_ = dummy_res_f32_tx_;
    res_rad_out_ptr_ = dummy_res_f16_tx_;
    res_meta_out_ptr_ = dummy_res_f32_tx_;
    res_pos_tmp_ptr_ = dummy_res_f32_tx_;
    res_rad_tmp_ptr_ = dummy_res_f16_tx_;
    res_meta_tmp_ptr_ = dummy_res_f32_tx_;
  }
  int eff_svgf_iters = svgf_iterations_;
  const uint64_t total_taa = inst_.sampling.sample_count();
  if (!bypass_denoise_ && inst_.is_image_render && !inst_.is_viewport_image_render &&
      is_static_cam && use_temporal_ && svgf_iterations_ > 0)
  {
    const int rtr_res_scale = math::max(data_.extra.x, 1);
    if (total_taa >= 4 && !inst_.sampling.finished() && progressive_count_ >= 1) {
      eff_svgf_iters = 1;
    }
    else if (progressive_count_ >= 48 && rtr_res_scale == 1) {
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
  if (!bypass_denoise_) {
    atrous_tmp_tx_.acquire_2d(extent, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);
    atrous_var_tx_[0].acquire_2d(extent, gpu::TextureFormat::SFLOAT_16, rw_usage);
    if (num_passes > 1) {
      atrous_var_tx_[1].acquire_2d(extent, gpu::TextureFormat::SFLOAT_16, rw_usage);
    }
  }
  resolved_rtr_tx_.acquire_2d(extent, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);

  if (bypass_denoise_) {
    atrous_src_ptr_[0] = raw_rtr_tx_;
    atrous_dst_ptr_[0] = resolved_rtr_tx_;
    atrous_var_src_ptr_[0] = dummy_res_f16_tx_;
    atrous_var_dst_ptr_[0] = dummy_res_f16_tx_;
    static_cast<RTRData &>(data_iter_[0]) = static_cast<const RTRData &>(data_);
    data_iter_[0].extra.w = 0;
    data_iter_[0].config.w |= RTR_FLAG_FINAL_PASS;
    data_iter_[0].push_update();
  }
  else {
    const bool start_in_resolved = (eff_svgf_iters > 0 && (eff_svgf_iters % 2 == 0));
    gpu::Texture *t_tmp = atrous_tmp_tx_;
    gpu::Texture *t_res = resolved_rtr_tx_;
    atrous_init_ptr_ = start_in_resolved ? t_res : t_tmp;
    atrous_var_init_ptr_ = atrous_var_tx_[0];

    gpu::Texture *cur_src = atrous_init_ptr_;
    gpu::Texture *cur_dst = start_in_resolved ? t_tmp : t_res;
    for (int k = 0; k < num_passes; k++) {
      atrous_src_ptr_[k] = cur_src;
      atrous_dst_ptr_[k] = cur_dst;
      atrous_var_src_ptr_[k] = (num_passes > 1) ? atrous_var_tx_[k & 1] : atrous_var_tx_[0];
      atrous_var_dst_ptr_[k] = (num_passes > 1) ? atrous_var_tx_[(k & 1) ^ 1] :
                                                  static_cast<gpu::Texture *>(dummy_res_f16_tx_);
      static_cast<RTRData &>(data_iter_[k]) = static_cast<const RTRData &>(data_);
      data_iter_[k].extra.w = (eff_svgf_iters > 0) ? (1 << k) : 0;
      if (k + 1 == num_passes) {
        data_iter_[k].config.w |= RTR_FLAG_FINAL_PASS;
      }
      else {
        data_iter_[k].config.w &= ~RTR_FLAG_FINAL_PASS;
      }
      data_iter_[k].push_update();
      std::swap(cur_src, cur_dst);
    }
  }

  GPU_debug_group_begin("EEVEE Ray-Traced Reflections (SVGF)");
  inst_.tdr_submit_banded(trace_ps_, view, trace_dispatch_, band_y_, trace_ext);
  if (use_restir_) {
    inst_.tdr_submit_banded(restir_spatial_ps_, view, trace_dispatch_, band_y_, trace_ext);
    restir_pos_tmp_.release();
    restir_rad_tmp_.release();
    restir_meta_tmp_.release();
    restir_hist_idx_ ^= 1;
    restir_valid_history_ = true;
  }
  if (!bypass_denoise_) {
    inst_.manager->submit(temporal_ps_, view);
  }
  for (int k = 0; k < num_passes; k++) {
    inst_.manager->submit(spatial_ps_[k], view);
  }

  if (atrous_tmp_tx_.is_valid()) {
    atrous_tmp_tx_.release();
  }
  if (atrous_var_tx_[0].is_valid()) {
    atrous_var_tx_[0].release();
  }
  if (atrous_var_tx_[1].is_valid()) {
    atrous_var_tx_[1].release();
  }

  keep_hit_dist_ = inst_.dlss_rr.uses_hit_dist();
  if (!keep_hit_dist_) {
    raw_rtr_tx_.release();
  }
  raw_weight_tx_.release();

  if (use_temporal_) {
    hist_idx_ ^= 1;
    valid_history_ = true;
    progressive_count_ = math::min(progressive_count_ + 1, 4096);
  }
  history_persmat_ = curr_persmat;
  history_unjittered_persmat_ = curr_unjittered_persmat;
  GPU_debug_group_end();
}

void RayTracedReflections::release_frame()
{
  if (resolved_rtr_tx_.is_valid()) {
    resolved_rtr_tx_.release();
  }
}

void RayTracedReflections::release_hit_dist()
{
  if (raw_rtr_tx_.is_valid()) {
    raw_rtr_tx_.release();
  }
  keep_hit_dist_ = false;
}

void RayTracedReflections::free_history()
{
  valid_history_ = false;
  restir_valid_history_ = false;
  has_scene_hashes_ = false;
  progressive_count_ = 0;
  history_tx_[0].free();
  history_tx_[1].free();
  moments_tx_[0].free();
  moments_tx_[1].free();
  restir_pos_hist_[0].free();
  restir_pos_hist_[1].free();
  restir_rad_hist_[0].free();
  restir_rad_hist_[1].free();
  restir_meta_hist_[0].free();
  restir_meta_hist_[1].free();
  history_extent_ = int2(0);
  restir_extent_ = int2(0);
}

void RayTracedReflections::swap_anim_history(AnimHistory &h)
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
    swap_tex(history_tx_[i], h.history_tx[i]);
    swap_tex(moments_tx_[i], h.moments_tx[i]);
    swap_tex(restir_pos_hist_[i], h.restir_pos_hist[i]);
    swap_tex(restir_rad_hist_[i], h.restir_rad_hist[i]);
    swap_tex(restir_meta_hist_[i], h.restir_meta_hist[i]);
  }
}

void RayTracedReflections::reset_for_camera_cut()
{
  valid_history_ = false;
  restir_valid_history_ = false;
  has_scene_hashes_ = false;
  progressive_count_ = 0;
}

}  // namespace blender::eevee
