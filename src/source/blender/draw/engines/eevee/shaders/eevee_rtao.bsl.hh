/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Hardware Ray-Traced Ambient Occlusion (RTAO) using Vulkan VK_KHR_ray_query.
 * Features:
 * - Spatiotemporal Blue Noise + R2 golden hemisphere sampling
 * - Dual-scale physical falloff (Micro-Contact + Macro-Crevice) & Full-Res Normal-Map Horizon AO
 * - World-space Bent Normal accumulation & SVGF filtering for Cone-Cone Specular Occlusion
 * - Hit-Distance temporal disocclusion + Contact-Sharpened rotated A-Trous SVGF denoiser
 * - Directional Bent-Normal Aperture Micro-Shadowing across scene lights
 * - Dual output (macro_ao, micro_ao) eliminating double-occlusion (AO^2) over RTGI & RTR
 */

#pragma once

#include "draw_view.bsl.hh"
#include "eevee_closure.bsl.hh"
#include "eevee_defines.hh"
#include "eevee_gbuffer_read.bsl.hh"
#include "eevee_light_data.bsl.hh"
#include "eevee_light_lib.bsl.hh"
#include "eevee_ltc_lib.bsl.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "eevee_rt_light_loop.bsl.hh"
#include "eevee_rtao_shared.hh"
#include "gpu_shader_math_matrix_transform.bsl.hh"
#include "gpu_shader_math_vector_safe.bsl.hh"
#include "gpu_shader_utildefines.bsl.hh"

