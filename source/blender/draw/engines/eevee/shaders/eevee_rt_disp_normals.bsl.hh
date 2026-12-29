/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Recomputes displaced local-space geometric and shading normals inside RTTriangleData SSBO
 * directly on GPU after MAT_PIPE_RT_DISP updates a mesh's displaced BLAS vertex buffer.
 */

#pragma once

#include "eevee_rt_scene_shared.hh"
#include "gpu_shader_math_vector_safe.bsl.hh"

namespace eevee::rt_disp {

struct RTDispNormalsResources {
  [[storage(0, read)]] const uint (&ibo_buf)[];
  [[storage(1, read)]] const float (&disp_pos_buf)[];
  [[storage(2, read_write)]] RTTriangleData (&rt_triangles)[];
  [[push_constant]] const uint tri_offset;
  [[push_constant]] const uint tri_count;
  [[push_constant]] const uint vert_count;
  [[push_constant]] const uint index_start;
  [[push_constant]] const uint index_base;
  [[push_constant]] const int is_16bit;
};

uint fetch_ibo_index(const RTDispNormalsResources &srt, uint elem_idx)
{
  uint idx_pos = srt.index_start + elem_idx;
  if (srt.is_16bit != 0) {
    uint word = srt.ibo_buf[idx_pos >> 1u];
    uint v = ((idx_pos & 1u) != 0u) ? (word >> 16u) : (word & 0xFFFFu);
    return v + srt.index_base;
  }
  return srt.ibo_buf[idx_pos] + srt.index_base;
}

float3 fetch_disp_pos(const RTDispNormalsResources &srt, uint vid)
{
  uint clamped = min(vid, max(srt.vert_count, 1u) - 1u);
  uint base = clamped * 3u;
  return float3(
      srt.disp_pos_buf[base + 0u], srt.disp_pos_buf[base + 1u], srt.disp_pos_buf[base + 2u]);
}

uint pack_oct_snorm16_disp(float3 n_in)
{
  float3 n = safe_normalize(n_in);
  float l1 = abs(n.x) + abs(n.y) + abs(n.z);
  float2 e = n.xy / max(l1, 1e-6f);
  if (n.z < 0.0f) {
    e = float2((1.0f - abs(e.y)) * (e.x >= 0.0f ? 1.0f : -1.0f),
               (1.0f - abs(e.x)) * (e.y >= 0.0f ? 1.0f : -1.0f));
  }
  e = clamp(e, float2(-1.0f), float2(1.0f));
  int ix = clamp(int(round(e.x * 32767.0f)), -32767, 32767);
  int iy = clamp(int(round(e.y * 32767.0f)), -32767, 32767);
  return (uint(ix) & 0xFFFFu) | ((uint(iy) & 0xFFFFu) << 16u);
}

[[compute, local_size(64, 1, 1)]]
void rt_disp_normals_comp([[resource_table]] RTDispNormalsResources &srt,
                          [[global_invocation_id]] const uint3 gid)
{
  uint t = gid.x;
  if (t >= srt.tri_count || srt.vert_count == 0u) {
    return;
  }

  uint i0 = fetch_ibo_index(srt, t * 3u + 0u);
  uint i1 = fetch_ibo_index(srt, t * 3u + 1u);
  uint i2 = fetch_ibo_index(srt, t * 3u + 2u);
  if (i0 >= srt.vert_count || i1 >= srt.vert_count || i2 >= srt.vert_count) {
    return;
  }

  float3 p0 = fetch_disp_pos(srt, i0);
  float3 p1 = fetch_disp_pos(srt, i1);
  float3 p2 = fetch_disp_pos(srt, i2);
  float3 cross_n = cross(p1 - p0, p2 - p0);
  float len2 = dot(cross_n, cross_n);
  if (len2 <= 1e-16f) {
    return;
  }

  float3 gn = cross_n * inversesqrt(len2);
  uint oct = pack_oct_snorm16_disp(gn);
  uint dst_idx = srt.tri_offset + t;
  RTTriangleData td = srt.rt_triangles[dst_idx];
  td.geom_normal_uv2.xyz = gn;
  td.packed_normals_mat.xyz = uint3(oct, oct, oct);
  srt.rt_triangles[dst_idx] = td;
}

}  // namespace eevee::rt_disp

PipelineCompute eevee_rt_disp_normals(eevee::rt_disp::rt_disp_normals_comp);
