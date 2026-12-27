/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 */

#include <cstring>

#include "BKE_idprop.hh"
#include "DEG_depsgraph_query.hh"
#include "DNA_scene_types.h"
#include "GPU_debug.hh"
#include "GPU_state.hh"

#include "du_core_fx/du_core_host.hh"
#include "eevee_edge_detection.hh"
#include "eevee_instance.hh"

namespace blender::eevee {

namespace {

static const IDProperty *get_pp_group(const Scene *scene)
{
  if (scene == nullptr) {
    return nullptr;
  }
  const Scene *orig_scene = DEG_get_original(scene);
  const Scene *src = orig_scene ? orig_scene : scene;
  const IDProperty *sys_root = IDP_ID_system_properties_get(const_cast<ID *>(&src->id));
  const IDProperty *pp = sys_root ? IDP_GetPropertyFromGroup_null(sys_root, "post_processing") :
                                    nullptr;
  return (pp != nullptr && pp->type == IDP_GROUP) ? pp : nullptr;
}

static bool pp_read_bool(const IDProperty *pp, const char *name, bool fallback)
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

static int pp_read_int(const IDProperty *pp, const char *name, int fallback)
{
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, name);
  if (!p) {
    return fallback;
  }
  if (p->type == IDP_INT) {
    return IDP_int_get(p);
  }
  return fallback;
}

static float pp_read_float(const IDProperty *pp, const char *name, float fallback)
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

static float2 pp_read_vec2(const IDProperty *pp, const char *name, float2 fallback)
{
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, name);
  if (!p || p->type != IDP_ARRAY || p->len < 2) {
    return fallback;
  }
  if (p->subtype == IDP_FLOAT) {
    const float *arr = static_cast<const float *>(p->data.pointer);
    return float2(arr[0], arr[1]);
  }
  if (p->subtype == IDP_DOUBLE) {
    const double *arr = static_cast<const double *>(p->data.pointer);
    return float2(float(arr[0]), float(arr[1]));
  }
  return fallback;
}

static int pp_read_shadow_mode(const IDProperty *pp)
{
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, "ed_shadow_mode");
  if (!p) {
    return EDGE_DETECTION_SHADOW_SOFT;
  }
  if (p->type == IDP_INT) {
    return math::clamp(IDP_int_get(p), 0, 3);
  }
  if (p->type == IDP_STRING) {
    const char *s = IDP_string_get(p);
    if (s != nullptr) {
      if (STREQ(s, "CEL_1")) {
        return EDGE_DETECTION_SHADOW_CEL_1;
      }
      if (STREQ(s, "CEL_2")) {
        return EDGE_DETECTION_SHADOW_CEL_2;
      }
      if (STREQ(s, "CEL_3")) {
        return EDGE_DETECTION_SHADOW_CEL_3;
      }
    }
  }
  return EDGE_DETECTION_SHADOW_SOFT;
}

static float4 pp_read_color(const IDProperty *pp, const char *name, float4 fallback)
{
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, name);
  if (!p || p->type != IDP_ARRAY || p->len < 3) {
    return fallback;
  }
  if (p->subtype == IDP_FLOAT) {
    const float *arr = static_cast<const float *>(p->data.pointer);
    return float4(arr[0], arr[1], arr[2], 1.0f);
  }
  if (p->subtype == IDP_DOUBLE) {
    const double *arr = static_cast<const double *>(p->data.pointer);
    return float4(float(arr[0]), float(arr[1]), float(arr[2]), 1.0f);
  }
  return fallback;
}

}  // namespace

void EdgeDetection::init()
{
  enabled_ = false;
  if (inst_.is_light_bake) {
    return;
  }
  const IDProperty *pp = get_pp_group(inst_.scene);
  if (pp == nullptr) {
    return;
  }
  const bool active = pp_read_bool(pp, "use_edge_detection", false);
  const float intensity = pp_read_float(pp, "ed_intensity", 1.0f);
  enabled_ = active && (intensity > 1e-4f);
}

