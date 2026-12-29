/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Shared host/shader structures for Hardware Ray-Traced Shadows (RT Shadows).
 */

#pragma once

#include "GPU_shader_shared_utils.hh"

#ifndef GPU_SHADER
namespace blender::eevee {
#endif

#define RTS_AFFECT_SUN (1 << 0)
#define RTS_AFFECT_PUNCTUAL (1 << 1)
#define RTS_AFFECT_AREA (1 << 2)

#define RTS_FLAG_DENOISE (1 << 0)
#define RTS_FLAG_TEMPORAL (1 << 1)
#define RTS_FLAG_VALID_HISTORY (1 << 2)
#define RTS_FLAG_CULL_BACKFACES (1 << 3)
#define RTS_FLAG_WRITE_LIN_DEPTH (1 << 4)
#define RTS_FLAG_PROGRESSIVE (1 << 5)
#define RTS_FLAG_STATIC_CAMERA (1 << 6)

struct [[host_shared]] RTShadowsData {
  float4x4 history_persmat;
  /* x: source_radius_scale, y: normal_bias, z: max_distance, w: denoiser_radius */
  float4 params0;
  /* x: history_blend, yzw: unused */
  float4 params1;
  /* x: full_w, y: full_h, z: frame_index, w: progressive_count */
  int4 screen;
  /* x: sample_count, y: affect_mask, z: flags, w: unused */
  int4 config;
};

#ifndef GPU_SHADER
}  // namespace blender::eevee
#endif
