/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <cmath>

#include "BKE_idprop.hh"
#include "BLI_time.hh"
#include "DEG_depsgraph_query.hh"
#include "DNA_scene_types.h"
#include "GPU_capabilities.hh"
#include "GPU_debug.hh"
#include "GPU_dlss_rr.hh"
#include "GPU_state.hh"
#include "GPU_texture.hh"
#include "RE_engine.h"

#include "eevee_dlss_rr.hh"
#include "DRW_post_process.hh"
#include "eevee_instance.hh"

namespace blender::eevee {

namespace {

static const IDProperty *dlss_rr_get_pp_group(const Instance &inst)
{
  return DRW_post_process_get_effective_group(inst.scene, inst.is_image_render || inst.is_playback);
}

static bool dlss_rr_pp_bool(const IDProperty *pp, const char *name, bool fallback)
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

static int dlss_rr_pp_int(const IDProperty *pp, const char *name, int fallback)
{
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, name);
  return (p && p->type == IDP_INT) ? IDP_int_get(p) : fallback;
}

static int dlss_rr_pp_preset(const IDProperty *pp)
{
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, "dlss_rr_preset");
  if (!p) {
    return int(gpu::GPUDLSSRRPreset::AUTO);
  }
  if (p->type == IDP_INT) {
    return math::clamp(IDP_int_get(p), 0, 3);
  }
  if (p->type == IDP_STRING) {
    const char *s = IDP_string_get(p);
    if (STREQ(s, "TRANSFORMER_E")) {
      return int(gpu::GPUDLSSRRPreset::TRANSFORMER_E);
    }
    if (STREQ(s, "CNN_D")) {
      return int(gpu::GPUDLSSRRPreset::CNN_D);
    }
    if (STREQ(s, "RR2_F")) {
      return int(gpu::GPUDLSSRRPreset::RR2_F);
    }
  }
  return int(gpu::GPUDLSSRRPreset::AUTO);
}

static int dlss_rr_pp_quality(const IDProperty *pp)
{
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, "dlss_rr_quality");
  if (!p) {
    return int(gpu::GPUDLSSRRQuality::DLAA);
  }
  if (p->type == IDP_INT) {
    return math::clamp(IDP_int_get(p), 0, 4);
  }
  if (p->type == IDP_STRING) {
    const char *s = IDP_string_get(p);
    if (STREQ(s, "QUALITY")) {
      return int(gpu::GPUDLSSRRQuality::QUALITY);
    }
    if (STREQ(s, "BALANCED")) {
      return int(gpu::GPUDLSSRRQuality::BALANCED);
    }
    if (STREQ(s, "PERFORMANCE")) {
      return int(gpu::GPUDLSSRRQuality::PERFORMANCE);
    }
    if (STREQ(s, "ULTRA_PERFORMANCE")) {
      return int(gpu::GPUDLSSRRQuality::ULTRA_PERFORMANCE);
    }
  }
  return int(gpu::GPUDLSSRRQuality::DLAA);
}

}  // namespace

float DLSSRayReconstruction::render_scale() const
{
  if (!enabled_) {
    return 1.0f;
  }
  switch (gpu::GPUDLSSRRQuality(quality_)) {
    case gpu::GPUDLSSRRQuality::QUALITY:
      return 1.0f / 1.5f; /* 66.7% */
    case gpu::GPUDLSSRRQuality::BALANCED:
      return 0.58f; /* 58.0% */
    case gpu::GPUDLSSRRQuality::PERFORMANCE:
      return 0.50f; /* 50.0% */
    case gpu::GPUDLSSRRQuality::ULTRA_PERFORMANCE:
      return 1.0f / 3.0f; /* 33.3% */
    case gpu::GPUDLSSRRQuality::DLAA:
    default:
      return 1.0f;
  }
}

bool DLSSRayReconstruction::is_upscaling() const
{
  return enabled_ && (quality_ != int(gpu::GPUDLSSRRQuality::DLAA)) && !inst_.camera.is_panoramic();
}

