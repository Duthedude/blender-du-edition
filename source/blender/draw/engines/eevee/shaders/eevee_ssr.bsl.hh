/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * AAA Screen Space Reflections (SSR):
 * 1. Exact Stackless 2D DDA over dedicated Min-Z Hierarchical-Z pyramid (safe against thin
 *    foreground silhouettes in front of sky).
 * 2. Heitz 2018 GGX VNDF sampling with Owen-scrambled Blue Noise + R2 sequence + sub-pixel
 *    golden-ratio ray origin jitter.
 * 3. Hybrid Zero-Lag Frame-0 hit shading (current-frame emission + GBuffer * direct/indirect)
 *    paired with Multi-Bounce Karis-prefiltered HDR previous-scene-color mip pyramid.
 * 4. Three AAA algorithms:
 *    - ReSTIR Stochastic (Temporal + 4-tap Pairwise MIS Spatial Reservoir Reuse w/ Jacobian)
 *    - Frostbite Cone-Reuse (9-tap BRDF-weighted hit-point reuse + cone mip sampling)
 *    - Performance (Fast 1-SPP Hi-Z DDA + cone mip sampling)
 * 5. Dual Virtual-Point / Surface Temporal Reprojection with YCoCg variance clamping &
 *    Hit-Distance disocclusion + Contact-Hardening Variance-Guided SVGF A-Trous denoiser.
 * 6. Analytical Skybox / Volumetric Cloud reflection + Probe SH fallback + Analytic Light shapes.
 */

#pragma once

#include "draw_view.bsl.hh"
#include "eevee_closure.bsl.hh"
#include "eevee_defines.hh"
#include "eevee_gbuffer_read.bsl.hh"
#include "eevee_light_data.bsl.hh"
#include "eevee_lightprobe_sphere.bsl.hh"
#include "eevee_lightprobe_volume.bsl.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "eevee_rt_light_loop.bsl.hh"
#include "eevee_ssr_shared.hh"
#include "eevee_utility_tx.bsl.hh"
#include "gpu_shader_math_vector_safe.bsl.hh"
#include "gpu_shader_shared_exponent.bsl.hh"
#include "gpu_shader_utildefines.bsl.hh"

