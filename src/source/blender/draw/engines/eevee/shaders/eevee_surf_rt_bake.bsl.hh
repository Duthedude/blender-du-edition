/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * GPU Shader Editor Material Baker for Hardware Ray Tracing (MAT_PIPE_RT_BAKE).
 * Evaluates an arbitrary Blender material node graph on a canonical [0, 1]^2 UV/procedural plane
 * and outputs 3 mipmapped MRT textures (Albedo+Alpha, Tangent Normal+Roughness+Metallic, Emission)
 * registered into Vulkan 1.2 Bindless Textures so RTR/RTGI/RTDI match EEVEE Shader Editor 1:1.
 */

#pragma once

#include "eevee_attributes_rt_bake_lib.bsl.hh" /* IWYU pragma: export */
#include "eevee_bxdf_lut_lib.bsl.hh"
#include "eevee_nodetree_frag_lib.bsl.hh"
#include "eevee_sampling_lib.bsl.hh"
#include "eevee_surf_common.bsl.hh"
#include "eevee_utility_tx.bsl.hh"

float4 closure_to_rgba_rt_bake(KernelGlobals &kg, ShadingData &sd, Closure /*cl*/)
{
  float4 out_color;
  out_color.rgb = sd.emission;
  out_color.a = saturate(1.0f - average(sd.transmittance));
  closure_weights_reset(kg, sd, 0.5f);
  return out_color;
}

