/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * Shared Unity 6000.5 HDRP Physically Based Sky atmosphere parameter builder and
 * EvaluateSunColorAttenuation() helper (PhysicallyBasedSky.cs & PhysicallyBasedSkyCommon.hlsl).
 * Used identically by EEVEE sky/lights and Cycles sky/lights.
 */

#pragma once

#include <algorithm>
#include <cmath>

#include "DNA_world_types.h"

namespace blender {

struct WorldPbsAtmCoeffs {
  float air_ext[3];
  float air_scat[3];
  float air_scale_h;
  float aer_ext;
  float aer_scat[3];
  float aer_scale_h;
  float aer_anisotropy;
  float ozone_ext[3];
  float atm_depth;
  float atm_radius;
  float color_sat;
  float alpha_sat;
  float alpha_mul;
  float hz_x;
  float hz_y;
};

inline float BKE_world_pbs_scale_height_from_depth(const float layer_depth)
{
  /* Unity HDRP: Exp[-d / H] = 0.001 => H = d * 0.144765f. */
  return std::max(layer_depth * 0.144765f, 10.0f);
}

inline float BKE_world_pbs_depth_from_scale_height(const float scale_height)
{
  return std::max(scale_height, 10.0f) / 0.144765f;
}

inline float BKE_world_pbs_ext_from_zenith_opacity(const float opacity, const float scale_height)
{
  const float alpha = std::clamp(opacity, 0.0f, 0.999999f);
  const float opt_depth = -std::log(1.0f - alpha);
  return opt_depth / std::max(scale_height, 10.0f);
}

inline WorldPbsAtmCoeffs BKE_world_pbs_compute_atm(const WorldVisualEnv &ve)
{
  constexpr float kPlanetRadius = 6378100.0f;
  constexpr float kDefaultAirScatR = 5.8e-6f;
  constexpr float kDefaultAirScatG = 13.5e-6f;
  constexpr float kDefaultAirScatB = 33.1e-6f;
  constexpr float kDefaultAirScaleH = 8000.0f;
  constexpr float kDefaultAerScaleH = 1200.0f;

  WorldPbsAtmCoeffs c = {};
  const int model = ve.pbs_model;
  const bool is_simple = (model == WO_VE_PBS_MODEL_EARTH_SIMPLE);
  const bool is_custom = (model == WO_VE_PBS_MODEL_CUSTOM);

  /* Air (Rayleigh) — Earth Simple/Advanced use physical Earth constants; Custom allows overrides. */
  c.air_scale_h = is_custom ? BKE_world_pbs_scale_height_from_depth(ve.pbs_air_max_altitude) :
                              kDefaultAirScaleH;
  const float air_mul = is_custom ? std::max(ve.pbs_air_density, 0.0f) *
                                        (kDefaultAirScaleH / c.air_scale_h) :
                                    1.0f;
  c.air_ext[0] = kDefaultAirScatR * air_mul;
  c.air_ext[1] = kDefaultAirScatG * air_mul;
  c.air_ext[2] = kDefaultAirScatB * air_mul;

  const float air_tint_r = is_custom ? std::clamp(ve.pbs_air_tint[0], 0.0f, 1.0f) : 1.0f;
  const float air_tint_g = is_custom ? std::clamp(ve.pbs_air_tint[1], 0.0f, 1.0f) : 1.0f;
  const float air_tint_b = is_custom ? std::clamp(ve.pbs_air_tint[2], 0.0f, 1.0f) : 1.0f;
  c.air_scat[0] = c.air_ext[0] * air_tint_r;
  c.air_scat[1] = c.air_ext[1] * air_tint_g;
  c.air_scat[2] = c.air_ext[2] * air_tint_b;

  /* Aerosols (Mie) — Unity HDRP zenith opacity + scale height + tint + anisotropy. */
  c.aer_scale_h = is_simple ? kDefaultAerScaleH :
                              BKE_world_pbs_scale_height_from_depth(ve.pbs_aerosol_max_altitude);
  c.aer_ext = BKE_world_pbs_ext_from_zenith_opacity(ve.pbs_aerosol_density, c.aer_scale_h);
  c.aer_scat[0] = c.aer_ext * std::clamp(ve.pbs_aerosol_tint[0], 0.0f, 1.0f);
  c.aer_scat[1] = c.aer_ext * std::clamp(ve.pbs_aerosol_tint[1], 0.0f, 1.0f);
  c.aer_scat[2] = c.aer_ext * std::clamp(ve.pbs_aerosol_tint[2], 0.0f, 1.0f);
  c.aer_anisotropy = std::clamp(ve.pbs_aerosol_anisotropy, -0.95f, 0.95f);

  /* Ozone absorption — Earth Simple fixes dimmer to 1.0; Advanced/Custom expose dimmer. */
  const float ozo_mul = is_simple ? 1.0f : std::clamp(ve.pbs_ozone_density, 0.0f, 4.0f);
  c.ozone_ext[0] = 0.65e-6f * ozo_mul;
  c.ozone_ext[1] = 1.88e-6f * ozo_mul;
  c.ozone_ext[2] = 0.08e-6f * ozo_mul;

  const float air_depth = BKE_world_pbs_depth_from_scale_height(c.air_scale_h);
  const float aer_depth = BKE_world_pbs_depth_from_scale_height(c.aer_scale_h);
  c.atm_depth = std::max(air_depth, aer_depth);
  c.atm_radius = kPlanetRadius + c.atm_depth;

  c.color_sat = std::clamp(ve.pbs_color_saturation, 0.0f, 1.0f);
  c.alpha_sat = std::clamp(ve.pbs_alpha_saturation, 0.0f, 1.0f);
  c.alpha_mul = std::clamp(ve.pbs_alpha_multiplier, 0.0f, 1.0f);

  /* Unity HDRP ComputeExponentialInterpolationParams(horizonZenithShift). */
  const float k = (std::fabs(ve.pbs_horizon_zenith_shift) < 1e-6f) ?
                      1e-6f :
                      std::clamp(ve.pbs_horizon_zenith_shift, -1.0f, 1.0f);
  c.hz_x = 10.0f * k;
  c.hz_y = 1.0f / (std::exp(c.hz_x) - 1.0f);

  return c;
}

inline void BKE_world_pbs_eval_sun_tint(const WorldVisualEnv &ve,
                                        const float sun_dir_z,
                                        float r_rgb[3])
{
  r_rgb[0] = 1.0f;
  r_rgb[1] = 1.0f;
  r_rgb[2] = 1.0f;

  if ((ve.override_flags & WO_VE_OV_VISUAL_ENV) == 0 || (ve.flags & WO_VE_EN_VISUAL_ENV) == 0 ||
      ve.sky_type != WO_VE_SKY_PHYSICALLY_BASED || (ve.flags & WO_VE_PBS_TINT_SUN_FROM_SKY) == 0)
  {
    return;
  }

  constexpr float kPlanetRadius = 6378100.0f;
  constexpr float kOzoneMinAlt = 20000.0f;
  constexpr float kOzoneWidth = 20000.0f;
  constexpr float kOzoneStart = 6398100.0f;
  constexpr float kOzoneEnd = 6418100.0f;

  const WorldPbsAtmCoeffs atm = BKE_world_pbs_compute_atm(ve);

  const float r = kPlanetRadius + std::max(ve.pbs_altitude, 1.0f);
  const float sin_hor = std::min(kPlanetRadius / std::max(r, kPlanetRadius), 1.0f);
  const float cos_hor = -std::sqrt(std::max(1.0f - sin_hor * sin_hor, 0.0f));
  if (sun_dir_z < cos_hor) {
    r_rgb[0] = r_rgb[1] = r_rgb[2] = 0.0f;
    return;
  }

  const float cos_theta = std::clamp(sun_dir_z, -1.0f, 1.0f);
  const float sin_theta = std::sqrt(std::clamp(1.0f - cos_theta * cos_theta, 0.0f, 1.0f));

  const float air_falloff = 1.0f / atm.air_scale_h;
  const float aer_falloff = 1.0f / atm.aer_scale_h;

  auto chapman_upper = [](float z, float c) -> float {
    const float n = 0.761643f * ((1.0f + 2.0f * z) - (c * c * z));
    const float d = c * z + std::sqrt(std::max(z * (1.47721f + 0.273828f * (c * c * z)), 1e-6f));
    return 0.5f * c + (n / std::max(d, 1e-6f));
  };
  auto chapman_horiz = [](float z) -> float {
    const float inv_sqrt_z = 1.0f / std::sqrt(std::max(z, 1e-6f));
    const float s = z * inv_sqrt_z;
    return 0.626657f * (inv_sqrt_z + 2.0f * s);
  };
  auto intersect_sphere = [](float sphere_r, float c, float radial_dist, float &t0, float &t1) {
    const float ratio = sphere_r / std::max(radial_dist, 1.0f);
    const float d = ratio * ratio - std::clamp(1.0f - c * c, 0.0f, 1.0f);
    if (d < 0.0f) {
      t0 = t1 = -1.0f;
      return;
    }
    const float sd = std::sqrt(d);
    t0 = radial_dist * (-c - sd);
    t1 = radial_dist * (-c + sd);
  };
  auto ozone_density = [](float h) -> float {
    const float s = 2.0f / kOzoneWidth;
    const float o = -2.0f * kOzoneMinAlt / kOzoneWidth - 1.0f;
    return std::clamp(1.0f - std::fabs(h * s + o), 0.0f, 1.0f);
  };

  const float zx = air_falloff * r;
  const float zy = aer_falloff * r;
  const float Zx = air_falloff * kPlanetRadius;
  const float Zy = aer_falloff * kPlanetRadius;

  float chx = chapman_upper(zx, std::fabs(cos_theta)) * std::exp(std::min(Zx - zx, 40.0f));
  float chy = chapman_upper(zy, std::fabs(cos_theta)) * std::exp(std::min(Zy - zy, 40.0f));
  if (cos_theta < 0.0f) {
    const float z0x = zx * sin_theta;
    const float z0y = zy * sin_theta;
    chx = std::max(2.0f * chapman_horiz(z0x) * std::exp(std::min(Zx - z0x, 40.0f)) - chx, 0.0f);
    chy = std::max(2.0f * chapman_horiz(z0y) * std::exp(std::min(Zy - z0y, 40.0f)) - chy, 0.0f);
  }

  float in0, in1, out0, out1;
  intersect_sphere(kOzoneStart, cos_theta, r, in0, in1);
  intersect_sphere(kOzoneEnd, cos_theta, r, out0, out1);
  float te1, tx1, te2, tx2;
  if (in0 < 0.0f && in1 >= 0.0f) {
    te1 = in1;
    tx2 = std::max(out1, te1);
    te2 = tx1 = (tx2 + te1) * 0.5f;
  }
  else {
    te1 = std::max(out0, 0.0f);
    tx1 = (in0 >= 0.0f) ? in0 : std::max(out1, 0.0f);
    if (in0 >= 0.0f && out1 > in1) {
      te2 = in1;
      tx2 = out1;
    }
    else {
      tx2 = tx1;
      te2 = tx1 = (tx2 + te1) * 0.5f;
    }
  }
  float oz = 0.0f;
  const float dt1 = std::max(tx1 - te1, 0.0f) * 0.5f;
  const float dt2 = std::max(tx2 - te2, 0.0f) * 0.5f;
  for (int i = 0; i < 2; i++) {
    const float f = (float(i) + 0.5f) * 0.5f;
    const float t1 = te1 + (tx1 - te1) * f;
    const float t2 = te2 + (tx2 - te2) * f;
    const float h1 = std::sqrt(std::max(r * r + t1 * (2.0f * r * cos_theta + t1), 0.0f)) -
                     kPlanetRadius;
    const float h2 = std::sqrt(std::max(r * r + t2 * (2.0f * r * cos_theta + t2), 0.0f)) -
                     kPlanetRadius;
    oz += ozone_density(h1) * dt1 + ozone_density(h2) * dt2;
  }
  oz *= 0.6f;

  const float air_len = chx * atm.air_scale_h;
  const float aer_len = chy * atm.aer_scale_h;

  const float od_r = air_len * atm.air_ext[0] + aer_len * atm.aer_ext + oz * atm.ozone_ext[0];
  const float od_g = air_len * atm.air_ext[1] + aer_len * atm.aer_ext + oz * atm.ozone_ext[1];
  const float od_b = air_len * atm.air_ext[2] + aer_len * atm.aer_ext + oz * atm.ozone_ext[2];

  /* Exact Unity HDRP EvaluateSunColorAttenuation (PhysicallyBasedSkyCommon.hlsl:499-519):
   * opacity = 1 - exp(-oDepth);
   * attenuation = 1 - Desaturate(opacity, alphaSaturation) * alphaMultiplier; */
  const float op_r = 1.0f - std::exp(-od_r);
  const float op_g = 1.0f - std::exp(-od_g);
  const float op_b = 1.0f - std::exp(-od_b);
  const float op_lum = 0.2126f * op_r + 0.7152f * op_g + 0.0722f * op_b;

  const float ds_r = op_lum + (op_r - op_lum) * atm.alpha_sat;
  const float ds_g = op_lum + (op_g - op_lum) * atm.alpha_sat;
  const float ds_b = op_lum + (op_b - op_lum) * atm.alpha_sat;

  /* Horizon penumbra matching Unity HDRP (saturate((cosTheta - cosHoriz) / 0.0019f)). */
  const float penumbra = std::clamp((sun_dir_z - cos_hor) / 0.0019f, 0.0f, 1.0f);
  r_rgb[0] = std::max(1.0f - ds_r * atm.alpha_mul, 0.0f) * penumbra;
  r_rgb[1] = std::max(1.0f - ds_g * atm.alpha_mul, 0.0f) * penumbra;
  r_rgb[2] = std::max(1.0f - ds_b * atm.alpha_mul, 0.0f) * penumbra;
}

}  // namespace blender
