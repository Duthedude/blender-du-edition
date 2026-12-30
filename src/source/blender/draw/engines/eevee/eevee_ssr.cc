/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <cmath>
#include <cstring>
#include <utility>

#include "BKE_idprop.hh"
#include "DEG_depsgraph_query.hh"
#include "DNA_scene_types.h"
#include "GPU_debug.hh"
#include "GPU_state.hh"
#include "GPU_texture.hh"

#include "DRW_post_process.hh"
#include "eevee_instance.hh"
#include "eevee_ssr.hh"

namespace blender::eevee {

namespace {

static const IDProperty *ssr_get_pp_group(const Instance &inst)
{
  return DRW_post_process_get_effective_group(inst.scene, inst.is_image_render || inst.is_playback);
}

static bool ssr_pp_bool(const IDProperty *pp, const char *name, bool fallback)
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

static int ssr_pp_int(const IDProperty *pp, const char *name, int fallback)
{
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, name);
  return (p && p->type == IDP_INT) ? IDP_int_get(p) : fallback;
}

static float ssr_pp_float(const IDProperty *pp, const char *name, float fallback)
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

static int ssr_pp_mode(const IDProperty *pp)
{
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, "ssr_mode");
  if (!p) {
    return SSR_MODE_RESTIR;
  }
  if (p->type == IDP_INT) {
    return math::clamp(IDP_int_get(p), 0, 2);
  }
  if (p->type == IDP_STRING) {
    const char *s = IDP_string_get(p);
    if (s != nullptr) {
      if (STREQ(s, "FROSTBITE")) {
        return SSR_MODE_FROSTBITE;
      }
      if (STREQ(s, "PERFORMANCE")) {
        return SSR_MODE_PERFORMANCE;
      }
    }
  }
  return SSR_MODE_RESTIR;
}

/* 0 = OFF, 1 = REFLECTIONS, 2 = MASK, 3 = HIT_DISTANCE, 4 = RAW */
static int ssr_pp_debug(const IDProperty *pp)
{
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, "ssr_debug");
  if (!p) {
    return 0;
  }
  if (p->type == IDP_INT) {
    return math::clamp(IDP_int_get(p), 0, 4);
  }
  if (p->type == IDP_STRING) {
    const char *s = IDP_string_get(p);
    if (s != nullptr) {
      if (STREQ(s, "REFLECTIONS")) {
        return 1;
      }
      if (STREQ(s, "MASK")) {
        return 2;
      }
      if (STREQ(s, "HIT_DISTANCE")) {
        return 3;
      }
      if (STREQ(s, "RAW")) {
        return 4;
      }
    }
  }
  return 0;
}

static bool ssr_matrices_close(const float4x4 &a, const float4x4 &b)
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

static uint64_t ssr_hash_mix(uint64_t h, uint32_t v)
{
  h ^= uint64_t(v) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
  return h;
}

static uint64_t ssr_hash_float(uint64_t h, float f)
{
  uint32_t bits = 0;
  std::memcpy(&bits, &f, sizeof(uint32_t));
  return ssr_hash_mix(h, bits);
}

}  // namespace

void ScreenSpaceReflections::ensure_dummy_textures()
{
  float4 zero(0.0f);
  dummy_zero_tx_.ensure_2d(
      gpu::TextureFormat::SFLOAT_16_16_16_16, int2(1, 1), GPU_TEXTURE_USAGE_SHADER_READ, zero);
  dummy_bent_tx_.ensure_2d(
      gpu::TextureFormat::SFLOAT_16_16, int2(1, 1), GPU_TEXTURE_USAGE_SHADER_READ, zero);
  if (dummy_u32_arr_tx_.ensure_2d_array(
          gpu::TextureFormat::UINT_32, int2(1, 1), 1, GPU_TEXTURE_USAGE_SHADER_READ))
  {
    dummy_u32_arr_tx_.clear(uint4(0u));
  }
  dummy_res_f32_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_32_32_32_32,
                              int2(1, 1),
                              GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE,
                              zero);
  dummy_res_f16_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16_16_16,
                              int2(1, 1),
                              GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE,
                              zero);
  dummy_rg16f_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16,
                            int2(1, 1),
                            GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE,
                            zero);
  dummy_r16f_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16,
                           int2(1, 1),
                           GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE,
                           zero);
}

void ScreenSpaceReflections::free_temporal_history()
{
  valid_history_ = false;
  progressive_count_ = 0;
  history_tx_[0].free();
  history_tx_[1].free();
  moments_tx_[0].free();
  moments_tx_[1].free();
}

void ScreenSpaceReflections::free_restir_history()
{
  restir_valid_history_ = false;
  restir_pos_hist_[0].free();
  restir_pos_hist_[1].free();
  restir_rad_hist_[0].free();
  restir_rad_hist_[1].free();
  restir_meta_hist_[0].free();
  restir_meta_hist_[1].free();
  restir_extent_ = int2(0);
}

void ScreenSpaceReflections::free_history()
{
  free_temporal_history();
  has_scene_color_ = false;
  min_hiz_tx_.free();
  prev_scene_color_tx_.free();
  lin_depth_tx_[0].free();
  lin_depth_tx_[1].free();
  free_restir_history();
  history_extent_ = int2(0);
  min_hiz_mip0_extent_ = int2(0);
  scene_color_extent_ = int2(0);
}

