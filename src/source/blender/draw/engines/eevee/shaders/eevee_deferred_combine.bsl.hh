/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "draw_view.bsl.hh"
#include "eevee_closure.bsl.hh"
#include "eevee_colorspace_lib.bsl.hh"
#include "eevee_gbuffer_read.bsl.hh"
#include "eevee_hiz.bsl.hh"
#include "eevee_renderpass.bsl.hh"
#include "gpu_shader_fullscreen.bsl.hh"
#include "gpu_shader_shared_exponent.bsl.hh"

namespace eevee::deferred {

struct Combine {
  /* NOTE: Both light IDs have a valid specialized assignment of '-1' so only when default is
   * present will we instead dynamically look-up ID from the uniform buffer. */
  [[specialization_constant(false)]] bool render_pass_diffuse_light_enabled;
  [[specialization_constant(false)]] bool render_pass_specular_light_enabled;
  [[specialization_constant(false)]] bool render_pass_normal_enabled;
  [[specialization_constant(false)]] bool render_pass_position_enabled;
  [[specialization_constant(false)]] bool render_passes_denoising_depth_enabled;
  [[specialization_constant(false)]] bool render_passes_denoising_normal_enabled;
  [[specialization_constant(false)]] bool render_passes_denoising_roughness_enabled;
  [[specialization_constant(false)]] bool render_passes_denoising_diffuse_albedo_enabled;
  [[specialization_constant(false)]] bool render_passes_denoising_specular_albedo_enabled;
  [[specialization_constant(false)]] bool use_albedo_roughness_weighting;
  [[specialization_constant(false)]] bool use_radiance_feedback;
  [[specialization_constant(true)]] bool use_split_radiance;
  [[specialization_constant(false)]] bool use_rtao;
  [[specialization_constant(false)]] bool use_rtr;
  [[specialization_constant(false)]] bool use_rtgi;
  [[specialization_constant(false)]] bool use_rtdi;
  [[specialization_constant(0)]] int rt_debug_mode;

  /* Inputs. */
  [[sampler(2)]] usampler2DArray direct_radiance_txs;
  [[sampler(4)]] sampler2D indirect_radiance_1_tx;
  [[sampler(5)]] sampler2D indirect_radiance_2_tx;
  [[sampler(6)]] sampler2D indirect_radiance_3_tx;
  [[sampler(7)]] sampler2D rtao_tx;
  [[sampler(8)]] sampler2D rtr_tx;
  [[sampler(9)]] sampler2D rtgi_tx;
  [[sampler(10)]] sampler2D rtdi_diff_tx;
  [[sampler(11)]] sampler2D rtdi_spec_tx;
  [[sampler(12)]] sampler2D bent_normal_tx;

  [[image(5, read_write, SFLOAT_16_16_16_16)]] image2D radiance_feedback_img;

  float3 load_radiance_direct(int2 texel, uchar i) const
  {
    uint data = texelFetch(direct_radiance_txs, int3(texel, i), 0).r;
    return rgb9e5_decode(data);
  }

