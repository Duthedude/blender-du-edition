/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Hardware Ray-Traced Reflections (RTR) using Vulkan VK_KHR_ray_query.
 * Supports Mixed (Screen Hi-Z + RT fallback), Performance (1 SPP), and Quality (multi-SPP/bounce).
 * Includes HDRP ReBLUR hit-distance temporal disocclusion and contact-sharpening spatial filter.
 */

#pragma once

#include "draw_view.bsl.hh"
#include "eevee_closure.bsl.hh"
#include "eevee_defines.hh"
#include "eevee_gbuffer_read.bsl.hh"
#include "eevee_hiz.bsl.hh"
#include "eevee_light_data.bsl.hh"
#include "eevee_lightprobe_sphere.bsl.hh"
#include "eevee_lightprobe_volume.bsl.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "eevee_rt_light_loop.bsl.hh"
#include "eevee_rtr_shared.hh"
#include "eevee_velocity_shared.hh"
#include "eevee_visual_env_shared.hh"
#include "gpu_shader_math_vector_safe.bsl.hh"
#include "gpu_shader_utildefines.bsl.hh"

namespace eevee::rtr {

struct TraceResources {
  [[uniform(0)]] const RTRData &rtr;
  [[uniform(1)]] const VisualEnvData &ve;
  [[sampler(0)]] sampler2DDepth depth_tx;
  [[sampler(1)]] sampler2D prepass_normal_tx;
  [[sampler(2)]] sampler2D feedback_tx;
  [[sampler(3)]] sampler2D rtao_tx;
  [[sampler(4)]] sampler2D rtgi_tx;
  [[sampler(5)]] sampler2D rtdi_diff_tx;
  [[sampler(8)]] sampler2D prev_res_pos_tx;
  [[sampler(9)]] sampler2D prev_res_rad_tx;
  [[sampler(10)]] sampler2D prev_res_meta_tx;
  [[sampler(11)]] sampler2D cloud_shadow_tx;
  [[sampler(12)]] sampler2D cloud_refl_tx;
  [[sampler(13)]] sampler2D vector_tx;
  [[acceleration_structure(0)]] const accelerationStructure scene_tlas;
  /* RGBA16F: rgb = raw linear reflected radiance, a = hit distance (meters, -1 = invalid/skip) */
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D raw_rtr_img;
  /* RG16F: R = blend weight [0..1], G = perceptual roughness (avoids 9x GBuffer in spatial). */
  [[image(1, write, SFLOAT_16_16)]] image2D raw_weight_img;
  [[image(2, write, SFLOAT_32_32_32_32)]] image2D tmp_res_pos_img;
  [[image(3, write, SFLOAT_16_16_16_16)]] image2D tmp_res_rad_img;
  [[image(4, write, SFLOAT_32_32_32_32)]] image2D tmp_res_meta_img;
  /* TDR band Y offset in trace pixels (0 when not banded). */
  [[push_constant]] const int band_y;
};

struct RestirSpatialResources {
  [[uniform(0)]] const RTRData &rtr;
  [[sampler(0)]] sampler2DDepth depth_tx;
  [[sampler(1)]] sampler2D prepass_normal_tx;
  [[sampler(2)]] sampler2D raw_weight_tx;
  [[sampler(3)]] sampler2D tmp_res_pos_tx;
  [[sampler(4)]] sampler2D tmp_res_rad_tx;
  [[sampler(5)]] sampler2D tmp_res_meta_tx;
  [[acceleration_structure(0)]] const accelerationStructure scene_tlas;
  [[image(0, read_write, SFLOAT_16_16_16_16)]] image2D raw_rtr_img;
  [[image(1, write, SFLOAT_32_32_32_32)]] image2D out_res_pos_img;
  [[image(2, write, SFLOAT_16_16_16_16)]] image2D out_res_rad_img;
  [[image(3, write, SFLOAT_32_32_32_32)]] image2D out_res_meta_img;
  /* TDR band Y offset in trace pixels (0 when not banded). */
  [[push_constant]] const int band_y;
};

struct TemporalResources {
  [[uniform(0)]] const RTRData &rtr;
  [[sampler(0)]] sampler2DDepth depth_tx;
  [[sampler(1)]] sampler2D prepass_normal_tx;
  [[sampler(2)]] sampler2D raw_rtr_tx;
  [[sampler(3)]] sampler2D raw_weight_tx;
  [[sampler(4)]] sampler2D history_rtr_tx;
  [[sampler(5)]] sampler2D history_depth_tx;
  [[sampler(6)]] sampler2D history_moments_tx;
  [[sampler(7)]] sampler2D vector_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D accum_rtr_img;
  [[image(1, write, SFLOAT_32_32)]] image2D out_lin_depth_img;
  [[image(2, write, SFLOAT_16_16_16_16)]] image2D out_moments_img;
  [[image(3, write, SFLOAT_16_16_16_16)]] image2D init_svgf_img;
  [[image(4, write, SFLOAT_16)]] image2D init_var_img;
};

struct SpatialResources {
  [[uniform(0)]] const RTRData &rtr;
  [[sampler(0)]] sampler2D lin_depth_tx;
  [[sampler(1)]] sampler2D accum_rtr_tx;
  [[sampler(2)]] sampler2D raw_weight_tx;
  [[sampler(3)]] sampler2D src_var_tx;
  /* RGBA16F: intermediate (radiance, hit_dist) or final (radiance * intensity, blend_weight) */
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_rtr_img;
  [[image(1, write, SFLOAT_16)]] image2D out_var_img;
};

float rtr_sample_cloud_shadow(const VisualEnvData &ve, sampler2D cloud_shadow_tx, float3 P)
{
  if (ve.vc_shadow_right.w < 0.5f) {
    return 1.0f;
  }
  float3 L = safe_normalize(ve.sun_dir_energy.xyz);
  if (L.z <= 0.03f) {
    return 1.0f;
  }
  float3 rel = P - ve.vc_shadow_origin.xyz;
  float3 proj = rel - L * dot(rel, L);
  float2 uv = float2(dot(proj, ve.vc_shadow_right.xyz), dot(proj, ve.vc_shadow_up.xyz)) *
                  (ve.vc_shadow_origin.w * 0.5f) +
              0.5f;
  if (any(lessThan(uv, float2(0.0f))) || any(greaterThan(uv, float2(1.0f)))) {
    return 1.0f;
  }
  return clamp(textureLod(cloud_shadow_tx, uv, 0.0f).r, 0.0f, 1.0f);
}

float rtr_sample_cloud_sun_transmittance(const VisualEnvData &ve,
                                         sampler2D cloud_refl_tx,
                                         float3 dir)
{
  if ((ve.config.x & (VE_SHADER_FLAG_CLOUD_LAYER | VE_SHADER_FLAG_VOL_CLOUDS)) == 0) {
    return 1.0f;
  }
  float3 d = safe_normalize(dir);
  float phi = atan(d.y, d.x);
  float u = fract(0.5f - phi * 0.15915494309f);
  float v = clamp(1.0f - acos(clamp(d.z, -1.0f, 1.0f)) * 0.31830988618f, 0.0f, 1.0f);
  return clamp(textureLod(cloud_refl_tx, float2(u, v), 0.0f).a, 0.0f, 1.0f);
}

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

float ign_noise(int2 px, int frame)
{
  float2 p = float2(px) + float(frame % 64) * float2(5.588238f, 3.194513f);
  return fract(52.9829189f * fract(0.06711056f * p.x + 0.00583715f * p.y));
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

float2 r2_sequence(int index, float jitter)
{
  const float g = 1.32471795724f;
  const float a1 = 1.0f / g;
  const float a2 = 1.0f / (g * g);
  return fract(float2(jitter, fract(jitter * 1.61803398875f)) +
               float(index + 1) * float2(a1, a2));
}

void build_onb(float3 N, float3 &T, float3 &B)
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
  build_onb(N, T, B);
  return safe_normalize(T * (cos(phi) * sin_theta) + B * (sin(phi) * sin_theta) + N * cos_theta);
}

float apply_ao_intensity(float vis, float intensity)
{
  float v = clamp(vis, 0.0f, 1.0f);
  if (intensity <= 1.0f) {
    return mix(1.0f, v, max(intensity, 0.0f));
  }
  return pow(max(v, 1e-4f), intensity);
}

/* Heitz 2018 GGX Visible Normal Distribution Function (VNDF) sampling. */
float3 sample_ggx_vndf(float2 u, float3 V_local, float rough)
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

float3 load_geom_normal(sampler2D prepass_normal_tx, int2 c, int2 sz)
{
  float3 raw = texelFetch(prepass_normal_tx, clamp_px(c, sz), 0).rgb;
  if (dot(raw, raw) > 1e-4f) {
    return safe_normalize(raw * 2.0f - 1.0f);
  }
  return float3(0.0f, 0.0f, 1.0f);
}

bool try_reproject_screen_rt(const ViewMatrices &view,
                             sampler2DDepth depth_tx,
                             sampler2D prepass_normal_tx,
                             int2 full_sz,
                             float3 P_ws,
                             float3 N_geom,
                             int2 &r_px)
{
  float4 vp = view.viewmat * float4(P_ws, 1.0f);
  float4 cp = view.winmat * vp;
  if (cp.w <= 1e-4f) {
    return false;
  }
  float2 suv = (cp.xy / cp.w) * 0.5f + 0.5f;
  if (any(lessThanEqual(suv, float2(0.002f))) || any(greaterThanEqual(suv, float2(0.998f)))) {
    return false;
  }
  int2 px = clamp_px(int2(suv * float2(full_sz)), full_sz);
  float sd = load_d_std(depth_tx, px, full_sz);
  if (is_sky(sd)) {
    return false;
  }
  float scene_z = rt_common::fast_linear_z(view, sd);
  float hit_z = -vp.z;
  if (abs(scene_z - hit_z) / max(hit_z, 0.05f) >= 0.05f) {
    return false;
  }
  float3 scene_N = load_geom_normal(prepass_normal_tx, px, full_sz);
  if (dot(scene_N, N_geom) <= 0.72f) {
    return false;
  }
  r_px = px;
  return true;
}

/* Picks the sharpest reflection closure (handles Metallic mirrors AND ClearCoat top layer). */
bool fetch_reflection_closure(const ::gbuffer::Reader &gbuf_reader,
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

float rtr_luma(float3 c)
{
  return max(dot(max(c, float3(0.0f)), float3(0.2126f, 0.7152f, 0.0722f)), 0.0f);
}

/* GGX VNDF directional PDF matching Heitz 2018 sample_ggx_vndf(). */
float rtr_ggx_vndf_pdf(float3 N, float3 V, float3 L, float rough)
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

float rtr_target_pdf(float3 rad, float3 N, float3 V, float3 L, float rough)
{
  return rtr_luma(rad) * rtr_ggx_vndf_pdf(N, V, L, rough);
}

bool rtr_trace_visibility(const accelerationStructure tlas,
                          const rt_common::RTSceneBuffers &rt_bufs,
                          uint ray_flags,
                          float3 orig,
                          float t_min,
                          float3 dir,
                          float t_max)
{
#ifdef GPU_EXT_RAY_QUERY
  rayQuery sq;
  rayQueryInitialize(
      sq, tlas, ray_flags | gpu_RayFlagsTerminateOnFirstHit, 0xFFu, orig, t_min, dir, t_max);
  int alpha_skips = 0;
  while (rayQueryProceed(sq)) {
    if (rayQueryGetIntersectionType(sq, false) == gpu_RayQueryCandidateIntersectionTriangle) {
      if (rt_common::rt_candidate_alpha_pass(rt_bufs,
                                             rayQueryGetIntersectionInstanceId(sq, false),
                                             rayQueryGetIntersectionPrimitiveIndex(sq, false),
                                             rayQueryGetIntersectionBarycentrics(sq, false),
                                             orig,
                                             dir,
                                             rayQueryGetIntersectionT(sq, false)))
      {
        rayQueryConfirmIntersection(sq);
        rayQueryTerminate(sq);
        break;
      }
      if (++alpha_skips >= 32) {
        break;
      }
    }
  }
  return rayQueryGetIntersectionType(sq, true) == gpu_RayQueryCommittedIntersectionNone;
#else
  return true;
#endif
}

[[compute, local_size(8, 8)]]
void rtr_trace_comp([[resource_table]] const TraceResources &srt,
                    [[resource_table]] const rt_common::RTSceneBuffers &rt_bufs,
                    [[resource_table]] const rt_common::RTEmissiveTriBuffer &et_buf,
                    [[resource_table]] const LightRenderData &lights,
                    [[resource_table]] const LightprobeSphereRenderData &spheres,
                    [[resource_table]] const LightprobeVolumeRenderData &volumes,
                    [[resource_table]] const ::gbuffer::Reader &gbuf_reader,
                    [[resource_table]] const draw::View &views,
                    [[global_invocation_id]] const uint3 global_id)
{
  const int2 trace_sz = srt.rtr.screen.xy;
  const int2 full_sz = srt.rtr.screen.zw;
  const int2 tc = int2(global_id.xy) + int2(0, srt.band_y);
  if (tc.x >= trace_sz.x || tc.y >= trace_sz.y) {
    return;
  }

  const int res_scale = max(srt.rtr.extra.x, 1);
  const int frame_idx = srt.rtr.config.z;
  const int2 sub_off = (res_scale > 1) ? int2(frame_idx & 1, (frame_idx >> 1) & 1) : int2(0);
  const int2 pc = clamp_px(tc * res_scale + sub_off, full_sz);
  const bool use_restir = (srt.rtr.config.w & RTR_FLAG_RESTIR) != 0;

  const float d_std = load_d_std(srt.depth_tx, pc, full_sz);
  if (is_sky(d_std)) {
    imageStoreFast(srt.raw_rtr_img, tc, float4(0.0f, 0.0f, 0.0f, -1.0f));
    imageStoreFast(srt.raw_weight_img, tc, float4(0.0f));
    if (use_restir) {
      imageStoreFast(srt.tmp_res_pos_img, tc, float4(0.0f));
      imageStoreFast(srt.tmp_res_rad_img, tc, float4(0.0f));
      imageStoreFast(srt.tmp_res_meta_img, tc, float4(0.0f));
    }
    return;
  }

  float3 N_shade;
  float rough;
  if (!fetch_reflection_closure(gbuf_reader, pc, N_shade, rough)) {
    imageStoreFast(srt.raw_rtr_img, tc, float4(0.0f, 0.0f, 0.0f, -1.0f));
    imageStoreFast(srt.raw_weight_img, tc, float4(0.0f));
    if (use_restir) {
      imageStoreFast(srt.tmp_res_pos_img, tc, float4(0.0f));
      imageStoreFast(srt.tmp_res_rad_img, tc, float4(0.0f));
      imageStoreFast(srt.tmp_res_meta_img, tc, float4(0.0f));
    }
    return;
  }

  const float max_rough = max(srt.rtr.params0.y, 0.01f);
  if (rough >= max_rough) {
    imageStoreFast(srt.raw_rtr_img, tc, float4(0.0f, 0.0f, 0.0f, -1.0f));
    imageStoreFast(srt.raw_weight_img, tc, float4(0.0f));
    if (use_restir) {
      imageStoreFast(srt.tmp_res_pos_img, tc, float4(0.0f));
      imageStoreFast(srt.tmp_res_rad_img, tc, float4(0.0f));
      imageStoreFast(srt.tmp_res_meta_img, tc, float4(0.0f));
    }
    return;
  }

  /* Smooth C2 fade into probe near max_roughness. */
  const float rough_t = clamp((max_rough - rough) / max(max_rough * 0.25f, 1e-3f), 0.0f, 1.0f);
  const float rough_w = rough_t * rough_t * rough_t * (rough_t * (rough_t * 6.0f - 15.0f) + 10.0f);

  const ViewMatrices view = views.get(0);
  const float2 uv = (float2(pc) + 0.5f) / float2(full_sz);
  const float3 P = view.point_screen_to_world(float3(uv, d_std));
  const float3 V = view.is_perspective() ? safe_normalize(view.position() - P) : view.forward();

  float3 N_geom = load_geom_normal(srt.prepass_normal_tx, pc, full_sz);
  if (dot(N_geom, V) < 0.0f) {
    N_geom = -N_geom;
  }
  if (dot(N_shade, N_geom) < 0.0f) {
    N_shade = N_geom;
  }

  const float max_len = max(srt.rtr.params0.z, 0.1f);
  const float gi_clamp = max(srt.rtr.params0.w, 0.5f);
  const float normal_bias = srt.rtr.params1.y;
  const float ambient_dimmer = srt.rtr.params1.w;
  const int mode = srt.rtr.config.x;
  const int sample_count = (mode == RTR_MODE_QUALITY) ? clamp(srt.rtr.config.y, 1, 16) : 1;
  const int max_bounces = (mode == RTR_MODE_QUALITY) ? clamp(srt.rtr.extra.y, 1, 2) : 1;
  const bool cull_back = (srt.rtr.config.w & RTR_FLAG_CULL_BACKFACES) != 0;
  const uint ray_flags = cull_back ? gpu_RayFlagsCullBackFacingTriangles : 0u;

  const float cam_dist = view.is_perspective() ? length(view.position() - P) :
                                                 (2.0f / max(abs(view.winmat[0][0]), 1e-4f));
  const float disp_vg_bias = max(texelFetch(srt.prepass_normal_tx, pc, 0).a, 0.0f);
  const float eff_bias = max(normal_bias, cam_dist * 3.0e-4f);
  const float direct_fade = 1.0f - smoothstep(0.15f, 0.35f, rough);
  const bool valid_feedback = (mode == RTR_MODE_MIXED) &&
                              (srt.rtr.config.w & RTR_FLAG_VALID_FEEDBACK) != 0 &&
                              (srt.rtr.config.w & RTR_FLAG_VALID_HISTORY) != 0;

  float3 T, B;
  build_onb(N_shade, T, B);
  const float3 V_local = float3(dot(V, T), dot(V, B), max(dot(V, N_shade), 1e-4f));
  const float lin_z = rt_common::fast_linear_z(view, d_std);
  const bool do_restir_px = use_restir && (rough >= 0.06f);

  float3 rad_sum = float3(0.0f);
  float dist_sum = 0.0f;
  float3 sel_pos = P + N_shade * max(max_len, 500.0f);
  float3 sel_n = -N_shade;
  float3 sel_rad = float3(0.0f);
  float3 sel_dir = N_shade;
  float sel_hit_t = -max_len;
  float ris_w_sum = 0.0f;

  for (int s = 0; s < sample_count; s++) {
    float2 u = hash2_pcg(tc, frame_idx * 131 + s * 37 + 5);
    float3 H_local = (rough < 0.025f) ? float3(0.0f, 0.0f, 1.0f) : sample_ggx_vndf(u, V_local, rough);
    float3 H = safe_normalize(T * H_local.x + B * H_local.y + N_shade * H_local.z);
    float3 R = reflect(-V, H);
    if (dot(R, N_geom) <= 0.01f && rough >= 0.025f) {
      /* Retry VNDF once before flipping below-horizon ray across N_geom; NEVER collapse rough
       * grazing rays to a zero-roughness mirror reflect(-V, N_geom). */
      float2 u2 = hash2_pcg(tc, frame_idx * 197 + s * 53 + 29);
      float3 H2_local = sample_ggx_vndf(u2, V_local, rough);
      float3 H2 = safe_normalize(T * H2_local.x + B * H2_local.y + N_shade * H2_local.z);
      R = reflect(-V, H2);
    }
    float r_ng = dot(R, N_geom);
    if (r_ng <= 0.01f) {
      /* Reflect below-horizon ray across the geometric tangent plane to preserve stochastic
       * roughness spread on rough grazing surfaces (cloth, skin, matte plastics). */
      R = safe_normalize(R - 2.0f * r_ng * N_geom + N_geom * 0.05f);
    }

    float3 orig = P + N_geom * (eff_bias + disp_vg_bias);
    float3 dir = R;
    float3 throughput = float3(1.0f);
    float3 sample_rad = float3(0.0f);
    float first_hit_t = max_len;
    float3 first_hit_pos = P + R * max(max_len, 500.0f);
    float3 first_hit_n = -R;
    bool first_hit_geom = false;

    {
      float3 first_orig = orig;
      float3 first_dir = dir;
      for (int bounce = 0; bounce < max_bounces; bounce++) {
#ifdef GPU_EXT_RAY_QUERY
        rayQuery rq;
        rayQueryInitialize(
            rq, srt.scene_tlas, ray_flags, 0xFFu, orig, eff_bias * 0.25f, dir, max_len);
        int alpha_skips = 0;
        while (rayQueryProceed(rq)) {
          if (rayQueryGetIntersectionType(rq, false) == gpu_RayQueryCandidateIntersectionTriangle) {
            if (rt_common::rt_candidate_alpha_pass(rt_bufs,
                                                   rayQueryGetIntersectionInstanceId(rq, false),
                                                   rayQueryGetIntersectionPrimitiveIndex(rq, false),
                                                   rayQueryGetIntersectionBarycentrics(rq, false),
                                                   orig,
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
          float hit_t = rayQueryGetIntersectionT(rq, true);
          if (bounce == 0) {
            first_hit_t = hit_t;
            first_hit_geom = true;
          }
          int inst_id = rayQueryGetIntersectionInstanceId(rq, true);
          int prim_id = rayQueryGetIntersectionPrimitiveIndex(rq, true);
          float2 bary = rayQueryGetIntersectionBarycentrics(rq, true);

          rt_common::RTHitSurface surf = rt_common::rt_fetch_hit_surface(
              rt_bufs, inst_id, prim_id, bary, orig, dir, hit_t, rough);
          if (bounce == 0) {
            first_hit_pos = surf.P;
            first_hit_n = surf.N_geom;
          }

          /* Mixed mode: reuse validated previous-frame screen radiance for visible front-facing
           * non-mirror hits (captures full EEVEE shading/SSS/GI/AO without broken linear
           * screen-march slicing). Back-facing, occluded, and off-screen hits fall back cleanly
           * to exact HW ray shading below. */
          if (bounce == 0 && valid_feedback &&
              !(surf.metallic > 0.75f && surf.roughness < 0.15f))
          {
            const float3 V_hit_cam = view.is_perspective() ?
                                         safe_normalize(view.position() - surf.P) :
                                         view.forward();
            if (dot(surf.N_geom, V_hit_cam) > 0.15f) {
              int2 fb_px = int2(0);
              if (try_reproject_screen_rt(view,
                                          srt.depth_tx,
                                          srt.prepass_normal_tx,
                                          full_sz,
                                          surf.P,
                                          surf.N_geom,
                                          fb_px))
              {
                const float4 prev_clip = srt.rtr.history_persmat * float4(surf.P, 1.0f);
                if (prev_clip.w > 1e-4f) {
                  const float2 suv = (float2(fb_px) + 0.5f) / float2(full_sz);
                  const float2 puv = (prev_clip.xy / prev_clip.w) * 0.5f + 0.5f;
                  if (all(greaterThan(puv, float2(0.01f))) &&
                      all(lessThan(puv, float2(0.99f))) &&
                      all(lessThan(abs(puv - suv), float2(0.04f))))
                  {
                    float3 fb_col = textureLod(srt.feedback_tx, puv, 0.0f).rgb;
                    if (!any(isnan(fb_col)) && !any(isinf(fb_col))) {
                      const float em_luma = max(
                          max(surf.emission.r, surf.emission.g), surf.emission.b);
                      const float cap = (em_luma > 1e-3f) ? max(gi_clamp * 4.0f, 100.0f) :
                                                            gi_clamp;
                      float mc = max(max(fb_col.r, fb_col.g), fb_col.b);
                      if (mc > cap && cap > 0.0f) {
                        fb_col *= cap / mc;
                      }
                      sample_rad += throughput * max(fb_col, float3(0.0f));
                      break;
                    }
                  }
                }
              }
            }
          }

          const bool continue_spec_bounce = (bounce + 1 < max_bounces && surf.metallic > 0.5f &&
                                             surf.roughness < 0.2f);
          const bool use_rtao = (srt.rtr.config.w & RTR_FLAG_USE_RTAO) != 0;
          const bool use_rtgi = (srt.rtr.config.w & RTR_FLAG_USE_RTGI) != 0;
          const bool use_rtdi = (srt.rtr.config.w & RTR_FLAG_USE_RTDI) != 0;
          const int rtdi_em_count = srt.rtr.rtdi_config.x;
          const int rtdi_em_samples = clamp(srt.rtr.rtdi_config.y, 1, 4);
          const bool use_rtdi_emissive = (srt.rtr.config.w & RTR_FLAG_USE_RTDI_EMISSIVE) != 0 &&
                                         (rtdi_em_count > 0);
          const float rtdi_intensity = use_rtdi ? max(srt.rtr.rtdi_params.x, 0.0f) : 1.0f;
          const float rtdi_max_dist = max(srt.rtr.rtdi_params.y, 0.1f);
          const float rtdi_clamp = max(srt.rtr.rtdi_params.z, 1.0f);
          float hit_ao_vis = 1.0f;
          float hit_ao_direct = 0.0f;
          float hit_ao_spec = 0.0f;
          bool has_hit_gi = false;
          float3 hit_gi_rad = float3(0.0f);
          bool has_rtdi_diff = false;
          float3 rtdi_diff_rad = float3(0.0f);
          float3 em_direct_diff = float3(0.0f);
          float3 em_direct_spec = float3(0.0f);

          if (bounce == 0 && (use_rtao || use_rtgi || use_rtdi)) {
            int2 rp_px = int2(0);
            /* Screen-space RT texture reuse is strictly restricted to MIXED mode; PERFORMANCE and
             * QUALITY always trace pure world-space RTDI, RTAO, and RTGI rays inside reflections. */
            const bool allow_screen_rt = (mode == RTR_MODE_MIXED);
            const bool on_screen = allow_screen_rt &&
                                   try_reproject_screen_rt(view,
                                                           srt.depth_tx,
                                                           srt.prepass_normal_tx,
                                                           full_sz,
                                                           surf.P,
                                                           surf.N_geom,
                                                           rp_px);
            const float3 hit_orig = surf.P + surf.N_geom * eff_bias;
            const float hit_t_min = eff_bias * 0.25f;

            if (use_rtdi && on_screen && surf.metallic < 0.99f) {
              float4 rtdi_d = texelFetch(srt.rtdi_diff_tx, rp_px, 0);
              if (rtdi_d.a > 1e-4f && !any(isnan(rtdi_d.rgb)) && !any(isinf(rtdi_d.rgb))) {
                has_rtdi_diff = true;
                rtdi_diff_rad = max(rtdi_d.rgb, float3(0.0f));
              }
            }

            if (use_rtao) {
              hit_ao_direct = srt.rtr.rtao_params.w;
              hit_ao_spec = srt.rtr.rtgi_params.w;
              if (on_screen) {
                float2 ao_rg = clamp(
                    texelFetch(srt.rtao_tx, rp_px, 0).rg, float2(0.0f), float2(1.0f));
                /* Use micro_ao (.g) when RTGI is also active inside reflections to prevent AO^2. */
                hit_ao_vis = use_rtgi ? ao_rg.g : ao_rg.r;
              }
              else {
                float ao_max = max(srt.rtr.rtao_params.y, 1e-3f);
                if (use_rtgi) {
                  ao_max = clamp(ao_max * 0.08f, 0.015f, 0.20f);
                }
                float ao_pow = max(srt.rtr.rtao_params.z, 0.1f);
                float2 u_ao = hash2_pcg(tc, frame_idx * 97 + s * 13 + 7);
                float3 ao_dir = sample_cosine_hemisphere(u_ao, surf.N_shade);
                float ng_dot = dot(ao_dir, surf.N_geom);
                if (ng_dot < 0.05f) {
                  ao_dir = safe_normalize(ao_dir + surf.N_geom * (0.06f - ng_dot));
                }
                rayQuery ao_rq;
                rayQueryInitialize(ao_rq,
                                   srt.scene_tlas,
                                   ray_flags,
                                   RT_INSTANCE_MASK_AO,
                                   hit_orig,
                                   hit_t_min,
                                   ao_dir,
                                   ao_max);
                int ao_skips = 0;
                while (rayQueryProceed(ao_rq)) {
                  if (rayQueryGetIntersectionType(ao_rq, false) ==
                      gpu_RayQueryCandidateIntersectionTriangle)
                  {
                    if (rt_common::rt_candidate_alpha_pass(
                            rt_bufs,
                            rayQueryGetIntersectionInstanceId(ao_rq, false),
                            rayQueryGetIntersectionPrimitiveIndex(ao_rq, false),
                            rayQueryGetIntersectionBarycentrics(ao_rq, false),
                            hit_orig,
                            ao_dir,
                            rayQueryGetIntersectionT(ao_rq, false)))
                    {
                      rayQueryConfirmIntersection(ao_rq);
                    }
                    else if (++ao_skips >= 32) {
                      break;
                    }
                  }
                }
                float ao_raw = 1.0f;
                if (rayQueryGetIntersectionType(ao_rq, true) !=
                    gpu_RayQueryCommittedIntersectionNone)
                {
                  float ao_t = clamp(rayQueryGetIntersectionT(ao_rq, true), 0.0f, ao_max);
                  ao_raw = 1.0f - pow(clamp(1.0f - ao_t / ao_max, 0.0f, 1.0f), ao_pow);
                }
                hit_ao_vis = apply_ao_intensity(ao_raw, srt.rtr.rtao_params.x);
              }
            }

            if (use_rtgi && surf.metallic < 0.99f) {
              if (on_screen) {
                float4 gi_s = texelFetch(srt.rtgi_tx, rp_px, 0);
                if (gi_s.a > 1e-4f) {
                  has_hit_gi = true;
                  hit_gi_rad = max(gi_s.rgb, float3(0.0f));
                }
              }
              if (!has_hit_gi) {
                float gi_max = max(srt.rtr.rtgi_params.y, 0.1f);
                float gi_amb = max(srt.rtr.rtgi_params.z, 0.0f);
                float2 u_gi = hash2_pcg(tc, frame_idx * 131 + s * 29 + 41);
                float3 gi_dir = sample_cosine_hemisphere(u_gi, surf.N_shade);
                float ng_dot = dot(gi_dir, surf.N_geom);
                if (ng_dot < 0.05f) {
                  gi_dir = safe_normalize(gi_dir + surf.N_geom * (0.06f - ng_dot));
                }
                rayQuery gi_rq;
                rayQueryInitialize(
                    gi_rq, srt.scene_tlas, ray_flags, 0xFFu, hit_orig, hit_t_min, gi_dir, gi_max);
                int gi_skips = 0;
                while (rayQueryProceed(gi_rq)) {
                  if (rayQueryGetIntersectionType(gi_rq, false) ==
                      gpu_RayQueryCandidateIntersectionTriangle)
                  {
                    if (rt_common::rt_candidate_alpha_pass(
                            rt_bufs,
                            rayQueryGetIntersectionInstanceId(gi_rq, false),
                            rayQueryGetIntersectionPrimitiveIndex(gi_rq, false),
                            rayQueryGetIntersectionBarycentrics(gi_rq, false),
                            hit_orig,
                            gi_dir,
                            rayQueryGetIntersectionT(gi_rq, false)))
                    {
                      rayQueryConfirmIntersection(gi_rq);
                    }
                    else if (++gi_skips >= 32) {
                      break;
                    }
                  }
                }
                float3 gi_val = float3(0.0f);
                if (rayQueryGetIntersectionType(gi_rq, true) !=
                    gpu_RayQueryCommittedIntersectionNone)
                {
                  float gi_t = rayQueryGetIntersectionT(gi_rq, true);
                  rt_common::RTHitSurface gi_surf = rt_common::rt_fetch_hit_surface(
                      rt_bufs,
                      rayQueryGetIntersectionInstanceId(gi_rq, true),
                      rayQueryGetIntersectionPrimitiveIndex(gi_rq, true),
                      rayQueryGetIntersectionBarycentrics(gi_rq, true),
                      hit_orig,
                      gi_dir,
                      gi_t,
                      0.65f);
                  float3 gi_em_d = float3(0.0f);
                  if (use_rtdi_emissive && rtdi_intensity > 1e-4f) {
                    /* Match RTGI_FLAG_SKIP_BOUNCE0_EMISSIVE: avoid double-counting bounce-0
                     * emissive while still injecting 2nd-bounce emissive illumination via CDF. */
                    gi_surf.emission = float3(0.0f);
                    float3 gi_em_s_unused = float3(0.0f);
                    rt_common::rt_eval_emissive_tri_direct(
                        srt.scene_tlas,
                        rt_bufs,
                        et_buf,
                        rtdi_em_count,
                        1,
                        gi_surf,
                        gi_surf.P + gi_surf.N_geom * eff_bias,
                        -gi_dir,
                        eff_bias,
                        min(gi_max, rtdi_max_dist),
                        srt.rtr.rtdi_params.w,
                        rtdi_clamp,
                        ray_flags,
                        true,
                        false,
                        tc,
                        frame_idx * 211 + s * 47 + 31,
                        gi_em_d,
                        gi_em_s_unused);
                    gi_em_d *= rtdi_intensity;
                  }
                  float gi_cloud_vis = rtr_sample_cloud_shadow(
                      srt.ve, srt.cloud_shadow_tx, gi_surf.P);
                  gi_val = rt_common::rt_eval_hit_lights_ext(srt.scene_tlas,
                                                             rt_bufs,
                                                             lights,
                                                             spheres,
                                                             volumes,
                                                             gi_surf,
                                                             -gi_dir,
                                                             eff_bias,
                                                             gi_max,
                                                             gi_clamp,
                                                             gi_amb,
                                                             true,
                                                             false,
                                                             1.0f,
                                                             0.0f,
                                                             0.0f,
                                                             false,
                                                             float3(0.0f),
                                                             false,
                                                             float3(0.0f),
                                                             rtdi_intensity,
                                                             gi_em_d,
                                                             float3(0.0f),
                                                             gi_cloud_vis);
                }
                else {
                  SphericalHarmonicL1<float4> gi_vol_sh = volumes.sample_probe_no_dithered(
                      hit_orig, -gi_dir, surf.N_geom);
                  if (gi_clamp > 0.0f) {
                    gi_vol_sh = spherical_harmonics::clamp_energy(gi_vol_sh, gi_clamp);
                  }
                  gi_val = rt_common::rt_sample_probe_env(
                      spheres, gi_vol_sh, hit_orig, gi_dir, 0.7f);
                }
                has_hit_gi = true;
                hit_gi_rad = max(gi_val, float3(0.0f)) * max(srt.rtr.rtgi_params.x, 0.0f);
              }
            }
          }

          if (use_rtdi_emissive && rtdi_intensity > 1e-4f) {
            const bool need_em_diff = !has_rtdi_diff && (surf.metallic < 0.99f);
            const bool need_em_spec = !continue_spec_bounce && (surf.roughness < 0.75f);
            if (need_em_diff || need_em_spec) {
              const int n_em = need_em_diff ? ((bounce == 0) ? rtdi_em_samples : 1) : 1;
              rt_common::rt_eval_emissive_tri_direct(
                  srt.scene_tlas,
                  rt_bufs,
                  et_buf,
                  rtdi_em_count,
                  n_em,
                  surf,
                  surf.P + surf.N_geom * eff_bias,
                  -dir,
                  eff_bias,
                  min(max_len, rtdi_max_dist),
                  srt.rtr.rtdi_params.w,
                  rtdi_clamp,
                  ray_flags,
                  need_em_diff,
                  need_em_spec,
                  tc,
                  frame_idx * 179 + s * 59 + bounce * 17 + 11,
                  em_direct_diff,
                  em_direct_spec);
              em_direct_diff *= rtdi_intensity;
              em_direct_spec *= rtdi_intensity;
            }
          }

          float hit_cloud_vis = rtr_sample_cloud_shadow(srt.ve, srt.cloud_shadow_tx, surf.P);
          float3 hit_col = rt_common::rt_eval_hit_lights_ext(srt.scene_tlas,
                                                             rt_bufs,
                                                             lights,
                                                             spheres,
                                                             volumes,
                                                             surf,
                                                             -dir,
                                                             eff_bias,
                                                             max_len,
                                                             gi_clamp,
                                                             ambient_dimmer,
                                                             false,
                                                             !continue_spec_bounce,
                                                             hit_ao_vis,
                                                             hit_ao_direct,
                                                             hit_ao_spec,
                                                             has_hit_gi,
                                                             hit_gi_rad,
                                                             has_rtdi_diff,
                                                             rtdi_diff_rad,
                                                             rtdi_intensity,
                                                             em_direct_diff,
                                                             em_direct_spec,
                                                             hit_cloud_vis);
          sample_rad += throughput * hit_col;

          /* Multi-bounce specular continuation only on smooth metals/mirrors in Quality mode. */
          if (continue_spec_bounce) {
            throughput *= surf.albedo;
            orig = surf.P + surf.N_geom * eff_bias;
            dir = reflect(dir, surf.N_shade);
          }
          else {
            break;
          }
        }
        else {
          SphericalHarmonicL1<float4> miss_vol_sh = volumes.sample_probe_no_dithered(
              orig, (bounce == 0) ? V : -dir, (bounce == 0) ? N_geom : dir);
          if (gi_clamp > 0.0f) {
            miss_vol_sh = spherical_harmonics::clamp_energy(miss_vol_sh, gi_clamp);
          }
          sample_rad += throughput *
                        rt_common::rt_sample_probe_env(spheres, miss_vol_sh, orig, dir, rough);
          break;
        }
#else
        SphericalHarmonicL1<float4> miss_vol_sh = volumes.sample_probe_no_dithered(
            orig, (bounce == 0) ? V : -dir, (bounce == 0) ? N_geom : dir);
        if (gi_clamp > 0.0f) {
          miss_vol_sh = spherical_harmonics::clamp_energy(miss_vol_sh, gi_clamp);
        }
        sample_rad += throughput *
                      rt_common::rt_sample_probe_env(spheres, miss_vol_sh, orig, dir, rough);
        break;
#endif
      }
      if (direct_fade > 1e-4f) {
        float light_t = 0.0f;
        float3 light_rad = float3(0.0f);
        if (rt_common::rt_intersect_lights(
                lights, first_orig, first_dir, first_hit_geom, first_hit_t, light_t, light_rad))
        {
          if (!first_hit_geom && light_t >= 9.9e5f) {
            /* Attenuate reflected SUN disc by Expanse cloud transmittance so clouds occlude
             * solar glare in mirrors & puddles. */
            float cloud_T = rtr_sample_cloud_sun_transmittance(
                srt.ve, srt.cloud_refl_tx, first_dir);
            light_rad *= cloud_T;
          }
          /* Cap glossy/rough direct light-disc hits to prevent Dirac fireflies in SVGF. */
          if (rough > 0.04f) {
            const float light_cap = max(
                gi_clamp * mix(4.0f, 0.8f, smoothstep(0.04f, 0.35f, rough)), 4.0f);
            const float lmax = max(max(light_rad.r, light_rad.g), light_rad.b);
            if (lmax > light_cap) {
              light_rad *= light_cap / lmax;
            }
          }
          sample_rad = mix(sample_rad, light_rad, direct_fade);
          if (direct_fade > 0.5f) {
            first_hit_t = min(light_t, max_len);
          }
        }
      }
    }

    rad_sum += sample_rad;
    dist_sum += first_hit_t;
    if (do_restir_px) {
      float3 clean_s = any(isnan(sample_rad)) || any(isinf(sample_rad)) ?
                           float3(0.0f) :
                           max(sample_rad, float3(0.0f));
      float w_s = rtr_luma(clean_s);
      ris_w_sum += w_s;
      float u_pick = hash2_pcg(tc, frame_idx * 113 + s * 43 + 9).x;
      if (s == 0 || (w_s > 0.0f && u_pick * ris_w_sum <= w_s)) {
        sel_pos = first_hit_pos;
        sel_n = first_hit_n;
        sel_rad = clean_s;
        sel_dir = R;
        sel_hit_t = first_hit_geom ? first_hit_t : -max_len;
      }
    }
  }

  float3 out_rad = rad_sum / float(sample_count);
  float avg_hit_t = dist_sum / float(sample_count);
  out_rad = any(isnan(out_rad)) || any(isinf(out_rad)) ? float3(0.0f) : max(out_rad, float3(0.0f));
  imageStoreFast(srt.raw_rtr_img, tc, float4(out_rad, avg_hit_t));
  imageStoreFast(srt.raw_weight_img, tc, float4(rough_w, rough, 0.0f, 0.0f));

  if (use_restir) {
    if (!do_restir_px) {
      /* Sharp mirrors (<0.06 roughness) stay untouched 1:1 with zero reservoir distortion. */
      imageStoreFast(srt.tmp_res_pos_img, tc, float4(0.0f));
      imageStoreFast(srt.tmp_res_rad_img, tc, float4(0.0f));
      imageStoreFast(srt.tmp_res_meta_img, tc, float4(0.0f));
    }
    else {
      float sel_phat = rtr_target_pdf(sel_rad, N_shade, V, sel_dir, rough);
      float sel_W = (sel_phat > 1e-7f) ? ((ris_w_sum / float(sample_count)) / sel_phat) : 0.0f;
      float sel_M = 1.0f;

      const bool is_static_r = (srt.rtr.config.w & RTR_FLAG_STATIC_CAMERA) != 0;
      const bool is_dyn_r = (srt.rtr.config.w & RTR_FLAG_SCENE_DYNAMIC) != 0;
      const float m_cap_r = is_dyn_r ? 6.0f : (is_static_r ? 16.0f : 10.0f);
      const float w_phat_cap_r = max(gi_clamp * 2.0f, 50.0f);
      sel_W = min(sel_W, 40.0f);
      if (sel_phat > 1e-7f && sel_phat * sel_W > w_phat_cap_r) {
        sel_W = w_phat_cap_r / sel_phat;
      }

      if ((srt.rtr.config.w & RTR_FLAG_RESTIR_VALID_HIST) != 0) {
        float2 prev_uv = uv;
        bool valid_prev = false;
        if (is_static_r && !is_dyn_r) {
          valid_prev = true;
        }
        else {
          const float4 vel = texelFetch(srt.vector_tx, pc, 0);
          if (vel.x != VELOCITY_INVALID && abs(vel.x) < 16.0f && abs(vel.y) < 16.0f) {
            prev_uv = uv + vel.xy * 100.0f;
            valid_prev = all(greaterThanEqual(prev_uv, float2(0.0f))) &&
                         all(lessThan(prev_uv, float2(1.0f)));
          }
          if (!valid_prev) {
            float4 prev_clip = srt.rtr.history_persmat * float4(P, 1.0f);
            if (prev_clip.w > 1e-5f) {
              prev_uv = (prev_clip.xy / prev_clip.w) * 0.5f + 0.5f;
              valid_prev = all(greaterThanEqual(prev_uv, float2(0.0f))) &&
                           all(lessThan(prev_uv, float2(1.0f)));
            }
          }
        }
        if (valid_prev) {
          int2 base_prev = int2(floor(prev_uv * float2(trace_sz) - 0.5f));
          int2 best_prev = clamp_px(int2(prev_uv * float2(trace_sz)), trace_sz);
          float best_score = 1e9f;
          bool found_tap = false;
          for (int ty = 0; ty <= 1; ty++) {
            for (int tx = 0; tx <= 1; tx++) {
              int2 tap = clamp_px(base_prev + int2(tx, ty), trace_sz);
              float4 tpm = texelFetch(srt.prev_res_meta_tx, tap, 0);
              if (tpm.y <= 0.5f) {
                continue;
              }
              float rel_z = abs(tpm.z - lin_z) / max(lin_z, 0.05f);
              float3 tpN = rt_common::oct_to_dir(
                  rt_common::unpack_oct_snorm16(floatBitsToUint(tpm.w)));
              float nd = dot(N_geom, tpN);
              if (rel_z < 0.04f && nd > 0.90f) {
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
            float4 pm = texelFetch(srt.prev_res_meta_tx, best_prev, 0);
            float prev_W = min(pm.x, 40.0f);
            float prev_M = min(pm.y, m_cap_r);
            float4 pp = texelFetch(srt.prev_res_pos_tx, best_prev, 0);
            float4 pr = texelFetch(srt.prev_res_rad_tx, best_prev, 0);
            float3 p_dir = safe_normalize(pp.xyz - P);
            float p_phat = (dot(N_geom, p_dir) > 0.02f) ?
                               rtr_target_pdf(pr.rgb, N_shade, V, p_dir, rough) :
                               0.0f;
            float m_cur = sel_M / (sel_M + prev_M);
            float m_prev = prev_M / (sel_M + prev_M);
            float w_cur = m_cur * sel_phat * sel_W;
            float w_prev = (p_phat > 1e-7f && prev_W > 0.0f) ? (m_prev * p_phat * prev_W) : 0.0f;
            float w_tot = w_cur + w_prev;
            float u_t = hash2_pcg(tc, frame_idx * 239 + 23).x;
            if (w_prev > 0.0f && u_t * w_tot <= w_prev) {
              sel_pos = pp.xyz;
              sel_n = rt_common::oct_to_dir(
                  rt_common::unpack_oct_snorm16(floatBitsToUint(pp.w)));
              sel_rad = max(pr.rgb, float3(0.0f));
              sel_dir = p_dir;
              sel_hit_t = pr.a;
              sel_phat = p_phat;
            }
            sel_W = (sel_phat > 1e-7f) ? min(w_tot / sel_phat, 40.0f) : 0.0f;
            if (sel_phat > 1e-7f && sel_phat * sel_W > w_phat_cap_r) {
              sel_W = w_phat_cap_r / sel_phat;
            }
            sel_M = min(sel_M + prev_M, m_cap_r);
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
  }
}

[[compute, local_size(8, 8)]]
void rtr_restir_spatial_comp([[resource_table]] const RestirSpatialResources &srt,
                             [[resource_table]] const rt_common::RTSceneBuffers &rt_bufs,
                             [[resource_table]] const ::gbuffer::Reader &gbuf_reader,
                             [[resource_table]] const draw::View &views,
                             [[global_invocation_id]] const uint3 global_id)
{
  const int2 trace_sz = srt.rtr.screen.xy;
  const int2 full_sz = srt.rtr.screen.zw;
  const int2 tc = int2(global_id.xy) + int2(0, srt.band_y);
  if (tc.x >= trace_sz.x || tc.y >= trace_sz.y) {
    return;
  }

  float2 wr = texelFetch(srt.raw_weight_tx, tc, 0).rg;
  const float rough = wr.g;
  if (wr.r <= 1e-4f || rough < 0.06f) {
    /* Sharp mirrors (<0.06) and invalid pixels keep exact raw_rtr_img untouched. */
    imageStoreFast(srt.out_res_pos_img, tc, float4(0.0f));
    imageStoreFast(srt.out_res_rad_img, tc, float4(0.0f));
    imageStoreFast(srt.out_res_meta_img, tc, float4(0.0f));
    return;
  }

  const int res_scale = max(srt.rtr.extra.x, 1);
  const int frame_idx = srt.rtr.config.z;
  const int2 sub_off = (res_scale > 1) ? int2(frame_idx & 1, (frame_idx >> 1) & 1) : int2(0);
  const int2 pc = clamp_px(tc * res_scale + sub_off, full_sz);

  const float d_std = load_d_std(srt.depth_tx, pc, full_sz);
  float3 N_shade;
  float r_chk;
  if (is_sky(d_std) || !fetch_reflection_closure(gbuf_reader, pc, N_shade, r_chk)) {
    imageStoreFast(srt.out_res_pos_img, tc, float4(0.0f));
    imageStoreFast(srt.out_res_rad_img, tc, float4(0.0f));
    imageStoreFast(srt.out_res_meta_img, tc, float4(0.0f));
    return;
  }

  const ViewMatrices view = views.get(0);
  const float2 uv = (float2(pc) + 0.5f) / float2(full_sz);
  const float3 P = view.point_screen_to_world(float3(uv, d_std));
  const float3 V = view.is_perspective() ? safe_normalize(view.position() - P) : view.forward();
  const float lin_z = rt_common::fast_linear_z(view, d_std);

  float3 N_geom = load_geom_normal(srt.prepass_normal_tx, pc, full_sz);
  if (dot(N_geom, V) < 0.0f) {
    N_geom = -N_geom;
  }
  if (dot(N_shade, N_geom) < 0.0f) {
    N_shade = N_geom;
  }

  const float max_len = max(srt.rtr.params0.z, 0.1f);
  const float gi_clamp = max(srt.rtr.params0.w, 0.5f);
  const float normal_bias = srt.rtr.params1.y;
  const bool cull_back = (srt.rtr.config.w & RTR_FLAG_CULL_BACKFACES) != 0;
  const uint ray_flags = cull_back ? gpu_RayFlagsCullBackFacingTriangles : 0u;
  const float cam_dist = view.is_perspective() ? length(view.position() - P) :
                                                 (2.0f / max(abs(view.winmat[0][0]), 1e-4f));
  const float disp_vg_bias = max(texelFetch(srt.prepass_normal_tx, pc, 0).a, 0.0f);
  const float eff_bias = max(normal_bias, cam_dist * 3.0e-4f);
  const float3 P_orig = P + N_geom * (eff_bias + disp_vg_bias);

  float4 c_pos = texelFetch(srt.tmp_res_pos_tx, tc, 0);
  float4 c_rad = texelFetch(srt.tmp_res_rad_tx, tc, 0);
  float4 c_meta = texelFetch(srt.tmp_res_meta_tx, tc, 0);
  float3 c_hit_n = rt_common::oct_to_dir(
      rt_common::unpack_oct_snorm16(floatBitsToUint(c_pos.w)));
  bool c_miss = (c_rad.a < 0.0f);
  float3 c_dir = safe_normalize(c_pos.xyz - P);
  float c_phat = (dot(N_geom, c_dir) > 0.02f) ?
                     rtr_target_pdf(c_rad.rgb, N_shade, V, c_dir, rough) :
                     0.0f;
  float c_W = c_meta.x;
  float c_M = max(c_meta.y, 1.0f);

  const float2 disk4[4] = {
      float2(0.85f, 0.35f),
      float2(-0.35f, 0.85f),
      float2(-0.85f, -0.35f),
      float2(0.35f, -0.85f),
  };
  float2 hu = hash2_pcg(tc, frame_idx * 359 + 67);
  float ang = hu.x * 6.28318530718f;
  float ca = cos(ang);
  float sa = sin(ang);
  float rad_px = mix(4.0f, 13.0f, clamp(rough * 1.4f, 0.0f, 1.0f)) * mix(0.6f, 1.0f, hu.y);

  const bool is_static_sp = (srt.rtr.config.w & RTR_FLAG_STATIC_CAMERA) != 0;
  const bool is_dyn_sp = (srt.rtr.config.w & RTR_FLAG_SCENE_DYNAMIC) != 0;
  const float m_cap_sp = is_dyn_sp ? 6.0f : (is_static_sp ? 16.0f : 10.0f);
  const float w_phat_cap_sp = max(gi_clamp * 2.0f, 50.0f);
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
    int2 ntc = clamp_px(tc + int2(round(rot)), trace_sz);
    if (ntc.x == tc.x && ntc.y == tc.y) {
      continue;
    }
    float2 nwr = texelFetch(srt.raw_weight_tx, ntc, 0).rg;
    if (nwr.r <= 1e-4f || nwr.g < 0.06f || abs(nwr.g - rough) > 0.08f) {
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
    int2 npc = clamp_px(ntc * res_scale + sub_off, full_sz);
    float nd_std = load_d_std(srt.depth_tx, npc, full_sz);
    if (is_sky(nd_std)) {
      continue;
    }
    float2 nuv = (float2(npc) + 0.5f) / float2(full_sz);
    float3 nP = view.point_screen_to_world(float3(nuv, nd_std));
    if (abs(dot(nP - P, N_geom)) > max(lin_z * 0.02f, 0.015f)) {
      continue;
    }
    nb_P[K_valid] = nP;
    nb_N[K_valid] = nN;
    nb_rough[K_valid] = nwr.g;
    nb_pos[K_valid] = texelFetch(srt.tmp_res_pos_tx, ntc, 0);
    nb_rad[K_valid] = texelFetch(srt.tmp_res_rad_tx, ntc, 0);
    nb_meta[K_valid] = nm;
    K_valid++;
  }

  float3 out_pos = c_pos.xyz;
  float3 out_hit_n = c_hit_n;
  float3 out_rad = max(c_rad.rgb, float3(0.0f));
  float out_hit_t = c_rad.a;
  float3 out_dir = c_dir;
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
      float n_W = min(nb_meta[i].x, 40.0f);
      float n_M = min(nb_meta[i].y, m_cap_sp);
      float3 nP = nb_P[i];
      float3 nN = nb_N[i];
      float nR = nb_rough[i];
      float3 nV = view.is_perspective() ? safe_normalize(view.position() - nP) : view.forward();
      m_sum_out += n_M;

      /* Center sample y_c evaluated at neighbor i for Pairwise MIS. */
      float p_n_yc = 0.0f;
      if (c_phat > 1e-7f) {
        if (c_miss) {
          p_n_yc = (dot(nN, c_dir) > 0.02f) ? rtr_target_pdf(c_rad.rgb, nN, nV, c_dir, nR) : 0.0f;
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
              p_n_yc = rtr_target_pdf(c_rad.rgb, nN, nV, dn, nR) * J_cn;
            }
          }
        }
      }
      float m_ci = inv_K * ((Mc_share * c_phat) / max(Mc_share * c_phat + n_M * p_n_yc, 1e-7f));
      m_c_sum += m_ci;

      /* Neighbor sample y_i shifted to center pixel with exact Jacobian J_{i->c}. */
      bool n_miss = (nb_rad[i].a < 0.0f);
      float3 n_hpos = nb_pos[i].xyz;
      float3 n_hn = rt_common::oct_to_dir(
          rt_common::unpack_oct_snorm16(floatBitsToUint(nb_pos[i].w)));
      float3 n_rad_c = max(nb_rad[i].rgb, float3(0.0f));
      if (n_W > 0.0f && rtr_luma(n_rad_c) > 1e-7f) {
        float3 dir_n = safe_normalize(n_hpos - nP);
        float p_n_yi = (dot(nN, dir_n) > 0.02f) ? rtr_target_pdf(n_rad_c, nN, nV, dir_n, nR) : 0.0f;
        float J_nc = 0.0f;
        float3 dir_c = dir_n;
        float new_dist = max_len;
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
        float p_c_yi = (J_nc > 0.0f && dot(N_geom, dir_c) > 0.02f) ?
                           (rtr_target_pdf(n_rad_c, N_shade, V, dir_c, rough) * J_nc) :
                           0.0f;
        if (p_c_yi > 1e-7f && p_n_yi > 1e-7f) {
          float m_i = inv_K * ((n_M * p_n_yi) / max(n_M * p_n_yi + Mc_share * p_c_yi, 1e-7f));
          float w_i = m_i * p_c_yi * n_W;
          w_sum += w_i;
          float u_s = hash2_pcg(tc, frame_idx * 457 + i * 41 + 19).x;
          if (u_s * w_sum <= w_i) {
            out_pos = n_hpos;
            out_hit_n = n_hn;
            out_rad = n_rad_c;
            out_hit_t = n_miss ? -max_len : new_dist;
            out_dir = dir_c;
            out_phat = rtr_target_pdf(n_rad_c, N_shade, V, dir_c, rough);
            from_neighbor = true;
          }
        }
      }
    }

    if (c_W > 0.0f && c_phat > 1e-7f) {
      float w_c = m_c_sum * c_phat * c_W;
      w_sum += w_c;
      float u_c = hash2_pcg(tc, frame_idx * 467 + 91).x;
      if (u_c * w_sum <= w_c) {
        out_pos = c_pos.xyz;
        out_hit_n = c_hit_n;
        out_rad = max(c_rad.rgb, float3(0.0f));
        out_hit_t = c_rad.a;
        out_dir = c_dir;
        out_phat = c_phat;
        from_neighbor = false;
      }
    }
    out_W = (out_phat > 1e-7f) ? min(w_sum / out_phat, 40.0f) : 0.0f;
    if (out_phat > 1e-7f && out_phat * out_W > w_phat_cap_sp) {
      out_W = w_phat_cap_sp / out_phat;
    }
    out_M = min(m_sum_out, m_cap_sp);
  }

  /* Visibility validation when winning reflection sample came from a spatial neighbor. */
  if (from_neighbor && out_W > 0.0f) {
    bool out_miss = (out_hit_t < 0.0f);
    float t_max = max_len;
    if (!out_miss) {
      float dist = length(out_pos - P_orig);
      t_max = max(dist - eff_bias * 3.0f, eff_bias * 0.25f);
    }
    if (!rtr_trace_visibility(
            srt.scene_tlas, rt_bufs, ray_flags, P_orig, eff_bias * 0.25f, out_dir, t_max))
    {
      out_W = 0.0f;
    }
  }

  imageStoreFast(
      srt.out_res_pos_img,
      tc,
      float4(out_pos, uintBitsToFloat(rt_common::pack_oct_snorm16_gpu(out_hit_n))));
  imageStoreFast(srt.out_res_rad_img, tc, float4(out_rad, out_hit_t));
  imageStoreFast(
      srt.out_res_meta_img,
      tc,
      float4(out_W, out_M, lin_z, uintBitsToFloat(rt_common::pack_oct_snorm16_gpu(N_geom))));

  float3 final_rad = out_rad * (rtr_ggx_vndf_pdf(N_shade, V, out_dir, rough) * out_W);
  const float em_cap = max(gi_clamp * 32.0f, 1000.0f);
  float mc = max(max(final_rad.r, final_rad.g), final_rad.b);
  if (mc > em_cap) {
    final_rad *= em_cap / mc;
  }
  final_rad = any(isnan(final_rad)) || any(isinf(final_rad)) ? float3(0.0f) :
                                                               max(final_rad, float3(0.0f));
  float final_t = (out_hit_t < 0.0f) ? max_len : out_hit_t;
  imageStoreFast(srt.raw_rtr_img, tc, float4(final_rad, final_t));
}

[[compute, local_size(8, 8)]]
void rtr_temporal_comp([[resource_table]] const TemporalResources &srt,
                       [[resource_table]] const draw::View &views,
                       [[global_invocation_id]] const uint3 global_id)
{
  const int2 trace_sz = srt.rtr.screen.xy;
  const int2 full_sz = srt.rtr.screen.zw;
  const int2 pc = int2(global_id.xy);
  if (pc.x >= full_sz.x || pc.y >= full_sz.y) {
    return;
  }

  const int flags = srt.rtr.config.w;
  const bool write_depth = (flags & RTR_FLAG_WRITE_LIN_DEPTH) != 0;
  const bool write_temp = (flags & RTR_FLAG_TEMPORAL) != 0;
  const float d_std = load_d_std(srt.depth_tx, pc, full_sz);
  if (is_sky(d_std)) {
    if (write_temp) {
      imageStoreFast(srt.accum_rtr_img, pc, float4(0.0f, 0.0f, 0.0f, -1.0f));
      imageStoreFast(srt.out_moments_img, pc, float4(0.0f));
    }
    imageStoreFast(srt.init_svgf_img, pc, float4(0.0f, 0.0f, 0.0f, -1.0f));
    imageStoreFast(srt.init_var_img, pc, float4(0.0f));
    if (write_depth) {
      imageStoreFast(srt.out_lin_depth_img, pc, float4(1e6f, 0.0f, 0.0f, 0.0f));
    }
    return;
  }

  const ViewMatrices view = views.get(0);
  const float2 uv = (float2(pc) + 0.5f) / float2(full_sz);
  const float lin_z = rt_common::fast_linear_z(view, d_std);
  const float3 N0 = load_geom_normal(srt.prepass_normal_tx, pc, full_sz);
  if (write_depth) {
    imageStoreFast(srt.out_lin_depth_img, pc, rt_common::svgf_pack_depth_normal(lin_z, N0));
  }

  const int res_scale = max(srt.rtr.extra.x, 1);
  const int frame_idx = srt.rtr.config.z;
  const int2 sub_off = (res_scale > 1) ? int2(frame_idx & 1, (frame_idx >> 1) & 1) : int2(0);
  const int2 base_tc = clamp_px(pc / res_scale, trace_sz);
  float4 cur = texelFetch(srt.raw_rtr_tx, base_tc, 0);
  const float cur_rough = texelFetch(srt.raw_weight_tx, base_tc, 0).g;

  const bool use_temporal = (flags & RTR_FLAG_TEMPORAL) != 0 &&
                            (flags & RTR_FLAG_VALID_HISTORY) != 0 && cur.w >= 0.0f;
  const bool do_denoise = (flags & RTR_FLAG_DENOISE) != 0;

  if (cur.w < 0.0f) {
    if (write_temp) {
      imageStoreFast(srt.accum_rtr_img, pc, cur);
      imageStoreFast(srt.out_moments_img, pc, float4(0.0f));
    }
    imageStoreFast(srt.init_svgf_img, pc, cur);
    imageStoreFast(srt.init_var_img, pc, float4(0.0f));
    return;
  }

  if (res_scale == 1 && !use_temporal && !do_denoise) {
    if (write_temp) {
      imageStoreFast(srt.accum_rtr_img, pc, cur);
      imageStoreFast(srt.out_moments_img, pc, float4(0.0f));
    }
    imageStoreFast(srt.init_svgf_img, pc, cur);
    imageStoreFast(srt.init_var_img, pc, float4(0.0f));
    return;
  }

  /* 3x3 bilateral upsample (when half-res) + YCoCg moments & coplanar firefly clamp for SVGF. */
  float4 sum = float4(0.0f);
  float sum_w = 0.0f;
  float lm1 = 0.0f;
  float lm2 = 0.0f;
  float lmwt = 0.0f;
  float3 ym1 = float3(0.0f);
  float3 ym2 = float3(0.0f);
  float ymwt = 0.0f;
  float nb_l_sum = 0.0f;
  float nb_l_max1 = 0.0f;
  float nb_l_max2 = 0.0f;
  int nb_plane_cnt = 0;
  for (int dy = -1; dy <= 1; dy++) {
    for (int dx = -1; dx <= 1; dx++) {
      int2 tc = clamp_px(base_tc + int2(dx, dy), trace_sz);
      float4 sv = texelFetch(srt.raw_rtr_tx, tc, 0);
      if (sv.w >= 0.0f) {
        int2 ref_pc = clamp_px(tc * res_scale + sub_off, full_sz);
        float nd = load_d_std(srt.depth_tx, ref_pc, full_sz);
        if (!is_sky(nd)) {
          float nz = rt_common::fast_linear_z(view, nd);
          float3 nN = load_geom_normal(srt.prepass_normal_tx, ref_pc, full_sz);
          float sr = texelFetch(srt.raw_weight_tx, tc, 0).g;
          float n_dot = dot(N0, nN);
          float w = exp(-abs(nz - lin_z) / max(lin_z * 0.05f, 1e-3f)) *
                    pow(max(n_dot, 0.0f), 8.0f) * exp(-abs(sr - cur_rough) * 8.0f);
          if (w > 1e-4f) {
            sum += sv * w;
            sum_w += w;
            float sl = rt_common::svgf_luma(sv.rgb);
            lm1 += sl * w;
            lm2 += sl * sl * w;
            lmwt += w;
            float co = sv.r - sv.b;
            float t_y = sv.b + co * 0.5f;
            float cg = sv.g - t_y;
            float3 ycc = float3(t_y + cg * 0.5f, co, cg);
            ym1 += ycc * w;
            ym2 += ycc * ycc * w;
            ymwt += w;
          }
          if (!(dx == 0 && dy == 0) && n_dot >= 0.90f && abs(sr - cur_rough) < 0.15f &&
              abs(nz - lin_z) < max(lin_z * 0.04f, 0.02f))
          {
            float sl = rt_common::svgf_luma(sv.rgb);
            nb_l_sum += sl;
            nb_plane_cnt++;
            if (sl > nb_l_max1) {
              nb_l_max2 = nb_l_max1;
              nb_l_max1 = sl;
            }
            else if (sl > nb_l_max2) {
              nb_l_max2 = sl;
            }
          }
        }
      }
    }
  }
  if (res_scale > 1 && sum_w > 1e-4f) {
    cur = sum / sum_w;
  }

  /* Same-plane 3x3 outlier firefly clamp for glossy metal before temporal/SVGF accumulation. */
  float cur_l = rt_common::svgf_luma(cur.rgb);
  const int prog_cnt = srt.rtr.extra.z;
  if (cur_rough > 0.035f && prog_cnt < 16 && nb_plane_cnt >= 3 && cur_l > 1e-4f) {
    const float nb_mean = nb_l_sum / float(nb_plane_cnt);
    const float ceil_l = max(nb_l_max2 * 1.4f + 0.08f, nb_mean * 2.4f + 0.12f);
    if (cur_l > ceil_l) {
      cur.rgb *= ceil_l / cur_l;
      cur_l = ceil_l;
    }
  }
  const float l_mean = (lmwt > 1e-5f) ? (lm1 / lmwt) : cur_l;
  const float var_spatial = max((lmwt > 1e-5f) ? (lm2 / lmwt - l_mean * l_mean) : 0.0f, 0.0f);

  float out_m1 = cur_l;
  float out_m2 = cur_l * cur_l;
  float hist_len = 1.0f;
  float init_var = (cur_rough <= 0.025f) ? 0.0f : max(var_spatial * 4.0f, 1e-3f);

  if (use_temporal) {
    const bool is_static = (flags & RTR_FLAG_STATIC_CAMERA) != 0;
    const bool is_dyn = (flags & RTR_FLAG_SCENE_DYNAMIC) != 0;
    const bool is_prog = (flags & RTR_FLAG_PROGRESSIVE) != 0 && !is_dyn;
    /* Strict hit-distance disocclusion ONLY for glossy/mirror surfaces; on rough surfaces ray hit
     * distance varies stochastically every frame and must not reject valid temporal history! */
    const float mirror_mask = 1.0f - smoothstep(0.05f, 0.25f, cur_rough);
    bool reproj_ok = false;
    float4 hist = float4(0.0f);
    float4 hmom = float4(0.0f);

    if (is_static && !is_dyn) {
      float2 prev_zn = texelFetch(srt.history_depth_tx, pc, 0).rg;
      if (rt_common::svgf_reproj_consistent(prev_zn, lin_z, N0, 0.05f, 0.88f)) {
        hist = texelFetch(srt.history_rtr_tx, pc, 0);
        hmom = texelFetch(srt.history_moments_tx, pc, 0);
        reproj_ok = (hist.w >= 0.0f && hmom.b > 0.5f);
      }
    }
    else {
      float2 prev_uv = uv;
      bool have_prev_uv = false;
      const float4 vel = texelFetch(srt.vector_tx, pc, 0);
      if (vel.x != VELOCITY_INVALID && abs(vel.x) < 16.0f && abs(vel.y) < 16.0f) {
        prev_uv = uv + vel.xy * 100.0f;
        have_prev_uv = all(greaterThanEqual(prev_uv, float2(0.0f))) &&
                       all(lessThan(prev_uv, float2(1.0f)));
      }
      if (!have_prev_uv) {
        const float3 P = view.point_screen_to_world(float3(uv, d_std));
        const float4 prev_clip = srt.rtr.history_persmat * float4(P, 1.0f);
        if (prev_clip.w > 1e-5f) {
          prev_uv = (prev_clip.xy / prev_clip.w) * 0.5f + 0.5f;
          have_prev_uv = all(greaterThanEqual(prev_uv, float2(0.0f))) &&
                         all(lessThan(prev_uv, float2(1.0f)));
        }
      }
      if (have_prev_uv) {
        const int2 prev_pc = clamp_px(int2(prev_uv * float2(full_sz)), full_sz);
        float2 prev_zn = texelFetch(srt.history_depth_tx, prev_pc, 0).rg;
        if (rt_common::svgf_reproj_consistent(prev_zn, lin_z, N0, 0.06f, 0.88f)) {
          hist = textureLod(srt.history_rtr_tx, prev_uv, 0.0f);
          hmom = textureLod(srt.history_moments_tx, prev_uv, 0.0f);
          reproj_ok = (hist.w >= 0.0f && hmom.b > 0.5f);
        }
      }
    }

    if (reproj_ok) {
      if (is_static && is_prog) {
        hist_len = min(hmom.b + 1.0f, 4096.0f);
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
        float max_hd = max(0.05f, max(cur.w, hist.w));
        float hd_diff = abs(cur.w - hist.w) / max_hd;
        float hit_conf = mix(
            1.0f, clamp(1.0f - (hd_diff - 0.1f) * (is_static ? 4.0f : 5.0f), 0.0f, 1.0f), mirror_mask);
        if (hit_conf > 0.15f) {
          hist_len = min(hmom.b * hit_conf + 1.0f, is_dyn ? 8.0f : 32.0f);
          float max_blend = clamp(srt.rtr.params1.z, 0.0f, is_static ? 0.94f : 0.90f) * hit_conf;
          float alpha_col = max(1.0f - max_blend, 1.0f / hist_len);
          float alpha_mom = max(0.2f, 1.0f / hist_len);
          float3 hist_rgb = hist.rgb;
          if (cur_rough > 0.035f && ymwt > 1e-5f) {
            float3 ymean = ym1 / ymwt;
            float3 yvar = max(ym2 / ymwt - ymean * ymean, float3(0.0f));
            float3 ysig = sqrt(yvar);
            float h_co = hist.r - hist.b;
            float h_ty = hist.b + h_co * 0.5f;
            float h_cg = hist.g - h_ty;
            float3 hycc = float3(h_ty + h_cg * 0.5f, h_co, h_cg);
            float gamma = is_static ? 3.0f : 2.0f;
            hycc = clamp(hycc, ymean - ysig * gamma, ymean + ysig * gamma);
            float ot = hycc.x - hycc.z * 0.5f;
            float og = hycc.z + ot;
            float ob = ot - hycc.y * 0.5f;
            hist_rgb = max(float3(ob + hycc.y, og, ob), float3(0.0f));
          }
          cur.rgb = mix(hist_rgb, cur.rgb, alpha_col);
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
    imageStoreFast(srt.accum_rtr_img, pc, cur);
    imageStoreFast(srt.out_moments_img, pc, float4(out_m1, out_m2, hist_len, init_var));
  }
  imageStoreFast(srt.init_svgf_img, pc, cur);
  imageStoreFast(srt.init_var_img, pc, float4(max(init_var, 0.0f), 0.0f, 0.0f, 0.0f));
}

[[compute, local_size(8, 8)]]
void rtr_spatial_comp([[resource_table]] const SpatialResources &srt,
                      [[global_invocation_id]] const uint3 global_id)
{
  const int2 trace_sz = srt.rtr.screen.xy;
  const int2 full_sz = srt.rtr.screen.zw;
  const int2 pc = int2(global_id.xy);
  if (pc.x >= full_sz.x || pc.y >= full_sz.y) {
    return;
  }

  const int flags = srt.rtr.config.w;
  const bool is_final = (flags & RTR_FLAG_FINAL_PASS) != 0;
  const float radius_param = srt.rtr.params1.x;
  const int step = srt.rtr.extra.w;
  const bool do_atrous = (flags & RTR_FLAG_DENOISE) != 0 && (radius_param > 1e-3f) && (step > 0);
  float2 zn0 = float2(0.0f);
  if (do_atrous) {
    zn0 = texelFetch(srt.lin_depth_tx, pc, 0).rg;
    if (rt_common::svgf_is_sky_zn(zn0)) {
      imageStoreFast(srt.out_rtr_img, pc, float4(0.0f, 0.0f, 0.0f, is_final ? 0.0f : -1.0f));
      if (!is_final) {
        imageStoreFast(srt.out_var_img, pc, float4(0.0f));
      }
      return;
    }
  }

  const int res_scale = max(srt.rtr.extra.x, 1);
  /* RG16F raw_weight_tx packs (weight, roughness) -> zero GBuffer reads in neighbor loop! */
  const float2 wr = texelFetch(srt.raw_weight_tx, clamp_px(pc / res_scale, trace_sz), 0).rg;
  const float weight = wr.x;
  const float rough = wr.y;
  const float4 center = texelFetch(srt.accum_rtr_tx, pc, 0);
  if (weight <= 1e-4f || center.w < 0.0f) {
    imageStoreFast(srt.out_rtr_img, pc, float4(0.0f, 0.0f, 0.0f, is_final ? 0.0f : -1.0f));
    if (!is_final) {
      imageStoreFast(srt.out_var_img, pc, float4(0.0f));
    }
    return;
  }

  float3 out_rgb = center.rgb;
  float out_var = do_atrous ? max(texelFetch(srt.src_var_tx, pc, 0).r, 0.0f) : 0.0f;

  if (is_final && !do_atrous && step == 0 && rough > 0.035f) {
    float nb_sum = 0.0f, nb_max1 = 0.0f, nb_max2 = 0.0f;
    int nb_cnt = 0;
    for (int dy = -1; dy <= 1; dy++) {
      for (int dx = -1; dx <= 1; dx++) {
        if (dx == 0 && dy == 0) {
          continue;
        }
        int2 sc = clamp_px(pc + int2(dx, dy), full_sz);
        float4 sv = texelFetch(srt.accum_rtr_tx, sc, 0);
        if (sv.w >= 0.0f) {
          float sl = rt_common::svgf_luma(sv.rgb);
          nb_sum += sl;
          nb_cnt++;
          if (sl > nb_max1) {
            nb_max2 = nb_max1;
            nb_max1 = sl;
          }
          else if (sl > nb_max2) {
            nb_max2 = sl;
          }
        }
      }
    }
    if (nb_cnt >= 3) {
      float cl = rt_common::svgf_luma(out_rgb);
      float ceil_l = max(nb_max2 * 1.4f + 0.08f, (nb_sum / float(nb_cnt)) * 2.4f + 0.12f);
      if (cl > ceil_l && cl > 1e-4f) {
        out_rgb *= ceil_l / cl;
      }
    }
  }

  if (do_atrous && rough > 0.025f) {
    const float lin_z = zn0.x;

    /* Contact hardening: keep mirror and close-contact reflections razor sharp while allowing
     * rough surfaces to gather full multi-pass SVGF support. */
    const float contact_fac = mix(
        clamp(center.w / max(0.001f, center.w + lin_z * 0.08f), 0.0f, 1.0f),
        1.0f,
        smoothstep(0.15f, 0.45f, rough));
    const float rough_fac = clamp(rough * 2.4f, 0.0f, 1.0f);
    const float max_step_allow = max(radius_param * 16.0f * contact_fac * rough_fac, 0.75f);

    if (float(step) <= max_step_allow * 1.25f) {
      /* 3x3 Gaussian variance pre-filter. */
      float var_sum = 0.0f;
      float var_wsum = 0.0f;
      for (int dy = -1; dy <= 1; dy++) {
        for (int dx = -1; dx <= 1; dx++) {
          int2 vc = clamp_px(pc + int2(dx, dy), full_sz);
          float kv = ((dx == 0) ? 1.0f : 0.5f) * ((dy == 0) ? 1.0f : 0.5f);
          float sv = max(texelFetch(srt.src_var_tx, vc, 0).r, 0.0f);
          var_sum += sv * kv;
          var_wsum += kv;
        }
      }
      const float var_filt = var_sum / max(var_wsum, 1e-5f);

      if (out_var > 1e-7f || var_filt > 1e-7f) {
        const float3 N0 = rt_common::svgf_unpack_normal_f32(zn0.y);
        const float z_xp = texelFetch(srt.lin_depth_tx, clamp_px(pc + int2(1, 0), full_sz), 0).r;
        const float z_xm = texelFetch(srt.lin_depth_tx, clamp_px(pc - int2(1, 0), full_sz), 0).r;
        const float z_yp = texelFetch(srt.lin_depth_tx, clamp_px(pc + int2(0, 1), full_sz), 0).r;
        const float z_ym = texelFetch(srt.lin_depth_tx, clamp_px(pc - int2(0, 1), full_sz), 0).r;
        const float2 grad_z = rt_common::svgf_depth_grad(lin_z, z_xp, z_xm, z_yp, z_ym);

        const bool is_prog = (flags & RTR_FLAG_PROGRESSIVE) != 0;
        const float prog_decay = is_prog ?
                                     (1.0f / sqrt(1.0f + float(max(srt.rtr.extra.z, 0)) * 0.30f)) :
                                     1.0f;
        const float phi_l = max(radius_param * 4.5f * mix(0.6f, 1.4f, rough_fac) * prog_decay,
                                0.05f);
        const float hd_relax = mix(0.35f, 6.0f, smoothstep(0.05f, 0.35f, rough));
        const float l0 = rt_common::svgf_luma(center.rgb);
        const float var_safe = min(
            var_filt, l0 * l0 * 6.0f + mix(0.15f, 1.5f, smoothstep(0.06f, 0.25f, rough)));
        const float tm_s = 2.0f;

        float3 sum_c = center.rgb / (tm_s + l0);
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
            float4 sv = texelFetch(srt.accum_rtr_tx, sc, 0);
            if (sv.w < 0.0f) {
              continue;
            }
            float2 s_wr = texelFetch(srt.raw_weight_tx, clamp_px(sc / res_scale, trace_sz), 0).rg;
            if (s_wr.x <= 1e-4f) {
              continue;
            }
            float s_z = s_zn.x;
            float3 sN = rt_common::svgf_unpack_normal_f32(s_zn.y);
            float s_var = max(texelFetch(srt.src_var_tx, sc, 0).r, 0.0f);

            float k_w = ((dx == 0) ? 1.0f : 0.5f) * ((dy == 0) ? 1.0f : 0.5f);
            float s_l = rt_common::svgf_luma(sv.rgb);
            float w_z = rt_common::svgf_weight_depth(lin_z, s_z, off, grad_z, 1.5f);
            float w_n = rt_common::svgf_weight_normal(N0, sN, 32.0f);
            float w_r = exp(-abs(s_wr.y - rough) * 10.0f);
            float w_hd = exp(-abs(sv.w - center.w) / max(center.w * hd_relax, 0.25f));
            float w_l = rt_common::svgf_weight_luma(l0, s_l, var_safe, phi_l);
            float w = k_w * w_z * w_n * w_r * w_hd * w_l;
            if (w > 1e-5f) {
              sum_c += (sv.rgb / (tm_s + s_l)) * w;
              sum_w += w;
              sum_w2_var += w * w * s_var;
            }
          }
        }

        float3 avg_tm = sum_c / sum_w;
        float l_tm = rt_common::svgf_luma(avg_tm);
        out_rgb = avg_tm * (tm_s / max(1.0f - l_tm, 1e-3f));
        out_var = sum_w2_var / max(sum_w * sum_w, 1e-8f);
      }
    }
  }

  if (is_final) {
    out_rgb *= max(srt.rtr.params0.x, 0.0f);
    out_rgb = any(isnan(out_rgb)) || any(isinf(out_rgb)) ? float3(0.0f) : max(out_rgb, float3(0.0f));
    imageStoreFast(srt.out_rtr_img, pc, float4(out_rgb, clamp(weight, 0.0f, 1.0f)));
  }
  else {
    out_rgb = any(isnan(out_rgb)) || any(isinf(out_rgb)) ? float3(0.0f) : max(out_rgb, float3(0.0f));
    imageStoreFast(srt.out_rtr_img, pc, float4(out_rgb, center.w));
    imageStoreFast(srt.out_var_img, pc, float4(max(out_var, 0.0f), 0.0f, 0.0f, 0.0f));
  }
}

}  // namespace eevee::rtr

PipelineCompute eevee_rtr_trace(eevee::rtr::rtr_trace_comp);
PipelineCompute eevee_rtr_restir_spatial(eevee::rtr::rtr_restir_spatial_comp);
PipelineCompute eevee_rtr_temporal(eevee::rtr::rtr_temporal_comp);
PipelineCompute eevee_rtr_spatial(eevee::rtr::rtr_spatial_comp);