void EdgeDetection::sync()
{
  if (!enabled_) {
    return;
  }

  const IDProperty *pp = get_pp_group(inst_.scene);
  if (pp == nullptr) {
    enabled_ = false;
    return;
  }

  const float intensity = math::clamp(pp_read_float(pp, "ed_intensity", 1.0f), 0.0f, 1.0f);
  const float contour_thick = math::clamp(pp_read_float(pp, "ed_contour_thickness", 2.5f), 0.5f, 10.0f);
  const float depth_thresh = math::clamp(pp_read_float(pp, "ed_depth_threshold", 0.05f), 0.001f, 0.2f);
  const float view_angle_comp = math::clamp(pp_read_float(pp, "ed_depth_view_angle_comp", 1.0f), 0.0f, 2.0f);

  const float depth_strength = math::clamp(pp_read_float(pp, "ed_depth_edge_strength", 1.0f), 0.0f, 5.0f);
  const float sky_thick = math::clamp(pp_read_float(pp, "ed_sky_edge_thickness", 1.0f), 0.0f, 5.0f);
  const float detail_thick = math::clamp(pp_read_float(pp, "ed_detail_thickness", 1.0f), 0.5f, 5.0f);
  const float normal_thresh = math::clamp(pp_read_float(pp, "ed_normal_threshold", 0.4f), 0.01f, 2.0f);

  const float normal_strength = math::clamp(pp_read_float(pp, "ed_normal_edge_strength", 1.0f), 0.0f, 5.0f);
  const float detail_intensity = math::clamp(pp_read_float(pp, "ed_detail_intensity", 1.0f), 0.0f, 5.0f);
  const float edge_softness = math::clamp(pp_read_float(pp, "ed_edge_softness", 0.0f), 0.0f, 1.0f);
  const float bg_opacity = math::clamp(pp_read_float(pp, "ed_background_opacity", 1.0f), 0.0f, 1.0f);

  const float fade_start = math::max(pp_read_float(pp, "ed_fade_start_distance", 50.0f), 0.0f);
  const float fade_end = math::max(pp_read_float(pp, "ed_fade_end_distance", 150.0f), fade_start + 0.01f);
  const float edge_jitter = math::clamp(pp_read_float(pp, "ed_edge_jitter", 0.0f), 0.0f, 5.0f);
  const float noise_scale = math::max(pp_read_float(pp, "ed_edge_noise_scale", 50.0f), 1.0f);

  const float noise_cutout = math::clamp(pp_read_float(pp, "ed_edge_noise_cutout", 0.0f), 0.0f, 1.0f);
  const float ref_res = math::max(pp_read_float(pp, "ed_reference_resolution", 1080.0f), 100.0f);
  const float decal_albedo_opacity = math::clamp(
      pp_read_float(pp, "ed_decal_albedo_opacity", 1.0f), 0.0f, 1.0f);

  const float2 depth_remap = pp_read_vec2(pp, "ed_depth_remap", float2(0.0f, 1.0f));
  const float2 normal_remap = pp_read_vec2(pp, "ed_normal_remap", float2(0.0f, 1.0f));
  const float d_rmin = math::clamp(depth_remap.x, 0.0f, 1.0f);
  const float d_rmax = math::clamp(depth_remap.y, d_rmin, 1.0f);
  const float n_rmin = math::clamp(normal_remap.x, 0.0f, 1.0f);
  const float n_rmax = math::clamp(normal_remap.y, n_rmin, 1.0f);

  data_.silhouette0 = float4(intensity, contour_thick, depth_thresh, view_angle_comp);
  data_.silhouette1 = float4(depth_strength, sky_thick, detail_thick, normal_thresh);
  data_.crease0 = float4(normal_strength, detail_intensity, edge_softness, bg_opacity);
  data_.fade_noise = float4(fade_start, fade_end, edge_jitter, noise_scale);
  data_.misc = float4(noise_cutout, ref_res, decal_albedo_opacity, 0.0f);
  data_.remap = float4(d_rmin, d_rmax, n_rmin, n_rmax);

  data_.edge_color = pp_read_color(pp, "ed_edge_color", float4(0.0f, 0.0f, 0.0f, 1.0f));
  data_.detail_color = pp_read_color(pp, "ed_detail_color", float4(0.0f, 0.0f, 0.0f, 1.0f));
  data_.background_color = pp_read_color(pp, "ed_background_color", float4(1.0f, 1.0f, 1.0f, 1.0f));

  const int blend_mode = math::clamp(pp_read_int(pp, "ed_blend_mode", 0), 0, 2);
  const int kernel = math::clamp(pp_read_int(pp, "ed_kernel", 0), 0, 2);
  const int shadow_mode = pp_read_shadow_mode(pp);
  const bool show_decal_albedo = pp_read_bool(pp, "ed_show_decal_albedo", false);
  const bool use_ao = pp_read_bool(pp, "ed_use_ao", false);
  const float ao_opacity = math::clamp(pp_read_float(pp, "ed_ao_opacity", 0.65f), 0.0f, 1.0f);
  const float ao_power = math::clamp(pp_read_float(pp, "ed_ao_power", 1.2f), 0.1f, 5.0f);
  const float ao_radius = math::clamp(pp_read_float(pp, "ed_ao_radius", 0.75f), 0.05f, 10.0f);
  const float4 ao_color = pp_read_color(pp, "ed_ao_color", float4(0.15f, 0.15f, 0.18f, 1.0f));

  const bool use_shadows = pp_read_bool(pp, "ed_use_shadows", false);
  const float shadow_opacity = math::clamp(
      pp_read_float(pp, "ed_shadow_opacity", 0.55f), 0.0f, 1.0f);
  const float shadow_thresh = math::clamp(
      pp_read_float(pp, "ed_shadow_threshold", 0.45f), 0.01f, 0.99f);
  const float shadow_soft = math::clamp(pp_read_float(pp, "ed_shadow_softness", 0.15f), 0.0f, 1.0f);
  const float4 shadow_color = pp_read_color(
      pp, "ed_shadow_color", float4(0.22f, 0.22f, 0.26f, 1.0f));

  const bool use_shadow_edges = pp_read_bool(pp, "ed_use_shadow_edges", false);
  const float se_thick = math::clamp(
      pp_read_float(pp, "ed_shadow_edge_thickness", 1.5f), 0.5f, 6.0f);
  const float se_thresh = math::clamp(
      pp_read_float(pp, "ed_shadow_edge_threshold", 0.20f), 0.01f, 1.0f);
  const float se_strength = math::clamp(
      pp_read_float(pp, "ed_shadow_edge_strength", 1.0f), 0.0f, 5.0f);
  const float4 se_color = pp_read_color(pp, "ed_shadow_edge_color", float4(0.0f, 0.0f, 0.0f, 1.0f));

  int flags = 0;
  if (pp_read_bool(pp, "ed_exclude_skybox", false)) {
    flags |= EDGE_DETECTION_FLAG_EXCLUDE_SKYBOX;
  }
  if (pp_read_bool(pp, "ed_scale_with_resolution", true)) {
    flags |= EDGE_DETECTION_FLAG_SCALE_WITH_RES;
  }
  need_decal_albedo_ = (blend_mode == EDGE_DETECTION_BLEND_REPLACE) && show_decal_albedo &&
                       (decal_albedo_opacity > 1e-4f);
  if (need_decal_albedo_) {
    flags |= EDGE_DETECTION_FLAG_SHOW_DECAL_ALBEDO;
  }
  const bool active_ao = (blend_mode == EDGE_DETECTION_BLEND_REPLACE) && use_ao &&
                         (ao_opacity > 1e-4f);
  const bool active_shadows = (blend_mode == EDGE_DETECTION_BLEND_REPLACE) && use_shadows &&
                              (shadow_opacity > 1e-4f);
  const bool active_shadow_edges = use_shadow_edges && (se_strength > 1e-4f);
  if (active_ao) {
    flags |= EDGE_DETECTION_FLAG_USE_AO;
  }
  if (active_shadows) {
    flags |= EDGE_DETECTION_FLAG_USE_SHADOWS;
  }
  if (active_shadow_edges) {
    flags |= EDGE_DETECTION_FLAG_USE_SHADOW_EDGES;
  }
  need_ao_shadow_ = active_ao || active_shadows || active_shadow_edges;

  data_.config = int4(blend_mode, kernel, flags, shadow_mode);
  data_.ao_params = float4(ao_opacity, ao_power, ao_radius, 0.0f);
  data_.ao_color = ao_color;
  data_.shadow_params = float4(shadow_opacity, shadow_thresh, shadow_soft, 0.0f);
  data_.shadow_color = shadow_color;
  data_.shadow_edge_params = float4(se_thick, se_thresh, se_strength, 0.0f);
  data_.shadow_edge_color = se_color;

  float4 white(1.0f);
  dummy_ao_shadow_tx_.ensure_2d(
      gpu::TextureFormat::SFLOAT_16_16_16_16, int2(1, 1), GPU_TEXTURE_USAGE_SHADER_READ, white);
  if (dummy_u32_arr_tx_.ensure_2d_array(
          gpu::TextureFormat::UINT_32, int2(1, 1), 1, GPU_TEXTURE_USAGE_SHADER_READ))
  {
    dummy_u32_arr_tx_.clear(uint4(0u));
  }
  cap_direct_rad_ptr_ = dummy_u32_arr_tx_;
  cap_ext_ao_ptr_ = dummy_ao_shadow_tx_;
  cap_rts_ptr_ = dummy_ao_shadow_tx_;
  cap_rtdi_ptr_ = dummy_ao_shadow_tx_;
  decal_albedo_bind_ptr_ = dummy_ao_shadow_tx_;
  ao_shadow_bind_ptr_ = dummy_ao_shadow_tx_;

  const GPUSamplerState nearest_clamp = GPUSamplerState::default_sampler();

  if (need_ao_shadow_) {
    capture_ps_.init();
    capture_ps_.shader_set(inst_.shaders.static_shader_get(EDGE_DETECTION_AO_SHADOW));
    capture_ps_.bind_ubo("ed", &data_);
    capture_ps_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest_clamp);
    capture_ps_.bind_texture(
        "prepass_normal_tx", &inst_.render_buffers.prepass_normal_tx, nearest_clamp);
    capture_ps_.bind_texture("direct_radiance_txs", &cap_direct_rad_ptr_, nearest_clamp);
    capture_ps_.bind_texture("ext_ao_tx", &cap_ext_ao_ptr_, nearest_clamp);
    capture_ps_.bind_texture("rt_shadow_tx", &cap_rts_ptr_, nearest_clamp);
    capture_ps_.bind_texture("rtdi_diff_tx", &cap_rtdi_ptr_, nearest_clamp);
    capture_ps_.bind_ssbo("rts_primary_light_buf", &inst_.rt_shadows.primary_light_buf());
    capture_ps_.bind_resources(inst_.uniform_data);
    capture_ps_.bind_resources(inst_.lights);
    capture_ps_.bind_resources(inst_.shadows);
    capture_ps_.bind_resources(inst_.gbuffer);
    capture_ps_.bind_image("out_raw_ao_shd_img", &ao_shadow_raw_tx_);
    capture_ps_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
    capture_ps_.dispatch(&dispatch_size_);
    capture_ps_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);

    filter_ps_.init();
    filter_ps_.shader_set(inst_.shaders.static_shader_get(EDGE_DETECTION_AO_SHADOW_FILTER));
    filter_ps_.bind_ubo("ed", &data_);
    filter_ps_.bind_texture("raw_ao_shd_tx", &ao_shadow_raw_tx_, nearest_clamp);
    filter_ps_.bind_texture(
        "prepass_normal_tx", &inst_.render_buffers.prepass_normal_tx, nearest_clamp);
    filter_ps_.bind_image("out_ao_shd_img", &ao_shadow_tx_);
    filter_ps_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
    filter_ps_.dispatch(&dispatch_size_);
    filter_ps_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
  }

  pass_.init();
  pass_.shader_set(inst_.shaders.static_shader_get(EDGE_DETECTION));
  pass_.bind_ubo("ed", &data_);
  pass_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest_clamp);
  pass_.bind_texture("prepass_normal_tx", &inst_.render_buffers.prepass_normal_tx, nearest_clamp);
  inst_.gbuffer.bind_resources(pass_);
  const bool need_opq_snapshot = inst_.pipelines.deferred.has_opaque_layer() &&
                                 inst_.pipelines.deferred.has_refraction_layer();
  if (need_opq_snapshot) {
    pass_.bind_texture("opq_header_tx", &inst_.custom_passes.opaque_header_pool_tx(), nearest_clamp);
    pass_.bind_texture("opq_normal_tx", &inst_.custom_passes.opaque_normal_pool_tx(), nearest_clamp);
  }
  else {
    pass_.bind_texture("opq_header_tx", &inst_.gbuffer.header_tx, nearest_clamp);
    pass_.bind_texture("opq_normal_tx", &inst_.gbuffer.normal_tx, nearest_clamp);
  }
  pass_.bind_texture("decal_albedo_tx", &decal_albedo_bind_ptr_, nearest_clamp);
  pass_.bind_texture("ao_shadow_tx", &ao_shadow_bind_ptr_, nearest_clamp);
  pass_.bind_image("color_img", &inst_.render_buffers.combined_tx);
  pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
  pass_.dispatch(&dispatch_size_);
  pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
}