int2 DLSSRayReconstruction::scaled_render_extent(int2 output_extent) const
{
  const float scale = render_scale();
  if (scale >= 0.999f || output_extent.x < 64 || output_extent.y < 64) {
    return output_extent;
  }
  int w = int(std::round(float(output_extent.x) * scale));
  int h = int(std::round(float(output_extent.y) * scale));
  /* Align to even pixel counts and clamp to valid NGX minimum (>= 32). */
  w = math::clamp((w + 1) & ~1, 32, output_extent.x);
  h = math::clamp((h + 1) & ~1, 32, output_extent.y);
  return int2(w, h);
}

void DLSSRayReconstruction::init()
{
  enabled_ = false;
  bypass_denoisers_ = true;
  use_hit_dist_ = true;
  preset_ = int(gpu::GPUDLSSRRPreset::AUTO);
  quality_ = int(gpu::GPUDLSSRRQuality::DLAA);
  guides_packed_ = false;

  auto disable_local_only = [&]() {
    valid_history_ = false;
    last_render_extent_ = int2(0);
    last_output_extent_ = int2(0);
    bypass_denoisers_ = false;
    inst_.rtao.set_bypass_denoise(false);
    inst_.rt_shadows.set_bypass_denoise(false);
    inst_.rtdi.set_bypass_denoise(false);
    inst_.rtr.set_bypass_denoise(false);
    inst_.rtgi.set_bypass_denoise(false);
  };

  auto disable_and_release = [&]() {
    if (last_render_extent_.x > 0 || last_output_extent_.x > 0) {
      gpu::GPU_dlss_rr_release_feature();
    }
    disable_local_only();
  };

  /* Skip DLSS-RR on Material / World / Asset Preview renders without releasing the active 3D
   * Viewport NGX feature handle (prevents Material Preview thumbnails from stalling/evicting
   * viewport DLSS-RR). */
  if (inst_.render != nullptr && (inst_.render->flag & RE_ENGINE_PREVIEW) != 0) {
    disable_local_only();
    return;
  }

  if (inst_.is_light_bake || !GPU_ray_query_support() || inst_.camera.is_panoramic()) {
    disable_and_release();
    return;
  }

  const IDProperty *pp = dlss_rr_get_pp_group(inst_);
  if (pp == nullptr) {
    return;
  }

  const bool ssrt_enabled = (inst_.scene != nullptr) &&
                            ((inst_.scene->eevee.flag & SCE_EEVEE_SSR_ENABLED) != 0);

  if (ssrt_enabled || !dlss_rr_pp_bool(pp, "use_dlss_rr", false)) {
    disable_and_release();
    return;
  }

  if (!gpu::GPU_dlss_rr_is_supported()) {
    return;
  }

  enabled_ = true;
  bypass_denoisers_ = dlss_rr_pp_bool(pp, "dlss_rr_bypass_denoisers", true);
  use_hit_dist_ = dlss_rr_pp_bool(pp, "dlss_rr_use_hit_dist", true);
  preset_ = dlss_rr_pp_preset(pp);
  quality_ = dlss_rr_pp_quality(pp);
  const int reset_counter = dlss_rr_pp_int(pp, "dlss_rr_reset_counter", 0);
  if (reset_counter != last_reset_counter_) {
    valid_history_ = false;
    last_reset_counter_ = reset_counter;
  }

  /* Push bypass flag immediately before any RT module sync(). */
  inst_.rtao.set_bypass_denoise(bypass_denoisers_);
  inst_.rt_shadows.set_bypass_denoise(bypass_denoisers_);
  inst_.rtdi.set_bypass_denoise(bypass_denoisers_);
  inst_.rtr.set_bypass_denoise(bypass_denoisers_);
  inst_.rtgi.set_bypass_denoise(bypass_denoisers_);
}

