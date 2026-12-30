/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Live Shader Editor Decal Projection Pass for EEVEE.
 *
 * Evaluates a decal material's arbitrary Blender shader node tree in screen space over the
 * projected DecalProjector box and patches the receiver GBuffer closures & emission in-place.
 */

#pragma once

#include "eevee_attributes_decal_lib.bsl.hh" /* IWYU pragma: export */
#include "eevee_deferred_decal_lib.bsl.hh"
#include "eevee_nodetree_frag_lib.bsl.hh"
#include "eevee_surf_common.bsl.hh"

/* Matches decal_projector.cc flags0 bits marking fallback Principled scalars. */
#define DECAL_FLAG0_NT_FALLBACK_COLOR (1 << 18)
#define DECAL_FLAG0_NT_FALLBACK_ALPHA (1 << 19)

float4 closure_to_rgba_decal(KernelGlobals &kg, ShadingData &sd, Closure /*cl*/)
{
  float3 transmittance = sd.transmittance;
  closure_weights_reset(kg, sd, 0.0f);
  return float4(0.0f, 0.0f, 0.0f, saturate(1.0f - average(transmittance)));
}

namespace eevee {

[[fragment]] void surf_decal([[resource_table]] KernelGlobals &kg,
                             [[resource_table]] PipelineConstants &pipe,
                             [[resource_table]] deferred::decal::DecalLivePass &srt,
                             [[resource_table]] const draw::View &views,
                             [[resource_table]] const draw::Infos &obj_infos,
                             [[resource_table]] const eevee::HiZ &hiz,
                             [[resource_table]] const Uniform &uni,
                             [[resource_table]] const Sampling &sampling,
                             [[resource_table]] const UtilityTexture &util_tx,
                             [[in]] const VertOutCommon &interp,
                             [[frag_coord]] const float4 frag_co,
                             [[front_facing]] const bool front_face)
{
  const DecalGPUData d = uni.decal_buf[srt.decal_idx];
  float opacity = d.size_opacity.w;
  if (opacity <= 1e-4f || (d.flags0 & DECAL_FLAG0_ALPHA_CLIP) != 0) {
    return;
  }

  int2 texel = int2(frag_co.xy);
  int2 viewport_size = imageSize(srt.combined_img);
  if (texel.x < 0 || texel.y < 0 || texel.x >= viewport_size.x || texel.y >= viewport_size.y) {
    return;
  }

  float depth = texelFetch(hiz.hiz_tx, texel, 0).r;
  if (depth >= 1.0f) {
    return;
  }

  uint raw_header = imageLoad(srt.gbuf_header_img, int3(texel, 0)).r;
  gbuffer::Header hdr = gbuffer::Header::from_data(raw_header);
  if (hdr.is_empty() || !hdr.receive_decals()) {
    return;
  }

  uint res_id = texelFetch(srt.object_id_tx, texel, 0).r;
  ObjectInfos oi = obj_infos.get(res_id);
  if (!deferred::decal::decal_receiver_passes(d, oi)) {
    return;
  }

  float2 inv_vp = 1.0f / float2(viewport_size);
  float2 screen_uv = frag_co.xy * inv_vp;
  const ViewMatrices view = views.get(0);
  float3 P = view.point_screen_to_world(float3(screen_uv, depth));

  float3 p_local = (d.world_to_decal * float4(P, 1.0f)).xyz;
  float3 sz = max(d.size_opacity.xyz, float3(1e-4f));
  float3 pos_ds = p_local / sz + 0.5f;

  if (pos_ds.x < 0.0f || pos_ds.x > 1.0f || pos_ds.y < 0.0f || pos_ds.y > 1.0f ||
      pos_ds.z < 0.0f || pos_ds.z > 1.0f)
  {
    return;
  }

  float3 gbuf_base_N = gbuffer::normal_unpack(imageLoad(srt.gbuf_normal_img, int3(texel, 0)).rg);
  float3 raw_pre_n = texelFetch(srt.prepass_normal_tx, texel, 0).rgb;
  float3 geom_n = (dot(raw_pre_n, raw_pre_n) > 1e-3f) ?
                      deferred::decal::decal_safe_normalize(raw_pre_n * 2.0f - 1.0f) :
                      gbuf_base_N;
  float3 Ng = hdr.geometry_normal(gbuf_base_N);

  float3 d_right = deferred::decal::decal_safe_normalize(d.normal_to_world[0].xyz);
  float3 d_up = deferred::decal::decal_safe_normalize(d.normal_to_world[1].xyz);
  float3 d_back = deferred::decal::decal_safe_normalize(d.normal_to_world[2].xyz);
  float3 n_local = deferred::decal::decal_safe_normalize(
      float3(dot(geom_n, d_right), dot(geom_n, d_up), dot(geom_n, d_back)));

  bool is_wrap = (d.flags0 & DECAL_FLAG0_WRAP_AROUND) != 0;
  float2 uv_scale = d.uv_scale_bias.xy;
  float2 uv_bias = d.uv_scale_bias.zw;
  float2 decal_uv_ds = pos_ds.xy;
  float3 wrap_t = d_right;
  float3 wrap_n = d_back;

  if (is_wrap) {
    float2 p_meters = p_local.xy;
    float depth_01 = 0.5f - p_local.z / sz.z;
    float d_meters = (depth_01 - d.proj_params0.y) * sz.z;
    float2 n_xy = n_local.xy;
    float cos_theta = n_local.z;
    float slope_align = dot(p_meters, n_xy);
    float front_weight = (d_meters >= 0.0f) ?
                             1.0f :
                             deferred::decal::decal_sat(-slope_align / max(0.05f * min(sz.x, sz.y), 1e-4f));
    float2 wrap_offset = n_xy * ((d_meters * front_weight * d.proj_params0.x) /
                                 (1.0f + max(cos_theta, 0.0f)));
    decal_uv_ds = (p_meters + wrap_offset) / sz.xy + 0.5f;

    float c = dot(wrap_n, geom_n);
    if (c > -0.99f) {
      float inv_one_plus_c = 1.0f / max(1.0f + c, 1e-3f);
      wrap_t = deferred::decal::decal_safe_normalize(
          wrap_t - (dot(wrap_t, geom_n) * inv_one_plus_c) * (wrap_n + geom_n));
    }
    else {
      wrap_t = -wrap_t;
    }
  }

  if (decal_uv_ds.x <= 0.0f || decal_uv_ds.x >= 1.0f || decal_uv_ds.y <= 0.0f ||
      decal_uv_ds.y >= 1.0f)
  {
    return;
  }

  float fade = opacity;

  float edge_fade = d.pivot_edge_fade.w;
  if (edge_fade > 1e-4f) {
    float3 dist = float3(min(decal_uv_ds.x, 1.0f - decal_uv_ds.x),
                         min(decal_uv_ds.y, 1.0f - decal_uv_ds.y),
                         min(pos_ds.z, 1.0f - pos_ds.z));
    float3 ef = smoothstep(
        float3(0.0f), float3(1.0f), deferred::decal::decal_sat3(dist / max(edge_fade * 0.5f, 1e-4f)));
    fade *= (ef.x * ef.y * ef.z);
  }

  if ((d.flags0 & DECAL_FLAG0_ANGLE_FADE) != 0) {
    float cos_theta = dot(geom_n, d_back);
    fade *= deferred::decal::decal_angle_fade(d.fade_params.y, d.fade_params.x, cos_theta);
  }

  float draw_dist = d.fade_params.z;
  if (draw_dist > 1e-3f && view.is_perspective()) {
    float dist_cam = length(P - view.position());
    float start_dist = draw_dist * d.fade_params.w;
    fade *= deferred::decal::decal_distance_fade(start_dist, draw_dist, dist_cam);
  }

  if (fade <= 1e-4f) {
    return;
  }

  float2 uv_main = decal_uv_ds * uv_scale + uv_bias;

  /* Evaluate the decal material's live Shader Editor node graph. */
  ShadingData sd = init_globals(pipe, uni, interp, view, true, frag_co);
  sd.P = P;
  sd.N = geom_n;
  sd.Ni = geom_n;
  sd.Ng = Ng;
  sd.ray_type = RAY_TYPE_CAMERA;
  sd.ray_length = distance(P, view.position());
  sd.resource_id_raw = 0u;
  sd.emission = float3(0.0f);
  sd.transmittance = float3(0.0f);
  sd.holdout = 0.0f;

  DecalPoint dp;
  dp.uv = float3(uv_main, 0.0f);
  dp.orco = pos_ds;
  dp.tangent = float4(is_wrap ? wrap_t : d_right, 1.0f);
  attrib_load(dp);

  float noise = util_tx.fetch(frag_co.xy, UTIL_BLUE_NOISE_LAYER).r;
  float closure_rand = fract(noise + sampling.rng_1D_get(SAMPLING_CLOSURE));
  closure_weights_reset(kg, sd, closure_rand);
  nodetree_surface(kg, sd, closure_rand);

  float node_trans_alpha = saturate(1.0f - average(sd.transmittance));
  /* When apply_nodetree_fallback_params() folded an unlinked Principled Alpha scalar into
   * d.size_opacity.w for Cycles/RT/cutout fallback, avoid squaring it here while keeping
   * node_trans_alpha for alpha_rcp un-premultiplication of resolved closures & emission. */
  float node_alpha = ((d.flags0 & DECAL_FLAG0_NT_FALLBACK_ALPHA) != 0) ? 1.0f : node_trans_alpha;
  node_alpha = deferred::decal::decal_sat(node_alpha * d.base_color.a * d.alpha_params.x);
  if (d.alpha_params.y > 1.0f) {
    float half_w = 0.5f / d.alpha_params.y;
    node_alpha = smoothstep(deferred::decal::decal_sat(0.5f - half_w),
                            deferred::decal::decal_sat(0.5f + half_w),
                            node_alpha);
  }

  float base_decal_alpha = deferred::decal::decal_sat(node_alpha * fade);
  if (base_decal_alpha <= 1e-4f) {
    return;
  }

  bool affects_albedo = (d.affects_flags & DECAL_AFFECT_ALBEDO) != 0u;
  bool affects_mask = (d.affects_flags & DECAL_AFFECT_MASK) != 0u;
  bool affects_normal = (d.affects_flags & DECAL_AFFECT_NORMAL) != 0u;
  bool affects_emission = (d.affects_flags & DECAL_AFFECT_EMISSION) != 0u;

  float alpha_rcp = safe_rcp(max(node_trans_alpha, 1e-5f));
  float3 decal_emission = sd.emission * alpha_rcp;
  float decal_emi_max = max(max(decal_emission.r, decal_emission.g), decal_emission.b);
  bool has_decal_emi = (affects_emission && decal_emi_max > 1e-5f) || (decal_emi_max > 1e-4f);
  float3 decal_emi_add = decal_emission * base_decal_alpha;

  /* Extract PBR surface response from resolved closures. */
  float3 dec_diff_col = float3(0.0f);
  float3 dec_refl_col = float3(0.0f);
  float dec_rough = d.pbr_scalar.x;
  float3 dec_N = geom_n;
  bool has_dec_diff = false;
  bool has_dec_refl = false;
  bool has_dec_N = false;

  for (int i = 0; i < 3; i++) [[unroll]] {
    if (pipe.closure_bin_count > i) [[static_branch]] {
      ClosureUndetermined cl = sd.closure_get_resolved(kg.pipe, i, alpha_rcp);
      if (cl.type == CLOSURE_BSDF_DIFFUSE_ID || cl.type == CLOSURE_BSSRDF_BURLEY_ID) {
        dec_diff_col = cl.color;
        has_dec_diff = true;
        if (!has_dec_N) {
          dec_N = deferred::decal::decal_safe_normalize(cl.N);
          has_dec_N = true;
        }
      }
      else if (cl.type == CLOSURE_BSDF_MICROFACET_GGX_REFLECTION_ID) {
        dec_refl_col = cl.color;
        dec_rough = clamp(cl.data.x, 0.0f, 1.0f);
        has_dec_refl = true;
        if (!has_dec_N) {
          dec_N = deferred::decal::decal_safe_normalize(cl.N);
          has_dec_N = true;
        }
      }
    }
  }

  if (!has_dec_diff && !has_dec_refl && !has_dec_N) {
    if (has_decal_emi) {
      float4 prev_c = imageLoad(srt.combined_img, texel);
      prev_c.rgb += decal_emi_add * (1.0f - prev_c.a);
      imageStore(srt.combined_img, texel, prev_c);
    }
    return;
  }

  float3 V = deferred::decal::decal_safe_normalize(view.world_incident_vector(P));
  float NV_dec = clamp(dot(dec_N, V), 1e-4f, 1.0f);
  eevee::lut::GGXBrdfData lut_dec = eevee::lut::GGXBrdfData::sample_utility_tx(
      util_tx, NV_dec, dec_rough);
  float3 R_diel_dec = deferred::decal::decal_f_brdf_multi_scatter(
      float3(0.04f), float3(1.0f), lut_dec);
  float k_spec_dec = max(1.0f - max(max(R_diel_dec.r, R_diel_dec.g), R_diel_dec.b), 0.04f);

  float d_metal = 0.0f;
  float3 decal_rgb = float3(0.0f);
  if (has_dec_diff && has_dec_refl) {
    float3 diff_a = dec_diff_col / k_spec_dec;
    float3 excess_r = max(dec_refl_col - R_diel_dec - float3(0.02f), float3(0.0f));
    float luma_excess = dot(excess_r, float3(0.2126729f, 0.7151522f, 0.0721750f));
    if (luma_excess < 0.01f) {
      d_metal = 0.0f;
      decal_rgb = diff_a;
    }
    else {
      float3 total_a = diff_a + excess_r;
      float luma_tot = dot(total_a, float3(0.2126729f, 0.7151522f, 0.0721750f));
      float luma_diff = dot(diff_a, float3(0.2126729f, 0.7151522f, 0.0721750f));
      d_metal = (luma_tot > 1e-4f) ? clamp(1.0f - luma_diff / luma_tot, 0.0f, 1.0f) : 0.0f;
      decal_rgb = (d_metal > 0.05f) ? total_a : diff_a;
    }
  }
  else if (has_dec_diff) {
    d_metal = 0.0f;
    decal_rgb = dec_diff_col / k_spec_dec;
  }
  else if (has_dec_refl) {
    d_metal = 1.0f;
    decal_rgb = dec_refl_col;
  }

  if ((d.flags0 & DECAL_FLAG0_NT_FALLBACK_COLOR) == 0) {
    decal_rgb *= d.base_color.rgb;
  }
  if (abs(d.color_params.x - 1.0f) > 1e-4f) {
    decal_rgb = pow(max(decal_rgb, float3(0.0f)), float3(d.color_params.x));
  }
  if (abs(d.color_params.y - 1.0f) > 1e-4f) {
    float luma = dot(decal_rgb, float3(0.2126729f, 0.7151522f, 0.0721750f));
    decal_rgb = mix(float3(luma), decal_rgb, d.color_params.y);
  }

  float color_w = affects_albedo ? deferred::decal::decal_sat(base_decal_alpha * d.color_params.z) : 0.0f;
  float mask_w = affects_mask ? deferred::decal::decal_sat(base_decal_alpha * d.height_params.w) : 0.0f;
  float norm_w = (affects_normal && has_dec_N) ? (base_decal_alpha * max(d.color_params.w, 0.0f)) :
                                                 0.0f;

  if (color_w <= 1e-5f && mask_w <= 1e-5f && norm_w <= 1e-5f) {
    if (has_decal_emi) {
      float4 prev_c = imageLoad(srt.combined_img, texel);
      prev_c.rgb += decal_emi_add * (1.0f - prev_c.a);
      imageStore(srt.combined_img, texel, prev_c);
    }
    return;
  }

  /* Unpack existing GBuffer closures (up to 3 bins). */
  int max_closure_layers = imageSize(srt.gbuf_closure_img).z;
  int max_normal_layers = imageSize(srt.gbuf_normal_img).z;
  uchar old_closure_count = hdr.closure_len();

  ClosureUndetermined closures[3];
  int diff_bin = -1;
  int diff_bin2 = -1;
  int refl_bin = -1;
  int coat_bin = -1;
  int refract_bin = -1;
  const bool is_unlit = (old_closure_count == 0u || hdr.bin_type(0u) == gbuffer::GBUF_UNLIT);

  for (uchar b = 0u; b < 3u; b++) {
    gbuffer::GBufferMode mode = hdr.bin_type(b);
    if (mode == gbuffer::GBUF_NONE || mode == gbuffer::GBUF_UNLIT) {
      closures[b] = closure_new(ClosureType(CLOSURE_NONE_ID));
      closures[b].N = gbuf_base_N;
      continue;
    }
    uchar layer_id = hdr.bin_to_layer(b);
    uchar normal_id = hdr.tangent_space_id(layer_id);
    float2 packed_n = imageLoad(srt.gbuf_normal_img, int3(texel, int(normal_id))).rg;
    float3 n_cl = gbuffer::normal_unpack(packed_n);

    gbuffer::ClosurePacking tmp_pack;
    tmp_pack.mode = mode;
    float4 d0 = imageLoad(srt.gbuf_closure_img, int3(texel, int(layer_id)));
    float4 d1 = float4(0.0f);
    if (tmp_pack.use_data1()) {
      int d1_layer = int(layer_id + old_closure_count);
      if (d1_layer < max_closure_layers) {
        d1 = imageLoad(srt.gbuf_closure_img, int3(texel, d1_layer));
      }
    }
    closures[b] = deferred::decal::decal_unpack_gbuf_closure(mode, n_cl, d0, d1);

    if (closures[b].type == CLOSURE_BSDF_DIFFUSE_ID ||
        closures[b].type == CLOSURE_BSSRDF_BURLEY_ID)
    {
      if (diff_bin < 0) {
        diff_bin = int(b);
      }
      else {
        diff_bin2 = int(b);
      }
    }
    else if (closures[b].type == CLOSURE_BSDF_MICROFACET_GGX_REFLECTION_ID) {
      if (refl_bin < 0) {
        refl_bin = int(b);
      }
      else {
        coat_bin = int(b);
      }
    }
    else if (closures[b].type == CLOSURE_BSDF_MICROFACET_GGX_REFRACTION_ID ||
             closures[b].type == CLOSURE_BSDF_THIN_GLASS_TRANSMISSION_ID)
    {
      refract_bin = int(b);
    }
  }

  /* Patch Albedo, Metallic, Roughness into existing closures. */
  if (is_unlit) {
    /* Unlit / Emission / Shader-to-RGB surface: tint combined buffer directly and keep GBUF_UNLIT
     * so scene lights do not bleed onto unlit receivers. Add decal emission AFTER albedo blend so
     * unlit receivers preserve 100% of the decal's emission even at color_w == 1.0. */
    if ((affects_albedo && color_w > 1e-5f) || has_decal_emi) {
      float4 prev_c = imageLoad(srt.combined_img, texel);
      if (affects_albedo && color_w > 1e-5f) {
        float3 blended = deferred::decal::decal_blend_color(
            prev_c.rgb, decal_rgb, d.color_blend_mode, d.alpha_params.w);
        prev_c.rgb = mix(prev_c.rgb, blended, color_w);
      }
      if (has_decal_emi) {
        prev_c.rgb += decal_emi_add * (1.0f - prev_c.a);
      }
      imageStore(srt.combined_img, texel, prev_c);
    }
  }
  else {
    if (has_decal_emi) {
      float4 prev_c = imageLoad(srt.combined_img, texel);
      prev_c.rgb += decal_emi_add * (1.0f - prev_c.a);
      imageStore(srt.combined_img, texel, prev_c);
    }
    if (color_w > 1e-5f || mask_w > 1e-5f) {
    float3 orig_refract_col = (refract_bin >= 0) ? closures[refract_bin].color : float3(0.0f);
    if (diff_bin2 >= 0 && color_w > 1e-5f) {
      closures[diff_bin2].color *= (1.0f - color_w);
      if (max(max(closures[diff_bin2].color.r, closures[diff_bin2].color.g),
              closures[diff_bin2].color.b) <= CLOSURE_WEIGHT_CUTOFF)
      {
        closures[diff_bin2] = closure_new(ClosureType(CLOSURE_NONE_ID));
      }
    }
    if (refract_bin >= 0 && color_w > 1e-5f) {
      closures[refract_bin].color *= (1.0f - color_w);
      if (max(max(closures[refract_bin].color.r, closures[refract_bin].color.g),
              closures[refract_bin].color.b) <= CLOSURE_WEIGHT_CUTOFF)
      {
        closures[refract_bin] = closure_new(ClosureType(CLOSURE_NONE_ID));
      }
    }
    if (coat_bin >= 0) {
      float coat_atten = 1.0f - max(color_w, mask_w);
      closures[coat_bin].color *= coat_atten;
      if (max(max(closures[coat_bin].color.r, closures[coat_bin].color.g),
              closures[coat_bin].color.b) <= CLOSURE_WEIGHT_CUTOFF)
      {
        closures[coat_bin] = closure_new(ClosureType(CLOSURE_NONE_ID));
      }
    }

    float base_rough = (refl_bin >= 0) ? clamp(closures[refl_bin].data.x, 0.0f, 1.0f) : 0.5f;
    float3 surf_N = (diff_bin >= 0) ? closures[diff_bin].N :
                    ((refl_bin >= 0) ? closures[refl_bin].N : gbuf_base_N);
    float NV = clamp(dot(surf_N, V), 1e-4f, 1.0f);

    eevee::lut::GGXBrdfData lut_base = eevee::lut::GGXBrdfData::sample_utility_tx(
        util_tx, NV, base_rough);
    float3 R_diel_base = deferred::decal::decal_f_brdf_multi_scatter(
        float3(0.04f), float3(1.0f), lut_base);
    float k_spec_base = max(1.0f - max(max(R_diel_base.r, R_diel_base.g), R_diel_base.b), 0.04f);

    float base_metal = 0.0f;
    float3 base_albedo = float3(0.0f);
    if (diff_bin >= 0 && refl_bin >= 0) {
      float3 diff_a = closures[diff_bin].color / k_spec_base;
      float3 excess_r = max(closures[refl_bin].color - R_diel_base, float3(0.0f));
      float3 total_a = diff_a + excess_r;
      float luma_tot = dot(total_a, float3(0.2126729f, 0.7151522f, 0.0721750f));
      float luma_diff = dot(diff_a, float3(0.2126729f, 0.7151522f, 0.0721750f));
      base_metal = (luma_tot > 1e-4f) ? clamp(1.0f - luma_diff / luma_tot, 0.0f, 1.0f) : 0.0f;
      base_albedo = (base_metal > 0.05f) ? total_a : diff_a;
    }
    else if (diff_bin >= 0) {
      base_metal = 0.0f;
      base_albedo = closures[diff_bin].color / k_spec_base;
    }
    else if (refract_bin >= 0) {
      base_metal = 0.0f;
      base_albedo = orig_refract_col;
    }
    else if (refl_bin >= 0) {
      base_metal = 1.0f;
      base_albedo = closures[refl_bin].color;
    }

    float3 blended_albedo = base_albedo;
    float3 new_albedo = base_albedo;
    if (color_w > 1e-5f) {
      blended_albedo = deferred::decal::decal_blend_color(
          base_albedo, decal_rgb, d.color_blend_mode, d.alpha_params.w);
      new_albedo = mix(base_albedo, blended_albedo, color_w);
    }

    if (mask_w > 1e-5f) {
      float new_metal = mix(base_metal, d_metal, mask_w);
      float new_rough = mix(base_rough, dec_rough, mask_w);

      eevee::lut::GGXBrdfData lut_new = eevee::lut::GGXBrdfData::sample_utility_tx(
          util_tx, NV, new_rough);
      float3 R_diel_new = deferred::decal::decal_f_brdf_multi_scatter(
          float3(0.04f), float3(1.0f), lut_new);
      float k_spec_new = max(1.0f - max(max(R_diel_new.r, R_diel_new.g), R_diel_new.b), 0.04f);
      float3 R_metal_new = deferred::decal::decal_f82_tint(
          saturate(new_albedo), float3(1.0f), NV, lut_new);

      float3 diff_albedo_eff = (diff_bin < 0 && refract_bin >= 0) ?
                                   ((color_w > 1e-5f) ? (blended_albedo * color_w) : float3(0.0f)) :
                                   new_albedo;
      float3 next_diff_col = (1.0f - new_metal) * k_spec_new * diff_albedo_eff;
      float next_diff_max = max(max(next_diff_col.r, next_diff_col.g), next_diff_col.b);

      if (diff_bin >= 0) {
        if (next_diff_max > CLOSURE_WEIGHT_CUTOFF) {
          closures[diff_bin].color = next_diff_col;
        }
        else {
          closures[diff_bin] = closure_new(ClosureType(CLOSURE_NONE_ID));
        }
      }
      else if (next_diff_max > CLOSURE_WEIGHT_CUTOFF) {
        for (int s = 0; s < 3; s++) {
          if (closures[s].type == CLOSURE_NONE_ID) {
            closures[s] = closure_new(ClosureType(CLOSURE_BSDF_DIFFUSE_ID));
            closures[s].color = next_diff_col;
            closures[s].N = surf_N;
            diff_bin = s;
            break;
          }
        }
      }

      if (refl_bin >= 0) {
        closures[refl_bin].data.x = new_rough;
        if (base_metal > 0.02f || d_metal > 0.02f) {
          float3 target_refl = mix(R_diel_new, R_metal_new, d_metal);
          closures[refl_bin].color = mix(closures[refl_bin].color, target_refl, mask_w);
        }
      }
      else if (d_metal > 0.02f) {
        for (int s = 0; s < 3; s++) {
          if (closures[s].type == CLOSURE_NONE_ID) {
            closures[s] = closure_new(ClosureType(CLOSURE_BSDF_MICROFACET_GGX_REFLECTION_ID));
            closures[s].color = mix(R_diel_new, R_metal_new, d_metal) * mask_w;
            closures[s].N = surf_N;
            closures[s].data.x = new_rough;
            refl_bin = s;
            break;
          }
        }
      }
    }
    else if (color_w > 1e-5f) {
      if (diff_bin >= 0) {
        closures[diff_bin].color = (1.0f - base_metal) * k_spec_base * new_albedo;
      }
      else if (refract_bin >= 0) {
        float3 next_diff_col = k_spec_base * blended_albedo * color_w;
        float next_diff_max = max(max(next_diff_col.r, next_diff_col.g), next_diff_col.b);
        if (next_diff_max > CLOSURE_WEIGHT_CUTOFF) {
          for (int s = 0; s < 3; s++) {
            if (closures[s].type == CLOSURE_NONE_ID) {
              closures[s] = closure_new(ClosureType(CLOSURE_BSDF_DIFFUSE_ID));
              closures[s].color = next_diff_col;
              closures[s].N = surf_N;
              diff_bin = s;
              break;
            }
          }
          if (diff_bin < 0 && color_w >= 0.999f) {
            closures[refract_bin] = closure_new(ClosureType(CLOSURE_BSDF_DIFFUSE_ID));
            closures[refract_bin].color = next_diff_col;
            closures[refract_bin].N = surf_N;
            diff_bin = refract_bin;
          }
        }
      }
      if (refl_bin >= 0 && base_metal > 0.05f) {
        float3 refl_blend = deferred::decal::decal_blend_color(
            closures[refl_bin].color, decal_rgb, d.color_blend_mode, d.alpha_params.w);
        float3 full_m = mix(closures[refl_bin].color, refl_blend, color_w);
        closures[refl_bin].color = mix(closures[refl_bin].color, full_m, base_metal);
      }
    }
    }
  }

  /* Patch Normals onto all active closures. */
  if (norm_w > 1e-5f) {
    float norm_blend = deferred::decal::decal_sat(norm_w);
    bool n_add = (d.flags0 & DECAL_FLAG0_NORMAL_ADDITIVE) != 0;
    float3 n_delta = (dec_N - geom_n) * norm_w;
    for (int b = 0; b < 3; b++) {
      if (closures[b].type == CLOSURE_NONE_ID) {
        continue;
      }
      closures[b].N = n_add ?
                          deferred::decal::decal_safe_normalize(closures[b].N + n_delta) :
                          deferred::decal::decal_safe_normalize(
                              mix(closures[b].N, dec_N, norm_blend));
    }
    if (hdr.bin_type(0u) == gbuffer::GBUF_UNLIT) {
      gbuf_base_N = n_add ?
                        deferred::decal::decal_safe_normalize(gbuf_base_N + n_delta) :
                        deferred::decal::decal_safe_normalize(
                            mix(gbuf_base_N, dec_N, norm_blend));
    }
  }

  /* Pack updated closures into layer order and store back to GBuffer. */
  gbuffer::Header new_hdr = gbuffer::Header::zero();
  new_hdr.use_object_id_set(hdr.use_object_id());
  new_hdr.no_decal_set(!hdr.receive_decals());

  gbuffer::ClosurePacking packed_bins[3];
  for (int b = 0; b < 3; b++) {
    packed_bins[b] = deferred::decal::decal_pack_gbuf_closure(closures[b]);
    new_hdr.closure_set(uchar(b), packed_bins[b].mode);
  }

  gbuffer::ClosurePacking packed_layers[3];
  int layer_count = 0;
  for (int b = 0; b < 3; b++) {
    if (packed_bins[b].mode != gbuffer::GBUF_NONE) {
      packed_layers[layer_count++] = packed_bins[b];
    }
  }

  if (layer_count == 0) {
    packed_layers[0] = gbuffer::ClosurePacking::fallback(gbuf_base_N);
    new_hdr.closure_set(0u, packed_layers[0].mode);
    layer_count = 1;
  }

  int avail_normal_layers = hdr.has_additional_data() ? max(max_normal_layers - 1, 1) :
                                                      max_normal_layers;
  float3 out_normals[3];
  int normal_count = 1;
  out_normals[0] = packed_layers[0].N;
  for (int i = 1; i < layer_count; i++) {
    float3 n_i = packed_layers[i].N;
    int matched = -1;
    for (int j = 0; j < normal_count; j++) {
      if (all(equal(n_i, out_normals[j]))) {
        matched = j;
        break;
      }
    }
    if (matched >= 0) {
      new_hdr.tangent_space_id_set(uint(i), uint(matched));
    }
    else if (normal_count < avail_normal_layers) {
      out_normals[normal_count] = n_i;
      new_hdr.tangent_space_id_set(uint(i), uint(normal_count));
      normal_count++;
    }
    else {
      new_hdr.tangent_space_id_set(uint(i), 0u);
    }
  }

  new_hdr.geometry_normal_set(Ng, packed_layers[0].N);

  for (int i = 0; i < normal_count && i < avail_normal_layers; i++) {
    imageStore(srt.gbuf_normal_img,
               int3(texel, i),
               float4(gbuffer::normal_pack(out_normals[i]), 0.0f, 0.0f));
  }

  float4 cl_layers[6];
  bool cl_write[6];
  for (int i = 0; i < 6; i++) {
    cl_layers[i] = float4(0.0f);
    cl_write[i] = false;
  }

  for (int i = 0; i < layer_count; i++) {
    cl_layers[i] = packed_layers[i].data0;
    cl_write[i] = true;
    if (packed_layers[i].use_data1()) {
      int d1_idx = i + layer_count;
      if (d1_idx < max_closure_layers) {
        cl_layers[d1_idx] = packed_layers[i].data1;
        cl_write[d1_idx] = true;
      }
    }
  }

  for (int i = 0; i < max_closure_layers && i < 6; i++) {
    if (cl_write[i]) {
      imageStore(srt.gbuf_closure_img, int3(texel, i), cl_layers[i]);
    }
  }

  imageStore(srt.gbuf_header_img, int3(texel, 0), uint4(new_hdr.raw(), 0u, 0u, 0u));
}

}  // namespace eevee
