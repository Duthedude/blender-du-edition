/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "eevee_vg_shared.hh"

#ifdef CREATE_INFO_RES_PASS_eevee_vg_raster_hw
CREATE_INFO_RES_PASS_eevee_vg_raster_hw
#endif

/* Hardware large-cluster vertex pulling rasterizer (DrawIndirectCount, zero VBO/IBO). */

void main()
{
  uint vis_cluster_idx = uint(gl_InstanceIndex);
  uint tri_idx = uint(gl_VertexIndex) / 3u;
  uint corner = uint(gl_VertexIndex) % 3u;
  if (vis_cluster_idx >= uint(vg_u.counts_flags.y)) {
    gl_Position = float4(0.0, 0.0, -2.0, 1.0);
    v_vis_cluster_idx = 0u;
    v_tri_idx = 0u;
    v_flags = 0u;
    v_mat_slot = 0u;
    v_uv = float2(0.0);
    return;
  }

  VGVisibleCluster vc = vis_clusters_buf[vis_cluster_idx];
  if (vc.instance_idx >= uint(vg_u.counts_flags.x) ||
      vc.cluster_idx >= vg_u.pool_params.z)
  {
    gl_Position = float4(0.0, 0.0, -2.0, 1.0);
    v_vis_cluster_idx = 0u;
    v_tri_idx = 0u;
    v_flags = 0u;
    v_mat_slot = 0u;
    v_uv = float2(0.0);
    return;
  }
  VGInstanceData inst = instances_buf[vc.instance_idx];
  VGClusterGPU ch = clusters_buf[vc.cluster_idx];

  uint counts = floatBitsToUint(ch.origin_counts.w);
  uint tcount = (counts >> 8) & 0xFFu;
  uint data_len = vg_u.pool_params.x;
  if (tri_idx >= tcount || ch.offsets.z + tri_idx >= data_len) {
    gl_Position = float4(0.0, 0.0, -2.0, 1.0);
    v_vis_cluster_idx = 0u;
    v_tri_idx = 0u;
    v_flags = 0u;
    v_mat_slot = 0u;
    v_uv = float2(0.0);
    return;
  }

  uint idx_word = data_buf[ch.offsets.z + tri_idx];
  uint i0 = idx_word & 0xFFu;
  uint i1 = (idx_word >> 8) & 0xFFu;
  uint i2 = (idx_word >> 16) & 0xFFu;
  if ((inst.cluster_info.w & VG_INST_FLAG_NEG_SCALE) != 0u) {
    uint tmp = i1;
    i1 = i2;
    i2 = tmp;
  }
  uint vidx = (corner == 0u) ? i0 : ((corner == 1u) ? i1 : i2);
  if (vidx >= 64u || ch.offsets.x + vidx * 2u + 1u >= data_len ||
      ch.offsets.y + vidx * 2u + 0u >= data_len)
  {
    gl_Position = float4(0.0, 0.0, -2.0, 1.0);
    v_vis_cluster_idx = 0u;
    v_tri_idx = 0u;
    v_flags = 0u;
    v_mat_slot = 0u;
    v_uv = float2(0.0);
    return;
  }

  uint w0 = data_buf[ch.offsets.x + vidx * 2u + 0u];
  uint w1 = data_buf[ch.offsets.x + vidx * 2u + 1u];
  float px = float(w0 & 0xFFFFu) / 65535.0;
  float py = float((w0 >> 16) & 0xFFFFu) / 65535.0;
  float pz = float(w1 & 0xFFFFu) / 65535.0;
  float3 lpos = ch.origin_counts.xyz + float3(px, py, pz) * ch.lod_and_cone.w;

  uint aw0 = data_buf[ch.offsets.y + vidx * 2u + 0u];
  v_uv = unpackHalf2x16(aw0);
  v_vis_cluster_idx = vis_cluster_idx;
  v_tri_idx = tri_idx;
  v_mat_slot = (counts >> 16) & 0xFFFu;
  uint cflags = ((counts >> 28) & 0xFu) & ~VG_CLUSTER_FLAG_SINGLE_SIDED;
  uint mat_idx = inst.mat_info.x + min(v_mat_slot, max(inst.mat_info.y, 1u) - 1u);
  if (mat_idx < vg_u.pool_params.y &&
      (mat_map_buf[mat_idx] & VG_MAT_MAP_CULL_BACKFACE) != 0u)
  {
    cflags |= VG_CLUSTER_FLAG_SINGLE_SIDED;
  }
  v_flags = cflags;

  float4 clip = vg_u.persmat * (inst.obmat * float4(lpos, 1.0));
  /* Match EEVEE reverse_z::transform(): remap OpenGL [-1..1] to Reverse-Z [1..-1]. */
  clip.z = -clip.z;
  gl_Position = clip;
}
