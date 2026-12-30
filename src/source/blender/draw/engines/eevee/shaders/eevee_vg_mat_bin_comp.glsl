/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "eevee_vg_shared.hh"

#ifdef CREATE_INFO_RES_PASS_eevee_vg_mat_bin
CREATE_INFO_RES_PASS_eevee_vg_mat_bin
#endif

/* 16x16 screen tile material binning for native GPUMaterial Virtual Geometry shading.
 * Scans each 16x16 tile's Visibility Buffer, skips pixels occluded by foreground non-VG geometry,
 * and appends the tile to per-material linked lists (supporting up to 1024 unique VG materials). */

shared uint s_mat_bits[32];

void main()
{
  uint lid = gl_LocalInvocationIndex;
  if (lid < 32u) {
    s_mat_bits[lid] = 0u;
  }
  barrier();

  int2 px = int2(gl_GlobalInvocationID.xy);
  uint width = uint(vg_u.screen_params.x);
  uint height = uint(vg_u.screen_params.y);
  if (uint(px.x) < width && uint(px.y) < height) {
    float lod_world_err = 0.0;
    uint pidx = uint(px.y) * width + uint(px.x);
    uint2 raw_vis = vis_buf_u32[pidx];
    uint payload = raw_vis.x;
    uint depth_bits = raw_vis.y;
    if (depth_bits != 0u && (payload >> 7u) != 0u) {
      float depth_f = uintBitsToFloat(depth_bits);
      float z_scene_rev = 1.0 - texelFetch(hiz_tx, px, 0).r;
      if (!isnan(depth_f) && !isinf(depth_f) && depth_f > 0.0 &&
          z_scene_rev <= depth_f + max(depth_f * 1e-6, 1e-7))
      {
        uint vis_cluster_idx = (payload >> 7u) - 1u;
        if (vis_cluster_idx < uint(vg_u.counts_flags.y)) {
          VGVisibleCluster vc = vis_clusters_buf[vis_cluster_idx];
          if (vc.instance_idx < uint(vg_u.counts_flags.x) && vc.cluster_idx < vg_u.pool_params.z) {
            VGInstanceData inst = instances_buf[vc.instance_idx];
            VGClusterGPU ch = clusters_buf[vc.cluster_idx];
            uint counts = floatBitsToUint(ch.origin_counts.w);
            uint cflags = (counts >> 28u) & 0xFu;
            if ((cflags & VG_CLUSTER_FLAG_IS_LEAF) == 0u) {
              float max_scale = max(uintBitsToFloat(inst.mat_info.w), 1e-4);
              lod_world_err = min(ch.lod_and_cone.x * max_scale * 2.5, 0.25);
            }
            uint mat_slot = (counts >> 16u) & 0xFFFu;
            uint mat_idx = inst.mat_info.x + min(mat_slot, max(inst.mat_info.y, 1u) - 1u);
            if (mat_idx < vg_u.pool_params.y) {
              uint mid = mat_map_buf[mat_idx] & VG_MAT_MAP_ID_MASK;
              if (mid > 0u && mid < VG_MAX_MAT_BINS) {
                atomicOr(s_mat_bits[mid >> 5u], 1u << (mid & 31u));
              }
            }
          }
        }
      }
    }
    imageStore(vg_lod_err_img, px, float4(lod_world_err, 0.0, 0.0, 0.0));
  }
  barrier();

  if (lid < 32u) {
    uint mask = s_mat_bits[lid];
    uint tx = gl_WorkGroupID.x;
    uint ty = gl_WorkGroupID.y;
    uint tile_code = (tx & 0xFFFFu) | ((ty & 0xFFFFu) << 16u);
    while (mask != 0u) {
      uint bit = uint(findLSB(mask));
      mask &= ~(1u << bit);
      uint mid = (lid << 5u) | bit;
      if (mid == 0u || mid >= VG_MAX_MAT_BINS) {
        continue;
      }
      uint node_idx = atomicAdd(counters_buf[6], 1u);
      if (node_idx < VG_MAX_MAT_TILE_NODES) {
        uint prev = atomicExchange(mat_tile_head_buf[mid], node_idx);
        mat_tile_nodes_buf[node_idx] = uint2(tile_code, prev);
        atomicAdd(mat_draw_indirect_buf[mid].instance_count, 1u);
      }
    }
  }
}
