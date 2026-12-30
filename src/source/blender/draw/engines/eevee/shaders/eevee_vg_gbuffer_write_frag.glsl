/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/* Resolves 64-bit Visibility Buffer directly into EEVEE's native gbuffer_fb with:
 * - Analytic homogeneous barycentrics + exact dUV_dx / dUV_dy gradients
 * - Vulkan 1.2 Bindless textureGrad() sampling via RTMaterialData
 * - Exact EEVEE GBuffer packing (GBUF_DIFFUSE + GBUF_REFLECTION_COLORLESS)
 * - Invariant transmittance alpha: out_combined.a = 0.0 (opaque) */

#include "eevee_vg_shared.hh"

#ifdef CREATE_INFO_RES_PASS_eevee_vg_gbuffer_write
CREATE_INFO_RES_PASS_eevee_vg_gbuffer_write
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

float2 vg_gbuf_normal_pack(float3 N)
{
  float m = abs(N.x) + abs(N.y) + abs(N.z);
  N /= max(m, 1e-8);
  float2 s = float2(N.x >= 0.0 ? 1.0 : -1.0, N.y >= 0.0 ? 1.0 : -1.0);
  N.xy = (N.z >= 0.0) ? N.xy : ((1.0 - abs(N.yx)) * s);
  return N.xy * 0.5 + 0.5;
}

float4 vg_closure_color_pack(float3 color)
{
  float max_comp = max(color.x, max(color.y, color.z));
  float exponent = (max_comp > 1.0) ? ((max_comp > 2.0) ? ((max_comp > 4.0) ? 3.0 : 2.0) : 1.0) :
                                      0.0;
  return float4(color / exp2(exponent), exponent / 3.0);
}

