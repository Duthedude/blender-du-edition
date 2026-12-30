/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Hardware Ray-Traced Global Illumination (RTGI) using Vulkan VK_KHR_ray_query.
 * Supports Performance (1 bounce + half-res), Quality (1-2 bounces), Mixed,
 * Progressive 1-SPP Monte-Carlo accumulation, YCoCg variance clamp, and
 * LDS-cached rotated-Poisson cross-bilateral denoiser.
 */

#pragma once

#include "draw_view.bsl.hh"
#include "eevee_defines.hh"
#include "eevee_gbuffer_read.bsl.hh"
#include "eevee_light_data.bsl.hh"
#include "eevee_lightprobe_sphere.bsl.hh"
#include "eevee_lightprobe_volume.bsl.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "eevee_rt_light_loop.bsl.hh"
#include "eevee_rtgi_shared.hh"
#include "eevee_velocity_shared.hh"
#include "eevee_visual_env_shared.hh"
#include "gpu_shader_math_vector_safe.bsl.hh"
#include "gpu_shader_utildefines.bsl.hh"

namespace eevee::rtgi {

struct TraceResources {
  [[uniform(0)]] const RTGIData &rtgi;
  [[uniform(1)]] const VisualEnvData &ve;
  [[sampler(0)]] sampler2DDepth depth_tx;
  [[sampler(1)]] sampler2D prepass_normal_tx;
  [[sampler(2)]] sampler2D feedback_tx;
  [[sampler(3)]] sampler2D prev_res_pos_tx;
  [[sampler(4)]] sampler2D prev_res_rad_tx;
  [[sampler(5)]] sampler2D prev_res_meta_tx;
  [[sampler(8)]] sampler2D cloud_shadow_tx;
  [[sampler(9)]] sampler2D vector_tx;
  [[acceleration_structure(0)]] const accelerationStructure scene_tlas;
  /* RGBA16F: rgb = raw diffuse indirect irradiance, a = valid weight [0..1] */
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D raw_rtgi_img;
  [[image(1, write, SFLOAT_32_32_32_32)]] image2D tmp_res_pos_img;
  [[image(2, write, SFLOAT_16_16_16_16)]] image2D tmp_res_rad_img;
  [[image(3, write, SFLOAT_32_32_32_32)]] image2D tmp_res_meta_img;
  /* TDR band Y offset in trace pixels (0 when not banded). */
  [[push_constant]] const int band_y;
};

struct RestirSpatialResources {
  [[uniform(0)]] const RTGIData &rtgi;
  [[sampler(0)]] sampler2DDepth depth_tx;
  [[sampler(1)]] sampler2D prepass_normal_tx;
  [[sampler(2)]] sampler2D tmp_res_pos_tx;
  [[sampler(3)]] sampler2D tmp_res_rad_tx;
  [[sampler(4)]] sampler2D tmp_res_meta_tx;
  [[acceleration_structure(0)]] const accelerationStructure scene_tlas;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D raw_rtgi_img;
  [[image(1, write, SFLOAT_32_32_32_32)]] image2D out_res_pos_img;
  [[image(2, write, SFLOAT_16_16_16_16)]] image2D out_res_rad_img;
  [[image(3, write, SFLOAT_32_32_32_32)]] image2D out_res_meta_img;
  /* TDR band Y offset in trace pixels (0 when not banded). */
  [[push_constant]] const int band_y;
};

struct TemporalResources {
  [[uniform(0)]] const RTGIData &rtgi;
  [[sampler(0)]] sampler2DDepth depth_tx;
  [[sampler(1)]] sampler2D prepass_normal_tx;
  [[sampler(2)]] sampler2D raw_rtgi_tx;
  [[sampler(3)]] sampler2D history_rtgi_tx;
  [[sampler(4)]] sampler2D history_depth_tx;
  [[sampler(5)]] sampler2D history_moments_tx;
  [[sampler(6)]] sampler2D vector_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D accum_rtgi_img;
  [[image(1, write, SFLOAT_32_32)]] image2D out_lin_depth_img;
  [[image(2, write, SFLOAT_16_16_16_16)]] image2D out_moments_img;
  [[image(3, write, SFLOAT_16_16_16_16)]] image2D init_svgf_img;
  [[image(4, write, SFLOAT_16_16)]] image2D out_guide_ns_img;
};

struct SpatialResources {
  [[uniform(0)]] const RTGIData &rtgi;
  [[sampler(0)]] sampler2D lin_depth_tx;
  [[sampler(1)]] sampler2D guide_ns_tx;
  [[sampler(2)]] sampler2D src_rtgi_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_rtgi_img;
};

float rtgi_sample_cloud_shadow(const VisualEnvData &ve, sampler2D cloud_shadow_tx, float3 P)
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
  uint y = uint(px.x) * 2246822519u + uint(px.y) * 3266489917u + uint(seed) * 668265263u + 0x9e3779b9u;
  x ^= x >> 16u;
  x *= 0x7feb352du;
  x ^= x >> 15u;
  x *= 0x846ca68bu;
  x ^= x >> 16u;
  y ^= y >> 16u;
  y *= 0x7feb352du;
  y ^= y >> 15u;
  y *= 0x846ca68bu;
  y ^= y >> 16u;
  return float2(float(x & 0x00FFFFFFu), float(y & 0x00FFFFFFu)) * (1.0f / 16777216.0f);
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

float3 rgb_to_ycocg(float3 c)
{
  float co = c.r - c.b;
  float t = c.b + co * 0.5f;
  float cg = c.g - t;
  float y = t + cg * 0.5f;
  return float3(y, co, cg);
}

float3 ycocg_to_rgb(float3 ycc)
{
  float t = ycc.x - ycc.z * 0.5f;
  float g = ycc.z + t;
  float b = t - ycc.y * 0.5f;
  float r = b + ycc.y;
  return max(float3(r, g, b), float3(0.0f));
}

float3 load_geom_normal(sampler2D prepass_normal_tx, int2 c, int2 sz)
{
  float3 raw = texelFetch(prepass_normal_tx, clamp_px(c, sz), 0).rgb;
  if (dot(raw, raw) > 1e-4f) {
    return safe_normalize(raw * 2.0f - 1.0f);
  }
  return float3(0.0f, 0.0f, 1.0f);
}

bool try_reproject_screen_rtgi(const ViewMatrices &view,
                               sampler2DDepth depth_tx,
                               sampler2D prepass_normal_tx,
                               int2 full_sz,
                               float3 P_ws,
                               float3 N_geom,
                               int2 &r_px)
{
  float4 vp = view.viewmat * float4(P_ws, 1.0f);
  float4 cp = view.winmat * vp;
  if (cp.w <= 1e-4f || (!view.is_perspective() && (cp.z < -cp.w || cp.z > cp.w))) {
    return false;
  }
  float2 suv = (cp.xy / cp.w) * 0.5f + 0.5f;
  if (any(lessThanEqual(suv, float2(0.005f))) || any(greaterThanEqual(suv, float2(0.995f)))) {
    return false;
  }
  int2 px = clamp_px(int2(suv * float2(full_sz)), full_sz);
  float sd = load_d_std(depth_tx, px, full_sz);
  if (is_sky(sd)) {
    return false;
  }
  float scene_z = rt_common::fast_linear_z(view, sd);
  float hit_z = view.is_perspective() ? max(-vp.z, 1e-3f) : max(view.near() - vp.z, 1e-3f);
  if (abs(scene_z - hit_z) / max(hit_z, 0.05f) >= 0.03f) {
    return false;
  }
  float3 scene_N = load_geom_normal(prepass_normal_tx, px, full_sz);
  if (dot(scene_N, N_geom) <= 0.72f) {
    return false;
  }
  r_px = px;
  return true;
}

bool fetch_diffuse_normal(const ::gbuffer::Reader &gbuf_reader, int2 pc, float3 &r_N)
{
  const ::gbuffer::Layers gbuf = gbuf_reader.read_layers(pc);
  const uchar cnt = gbuf.header.closure_len();
  for (int i = 0; i < 3; i++) [[unroll]] {
    if (i < int(cnt)) {
      ClosureUndetermined cl = gbuf.layer[i];
      if (cl.type == CLOSURE_BSDF_DIFFUSE_ID || cl.type == CLOSURE_BSSRDF_BURLEY_ID ||
          cl.type == CLOSURE_BSDF_TRANSLUCENT_ID)
      {
        r_N = safe_normalize(cl.N);
        return true;
      }
    }
  }
  r_N = float3(0.0f, 0.0f, 1.0f);
  return false;
}

float rtgi_luma(float3 c)
{
  return max(dot(max(c, float3(0.0f)), float3(0.2126f, 0.7152f, 0.0722f)), 0.0f);
}

float rtgi_target_pdf(float3 rad, float3 N_shade, float3 dir)
{
  return rtgi_luma(rad) * max(dot(N_shade, dir), 0.0f) * (1.0f / 3.14159265f);
}

bool rtgi_trace_visibility(const accelerationStructure tlas,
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
void rtgi_trace_comp([[resource_table]] const TraceResources &srt,
                     [[resource_table]] const rt_common::RTSceneBuffers &rt_bufs,
                     [[resource_table]] const LightRenderData &lights,
                     [[resource_table]] const LightprobeSphereRenderData &spheres,
                     [[resource_table]] const LightprobeVolumeRenderData &volumes,
                     [[resource_table]] const ::gbuffer::Reader &gbuf_reader,
                     [[resource_table]] const draw::View &views,
                     [[global_invocation_id]] const uint3 global_id)
{
  const int2 trace_sz = srt.rtgi.screen.xy;
  const int2 full_sz = srt.rtgi.screen.zw;
  const int2 tc = int2(global_id.xy) + int2(0, srt.band_y);
  if (tc.x >= trace_sz.x || tc.y >= trace_sz.y) {
    return;
  }

  const int res_scale = max(srt.rtgi.extra.x, 1);
  const int frame_idx = srt.rtgi.config.z;
  const int2 sub_off = (res_scale > 1) ? int2(frame_idx & 1, (frame_idx >> 1) & 1) : int2(0);
  const int2 pc = clamp_px(tc * res_scale + sub_off, full_sz);
  const bool use_restir = (srt.rtgi.config.w & RTGI_FLAG_RESTIR) != 0;

  const float d_std = load_d_std(srt.depth_tx, pc, full_sz);
  if (is_sky(d_std)) {
    imageStoreFast(srt.raw_rtgi_img, tc, float4(0.0f));
    if (use_restir) {
      imageStoreFast(srt.tmp_res_pos_img, tc, float4(0.0f));
      imageStoreFast(srt.tmp_res_rad_img, tc, float4(0.0f));
      imageStoreFast(srt.tmp_res_meta_img, tc, float4(0.0f));
    }
    return;
  }

  float3 N_shade;
  if (!fetch_diffuse_normal(gbuf_reader, pc, N_shade)) {
    imageStoreFast(srt.raw_rtgi_img, tc, float4(0.0f));
    if (use_restir) {
      imageStoreFast(srt.tmp_res_pos_img, tc, float4(0.0f));
      imageStoreFast(srt.tmp_res_rad_img, tc, float4(0.0f));
      imageStoreFast(srt.tmp_res_meta_img, tc, float4(0.0f));
    }
    return;
  }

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

  const float max_len = max(srt.rtgi.params0.y, 0.1f);
  const float gi_clamp = max(srt.rtgi.params0.z, 0.5f);
  const float normal_bias = srt.rtgi.params1.x;
  const float ambient_dimmer = srt.rtgi.params1.z;
  const int mode = srt.rtgi.config.x;
  const int sample_count = clamp(srt.rtgi.config.y, 1, 16);
  const int max_bounces = clamp(srt.rtgi.extra.y, 1, 4);
  const bool cull_back = (srt.rtgi.config.w & RTGI_FLAG_CULL_BACKFACES) != 0;
  const bool skip_b0_emissive = (srt.rtgi.config.w & RTGI_FLAG_SKIP_BOUNCE0_EMISSIVE) != 0;
  const bool valid_feedback = (mode == RTGI_MODE_MIXED) &&
                              (srt.rtgi.config.w & RTGI_FLAG_VALID_FEEDBACK) != 0 &&
                              (srt.rtgi.config.w & RTGI_FLAG_VALID_HISTORY) != 0;
  const uint ray_flags = cull_back ? gpu_RayFlagsCullBackFacingTriangles : 0u;

  const float cam_dist = view.is_perspective() ? length(view.position() - P) :
                                                 (2.0f / max(abs(view.winmat[0][0]), 1e-4f));
  const float disp_vg_bias = max(texelFetch(srt.prepass_normal_tx, pc, 0).a, 0.0f);
  const uint primary_ray_flags = ray_flags |
                                 ((disp_vg_bias > 1e-4f) ? gpu_RayFlagsCullBackFacingTriangles :
                                                           0u);
  const uint vg_vis_flags = (disp_vg_bias > 1e-4f) ? gpu_RayFlagsCullBackFacingTriangles : 0u;
  const float eff_bias = max(normal_bias, cam_dist * 3.0e-4f);
  /* Concave-corner-safe ray origin: tight normal offset + pull along V guarantees the origin
   * stays inside visible empty air instead of penetrating an adjacent perpendicular wall at
   * 90-degree corners (which otherwise leaks sky/sunlit exterior fireflies). */
  const float origin_bias = min(eff_bias, max(cam_dist * 1.0e-4f, 0.0008f));
  const float3 corner_safe_orig = P + N_geom * (origin_bias + disp_vg_bias) +
                                  V * (origin_bias * 0.55f);
  const float lin_z = rt_common::fast_linear_z(view, d_std);

  float3 gi_sum = float3(0.0f);
  float3 sel_pos = P + N_shade * max(max_len, 500.0f);
  float3 sel_n = -N_shade;
  float3 sel_rad = float3(0.0f);
  float3 sel_dir = N_shade;
  bool sel_miss = true;
  float ris_w_sum = 0.0f;

  for (int s = 0; s < sample_count; s++) {
    float3 orig = corner_safe_orig;
    float3 cur_N_shade = N_shade;
    float3 cur_N_geom = N_geom;
    float3 throughput = float3(1.0f);
    float3 sample_rad = float3(0.0f);
    float3 first_hit_pos = P + N_shade * max(max_len, 500.0f);
    float3 first_hit_n = -N_shade;
    float3 first_dir = N_shade;
    bool first_miss = true;

    for (int bounce = 0; bounce < max_bounces; bounce++) {
      float2 u = hash2_pcg(tc, frame_idx * sample_count * 2 + s * 2 + bounce + 11);
      float3 dir = sample_cosine_hemisphere(u, cur_N_shade);
      float ng_dot = dot(dir, cur_N_geom);
      if (ng_dot < 0.08f) {
        dir = safe_normalize(dir + cur_N_geom * (0.09f - ng_dot));
      }
      if (bounce == 0) {
        first_dir = dir;
        first_hit_pos = P + dir * max(max_len, 500.0f);
        first_hit_n = -dir;
      }

#ifdef GPU_EXT_RAY_QUERY
      rayQuery rq;
      const float ray_t_min = (bounce == 0) ? 1e-4f : min(eff_bias * 0.15f, 2e-4f);
      rayQueryInitialize(rq,
                         srt.scene_tlas,
                         (bounce == 0) ? primary_ray_flags : ray_flags,
                         0xFFu,
                         orig,
                         ray_t_min,
                         dir,
                         max_len);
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
        int inst_id = rayQueryGetIntersectionInstanceId(rq, true);
        int prim_id = rayQueryGetIntersectionPrimitiveIndex(rq, true);
        float2 bary = rayQueryGetIntersectionBarycentrics(rq, true);

        rt_common::RTHitSurface surf = rt_common::rt_fetch_hit_surface(
            rt_bufs, inst_id, prim_id, bary, orig, dir, hit_t, 0.65f);
        if (bounce == 0) {
          first_hit_pos = surf.P;
          first_hit_n = surf.N_geom;
          first_miss = false;
        }
        /* True Hybrid Mixed RTGI: HW rayQuery hits exact surface, then reuses previous-frame
         * shaded radiance from feedback_tx (giving fast infinite multi-bounce GI for on-screen
         * front-facing hits, with seamless HW ray-traced fallback for off-screen/back-faces). */
        const bool is_emissive_hit = max(max(surf.emission.r, surf.emission.g), surf.emission.b) >
                                     1e-4f;
        if (valid_feedback && !(bounce == 0 && skip_b0_emissive && is_emissive_hit)) {
          int2 ss_px = int2(0);
          const float3 V_hit_cam = view.is_perspective() ?
                                       safe_normalize(view.position() - surf.P) :
                                       view.forward();
          if (dot(surf.N_geom, V_hit_cam) > 0.15f &&
              try_reproject_screen_rtgi(
                  view, srt.depth_tx, srt.prepass_normal_tx, full_sz, surf.P, surf.N_geom, ss_px))
          {
            const float2 suv = (float2(ss_px) + 0.5f) / float2(full_sz);
            const float4 prev_clip = srt.rtgi.history_persmat * float4(surf.P, 1.0f);
            if (prev_clip.w > 1e-4f) {
              const float2 puv = (prev_clip.xy / prev_clip.w) * 0.5f + 0.5f;
              if (all(greaterThan(puv, float2(0.01f))) && all(lessThan(puv, float2(0.99f))) &&
                  all(lessThan(abs(puv - suv), float2(0.04f))))
              {
                float3 fb_col = textureLod(srt.feedback_tx, puv, 0.0f).rgb;
                if (!any(isnan(fb_col)) && !any(isinf(fb_col))) {
                  const float em_cap = max(gi_clamp * 32.0f, 1000.0f);
                  float cap = is_emissive_hit ? em_cap : gi_clamp;
                  float mc = max(max(fb_col.r, fb_col.g), fb_col.b);
                  if (mc > cap && cap > 0.0f) {
                    fb_col *= cap / mc;
                  }
                  /* Slight energy damping (0.92) guarantees stable infinite-bounce feedback. */
                  sample_rad += throughput * max(fb_col, float3(0.0f)) *
                                (is_emissive_hit ? 1.0f : 0.92f);
                  break;
                }
              }
            }
          }
        }
        /* Avoid double-counting direct emissive mesh radiance when RTDI Emissive Lights is active;
         * bounce 1+ keeps emissive so emissive panels still cast multi-bounce GI. */
        if (bounce == 0 && skip_b0_emissive) {
          surf.emission = float3(0.0f);
        }
        /* Only inject baked Light Probe ambient fallback on the FINAL bounce so intermediate
         * bounces never bury or double-count true multi-bounce GI energy! */
        const float bounce_amb = (bounce + 1 == max_bounces) ? ambient_dimmer : 0.0f;
        const float gi_cloud_vis = rtgi_sample_cloud_shadow(srt.ve, srt.cloud_shadow_tx, surf.P);
        const float hit_bias = min(eff_bias, max(hit_t * 0.25f, 0.0008f));
        float3 hit_col = rt_common::rt_eval_hit_lights(srt.scene_tlas,
                                                       rt_bufs,
                                                       lights,
                                                       spheres,
                                                       volumes,
                                                       surf,
                                                       -dir,
                                                       hit_bias,
                                                       max_len,
                                                       gi_clamp,
                                                       bounce_amb,
                                                       true,
                                                       false,
                                                       gi_cloud_vis);
        sample_rad += throughput * hit_col;

        if (bounce + 1 < max_bounces) {
          float3 bounce_albedo = surf.albedo * (1.0f - surf.metallic) +
                                 surf.albedo * surf.metallic * mix(0.35f, 1.0f, surf.roughness) *
                                     0.5f;
          throughput *= clamp(bounce_albedo, float3(0.0f), float3(0.95f));
          if (max(max(throughput.r, throughput.g), throughput.b) < 1e-3f) {
            break;
          }
          orig = surf.P + surf.N_geom * eff_bias;
          cur_N_shade = surf.N_shade;
          cur_N_geom = surf.N_geom;
        }
      }
      else {
        SphericalHarmonicL1<float4> miss_vol_sh = volumes.sample_probe_no_dithered(
            orig, -dir, cur_N_geom);
        if (gi_clamp > 0.0f) {
          miss_vol_sh = spherical_harmonics::clamp_energy(miss_vol_sh, gi_clamp);
        }
        sample_rad += throughput *
                      rt_common::rt_sample_probe_env(spheres, miss_vol_sh, orig, dir, 0.7f);
        break;
      }
#else
      SphericalHarmonicL1<float4> miss_vol_sh = volumes.sample_probe_no_dithered(
          orig, -dir, cur_N_geom);
      if (gi_clamp > 0.0f) {
        miss_vol_sh = spherical_harmonics::clamp_energy(miss_vol_sh, gi_clamp);
      }
      sample_rad += throughput *
                    rt_common::rt_sample_probe_env(spheres, miss_vol_sh, orig, dir, 0.7f);
      break;
#endif
    }

    gi_sum += sample_rad;
    if (use_restir) {
      float3 clean_s = any(isnan(sample_rad)) || any(isinf(sample_rad)) ?
                           float3(0.0f) :
                           max(sample_rad, float3(0.0f));
      float w_s = rtgi_luma(clean_s);
      ris_w_sum += w_s;
      float u_pick = hash2_pcg(tc, frame_idx * 97 + s * 31 + 7).x;
      if (s == 0 || (w_s > 0.0f && u_pick * ris_w_sum <= w_s)) {
        sel_pos = first_hit_pos;
        sel_n = first_hit_n;
        sel_rad = clean_s;
        sel_dir = first_dir;
        sel_miss = first_miss;
      }
    }
  }

  if (use_restir) {
    float sel_phat = rtgi_target_pdf(sel_rad, N_shade, sel_dir);
    float sel_W = (sel_phat > 1e-7f) ? ((ris_w_sum / float(sample_count)) / sel_phat) : 0.0f;
    float sel_M = 1.0f;

    /* Temporal reservoir reuse (motion-vector + 2x2 tap search + balance MIS). */
    const bool is_static_r = (srt.rtgi.config.w & RTGI_FLAG_STATIC_CAMERA) != 0;
    const bool is_dyn_r = (srt.rtgi.config.w & RTGI_FLAG_SCENE_DYNAMIC) != 0;
    const float m_cap_r = is_dyn_r ? 6.0f : (is_static_r ? 20.0f : 12.0f);
    if ((srt.rtgi.config.w & RTGI_FLAG_RESTIR_VALID_HIST) != 0) {
      float2 prev_uv = uv;
      bool valid_prev = false;
      float expected_prev_z = lin_z;
      if (is_static_r && !is_dyn_r) {
        valid_prev = true;
      }
      else {
        const float4 prev_clip = srt.rtgi.history_persmat * float4(P, 1.0f);
        expected_prev_z = rt_common::expected_prev_linear_z(srt.rtgi.history_persmat, prev_clip);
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
            float4 tpm = texelFetch(srt.prev_res_meta_tx, tap, 0);
            if (tpm.y <= 0.5f) {
              continue;
            }
            float rel_z = abs(tpm.z - expected_prev_z) / max(expected_prev_z, 0.05f);
            float3 tpNs = rt_common::oct_to_dir(
                rt_common::unpack_oct_snorm16(floatBitsToUint(tpm.w)));
            float nd = dot(N_shade, tpNs);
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
          float4 pm = texelFetch(srt.prev_res_meta_tx, best_prev, 0);
          float prev_W = min(pm.x, 100.0f);
          float prev_M = min(pm.y, m_cap_r);
          float4 pp = texelFetch(srt.prev_res_pos_tx, best_prev, 0);
          float4 pr = texelFetch(srt.prev_res_rad_tx, best_prev, 0);
          bool p_miss = (pr.a < 0.0f);
          float3 p_vec = pp.xyz - P;
          float p_d2 = dot(p_vec, p_vec);
          float3 p_dir = (p_d2 > 1e-8f) ? (p_vec * inversesqrt(p_d2)) : N_shade;
          float3 p_hn = rt_common::oct_to_dir(
              rt_common::unpack_oct_snorm16(floatBitsToUint(pp.w)));
          /* Reject temporal reservoir reuse for close concave-corner hits where TAA subpixel
           * jitter or reprojection error swings p_dir dramatically and amplifies prev_W. */
          const bool p_geom_ok = p_miss ||
                                 (p_d2 > max(lin_z * lin_z * 2.5e-4f, 0.04f) &&
                                  abs(dot(p_hn, -p_dir)) > 0.12f);
          float p_phat = (p_geom_ok && dot(N_geom, p_dir) > 0.08f) ?
                             rtgi_target_pdf(pr.rgb, N_shade, p_dir) :
                             0.0f;
          /* Visibility check on moving camera / dynamic scene prevents occluded past-frame hits
           * from boiling or leaking through moving occluders (zero cost on static camera). */
          if ((!is_static_r || is_dyn_r) && p_phat > 1e-7f && prev_W > 0.0f) {
            float p_tmax = max_len;
            float3 p_vdir = p_dir;
            if (!p_miss) {
              float3 pv_o = pp.xyz - corner_safe_orig;
              float pd_o = length(pv_o);
              p_vdir = (pd_o > 1e-5f) ? (pv_o / pd_o) : p_dir;
              p_tmax = max(pd_o - max(origin_bias * 2.0f, 0.002f), 1e-4f);
            }
            if (!rtgi_trace_visibility(srt.scene_tlas,
                                       rt_bufs,
                                       vg_vis_flags,
                                       corner_safe_orig,
                                       1e-4f,
                                       p_vdir,
                                       p_tmax))
            {
              prev_W = 0.0f;
            }
          }
          float m_cur = sel_M / (sel_M + prev_M);
          float m_prev = prev_M / (sel_M + prev_M);
          float w_cur = m_cur * sel_phat * sel_W;
          float w_prev = (p_phat > 1e-7f && prev_W > 0.0f) ? (m_prev * p_phat * prev_W) : 0.0f;
          float w_tot = w_cur + w_prev;
          float u_t = hash2_pcg(tc, frame_idx * 223 + 17).x;
          if (w_prev > 0.0f && u_t * w_tot <= w_prev) {
            sel_pos = pp.xyz;
            sel_n = p_hn;
            sel_rad = max(pr.rgb, float3(0.0f));
            sel_dir = p_dir;
            sel_miss = p_miss;
            sel_phat = p_phat;
          }
          sel_W = (sel_phat > 1e-7f) ? min(w_tot / sel_phat, 100.0f) : 0.0f;
          const bool sel_em = rtgi_luma(sel_rad) > gi_clamp;
          const float sel_cap = sel_em ? max(gi_clamp * 32.0f, 1000.0f) : gi_clamp;
          if (sel_phat > 1e-7f && sel_phat * sel_W > sel_cap) {
            sel_W = sel_cap / sel_phat;
          }
          sel_M = min(sel_M + prev_M, m_cap_r);
        }
      }
    }

    imageStoreFast(
        srt.tmp_res_pos_img,
        tc,
        float4(sel_pos, uintBitsToFloat(rt_common::pack_oct_snorm16_gpu(sel_n))));
    imageStoreFast(srt.tmp_res_rad_img, tc, float4(sel_rad, sel_miss ? -1.0f : 1.0f));
    imageStoreFast(
        srt.tmp_res_meta_img,
        tc,
        float4(sel_W, sel_M, lin_z, uintBitsToFloat(rt_common::pack_oct_snorm16_gpu(N_shade))));
    return;
  }

