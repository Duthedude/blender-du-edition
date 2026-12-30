/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "eevee_vg_shared.hh"

#ifdef CREATE_INFO_RES_PASS_eevee_vg_raster_sw
CREATE_INFO_RES_PASS_eevee_vg_raster_sw
#endif

/* Software micro-triangle rasterizer (128 threads = 1 cluster, 64 verts cached in shared mem).
 * Zero 2x2 quad waste on sub-pixel / 1-2px triangles. Writes Reverse-Z 64-bit atomicMax directly
 * into vis_buf[]. */

shared float4 s_clip[64];
shared float2 s_screen[64];

float vg_edge(float2 a, float2 b, float2 p)
{
  /* Positive for CCW front-facing triangles in +Y-up screen coordinates. */
  return (b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x);
}

void main()
{
  uint queue_idx = gl_WorkGroupID.x;
  uint lid = gl_LocalInvocationID.x;
  uint vis_cluster_idx = sw_queue_buf[queue_idx];
  if (vis_cluster_idx >= uint(vg_u.counts_flags.y)) {
    return;
  }
  VGVisibleCluster vc = vis_clusters_buf[vis_cluster_idx];
  if (vc.instance_idx >= uint(vg_u.counts_flags.x) || vc.cluster_idx >= vg_u.pool_params.z) {
    return;
  }
  VGInstanceData inst = instances_buf[vc.instance_idx];
  VGClusterGPU ch = clusters_buf[vc.cluster_idx];

  uint counts = floatBitsToUint(ch.origin_counts.w);
  uint vcount = counts & 0xFFu;
  uint tcount = (counts >> 8) & 0xFFu;
  float3 qorigin = ch.origin_counts.xyz;
  float qscale = ch.lod_and_cone.w;
  float2 ext = vg_u.screen_params.xy;

  if (lid < vcount) {
    uint w0 = data_buf[ch.offsets.x + lid * 2u + 0u];
    uint w1 = data_buf[ch.offsets.x + lid * 2u + 1u];
    float px = float(w0 & 0xFFFFu) / 65535.0;
    float py = float((w0 >> 16) & 0xFFFFu) / 65535.0;
    float pz = float(w1 & 0xFFFFu) / 65535.0;
    float3 lpos = qorigin + float3(px, py, pz) * qscale;
    float4 clip = vg_u.persmat * (inst.obmat * float4(lpos, 1.0));
    s_clip[lid] = clip;
    float inv_w = (clip.w > 1e-6) ? (1.0 / clip.w) : 0.0;
    float2 ndc = clip.xy * inv_w;
    s_screen[lid] = (ndc * 0.5 + 0.5) * ext;
  }
  barrier();

  if (lid >= tcount) {
    return;
  }

  uint idx_word = data_buf[ch.offsets.z + lid];
  uint i0 = idx_word & 0xFFu;
  uint i1 = (idx_word >> 8) & 0xFFu;
  uint i2 = (idx_word >> 16) & 0xFFu;
  if ((inst.cluster_info.w & VG_INST_FLAG_NEG_SCALE) != 0u) {
    uint tmp = i1;
    i1 = i2;
    i2 = tmp;
  }

  float4 c0 = s_clip[i0];
  float4 c1 = s_clip[i1];
  float4 c2 = s_clip[i2];
  if (c0.w <= 1e-5 || c1.w <= 1e-5 || c2.w <= 1e-5) {
    return;
  }

  float2 p0 = s_screen[i0];
  float2 p1 = s_screen[i1];
  float2 p2 = s_screen[i2];
  float area = vg_edge(p0, p1, p2);
  uint mat_slot = (counts >> 16u) & 0xFFFu;
  uint mat_idx = inst.mat_info.x + min(mat_slot, max(inst.mat_info.y, 1u) - 1u);
  bool cull_backface = (mat_idx < vg_u.pool_params.y) &&
                       ((mat_map_buf[mat_idx] & VG_MAT_MAP_CULL_BACKFACE) != 0u);
  if (cull_backface) {
    if (area <= 0.0) {
      return;
    }
  }
  else {
    if (abs(area) < 1e-6) {
      return;
    }
    if (area < 0.0) {
      float2 tp = p1;
      p1 = p2;
      p2 = tp;
      float4 tc = c1;
      c1 = c2;
      c2 = tc;
      area = -area;
    }
  }

  int min_x = max(0, int(floor(min(min(p0.x, p1.x), p2.x))));
  int max_x = min(int(ext.x) - 1, int(ceil(max(max(p0.x, p1.x), p2.x))));
  int min_y = max(0, int(floor(min(min(p0.y, p1.y), p2.y))));
  int max_y = min(int(ext.y) - 1, int(ceil(max(max(p0.y, p1.y), p2.y))));
  if (min_x > max_x || min_y > max_y) {
    return;
  }

  /* Cap per-triangle box in SW path to protect against stray near-plane triangles. */
  if ((max_x - min_x) > 512 || (max_y - min_y) > 512) {
    return;
  }

  float z0 = clamp(0.5 - 0.5 * (c0.z / c0.w), 0.0, 1.0);
  float z1 = clamp(0.5 - 0.5 * (c1.z / c1.w), 0.0, 1.0);
  float z2 = clamp(0.5 - 0.5 * (c2.z / c2.w), 0.0, 1.0);
  float inv_area = 1.0 / area;
  uint payload = ((vis_cluster_idx + 1u) << 7) | (lid & 0x7Fu);
  uint width = uint(ext.x);

  for (int y = min_y; y <= max_y; y++) {
    for (int x = min_x; x <= max_x; x++) {
      float2 px = float2(float(x) + 0.5, float(y) + 0.5);
      float w0 = vg_edge(p1, p2, px);
      float w1 = vg_edge(p2, p0, px);
      float w2 = vg_edge(p0, p1, px);
      if (w0 >= 0.0 && w1 >= 0.0 && w2 >= 0.0) {
        float b0 = w0 * inv_area;
        float b1 = w1 * inv_area;
        float b2 = w2 * inv_area;
        float depth_rev_z = b0 * z0 + b1 * z1 + b2 * z2;
        if (depth_rev_z > 0.0 && depth_rev_z <= 1.0) {
          uint dbits = floatBitsToUint(clamp(depth_rev_z, 1e-7, 1.0));
          uint64_t packed_vis = (uint64_t(dbits) << 32) | uint64_t(payload);
          uint pidx = uint(y) * width + uint(x);
          atomicMax(vis_buf[pidx], packed_vis);
          if (vg_u.counts_flags.w == VG_DEBUG_OVERDRAW) {
            atomicAdd(overdraw_buf[pidx], 1u);
          }
        }
      }
    }
  }
}
