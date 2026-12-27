/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Shared UBO layout between host C++ and BSL compute shaders for:
 * - Performance Volumetric Light (Sun, Point, Spot [Cone/Box/Pyramid], Area [Rect/Ellipse])
 * - Local Volumetric Fog (Box / Sphere, Beer-Lambert transmittance, 3D turbulence, Sun + Local
 *   light scattering with EEVEE Virtual Shadow Maps)
 */

#pragma once

#include "GPU_shader_shared_utils.hh"

#ifndef GPU_SHADER
namespace blender::eevee {
#endif

#define PERF_VOLUMETRIC_GROUP_SIZE 8
#define PERF_VOLUMETRIC_TAG_TILE_SIZE 16

#define PV_MAX_LIGHTS 16
#define PV_VECS_PER_LIGHT 8
#define PV_MAX_FOGS 16
#define PV_VECS_PER_FOG 8

#define PV_LIGHT_SUN 0
#define PV_LIGHT_POINT 1
#define PV_LIGHT_SPOT 2
#define PV_LIGHT_AREA_RECT 3
#define PV_LIGHT_AREA_ELLIPSE 4

#define PV_SPOT_CONE 0
#define PV_SPOT_BOX 1
#define PV_SPOT_PYRAMID 2

#define PV_FOG_BOX 0
#define PV_FOG_SPHERE 1

struct [[host_shared]] PerfVolumetricData {
  /* x: light_count, y: fog_count, z: frame_index, w: width */
  int4 counts;
  /* x: height, y: time_sec, z: tag_tiles_x, w: tag_tiles_y */
  float4 screen_time;
  /* x: has_sun (0/1), y: int(sun_resource_id), z: sun_has_shadow (0/1), w: unused */
  int4 sun_meta;
  /* xyz: direction TO sun (normalized world space), w: unused */
  float4 sun_dir;
  /* xyz: linear sun color * normalized scatter power, w: unused */
  float4 sun_color;
  /* Padding to keep 16-byte / mat4 friendliness */
  float4 _pad_hdr;

  /* 16 lights * 8 float4 = 128 float4:
   * [b+0]: position_ws.xyz, range
   * [b+1]: direction_ws.xyz (beam travel direction = -Z of Blender light), total_intensity
   * [b+2]: color.rgb, float(light_type)
   * [b+3]: param_a (cos_outer or tan_half_spread), param_b (cos_inner or half_w0), anisotropy, depth_softness
   * [b+4]: noise_strength, noise_scale, noise_speed, float(sample_count)
   * [b+5]: fade_distance, shadow_dimmer, shadows_enabled (0/1), intBitsToFloat(resource_id)
   * [b+6]: right_ws.xyz (pre-scaled for Spot Cone/Box/Pyramid; unit X for Area), float(spot_shape)
   * [b+7]: up_ws.xyz (pre-scaled for Spot Cone/Box/Pyramid; unit Y for Area), half_h0
   */
  float4 light_params[128];

  /* 16 fog volumes * 8 float4 = 128 float4:
   * [b+0]: center_ws.xyz, float(shape: 0=Box, 1=Sphere)
   * [b+1]: right_ws.xyz (unit local X), half_size.x
   * [b+2]: forward_ws.xyz (unit local Y), half_size.y
   * [b+3]: up_ws.xyz (unit local Z = height axis), half_size.z
   * [b+4]: albedo.rgb, density
   * [b+5]: blend_distance, height_falloff, depth_softness, ambient_intensity
   * [b+6]: noise_strength, noise_scale, noise_speed, float(sample_count)
   * [b+7]: sun_intensity, anisotropy, shadow_dimmer (0 if shadows off), local_light_intensity (0 if local off)
   */
  float4 fog_params[128];
};

#ifndef GPU_SHADER
BLI_STATIC_ASSERT_ALIGN(PerfVolumetricData, 16)
}  // namespace blender::eevee
#endif