  float3 load_radiance_indirect(int2 texel, uchar i) const
  {
    switch (i) {
      case 0:
        return texelFetch(indirect_radiance_1_tx, texel, 0).rgb;
      case 1:
        return texelFetch(indirect_radiance_2_tx, texel, 0).rgb;
      case 2:
        return texelFetch(indirect_radiance_3_tx, texel, 0).rgb;
      default:
        return float3(0);
    }
    return float3(0);
  }
};

struct CombineVertOut {
  [[smooth]] float2 screen_uv;
};

[[vertex]]
void combine_vert([[vertex_id]] const int vert_id,
                  [[position]] float4 &out_position,
                  [[out]] CombineVertOut &v_out)
{
  fullscreen_vertex(vert_id, out_position, v_out.screen_uv);
}

struct CombineFragOut {
  [[frag_color(0)]] float4 combined;
};

/* Activision GTAO / Unity HDRP Albedo-tinted Multi-Bounce AO */
float3 rtao_multibounce(float visibility, float3 albedo)
{
  float3 a = 2.0404f * albedo - 0.3324f;
  float3 b = -4.7951f * albedo + 0.6417f;
  float3 c = 2.7552f * albedo + 0.6903f;
  return max(float3(visibility), ((visibility * a + b) * visibility + c) * visibility);
}

float3 rtao_oct_to_dir(float2 e)
{
  float3 n = float3(e.x, e.y, 1.0f - abs(e.x) - abs(e.y));
  if (n.z < 0.0f) {
    float tx = (1.0f - abs(n.y)) * (n.x >= 0.0f ? 1.0f : -1.0f);
    float ty = (1.0f - abs(n.x)) * (n.y >= 0.0f ? 1.0f : -1.0f);
    n.x = tx;
    n.y = ty;
  }
  float len = length(n);
  return (len > 1e-6f) ? (n / len) : float3(0.0f, 0.0f, 1.0f);
}

/* Jiménez 2016 (GTAO) Soft Spherical-Cap Cone-Cone Specular Occlusion blended with Lagarde. */
float rtao_cone_specular_occlusion(
    float3 N, float3 V, float ao, float3 N_bent, float perceptual_roughness)
{
  float vis = clamp(ao, 0.0f, 1.0f);
  if (vis >= 0.999f) {
    return 1.0f;
  }
  float ndotv = clamp(abs(dot(N, V)), 0.001f, 1.0f);
  float rough = clamp(perceptual_roughness, 0.02f, 1.0f);
  float lagarde_so = clamp(
      pow(max(ndotv + vis, 0.0f), exp2(-16.0f * rough - 1.0f)) - 1.0f + vis, 0.0f, 1.0f);

  float3 R = reflect(-V, N);
  float cos_tv = sqrt(max(1.0f - vis, 0.0f));
  float theta_v = acos(clamp(cos_tv, 0.0f, 1.0f));
  float alpha = max(rough * rough, 0.001f);
  float theta_s = clamp(atan(alpha / sqrt(max(1.0f - alpha * alpha, 1e-4f))), 0.04f, 1.50f);
  float theta_d = acos(clamp(dot(R, N_bent), -1.0f, 1.0f));

  /* Soft AO cone penumbra prevents artificial razor-hard horizon rings on smooth curved metals
   * when distant partial occluders attenuate vis slightly (<1), while deep crevices (vis -> 0)
   * fully occlude reflections pointing away from N_bent. */
  float penumbra = max(2.0f * theta_s, 0.65f);
  float overlap = smoothstep(
      0.0f, 1.0f, clamp((theta_v + penumbra * 0.5f - theta_d) / penumbra, 0.0f, 1.0f));
  float cone_min = lagarde_so * vis;
  float cone_max = clamp(mix(lagarde_so, 1.0f, 0.35f * vis), 0.0f, 1.0f);
  float cone_so = mix(cone_min, cone_max, overlap);
  cone_so = mix(1.0f, cone_so, clamp((1.0f - vis) * 2.5f, 0.0f, 1.0f));

  return clamp(mix(cone_so, lagarde_so, 0.30f + 0.55f * rough), 0.0f, 1.0f);
}

/**
 * Combine light passes to the combined color target and apply surface colors.
 * This also fills the different render passes.
 */
/* Early fragment test is needed to avoid processing fragments background fragments. */
[[fragment, early_fragment_tests]]
void combine_frag([[resource_table]] Combine &srt,
                  [[resource_table]] RenderPassOutput &render_passes,
                  [[resource_table]] const draw::View &views,
                  [[resource_table]] const Uniform &uni,
                  [[resource_table]] const HiZ &hiz,
                  [[resource_table]] const ::gbuffer::Reader &reader,
                  [[frag_coord]] const float4 frag_co,
                  [[in]] const CombineVertOut &v_out,
                  [[out]] CombineFragOut &frag_out)
{
  int2 texel = int2(frag_co.xy);

  const gbuffer::Layers gbuf = reader.read_layers(texel);
  const uchar closure_count = gbuf.header.closure_len();
  const uint3 bin_indices = gbuf.header.bin_index_per_layer();

  float sum_weight = 0.0f;
  float3 diffuse_color =
      render_passes.load_color(texel, uni.uniform_buf.render_pass.diffuse_color_id).rgb;
  float3 diffuse_direct =
      render_passes.load_color(texel, uni.uniform_buf.render_pass.diffuse_light_id).rgb;
  float3 diffuse_indirect = float3(0.0f);
  float3 specular_color =
      render_passes.load_color(texel, uni.uniform_buf.render_pass.specular_color_id).rgb;
  float3 specular_direct =
      render_passes.load_color(texel, uni.uniform_buf.render_pass.specular_light_id).rgb;
  float3 specular_indirect = float3(0.0f);
  float3 out_direct = diffuse_direct + specular_direct;
  float3 out_indirect = float3(0.0f);
  float3 average_normal = float3(0.0f);
  /* Denoising render pass data. */
  float average_roughness = 0.0f;
  float3 diffuse_albedo = diffuse_color;
  float3 specular_albedo = specular_color;

  const bool rtao_active = srt.use_rtao && (uni.uniform_buf.ao._pad0 > 0.5f);
  float rtao_macro_vis = 1.0f;
  float rtao_micro_vis = 1.0f;
  float rtao_cone_vis = 1.0f;
  float rtao_direct_ms = 1.0f;
  float3 rtao_N_bent = float3(0.0f, 0.0f, 1.0f);
  if (rtao_active) {
    float4 rtao_s = texelFetch(srt.rtao_tx, texel, 0);
    rtao_macro_vis = clamp(rtao_s.r, 0.0f, 1.0f);
    rtao_micro_vis = clamp(rtao_s.g, 0.0f, 1.0f);
    rtao_cone_vis = clamp(rtao_s.b, 0.0f, 1.0f);
    rtao_direct_ms = clamp(rtao_s.a, 0.0f, 1.0f);
    rtao_N_bent = rtao_oct_to_dir(texelFetch(srt.bent_normal_tx, texel, 0).rg);
  }
  const float rtao_direct_str = uni.uniform_buf.ao._pad1;
  const float rtao_spec_str = uni.uniform_buf.ao._pad2;

  /* Pick sharpest reflection layer so ClearCoat top coat gets RTR/RTDI without polluting rough base. */
  int best_refl_layer = -1;
  float best_refl_rough = 2.0f;
  bool has_ggx_refl = false;
  if (srt.use_rtr || srt.use_rtdi || (rtao_active && rtao_spec_str > 1e-4f)) {
    for (int i = 0; i < 3 /* GBUFFER_LAYER_MAX */; i++) [[unroll]] {
      if (i < closure_count) {
        ClosureUndetermined cl = gbuf.layer[i];
        if (cl.type == CLOSURE_BSDF_MICROFACET_GGX_REFLECTION_ID) {
          has_ggx_refl = true;
          float r = closure_apparent_roughness_get(cl);
          if (r < best_refl_rough) {
            best_refl_rough = r;
            best_refl_layer = i;
          }
        }
      }
    }
  }

  float3 rtao_V_ws = float3(0.0f, 0.0f, 1.0f);
  if (rtao_active && rtao_spec_str > 1e-4f && has_ggx_refl) {
    const ViewMatrices view = views.get(0);
    float depth = texelFetch(hiz.hiz_tx, texel, 0).r;
    float3 P_ws = view.point_screen_to_world(float3(v_out.screen_uv, depth));
    float3 d = view.is_perspective() ? (view.position() - P_ws) : view.forward();
    float dl = length(d);
    rtao_V_ws = (dl > 1e-6f) ? (d / dl) : float3(0.0f, 0.0f, 1.0f);
  }

  /* Unroll needed for gbuf.layer access. */
  for (int i = 0; i < 3 /* GBUFFER_LAYER_MAX */; i++) [[unroll]] {
    if (i < closure_count) {
      ClosureUndetermined cl = gbuf.layer[i];
      if (cl.type != CLOSURE_NONE_ID) {

        uchar layer_index = bin_indices[i];
        float3 closure_direct_light = srt.load_radiance_direct(texel, layer_index);
        float3 closure_indirect_light = float3(0.0f);

        if (srt.use_split_radiance) {
          closure_indirect_light = srt.load_radiance_indirect(texel, layer_index);
        }

        float closure_weight = reduce_add(cl.color);
        sum_weight += closure_weight;

        average_normal += cl.N * closure_weight;

        if (srt.render_passes_denoising_diffuse_albedo_enabled ||
            srt.render_passes_denoising_specular_albedo_enabled ||
            srt.render_passes_denoising_roughness_enabled)
        {
          /* These two values are equivalent between Cycles and EEVEE:
           * - Cycles: sqrtf(bsdf_get_specular_roughness_squared(sc))
           * - EEVEE: square(closure_apparent_roughness_get(cl)) */
          float closure_roughness = closure_apparent_roughness_get(cl);
          average_roughness += closure_roughness * closure_weight;
          if (srt.use_albedo_roughness_weighting) {
            float roughness_sq = square(closure_roughness);
            float diffuse_weight = smoothstep(0.0f, 0.15f, roughness_sq);
            diffuse_albedo += diffuse_weight * cl.color;
            specular_albedo += (1.0 - diffuse_weight) * cl.color;
          }
        }

        switch (cl.type) {
          case CLOSURE_BSDF_TRANSLUCENT_ID:
          case CLOSURE_BSSRDF_BURLEY_ID:
          case CLOSURE_BSDF_DIFFUSE_ID: {
            /* BSSRDF_BURLEY already received RTDI/RTGI prior to Subsurface::render() diffusion;
             * do not overwrite blurred skin irradiance with unblurred raw RTDI/RTGI buffers. */
            if (srt.use_rtdi && cl.type == CLOSURE_BSDF_DIFFUSE_ID) {
              float4 rtdi_d = texelFetch(srt.rtdi_diff_tx, texel, 0);
              closure_direct_light = mix(
                  closure_direct_light, rtdi_d.rgb, clamp(rtdi_d.a, 0.0f, 1.0f));
            }
            float rtgi_w = 0.0f;
            if (srt.use_rtgi) {
              float4 rtgi_sample = texelFetch(srt.rtgi_tx, texel, 0);
              rtgi_w = clamp(rtgi_sample.a, 0.0f, 1.0f);
              if (cl.type != CLOSURE_BSSRDF_BURLEY_ID) {
                closure_indirect_light = (rtgi_w >= 0.999f) ?
                                             rtgi_sample.rgb :
                                             mix(closure_indirect_light, rtgi_sample.rgb, rtgi_w);
              }
            }
            if (rtao_active) {
              float3 alb_clamped = clamp(cl.color, float3(0.0f), float3(1.0f));
              /* Prevent double-occlusion (AO^2) when RTGI already ray-traced macro bounce light:
               * apply full macro RTAO to probe/sky fallback, and short-range micro+horizon AO to RTGI. */
              float eff_vis = mix(rtao_macro_vis, rtao_micro_vis, rtgi_w);
              float3 diff_ao = rtao_multibounce(eff_vis, alb_clamped);
              closure_indirect_light *= diff_ao;
              if (rtao_direct_str > 1e-4f) {
                float3 dir_ms = rtao_multibounce(rtao_direct_ms, alb_clamped);
                closure_direct_light *= mix(float3(1.0f), dir_ms, rtao_direct_str);
              }
            }
            closure_indirect_light *= uni.uniform_buf.clamp.indirect_diffuse_scale;
            diffuse_color += cl.color;
            diffuse_direct += closure_direct_light * cl.color;
            diffuse_indirect += closure_indirect_light * cl.color;
            if (srt.render_passes_denoising_diffuse_albedo_enabled &&
                !srt.use_albedo_roughness_weighting)
            {
              diffuse_albedo += cl.color;
            }
            break;
          }
          case CLOSURE_BSDF_MICROFACET_GGX_REFLECTION_ID:
          case CLOSURE_BSDF_MICROFACET_GGX_REFRACTION_ID:
          case CLOSURE_BSDF_THIN_GLASS_TRANSMISSION_ID: {
            if (srt.use_rtdi && i == best_refl_layer &&
                cl.type == CLOSURE_BSDF_MICROFACET_GGX_REFLECTION_ID)
            {
              float4 rtdi_s = texelFetch(srt.rtdi_spec_tx, texel, 0);
              closure_direct_light = mix(
                  closure_direct_light, rtdi_s.rgb, clamp(rtdi_s.a, 0.0f, 1.0f));
            }
            float rtr_used_w = 0.0f;
            if (srt.use_rtr && i == best_refl_layer &&
                cl.type == CLOSURE_BSDF_MICROFACET_GGX_REFLECTION_ID)
            {
              float4 rtr_sample = texelFetch(srt.rtr_tx, texel, 0);
              rtr_used_w = clamp(rtr_sample.a, 0.0f, 1.0f);
              float direct_fade = 1.0f - smoothstep(0.15f, 0.35f, best_refl_rough);
              closure_direct_light *= (1.0f - rtr_used_w * direct_fade);
              closure_indirect_light = (rtr_used_w >= 0.999f) ?
                                           rtr_sample.rgb :
                                           mix(closure_indirect_light, rtr_sample.rgb, rtr_used_w);
            }
            if (rtao_active && cl.type == CLOSURE_BSDF_MICROFACET_GGX_REFLECTION_ID) {
              if (rtao_spec_str > 1e-4f) {
                float rough = clamp(closure_apparent_roughness_get(cl), 0.0f, 1.0f);
                float cone_micro_vis = min(rtao_micro_vis, mix(1.0f, rtao_cone_vis, 0.35f));
                float eff_spec_vis = mix(rtao_cone_vis, cone_micro_vis, rtr_used_w);
                float spec_ao = rtao_cone_specular_occlusion(
                    cl.N, rtao_V_ws, eff_spec_vis, rtao_N_bent, rough);
                /* Sharp HW-traced RTR rays already resolve exact geometric occlusion; only apply
                 * RTAO specular occlusion at full strength to probes and gently to rough glossy
                 * RTR lobes. */
                float rtr_so_atten = mix(1.0f, smoothstep(0.15f, 0.55f, rough), rtr_used_w);
                closure_indirect_light *= mix(1.0f, spec_ao, rtao_spec_str * rtr_so_atten);
              }
              if (!srt.use_rtdi && rtao_direct_str > 1e-4f) {
                closure_direct_light *= mix(
                    1.0f, rtao_direct_ms, rtao_direct_str * (1.0f - rtr_used_w));
              }
            }
            closure_indirect_light *= uni.uniform_buf.clamp.reflection_lighting_scale;
            specular_color += cl.color;
            specular_direct += closure_direct_light * cl.color;
            specular_indirect += closure_indirect_light * cl.color;
            if (srt.render_passes_denoising_specular_albedo_enabled &&
                !srt.use_albedo_roughness_weighting)
            {
              specular_albedo += cl.color;
            }
            break;
          }
          case CLOSURE_NONE_ID:
            assert(false);
            break;
        }

        if ((cl.type == CLOSURE_BSDF_TRANSLUCENT_ID ||
             cl.type == CLOSURE_BSDF_MICROFACET_GGX_REFRACTION_ID) &&
            (reader.read_thickness(gbuf.header, texel).value() != 0.0f))
        {
          /* We model two transmission event, so the surface color need to be applied twice. */
          cl.color *= cl.color;
        }

        out_direct += closure_direct_light * cl.color;
        out_indirect += closure_indirect_light * cl.color;
      }
    }
  }

  if (srt.use_radiance_feedback) {
    /* Output unmodified radiance for indirect lighting. */
    float3 out_radiance = imageLoad(srt.radiance_feedback_img, texel).rgb;
    out_radiance += out_direct + out_indirect;
    /* Prevent NaNs from propagating. */
    out_radiance = any(isnan(out_radiance)) ? float3(0.0f) : out_radiance;
    imageStore(srt.radiance_feedback_img, texel, float4(out_radiance, 0.0f));
  }

  /* Light clamping. */
  float clamp_direct = uni.uniform_buf.clamp.surface_direct;
  float clamp_indirect = uni.uniform_buf.clamp.surface_indirect;
  out_direct = colorspace::brightness_clamp_max(out_direct, clamp_direct);
  out_indirect = colorspace::brightness_clamp_max(out_indirect, clamp_indirect);
  /* Apply contribution scaling after clamping (compositing-equivalent). */
  out_direct *= uni.uniform_buf.clamp.direct_scale;
  out_indirect *= uni.uniform_buf.clamp.indirect_scale;

  /* TODO(@fclem): Shouldn't we clamp these relative the main clamp? */
  diffuse_direct = colorspace::brightness_clamp_max(diffuse_direct, clamp_direct);
  diffuse_indirect = colorspace::brightness_clamp_max(diffuse_indirect, clamp_indirect);
  specular_direct = colorspace::brightness_clamp_max(specular_direct, clamp_direct);
  specular_indirect = colorspace::brightness_clamp_max(specular_indirect, clamp_indirect);

  diffuse_direct *= uni.uniform_buf.clamp.direct_scale;
  diffuse_indirect *= uni.uniform_buf.clamp.indirect_scale;
  specular_direct *= uni.uniform_buf.clamp.direct_scale;
  specular_indirect *= uni.uniform_buf.clamp.indirect_scale;

  /* Light passes. */
  if (srt.render_pass_diffuse_light_enabled) {
    float3 diffuse_light = diffuse_direct + diffuse_indirect;
    render_passes.store_color(
        texel, uni.uniform_buf.render_pass.diffuse_color_id, float4(diffuse_color, 1.0f));
    render_passes.store_color(
        texel, uni.uniform_buf.render_pass.diffuse_light_id, float4(diffuse_light, 1.0f));
  }
  if (srt.render_pass_specular_light_enabled) {
    float3 specular_light = specular_direct + specular_indirect;
    render_passes.store_color(
        texel, uni.uniform_buf.render_pass.specular_color_id, float4(specular_color, 1.0f));
    render_passes.store_color(
        texel, uni.uniform_buf.render_pass.specular_light_id, float4(specular_light, 1.0f));
  }
  if (srt.render_pass_normal_enabled || srt.render_passes_denoising_normal_enabled) {
    float normal_len = length(average_normal);
    /* Normalize or fallback to default normal. */
    average_normal = (normal_len < 1e-5f) ? gbuf.surface_N() : (average_normal / normal_len);
  }
  if (srt.render_pass_normal_enabled) {
    render_passes.store_color(
        texel, uni.uniform_buf.render_pass.normal_id, float4(average_normal, 1.0f));
  }
  if (srt.render_pass_position_enabled) {
    const ViewMatrices view = views.get(0);
    float depth = texelFetch(hiz.hiz_tx, texel, 0).r;
    float3 P = view.point_screen_to_world(float3(v_out.screen_uv, depth));
    render_passes.store_color(texel, uni.uniform_buf.render_pass.position_id, float4(P, 1.0f));
  }
  if (srt.render_passes_denoising_normal_enabled) {
    const ViewMatrices view = views.get(0);
    average_normal = view.normal_world_to_view(average_normal);
    /* For compatibility with Cycles */
    average_normal.z *= -1.0f;
    render_passes.store_color(
        texel, uni.uniform_buf.render_pass.denoising_normal_id, float4(average_normal, 1.0f));
  }
  if (srt.render_passes_denoising_diffuse_albedo_enabled) {
    render_passes.store_color(texel,
                              uni.uniform_buf.render_pass.denoising_diffuse_albedo_id,
                              float4(diffuse_albedo, 1.0f));
  }
  if (srt.render_passes_denoising_specular_albedo_enabled) {
    render_passes.store_color(texel,
                              uni.uniform_buf.render_pass.denoising_specular_albedo_id,
                              float4(specular_albedo, 1.0f));
  }
  if (srt.render_passes_denoising_roughness_enabled) {
    if (sum_weight > 0.0f) {
      average_roughness /= sum_weight;
    }
    render_passes.store_value(
        texel, uni.uniform_buf.render_pass.denoising_roughness_id, average_roughness);
  }

  if (srt.rt_debug_mode < 0) {
    frag_out.combined = float4(0.0f);
    return;
  }
  if (srt.rt_debug_mode > 0) {
    float3 dbg_rgb = float3(0.0f);
    switch (srt.rt_debug_mode) {
      case 1: /* RTAO: Macro Occlusion */
        dbg_rgb = float3(rtao_macro_vis);
        break;
      case 2: /* RTAO: Micro Occlusion */
        dbg_rgb = float3(rtao_micro_vis);
        break;
      case 3: /* RTAO: Bent Normal */
        dbg_rgb = rtao_N_bent * 0.5f + 0.5f;
        break;
      case 4: /* RTGI: Indirect Diffuse Irradiance */
        dbg_rgb = srt.use_rtgi ? max(texelFetch(srt.rtgi_tx, texel, 0).rgb, float3(0.0f)) :
                                 float3(0.0f);
        break;
      case 5: /* RTGI: Albedo-Modulated Surface GI */
        dbg_rgb = diffuse_indirect;
        break;
      case 6: /* RTR: Reflections Radiance */
        dbg_rgb = srt.use_rtr ? max(texelFetch(srt.rtr_tx, texel, 0).rgb, float3(0.0f)) :
                                float3(0.0f);
        break;
      case 7: /* RTR: Coverage / Roughness Weight Mask */
        dbg_rgb = srt.use_rtr ? float3(clamp(texelFetch(srt.rtr_tx, texel, 0).a, 0.0f, 1.0f)) :
                                float3(0.0f);
        break;
      case 8: /* RTDI: Combined Direct Illumination (Demodulated) */
        dbg_rgb = srt.use_rtdi ? max(texelFetch(srt.rtdi_diff_tx, texel, 0).rgb +
                                         texelFetch(srt.rtdi_spec_tx, texel, 0).rgb,
                                     float3(0.0f)) :
                                 float3(0.0f);
        break;
      case 9: /* RTDI: Diffuse Direct Irradiance */
        dbg_rgb = srt.use_rtdi ? max(texelFetch(srt.rtdi_diff_tx, texel, 0).rgb, float3(0.0f)) :
                                 float3(0.0f);
        break;
      case 10: /* RTDI: Specular Direct Radiance */
        dbg_rgb = srt.use_rtdi ? max(texelFetch(srt.rtdi_spec_tx, texel, 0).rgb, float3(0.0f)) :
                                 float3(0.0f);
        break;
      case 11: /* SSBN: Cone Aperture Visibility */
        dbg_rgb = float3(rtao_cone_vis);
        break;
      case 12: /* SSBN: Directional Bent-Normal Micro-Shadows */
        dbg_rgb = float3(rtao_direct_ms);
        break;
    }
    dbg_rgb = any(isnan(dbg_rgb)) ? float3(0.0f) : dbg_rgb;
    frag_out.combined = colorspace::safe_color(float4(dbg_rgb, 0.0f));
    return;
  }

  frag_out.combined = float4(out_direct + out_indirect, 0.0f);
  frag_out.combined = any(isnan(frag_out.combined)) ? float4(1.0f, 0.0f, 1.0f, 0.0f) :
                                                      frag_out.combined;
  frag_out.combined = colorspace::safe_color(frag_out.combined);
}

}  // namespace eevee::deferred

PipelineGraphic eevee_deferred_combine(eevee::deferred::combine_vert,
                                       eevee::deferred::combine_frag);
