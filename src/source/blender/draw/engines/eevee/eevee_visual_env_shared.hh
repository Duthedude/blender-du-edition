/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Shared UBO layout between host C++ and BSL compute shaders for Visual Environment
 * (PBS Sky, Expanse v1.7.4 Volumetric Clouds + Cloud Shadows + Reflection Map, and Fog).
 */

#pragma once

#include "GPU_shader_shared_utils.hh"

#ifndef GPU_SHADER
namespace blender::eevee {
#endif

#define VISUAL_ENV_GROUP_SIZE 8
#define VISUAL_ENV_VOL_FOG_TAG_TILE_SIZE 16
#define VISUAL_ENV_CLOUD_SHADOW_RES 512
#define VISUAL_ENV_CLOUD_REFL_W 512
#define VISUAL_ENV_CLOUD_REFL_H 256

#define VE_SHADER_FLAG_VOL_CLOUDS (1 << 0)
#define VE_SHADER_FLAG_FOG_ACTIVE (1 << 1)
#define VE_SHADER_FLAG_FOG_MIST (1 << 2)
#define VE_SHADER_FLAG_FOG_CLAMP_SUN (1 << 3)
#define VE_SHADER_FLAG_FOG_VOLUMETRIC (1 << 4)
#define VE_SHADER_FLAG_FOG_AFFECT_SKY (1 << 5)
#define VE_SHADER_FLAG_PBR_SKY (1 << 6)
#define VE_SHADER_FLAG_PBS_SUN_DISC (1 << 7)
#define VE_SHADER_FLAG_CLOUD_LAYER (1 << 8)
#define VE_SHADER_FLAG_HAS_HISTORY (1 << 9)
#define VE_SHADER_FLAG_RESET_CLOUD_HIST (1 << 10)
#define VE_SHADER_FLAG_VC_REPROJECTION (1 << 11)
#define VE_SHADER_FLAG_VC_CLOUD_SHADOWS (1 << 12)
#define VE_SHADER_FLAG_VC_CIRRUS_LAYER (1 << 13)
#define VE_SHADER_FLAG_VC_INTERACTIVE_DEPTH (1 << 14)
#define VE_SHADER_FLAG_VC_IS_IMAGE_RENDER (1 << 15)
#define VE_SHADER_FLAG_VC_STOCHASTIC_COV (1 << 16)
#define VE_SHADER_FLAG_VC_STOCHASTIC_BASE (1 << 17)
#define VE_SHADER_FLAG_VC_DEFER_COMPOSITE (1 << 18)
#define VE_SHADER_FLAG_VOL_FOG_HAS_HIST (1 << 19)

#define VE_MAX_SUN_LIGHTS 4
#define VE_MAX_CUSTOM_CLOUD_LAYERS 8

#define VE_CL_FLAG_ENABLED (1 << 0)
#define VE_CL_FLAG_CURVED (1 << 1)
#define VE_CL_FLAG_INFINITE_EXTENT (1 << 2)
#define VE_CL_FLAG_SELF_SHADOWING (1 << 3)
#define VE_CL_FLAG_AMBIENT_SHADOWING (1 << 4)
#define VE_CL_FLAG_CAST_SHADOWS (1 << 5)
#define VE_CL_FLAG_USE_OFFSET (1 << 6)
#define VE_CL_FLAG_STOCHASTIC_COV (1 << 7)
#define VE_CL_FLAG_STOCHASTIC_BASE (1 << 8)
#define VE_CL_FLAG_REPROJECTION (1 << 9)

struct [[host_shared]] VisualEnvData {
  /* x: flags, y: vc_steps, z: frame_index, w: width */
  int4 config;
  /* x: height, y: sun_count (0..VE_MAX_SUN_LIGHTS), z: time_sec, w: unused */
  float4 screen_time;
  /* xy: full_size, zw: trace_size for Volumetric Clouds raymarch */
  int4 cloud_screen;
  /* Previous frame view-projection matrix for wind-compensated cloud reprojection. */
  float4x4 history_persmat;
  /* Primary sun (brightest active LA_SUN) for fog inscatter & clouds. */
  /* xyz: direction TO sun (normalized world space), w: sun_energy */
  float4 sun_dir_energy;
  /* xyz: sun_color, w: fog_sun_inscatter */
  float4 sun_color_inscatter;
  /* Up to 4 (VE_MAX_SUN_LIGHTS) active directional lights driving Physically Based Sky. */
  /* xyz: direction TO sun (normalized world space), w: energy */
  float4 sun_dirs_energy[4];
  /* xyz: linear color, w: angular_radius_rad */
  float4 sun_colors_size[4];

