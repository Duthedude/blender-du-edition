/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Shared host/shader structures for Screen Space Ambient Occlusion (SSAO):
 * - Ground Truth (GTAO, Jimenez et al. 2016)
 * - Horizon Based (HBAO+, Bavoil & Sainz 2008)
 * - Hemicube (5-face tangent-space Nusselt / Radiosity Hemicube)
 */

#pragma once

#include "GPU_shader_shared_utils.hh"

#ifndef GPU_SHADER
namespace blender::eevee {
#endif

#define SSAO_GROUP_SIZE 8

#define SSAO_MODE_GROUND_TRUTH 0
#define SSAO_MODE_HBAO_PLUS 1
#define SSAO_MODE_HEMICUBE 2

struct [[host_shared]] SSAOTraceData {
  /* x: radius (m), y: thickness (m), z: angle_bias (rad), w: falloff_power */
  float4 params0;
  /* xy: hiz_uv_scale, z: max_screen_radius_uv, w: normal_bias */
  float4 params1;
  /* x: trace_w, y: trace_h, z: full_w, w: full_h */
  int4 screen;
  /* x: mode (0=GTAO, 1=HBAO+, 2=Hemicube), y: dir_or_ray_count, z: step_count, w: frame_index */
  int4 config;
  /* x: res_scale (1 or 2), yzw: unused */
  int4 extra;
};

#ifndef GPU_SHADER
}  // namespace blender::eevee
#endif