void vg_load_vert_full(VGClusterGPU ch,
                       uint vidx,
                       out float3 r_pos,
                       out float3 r_nrm,
                       out float2 r_uv)
{
  uint w0 = data_buf[ch.offsets.x + vidx * 2u + 0u];
  uint w1 = data_buf[ch.offsets.x + vidx * 2u + 1u];
  float px = float(w0 & 0xFFFFu) / 65535.0;
  float py = float((w0 >> 16) & 0xFFFFu) / 65535.0;
  float pz = float(w1 & 0xFFFFu) / 65535.0;
  r_pos = ch.origin_counts.xyz + float3(px, py, pz) * ch.lod_and_cone.w;
  r_nrm = vg_oct_unpack(bitfieldExtract(int(w1), 16, 8), bitfieldExtract(int(w1), 24, 8));
  uint aw0 = data_buf[ch.offsets.y + vidx * 2u + 0u];
  r_uv = unpackHalf2x16(aw0);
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

float2 vg_uv_transform(float2 uv, float4 xform, float2 rot_cs, uint map_type)
{
  if (map_type == 1u) {
    float2 d = uv - xform.zw;
    float2 r = float2(d.x * rot_cs.x + d.y * rot_cs.y, -d.x * rot_cs.y + d.y * rot_cs.x);
    float2 s_abs = max(abs(xform.xy), float2(1e-4));
    float2 s_sgn = float2(xform.x >= 0.0 ? 1.0 : -1.0, xform.y >= 0.0 ? 1.0 : -1.0);
    return (r / s_abs) * s_sgn;
  }
  float2 s = uv * xform.xy;
  float2 r = float2(s.x * rot_cs.x - s.y * rot_cs.y, s.x * rot_cs.y + s.y * rot_cs.x);
  return (map_type == 2u) ? r : (r + xform.zw);
}

float2 vg_uv_grad_transform(float2 d, float4 xform, float2 rot_cs, uint map_type)
{
  if (map_type == 1u) {
    float2 r = float2(d.x * rot_cs.x + d.y * rot_cs.y, -d.x * rot_cs.y + d.y * rot_cs.x);
    float2 s_abs = max(abs(xform.xy), float2(1e-4));
    float2 s_sgn = float2(xform.x >= 0.0 ? 1.0 : -1.0, xform.y >= 0.0 ? 1.0 : -1.0);
    return (r / s_abs) * s_sgn;
  }
  float2 s = d * xform.xy;
  return float2(s.x * rot_cs.x - s.y * rot_cs.y, s.x * rot_cs.y + s.y * rot_cs.x);
}

float vg_channel_pick(float4 s, uint ch)
{
  if (ch == 0u) {
    return s.r;
  }
  if (ch == 1u) {
    return s.g;
  }
  if (ch == 2u) {
    return s.b;
  }
  return s.a;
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
  if (ch.offsets.x + max_v * 2u + 1u >= data_len || ch.offsets.y + max_v * 2u + 1u >= data_len) {
    discard;
  }
  if ((inst.cluster_info.w & VG_INST_FLAG_NEG_SCALE) != 0u) {
    uint tmp = i1;
    i1 = i2;
    i2 = tmp;
  }

  float3 p0, p1, p2, n0, n1, n2;
  float2 uv0, uv1, uv2;
  vg_load_vert_full(ch, i0, p0, n0, uv0);
  vg_load_vert_full(ch, i1, p1, n1, uv1);
  vg_load_vert_full(ch, i2, p2, n2, uv2);

  float4x4 mvp = vg_u.persmat * inst.obmat;
  float4 c0 = mvp * float4(p0, 1.0);
  float4 c1 = mvp * float4(p1, 1.0);
  float4 c2 = mvp * float4(p2, 1.0);

  float2 inv_ext = vg_u.screen_params.zw;
  float2 ndc = (gl_FragCoord.xy * inv_ext) * 2.0 - 1.0;
  float3 b = vg_bary_homogeneous(c0, c1, c2, ndc);
  float3 bx = vg_bary_homogeneous(c0, c1, c2, ndc + float2(2.0 * inv_ext.x, 0.0));
  float3 by = vg_bary_homogeneous(c0, c1, c2, ndc + float2(0.0, 2.0 * inv_ext.y));
  float3 dbdx = bx - b;
  float3 dbdy = by - b;

  float2 uv = uv0 * b.x + uv1 * b.y + uv2 * b.z;
  float2 duv_dx = uv0 * dbdx.x + uv1 * dbdx.y + uv2 * dbdx.z;
  float2 duv_dy = uv0 * dbdy.x + uv1 * dbdy.y + uv2 * dbdy.z;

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

  /* Fetch material parameters (matches RTSceneManager::RTMaterialData layout). */
  uint counts = floatBitsToUint(ch.origin_counts.w);
  uint mat_slot = (counts >> 16) & 0xFFFu;
  uint mat_idx = inst.mat_info.x + min(mat_slot, max(inst.mat_info.y, 1u) - 1u);
  if (mat_idx < vg_u.pool_params.y && (mat_map_buf[mat_idx] & VG_MAT_MAP_ID_MASK) != 0u) {
    /* Handled by native GPUMaterial (MAT_PIPE_DEFERRED_VG) pass. */
    discard;
  }
  VGRTMat mat = materials_buf[mat_idx];

  float3 base_col = clamp(mat.albedo_roughness.rgb, float3(0.0), float3(1.0));
  float roughness = clamp(mat.albedo_roughness.a, 0.04, 1.0);
  float metallic = clamp(mat.emission_metallic.a, 0.0, 1.0);
  float3 emission = max(mat.emission_metallic.rgb, float3(0.0));

  uint map_types = uint(mat.normal_params.w + 0.5);
  uint base_map_type = map_types & 3u;
  uint nrm_map_type = (map_types >> 2u) & 3u;

  float2 uv_b = vg_uv_transform(uv, mat.uv_transform, mat.uv_rot_base_nrm.xy, base_map_type);
  float2 ddx_b = vg_uv_grad_transform(
      duv_dx, mat.uv_transform, mat.uv_rot_base_nrm.xy, base_map_type);
  float2 ddy_b = vg_uv_grad_transform(
      duv_dy, mat.uv_transform, mat.uv_rot_base_nrm.xy, base_map_type);

#ifdef GPU_EXT_BINDLESS
  if (mat.tex_ids.x >= 0 && mat.tex_ids.x < 8192) {
    float3 tc = du_bindless_sample_grad(mat.tex_ids.x, uv_b, ddx_b, ddy_b).rgb;
    base_col = clamp(base_col * max(tc, float3(0.0)), float3(0.0), float3(1.0));
  }
  uint flags = uint(mat.normal_params.z + 0.5);
  if (mat.tex_ids.y >= 0 && mat.tex_ids.y < 8192) {
    float4 rs = du_bindless_sample_grad(mat.tex_ids.y, uv_b, ddx_b, ddy_b);
    float rv = vg_channel_pick(rs, flags & 3u);
    if ((flags & 4u) != 0u) {
      rv = 1.0 - rv;
    }
    roughness = clamp(rv, 0.04, 1.0);
  }
  if (mat.tex_ids.z >= 0 && mat.tex_ids.z < 8192) {
    float4 ms = du_bindless_sample_grad(mat.tex_ids.z, uv_b, ddx_b, ddy_b);
    metallic = clamp(vg_channel_pick(ms, (flags >> 3u) & 3u), 0.0, 1.0);
  }
  if (mat.tex_ids.w >= 0 && mat.tex_ids.w < 8192) {
    float3 ec = du_bindless_sample_grad(mat.tex_ids.w, uv_b, ddx_b, ddy_b).rgb;
    emission = max(emission * max(ec, float3(0.0)), float3(0.0));
  }
  if (mat.uv_rot_alpha.z >= -0.5) {
    int em_str_tex_id = int(mat.uv_rot_alpha.z + 0.5);
    if (em_str_tex_id >= 0 && em_str_tex_id < 8192) {
      uint em_sf = uint(mat.uv_rot_alpha.w + 0.5);
      float4 es = du_bindless_sample_grad(em_str_tex_id, uv_b, ddx_b, ddy_b);
      float em_mask = ((em_sf & 8u) != 0u) ? dot(es.rgb, float3(0.2126, 0.7152, 0.0722)) :
                                             vg_channel_pick(es, em_sf & 3u);
      if ((em_sf & 4u) != 0u) {
        em_mask = 1.0 - em_mask;
      }
      emission *= max(em_mask, 0.0);
    }
  }
  int norm_tex_id = int(mat.normal_params.x);
  if (norm_tex_id >= 0 && norm_tex_id < 8192 && mat.normal_params.y > 1e-4) {
    float2 nuv0 = vg_uv_transform(uv0, mat.uv_transform_nrm, mat.uv_rot_base_nrm.zw, nrm_map_type);
    float2 nuv1 = vg_uv_transform(uv1, mat.uv_transform_nrm, mat.uv_rot_base_nrm.zw, nrm_map_type);
    float2 nuv2 = vg_uv_transform(uv2, mat.uv_transform_nrm, mat.uv_rot_base_nrm.zw, nrm_map_type);
    float2 uv_n = vg_uv_transform(uv, mat.uv_transform_nrm, mat.uv_rot_base_nrm.zw, nrm_map_type);
    float2 ddx_n = vg_uv_grad_transform(
        duv_dx, mat.uv_transform_nrm, mat.uv_rot_base_nrm.zw, nrm_map_type);
    float2 ddy_n = vg_uv_grad_transform(
        duv_dy, mat.uv_transform_nrm, mat.uv_rot_base_nrm.zw, nrm_map_type);

    float3 wp0 = (inst.obmat * float4(p0, 1.0)).xyz;
    float3 wp1 = (inst.obmat * float4(p1, 1.0)).xyz;
    float3 wp2 = (inst.obmat * float4(p2, 1.0)).xyz;
    float3 dp1 = wp1 - wp0;
    float3 dp2 = wp2 - wp0;
    float2 duv1 = nuv1 - nuv0;
    float2 duv2 = nuv2 - nuv0;
    float det_uv = duv1.x * duv2.y - duv1.y * duv2.x;
    if (abs(det_uv) > 1e-10) {
      float inv_det = 1.0 / det_uv;
      float3 T_raw = (dp1 * duv2.y - dp2 * duv1.y) * inv_det;
      float3 B_raw = (dp2 * duv1.x - dp1 * duv2.x) * inv_det;
      float3 T_ortho = T_raw - wn * dot(wn, T_raw);
      float t_len2 = dot(T_ortho, T_ortho);
      if (t_len2 > 1e-10) {
        float3 T_ws = T_ortho * inversesqrt(t_len2);
        float t_sign = (dot(cross(wn, T_ws), B_raw) < 0.0) ? -1.0 : 1.0;
        float3 B_ws = cross(wn, T_ws) * t_sign;
        float3 ts_n = du_bindless_sample_grad(norm_tex_id, uv_n, ddx_n, ddy_n).xyz * 2.0 - 1.0;
        ts_n.xy *= clamp(mat.normal_params.y, 0.0, 10.0);
        float3 p_wn = T_ws * ts_n.x + B_ws * ts_n.y + wn * max(ts_n.z, 0.01);
        float p_len2 = dot(p_wn, p_wn);
        if (p_len2 > 1e-10) {
          wn = p_wn * inversesqrt(p_len2);
        }
      }
    }
  }
#endif

  if (any(isnan(base_col)) || any(isinf(base_col))) {
    base_col = float3(0.5);
  }
  if (any(isnan(emission)) || any(isinf(emission))) {
    emission = float3(0.0);
  }
  if (any(isnan(wn)) || any(isinf(wn))) {
    wn = float3(0.0, 0.0, 1.0);
  }

  /* Pack EEVEE GBuffer: Bin 0 = GBUF_DIFFUSE (1), Bin 1 = GBUF_REFLECTION_COLORLESS (3). */
  float3 diff_col = base_col * (1.0 - metallic);
  float f0_luma = mix(0.04, dot(base_col, float3(0.2126, 0.7152, 0.0722)), metallic);
  float4 refl_pack = vg_closure_color_pack(float3(f0_luma));
  refl_pack.x = roughness;

  gl_FragDepth = clamp(depth_f, 1e-7, 1.0);
  out_combined = float4(emission, 0.0); /* transmittance alpha 0.0 = opaque */
  uint mat_flags = uint(mat.normal_params.z + 0.5);
  uint no_decal_bit = ((mat_flags & 128u) != 0u) ? (1u << 16u) : 0u;
  out_header = 1u | (3u << 4u) | no_decal_bit;
  out_normal = vg_gbuf_normal_pack(wn);
  out_closure0 = vg_closure_color_pack(diff_col);
  out_closure1 = refl_pack;
}
