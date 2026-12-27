/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/overlay_extra_infos.hh"

FRAGMENT_SHADER_CREATE_INFO(overlay_unity_gizmo)

#include "overlay_common_lib.glsl"
#include "select_lib.glsl"

void main()
{
  float4 tex = texture(gizmo_tx, uv_layer);

#ifdef SELECT_ENABLE
  if (tex.a < 0.25f) {
    gpu_discard_fragment();
    return;
  }
#endif

  float fg_a = clamp(tex.r * tex.a, 0.0f, 1.0f);
  float shadow_a = max(tex.a - fg_a, 0.0f);
  /* Boost drop-shadow density to compensate linear-sRGB framebuffer blending vs Unity gamma blend. */
  float boosted_shadow_a = clamp(shadow_a * 1.85f, 0.0f, 0.85f);

  float2 duv = fwidth(uv_layer.xy) * 1.3f;
  float4 n0 = texture(
      gizmo_tx, float3(clamp(uv_layer.xy + float2(duv.x, 0.0f), 0.0f, 1.0f), uv_layer.z));
  float4 n1 = texture(
      gizmo_tx, float3(clamp(uv_layer.xy - float2(duv.x, 0.0f), 0.0f, 1.0f), uv_layer.z));
  float4 n2 = texture(
      gizmo_tx, float3(clamp(uv_layer.xy + float2(0.0f, duv.y), 0.0f, 1.0f), uv_layer.z));
  float4 n3 = texture(
      gizmo_tx, float3(clamp(uv_layer.xy - float2(0.0f, duv.y), 0.0f, 1.0f), uv_layer.z));
  float dil_fg = max(max(n0.r * n0.a, n1.r * n1.a), max(n2.r * n2.a, n3.r * n3.a));
  float edge_ring = clamp((dil_fg - fg_a) * 1.35f, 0.0f, 1.0f);

  float base_dark_a = max(boosted_shadow_a, edge_ring * 0.56f);
  float out_a = fg_a + base_dark_a * (1.0f - fg_a);
  float3 premul_rgb = (tex.rgb * gizmo_tint.rgb) * tex.a;

  if (gizmo_rim.a > 0.01f) {
    float rim_mask = edge_ring * gizmo_rim.a;
    premul_rgb = mix(premul_rgb, gizmo_rim.rgb, rim_mask);
    out_a = max(out_a, rim_mask);
  }

  if (out_a < 0.004f) {
    gpu_discard_fragment();
    return;
  }

  frag_color = float4(premul_rgb, out_a);
  line_output = float4(0.0f, 0.0f, 0.0f, out_a);

  select_id_output(select_id);
}
