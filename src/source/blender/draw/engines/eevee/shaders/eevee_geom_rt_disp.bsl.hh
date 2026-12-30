/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Vertex stage for GPU shader displacement capture into a Hardware RT BLAS vertex buffer.
 * Evaluates the exact same nodetree_displacement() graph as eevee_geom_mesh.bsl.hh, converts
 * the world-space displacement back to local space via model_inverse, and writes 12-byte-packed
 * float3 positions directly into a VKVertexBuffer bound as a storage buffer.
 */

#pragma once

#include "draw_model.bsl.hh"
#include "eevee_attributes_mesh_lib.bsl.hh" /* IWYU pragma: export */
#include "eevee_defines.hh"
#include "eevee_nodetree_vert_lib.bsl.hh"
#include "eevee_pipeline.bsl.hh"
#include "eevee_surf_common.bsl.hh"

namespace eevee {

struct GeomRTDispVertIn {
  [[attribute(0)]] float3 pos;
  [[attribute(1)]] float3 nor;
};

struct RTDispOut {
  /* Linear float[] matches VKVertexBuffer R32G32B32_SFLOAT 12-byte stride (never float3[]!). */
  [[storage(RT_DISP_OUT_BUF_SLOT, write)]] float (&out_disp_pos)[];
  [[push_constant]] const uint rt_disp_vert_count;
};

[[vertex]] [[clip_control]] void geom_rt_disp(
    [[resource_table]] KernelGlobals &kg,
    [[resource_table]] const PipelineConstants &pipe,
    [[resource_table]] const Uniform &uni,
    [[resource_table]] RTDispOut &rt_disp,
    [[instance_index]] const int inst_index,
    [[resource_table]] const draw::View &views,
    [[resource_table]] const draw::Model &models,
    [[resource_table]] const draw::Infos &infos,
    [[resource_table]] const draw::Resource &res_id,
    [[in]] const GeomRTDispVertIn &vert_in,
    [[out]] VertOutCommon &interp,
    [[vertex_id]] const int vert_id,
    [[position]] float4 &out_position)
{
  draw::ID id = res_id.get(inst_index);
  uint resource_id = id.resource_id<1>();

  const ViewMatrices view = views.get(0);
  const ObjectMatrices obj = models.get(resource_id);

  init_interface(interp, id.raw_id);

  interp.P = obj.point_object_to_world(vert_in.pos);
  interp.N = safe_normalize(obj.normal_object_to_world(vert_in.nor));

  ObjectInfos ob_infos = infos.get(resource_id);
  float3 lP_orco = vert_in.pos * ob_infos.orco_mul + ob_infos.orco_add;

  ShadingData sd = init_globals(pipe, uni, interp, view, true, float4(0));
  init_globals_mesh(interp, sd, float3(0.0f));

  attrib_load(MeshVertex{vert_in.pos, to_float3x3(obj.model_inverse), lP_orco});

  float3 disp_ws = nodetree_displacement(kg, sd);
  float3 disp_ls = to_float3x3(obj.model_inverse) * disp_ws;
  float3 final_ls = vert_in.pos + disp_ls;
  if (any(isnan(final_ls)) || any(isinf(final_ls))) {
    final_ls = vert_in.pos;
  }

  if (vert_id >= 0 && uint(vert_id) < rt_disp.rt_disp_vert_count) {
    uint base = uint(vert_id) * 3u;
    rt_disp.out_disp_pos[base + 0u] = final_ls.x;
    rt_disp.out_disp_pos[base + 1u] = final_ls.y;
    rt_disp.out_disp_pos[base + 2u] = final_ls.z;
  }

  /* Clip outside NDC [-1, 1] so zero fragments rasterize. */
  out_position = float4(-2.0f, -2.0f, 0.0f, 1.0f);
}

}  // namespace eevee
