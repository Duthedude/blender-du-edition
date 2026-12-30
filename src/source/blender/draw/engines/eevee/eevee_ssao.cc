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

#include "DRW_post_process.hh"
#include "eevee_instance.hh"
#include "eevee_ssao.hh"

namespace blender::eevee {

namespace {

static const IDProperty *ssao_get_pp_group(const Instance &inst)
{
  return DRW_post_process_get_effective_group(inst.scene, inst.is_image_render || inst.is_playback);
}

static bool ssao_pp_bool(const IDProperty *pp, const char *name, bool fallback)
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

static int ssao_pp_int(const IDProperty *pp, const char *name, int fallback)
{
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, name);
  return (p && p->type == IDP_INT) ? IDP_int_get(p) : fallback;
}

static float ssao_pp_float(const IDProperty *pp, const char *name, float fallback)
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

static int ssao_pp_mode_named(const IDProperty *pp, const char *prop_name)
{
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, prop_name);
  if (!p) {
    return SSAO_MODE_GROUND_TRUTH;
  }
  if (p->type == IDP_INT) {
    return math::clamp(IDP_int_get(p), 0, 2);
  }
  if (p->type == IDP_STRING) {
    const char *s = IDP_string_get(p);
    if (s != nullptr) {
      if (STREQ(s, "HBAO_PLUS")) {
        return SSAO_MODE_HBAO_PLUS;
      }
      if (STREQ(s, "HEMICUBE")) {
        return SSAO_MODE_HEMICUBE;
      }
    }
  }
  return SSAO_MODE_GROUND_TRUTH;
}

static bool ssao_pp_is_raw_debug_named(const IDProperty *pp, const char *prop_name)
{
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, prop_name);
  if (!p) {
    return false;
  }
  if (p->type == IDP_INT) {
    return IDP_int_get(p) == 4;
  }
  if (p->type == IDP_STRING) {
    const char *s = IDP_string_get(p);
    return (s != nullptr && STREQ(s, "RAW"));
  }
  return false;
}

static bool ssao_pp_is_pd_bent_normal(const IDProperty *pp)
{
  if (!ssao_pp_bool(pp, "use_pass_debug", false)) {
    return false;
  }
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, "pd_mode");
  if (!p) {
    return false;
  }
  if (p->type == IDP_INT) {
    return IDP_int_get(p) == 12;
  }
  if (p->type == IDP_STRING) {
    const char *s = IDP_string_get(p);
    return (s != nullptr && STREQ(s, "BENT_NORMAL"));
  }
  return false;
}

static bool ssao_matrices_close(const float4x4 &a, const float4x4 &b)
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

static uint64_t ssao_hash_mix(uint64_t h, uint32_t v)
{
  h ^= uint64_t(v) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
  return h;
}

static uint64_t ssao_hash_float(uint64_t h, float f)
{
  uint32_t bits = 0;
  std::memcpy(&bits, &f, sizeof(uint32_t));
  return ssao_hash_mix(h, bits);
}

}  // namespace

void ScreenSpaceAO::free_history()
{
  valid_history_ = false;
  history_tx_[0].free();
  history_tx_[1].free();
  history_bent_tx_[0].free();
  history_bent_tx_[1].free();
  lin_depth_tx_[0].free();
  lin_depth_tx_[1].free();
  history_extent_ = int2(0);
}

void ScreenSpaceAO::init()
{
  enabled_ = false;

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

  /* Hardware Ray Traced AO takes precedence so double-occlusion (AO^2) never occurs. */
  if (inst_.is_light_bake || inst_.rtao.enabled()) {
    free_history();
    return;
  }

  const IDProperty *pp = ssao_get_pp_group(inst_);
  if (pp == nullptr) {
    free_history();
    return;
  }

  const bool ssao_on = ssao_pp_bool(pp, "use_ssao", false) &&
                       (ssao_pp_float(pp, "ssao_intensity", 1.0f) > 1e-4f);
  const bool ssbn_on = ssao_pp_bool(pp, "use_ssbn", false);
  const bool pd_bent = ssao_pp_is_pd_bent_normal(pp);
  enabled_ = ssao_on || ssbn_on || pd_bent;
  if (!enabled_) {
    free_history();
  }
}