  float3 out_gi = gi_sum / float(sample_count);
  const float em_cap = max(gi_clamp * 32.0f, 1000.0f);
  float max_c = max(max(out_gi.r, out_gi.g), out_gi.b);
  if (max_c > em_cap) {
    out_gi *= em_cap / max_c;
  }
  out_gi = any(isnan(out_gi)) || any(isinf(out_gi)) ? float3(0.0f) : max(out_gi, float3(0.0f));
  imageStoreFast(srt.raw_rtgi_img, tc, float4(out_gi, 1.0f));
}

[[compute, local_size(8, 8)]]
void rtgi_restir_spatial_comp([[resource_table]] const RestirSpatialResources &srt,
                              [[resource_table]] const rt_common::RTSceneBuffers &rt_bufs,
                              [[resource_table]] const ::gbuffer::Reader &gbuf_reader,
                              [[resource_table]] const draw::View &views,
                              [[global_invocation_id]] const uint3 global_id)
{
  const int2 trace_sz = srt.rtgi.screen.xy;
  const int2 full_sz = srt.rtgi.screen.zw;
  const int2 tc = int2(global_id.xy) + int2(0, srt.band_y);
  if (tc.x >= trace_sz.x || tc.y >= trace_sz.y) {
    return;
  }

  const int res_scale = max(srt.rtgi.extra.x, 1);
  const int frame_idx = srt.rtgi.config.z;
  const int2 sub_off = (res_scale > 1) ? int2(frame_idx & 1, (frame_idx >> 1) & 1) : int2(0);
  const int2 pc = clamp_px(tc * res_scale + sub_off, full_sz);

  const float d_std = load_d_std(srt.depth_tx, pc, full_sz);
  if (is_sky(d_std)) {
    imageStoreFast(srt.raw_rtgi_img, tc, float4(0.0f));
    imageStoreFast(srt.out_res_pos_img, tc, float4(0.0f));
    imageStoreFast(srt.out_res_rad_img, tc, float4(0.0f));
    imageStoreFast(srt.out_res_meta_img, tc, float4(0.0f));
    return;
  }

  float3 N_shade;
  if (!fetch_diffuse_normal(gbuf_reader, pc, N_shade)) {
    imageStoreFast(srt.raw_rtgi_img, tc, float4(0.0f));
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

  const float max_len = max(srt.rtgi.params0.y, 0.1f);
  const float gi_clamp = max(srt.rtgi.params0.z, 0.5f);
  const float normal_bias = srt.rtgi.params1.x;
  const bool cull_back = (srt.rtgi.config.w & RTGI_FLAG_CULL_BACKFACES) != 0;
  const uint ray_flags = cull_back ? gpu_RayFlagsCullBackFacingTriangles : 0u;
  const float cam_dist = view.is_perspective() ? length(view.position() - P) :
                                                 (2.0f / max(abs(view.winmat[0][0]), 1e-4f));
  const float disp_vg_bias = max(texelFetch(srt.prepass_normal_tx, pc, 0).a, 0.0f);
  const uint vg_vis_flags = (disp_vg_bias > 1e-4f) ? gpu_RayFlagsCullBackFacingTriangles : 0u;
  const float eff_bias = max(normal_bias, cam_dist * 3.0e-4f);
  const float origin_bias = min(eff_bias, max(cam_dist * 1.0e-4f, 0.0008f));
  const float3 P_orig = P + N_geom * (origin_bias + disp_vg_bias) + V * (origin_bias * 0.55f);

  float4 c_pos = texelFetch(srt.tmp_res_pos_tx, tc, 0);
  float4 c_rad = texelFetch(srt.tmp_res_rad_tx, tc, 0);
  float4 c_meta = texelFetch(srt.tmp_res_meta_tx, tc, 0);
  float3 c_hit_n = rt_common::oct_to_dir(
      rt_common::unpack_oct_snorm16(floatBitsToUint(c_pos.w)));
  bool c_miss = (c_rad.a < 0.0f);
  float3 c_dir = safe_normalize(c_pos.xyz - P);
  float c_phat = (dot(N_geom, c_dir) > 0.02f) ? rtgi_target_pdf(c_rad.rgb, N_shade, c_dir) : 0.0f;
  float c_W = c_meta.x;
  float c_M = max(c_meta.y, 1.0f);

  const float2 disk4[4] = {
      float2(0.85f, 0.35f),
      float2(-0.35f, 0.85f),
      float2(-0.85f, -0.35f),
      float2(0.35f, -0.85f),
  };
  const bool is_static_sp = (srt.rtgi.config.w & RTGI_FLAG_STATIC_CAMERA) != 0;
  const bool is_dyn_sp = (srt.rtgi.config.w & RTGI_FLAG_SCENE_DYNAMIC) != 0;
  const bool is_bypass_sp = (srt.rtgi.config.w & RTGI_FLAG_BYPASS_DENOISE) != 0;
  const float m_cap_sp = is_dyn_sp ? 6.0f : (is_static_sp ? 20.0f : 12.0f);
  float2 hu = hash2_pcg(tc, frame_idx * 347 + 59);
  float ang = hu.x * 6.28318530718f;
  float ca = cos(ang);
  float sa = sin(ang);
  float rad_px = (is_dyn_sp || is_bypass_sp) ? mix(4.0f, 10.0f, hu.y) : mix(7.0f, 16.0f, hu.y);

  float4 nb_pos[4];
  float4 nb_rad[4];
  float4 nb_meta[4];
  float3 nb_P[4];
  float3 nb_N[4];
  int K_valid = 0;
  for (int i = 0; i < 4; i++) {
    float2 dp = disk4[i];
    float2 rot = float2(dp.x * ca - dp.y * sa, dp.x * sa + dp.y * ca) * rad_px;
    int2 ntc = clamp_px(tc + int2(round(rot)), trace_sz);
    if (ntc.x == tc.x && ntc.y == tc.y) {
      continue;
    }
    float4 nm = texelFetch(srt.tmp_res_meta_tx, ntc, 0);
    if (nm.y <= 0.5f || abs(nm.z - lin_z) / max(lin_z, 0.05f) >= 0.05f) {
      continue;
    }
    float3 nNs = rt_common::oct_to_dir(rt_common::unpack_oct_snorm16(floatBitsToUint(nm.w)));
    if (dot(N_shade, nNs) < 0.85f) {
      continue;
    }
    int2 npc = clamp_px(ntc * res_scale + sub_off, full_sz);
    float nd_std = load_d_std(srt.depth_tx, npc, full_sz);
    if (is_sky(nd_std)) {
      continue;
    }
    /* Sharp crease / 90-degree architectural corner guard (allows smooth low-poly sphere facets). */
    float3 nNg = load_geom_normal(srt.prepass_normal_tx, npc, full_sz);
    if (dot(nNg, V) < 0.0f) {
      nNg = -nNg;
    }
    if (dot(N_geom, nNg) < 0.55f) {
      continue;
    }
    float2 nuv = (float2(npc) + 0.5f) / float2(full_sz);
    float3 n_world_p = view.point_screen_to_world(float3(nuv, nd_std));
    /* Sphere-exact bisector-normal plane test: zero error on curved spheres, rejects depth steps. */
    float3 mid_N = safe_normalize(N_shade + nNs);
    if (abs(dot(n_world_p - P, mid_N)) > max(lin_z * 0.02f, 0.02f)) {
      continue;
    }
    nb_P[K_valid] = n_world_p;
    nb_N[K_valid] = nNs;
    nb_pos[K_valid] = texelFetch(srt.tmp_res_pos_tx, ntc, 0);
    nb_rad[K_valid] = texelFetch(srt.tmp_res_rad_tx, ntc, 0);
    nb_meta[K_valid] = nm;
    K_valid++;
  }

  float3 out_pos = c_pos.xyz;
  float3 out_hit_n = c_hit_n;
  float3 out_rad = max(c_rad.rgb, float3(0.0f));
  bool out_miss = c_miss;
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
      float n_W = min(nb_meta[i].x, 100.0f);
      float n_M = min(nb_meta[i].y, m_cap_sp);
      float3 nP = nb_P[i];
      float3 nN = nb_N[i];
      m_sum_out += n_M;

      /* Center sample y_c shifted to neighbor i for Pairwise MIS. */
      float p_n_yc = 0.0f;
      if (c_phat > 1e-7f) {
        if (c_miss) {
          p_n_yc = (dot(nN, c_dir) > 0.02f) ? rtgi_target_pdf(c_rad.rgb, nN, c_dir) : 0.0f;
        }
        else {
          float3 vc = c_pos.xyz - P;
          float3 vn = c_pos.xyz - nP;
          float d2c = dot(vc, vc);
          float d2n = dot(vn, vn);
          if (d2c > 0.04f && d2n > 0.04f) {
            float3 dc = vc * inversesqrt(d2c);
            float3 dn = vn * inversesqrt(d2n);
            float cos_c = abs(dot(c_hit_n, -dc));
            float cos_n = abs(dot(c_hit_n, -dn));
            if (cos_c > 0.12f && cos_n > 0.12f && dot(nN, dn) > 0.08f) {
              float J_cn = clamp((cos_n * d2c) / max(cos_c * d2n, 1e-5f), 0.0f, 1.5f);
              p_n_yc = rtgi_target_pdf(c_rad.rgb, nN, dn) * J_cn;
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
      if (n_W > 0.0f && rtgi_luma(n_rad_c) > 1e-7f) {
        float3 dir_n = safe_normalize(n_hpos - nP);
        float p_n_yi = (dot(nN, dir_n) > 0.08f) ? rtgi_target_pdf(n_rad_c, nN, dir_n) : 0.0f;
        float J_nc = 0.0f;
        float3 dir_c = dir_n;
        if (n_miss) {
          J_nc = 1.0f;
        }
        else {
          float3 vn = n_hpos - nP;
          float3 vc = n_hpos - P;
          float d2n = dot(vn, vn);
          float d2c = dot(vc, vc);
          if (d2n > 0.04f && d2c > 0.04f) {
            dir_c = vc * inversesqrt(d2c);
            float cos_n = abs(dot(n_hn, -dir_n));
            float cos_c = abs(dot(n_hn, -dir_c));
            if (cos_n > 0.12f && cos_c > 0.12f && dot(N_geom, dir_c) > 0.08f) {
              J_nc = clamp((cos_c * d2n) / max(cos_n * d2c, 1e-5f), 0.0f, 1.5f);
            }
          }
        }
        float p_c_yi = (J_nc > 0.0f && dot(N_geom, dir_c) > 0.08f) ?
                           (rtgi_target_pdf(n_rad_c, N_shade, dir_c) * J_nc) :
                           0.0f;
        if (p_c_yi > 1e-7f && p_n_yi > 1e-7f) {
          float m_i = inv_K * ((n_M * p_n_yi) / max(n_M * p_n_yi + Mc_share * p_c_yi, 1e-7f));
          float w_i = m_i * p_c_yi * n_W;
          w_sum += w_i;
          float u_s = hash2_pcg(tc, frame_idx * 419 + i * 37 + 13).x;
          if (u_s * w_sum <= w_i) {
            out_pos = n_hpos;
            out_hit_n = n_hn;
            out_rad = n_rad_c;
            out_miss = n_miss;
            out_dir = dir_c;
            out_phat = rtgi_target_pdf(n_rad_c, N_shade, dir_c);
            from_neighbor = true;
          }
        }
      }
    }

    if (c_W > 0.0f && c_phat > 1e-7f) {
      float w_c = m_c_sum * c_phat * c_W;
      w_sum += w_c;
      float u_c = hash2_pcg(tc, frame_idx * 443 + 89).x;
      if (u_c * w_sum <= w_c) {
        out_pos = c_pos.xyz;
        out_hit_n = c_hit_n;
        out_rad = max(c_rad.rgb, float3(0.0f));
        out_miss = c_miss;
        out_dir = c_dir;
        out_phat = c_phat;
        from_neighbor = false;
      }
    }
    out_W = (out_phat > 1e-7f) ? min(w_sum / out_phat, 100.0f) : 0.0f;
    out_M = min(m_sum_out, m_cap_sp);
  }

  /* Visibility validation when winning GI sample came from a spatial neighbor.
   * Use double-sided ray (flags=0) + tight t_min=1e-4 so thin/perpendicular corner walls block. */
  if (from_neighbor && out_W > 0.0f) {
    float t_max = max_len;
    float3 vis_dir = out_dir;
    if (!out_miss) {
      float3 vis_vec = out_pos - P_orig;
      float dist = length(vis_vec);
      vis_dir = (dist > 1e-5f) ? (vis_vec / dist) : out_dir;
      t_max = max(dist - max(origin_bias * 2.0f, 0.002f), 1e-4f);
    }
    if (!rtgi_trace_visibility(
            srt.scene_tlas, rt_bufs, vg_vis_flags, P_orig, 1e-4f, vis_dir, t_max))
    {
      out_W = 0.0f;
    }
  }

  /* Clamp out_W BEFORE writing reservoir history so multi-frame feedback can never blow up. */
  const bool is_em_sample = rtgi_luma(out_rad) > gi_clamp;
  const float gi_cap = is_em_sample ? max(gi_clamp * 32.0f, 1000.0f) : gi_clamp;
  if (out_phat > 1e-7f && out_phat * out_W > gi_cap) {
    out_W = gi_cap / out_phat;
  }

  imageStoreFast(
      srt.out_res_pos_img,
      tc,
      float4(out_pos, uintBitsToFloat(rt_common::pack_oct_snorm16_gpu(out_hit_n))));
  imageStoreFast(srt.out_res_rad_img, tc, float4(out_rad, out_miss ? -1.0f : 1.0f));
  imageStoreFast(
      srt.out_res_meta_img,
      tc,
      float4(out_W, out_M, lin_z, uintBitsToFloat(rt_common::pack_oct_snorm16_gpu(N_shade))));

  float3 out_gi = out_rad * (max(dot(N_shade, out_dir), 0.0f) * (1.0f / 3.14159265f) * out_W);
  float max_c = max(max(out_gi.r, out_gi.g), out_gi.b);
  if (max_c > gi_cap) {
    out_gi *= gi_cap / max_c;
  }
  out_gi = any(isnan(out_gi)) || any(isinf(out_gi)) ? float3(0.0f) : max(out_gi, float3(0.0f));
  imageStoreFast(srt.raw_rtgi_img, tc, float4(out_gi, 1.0f));
}

[[compute, local_size(8, 8)]]
void rtgi_temporal_comp([[resource_table]] const TemporalResources &srt,
                        [[resource_table]] const ::gbuffer::Reader &gbuf_reader,
                        [[resource_table]] const draw::View &views,
                        [[global_invocation_id]] const uint3 global_id)
{
  const int2 trace_sz = srt.rtgi.screen.xy;
  const int2 full_sz = srt.rtgi.screen.zw;
  const int2 pc = int2(global_id.xy);
  if (pc.x >= full_sz.x || pc.y >= full_sz.y) {
    return;
  }

  const int flags = srt.rtgi.config.w;
  const bool write_depth = (flags & RTGI_FLAG_WRITE_LIN_DEPTH) != 0;
  const bool write_temp = (flags & RTGI_FLAG_TEMPORAL) != 0;
  const float d_std = load_d_std(srt.depth_tx, pc, full_sz);
  if (is_sky(d_std)) {
    if (write_temp) {
      imageStoreFast(srt.accum_rtgi_img, pc, float4(0.0f));
      imageStoreFast(srt.out_moments_img, pc, float4(0.0f));
    }
    imageStoreFast(srt.init_svgf_img, pc, float4(0.0f, 0.0f, 0.0f, -1.0f));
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

  const int res_scale = max(srt.rtgi.extra.x, 1);
  const int frame_idx = srt.rtgi.config.z;
  const int2 sub_off = (res_scale > 1) ? int2(frame_idx & 1, (frame_idx >> 1) & 1) : int2(0);
  const int2 base_tc = clamp_px(pc / res_scale, trace_sz);

  const bool use_temporal = (flags & RTGI_FLAG_TEMPORAL) != 0 &&
                            (flags & RTGI_FLAG_VALID_HISTORY) != 0;
  const bool do_denoise = (flags & RTGI_FLAG_DENOISE) != 0;
  if (do_denoise) {
    float3 Ns0 = N0;
    fetch_diffuse_normal(gbuf_reader, pc, Ns0);
    imageStoreFast(srt.out_guide_ns_img, pc, float4(rt_common::oct_encode_f2(Ns0), 0.0f, 0.0f));
  }
  /* When full-res, temporal off, and denoise off (e.g. DLSS-RR raw input), pass through 1:1. */
  if (res_scale == 1 && !use_temporal && !do_denoise) {
    float4 raw0 = texelFetch(srt.raw_rtgi_tx, pc, 0);
    if (write_temp) {
      imageStoreFast(srt.accum_rtgi_img, pc, raw0);
      imageStoreFast(srt.out_moments_img, pc, float4(0.0f));
    }
    imageStoreFast(srt.init_svgf_img, pc, float4(raw0.rgb, (raw0.a > 1e-4f) ? 0.0f : -1.0f));
    return;
  }

  /* Bilateral upsample + YCoCg & scalar luminance 3x3 spatial moments + firefly stats. */
  float4 upsum = float4(0.0f);
  float wsum = 0.0f;
  float3 m1 = float3(0.0f);
  float3 m2 = float3(0.0f);
  float mwt = 0.0f;
  float lm1 = 0.0f;
  float lm2 = 0.0f;
  float lmwt = 0.0f;
  float nb_l_sum = 0.0f;
  float nb_l_max1 = 0.0f;
  float nb_l_max2 = 0.0f;
  int nb_plane_cnt = 0;

  for (int dy = -1; dy <= 1; dy++) {
    for (int dx = -1; dx <= 1; dx++) {
      int2 tc = clamp_px(base_tc + int2(dx, dy), trace_sz);
      float4 sv = texelFetch(srt.raw_rtgi_tx, tc, 0);
      if (sv.a > 0.0f) {
        int2 ref_pc = clamp_px(tc * res_scale + sub_off, full_sz);
        float nd = load_d_std(srt.depth_tx, ref_pc, full_sz);
        if (!is_sky(nd)) {
          float nz = rt_common::fast_linear_z(view, nd);
          float3 nN = load_geom_normal(srt.prepass_normal_tx, ref_pc, full_sz);
          float n_dot = dot(N0, nN);
          float wz = exp(-abs(nz - lin_z) / max(lin_z * 0.05f, 1e-3f));
          float wn = (n_dot >= 0.55f) ? pow(max(n_dot, 0.0f), 3.0f) : 0.0f;
          float w = wz * wn * ((dx == 0 && dy == 0) ? 1.0f : 0.5f);
          if (w > 1e-5f) {
            upsum += sv * w;
            wsum += w;
          }
          float3 ycc = rgb_to_ycocg(sv.rgb);
          float mw = wz * ((n_dot >= 0.55f) ? 1.0f : 0.0f);
          m1 += ycc * mw;
          m2 += ycc * ycc * mw;
          mwt += mw;

          float sl = rt_common::svgf_luma(sv.rgb);
          float lw = wz * wn;
          lm1 += sl * lw;
          lm2 += sl * sl * lw;
          lmwt += lw;

          if (!(dx == 0 && dy == 0) && n_dot >= 0.55f &&
              abs(nz - lin_z) < max(lin_z * 0.04f, 0.02f))
          {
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

  /* At full-res keep exact 1:1 pixel before history blend (zero compounding blur). */
  float4 cur = (res_scale == 1) ? texelFetch(srt.raw_rtgi_tx, pc, 0) :
                                  ((wsum > 1e-5f) ? (upsum / wsum) :
                                                    texelFetch(srt.raw_rtgi_tx, base_tc, 0));
  if (cur.a <= 1e-4f) {
    if (write_temp) {
      imageStoreFast(srt.accum_rtgi_img, pc, float4(0.0f));
      imageStoreFast(srt.out_moments_img, pc, float4(0.0f));
    }
    imageStoreFast(srt.init_svgf_img, pc, float4(0.0f, 0.0f, 0.0f, -1.0f));
    return;
  }

  /* Same-plane 3x3 outlier firefly clamp: eliminates isolated single-pixel corner spikes BEFORE
   * temporal accumulation or SVGF A-Trous can stamp them into 3x3/5x5 bright squares. */
  float cur_l = rt_common::svgf_luma(cur.rgb);
  if (nb_plane_cnt >= 3 && cur_l > 1e-4f) {
    const float nb_mean = nb_l_sum / float(nb_plane_cnt);
    const float firefly_ceil = max(nb_l_max2 * 1.4f + 0.05f, nb_mean * 2.2f + 0.08f);
    if (cur_l > firefly_ceil) {
      cur.rgb *= firefly_ceil / cur_l;
      cur_l = firefly_ceil;
    }
  }
  const float l_mean = (lmwt > 1e-5f) ? (lm1 / lmwt) : cur_l;
  const float var_spatial = max((lmwt > 1e-5f) ? (lm2 / lmwt - l_mean * l_mean) : 0.0f, 0.0f);

  float out_m1 = cur_l;
  float out_m2 = cur_l * cur_l;
  float hist_len = 1.0f;
  float init_var = max(var_spatial * 4.0f, 1e-3f);

  if (use_temporal) {
    const bool is_static = (flags & RTGI_FLAG_STATIC_CAMERA) != 0;
    const bool is_dyn = (flags & RTGI_FLAG_SCENE_DYNAMIC) != 0;
    const bool is_prog = (flags & RTGI_FLAG_PROGRESSIVE) != 0 && !is_dyn;
    bool reproj_ok = false;
    float4 hist = float4(0.0f);
    float4 hmom = float4(0.0f);

    if (is_static && !is_dyn) {
      float2 prev_zn = texelFetch(srt.history_depth_tx, pc, 0).rg;
      if (rt_common::svgf_reproj_consistent(prev_zn, lin_z, N0, 0.05f, 0.85f)) {
        hist = texelFetch(srt.history_rtgi_tx, pc, 0);
        hmom = texelFetch(srt.history_moments_tx, pc, 0);
        reproj_ok = (hist.a > 0.0f && hmom.b > 0.5f);
      }
    }
    else {
      float2 prev_uv = uv;
      bool have_prev_uv = false;
      const float3 P = view.point_screen_to_world(float3(uv, d_std));
      const float4 prev_clip = srt.rtgi.history_persmat * float4(P, 1.0f);
      const float expected_prev_z = rt_common::expected_prev_linear_z(
          srt.rtgi.history_persmat, prev_clip);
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
        if (rt_common::svgf_reproj_consistent(prev_zn, expected_prev_z, N0, 0.07f, 0.72f)) {
          hist = textureLod(srt.history_rtgi_tx, prev_uv, 0.0f);
          hmom = textureLod(srt.history_moments_tx, prev_uv, 0.0f);
          reproj_ok = (hist.a > 0.0f && hmom.b > 0.5f);
        }
      }
    }

    if (reproj_ok) {
      if (is_static && is_prog) {
        hist_len = min(hmom.b + 1.0f, 4096.0f);
        float alpha_col = 1.0f / hist_len;
        float alpha_mom = max(0.05f, 1.0f / hist_len);
        cur.rgb = mix(hist.rgb, cur.rgb, alpha_col);
        out_m1 = mix(max(hmom.x, 0.0f), cur_l, alpha_mom);
        out_m2 = mix(max(hmom.y, 0.0f), cur_l * cur_l, alpha_mom);
        float var_temp = max(out_m2 - out_m1 * out_m1, 0.0f);
        init_var = var_temp / (1.0f + hist_len * 0.25f);
      }
      else {
        hist_len = min(hmom.b + 1.0f, 32.0f);
        float max_blend = clamp(srt.rtgi.params1.y, 0.0f, is_static ? 0.94f : 0.90f);
        float alpha_col = max(1.0f - max_blend, 1.0f / hist_len);
        float alpha_mom = max(0.2f, 1.0f / hist_len);

        float3 mean = (mwt > 1e-5f) ? (m1 / mwt) : rgb_to_ycocg(cur.rgb);
        float3 var = max((mwt > 1e-5f) ? (m2 / mwt - mean * mean) : float3(0.0f), float3(0.0f));
        float3 sigma = sqrt(var);
        float3 hycc = rgb_to_ycocg(hist.rgb);
        float gamma = is_static ? 3.5f : 2.0f;
        hycc = clamp(hycc, mean - sigma * gamma, mean + sigma * gamma);
        cur.rgb = mix(ycocg_to_rgb(hycc), cur.rgb, alpha_col);

        out_m1 = mix(max(hmom.x, 0.0f), cur_l, alpha_mom);
        out_m2 = mix(max(hmom.y, 0.0f), cur_l * cur_l, alpha_mom);
        float var_temp = max(out_m2 - out_m1 * out_m1, 0.0f);
        init_var = (hist_len < 4.0f) ?
                       mix(max(var_spatial * (4.0f / hist_len), var_temp),
                           var_temp,
                           (hist_len - 1.0f) / 3.0f) :
                       var_temp;
      }
    }
  }

  if (write_temp) {
    imageStoreFast(srt.accum_rtgi_img, pc, cur);
    imageStoreFast(srt.out_moments_img, pc, float4(out_m1, out_m2, hist_len, init_var));
  }
  imageStoreFast(srt.init_svgf_img, pc, float4(cur.rgb, max(init_var, 0.0f)));
}

[[compute, local_size(8, 8)]]
void rtgi_spatial_comp([[resource_table]] const SpatialResources &srt,
                       [[global_invocation_id]] const uint3 global_id)
{
  const int2 full_sz = srt.rtgi.screen.zw;
  const int2 pc = int2(global_id.xy);
  if (pc.x >= full_sz.x || pc.y >= full_sz.y) {
    return;
  }

  const int flags = srt.rtgi.config.w;
  const bool is_final = (flags & RTGI_FLAG_FINAL_PASS) != 0;
  const bool bypass_denoise = (flags & RTGI_FLAG_BYPASS_DENOISE) != 0;
  if (bypass_denoise) {
    const float4 raw0 = texelFetch(srt.src_rtgi_tx, pc, 0);
    if (raw0.a <= 1e-4f) {
      imageStoreFast(srt.out_rtgi_img, pc, float4(0.0f, 0.0f, 0.0f, 0.0f));
      return;
    }
    float3 c_rgb = any(isnan(raw0.rgb)) || any(isinf(raw0.rgb)) ? float3(0.0f) :
                                                                  max(raw0.rgb, float3(0.0f));
    float nb_sum = 0.0f, nb_max1 = 0.0f, nb_max2 = 0.0f;
    int nb_cnt = 0;
    for (int dy = -1; dy <= 1; dy++) {
      for (int dx = -1; dx <= 1; dx++) {
        if (dx == 0 && dy == 0) {
          continue;
        }
        int2 sc = clamp_px(pc + int2(dx, dy), full_sz);
        float4 sv = texelFetch(srt.src_rtgi_tx, sc, 0);
        if (sv.a > 1e-4f) {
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
      float cl = rt_common::svgf_luma(c_rgb);
      float ceil_l = max(nb_max2 * 1.4f + 0.05f, (nb_sum / float(nb_cnt)) * 2.2f + 0.08f);
      if (cl > ceil_l && cl > 1e-4f) {
        c_rgb *= ceil_l / cl;
      }
    }
    float3 out_rgb = c_rgb * max(srt.rtgi.params0.x, 0.0f);
    out_rgb = any(isnan(out_rgb)) || any(isinf(out_rgb)) ? float3(0.0f) : max(out_rgb, float3(0.0f));
    imageStoreFast(srt.out_rtgi_img, pc, float4(out_rgb, 1.0f));
    return;
  }
  const float2 zn0 = texelFetch(srt.lin_depth_tx, pc, 0).rg;
  if (rt_common::svgf_is_sky_zn(zn0)) {
    imageStoreFast(srt.out_rtgi_img, pc, float4(0.0f, 0.0f, 0.0f, is_final ? 0.0f : -1.0f));
    return;
  }

  const float4 center = texelFetch(srt.src_rtgi_tx, pc, 0);
  if (center.a < 0.0f) {
    imageStoreFast(srt.out_rtgi_img, pc, float4(0.0f, 0.0f, 0.0f, is_final ? 0.0f : -1.0f));
    return;
  }

  const float radius_param = srt.rtgi.params0.w;
  const int step = srt.rtgi.extra.w;
  const bool do_atrous = (flags & RTGI_FLAG_DENOISE) != 0 && (radius_param > 1e-3f) && (step > 0);
  float3 out_rgb = center.rgb;
  float out_var = max(center.a, 0.0f);

  if (do_atrous) {
    /* 3x3 Gaussian variance pre-filter. */
    float var_sum = 0.0f;
    float var_wsum = 0.0f;
    for (int dy = -1; dy <= 1; dy++) {
      for (int dx = -1; dx <= 1; dx++) {
        int2 vc = clamp_px(pc + int2(dx, dy), full_sz);
        float sv_a = texelFetch(srt.src_rtgi_tx, vc, 0).a;
        if (sv_a >= 0.0f) {
          float kv = ((dx == 0) ? 1.0f : 0.5f) * ((dy == 0) ? 1.0f : 0.5f);
          var_sum += sv_a * kv;
          var_wsum += kv;
        }
      }
    }
    const float var_filt = (var_wsum > 1e-5f) ? (var_sum / var_wsum) : out_var;

    if (out_var > 1e-7f || var_filt > 1e-7f) {
      const float lin_z = zn0.x;
      const float3 Ng0 = rt_common::svgf_unpack_normal_f32(zn0.y);
      const float3 Ns0 = rt_common::oct_to_dir(texelFetch(srt.guide_ns_tx, pc, 0).rg);

      const float z_xp = texelFetch(srt.lin_depth_tx, clamp_px(pc + int2(1, 0), full_sz), 0).r;
      const float z_xm = texelFetch(srt.lin_depth_tx, clamp_px(pc - int2(1, 0), full_sz), 0).r;
      const float z_yp = texelFetch(srt.lin_depth_tx, clamp_px(pc + int2(0, 1), full_sz), 0).r;
      const float z_ym = texelFetch(srt.lin_depth_tx, clamp_px(pc - int2(0, 1), full_sz), 0).r;
      const float2 grad_z = rt_common::svgf_depth_grad(lin_z, z_xp, z_xm, z_yp, z_ym);

      const bool is_prog = (flags & RTGI_FLAG_PROGRESSIVE) != 0;
      const float prog_decay = is_prog ?
                                   (1.0f / sqrt(1.0f + float(max(srt.rtgi.extra.z, 0)) * 0.30f)) :
                                   1.0f;
      const float phi_l = max(radius_param * 5.0f * prog_decay, 0.05f);
      const float l0 = rt_common::svgf_luma(center.rgb);
      const float var_safe = min(var_filt, l0 * l0 * 4.0f + 0.25f);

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
          float4 sv = texelFetch(srt.src_rtgi_tx, sc, 0);
          if (sv.a < 0.0f) {
            continue;
          }
          float s_z = s_zn.x;
          float3 sNg = rt_common::svgf_unpack_normal_f32(s_zn.y);
          /* Hard sharp-corner cutoff (rejects 60-90 deg walls/creases, passes smooth low-poly facets). */
          if (dot(Ng0, sNg) < 0.55f) {
            continue;
          }
          float3 sNs = rt_common::oct_to_dir(texelFetch(srt.guide_ns_tx, sc, 0).rg);

          float k_w = ((dx == 0) ? 1.0f : 0.5f) * ((dy == 0) ? 1.0f : 0.5f);
          float w_z = rt_common::svgf_weight_depth(lin_z, s_z, off, grad_z, 1.5f);
          float w_ns = rt_common::svgf_weight_normal(Ns0, sNs, 24.0f);
          float w_l = rt_common::svgf_weight_luma(
              l0, rt_common::svgf_luma(sv.rgb), var_safe, phi_l);
          float w = k_w * w_z * w_ns * w_l;
          if (w > 1e-5f) {
            sum_c += sv.rgb * w;
            sum_w += w;
            sum_w2_var += w * w * sv.a;
          }
        }
      }

      out_rgb = sum_c / sum_w;
      out_var = sum_w2_var / max(sum_w * sum_w, 1e-8f);
    }
  }

  if (is_final) {
    out_rgb *= max(srt.rtgi.params0.x, 0.0f);
    out_rgb = any(isnan(out_rgb)) || any(isinf(out_rgb)) ? float3(0.0f) : max(out_rgb, float3(0.0f));
    imageStoreFast(srt.out_rtgi_img, pc, float4(out_rgb, 1.0f));
  }
  else {
    out_rgb = any(isnan(out_rgb)) || any(isinf(out_rgb)) ? float3(0.0f) : max(out_rgb, float3(0.0f));
    imageStoreFast(srt.out_rtgi_img, pc, float4(out_rgb, max(out_var, 0.0f)));
  }
}

}  // namespace eevee::rtgi

PipelineCompute eevee_rtgi_trace(eevee::rtgi::rtgi_trace_comp);
PipelineCompute eevee_rtgi_restir_spatial(eevee::rtgi::rtgi_restir_spatial_comp);
PipelineCompute eevee_rtgi_temporal(eevee::rtgi::rtgi_temporal_comp);
PipelineCompute eevee_rtgi_spatial(eevee::rtgi::rtgi_spatial_comp);