namespace eevee {

struct RTBakePassParams {
  [[push_constant]] const float rt_bake_proc_scale;
};

struct RTBakeFragOut {
  /* RGB: linear albedo, A: straight opacity [0..1] */
  [[frag_color(0)]] float4 out_albedo_alpha;
  /* RG: tangent-space normal xy * 0.5 + 0.5, B: perceptual roughness, A: metallic */
  [[frag_color(1)]] float4 out_normal_rm;
  /* RGB: linear physical emission radiance, A: 1.0 */
  [[frag_color(2)]] float4 out_emission;
};

float3 rt_bake_f_brdf_multi_scatter(float3 f0, float3 f90, eevee::lut::GGXBrdfData lut)
{
  float3 fss_ess = f0 * lut.scale + f90 * lut.bias;
  float ess = lut.scale + lut.bias;
  float ems = 1.0f - ess;
  float3 favg = f0 + (f90 - f0) / 21.0f;
  return fss_ess / max(float3(1.0f) - ems * favg, float3(1e-4f));
}

[[fragment]] void surf_rt_bake([[resource_table]] KernelGlobals &kg,
                               [[resource_table]] PipelineConstants &pipe,
                               [[resource_table]] const RTBakePassParams &bake_srt,
                               [[resource_table]] const draw::View &views,
                               [[resource_table]] const Uniform &uni,
                               [[resource_table]] const Sampling &sampling,
                               [[resource_table]] const UtilityTexture &util_tx,
                               [[in]] const VertOutCommon &interp,
                               [[frag_coord]] const float4 frag_co,
                               [[out]] RTBakeFragOut &frag_out,
                               [[front_facing]] const bool /*front_face*/)
{
  float2 uv = interp.P.xy;
  const ViewMatrices view = views.get(0);

  ShadingData sd = init_globals(pipe, uni, interp, view, true, frag_co);
  sd.P = float3(uv * bake_srt.rt_bake_proc_scale, 0.0f);
  sd.N = float3(0.0f, 0.0f, 1.0f);
  sd.Ni = float3(0.0f, 0.0f, 1.0f);
  sd.Ng = float3(0.0f, 0.0f, 1.0f);
  sd.front_facing = true;
  sd.ray_type = RAY_TYPE_CAMERA;
  sd.ray_length = 2.0f;
  sd.resource_id_raw = 0u;
  sd.emission = float3(0.0f);
  sd.transmittance = float3(0.0f);
  sd.holdout = 0.0f;

  RTBakePoint bp;
  bp.uv = float3(uv, 0.0f);
  bp.orco = float3(uv, 0.5f);
  bp.tangent = float4(1.0f, 0.0f, 0.0f, 1.0f);
  attrib_load(bp);

  fragment_displacement(kg, sd);

  closure_weights_reset(kg, sd, 0.5f);
  nodetree_surface(kg, sd, 0.5f);

  float alpha = saturate(1.0f - average(sd.transmittance));
  float alpha_rcp = safe_rcp(max(alpha, 1e-5f));
  float3 emission = max(sd.emission * alpha_rcp, float3(0.0f));
  if (any(isnan(emission)) || any(isinf(emission))) {
    emission = float3(0.0f);
  }

  float3 diff_col = float3(0.0f);
  float3 refl_col = float3(0.0f);
  float3 refr_col = float3(0.0f);
  float rough = 0.5f;
  float3 N_res = safe_normalize(sd.N);
  bool has_diff = false;
  bool has_refl = false;
  bool has_refr = false;
  bool has_N = false;

  for (int i = 0; i < 3; i++) [[unroll]] {
    if (pipe.closure_bin_count > i) [[static_branch]] {
      ClosureUndetermined cl = sd.closure_get_resolved(kg.pipe, i, alpha_rcp);
      if (cl.type == CLOSURE_BSDF_DIFFUSE_ID || cl.type == CLOSURE_BSSRDF_BURLEY_ID ||
          cl.type == CLOSURE_BSDF_TRANSLUCENT_ID)
      {
        diff_col += max(cl.color, float3(0.0f));
        has_diff = true;
        if (!has_N) {
          N_res = safe_normalize(cl.N);
          has_N = true;
        }
      }
      else if (cl.type == CLOSURE_BSDF_MICROFACET_GGX_REFLECTION_ID) {
        if (!has_refl) {
          refl_col = max(cl.color, float3(0.0f));
          rough = clamp(cl.data.x, 0.02f, 1.0f);
          has_refl = true;
          if (!has_N) {
            N_res = safe_normalize(cl.N);
            has_N = true;
          }
        }
      }
      else if (cl.type == CLOSURE_BSDF_MICROFACET_GGX_REFRACTION_ID) {
        refr_col = max(cl.color, float3(0.0f));
        if (!has_refl) {
          rough = clamp(cl.data.x, 0.02f, 1.0f);
        }
        has_refr = true;
        if (!has_N) {
          N_res = safe_normalize(cl.N);
          has_N = true;
        }
      }
    }
  }

  float3 V = float3(0.0f, 0.0f, 1.0f);
  float NV = clamp(dot(N_res, V), 1e-3f, 1.0f);
  eevee::lut::GGXBrdfData lut = eevee::lut::GGXBrdfData::sample_utility_tx(util_tx, NV, rough);
  float3 R_diel = rt_bake_f_brdf_multi_scatter(float3(0.04f), float3(1.0f), lut);
  float k_spec = max(1.0f - max(max(R_diel.r, R_diel.g), R_diel.b), 0.04f);

  float metallic = 0.0f;
  float3 albedo = float3(0.0f);

  if (has_diff && has_refl) {
    float3 diff_a = diff_col / k_spec;
    float3 excess_r = max(refl_col - R_diel - float3(0.015f), float3(0.0f));
    float luma_ex = dot(excess_r, float3(0.2126729f, 0.7151522f, 0.0721750f));
    if (luma_ex < 0.01f) {
      metallic = 0.0f;
      albedo = diff_a;
    }
    else {
      /* Recover conductor F0 accurately from multi-scatter GGX LUT at normal incidence. */
      float3 metal_f0 = clamp((refl_col - float3(lut.bias)) / max(lut.scale, 0.1f),
                              float3(0.0f),
                              float3(1.0f));
      float luma_diff = dot(diff_a, float3(0.2126729f, 0.7151522f, 0.0721750f));
      float luma_tot = luma_diff + luma_ex;
      metallic = (luma_tot > 1e-4f) ? clamp(1.0f - luma_diff / luma_tot, 0.0f, 1.0f) : 0.0f;
      albedo = mix(diff_a, metal_f0, metallic);
    }
  }
  else if (has_diff) {
    metallic = 0.0f;
    albedo = diff_col / k_spec;
  }
  else if (has_refl) {
    metallic = 1.0f;
    albedo = clamp(
        (refl_col - float3(lut.bias)) / max(lut.scale, 0.1f), float3(0.0f), float3(1.0f));
  }
  else if (has_refr) {
    metallic = 0.0f;
    albedo = refr_col;
    alpha *= 0.12f;
  }

  albedo = clamp(albedo, float3(0.0f), float3(1.0f));
  if (any(isnan(albedo)) || any(isinf(albedo))) {
    albedo = float3(0.5f);
  }

  /* Clamp baked tangent normal to upper hemisphere so z = sqrt(1 - x^2 - y^2) is exact. */
  if (N_res.z < 0.05f || any(isnan(N_res))) {
    N_res = safe_normalize(float3(N_res.xy, 0.05f));
  }
  if (any(isnan(N_res))) {
    N_res = float3(0.0f, 0.0f, 1.0f);
  }

  frag_out.out_albedo_alpha = float4(albedo, alpha);
  frag_out.out_normal_rm = float4(
      N_res.x * 0.5f + 0.5f, N_res.y * 0.5f + 0.5f, clamp(rough, 0.02f, 1.0f), clamp(metallic, 0.0f, 1.0f));
  frag_out.out_emission = float4(emission, 1.0f);
}

}  // namespace eevee
