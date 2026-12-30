/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/* Resolves 64-bit Visibility Buffer directly into EEVEE's native prepass_fb:
 * - gl_FragDepth (exact Reverse-Z depth)
 * - prepass_normal_tx (world shading normal * 0.5 + 0.5)
 * - object_id_tx (uint16 object ID for Decals / Edge Fusion / Pass Debug)
 * - vector_tx (motion vector for TAA / Motion Blur / DLSS) */

#include "eevee_vg_shared.hh"

#ifdef CREATE_INFO_RES_PASS_eevee_vg_prepass_write
CREATE_INFO_RES_PASS_eevee_vg_prepass_write
#endif

float3 vg_oct_unpack(int bx, int by)
{
  float2 f = float2(float(bx), float(by)) / 127.0;
  float3 n = float3(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
  float t = max(-n.z, 0.0);
  n.x += (n.x >= 0.0) ? -t : t;
  n.y += (n.y >= 0.0) ? -t : t;
  return normalize(n);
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
  if (abs(det) > 1e-12) {
    wn = (r0 * ln.x + r1 * ln.y + r2 * ln.z) * ((det < 0.0) ? -1.0 : 1.0);
  }
  else {
    wn = float3x3(obmat) * ln;
  }
  float len2 = dot(wn, wn);
  return (len2 > 1e-12) ? (wn * inversesqrt(len2)) : float3(0.0, 0.0, 1.0);
}

void vg_load_vert(VGClusterGPU ch, uint vidx, out float3 r_pos, out float3 r_nrm)
{
  uint w0 = data_buf[ch.offsets.x + vidx * 2u + 0u];
  uint w1 = data_buf[ch.offsets.x + vidx * 2u + 1u];
  float px = float(w0 & 0xFFFFu) / 65535.0;
  float py = float((w0 >> 16) & 0xFFFFu) / 65535.0;
  float pz = float(w1 & 0xFFFFu) / 65535.0;
  r_pos = ch.origin_counts.xyz + float3(px, py, pz) * ch.lod_and_cone.w;
  r_nrm = vg_oct_unpack(bitfieldExtract(int(w1), 16, 8), bitfieldExtract(int(w1), 24, 8));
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
  if (abs(sum) < 1e-12) {
    return float3(1.0, 0.0, 0.0);
  }
  return float3(l0, l1, l2) / sum;
}

void main()
{
  int2 px = int2(gl_FragCoord.xy);
  uint width = uint(vg_u.screen_params.x);
  uint height = uint(vg_u.screen_params.y);
  if (uint(px.x) >= width || uint(px.y) >= height) {
    discard;
  }
  uint pidx = uint(px.y) * width + uint(px.x);
  uint64_t val = vis_buf[pidx];
  if (val == uint64_t(0)) {
    discard;
  }

  uint depth_bits = uint(val >> 32);
  float depth_f = uintBitsToFloat(depth_bits);
  if (isnan(depth_f) || isinf(depth_f) || depth_f <= 0.0) {
    discard;
  }
  uint payload = uint(val & uint64_t(0xFFFFFFFFu));
  if ((payload >> 7u) == 0u) {
    discard;
  }
  uint vis_cluster_idx = (payload >> 7u) - 1u;
  if (vis_cluster_idx >= uint(vg_u.counts_flags.y)) {
    discard;
  }
  uint tri_idx = payload & 0x7Fu;

  VGVisibleCluster vc = vis_clusters_buf[vis_cluster_idx];
  if (vc.instance_idx >= uint(vg_u.counts_flags.x) ||
      vc.cluster_idx >= vg_u.pool_params.z)
  {
    discard;
  }
  VGInstanceData inst = instances_buf[vc.instance_idx];
  VGClusterGPU ch = clusters_buf[vc.cluster_idx];

  uint data_len = vg_u.pool_params.x;
  if (ch.offsets.z + tri_idx >= data_len) {
    discard;
  }
  uint idx_word = data_buf[ch.offsets.z + tri_idx];
  uint i0 = idx_word & 0xFFu;
  uint i1 = (idx_word >> 8) & 0xFFu;
  uint i2 = (idx_word >> 16) & 0xFFu;
  if (i0 >= 64u || i1 >= 64u || i2 >= 64u) {
    discard;
  }
  uint max_v = max(max(i0, i1), i2);
  if (ch.offsets.x + max_v * 2u + 1u >= data_len) {
    discard;
  }
  if ((inst.cluster_info.w & VG_INST_FLAG_NEG_SCALE) != 0u) {
    uint tmp = i1;
    i1 = i2;
    i2 = tmp;
  }

  float3 p0, p1, p2, n0, n1, n2;
  vg_load_vert(ch, i0, p0, n0);
  vg_load_vert(ch, i1, p1, n1);
  vg_load_vert(ch, i2, p2, n2);

  float4x4 mvp = vg_u.persmat * inst.obmat;
  float4 c0 = mvp * float4(p0, 1.0);
  float4 c1 = mvp * float4(p1, 1.0);
  float4 c2 = mvp * float4(p2, 1.0);
  float2 ndc = (gl_FragCoord.xy * vg_u.screen_params.zw) * 2.0 - 1.0;
  float3 b = vg_bary_homogeneous(c0, c1, c2, ndc);

  float3 ln = normalize(n0 * b.x + n1 * b.y + n2 * b.z);
  float3 wn = vg_transform_normal(inst.obmat, ln);
  float3 lpos = p0 * b.x + p1 * b.y + p2 * b.z;
  float3 wpos = (inst.obmat * float4(lpos, 1.0)).xyz;
  float3 V = (vg_u.lod_params.z > 0.5) ?
                 normalize(float3(vg_u.viewmat[0][2], vg_u.viewmat[1][2], vg_u.viewmat[2][2])) :
                 normalize(vg_u.cam_pos_proj.xyz - wpos);
  if (dot(wn, V) < 0.0) {
    wn = -wn;
  }

  /* Jitter-free EEVEE-packed motion vectors (matches eevee_velocity.bsl.hh):
   * - Static VG instances write VELOCITY_INVALID (512.0) when camera moves (resolved accurately
   *   via depth reprojection in CameraVelocity::resolve_local) or 0.0 when camera is static.
   * - Moving VG instances project through unjittered VelocityModule camera matrices and pack
   *   with * 0.01 (velocity::pack). */
  float4 packed_vel;
  if ((inst.cluster_info.w & VG_INST_FLAG_HAS_MOTION) == 0u) {
    packed_vel = ((vg_u.pool_params.w & VG_UNIFORM_FLAG_CAM_MOTION) != 0u) ? float4(512.0) :
                                                                              float4(0.0);
  }
  else {
    float3 wpos_prev = (inst.prev_obmat * float4(lpos, 1.0)).xyz;
    float3 wpos_next = (inst.next_obmat * float4(lpos, 1.0)).xyz;
    float4 c_curr = vg_u.vel_cam_curr_persmat * float4(wpos, 1.0);
    float4 c_prev = vg_u.vel_cam_prev_persmat * float4(wpos_prev, 1.0);
    float4 c_next = vg_u.vel_cam_next_persmat * float4(wpos_next, 1.0);
    float2 ndc_curr = (abs(c_curr.w) > 1e-6) ? (c_curr.xy / c_curr.w) : float2(0.0);
    float2 ndc_prev = (abs(c_prev.w) > 1e-6) ? (c_prev.xy / c_prev.w) : ndc_curr;
    float2 ndc_next = (abs(c_next.w) > 1e-6) ? (c_next.xy / c_next.w) : ndc_curr;
    bool is_panoramic = (vg_u.pool_params.w & 2u) != 0u;
    if (is_panoramic) {
      /* Match eevee_velocity.bsl.hh surface_velocity_local(): reject cubeface projections
       * that cross behind the face plane or explode beyond max_valid_ndc (5.0). */
      const float max_valid_ndc = 5.0;
      if (c_prev.w <= 1e-6 || any(isnan(ndc_prev)) || any(isinf(ndc_prev)) ||
          any(greaterThan(abs(ndc_prev), float2(max_valid_ndc))))
      {
        ndc_prev = ndc_curr;
      }
      if (c_next.w <= 1e-6 || any(isnan(ndc_next)) || any(isinf(ndc_next)) ||
          any(greaterThan(abs(ndc_next), float2(max_valid_ndc))))
      {
        ndc_next = ndc_curr;
      }
    }
    else {
      if (any(isnan(ndc_prev)) || any(isinf(ndc_prev))) {
        ndc_prev = ndc_curr;
      }
      if (any(isnan(ndc_next)) || any(isinf(ndc_next))) {
        ndc_next = ndc_curr;
      }
    }
    float4 motion = float4(ndc_prev - ndc_curr, ndc_curr - ndc_next) * 0.5;
    packed_vel = motion * 0.01;
  }

  gl_FragDepth = clamp(depth_f, 1e-7, 1.0);
  /* Pack world-space VG cluster LOD offset into .a so HW RT shaders offset rays past BLAS
   * micro-bumps and detect VG pixels (> 1e-4) to enable HW backface culling on primary rays. */
  float max_scale = max(uintBitsToFloat(inst.mat_info.w), 1e-4);
  uint counts = floatBitsToUint(ch.origin_counts.w);
  uint cflags = (counts >> 28u) & 0xFu;
  float vg_lod_err = 0.0005;
  if ((cflags & VG_CLUSTER_FLAG_IS_LEAF) == 0u) {
    float quad_err = max(ch.lod_and_cone.x * max_scale * 2.5, 0.0);
    float3 w0 = (inst.obmat * float4(p0, 1.0)).xyz;
    float3 w1 = (inst.obmat * float4(p1, 1.0)).xyz;
    float3 w2 = (inst.obmat * float4(p2, 1.0)).xyz;
    float max_edge = max(length(w1 - w0), max(length(w2 - w1), length(w0 - w2)));
    float min_ndot = clamp(min(dot(n0, n1), min(dot(n1, n2), dot(n2, n0))), -1.0, 1.0);
    float chord_sag = 0.25 * max_edge * sqrt(max((1.0 - min_ndot) * 0.5, 0.0));
    vg_lod_err = clamp(max(quad_err, chord_sag * 0.5), 0.0005, 0.06);
  }
  out_normal = float4(wn * 0.5 + 0.5, vg_lod_err);
  out_object_id = inst.cluster_info.z & 0xFFFFu;
  out_velocity = packed_vel;
}