  /* xyz: fog_color, w: fog_density */
  float4 fog_color_density;
  /* x: fog_start, y: fog_end, z: fog_max_distance, w: fog_anisotropy */
  float4 fog_dist;
  /* x: fog_base_height, y: fog_max_height, z: mist_falloff(0=quad,1=lin,2=inv_quad), w: unused */
  float4 fog_height;

  /* xyz: custom-sky ambient fill fallback, w: fog_opacity (0..1) */
  float4 fog_sky_ambient_opacity;
  /* x: half_w, y: half_h, z: tag_tiles_x, w: tag_tiles_y */
  float4 vol_fog_screen;

  /* 2D wispy Cloud Layer (EEVEE dome shader + Cycles VE_Clouds node group). */
  /* x: cl_coverage, y: cl_opacity, z: cl_scale, w: cl_softness */
  float4 cl_params0;
  /* x: cl_altitude, y: cl_wind_speed, z: cl_wind_dir, w: unused */
  float4 cl_params1;
  /* xyz: cl_tint, w: 1.0 */
  float4 cl_tint;
  /* xyz: cl_shadow_tint, w: 1.0 */
  float4 cl_shadow_tint;

  /* Expanse v1.7.4 Volumetric Clouds core parameters */
  /* x: vc_coverage, y: vc_density, z: vc_bottom_alt, w: vc_thickness */
  float4 vc_params0;
  /* x: vc_wind_speed, y: vc_wind_dir, z: vc_shape_scale, w: vc_detail_scale */
  float4 vc_params1;
  /* xyz: vc_sun_light, w: vc_preset */
  float4 vc_sun_light;
  /* xyz: vc_ambient_light, w: unused */
  float4 vc_ambient_light;
  /* x: structure_intensity, y: structure_multiply, z: detail_intensity, w: detail_multiply */
  float4 vc_params2;
  /* x: base_warp, y: detail_warp, z: anisotropy, w: silver_intensity */
  float4 vc_params3;
  /* x: silver_spread, y: ms_receptive_field, z: ms_multiplier, w: shadow_persistence */
  float4 vc_params4;
  /* x: cloud_shadow_strength, y: wind_skew, z: cirrus_coverage, w: cirrus_altitude */
  float4 vc_params5;
  /* x: prev_wind_dx, y: prev_wind_dy, z: subres_scale, w: shadow_world_extent */
  float4 vc_reproj;
  /* xyz: shadow_center_world, w: inv_shadow_half_extent */
  float4 vc_shadow_origin;
  /* xyz: shadow_right_axis, w: shadow_active (0 or 1) */
  float4 vc_shadow_right;
  /* xyz: shadow_up_axis, w: unused */
  float4 vc_shadow_up;
  /* 16-entry Expanse Height LUT packed as 8 float4s:
   * entry 2*i = (vc_height_lut[i].x = density, .y = coverage),
   * entry 2*i+1 = (vc_height_lut[i].z = density, .w = coverage). */
  float4 vc_height_lut[8];
  /* Base layer Anti-Tiling controls:
   * antitile0: x=stochastic_scale, y=macro_warp_strength, z=macro_warp_scale, w=rotation_jitter
   * antitile1: x=detail_fade_min, y=detail_fade_max, z=custom_layer_count, w=base_layer_active */
  float4 vc_antitile0;
  float4 vc_antitile1;