namespace eevee::rtao {

struct TraceResources {
  [[uniform(0)]] const RTAOData &rtao;
  [[sampler(0)]] sampler2DDepth depth_tx;
  [[sampler(1)]] sampler2D prepass_normal_tx;
  [[acceleration_structure(0)]] const accelerationStructure scene_tlas;
  /* RGBA16F: R = raw visibility [0..1], G = normalized hit distance [0..1], BA = oct(N_bent) */
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D raw_ao_img;
  /* TDR band Y offset in trace pixels (0 when not banded). */
  [[push_constant]] const int band_y;
};

struct TemporalResources {
  [[uniform(0)]] const RTAOData &rtao;
  [[sampler(0)]] sampler2DDepth depth_tx;
  [[sampler(1)]] sampler2D prepass_normal_tx;
  [[sampler(2)]] sampler2D raw_ao_tx;
  [[sampler(3)]] sampler2D history_ao_tx;
  [[sampler(4)]] sampler2D history_depth_tx;
  [[sampler(5)]] sampler2D history_bent_tx;
  /* RGBA16F: R = accumulated visibility (m1), G = hit distance, B = moment2 (m2), A = history len */
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D accum_ao_img;
  /* RG32F: R = linear view depth, G = packed geometric normal for next frame disocclusion check */
  [[image(1, write, SFLOAT_32_32)]] image2D out_lin_depth_img;
  /* RGBA16F: R = vis, G = hit_norm, B = initial SVGF variance, A = history len */
  [[image(2, write, SFLOAT_16_16_16_16)]] image2D init_svgf_img;
  /* RG16F: octahedral shading normal unpacked once per pixel */
  [[image(3, write, SFLOAT_16_16)]] image2D out_guide_ns_img;
  /* RG16F: persistent temporal Bent Normal history & initial SVGF Bent Normal */
  [[image(4, write, SFLOAT_16_16)]] image2D accum_bent_img;
  [[image(5, write, SFLOAT_16_16)]] image2D init_bent_img;
};

struct SpatialResources {
  [[uniform(0)]] const RTAOData &rtao;
  [[sampler(0)]] sampler2D lin_depth_tx;
  [[sampler(1)]] sampler2D guide_ns_tx;
  [[sampler(2)]] sampler2D accum_ao_tx;
  [[sampler(3)]] sampler2D accum_bent_tx;
  /* RGBA16F: intermediate (vis, hit_norm, var, N) or final (macro_ao, micro_ao, pack_b, pack_a) */
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_ao_img;
  /* RG16F: intermediate & final filtered octahedral Bent Normal (slot 2 avoids RBUFS_VALUE_SLOT = 1) */
  [[image(2, write, SFLOAT_16_16)]] image2D out_bent_img;
  [[image(RBUFS_VALUE_SLOT, read_write, SFLOAT_16)]] image2DArray rp_value_img;
};

int2 clamp_px(int2 c, int2 sz)
{
  return clamp(c, int2(0), sz - int2(1));
}

float load_d_std(sampler2DDepth depth_tx, int2 c, int2 sz)
{
  return reverse_z::read(texelFetch(depth_tx, clamp_px(c, sz), 0).r);
}

bool is_sky(float d_std)
{
  return d_std >= 0.999999f;
}

float fast_linear_z(const ViewMatrices &view, float d_std)
{
  if (view.is_perspective()) {
    float ndc_z = d_std * 2.0f - 1.0f;
    float lin_z = view.winmat[3][2] / min(ndc_z + view.winmat[2][2], -1e-6f);
    return max(lin_z, 1e-3f);
  }
  float lin_z = d_std * (2.0f / max(abs(view.winmat[2][2]), 1e-6f));
  return max(lin_z, 1e-3f);
}

float d_std_from_linear_z(const ViewMatrices &view, float lin_z)
{
  if (view.is_perspective()) {
    float ndc_z = view.winmat[3][2] / max(lin_z, 1e-4f) - view.winmat[2][2];
    return clamp(ndc_z * 0.5f + 0.5f, 0.0f, 0.999998f);
  }
  return clamp(lin_z * abs(view.winmat[2][2]) * 0.5f, 0.0f, 0.999998f);
}

void build_orthonormal_basis(float3 N, float3 &T, float3 &B)
{
  float s = (N.z >= 0.0f) ? 1.0f : -1.0f;
  float a = -1.0f / (s + N.z);
  float b = N.x * N.y * a;
  T = float3(1.0f + s * N.x * N.x * a, s * b, -s * N.x);
  B = float3(b, s + N.y * N.y * a, -N.y);
}

float3 sample_cosine_hemisphere(float2 u, float3 N)
{
  float phi = 6.28318530718f * u.x;
  float cos_theta = sqrt(clamp(1.0f - u.y, 0.0f, 1.0f));
  float sin_theta = sqrt(clamp(u.y, 0.0f, 1.0f));
  float3 T, B;
  build_orthonormal_basis(N, T, B);
  return safe_normalize(T * (cos(phi) * sin_theta) + B * (sin(phi) * sin_theta) + N * cos_theta);
}

float3 load_geom_normal_oriented(const ::gbuffer::Reader &gbuf_reader,
                                 sampler2D prepass_normal_tx,
                                 int2 c,
                                 int2 sz,
                                 float3 V)
{
  int2 cc = clamp_px(c, sz);
  float3 raw = texelFetch(prepass_normal_tx, cc, 0).rgb;
  float3 ng;
  if (dot(raw, raw) > 1e-4f) {
    ng = safe_normalize(raw * 2.0f - 1.0f);
  }
  else {
    const ::gbuffer::Header hdr = gbuf_reader.read_header(cc);
    ng = (hdr.closure_len() > 0u) ? safe_normalize(gbuf_reader.read_normal(cc)) :
                                    float3(0.0f, 0.0f, 1.0f);
  }
  if (dot(ng, V) < 0.0f) {
    ng = -ng;
  }
  return ng;
}

float3 load_shading_normal(const ::gbuffer::Reader &gbuf_reader,
                           sampler2D prepass_normal_tx,
                           int2 c,
                           int2 sz,
                           float3 fallback_ng)
{
  int2 cc = clamp_px(c, sz);
  const ::gbuffer::Header hdr = gbuf_reader.read_header(cc);
  if (hdr.closure_len() > 0u) {
    return safe_normalize(gbuf_reader.read_normal(cc));
  }
  return fallback_ng;
}

float apply_ao_intensity(float vis, float intensity)
{
  float v = clamp(vis, 0.0f, 1.0f);
  if (intensity <= 1.0f) {
    return mix(1.0f, v, max(intensity, 0.0f));
  }
  return pow(max(v, 1e-4f), intensity);
}

/* Directional Bent-Normal Micro-Shadowing: only shadows light L when N_cone tilts AWAY from L
 * (i.e. an actual geometric occluder sits in L's direction) or inside deep cavities (ao_vis < 0.35).
 * Never darkens open surfaces under low/grazing sunset sunlight! */
float eval_aperture_micro_shadow(float3 Ns, float3 N_cone, float ao_vis, float3 L)
{
  float v = clamp(ao_vis, 0.0f, 1.0f);
  if (v >= 0.995f) {
    return 1.0f;
  }
  float nl_shade = clamp(dot(Ns, L), 0.0f, 1.0f);
  float nl_bent = clamp(dot(N_cone, L), -1.0f, 1.0f);
  float dir_deficit = clamp((nl_shade - nl_bent) / max(nl_shade, 0.14f), 0.0f, 1.0f);
  float deep_cavity = pow(clamp(1.0f - v, 0.0f, 1.0f), 2.4f);
  float occ = (1.0f - v) * clamp(dir_deficit * 1.5f + deep_cavity * 0.55f, 0.0f, 1.0f);
  return clamp(1.0f - occ, 0.0f, 1.0f);
}

[[compute, local_size(8, 8)]]
void rtao_trace_comp([[resource_table]] const TraceResources &srt,
                     [[resource_table]] const UtilityTexture &util_tx,
                     [[resource_table]] const rt_common::RTSceneBuffers &rt_bufs,
                     [[resource_table]] const ::gbuffer::Reader &gbuf_reader,
                     [[resource_table]] const draw::View &views,
                     [[global_invocation_id]] const uint3 global_id)
{
  const int2 trace_sz = srt.rtao.screen.xy;
  const int2 full_sz = srt.rtao.screen.zw;
  const int2 tc = int2(global_id.xy) + int2(0, srt.band_y);
  if (tc.x >= trace_sz.x || tc.y >= trace_sz.y) {
    return;
  }

  const int res_scale = srt.rtao.config.w;
  const int frame_idx = srt.rtao.config.y;
  const int2 sub_off = (res_scale > 1) ? int2(frame_idx & 1, (frame_idx >> 1) & 1) : int2(0);
  const int2 pc = clamp_px(tc * res_scale + sub_off, full_sz);

  const float d_std = load_d_std(srt.depth_tx, pc, full_sz);
  if (is_sky(d_std)) {
    imageStoreFast(srt.raw_ao_img, tc, float4(1.0f, 1.0f, 0.0f, 0.0f));
    return;
  }

  const ViewMatrices view = views.get(0);
  const float2 uv = (float2(pc) + 0.5f) / float2(full_sz);
  const float3 P = view.point_screen_to_world(float3(uv, d_std));
  const float3 V = view.is_perspective() ? safe_normalize(view.position() - P) : view.forward();

  float3 N_geom = load_geom_normal_oriented(gbuf_reader, srt.prepass_normal_tx, pc, full_sz, V);
  float3 N_shade = load_shading_normal(gbuf_reader, srt.prepass_normal_tx, pc, full_sz, N_geom);
  if (dot(N_shade, N_geom) < 0.0f) {
    N_shade = N_geom;
  }

  const float max_len = max(srt.rtao.params0.y, 1e-3f);
  const float normal_bias = srt.rtao.params0.z;
  const float falloff_power = max(srt.rtao.params0.w, 0.1f);
  const int sample_count = clamp(srt.rtao.config.x, 1, 64);
  const bool cull_back = (srt.rtao.config.z & RTAO_FLAG_CULL_BACKFACES) != 0;

  const float cam_dist = view.is_perspective() ? length(view.position() - P) :
                                                 (2.0f / max(abs(view.winmat[0][0]), 1e-4f));
  const float disp_vg_bias = max(texelFetch(srt.prepass_normal_tx, pc, 0).a, 0.0f);
  const float eff_bias = max(normal_bias, cam_dist * 2.5e-4f);
  const float3 P_orig = P + N_geom * (eff_bias + disp_vg_bias);
  const float t_min = eff_bias * 0.25f;

  /* Spatiotemporal Owen-scrambled Sobol Blue Noise + R2 golden progression. */
  const float4 bn = util_tx.fetch(float2(tc), UTIL_BLUE_NOISE_LAYER);
  float occ_sum = 0.0f;
  float hit_norm_sum = 0.0f;
  int hit_count = 0;
  float3 bent_acc = float3(0.0f);
  float3 occ_bent_acc = float3(0.0f);

  const uint ray_flags = (cull_back || disp_vg_bias > 1e-4f) ?
                             gpu_RayFlagsCullBackFacingTriangles :
                             0u;

  for (int s = 0; s < sample_count; s++) {
    const int seq_idx = (frame_idx % 64) * sample_count + s;
    float2 u = fract(bn.xy + float(seq_idx) * float2(0.7548776662f, 0.5698402910f));
    float3 dir = sample_cosine_hemisphere(u, N_shade);

    float ng_dot = dot(dir, N_geom);
    if (ng_dot < 0.05f) {
      dir = safe_normalize(dir + N_geom * (0.06f - ng_dot));
    }

    float sample_occ = 0.0f;

#ifdef GPU_EXT_RAY_QUERY
    rayQuery rq;
    rayQueryInitialize(
        rq, srt.scene_tlas, ray_flags, RT_INSTANCE_MASK_AO, P_orig, t_min, dir, max_len);
    int alpha_skips = 0;
    while (rayQueryProceed(rq)) {
      if (rayQueryGetIntersectionType(rq, false) == gpu_RayQueryCandidateIntersectionTriangle) {
        if (rt_common::rt_candidate_alpha_pass(rt_bufs,
                                               rayQueryGetIntersectionInstanceId(rq, false),
                                               rayQueryGetIntersectionPrimitiveIndex(rq, false),
                                               rayQueryGetIntersectionBarycentrics(rq, false),
                                               P_orig,
                                               dir,
                                               rayQueryGetIntersectionT(rq, false)))
        {
          rayQueryConfirmIntersection(rq);
        }
        else if (++alpha_skips >= 32) {
          break;
        }
      }
    }
    if (rayQueryGetIntersectionType(rq, true) != gpu_RayQueryCommittedIntersectionNone) {
      float hit_t = clamp(rayQueryGetIntersectionT(rq, true), 0.0f, max_len);
      float t_norm = hit_t / max_len;
      sample_occ = pow(clamp(1.0f - t_norm, 0.0f, 1.0f), falloff_power);
      hit_norm_sum += t_norm;
      hit_count++;
    }
#endif

    occ_sum += sample_occ;
    bent_acc += dir * max(1.0f - sample_occ, 0.02f);
    occ_bent_acc += dir * sample_occ;
  }

  const float inv_samples = 1.0f / float(sample_count);
  const float visibility = clamp(1.0f - (occ_sum * inv_samples), 0.0f, 1.0f);
  const float avg_hit_norm = (hit_count > 0) ? (hit_norm_sum / float(hit_count)) : 1.0f;
  const float3 b_vis_mean = bent_acc * inv_samples;
  const float3 b_cv_mean = N_shade * (2.0f / 3.0f) - occ_bent_acc * inv_samples;
  const float3 b_final = mix(b_vis_mean, b_cv_mean, visibility * visibility);
  const float3 N_bent = (dot(b_final, b_final) > 1e-6f) ? safe_normalize(b_final) : N_shade;
  const float2 oct_bent = rt_common::oct_encode_f2(N_bent);
  imageStoreFast(srt.raw_ao_img, tc, float4(visibility, avg_hit_norm, oct_bent.x, oct_bent.y));
}

[[compute, local_size(8, 8)]]
void rtao_temporal_comp([[resource_table]] const TemporalResources &srt,
                        [[resource_table]] const ::gbuffer::Reader &gbuf_reader,
                        [[resource_table]] const draw::View &views,
                        [[global_invocation_id]] const uint3 global_id)
{
  const int2 trace_sz = srt.rtao.screen.xy;
  const int2 full_sz = srt.rtao.screen.zw;
  const int2 pc = int2(global_id.xy);
  if (pc.x >= full_sz.x || pc.y >= full_sz.y) {
    return;
  }

  const int flags = srt.rtao.config.z;
  const bool write_depth = (flags & RTAO_FLAG_WRITE_LIN_DEPTH) != 0;
  const float d_std = load_d_std(srt.depth_tx, pc, full_sz);
  if (is_sky(d_std)) {
    if ((flags & RTAO_FLAG_TEMPORAL) != 0) {
      imageStoreFast(srt.accum_ao_img, pc, float4(1.0f, 1.0f, 1.0f, 0.0f));
      imageStoreFast(srt.accum_bent_img, pc, float4(0.0f));
    }
    imageStoreFast(srt.init_svgf_img, pc, float4(1.0f, 1.0f, 0.0f, 0.0f));
    imageStoreFast(srt.init_bent_img, pc, float4(0.0f));
    if (write_depth) {
      imageStoreFast(srt.out_lin_depth_img, pc, float4(1e6f, 0.0f, 0.0f, 0.0f));
    }
    return;
  }

  const ViewMatrices view = views.get(0);
  const float2 uv = (float2(pc) + 0.5f) / float2(full_sz);
  const float3 P0 = view.point_screen_to_world(float3(uv, d_std));
  const float3 V0 = view.is_perspective() ? safe_normalize(view.position() - P0) : view.forward();
  const float lin_z = fast_linear_z(view, d_std);
  const float3 N0 = load_geom_normal_oriented(gbuf_reader, srt.prepass_normal_tx, pc, full_sz, V0);
  const float3 Ns0 = load_shading_normal(gbuf_reader, srt.prepass_normal_tx, pc, full_sz, N0);
  if (write_depth) {
    imageStoreFast(srt.out_lin_depth_img, pc, rt_common::svgf_pack_depth_normal(lin_z, N0));
  }
  /* Always write full-res shading normal guide so final pass computes crisp Horizon AO. */
  imageStoreFast(srt.out_guide_ns_img, pc, float4(rt_common::oct_encode_f2(Ns0), 0.0f, 0.0f));

  const int res_scale = srt.rtao.config.w;
  const int frame_idx = srt.rtao.config.y;
  const int2 sub_off = (res_scale > 1) ? int2(frame_idx & 1, (frame_idx >> 1) & 1) : int2(0);
  const int2 base_tc = clamp_px(pc / res_scale, trace_sz);

  const bool use_temporal = (flags & RTAO_FLAG_TEMPORAL) != 0 &&
                            (flags & RTAO_FLAG_VALID_HISTORY) != 0;
  const bool do_denoise = (flags & RTAO_FLAG_DENOISE) != 0;
  if (res_scale == 1 && !use_temporal && !do_denoise) {
    float4 c0 = texelFetch(srt.raw_ao_tx, pc, 0);
    imageStoreFast(srt.init_svgf_img, pc, float4(c0.r, c0.g, 0.0f, 1.0f));
    imageStoreFast(srt.init_bent_img, pc, float4(c0.ba, 0.0f, 0.0f));
    return;
  }

  float best_w = 0.0f;
  float2 upsampled = float2(0.0f);
  float3 upsampled_bent = float3(0.0f);
  float m1 = 0.0f;
  float m2 = 0.0f;
  float m_wt = 0.0f;

  for (int dy = -1; dy <= 1; dy++) {
    for (int dx = -1; dx <= 1; dx++) {
      int2 tc = clamp_px(base_tc + int2(dx, dy), trace_sz);
      int2 ref_pc = clamp_px(tc * res_scale + sub_off, full_sz);
      float nd = load_d_std(srt.depth_tx, ref_pc, full_sz);
      if (is_sky(nd)) {
        continue;
      }
      float n_lin_z = fast_linear_z(view, nd);
      float3 nN = load_geom_normal_oriented(
          gbuf_reader, srt.prepass_normal_tx, ref_pc, full_sz, V0);

      float w_z = exp(-abs(n_lin_z - lin_z) / max(lin_z * 0.05f, 1e-3f));
      float w_n = pow(max(dot(N0, nN), 0.0f), 8.0f);
      float w_s = (dx == 0 && dy == 0) ? 1.0f : 0.5f;
      float w = max(w_z * w_n * w_s, 1e-5f);

      float4 sample_raw = texelFetch(srt.raw_ao_tx, tc, 0);
      upsampled += sample_raw.rg * w;
      upsampled_bent += rt_common::oct_to_dir(sample_raw.ba) * w;
      best_w += w;

      float mw = w_z * w_n;
      m1 += sample_raw.r * mw;
      m2 += sample_raw.r * sample_raw.r * mw;
      m_wt += mw;
    }
  }

  float4 center_raw = texelFetch(srt.raw_ao_tx, (res_scale == 1) ? pc : base_tc, 0);
  float2 cur_val = (res_scale == 1) ?
                       center_raw.rg :
                       ((best_w > 1e-5f) ? (upsampled / best_w) : center_raw.rg);
  float3 cur_bent = (res_scale == 1) ?
                        rt_common::oct_to_dir(center_raw.ba) :
                        ((best_w > 1e-5f) ? safe_normalize(upsampled_bent) :
                                            rt_common::oct_to_dir(center_raw.ba));

  const float mean = (m_wt > 1e-5f) ? (m1 / m_wt) : cur_val.r;
  const float var_spatial = max((m_wt > 1e-5f) ? (m2 / m_wt - mean * mean) : 0.0f, 0.0f);
  const float sigma = sqrt(var_spatial);

  float out_vis = cur_val.r;
  float out_hit = cur_val.g;
  float out_m2 = cur_val.r * cur_val.r;
  float3 out_bent = cur_bent;
  float hist_len = 1.0f;
  float init_var = max(var_spatial * 4.0f, 0.01f);

  if (use_temporal) {
    const bool is_static = (flags & RTAO_FLAG_STATIC_CAMERA) != 0;
    const float max_blend = clamp(srt.rtao.params1.w, 0.0f, 0.95f);
    bool reproj_ok = false;
    float4 hist_val = float4(0.0f);
    float3 hist_bent = cur_bent;

    if (is_static) {
      float2 prev_zn = texelFetch(srt.history_depth_tx, pc, 0).rg;
      if (rt_common::svgf_reproj_consistent(prev_zn, lin_z, N0, 0.05f, 0.85f)) {
        hist_val = texelFetch(srt.history_ao_tx, pc, 0);
        hist_bent = rt_common::oct_to_dir(texelFetch(srt.history_bent_tx, pc, 0).rg);
        reproj_ok = (hist_val.a > 0.5f);
      }
    }
    else {
      const float4 prev_clip = srt.rtao.history_persmat * float4(P0, 1.0f);
      if (prev_clip.w > 1e-5f) {
        const float2 prev_uv = (prev_clip.xy / prev_clip.w) * 0.5f + 0.5f;
        if (all(greaterThanEqual(prev_uv, float2(0.0f))) && all(lessThan(prev_uv, float2(1.0f)))) {
          const int2 prev_pc = clamp_px(int2(prev_uv * float2(full_sz)), full_sz);
          float2 prev_zn = texelFetch(srt.history_depth_tx, prev_pc, 0).rg;
          const float expected_prev_z = rt_common::expected_prev_linear_z(
              srt.rtao.history_persmat, prev_clip);
          if (rt_common::svgf_reproj_consistent(prev_zn, expected_prev_z, N0, 0.07f, 0.85f)) {
            hist_val = textureLod(srt.history_ao_tx, prev_uv, 0.0f);
            hist_bent = rt_common::oct_to_dir(texelFetch(srt.history_bent_tx, prev_pc, 0).rg);
            reproj_ok = (hist_val.a > 0.5f);
          }
        }
      }
    }

    if (reproj_ok) {
      const bool is_prog = is_static && ((flags & RTAO_FLAG_PROGRESSIVE) != 0);
      if (is_prog) {
        const float max_accum = float(max(srt.rtao.pass_ids.z, 8));
        hist_len = min(hist_val.a + 1.0f, max_accum);
        float alpha_p = 1.0f / hist_len;
        out_vis = mix(hist_val.r, cur_val.r, alpha_p);
        out_hit = mix(hist_val.g, cur_val.g, alpha_p);
        out_m2 = mix(max(hist_val.b, 0.0f), cur_val.r * cur_val.r, alpha_p);
        out_bent = safe_normalize(mix(hist_bent, cur_bent, alpha_p));
        float var_temp = max(out_m2 - out_vis * out_vis, 0.0f);
        init_var = var_temp / max(hist_len * 0.25f, 1.0f);
      }
      else {
        /* Hit-Distance Temporal Disocclusion (ReBLUR-style): immediately drops stale history when
         * a nearby occluder moves in/out over a static surface with unchanged depth & normal. */
        float max_hd = max(0.08f, max(cur_val.g, hist_val.g));
        float hd_diff = abs(cur_val.g - hist_val.g) / max_hd;
        float hd_conf = is_static ? 1.0f : clamp(1.0f - (hd_diff - 0.25f) * 2.0f, 0.15f, 1.0f);
        hist_len = max(1.0f, min(hist_val.a * hd_conf + 1.0f, 32.0f));

        float alpha_col = max(1.0f - max_blend, 1.0f / hist_len);
        float alpha_mom = max(0.2f, 1.0f / hist_len);
        float gamma = is_static ? mix(2.0f, 3.5f, cur_val.g) : mix(1.25f, 2.25f, cur_val.g);
        float clamped_vis = clamp(hist_val.r, mean - sigma * gamma, mean + sigma * gamma);
        out_vis = mix(clamped_vis, cur_val.r, alpha_col);
        out_hit = mix(hist_val.g, cur_val.g, clamp(alpha_col * 1.35f, 0.0f, 1.0f));
        out_m2 = mix(max(hist_val.b, 0.0f), cur_val.r * cur_val.r, alpha_mom);
        out_bent = safe_normalize(mix(hist_bent, cur_bent, clamp(alpha_col * 1.15f, 0.05f, 1.0f)));
        float var_temp = max(out_m2 - out_vis * out_vis, 0.0f);
        init_var = (hist_len < 4.0f) ?
                       mix(max(var_spatial * (4.0f / hist_len), var_temp),
                           var_temp,
                           (hist_len - 1.0f) / 3.0f) :
                       var_temp;
      }
    }
  }

  const float2 oct_out_bent = rt_common::oct_encode_f2(out_bent);
  if ((flags & RTAO_FLAG_TEMPORAL) != 0) {
    imageStoreFast(srt.accum_ao_img, pc, float4(out_vis, out_hit, out_m2, hist_len));
    imageStoreFast(srt.accum_bent_img, pc, float4(oct_out_bent, 0.0f, 0.0f));
  }
  imageStoreFast(srt.init_svgf_img, pc, float4(out_vis, out_hit, init_var, hist_len));
  imageStoreFast(srt.init_bent_img, pc, float4(oct_out_bent, 0.0f, 0.0f));
}

[[compute, local_size(8, 8)]]
void rtao_spatial_comp([[resource_table]] const SpatialResources &srt,
                       [[resource_table]] const LightRenderData &lights,
                       [[resource_table]] const draw::View &views,
                       [[global_invocation_id]] const uint3 global_id)
{
  const int2 full_sz = srt.rtao.screen.zw;
  const int2 pc = int2(global_id.xy);
  if (pc.x >= full_sz.x || pc.y >= full_sz.y) {
    return;
  }

  const int flags = srt.rtao.config.z;
  const bool is_final = (flags & RTAO_FLAG_FINAL_PASS) != 0;
  const float2 zn0 = texelFetch(srt.lin_depth_tx, pc, 0).rg;
  if (rt_common::svgf_is_sky_zn(zn0)) {
    /* Sky: macro=1, micro=1, cone_vis=1, direct_ms=1, N_bent=(0,0,1) -> oct=(0,0). */
    imageStoreFast(srt.out_ao_img, pc, float4(1.0f, 1.0f, 1.0f, 1.0f));
    imageStoreFast(srt.out_bent_img, pc, float4(0.0f));
    if (is_final && (flags & RTAO_FLAG_WRITE_AO_PASS) != 0 && srt.rtao.pass_ids.x >= 0) {
      imageStoreFast(srt.rp_value_img, int3(pc, srt.rtao.pass_ids.x), float4(1.0f));
    }
    return;
  }

  const float4 center = texelFetch(srt.accum_ao_tx, pc, 0);
  const float3 center_bent = rt_common::oct_to_dir(texelFetch(srt.accum_bent_tx, pc, 0).rg);
  const float lin_z = zn0.x;
  const float3 Ng0 = rt_common::svgf_unpack_normal_f32(zn0.y);
  const float3 Ns0 = rt_common::oct_to_dir(texelFetch(srt.guide_ns_tx, pc, 0).rg);

  const float intensity = srt.rtao.params0.x;
  const float max_len = max(srt.rtao.params0.y, 1e-3f);
  const float radius_param = srt.rtao.params1.x;
  const float direct_str = srt.rtao.params1.y;
  const int step = srt.rtao.pass_ids.y;
  const bool raw_dbg = (flags & RTAO_FLAG_RAW_DEBUG) != 0;
  const bool do_atrous = !raw_dbg && (flags & RTAO_FLAG_DENOISE) != 0 &&
                         (radius_param > 1e-3f) && (step > 0);

  float out_vis = center.r;
  float out_hit = clamp(center.g, 0.0f, 1.0f);
  float out_var = max(center.b, 0.0f);
  float3 out_bent = center_bent;

  if (do_atrous) {
    /* ReBLUR-style Physical Contact Sharpening: shrink wide A-Trous steps inside tight contact
     * seams (out_hit -> 0) once temporal history stabilizes, keeping 1-2px crevices razor-sharp. */
    const float hist_relax = mix(0.55f, 0.0f, clamp((center.a - 1.0f) / 4.0f, 0.0f, 1.0f));
    const float contact_scale = clamp(sqrt(out_hit * 2.5f) + hist_relax, 0.20f, 1.0f);
    const float eff_step_f = float(step) * clamp(radius_param / 0.6f, 0.25f, 2.5f) * contact_scale;

    if (eff_step_f >= 0.5f) {
      /* 3x3 Gaussian variance pre-filter (Schied et al. 2017 Section 4.3). */
      float var_sum = 0.0f;
      float var_wsum = 0.0f;
      for (int dy = -1; dy <= 1; dy++) {
        for (int dx = -1; dx <= 1; dx++) {
          int2 vc = clamp_px(pc + int2(dx, dy), full_sz);
          float kv = ((dx == 0) ? 1.0f : 0.5f) * ((dy == 0) ? 1.0f : 0.5f);
          float sv = max(texelFetch(srt.accum_ao_tx, vc, 0).b, 0.0f);
          var_sum += sv * kv;
          var_wsum += kv;
        }
      }
      const float var_filt = var_sum / max(var_wsum, 1e-5f);

      if (out_var > 1e-7f || var_filt > 1e-7f) {
        const float z_xp = texelFetch(srt.lin_depth_tx, clamp_px(pc + int2(1, 0), full_sz), 0).r;
        const float z_xm = texelFetch(srt.lin_depth_tx, clamp_px(pc - int2(1, 0), full_sz), 0).r;
        const float z_yp = texelFetch(srt.lin_depth_tx, clamp_px(pc + int2(0, 1), full_sz), 0).r;
        const float z_ym = texelFetch(srt.lin_depth_tx, clamp_px(pc - int2(0, 1), full_sz), 0).r;
        const float2 grad_z = rt_common::svgf_depth_grad(lin_z, z_xp, z_xm, z_yp, z_ym);

        const float contact_fac = mix(0.40f, 1.0f, clamp(out_hit * 2.2f, 0.0f, 1.0f));
        const float phi_l = max(radius_param * 4.2f * contact_fac, 0.07f);

        /* 2x2 Bayer per-pixel kernel rotation on wide passes breaks rectangular A-Trous banding. */
        float rot_c = 1.0f;
        float rot_s = 0.0f;
        if (eff_step_f >= 1.8f) {
          int bayer = (pc.x & 1) + ((pc.y & 1) << 1);
          float ang = float(bayer) * 0.39269908f; /* 0, 22.5, 45, 67.5 deg */
          rot_c = cos(ang);
          rot_s = sin(ang);
        }

        float sum_vis = center.r;
        float sum_hit = out_hit;
        float3 sum_bent = center_bent;
        float sum_w = 1.0f;
        float sum_w2_var = out_var;

        for (int dy = -1; dy <= 1; dy++) {
          for (int dx = -1; dx <= 1; dx++) {
            if (dx == 0 && dy == 0) {
              continue;
            }
            float2 f_off = float2(float(dx), float(dy)) * eff_step_f;
            float2 r_off = float2(f_off.x * rot_c - f_off.y * rot_s,
                                  f_off.x * rot_s + f_off.y * rot_c);
            int2 off = int2(round(r_off));
            if (off.x == 0 && off.y == 0) {
              off = int2(dx, dy);
            }
            int2 sc = pc + off;
            if (sc.x < 0 || sc.y < 0 || sc.x >= full_sz.x || sc.y >= full_sz.y) {
              continue;
            }
            float2 s_zn = texelFetch(srt.lin_depth_tx, sc, 0).rg;
            if (rt_common::svgf_is_sky_zn(s_zn)) {
              continue;
            }
            float s_lin_z = s_zn.x;
            float3 sNg = rt_common::svgf_unpack_normal_f32(s_zn.y);
            float3 sNs = rt_common::oct_to_dir(texelFetch(srt.guide_ns_tx, sc, 0).rg);
            float4 sv = texelFetch(srt.accum_ao_tx, sc, 0);
            float3 sb = rt_common::oct_to_dir(texelFetch(srt.accum_bent_tx, sc, 0).rg);

            float k_w = ((dx == 0) ? 1.0f : 0.5f) * ((dy == 0) ? 1.0f : 0.5f);
            float w_z = rt_common::svgf_weight_depth(lin_z, s_lin_z, off, grad_z, 1.5f);
            float w_ng = rt_common::svgf_weight_normal(Ng0, sNg, 32.0f);
            float w_ns = rt_common::svgf_weight_normal(Ns0, sNs, 18.0f);
            float w_l = rt_common::svgf_weight_luma(center.r, sv.r, var_filt, phi_l);
            /* Hit-distance bilateral weight stops sharp contact shadows bleeding onto silhouettes. */
            float w_hd = exp(-abs(out_hit - clamp(sv.g, 0.0f, 1.0f)) /
                             max(0.14f, max(out_hit, sv.g) * 0.65f));
            float w = k_w * w_z * w_ng * w_ns * w_l * w_hd;
            if (w > 1e-5f) {
              sum_vis += sv.r * w;
              sum_hit += clamp(sv.g, 0.0f, 1.0f) * w;
              sum_bent += sb * w;
              sum_w += w;
              sum_w2_var += w * w * max(sv.b, 0.0f);
            }
          }
        }

        out_vis = clamp(sum_vis / sum_w, 0.0f, 1.0f);
        out_hit = clamp(sum_hit / sum_w, 0.0f, 1.0f);
        out_bent = (dot(sum_bent, sum_bent) > 1e-6f) ? safe_normalize(sum_bent) : center_bent;
        out_var = sum_w2_var / max(sum_w * sum_w, 1e-8f);
      }
    }
  }

  if (is_final) {
    /* Subtle steep-crevice Normal-Map Horizon AO (>60 deg normal-map tilt only, max 10%) so flat
     * normal-mapped ground/rocks stay 100% clean while deep normal creases retain micro-relief. */
    const float cos_ns_ng = abs(dot(Ns0, Ng0));
    const float t_horiz = clamp((0.50f - cos_ns_ng) / 0.50f, 0.0f, 1.0f);
    const float horizon_vis = raw_dbg ? 1.0f : (1.0f - 0.10f * t_horiz * t_horiz);

    const float cone_intensity = (srt.rtao.pass_ids.w > 0) ?
                                     (float(srt.rtao.pass_ids.w) * 0.001f) :
                                     intensity;
    const float final_macro_ao = apply_ao_intensity(out_vis * horizon_vis, intensity);
    const float final_cone_vis = apply_ao_intensity(out_vis * horizon_vis, cone_intensity);

    /* Short-range Micro-Contact + Horizon AO (~2..18 cm fixed physical scale) for zero-AO^2
     * compositing over RTGI and RTR. */
    const float micro_len = min(0.18f, max_len * 0.25f);
    const float micro_geom_occ = (1.0f - out_vis) * exp(-(out_hit * max_len) / max(micro_len, 0.01f));
    const float micro_raw = clamp((1.0f - micro_geom_occ) * horizon_vis, 0.0f, 1.0f);
    const float final_micro_ao = apply_ao_intensity(micro_raw, intensity);
    const float final_cone_micro_vis = apply_ao_intensity(micro_raw, cone_intensity);

    float3 final_bent = out_bent;
    if (dot(final_bent, Ng0) < 0.0f) {
      final_bent = safe_normalize(final_bent - Ng0 * dot(final_bent, Ng0));
    }

    /* Directional Bent-Normal Micro-Shadowing across active scene lights. */
    float direct_ms = 1.0f;
    if (direct_str > 1e-4f) {
      const bool micro_only = (flags & RTAO_FLAG_DIRECT_MICRO_ONLY) != 0;
      const float cone_vis = micro_only ? final_cone_micro_vis : final_cone_vis;
      const float3 cone_dir = micro_only ? safe_normalize(final_bent + Ns0 * 0.35f) : final_bent;
      if (cone_vis < 0.995f) {
        const ViewMatrices view = views.get(0);
        const float2 uv = (float2(pc) + 0.5f) / float2(full_sz);
        const float d_std = d_std_from_linear_z(view, lin_z);
        const float3 P_ws = view.point_screen_to_world(float3(uv, d_std));

        float ms_sum = 0.0f;
        float w_sum = 0.0f;
        const LightCullingData &cull = lights.light_cull_buf;
        for (uint i = cull.local_lights_len; i < cull.items_count; i++) {
          const LightData l = lights.light_buf[i];
          float l_max = max(max(l.color.r, l.color.g), l.color.b);
          if (l_max <= 1e-6f) {
            continue;
          }
          const LightVector lv = LightVector::get(l, true, P_ws);
          float nl = max(dot(Ns0, lv.L), 0.0f);
          if (nl <= 1e-4f) {
            continue;
          }
          float w = l_max * eevee::light::power_get(l, LIGHT_DIFFUSE) * nl;
          if (w > 1e-6f) {
            ms_sum += eval_aperture_micro_shadow(Ns0, cone_dir, cone_vis, lv.L) * w;
            w_sum += w;
          }
        }
        const uint local_count = min(cull.visible_count, 16u);
        for (uint i = 0u; i < local_count; i++) {
          const LightData l = lights.light_buf[i];
          float l_max = max(max(l.color.r, l.color.g), l.color.b);
          if (l_max <= 1e-6f) {
            continue;
          }
          const LightVector lv = LightVector::get(l, false, P_ws);
          const float atten = light_attenuation_surface(l, false, lv);
          float nl = max(dot(Ns0, lv.L), 0.0f);
          if (atten < LIGHT_ATTENUATION_THRESHOLD || nl <= 1e-4f) {
            continue;
          }
          float w = l_max * atten * eevee::light::power_get(l, LIGHT_DIFFUSE) * nl;
          if (w > 1e-6f) {
            ms_sum += eval_aperture_micro_shadow(Ns0, cone_dir, cone_vis, lv.L) * w;
            w_sum += w;
          }
        }
        direct_ms = (w_sum > 1e-6f) ? clamp(ms_sum / w_sum, 0.0f, 1.0f) : 1.0f;
      }
    }

    imageStoreFast(
        srt.out_ao_img, pc, float4(final_macro_ao, final_micro_ao, final_cone_vis, direct_ms));
    imageStoreFast(srt.out_bent_img, pc, float4(rt_common::oct_encode_f2(final_bent), 0.0f, 0.0f));
    if ((flags & RTAO_FLAG_WRITE_AO_PASS) != 0 && srt.rtao.pass_ids.x >= 0) {
      const float rp_ao = (intensity > 1e-4f) ? final_macro_ao : final_cone_vis;
      imageStoreFast(srt.rp_value_img, int3(pc, srt.rtao.pass_ids.x), float4(rp_ao));
    }
  }
  else {
    imageStoreFast(srt.out_ao_img, pc, float4(out_vis, out_hit, out_var, center.a));
    imageStoreFast(srt.out_bent_img, pc, float4(rt_common::oct_encode_f2(out_bent), 0.0f, 0.0f));
  }
}

}  // namespace eevee::rtao

PipelineCompute eevee_rtao_trace(eevee::rtao::rtao_trace_comp);
PipelineCompute eevee_rtao_temporal(eevee::rtao::rtao_temporal_comp);
PipelineCompute eevee_rtao_spatial(eevee::rtao::rtao_spatial_comp);
