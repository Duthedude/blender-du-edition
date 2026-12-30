/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Hardware Ray-Traced Direct Illumination (RTDI) using Vulkan VK_KHR_ray_query.
 * Evaluates ALL SUN + visible local lights via EEVEE's exact native LTC analytic integration
 * paired with hardware ray-traced contact-hardening soft shadows, plus CDF + ReSTIR DI
 * importance-sampled emissive mesh triangles (with bindless textured emission, closed-mesh
 * single-sided culling, solid-angle-broadened GGX specular, and verified temporal/spatial reuse).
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
#include "eevee_rt_scene_shared.hh"
#include "eevee_rtdi_shared.hh"
#include "eevee_utility_tx.bsl.hh"
#include "eevee_velocity_shared.hh"
#include "eevee_visual_env_shared.hh"
#include "gpu_shader_math_vector_safe.bsl.hh"
#include "gpu_shader_utildefines.bsl.hh"

namespace eevee::rtdi {

struct EmissiveTriBuffer {
  [[storage(12, read)]] const RTEmissiveTriData (&rt_emissive_tris)[];
};

/* Note: UtilityTexture binds sampler(RBUFS_UTILITY_TEX_SLOT == 2); keep slots disjoint. */
struct TraceResources {
  [[uniform(0)]] const RTDIData &rtdi;
  [[uniform(1)]] const VisualEnvData &ve;
  [[sampler(0)]] sampler2DDepth depth_tx;
  [[sampler(1)]] sampler2D prepass_normal_tx;
  [[sampler(3)]] sampler2D prev_res0_tx;
  [[sampler(4)]] sampler2D prev_res1_tx;
  [[sampler(5)]] sampler2D cloud_shadow_tx;
  [[sampler(6)]] sampler2D vector_tx;
  [[acceleration_structure(0)]] const accelerationStructure scene_tlas;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D raw_diff_img;
  [[image(1, write, SFLOAT_16_16_16_16)]] image2D raw_spec_img;
  [[image(2, write, SFLOAT_32_32_32_32)]] image2D tmp_res0_img;
  [[image(3, write, SFLOAT_32_32_32_32)]] image2D tmp_res1_img;
  /* TDR band Y offset in trace pixels (0 when not banded). */
  [[push_constant]] const int band_y;
};

struct RestirSpatialResources {
  [[uniform(0)]] const RTDIData &rtdi;
  [[sampler(0)]] sampler2DDepth depth_tx;
  [[sampler(1)]] sampler2D prepass_normal_tx;
  [[sampler(2)]] sampler2D tmp_res0_tx;
  [[sampler(3)]] sampler2D tmp_res1_tx;
  [[acceleration_structure(0)]] const accelerationStructure scene_tlas;
  [[image(0, read_write, SFLOAT_16_16_16_16)]] image2D raw_diff_img;
  [[image(1, read_write, SFLOAT_16_16_16_16)]] image2D raw_spec_img;
  [[image(2, write, SFLOAT_32_32_32_32)]] image2D out_res0_img;
  [[image(3, write, SFLOAT_32_32_32_32)]] image2D out_res1_img;
  /* TDR band Y offset in trace pixels (0 when not banded). */
  [[push_constant]] const int band_y;
};

struct TemporalResources {
  [[uniform(0)]] const RTDIData &rtdi;
  [[sampler(0)]] sampler2DDepth depth_tx;
  [[sampler(1)]] sampler2D prepass_normal_tx;
  [[sampler(2)]] sampler2D raw_diff_tx;
  [[sampler(3)]] sampler2D raw_spec_tx;
  [[sampler(4)]] sampler2D hist_diff_tx;
  [[sampler(5)]] sampler2D hist_spec_tx;
  [[sampler(6)]] sampler2D history_depth_tx;
  [[sampler(7)]] sampler2D hist_moments_diff_tx;
  [[sampler(8)]] sampler2D hist_moments_spec_tx;
  [[sampler(9)]] sampler2D vector_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D accum_diff_img;
  [[image(1, write, SFLOAT_16_16_16_16)]] image2D accum_spec_img;
  [[image(2, write, SFLOAT_32_32)]] image2D out_lin_depth_img;
  [[image(3, write, SFLOAT_16_16_16_16)]] image2D out_moments_diff_img;
  [[image(4, write, SFLOAT_16_16_16_16)]] image2D out_moments_spec_img;
  [[image(5, write, SFLOAT_16_16_16_16)]] image2D init_svgf_diff_img;
  [[image(6, write, SFLOAT_16_16_16_16)]] image2D init_svgf_spec_img;
  [[image(7, write, SFLOAT_32_32)]] image2D out_guide_img;
};

struct SpatialResources {
  [[uniform(0)]] const RTDIData &rtdi;
  [[sampler(0)]] sampler2D lin_depth_tx;
  [[sampler(1)]] sampler2D guide_closure_tx;
  [[sampler(2)]] sampler2D src_diff_tx;
  [[sampler(3)]] sampler2D src_spec_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_diff_img;
  [[image(1, write, SFLOAT_16_16_16_16)]] image2D out_spec_img;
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

float2 hash2_pcg(int2 px, int seed)
{
  uint x = uint(px.x) * 1664525u + uint(px.y) * 1013904223u + uint(seed) * 2246822519u;
  x ^= x >> 16u;
  x *= 0x7feb352du;
  x ^= x >> 15u;
  uint y = x * 0x846ca68bu + 0x9e3779b9u;
  y ^= y >> 16u;
  return float2(float(x & 0x00FFFFFFu), float(y & 0x00FFFFFFu)) * (1.0f / 16777216.0f);
}

float2 r2_seq(int idx, float2 shift)
{
  return fract(shift + float(idx) * float2(0.7548776662f, 0.5698402910f));
}

void build_onb(float3 N, float3 &T, float3 &B)
{
  float s = (N.z >= 0.0f) ? 1.0f : -1.0f;
  float a = -1.0f / (s + N.z);
  float b = N.x * N.y * a;
  T = float3(1.0f + s * N.x * N.x * a, s * b, -s * N.x);
  B = float3(b, s + N.y * N.y * a, -N.y);
}

float2 sample_unit_disk(float2 u)
{
  float r = sqrt(clamp(u.x, 0.0f, 1.0f));
  float phi = 6.28318530718f * u.y;
  return float2(r * cos(phi), r * sin(phi));
}

float3 sanitize_clamp_rgb(float3 v, float max_cap)
{
  if (any(isnan(v)) || any(isinf(v))) {
    return float3(0.0f);
  }
  v = max(v, float3(0.0f));
  float m = max(max(v.r, v.g), v.b);
  if (m > max_cap) {
    v *= max_cap / m;
  }
  return v;
}

float3 load_geom_normal(sampler2D prepass_normal_tx, int2 c, int2 sz, float3 fallback_n)
{
  float3 raw = texelFetch(prepass_normal_tx, clamp_px(c, sz), 0).rgb;
  if (dot(raw, raw) > 1e-4f) {
    return safe_normalize(raw * 2.0f - 1.0f);
  }
  return safe_normalize(fallback_n);
}

bool fetch_surface_closures(const ::gbuffer::Reader &gbuf_reader,
                            int2 pc,
                            bool &r_has_diff,
                            float3 &r_N_diff,
                            bool &r_has_spec,
                            float3 &r_N_spec,
                            float &r_rough)
{
  const ::gbuffer::Layers gbuf = gbuf_reader.read_layers(pc);
  const uchar cnt = gbuf.header.closure_len();
  r_has_diff = false;
  r_has_spec = false;
  r_N_diff = float3(0.0f, 0.0f, 1.0f);
  r_N_spec = float3(0.0f, 0.0f, 1.0f);
  r_rough = 1.0f;
  for (int i = 0; i < 3; i++) [[unroll]] {
    if (i < int(cnt)) {
      ClosureUndetermined cl = gbuf.layer[i];
      if (!r_has_diff &&
          (cl.type == CLOSURE_BSDF_DIFFUSE_ID || cl.type == CLOSURE_BSSRDF_BURLEY_ID))
      {
        r_has_diff = true;
        r_N_diff = safe_normalize(cl.N);
      }
      if (cl.type == CLOSURE_BSDF_MICROFACET_GGX_REFLECTION_ID) {
        float r = clamp(closure_apparent_roughness_get(cl), 0.02f, 1.0f);
        if (!r_has_spec || r < r_rough) {
          r_has_spec = true;
          r_N_spec = safe_normalize(cl.N);
          r_rough = r;
        }
      }
    }
  }
  return r_has_diff || r_has_spec;
}

/* Demodulated Smith-GGX specular lobe (no Fresnel F — combine_frag multiplies by cl.color). */
float ggx_demod_specular_core(float3 N, float3 V, float3 L, float rough)
{
  float NdotL = max(dot(N, L), 0.0f);
  float NdotV = max(dot(N, V), 1e-4f);
  if (NdotL <= 0.0f) {
    return 0.0f;
  }
  float3 H = safe_normalize(V + L);
  float NdotH = max(dot(N, H), 0.0f);
  float a = max(rough * rough, 0.0064f);
  float a2 = a * a;
  float denom = NdotH * NdotH * (a2 - 1.0f) + 1.0f;
  float D = a2 / max(3.14159265f * denom * denom, 1e-6f);
  float k = (rough + 1.0f);
  k = (k * k) * 0.125f;
  float G = (NdotV / (NdotV * (1.0f - k) + k)) * (NdotL / (NdotL * (1.0f - k) + k));
  return ((D * G) / max(4.0f * NdotV * NdotL, 1e-4f)) * NdotL;
}

/* Solid-angle-broadened GGX for finite emissive triangles: prevents Dirac spikes on smooth
 * car paint / chrome / glass while preserving crisp area highlights. */
float ggx_emissive_specular(
    float3 N, float3 V, float3 L, float rough, float tri_area, float cos_light, float dist)
{
  float omega_tri = clamp(tri_area * cos_light / max(dist * dist, 1e-4f), 1e-5f, 6.2831853f);
  float r_light = sqrt(clamp(omega_tri * (1.0f / 3.14159265f), 0.0f, 1.0f));
  float eff_rough = clamp(sqrt(rough * rough + r_light * r_light), 0.08f, 1.0f);
  float spec = ggx_demod_specular_core(N, V, L, eff_rough);
  float energy_cap = 2.0f / max(omega_tri, 0.04f);
  return min(spec, energy_cap);
}

float trace_shadow_transmittance(const accelerationStructure tlas,
                                 const rt_common::RTSceneBuffers &rt_bufs,
                                 uint ray_flags,
                                 float3 orig,
                                 float t_min,
                                 float3 dir,
                                 float t_max)
{
  return rt_common::rt_trace_shadow_transmittance(tlas, rt_bufs, ray_flags, orig, t_min, dir, t_max);
}

int pick_emissive_tri(const EmissiveTriBuffer &et_buf, int count, float u)
{
  int lo = 0;
  int hi = count - 1;
  for (int it = 0; it < 16 && lo < hi; it++) {
    int mid = (lo + hi) >> 1;
    if (et_buf.rt_emissive_tris[mid].e1_cdf.w < u) {
      lo = mid + 1;
    }
    else {
      hi = mid;
    }
  }
  return clamp(lo, 0, count - 1);
}

float emissive_shadow_tmax(float dist, float eff_bias, float t_min)
{
  return max(dist - max(eff_bias * 2.5f, dist * 0.004f), t_min);
}

/* Evaluates an unshadowed emissive triangle sample (unscaled by 1/pdf_area).
 * Samples bindless emission texture when present and culls back-facing triangles on closed
 * emissive meshes. Returns smooth, unspiky target PDF p_hat for stable ReSTIR MIS. */
float eval_emissive_candidate(const RTEmissiveTriData &tri,
                              float b1,
                              float b2,
                              float3 P_orig,
                              float3 N_geom,
                              float3 N_diff,
                              float3 N_spec,
                              float3 V,
                              float rough_spec,
                              bool has_diff,
                              bool has_spec,
                              float em_scale,
                              float max_dist,
                              float eff_bias,
                              float3 &r_diff,
                              float3 &r_spec,
                              float3 &r_L,
                              float &r_dist)
{
  r_diff = float3(0.0f);
  r_spec = float3(0.0f);
  r_L = float3(0.0f, 0.0f, 1.0f);
  r_dist = 0.0f;

  float3 Lp = tri.v0_area.xyz + tri.e1_cdf.xyz * b1 + tri.e2_weight.xyz * b2;
  float3 to_l = Lp - P_orig;
  float dist = length(to_l);
  if (dist <= eff_bias * 4.0f || dist > max_dist) {
    return 0.0f;
  }
  float3 L = to_l / dist;
  if (dot(N_geom, L) <= 1e-4f) {
    return 0.0f;
  }
  float3 tri_n = safe_normalize(cross(tri.e1_cdf.xyz, tri.e2_weight.xyz));
  bool single_sided = (tri.uv_flags.w & RT_EMISSIVE_FLAG_SINGLE_SIDED) != 0u;
  float cos_light = single_sided ? dot(tri_n, -L) : abs(dot(tri_n, -L));
  if (cos_light <= 1e-3f) {
    return 0.0f;
  }

  float3 em_rgb = max(tri.emission_tex.rgb, float3(0.0f));
  const uint em_str_enc = (tri.uv_flags.w >> 8u) & 0xFFFFu;
  if (tri.emission_tex.w >= -0.5f || em_str_enc != 0u) {
    float2 uv0 = unpackHalf2x16(tri.uv_flags.x);
    float2 uv1 = unpackHalf2x16(tri.uv_flags.y);
    float2 uv2 = unpackHalf2x16(tri.uv_flags.z);
    float2 tri_uv = uv0 * (1.0f - b1 - b2) + uv1 * b1 + uv2 * b2;
    if (tri.emission_tex.w >= -0.5f) {
      int em_tex_id = int(tri.emission_tex.w + 0.5f);
      em_rgb *= max(du_bindless_sample(em_tex_id, tri_uv, 0.0f).rgb, float3(0.0f));
    }
    if (em_str_enc != 0u) {
      int em_str_tex_id = int(em_str_enc) - 1;
      uint em_sf = (tri.uv_flags.w >> 1u) & 15u;
      float4 es = du_bindless_sample(em_str_tex_id, tri_uv, 0.0f);
      float em_mask;
      if ((em_sf & 8u) != 0u) {
        em_mask = dot(es.rgb, float3(0.2126f, 0.7152f, 0.0722f));
      }
      else {
        uint ch = em_sf & 3u;
        em_mask = (ch == 0u) ? es.r : ((ch == 1u) ? es.g : ((ch == 2u) ? es.b : es.a));
      }
      if ((em_sf & 4u) != 0u) {
        em_mask = 1.0f - em_mask;
      }
      em_rgb *= max(em_mask, 0.0f);
    }
  }
  if (max(max(em_rgb.r, em_rgb.g), em_rgb.b) <= 1e-5f) {
    return 0.0f;
  }

  float geom = cos_light / max(dist * dist, 0.01f);
  float3 rad = em_rgb * (em_scale * geom);
  if (has_diff) {
    r_diff = rad * (max(dot(N_diff, L), 0.0f) * (1.0f / 3.14159265f));
  }
  if (has_spec) {
    r_spec = rad * ggx_emissive_specular(N_spec, V, L, rough_spec, tri.v0_area.w, cos_light, dist);
  }
  r_L = L;
  r_dist = dist;

  /* Smooth target PDF p_hat (diffuse + broad-lobe specular) keeps ReSTIR MIS weights stable
   * across glossy/smooth surfaces without narrow GGX spikes blowing up W. */
  const float3 luma_w = float3(0.2126f, 0.7152f, 0.0722f);
  float ld = dot(r_diff, luma_w);
  float ls_broad = 0.0f;
  if (has_spec) {
    float rad_l = dot(rad, luma_w);
    float phat_rough = has_diff ? max(rough_spec, 0.30f) : max(rough_spec, 0.14f);
    ls_broad = rad_l * ggx_demod_specular_core(N_spec, V, L, phat_rough);
  }
  float phat = has_diff ? (ld + ls_broad * 0.25f) : ls_broad;
  return (isnan(phat) || isinf(phat)) ? 0.0f : max(phat, 0.0f);
}

[[compute, local_size(8, 8)]]
void rtdi_trace_comp([[resource_table]] const TraceResources &srt,
                     [[resource_table]] const UtilityTexture &util_tx,
                     [[resource_table]] const rt_common::RTSceneBuffers &rt_bufs,
                     [[resource_table]] const EmissiveTriBuffer &et_buf,
                     [[resource_table]] const LightRenderData &lights,
                     [[resource_table]] const ::gbuffer::Reader &gbuf_reader,
                     [[resource_table]] const draw::View &views,
                     [[global_invocation_id]] const uint3 global_id)
{
  const int2 trace_sz = srt.rtdi.screen.xy;
  const int2 full_sz = srt.rtdi.screen.zw;
  const int2 tc = int2(global_id.xy) + int2(0, srt.band_y);
  if (tc.x >= trace_sz.x || tc.y >= trace_sz.y) {
    return;
  }

  const int res_scale = max(srt.rtdi.extra.x, 1);
  const int frame_idx = srt.rtdi.config.z;
  const int2 sub_off = (res_scale > 1) ? int2(frame_idx & 1, (frame_idx >> 1) & 1) : int2(0);
  const int2 pc = clamp_px(tc * res_scale + sub_off, full_sz);

  const bool use_restir_early = (srt.rtdi.config.w & RTDI_FLAG_RESTIR) != 0;
  const float d_std = load_d_std(srt.depth_tx, pc, full_sz);
  if (is_sky(d_std)) {
    imageStoreFast(srt.raw_diff_img, tc, float4(0.0f));
    imageStoreFast(srt.raw_spec_img, tc, float4(0.0f));
    if (use_restir_early) {
      imageStoreFast(srt.tmp_res0_img, tc, float4(uintBitsToFloat(0xFFFFFFFFu), 0.0f, 0.0f, 0.0f));
      imageStoreFast(srt.tmp_res1_img, tc, float4(0.0f));
    }
    return;
  }

  bool has_diff, has_spec;
  float3 N_diff, N_spec;
  float rough_spec;
  if (!fetch_surface_closures(gbuf_reader, pc, has_diff, N_diff, has_spec, N_spec, rough_spec)) {
    imageStoreFast(srt.raw_diff_img, tc, float4(0.0f));
    imageStoreFast(srt.raw_spec_img, tc, float4(0.0f));
    if (use_restir_early) {
      imageStoreFast(srt.tmp_res0_img, tc, float4(uintBitsToFloat(0xFFFFFFFFu), 0.0f, 0.0f, 0.0f));
      imageStoreFast(srt.tmp_res1_img, tc, float4(0.0f));
    }
    return;
  }

  const ViewMatrices view = views.get(0);
  const float2 uv = (float2(pc) + 0.5f) / float2(full_sz);
  const float3 P = view.point_screen_to_world(float3(uv, d_std));
  const float3 V = view.is_perspective() ? safe_normalize(view.position() - P) : view.forward();

  float3 fallback_n = has_diff ? N_diff : N_spec;
  float3 N_geom = load_geom_normal(srt.prepass_normal_tx, pc, full_sz, fallback_n);
  if (dot(N_geom, V) < 0.0f) {
    N_geom = -N_geom;
  }
  if (dot(N_diff, N_geom) < 0.0f) {
    N_diff = N_geom;
  }
  if (dot(N_spec, N_geom) < 0.0f) {
    N_spec = N_geom;
  }

  const float max_dist = max(srt.rtdi.params0.y, 0.1f);
  const float normal_bias = srt.rtdi.params0.z;
  const float radius_scale = max(srt.rtdi.params0.w, 0.0f);
  const float em_scale = max(srt.rtdi.params1.z, 0.0f);
  const float clamp_val = max(srt.rtdi.params1.w, 1.0f);
  const float fp16_cap = min(max(clamp_val * 2.0f, 100.0f), 8000.0f);
  const int sample_count = clamp(srt.rtdi.config.x, 1, 16);
  const int em_samples = clamp(srt.rtdi.config.y, 1, 16);
  const int flags = srt.rtdi.config.w;
  const bool cull_back = (flags & RTDI_FLAG_CULL_BACKFACES) != 0;
  const bool do_emissive = (flags & RTDI_FLAG_EMISSIVE_LIGHTS) != 0 && (srt.rtdi.extra.y > 0) &&
                           (em_scale > 0.0f);

  const float cam_dist = view.is_perspective() ? length(view.position() - P) :
                                                 (2.0f / max(abs(view.winmat[0][0]), 1e-4f));
  const float disp_vg_bias = max(texelFetch(srt.prepass_normal_tx, pc, 0).a, 0.0f);
  const float eff_bias = max(normal_bias, cam_dist * 3.0e-4f);
  const float3 P_orig = P + N_geom * (eff_bias + disp_vg_bias);
  const float t_min = eff_bias * 0.25f;
  const uint ray_flags = ((cull_back || disp_vg_bias > 1e-4f) ?
                              gpu_RayFlagsCullBackFacingTriangles :
                              0u) |
                         gpu_RayFlagsTerminateOnFirstHit;

  /* Precompute exact EEVEE LTC matrices once per pixel for 1:1 analytic light parity. */
  eevee::LTCData ltc_diff;
  if (has_diff) {
    ltc_diff = eevee::LTCData::identity(N_diff, V);
  }
  eevee::LTCData ltc_spec;
  if (has_spec) {
    ltc_spec = eevee::LTCData::sample_ltc_lut(
        util_tx, N_spec, V, clamp(dot(N_spec, V), 1e-4f, 1.0f), rough_spec);
  }

  float3 diff_sum = float3(0.0f);
  float3 spec_sum = float3(0.0f);

  /* 1. Analytic lights: ALL SUN lights + up to 64 visible local lights (native EEVEE LTC + RT
   * soft shadows + Expanse Cloud Shadows). */
  float cloud_sun_vis = 1.0f;
  if (srt.ve.vc_shadow_right.w > 0.5f) {
    float3 cs_L = safe_normalize(srt.ve.sun_dir_energy.xyz);
    if (cs_L.z > 0.03f) {
      float3 cs_rel = P - srt.ve.vc_shadow_origin.xyz;
      float3 cs_proj = cs_rel - cs_L * dot(cs_rel, cs_L);
      float2 cs_uv = float2(dot(cs_proj, srt.ve.vc_shadow_right.xyz),
                            dot(cs_proj, srt.ve.vc_shadow_up.xyz)) *
                         (srt.ve.vc_shadow_origin.w * 0.5f) +
                     0.5f;
      if (all(greaterThanEqual(cs_uv, float2(0.0f))) && all(lessThanEqual(cs_uv, float2(1.0f)))) {
        cloud_sun_vis = clamp(textureLod(srt.cloud_shadow_tx, cs_uv, 0.0f).r, 0.0f, 1.0f);
      }
    }
  }
  const LightCullingData &cull = lights.light_cull_buf;
  for (uint i = cull.local_lights_len; i < cull.items_count; i++) {
    const LightData l = lights.light_buf[i];
    if (max(max(l.color.r, l.color.g), l.color.b) <= 1e-7f || l.shape_power <= 1e-7f) {
      continue;
    }
    const LightVector lv = LightVector::get(l, true, P);
    const float atten = light_attenuation_surface(l, true, lv);
    if (atten < LIGHT_ATTENUATION_THRESHOLD) {
      continue;
    }
    const float d_pow = atten * eevee::light::power_get(l, LIGHT_DIFFUSE);
    const float s_pow = atten * eevee::light::power_get(l, LIGHT_SPECULAR);
    if (max(d_pow, s_pow) <= 1e-7f) {
      continue;
    }
    const LightShape shape = LightShape::get(l, lv);
    float ltc_d = (has_diff && d_pow > 1e-7f) ?
                      eevee::ltc::evaluate(util_tx.utility_tx, l, shape, lv, ltc_diff) :
                      0.0f;
    float ltc_s = (has_spec && s_pow > 1e-7f) ?
                      eevee::ltc::evaluate(util_tx.utility_tx, l, shape, lv, ltc_spec) :
                      0.0f;
    ltc_d = (isnan(ltc_d) || isinf(ltc_d)) ? 0.0f : max(ltc_d, 0.0f);
    ltc_s = (isnan(ltc_s) || isinf(ltc_s)) ? 0.0f : max(ltc_s, 0.0f);
    if (ltc_d * d_pow <= 1e-6f && ltc_s * s_pow <= 1e-6f) {
      continue;
    }
    float vis = 1.0f;
    if (l.tilemap_index != LIGHT_NO_SHADOW) {
      /* l.sun.shadow_angle is already the half-angle (see eevee_light.cc). */
      float cone_r = tan(min(max(l.sun.shadow_angle * radius_scale, 0.0f), 0.45f));
      if (cone_r <= 1e-6f) {
        vis = (dot(N_geom, lv.L) > 1e-4f) ?
                  trace_shadow_transmittance(
                      srt.scene_tlas, rt_bufs, ray_flags, P_orig, t_min, lv.L, max_dist) :
                  0.0f;
      }
      else {
        float3 T, B;
        build_onb(lv.L, T, B);
        float vsum = 0.0f;
        float active_s = 0.0f;
        for (int s = 0; s < sample_count; s++) {
          float2 u = hash2_pcg(tc, frame_idx * 97 + int(i) * 31 + s * 7);
          float2 disk = sample_unit_disk(u) * cone_r;
          float3 dir = safe_normalize(lv.L + T * disk.x + B * disk.y);
          if (dot(N_geom, dir) > 1e-4f) {
            active_s += 1.0f;
            vsum += trace_shadow_transmittance(
                srt.scene_tlas, rt_bufs, ray_flags, P_orig, t_min, dir, max_dist);
          }
        }
        vis = (active_s > 0.0f) ? (vsum / active_s) : 0.0f;
      }
    }
    vis *= cloud_sun_vis;
    if (vis > 0.0f) {
      if (has_diff && ltc_d > 0.0f) {
        diff_sum += l.color * (d_pow * vis * ltc_d);
      }
      if (has_spec && ltc_s > 0.0f) {
        spec_sum += l.color * (s_pow * vis * ltc_s);
      }
    }
  }

  const uint local_count = min(cull.visible_count, 64u);
  for (uint i = 0u; i < local_count; i++) {
    const LightData l = lights.light_buf[i];
    if (max(max(l.color.r, l.color.g), l.color.b) <= 1e-7f || l.shape_power <= 1e-7f) {
      continue;
    }
    const bool is_area = is_area_light(l.type);
    const LightVector lv = LightVector::get(l, false, P);
    const float atten = light_attenuation_surface(l, false, lv);
    if (atten < LIGHT_ATTENUATION_THRESHOLD) {
      continue;
    }
    const float d_pow = atten * eevee::light::power_get(l, LIGHT_DIFFUSE);
    const float s_pow = atten * eevee::light::power_get(l, LIGHT_SPECULAR);
    if (max(d_pow, s_pow) <= 1e-7f) {
      continue;
    }
    const LightShape shape = LightShape::get(l, lv);
    float ltc_d = (has_diff && d_pow > 1e-7f) ?
                      eevee::ltc::evaluate(util_tx.utility_tx, l, shape, lv, ltc_diff) :
                      0.0f;
    float ltc_s = (has_spec && s_pow > 1e-7f) ?
                      eevee::ltc::evaluate(util_tx.utility_tx, l, shape, lv, ltc_spec) :
                      0.0f;
    ltc_d = (isnan(ltc_d) || isinf(ltc_d)) ? 0.0f : max(ltc_d, 0.0f);
    ltc_s = (isnan(ltc_s) || isinf(ltc_s)) ? 0.0f : max(ltc_s, 0.0f);
    if (ltc_d * d_pow <= 1e-6f && ltc_s * s_pow <= 1e-6f) {
      continue;
    }
    float vis = 1.0f;
    if (l.tilemap_index != LIGHT_NO_SHADOW) {
      const float2 half_sz = is_area ? (l.area.size * l.area.shadow_scale * radius_scale) :
                                       float2(0.0f);
      const float src_r = is_area ? 0.0f : max(l.spot.local.shadow_radius * radius_scale, 0.0f);
      const bool has_spread = is_area ? (max(half_sz.x, half_sz.y) > 1e-6f) : (src_r > 1e-6f);
      if (!has_spread) {
        float3 to_l = l.position() - P_orig;
        float dist = length(to_l);
        if (dist > eff_bias * 2.0f) {
          float3 dir = to_l / dist;
          float t_max = min(dist - eff_bias, max_dist);
          vis = (dot(N_geom, dir) > 1e-4f) ?
                    trace_shadow_transmittance(
                        srt.scene_tlas, rt_bufs, ray_flags, P_orig, t_min, dir, t_max) :
                    0.0f;
        }
        else {
          vis = 0.0f;
        }
      }
      else {
        float3 T = float3(0.0f), B = float3(0.0f);
        if (!is_area) {
          build_onb(lv.L, T, B);
        }
        float vsum = 0.0f;
        float active_s = 0.0f;
        for (int s = 0; s < sample_count; s++) {
          float2 u = hash2_pcg(tc, frame_idx * 131 + int(i) * 41 + s * 11 + 3);
          float3 target = l.position();
          if (is_area) {
            float2 off = (l.type == LIGHT_ELLIPSE) ? (sample_unit_disk(u) * half_sz) :
                                                     ((u * 2.0f - 1.0f) * half_sz);
            target = l.position() + l.x_axis() * off.x + l.y_axis() * off.y;
          }
          else {
            float2 disk = sample_unit_disk(u) * src_r;
            target = l.position() + T * disk.x + B * disk.y;
          }
          float3 to_l = target - P_orig;
          float dist = length(to_l);
          if (dist > eff_bias * 2.0f) {
            float3 dir = to_l / dist;
            if (dot(N_geom, dir) > 1e-4f) {
              active_s += 1.0f;
              float t_max = min(dist - eff_bias, max_dist);
              vsum += trace_shadow_transmittance(
                  srt.scene_tlas, rt_bufs, ray_flags, P_orig, t_min, dir, t_max);
            }
          }
        }
        vis = (active_s > 0.0f) ? (vsum / active_s) : 0.0f;
      }
    }
    if (vis > 0.0f) {
      if (has_diff && ltc_d > 0.0f) {
        diff_sum += l.color * (d_pow * vis * ltc_d);
      }
      if (has_spec && ltc_s > 0.0f) {
        spec_sum += l.color * (s_pow * vis * ltc_s);
      }
    }
  }

  const bool use_restir = (flags & RTDI_FLAG_RESTIR) != 0;
  const float lin_z = rt_common::fast_linear_z(view, d_std);

  /* 2. Emissive mesh triangles: ReSTIR DI (RIS + Visibility-Verified Temporal) when enabled,
   * else stratified CDF Monte Carlo. */
  if (do_emissive && !use_restir) {
    const int em_count = srt.rtdi.extra.y;
    float3 em_diff = float3(0.0f);
    float3 em_spec = float3(0.0f);
    for (int s = 0; s < em_samples; s++) {
      float2 u_sel = hash2_pcg(tc, frame_idx * 173 + s * 53 + 19);
      float2 u_tri = hash2_pcg(tc, frame_idx * 197 + s * 67 + 37);
      int idx = pick_emissive_tri(et_buf, em_count, u_sel.x);
      const RTEmissiveTriData tri = et_buf.rt_emissive_tris[idx];
      float su = sqrt(clamp(u_tri.x, 0.0f, 1.0f));
      float b1 = 1.0f - su;
      float b2 = u_tri.y * su;
      float3 cd, cs, cL;
      float cdist;
      float phat = eval_emissive_candidate(tri,
                                           b1,
                                           b2,
                                           P_orig,
                                           N_geom,
                                           N_diff,
                                           N_spec,
                                           V,
                                           rough_spec,
                                           has_diff,
                                           has_spec,
                                           em_scale,
                                           max_dist,
                                           eff_bias,
                                           cd,
                                           cs,
                                           cL,
                                           cdist);
      if (phat <= 1e-7f) {
        continue;
      }
      float t_max = emissive_shadow_tmax(cdist, eff_bias, t_min);
      float em_vis = trace_shadow_transmittance(
          srt.scene_tlas, rt_bufs, ray_flags, P_orig, t_min, cL, t_max);
      if (em_vis <= 1e-4f) {
        continue;
      }
      float pdf_area = max(tri.e2_weight.w, 1e-7f) / max(tri.v0_area.w, 1e-6f);
      float inv_pdf = em_vis / pdf_area;
      em_diff += sanitize_clamp_rgb(cd * inv_pdf, clamp_val);
      em_spec += sanitize_clamp_rgb(cs * inv_pdf, clamp_val);
    }
    const float inv_em = 1.0f / float(em_samples);
    diff_sum += em_diff * inv_em;
    spec_sum += em_spec * inv_em;
  }
  else if (use_restir) {
    uint sel_idx = 0xFFFFFFFFu;
    float sel_b1 = 0.0f;
    float sel_b2 = 0.0f;
    float sel_phat = 0.0f;
    float sel_W = 0.0f;
    float sel_M = 0.0f;

    if (do_emissive) {
      const bool is_static = (flags & RTDI_FLAG_STATIC_CAMERA) != 0;
      const bool is_dyn = (flags & RTDI_FLAG_SCENE_DYNAMIC) != 0;
      const float m_cap = is_dyn ? 5.0f : (is_static ? 14.0f : 8.0f);
      const float w_phat_cap = clamp_val * 1.25f;
      const int em_count = srt.rtdi.extra.y;
      const int K_cand = clamp(em_samples * 8, 8, 32);
      const float2 shift_sel = hash2_pcg(tc, 17);
      const float2 shift_tri = hash2_pcg(tc, 53);
      float w_sum = 0.0f;
      float3 sel_L = float3(0.0f, 0.0f, 1.0f);
      float sel_dist = 0.0f;
      for (int c = 0; c < K_cand; c++) {
        const int seq_i = frame_idx * K_cand + c;
        float2 u_sel = r2_seq(seq_i, shift_sel);
        float2 u_tri = r2_seq(seq_i, shift_tri);
        float u_pick = hash2_pcg(tc, frame_idx * 173 + c * 53 + 19).y;
        int idx = pick_emissive_tri(et_buf, em_count, u_sel.x);
        const RTEmissiveTriData tri = et_buf.rt_emissive_tris[idx];
        float su = sqrt(clamp(u_tri.x, 0.0f, 1.0f));
        float b1 = 1.0f - su;
        float b2 = u_tri.y * su;
        float3 cd, cs, cL;
        float cdist;
        float phat = eval_emissive_candidate(tri,
                                             b1,
                                             b2,
                                             P_orig,
                                             N_geom,
                                             N_diff,
                                             N_spec,
                                             V,
                                             rough_spec,
                                             has_diff,
                                             has_spec,
                                             em_scale,
                                             max_dist,
                                             eff_bias,
                                             cd,
                                             cs,
                                             cL,
                                             cdist);
        if (phat > 1e-7f) {
          float pdf_area = max(tri.e2_weight.w, 1e-7f) / max(tri.v0_area.w, 1e-6f);
          float w = phat / pdf_area;
          w_sum += w;
          if (u_pick * w_sum <= w) {
            sel_idx = uint(idx);
            sel_b1 = b1;
            sel_b2 = b2;
            sel_phat = phat;
            sel_L = cL;
            sel_dist = cdist;
          }
        }
      }
      sel_M = 1.0f;
      if (sel_idx != 0xFFFFFFFFu && sel_phat > 1e-7f) {
        float t_max = emissive_shadow_tmax(sel_dist, eff_bias, t_min);
        if (trace_shadow_transmittance(
                srt.scene_tlas, rt_bufs, ray_flags, P_orig, t_min, sel_L, t_max) > 1e-4f)
        {
          float cand_W = (w_sum / float(K_cand)) / sel_phat;
          sel_W = (isnan(cand_W) || isinf(cand_W)) ? 0.0f : clamp(cand_W, 0.0f, 100.0f);
          if (sel_phat * sel_W > w_phat_cap) {
            sel_W = w_phat_cap / sel_phat;
          }
        }
        else {
          sel_W = 0.0f;
        }
      }

      const float3 N_res = has_diff ? N_diff : N_spec;
      /* Visibility-verified temporal reservoir reuse (motion-vector + 2x2 search + balance MIS). */
      if ((flags & RTDI_FLAG_RESTIR_VALID_HIST) != 0) {
        float2 prev_uv = uv;
        bool valid_prev = false;
        float expected_prev_z = lin_z;
        if (is_static && !is_dyn) {
          valid_prev = true;
        }
        else {
          const float4 prev_clip = srt.rtdi.history_persmat * float4(P, 1.0f);
          expected_prev_z = rt_common::expected_prev_linear_z(srt.rtdi.history_persmat, prev_clip);
          const float4 vel = texelFetch(srt.vector_tx, pc, 0);
          if (vel.x != VELOCITY_INVALID && abs(vel.x) < 16.0f && abs(vel.y) < 16.0f) {
            prev_uv = uv + vel.xy * 100.0f;
            valid_prev = all(greaterThanEqual(prev_uv, float2(0.0f))) &&
                         all(lessThan(prev_uv, float2(1.0f)));
          }
          if (!valid_prev && prev_clip.w > 1e-5f) {
            prev_uv = (prev_clip.xy / prev_clip.w) * 0.5f + 0.5f;
            valid_prev = all(greaterThanEqual(prev_uv, float2(0.0f))) &&
                         all(lessThan(prev_uv, float2(1.0f)));
          }
        }
        if (valid_prev && expected_prev_z > 0.0f) {
          int2 base_prev = int2(floor(prev_uv * float2(trace_sz) - 0.5f));
          int2 best_prev = clamp_px(int2(prev_uv * float2(trace_sz)), trace_sz);
          float best_score = 1e9f;
          bool found_tap = false;
          for (int ty = 0; ty <= 1; ty++) {
            for (int tx = 0; tx <= 1; tx++) {
              int2 tap = clamp_px(base_prev + int2(tx, ty), trace_sz);
              float4 tpr1 = texelFetch(srt.prev_res1_tx, tap, 0);
              if (tpr1.y <= 0.5f) {
                continue;
              }
              float rel_z = abs(tpr1.z - expected_prev_z) / max(expected_prev_z, 0.05f);
              float3 tpN = rt_common::oct_to_dir(
                  rt_common::unpack_oct_snorm16(floatBitsToUint(tpr1.w)));
              float nd = dot(N_res, tpN);
              if (rel_z < 0.05f && nd > 0.85f) {
                float score = rel_z + (1.0f - nd) * 0.25f;
                if (score < best_score) {
                  best_score = score;
                  best_prev = tap;
                  found_tap = true;
                }
              }
            }
          }
          if (found_tap) {
            float4 pr0 = texelFetch(srt.prev_res0_tx, best_prev, 0);
            float4 pr1 = texelFetch(srt.prev_res1_tx, best_prev, 0);
            float prev_W = pr1.x;
            float prev_M = min(pr1.y, m_cap);
            uint p_idx = floatBitsToUint(pr0.x);
            bool prev_W_ok = !isnan(prev_W) && !isinf(prev_W) && prev_W >= 0.0f && prev_W <= 100.0f;
            if (prev_W_ok && prev_M > 0.5f && p_idx < uint(em_count)) {
              const RTEmissiveTriData ptri = et_buf.rt_emissive_tris[int(p_idx)];
              float3 pd, ps, pL;
              float pdist;
              float phat_prev = eval_emissive_candidate(ptri,
                                                        pr0.y,
                                                        pr0.z,
                                                        P_orig,
                                                        N_geom,
                                                        N_diff,
                                                        N_spec,
                                                        V,
                                                        rough_spec,
                                                        has_diff,
                                                        has_spec,
                                                        em_scale,
                                                        max_dist,
                                                        eff_bias,
                                                        pd,
                                                        ps,
                                                        pL,
                                                        pdist);
              /* Always verify visibility of temporally reused sample to prevent light leaks
               * through occluders or moving geometry. */
              if (phat_prev > 1e-7f && prev_W > 0.0f) {
                float t_max_p = emissive_shadow_tmax(pdist, eff_bias, t_min);
                if (trace_shadow_transmittance(
                        srt.scene_tlas, rt_bufs, ray_flags, P_orig, t_min, pL, t_max_p) <= 1e-4f)
                {
                  prev_W = 0.0f;
                }
              }
              float m_cur = sel_M / (sel_M + prev_M);
              float m_prev = prev_M / (sel_M + prev_M);
              float w_cur = m_cur * sel_phat * sel_W;
              float w_prev = (phat_prev > 1e-7f && prev_W > 0.0f) ? (m_prev * phat_prev * prev_W) :
                                                                   0.0f;
              float w_tot = w_cur + w_prev;
              float u_t = hash2_pcg(tc, frame_idx * 257 + 13).x;
              if (w_prev > 0.0f && u_t * w_tot <= w_prev) {
                sel_idx = p_idx;
                sel_b1 = pr0.y;
                sel_b2 = pr0.z;
                sel_phat = phat_prev;
              }
              float merged_W = (sel_phat > 1e-7f) ? (w_tot / sel_phat) : 0.0f;
              sel_W = (isnan(merged_W) || isinf(merged_W)) ? 0.0f : clamp(merged_W, 0.0f, 100.0f);
              if (sel_phat > 1e-7f && sel_phat * sel_W > w_phat_cap) {
                sel_W = w_phat_cap / sel_phat;
              }
              sel_M = min(sel_M + prev_M, m_cap);
            }
          }
        }
      }
    }

    const float3 N_res_store = has_diff ? N_diff : N_spec;
    imageStoreFast(srt.tmp_res0_img, tc, float4(uintBitsToFloat(sel_idx), sel_b1, sel_b2, sel_phat));
    imageStoreFast(
        srt.tmp_res1_img,
        tc,
        float4(sel_W, sel_M, lin_z, uintBitsToFloat(rt_common::pack_oct_snorm16_gpu(N_res_store))));
  }

  /* When temporal accumulation or DLSS-RR bypass is active, keep raw trace unit-scaled and apply
   * rtdi_intensity once in the final spatial pass so Local PP Volume transitions have zero lag
   * and DLSS-RR bypass never double-multiplies rtdi_intensity. */
  const float trace_intensity =
      ((flags & (RTDI_FLAG_TEMPORAL | RTDI_FLAG_BYPASS_DENOISE)) != 0) ?
          1.0f :
          max(srt.rtdi.params0.x, 0.0f);
  diff_sum = sanitize_clamp_rgb(diff_sum * trace_intensity, fp16_cap);
  spec_sum = sanitize_clamp_rgb(spec_sum * trace_intensity, fp16_cap);
  imageStoreFast(srt.raw_diff_img, tc, float4(diff_sum, has_diff ? 1.0f : 0.0f));
  imageStoreFast(srt.raw_spec_img, tc, float4(spec_sum, has_spec ? 1.0f : 0.0f));
}

[[compute, local_size(8, 8)]]
void rtdi_restir_spatial_comp([[resource_table]] const RestirSpatialResources &srt,
                              [[resource_table]] const rt_common::RTSceneBuffers &rt_bufs,
                              [[resource_table]] const EmissiveTriBuffer &et_buf,
                              [[resource_table]] const LightRenderData &lights,
                              [[resource_table]] const ::gbuffer::Reader &gbuf_reader,
                              [[resource_table]] const draw::View &views,
                              [[global_invocation_id]] const uint3 global_id)
{
  const int2 trace_sz = srt.rtdi.screen.xy;
  const int2 full_sz = srt.rtdi.screen.zw;
  const int2 tc = int2(global_id.xy) + int2(0, srt.band_y);
  if (tc.x >= trace_sz.x || tc.y >= trace_sz.y) {
    return;
  }

  const int flags = srt.rtdi.config.w;
  const int em_count = srt.rtdi.extra.y;
  const float em_scale = max(srt.rtdi.params1.z, 0.0f);
  const bool do_emissive = (flags & RTDI_FLAG_EMISSIVE_LIGHTS) != 0 && (em_count > 0) &&
                           (em_scale > 0.0f);
  if (!do_emissive) {
    imageStoreFast(srt.out_res0_img, tc, float4(uintBitsToFloat(0xFFFFFFFFu), 0.0f, 0.0f, 0.0f));
    imageStoreFast(srt.out_res1_img, tc, float4(0.0f));
    return;
  }

  const int res_scale = max(srt.rtdi.extra.x, 1);
  const int frame_idx = srt.rtdi.config.z;
  const int2 sub_off = (res_scale > 1) ? int2(frame_idx & 1, (frame_idx >> 1) & 1) : int2(0);
  const int2 pc = clamp_px(tc * res_scale + sub_off, full_sz);

  const float d_std = load_d_std(srt.depth_tx, pc, full_sz);
  if (is_sky(d_std)) {
    imageStoreFast(srt.out_res0_img, tc, float4(uintBitsToFloat(0xFFFFFFFFu), 0.0f, 0.0f, 0.0f));
    imageStoreFast(srt.out_res1_img, tc, float4(0.0f));
    return;
  }

  bool has_diff, has_spec;
  float3 N_diff, N_spec;
  float rough_spec;
  if (!fetch_surface_closures(gbuf_reader, pc, has_diff, N_diff, has_spec, N_spec, rough_spec)) {
    imageStoreFast(srt.out_res0_img, tc, float4(uintBitsToFloat(0xFFFFFFFFu), 0.0f, 0.0f, 0.0f));
    imageStoreFast(srt.out_res1_img, tc, float4(0.0f));
    return;
  }

  const ViewMatrices view = views.get(0);
  const float2 uv = (float2(pc) + 0.5f) / float2(full_sz);
  const float3 P = view.point_screen_to_world(float3(uv, d_std));
  const float3 V = view.is_perspective() ? safe_normalize(view.position() - P) : view.forward();
  const float lin_z = rt_common::fast_linear_z(view, d_std);

  float3 fallback_n = has_diff ? N_diff : N_spec;
  float3 N_geom = load_geom_normal(srt.prepass_normal_tx, pc, full_sz, fallback_n);
  if (dot(N_geom, V) < 0.0f) {
    N_geom = -N_geom;
  }
  if (dot(N_diff, N_geom) < 0.0f) {
    N_diff = N_geom;
  }
  if (dot(N_spec, N_geom) < 0.0f) {
    N_spec = N_geom;
  }

  const float max_dist = max(srt.rtdi.params0.y, 0.1f);
  const float normal_bias = srt.rtdi.params0.z;
  const float clamp_val = max(srt.rtdi.params1.w, 1.0f);
  const float fp16_cap = min(max(clamp_val * 2.0f, 100.0f), 8000.0f);
  const float intensity = ((flags & (RTDI_FLAG_TEMPORAL | RTDI_FLAG_BYPASS_DENOISE)) != 0) ?
                              1.0f :
                              max(srt.rtdi.params0.x, 0.0f);
  const float cam_dist = view.is_perspective() ? length(view.position() - P) :
                                                 (2.0f / max(abs(view.winmat[0][0]), 1e-4f));
  const float disp_vg_bias = max(texelFetch(srt.prepass_normal_tx, pc, 0).a, 0.0f);
  const float eff_bias = max(normal_bias, cam_dist * 3.0e-4f);
  const float3 P_orig = P + N_geom * (eff_bias + disp_vg_bias);
  const float t_min = eff_bias * 0.25f;
  const bool cull_back = (flags & RTDI_FLAG_CULL_BACKFACES) != 0;
  const uint ray_flags = ((cull_back || disp_vg_bias > 1e-4f) ?
                              gpu_RayFlagsCullBackFacingTriangles :
                              0u) |
                         gpu_RayFlagsTerminateOnFirstHit;

  const bool is_static_sp = (flags & RTDI_FLAG_STATIC_CAMERA) != 0;
  const bool is_dyn_sp = (flags & RTDI_FLAG_SCENE_DYNAMIC) != 0;
  const bool is_bypass_sp = (flags & RTDI_FLAG_BYPASS_DENOISE) != 0;
  const float m_cap_sp = is_dyn_sp ? 5.0f : (is_static_sp ? 14.0f : 8.0f);
  const float w_phat_cap_sp = clamp_val * 1.25f;
  const int em_samples_sp = srt.rtdi.config.y;
  float4 cr0 = texelFetch(srt.tmp_res0_tx, tc, 0);
  float4 cr1 = texelFetch(srt.tmp_res1_tx, tc, 0);
  uint c_idx = floatBitsToUint(cr0.x);
  float c_b1 = cr0.y;
  float c_b2 = cr0.z;
  float c_phat = cr0.w;
  float c_W = (isnan(cr1.x) || isinf(cr1.x)) ? 0.0f : clamp(cr1.x, 0.0f, 100.0f);
  float c_M = max(min(cr1.y, m_cap_sp), 1.0f);
  const float3 N_res_sp = has_diff ? N_diff : N_spec;

  bool has_c_tri = (c_idx < uint(em_count) && c_phat > 1e-7f);
  RTEmissiveTriData c_tri;
  if (has_c_tri) {
    c_tri = et_buf.rt_emissive_tris[int(c_idx)];
  }

  /* Gather up to 4 rotated spatial neighbors with strict geometry + roughness matching
   * (exact Pairwise MIS, Bitterli 2022). */
  const float2 disk4[4] = {
      float2(0.85f, 0.35f),
      float2(-0.35f, 0.85f),
      float2(-0.85f, -0.35f),
      float2(0.35f, -0.85f),
  };
  float2 hu = hash2_pcg(tc, frame_idx * 313 + 71);
  float ang = hu.x * 6.28318530718f;
  float ca = cos(ang);
  float sa = sin(ang);
  float rad_px = (is_dyn_sp || em_samples_sp <= 2 || is_bypass_sp) ? mix(3.0f, 7.5f, hu.y) :
                                                                     mix(4.0f, 10.0f, hu.y);

  float4 nb_r0[4];
  float4 nb_r1[4];
  float3 nb_Porig[4];
  float3 nb_Ngeom[4];
  float3 nb_Ndiff[4];
  float3 nb_Nspec[4];
  float3 nb_V[4];
  float nb_rough[4];
  int nb_flags[4];
  int K_valid = 0;
  for (int i = 0; i < 4; i++) {
    float2 dp = disk4[i];
    float2 rot = float2(dp.x * ca - dp.y * sa, dp.x * sa + dp.y * ca) * rad_px;
    int2 ntc = clamp_px(tc + int2(round(rot)), trace_sz);
    if (ntc.x == tc.x && ntc.y == tc.y) {
      continue;
    }
    float4 nr1 = texelFetch(srt.tmp_res1_tx, ntc, 0);
    float n_M = nr1.y;
    float n_z = nr1.z;
    if (n_M <= 0.5f || abs(n_z - lin_z) / max(lin_z, 0.05f) >= 0.04f) {
      continue;
    }
    float3 nNs = rt_common::oct_to_dir(rt_common::unpack_oct_snorm16(floatBitsToUint(nr1.w)));
    if (dot(N_res_sp, nNs) < 0.85f) {
      continue;
    }
    int2 npc = clamp_px(ntc * res_scale + sub_off, full_sz);
    float nd_std = load_d_std(srt.depth_tx, npc, full_sz);
    if (is_sky(nd_std)) {
      continue;
    }
    bool n_hd, n_hs;
    float3 n_Nd, n_Ns;
    float n_r;
    if (!fetch_surface_closures(gbuf_reader, npc, n_hd, n_Nd, n_hs, n_Ns, n_r)) {
      continue;
    }
    if (n_hd != has_diff || (has_spec && n_hs && abs(n_r - rough_spec) > 0.20f)) {
      continue;
    }
    float2 nuv = (float2(npc) + 0.5f) / float2(full_sz);
    float3 nP = view.point_screen_to_world(float3(nuv, nd_std));
    float3 nV = view.is_perspective() ? safe_normalize(view.position() - nP) : view.forward();
    /* Sharp crease / 90-degree architectural corner guard (allows smooth low-poly sphere facets). */
    float3 nNg = load_geom_normal(srt.prepass_normal_tx, npc, full_sz, nNs);
    if (dot(nNg, nV) < 0.0f) {
      nNg = -nNg;
    }
    if (dot(N_geom, nNg) < 0.55f) {
      continue;
    }
    /* Sphere-exact bisector-normal plane test: zero error on curved spheres, rejects depth steps. */
    float3 mid_N = safe_normalize(N_res_sp + nNs);
    if (abs(dot(nP - P, mid_N)) > max(lin_z * 0.025f, 0.02f)) {
      continue;
    }
    if (dot(n_Nd, nNg) < 0.0f) {
      n_Nd = nNg;
    }
    if (dot(n_Ns, nNg) < 0.0f) {
      n_Ns = nNg;
    }
    nb_r0[K_valid] = texelFetch(srt.tmp_res0_tx, ntc, 0);
    nb_r1[K_valid] = nr1;
    nb_Porig[K_valid] = nP + nNg * eff_bias;
    nb_Ngeom[K_valid] = nNg;
    nb_Ndiff[K_valid] = n_Nd;
    nb_Nspec[K_valid] = n_Ns;
    nb_V[K_valid] = nV;
    nb_rough[K_valid] = n_r;
    nb_flags[K_valid] = (n_hd ? 1 : 0) | (n_hs ? 2 : 0);
    K_valid++;
  }

  uint out_idx = c_idx;
  float out_b1 = c_b1;
  float out_b2 = c_b2;
  float out_phat = c_phat;
  float out_W = c_W;
  float out_M = c_M;
  bool from_neighbor = false;

  if (K_valid > 0) {
    float inv_K = 1.0f / float(K_valid);
    float Mc_share = c_M * inv_K;
    float w_sum = 0.0f;
    float m_c_sum = 0.0f;
    float m_sum_out = c_M;

    for (int i = 0; i < 4; i++) {
      if (i >= K_valid) {
        break;
      }
      float4 nr0 = nb_r0[i];
      float4 nr1 = nb_r1[i];
      float n_M = min(nr1.y, m_cap_sp);
      float n_W = (isnan(nr1.x) || isinf(nr1.x)) ? 0.0f : clamp(nr1.x, 0.0f, 100.0f);
      float p_n_yi = nr0.w;
      uint n_idx = floatBitsToUint(nr0.x);
      /* Prevent shadowed neighbors (n_W == 0) from stealing canonical weight and causing
       * dark boundary halos around emissive shadow edges. */
      float n_M_mis = (n_W > 0.0f) ? n_M : min(n_M, 1.0f);
      m_sum_out += n_M_mis;

      /* Exact evaluation of center sample y_c at neighbor i for unbiased Pairwise MIS. */
      float p_n_yc = 0.0f;
      if (has_c_tri) {
        float3 td, ts, tL;
        float tdist;
        p_n_yc = eval_emissive_candidate(c_tri,
                                         c_b1,
                                         c_b2,
                                         nb_Porig[i],
                                         nb_Ngeom[i],
                                         nb_Ndiff[i],
                                         nb_Nspec[i],
                                         nb_V[i],
                                         nb_rough[i],
                                         (nb_flags[i] & 1) != 0,
                                         (nb_flags[i] & 2) != 0,
                                         em_scale,
                                         max_dist,
                                         eff_bias,
                                         td,
                                         ts,
                                         tL,
                                         tdist);
      }
      float m_ci = inv_K * ((Mc_share * c_phat) / max(Mc_share * c_phat + n_M_mis * p_n_yc, 1e-7f));
      m_c_sum += m_ci;

      /* Neighbor sample y_i evaluated at center pixel. */
      if (n_idx < uint(em_count) && n_W > 0.0f && p_n_yi > 1e-7f) {
        const RTEmissiveTriData ntri = et_buf.rt_emissive_tris[int(n_idx)];
        float3 nd, ns, nL;
        float ndist;
        float p_c_yi = eval_emissive_candidate(ntri,
                                               nr0.y,
                                               nr0.z,
                                               P_orig,
                                               N_geom,
                                               N_diff,
                                               N_spec,
                                               V,
                                               rough_spec,
                                               has_diff,
                                               has_spec,
                                               em_scale,
                                               max_dist,
                                               eff_bias,
                                               nd,
                                               ns,
                                               nL,
                                               ndist);
        if (p_c_yi > 1e-7f) {
          float m_i = inv_K * ((n_M * p_n_yi) / max(n_M * p_n_yi + Mc_share * p_c_yi, 1e-7f));
          float w_i = m_i * p_c_yi * n_W;
          w_sum += w_i;
          float u_s = hash2_pcg(tc, frame_idx * 401 + i * 29 + 11).x;
          if (u_s * w_sum <= w_i) {
            out_idx = n_idx;
            out_b1 = nr0.y;
            out_b2 = nr0.z;
            out_phat = p_c_yi;
            from_neighbor = true;
          }
        }
      }
    }

    /* Merge canonical center reservoir with accumulated pairwise MIS weight m_c_sum. */
    if (c_idx < uint(em_count) && c_W > 0.0f && c_phat > 1e-7f) {
      float w_c = m_c_sum * c_phat * c_W;
      w_sum += w_c;
      float u_c = hash2_pcg(tc, frame_idx * 431 + 97).x;
      if (u_c * w_sum <= w_c) {
        out_idx = c_idx;
        out_b1 = c_b1;
        out_b2 = c_b2;
        out_phat = c_phat;
        from_neighbor = false;
      }
    }
    float cand_out_W = (out_phat > 1e-7f) ? (w_sum / out_phat) : 0.0f;
    out_W = (isnan(cand_out_W) || isinf(cand_out_W)) ? 0.0f : clamp(cand_out_W, 0.0f, 100.0f);
    if (out_phat > 1e-7f && out_phat * out_W > w_phat_cap_sp) {
      out_W = w_phat_cap_sp / out_phat;
    }
    out_M = min(m_sum_out, m_cap_sp);
  }

  /* Final visibility validation when winning sample came from a spatial neighbor. */
  float3 add_diff = float3(0.0f);
  float3 add_spec = float3(0.0f);
  if (out_idx < uint(em_count) && out_W > 0.0f) {
    const RTEmissiveTriData ftri = et_buf.rt_emissive_tris[int(out_idx)];
    float3 fd, fs, fL;
    float fdist;
    float fphat = eval_emissive_candidate(ftri,
                                          out_b1,
                                          out_b2,
                                          P_orig,
                                          N_geom,
                                          N_diff,
                                          N_spec,
                                          V,
                                          rough_spec,
                                          has_diff,
                                          has_spec,
                                          em_scale,
                                          max_dist,
                                          eff_bias,
                                          fd,
                                          fs,
                                          fL,
                                          fdist);
    if (fphat > 1e-7f) {
      float vis = 1.0f;
      if (from_neighbor) {
        float t_max = emissive_shadow_tmax(fdist, eff_bias, t_min);
        vis = trace_shadow_transmittance(
            srt.scene_tlas, rt_bufs, ray_flags, P_orig, t_min, fL, t_max);
      }
      if (vis > 1e-4f) {
        add_diff = sanitize_clamp_rgb(fd * (out_W * vis), clamp_val);
        add_spec = sanitize_clamp_rgb(fs * (out_W * vis), clamp_val);
      }
      else {
        out_W = 0.0f;
        out_M = min(c_M, 1.0f);
      }
    }
    else {
      out_W = 0.0f;
      out_M = min(c_M, 1.0f);
    }
  }

  imageStoreFast(
      srt.out_res0_img, tc, float4(uintBitsToFloat(out_idx), out_b1, out_b2, out_phat));
  imageStoreFast(
      srt.out_res1_img,
      tc,
      float4(out_W, out_M, lin_z, uintBitsToFloat(rt_common::pack_oct_snorm16_gpu(N_res_sp))));

  if (max(max(add_diff.r, add_diff.g), add_diff.b) > 0.0f ||
      max(max(add_spec.r, add_spec.g), add_spec.b) > 0.0f)
  {
    float4 cur_d = imageLoadFast(srt.raw_diff_img, tc);
    float4 cur_s = imageLoadFast(srt.raw_spec_img, tc);
    float3 nd = sanitize_clamp_rgb(cur_d.rgb + add_diff * intensity, fp16_cap);
    float3 ns = sanitize_clamp_rgb(cur_s.rgb + add_spec * intensity, fp16_cap);
    imageStoreFast(srt.raw_diff_img, tc, float4(nd, cur_d.a));
    imageStoreFast(srt.raw_spec_img, tc, float4(ns, cur_s.a));
  }
}

[[compute, local_size(8, 8)]]
void rtdi_temporal_comp([[resource_table]] const TemporalResources &srt,
                        [[resource_table]] const ::gbuffer::Reader &gbuf_reader,
                        [[resource_table]] const draw::View &views,
                        [[global_invocation_id]] const uint3 global_id)
{
  const int2 trace_sz = srt.rtdi.screen.xy;
  const int2 full_sz = srt.rtdi.screen.zw;
  const int2 pc = int2(global_id.xy);
  if (pc.x >= full_sz.x || pc.y >= full_sz.y) {
    return;
  }

  const int flags = srt.rtdi.config.w;
  const bool write_depth = (flags & RTDI_FLAG_WRITE_LIN_DEPTH) != 0;
  const float d_std = load_d_std(srt.depth_tx, pc, full_sz);
  if (is_sky(d_std)) {
    imageStoreFast(srt.accum_diff_img, pc, float4(0.0f));
    imageStoreFast(srt.accum_spec_img, pc, float4(0.0f));
    imageStoreFast(srt.out_moments_diff_img, pc, float4(0.0f));
    imageStoreFast(srt.out_moments_spec_img, pc, float4(0.0f));
    imageStoreFast(srt.init_svgf_diff_img, pc, float4(0.0f, 0.0f, 0.0f, -1.0f));
    imageStoreFast(srt.init_svgf_spec_img, pc, float4(0.0f, 0.0f, 0.0f, -1.0f));
    if (write_depth) {
      imageStoreFast(srt.out_lin_depth_img, pc, float4(1e6f, 0.0f, 0.0f, 0.0f));
    }
    return;
  }

  const ViewMatrices view = views.get(0);
  const float2 uv = (float2(pc) + 0.5f) / float2(full_sz);
  const float lin_z = rt_common::fast_linear_z(view, d_std);
  bool hd_g = false, hs_g = false;
  float3 Nd_g = float3(0.0f, 0.0f, 1.0f), Ns_g = float3(0.0f, 0.0f, 1.0f);
  float rough_g = 0.5f;
  const bool do_denoise = (flags & RTDI_FLAG_DENOISE) != 0;
  if (do_denoise) {
    fetch_surface_closures(gbuf_reader, pc, hd_g, Nd_g, hs_g, Ns_g, rough_g);
  }
  const float3 fallback_n = do_denoise ? (hd_g ? Nd_g : (hs_g ? Ns_g : float3(0.0f, 0.0f, 1.0f))) :
                                         float3(0.0f, 0.0f, 1.0f);
  const float3 N0 = load_geom_normal(srt.prepass_normal_tx, pc, full_sz, fallback_n);
  if (write_depth) {
    imageStoreFast(srt.out_lin_depth_img, pc, rt_common::svgf_pack_depth_normal(lin_z, N0));
  }
  if (do_denoise) {
    if (!hd_g) {
      Nd_g = N0;
    }
    if (!hs_g) {
      Ns_g = N0;
    }
    imageStoreFast(srt.out_guide_img, pc, rt_common::svgf_pack_rtdi_guide(Nd_g, Ns_g, rough_g));
  }

  const int res_scale = max(srt.rtdi.extra.x, 1);
  const int frame_idx = srt.rtdi.config.z;
  const int2 sub_off = (res_scale > 1) ? int2(frame_idx & 1, (frame_idx >> 1) & 1) : int2(0);
  const int2 base_tc = clamp_px(pc / res_scale, trace_sz);
  float4 cur_d = texelFetch(srt.raw_diff_tx, base_tc, 0);
  float4 cur_s = texelFetch(srt.raw_spec_tx, base_tc, 0);
  const float clamp_val = max(srt.rtdi.params1.w, 1.0f);
  const float fp16_cap = min(max(clamp_val * 2.0f, 100.0f), 8000.0f);
  cur_d.rgb = sanitize_clamp_rgb(cur_d.rgb, fp16_cap);
  cur_s.rgb = sanitize_clamp_rgb(cur_s.rgb, fp16_cap);

  /* 3x3 spatial min/max + scalar luminance variance (used for clamping & N<4 SVGF variance). */
  float3 min_d = cur_d.rgb;
  float3 max_d = cur_d.rgb;
  float3 min_s = cur_s.rgb;
  float3 max_s = cur_s.rgb;
  float lmd1 = 0.0f, lmd2 = 0.0f, lmdw = 0.0f;
  float lms1 = 0.0f, lms2 = 0.0f, lmsw = 0.0f;
  float nb_ls_sum = 0.0f, nb_ls_max1 = 0.0f, nb_ls_max2 = 0.0f;
  int nb_ls_cnt = 0;
  for (int dy = -1; dy <= 1; dy++) {
    for (int dx = -1; dx <= 1; dx++) {
      int2 nt = clamp_px(base_tc + int2(dx, dy), trace_sz);
      int2 ref_pc = clamp_px(nt * res_scale + sub_off, full_sz);
      float nd = load_d_std(srt.depth_tx, ref_pc, full_sz);
      if (is_sky(nd)) {
        continue;
      }
      float nz = rt_common::fast_linear_z(view, nd);
      float3 nN = load_geom_normal(srt.prepass_normal_tx, ref_pc, full_sz, N0);
      float n_dot = dot(N0, nN);
      float bw = (n_dot >= 0.55f) ?
                     (exp(-abs(nz - lin_z) / max(lin_z * 0.05f, 1e-3f)) *
                      pow(max(n_dot, 0.0f), 3.0f)) :
                     0.0f;
      float4 nd_v = texelFetch(srt.raw_diff_tx, nt, 0);
      float4 ns_v = texelFetch(srt.raw_spec_tx, nt, 0);
      if (nd_v.a > 1e-4f) {
        float3 v = sanitize_clamp_rgb(nd_v.rgb, fp16_cap);
        min_d = min(min_d, v);
        max_d = max(max_d, v);
        float ld = rt_common::svgf_luma(v);
        lmd1 += ld * bw;
        lmd2 += ld * ld * bw;
        lmdw += bw;
      }
      if (ns_v.a > 1e-4f) {
        float3 v = sanitize_clamp_rgb(ns_v.rgb, fp16_cap);
        min_s = min(min_s, v);
        max_s = max(max_s, v);
        float ls = rt_common::svgf_luma(v);
        lms1 += ls * bw;
        lms2 += ls * ls * bw;
        lmsw += bw;
        if (!(dx == 0 && dy == 0) && n_dot >= 0.55f &&
            abs(nz - lin_z) < max(lin_z * 0.04f, 0.02f))
        {
          nb_ls_sum += ls;
          nb_ls_cnt++;
          if (ls > nb_ls_max1) {
            nb_ls_max2 = nb_ls_max1;
            nb_ls_max1 = ls;
          }
          else if (ls > nb_ls_max2) {
            nb_ls_max2 = ls;
          }
        }
      }
    }
  }

  /* Coplanar 3x3 outlier firefly clamp for glossy/rough specular direct spikes before SVGF. */
  float ls_cur = rt_common::svgf_luma(cur_s.rgb);
  if (cur_s.a > 1e-4f && rough_g > 0.035f && nb_ls_cnt >= 3 && ls_cur > 1e-4f) {
    const float nb_mean = nb_ls_sum / float(nb_ls_cnt);
    const float ceil_s = max(nb_ls_max2 * 1.4f + 0.08f, nb_mean * 2.4f + 0.12f);
    if (ls_cur > ceil_s) {
      cur_s.rgb *= ceil_s / ls_cur;
      ls_cur = ceil_s;
    }
  }
  const float ld_cur = rt_common::svgf_luma(cur_d.rgb);
  const float ld_mean = (lmdw > 1e-5f) ? (lmd1 / lmdw) : ld_cur;
  const float ls_mean = (lmsw > 1e-5f) ? (lms1 / lmsw) : ls_cur;
  const float var_d_sp = max((lmdw > 1e-5f) ? (lmd2 / lmdw - ld_mean * ld_mean) : 0.0f, 0.0f);
  const float var_s_sp = max((lmsw > 1e-5f) ? (lms2 / lmsw - ls_mean * ls_mean) : 0.0f, 0.0f);

  float md1 = ld_cur, md2 = ld_cur * ld_cur, nd_len = (cur_d.a > 1e-4f) ? 1.0f : 0.0f;
  float ms1 = ls_cur, ms2 = ls_cur * ls_cur, ns_len = (cur_s.a > 1e-4f) ? 1.0f : 0.0f;
  float init_var_d = (cur_d.a > 1e-4f) ? max(var_d_sp * 4.0f, 1e-3f) : -1.0f;
  float init_var_s = (cur_s.a > 1e-4f) ? max(var_s_sp * 4.0f, 1e-3f) : -1.0f;

  const bool use_temporal = (flags & RTDI_FLAG_TEMPORAL) != 0 &&
                            (flags & RTDI_FLAG_VALID_HISTORY) != 0;
  if (use_temporal) {
    const bool is_static = (flags & RTDI_FLAG_STATIC_CAMERA) != 0;
    const bool is_dynamic = (flags & RTDI_FLAG_SCENE_DYNAMIC) != 0;
    const bool is_prog = (flags & RTDI_FLAG_PROGRESSIVE) != 0 && !is_dynamic;
    bool reproj_ok = false;
    float4 hd = float4(0.0f), hs = float4(0.0f);
    float4 hmd = float4(0.0f), hms = float4(0.0f);

    if (is_static && !is_dynamic) {
      float2 prev_zn = texelFetch(srt.history_depth_tx, pc, 0).rg;
      if (rt_common::svgf_reproj_consistent(prev_zn, lin_z, N0, 0.04f, 0.88f)) {
        hd = texelFetch(srt.hist_diff_tx, pc, 0);
        hs = texelFetch(srt.hist_spec_tx, pc, 0);
        hmd = texelFetch(srt.hist_moments_diff_tx, pc, 0);
        hms = texelFetch(srt.hist_moments_spec_tx, pc, 0);
        reproj_ok = true;
      }
    }
    else {
      float2 prev_uv = uv;
      bool have_prev_uv = false;
      const float3 P = view.point_screen_to_world(float3(uv, d_std));
      const float4 prev_clip = srt.rtdi.history_persmat * float4(P, 1.0f);
      const float expected_prev_z = rt_common::expected_prev_linear_z(
          srt.rtdi.history_persmat, prev_clip);
      const float4 vel = texelFetch(srt.vector_tx, pc, 0);
      if (vel.x != VELOCITY_INVALID && abs(vel.x) < 16.0f && abs(vel.y) < 16.0f) {
        prev_uv = uv + vel.xy * 100.0f;
        have_prev_uv = all(greaterThanEqual(prev_uv, float2(0.0f))) &&
                       all(lessThan(prev_uv, float2(1.0f)));
      }
      if (!have_prev_uv && prev_clip.w > 1e-5f) {
        prev_uv = (prev_clip.xy / prev_clip.w) * 0.5f + 0.5f;
        have_prev_uv = all(greaterThanEqual(prev_uv, float2(0.0f))) &&
                       all(lessThan(prev_uv, float2(1.0f)));
      }
      if (have_prev_uv) {
        const int2 prev_pc = clamp_px(int2(prev_uv * float2(full_sz)), full_sz);
        float2 prev_zn = texelFetch(srt.history_depth_tx, prev_pc, 0).rg;
        if (rt_common::svgf_reproj_consistent(prev_zn, expected_prev_z, N0, 0.05f, 0.72f)) {
          hd = textureLod(srt.hist_diff_tx, prev_uv, 0.0f);
          hs = textureLod(srt.hist_spec_tx, prev_uv, 0.0f);
          hmd = textureLod(srt.hist_moments_diff_tx, prev_uv, 0.0f);
          hms = textureLod(srt.hist_moments_spec_tx, prev_uv, 0.0f);
          reproj_ok = true;
        }
      }
    }

    if (reproj_ok) {
      hd.rgb = sanitize_clamp_rgb(hd.rgb, fp16_cap);
      hs.rgb = sanitize_clamp_rgb(hs.rgb, fp16_cap);
      const float max_blend = is_dynamic ? 0.45f : clamp(srt.rtdi.params1.y, 0.0f, 0.90f);
      const float max_len_cap = is_dynamic ? 3.0f : 32.0f;

      if (cur_d.a > 1e-4f && hd.a > 1e-4f && hmd.b > 0.5f) {
        if (is_static && is_prog) {
          nd_len = min(hmd.b + 1.0f, 4096.0f);
          float a_c = 1.0f / nd_len;
          float a_m = max(0.05f, 1.0f / nd_len);
          cur_d.rgb = mix(hd.rgb, cur_d.rgb, a_c);
          md1 = mix(max(hmd.x, 0.0f), ld_cur, a_m);
          md2 = mix(max(hmd.y, 0.0f), ld_cur * ld_cur, a_m);
          init_var_d = max(md2 - md1 * md1, 0.0f) / (1.0f + nd_len * 0.25f);
        }
        else {
          nd_len = min(hmd.b + 1.0f, max_len_cap);
          float a_c = max(1.0f - max_blend, 1.0f / nd_len);
          float a_m = max(0.2f, 1.0f / nd_len);
          float3 pad_d = (max_d - min_d) * (is_static ? 0.50f : 0.18f) +
                         float3(is_static ? 0.02f : 1e-3f);
          float3 cl_d = clamp(hd.rgb, min_d - pad_d, max_d + pad_d);
          cur_d.rgb = mix(cl_d, cur_d.rgb, a_c);
          md1 = mix(max(hmd.x, 0.0f), ld_cur, a_m);
          md2 = mix(max(hmd.y, 0.0f), ld_cur * ld_cur, a_m);
          float vt = max(md2 - md1 * md1, 0.0f);
          init_var_d = (nd_len < 4.0f) ?
                           mix(max(var_d_sp * (4.0f / nd_len), vt), vt, (nd_len - 1.0f) / 3.0f) :
                           vt;
        }
      }

      if (cur_s.a > 1e-4f && hs.a > 1e-4f && hms.b > 0.5f) {
        if (is_static && is_prog) {
          ns_len = min(hms.b + 1.0f, 4096.0f);
          float a_c = 1.0f / ns_len;
          float a_m = max(0.05f, 1.0f / ns_len);
          cur_s.rgb = mix(hs.rgb, cur_s.rgb, a_c);
          ms1 = mix(max(hms.x, 0.0f), ls_cur, a_m);
          ms2 = mix(max(hms.y, 0.0f), ls_cur * ls_cur, a_m);
          init_var_s = max(ms2 - ms1 * ms1, 0.0f) / (1.0f + ns_len * 0.25f);
        }
        else {
          ns_len = min(hms.b + 1.0f, max_len_cap);
          float a_c = max(1.0f - max_blend, 1.0f / ns_len);
          float a_m = max(0.2f, 1.0f / ns_len);
          float3 pad_s = (max_s - min_s) * (is_static ? 0.50f : 0.18f) +
                         float3(is_static ? 0.02f : 1e-3f);
          float3 cl_s = clamp(hs.rgb, min_s - pad_s, max_s + pad_s);
          cur_s.rgb = mix(cl_s, cur_s.rgb, a_c);
          ms1 = mix(max(hms.x, 0.0f), ls_cur, a_m);
          ms2 = mix(max(hms.y, 0.0f), ls_cur * ls_cur, a_m);
          float vt = max(ms2 - ms1 * ms1, 0.0f);
          init_var_s = (ns_len < 4.0f) ?
                           mix(max(var_s_sp * (4.0f / ns_len), vt), vt, (ns_len - 1.0f) / 3.0f) :
                           vt;
        }
      }
    }
  }

  imageStoreFast(srt.accum_diff_img, pc, cur_d);
  imageStoreFast(srt.accum_spec_img, pc, cur_s);
  imageStoreFast(srt.out_moments_diff_img, pc, float4(md1, md2, nd_len, max(init_var_d, 0.0f)));
  imageStoreFast(srt.out_moments_spec_img, pc, float4(ms1, ms2, ns_len, max(init_var_s, 0.0f)));
  imageStoreFast(srt.init_svgf_diff_img, pc, float4(cur_d.rgb, init_var_d));
  imageStoreFast(srt.init_svgf_spec_img, pc, float4(cur_s.rgb, init_var_s));
}

[[compute, local_size(8, 8)]]
void rtdi_spatial_comp([[resource_table]] const SpatialResources &srt,
                       [[global_invocation_id]] const uint3 global_id)
{
  const int2 full_sz = srt.rtdi.screen.zw;
  const int2 pc = int2(global_id.xy);
  if (pc.x >= full_sz.x || pc.y >= full_sz.y) {
    return;
  }

  const int flags = srt.rtdi.config.w;
  const bool is_final = (flags & RTDI_FLAG_FINAL_PASS) != 0;
  const bool bypass_denoise = (flags & RTDI_FLAG_BYPASS_DENOISE) != 0;
  const float clamp_val = max(srt.rtdi.params1.w, 1.0f);
  const float fp16_cap = min(max(clamp_val * 2.0f, 100.0f), 8000.0f);
  if (bypass_denoise) {
    const int2 trace_sz = srt.rtdi.screen.xy;
    const int res_scale = max(srt.rtdi.extra.x, 1);
    const int2 tc = clamp_px(pc / res_scale, trace_sz);
    float4 cd_raw = texelFetch(srt.src_diff_tx, tc, 0);
    float4 cs_raw = texelFetch(srt.src_spec_tx, tc, 0);
    float3 bd = (cd_raw.a > 1e-4f) ? sanitize_clamp_rgb(cd_raw.rgb, fp16_cap) : float3(0.0f);
    float3 bs = (cs_raw.a > 1e-4f) ? sanitize_clamp_rgb(cs_raw.rgb, fp16_cap) : float3(0.0f);
    float ld_max1 = 0.0f, ld_max2 = 0.0f, ld_sum = 0.0f;
    float ls_max1 = 0.0f, ls_max2 = 0.0f, ls_sum = 0.0f;
    int nd_cnt = 0, ns_cnt = 0;
    for (int dy = -1; dy <= 1; dy++) {
      for (int dx = -1; dx <= 1; dx++) {
        if (dx == 0 && dy == 0) {
          continue;
        }
        int2 ntc = clamp_px(tc + int2(dx, dy), trace_sz);
        float4 nd_s = texelFetch(srt.src_diff_tx, ntc, 0);
        if (nd_s.a > 1e-4f) {
          float l = rt_common::svgf_luma(sanitize_clamp_rgb(nd_s.rgb, fp16_cap));
          ld_sum += l;
          nd_cnt++;
          if (l > ld_max1) {
            ld_max2 = ld_max1;
            ld_max1 = l;
          }
          else if (l > ld_max2) {
            ld_max2 = l;
          }
        }
        float4 ns_s = texelFetch(srt.src_spec_tx, ntc, 0);
        if (ns_s.a > 1e-4f) {
          float l = rt_common::svgf_luma(sanitize_clamp_rgb(ns_s.rgb, fp16_cap));
          ls_sum += l;
          ns_cnt++;
          if (l > ls_max1) {
            ls_max2 = ls_max1;
            ls_max1 = l;
          }
          else if (l > ls_max2) {
            ls_max2 = l;
          }
        }
      }
    }
    if (cd_raw.a > 1e-4f && nd_cnt >= 3) {
      float lc = rt_common::svgf_luma(bd);
      float ceil_d = max(ld_max2 * 1.4f + 0.05f, (ld_sum / float(nd_cnt)) * 2.2f + 0.08f);
      if (lc > ceil_d && lc > 1e-4f) {
        bd *= ceil_d / lc;
      }
    }
    if (cs_raw.a > 1e-4f && ns_cnt >= 3) {
      float lc = rt_common::svgf_luma(bs);
      float ceil_s = max(ls_max2 * 1.4f + 0.08f, (ls_sum / float(ns_cnt)) * 2.4f + 0.12f);
      if (lc > ceil_s && lc > 1e-4f) {
        bs *= ceil_s / lc;
      }
    }
    const float bi = max(srt.rtdi.params0.x, 0.0f);
    bd = sanitize_clamp_rgb(bd * bi, fp16_cap);
    bs = sanitize_clamp_rgb(bs * bi, fp16_cap);
    imageStoreFast(srt.out_diff_img, pc, float4(bd, (cd_raw.a > 1e-4f) ? 1.0f : 0.0f));
    imageStoreFast(srt.out_spec_img, pc, float4(bs, (cs_raw.a > 1e-4f) ? 1.0f : 0.0f));
    return;
  }
  const float inv_mask = is_final ? 0.0f : -1.0f;
  const float2 zn0 = texelFetch(srt.lin_depth_tx, pc, 0).rg;
  if (rt_common::svgf_is_sky_zn(zn0)) {
    imageStoreFast(srt.out_diff_img, pc, float4(0.0f, 0.0f, 0.0f, inv_mask));
    imageStoreFast(srt.out_spec_img, pc, float4(0.0f, 0.0f, 0.0f, inv_mask));
    return;
  }

  float4 cd = texelFetch(srt.src_diff_tx, pc, 0);
  float4 cs = texelFetch(srt.src_spec_tx, pc, 0);
  const bool has_d = (cd.a >= 0.0f);
  const bool has_s = (cs.a >= 0.0f);
  const float radius_param = srt.rtdi.params1.x;
  const int step = srt.rtdi.extra.w;
  const bool do_atrous = (flags & RTDI_FLAG_DENOISE) != 0 && (radius_param > 1e-3f) && (step > 0);

  float3 out_d = has_d ? sanitize_clamp_rgb(cd.rgb, fp16_cap) : float3(0.0f);
  float3 out_s = has_s ? sanitize_clamp_rgb(cs.rgb, fp16_cap) : float3(0.0f);
  float out_vd = has_d ? max(cd.a, 0.0f) : -1.0f;
  float out_vs = has_s ? max(cs.a, 0.0f) : -1.0f;

  if (do_atrous && (has_d || has_s)) {
    /* 3x3 Gaussian variance pre-filter for both diffuse and specular channels. */
    float vd_sum = 0.0f, vd_w = 0.0f;
    float vs_sum = 0.0f, vs_w = 0.0f;
    for (int dy = -1; dy <= 1; dy++) {
      for (int dx = -1; dx <= 1; dx++) {
        int2 vc = clamp_px(pc + int2(dx, dy), full_sz);
        float kv = ((dx == 0) ? 1.0f : 0.5f) * ((dy == 0) ? 1.0f : 0.5f);
        if (has_d) {
          float va = texelFetch(srt.src_diff_tx, vc, 0).a;
          if (va >= 0.0f) {
            vd_sum += va * kv;
            vd_w += kv;
          }
        }
        if (has_s) {
          float va = texelFetch(srt.src_spec_tx, vc, 0).a;
          if (va >= 0.0f) {
            vs_sum += va * kv;
            vs_w += kv;
          }
        }
      }
    }
    const float var_d_filt = (vd_w > 1e-5f) ? (vd_sum / vd_w) : max(out_vd, 0.0f);
    const float var_s_filt = (vs_w > 1e-5f) ? (vs_sum / vs_w) : max(out_vs, 0.0f);

    const float lin_z = zn0.x;
    const float3 Ng0 = rt_common::svgf_unpack_normal_f32(zn0.y);
    float3 Nd0 = Ng0, Ns0 = Ng0;
    float rough_spec = 0.5f;
    rt_common::svgf_unpack_rtdi_guide(
        texelFetch(srt.guide_closure_tx, pc, 0).rg, Ng0, Nd0, Ns0, rough_spec);

    const float max_spec_step = max(
        radius_param * 14.0f * clamp(rough_spec * 2.0f, 0.0f, 1.0f), 0.75f);
    const bool filter_s = has_s && (rough_spec > 0.03f) && (float(step) <= max_spec_step * 1.25f);
    const bool need_d = has_d && (out_vd > 1e-7f || var_d_filt > 1e-7f);
    const bool need_s = filter_s && (out_vs > 1e-7f || var_s_filt > 1e-7f);

    if (need_d || need_s) {
      const float z_xp = texelFetch(srt.lin_depth_tx, clamp_px(pc + int2(1, 0), full_sz), 0).r;
      const float z_xm = texelFetch(srt.lin_depth_tx, clamp_px(pc - int2(1, 0), full_sz), 0).r;
      const float z_yp = texelFetch(srt.lin_depth_tx, clamp_px(pc + int2(0, 1), full_sz), 0).r;
      const float z_ym = texelFetch(srt.lin_depth_tx, clamp_px(pc - int2(0, 1), full_sz), 0).r;
      const float2 grad_z = rt_common::svgf_depth_grad(lin_z, z_xp, z_xm, z_yp, z_ym);

      const bool is_prog = (flags & RTDI_FLAG_PROGRESSIVE) != 0 &&
                           (flags & RTDI_FLAG_SCENE_DYNAMIC) == 0;
      const float prog_decay = is_prog ?
                                   (1.0f / sqrt(1.0f + float(max(srt.rtdi.extra.z, 0)) * 0.35f)) :
                                   1.0f;
      const float phi_ld = max(radius_param * 3.8f * prog_decay, 0.05f);
      const float phi_ls = max(
          radius_param * 3.5f * mix(0.5f, 1.3f, clamp(rough_spec * 2.0f, 0.0f, 1.0f)) * prog_decay,
          0.05f);

      const float ld0 = rt_common::svgf_luma(out_d);
      const float ls0 = rt_common::svgf_luma(out_s);
      const float var_s_safe = min(
          var_s_filt, ls0 * ls0 * 6.0f + mix(0.15f, 1.5f, smoothstep(0.06f, 0.25f, rough_spec)));
      const float tm_s = 2.0f;

      float3 sum_d = out_d;
      float sum_wd = 1.0f;
      float sum_w2vd = max(out_vd, 0.0f);

      float3 sum_s = out_s / (tm_s + ls0);
      float sum_ws = 1.0f;
      float sum_w2vs = max(out_vs, 0.0f);

      for (int dy = -1; dy <= 1; dy++) {
        for (int dx = -1; dx <= 1; dx++) {
          if (dx == 0 && dy == 0) {
            continue;
          }
          int2 off = int2(dx, dy) * step;
          int2 sc = pc + off;
          if (sc.x < 0 || sc.y < 0 || sc.x >= full_sz.x || sc.y >= full_sz.y) {
            continue;
          }
          float2 s_zn = texelFetch(srt.lin_depth_tx, sc, 0).rg;
          if (rt_common::svgf_is_sky_zn(s_zn)) {
            continue;
          }
          float sz = s_zn.x;
          float3 sNg = rt_common::svgf_unpack_normal_f32(s_zn.y);
          /* Hard sharp-corner cutoff (rejects 60-90 deg walls/creases, passes smooth low-poly facets). */
          if (dot(Ng0, sNg) < 0.55f) {
            continue;
          }

          float k_w = ((dx == 0) ? 1.0f : 0.5f) * ((dy == 0) ? 1.0f : 0.5f);
          float w_z = rt_common::svgf_weight_depth(lin_z, sz, off, grad_z, 1.5f);
          float w_base = k_w * w_z;
          if (w_base <= 1e-5f) {
            continue;
          }

          float3 sNd = sNg, sNs = sNg;
          float s_rough = 0.5f;
          rt_common::svgf_unpack_rtdi_guide(
              texelFetch(srt.guide_closure_tx, sc, 0).rg, sNg, sNd, sNs, s_rough);

          if (need_d) {
            float4 sv = texelFetch(srt.src_diff_tx, sc, 0);
            if (sv.a >= 0.0f) {
              float3 srgb = sanitize_clamp_rgb(sv.rgb, fp16_cap);
              float w_nd = rt_common::svgf_weight_normal(Nd0, sNd, 24.0f);
              float w_ld = rt_common::svgf_weight_luma(
                  ld0, rt_common::svgf_luma(srgb), var_d_filt, phi_ld);
              float w = w_base * w_nd * w_ld;
              if (w > 1e-5f) {
                sum_d += srgb * w;
                sum_wd += w;
                sum_w2vd += w * w * sv.a;
              }
            }
          }

          if (need_s) {
            float4 sv = texelFetch(srt.src_spec_tx, sc, 0);
            if (sv.a >= 0.0f) {
              float3 srgb = sanitize_clamp_rgb(sv.rgb, fp16_cap);
              float s_ls = rt_common::svgf_luma(srgb);
              float w_ns = rt_common::svgf_weight_normal(Ns0, sNs, 48.0f);
              float w_r = exp(-abs(s_rough - rough_spec) * 12.0f);
              float w_ls = rt_common::svgf_weight_luma(ls0, s_ls, var_s_safe, phi_ls);
              float w = w_base * w_ns * w_r * w_ls;
              if (w > 1e-5f) {
                sum_s += (srgb / (tm_s + s_ls)) * w;
                sum_ws += w;
                sum_w2vs += w * w * sv.a;
              }
            }
          }
        }
      }

      if (need_d) {
        out_d = sum_d / sum_wd;
        out_vd = sum_w2vd / max(sum_wd * sum_wd, 1e-8f);
      }
      if (need_s) {
        float3 avg_s_tm = sum_s / sum_ws;
        out_s = avg_s_tm * (tm_s / max(1.0f - rt_common::svgf_luma(avg_s_tm), 1e-3f));
        out_vs = sum_w2vs / max(sum_ws * sum_ws, 1e-8f);
      }
    }
  }

  if (is_final && ((flags & RTDI_FLAG_TEMPORAL) != 0)) {
    const float final_intensity = max(srt.rtdi.params0.x, 0.0f);
    out_d *= final_intensity;
    out_s *= final_intensity;
  }
  out_d = sanitize_clamp_rgb(out_d, fp16_cap);
  out_s = sanitize_clamp_rgb(out_s, fp16_cap);
  imageStoreFast(
      srt.out_diff_img, pc, float4(out_d, is_final ? (has_d ? 1.0f : 0.0f) : out_vd));
  imageStoreFast(
      srt.out_spec_img, pc, float4(out_s, is_final ? (has_s ? 1.0f : 0.0f) : out_vs));
}

}  // namespace eevee::rtdi

PipelineCompute eevee_rtdi_trace(eevee::rtdi::rtdi_trace_comp);
PipelineCompute eevee_rtdi_restir_spatial(eevee::rtdi::rtdi_restir_spatial_comp);
PipelineCompute eevee_rtdi_temporal(eevee::rtdi::rtdi_temporal_comp);
PipelineCompute eevee_rtdi_spatial(eevee::rtdi::rtdi_spatial_comp);