void DLSSRayReconstruction::sync()
{
  if (!enabled_ || inst_.camera.is_panoramic()) {
    enabled_ = false;
    bypass_denoisers_ = false;
    inst_.rtao.set_bypass_denoise(false);
    inst_.rt_shadows.set_bypass_denoise(false);
    inst_.rtdi.set_bypass_denoise(false);
    inst_.rtr.set_bypass_denoise(false);
    inst_.rtgi.set_bypass_denoise(false);
    return;
  }

  const bool has_rtr = use_hit_dist_ && inst_.rtr.enabled();
  rtr_hit_ptr_ = has_rtr ? *inst_.rtr.hit_dist_tx() : *inst_.rtr.dummy_zero_tx();
  dummy_r16_rw_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16,
                             int2(1, 1),
                             GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE);
  hit_dist_out_ptr_ = has_rtr ? static_cast<gpu::Texture *>(hit_dist_tx_) :
                                static_cast<gpu::Texture *>(dummy_r16_rw_tx_);

  const GPUSamplerState nearest_clamp = GPUSamplerState::default_sampler();
  const GPUSamplerState linear_clamp = {GPU_SAMPLER_FILTERING_LINEAR,
                                        GPU_SAMPLER_EXTEND_MODE_EXTEND,
                                        GPU_SAMPLER_EXTEND_MODE_EXTEND};

  guide_pack_ps_.init();
  guide_pack_ps_.shader_set(inst_.shaders.static_shader_get(DLSS_RR_GUIDE_PACK));
  guide_pack_ps_.bind_ubo("guide", &guide_data_);
  guide_pack_ps_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest_clamp);
  guide_pack_ps_.bind_texture(
      "prepass_normal_tx", &inst_.render_buffers.prepass_normal_tx, nearest_clamp);
  guide_pack_ps_.bind_texture("vector_tx", &inst_.render_buffers.vector_tx, nearest_clamp);
  guide_pack_ps_.bind_texture("rtr_hit_tx", &rtr_hit_ptr_, nearest_clamp);
  inst_.gbuffer.bind_resources(guide_pack_ps_);
  guide_pack_ps_.bind_image("out_diff_albedo_img", &diff_albedo_tx_);
  guide_pack_ps_.bind_image("out_spec_albedo_img", &spec_albedo_tx_);
  guide_pack_ps_.bind_image("out_normal_rough_img", &normal_rough_tx_);
  guide_pack_ps_.bind_image("out_lin_depth_img", &lin_depth_tx_);
  guide_pack_ps_.bind_image("out_motion_img", &motion_tx_);
  guide_pack_ps_.bind_image("out_hit_dist_img", &hit_dist_out_ptr_);
  guide_pack_ps_.bind_image("out_spec_motion_img", &spec_motion_tx_);
  guide_pack_ps_.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  guide_pack_ps_.dispatch(&render_dispatch_);

  compose_ps_.init();
  compose_ps_.shader_set(inst_.shaders.static_shader_get(DLSS_RR_COMPOSE));
  compose_ps_.bind_ubo("guide", &guide_data_);
  compose_ps_.bind_texture("rr_out_tx", &rr_out_tx_, nearest_clamp);
  compose_ps_.bind_texture("src_alpha_tx", &src_alpha_ptr_, linear_clamp);
  compose_ps_.bind_image("out_combined_img", &rr_composed_tx_);
  compose_ps_.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  compose_ps_.dispatch(&output_dispatch_);
  compose_ps_.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
}