void ScreenSpaceReflections::init()
{
  enabled_ = false;

  /* Hardware Ray Traced Reflections take precedence (RTR > SSR > legacy EEVEE_SSRT GGX). */
  if (inst_.is_light_bake || inst_.camera.is_panoramic() || inst_.rtr.enabled()) {
    free_history();
    return;
  }

  const IDProperty *pp = ssr_get_pp_group(inst_);
  if (pp == nullptr) {
    free_history();
    return;
  }

  const bool active = ssr_pp_bool(pp, "use_ssr", false);
  const float intensity = ssr_pp_float(pp, "ssr_intensity", 1.0f);
  enabled_ = active && (intensity > 1e-4f);
  if (!enabled_) {
    free_history();
  }
}

void ScreenSpaceReflections::sync()
{
  if (!enabled_ || inst_.rtr.enabled()) {
    enabled_ = false;
    data_.params0.y = 0.0f;
    return;
  }

  const IDProperty *pp = ssr_get_pp_group(inst_);
  if (pp == nullptr) {
    enabled_ = false;
    data_.params0.y = 0.0f;
    return;
  }

  ensure_dummy_textures();

  const int mode = ssr_pp_mode(pp);
  const int debug_mode = ssr_pp_debug(pp);
  const bool raw_debug = (debug_mode == 4);
  const float intensity = math::clamp(ssr_pp_float(pp, "ssr_intensity", 1.0f), 0.0f, 4.0f);
  const float max_rough = math::clamp(ssr_pp_float(pp, "ssr_max_roughness", 0.65f), 0.05f, 1.0f);
  const float max_dist = math::clamp(ssr_pp_float(pp, "ssr_max_distance", 100.0f), 0.5f, 2000.0f);
  const float thickness = math::clamp(ssr_pp_float(pp, "ssr_thickness", 0.25f), 0.01f, 20.0f);
  const int sample_count = (mode == SSR_MODE_PERFORMANCE) ?
                               1 :
                               math::clamp(ssr_pp_int(pp, "ssr_sample_count", 1), 1, 8);
  const int max_steps = math::clamp(ssr_pp_int(pp, "ssr_max_steps", 64), 16, 128);
  const bool multi_bounce = ssr_pp_bool(pp, "ssr_multi_bounce", true);
  const bool reflect_sky = ssr_pp_bool(pp, "ssr_reflect_sky", true);
  const bool full_res = raw_debug ? true : ssr_pp_bool(pp, "ssr_full_resolution", true);
  const bool denoise = raw_debug ? false : ssr_pp_bool(pp, "ssr_denoise", true);
  const float denoiser_rad = math::clamp(
      ssr_pp_float(pp, "ssr_denoiser_radius", 0.6f), 0.0f, 2.0f);
  const int svgf_iters = math::clamp(ssr_pp_int(pp, "ssr_svgf_iterations", 4), 1, SVGF_MAX_ITERS);
  const bool temporal = raw_debug ? false : ssr_pp_bool(pp, "ssr_temporal_accumulation", true);
  const bool progressive = (!raw_debug && temporal) ? ssr_pp_bool(pp, "ssr_progressive", false) :
                                                      false;
  const int max_accum = math::clamp(ssr_pp_int(pp, "ssr_max_accum_samples", 64), 8, 512);
  const float edge_fade = math::clamp(ssr_pp_float(pp, "ssr_edge_fade", 0.08f), 0.01f, 0.45f);
  const float clamp_val = math::clamp(ssr_pp_float(pp, "ssr_clamp_value", 25.0f), 0.5f, 500.0f);
  const float amb_dimmer = math::clamp(
      ssr_pp_float(pp, "ssr_ambient_probe_dimmer", 1.0f), 0.0f, 2.0f);
  const float normal_bias = math::clamp(ssr_pp_float(pp, "ssr_normal_bias", 0.005f), 1e-4f, 0.2f);

  uint64_t ph = 0x55a1f00dull;
  ph = ssr_hash_mix(ph, uint32_t(mode));
  ph = ssr_hash_mix(ph, uint32_t(sample_count));
  ph = ssr_hash_mix(ph, uint32_t(max_steps));
  ph = ssr_hash_mix(ph, uint32_t(full_res));
  ph = ssr_hash_mix(ph, uint32_t(multi_bounce));
  ph = ssr_hash_mix(ph, uint32_t(reflect_sky));
  ph = ssr_hash_mix(ph, uint32_t(progressive));
  ph = ssr_hash_mix(ph, uint32_t(debug_mode));
  ph = ssr_hash_float(ph, max_rough);
  ph = ssr_hash_float(ph, max_dist);
  ph = ssr_hash_float(ph, thickness);
  ph = ssr_hash_float(ph, edge_fade);
  ph = ssr_hash_float(ph, clamp_val);
  ph = ssr_hash_float(ph, amb_dimmer);
  ph = ssr_hash_float(ph, normal_bias);
  if (ph != prev_params_hash_) {
    valid_history_ = false;
    restir_valid_history_ = false;
    progressive_count_ = 0;
    prev_params_hash_ = ph;
  }

  mode_ = mode;
  debug_mode_ = debug_mode;
  need_scene_color_ = multi_bounce || reflect_sky;
  use_temporal_ = temporal;
  /* Continuous Frostbite/HDRP BRDF hit-point reuse needs no cross-frame reservoir history. */
  use_restir_hist_ = false;
  const bool use_resolve = (mode_ != SSR_MODE_PERFORMANCE) && !raw_debug;
  free_restir_history();
  if (!use_temporal_) {
    free_temporal_history();
  }
  if (!need_scene_color_) {
    has_scene_color_ = false;
    prev_scene_color_tx_.free();
    scene_color_extent_ = int2(0);
  }

  svgf_iterations_ = (denoise && denoiser_rad > 1e-3f) ? svgf_iters : 0;
  const int res_scale = full_res ? 1 : 2;

  int flags = 0;
  if (denoise && denoiser_rad > 1e-3f) {
    flags |= SSR_FLAG_DENOISE;
  }
  if (temporal) {
    flags |= SSR_FLAG_TEMPORAL;
  }
  if (progressive) {
    flags |= SSR_FLAG_PROGRESSIVE;
  }
  if (multi_bounce) {
    flags |= SSR_FLAG_MULTI_BOUNCE;
  }
  if (reflect_sky) {
    flags |= SSR_FLAG_REFLECT_SKY;
  }
  if (raw_debug) {
    flags |= SSR_FLAG_RAW_DEBUG;
  }
  if (debug_mode == 2) {
    flags |= SSR_FLAG_DEBUG_HIT_MASK;
  }
  if (debug_mode == 3) {
    flags |= SSR_FLAG_DEBUG_HIT_DIST;
  }

  const bool has_bent_ao = inst_.rtao.enabled() || inst_.ssao.enabled();
  const float spec_probe_bend = has_bent_ao ?
                                    inst_.uniform_data.data.clamp.bent_specular_amount :
                                    0.0f;
  data_.params0 = float4(intensity, max_rough, max_dist, thickness);
  data_.params1 = float4(denoiser_rad, normal_bias, edge_fade, clamp_val);
  data_.params2 = float4(amb_dimmer, 0.92f, spec_probe_bend, 0.0f);
  data_.config = int4(mode_, sample_count, max_steps, flags);
  data_.extra = int4(res_scale, int(frame_counter_), max_accum, 0);

  direct_rad_ptr_ = dummy_u32_arr_tx_;
  ind_rad_ptr_[0] = dummy_zero_tx_;
  ind_rad_ptr_[1] = dummy_zero_tx_;
  ind_rad_ptr_[2] = dummy_zero_tx_;
  emission_ptr_ = dummy_zero_tx_;
  prev_scene_color_bind_ptr_ = dummy_zero_tx_;
  hist_read_ptr_ = use_temporal_ ? static_cast<gpu::Texture *>(history_tx_[hist_idx_]) :
                                   static_cast<gpu::Texture *>(dummy_res_f16_tx_);
  hist_write_ptr_ = use_temporal_ ? static_cast<gpu::Texture *>(history_tx_[hist_idx_ ^ 1]) :
                                    static_cast<gpu::Texture *>(dummy_res_f16_tx_);
  mom_read_ptr_ = use_temporal_ ? static_cast<gpu::Texture *>(moments_tx_[hist_idx_]) :
                                  static_cast<gpu::Texture *>(dummy_res_f16_tx_);
  mom_write_ptr_ = use_temporal_ ? static_cast<gpu::Texture *>(moments_tx_[hist_idx_ ^ 1]) :
                                   static_cast<gpu::Texture *>(dummy_res_f16_tx_);
  depth_prev_ptr_ = lin_depth_tx_[hist_idx_];
  depth_curr_ptr_ = lin_depth_tx_[hist_idx_ ^ 1];
  post_reuse_src_ptr_ = use_resolve ? static_cast<gpu::Texture *>(post_reuse_ssr_tx_) :
                                      static_cast<gpu::Texture *>(raw_ssr_tx_);
  res_pos_prev_ptr_ = dummy_res_f32_tx_;
  res_rad_prev_ptr_ = dummy_res_f16_tx_;
  res_meta_prev_ptr_ = dummy_res_f32_tx_;
  res_pos_tmp_ptr_ = dummy_res_f32_tx_;
  res_rad_tmp_ptr_ = dummy_res_f16_tx_;
  res_meta_tmp_ptr_ = dummy_res_f32_tx_;
  res_pos_out_ptr_ = dummy_res_f32_tx_;
  res_rad_out_ptr_ = dummy_res_f16_tx_;
  res_meta_out_ptr_ = dummy_res_f32_tx_;
  guide_ns_in_ptr_ = dummy_rg16f_tx_;
  guide_ns_out_ptr_ = dummy_rg16f_tx_;
  atrous_var_init_ptr_ = dummy_r16f_tx_;
  for (int k = 0; k < SVGF_MAX_ITERS; k++) {
    atrous_var_src_ptr_[k] = dummy_r16f_tx_;
    atrous_var_dst_ptr_[k] = dummy_r16f_tx_;
  }
  for (int m = 0; m < SSR_MIN_HIZ_MIPS; m++) {
    min_hiz_mip_ref_[m] = dummy_res_f32_tx_;
    min_hiz_src_ptr_[m] = dummy_zero_tx_;
  }
  for (int m = 0; m < SSR_SCENE_COLOR_MIPS; m++) {
    scene_color_mip_ref_[m] = dummy_res_f16_tx_;
    scene_color_src_ptr_[m] = dummy_zero_tx_;
  }

  const GPUSamplerState nearest_clamp = GPUSamplerState::default_sampler();
  const GPUSamplerState linear_clamp = {GPU_SAMPLER_FILTERING_LINEAR,
                                        GPU_SAMPLER_EXTEND_MODE_EXTEND,
                                        GPU_SAMPLER_EXTEND_MODE_EXTEND};
  const GPUSamplerState trilinear_clamp = {GPU_SAMPLER_FILTERING_LINEAR |
                                               GPU_SAMPLER_FILTERING_MIPMAP,
                                           GPU_SAMPLER_EXTEND_MODE_EXTEND,
                                           GPU_SAMPLER_EXTEND_MODE_EXTEND};

  for (int m = 0; m < SSR_MIN_HIZ_MIPS; m++) {
    min_hiz_ps_[m].init();
    min_hiz_ps_[m].shader_set(inst_.shaders.static_shader_get(SSR_MIN_HIZ));
    min_hiz_ps_[m].push_constant("mip_info", &min_hiz_mip_info_[m]);
    min_hiz_ps_[m].bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest_clamp);
    min_hiz_ps_[m].bind_texture("src_hiz_tx", &min_hiz_src_ptr_[m], nearest_clamp);
    min_hiz_ps_[m].bind_image("dst_hiz_img", &min_hiz_mip_ref_[m]);
    min_hiz_ps_[m].barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
    min_hiz_ps_[m].dispatch(&min_hiz_dispatch_[m]);
  }

  for (int m = 0; m < SSR_SCENE_COLOR_MIPS; m++) {
    scene_mip_ps_[m].init();
    scene_mip_ps_[m].shader_set(inst_.shaders.static_shader_get(SSR_SCENE_MIP));
    scene_mip_ps_[m].push_constant("mip_info", &scene_mip_info_[m]);
    scene_mip_ps_[m].bind_texture("src_color_tx", &scene_color_src_ptr_[m], nearest_clamp);
    scene_mip_ps_[m].bind_image("dst_color_img", &scene_color_mip_ref_[m]);
    scene_mip_ps_[m].barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
    scene_mip_ps_[m].dispatch(&scene_mip_dispatch_[m]);
  }

  trace_ps_.init();
  trace_ps_.shader_set(inst_.shaders.static_shader_get(SSR_TRACE));
  trace_ps_.bind_ubo("ssr", &data_);
  trace_ps_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest_clamp);
  trace_ps_.bind_texture(
      "prepass_normal_tx", &inst_.render_buffers.prepass_normal_tx, nearest_clamp);
  trace_ps_.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
  trace_ps_.bind_texture("min_hiz_tx", &min_hiz_tx_, nearest_clamp);
  trace_ps_.bind_texture("prev_scene_color_tx", &prev_scene_color_bind_ptr_, trilinear_clamp);
  trace_ps_.bind_texture("prev_lin_depth_tx", &depth_prev_ptr_, nearest_clamp);
  trace_ps_.bind_texture("direct_radiance_txs", &direct_rad_ptr_, nearest_clamp);
  trace_ps_.bind_texture("indirect_radiance_1_tx", &ind_rad_ptr_[0], nearest_clamp);
  trace_ps_.bind_texture("indirect_radiance_2_tx", &ind_rad_ptr_[1], nearest_clamp);
  trace_ps_.bind_texture("indirect_radiance_3_tx", &ind_rad_ptr_[2], nearest_clamp);
  trace_ps_.bind_texture("emission_tx", &emission_ptr_, nearest_clamp);
  trace_ps_.bind_texture("bent_normal_tx",
                         has_bent_ao ? (inst_.rtao.enabled() ? inst_.rtao.resolved_bent_tx() :
                                                               inst_.ssao.resolved_bent_tx()) :
                                       &dummy_bent_tx_,
                         nearest_clamp);
  trace_ps_.bind_resources(inst_.lights);
  trace_ps_.bind_resources(inst_.sphere_probes);
  trace_ps_.bind_resources(inst_.volume_probes);
  inst_.gbuffer.bind_resources(trace_ps_);
  trace_ps_.bind_image("raw_ssr_img", &raw_ssr_tx_);
  trace_ps_.bind_image("raw_weight_img", &raw_weight_tx_);
  trace_ps_.bind_image("tmp_res_pos_img", &res_pos_tmp_ptr_);
  trace_ps_.bind_image("tmp_res_rad_img", &res_rad_tmp_ptr_);
  trace_ps_.bind_image("tmp_res_meta_img", &res_meta_tmp_ptr_);
  trace_ps_.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  trace_ps_.dispatch(&trace_dispatch_);

  if (use_resolve) {
    resolve_ps_.init();
    resolve_ps_.shader_set(inst_.shaders.static_shader_get(SSR_RESOLVE));
    resolve_ps_.bind_ubo("ssr", &data_);
    resolve_ps_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest_clamp);
    resolve_ps_.bind_texture(
        "prepass_normal_tx", &inst_.render_buffers.prepass_normal_tx, nearest_clamp);
    resolve_ps_.bind_texture("raw_ssr_tx", &raw_ssr_tx_, nearest_clamp);
    resolve_ps_.bind_texture("raw_weight_tx", &raw_weight_tx_, nearest_clamp);
    resolve_ps_.bind_texture("prev_scene_color_tx", &prev_scene_color_bind_ptr_, trilinear_clamp);
    resolve_ps_.bind_texture("prev_lin_depth_tx", &depth_prev_ptr_, nearest_clamp);
    resolve_ps_.bind_texture("tmp_res_pos_tx", &res_pos_tmp_ptr_, nearest_clamp);
    resolve_ps_.bind_texture("tmp_res_rad_tx", &res_rad_tmp_ptr_, nearest_clamp);
    resolve_ps_.bind_texture("tmp_res_meta_tx", &res_meta_tmp_ptr_, nearest_clamp);
    inst_.gbuffer.bind_resources(resolve_ps_);
    resolve_ps_.bind_image("post_reuse_ssr_img", &post_reuse_ssr_tx_);
    resolve_ps_.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
    resolve_ps_.dispatch(&trace_dispatch_);
  }

  temporal_ps_.init();
  temporal_ps_.shader_set(inst_.shaders.static_shader_get(SSR_TEMPORAL));
  temporal_ps_.bind_ubo("ssr", &data_);
  temporal_ps_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest_clamp);
  temporal_ps_.bind_texture(
      "prepass_normal_tx", &inst_.render_buffers.prepass_normal_tx, nearest_clamp);
  inst_.gbuffer.bind_resources(temporal_ps_);
  temporal_ps_.bind_texture("src_ssr_tx", &post_reuse_src_ptr_, nearest_clamp);
  temporal_ps_.bind_texture("raw_weight_tx", &raw_weight_tx_, nearest_clamp);
  temporal_ps_.bind_texture("history_ssr_tx", &hist_read_ptr_, linear_clamp);
  temporal_ps_.bind_texture("history_depth_tx", &depth_prev_ptr_, nearest_clamp);
  temporal_ps_.bind_texture("history_moments_tx", &mom_read_ptr_, linear_clamp);
  temporal_ps_.bind_image("accum_ssr_img", &hist_write_ptr_);
  temporal_ps_.bind_image("out_lin_depth_img", &depth_curr_ptr_);
  temporal_ps_.bind_image("out_moments_img", &mom_write_ptr_);
  temporal_ps_.bind_image("init_svgf_img", &atrous_init_ptr_);
  temporal_ps_.bind_image("init_var_img", &atrous_var_init_ptr_);
  temporal_ps_.bind_image("out_guide_ns_img", &guide_ns_out_ptr_);
  temporal_ps_.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  temporal_ps_.dispatch(&full_dispatch_);

  const int num_passes = math::max(svgf_iterations_, 1);
  for (int k = 0; k < num_passes; k++) {
    spatial_ps_[k].init();
    spatial_ps_[k].shader_set(inst_.shaders.static_shader_get(SSR_SPATIAL));
    spatial_ps_[k].bind_ubo("ssr", &data_iter_[k]);
    spatial_ps_[k].bind_texture("lin_depth_tx", &depth_curr_ptr_, nearest_clamp);
    spatial_ps_[k].bind_texture("accum_ssr_tx", &atrous_src_ptr_[k], nearest_clamp);
    spatial_ps_[k].bind_texture("raw_weight_tx", &raw_weight_tx_, nearest_clamp);
    spatial_ps_[k].bind_texture("src_var_tx", &atrous_var_src_ptr_[k], nearest_clamp);
    spatial_ps_[k].bind_texture("guide_ns_tx", &guide_ns_in_ptr_, nearest_clamp);
    spatial_ps_[k].bind_image("out_ssr_img", &atrous_dst_ptr_[k]);
    spatial_ps_[k].bind_image("out_var_img", &atrous_var_dst_ptr_[k]);
    spatial_ps_[k].barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
    spatial_ps_[k].dispatch(&full_dispatch_);
    spatial_ps_[k].barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  }
}

