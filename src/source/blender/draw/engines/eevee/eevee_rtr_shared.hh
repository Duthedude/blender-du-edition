/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Shared host/shader structures for Hardware Ray-Traced Reflections (RTR).
 */

#pragma once

#include "GPU_shader_shared_utils.hh"

#ifndef GPU_SHADER
namespace blender::eevee {
#endif

#define RTR_MODE_MIXED 0
#define RTR_MODE_PERFORMANCE 1
#define RTR_MODE_QUALITY 2

#define RTR_FLAG_DENOISE (1 << 0)
#define RTR_FLAG_TEMPORAL (1 << 1)
#define RTR_FLAG_VALID_HISTORY (1 << 2)
#define RTR_FLAG_CULL_BACKFACES (1 << 3)
#define RTR_FLAG_PROGRESSIVE (1 << 4)
#define RTR_FLAG_WRITE_LIN_DEPTH (1 << 5)
#define RTR_FLAG_VALID_FEEDBACK (1 << 6)
#define RTR_FLAG_USE_RTAO (1 << 7)
#define RTR_FLAG_USE_RTGI (1 << 8)
#define RTR_FLAG_STATIC_CAMERA (1 << 9)
#define RTR_FLAG_RESTIR (1 << 10)
#define RTR_FLAG_RESTIR_VALID_HIST (1 << 11)
#define RTR_FLAG_FINAL_PASS (1 << 12)
#define RTR_FLAG_USE_RTDI (1 << 13)
#define RTR_FLAG_USE_RTDI_EMISSIVE (1 << 14)
#define RTR_FLAG_SCENE_DYNAMIC (1 << 15)
#define RTR_FLAG_BYPASS_DENOISE (1 << 16)

struct [[host_shared]] RTRData {
  float4x4 history_persmat;
  /* x: intensity, y: max_roughness, z: max_length, w: clamp_value */
  float4 params0;
  /* x: denoiser_radius, y: normal_bias, z: history_blend, w: ambient_probe_dimmer */
  float4 params1;
  /* x: rtao_intensity, y: rtao_max_length, z: rtao_falloff_power, w: rtao_direct_str */
  float4 rtao_params;
  /* x: rtgi_intensity, y: rtgi_max_length, z: rtgi_ambient_dimmer, w: rtao_spec_str */
  float4 rtgi_params;
  /* x: rtdi_intensity, y: rtdi_max_distance, z: rtdi_clamp_value, w: rtdi_emissive_scale */
  float4 rtdi_params;
  /* x: emissive_tri_count, y: emissive_samples, z: 0, w: 0 */
  int4 rtdi_config;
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