void ScreenSpaceAO::sync()
{
  AOData &ao_uni = inst_.uniform_data.data.ao;
  if (!enabled_ || inst_.rtao.enabled()) {
    enabled_ = false;
    if (!inst_.rtao.enabled()) {
      ao_uni._pad0 = 0.0f;
      ao_uni._pad1 = 0.0f;
      ao_uni._pad2 = 0.0f;
    }
    return;
  }

  const IDProperty *pp = ssao_get_pp_group(inst_);
  if (pp == nullptr) {
    enabled_ = false;
    ao_uni._pad0 = 0.0f;
    ao_uni._pad1 = 0.0f;
    ao_uni._pad2 = 0.0f;
    return;
  }

  const bool ssao_on = ssao_pp_bool(pp, "use_ssao", false) &&
                       (ssao_pp_float(pp, "ssao_intensity", 1.0f) > 1e-4f);
  const bool ssbn_on = ssao_pp_bool(pp, "use_ssbn", false);
  const char *pfx = ssao_on ? "ssao_" : "ssbn_";
  const int mode = ssao_on ? ssao_pp_mode_named(pp, "ssao_mode") :
                             ssao_pp_mode_named(pp, "ssbn_mode");
  const bool raw_debug = (ssao_on && ssao_pp_is_raw_debug_named(pp, "ssao_debug")) ||
                         (ssbn_on && ssao_pp_is_raw_debug_named(pp, "ssbn_debug"));
  const float intensity = ssao_on ?
                              math::clamp(ssao_pp_float(pp, "ssao_intensity", 1.0f), 0.0f, 4.0f) :
                              0.0f;
  const float ssbn_cone_pwr = ssbn_on ?
                                  math::clamp(ssao_pp_float(pp, "ssbn_power", 1.0f), 0.25f, 4.0f) :
                                  (ssao_on ? intensity : 1.0f);
  const float cone_intensity = ssao_on ?
                                   (ssbn_on ? math::max(intensity, ssbn_cone_pwr) : intensity) :
                                   ssbn_cone_pwr;
  const float radius = math::clamp(
      ssao_pp_float(pp, ssao_on ? "ssao_radius" : "ssbn_radius", 1.5f), 0.02f, 100.0f);
  const float thickness = math::clamp(
      ssao_pp_float(pp, ssao_on ? "ssao_thickness" : "ssbn_thickness", 0.35f), 0.01f, 50.0f);
  const float ssao_dir_str = ssao_on ?
                                 math::clamp(ssao_pp_float(pp, "ssao_direct_lighting_strength", 0.0f),
                                             0.0f,
                                             1.0f) :
                                 0.0f;
  const float ssbn_dir_str = ssbn_on ?
                                 math::clamp(ssao_pp_float(pp, "ssbn_direct_micro_shadows", 0.25f),
                                             0.0f,
                                             1.0f) :
                                 0.0f;
  const float direct_str = math::max(ssao_dir_str, ssbn_dir_str);
  const float ssao_spec_str = ssao_on ?
                                  math::clamp(
                                      ssao_pp_float(pp, "ssao_specular_occlusion", 0.5f), 0.0f, 1.0f) :
                                  0.0f;
  const float ssbn_spec_str = ssbn_on ?
                                  math::clamp(
                                      ssao_pp_float(pp, "ssbn_specular_occlusion", 0.75f), 0.0f, 1.0f) :
                                  0.0f;
  const float spec_str = math::max(ssao_spec_str, ssbn_spec_str);
  int dir_count = math::clamp(
      ssao_pp_int(pp, ssao_on ? "ssao_direction_count" : "ssbn_direction_count", 4), 1, 16);
  int step_count = math::clamp(
      ssao_pp_int(pp, ssao_on ? "ssao_step_count" : "ssbn_step_count", 6), 2, 24);
  if (ssao_on && ssbn_on) {
    dir_count = math::max(dir_count,
                          math::clamp(ssao_pp_int(pp, "ssbn_direction_count", 4), 1, 16));
    step_count = math::max(step_count, math::clamp(ssao_pp_int(pp, "ssbn_step_count", 6), 2, 24));
  }
  const bool full_res = raw_debug ?
                            true :
                            ssao_pp_bool(pp, ssao_on ? "ssao_full_resolution" : "ssbn_full_resolution", true);
  const bool denoise = raw_debug ?
                           false :
                           ssao_pp_bool(pp, ssao_on ? "ssao_denoise" : "ssbn_denoise", true);
  const float denoiser_rad = math::clamp(
      ssao_pp_float(pp, ssao_on ? "ssao_denoiser_radius" : "ssbn_denoiser_radius", 0.6f),
      0.0f,
      2.0f);
  const int svgf_iters = math::clamp(
      ssao_pp_int(pp, ssao_on ? "ssao_svgf_iterations" : "ssbn_svgf_iterations", 4),
      1,
      SVGF_MAX_ITERS);
  const bool temporal = raw_debug ?
                            false :
                            ssao_pp_bool(pp,
                                         ssao_on ? "ssao_temporal_accumulation" :
                                                   "ssbn_temporal_accumulation",
                                         true);
  const bool progressive = (!raw_debug && temporal) ?
                               ssao_pp_bool(
                                   pp, ssao_on ? "ssao_progressive" : "ssbn_progressive", !ssao_on) :
                               false;
  const int max_accum = math::clamp(
      ssao_pp_int(pp, ssao_on ? "ssao_max_accum_samples" : "ssbn_max_accum_samples", 64), 8, 512);
  const float angle_bias = math::clamp(
      ssao_pp_float(pp, ssao_on ? "ssao_angle_bias" : "ssbn_angle_bias", ssao_on ? 0.10f : 0.08f),
      0.0f,
      0.8f);
  const float falloff_power = ssao_on ?
                                  math::clamp(ssao_pp_float(pp, "ssao_power", 1.0f), 0.25f, 4.0f) :
                                  1.0f;
  const float normal_bias = math::clamp(
      ssao_pp_float(pp, ssao_on ? "ssao_normal_bias" : "ssbn_normal_bias", 0.004f), 1e-4f, 0.2f);
  UNUSED_VARS(pfx);

  /* Reset temporal / progressive history immediately whenever trace settings change. */
  uint64_t ph = 0x55a01234ull;
  ph = ssao_hash_mix(ph, uint32_t(mode));
  ph = ssao_hash_mix(ph, uint32_t(dir_count));
  ph = ssao_hash_mix(ph, uint32_t(step_count));
  ph = ssao_hash_mix(ph, uint32_t(full_res));
  ph = ssao_hash_mix(ph, uint32_t(progressive));
  ph = ssao_hash_mix(ph, uint32_t(raw_debug));
  ph = ssao_hash_float(ph, radius);
  ph = ssao_hash_float(ph, thickness);
  ph = ssao_hash_float(ph, angle_bias);
  ph = ssao_hash_float(ph, falloff_power);
  ph = ssao_hash_float(ph, normal_bias);
  if (ph != prev_params_hash_) {
    valid_history_ = false;
    prev_params_hash_ = ph;
  }

  mode_ = mode;
  use_temporal_ = temporal;
  intensity_ = intensity;
  radius_ = radius;
  direct_strength_ = direct_str;
  specular_occlusion_ = spec_str;

  if (!use_temporal_) {
    valid_history_ = false;
    history_tx_[0].free();
    history_tx_[1].free();
    history_bent_tx_[0].free();
    history_bent_tx_[1].free();
  }

  const int res_scale = full_res ? 1 : 2;
  const int ao_pass_id = inst_.render_buffers.data.ambient_occlusion_id;
  const bool write_ao_pass = (ao_pass_id >= 0);

  int flags = RTAO_FLAG_WRITE_LIN_DEPTH;
  if (denoise && denoiser_rad > 1e-3f) {
    flags |= RTAO_FLAG_DENOISE;
  }
  if (temporal) {
    flags |= RTAO_FLAG_TEMPORAL;
  }
  if (progressive) {
    flags |= RTAO_FLAG_PROGRESSIVE;
  }
  if (raw_debug) {
    flags |= RTAO_FLAG_RAW_DEBUG;
  }
  if (write_ao_pass) {
    flags |= RTAO_FLAG_WRITE_AO_PASS;
  }
  if (inst_.rtdi.enabled() || inst_.rt_shadows.enabled()) {
    flags |= RTAO_FLAG_DIRECT_MICRO_ONLY;
  }

  svgf_iterations_ = (denoise && denoiser_rad > 1e-3f) ? svgf_iters : 0;

  trace_data_.params0 = float4(radius, thickness, angle_bias, falloff_power);
  trace_data_.params1 = float4(1.0f, 1.0f, 0.30f, normal_bias);
  trace_data_.config = int4(mode, dir_count, step_count, int(frame_counter_));
  trace_data_.extra = int4(res_scale, 0, 0, 0);

  const int cone_int_fp = math::max(1, int(std::round(cone_intensity * 1000.0f)));
  data_.params0 = float4(intensity, radius, normal_bias, falloff_power);
  data_.params1 = float4(denoiser_rad, direct_str, spec_str, 0.90f);
  data_.config = int4(dir_count, int(frame_counter_), flags, res_scale);
  data_.pass_ids = int4(ao_pass_id, 0, max_accum, cone_int_fp);

  ao_uni._pad0 = 1.0f;
  ao_uni._pad1 = direct_str;
  ao_uni._pad2 = spec_str;

  const GPUSamplerState nearest_clamp = GPUSamplerState::default_sampler();
  const GPUSamplerState linear_clamp = {GPU_SAMPLER_FILTERING_LINEAR,
                                        GPU_SAMPLER_EXTEND_MODE_EXTEND,
                                        GPU_SAMPLER_EXTEND_MODE_EXTEND};

  trace_ps_.init();
  trace_ps_.shader_set(inst_.shaders.static_shader_get(SSAO_TRACE));
  trace_ps_.bind_ubo("ssao", &trace_data_);
  trace_ps_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest_clamp);
  trace_ps_.bind_texture(
      "prepass_normal_tx", &inst_.render_buffers.prepass_normal_tx, nearest_clamp);
  trace_ps_.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
  trace_ps_.bind_resources(inst_.hiz_buffer.front);
  inst_.gbuffer.bind_resources(trace_ps_);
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
  depth_prev_ptr_ = lin_depth_tx_[hist_idx_];
  depth_curr_ptr_ = lin_depth_tx_[hist_idx_ ^ 1];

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