void ScreenSpaceReflections::render(View &view,
                                    int2 extent,
                                    gpu::Texture *direct_radiance_txs,
                                    gpu::Texture *indirect_1_tx,
                                    gpu::Texture *indirect_2_tx,
                                    gpu::Texture *indirect_3_tx,
                                    gpu::Texture *emission_tx)
{
  if (!enabled_) {
    return;
  }

  const int res_scale = math::max(data_.extra.x, 1);
  const int2 trace_ext = math::max(int2(1, 1), math::divide_ceil(extent, int2(res_scale)));
  const bool raw_debug = (debug_mode_ == 4);
  const bool use_resolve = (mode_ != SSR_MODE_PERFORMANCE) && !raw_debug;

  constexpr eGPUTextureUsage rw_usage = GPU_TEXTURE_USAGE_SHADER_READ |
                                        GPU_TEXTURE_USAGE_SHADER_WRITE;

  /* Padded Min-Z HiZ pyramid: base mip 0 is ceil(extent / 64) * 32 so every mip stays even. */
  const int2 min_hiz_mip0 = math::max(int2(32, 32), math::ceil_to_multiple(extent, int2(64)) / 2);
  if (min_hiz_tx_.ensure_2d(
          gpu::TextureFormat::SFLOAT_32, min_hiz_mip0, rw_usage, nullptr, SSR_MIN_HIZ_MIPS) ||
      min_hiz_mip0_extent_ != min_hiz_mip0)
  {
    min_hiz_tx_.ensure_mip_views();
    GPU_texture_mipmap_mode(min_hiz_tx_, false, false);
    min_hiz_mip0_extent_ = min_hiz_mip0;
  }
  else {
    min_hiz_tx_.ensure_mip_views();
  }

  for (int m = 0; m < SSR_MIN_HIZ_MIPS; m++) {
    min_hiz_mip_ref_[m] = min_hiz_tx_.mip_view(m);
    min_hiz_src_ptr_[m] = (m == 0) ? static_cast<gpu::Texture *>(dummy_zero_tx_) :
                                     min_hiz_tx_.mip_view(m - 1);
    const int2 mip_sz = math::max(int2(1, 1), min_hiz_mip0 >> m);
    min_hiz_mip_info_[m] = int4(m, extent.x, extent.y, 0);
    min_hiz_dispatch_[m] = int3(math::divide_ceil(mip_sz, int2(SSR_GROUP_SIZE)), 1);
  }

  bool hist_reallocated = false;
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
      hist_reallocated = true;
    }
  }
  const bool d0 = lin_depth_tx_[0].ensure_2d(gpu::TextureFormat::SFLOAT_32_32, extent, rw_usage);
  const bool d1 = lin_depth_tx_[1].ensure_2d(gpu::TextureFormat::SFLOAT_32_32, extent, rw_usage);
  if (hist_reallocated || d0 || d1 || history_extent_ != extent) {
    lin_depth_tx_[0].clear(float4(1e6f, 0.0f, 0.0f, 0.0f));
    lin_depth_tx_[1].clear(float4(1e6f, 0.0f, 0.0f, 0.0f));
    valid_history_ = false;
    has_scene_color_ = false;
    progressive_count_ = 0;
    history_extent_ = extent;
  }

  if (use_restir_hist_) {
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

  const float4x4 curr_unjittered_persmat = inst_.camera.data_get().persmat;
  const float4x4 curr_persmat = view.persmat();
  const bool is_static_cam = valid_history_ &&
                             ssr_matrices_close(history_unjittered_persmat_,
                                                curr_unjittered_persmat);
  if (!is_static_cam) {
    progressive_count_ = 0;
  }

  direct_rad_ptr_ = direct_radiance_txs ? direct_radiance_txs :
                                          static_cast<gpu::Texture *>(dummy_u32_arr_tx_);
  const bool use_split = (indirect_1_tx != nullptr);
  ind_rad_ptr_[0] = indirect_1_tx ? indirect_1_tx : static_cast<gpu::Texture *>(dummy_zero_tx_);
  ind_rad_ptr_[1] = indirect_2_tx ? indirect_2_tx : static_cast<gpu::Texture *>(dummy_zero_tx_);
  ind_rad_ptr_[2] = indirect_3_tx ? indirect_3_tx : static_cast<gpu::Texture *>(dummy_zero_tx_);
  emission_ptr_ = emission_tx ? emission_tx : static_cast<gpu::Texture *>(dummy_zero_tx_);

  const bool valid_scene = has_scene_color_ && prev_scene_color_tx_.is_valid() &&
                           (scene_color_extent_ == extent);
  prev_scene_color_bind_ptr_ = valid_scene ? static_cast<gpu::Texture *>(prev_scene_color_tx_) :
                                             static_cast<gpu::Texture *>(dummy_zero_tx_);

  hist_read_ptr_ = use_temporal_ ? static_cast<gpu::Texture *>(history_tx_[hist_idx_]) :
                                   static_cast<gpu::Texture *>(dummy_res_f16_tx_);
  hist_write_ptr_ = use_temporal_ ? static_cast<gpu::Texture *>(history_tx_[hist_idx_ ^ 1]) :
                                    static_cast<gpu::Texture *>(dummy_res_f16_tx_);
  mom_read_ptr_ = use_temporal_ ? static_cast<gpu::Texture *>(moments_tx_[hist_idx_]) :
                                  static_cast<gpu::Texture *>(dummy_res_f16_tx_);
  mom_write_ptr_ = use_temporal_ ? static_cast<gpu::Texture *>(moments_tx_[hist_idx_ ^ 1]) :
                                   static_cast<gpu::Texture *>(dummy_res_f16_tx_);
  depth_prev_ptr_ = lin_depth_tx_[hist_idx_];
  depth_curr_ptr_ = lin_depth_tx_[hist_idx_ ^ 1];

  if (use_temporal_ && valid_history_) {
    data_.config.w |= SSR_FLAG_VALID_HISTORY;
  }
  else {
    data_.config.w &= ~SSR_FLAG_VALID_HISTORY;
  }
  if (use_restir_hist_ && restir_valid_history_) {
    data_.config.w |= SSR_FLAG_RESTIR_VALID_HIST;
  }
  else {
    data_.config.w &= ~SSR_FLAG_RESTIR_VALID_HIST;
  }
  if (is_static_cam) {
    data_.config.w |= SSR_FLAG_STATIC_CAMERA;
  }
  else {
    data_.config.w &= ~SSR_FLAG_STATIC_CAMERA;
  }
  if (valid_scene) {
    data_.config.w |= SSR_FLAG_VALID_SCENE_COLOR;
  }
  else {
    data_.config.w &= ~SSR_FLAG_VALID_SCENE_COLOR;
  }
  if (use_split) {
    data_.config.w |= SSR_FLAG_USE_SPLIT_RADIANCE;
  }
  else {
    data_.config.w &= ~SSR_FLAG_USE_SPLIT_RADIANCE;
  }

  data_.history_persmat = history_unjittered_persmat_;
  data_.prev_scene_persmat = prev_scene_persmat_;
  data_.prev_scene_viewmat = prev_scene_viewmat_;
  data_.screen = int4(trace_ext.x, trace_ext.y, extent.x, extent.y);
  data_.extra.y = int(frame_counter_++);
  data_.extra.w = 0;
  data_.hiz_info = int4(min_hiz_mip0.x, min_hiz_mip0.y, progressive_count_, 0);
  data_.push_update();

  trace_dispatch_ = int3(math::divide_ceil(trace_ext, int2(SSR_GROUP_SIZE)), 1);
  full_dispatch_ = int3(math::divide_ceil(extent, int2(SSR_GROUP_SIZE)), 1);

  raw_ssr_tx_.acquire_2d(trace_ext, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);
  raw_weight_tx_.acquire_2d(trace_ext, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);
  if (use_resolve) {
    post_reuse_ssr_tx_.acquire_2d(trace_ext, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);
    post_reuse_src_ptr_ = post_reuse_ssr_tx_;
    restir_pos_tmp_.acquire_2d(trace_ext, gpu::TextureFormat::SFLOAT_32_32_32_32, rw_usage);
    restir_rad_tmp_.acquire_2d(trace_ext, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);
    restir_meta_tmp_.acquire_2d(trace_ext, gpu::TextureFormat::SFLOAT_32_32_32_32, rw_usage);
    res_pos_prev_ptr_ = use_restir_hist_ ?
                            static_cast<gpu::Texture *>(restir_pos_hist_[restir_hist_idx_]) :
                            static_cast<gpu::Texture *>(dummy_res_f32_tx_);
    res_rad_prev_ptr_ = use_restir_hist_ ?
                            static_cast<gpu::Texture *>(restir_rad_hist_[restir_hist_idx_]) :
                            static_cast<gpu::Texture *>(dummy_res_f16_tx_);
    res_meta_prev_ptr_ = use_restir_hist_ ?
                             static_cast<gpu::Texture *>(restir_meta_hist_[restir_hist_idx_]) :
                             static_cast<gpu::Texture *>(dummy_res_f32_tx_);
    res_pos_out_ptr_ = use_restir_hist_ ?
                           static_cast<gpu::Texture *>(restir_pos_hist_[restir_hist_idx_ ^ 1]) :
                           static_cast<gpu::Texture *>(dummy_res_f32_tx_);
    res_rad_out_ptr_ = use_restir_hist_ ?
                           static_cast<gpu::Texture *>(restir_rad_hist_[restir_hist_idx_ ^ 1]) :
                           static_cast<gpu::Texture *>(dummy_res_f16_tx_);
    res_meta_out_ptr_ = use_restir_hist_ ?
                            static_cast<gpu::Texture *>(restir_meta_hist_[restir_hist_idx_ ^ 1]) :
                            static_cast<gpu::Texture *>(dummy_res_f32_tx_);
    res_pos_tmp_ptr_ = restir_pos_tmp_;
    res_rad_tmp_ptr_ = restir_rad_tmp_;
    res_meta_tmp_ptr_ = restir_meta_tmp_;
  }
  else {
    post_reuse_src_ptr_ = raw_ssr_tx_;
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

  const int num_passes = math::max(svgf_iterations_, 1);
  if (svgf_iterations_ > 0) {
    guide_ns_tx_.acquire_2d(extent, gpu::TextureFormat::SFLOAT_16_16, rw_usage);
    guide_ns_out_ptr_ = guide_ns_tx_;
    guide_ns_in_ptr_ = guide_ns_tx_;
  }
  else {
    guide_ns_out_ptr_ = dummy_rg16f_tx_;
    guide_ns_in_ptr_ = dummy_rg16f_tx_;
  }
  atrous_tmp_tx_.acquire_2d(extent, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);
  atrous_var_tx_[0].acquire_2d(extent, gpu::TextureFormat::SFLOAT_16, rw_usage);
  if (num_passes > 1) {
    atrous_var_tx_[1].acquire_2d(extent, gpu::TextureFormat::SFLOAT_16, rw_usage);
  }
  resolved_ssr_tx_.acquire_2d(extent, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);

  const bool start_in_resolved = (svgf_iterations_ > 0 && (svgf_iterations_ % 2 == 0));
  gpu::Texture *t_tmp = atrous_tmp_tx_;
  gpu::Texture *t_res = resolved_ssr_tx_;
  atrous_init_ptr_ = start_in_resolved ? t_res : t_tmp;
  atrous_var_init_ptr_ = atrous_var_tx_[0];

  gpu::Texture *cur_src = atrous_init_ptr_;
  gpu::Texture *cur_dst = start_in_resolved ? t_tmp : t_res;
  for (int k = 0; k < num_passes; k++) {
    atrous_src_ptr_[k] = cur_src;
    atrous_dst_ptr_[k] = cur_dst;
    atrous_var_src_ptr_[k] = (num_passes > 1) ? atrous_var_tx_[k & 1] : atrous_var_tx_[0];
    atrous_var_dst_ptr_[k] = (num_passes > 1) ? atrous_var_tx_[(k & 1) ^ 1] :
                                                static_cast<gpu::Texture *>(dummy_r16f_tx_);
    static_cast<SSRData &>(data_iter_[k]) = static_cast<const SSRData &>(data_);
    data_iter_[k].extra.w = (svgf_iterations_ > 0) ? (1 << k) : 0;
    if (k + 1 == num_passes) {
      data_iter_[k].config.w |= SSR_FLAG_FINAL_PASS;
    }
    else {
      data_iter_[k].config.w &= ~SSR_FLAG_FINAL_PASS;
    }
    data_iter_[k].push_update();
    std::swap(cur_src, cur_dst);
  }

  GPU_debug_group_begin("EEVEE AAA Screen Space Reflections");
  for (int m = 0; m < SSR_MIN_HIZ_MIPS; m++) {
    inst_.manager->submit(min_hiz_ps_[m], view);
  }
  inst_.manager->submit(trace_ps_, view);
  if (use_resolve) {
    inst_.manager->submit(resolve_ps_, view);
  }
  inst_.manager->submit(temporal_ps_, view);
  for (int k = 0; k < num_passes; k++) {
    inst_.manager->submit(spatial_ps_[k], view);
  }

  if (guide_ns_tx_.is_valid()) {
    guide_ns_tx_.release();
  }
  atrous_tmp_tx_.release();
  atrous_var_tx_[0].release();
  if (atrous_var_tx_[1].is_valid()) {
    atrous_var_tx_[1].release();
  }
  if (use_resolve) {
    post_reuse_ssr_tx_.release();
    restir_pos_tmp_.release();
    restir_rad_tmp_.release();
    restir_meta_tmp_.release();
    if (use_restir_hist_) {
      restir_hist_idx_ ^= 1;
      restir_valid_history_ = true;
    }
  }
  raw_weight_tx_.release();
  raw_ssr_tx_.release();

  hist_idx_ ^= 1;
  history_persmat_ = curr_persmat;
  history_unjittered_persmat_ = curr_unjittered_persmat;
  valid_history_ = true;
  progressive_count_ = math::min(progressive_count_ + 1, 4096);
  GPU_debug_group_end();
}

void ScreenSpaceReflections::capture_scene_color(View &view,
                                                 int2 extent,
                                                 gpu::Texture *combined_tx)
{
  if (!enabled_ || !need_scene_color_ || combined_tx == nullptr) {
    return;
  }

  constexpr eGPUTextureUsage rw_usage = GPU_TEXTURE_USAGE_SHADER_READ |
                                        GPU_TEXTURE_USAGE_SHADER_WRITE;

  if (prev_scene_color_tx_.ensure_2d(
          gpu::TextureFormat::SFLOAT_16_16_16_16,
          extent,
          rw_usage,
          nullptr,
          SSR_SCENE_COLOR_MIPS) ||
      scene_color_extent_ != extent)
  {
    prev_scene_color_tx_.ensure_mip_views();
    GPU_texture_mipmap_mode(prev_scene_color_tx_, true, true);
    scene_color_extent_ = extent;
  }
  else {
    prev_scene_color_tx_.ensure_mip_views();
  }

  for (int m = 0; m < SSR_SCENE_COLOR_MIPS; m++) {
    scene_color_mip_ref_[m] = prev_scene_color_tx_.mip_view(m);
    scene_color_src_ptr_[m] = (m == 0) ? combined_tx : prev_scene_color_tx_.mip_view(m - 1);
    const int2 mip_sz = math::max(int2(1, 1), extent >> m);
    scene_mip_info_[m] = int4(m, extent.x, extent.y, 0);
    scene_mip_dispatch_[m] = int3(math::divide_ceil(mip_sz, int2(SSR_GROUP_SIZE)), 1);
  }

  GPU_debug_group_begin("SSR Scene Color Pyramid");
  for (int m = 0; m < SSR_SCENE_COLOR_MIPS; m++) {
    inst_.manager->submit(scene_mip_ps_[m], view);
  }
  GPU_debug_group_end();

  prev_scene_persmat_ = view.persmat();
  prev_scene_viewmat_ = view.viewmat();
  has_scene_color_ = true;
}

void ScreenSpaceReflections::release_frame()
{
  if (resolved_ssr_tx_.is_valid()) {
    resolved_ssr_tx_.release();
  }
}

}  // namespace blender::eevee
