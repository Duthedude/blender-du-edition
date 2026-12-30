/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Vertex stage for live Shader-Editor Decal Projector box rendering.
 */

#pragma once

#include "eevee_deferred_decal_lib.bsl.hh"
#include "eevee_surf_common.bsl.hh"

namespace eevee {

[[vertex]] [[clip_control]] void geom_decal(
    [[resource_table]] const Uniform &uni,
    [[resource_table]] const draw::View &views,
    [[resource_table]] const deferred::decal::DecalLivePass &srt,
    [[out]] VertOutCommon &interp,
    [[vertex_id]] const int vert_id,
    [[position]] float4 &out_position)
{
  const DecalGPUData d = uni.decal_buf[srt.decal_idx];
  const ViewMatrices view = views.get(0);
  out_position = deferred::decal::decal_box_project_vertex(d, vert_id, view);
  interp.P = float3(0.0f);
  interp.N = float3(0.0f, 0.0f, 1.0f);
  interp.resource_id_raw = 0u;
  interp.disp_inward = 0.0f;
}

}  // namespace eevee