namespace eevee::ssr {

struct MinHizResources {
  /* x: mip_level (0 reads depth_tx, >=1 reads src_hiz_tx), y: src_w, z: src_h, w: 0 */
  [[push_constant]] int4 mip_info;
  [[sampler(0)]] sampler2DDepth depth_tx;
  [[sampler(1)]] sampler2D src_hiz_tx;
  [[image(0, write, SFLOAT_32)]] image2D dst_hiz_img;
};

struct SceneMipResources {
  /* x: mip_level (0 copies & sanitizes combined_tx, >=1 Karis 2x2 downsample), y: src_w, z: src_h */
  [[push_constant]] int4 mip_info;
  [[sampler(0)]] sampler2D src_color_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D dst_color_img;
};

/* NOTE: Never use sampler slots 2 (UtilityTexture), 3 (HiZ), 6 (VolumeProbe), 7 (SphereProbe),
 * or 17..19 (gbuffer::Reader). */
struct TraceResources {
  [[uniform(0)]] const SSRData &ssr;
  [[sampler(0)]] sampler2DDepth depth_tx;
  [[sampler(1)]] sampler2D prepass_normal_tx;
  [[sampler(4)]] sampler2D min_hiz_tx;
  [[sampler(5)]] sampler2D prev_scene_color_tx;
  [[sampler(8)]] sampler2D prev_lin_depth_tx;
  [[sampler(9)]] usampler2DArray direct_radiance_txs;
  [[sampler(10)]] sampler2D indirect_radiance_1_tx;
  [[sampler(11)]] sampler2D indirect_radiance_2_tx;
  [[sampler(12)]] sampler2D indirect_radiance_3_tx;
  [[sampler(13)]] sampler2D emission_tx;
  [[sampler(14)]] sampler2D prev_res_pos_tx;
  [[sampler(15)]] sampler2D prev_res_rad_tx;
  [[sampler(16)]] sampler2D prev_res_meta_tx;
  [[sampler(20)]] sampler2D bent_normal_tx;
  /* RGBA16F: rgb = reflected radiance, a = hit distance (meters, -1 = skip/sky) */
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D raw_ssr_img;
  /* RGBA16F: r = rough_w, g = perceptual_roughness, b = hit_conf, a = sample_pdf */
  [[image(1, write, SFLOAT_16_16_16_16)]] image2D raw_weight_img;
  /* ReSTIR / Frostbite hit info: xyz = P_hit_ws, w = packed hit normal (or float-bits hit_px) */
  [[image(2, write, SFLOAT_32_32_32_32)]] image2D tmp_res_pos_img;
  /* rgba: hit radiance + hit_t (negative = miss / sky) */
  [[image(3, write, SFLOAT_16_16_16_16)]] image2D tmp_res_rad_img;
  /* xyzw: W, M, lin_z, packed N_geom */
  [[image(4, write, SFLOAT_32_32_32_32)]] image2D tmp_res_meta_img;
};

struct ResolveResources {
  [[uniform(0)]] const SSRData &ssr;
  [[sampler(0)]] sampler2DDepth depth_tx;
  [[sampler(1)]] sampler2D prepass_normal_tx;
  [[sampler(4)]] sampler2D raw_ssr_tx;
  [[sampler(5)]] sampler2D raw_weight_tx;
  [[sampler(8)]] sampler2D prev_scene_color_tx;
  [[sampler(9)]] sampler2D prev_lin_depth_tx;
  [[sampler(14)]] sampler2D tmp_res_pos_tx;
  [[sampler(15)]] sampler2D tmp_res_rad_tx;
  [[sampler(16)]] sampler2D tmp_res_meta_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D post_reuse_ssr_img;
  [[image(1, write, SFLOAT_32_32_32_32)]] image2D out_res_pos_img;
  [[image(2, write, SFLOAT_16_16_16_16)]] image2D out_res_rad_img;
  [[image(3, write, SFLOAT_32_32_32_32)]] image2D out_res_meta_img;
};

struct TemporalResources {
  [[uniform(0)]] const SSRData &ssr;
  [[sampler(0)]] sampler2DDepth depth_tx;
  [[sampler(1)]] sampler2D prepass_normal_tx;
  [[sampler(4)]] sampler2D src_ssr_tx;
  [[sampler(5)]] sampler2D raw_weight_tx;
  [[sampler(8)]] sampler2D history_ssr_tx;
  [[sampler(9)]] sampler2D history_depth_tx;
  [[sampler(10)]] sampler2D history_moments_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D accum_ssr_img;
  [[image(1, write, SFLOAT_32_32)]] image2D out_lin_depth_img;
  [[image(2, write, SFLOAT_16_16_16_16)]] image2D out_moments_img;
  [[image(3, write, SFLOAT_16_16_16_16)]] image2D init_svgf_img;
  [[image(4, write, SFLOAT_16)]] image2D init_var_img;
};

struct SpatialResources {
  [[uniform(0)]] const SSRData &ssr;
  [[sampler(0)]] sampler2D lin_depth_tx;
  [[sampler(1)]] sampler2D accum_ssr_tx;
  [[sampler(4)]] sampler2D raw_weight_tx;
  [[sampler(5)]] sampler2D src_var_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_ssr_img;
  [[image(1, write, SFLOAT_16)]] image2D out_var_img;
};

int2 ssr_clamp_px(int2 c, int2 sz)
{
  return clamp(c, int2(0), sz - int2(1));
}

float ssr_load_d_std(sampler2DDepth depth_tx, int2 c, int2 sz)
{
  return reverse_z::read(texelFetch(depth_tx, ssr_clamp_px(c, sz), 0).r);
}

bool ssr_is_sky(float d_std)
{
  return d_std >= 0.999999f;
}

float3 ssr_sanitize(float3 c)
{
  return (any(isnan(c)) || any(isinf(c))) ? float3(0.0f) : max(c, float3(0.0f));
}

float ssr_luma(float3 c)
{
  return max(dot(max(c, float3(0.0f)), float3(0.2126729f, 0.7151522f, 0.0721750f)), 0.0f);
}

float2 ssr_hash2_pcg(int2 px, int seed)
{
  uint x = uint(px.x) * 1664525u + uint(px.y) * 1013904223u + uint(seed) * 2246822519u;
  x ^= x >> 16u;
  x *= 0x7feb352du;
  x ^= x >> 15u;
  uint y = x * 0x846ca68bu + 0x9e3779b9u;
  y ^= y >> 16u;
  return float2(float(x & 0x00FFFFFFu), float(y & 0x00FFFFFFu)) * (1.0f / 16777216.0f);
}

/* C2 Quintic screen-edge fade (eliminates second-derivative border seams). */
float ssr_screen_edge_fade(float2 uv, float edge_width)
{
  float ew = max(edge_width, 0.005f);
  float2 dist = min(uv, float2(1.0f) - uv) / ew;
  float2 t = clamp(dist, float2(0.0f), float2(1.0f));
  float2 s = t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
  return s.x * s.y;
}

void ssr_build_onb(float3 N, float3 &T, float3 &B)
{
  float s = (N.z >= 0.0f) ? 1.0f : -1.0f;
  float a = -1.0f / (s + N.z);
  float b = N.x * N.y * a;
  T = float3(1.0f + s * N.x * N.x * a, s * b, -s * N.x);
  B = float3(b, s + N.y * N.y * a, -N.y);
}

/* Heitz 2018 GGX Visible Normal Distribution Function (VNDF) sampling. */
float3 ssr_sample_ggx_vndf(float2 u, float3 V_local, float rough)
{
  float a = max(rough * rough, 0.001f);
  float3 Vh = safe_normalize(float3(a * V_local.x, a * V_local.y, max(V_local.z, 1e-4f)));
  float lensq = Vh.x * Vh.x + Vh.y * Vh.y;
  float3 T1 = lensq > 1e-6f ? float3(-Vh.y, Vh.x, 0.0f) * inversesqrt(lensq) :
                              float3(1.0f, 0.0f, 0.0f);
  float3 T2 = cross(Vh, T1);
  float r = sqrt(clamp(u.x, 0.0f, 1.0f));
  float phi = 6.28318530718f * u.y;
  float t1 = r * cos(phi);
  float t2 = r * sin(phi);
  float s = 0.5f * (1.0f + Vh.z);
  t2 = (1.0f - s) * sqrt(max(1.0f - t1 * t1, 0.0f)) + s * t2;
  float3 Nh = t1 * T1 + t2 * T2 + sqrt(max(0.0f, 1.0f - t1 * t1 - t2 * t2)) * Vh;
  return safe_normalize(float3(a * Nh.x, a * Nh.y, max(0.0f, Nh.z)));
}

/* GGX VNDF directional PDF matching Heitz 2018 ssr_sample_ggx_vndf(). */
float ssr_ggx_vndf_pdf(float3 N, float3 V, float3 L, float rough)
{
  float NdotV = max(dot(N, V), 1e-4f);
  float NdotL = max(dot(N, L), 0.0f);
  if (NdotL <= 1e-4f) {
    return 0.0f;
  }
  float3 H = safe_normalize(V + L);
  float NdotH = max(dot(N, H), 0.0f);
  float a = max(rough * rough, 0.002f);
  float a2 = a * a;
  float denom = NdotH * NdotH * (a2 - 1.0f) + 1.0f;
  float D = a2 / max(3.14159265f * denom * denom, 1e-6f);
  float tan2_v = max(1.0f - NdotV * NdotV, 0.0f) / max(NdotV * NdotV, 1e-6f);
  float G1_v = 2.0f / (1.0f + sqrt(1.0f + a2 * tan2_v));
  return (D * G1_v) / max(4.0f * NdotV, 1e-4f);
}

/* Frostbite / Karis BRDF lobe weight for neighbor hit-point reuse. */
float ssr_ggx_brdf_eval(float3 N, float3 V, float3 L, float rough)
{
  float NdotV = max(dot(N, V), 1e-4f);
  float NdotL = max(dot(N, L), 0.0f);
  if (NdotL <= 1e-4f) {
    return 0.0f;
  }
  float3 H = safe_normalize(V + L);
  float NdotH = max(dot(N, H), 0.0f);
  float a = max(rough * rough, 0.002f);
  float a2 = a * a;
  float denom = NdotH * NdotH * (a2 - 1.0f) + 1.0f;
  float D = a2 / max(3.14159265f * denom * denom, 1e-6f);
  float k = (a * 0.5f);
  float G_l = NdotL / (NdotL * (1.0f - k) + k);
  float G_v = NdotV / (NdotV * (1.0f - k) + k);
  return (D * G_l * G_v) / max(4.0f * NdotV, 1e-4f);
}

float ssr_target_pdf(float3 rad, float3 N, float3 V, float3 L, float rough)
{
  return ssr_luma(rad) * ssr_ggx_vndf_pdf(N, V, L, rough);
}

float3 ssr_load_geom_normal(sampler2D prepass_normal_tx, int2 c, int2 sz)
{
  float3 raw = texelFetch(prepass_normal_tx, ssr_clamp_px(c, sz), 0).rgb;
  if (dot(raw, raw) > 1e-4f) {
    return safe_normalize(raw * 2.0f - 1.0f);
  }
  return float3(0.0f, 0.0f, 1.0f);
}

/* Picks sharpest GGX reflection closure (supports Metallic mirrors and ClearCoat top coat). */
bool ssr_fetch_reflection_closure(const ::gbuffer::Reader &gbuf_reader,
                                  int2 pc,
                                  float3 &r_N,
                                  float &r_rough)
{
  const ::gbuffer::Layers gbuf = gbuf_reader.read_layers(pc);
  const uchar cnt = gbuf.header.closure_len();
  bool found = false;
  float best_r = 2.0f;
  float3 best_N = float3(0.0f, 0.0f, 1.0f);
  for (int i = 0; i < 3; i++) [[unroll]] {
    if (i < int(cnt)) {
      ClosureUndetermined cl = gbuf.layer[i];
      if (cl.type == CLOSURE_BSDF_MICROFACET_GGX_REFLECTION_ID) {
        float r = clamp(closure_apparent_roughness_get(cl), 0.0f, 1.0f);
        if (r < best_r) {
          best_r = r;
          best_N = safe_normalize(cl.N);
          found = true;
        }
      }
    }
  }
  r_N = best_N;
  r_rough = found ? best_r : 1.0f;
  return found;
}

float3 ssr_rgb_to_ycocg(float3 c)
{
  return float3(0.25f * c.r + 0.5f * c.g + 0.25f * c.b,
                0.5f * c.r - 0.5f * c.b,
                -0.25f * c.r + 0.5f * c.g - 0.25f * c.b);
}

float3 ssr_ycocg_to_rgb(float3 ycc)
{
  return max(float3(ycc.x + ycc.y - ycc.z, ycc.x + ycc.z, ycc.x - ycc.y - ycc.z), float3(0.0f));
}

float3 ssr_eval_current_frame_radiance(const ::gbuffer::Reader &gbuf_reader,
                                       usampler2DArray direct_radiance_txs,
                                       sampler2D ind1_tx,
                                       sampler2D ind2_tx,
                                       sampler2D ind3_tx,
                                       sampler2D emission_tx,
                                       int2 hit_px,
                                       int2 full_sz,
                                       bool use_split_radiance)
{
  int2 px = ssr_clamp_px(hit_px, full_sz);
  float3 em = ssr_sanitize(texelFetch(emission_tx, px, 0).rgb);
  const ::gbuffer::Layers gbuf = gbuf_reader.read_layers(px);
  const uchar cnt = gbuf.header.closure_len();
  const uint3 bins = gbuf.header.bin_index_per_layer();
  float3 lit = float3(0.0f);
  for (int i = 0; i < 3; i++) [[unroll]] {
    if (i < int(cnt)) {
      ClosureUndetermined cl = gbuf.layer[i];
      if (cl.type != CLOSURE_NONE_ID) {
        uint bin_i = bins[i];
        float3 d_rad = rgb9e5_decode(texelFetch(direct_radiance_txs, int3(px, int(bin_i)), 0).r);
        float3 i_rad = float3(0.0f);
        if (use_split_radiance) {
          if (bin_i == 0u) {
            i_rad = texelFetch(ind1_tx, px, 0).rgb;
          }
          else if (bin_i == 1u) {
            i_rad = texelFetch(ind2_tx, px, 0).rgb;
          }
          else if (bin_i == 2u) {
            i_rad = texelFetch(ind3_tx, px, 0).rgb;
          }
        }
        lit += max(cl.color, float3(0.0f)) * ssr_sanitize(d_rad + i_rad);
      }
    }
  }
  return ssr_sanitize(em + lit);
}

float ssr_cone_mip_lod(const ViewMatrices &view,
                       float hit_dist,
                       float hit_vz,
                       float rough,
                       float full_w)
{
  float cone_tan = clamp(rough * rough * 1.25f, 0.0f, 0.5f);
  float cone_ws = hit_dist * cone_tan;
  float proj_x = abs(view.winmat[0][0]) * 0.5f;
  float cone_px = view.is_perspective() ? (cone_ws * proj_x / max(hit_vz, 0.05f)) * full_w :
                                          (cone_ws * proj_x) * full_w;
  return clamp(log2(max(cone_px, 1.0f)), 0.0f, float(SSR_SCENE_COLOR_MIPS - 1));
}

bool ssr_sample_prev_scene_color(const SSRData &ssr,
                                 sampler2D prev_scene_color_tx,
                                 sampler2D prev_lin_depth_tx,
                                 int2 full_sz,
                                 float3 P_hit_ws,
                                 float mip_lod,
                                 float3 &r_col)
{
  float4 pclip = ssr.prev_scene_persmat * float4(P_hit_ws, 1.0f);
  if (pclip.w <= 1e-4f) {
    return false;
  }
  float2 puv = (pclip.xy / pclip.w) * 0.5f + 0.5f;
  if (any(lessThan(puv, float2(0.003f))) || any(greaterThan(puv, float2(0.997f)))) {
    return false;
  }
  float4 pvp = ssr.prev_scene_viewmat * float4(P_hit_ws, 1.0f);
  float hit_prev_vz = max(-pvp.z, 1e-3f);
  int2 ppx = ssr_clamp_px(int2(puv * float2(full_sz)), full_sz);
  float2 prev_zn = texelFetch(prev_lin_depth_tx, ppx, 0).rg;
  if (rt_common::svgf_is_sky_zn(prev_zn)) {
    return false;
  }
  if (abs(prev_zn.x - hit_prev_vz) / max(hit_prev_vz, 0.05f) >= 0.045f) {
    return false;
  }
  r_col = ssr_sanitize(textureLod(prev_scene_color_tx, puv, mip_lod).rgb);
  return true;
}

float3 ssr_clamp_radiance(float3 col, float gi_clamp, float hit_em_luma)
{
  float cap = (hit_em_luma > 1.0f) ? max(gi_clamp * 4.0f, 100.0f) : gi_clamp;
  float mc = max(max(col.r, col.g), col.b);
  if (cap > 0.0f && mc > cap) {
    col *= cap / mc;
  }
  return ssr_sanitize(col);
}

/* Clip a 2D screen UV segment P0.xy -> P1.xy to [0, 1]^2 and return max valid s in [0, 1]. */
float ssr_clip_uv_end(float2 p0, float2 d)
{
  float s_max = 1.0f;
  if (d.x > 1e-6f) {
    s_max = min(s_max, (1.0f - p0.x) / d.x);
  }
  else if (d.x < -1e-6f) {
    s_max = min(s_max, (0.0f - p0.x) / d.x);
  }
  if (d.y > 1e-6f) {
    s_max = min(s_max, (1.0f - p0.y) / d.y);
  }
  else if (d.y < -1e-6f) {
    s_max = min(s_max, (0.0f - p0.y) / d.y);
  }
  return max(s_max, 0.0f);
}

/* Exact Stackless 2D DDA over dedicated Min-Z Hierarchical-Z pyramid. */
bool ssr_trace_hiz_dda(const ViewMatrices &view,
                       sampler2DDepth depth_tx,
                       sampler2D prepass_normal_tx,
                       sampler2D min_hiz_tx,
                       int2 full_sz,
                       int2 hiz_mip0_sz,
                       float3 P_ws,
                       float3 N_geom,
                       float3 vP_orig,
                       float3 R_ws,
                       float3 vR,
                       float max_dist,
                       float thickness,
                       float normal_bias,
                       float edge_fade,
                       int max_steps,
                       float2 sub_jit,
                       bool &r_sky_hit,
                       float2 &r_hit_uv,
                       int2 &r_hit_px,
                       float3 &r_P_hit_ws,
                       float3 &r_N_hit_ws,
                       float &r_hit_dist,
                       float &r_hit_conf)
{
  r_sky_hit = false;
  r_hit_uv = float2(0.0f);
  r_hit_px = int2(0);
  r_P_hit_ws = P_ws + R_ws * max_dist;
  r_N_hit_ws = -R_ws;
  r_hit_dist = max_dist;
  r_hit_conf = 0.0f;

  float t_max = max_dist;
  if (view.is_perspective()) {
    float near_z = -(abs(view.near()) + 1e-3f);
    if (vR.z > 1e-6f && (vP_orig.z + vR.z * t_max) > near_z) {
      t_max = max((near_z - vP_orig.z) / vR.z, 0.0f);
    }
  }
  if (t_max <= 1e-3f) {
    return false;
  }

  float3 P0 = view.point_view_to_screen(vP_orig);
  float3 P1 = view.point_view_to_screen(vP_orig + vR * t_max);
  float3 D_ss = P1 - P0;

  float s_clip = ssr_clip_uv_end(P0.xy, D_ss.xy);
  if (s_clip <= 1e-5f) {
    return false;
  }
  D_ss *= s_clip;

  float2 full_f = float2(full_sz);
  float2 p0_px = P0.xy * full_f + sub_jit;
  float2 D_px = D_ss.xy * full_f;
  float D_z = D_ss.z;
  float len_px = length(D_px);

  if (len_px < 1.25f) {
    if (D_z > 0.0f && all(greaterThanEqual(P0.xy, float2(0.0f))) &&
        all(lessThanEqual(P0.xy, float2(1.0f))))
    {
      int2 sp = ssr_clamp_px(int2(P0.xy * full_f), full_sz);
      if (ssr_is_sky(ssr_load_d_std(depth_tx, sp, full_sz))) {
        r_sky_hit = true;
        r_hit_uv = P0.xy;
        r_hit_px = sp;
        r_hit_dist = max_dist;
        r_hit_conf = ssr_screen_edge_fade(P0.xy, edge_fade);
      }
    }
    return false;
  }

  float inv_dx = (abs(D_px.x) > 1e-6f) ? (1.0f / D_px.x) : 0.0f;
  float inv_dy = (abs(D_px.y) > 1e-6f) ? (1.0f / D_px.y) : 0.0f;
  float eps_s = max(1e-4f, 0.05f / max(len_px, 1.0f));
  /* Start strictly past the origin pixel (extra margin on grazing rays prevents self-hit). */
  float start_px = mix(2.2f, 1.35f, clamp(dot(R_ws, N_geom) * 2.5f, 0.0f, 1.0f));
  float s = min(start_px / max(len_px, 1.0f), 1.0f);
  int level = 0;
  bool hit = false;

  for (int iter = 0; iter < max_steps; iter++) {
    if (s >= 1.0f) {
      break;
    }
    float2 pos_px = p0_px + D_px * s;
    if (pos_px.x < 0.0f || pos_px.y < 0.0f || pos_px.x >= full_f.x || pos_px.y >= full_f.y) {
      break;
    }

    float cell_sz = float(1 << level);
    int2 max_cell = (level == 0) ? (full_sz - int2(1)) :
                                   (max(hiz_mip0_sz >> (level - 1), int2(1)) - int2(1));
    int2 cell = clamp(int2(floor(pos_px / cell_sz)), int2(0), max_cell);

    float tx = (abs(D_px.x) > 1e-6f) ?
                   (((D_px.x >= 0.0f) ? float(cell.x + 1) * cell_sz : float(cell.x) * cell_sz) -
                    p0_px.x) *
                       inv_dx :
                   1e30f;
    float ty = (abs(D_px.y) > 1e-6f) ?
                   (((D_px.y >= 0.0f) ? float(cell.y + 1) * cell_sz : float(cell.y) * cell_sz) -
                    p0_px.y) *
                       inv_dy :
                   1e30f;
    float s_exit = clamp(min(tx, ty), s, 1.0f);

    float z_enter = P0.z + D_z * s;
    float z_exit = P0.z + D_z * s_exit;
    float ray_max_d = max(z_enter, z_exit);

    float cell_min_d = (level == 0) ? reverse_z::read(texelFetch(depth_tx, cell, 0).r) :
                                      texelFetch(min_hiz_tx, cell, level - 1).r;

    if (ray_max_d < cell_min_d) {
      /* Entire ray segment lies strictly in front of closest surface inside this cell. */
      s = s_exit + eps_s;
      level = min(level + 1, SSR_MIN_HIZ_MIPS);
    }
    else if (level > 0) {
      /* Potential intersection inside coarser cell: refine without advancing. */
      level--;
    }
    else {
      /* Exact full-res texel test against finite-thickness slab. */
      if (cell_min_d < 0.999999f) {
        int2 hit_px = cell;
        float2 texel_uv = (float2(hit_px) + 0.5f) / full_f;
        float3 hit_Ng = ssr_load_geom_normal(prepass_normal_tx, hit_px, full_sz);
        float hit_vz_n = abs((view.viewmat * float4(hit_Ng, 0.0f)).z);
        float ray_vz_enter = rt_common::fast_linear_z(view, clamp(z_enter, 0.0f, 0.999999f));
        float ray_vz_exit = rt_common::fast_linear_z(view, clamp(z_exit, 0.0f, 0.999999f));
        float surf_vz = rt_common::fast_linear_z(view, cell_min_d);
        float z_min_ray = min(ray_vz_enter, ray_vz_exit);
        float z_max_ray = max(ray_vz_enter, ray_vz_exit);
        float step_dz = abs(ray_vz_exit - ray_vz_enter);
        float limb_fade = smoothstep(0.18f, 0.58f, hit_vz_n);
        float eff_thick = max(thickness * limb_fade,
                              surf_vz * 0.012f * limb_fade + step_dz * 1.25f + 0.02f);
        bool front_entry = (ray_vz_enter <= surf_vz + max(step_dz * 1.5f + 0.03f, eff_thick * 0.5f));
        if (front_entry && z_max_ray >= surf_vz && z_min_ray <= surf_vz + eff_thick) {
          float bf = smoothstep(-0.15f, 0.08f, dot(hit_Ng, -R_ws));
          if (bf > 1e-3f) {
            float3 P_hit = view.point_screen_to_world(float3(texel_uv, cell_min_d));
            float dist_ws = length(P_hit - P_ws);
            /* Reject coplanar self-intersections on the origin flat surface (prevents multi-bounce
             * feedback streaks and horizontal grazing bands on mirror/rough floors). */
            float coplanar_dist = abs(dot(P_hit - P_ws, N_geom));
            bool is_self_plane = (dot(hit_Ng, N_geom) > 0.90f) &&
                                 (coplanar_dist <
                                  max(normal_bias * 8.0f, dist_ws * 0.025f + 0.045f));
            if (!is_self_plane && dist_ws > max(normal_bias * 3.0f, 0.01f)) {
              float edge_c = ssr_screen_edge_fade(texel_uv, edge_fade);
              r_hit_uv = texel_uv;
              r_hit_px = hit_px;
              r_P_hit_ws = P_hit;
              r_N_hit_ws = hit_Ng;
              r_hit_dist = dist_ws;
              r_hit_conf = edge_c * bf;
              hit = true;
              break;
            }
          }
        }
      }
      /* Ray passed behind a thin foreground occluder, backface, or coplanar floor: keep marching. */
      s = s_exit + eps_s;
    }
  }

  /* Analytical Skybox & Volumetric Cloud reflection check on miss (test clipped ray endpoint). */
  if (!hit && D_z > 0.0f) {
    float2 end_uv = clamp((p0_px + D_px) / full_f, float2(0.0f), float2(1.0f));
    int2 end_px = ssr_clamp_px(int2(end_uv * full_f), full_sz);
    if (ssr_is_sky(ssr_load_d_std(depth_tx, end_px, full_sz))) {
      r_sky_hit = true;
      r_hit_uv = end_uv;
      r_hit_px = end_px;
      r_hit_dist = max_dist;
      r_hit_conf = ssr_screen_edge_fade(end_uv, edge_fade);
    }
  }

  return hit;
}

/* 4-tap screen-depth visibility check along [P_start -> P_end] for spatial ReSTIR validation. */
bool ssr_screen_segment_visible(const ViewMatrices &view,
                                sampler2DDepth depth_tx,
                                int2 full_sz,
                                float3 P_start_ws,
                                float3 P_end_ws,
                                float thickness)
{
  float3 p0 = view.point_world_to_screen(P_start_ws);
  float3 p1 = view.point_world_to_screen(P_end_ws);
  if (any(lessThan(p1.xy, float2(0.0f))) || any(greaterThan(p1.xy, float2(1.0f)))) {
    return true;
  }
  float2 full_f = float2(full_sz);
  for (int i = 1; i <= 4; i++) {
    float t = float(i) * 0.2f;
    float3 pt = mix(p0, p1, t);
    int2 px = ssr_clamp_px(int2(pt.xy * full_f), full_sz);
    float d_scene = ssr_load_d_std(depth_tx, px, full_sz);
    if (ssr_is_sky(d_scene)) {
      continue;
    }
    float z_ray = rt_common::fast_linear_z(view, clamp(pt.z, 0.0f, 0.999999f));
    float z_scene = rt_common::fast_linear_z(view, d_scene);
    float tol = max(thickness * 0.5f, z_ray * 0.04f);
    if (z_scene + tol < z_ray) {
      return false;
    }
  }
  return true;
}

/* -------------------------------------------------------------------- */
/* Pass 1: Dedicated Min-Z Hierarchical-Z Pyramid                       */
/* -------------------------------------------------------------------- */

[[compute, local_size(8, 8)]]
void ssr_min_hiz_comp([[resource_table]] const MinHizResources &srt,
                      [[global_invocation_id]] const uint3 global_id)
{
  const int2 dst_sz = imageSize(srt.dst_hiz_img).xy;
  const int2 dc = int2(global_id.xy);
  if (dc.x >= dst_sz.x || dc.y >= dst_sz.y) {
    return;
  }

  float min_d = 1.0f;
  if (srt.mip_info.x == 0) {
    const int2 src_sz = srt.mip_info.yz;
    const int2 base_px = dc * 2;
    for (int dy = 0; dy < 2; dy++) {
      for (int dx = 0; dx < 2; dx++) {
        int2 p = base_px + int2(dx, dy);
        if (p.x < src_sz.x && p.y < src_sz.y) {
          float d = reverse_z::read(texelFetch(srt.depth_tx, p, 0).r);
          min_d = min(min_d, d);
        }
      }
    }
  }
  else {
    const int2 src_sz = textureSize(srt.src_hiz_tx, 0).xy;
    const int2 base_px = dc * 2;
    float d00 = texelFetch(srt.src_hiz_tx, ssr_clamp_px(base_px + int2(0, 0), src_sz), 0).r;
    float d10 = texelFetch(srt.src_hiz_tx, ssr_clamp_px(base_px + int2(1, 0), src_sz), 0).r;
    float d01 = texelFetch(srt.src_hiz_tx, ssr_clamp_px(base_px + int2(0, 1), src_sz), 0).r;
    float d11 = texelFetch(srt.src_hiz_tx, ssr_clamp_px(base_px + int2(1, 1), src_sz), 0).r;
    min_d = min(min(d00, d10), min(d01, d11));
  }
  imageStoreFast(srt.dst_hiz_img, dc, float4(min_d, 0.0f, 0.0f, 0.0f));
}

/* -------------------------------------------------------------------- */
/* Pass 2: Karis-Prefiltered HDR Scene Color Mip Pyramid                */
/* -------------------------------------------------------------------- */

[[compute, local_size(8, 8)]]
void ssr_scene_mip_comp([[resource_table]] const SceneMipResources &srt,
                        [[global_invocation_id]] const uint3 global_id)
{
  const int2 dst_sz = imageSize(srt.dst_color_img).xy;
  const int2 dc = int2(global_id.xy);
  if (dc.x >= dst_sz.x || dc.y >= dst_sz.y) {
    return;
  }

  const int2 src_sz = textureSize(srt.src_color_tx, 0).xy;
  if (srt.mip_info.x == 0) {
    float3 c = ssr_sanitize(texelFetch(srt.src_color_tx, ssr_clamp_px(dc, src_sz), 0).rgb);
    float mc = max(max(c.r, c.g), c.b);
    if (mc > 10000.0f) {
      c *= 10000.0f / mc;
    }
    imageStoreFast(srt.dst_color_img, dc, float4(c, 1.0f));
    return;
  }

  const int2 base_px = dc * 2;
  float3 sum_c = float3(0.0f);
  float sum_w = 0.0f;
  for (int dy = 0; dy < 2; dy++) {
    for (int dx = 0; dx < 2; dx++) {
      float3 c = ssr_sanitize(
          texelFetch(srt.src_color_tx, ssr_clamp_px(base_px + int2(dx, dy), src_sz), 0).rgb);
      float w = 1.0f / (1.0f + ssr_luma(c) * 0.08f);
      sum_c += c * w;
      sum_w += w;
    }
  }
  float3 out_c = sum_c / max(sum_w, 1e-5f);
  imageStoreFast(srt.dst_color_img, dc, float4(ssr_sanitize(out_c), 1.0f));
}

/* -------------------------------------------------------------------- */
/* Pass 3: Stochastic Dual Min-Z Hi-Z Trace + Hybrid Shading + ReSTIR-T */
/* -------------------------------------------------------------------- */

[[compute, local_size(8, 8)]]
void ssr_trace_comp([[resource_table]] const TraceResources &srt,
                    [[resource_table]] const UtilityTexture &util_tx,
                    [[resource_table]] const LightRenderData &lights,
                    [[resource_table]] const LightprobeSphereRenderData &spheres,
                    [[resource_table]] const LightprobeVolumeRenderData &volumes,
                    [[resource_table]] const ::gbuffer::Reader &gbuf_reader,
                    [[resource_table]] const draw::View &views,
                    [[global_invocation_id]] const uint3 global_id)
{
  const int2 trace_sz = srt.ssr.screen.xy;
  const int2 full_sz = srt.ssr.screen.zw;
  const int2 tc = int2(global_id.xy);
  if (tc.x >= trace_sz.x || tc.y >= trace_sz.y) {
    return;
  }

  const int mode = srt.ssr.config.x;
  const int flags = srt.ssr.config.w;
  const int res_scale = max(srt.ssr.extra.x, 1);
  const int frame_idx = srt.ssr.extra.y;
  const int2 sub_off = (res_scale > 1) ? int2(frame_idx & 1, (frame_idx >> 1) & 1) : int2(0);
  const int2 pc = ssr_clamp_px(tc * res_scale + sub_off, full_sz);
  const bool store_res = (mode != SSR_MODE_PERFORMANCE) && ((flags & SSR_FLAG_RAW_DEBUG) == 0);

  const float d_std = ssr_load_d_std(srt.depth_tx, pc, full_sz);
  if (ssr_is_sky(d_std)) {
    imageStoreFast(srt.raw_ssr_img, tc, float4(0.0f, 0.0f, 0.0f, -1.0f));
    imageStoreFast(srt.raw_weight_img, tc, float4(0.0f));
    if (store_res) {
      imageStoreFast(srt.tmp_res_pos_img, tc, float4(0.0f));
      imageStoreFast(srt.tmp_res_rad_img, tc, float4(0.0f));
      imageStoreFast(srt.tmp_res_meta_img, tc, float4(0.0f));
    }
    return;
  }

  float3 N_shade;
  float rough;
  if (!ssr_fetch_reflection_closure(gbuf_reader, pc, N_shade, rough)) {
    imageStoreFast(srt.raw_ssr_img, tc, float4(0.0f, 0.0f, 0.0f, -1.0f));
    imageStoreFast(srt.raw_weight_img, tc, float4(0.0f));
    if (store_res) {
      imageStoreFast(srt.tmp_res_pos_img, tc, float4(0.0f));
      imageStoreFast(srt.tmp_res_rad_img, tc, float4(0.0f));
      imageStoreFast(srt.tmp_res_meta_img, tc, float4(0.0f));
    }
    return;
  }

  const float max_rough = max(srt.ssr.params0.y, 0.01f);
  if (rough >= max_rough) {
    imageStoreFast(srt.raw_ssr_img, tc, float4(0.0f, 0.0f, 0.0f, -1.0f));
    imageStoreFast(srt.raw_weight_img, tc, float4(0.0f));
    if (store_res) {
      imageStoreFast(srt.tmp_res_pos_img, tc, float4(0.0f));
      imageStoreFast(srt.tmp_res_rad_img, tc, float4(0.0f));
      imageStoreFast(srt.tmp_res_meta_img, tc, float4(0.0f));
    }
    return;
  }

  /* C2 Quintic fade toward probes near max_roughness. */
  const float rough_t = clamp((max_rough - rough) / max(max_rough * 0.25f, 1e-3f), 0.0f, 1.0f);
  const float rough_w = rough_t * rough_t * rough_t * (rough_t * (rough_t * 6.0f - 15.0f) + 10.0f);

  const ViewMatrices view = views.get(0);
  const float2 full_f = float2(full_sz);
  const float2 uv = (float2(pc) + 0.5f) / full_f;
  const float3 P = view.point_screen_to_world(float3(uv, d_std));
  const float3 V = view.is_perspective() ? safe_normalize(view.position() - P) : view.forward();
  const float lin_z = rt_common::fast_linear_z(view, d_std);

  float3 N_geom = ssr_load_geom_normal(srt.prepass_normal_tx, pc, full_sz);
  if (dot(N_geom, V) < 0.0f) {
    N_geom = -N_geom;
  }
  if (dot(N_shade, N_geom) < 0.0f) {
    N_shade = N_geom;
  }

  const float max_dist = max(srt.ssr.params0.z, 0.5f);
  const float thickness = max(srt.ssr.params0.w, 0.01f);
  const float normal_bias = max(srt.ssr.params1.y, 1e-4f);
  const float edge_fade = clamp(srt.ssr.params1.z, 0.01f, 0.45f);
  const float gi_clamp = max(srt.ssr.params1.w, 0.5f);
  const float amb_dimmer = max(srt.ssr.params2.x, 0.0f);
  const float spec_probe_bend = clamp(srt.ssr.params2.z, 0.0f, 1.0f);
  float3 N_bent_ws = N_shade;
  if (spec_probe_bend > 1e-4f && rough > 0.04f) {
    N_bent_ws = rt_common::oct_to_dir(texelFetch(srt.bent_normal_tx, pc, 0).rg);
    if (dot(N_bent_ws, N_geom) < 0.0f) {
      N_bent_ws = safe_normalize(N_bent_ws - N_geom * dot(N_bent_ws, N_geom));
    }
  }
  const int sample_count = (mode == SSR_MODE_PERFORMANCE) ? 1 : clamp(srt.ssr.config.y, 1, 8);
  const int max_steps = clamp(srt.ssr.config.z, 16, 128);
  const int2 hiz_mip0_sz = srt.ssr.hiz_info.xy;

  const bool valid_scene_col = (flags & SSR_FLAG_VALID_SCENE_COLOR) != 0;
  const bool use_multi_bounce = valid_scene_col && ((flags & SSR_FLAG_MULTI_BOUNCE) != 0);
  const bool reflect_sky = (flags & SSR_FLAG_REFLECT_SKY) != 0;
  const bool use_split_rad = (flags & SSR_FLAG_USE_SPLIT_RADIANCE) != 0;
  const float cam_dist = length(view.position() - P);
  const float eff_bias = max(normal_bias, cam_dist * 1.2e-3f);
  const float3 P_orig = P + N_geom * eff_bias;
  const float3 vP_orig = (view.viewmat * float4(P_orig, 1.0f)).xyz;
  const float direct_fade = 1.0f - smoothstep(0.15f, 0.35f, rough);

  const float4 bn = util_tx.fetch(float2(tc), UTIL_BLUE_NOISE_LAYER);
  const float2 r2_seq = fract(bn.xy +
                              float(frame_idx % 256) * float2(0.7548776662f, 0.5698402910f));
  const float bn_jit = fract(bn.z + float(frame_idx % 64) * 0.61803398875f);
  const float2 sub_jit = (float2(bn_jit, fract(bn_jit * 1.61803398875f)) - 0.5f) *
                         (0.45f * smoothstep(0.02f, 0.10f, rough));

  float3 T, B;
  ssr_build_onb(N_shade, T, B);
  const float3 V_local = float3(dot(V, T), dot(V, B), max(dot(V, N_shade), 1e-4f));

  SphericalHarmonicL1<float4> vol_sh = volumes.sample_probe_no_dithered(P_orig, V, N_geom);
  if (gi_clamp > 0.0f) {
    vol_sh = spherical_harmonics::clamp_energy(vol_sh, gi_clamp);
  }

  const bool do_restir_px = (mode == SSR_MODE_RESTIR) && ((flags & SSR_FLAG_RAW_DEBUG) == 0) &&
                            (rough >= 0.045f);
  const bool do_frostbite_px = (mode == SSR_MODE_FROSTBITE) && ((flags & SSR_FLAG_RAW_DEBUG) == 0);

  float3 rad_sum = float3(0.0f);
  float dist_sum = 0.0f;
  float conf_sum = 0.0f;

  float3 sel_pos = P + N_shade * max(max_dist, 500.0f);
  float3 sel_n = -N_shade;
  float3 sel_rad = float3(0.0f);
  float3 sel_dir = N_shade;
  float sel_hit_t = -max_dist;
  float sel_pdf = 1.0f;
  float ris_w_sum = 0.0f;

  for (int s = 0; s < sample_count; s++) {
    float2 u = (s == 0) ? r2_seq :
                          fract(r2_seq + float(s) * float2(0.7548776662f, 0.5698402910f) +
                                ssr_hash2_pcg(tc, frame_idx * 131 + s * 37 + 5) * 0.15f);
    float3 H_local = (rough < 0.025f) ? float3(0.0f, 0.0f, 1.0f) :
                                        ssr_sample_ggx_vndf(u, V_local, rough);
    float3 H = safe_normalize(T * H_local.x + B * H_local.y + N_shade * H_local.z);
    float3 R = reflect(-V, H);
    if (dot(R, N_geom) <= 0.01f && rough >= 0.025f) {
      float2 u2 = ssr_hash2_pcg(tc, frame_idx * 197 + s * 53 + 29);
      float3 H2_local = ssr_sample_ggx_vndf(u2, V_local, rough);
      float3 H2 = safe_normalize(T * H2_local.x + B * H2_local.y + N_shade * H2_local.z);
      R = reflect(-V, H2);
    }
    float r_ng = dot(R, N_geom);
    if (r_ng <= 0.01f) {
      R = safe_normalize(R - 2.0f * r_ng * N_geom + N_geom * 0.05f);
    }
    const float3 vR = safe_normalize((view.viewmat * float4(R, 0.0f)).xyz);
    const float pdf_s = (rough < 0.025f) ? 1.0f : max(ssr_ggx_vndf_pdf(N_shade, V, R, rough), 1e-4f);

    bool sky_hit = false;
    float2 hit_uv = float2(0.0f);
    int2 hit_px = int2(0);
    float3 P_hit = P + R * max_dist;
    float3 N_hit = -R;
    float hit_dist = max_dist;
    float hit_conf = 0.0f;
    const bool hit_geom = ssr_trace_hiz_dda(view,
                                            srt.depth_tx,
                                            srt.prepass_normal_tx,
                                            srt.min_hiz_tx,
                                            full_sz,
                                            hiz_mip0_sz,
                                            P,
                                            N_geom,
                                            vP_orig,
                                            R,
                                            vR,
                                            max_dist,
                                            thickness,
                                            normal_bias,
                                            edge_fade,
                                            max_steps,
                                            sub_jit,
                                            sky_hit,
                                            hit_uv,
                                            hit_px,
                                            P_hit,
                                            N_hit,
                                            hit_dist,
                                            hit_conf);

    const float env_bend = spec_probe_bend * (rough * rough);
    float3 R_env = (env_bend > 1e-4f) ? safe_normalize(mix(R, N_bent_ws, env_bend)) : R;
    if (dot(R_env, N_geom) <= 0.01f) {
      R_env = R;
    }
    float3 probe_rad = rt_common::rt_sample_probe_env(spheres, vol_sh, P_orig, R_env, rough) *
                       amb_dimmer;
    float3 sample_rad = probe_rad;
    float sample_conf = 0.0f;

    if (hit_geom) {
      float hit_vz = max(-(view.viewmat * float4(P_hit, 1.0f)).z, 0.05f);
      float cone_lod = ssr_cone_mip_lod(view, hit_dist, hit_vz, rough, full_f.x);
      float3 hit_col = float3(0.0f);
      bool used_prev = false;
      if (use_multi_bounce) {
        used_prev = ssr_sample_prev_scene_color(
            srt.ssr, srt.prev_scene_color_tx, srt.prev_lin_depth_tx, full_sz, P_hit, cone_lod, hit_col);
      }
      if (!used_prev) {
        hit_col = ssr_eval_current_frame_radiance(gbuf_reader,
                                                  srt.direct_radiance_txs,
                                                  srt.indirect_radiance_1_tx,
                                                  srt.indirect_radiance_2_tx,
                                                  srt.indirect_radiance_3_tx,
                                                  srt.emission_tx,
                                                  hit_px,
                                                  full_sz,
                                                  use_split_rad);
        if (cone_lod > 1.0f) {
          /* Lightweight 4-tap contact-aware pre-blur when falling back to current-frame unmipped
           * radiance on rough hits (Frame 0 or newly disoccluded surfaces). */
          int rad_i = clamp(int(round(cone_lod * 0.75f)), 1, 2);
          float3 c_acc = hit_col;
          float c_w = 1.0f;
          const int2 off4[4] = {int2(rad_i, 0), int2(-rad_i, 0), int2(0, rad_i), int2(0, -rad_i)};
          for (int k = 0; k < 4; k++) {
            int2 np = ssr_clamp_px(hit_px + off4[k], full_sz);
            float nd = ssr_load_d_std(srt.depth_tx, np, full_sz);
            if (!ssr_is_sky(nd)) {
              float nz = rt_common::fast_linear_z(view, nd);
              if (abs(nz - hit_vz) / max(hit_vz, 0.05f) < 0.08f) {
                c_acc += ssr_eval_current_frame_radiance(gbuf_reader,
                                                         srt.direct_radiance_txs,
                                                         srt.indirect_radiance_1_tx,
                                                         srt.indirect_radiance_2_tx,
                                                         srt.indirect_radiance_3_tx,
                                                         srt.emission_tx,
                                                         np,
                                                         full_sz,
                                                         use_split_rad);
                c_w += 1.0f;
              }
            }
          }
          hit_col = c_acc / c_w;
        }
      }
      float3 em_hit = ssr_sanitize(texelFetch(srt.emission_tx, ssr_clamp_px(hit_px, full_sz), 0).rgb);
      float em_luma = max(max(em_hit.r, em_hit.g), em_hit.b);
      hit_col = ssr_clamp_radiance(hit_col, gi_clamp, em_luma);
      sample_rad = mix(probe_rad, hit_col, hit_conf);
      sample_conf = hit_conf;
    }
    else if (reflect_sky) {
      SphereProbeData world_probe = spheres.lightprobe_sphere_buf[0];
      float3 world_sky = (world_probe.atlas_coord.layer != -1.0f) ?
                             ssr_sanitize(
                                 spheres
                                     .sample_probe(safe_normalize(R_env),
                                                   lightprobe::sphere::roughness_to_lod(
                                                       clamp(rough, 0.0f, 0.7f)),
                                                   world_probe.atlas_coord)
                                     .rgb) :
                             probe_rad;
      world_sky = ssr_clamp_radiance(world_sky, max(gi_clamp * 4.0f, 100.0f), 2.0f);
      if (sky_hit && valid_scene_col) {
        float sky_lod = clamp(rough * 5.0f, 0.0f, float(SSR_SCENE_COLOR_MIPS - 1));
        float3 scr_sky = ssr_sanitize(textureLod(srt.prev_scene_color_tx, hit_uv, sky_lod).rgb);
        scr_sky = ssr_clamp_radiance(scr_sky, max(gi_clamp * 4.0f, 100.0f), 2.0f);
        sample_rad = mix(world_sky, scr_sky, hit_conf);
        sample_conf = hit_conf;
      }
      else {
        sample_rad = world_sky;
      }
    }

    if (direct_fade > 1e-4f) {
      float light_t = 0.0f;
      float3 light_rad = float3(0.0f);
      if (rt_common::rt_intersect_lights(
              lights, P_orig, R, hit_geom, hit_dist, light_t, light_rad))
      {
        sample_rad = mix(sample_rad, ssr_sanitize(light_rad), direct_fade);
        if (direct_fade > 0.5f) {
          hit_dist = min(light_t, max_dist);
          sample_conf = max(sample_conf, direct_fade);
        }
      }
    }

    sample_rad = ssr_sanitize(sample_rad);
    rad_sum += sample_rad;
    dist_sum += hit_dist;
    conf_sum += sample_conf;

    if (do_restir_px) {
      float w_s = ssr_luma(sample_rad);
      ris_w_sum += w_s;
      float u_pick = ssr_hash2_pcg(tc, frame_idx * 113 + s * 43 + 9).x;
      if (s == 0 || (w_s > 0.0f && u_pick * ris_w_sum <= w_s)) {
        sel_pos = P_hit;
        sel_n = N_hit;
        sel_rad = sample_rad;
        sel_dir = R;
        sel_hit_t = hit_geom ? hit_dist : -max_dist;
        sel_pdf = pdf_s;
      }
    }
    else if (do_frostbite_px && s == 0) {
      sel_pos = P_hit;
      sel_n = N_hit;
      sel_rad = sample_rad;
      sel_dir = R;
      sel_hit_t = hit_geom ? hit_dist : -max_dist;
      sel_pdf = pdf_s;
    }
  }

  float3 out_rad = ssr_sanitize(rad_sum / float(sample_count));
  float avg_hit_t = dist_sum / float(sample_count);
  float avg_conf = clamp(conf_sum / float(sample_count), 0.0f, 1.0f);

  imageStoreFast(srt.raw_ssr_img, tc, float4(out_rad, avg_hit_t));
  imageStoreFast(srt.raw_weight_img, tc, float4(rough_w, rough, avg_conf, sel_pdf));

  if (store_res) {
    if (do_restir_px) {
      float sel_phat = ssr_target_pdf(sel_rad, N_shade, V, sel_dir, rough);
      float sel_W = (sel_phat > 1e-7f) ? ((ris_w_sum / float(sample_count)) / sel_phat) : 0.0f;
      float sel_M = 1.0f;

      if ((flags & SSR_FLAG_RESTIR_VALID_HIST) != 0) {
        int2 prev_tc = tc;
        bool valid_prev = false;
        if ((flags & SSR_FLAG_STATIC_CAMERA) != 0) {
          valid_prev = true;
        }
        else {
          float4 pclip = srt.ssr.history_persmat * float4(P, 1.0f);
          if (pclip.w > 1e-5f) {
            float2 puv = (pclip.xy / pclip.w) * 0.5f + 0.5f;
            if (all(greaterThanEqual(puv, float2(0.0f))) && all(lessThan(puv, float2(1.0f)))) {
              prev_tc = ssr_clamp_px(int2(puv * float2(trace_sz)), trace_sz);
              valid_prev = true;
            }
          }
        }
        if (valid_prev) {
          float4 pm = texelFetch(srt.prev_res_meta_tx, prev_tc, 0);
          float prev_W = pm.x;
          float prev_M = min(pm.y, 16.0f);
          float prev_z = pm.z;
          float3 prev_N = rt_common::oct_to_dir(
              rt_common::unpack_oct_snorm16(floatBitsToUint(pm.w)));
          if (prev_M > 0.5f && abs(prev_z - lin_z) / max(lin_z, 0.05f) < 0.04f &&
              dot(N_geom, prev_N) > 0.90f)
          {
            float4 pp = texelFetch(srt.prev_res_pos_tx, prev_tc, 0);
            float4 pr = texelFetch(srt.prev_res_rad_tx, prev_tc, 0);
            float3 p_dir = safe_normalize(pp.xyz - P);
            float p_phat = (dot(N_geom, p_dir) > 0.02f) ?
                               ssr_target_pdf(pr.rgb, N_shade, V, p_dir, rough) :
                               0.0f;
            float m_cur = sel_M / (sel_M + prev_M);
            float m_prev = prev_M / (sel_M + prev_M);
            float w_cur = m_cur * sel_phat * sel_W;
            float w_prev = (p_phat > 1e-7f && prev_W > 0.0f) ? (m_prev * p_phat * prev_W) : 0.0f;
            float w_tot = w_cur + w_prev;
            float u_t = ssr_hash2_pcg(tc, frame_idx * 239 + 23).x;
            if (w_prev > 0.0f && u_t * w_tot <= w_prev) {
              sel_pos = pp.xyz;
              sel_n = rt_common::oct_to_dir(
                  rt_common::unpack_oct_snorm16(floatBitsToUint(pp.w)));
              sel_rad = ssr_sanitize(pr.rgb);
              sel_dir = p_dir;
              sel_hit_t = pr.a;
              sel_phat = p_phat;
            }
            sel_W = (sel_phat > 1e-7f) ? (w_tot / sel_phat) : 0.0f;
            sel_M = min(sel_M + prev_M, 16.0f);
          }
        }
      }

      imageStoreFast(
          srt.tmp_res_pos_img,
          tc,
          float4(sel_pos, uintBitsToFloat(rt_common::pack_oct_snorm16_gpu(sel_n))));
      imageStoreFast(srt.tmp_res_rad_img, tc, float4(sel_rad, sel_hit_t));
      imageStoreFast(
          srt.tmp_res_meta_img,
          tc,
          float4(sel_W, sel_M, lin_z, uintBitsToFloat(rt_common::pack_oct_snorm16_gpu(N_geom))));
    }
    else if (do_frostbite_px) {
      imageStoreFast(
          srt.tmp_res_pos_img,
          tc,
          float4(sel_pos, uintBitsToFloat(rt_common::pack_oct_snorm16_gpu(sel_n))));
      imageStoreFast(srt.tmp_res_rad_img, tc, float4(out_rad, sel_hit_t));
      imageStoreFast(
          srt.tmp_res_meta_img,
          tc,
          float4(sel_pdf, 1.0f, lin_z, uintBitsToFloat(rt_common::pack_oct_snorm16_gpu(N_geom))));
    }
    else {
      imageStoreFast(srt.tmp_res_pos_img, tc, float4(0.0f));
      imageStoreFast(srt.tmp_res_rad_img, tc, float4(0.0f));
      imageStoreFast(srt.tmp_res_meta_img, tc, float4(0.0f));
    }
  }
}

/* -------------------------------------------------------------------- */
/* Pass 4: Specular ReSTIR Spatial Reuse / Frostbite 9-Tap BRDF Reuse   */
/* -------------------------------------------------------------------- */

[[compute, local_size(8, 8)]]
void ssr_resolve_comp([[resource_table]] const ResolveResources &srt,
                      [[resource_table]] const ::gbuffer::Reader &gbuf_reader,
                      [[resource_table]] const draw::View &views,
                      [[global_invocation_id]] const uint3 global_id)
{
  const int2 trace_sz = srt.ssr.screen.xy;
  const int2 full_sz = srt.ssr.screen.zw;
  const int2 tc = int2(global_id.xy);
  if (tc.x >= trace_sz.x || tc.y >= trace_sz.y) {
    return;
  }

  const float4 raw_ssr = texelFetch(srt.raw_ssr_tx, tc, 0);
  const float4 wr = texelFetch(srt.raw_weight_tx, tc, 0);
  const float rough = wr.g;
  const int mode = srt.ssr.config.x;

  const bool passthrough = (wr.r <= 1e-4f) || (raw_ssr.w < 0.0f) ||
                           (mode == SSR_MODE_RESTIR && rough < 0.045f) ||
                           (mode == SSR_MODE_FROSTBITE && rough < 0.03f);
  if (passthrough) {
    imageStoreFast(srt.post_reuse_ssr_img, tc, raw_ssr);
    if (mode == SSR_MODE_RESTIR) {
      imageStoreFast(srt.out_res_pos_img, tc, float4(0.0f));
      imageStoreFast(srt.out_res_rad_img, tc, float4(0.0f));
      imageStoreFast(srt.out_res_meta_img, tc, float4(0.0f));
    }
    return;
  }

  const int res_scale = max(srt.ssr.extra.x, 1);
  const int frame_idx = srt.ssr.extra.y;
  const int flags = srt.ssr.config.w;
  const int2 sub_off = (res_scale > 1) ? int2(frame_idx & 1, (frame_idx >> 1) & 1) : int2(0);
  const int2 pc = ssr_clamp_px(tc * res_scale + sub_off, full_sz);

  const float d_std = ssr_load_d_std(srt.depth_tx, pc, full_sz);
  float3 N_shade;
  float r_chk;
  if (ssr_is_sky(d_std) || !ssr_fetch_reflection_closure(gbuf_reader, pc, N_shade, r_chk)) {
    imageStoreFast(srt.post_reuse_ssr_img, tc, raw_ssr);
    if (mode == SSR_MODE_RESTIR) {
      imageStoreFast(srt.out_res_pos_img, tc, float4(0.0f));
      imageStoreFast(srt.out_res_rad_img, tc, float4(0.0f));
      imageStoreFast(srt.out_res_meta_img, tc, float4(0.0f));
    }
    return;
  }

  const ViewMatrices view = views.get(0);
  const float2 full_f = float2(full_sz);
  const float2 uv = (float2(pc) + 0.5f) / full_f;
  const float3 P = view.point_screen_to_world(float3(uv, d_std));
  const float3 V = view.is_perspective() ? safe_normalize(view.position() - P) : view.forward();
  const float lin_z = rt_common::fast_linear_z(view, d_std);

  float3 N_geom = ssr_load_geom_normal(srt.prepass_normal_tx, pc, full_sz);
  if (dot(N_geom, V) < 0.0f) {
    N_geom = -N_geom;
  }
  if (dot(N_shade, N_geom) < 0.0f) {
    N_shade = N_geom;
  }

  const float max_dist = max(srt.ssr.params0.z, 0.5f);
  const float thickness = max(srt.ssr.params0.w, 0.01f);
  const float gi_clamp = max(srt.ssr.params1.w, 0.5f);
  const float cam_dist = length(view.position() - P);
  const float eff_bias = max(srt.ssr.params1.y, cam_dist * 4.0e-4f);
  const float3 P_orig = P + N_geom * eff_bias;

  if (mode == SSR_MODE_FROSTBITE) {
    /* -------------------------------------------------------------------- */
    /* Frostbite / Stachowiak 2015: 9-tap BRDF-Weighted Hit-Point Reuse     */
    /* -------------------------------------------------------------------- */
    const float2 ring8[8] = {
        float2(1.0f, 0.0f),
        float2(-1.0f, 0.0f),
        float2(0.0f, 1.0f),
        float2(0.0f, -1.0f),
        float2(0.7071f, 0.7071f),
        float2(-0.7071f, 0.7071f),
        float2(-0.7071f, -0.7071f),
        float2(0.7071f, -0.7071f),
    };
    float2 hu = ssr_hash2_pcg(tc, frame_idx * 271 + 17);
    float ang = hu.x * 6.28318530718f;
    float ca = cos(ang);
    float sa = sin(ang);
    float rad_px = mix(1.5f, 11.0f, clamp(rough * 1.4f, 0.0f, 1.0f));
    const bool valid_scene = (flags & SSR_FLAG_VALID_SCENE_COLOR) != 0 &&
                             (flags & SSR_FLAG_MULTI_BOUNCE) != 0;

    float3 sum_c = float3(0.0f);
    float sum_w = 0.0f;
    float sum_d = 0.0f;

    for (int i = 0; i < 9; i++) {
      int2 ntc = tc;
      if (i > 0) {
        float2 dp = ring8[i - 1];
        float scale_r = (i <= 4) ? rad_px : (rad_px * 0.55f);
        float2 rot = float2(dp.x * ca - dp.y * sa, dp.x * sa + dp.y * ca) * scale_r;
        ntc = ssr_clamp_px(tc + int2(round(rot)), trace_sz);
      }
      float4 nwr = texelFetch(srt.raw_weight_tx, ntc, 0);
      if (nwr.r <= 1e-4f) {
        continue;
      }
      float4 nm = texelFetch(srt.tmp_res_meta_tx, ntc, 0);
      if (nm.y <= 0.5f || abs(nm.z - lin_z) / max(lin_z, 0.05f) >= 0.05f) {
        continue;
      }
      float3 nN = rt_common::oct_to_dir(rt_common::unpack_oct_snorm16(floatBitsToUint(nm.w)));
      if (dot(N_geom, nN) < 0.85f) {
        continue;
      }
      float4 npos = texelFetch(srt.tmp_res_pos_tx, ntc, 0);
      float4 nrad = texelFetch(srt.tmp_res_rad_tx, ntc, 0);
      float3 L_i = safe_normalize(npos.xyz - P);
      if (dot(N_geom, L_i) <= 0.01f) {
        continue;
      }
      float d_i = (nrad.a < 0.0f) ? max_dist : length(npos.xyz - P);
      float brdf_w = ssr_ggx_brdf_eval(N_shade, V, L_i, rough);
      float pdf_i = max(nm.x, 1e-3f);
      float w = (i == 0) ? max(brdf_w / pdf_i, 0.1f) : (brdf_w / pdf_i);
      w *= exp(-abs(nwr.g - rough) * 6.0f);
      if (w <= 1e-5f) {
        continue;
      }

      float3 col_i = ssr_sanitize(nrad.rgb);
      if (valid_scene && nrad.a > 0.0f) {
        float hit_vz = max(-(view.viewmat * float4(npos.xyz, 1.0f)).z, 0.05f);
        float mip = ssr_cone_mip_lod(view, d_i, hit_vz, rough, full_f.x);
        float3 sc_col;
        if (ssr_sample_prev_scene_color(
                srt.ssr, srt.prev_scene_color_tx, srt.prev_lin_depth_tx, full_sz, npos.xyz, mip, sc_col))
        {
          col_i = sc_col;
        }
      }
      /* Karis firefly suppression inside BRDF reuse average. */
      float karis = 1.0f / (1.0f + ssr_luma(col_i) * 0.25f);
      float wk = w * karis;
      sum_c += col_i * wk;
      sum_d += d_i * wk;
      sum_w += wk;
    }

    float3 out_c = (sum_w > 1e-5f) ? (sum_c / sum_w) : raw_ssr.rgb;
    float out_d = (sum_w > 1e-5f) ? (sum_d / sum_w) : raw_ssr.w;
    imageStoreFast(srt.post_reuse_ssr_img, tc, float4(ssr_sanitize(out_c), max(out_d, 0.0f)));
    return;
  }

  /* -------------------------------------------------------------------- */
  /* Specular ReSTIR Spatial Reuse (Pairwise MIS + Jacobian + Vis Check)  */
  /* -------------------------------------------------------------------- */
  float4 c_pos = texelFetch(srt.tmp_res_pos_tx, tc, 0);
  float4 c_rad = texelFetch(srt.tmp_res_rad_tx, tc, 0);
  float4 c_meta = texelFetch(srt.tmp_res_meta_tx, tc, 0);
  float3 c_hit_n = rt_common::oct_to_dir(rt_common::unpack_oct_snorm16(floatBitsToUint(c_pos.w)));
  bool c_miss = (c_rad.a < 0.0f);
  float3 c_dir = safe_normalize(c_pos.xyz - P);
  float c_phat = (dot(N_geom, c_dir) > 0.02f) ?
                     ssr_target_pdf(c_rad.rgb, N_shade, V, c_dir, rough) :
                     0.0f;
  float c_W = c_meta.x;
  float c_M = max(c_meta.y, 1.0f);

  const float2 disk4[4] = {
      float2(0.85f, 0.35f),
      float2(-0.35f, 0.85f),
      float2(-0.85f, -0.35f),
      float2(0.35f, -0.85f),
  };
  float2 hu = ssr_hash2_pcg(tc, frame_idx * 359 + 67);
  float ang = hu.x * 6.28318530718f;
  float ca = cos(ang);
  float sa = sin(ang);
  float rad_px = mix(4.0f, 13.0f, clamp(rough * 1.4f, 0.0f, 1.0f)) * mix(0.6f, 1.0f, hu.y);

  float4 nb_pos[4];
  float4 nb_rad[4];
  float4 nb_meta[4];
  float3 nb_P[4];
  float3 nb_N[4];
  float nb_rough[4];
  int K_valid = 0;
  for (int i = 0; i < 4; i++) {
    float2 dp = disk4[i];
    float2 rot = float2(dp.x * ca - dp.y * sa, dp.x * sa + dp.y * ca) * rad_px;
    int2 ntc = ssr_clamp_px(tc + int2(round(rot)), trace_sz);
    if (ntc.x == tc.x && ntc.y == tc.y) {
      continue;
    }
    float4 nwr = texelFetch(srt.raw_weight_tx, ntc, 0);
    if (nwr.r <= 1e-4f || nwr.g < 0.045f || abs(nwr.g - rough) > 0.08f) {
      continue;
    }
    float4 nm = texelFetch(srt.tmp_res_meta_tx, ntc, 0);
    if (nm.y <= 0.5f || abs(nm.z - lin_z) / max(lin_z, 0.05f) >= 0.04f) {
      continue;
    }
    float3 nN = rt_common::oct_to_dir(rt_common::unpack_oct_snorm16(floatBitsToUint(nm.w)));
    if (dot(N_geom, nN) < 0.90f) {
      continue;
    }
    int2 npc = ssr_clamp_px(ntc * res_scale + sub_off, full_sz);
    float nd_std = ssr_load_d_std(srt.depth_tx, npc, full_sz);
    if (ssr_is_sky(nd_std)) {
      continue;
    }
    float2 nuv = (float2(npc) + 0.5f) / full_f;
    nb_P[K_valid] = view.point_screen_to_world(float3(nuv, nd_std));
    nb_N[K_valid] = nN;
    nb_rough[K_valid] = nwr.g;
    nb_pos[K_valid] = texelFetch(srt.tmp_res_pos_tx, ntc, 0);
    nb_rad[K_valid] = texelFetch(srt.tmp_res_rad_tx, ntc, 0);
    nb_meta[K_valid] = nm;
    K_valid++;
  }

  float3 out_pos = c_pos.xyz;
  float3 out_hit_n = c_hit_n;
  float3 out_rad = ssr_sanitize(c_rad.rgb);
  float out_hit_t = c_rad.a;
  float3 out_dir = c_dir;
  float out_phat = c_phat;
  float out_W = c_W;
  float out_M = c_M;
  float3 rb_rad = float3(0.0f);
  float rb_dist_sum = 0.0f;
  float rb_w_dist = 0.0f;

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
      float n_W = nb_meta[i].x;
      float n_M = min(nb_meta[i].y, 16.0f);
      float3 nP = nb_P[i];
      float3 nN = nb_N[i];
      float nR = nb_rough[i];
      float3 nV = view.is_perspective() ? safe_normalize(view.position() - nP) : view.forward();
      m_sum_out += n_M;

      float p_n_yc = 0.0f;
      if (c_phat > 1e-7f) {
        if (c_miss) {
          p_n_yc = (dot(nN, c_dir) > 0.02f) ? ssr_target_pdf(c_rad.rgb, nN, nV, c_dir, nR) : 0.0f;
        }
        else {
          float3 vc = c_pos.xyz - P;
          float3 vn = c_pos.xyz - nP;
          float d2c = dot(vc, vc);
          float d2n = dot(vn, vn);
          if (d2c > 1e-4f && d2n > 1e-4f) {
            float3 dc = vc * inversesqrt(d2c);
            float3 dn = vn * inversesqrt(d2n);
            float cos_c = abs(dot(c_hit_n, -dc));
            float cos_n = abs(dot(c_hit_n, -dn));
            if (cos_c > 0.05f && dot(nN, dn) > 0.03f) {
              float J_cn = clamp((cos_n * d2c) / max(cos_c * d2n, 1e-6f), 0.0f, 3.0f);
              p_n_yc = ssr_target_pdf(c_rad.rgb, nN, nV, dn, nR) * J_cn;
            }
          }
        }
      }
      float m_ci = inv_K * ((Mc_share * c_phat) / max(Mc_share * c_phat + n_M * p_n_yc, 1e-7f));
      m_c_sum += m_ci;

      bool n_miss = (nb_rad[i].a < 0.0f);
      float3 n_hpos = nb_pos[i].xyz;
      float3 n_hn = rt_common::oct_to_dir(
          rt_common::unpack_oct_snorm16(floatBitsToUint(nb_pos[i].w)));
      float3 n_rad_c = ssr_sanitize(nb_rad[i].rgb);
      if (n_W > 0.0f && ssr_luma(n_rad_c) > 1e-7f) {
        float3 dir_n = safe_normalize(n_hpos - nP);
        float p_n_yi = (dot(nN, dir_n) > 0.02f) ? ssr_target_pdf(n_rad_c, nN, nV, dir_n, nR) : 0.0f;
        float J_nc = 0.0f;
        float3 dir_c = dir_n;
        float new_dist = max_dist;
        if (n_miss) {
          J_nc = 1.0f;
        }
        else {
          float3 vn = n_hpos - nP;
          float3 vc = n_hpos - P;
          float d2n = dot(vn, vn);
          float d2c = dot(vc, vc);
          if (d2n > 1e-4f && d2c > 1e-4f) {
            new_dist = sqrt(d2c);
            dir_c = vc / new_dist;
            float cos_n = abs(dot(n_hn, -dir_n));
            float cos_c = abs(dot(n_hn, -dir_c));
            if (cos_n > 0.05f && dot(N_geom, dir_c) > 0.03f) {
              J_nc = clamp((cos_c * d2n) / max(cos_n * d2c, 1e-6f), 0.0f, 3.0f);
            }
          }
        }
        float pdf_c_i = ssr_ggx_vndf_pdf(N_shade, V, dir_c, rough);
        float p_c_yi = (J_nc > 0.0f && dot(N_geom, dir_c) > 0.02f) ?
                           (ssr_luma(n_rad_c) * pdf_c_i * J_nc) :
                           0.0f;
        if (p_c_yi > 1e-7f && p_n_yi > 1e-7f) {
          bool vis_ok = n_miss ||
                        ssr_screen_segment_visible(
                            view, srt.depth_tx, full_sz, P_orig, n_hpos, thickness);
          if (vis_ok) {
            float m_i = inv_K * ((n_M * p_n_yi) / max(n_M * p_n_yi + Mc_share * p_c_yi, 1e-7f));
            float w_i = m_i * p_c_yi * n_W;
            w_sum += w_i;
            float u_s = ssr_hash2_pcg(tc, frame_idx * 457 + i * 41 + 19).x;
            if (u_s * w_sum <= w_i) {
              out_pos = n_hpos;
              out_hit_n = n_hn;
              out_rad = n_rad_c;
              out_hit_t = n_miss ? -max_dist : new_dist;
              out_dir = dir_c;
              out_phat = ssr_luma(n_rad_c) * pdf_c_i;
            }
            float cw_i = m_i * min(pdf_c_i * J_nc * n_W, 4.0f);
            rb_rad += n_rad_c * cw_i;
            rb_dist_sum += (n_miss ? max_dist : new_dist) * cw_i;
            rb_w_dist += cw_i;
          }
        }
      }
    }

