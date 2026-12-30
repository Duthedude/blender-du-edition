/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "eevee_defines.hh"
#include "eevee_hiz.bsl.hh"
#include "eevee_vg_shared.hh"
#include "gpu_shader_math_base.bsl.hh"
#include "gpu_shader_math_vector_safe.bsl.hh"

namespace eevee::vg {

struct VGDeferredPass {
  [[uniform(VG_UNIFORM_BUF_SLOT)]] const VGCullUniforms &vg_u;
  [[storage(VG_CLUSTERS_BUF_SLOT, read)]] const VGClusterGPU (&clusters_buf)[];
  [[storage(VG_DATA_BUF_SLOT, read)]] const uint (&data_buf)[];
  [[storage(VG_INSTANCES_BUF_SLOT, read)]] const VGInstanceData (&instances_buf)[];
  [[storage(VG_VIS_CLUSTERS_BUF_SLOT, read)]] const VGVisibleCluster (&vis_clusters_buf)[];
  /* Read 64-bit Visibility Buffer as (payload_u32, depth_bits_u32) without requiring int64 ext. */
  [[storage(VG_VIS_BUF_SLOT, read)]] const uint2 (&vis_buf_u32)[];
  [[storage(VG_MAT_MAP_BUF_SLOT, read)]] const uint (&mat_map_buf)[];
  [[storage(VG_MAT_TILES_BUF_SLOT, read)]] const uint (&mat_tiles_buf)[];
  [[push_constant]] int vg_target_mat_id;
};

int vg_sign_ext8(uint v)
{
  int iv = int(v & 0xFFu);
  return (iv >= 128) ? (iv - 256) : iv;
}

float3 vg_oct_unpack(int bx, int by)
{
  float2 f = float2(float(bx), float(by)) * (1.0f / 127.0f);
  float3 n = float3(f.x, f.y, 1.0f - abs(f.x) - abs(f.y));
  float t = max(-n.z, 0.0f);
  n.x += (n.x >= 0.0f) ? -t : t;
  n.y += (n.y >= 0.0f) ? -t : t;
  return safe_normalize(n);
}

float3 vg_transform_normal(float4x4 obmat, float3 ln)
{
  float3 c0 = obmat[0].xyz;
  float3 c1 = obmat[1].xyz;
  float3 c2 = obmat[2].xyz;
  float3 r0 = cross(c1, c2);
  float3 r1 = cross(c2, c0);
  float3 r2 = cross(c0, c1);
  float det = dot(c0, r0);
  float3 wn;
  if (abs(det) > 1e-12f) {
    wn = (r0 * ln.x + r1 * ln.y + r2 * ln.z) * ((det < 0.0f) ? -1.0f : 1.0f);
  }
  else {
    wn = c0 * ln.x + c1 * ln.y + c2 * ln.z;
  }
  return safe_normalize(wn);
}

float3 vg_bary_homogeneous(float4 c0, float4 c1, float4 c2, float2 ndc)
{
  float2 d0 = c0.xy - ndc * c0.w;
  float2 d1 = c1.xy - ndc * c1.w;
  float2 d2 = c2.xy - ndc * c2.w;
  float l0 = d1.x * d2.y - d1.y * d2.x;
  float l1 = d2.x * d0.y - d2.y * d0.x;
  float l2 = d0.x * d1.y - d0.y * d1.x;
  float sum = l0 + l1 + l2;
  if (abs(sum) < 1e-12f) {
    return float3(1.0f, 0.0f, 0.0f);
  }
  return float3(l0, l1, l2) / sum;
}

void vg_load_vert_bsl(const VGDeferredPass &vg_srt,
                      VGClusterGPU ch,
                      uint vidx,
                      float3 &r_pos,
                      float3 &r_nrm,
                      float2 &r_uv)
{
  uint w0 = vg_srt.data_buf[ch.offsets.x + vidx * 2u + 0u];
  uint w1 = vg_srt.data_buf[ch.offsets.x + vidx * 2u + 1u];
  float px = float(w0 & 0xFFFFu) * (1.0f / 65535.0f);
  float py = float((w0 >> 16u) & 0xFFFFu) * (1.0f / 65535.0f);
  float pz = float(w1 & 0xFFFFu) * (1.0f / 65535.0f);
  r_pos = ch.origin_counts.xyz + float3(px, py, pz) * ch.lod_and_cone.w;
  r_nrm = vg_oct_unpack(vg_sign_ext8(w1 >> 16u), vg_sign_ext8(w1 >> 24u));
  uint aw0 = vg_srt.data_buf[ch.offsets.y + vidx * 2u + 0u];
  r_uv = unpackHalf2x16(aw0);
}

bool vg_decode_pixel_match(const VGDeferredPass &vg_srt,
                           const eevee::HiZ &hiz,
                           int2 px,
                           int2 ext,
                           int target_mat_id,
                           VGVisibleCluster &r_vc,
                           uint &r_tri_idx)
{
  if (px.x < 0 || px.y < 0 || px.x >= ext.x || px.y >= ext.y) {
    return false;
  }
  uint pidx = uint(px.y) * uint(ext.x) + uint(px.x);
  uint2 raw_vis = vg_srt.vis_buf_u32[pidx];
  uint payload = raw_vis.x;
  uint depth_bits = raw_vis.y;
  if (depth_bits == 0u || (payload >> 7u) == 0u) {
    return false;
  }
  float depth_f = uintBitsToFloat(depth_bits);
  if (isnan(depth_f) || isinf(depth_f) || depth_f <= 0.0f) {
    return false;
  }
  /* Reject VG pixels occluded by a closer non-VG foreground object in rb.depth_tx / hiz_tx. */
  float z_scene_rev = 1.0f - texelFetch(hiz.hiz_tx, px, 0).r;
  if (z_scene_rev > depth_f + max(depth_f * 1e-6f, 1e-7f)) {
    return false;
  }
  uint vis_cluster_idx = (payload >> 7u) - 1u;
  if (vis_cluster_idx >= uint(vg_srt.vg_u.counts_flags.y)) {
    return false;
  }
  VGVisibleCluster vc = vg_srt.vis_clusters_buf[vis_cluster_idx];
  if (vc.instance_idx >= uint(vg_srt.vg_u.counts_flags.x) ||
      vc.cluster_idx >= vg_srt.vg_u.pool_params.z)
  {
    return false;
  }
  VGInstanceData inst = vg_srt.instances_buf[vc.instance_idx];
  VGClusterGPU ch = vg_srt.clusters_buf[vc.cluster_idx];
  uint counts = floatBitsToUint(ch.origin_counts.w);
  uint mat_slot = (counts >> 16u) & 0xFFFu;
  uint mat_idx = inst.mat_info.x + min(mat_slot, max(inst.mat_info.y, 1u) - 1u);
  if (mat_idx >= vg_srt.vg_u.pool_params.y) {
    return false;
  }
  uint vg_mat_id = vg_srt.mat_map_buf[mat_idx] & VG_MAT_MAP_ID_MASK;
  if (int(vg_mat_id) != target_mat_id) {
    return false;
  }
  r_vc = vc;
  r_tri_idx = payload & 0x7Fu;
  return true;
}

}  // namespace eevee::vg