void DLSSRayReconstruction::pack_guides(View &view, int2 render_extent)
{
  if (!enabled_) {
    return;
  }

  constexpr eGPUTextureUsage rw_usage = GPU_TEXTURE_USAGE_SHADER_READ |
                                        GPU_TEXTURE_USAGE_SHADER_WRITE;

  const bool has_rtr = use_hit_dist_ && inst_.rtr.enabled();
  rtr_hit_ptr_ = has_rtr ? *inst_.rtr.hit_dist_tx() : *inst_.rtr.dummy_zero_tx();
  dummy_r16_rw_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16,
                             int2(1, 1),
                             GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE);
  hit_dist_out_ptr_ = has_rtr ? static_cast<gpu::Texture *>(hit_dist_tx_) :
                                static_cast<gpu::Texture *>(dummy_r16_rw_tx_);

  diff_albedo_tx_.acquire_2d(render_extent, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);
  spec_albedo_tx_.acquire_2d(render_extent, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);
  normal_rough_tx_.acquire_2d(render_extent, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);
  lin_depth_tx_.acquire_2d(render_extent, gpu::TextureFormat::SFLOAT_32, rw_usage);
  motion_tx_.acquire_2d(render_extent, gpu::TextureFormat::SFLOAT_16_16, rw_usage);
  spec_motion_tx_.acquire_2d(render_extent, gpu::TextureFormat::SFLOAT_16_16, rw_usage);
  if (has_rtr) {
    hit_dist_tx_.acquire_2d(render_extent, gpu::TextureFormat::SFLOAT_16, rw_usage);
    hit_dist_out_ptr_ = hit_dist_tx_;
  }
  else {
    hit_dist_out_ptr_ = dummy_r16_rw_tx_;
  }

  const bool use_interframe_mv = inst_.is_viewport() || inst_.is_playback ||
                                 (inst_.is_f12_animation_with_temporal() &&
                                  inst_.sampling.sample_index() <= 1);
  int flags = 0;
  if (has_rtr && rtr_hit_ptr_ != nullptr) {
    flags |= DLSS_RR_FLAG_HAS_RTR_HIT_DIST;
  }
  if (valid_history_ && last_render_extent_ == render_extent) {
    flags |= DLSS_RR_FLAG_HAS_PREV_PERSMAT;
  }
  if (use_interframe_mv) {
    flags |= DLSS_RR_FLAG_USE_INTERFRAME_MV;
  }
  guide_data_.prev_persmat = prev_persmat_;
  guide_data_.curr_persmat = inst_.camera.data_get().persmat;
  guide_data_.config = int4(render_extent.x, render_extent.y, flags, 0);
  guide_data_.out_extent = int4(render_extent.x, render_extent.y, 0, 0);
  guide_data_.push_update();

  render_dispatch_ = int3(math::divide_ceil(render_extent, int2(8)), 1);

  GPU_debug_group_begin("EEVEE DLSS-RR Guide Pack");
  inst_.manager->submit(guide_pack_ps_, view);
  GPU_debug_group_end();
  guides_packed_ = true;
}

gpu::Texture *DLSSRayReconstruction::evaluate_upscale(View &view,
                                                      int2 render_extent,
                                                      int2 output_extent,
                                                      gpu::Texture *src_color_tx)
{
  if (!enabled_ || !guides_packed_ || src_color_tx == nullptr) {
    return src_color_tx;
  }

  constexpr eGPUTextureUsage rw_usage = GPU_TEXTURE_USAGE_SHADER_READ |
                                        GPU_TEXTURE_USAGE_SHADER_WRITE;

  rr_out_tx_.acquire_2d(output_extent, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);
  rr_composed_tx_.acquire_2d(output_extent, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);

  guide_data_.out_extent = int4(output_extent.x, output_extent.y, 0, 0);
  guide_data_.push_update();

  src_alpha_ptr_ = src_color_tx;
  output_dispatch_ = int3(math::divide_ceil(output_extent, int2(8)), 1);

  const double now_sec = BLI_time_now_seconds();
  float delta_ms = 16.67f;
  if (last_time_sec_ > 0.0 && now_sec > last_time_sec_) {
    delta_ms = math::clamp(float((now_sec - last_time_sec_) * 1000.0), 0.1f, 1000.0f);
  }
  last_time_sec_ = now_sec;

  const bool is_f12_anim = inst_.is_f12_animation_with_temporal();
  const bool reset_history = !valid_history_ || (render_extent != last_render_extent_) ||
                             (output_extent != last_output_extent_) ||
                             inst_.anim_cut_or_start() ||
                             (!is_f12_anim && !inst_.is_playback && !inst_.is_viewport() &&
                              inst_.sampling.sample_index() <= 1);

  const bool has_rtr = use_hit_dist_ && inst_.rtr.enabled();

  gpu::GPUDLSSRREvalDesc desc{};
  desc.color_in = src_color_tx;
  desc.color_out = rr_out_tx_;
  desc.diffuse_albedo = diff_albedo_tx_;
  desc.specular_albedo = spec_albedo_tx_;
  desc.normal_roughness = normal_rough_tx_;
  desc.linear_depth = lin_depth_tx_;
  desc.motion_vectors = motion_tx_;
  desc.spec_motion_vectors = spec_motion_tx_;
  desc.spec_hit_dist = has_rtr ? static_cast<gpu::Texture *>(hit_dist_tx_) : nullptr;
  desc.render_extent = render_extent;
  desc.output_extent = output_extent;
  desc.jitter_px = inst_.film.pixel_jitter_get();
  desc.mv_scale = float2(1.0f, 1.0f);
  desc.frame_delta_ms = delta_ms;
  desc.preset = gpu::GPUDLSSRRPreset(preset_);
  desc.quality = gpu::GPUDLSSRRQuality(quality_);
  desc.reset_history = reset_history;
  desc.invert_y = true;

  GPU_debug_group_begin("EEVEE DLSS Ray Reconstruction");
  const bool eval_ok = gpu::GPU_dlss_rr_evaluate(desc);
  if (eval_ok) {
    inst_.manager->submit(compose_ps_, view);
  }
  GPU_debug_group_end();

  diff_albedo_tx_.release();
  spec_albedo_tx_.release();
  normal_rough_tx_.release();
  lin_depth_tx_.release();
  motion_tx_.release();
  spec_motion_tx_.release();
  if (hit_dist_tx_.is_valid()) {
    hit_dist_tx_.release();
  }
  rr_out_tx_.release();
  guides_packed_ = false;

  prev_persmat_ = inst_.camera.data_get().persmat;
  last_render_extent_ = render_extent;
  last_output_extent_ = output_extent;
  valid_history_ = eval_ok;

  return eval_ok ? static_cast<gpu::Texture *>(rr_composed_tx_) : src_color_tx;
}

