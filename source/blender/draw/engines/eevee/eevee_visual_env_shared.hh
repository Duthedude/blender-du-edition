/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Shared UBO layout between host C++ and BSL compute shaders for Visual Environment
 * (Volumetric Clouds raymarcher and screen-space Fog / Linear Fog).
 */

#pragma once

#include "GPU_shader_shared_utils.hh"

#ifndef GPU_SHADER
namespace blender::eevee {
#endif

#define VISUAL_ENV_GROUP_SIZE 8

#define VE_SHADER_FLAG_VOL_CLOUDS (1 << 0)
#define VE_SHADER_FLAG_FOG_ACTIVE (1 << 1)
#define VE_SHADER_FLAG_FOG_MIST (1 << 2)
#define VE_SHADER_FLAG_FOG_CLAMP_SUN (1 << 3)
#define VE_SHADER_FLAG_LFOG_ACTIVE (1 << 4)
#define VE_SHADER_FLAG_LFOG_AFFECT_SKY (1 << 5)
#define VE_SHADER_FLAG_PBR_SKY (1 << 6)
#define VE_SHADER_FLAG_PBS_SUN_DISC (1 << 7)
#define VE_SHADER_FLAG_CLOUD_LAYER (1 << 8)
#define VE_SHADER_FLAG_HAS_HISTORY (1 << 9)
#define VE_SHADER_FLAG_RESET_CLOUD_HIST (1 << 10)

#define VE_MAX_SUN_LIGHTS 4

struct [[host_shared]] VisualEnvData {
  /* x: flags, y: vc_steps, z: frame_index, w: width */
  int4 config;
  /* x: height, y: sun_count (0..VE_MAX_SUN_LIGHTS), z: time_sec, w: unused */
  float4 screen_time;
  /* xy: full_size, zw: half_size for half-res Volumetric Clouds raymarch */
  int4 cloud_screen;
  /* Previous frame view-projection matrix for infinite-distance cloud reprojection. */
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

  /* xyz: lfog_color, w: lfog_opacity */
  float4 lfog_color_opacity;
  /* x: lfog_start, y: lfog_end, zw: unused */
  float4 lfog_dist;

  /* 2D wispy Cloud Layer (EEVEE dome shader + Cycles VE_Clouds node group). */
  /* x: cl_coverage, y: cl_opacity, z: cl_scale, w: cl_softness */
  float4 cl_params0;
  /* x: cl_altitude, y: cl_wind_speed, z: cl_wind_dir, w: unused */
  float4 cl_params1;
  /* xyz: cl_tint, w: 1.0 */
  float4 cl_tint;
  /* xyz: cl_shadow_tint, w: 1.0 */
  float4 cl_shadow_tint;

  /* x: vc_coverage, y: vc_density, z: vc_bottom_alt, w: vc_thickness */
  float4 vc_params0;
  /* x: vc_wind_speed, y: vc_wind_dir, z: vc_shape_scale, w: vc_detail_scale */
  float4 vc_params1;
  /* xyz: vc_sun_light, w: unused */
  float4 vc_sun_light;
  /* xyz: vc_ambient_light, w: unused */
  float4 vc_ambient_light;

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

#ifndef GPU_SHADER
}  // namespace blender::eevee
#endif
