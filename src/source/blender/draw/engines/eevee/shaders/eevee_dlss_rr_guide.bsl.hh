/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * NVIDIA DLSS Ray Reconstruction guide packer and transmittance-alpha-preserving composer
 * (supports both 1:1 DLAA and sub-resolution super-resolution upscaling).
 */

#pragma once

#include "draw_view.bsl.hh"
#include "eevee_closure.bsl.hh"
#include "eevee_defines.hh"
#include "eevee_dlss_rr_shared.hh"
#include "eevee_gbuffer_read.bsl.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "eevee_velocity_shared.hh"
#include "gpu_shader_math_vector_safe.bsl.hh"
#include "gpu_shader_utildefines.bsl.hh"

namespace eevee::dlss_rr {

struct GuidePackResources {
  [[uniform(0)]] const DLSSRRGuideData &guide;
  [[sampler(0)]] sampler2DDepth depth_tx;
  [[sampler(1)]] sampler2D prepass_normal_tx;
  [[sampler(2)]] sampler2D vector_tx;
  [[sampler(3)]] sampler2D rtr_hit_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_diff_albedo_img;
  [[image(1, write, SFLOAT_16_16_16_16)]] image2D out_spec_albedo_img;
  [[image(2, write, SFLOAT_16_16_16_16)]] image2D out_normal_rough_img;
  [[image(3, write, SFLOAT_32)]] image2D out_lin_depth_img;
  [[image(4, write, SFLOAT_16_16)]] image2D out_motion_img;
  [[image(5, write, SFLOAT_16)]] image2D out_hit_dist_img;
  [[image(6, write, SFLOAT_16_16)]] image2D out_spec_motion_img;
};

struct ComposeResources {
  [[uniform(0)]] const DLSSRRGuideData &guide;
  [[sampler(0)]] sampler2D rr_out_tx;
  [[sampler(1)]] sampler2D src_alpha_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_combined_img;
};

[[compute, local_size(8, 8)]]
void dlss_rr_guide_pack_comp([[resource_table]] const GuidePackResources &srt,
                             [[resource_table]] const ::gbuffer::Reader &gbuf_reader,
                             [[resource_table]] const draw::View &views,
                             [[global_invocation_id]] const uint3 global_id)
{
  const int2 full_sz = srt.guide.config.xy;
  const int2 pc = int2(global_id.xy);
  if (pc.x >= full_sz.x || pc.y >= full_sz.y) {
    return;
  }

  const int flags = srt.guide.config.z;
  const bool has_rtr = (flags & DLSS_RR_FLAG_HAS_RTR_HIT_DIST) != 0;
  const bool has_prev = (flags & DLSS_RR_FLAG_HAS_PREV_PERSMAT) != 0;
  const bool use_mv = (flags & DLSS_RR_FLAG_USE_INTERFRAME_MV) != 0;

  const float d_std = reverse_z::read(texelFetch(srt.depth_tx, pc, 0).r);
  const bool is_sky = (d_std >= 0.999999f);

  const ViewMatrices view = views.get(0);
  const float2 uv = (float2(pc) + 0.5f) / float2(full_sz);

  float3 diff_albedo = float3(0.0f);
  float3 spec_albedo = float3(0.0f);
  float3 best_N = float3(0.0f);
  float best_rough = 1.0f;
  float lin_depth = 1e5f;
  float2 mv_px = float2(0.0f);
  float2 spec_mv_px = float2(0.0f);
  float hit_dist = 0.0f;

  if (!is_sky) {
    const float3 P_view = view.point_screen_to_view(float3(uv, d_std));
    lin_depth = max(-P_view.z, 1e-4f);

    const ::gbuffer::Layers gbuf = gbuf_reader.read_layers(pc);
    const uchar cnt = gbuf.header.closure_len();
    bool has_spec = false;
    bool has_diff = false;
    for (int i = 0; i < 3; i++) [[unroll]] {
      if (i < int(cnt)) {
        ClosureUndetermined cl = gbuf.layer[i];
        if (cl.type == CLOSURE_BSDF_DIFFUSE_ID || cl.type == CLOSURE_BSSRDF_BURLEY_ID ||
            cl.type == CLOSURE_BSDF_TRANSLUCENT_ID)
        {
          diff_albedo += max(cl.color, float3(0.0f));
          if (!has_diff && !has_spec) {
            best_N = safe_normalize(cl.N);
            best_rough = 1.0f;
          }
          has_diff = true;
        }
        else if (cl.type == CLOSURE_BSDF_MICROFACET_GGX_REFLECTION_ID) {
          float r = clamp(closure_apparent_roughness_get(cl), 0.02f, 1.0f);
          if (!has_spec || r < best_rough) {
            has_spec = true;
            spec_albedo = max(cl.color, float3(0.0f));
            best_N = safe_normalize(cl.N);
            best_rough = r;
          }
        }
        else if (cl.type == CLOSURE_BSDF_MICROFACET_GGX_REFRACTION_ID) {
          float r = clamp(closure_apparent_roughness_get(cl), 0.02f, 1.0f);
          if (!has_spec) {
            spec_albedo = max(cl.color, float3(0.0f));
            best_N = safe_normalize(cl.N);
            best_rough = r;
          }
        }
      }
    }

    if (dot(best_N, best_N) < 1e-4f) {
      float3 raw_n = texelFetch(srt.prepass_normal_tx, pc, 0).rgb;
      if (dot(raw_n, raw_n) > 1e-4f) {
        best_N = safe_normalize(raw_n * 2.0f - 1.0f);
      }
      else {
        best_N = float3(0.0f, 0.0f, 1.0f);
      }
    }

    const float3 P_world = view.point_view_to_world(P_view);
    bool surface_has_obj_mv = false;

    if (use_mv) {
      const float4 vel = texelFetch(srt.vector_tx, pc, 0);
      if (vel.x != VELOCITY_INVALID && abs(vel.x) < 16.0f && abs(vel.y) < 16.0f) {
        /* vector_tx stores UV delta packed by velocity::pack() (* 0.01f); unpack by * 100.0f. */
        mv_px = (vel.xy * 100.0f) * float2(full_sz);
        surface_has_obj_mv = (dot(vel.xy, vel.xy) > 1e-10f);
      }
      else if (has_prev) {
        const float4 prev_clip = srt.guide.prev_persmat * float4(P_world, 1.0f);
        const float4 curr_clip = srt.guide.curr_persmat * float4(P_world, 1.0f);
        if (prev_clip.w > 1e-5f && curr_clip.w > 1e-5f) {
          const float2 prev_uv = (prev_clip.xy / prev_clip.w) * 0.5f + 0.5f;
          const float2 curr_uv = (curr_clip.xy / curr_clip.w) * 0.5f + 0.5f;
          mv_px = (prev_uv - curr_uv) * float2(full_sz);
        }
      }
    }
    spec_mv_px = mv_px;

    if (has_rtr) {
      float raw_hd = textureLod(srt.rtr_hit_tx, uv, 0.0f).w;
      /* Smooth stochastic 1-SPP specular hit distance on rough glossy surfaces (3x3 depth-aware
       * filter) so noisy rock-vs-sky hit jumps at horizons do not split DLSS-RR's denoising kernel
       * and create white horizon speckles. Sharp mirrors (<= 0.05) keep exact 1:1 hit distance. */
      if (best_rough > 0.05f) {
        float hd_sum = 0.0f;
        float hd_cnt = 0.0f;
        const float2 inv_sz = 1.0f / float2(full_sz);
        for (int dy = -1; dy <= 1; dy++) {
          for (int dx = -1; dx <= 1; dx++) {
            int2 qpc = clamp(pc + int2(dx, dy), int2(0), full_sz - int2(1));
            float qd = reverse_z::read(texelFetch(srt.depth_tx, qpc, 0).r);
            if (qd < 0.999999f) {
              float sh = textureLod(srt.rtr_hit_tx, (float2(qpc) + 0.5f) * inv_sz, 0.0f).w;
              if (sh > 0.0f && !isnan(sh) && !isinf(sh)) {
                hd_sum += min(sh, 100.0f);
                hd_cnt += 1.0f;
              }
            }
          }
        }
        if (hd_cnt > 0.5f) {
          raw_hd = hd_sum / hd_cnt;
        }
      }
      if (raw_hd > 0.0f && !isnan(raw_hd) && !isinf(raw_hd)) {
        hit_dist = raw_hd;
        /* Virtual reflection motion vector (Ray Tracing Gems Ch. 32.4.3) restricted to sharp
         * specular reflectors (rough < 0.08) where hit_dist is deterministic; rough surfaces keep
         * clean surface motion so stochastic hit-distance jumps never corrupt horizon tracking. */
        if (use_mv && has_prev && !surface_has_obj_mv && view.is_perspective() &&
            best_rough < 0.08f)
        {
          const float3 V_ws = safe_normalize(view.position() - P_world);
          const float3 P_virt = P_world - V_ws * min(hit_dist, 1000.0f);
          const float4 pv_clip = srt.guide.prev_persmat * float4(P_virt, 1.0f);
          const float4 cv_clip = srt.guide.curr_persmat * float4(P_virt, 1.0f);
          if (pv_clip.w > 1e-4f && cv_clip.w > 1e-4f) {
            const float2 pv_uv = (pv_clip.xy / pv_clip.w) * 0.5f + 0.5f;
            const float2 cv_uv = (cv_clip.xy / cv_clip.w) * 0.5f + 0.5f;
            const float2 virt_mv = (pv_uv - cv_uv) * float2(full_sz);
            const float max_delta = float(max(full_sz.x, full_sz.y)) * 0.5f;
            if (!any(isnan(virt_mv)) && !any(isinf(virt_mv)) &&
                length(virt_mv - mv_px) < max_delta)
            {
              const float rough_blend = smoothstep(0.02f, 0.08f, best_rough);
              spec_mv_px = mix(virt_mv, mv_px, rough_blend);
            }
          }
        }
      }
    }

    /* Transform shading normal into right-handed View space (+Z toward camera) matching Vulkan
     * NGX DLSS-RR normal convention across RR2_F, Transformer E, and CNN D presets. */
    best_N = safe_normalize(view.normal_world_to_view(best_N));
  }
  else if (use_mv && has_prev && view.is_perspective()) {
    const float3 dir_view = view.point_screen_to_view(float3(uv, 0.5f));
    const float3 dir_world = safe_normalize((view.viewinv * float4(dir_view, 0.0f)).xyz());
    const float4 prev_clip = srt.guide.prev_persmat * float4(dir_world, 0.0f);
    const float4 curr_clip = srt.guide.curr_persmat * float4(dir_world, 0.0f);
    if (prev_clip.w > 1e-5f && curr_clip.w > 1e-5f) {
      const float2 prev_uv = (prev_clip.xy / prev_clip.w) * 0.5f + 0.5f;
      const float2 curr_uv = (curr_clip.xy / curr_clip.w) * 0.5f + 0.5f;
      mv_px = (prev_uv - curr_uv) * float2(full_sz);
      spec_mv_px = mv_px;
    }
  }

  diff_albedo = any(isnan(diff_albedo)) || any(isinf(diff_albedo)) ? float3(0.0f) : diff_albedo;
  spec_albedo = any(isnan(spec_albedo)) || any(isinf(spec_albedo)) ? float3(0.0f) : spec_albedo;
  mv_px = any(isnan(mv_px)) || any(isinf(mv_px)) ? float2(0.0f) : mv_px;
  spec_mv_px = any(isnan(spec_mv_px)) || any(isinf(spec_mv_px)) ? mv_px : spec_mv_px;

  imageStoreFast(srt.out_diff_albedo_img, pc, float4(diff_albedo, 1.0f));
  imageStoreFast(srt.out_spec_albedo_img, pc, float4(spec_albedo, 1.0f));
  imageStoreFast(srt.out_normal_rough_img, pc, float4(best_N, best_rough));
  imageStoreFast(srt.out_lin_depth_img, pc, float4(lin_depth, 0.0f, 0.0f, 0.0f));
  imageStoreFast(srt.out_motion_img, pc, float4(mv_px, 0.0f, 0.0f));
  imageStoreFast(srt.out_spec_motion_img, pc, float4(spec_mv_px, 0.0f, 0.0f));
  if (has_rtr) {
    imageStoreFast(srt.out_hit_dist_img, pc, float4(hit_dist, 0.0f, 0.0f, 0.0f));
  }
}

[[compute, local_size(8, 8)]]
void dlss_rr_compose_comp([[resource_table]] const ComposeResources &srt,
                          [[global_invocation_id]] const uint3 global_id)
{
  const int2 out_sz = srt.guide.out_extent.xy;
  const int2 pc = int2(global_id.xy);
  if (pc.x >= out_sz.x || pc.y >= out_sz.y) {
    return;
  }

  const float2 uv = (float2(pc) + 0.5f) / float2(out_sz);
  const float4 src = textureLod(srt.src_alpha_tx, uv, 0.0f);
  float3 rr_rgb = texelFetch(srt.rr_out_tx, pc, 0).rgb;
  if (any(isnan(rr_rgb)) || any(isinf(rr_rgb))) {
    rr_rgb = src.rgb;
  }
  rr_rgb = max(rr_rgb, float3(0.0f));
  /* Strictly preserve combined_tx.a (transmittance alpha: 0.0 = opaque, 1.0 = sky). */
  imageStoreFast(srt.out_combined_img, pc, float4(rr_rgb, src.a));
}

}  // namespace eevee::dlss_rr

PipelineCompute eevee_dlss_rr_guide_pack(eevee::dlss_rr::dlss_rr_guide_pack_comp);
PipelineCompute eevee_dlss_rr_compose(eevee::dlss_rr::dlss_rr_compose_comp);