void EdgeDetection::capture_ao_shadow(View &view,
                                      int2 extent,
                                      gpu::Texture *direct_radiance_txs,
                                      gpu::Texture *ext_ao_tx,
                                      gpu::Texture *rt_shadow_tx,
                                      gpu::Texture *rtdi_diff_tx)
{
  if (!enabled_ || !need_ao_shadow_) {
    return;
  }

  int flags = data_.config.z & ~(EDGE_DETECTION_FLAG_EXT_AO_VALID | EDGE_DETECTION_FLAG_USE_RTS |
                                 EDGE_DETECTION_FLAG_USE_RTDI);
  if (ext_ao_tx != nullptr) {
    flags |= EDGE_DETECTION_FLAG_EXT_AO_VALID;
  }
  if (rt_shadow_tx != nullptr) {
    flags |= EDGE_DETECTION_FLAG_USE_RTS;
  }
  if (rtdi_diff_tx != nullptr) {
    flags |= EDGE_DETECTION_FLAG_USE_RTDI;
  }
  data_.config.z = flags;
  data_.screen = int4(extent.x, extent.y, 0, 0);
  data_.push_update();

  dispatch_size_ = int3(math::divide_ceil(extent, int2(EDGE_DETECTION_GROUP_SIZE)), 1);

  cap_direct_rad_ptr_ = direct_radiance_txs ? direct_radiance_txs :
                                              static_cast<gpu::Texture *>(dummy_u32_arr_tx_);
  cap_ext_ao_ptr_ = ext_ao_tx ? ext_ao_tx : static_cast<gpu::Texture *>(dummy_ao_shadow_tx_);
  cap_rts_ptr_ = rt_shadow_tx ? rt_shadow_tx : static_cast<gpu::Texture *>(dummy_ao_shadow_tx_);
  cap_rtdi_ptr_ = rtdi_diff_tx ? rtdi_diff_tx : static_cast<gpu::Texture *>(dummy_ao_shadow_tx_);

  constexpr eGPUTextureUsage rw_usage = GPU_TEXTURE_USAGE_SHADER_READ |
                                        GPU_TEXTURE_USAGE_SHADER_WRITE;
  ao_shadow_raw_tx_.acquire_2d(extent, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);
  ao_shadow_tx_.acquire_2d(extent, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);

  GPU_debug_group_begin("Edge Detection AO/Shadows Capture");
  inst_.manager->submit(capture_ps_, view);
  inst_.manager->submit(filter_ps_, view);
  GPU_debug_group_end();

  ao_shadow_raw_tx_.release();
  ao_shadow_bind_ptr_ = ao_shadow_tx_;
}

