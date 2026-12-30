/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "eevee_vg_shared.hh"

#ifdef CREATE_INFO_RES_PASS_eevee_vg_debug
CREATE_INFO_RES_PASS_eevee_vg_debug
#endif

uint vg_hash(uint x)
{
  x ^= x >> 16;
  x *= 0x7feb352du;
  x ^= x >> 15;
  x *= 0x846ca68bu;
  x ^= x >> 16;
  return x;
}

float3 vg_hash_color(uint seed)
{
  uint h = vg_hash(seed);
  return float3(float(h & 0xFFu), float((h >> 8) & 0xFFu), float((h >> 16) & 0xFFu)) / 255.0;
}

float3 vg_heatmap(float t)
{
  t = clamp(t, 0.0, 1.0);
  return clamp(
      float3(1.5 - abs(4.0 * t - 3.0), 1.5 - abs(4.0 * t - 2.0), 1.5 - abs(4.0 * t - 1.0)),
      0.0,
      1.0);
}

float3 vg_debug_load_pos(VGClusterGPU ch, uint vidx)
{
  uint w0 = data_buf[ch.offsets.x + vidx * 2u + 0u];
  uint w1 = data_buf[ch.offsets.x + vidx * 2u + 1u];
  float px = float(w0 & 0xFFFFu) / 65535.0;
  float py = float((w0 >> 16) & 0xFFFFu) / 65535.0;
  float pz = float(w1 & 0xFFFFu) / 65535.0;
  return ch.origin_counts.xyz + float3(px, py, pz) * ch.lod_and_cone.w;
}

float vg_point_seg_dist(float2 p, float2 a, float2 b)
{
  float2 ab = b - a;
  float len2 = dot(ab, ab);
  if (len2 <= 1e-8) {
    return length(p - a);
  }
  float t = clamp(dot(p - a, ab) / len2, 0.0, 1.0);
  return length(p - (a + ab * t));
}

void main()
{
  int2 px = int2(gl_GlobalInvocationID.xy);
  uint width = uint(vg_u.screen_params.x);
  uint height = uint(vg_u.screen_params.y);
  if (uint(px.x) >= width || uint(px.y) >= height) {
    return;
  }
  uint pidx = uint(px.y) * width + uint(px.x);
  uint64_t val = vis_buf[pidx];
  int mode = vg_u.counts_flags.w;

  if (mode == VG_DEBUG_OVERDRAW) {
    uint ov = overdraw_buf[pidx];
    if (ov > 0u) {
      imageStore(out_combined_img, px, float4(vg_heatmap(float(ov) / 16.0), 0.0));
    }
    return;
  }

  if (val == uint64_t(0)) {
    return;
  }

  float depth_f = uintBitsToFloat(uint(val >> 32));
  float z_scene_rev = 1.0 - texelFetch(hiz_tx, px, 0).r;
  if (z_scene_rev > depth_f + max(depth_f * 1e-6, 1e-7)) {
    /* Respect closer foreground non-VG geometry in debug overlays too. */
    return;
  }

  uint payload = uint(val & uint64_t(0xFFFFFFFFu));
  if ((payload >> 7) == 0u) {
    return;
  }
  uint vis_cluster_idx = (payload >> 7) - 1u;
  if (vis_cluster_idx >= uint(vg_u.counts_flags.y)) {
    return;
  }
  uint tri_idx = payload & 0x7Fu;
  VGVisibleCluster vc = vis_clusters_buf[vis_cluster_idx];
  if (vc.instance_idx >= uint(vg_u.counts_flags.x) || vc.cluster_idx >= vg_u.pool_params.z) {
    return;
  }
  VGClusterGPU ch = clusters_buf[vc.cluster_idx];

  float3 col = float3(1.0);
  if (mode == VG_DEBUG_CLUSTERS) {
    col = vg_hash_color(vc.cluster_idx * 747796405u + vc.instance_idx * 2891336453u + 1u);
  }
  else if (mode == VG_DEBUG_LOD_LEVEL) {
    uint lod_level = ch.offsets.w >> 24u;
    col = vg_heatmap(float(lod_level) / 8.0);
  }
  else if (mode == VG_DEBUG_TRIANGLES) {
    col = vg_hash_color(vis_cluster_idx * 131u + tri_idx + 17u);
  }
  else if (mode == VG_DEBUG_RASTER_SW_HW) {
    uint rmode = cluster_raster_mode_buf[vis_cluster_idx];
    col = (rmode == 0u) ? float3(0.15, 0.95, 0.35) : float3(0.95, 0.25, 0.15);
  }
  else if (mode == VG_DEBUG_MATERIAL_PATH) {
    VGInstanceData inst = instances_buf[vc.instance_idx];
    uint counts = floatBitsToUint(ch.origin_counts.w);
    uint mat_slot = (counts >> 16u) & 0xFFFu;
    uint mat_idx = inst.mat_info.x + min(mat_slot, max(inst.mat_info.y, 1u) - 1u);
    uint mid = (mat_idx < vg_u.pool_params.y) ? (mat_map_buf[mat_idx] & VG_MAT_MAP_ID_MASK) : 0u;
    /* Cyan = Native GPUMaterial (100% node parity), Orange = Bindless Fallback (compiling). */
    col = (mid != 0u) ? float3(0.15, 0.78, 1.0) : float3(1.0, 0.55, 0.1);
  }
  else if (mode == VG_DEBUG_WIREFRAME) {
    float4 src = imageLoad(out_combined_img, px);
    uint data_len = vg_u.pool_params.x;
    float edge_factor = 0.0;
    if (ch.offsets.z + tri_idx < data_len) {
      uint idx_word = data_buf[ch.offsets.z + tri_idx];
      uint i0 = idx_word & 0xFFu;
      uint i1 = (idx_word >> 8) & 0xFFu;
      uint i2 = (idx_word >> 16) & 0xFFu;
      uint max_v = max(max(i0, i1), i2);
      if (max_v < 64u && ch.offsets.x + max_v * 2u + 1u < data_len) {
        VGInstanceData inst = instances_buf[vc.instance_idx];
        float4x4 mvp = vg_u.persmat * inst.obmat;
        float4 c0 = mvp * float4(vg_debug_load_pos(ch, i0), 1.0);
        float4 c1 = mvp * float4(vg_debug_load_pos(ch, i1), 1.0);
        float4 c2 = mvp * float4(vg_debug_load_pos(ch, i2), 1.0);
        if (c0.w > 1e-5 && c1.w > 1e-5 && c2.w > 1e-5) {
          float2 s0 = ((c0.xy / c0.w) * 0.5 + 0.5) * vg_u.screen_params.xy;
          float2 s1 = ((c1.xy / c1.w) * 0.5 + 0.5) * vg_u.screen_params.xy;
          float2 s2 = ((c2.xy / c2.w) * 0.5 + 0.5) * vg_u.screen_params.xy;
          float2 p = float2(px) + 0.5;
          float d_edge = min(min(vg_point_seg_dist(p, s0, s1), vg_point_seg_dist(p, s1, s2)),
                             vg_point_seg_dist(p, s2, s0));
          edge_factor = 1.0 - smoothstep(0.45, 1.35, d_edge);
        }
      }
    }
    float3 shaded_base = src.rgb * 0.45;
    float3 wire_col = float3(0.08, 0.95, 0.45);
    imageStore(out_combined_img, px, float4(mix(shaded_base, wire_col, edge_factor), src.a));
    return;
  }
  float orig_a = imageLoad(out_combined_img, px).a;
  imageStore(out_combined_img, px, float4(col, orig_a));
}
