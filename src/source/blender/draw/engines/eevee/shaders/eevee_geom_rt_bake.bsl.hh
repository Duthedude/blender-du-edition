/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Fullscreen triangle vertex stage for GPU Shader Editor material baking (MAT_PIPE_RT_BAKE).
 */

#pragma once

#include "eevee_surf_common.bsl.hh"

namespace eevee {

[[vertex]] [[clip_control]] void geom_rt_bake([[out]] VertOutCommon &interp,
                                              [[vertex_id]] const int vert_id,
                                              [[position]] float4 &out_position)
{
  float2 uv = float2((vert_id == 1) ? 2.0f : 0.0f, (vert_id == 2) ? 2.0f : 0.0f);
  out_position = float4(uv * 2.0f - 1.0f, 0.5f, 1.0f);
  interp.P = float3(uv, 0.0f);
  interp.N = float3(0.0f, 0.0f, 1.0f);
  interp.resource_id_raw = 0u;
  interp.disp_inward = 0.0f;
}

}  // namespace eevee
