/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Shared host/shader structures for Hardware Ray-Traced Ambient Occlusion (RTAO).
 */

#pragma once

#include "GPU_shader_shared_utils.hh"

#ifndef GPU_SHADER
namespace blender::eevee {
#endif

#define RTAO_GROUP_SIZE 8

#define RTAO_FLAG_DENOISE (1 << 0)
#define RTAO_FLAG_TEMPORAL (1 << 1)
#define RTAO_FLAG_VALID_HISTORY (1 << 2)
#define RTAO_FLAG_CULL_BACKFACES (1 << 3)
#define RTAO_FLAG_WRITE_AO_PASS (1 << 4)
#define RTAO_FLAG_WRITE_LIN_DEPTH (1 << 5)
#define RTAO_FLAG_FINAL_PASS (1 << 6)
#define RTAO_FLAG_STATIC_CAMERA (1 << 7)
#define RTAO_FLAG_DIRECT_MICRO_ONLY (1 << 8)
#define RTAO_FLAG_PROGRESSIVE (1 << 9)
#define RTAO_FLAG_RAW_DEBUG (1 << 10)

struct [[host_shared]] RTAOData {
  float4x4 history_persmat;
  /* x: intensity, y: max_length, z: normal_bias, w: falloff_power */
  float4 params0;
  /* x: denoiser_radius, y: direct_strength, z: specular_strength, w: history_blend */
  float4 params1;
  /* x: trace_w, y: trace_h, z: full_w, w: full_h */
  int4 screen;
  /* x: sample_count, y: frame_index, z: flags, w: res_scale (1 or 2) */
  int4 config;
  /* x: ao_render_pass_id, y: svgf_step_size (0 = finalize only), zw: unused */
  int4 pass_ids;
};

#ifndef GPU_SHADER
}  // namespace blender::eevee
#endif