    if (c_W > 0.0f && c_phat > 1e-7f) {
      float w_c = m_c_sum * c_phat * c_W;
      w_sum += w_c;
      float u_c = ssr_hash2_pcg(tc, frame_idx * 467 + 91).x;
      if (u_c * w_sum <= w_c) {
        out_pos = c_pos.xyz;
        out_hit_n = c_hit_n;
        out_rad = ssr_sanitize(c_rad.rgb);
        out_hit_t = c_rad.a;
        out_dir = c_dir;
        out_phat = c_phat;
      }
      float pdf_c_0 = ssr_ggx_vndf_pdf(N_shade, V, c_dir, rough);
      float cw_c = m_c_sum * min(pdf_c_0 * c_W, 4.0f);
      rb_rad += ssr_sanitize(c_rad.rgb) * cw_c;
      rb_dist_sum += (c_miss ? max_dist : c_rad.a) * cw_c;
      rb_w_dist += cw_c;
    }
    out_W = (out_phat > 1e-7f) ? (w_sum / out_phat) : 0.0f;
    out_M = min(m_sum_out, 16.0f);
  }
  else {
    float pdf_c_0 = ssr_ggx_vndf_pdf(N_shade, V, c_dir, rough);
    rb_rad = ssr_sanitize(c_rad.rgb) * min(pdf_c_0 * c_W, 4.0f);
    rb_dist_sum = c_miss ? max_dist : c_rad.a;
    rb_w_dist = 1.0f;
  }

  float out_pdf = max(ssr_ggx_vndf_pdf(N_shade, V, out_dir, rough), 0.05f);
  float max_W = 4.0f / out_pdf;
  out_W = min(out_W, max_W);

  imageStoreFast(
      srt.out_res_pos_img,
      tc,
      float4(out_pos, uintBitsToFloat(rt_common::pack_oct_snorm16_gpu(out_hit_n))));
  imageStoreFast(srt.out_res_rad_img, tc, float4(out_rad, out_hit_t));
  imageStoreFast(
      srt.out_res_meta_img,
      tc,
      float4(out_W, out_M, lin_z, uintBitsToFloat(rt_common::pack_oct_snorm16_gpu(N_geom))));

  float3 final_rad = rb_rad;
  const float em_cap = max(gi_clamp * 1.5f, 30.0f);
  float mc = max(max(final_rad.r, final_rad.g), final_rad.b);
  if (mc > em_cap) {
    final_rad *= em_cap / mc;
  }
  final_rad = ssr_sanitize(final_rad);
  float final_t = (rb_w_dist > 1e-5f) ? (rb_dist_sum / rb_w_dist) :
                                        ((out_hit_t < 0.0f) ? max_dist : out_hit_t);
  imageStoreFast(srt.post_reuse_ssr_img, tc, float4(final_rad, final_t));
}

