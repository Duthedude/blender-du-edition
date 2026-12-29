/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Shared host/shader structures for AAA Screen Space Reflections (SSR):
 * - ReSTIR Stochastic (Dual Min-Z Hi-Z DDA + GGX VNDF + Specular ReSTIR + SVGF)
 * - Frostbite Cone-Reuse (9-tap BRDF hit-point reuse + Karis prefiltered mip cone)
 * - Performance (Fast 1-SPP Dual Min-Z Hi-Z DDA + Virtual Temporal + SVGF)
 */

#pragma once

#include "GPU_shader_shared_utils.hh"

#ifndef GPU_SHADER
namespace blender::eevee {
#endif

#define SSR_GROUP_SIZE 8
#define SSR_MIN_HIZ_MIPS 6
#define SSR_SCENE_COLOR_MIPS 5

#define SSR_MODE_RESTIR 0
#define SSR_MODE_FROSTBITE 1
#define SSR_MODE_PERFORMANCE 2

#define SSR_FLAG_DENOISE (1 << 0)
#define SSR_FLAG_TEMPORAL (1 << 1)
#define SSR_FLAG_VALID_HISTORY (1 << 2)
#define SSR_FLAG_PROGRESSIVE (1 << 3)
#define SSR_FLAG_STATIC_CAMERA (1 << 4)
#define SSR_FLAG_VALID_SCENE_COLOR (1 << 5)
#define SSR_FLAG_MULTI_BOUNCE (1 << 6)
#define SSR_FLAG_REFLECT_SKY (1 << 7)
#define SSR_FLAG_RESTIR_VALID_HIST (1 << 8)
#define SSR_FLAG_USE_SPLIT_RADIANCE (1 << 9)
#define SSR_FLAG_RAW_DEBUG (1 << 10)
#define SSR_FLAG_DEBUG_HIT_MASK (1 << 11)
#define SSR_FLAG_DEBUG_HIT_DIST (1 << 12)
#define SSR_FLAG_FINAL_PASS (1 << 13)

struct [[host_shared]] SSRData {
  /* Previous frame unjittered view-projection matrix for temporal & ReSTIR reprojection. */
  float4x4 history_persmat;
  /* View-projection matrix of captured prev_scene_color_tx_. */
  float4x4 prev_scene_persmat;
  /* View matrix of captured prev_scene_color_tx_ for exact linear-depth occlusion test. */
  float4x4 prev_scene_viewmat;
  /* x: intensity, y: max_roughness, z: max_distance, w: thickness */
  float4 params0;
  /* x: denoiser_radius, y: normal_bias, z: edge_fade, w: clamp_value */
  float4 params1;
  /* x: ambient_probe_dimmer, y: history_blend, z: spec_probe_bend, w: _pad1 */
  float4 params2;
  /* x: trace_w, y: trace_h, z: full_w, w: full_h */
  int4 screen;
  /* x: mode, y: sample_count, z: max_steps, w: flags */
  int4 config;
  /* x: res_scale, y: frame_index, z: max_accum_samples, w: svgf_step_size */
  int4 extra;
  /* x: min_hiz_mip0_w, y: min_hiz_mip0_h, z: progressive_count, w: _pad2 */
  int4 hiz_info;
};

#ifndef GPU_SHADER
}  // namespace blender::eevee
#endif