  /* Unity 6000.5 HDRP Physically Based Sky precomputed physical coefficients */
  /* x: air_density_mul, y: aerosol_density_opacity, z: ozone_density_mul, w: altitude_m */
  float4 pbs_params0;
  /* x: sun_angular_radius_rad, y: sun_intensity, z: exposure_mul, w: aerosol_anisotropy */
  float4 pbs_params1;
  /* xyz: air_sea_level_extinction, w: air_scale_height_m */
  float4 pbs_air_ext;
  /* xyz: air_sea_level_scattering, w: aerosol_scale_height_m */
  float4 pbs_air_scat;
  /* xyz: aerosol_sea_level_scattering, w: aerosol_sea_level_extinction */
  float4 pbs_aer_scat;
  /* xyz: ozone_sea_level_extinction, w: atmospheric_radius_m */
  float4 pbs_ozone_ext;
  /* xyz: horizon_tint, w: horizon_zenith_shift_power */
  float4 pbs_horizon_tint;
  /* xyz: zenith_tint, w: horizon_zenith_shift_scale */
  float4 pbs_zenith_tint;
  /* xyz: ground_albedo, w: color_saturation */
  float4 pbs_ground_color;
};

/** Per-layer Expanse custom cloud layer UBO (supports Volume, Creative, Proc Plane, Tex Plane). */
struct [[host_shared]] CloudLayerData {
  /* x: type (0=proc_vol, 1=proc_plane, 2=tex_plane, 3=creative_vol), y: flags, z: max_steps, w: slice_idx */
  int4 layer_cfg;
  /* x: altitude, y: thickness, z: extent.x, w: extent.y */
  float4 geom0;
  /* x: attenuation_distance, y: attenuation_bias, z: ramp_up.x, w: ramp_up.y */
  float4 geom1;
  /* x: shape_scale, y: detail_scale, z: plane_tile, w: media_zero_threshold */
  float4 scales;
  /* x: coverage_intensity, y: structure_intensity, z: structure_multiply, w: detail_intensity */
  float4 shape0;
  /* x: detail_multiply, y: base_warp_intensity, z: detail_warp_intensity, w: wind_skew.x */
  float4 shape1;
  /* x: density, y: anisotropy, z: silver_intensity, w: silver_spread */
  float4 lit0;
  /* xyz: extinction_color, w: wind_skew.y */
  float4 ext_col;
  /* xyz: scattering_color, w: light_pollution_dimmer */
  float4 scat_col;
  /* x: amb_h_min, y: amb_h_max, z: amb_s_min, w: amb_s_max */
  float4 amb_range;
  /* x: max_self_shadow_dist, y: shadow_persistence, z: ms_bias, w: ms_receptive_field */
  float4 shadow0;
  /* x: ms_multiplier, y: max_shadow_intensity, z: transmittance_zero_thresh, w: sample_jitter */
  float4 shadow1;
  /* x: stochastic_scale, y: macro_warp_strength, z: macro_warp_scale, w: rotation_jitter */
  float4 antitile0;
  /* x: detail_fade_min, y: detail_fade_max, z: max_flythrough_dist, w: shadow_sample_jitter */
  float4 antitile1;
  /* x: cov_tile, y: base_tile, z: struct_tile, w: detail_tile */
  float4 slot_tiles0;
  /* x: base_warp_tile, y: detail_warp_tile, z: max_consec_zero, w: reproj_frames */
  float4 slot_tiles1;
  /* Precomputed world drift (offset or velocity * time_sec) for all 6 slots; w unused. */
  float4 slot_drift[6];
  /* 16-entry Height LUT from layer's density_curve & coverage_curve. */
  float4 height_lut[8];
};

#ifndef GPU_SHADER
}  // namespace blender::eevee
#endif
