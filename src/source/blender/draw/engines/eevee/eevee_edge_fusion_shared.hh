/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Shared code between host and client code-bases for Edge Fusion.
 */

#pragma once

#include "GPU_shader_shared_utils.hh"

#ifndef GPU_SHADER
namespace blender::eevee {
#endif

#define EDGE_FUSION_GROUP_SIZE 8

#define EDGE_FUSION_FLAG_JITTER (1 << 0)
#define EDGE_FUSION_FLAG_INTRA_OBJECT (1 << 1)

struct [[host_shared]] EdgeFusionData {
  /* x: intensity, y: world_radius, z: max_distance, w: max_screen_radius */
  float4 params0;
  /* x: noise_intensity, y: noise_scale, z: shadow_protection, w: contact_crevice */
  float4 params1;
  /* x: intra_normal_threshold, y: intra_depth_threshold, z: compare_split, w: compare_mode */
  float4 params2;
  /* x: sample_count, y: binary_steps, z: flags, w: debug_mode */
  int4 config;
  /* x: extent.x, y: extent.y, z: frame_index, w: unused */
  int4 screen;
};

#ifndef GPU_SHADER
}  // namespace blender::eevee
#endif
