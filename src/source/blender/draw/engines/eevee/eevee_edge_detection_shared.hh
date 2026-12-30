/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Shared code between host and client code-bases for Edge Detection Outline (Roberts Cross / Sobel / Scharr).
 */

#pragma once

#include "GPU_shader_shared_utils.hh"

#ifndef GPU_SHADER
namespace blender::eevee {
#endif

#define EDGE_DETECTION_GROUP_SIZE 8

#define EDGE_DETECTION_FLAG_EXCLUDE_SKYBOX (1 << 0)
#define EDGE_DETECTION_FLAG_SCALE_WITH_RES (1 << 1)
#define EDGE_DETECTION_FLAG_SHOW_DECAL_ALBEDO (1 << 2)
#define EDGE_DETECTION_FLAG_USE_AO (1 << 3)
#define EDGE_DETECTION_FLAG_USE_SHADOWS (1 << 4)
#define EDGE_DETECTION_FLAG_USE_SHADOW_EDGES (1 << 5)
#define EDGE_DETECTION_FLAG_EXT_AO_VALID (1 << 6)
#define EDGE_DETECTION_FLAG_USE_RTDI (1 << 7)
#define EDGE_DETECTION_FLAG_USE_RTS (1 << 8)

#define EDGE_DETECTION_BLEND_OVERLAY 0
#define EDGE_DETECTION_BLEND_MULTIPLY 1
#define EDGE_DETECTION_BLEND_REPLACE 2

#define EDGE_DETECTION_KERNEL_ROBERTS 0
#define EDGE_DETECTION_KERNEL_SOBEL 1
#define EDGE_DETECTION_KERNEL_SCHARR 2

#define EDGE_DETECTION_SHADOW_SOFT 0
#define EDGE_DETECTION_SHADOW_CEL_1 1
#define EDGE_DETECTION_SHADOW_CEL_2 2
#define EDGE_DETECTION_SHADOW_CEL_3 3

struct [[host_shared]] EdgeDetectionData {
  /* x: intensity, y: contour_thickness, z: depth_threshold, w: depth_view_angle_comp */
  float4 silhouette0;
  /* x: depth_edge_strength, y: sky_edge_thickness, z: detail_thickness, w: normal_threshold */
  float4 silhouette1;
  /* x: normal_edge_strength, y: detail_intensity, z: edge_softness, w: background_opacity */
  float4 crease0;
  /* x: fade_start, y: fade_end, z: edge_jitter, w: edge_noise_scale */
  float4 fade_noise;
  /* x: edge_noise_cutout, y: reference_resolution, z: decal_albedo_opacity, w: unused */
  float4 misc;
  /* x: depth_remap_min, y: depth_remap_max, z: normal_remap_min, w: normal_remap_max */
  float4 remap;
  /* rgb: edge_color */
  float4 edge_color;
  /* rgb: detail_color */
  float4 detail_color;
  /* rgb: background_color */
  float4 background_color;
  /* x: blend_mode, y: kernel, z: flags, w: shadow_mode */
  int4 config;
  /* x: extent.x, y: extent.y, z: unused, w: unused */
  int4 screen;
  /* x: ao_opacity, y: ao_power, z: ao_radius, w: unused */
  float4 ao_params;
  /* rgb: ao_color */
  float4 ao_color;
  /* x: shadow_opacity, y: shadow_threshold, z: shadow_softness, w: unused */
  float4 shadow_params;
  /* rgb: shadow_color */
  float4 shadow_color;
  /* x: shadow_edge_thickness, y: shadow_edge_threshold, z: shadow_edge_strength, w: unused */
  float4 shadow_edge_params;
  /* rgb: shadow_edge_color */
  float4 shadow_edge_color;
};

#ifndef GPU_SHADER
}  // namespace blender::eevee
#endif
