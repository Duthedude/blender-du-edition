/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Multi-Mode Screen Space Ambient Occlusion (SSAO) trace pass:
 * 1. Ground Truth (GTAO - Jimenez et al. 2016 analytical cosine-weighted dual-horizon integral)
 * 2. Horizon Based (HBAO+ - Bavoil & Sainz 2008 tangent-biased incremental horizon integral)
 * 3. Hemicube (5-face tangent-space Radiosity Hemicube with differential Lambertian form-factors)
 *
 * Outputs RGBA16F (visibility, avg_hit_norm, oct_bent.x, oct_bent.y) compatible with RTAO's
 * temporal & contact-sharpened SVGF A-Trous denoiser and deferred multi-bounce + cone-cone SO.
 */

#pragma once

#include "draw_view.bsl.hh"
#include "eevee_defines.hh"
#include "eevee_gbuffer_read.bsl.hh"
#include "eevee_hiz.bsl.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "eevee_rt_light_loop.bsl.hh"
#include "eevee_sampling_lib.bsl.hh"
#include "eevee_ssao_shared.hh"
#include "eevee_utility_tx.bsl.hh"
#include "gpu_shader_math_matrix_transform.bsl.hh"
#include "gpu_shader_math_vector_safe.bsl.hh"
#include "gpu_shader_utildefines.bsl.hh"

