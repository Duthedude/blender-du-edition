/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/overlay_extra_infos.hh"

VERTEX_SHADER_CREATE_INFO(overlay_unity_gizmo)

#include "draw_view_clipping_lib.glsl"
#include "draw_view_lib.glsl"
#include "overlay_common_lib.glsl"
#include "select_lib.glsl"

void main()
{
  select_id_set(in_select_buf[gpu_InstanceIndex]);

  UnityGizmoInstanceData inst = data_buf[gpu_InstanceIndex];

  const float2 quad_corners[6] = float2[6](float2(-1.0f, -1.0f),
                                           float2(1.0f, -1.0f),
                                           float2(1.0f, 1.0f),
                                           float2(-1.0f, -1.0f),
                                           float2(1.0f, 1.0f),
                                           float2(-1.0f, 1.0f));
  float2 corner = quad_corners[gl_VertexID];

  uv_layer = float3(corner * 0.5f + 0.5f, inst.color_and_icon.w);
  gizmo_tint = float4(inst.color_and_icon.rgb, 1.0f);
  gizmo_rim = inst.rim_color;

  float3 center_world = inst.pos_and_size.xyz;
  float3 vP = drw_point_world_to_view(center_world);
  bool is_persp = (drw_view().winmat[3][3] == 0.0f);

  if (is_persp && vP.z >= -1e-4f) {
    gl_Position = float4(2.0f, 2.0f, 2.0f, 1.0f);
    view_clipping_distances_bypass();
    return;
  }

  float dist_scale = is_persp ? clamp(16.0f / max(-vP.z, 1.0f), 0.72f, 1.08f) : 1.0f;
  float size_px = inst.pos_and_size.w * dist_scale;

  float4 clip_pos = drw_point_world_to_homogenous(center_world);
  clip_pos.xy += corner * (size_px * uniform_buf.size_viewport_inv) * clip_pos.w;
  clip_pos.z += get_homogenous_z_offset(drw_view().winmat, vP.z, clip_pos.w, 0.03f);

  gl_Position = clip_pos;
  view_clipping_distances(center_world);
}