/* -------------------------------------------------------------------- */
/* Pass 5: Dual Virtual/Surface Temporal Reprojection + YCoCg Clamp     */
/* -------------------------------------------------------------------- */

[[compute, local_size(8, 8)]]
void ssr_temporal_comp([[resource_table]] const TemporalResources &srt,
                       [[resource_table]] const draw::View &views,
                       [[global_invocation_id]] const uint3 global_id)
{
  const int2 trace_sz = srt.ssr.screen.xy;
  const int2 full_sz = srt.ssr.screen.zw;
  const int2 pc = int2(global_id.xy);
  if (pc.x >= full_sz.x || pc.y >= full_sz.y) {
    return;
  }

  const int flags = srt.ssr.config.w;
  const bool write_temp = (flags & SSR_FLAG_TEMPORAL) != 0;
  const float d_std = ssr_load_d_std(srt.depth_tx, pc, full_sz);
  if (ssr_is_sky(d_std)) {
    if (write_temp) {
      imageStoreFast(srt.accum_ssr_img, pc, float4(0.0f, 0.0f, 0.0f, -1.0f));
      imageStoreFast(srt.out_moments_img, pc, float4(0.0f));
    }
    imageStoreFast(srt.init_svgf_img, pc, float4(0.0f, 0.0f, 0.0f, -1.0f));
    imageStoreFast(srt.init_var_img, pc, float4(0.0f));
    imageStoreFast(srt.out_lin_depth_img, pc, float4(1e6f, 0.0f, 0.0f, 0.0f));
    return;
  }

  const ViewMatrices view = views.get(0);
  const float2 full_f = float2(full_sz);
  const float2 uv = (float2(pc) + 0.5f) / full_f;
  const float lin_z = rt_common::fast_linear_z(view, d_std);
  const float3 N0 = ssr_load_geom_normal(srt.prepass_normal_tx, pc, full_sz);
  imageStoreFast(srt.out_lin_depth_img, pc, rt_common::svgf_pack_depth_normal(lin_z, N0));

  const int res_scale = max(srt.ssr.extra.x, 1);
  const int frame_idx = srt.ssr.extra.y;
  const int max_accum = max(srt.ssr.extra.z, 8);
  const int2 sub_off = (res_scale > 1) ? int2(frame_idx & 1, (frame_idx >> 1) & 1) : int2(0);
  const int2 base_tc = ssr_clamp_px(pc / res_scale, trace_sz);
  float4 cur = texelFetch(srt.src_ssr_tx, base_tc, 0);
  const float cur_rough = texelFetch(srt.raw_weight_tx, base_tc, 0).g;

  const bool use_temporal = (flags & SSR_FLAG_TEMPORAL) != 0 &&
                            (flags & SSR_FLAG_VALID_HISTORY) != 0 && cur.w >= 0.0f;
  const bool do_denoise = (flags & SSR_FLAG_DENOISE) != 0;
  const bool is_raw = (flags & SSR_FLAG_RAW_DEBUG) != 0;

  if (cur.w < 0.0f || is_raw || (res_scale == 1 && !use_temporal && !do_denoise)) {
    imageStoreFast(srt.accum_ssr_img, pc, cur);
    imageStoreFast(srt.out_moments_img, pc, float4(0.0f));
    imageStoreFast(srt.init_svgf_img, pc, cur);
    imageStoreFast(srt.init_var_img, pc, float4(0.0f));
    return;
  }

  /* 3x3 bilateral upsample (half-res) + spatial variance + YCoCg neighborhood box. */
  float4 sum = float4(0.0f);
  float sum_w = 0.0f;
  float lm1 = 0.0f;
  float lm2 = 0.0f;
  float lmwt = 0.0f;
  float3 ycc_m1 = float3(0.0f);
  float3 ycc_m2 = float3(0.0f);
  float ycc_cnt = 0.0f;

  for (int dy = -1; dy <= 1; dy++) {
    for (int dx = -1; dx <= 1; dx++) {
      int2 tc = ssr_clamp_px(base_tc + int2(dx, dy), trace_sz);
      float4 sv = texelFetch(srt.src_ssr_tx, tc, 0);
      if (sv.w >= 0.0f) {
        int2 ref_pc = ssr_clamp_px(tc * res_scale + sub_off, full_sz);
        float nd = ssr_load_d_std(srt.depth_tx, ref_pc, full_sz);
        if (!ssr_is_sky(nd)) {
          float nz = rt_common::fast_linear_z(view, nd);
          float3 nN = ssr_load_geom_normal(srt.prepass_normal_tx, ref_pc, full_sz);
          float sr = texelFetch(srt.raw_weight_tx, tc, 0).g;
          float w = exp(-abs(nz - lin_z) / max(lin_z * 0.05f, 1e-3f)) *
                    pow(max(dot(N0, nN), 0.0f), 8.0f) * exp(-abs(sr - cur_rough) * 8.0f);
          if (w > 1e-4f) {
            sum += sv * w;
            sum_w += w;
            float sl = rt_common::svgf_luma(sv.rgb);
            lm1 += sl * w;
            lm2 += sl * sl * w;
            lmwt += w;
            float3 ycc = ssr_rgb_to_ycocg(sv.rgb);
            ycc_m1 += ycc;
            ycc_m2 += ycc * ycc;
            ycc_cnt += 1.0f;
          }
        }
      }
    }
  }
  if (res_scale > 1 && sum_w > 1e-4f) {
    cur = sum / sum_w;
  }

  const float cur_l = rt_common::svgf_luma(cur.rgb);
  const float l_mean = (lmwt > 1e-5f) ? (lm1 / lmwt) : cur_l;
  const float var_spatial = max((lmwt > 1e-5f) ? (lm2 / lmwt - l_mean * l_mean) : 0.0f, 0.0f);

  float out_m1 = cur_l;
  float out_m2 = cur_l * cur_l;
  float hist_len = 1.0f;
  float init_var = (cur_rough <= 0.025f) ? 0.0f : max(var_spatial * 4.0f, 1e-3f);

  if (use_temporal) {
    const bool is_static = (flags & SSR_FLAG_STATIC_CAMERA) != 0;
    const bool is_prog = (flags & SSR_FLAG_PROGRESSIVE) != 0;
    const float spec_dom = (cur.w > 0.0f) ? (1.0f - smoothstep(0.03f, 0.28f, cur_rough)) : 0.0f;
    bool reproj_ok = false;
    float4 hist = float4(0.0f);
    float4 hmom = float4(0.0f);

    if (is_static) {
      float2 prev_zn = texelFetch(srt.history_depth_tx, pc, 0).rg;
      if (rt_common::svgf_reproj_consistent(prev_zn, lin_z, N0, 0.05f, 0.88f)) {
        hist = texelFetch(srt.history_ssr_tx, pc, 0);
        hmom = texelFetch(srt.history_moments_tx, pc, 0);
        reproj_ok = (hist.w >= 0.0f && hmom.b > 0.5f);
      }
    }
    else {
      const float3 P = view.point_screen_to_world(float3(uv, d_std));
      const float4 surf_clip = srt.ssr.history_persmat * float4(P, 1.0f);
      if (surf_clip.w > 1e-5f) {
        const float2 surf_uv = (surf_clip.xy / surf_clip.w) * 0.5f + 0.5f;
        float2 reproj_uv = surf_uv;
        if (spec_dom > 0.05f && view.is_perspective()) {
          float3 cam_to_p = P - view.position();
          float dist_p = length(cam_to_p);
          float3 P_virt = view.position() + (cam_to_p / max(dist_p, 1e-4f)) * (dist_p + cur.w);
          float4 v_clip = srt.ssr.history_persmat * float4(P_virt, 1.0f);
          if (v_clip.w > 1e-5f) {
            float2 v_uv = (v_clip.xy / v_clip.w) * 0.5f + 0.5f;
            if (all(greaterThanEqual(v_uv, float2(0.0f))) && all(lessThan(v_uv, float2(1.0f)))) {
              int2 v_pc = ssr_clamp_px(int2(v_uv * full_f), full_sz);
              float2 v_zn = texelFetch(srt.history_depth_tx, v_pc, 0).rg;
              if (rt_common::svgf_reproj_consistent(v_zn, lin_z, N0, 0.12f, 0.80f)) {
                reproj_uv = mix(surf_uv, v_uv, spec_dom);
              }
            }
          }
        }
        if (all(greaterThanEqual(reproj_uv, float2(0.0f))) &&
            all(lessThan(reproj_uv, float2(1.0f))))
        {
          int2 surf_pc = ssr_clamp_px(int2(surf_uv * full_f), full_sz);
          float2 prev_zn = texelFetch(srt.history_depth_tx, surf_pc, 0).rg;
          if (rt_common::svgf_reproj_consistent(prev_zn, lin_z, N0, 0.06f, 0.88f)) {
            hist = textureLod(srt.history_ssr_tx, reproj_uv, 0.0f);
            hmom = textureLod(srt.history_moments_tx, reproj_uv, 0.0f);
            reproj_ok = (hist.w >= 0.0f && hmom.b > 0.5f);
          }
        }
      }
    }

    if (reproj_ok) {
      if (is_static && is_prog) {
        hist_len = min(hmom.b + 1.0f, float(max_accum));
        float alpha_col = 1.0f / hist_len;
        float alpha_mom = max(0.05f, 1.0f / hist_len);
        cur.rgb = mix(hist.rgb, cur.rgb, alpha_col);
        cur.w = mix(hist.w, cur.w, alpha_col);
        out_m1 = mix(max(hmom.x, 0.0f), cur_l, alpha_mom);
        out_m2 = mix(max(hmom.y, 0.0f), cur_l * cur_l, alpha_mom);
        float var_temp = max(out_m2 - out_m1 * out_m1, 0.0f);
        init_var = (cur_rough <= 0.025f) ? 0.0f : (var_temp / (1.0f + hist_len * 0.25f));
      }
      else {
        /* Hit-distance disocclusion + YCoCg variance clamp kills ghosting inside mirrors. */
        float max_hd = max(0.05f, max(cur.w, hist.w));
        float hd_diff = abs(cur.w - hist.w) / max_hd;
        float hit_conf = mix(1.0f,
                             clamp(1.0f - (hd_diff - 0.1f) * (is_static ? 4.0f : 5.0f), 0.0f, 1.0f),
                             spec_dom);
        if (ycc_cnt >= 3.0f && cur_rough > 0.03f) {
          float inv_c = 1.0f / ycc_cnt;
          float3 mu = ycc_m1 * inv_c;
          float3 sig = sqrt(max(ycc_m2 * inv_c - mu * mu, float3(0.0f)));
          float gamma = mix(1.5f, 2.5f, clamp(cur_rough * 2.0f, 0.0f, 1.0f));
          float3 h_ycc = ssr_rgb_to_ycocg(hist.rgb);
          hist.rgb = ssr_ycocg_to_rgb(clamp(h_ycc, mu - sig * gamma, mu + sig * gamma));
        }
        if (hit_conf > 0.15f) {
          hist_len = min(hmom.b * hit_conf + 1.0f, 32.0f);
          float max_blend = clamp(srt.ssr.params2.y, 0.0f, is_static ? 0.94f : 0.90f) * hit_conf;
          float alpha_col = max(1.0f - max_blend, 1.0f / hist_len);
          float alpha_mom = max(0.2f, 1.0f / hist_len);
          cur.rgb = mix(hist.rgb, cur.rgb, alpha_col);
          cur.w = mix(hist.w, cur.w, clamp(alpha_col * 1.5f, 0.0f, 1.0f));
          out_m1 = mix(max(hmom.x, 0.0f), cur_l, alpha_mom);
          out_m2 = mix(max(hmom.y, 0.0f), cur_l * cur_l, alpha_mom);
          float var_temp = max(out_m2 - out_m1 * out_m1, 0.0f);
          init_var = (cur_rough <= 0.025f) ?
                         0.0f :
                         ((hist_len < 4.0f) ?
                              mix(max(var_spatial * (4.0f / hist_len), var_temp),
                                  var_temp,
                                  (hist_len - 1.0f) / 3.0f) :
                              var_temp);
        }
      }
    }
  }

  if (write_temp) {
    imageStoreFast(srt.accum_ssr_img, pc, cur);
    imageStoreFast(srt.out_moments_img, pc, float4(out_m1, out_m2, hist_len, init_var));
  }
  imageStoreFast(srt.init_svgf_img, pc, cur);
  imageStoreFast(srt.init_var_img, pc, float4(max(init_var, 0.0f), 0.0f, 0.0f, 0.0f));
}

