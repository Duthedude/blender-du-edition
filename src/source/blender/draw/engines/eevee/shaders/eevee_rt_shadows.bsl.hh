/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Hardware Ray-Traced Shadows (RT Shadows) with physical contact hardening.
 * Uses Vulkan VK_KHR_ray_query for SUN (cone), POINT/SPOT (disk), and AREA (rect/ellipse).
 */

#pragma once

#include "draw_view.bsl.hh"
#include "eevee_defines.hh"
#include "eevee_gbuffer_read.bsl.hh"
#include "eevee_light_data.bsl.hh"
#include "eevee_light_shared.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "eevee_rt_light_loop.bsl.hh"
#include "eevee_rt_shadows_shared.hh"
#include "gpu_shader_math_vector_safe.bsl.hh"
#include "gpu_shader_utildefines.bsl.hh"

namespace eevee::rt_shadows {

struct TraceResources {
  [[uniform(0)]] const RTShadowsData &rts;
  [[sampler(0)]] sampler2DDepth depth_tx;
  [[sampler(1)]] sampler2D prepass_normal_tx;
  [[acceleration_structure(0)]] const accelerationStructure scene_tlas;
  /* RG16F: R = raw visibility [0..1], G = avg occluder hit distance (meters) */
  [[image(0, write, SFLOAT_16_16)]] image2D raw_shadow_img;
  [[storage(11, write)]] int4 (&rts_primary_light_buf)[];
  /* TDR band Y offset in pixels (0 when not banded). */
  [[push_constant]] const int band_y;
};

struct TemporalResources {
  [[uniform(0)]] const RTShadowsData &rts;
  [[sampler(0)]] sampler2DDepth depth_tx;
  [[sampler(1)]] sampler2D prepass_normal_tx;
  [[sampler(2)]] sampler2D raw_shadow_tx;
  [[sampler(3)]] sampler2D history_shadow_tx;
  [[sampler(4)]] sampler2D history_depth_tx;
  [[image(0, write, SFLOAT_16_16)]] image2D accum_shadow_img;
  [[image(1, write, SFLOAT_32_32)]] image2D out_lin_depth_img;
};

struct SpatialResources {
  [[uniform(0)]] const RTShadowsData &rts;
  [[sampler(0)]] sampler2DDepth depth_tx;
  [[sampler(1)]] sampler2D prepass_normal_tx;
  [[sampler(2)]] sampler2D accum_shadow_tx;
  [[image(0, write, SFLOAT_16)]] image2D out_shadow_img;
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

float ign_noise(int2 px, int frame)
{
  float2 p = float2(px) + float(frame % 64) * float2(5.588238f, 3.194513f);
  return fract(52.9829189f * fract(0.06711056f * p.x + 0.00583715f * p.y));
}

float2 r2_sequence(int index, float jitter)
{
  const float g = 1.32471795724f;
  const float a1 = 1.0f / g;
  const float a2 = 1.0f / (g * g);
  return fract(float2(jitter, fract(jitter * 1.61803398875f)) +
               float(index + 1) * float2(a1, a2));
}

void build_orthonormal_basis(float3 N, float3 &T, float3 &B)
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

float3 load_geom_normal(sampler2D prepass_normal_tx, int2 c, int2 sz)
{
  float3 raw = texelFetch(prepass_normal_tx, clamp_px(c, sz), 0).rgb;
  if (dot(raw, raw) > 1e-4f) {
    return safe_normalize(raw * 2.0f - 1.0f);
  }
  return float3(0.0f, 0.0f, 1.0f);
}

float light_rts_score(const LightData &l, float3 ref_pos, bool is_local)
{
  const float power = max(l.point_power, l.shape_power);
  const float luma = dot(max(l.color, float3(0.0f)), float3(0.2126f, 0.7152f, 0.0722f));
  if (is_local) {
    const float3 d = l.position() - ref_pos;
    return (luma * power) / (1.0f + dot(d, d));
  }
  return luma * power;
}

int select_primary_light_idx(const LightRenderData &ld, int affect_mask, float3 ref_pos)
{
  const LightCullingData &cull = ld.light_cull_buf;
  int best_idx = -1;
  float best_score = 1e-6f;
  if ((affect_mask & RTS_AFFECT_SUN) != 0) {
    for (uint i = cull.local_lights_len; i < cull.items_count; i++) {
      const LightData l = ld.light_buf[i];
      if (l.tilemap_index == LIGHT_NO_SHADOW) {
        continue;
      }
      const float score = light_rts_score(l, ref_pos, false);
      if (score > best_score) {
        best_score = score;
        best_idx = int(i);
      }
    }
    if (best_idx >= 0) {
      return best_idx;
    }
  }
  for (uint i = 0u; i < cull.visible_count; i++) {
    const LightData l = ld.light_buf[i];
    if (l.tilemap_index == LIGHT_NO_SHADOW) {
      continue;
    }
    const bool ok = (is_area_light(l.type) && (affect_mask & RTS_AFFECT_AREA) != 0) ||
                    (is_point_light(l.type) && (affect_mask & RTS_AFFECT_PUNCTUAL) != 0);
    if (!ok) {
      continue;
    }
    const float score = light_rts_score(l, ref_pos, true);
    if (score > best_score) {
      best_score = score;
      best_idx = int(i);
    }
  }
  return best_idx;
}

[[compute, local_size(8, 8)]]
void rts_trace_comp([[resource_table]] const TraceResources &srt,
                    [[resource_table]] const rt_common::RTSceneBuffers &rt_bufs,
                    [[resource_table]] const LightRenderData &lights,
                    [[resource_table]] const draw::View &views,
                    [[global_invocation_id]] const uint3 global_id)
{
  const int2 full_sz = srt.rts.screen.xy;
  const int2 pc = int2(global_id.xy) + int2(0, srt.band_y);
  if (pc.x >= full_sz.x || pc.y >= full_sz.y) {
    return;
  }

  const ViewMatrices view = views.get(0);
  const int light_idx = select_primary_light_idx(lights, srt.rts.config.y, view.position());
  if (pc.x == 0 && pc.y == 0) {
    srt.rts_primary_light_buf[0] = int4(light_idx, 0, 0, 0);
  }
  const float d_std = load_d_std(srt.depth_tx, pc, full_sz);
  if (is_sky(d_std) || light_idx < 0) {
    imageStoreFast(srt.raw_shadow_img, pc, float4(1.0f, 100.0f, 0.0f, 0.0f));
    return;
  }

  const LightData light = lights.light_buf[light_idx];
  const float2 uv = (float2(pc) + 0.5f) / float2(full_sz);
  const float3 P = view.point_screen_to_world(float3(uv, d_std));
  const float3 V = view.is_perspective() ? safe_normalize(view.position() - P) : view.forward();

  float4 raw_pre = texelFetch(srt.prepass_normal_tx, clamp_px(pc, full_sz), 0);
  float3 N_geom = (dot(raw_pre.rgb, raw_pre.rgb) > 1e-4f) ? safe_normalize(raw_pre.rgb * 2.0f - 1.0f) :
                                                            float3(0.0f, 0.0f, 1.0f);
  if (dot(N_geom, V) < 0.0f) {
    N_geom = -N_geom;
  }

  const float radius_scale = max(srt.rts.params0.x, 0.0f);
  const float normal_bias = srt.rts.params0.y;
  const float max_dist = max(srt.rts.params0.z, 0.05f);
  const int sample_count = clamp(srt.rts.config.x, 1, 32);
  const int frame_idx = srt.rts.screen.z;
  const bool cull_back = (srt.rts.config.z & RTS_FLAG_CULL_BACKFACES) != 0;

  const float cam_dist = view.is_perspective() ? length(view.position() - P) :
                                                 (2.0f / max(abs(view.winmat[0][0]), 1e-4f));
  const float disp_vg_bias = max(raw_pre.a, 0.0f);
  const float eff_bias = max(normal_bias, cam_dist * 3.0e-4f);
  const float3 P_orig = P + N_geom * (eff_bias + disp_vg_bias);

  const bool is_sun = is_sun_light(light.type);
  const bool is_area = is_area_light(light.type);
  const float3 base_dir = is_sun ? safe_normalize(light.sun.direction) :
                                   safe_normalize(light.position() - P);

  /* Quick terminator check: back-facing surfaces relative to sun/point center stay shadowed. */
  if (!is_area && dot(N_geom, base_dir) <= -0.02f) {
    imageStoreFast(srt.raw_shadow_img, pc, float4(0.0f, 0.0f, 0.0f, 0.0f));
    return;
  }

  float3 T, B;
  build_orthonormal_basis(base_dir, T, B);

  const uint ray_flags = ((cull_back || disp_vg_bias > 1e-4f) ?
                              gpu_RayFlagsCullBackFacingTriangles :
                              0u) |
                         gpu_RayFlagsTerminateOnFirstHit;
  /* Instance mask bit 0 is RT_INSTANCE_MASK_SHADOW_CASTER. */
  const uint shadow_mask = 1u;
  const float jitter = ign_noise(pc, frame_idx);

  float vis_sum = 0.0f;
  float hit_t_sum = 0.0f;
  int hit_count = 0;

  for (int s = 0; s < sample_count; s++) {
    float2 u = r2_sequence(frame_idx * sample_count + s, jitter);
    float3 dir = base_dir;
    float t_max = max_dist;

    if (is_sun) {
      /* light.sun.shadow_angle is already the half-angle (see eevee_light.cc). */
      float half_angle = max(light.sun.shadow_angle * radius_scale, 0.0f);
      float cone_r = tan(min(half_angle, 0.45f));
      float2 disk = sample_unit_disk(u) * cone_r;
      dir = safe_normalize(base_dir + T * disk.x + B * disk.y);
    }
    else if (is_area) {
      float2 half_sz = light.area.size * light.area.shadow_scale * radius_scale;
      float2 off = (light.type == LIGHT_ELLIPSE) ? (sample_unit_disk(u) * half_sz) :
                                                   ((u * 2.0f - 1.0f) * half_sz);
      float3 target = light.position() + light.x_axis() * off.x + light.y_axis() * off.y;
      float3 to_l = target - P_orig;
      float dist = length(to_l);
      if (dist > eff_bias * 2.0f) {
        dir = to_l / dist;
        t_max = min(dist - eff_bias, max_dist);
      }
    }
    else {
      float src_r = max(light.spot.local.shadow_radius * radius_scale, 0.0f);
      float2 disk = sample_unit_disk(u) * src_r;
      float3 target = light.position() + T * disk.x + B * disk.y;
      float3 to_l = target - P_orig;
      float dist = length(to_l);
      if (dist > eff_bias * 2.0f) {
        dir = to_l / dist;
        t_max = min(dist - eff_bias, max_dist);
      }
    }

#ifdef GPU_EXT_RAY_QUERY
    rayQuery rq;
    rayQueryInitialize(
        rq, srt.scene_tlas, ray_flags, shadow_mask, P_orig, eff_bias * 0.25f, dir, t_max);
    float transmittance = 1.0f;
    float nearest_alpha_t = 1e9f;
    int alpha_skips = 0;
    while (rayQueryProceed(rq)) {
      if (rayQueryGetIntersectionType(rq, false) == gpu_RayQueryCandidateIntersectionTriangle) {
        const float cand_t = rayQueryGetIntersectionT(rq, false);
        const float alpha = rt_common::rt_candidate_shadow_alpha(
            rt_bufs,
            rayQueryGetIntersectionInstanceId(rq, false),
            rayQueryGetIntersectionPrimitiveIndex(rq, false),
            rayQueryGetIntersectionBarycentrics(rq, false),
            P_orig,
            dir,
            cand_t);
        if (alpha >= 0.995f) {
          rayQueryConfirmIntersection(rq);
          rayQueryTerminate(rq);
          transmittance = 0.0f;
          break;
        }
        if (alpha > 1e-4f) {
          nearest_alpha_t = min(nearest_alpha_t, cand_t);
          transmittance *= (1.0f - alpha);
          if (transmittance <= 0.005f) {
            rayQueryConfirmIntersection(rq);
            rayQueryTerminate(rq);
            transmittance = 0.0f;
            break;
          }
        }
        if (++alpha_skips >= 32) {
          break;
        }
      }
    }
    if (rayQueryGetIntersectionType(rq, true) != gpu_RayQueryCommittedIntersectionNone) {
      hit_t_sum += rayQueryGetIntersectionT(rq, true);
      hit_count++;
    }
    else {
      vis_sum += transmittance;
      if (transmittance < 0.999f && nearest_alpha_t < 1e8f) {
        hit_t_sum += nearest_alpha_t;
        hit_count++;
      }
    }
#else
    vis_sum += 1.0f;
#endif
  }

  const float visibility = vis_sum / float(sample_count);
  const float avg_hit_t = (hit_count > 0) ? (hit_t_sum / float(hit_count)) : 100.0f;
  imageStoreFast(srt.raw_shadow_img, pc, float4(visibility, avg_hit_t, 0.0f, 0.0f));
}

[[compute, local_size(8, 8)]]
void rts_temporal_comp([[resource_table]] const TemporalResources &srt,
                       [[resource_table]] const draw::View &views,
                       [[global_invocation_id]] const uint3 global_id)
{
  const int2 full_sz = srt.rts.screen.xy;
  const int2 pc = int2(global_id.xy);
  if (pc.x >= full_sz.x || pc.y >= full_sz.y) {
    return;
  }

  const int flags = srt.rts.config.z;
  const bool write_depth = (flags & RTS_FLAG_WRITE_LIN_DEPTH) != 0;
  const float d_std = load_d_std(srt.depth_tx, pc, full_sz);
  if (is_sky(d_std)) {
    imageStoreFast(srt.accum_shadow_img, pc, float4(1.0f, 100.0f, 0.0f, 0.0f));
    if (write_depth) {
      imageStoreFast(srt.out_lin_depth_img, pc, float4(1e6f, 0.0f, 0.0f, 0.0f));
    }
    return;
  }

  const ViewMatrices view = views.get(0);
  const float2 uv = (float2(pc) + 0.5f) / float2(full_sz);
  const float lin_z = fast_linear_z(view, d_std);
  if (write_depth) {
    const float3 N_g = load_geom_normal(srt.prepass_normal_tx, pc, full_sz);
    imageStoreFast(srt.out_lin_depth_img, pc, rt_common::svgf_pack_depth_normal(lin_z, N_g));
  }

  float2 cur_val = texelFetch(srt.raw_shadow_tx, pc, 0).rg;

  const bool use_temporal = (flags & RTS_FLAG_TEMPORAL) != 0 &&
                            (flags & RTS_FLAG_VALID_HISTORY) != 0;
  if (!use_temporal) {
    imageStoreFast(srt.accum_shadow_img, pc, float4(cur_val, 0.0f, 0.0f));
    return;
  }

  const bool use_progressive = (flags & RTS_FLAG_PROGRESSIVE) != 0 &&
                               (flags & RTS_FLAG_STATIC_CAMERA) != 0;
  if (use_progressive) {
    const float prev_z = texelFetch(srt.history_depth_tx, pc, 0).r;
    if (abs(prev_z - lin_z) / max(lin_z, 0.05f) < 0.04f) {
      float2 hist_val = texelFetch(srt.history_shadow_tx, pc, 0).rg;
      float n_acc = float(max(srt.rts.screen.w, 1));
      float alpha = 1.0f / (n_acc + 1.0f);
      cur_val.r = mix(hist_val.r, cur_val.r, alpha);
      cur_val.g = mix(hist_val.g, cur_val.g, max(alpha, 0.1f));
    }
    imageStoreFast(srt.accum_shadow_img, pc, float4(cur_val, 0.0f, 0.0f));
    return;
  }

  /* 3x3 variance box for ghosting suppression. */
  float m1 = 0.0f;
  float m2 = 0.0f;
  for (int dy = -1; dy <= 1; dy++) {
    for (int dx = -1; dx <= 1; dx++) {
      float v = texelFetch(srt.raw_shadow_tx, clamp_px(pc + int2(dx, dy), full_sz), 0).r;
      m1 += v;
      m2 += v * v;
    }
  }
  const float mean = m1 / 9.0f;
  const float sigma = sqrt(max(m2 / 9.0f - mean * mean, 0.0f));

  const float3 P = view.point_screen_to_world(float3(uv, d_std));
  const float4 prev_clip = srt.rts.history_persmat * float4(P, 1.0f);
  if (prev_clip.w > 1e-5f) {
    const float2 prev_uv = (prev_clip.xy / prev_clip.w) * 0.5f + 0.5f;
    if (all(greaterThanEqual(prev_uv, float2(0.0f))) && all(lessThan(prev_uv, float2(1.0f)))) {
      const int2 prev_pc = clamp_px(int2(prev_uv * float2(full_sz)), full_sz);
      const float prev_z = texelFetch(srt.history_depth_tx, prev_pc, 0).r;
      const float expected_prev_z = rt_common::expected_prev_linear_z(
          srt.rts.history_persmat, prev_clip);
      if (expected_prev_z > 0.0f &&
          abs(prev_z - expected_prev_z) / max(expected_prev_z, 0.05f) < 0.06f)
      {
        float2 hist_val = textureLod(srt.history_shadow_tx, prev_uv, 0.0f).rg;
        float gamma = mix(1.0f, 2.25f, clamp(cur_val.g / 4.0f, 0.0f, 1.0f));
        float clamped = clamp(hist_val.r, mean - sigma * gamma, mean + sigma * gamma);
        float blend = clamp(srt.rts.params1.x, 0.0f, 0.94f);
        cur_val.r = mix(cur_val.r, clamped, blend);
        cur_val.g = mix(cur_val.g, hist_val.g, blend * 0.7f);
      }
    }
  }

  imageStoreFast(srt.accum_shadow_img, pc, float4(cur_val, 0.0f, 0.0f));
}

[[compute, local_size(8, 8)]]
void rts_spatial_comp([[resource_table]] const SpatialResources &srt,
                      [[resource_table]] const draw::View &views,
                      [[global_invocation_id]] const uint3 global_id)
{
  const int2 full_sz = srt.rts.screen.xy;
  const int2 pc = int2(global_id.xy);
  if (pc.x >= full_sz.x || pc.y >= full_sz.y) {
    return;
  }

  const float d_std = load_d_std(srt.depth_tx, pc, full_sz);
  if (is_sky(d_std)) {
    imageStoreFast(srt.out_shadow_img, pc, float4(1.0f));
    return;
  }

  const float2 center = texelFetch(srt.accum_shadow_tx, pc, 0).rg;
  const float radius_param = srt.rts.params0.w;
  const bool do_denoise = (srt.rts.config.z & RTS_FLAG_DENOISE) != 0 && (radius_param > 1e-3f);
  float vis = center.r;

  if (do_denoise) {
    const ViewMatrices view = views.get(0);
    const float lin_z = fast_linear_z(view, d_std);
    const float3 N0 = load_geom_normal(srt.prepass_normal_tx, pc, full_sz);

    /* Contact hardening: tight blur near occluder (hit_t -> 0), wider in far penumbra. */
    const float penumbra_fac = clamp(center.g / (center.g + 1.5f), 0.08f, 1.0f);
    const float px_radius = clamp(radius_param * 10.0f * penumbra_fac, 1.0f, 14.0f);

    const float ang = ign_noise(pc, srt.rts.screen.z) * 6.28318530718f;
    const float ca = cos(ang);
    const float sa = sin(ang);

    const float2 poisson[8] = {
        float2(-0.613392f, 0.617481f),
        float2(0.170019f, -0.040254f),
        float2(-0.299417f, 0.791925f),
        float2(0.645680f, 0.493210f),
        float2(-0.651784f, 0.717887f),
        float2(0.421003f, 0.027070f),
        float2(-0.817194f, -0.271096f),
        float2(0.977050f, -0.108615f),
    };

    float sum_v = center.r;
    float sum_w = 1.0f;

    for (int i = 0; i < 8; i++) [[unroll]] {
      float2 d = poisson[i];
      float2 rot = float2(d.x * ca - d.y * sa, d.x * sa + d.y * ca) * px_radius;
      int2 sc = clamp_px(pc + int2(round(rot)), full_sz);
      float sd = load_d_std(srt.depth_tx, sc, full_sz);
      if (!is_sky(sd)) {
        float s_z = fast_linear_z(view, sd);
        float3 sN = load_geom_normal(srt.prepass_normal_tx, sc, full_sz);
        float w_z = exp(-abs(s_z - lin_z) / max(lin_z * 0.03f, 1e-3f));
        float w_n = pow(max(dot(N0, sN), 0.0f), 24.0f);
        float w = w_z * w_n;
        if (w > 1e-4f) {
          sum_v += texelFetch(srt.accum_shadow_tx, sc, 0).r * w;
          sum_w += w;
        }
      }
    }
    vis = sum_v / sum_w;
  }

  imageStoreFast(srt.out_shadow_img, pc, float4(clamp(vis, 0.0f, 1.0f), 0.0f, 0.0f, 0.0f));
}

}  // namespace eevee::rt_shadows

PipelineCompute eevee_rt_shadows_trace(eevee::rt_shadows::rts_trace_comp);
PipelineCompute eevee_rt_shadows_temporal(eevee::rt_shadows::rts_temporal_comp);
PipelineCompute eevee_rt_shadows_spatial(eevee::rt_shadows::rts_spatial_comp);
