/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "eevee_closure.bsl.hh"
#include "eevee_lightprobe_sphere.bsl.hh"
#include "eevee_lightprobe_volume.bsl.hh"
#include "eevee_sampling_lib.bsl.hh"
#include "eevee_subsurface_lib.bsl.hh"
#include "eevee_thickness_lib.bsl.hh"
#include "gpu_shader_codegen_lib.glsl"
#include "gpu_shader_math_spherical_harmonics.bsl.hh"

namespace eevee {

struct LightprobeRenderData {
  [[resource_table]] LightprobeSphereRenderData spheres;
  [[resource_table]] LightprobeVolumeRenderData volumes;
  [[resource_table]] Sampling sampling;

  /**
   * Return cached light-probe data at P.
   * Ng and V are use for biases.
   */
  LightProbeSample load(float2 screen_texel, float3 P, float3 Ng, float3 V) const
  {
    float noise = random::interleaved_gradient(screen_texel, 0.0f, 0.0f);
    noise = fract(noise + sampling.rng_1D_get(SAMPLING_LIGHTPROBE));

    LightProbeSample result;
    result.volume_irradiance = volumes.sample_probe(sampling, P, V, Ng);
    result.spherical_id = spheres.select_probe(P, noise);
    return result;
  }

  float3 eval_direction(LightProbeSample samp,
                        float3 P,
                        float3 L,
                        float perceptual_roughness,
                        float reflection_probe_scale) const
  {
    float fac = lightprobe::sphere::roughness_to_mix_fac(perceptual_roughness);
    /* Avoid over-blurring diffuse when sampling the sphere cubemap. */
    float lod = lightprobe::sphere::roughness_to_lod(min(0.6f, perceptual_roughness));

    SphereProbeData probe = spheres.lightprobe_sphere_buf[samp.spherical_id];
    /* When only the world probe is available and it has negligible energy (dark/black world
     * lit by a baked Light Probe Volume), fall back to volume irradiance instead of black. */
    if (probe.influence_scale == 0.0f && probe.low_freq_light.ambient < 1e-3f) {
      fac = 1.0f;
    }

    float3 radiance_cube = (fac < 1.0f) ?
                               (spheres.spherical_sample_normalized_with_parallax(samp, P, L, lod) *
                                reflection_probe_scale) :
                               float3(0.0f);
    float3 radiance_sh = samp.volume_irradiance.evaluate_lambert(L).rgb;
    return mix(radiance_cube, radiance_sh, fac);
  }

  float3 eval_direction(LightProbeSample samp,
                        float3 P,
                        float3 L,
                        float perceptual_roughness) const
  {
    return this->eval_direction(samp, P, L, perceptual_roughness, 1.0f);
  }

  /* TODO: Port that inside a BSSDF file. */
  float3 eval(const UtilityTexture &util_tx,
              LightProbeSample samp,
              ClosureSubsurface cl,
              float3 /*P*/,
              float3 /*V*/,
              Thickness thickness) const
  {
    float3 sss_profile = subsurface_transmission(util_tx, cl.sss_radius, thickness.value());
    float3 radiance_sh = samp.volume_irradiance.evaluate_lambert(cl.N).rgb;
    radiance_sh += samp.volume_irradiance.evaluate_lambert(-cl.N).rgb * sss_profile;
    return radiance_sh;
  }

  float3 eval(
      LightProbeSample samp,
      ClosureUndetermined cl,
      float3 P,
      float3 V,
      Thickness thickness,
      float reflection_probe_scale) const
  {
    LightProbeRay ray = bxdf_lightprobe_ray(cl, P, V, thickness);

    float lod = lightprobe::sphere::roughness_to_lod(ray.perceptual_roughness);
    float fac = lightprobe::sphere::roughness_to_mix_fac(ray.perceptual_roughness);

    SphereProbeData probe = spheres.lightprobe_sphere_buf[samp.spherical_id];
    if (probe.influence_scale == 0.0f && probe.low_freq_light.ambient < 1e-3f) {
      fac = 1.0f;
    }

    float3 radiance_cube = (fac < 1.0f) ?
                               (spheres.spherical_sample_normalized_with_parallax(
                                    samp, P, ray.dominant_direction, lod) *
                                reflection_probe_scale) :
                               float3(0.0f);
    float3 radiance_sh = samp.volume_irradiance.evaluate_lambert(ray.dominant_direction).rgb;
    return mix(radiance_cube, radiance_sh, fac);
  }

  float3 eval(
      LightProbeSample samp, ClosureUndetermined cl, float3 P, float3 V, Thickness thickness) const
  {
    return this->eval(samp, cl, P, V, thickness, 1.0f);
  }
};

}  // namespace eevee
