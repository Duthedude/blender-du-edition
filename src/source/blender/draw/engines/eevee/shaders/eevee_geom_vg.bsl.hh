/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Vertex stage for 16x16 tile-binned native GPUMaterial Virtual Geometry (Nanite) shading.
 */

#pragma once

#include "eevee_surf_common.bsl.hh"
#include "eevee_vg_deferred_lib.bsl.hh"

namespace eevee {

[[vertex]] [[clip_control]] void geom_vg(
    [[resource_table]] const vg::VGDeferredPass &vg_srt,
    [[out]] VertOutCommon &interp,
    [[vertex_id]] const int vert_id,
    [[instance_index]] const int inst_idx,
    [[position]] float4 &out_position)
{
  uint packed_tile = vg_srt.mat_tiles_buf[inst_idx];
  uint tx = packed_tile & 0xFFFFu;
  uint ty = (packed_tile >> 16u) & 0xFFFFu;

  float2 corner = float2((vert_id == 1 || vert_id == 2 || vert_id == 4) ? 1.0f : 0.0f,
                         (vert_id == 2 || vert_id == 4 || vert_id == 5) ? 1.0f : 0.0f);
  float2 px = (float2(float(tx), float(ty)) + corner) * 16.0f;
  float2 ndc = (px * vg_srt.vg_u.screen_params.zw) * 2.0f - 1.0f;
  out_position = float4(ndc, 0.5f, 1.0f);

  interp.P = float3(0.0f);
  interp.N = float3(0.0f, 0.0f, 1.0f);
  interp.resource_id_raw = 0u;
  interp.disp_inward = 0.0f;
}

}  // namespace eevee
