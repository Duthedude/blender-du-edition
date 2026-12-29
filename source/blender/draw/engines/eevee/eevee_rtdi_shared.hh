/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Shared host/shader structures for Hardware Ray-Traced Direct Illumination (RTDI).
 */

#pragma once

#include "GPU_shader_shared_utils.hh"

#ifndef GPU_SHADER
namespace blender::eevee {
#endif

#define RTDI_FLAG_DENOISE (1 << 0)
#define RTDI_FLAG_TEMPORAL (1 << 1)
#define RTDI_FLAG_VALID_HISTORY (1 << 2)
#define RTDI_FLAG_CULL_BACKFACES (1 << 3)
#define RTDI_FLAG_WRITE_LIN_DEPTH (1 << 4)
#define RTDI_FLAG_EMISSIVE_LIGHTS (1 << 5)
#define RTDI_FLAG_PROGRESSIVE (1 << 6)
#define RTDI_FLAG_STATIC_CAMERA (1 << 7)
#define RTDI_FLAG_RESTIR (1 << 8)
#define RTDI_FLAG_RESTIR_VALID_HIST (1 << 9)
#define RTDI_FLAG_SCENE_DYNAMIC (1 << 10)
#define RTDI_FLAG_FINAL_PASS (1 << 11)
#define RTDI_FLAG_BYPASS_DENOISE (1 << 12)

struct [[host_shared]] RTDIData {
  float4x4 history_persmat;
  /* x: intensity, y: max_distance, z: normal_bias, w: radius_scale */
  float4 params0;
  /* x: denoiser_radius, y: history_blend, z: emissive_strength_scale, w: clamp_value */
  float4 params1;
  /* x: trace_w, y: trace_h, z: full_w, w: full_h */
  int4 screen;
  /* x: sample_count, y: emissive_samples, z: frame_index, w: flags */
  int4 config;
  /* x: res_scale (1 or 2), y: emissive_tri_count, z: progressive_count, w: svgf_step_size */
  int4 extra;
};

#ifndef GPU_SHADER
}  // namespace blender::eevee
#endif
