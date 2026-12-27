/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup draw
 *
 * Lightweight GPU aux prepass for Cycles viewport (Reverse-Z depth, World Normal, Object ID)
 * and Cycles F12 linear-ray-depth -> Reverse-Z Depth2D converter.
 */

#pragma once

#include "draw_defines.hh"
#include "draw_model.bsl.hh"
#include "draw_view.bsl.hh"
#include "gpu_shader_compat.hh"

namespace draw::external_aux {

struct MeshVertIn {
  [[attribute(0)]] float3 pos;
  [[attribute(1)]] float3 nor;
};

struct MeshVertOut {
  [[smooth]] float3 normal_ws;
  [[flat]] uint object_id;
};

struct MeshFragOut {
  [[frag_color(0)]] float4 out_normal;
  [[frag_color(1)]] uint out_id;
};

[[vertex]] void aux_mesh_vert([[resource_table]] draw::View &views,
                              [[resource_table]] draw::Model &models,
                              [[resource_table]] draw::Resource &resources,
                              [[instance_index]] const int inst_id,
                              [[in]] const MeshVertIn &v_in,
                              [[out]] MeshVertOut &v_out,
                              [[position]] float4 &out_position)
{
  draw::ID id = resources.get(inst_id);
  ViewMatrices view = views.get(id.view_id<1>());
  uint res_id = id.resource_id<1>();
  ObjectMatrices obj = models.get(res_id);

  float3 world_pos = obj.point_object_to_world(v_in.pos);
  float4 hs = view.point_world_to_homogenous(world_pos);
  /* Reverse-Z to match EEVEE (1.0 near -> 0.0 far). */
  hs.z = -hs.z;
  out_position = hs;

  float3 n_ws = obj.normal_object_to_world(v_in.nor);
  float len_sq = dot(n_ws, n_ws);
  v_out.normal_ws = (len_sq > 1e-12f) ? (n_ws * inversesqrt(len_sq)) : float3(0.0f, 0.0f, 1.0f);
  v_out.object_id = (res_id & 0xFFFFu) + 1u;
}

[[fragment]] void aux_mesh_frag([[in]] const MeshVertOut &v_out, [[out]] MeshFragOut &frag_out)
{
  float3 n = v_out.normal_ws;
  float len_sq = dot(n, n);
  n = (len_sq > 1e-12f) ? (n * inversesqrt(len_sq)) : float3(0.0f, 0.0f, 1.0f);
  frag_out.out_normal = float4(n * 0.5f + 0.5f, 1.0f);
  frag_out.out_id = v_out.object_id;
}

struct DepthToRevZUniforms {
  float4x4 winmat;
  float4x4 wininv;
  float4x4 viewmat;
  float4x4 viewinv;
  float4 cam_pos;
  int4 size_flags; /* xy: size */
};

struct DepthToRevZResources {
  [[uniform(0)]] const DepthToRevZUniforms &params;
  [[sampler(0)]] sampler2D depth_in_tx;
};

struct FullscreenVertOut {
  [[smooth]] float2 uv;
};

[[vertex]] void depth_revz_vert([[vertex_id]] const int vid,
                                [[out]] FullscreenVertOut &v_out,
                                [[position]] float4 &out_position)
{
  float x = -1.0f + float((vid & 1) << 2);
  float y = -1.0f + float((vid & 2) << 1);
  v_out.uv = float2(x, y) * 0.5f + 0.5f;
  out_position = float4(x, y, 0.0f, 1.0f);
}

[[fragment]] void depth_revz_frag([[resource_table]] const DepthToRevZResources &srt,
                                  [[in]] const FullscreenVertOut &v_out,
                                  [[frag_depth(any)]] float &out_depth)
{
  int2 sz = max(srt.params.size_flags.xy, int2(1));
  int2 pc = clamp(int2(v_out.uv * float2(sz)), int2(0), sz - int2(1));
  float dist = texelFetch(srt.depth_in_tx, pc, 0).r;
  if (dist >= 1e9f || dist <= 0.0f || !(dist == dist)) {
    out_depth = 0.0f;
    return;
  }

  float d_rev = 0.0f;
  if (srt.params.winmat[3][3] == 0.0f) {
    /* Perspective: reconstruct world ray direction from screen UV. */
    float2 ndc = (float2(pc) + 0.5f) / float2(sz) * 2.0f - 1.0f;
    float4 vfar = srt.params.wininv * float4(ndc, 1.0f, 1.0f);
    float3 vdir = vfar.xyz / max(abs(vfar.w), 1e-6f);
    float3 wfar = (srt.params.viewinv * float4(vdir, 0.0f)).xyz;
    float3 wdir = normalize(wfar);
    float3 wp = srt.params.cam_pos.xyz + wdir * dist;
    float4 vp = srt.params.viewmat * float4(wp, 1.0f);
    float4 clip = srt.params.winmat * vp;
    float d_std = (clip.z / max(abs(clip.w), 1e-6f)) * 0.5f + 0.5f;
    d_rev = clamp(1.0f - d_std, 1e-7f, 1.0f);
  }
  else {
    /* Orthographic: ray distance equals camera-space -Z. */
    float4 clip = srt.params.winmat * float4(0.0f, 0.0f, -dist, 1.0f);
    float d_std = (clip.z / max(abs(clip.w), 1e-6f)) * 0.5f + 0.5f;
    d_rev = clamp(1.0f - d_std, 1e-7f, 1.0f);
  }
  out_depth = d_rev;
}

}  // namespace draw::external_aux

PipelineGraphic draw_external_aux_prepass(draw::external_aux::aux_mesh_vert,
                                          draw::external_aux::aux_mesh_frag);

PipelineGraphic draw_external_depth_to_revz(draw::external_aux::depth_revz_vert,
                                            draw::external_aux::depth_revz_frag);
