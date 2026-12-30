/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Shared host/shader structures for Hardware Ray-Traced Global Illumination (RTGI).
 */

#pragma once

#include "GPU_shader_shared_utils.hh"

#ifndef GPU_SHADER
namespace blender::eevee {
#endif

#define RTGI_MODE_PERFORMANCE 0
#define RTGI_MODE_QUALITY 1
#define RTGI_MODE_MIXED 2

#define RTGI_FLAG_DENOISE (1 << 0)
#define RTGI_FLAG_TEMPORAL (1 << 1)
#define RTGI_FLAG_VALID_HISTORY (1 << 2)
#define RTGI_FLAG_CULL_BACKFACES (1 << 3)
#define RTGI_FLAG_PROGRESSIVE (1 << 4)
#define RTGI_FLAG_SECOND_PASS (1 << 5)
#define RTGI_FLAG_WRITE_LIN_DEPTH (1 << 6)
#define RTGI_FLAG_STATIC_CAMERA (1 << 7)
#define RTGI_FLAG_SKIP_BOUNCE0_EMISSIVE (1 << 8)
#define RTGI_FLAG_VALID_FEEDBACK (1 << 9)
#define RTGI_FLAG_RESTIR (1 << 10)
#define RTGI_FLAG_RESTIR_VALID_HIST (1 << 11)
#define RTGI_FLAG_FINAL_PASS (1 << 12)
#define RTGI_FLAG_BYPASS_DENOISE (1 << 13)
#define RTGI_FLAG_SCENE_DYNAMIC (1 << 14)

struct [[host_shared]] RTGIData {
  float4x4 history_persmat;
  /* x: intensity, y: max_length, z: clamp_value, w: denoiser_radius */
  float4 params0;
  /* x: normal_bias, y: history_blend, z: ambient_probe_dimmer, w: step_scale */
  float4 params1;
  /* x: trace_w, y: trace_h, z: full_w, w: full_h */
  int4 screen;
  /* x: mode, y: sample_count, z: frame_index, w: flags */
  int4 config;
  /* x: res_scale (1 or 2), y: max_bounces, z: progressive_count, w: svgf_step_size */
  int4 extra;
};

#ifndef GPU_SHADER
}  // namespace blender::eevee
#endif