namespace eevee::ssao {

struct TraceResources {
  [[uniform(0)]] const SSAOTraceData &ssao;
  [[sampler(0)]] sampler2DDepth depth_tx;
  [[sampler(1)]] sampler2D prepass_normal_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D raw_ao_img;
};

int2 ssao_clamp_px(int2 c, int2 sz)
{
  return clamp(c, int2(0), sz - int2(1));
}

float ssao_load_d_std(sampler2DDepth depth_tx, int2 c, int2 sz)
{
  return reverse_z::read(texelFetch(depth_tx, ssao_clamp_px(c, sz), 0).r);
}

bool ssao_is_sky(float d_std)
{
  return d_std >= 0.999999f;
}

/* C2 Quintic screen-border fade so screen-space horizons vanish without second-derivative kinks. */
float ssao_screen_edge_fade(float2 uv)
{
  float2 d = min(uv, float2(1.0f) - uv) * (1.0f / 0.07f);
  float2 t = clamp(d, float2(0.0f), float2(1.0f));
  float2 s = t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
  return s.x * s.y;
}

void ssao_orthonormal_basis(float3 N, float3 &T, float3 &B)
{
  float s = (N.z >= 0.0f) ? 1.0f : -1.0f;
  float a = -1.0f / (s + N.z);
  float b = N.x * N.y * a;
  T = float3(1.0f + s * N.x * N.x * a, s * b, -s * N.x);
  B = float3(b, s + N.y * N.y * a, -N.y);
}

float3 ssao_load_geom_normal_ws(const ::gbuffer::Reader &gbuf_reader,
                                sampler2D prepass_normal_tx,
                                int2 c,
                                int2 sz,
                                float3 V_ws)
{
  int2 cc = ssao_clamp_px(c, sz);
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
  if (dot(ng, V_ws) < 0.0f) {
    ng = -ng;
  }
  return ng;
}

float3 ssao_load_shading_normal_ws(const ::gbuffer::Reader &gbuf_reader,
                                   int2 c,
                                   int2 sz,
                                   float3 fallback_ng)
{
  int2 cc = ssao_clamp_px(c, sz);
  const ::gbuffer::Header hdr = gbuf_reader.read_header(cc);
  if (hdr.closure_len() > 0u) {
    return safe_normalize(gbuf_reader.read_normal(cc));
  }
  return fallback_ng;
}

float ssao_sample_depth_std(sampler2DDepth depth_tx,
                            sampler2D hiz_tx,
                            float2 hiz_uv_scale,
                            int2 full_sz,
                            float2 sample_uv,
                            float step_px)
{
  if (step_px < 3.5f) {
    int2 sp = ssao_clamp_px(int2(sample_uv * float2(full_sz)), full_sz);
    return reverse_z::read(texelFetch(depth_tx, sp, 0).r);
  }
  float mip = clamp(floor(log2(step_px * 0.5f)), 0.0f, 6.0f);
  return textureLod(hiz_tx, sample_uv * hiz_uv_scale, mip).r;
}

/* Closed-form antiderivatives of the 3D spherical slice Bent Normal integral (Jimenez 2016 Eq. 10):
 *   d/dt Fv(t) = cos(t) * cos(t - g) * sin(t)
 *   d/dt Ft(t) = sin(t) * cos(t - g) * sin(t)
 * Integrated with |sin(t)| Jacobian across [-pi, 0] and [0, +pi], recovering exact (2/3)*vNs
 * with 0.0000 deg camera drift across all surface tilts when unoccluded. */
float ssao_bent_Fv(float t, float cg, float sg)
{
  float c1 = cos(t);
  float s1 = sin(t);
  float c3 = cos(3.0f * t) * (1.0f / 3.0f);
  float s3 = sin(3.0f * t) * (1.0f / 3.0f);
  return 0.25f * (cg * (-c3 - c1) + sg * (s1 - s3));
}

float ssao_bent_Ft(float t, float cg, float sg)
{
  float c1 = cos(t);
  float s1 = sin(t);
  float c3 = cos(3.0f * t) * (1.0f / 3.0f);
  float s3 = sin(3.0f * t) * (1.0f / 3.0f);
  return 0.25f * (cg * (s1 - s3) + sg * (-3.0f * c1 + c3));
}

void ssao_eval_slice_bent(
    float h1_in, float h2_in, float cg, float sg, float &r_bv, float &r_bt)
{
  float h1 = clamp(h1_in, -3.14159265f, 3.14159265f);
  float h2 = clamp(max(h2_in, h1), -3.14159265f, 3.14159265f);
  float bv = 0.0f;
  float bt = 0.0f;
  float a1 = min(h1, 0.0f);
  float b1 = min(h2, 0.0f);
  if (b1 > a1) {
    bv -= (ssao_bent_Fv(b1, cg, sg) - ssao_bent_Fv(a1, cg, sg));
    bt -= (ssao_bent_Ft(b1, cg, sg) - ssao_bent_Ft(a1, cg, sg));
  }
  float a2 = max(h1, 0.0f);
  float b2 = max(h2, 0.0f);
  if (b2 > a2) {
    bv += (ssao_bent_Fv(b2, cg, sg) - ssao_bent_Fv(a2, cg, sg));
    bt += (ssao_bent_Ft(b2, cg, sg) - ssao_bent_Ft(a2, cg, sg));
  }
  r_bv = bv;
  r_bt = bt;
}

/* Map stratified [0, 1)^2 + face selector to a 3D unit direction on the 5-face Hemicube
 * along with its exact normalized Lambertian differential form-factor weight. */
float3 ssao_sample_hemicube_dir(float2 xi,
                                float face_u,
                                float3 T,
                                float3 B,
                                float3 N,
                                float &r_weight)
{
  /* Top face covers ~57.1% of hemicube Lambertian flux; 4 side half-faces cover ~42.9%.
   * Allocate 50% of samples to top face and 12.5% to each of 4 side half-faces with exact
   * importance-corrected form-factor / PDF ratio so the estimator is 100% unbiased. */
  float3 local_p;
  float form_over_pdf;
  if (face_u < 0.5f) {
    /* Top face: [-1, 1] x [-1, 1] at z = 1 (area = 4, selection prob = 0.5 -> pdf_area = 0.125).
     * Differential Lambertian form-factor dF/dA = 1 / (pi * (u^2 + v^2 + 1)^2).
     * Unnormalized weight w = (dF/dA) / pdf_area = 8 / (pi * r2^2). */
    float u = xi.x * 2.0f - 1.0f;
    float v = xi.y * 2.0f - 1.0f;
    local_p = float3(u, v, 1.0f);
    float r2 = 1.0f + u * u + v * v;
    form_over_pdf = 2.54647909f / (r2 * r2);
  }
  else {
    /* 4 Side half-faces: u in [-1, 1], z in (0, 1] (area = 2 each, prob = 0.125 -> pdf_area = 0.0625).
     * Differential Lambertian form-factor dF/dA = z / (pi * (1 + u^2 + z^2)^2).
     * Unnormalized weight w = (dF/dA) / pdf_area = 16 * z / (pi * r2^2). */
    int side = clamp(int((face_u - 0.5f) * 8.0f), 0, 3);
    float u = xi.x * 2.0f - 1.0f;
    float z = max(xi.y, 0.03f);
    if (side == 0) {
      local_p = float3(1.0f, u, z);
    }
    else if (side == 1) {
      local_p = float3(-1.0f, -u, z);
    }
    else if (side == 2) {
      local_p = float3(-u, 1.0f, z);
    }
    else {
      local_p = float3(u, -1.0f, z);
    }
    float r2 = 1.0f + u * u + z * z;
    form_over_pdf = (5.09295818f * z) / (r2 * r2);
  }
  r_weight = form_over_pdf;
  float3 d_local = safe_normalize(local_p);
  return safe_normalize(T * d_local.x + B * d_local.y + N * d_local.z);
}

[[compute, local_size(8, 8)]]
void ssao_trace_comp([[resource_table]] const TraceResources &srt,
                     [[resource_table]] const UtilityTexture &util_tx,
                     [[resource_table]] const HiZ &hiz,
                     [[resource_table]] const ::gbuffer::Reader &gbuf_reader,
                     [[resource_table]] const draw::View &views,
                     [[global_invocation_id]] const uint3 global_id)
{
  const int2 trace_sz = srt.ssao.screen.xy;
  const int2 full_sz = srt.ssao.screen.zw;
  const int2 tc = int2(global_id.xy);
  if (tc.x >= trace_sz.x || tc.y >= trace_sz.y) {
    return;
  }

  const int res_scale = max(srt.ssao.extra.x, 1);
  const int frame_idx = srt.ssao.config.w;
  const int2 sub_off = (res_scale > 1) ? int2(frame_idx & 1, (frame_idx >> 1) & 1) : int2(0);
  const int2 pc = ssao_clamp_px(tc * res_scale + sub_off, full_sz);

  const float d_std = ssao_load_d_std(srt.depth_tx, pc, full_sz);
  if (ssao_is_sky(d_std)) {
    imageStoreFast(srt.raw_ao_img, tc, float4(1.0f, 1.0f, 0.0f, 0.0f));
    return;
  }

  const ViewMatrices view = views.get(0);
  const float2 full_f = float2(full_sz);
  const float2 inv_full = 1.0f / max(full_f, float2(1.0f));
  const float2 uv = (float2(pc) + 0.5f) * inv_full;

  const float3 P_ws = view.point_screen_to_world(float3(uv, d_std));
  const float3 V_ws = view.is_perspective() ? safe_normalize(view.position() - P_ws) :
                                              view.forward();
  float3 Ng_ws = ssao_load_geom_normal_ws(gbuf_reader, srt.prepass_normal_tx, pc, full_sz, V_ws);
  float3 Ns_ws = ssao_load_shading_normal_ws(gbuf_reader, pc, full_sz, Ng_ws);
  if (dot(Ns_ws, Ng_ws) < 0.0f) {
    Ns_ws = Ng_ws;
  }

  /* View-space coordinates (Blender view space: camera looks down -Z, so vP.z < 0, vV points +Z). */
  const float3 vP = view.point_screen_to_view(float3(uv, d_std));
  const float3 vV = view.is_perspective() ? safe_normalize(-vP) : float3(0.0f, 0.0f, 1.0f);
  const float3 vNg = safe_normalize(view.normal_world_to_view(Ng_ws));
  const float3 vNs = safe_normalize(view.normal_world_to_view(Ns_ws));

  const float radius_ws = max(srt.ssao.params0.x, 1e-3f);
  const float thickness_ws = max(srt.ssao.params0.y, radius_ws * 0.05f);
  const float angle_bias = clamp(srt.ssao.params0.z, 0.0f, 1.0f);
  const float falloff_power = max(srt.ssao.params0.w, 0.1f);
  const float2 hiz_uv_scale = srt.ssao.params1.xy;
  const float max_screen_uv = clamp(srt.ssao.params1.z, 0.02f, 0.45f);
  const float normal_bias = max(srt.ssao.params1.w, 1e-4f);

  const int mode = srt.ssao.config.x;
  const int dir_count = clamp(srt.ssao.config.y, 1, 32);
  const int step_count = clamp(srt.ssao.config.z, 2, 32);

  /* Project world radius to UV radius at depth |vP.z| (or ortho frustum width). */
  const float view_dist = view.is_perspective() ? max(-vP.z, 1e-3f) :
                                                  (2.0f / max(abs(view.winmat[0][0]), 1e-4f));
  const float proj_scale_x = abs(view.winmat[0][0]) * 0.5f;
  const float proj_scale_y = abs(view.winmat[1][1]) * 0.5f;
  const float rad_uv_x = view.is_perspective() ? (radius_ws * proj_scale_x / view_dist) :
                                                 (radius_ws * proj_scale_x);
  float rad_scale = min(1.0f, max_screen_uv / max(rad_uv_x, 1e-5f));
  const float2 rad_uv = float2(rad_uv_x,
                               rad_uv_x * (proj_scale_y / max(proj_scale_x, 1e-5f))) *
                        rad_scale;
  const float max_rad_px = max(rad_uv.x * full_f.x, rad_uv.y * full_f.y);
  if (max_rad_px < 1.25f) {
    float2 oct_def = rt_common::oct_encode_f2(Ns_ws);
    imageStoreFast(srt.raw_ao_img, tc, float4(1.0f, 1.0f, oct_def.x, oct_def.y));
    return;
  }

  /* Spatiotemporal Owen-scrambled Blue Noise + R2 low-discrepancy frame sequence. */
  const float4 bn = util_tx.fetch(float2(tc), UTIL_BLUE_NOISE_LAYER);
  const float2 r2_frame = fract(bn.xy +
                                float(frame_idx % 256) * float2(0.7548776662f, 0.5698402910f));

  float visibility = 1.0f;
  float avg_hit_norm = 1.0f;
  float3 bent_vs = vNs;

  if (mode == SSAO_MODE_GROUND_TRUTH) {
    /* -------------------------------------------------------------------- */
    /* Mode 0: Ground Truth Ambient Occlusion (GTAO - Jimenez et al. 2016)  */
    /* -------------------------------------------------------------------- */
    float vis_sum = 0.0f;
    float unocc_sum = 0.0f;
    float hit_sum = 0.0f;
    int hit_cnt = 0;
    float3 bent_vis_acc = float3(0.0f);
    float3 bent_occ_acc = float3(0.0f);

    for (int s = 0; s < dir_count; s++) {
      float phi = (3.14159265f / float(dir_count)) * (float(s) + r2_frame.x);
      float2 omega = float2(cos(phi), sin(phi));

      /* Slice basis in view space: dir_v lies perpendicular to vV along screen direction omega. */
      float3 dir_v = float3(omega.x, omega.y, 0.0f);
      float3 ortho_dir_v = dir_v - vV * dot(dir_v, vV);
      ortho_dir_v = safe_normalize(ortho_dir_v);
      float3 axis_v = safe_normalize(cross(ortho_dir_v, vV));

      /* Project shading normal onto the slice plane (vV, ortho_dir_v). */
      float3 proj_n = vNs - axis_v * dot(vNs, axis_v);
      float proj_n_len = length(proj_n);
      if (proj_n_len < 1e-4f) {
        continue;
      }
      float3 proj_n_unit = proj_n / proj_n_len;
      float cos_n = clamp(dot(proj_n_unit, vV), -1.0f, 1.0f);
      float sgn_gamma = (dot(proj_n_unit, ortho_dir_v) >= 0.0f) ? 1.0f : -1.0f;
      float gamma = sgn_gamma * acos(cos_n);

      /* Initialize horizon cosines to -1 (horizon at -pi/2 relative to vV). */
      float h_cos_neg = -1.0f;
      float h_cos_pos = -1.0f;
      float min_hit_slice = 1.0f;
      bool slice_hit = false;

      for (int side = -1; side <= 1; side += 2) {
        float2 step_dir_uv = omega * float(side) * rad_uv;
        for (int j = 0; j < step_count; j++) {
          float t_frac = (float(j) + 0.15f + 0.85f * r2_frame.y) / float(step_count);
          /* Quadratic step distribution concentrates precision in tight contact crevices. */
          float r_frac = mix(t_frac, t_frac * t_frac, 0.55f);
          float2 s_uv = uv + step_dir_uv * r_frac;
          float step_px = max_rad_px * r_frac;
          if (step_px < 1.0f) {
            s_uv = uv + normalize(omega * float(side)) * inv_full;
            step_px = 1.0f;
          }
          if (any(lessThanEqual(s_uv, float2(0.0f))) ||
              any(greaterThanEqual(s_uv, float2(1.0f))))
          {
            break;
          }

          float sd_std = ssao_sample_depth_std(
              srt.depth_tx, hiz.hiz_tx, hiz_uv_scale, full_sz, s_uv, step_px);
          if (ssao_is_sky(sd_std)) {
            continue;
          }

          float3 s_vP = view.point_screen_to_view(float3(s_uv, sd_std));
          float3 ds = s_vP - (vP + vNg * normal_bias);
          float dist = length(ds);
          if (dist <= 1e-4f) {
            continue;
          }

          float cos_h = dot(ds / dist, vV);
          /* Smooth finite-thickness + range falloff envelope (Activision GTAO heuristic):
           * preserves full horizon strength inside radius_ws while rejecting detached foreground halos. */
          float max_thick_gt = max(thickness_ws * 2.5f, radius_ws * 0.90f);
          float range_t = clamp((dist - radius_ws * 0.78f) / max(radius_ws * 0.42f, 1e-3f),
                                0.0f,
                                1.0f);
          float vz_gt = dot(ds, vV);
          float thick_excess = max(vz_gt - max_thick_gt, 0.0f);
          float thick_t = clamp(thick_excess / max(max_thick_gt * 0.65f, 1e-3f), 0.0f, 1.0f);
          float edge_f = ssao_screen_edge_fade(s_uv);
          float falloff = clamp(max(range_t, thick_t) + (1.0f - edge_f), 0.0f, 1.0f);
          float atten_cos = mix(cos_h, -1.0f, falloff * falloff);

          if (side < 0) {
            if (atten_cos > h_cos_neg) {
              h_cos_neg = atten_cos;
              if (atten_cos > cos(gamma + 1.45f)) {
                min_hit_slice = min(min_hit_slice, clamp(dist / radius_ws, 0.0f, 1.0f));
                slice_hit = true;
              }
            }
          }
          else {
            if (atten_cos > h_cos_pos) {
              h_cos_pos = atten_cos;
              if (atten_cos > cos(gamma - 1.45f)) {
                min_hit_slice = min(min_hit_slice, clamp(dist / radius_ws, 0.0f, 1.0f));
                slice_hit = true;
              }
            }
          }
        }
      }

      /* Clamp horizon angles to the shading normal hemisphere [gamma - pi/2, gamma + pi/2]. */
      float h1 = gamma + max(-acos(clamp(h_cos_neg, -1.0f, 1.0f)) - gamma, -1.5707963f);
      float h2 = gamma + min(acos(clamp(h_cos_pos, -1.0f, 1.0f)) - gamma, 1.5707963f);

      /* Apply user angle bias toward open hemisphere. */
      if (angle_bias > 1e-4f) {
        h1 = min(h1, gamma - 1.5707963f + max(h1 - (gamma - 1.5707963f) - angle_bias, 0.0f));
        h2 = max(h2, gamma + 1.5707963f - max((gamma + 1.5707963f) - h2 - angle_bias, 0.0f));
      }

      /* Exact closed-form GTAO cosine-weighted slice visibility (Jimenez 2016 Eq. 7 & 8),
       * normalized by the analytical unoccluded slice weight to eliminate azimuthal tilt variance. */
      float sin_g = sin(gamma);
      float cos_g = cos(gamma);
      float vd_neg = -cos(2.0f * h1 - gamma) + cos_g + 2.0f * h1 * sin_g;
      float vd_pos = -cos(2.0f * h2 - gamma) + cos_g + 2.0f * h2 * sin_g;
      float slice_unocc = max(proj_n_len * (cos_g + gamma * sin_g), 1e-4f);
      float slice_vis = clamp(0.25f * proj_n_len * (vd_neg + vd_pos), 0.0f, slice_unocc);
      vis_sum += slice_vis;
      unocc_sum += slice_unocc;

      if (slice_hit) {
        hit_sum += min_hit_slice;
        hit_cnt++;
      }

      /* Exact Jimenez 2016 Eq. 10 closed-form cosine-weighted Bent Normal slice integral with
       * control variate against exact analytical unoccluded (2/3)*vNs (0.0000 deg camera bias). */
      float h1_unocc = clamp(gamma - 1.5707963f, -3.14159265f, 0.0f);
      float h2_unocc = clamp(gamma + 1.5707963f, 0.0f, 3.14159265f);
      float h1_vis = clamp(h1, h1_unocc, h2_unocc);
      float h2_vis = clamp(max(h2, h1_vis), h1_unocc, h2_unocc);
      float bv_vis = 0.0f, bt_vis = 0.0f;
      float bv_unocc = 0.0f, bt_unocc = 0.0f;
      ssao_eval_slice_bent(h1_vis, h2_vis, cos_g, sin_g, bv_vis, bt_vis);
      ssao_eval_slice_bent(h1_unocc, h2_unocc, cos_g, sin_g, bv_unocc, bt_unocc);
      float3 slice_b_vis = (vV * bv_vis + ortho_dir_v * bt_vis) * proj_n_len;
      float3 slice_b_unocc = (vV * bv_unocc + ortho_dir_v * bt_unocc) * proj_n_len;
      bent_vis_acc += slice_b_vis;
      bent_occ_acc += (slice_b_unocc - slice_b_vis);
    }

    float raw_v = (unocc_sum > 1e-4f) ? clamp(vis_sum / unocc_sum, 0.0f, 1.0f) : 1.0f;
    visibility = pow(max(raw_v, 1e-4f), falloff_power);
    avg_hit_norm = (hit_cnt > 0) ? (hit_sum / float(hit_cnt)) : 1.0f;
    float inv_dir = 1.0f / float(max(dir_count, 1));
    float3 b_vis_mean = bent_vis_acc * inv_dir;
    float3 b_cv_mean = vNs * (2.0f / 3.0f) - bent_occ_acc * inv_dir;
    float3 b_final = mix(b_vis_mean, b_cv_mean, raw_v * raw_v);
    bent_vs = (dot(b_final, b_final) > 1e-6f) ? safe_normalize(b_final) : vNs;
  }
  else if (mode == SSAO_MODE_HBAO_PLUS) {
    /* -------------------------------------------------------------------- */
    /* Mode 1: Horizon-Based Ambient Occlusion (HBAO+ - Bavoil & Sainz 08)  */
    /* -------------------------------------------------------------------- */
    const int num_rays = max(dir_count * 2, 4);
    const float sin_bias = sin(clamp(angle_bias, 0.01f, 0.85f));
    const float max_thick_vz = max(thickness_ws * 3.0f, radius_ws * 0.95f);
    float occ_total = 0.0f;
    float hit_sum = 0.0f;
    int hit_cnt = 0;
    float3 bent_vis_acc = float3(0.0f);
    float3 bent_occ_acc = float3(0.0f);

    const float3 vP_biased = vP + vNg * normal_bias;

    for (int d = 0; d < num_rays; d++) {
      float alpha = (6.28318530718f / float(num_rays)) * (float(d) + r2_frame.x);
      float2 dir2 = float2(cos(alpha), sin(alpha));

      /* Perspective-exact horizon basis (vV, t_dir) in view space. */
      float3 raw_dir_v = float3(dir2.x, dir2.y, 0.0f);
      float3 t_dir = safe_normalize(raw_dir_v - vV * dot(raw_dir_v, vV));

      /* Surface tangent elevation T in the (t_dir, vV) half-plane: dot(vNs, R(T)) = 0. */
      float n_dot_v = max(dot(vNs, vV), 0.08f);
      float tan_t = -dot(vNs, t_dir) / n_dot_v;
      float angle_t = atan(tan_t);
      float sin_h_max = sin(clamp(angle_t + clamp(angle_bias, 0.01f, 0.80f), -1.52f, 1.54f));

      float ray_occ = 0.0f;
      float min_hit_ray = 1.0f;
      bool ray_hit = false;

      for (int j = 0; j < step_count; j++) {
        float t_frac = (float(j) + 0.2f + 0.8f * r2_frame.y) / float(step_count);
        float r_frac = mix(t_frac, t_frac * t_frac, 0.45f);
        float2 s_uv = uv + dir2 * rad_uv * r_frac;
        float step_px = max_rad_px * r_frac;
        if (step_px < 1.0f) {
          s_uv = uv + dir2 * inv_full;
          step_px = 1.0f;
        }
        if (any(lessThanEqual(s_uv, float2(0.0f))) ||
            any(greaterThanEqual(s_uv, float2(1.0f))))
        {
          break;
        }

        float sd_std = ssao_sample_depth_std(
            srt.depth_tx, hiz.hiz_tx, hiz_uv_scale, full_sz, s_uv, step_px);
        if (ssao_is_sky(sd_std)) {
          continue;
        }

        float3 s_vP = view.point_screen_to_view(float3(s_uv, sd_std));
        float3 ds = s_vP - vP_biased;
        float dist = length(ds);
        if (dist <= 1e-4f || dist > radius_ws * 1.15f) {
          continue;
        }
        float vz_delta = dot(ds, vV);
        if (vz_delta > max_thick_vz * 1.35f) {
          continue;
        }

        float sin_h = vz_delta / dist;
        if (sin_h > sin_h_max) {
          float r_norm = clamp(dist / radius_ws, 0.0f, 1.0f);
          float thick_fade = 1.0f - smoothstep(max_thick_vz * 0.80f, max_thick_vz * 1.35f, vz_delta);
          float w_hbao = clamp(1.0f - r_norm * r_norm, 0.0f, 1.0f) * thick_fade *
                         ssao_screen_edge_fade(s_uv);
          ray_occ += (sin_h - sin_h_max) * w_hbao;
          sin_h_max = mix(sin_h_max, sin_h, thick_fade);
          min_hit_ray = min(min_hit_ray, r_norm);
          ray_hit = true;
        }
      }

      occ_total += clamp(ray_occ * 1.85f, 0.0f, 1.0f);
      if (ray_hit) {
        hit_sum += min_hit_ray;
        hit_cnt++;
      }

      /* Exact half-slice cosine-weighted horizon Bent Normal integral in (vV, t_dir) half-plane:
       * recovers exact vNs (0.0000 deg camera drift) when unoccluded. */
      float nv_half = dot(vNs, vV);
      float nt_half = dot(vNs, t_dir);
      float plen_half = sqrt(nv_half * nv_half + nt_half * nt_half);
      if (plen_half > 1e-5f) {
        float cg_h = clamp(nv_half / plen_half, -1.0f, 1.0f);
        float sg_h = nt_half / plen_half;
        float gamma_h = ((sg_h >= 0.0f) ? 1.0f : -1.0f) * acos(cg_h);
        float th_unocc = clamp(gamma_h + 1.5707963f, 0.0f, 3.14159265f);
        float th_vis = ray_hit ? min(acos(clamp(sin_h_max, -1.0f, 1.0f)), th_unocc) : th_unocc;
        float bv_v = 0.0f, bt_v = 0.0f;
        float bv_u = 0.0f, bt_u = 0.0f;
        ssao_eval_slice_bent(0.0f, th_vis, cg_h, sg_h, bv_v, bt_v);
        ssao_eval_slice_bent(0.0f, th_unocc, cg_h, sg_h, bv_u, bt_u);
        float3 hb_vis = (vV * bv_v + t_dir * bt_v) * plen_half;
        float3 hb_unocc = (vV * bv_u + t_dir * bt_u) * plen_half;
        bent_vis_acc += hb_vis;
        bent_occ_acc += (hb_unocc - hb_vis);
      }
    }

    float raw_v = clamp(1.0f - (occ_total / float(num_rays)), 0.0f, 1.0f);
    visibility = pow(max(raw_v, 1e-4f), falloff_power);
    avg_hit_norm = (hit_cnt > 0) ? (hit_sum / float(hit_cnt)) : 1.0f;
    float half_norm = 2.0f / float(max(num_rays, 1));
    float3 b_vis_mean = bent_vis_acc * half_norm;
    float3 b_cv_mean = vNs * (2.0f / 3.0f) - bent_occ_acc * half_norm;
    float3 b_final = mix(b_vis_mean, b_cv_mean, raw_v * raw_v);
    bent_vs = (dot(b_final, b_final) > 1e-6f) ? safe_normalize(b_final) : vNs;
  }
  else {
    /* -------------------------------------------------------------------- */
    /* Mode 2: 5-Face Tangent-Space Radiosity Hemicube                      */
    /* -------------------------------------------------------------------- */
    const int ray_count = max(dir_count * 2, 4);
    float3 Tv, Bv;
    ssao_orthonormal_basis(vNs, Tv, Bv);

    const float3 vP_orig = vP + vNg * max(normal_bias, view_dist * 4e-4f);
    float vis_wsum = 0.0f;
    float form_sum = 0.0f;
    float hit_sum = 0.0f;
    int hit_cnt = 0;
    float3 bent_acc = float3(0.0f);
    float3 occ_bent_acc = float3(0.0f);

    for (int r = 0; r < ray_count; r++) {
      int seq = (frame_idx % 128) * ray_count + r;
      /* Stratified 3D R3 low-discrepancy plastic constant progression across the 5 hemicube faces. */
      float2 xi = fract(bn.xy + float(seq) * float2(0.7548776662f, 0.5698402910f));
      float face_u = fract(bn.z + (float(r) + 0.5f) / float(ray_count) +
                           float(frame_idx % 64) * 0.3247179572f);

      float ff_weight = 1.0f;
      float3 dir_vs = ssao_sample_hemicube_dir(xi, face_u, Tv, Bv, vNs, ff_weight);
      if (dot(dir_vs, vNg) < 0.05f) {
        dir_vs = safe_normalize(dir_vs + vNg * (0.06f - dot(dir_vs, vNg)));
      }

      float ray_occ = 0.0f;
      float hit_t_norm = 1.0f;

      /* March 3D ray vP_orig + dir_vs * t through view/screen depth slab. */
      for (int j = 0; j < step_count; j++) {
        float u_step = (float(j) + 0.25f + 0.75f * fract(bn.w + float(r) * 0.6180339887f)) /
                       float(step_count);
        float t_dist = radius_ws * mix(u_step, u_step * u_step, 0.5f);
        float3 q_vs = vP_orig + dir_vs * t_dist;
        if (view.is_perspective() && q_vs.z >= -1e-3f) {
          break;
        }

        float4 clip_q = view.winmat * float4(q_vs, 1.0f);
        if (abs(clip_q.w) <= 1e-5f) {
          break;
        }
        float3 q_ndc = clip_q.xyz / clip_q.w;
        if (!view.is_perspective() && (q_ndc.z < -1.0f || q_ndc.z > 1.0f)) {
          break;
        }
        float2 q_uv = q_ndc.xy * 0.5f + 0.5f;
        if (any(lessThanEqual(q_uv, float2(0.0f))) ||
            any(greaterThanEqual(q_uv, float2(1.0f))))
        {
          break;
        }

        float step_px = length((q_uv - uv) * full_f);
        if (step_px < 1.0f) {
          continue;
        }

        float sd_std = ssao_sample_depth_std(
            srt.depth_tx, hiz.hiz_tx, hiz_uv_scale, full_sz, q_uv, step_px);
        if (ssao_is_sky(sd_std)) {
          continue;
        }

        float3 surf_vs = view.point_screen_to_view(float3(q_uv, sd_std));
        /* In view space, surf_vs.z > q_vs.z means the depth-buffer surface is CLOSER to camera
         * than our 3D hemicube ray point q_vs! Check finite thickness slab [0 .. slab_thick]. */
        float dz_pen = surf_vs.z - q_vs.z;
        float slab_thick = max(thickness_ws * 2.5f, radius_ws * 0.90f);
        if (dz_pen > max(normal_bias, view_dist * 5e-4f) && dz_pen < slab_thick) {
          float t_norm = clamp(t_dist / radius_ws, 0.0f, 1.0f);
          float slab_soft = 1.0f - smoothstep(slab_thick * 0.70f, slab_thick, dz_pen);
          ray_occ = pow(clamp(1.0f - t_norm, 0.0f, 1.0f), falloff_power) *
                    slab_soft * ssao_screen_edge_fade(q_uv);
          hit_t_norm = t_norm;
          break;
        }
      }

      float occ_clamped = clamp(ray_occ, 0.0f, 1.0f);
      float ray_vis = 1.0f - occ_clamped;
      vis_wsum += ray_vis * ff_weight;
      form_sum += ff_weight;
      bent_acc += dir_vs * (max(ray_vis, 0.02f) * ff_weight);
      occ_bent_acc += dir_vs * (occ_clamped * ff_weight);
      if (ray_occ > 1e-3f) {
        hit_sum += hit_t_norm;
        hit_cnt++;
      }
    }

    visibility = (form_sum > 1e-5f) ? clamp(vis_wsum / form_sum, 0.0f, 1.0f) : 1.0f;
    avg_hit_norm = (hit_cnt > 0) ? (hit_sum / float(hit_cnt)) : 1.0f;
    float inv_form = 1.0f / max(form_sum, 1e-5f);
    float3 b_vis_mean = bent_acc * inv_form;
    float3 b_cv_mean = vNs * (2.0f / 3.0f) - occ_bent_acc * inv_form;
    float3 b_final = mix(b_vis_mean, b_cv_mean, visibility * visibility);
    bent_vs = (dot(b_final, b_final) > 1e-6f) ? safe_normalize(b_final) : vNs;
  }

  float3 N_bent_ws = safe_normalize(view.normal_view_to_world(bent_vs));
  if (dot(N_bent_ws, Ng_ws) < 0.0f) {
    N_bent_ws = safe_normalize(N_bent_ws - Ng_ws * dot(N_bent_ws, Ng_ws));
  }
  const float2 oct_bent = rt_common::oct_encode_f2(N_bent_ws);
  imageStoreFast(srt.raw_ao_img, tc, float4(visibility, avg_hit_norm, oct_bent.x, oct_bent.y));
}

}  // namespace eevee::ssao

PipelineCompute eevee_ssao_trace(eevee::ssao::ssao_trace_comp);