void ScreenSpaceAO::render(View &view, int2 extent)
{
  if (!enabled_) {
    return;
  }
  release_frame();

  const int res_scale = math::max(data_.config.w, 1);
  const int2 trace_ext = math::max(int2(1, 1), math::divide_ceil(extent, int2(res_scale)));

  constexpr eGPUTextureUsage rw_usage = GPU_TEXTURE_USAGE_SHADER_READ |
                                        GPU_TEXTURE_USAGE_SHADER_WRITE;

  bool hist_reallocated = false;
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
      hist_reallocated = true;
    }
  }
  const bool rd0 = lin_depth_tx_[0].ensure_2d(gpu::TextureFormat::SFLOAT_32_32, extent, rw_usage);
  const bool rd1 = lin_depth_tx_[1].ensure_2d(gpu::TextureFormat::SFLOAT_32_32, extent, rw_usage);
  if (hist_reallocated || rd0 || rd1 || history_extent_ != extent) {
    lin_depth_tx_[0].clear(float4(1e6f, 0.0f, 0.0f, 0.0f));
    lin_depth_tx_[1].clear(float4(1e6f, 0.0f, 0.0f, 0.0f));
    valid_history_ = false;
    history_extent_ = extent;
  }

  const float4x4 curr_unjittered_persmat = inst_.camera.data_get().persmat;
  const bool is_static_cam = use_temporal_ && valid_history_ &&
                             ssao_matrices_close(history_unjittered_persmat_,
                                                 curr_unjittered_persmat);

  hist_read_ptr_ = use_temporal_ ? static_cast<gpu::Texture *>(history_tx_[hist_idx_]) :
                                   static_cast<gpu::Texture *>(dummy_rw_tx_);
  hist_write_ptr_ = use_temporal_ ? static_cast<gpu::Texture *>(history_tx_[hist_idx_ ^ 1]) :
                                    static_cast<gpu::Texture *>(dummy_rw_tx_);
  hist_bent_read_ptr_ = use_temporal_ ? static_cast<gpu::Texture *>(history_bent_tx_[hist_idx_]) :
                                        static_cast<gpu::Texture *>(dummy_bent_rw_tx_);
  hist_bent_write_ptr_ = use_temporal_ ?
                             static_cast<gpu::Texture *>(history_bent_tx_[hist_idx_ ^ 1]) :
                             static_cast<gpu::Texture *>(dummy_bent_rw_tx_);
  depth_prev_ptr_ = lin_depth_tx_[hist_idx_];
  depth_curr_ptr_ = lin_depth_tx_[hist_idx_ ^ 1];

  const int cur_frame = int(frame_counter_++);
  const float2 hiz_uv_scale = inst_.uniform_data.data.hiz.uv_scale;

  trace_data_.params1.x = hiz_uv_scale.x;
  trace_data_.params1.y = hiz_uv_scale.y;
  trace_data_.screen = int4(trace_ext.x, trace_ext.y, extent.x, extent.y);
  trace_data_.config.w = cur_frame;
  trace_data_.push_update();

  if (valid_history_) {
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
  data_.config.z |= RTAO_FLAG_WRITE_LIN_DEPTH;
  data_.config.y = cur_frame;
  data_.history_persmat = history_unjittered_persmat_;
  data_.screen = int4(trace_ext.x, trace_ext.y, extent.x, extent.y);
  data_.pass_ids.y = 0;
  data_.push_update();

  trace_dispatch_ = int3(math::divide_ceil(trace_ext, int2(SSAO_GROUP_SIZE)), 1);
  full_dispatch_ = int3(math::divide_ceil(extent, int2(RTAO_GROUP_SIZE)), 1);

  const int num_passes = math::max(svgf_iterations_, 1);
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
    data_iter_[k].pass_ids.y = (svgf_iterations_ > 0) ? (1 << k) : 0;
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

  GPU_debug_group_begin("EEVEE Screen Space AO & Bent Normals (SVGF)");
  inst_.manager->submit(trace_ps_, view);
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
  GPU_debug_group_end();
}

void ScreenSpaceAO::release_ao_frame()
{
  if (resolved_ao_tx_.is_valid()) {
    resolved_ao_tx_.release();
  }
}

void ScreenSpaceAO::release_frame()
{
  release_ao_frame();
  if (resolved_bent_tx_.is_valid()) {
    resolved_bent_tx_.release();
  }
}

}  // namespace blender::eevee