/* -------------------------------------------------------------------- */
/* Pass 6: Contact-Hardening Variance-Guided SVGF A-Trous Denoiser      */
/* -------------------------------------------------------------------- */

[[compute, local_size(8, 8)]]
void ssr_spatial_comp([[resource_table]] const SpatialResources &srt,
                      [[global_invocation_id]] const uint3 global_id)
{
  const int2 trace_sz = srt.ssr.screen.xy;
  const int2 full_sz = srt.ssr.screen.zw;
  const int2 pc = int2(global_id.xy);
  if (pc.x >= full_sz.x || pc.y >= full_sz.y) {
    return;
  }

  const int flags = srt.ssr.config.w;
  const bool is_final = (flags & SSR_FLAG_FINAL_PASS) != 0;
  const float2 zn0 = texelFetch(srt.lin_depth_tx, pc, 0).rg;
  if (rt_common::svgf_is_sky_zn(zn0)) {
    imageStoreFast(srt.out_ssr_img, pc, float4(0.0f, 0.0f, 0.0f, is_final ? 0.0f : -1.0f));
    if (!is_final) {
      imageStoreFast(srt.out_var_img, pc, float4(0.0f));
    }
    return;
  }

  const int res_scale = max(srt.ssr.extra.x, 1);
  const float4 wr = texelFetch(srt.raw_weight_tx, ssr_clamp_px(pc / res_scale, trace_sz), 0);
  const float weight = wr.x;
  const float rough = wr.y;
  const float hit_conf = clamp(wr.z, 0.0f, 1.0f);
  const float4 center = texelFetch(srt.accum_ssr_tx, pc, 0);
  if (weight <= 1e-4f || center.w < 0.0f) {
    imageStoreFast(srt.out_ssr_img, pc, float4(0.0f, 0.0f, 0.0f, is_final ? 0.0f : -1.0f));
    if (!is_final) {
      imageStoreFast(srt.out_var_img, pc, float4(0.0f));
    }
    return;
  }

  float3 out_rgb = center.rgb;
  float out_var = max(texelFetch(srt.src_var_tx, pc, 0).r, 0.0f);
  const float radius_param = srt.ssr.params1.x;
  const int step = srt.ssr.extra.w;
  const bool is_raw = (flags & SSR_FLAG_RAW_DEBUG) != 0;
  const bool do_atrous = !is_raw && ((flags & SSR_FLAG_DENOISE) != 0) &&
                         (radius_param > 1e-3f) && (step > 0);

  if (do_atrous && rough > 0.025f) {
    const float lin_z = zn0.x;
    const float contact_fac = mix(
        clamp(center.w / max(0.001f, center.w + lin_z * 0.08f), 0.0f, 1.0f),
        1.0f,
        smoothstep(0.15f, 0.45f, rough));
    const float rough_fac = clamp(rough * 2.4f, 0.0f, 1.0f);
    const float max_step_allow = max(radius_param * 16.0f * contact_fac * rough_fac, 0.75f);

    if (float(step) <= max_step_allow * 1.25f) {
      float var_sum = 0.0f;
      float var_wsum = 0.0f;
      for (int dy = -1; dy <= 1; dy++) {
        for (int dx = -1; dx <= 1; dx++) {
          int2 vc = ssr_clamp_px(pc + int2(dx, dy), full_sz);
          float kv = ((dx == 0) ? 1.0f : 0.5f) * ((dy == 0) ? 1.0f : 0.5f);
          var_sum += max(texelFetch(srt.src_var_tx, vc, 0).r, 0.0f) * kv;
          var_wsum += kv;
        }
      }
      const float var_filt = var_sum / max(var_wsum, 1e-5f);

      const float3 N0 = rt_common::svgf_unpack_normal_f32(zn0.y);
      const float z_xp = texelFetch(srt.lin_depth_tx, ssr_clamp_px(pc + int2(1, 0), full_sz), 0).r;
      const float z_xm = texelFetch(srt.lin_depth_tx, ssr_clamp_px(pc - int2(1, 0), full_sz), 0).r;
      const float z_yp = texelFetch(srt.lin_depth_tx, ssr_clamp_px(pc + int2(0, 1), full_sz), 0).r;
      const float z_ym = texelFetch(srt.lin_depth_tx, ssr_clamp_px(pc - int2(0, 1), full_sz), 0).r;
      const float2 grad_z = rt_common::svgf_depth_grad(lin_z, z_xp, z_xm, z_yp, z_ym);

      const bool is_prog = (flags & SSR_FLAG_PROGRESSIVE) != 0;
      const float prog_decay = is_prog ?
                                   (1.0f / sqrt(1.0f + float(max(srt.ssr.hiz_info.z, 0)) * 0.30f)) :
                                   1.0f;
      const float phi_l = max(radius_param * 4.5f * mix(0.8f, 2.5f, rough_fac) * prog_decay,
                              0.08f);
      const float hd_relax = mix(0.35f, 8.0f, smoothstep(0.05f, 0.35f, rough));
      const float hd_rough_mix = smoothstep(0.04f, 0.18f, rough);
      const float l0 = rt_common::svgf_luma(center.rgb);
      const float luma_var_floor = max(l0 * 0.08f, smoothstep(0.04f, 0.30f, rough) * 0.75f);

      float3 sum_c = center.rgb;
      float sum_w = 1.0f;
      float sum_w2_var = out_var;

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
          float4 sv = texelFetch(srt.accum_ssr_tx, sc, 0);
          if (sv.w < 0.0f) {
            continue;
          }
          float2 s_wr = texelFetch(srt.raw_weight_tx, ssr_clamp_px(sc / res_scale, trace_sz), 0).rg;
          if (s_wr.x <= 1e-4f) {
            continue;
          }
          float s_z = s_zn.x;
          float3 sN = rt_common::svgf_unpack_normal_f32(s_zn.y);
          float s_var = max(texelFetch(srt.src_var_tx, sc, 0).r, 0.0f);

          float k_w = ((dx == 0) ? 1.0f : 0.5f) * ((dy == 0) ? 1.0f : 0.5f);
          float w_z = rt_common::svgf_weight_depth(lin_z, s_z, off, grad_z, 1.5f);
          float w_n = rt_common::svgf_weight_normal(N0, sN, 32.0f);
          float w_r = exp(-abs(s_wr.y - rough) * 10.0f);
          float w_hd_raw = exp(-abs(sv.w - center.w) / max(center.w * hd_relax, 0.25f));
          float w_hd = mix(w_hd_raw, 1.0f, hd_rough_mix);
          float w_l = rt_common::svgf_weight_luma(
              l0, rt_common::svgf_luma(sv.rgb), max(var_filt, luma_var_floor), phi_l);
          float w = k_w * w_z * w_n * w_r * w_hd * w_l;
          if (w > 1e-5f) {
            sum_c += sv.rgb * w;
            sum_w += w;
            sum_w2_var += w * w * s_var;
          }
        }
      }

      out_rgb = sum_c / sum_w;
      out_var = sum_w2_var / max(sum_w * sum_w, 1e-8f);
    }
  }

  if (is_final) {
    if ((flags & SSR_FLAG_DEBUG_HIT_MASK) != 0) {
      imageStoreFast(srt.out_ssr_img, pc, float4(float3(hit_conf), 1.0f));
      return;
    }
    if ((flags & SSR_FLAG_DEBUG_HIT_DIST) != 0) {
      float dn = clamp(center.w / (center.w + 4.0f), 0.0f, 1.0f);
      float3 ramp = float3(dn, dn * (1.0f - dn) * 2.5f, 1.0f - dn) * hit_conf;
      imageStoreFast(srt.out_ssr_img, pc, float4(ramp, 1.0f));
      return;
    }
    out_rgb = ssr_sanitize(out_rgb * max(srt.ssr.params0.x, 0.0f));
    imageStoreFast(srt.out_ssr_img, pc, float4(out_rgb, clamp(weight, 0.0f, 1.0f)));
  }
  else {
    imageStoreFast(srt.out_ssr_img, pc, float4(ssr_sanitize(out_rgb), center.w));
    imageStoreFast(srt.out_var_img, pc, float4(max(out_var, 0.0f), 0.0f, 0.0f, 0.0f));
  }
}

}  // namespace eevee::ssr

PipelineCompute eevee_ssr_min_hiz(eevee::ssr::ssr_min_hiz_comp);
PipelineCompute eevee_ssr_scene_mip(eevee::ssr::ssr_scene_mip_comp);
PipelineCompute eevee_ssr_trace(eevee::ssr::ssr_trace_comp);
PipelineCompute eevee_ssr_resolve(eevee::ssr::ssr_resolve_comp);
PipelineCompute eevee_ssr_temporal(eevee::ssr::ssr_temporal_comp);
PipelineCompute eevee_ssr_spatial(eevee::ssr::ssr_spatial_comp);