void DLSSRayReconstruction::render_native(View &view, int2 extent, gpu::Texture *combined_tx)
{
  if (!enabled_ || combined_tx == nullptr) {
    return;
  }
  pack_guides(view, extent);
  gpu::Texture *out_tx = evaluate_upscale(view, extent, extent, combined_tx);
  if (out_tx != nullptr && out_tx != combined_tx) {
    GPU_texture_copy(combined_tx, out_tx);
  }
  release_frame();
}

void DLSSRayReconstruction::release_frame()
{
  if (diff_albedo_tx_.is_valid()) {
    diff_albedo_tx_.release();
  }
  if (spec_albedo_tx_.is_valid()) {
    spec_albedo_tx_.release();
  }
  if (normal_rough_tx_.is_valid()) {
    normal_rough_tx_.release();
  }
  if (lin_depth_tx_.is_valid()) {
    lin_depth_tx_.release();
  }
  if (motion_tx_.is_valid()) {
    motion_tx_.release();
  }
  if (spec_motion_tx_.is_valid()) {
    spec_motion_tx_.release();
  }
  if (hit_dist_tx_.is_valid()) {
    hit_dist_tx_.release();
  }
  if (rr_out_tx_.is_valid()) {
    rr_out_tx_.release();
  }
  if (rr_composed_tx_.is_valid()) {
    rr_composed_tx_.release();
  }
  guides_packed_ = false;
}

void DLSSRayReconstruction::swap_anim_history(AnimHistory &h)
{
  std::swap(valid_history_, h.valid_history);
  std::swap(last_reset_counter_, h.last_reset_counter);
  std::swap(last_render_extent_, h.last_render_extent);
  std::swap(last_output_extent_, h.last_output_extent);
  std::swap(prev_persmat_, h.prev_persmat);
  std::swap(last_time_sec_, h.last_time_sec);
}

void DLSSRayReconstruction::reset_history()
{
  valid_history_ = false;
  last_render_extent_ = int2(0);
  last_output_extent_ = int2(0);
}

void DLSSRayReconstruction::release_f12_feature()
{
  if (enabled_ && !inst_.is_viewport()) {
    gpu::GPU_dlss_rr_release_feature();
    valid_history_ = false;
    last_render_extent_ = int2(0);
    last_output_extent_ = int2(0);
  }
}

}  // namespace blender::eevee