void EdgeDetection::render(View &view, int2 extent)
{
  if (!enabled_) {
    return;
  }

  data_.screen = int4(extent.x, extent.y, 0, 0);
  data_.push_update();

  dispatch_size_ = int3(math::divide_ceil(extent, int2(EDGE_DETECTION_GROUP_SIZE)), 1);
  ao_shadow_bind_ptr_ = (need_ao_shadow_ && ao_shadow_tx_.is_valid()) ?
                            static_cast<gpu::Texture *>(ao_shadow_tx_) :
                            static_cast<gpu::Texture *>(dummy_ao_shadow_tx_);

  GPU_debug_group_begin("Edge Detection Outline");

  if (need_decal_albedo_) {
    decal_albedo_tx_.acquire_2d(extent,
                                gpu::TextureFormat::SFLOAT_16_16_16_16,
                                GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE);
    du_core_host::render_decal_albedo(inst_.depsgraph,
                                      view.winmat().base_ptr(),
                                      view.viewmat().base_ptr(),
                                      view.viewinv().base_ptr(),
                                      static_cast<gpu::Texture *>(inst_.render_buffers.depth_tx),
                                      static_cast<gpu::Texture *>(
                                          inst_.render_buffers.prepass_normal_tx),
                                      false,
                                      extent.x,
                                      extent.y,
                                      static_cast<gpu::Texture *>(decal_albedo_tx_));
    decal_albedo_bind_ptr_ = decal_albedo_tx_;
  }
  else {
    decal_albedo_bind_ptr_ = dummy_ao_shadow_tx_;
  }

  inst_.manager->submit(pass_, view);

  if (decal_albedo_tx_.is_valid()) {
    decal_albedo_tx_.release();
  }
  decal_albedo_bind_ptr_ = dummy_ao_shadow_tx_;
  if (ao_shadow_tx_.is_valid()) {
    ao_shadow_tx_.release();
  }
  ao_shadow_bind_ptr_ = dummy_ao_shadow_tx_;

  GPU_debug_group_end();
}

}  // namespace blender::eevee
