/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Visual Environment BSL shaders for EEVEE:
 * 1. Physically Based Sky (Unity 6000.3.9f1 HDRP HLSL port)
 * 2. Cloud Layer (curved dome 2D wispy cirrus/altostratus over PBS Sky & Custom Worlds)
 * 3. Volumetric Clouds (64^3 Perlin-Worley 3D LUT, curved planet shell, Beer-Powder,
 *    3-octave multi-scattering, dual-lobe HG, constant world-space shadows, half-res temporal)
 * 4. Screen-space Mist / Linear Fog (never extinguishes SUN)
 */

#pragma once

#include "draw_view.bsl.hh"
#include "eevee_defines.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "eevee_visual_env_shared.hh"
#include "gpu_shader_fullscreen.bsl.hh"
#include "gpu_shader_math_vector_safe.bsl.hh"
#include "gpu_shader_utildefines.bsl.hh"

namespace eevee::visual_env {

struct Resources {
  [[uniform(0)]] const VisualEnvData &ve;
  [[sampler(1)]] sampler2DDepth depth_tx;
  [[image(0, read_write, SFLOAT_16_16_16_16)]] image2D color_img;
};

struct CloudsTraceResources {
  [[uniform(0)]] const VisualEnvData &ve;
  [[sampler(0)]] sampler3D cloud_noise_tx;
  [[sampler(1)]] sampler2DDepth depth_tx;
  [[shared]] uint tile_has_sky[64];
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_raw_clouds_img;
};

struct CloudsResolveResources {
  [[uniform(0)]] const VisualEnvData &ve;
  [[sampler(1)]] sampler2DDepth depth_tx;
  [[sampler(2)]] sampler2D raw_clouds_tx;
  [[sampler(3)]] sampler2D history_clouds_tx;
  [[image(0, read_write, SFLOAT_16_16_16_16)]] image2D color_img;
  [[image(1, write, SFLOAT_16_16_16_16)]] image2D out_history_img;
};

struct ProbeResources {
  [[uniform(0)]] const VisualEnvData &ve;
  [[sampler(0)]] sampler3D cloud_noise_tx;
};

/* -------------------------------------------------------------------- */
/* Unity 6000.3.9f1 HDRP Physically Based Sky (exact HLSL port)         */
/* -------------------------------------------------------------------- */

static constexpr float PBS_PI = 3.14159265359f;
static constexpr float PBS_INV_PI = 0.31830988618f;
static constexpr float PBS_PLANET_RADIUS = 6378100.0f;
static constexpr float PBS_AIR_SCALE_H = 8000.0f;
static constexpr float PBS_AER_SCALE_H = 1200.0f;
static constexpr float PBS_ATM_RADIUS = 6433362.0f;
static constexpr float PBS_OZONE_MIN_ALT = 20000.0f;
static constexpr float PBS_OZONE_WIDTH = 20000.0f;
static constexpr float PBS_OZONE_START = 6398100.0f;
static constexpr float PBS_OZONE_END = 6418100.0f;
static constexpr float PBS_ISOTROPIC_PHASE = 0.07957747154f; /* 1 / (4 * pi) */
/* Physical 1:1 atmospheric radiance scale (no artificial 3x sky boost that washes out Sun:Sky). */
static constexpr float PBS_SKY_RADIANCE_SCALE = 1.0f;

struct PbsAtmosphere {
  float3 air_ext;
  float3 air_scat;
  float aer_ext;
  float3 aer_scat;
  float3 ozone_ext;
  float aer_g;
  float aer_phase_const;
  float air_scale_h;
  float aer_scale_h;
  float air_falloff;
  float aer_falloff;
  float atm_radius;
  float2 ozone_scale_offset;
};

PbsAtmosphere pbs_make_atmosphere(const VisualEnvData &ve)
{
  const float g = clamp(ve.pbs_params1.w, -0.95f, 0.95f);

  PbsAtmosphere atm;
  atm.air_ext = max(ve.pbs_air_ext.xyz, float3(0.0f));
  atm.air_scat = max(ve.pbs_air_scat.xyz, float3(0.0f));
  atm.aer_ext = max(ve.pbs_aer_scat.w, 0.0f);
  atm.aer_scat = max(ve.pbs_aer_scat.xyz, float3(0.0f));
  atm.ozone_ext = max(ve.pbs_ozone_ext.xyz, float3(0.0f));
  atm.aer_g = g;
  atm.aer_phase_const = (3.0f / (8.0f * PBS_PI)) * (1.0f - g * g) / (2.0f + g * g);
  atm.air_scale_h = max(ve.pbs_air_ext.w, 10.0f);
  atm.aer_scale_h = max(ve.pbs_air_scat.w, 10.0f);
  atm.air_falloff = 1.0f / atm.air_scale_h;
  atm.aer_falloff = 1.0f / atm.aer_scale_h;
  atm.atm_radius = max(ve.pbs_ozone_ext.w, PBS_PLANET_RADIUS + 1000.0f);
  atm.ozone_scale_offset = float2(2.0f / PBS_OZONE_WIDTH,
                                  -2.0f * PBS_OZONE_MIN_ALT / PBS_OZONE_WIDTH - 1.0f);
  return atm;
}

float pbs_rayleigh_phase(float cos_theta)
{
  return (3.0f / (16.0f * PBS_PI)) * (1.0f + cos_theta * cos_theta);
}

float pbs_aerosol_phase(const PbsAtmosphere &atm, float cos_theta)
{
  float g = atm.aer_g;
  float num = 1.0f + cos_theta * cos_theta;
  float denom = max(1.0f + g * g - 2.0f * g * cos_theta, 1e-4f);
  return atm.aer_phase_const * (num / (denom * sqrt(denom)));
}

float pbs_ozone_density(const PbsAtmosphere &atm, float height)
{
  return clamp(1.0f - abs(height * atm.ozone_scale_offset.x + atm.ozone_scale_offset.y),
               0.0f,
               1.0f);
}

float3 pbs_extinction(const PbsAtmosphere &atm, float height)
{
  float d_mie = exp(-height * atm.aer_falloff);
  float d_ray = exp(-height * atm.air_falloff);
  float d_ozo = pbs_ozone_density(atm, height);
  return max(d_mie * float3(atm.aer_ext) + d_ray * atm.air_ext + d_ozo * atm.ozone_ext,
             float3(1e-12f));
}

float2 pbs_intersect_sphere(float sphere_r, float cos_chi, float radial_dist)
{
  float rcp_r = 1.0f / max(radial_dist, 1.0f);
  float ratio = sphere_r * rcp_r;
  float d = ratio * ratio - clamp(1.0f - cos_chi * cos_chi, 0.0f, 1.0f);
  if (d < 0.0f) {
    return float2(-1.0f, -1.0f);
  }
  float sd = sqrt(d);
  return radial_dist * float2(-cos_chi - sd, -cos_chi + sd);
}

float pbs_cos_horizon(float r)
{
  float sin_hor = min(PBS_PLANET_RADIUS / max(r, PBS_PLANET_RADIUS), 1.0f);
  return -sqrt(max(1.0f - sin_hor * sin_hor, 0.0f));
}

float pbs_chapman_upper(float z, float cos_theta)
{
  float c = cos_theta;
  float n = 0.761643f * ((1.0f + 2.0f * z) - (c * c * z));
  float d = c * z + sqrt(max(z * (1.47721f + 0.273828f * (c * c * z)), 1e-6f));
  return 0.5f * c + (n / max(d, 1e-6f));
}

float pbs_chapman_horiz(float z)
{
  float inv_sqrt_z = 1.0f / sqrt(max(z, 1e-6f));
  float s = z * inv_sqrt_z;
  return 0.626657f * (inv_sqrt_z + 2.0f * s);
}

float pbs_ozone_optical_depth(const PbsAtmosphere &atm, float r, float cos_theta)
{
  float2 t_in = pbs_intersect_sphere(PBS_OZONE_START, cos_theta, r);
  float2 t_out = pbs_intersect_sphere(PBS_OZONE_END, cos_theta, r);
  float t_entry, t_exit, t_entry2, t_exit2;

  if (t_in.x < 0.0f && t_in.y >= 0.0f) {
    t_entry = t_in.y;
    t_exit2 = max(t_out.y, t_entry);
    t_entry2 = t_exit = (t_exit2 - t_entry) * 0.5f;
  }
  else {
    t_entry = max(t_out.x, 0.0f);
    t_exit = (t_in.x >= 0.0f) ? t_in.x : max(t_out.y, 0.0f);
    if (t_in.x >= 0.0f && t_out.y > t_in.y) {
      t_entry2 = t_in.y;
      t_exit2 = t_out.y;
    }
    else {
      t_exit2 = t_exit;
      t_entry2 = t_exit = (t_exit2 - t_entry) * 0.5f;
    }
  }

  float od = 0.0f;
  float dt1 = max(t_exit - t_entry, 0.0f) * 0.5f;
  float dt2 = max(t_exit2 - t_entry2, 0.0f) * 0.5f;
  for (int i = 0; i < 2; i++) {
    float f = (float(i) + 0.5f) * 0.5f;
    float t1 = mix(t_entry, t_exit, f);
    float t2 = mix(t_entry2, t_exit2, f);
    float h1 = sqrt(max(r * r + t1 * (2.0f * r * cos_theta + t1), 0.0f)) - PBS_PLANET_RADIUS;
    float h2 = sqrt(max(r * r + t2 * (2.0f * r * cos_theta + t2), 0.0f)) - PBS_PLANET_RADIUS;
    od += pbs_ozone_density(atm, h1) * dt1 + pbs_ozone_density(atm, h2) * dt2;
  }
  return od * 0.6f;
}

float3 pbs_optical_depth(const PbsAtmosphere &atm, float r, float cos_theta, bool above_horizon)
{
  float2 n = float2(atm.air_falloff, atm.aer_falloff);
  float2 H = float2(atm.air_scale_h, atm.aer_scale_h);
  float2 z = n * r;
  float2 Z = n * PBS_PLANET_RADIUS;
  float sin_theta = sqrt(clamp(1.0f - cos_theta * cos_theta, 0.0f, 1.0f));

  float2 ch = float2(pbs_chapman_upper(z.x, abs(cos_theta)) * exp(min(Z.x - z.x, 40.0f)),
                     pbs_chapman_upper(z.y, abs(cos_theta)) * exp(min(Z.y - z.y, 40.0f)));

  if (!above_horizon) {
    float sin_g = (r / PBS_PLANET_RADIUS) * sin_theta;
    float cos_g = sqrt(clamp(1.0f - sin_g * sin_g, 0.0f, 1.0f));
    float2 ch2 = float2(pbs_chapman_upper(Z.x, cos_g), pbs_chapman_upper(Z.y, cos_g));
    ch = max(ch2 - ch, float2(0.0f));
  }
  else if (cos_theta < 0.0f) {
    float2 z0 = z * sin_theta;
    float2 ch2 = float2(2.0f * pbs_chapman_horiz(z0.x) * exp(min(Z.x - z0.x, 40.0f)),
                        2.0f * pbs_chapman_horiz(z0.y) * exp(min(Z.y - z0.y, 40.0f)));
    ch = max(ch2 - ch, float2(0.0f));
  }

  float oz = above_horizon ? pbs_ozone_optical_depth(atm, r, cos_theta) : 0.0f;
  return (ch.x * H.x) * atm.air_ext + (ch.y * H.y) * float3(atm.aer_ext) + oz * atm.ozone_ext;
}

float3 pbs_sun_transmittance(const PbsAtmosphere &atm, float cos_theta, float r)
{
  float cos_hor = pbs_cos_horizon(r);
  if (cos_theta < cos_hor) {
    return float3(0.0f);
  }
  float3 od = pbs_optical_depth(atm, r, cos_theta, true);
  return exp(-od);
}

float3 pbs_desaturate(float3 col, float sat)
{
  float lum = dot(col, float3(0.2126f, 0.7152f, 0.0722f));
  return mix(float3(lum), col, sat);
}

float3 pbs_exp_lerp(float3 a, float3 b, float t, float x, float y)
{
  t = exp(x * t) * y - y;
  return mix(a, b, clamp(t, 0.0f, 1.0f));
}

float3 pbs_eval_sky_dir(const VisualEnvData &ve, const float3 V, const bool include_sun_disc)
{
  const PbsAtmosphere atm = pbs_make_atmosphere(ve);
  const int sun_count = clamp(int(ve.screen_time.y + 0.5f), 0, VE_MAX_SUN_LIGHTS);

  const float cam_alt = max(ve.pbs_params0.w, 1.0f);
  const float3 up = float3(0.0f, 0.0f, 1.0f);
  const float r0 = PBS_PLANET_RADIUS + cam_alt;
  const float3 O = up * r0;
  const float cos_chi = dot(up, V);
  const float cos_hor = pbs_cos_horizon(r0);
  const bool above_horizon = (cos_chi >= cos_hor);

  float2 t_atm = pbs_intersect_sphere(atm.atm_radius, cos_chi, r0);
  float t_exit = max(t_atm.y, 0.0f);
  float3 ground_rad = float3(0.0f);

  float3 sun_dirs[4];
  float3 sun_cols[4];
  float sun_ang_rads[4];
  float sun_ldotv[4];
  float sun_ray_phase[4];
  float sun_mie_phase[4];

  for (int li = 0; li < 4; li++) {
    if (li < sun_count) {
      float3 Li = safe_normalize(ve.sun_dirs_energy[li].xyz);
      float Ei = max(ve.sun_dirs_energy[li].w, 0.0f);
      sun_dirs[li] = Li;
      sun_cols[li] = ve.sun_colors_size[li].rgb * Ei;
      sun_ang_rads[li] = max(ve.sun_colors_size[li].w, 0.002f);
      float ldv = dot(Li, V);
      sun_ldotv[li] = ldv;
      sun_ray_phase[li] = pbs_rayleigh_phase(ldv);
      sun_mie_phase[li] = pbs_aerosol_phase(atm, ldv);
    }
    else {
      sun_dirs[li] = up;
      sun_cols[li] = float3(0.0f);
      sun_ang_rads[li] = 0.005f;
      sun_ldotv[li] = 0.0f;
      sun_ray_phase[li] = 0.0f;
      sun_mie_phase[li] = 0.0f;
    }
  }

  const float ray_max = max(max(atm.air_scat.x, atm.air_scat.y), max(atm.air_scat.z, 1e-12f));
  const float3 ray_tint = atm.air_scat / ray_max;

  float grd_fade = 0.0f;
  if (!above_horizon && sun_count > 0) {
    float2 t_grd = pbs_intersect_sphere(PBS_PLANET_RADIUS, cos_chi, r0);
    if (t_grd.x > 0.0f) {
      /* Smooth C1 horizon aerial-perspective transition eliminates the 1-pixel 840km -> 3.6km
       * step across the skybox horizon behind semi-transparent fog! */
      grd_fade = smoothstep(0.0f, 0.02f, cos_hor - cos_chi);
      t_exit = mix(t_exit, t_grd.x, grd_fade);
      float3 gP = O + t_grd.x * V;
      float3 gN = safe_normalize(gP);
      float3 g_brdf = PBS_INV_PI * ve.pbs_ground_color.rgb;
      float3 g_sum = float3(0.0f);
      for (int li = 0; li < sun_count; li++) {
        float3 Li = sun_dirs[li];
        float NdotL = max(dot(gN, Li), 0.0f);
        float3 g_trans = pbs_sun_transmittance(atm, dot(gN, Li), PBS_PLANET_RADIUS);
        float3 g_amb = (g_trans * 0.5f + ray_tint * (0.04f * NdotL)) *
                       (max(dot(up, Li), 0.0f) * 0.14f);
        g_sum += sun_cols[li] * (g_trans * NdotL + g_amb);
      }
      ground_rad = g_brdf * g_sum * grd_fade;
    }
  }

  const int SAMPLES = 24;
  float3 sky_color = float3(0.0f);
  float3 transmittance = float3(1.0f);
  const float3 g_alb = ve.pbs_ground_color.rgb;

  if (sun_count > 0) {
    for (int s = 0; s < SAMPLES; s++) {
      float f0 = float(s) / float(SAMPLES);
      float f1 = float(s + 1) / float(SAMPLES);
      float t0 = f0 * f0 * t_exit;
      float t1 = f1 * f1 * t_exit;
      float t = 0.5f * (t0 + t1);
      float dt = t1 - t0;

      float3 P = O + t * V;
      float r = max(length(P), PBS_PLANET_RADIUS);
      float3 N = P / r;
      float height = r - PBS_PLANET_RADIUS;

      float d_air = exp(-height * atm.air_falloff);
      float d_aer = exp(-height * atm.aer_falloff);
      float3 air_s = atm.air_scat * d_air;
      float3 aer_s = atm.aer_scat * d_aer;
      float3 scat_ms = air_s + aer_s;
      float3 sigma_e = atm.air_ext * d_air + float3(atm.aer_ext * d_aer) +
                       atm.ozone_ext * pbs_ozone_density(atm, height);
      float3 seg_t = exp(-sigma_e * dt);

      float3 S = float3(0.0f);
      float3 ray_frac = air_s / max(sigma_e, float3(1e-12f));
      for (int li = 0; li < sun_count; li++) {
        float cos_sun = dot(N, sun_dirs[li]);
        float3 sun_t = pbs_sun_transmittance(atm, cos_sun, r);
        float3 single_s = sun_t * (air_s * sun_ray_phase[li] + aer_s * sun_mie_phase[li]);

        /* Physical Rayleigh-weighted Hillaire multi-scattering (preserves deep blue shadows). */
        float ms_elev = max(cos_sun, 0.0f);
        float3 ms_lum = (sun_t * (0.22f * ray_frac + 0.08f * g_alb * ms_elev) +
                         ray_frac * (0.04f * max(cos_sun + 0.2f, 0.0f))) *
                        PBS_ISOTROPIC_PHASE;
        S += sun_cols[li] * (single_s + ms_lum * scat_ms * 1.4f);
      }

      float3 s_int = (S - S * seg_t) / max(sigma_e, float3(1e-12f));
      sky_color += transmittance * s_int;
      transmittance *= seg_t;
    }
  }

  float3 disk_rad = float3(0.0f);
  if (include_sun_disc && above_horizon && sun_count > 0 &&
      (ve.config.x & VE_SHADER_FLAG_PBS_SUN_DISC) != 0)
  {
    float sun_int = max(ve.pbs_params1.y, 0.0f);
    for (int li = 0; li < sun_count; li++) {
      float ang_rad = sun_ang_rads[li];
      float ldv = sun_ldotv[li];
      float cos_inner = cos(ang_rad);
      float cos_outer = cos(ang_rad * 4.0f);
      if (ldv >= cos_inner) {
        disk_rad += sun_cols[li] * (sun_int * 35.0f);
      }
      else if (ldv >= cos_outer) {
        float ang = acos(clamp(ldv, -1.0f, 1.0f));
        float w = clamp(1.0f - max(ang - ang_rad, 0.0f) / (ang_rad * 3.0f), 0.0f, 1.0f);
        disk_rad += sun_cols[li] * (sun_int * 4.0f * w * w * w);
      }
    }
  }

  float3 out_col = (sky_color + ground_rad * transmittance) * PBS_SKY_RADIANCE_SCALE +
                   disk_rad * transmittance;

  const float color_sat = ve.pbs_ground_color.w;
  out_col = pbs_desaturate(out_col, color_sat);

  float hor_angle = acos(clamp(cos_hor, -1.0f, 1.0f));
  float chi_angle = acos(clamp(cos_chi, -1.0f, 1.0f));
  float nrm_angle = clamp((hor_angle - chi_angle) / max(hor_angle, 1e-4f), 0.0f, 1.0f);
  out_col *= pbs_exp_lerp(ve.pbs_horizon_tint.rgb,
                          ve.pbs_zenith_tint.rgb,
                          nrm_angle,
                          ve.pbs_horizon_tint.w,
                          ve.pbs_zenith_tint.w);

  out_col *= ve.pbs_params1.z;
  return out_col;
}

/* -------------------------------------------------------------------- */
/* Shared cloud optics & physically matched sun/ambient evaluation      */
/* -------------------------------------------------------------------- */

float hg_phase(float cos_theta, float g)
{
  float g2 = g * g;
  float denom = max(1.0f + g2 - 2.0f * g * cos_theta, 0.05f);
  return (1.0f - g2) / (4.0f * PBS_PI * pow(denom, 1.5f));
}

float dual_lobe_hg(float cos_theta)
{
  return mix(hg_phase(cos_theta, 0.78f), hg_phase(cos_theta, -0.28f), 0.30f);
}

void compute_cloud_lighting(const VisualEnvData &ve,
                            float3 user_sun_tint,
                            float3 user_amb_tint,
                            float3 &r_sun_dir,
                            float3 &r_sun_col,
                            float3 &r_amb_col)
{
  const bool use_pbs = (ve.config.x & VE_SHADER_FLAG_PBR_SKY) != 0;
  const int sun_count = clamp(int(ve.screen_time.y + 0.5f), 0, VE_MAX_SUN_LIGHTS);
  const float exposure = use_pbs ? ve.pbs_params1.z : 1.0f;

  r_sun_dir = float3(0.0f, 0.0f, 1.0f);
  r_sun_col = float3(0.0f);
  r_amb_col = float3(0.0f);

  if (sun_count <= 0) {
    /* Night: pitch dark under Physically Based Sky (zero phantom overhead sun). */
    if (!use_pbs) {
      r_amb_col = user_amb_tint * 0.45f;
    }
    return;
  }

  r_sun_dir = safe_normalize(ve.sun_dirs_energy[0].xyz);
  if (use_pbs) {
    const PbsAtmosphere atm = pbs_make_atmosphere(ve);
    const float r0 = PBS_PLANET_RADIUS + max(ve.pbs_params0.w, 100.0f) + 800.0f;
    const float ray_max = max(max(atm.air_scat.x, atm.air_scat.y), max(atm.air_scat.z, 1e-12f));
    const float3 ray_tint = atm.air_scat / ray_max;
    float3 sun_sum = float3(0.0f);
    float3 amb_sum = float3(0.0f);

    for (int li = 0; li < sun_count; li++) {
      float3 Li = safe_normalize(ve.sun_dirs_energy[li].xyz);
      float Ei = max(ve.sun_dirs_energy[li].w, 0.0f);
      float3 base_c = ve.sun_colors_size[li].rgb * Ei;
      float3 trans = pbs_sun_transmittance(atm, Li.z, r0);
      /* Warm sunset/golden-hour color shift driven directly by atmospheric transmittance. */
      sun_sum += base_c * trans;
      /* Cool sky-blue ambient undersides contrast cleanly against warm sunlit crowns. */
      float elev = clamp(Li.z * 2.2f + 0.14f, 0.0f, 1.0f);
      float3 cool_sky = mix(float3(0.32f, 0.44f, 0.72f), ray_tint, 0.65f);
      amb_sum += base_c * (cool_sky * 0.24f + trans * 0.03f) * elev;
    }
    r_sun_col = sun_sum * user_sun_tint * (0.32f * exposure);
    r_amb_col = amb_sum * user_amb_tint * (0.35f * exposure);
  }
  else {
    float3 sun_sum = float3(0.0f);
    float3 amb_sum = float3(0.0f);
    for (int li = 0; li < sun_count; li++) {
      float Ei = max(ve.sun_dirs_energy[li].w, 0.0f);
      float3 c = ve.sun_colors_size[li].rgb * Ei;
      sun_sum += c;
      amb_sum += c * 0.12f;
    }
    r_sun_col = sun_sum * user_sun_tint * 0.48f;
    r_amb_col = user_amb_tint * max(length(amb_sum) * 0.5f, 0.1f);
  }
}

/* -------------------------------------------------------------------- */
/* 2D Wispy Cloud Layer (curved dome, 3D LUT domain-warped cirrus)      */
/* -------------------------------------------------------------------- */

float4 eval_cloud_layer(const VisualEnvData &ve, sampler3D cloud_noise_tx, float3 ray_dir)
{
  /* Returns premultiplied float4(scattered_rgb, transmittance). */
  const float cov = clamp(ve.cl_params0.x, 0.0f, 1.0f);
  const float opacity = clamp(ve.cl_params0.y, 0.0f, 1.0f);
  if (cov <= 0.001f || opacity <= 0.001f || ray_dir.z <= 0.008f) {
    return float4(0.0f, 0.0f, 0.0f, 1.0f);
  }

  const float scale = max(ve.cl_params0.z, 0.1f);
  const float softness = clamp(ve.cl_params0.w, 0.02f, 1.0f);
  const float alt_m = mix(1800.0f, 10000.0f, clamp(ve.cl_params1.x * 0.5f, 0.0f, 1.0f));
  const float wind_speed = ve.cl_params1.y;
  const float wind_dir = ve.cl_params1.z;
  const float time_sec = ve.screen_time.z;

  /* Curved atmospheric dome projection (no flat stretched Z-clamp streaks). */
  const float r0 = PBS_PLANET_RADIUS;
  const float2 t_dome = pbs_intersect_sphere(PBS_PLANET_RADIUS + alt_m, ray_dir.z, r0);
  const float dist = clamp(t_dome.y, 100.0f, 140000.0f);
  const float2 dome_xy = ray_dir.xy * (dist * (scale * 0.000038f));
  const float2 wind = float2(cos(wind_dir), sin(wind_dir)) * (wind_speed * time_sec * 0.03f);

  float2 p = dome_xy + wind;
  /* Domain warp for natural silky cirrus filaments instead of boxy blotches. */
  float2 warp = textureLod(cloud_noise_tx, float3(p * 0.37f, 0.17f), 0.0f).ga * 2.0f - 1.0f;
  float2 pw = p + warp * 0.28f;

  float n1 = textureLod(cloud_noise_tx, float3(pw * 0.55f, 0.31f), 0.0f).r;
  float2 p2 = float2(pw.x * 0.8f - pw.y * 0.6f, pw.x * 0.6f + pw.y * 0.8f) * 1.65f;
  float n2 = textureLod(cloud_noise_tx, float3(p2 + wind * 0.35f, 0.67f), 0.0f).a;
  float base = n1 * 0.65f + n2 * 0.35f;

  /* Exact 0..1 coverage remap: cov=0 -> fully clear, cov=1 -> fully overcast. */
  float soft = max(softness * 0.32f, 0.015f);
  float thresh = mix(1.0f + soft, -soft, cov);
  float mask = smoothstep(thresh - soft, thresh + soft, base);
  if (cov >= 0.999f) {
    mask = 1.0f;
  }

  float horiz_fade = smoothstep(0.01f, 0.14f, ray_dir.z) * exp(-dist / 120000.0f);
  float alpha = clamp(mask * opacity * horiz_fade, 0.0f, 1.0f);
  if (alpha <= 0.001f) {
    return float4(0.0f, 0.0f, 0.0f, 1.0f);
  }

  float3 sun_dir, sun_col, amb_col;
  compute_cloud_lighting(ve, ve.cl_tint.rgb, ve.cl_shadow_tint.rgb, sun_dir, sun_col, amb_col);

  /* 1-tap directional thickness sample for sunlit bright edges + silver lining. */
  float2 s_off = sun_dir.xy * 0.16f;
  float n_sun = textureLod(cloud_noise_tx, float3((pw + s_off) * 0.55f, 0.31f), 0.0f).r;
  float lit_edge = clamp(1.0f - (n_sun - n1) * 2.2f, 0.25f, 1.35f);
  float cos_theta = dot(ray_dir, sun_dir);
  float phase = dual_lobe_hg(cos_theta);
  float silver = pow(max(cos_theta, 0.0f), 8.0f) * (1.0f - mask * 0.7f);

  float3 cloud_col = amb_col * mix(0.65f, 1.25f, mask) +
                     sun_col * (lit_edge * (0.45f + 1.1f * phase) + silver * 0.85f);
  cloud_col = max(cloud_col, float3(0.0f));
  return float4(cloud_col * alpha, 1.0f - alpha);
}

/* -------------------------------------------------------------------- */
/* 3D Volumetric Clouds (Nubis / HDRP Perlin-Worley + Multi-Scattering) */
/* -------------------------------------------------------------------- */

float sample_vol_cloud_density(const VisualEnvData &ve,
                               sampler3D cloud_noise_tx,
                               float3 world_pos,
                               float h_norm,
                               bool cheap_shadow)
{
  const float cov = clamp(ve.vc_params0.x, 0.0f, 1.0f);
  if (cov <= 0.001f || h_norm <= 0.001f || h_norm >= 0.999f) {
    return 0.0f;
  }

  const float density_mul = max(ve.vc_params0.y, 0.0f);
  const float wind_speed = ve.vc_params1.x;
  const float wind_dir = ve.vc_params1.y;
  const float shape_scale = max(ve.vc_params1.z, 1e-5f);
  const float detail_scale = max(ve.vc_params1.w, 1e-5f);
  const float time_sec = ve.screen_time.z;

  /* Classic cumulus vertical gradient: crisp flat shelf base, plump core, rounded billow tops. */
  const float h_bot = smoothstep(0.0f, 0.12f, h_norm);
  const float h_top = 1.0f - smoothstep(0.62f, 1.0f, h_norm);
  const float height_grad = h_bot * h_top;
  if (height_grad <= 0.001f) {
    return 0.0f;
  }

  /* Broad sweeping horizontal formations (zero repeating popcorn ceiling). */
  const float3 wind = float3(cos(wind_dir), sin(wind_dir), 0.0f) * (wind_speed * time_sec * 8.0f);
  const float2 p_xy = (world_pos.xy + wind.xy) * (shape_scale * 0.13f);
  const float p_z = world_pos.z * (shape_scale * 0.55f);
  const float3 p_shape = float3(p_xy, p_z);

  /* Macro weather mask groups clouds into dramatic sunlit archipelagos with wide blue sky lanes. */
  const float weather = textureLod(cloud_noise_tx, float3(p_xy * 0.27f, 0.23f), 0.0f).a;
  const float local_cov = clamp(cov * mix(0.45f, 1.38f, weather), 0.0f, 1.0f);
  if (local_cov <= 0.001f && cov < 0.96f) {
    return 0.0f;
  }
  const float eff_cov = mix(local_cov, cov, smoothstep(0.85f, 1.0f, cov));

  const float4 n_base = textureLod(cloud_noise_tx, p_shape, 0.0f);
  const float shape_sig = n_base.r * 0.72f + n_base.a * 0.28f;

  /* Exact 0..1 coverage remap: 0 -> pure sky, 0.5 -> sculpted cumulus islands, 1 -> full overcast. */
  const float low = mix(0.99f, -0.06f, pow(eff_cov, 1.25f));
  float base_cloud = clamp((shape_sig - low) / max(1.0f - low, 0.10f), 0.0f, 1.0f);
  float cloud = base_cloud * height_grad;
  if (cloud <= 0.002f) {
    return 0.0f;
  }

  if (!cheap_shadow) {
    /* Creamy, coherent billowing Worley erosion that keeps cloud cores dense from above & below. */
    const float3 p_det = float3((world_pos.xy + wind.xy * 1.4f) * (detail_scale * 0.22f),
                                world_pos.z * (detail_scale * 0.36f));
    const float4 n_det = textureLod(cloud_noise_tx, p_det, 0.0f);
    const float det_fbm = mix(n_det.g, n_det.b, clamp(h_norm * 1.35f, 0.0f, 1.0f));
    const float cov_fade = 1.0f - smoothstep(0.90f, 1.0f, cov);
    const float erode = (1.0f - det_fbm) * mix(0.32f, 0.18f, h_norm) * (1.0f - cloud * 0.62f) *
                        cov_fade;
    cloud = clamp((cloud - erode) / max(1.0f - erode, 0.12f), 0.0f, 1.0f);
  }
  else {
    const float cov_fade = 1.0f - smoothstep(0.90f, 1.0f, cov);
    cloud = clamp(cloud - (1.0f - n_base.g) * 0.16f * cov_fade, 0.0f, 1.0f);
  }

  return cloud * density_mul;
}

float cloud_height_norm(float r0, float cam_alt, float cos_chi, float t, float alt_min, float inv_th)
{
  float delta = t * (2.0f * r0 * cos_chi + t);
  float r = sqrt(max(r0 * r0 + delta, 1.0f));
  /* Cancellation-free altitude above sea level. */
  float alt = cam_alt + delta / (r + r0);
  return (alt - alt_min) * inv_th;
}

float4 eval_volumetric_clouds(const VisualEnvData &ve,
                              sampler3D cloud_noise_tx,
                              float3 ray_origin,
                              float3 ray_dir,
                              float jitter,
                              int steps,
                              bool probe_mode)
{
  /* Returns premultiplied float4(scattered_rgb, transmittance). */
  const float cov = clamp(ve.vc_params0.x, 0.0f, 1.0f);
  const float density_mul = max(ve.vc_params0.y, 0.0f);
  if (cov <= 0.001f || density_mul <= 1e-4f) {
    return float4(0.0f, 0.0f, 0.0f, 1.0f);
  }

  const float alt_min = ve.vc_params0.z;
  const float thickness = max(ve.vc_params0.w, 10.0f);
  const float alt_max = alt_min + thickness;
  const float inv_th = 1.0f / thickness;

  const float cam_alt = ray_origin.z;
  const float r0 = max(PBS_PLANET_RADIUS + cam_alt, 100.0f);
  const float r_in = PBS_PLANET_RADIUS + alt_min;
  const float r_out = PBS_PLANET_RADIUS + alt_max;
  const float cos_chi = ray_dir.z;

  const float2 t_in = pbs_intersect_sphere(r_in, cos_chi, r0);
  const float2 t_out = pbs_intersect_sphere(r_out, cos_chi, r0);

  float t_start = 0.0f;
  float t_end = 0.0f;
  if (r0 < r_in) {
    /* Below cloud deck: avoid horizon singularity & ground rays. */
    if (cos_chi <= 0.005f || t_out.y <= 0.0f) {
      return float4(0.0f, 0.0f, 0.0f, 1.0f);
    }
    t_start = max(t_in.y, 0.0f);
    t_end = max(t_out.y, t_start + 1.0f);
  }
  else if (r0 <= r_out) {
    /* Inside cloud deck: march outward from camera in every direction. */
    t_start = 0.0f;
    t_end = (t_in.x > 0.0f) ? min(t_in.x, t_out.y) : t_out.y;
  }
  else {
    /* Above cloud deck: looking down onto cloud tops. */
    if (t_out.x < 0.0f) {
      return float4(0.0f, 0.0f, 0.0f, 1.0f);
    }
    t_start = max(t_out.x, 0.0f);
    t_end = (t_in.x > 0.0f) ? t_in.x : t_out.y;
  }

  const float max_entry = probe_mode ? 16000.0f : 26000.0f;
  if (t_start > max_entry || t_end <= t_start + 1.0f) {
    return float4(0.0f, 0.0f, 0.0f, 1.0f);
  }
  const float max_seg = probe_mode ? 5000.0f : 9000.0f;
  t_end = min(t_end, t_start + max_seg);

  /* Extra steps for shallow grazing horizon rays to eliminate slice/barcode aliasing. */
  const int eff_steps = probe_mode ?
                            steps :
                            clamp(int(float(steps) * mix(2.0f, 1.0f, clamp(abs(cos_chi) * 3.0f, 0.0f, 1.0f))),
                                  steps,
                                  64);
  const float step_len = (t_end - t_start) / float(eff_steps);
  float3 sun_dir, sun_col, amb_col;
  compute_cloud_lighting(ve, ve.vc_sun_light.rgb, ve.vc_ambient_light.rgb, sun_dir, sun_col, amb_col);

  const float cos_theta = dot(ray_dir, sun_dir);
  const float phase_oct0 = dual_lobe_hg(cos_theta);
  const float sigma_t = 0.044f;

  /* Fixed world-space shadow march offsets (independent of vc_steps!). */
  const float sh_dists[4] = {40.0f, 110.0f, 250.0f, 540.0f};
  const float sh_lens[4] = {55.0f, 105.0f, 190.0f, 380.0f};

  float transmittance = 1.0f;
  float3 scattered = float3(0.0f);
  int shadow_taps = probe_mode ? 2 : 4;

  for (int i = 0; i < eff_steps; i++) {
    float t = t_start + (float(i) + jitter) * step_len;
    float h_norm = cloud_height_norm(r0, cam_alt, cos_chi, t, alt_min, inv_th);
    if (h_norm < 0.0f || h_norm > 1.0f) {
      continue;
    }

    float3 pos = ray_origin + ray_dir * t;
    float d = sample_vol_cloud_density(ve, cloud_noise_tx, pos, h_norm, probe_mode);
    if (d > 0.001f) {
      /* Constant world-space directional sun optical depth (decoupled from vc_steps!). */
      float sun_od = 0.0f;
      for (int k = 0; k < shadow_taps; k++) {
        float3 spos = pos + sun_dir * sh_dists[k];
        float sh_h = clamp((spos.z - alt_min) * inv_th, 0.0f, 1.0f);
        if (sh_h > 0.0f && sh_h < 1.0f) {
          sun_od += sample_vol_cloud_density(ve, cloud_noise_tx, spos, sh_h, true) * sh_lens[k];
        }
      }
      float od_scaled = sun_od * sigma_t;

      /* 3-octave multi-scattering approximation (Wrenninge / Oz / HDRP). */
      float ms_sum = 0.0f;
      float a = 1.0f;
      float b = 1.0f;
      float c = 1.0f;
      for (int oct = 0; oct < 3; oct++) {
        float p_oct = mix(0.24f, phase_oct0, c);
        ms_sum += a * exp(-od_scaled * b) * (0.38f + 2.6f * p_oct);
        a *= 0.56f;
        b *= 0.44f;
        c *= 0.48f;
      }

      /* Beer-Powder sunlit crown lift + cool atmospheric shadow undersides. */
      float step_od = d * step_len * sigma_t;
      float powder = mix(
          1.0f,
          1.0f - exp(-od_scaled * 2.2f - 0.14f),
          0.48f * clamp(cos_theta * 0.5f + 0.5f, 0.0f, 1.0f));
      float amb_ao = mix(0.26f, 1.25f, smoothstep(0.05f, 0.85f, h_norm));
      float3 light_col = sun_col * (ms_sum * powder) + amb_col * amb_ao;

      float step_t = exp(-step_od);
      scattered += transmittance * light_col * (1.0f - step_t);
      transmittance *= step_t;
      if (transmittance < 0.015f) {
        transmittance = 0.0f;
        break;
      }
    }
  }

  /* Smooth aerial perspective fade dissolves distant horizon clouds cleanly into sky haze. */
  float horizon_fade = exp(-t_start / (probe_mode ? 10000.0f : 15000.0f));
  if (r0 < r_in) {
    horizon_fade *= smoothstep(0.015f, 0.13f, cos_chi);
  }
  const float out_trans = mix(1.0f, transmittance, horizon_fade);
  const float3 out_scat = max(scattered * horizon_fade, float3(0.0f));
  if (any(isnan(out_scat)) || any(isinf(out_scat)) || isnan(out_trans) || isinf(out_trans)) {
    return float4(0.0f, 0.0f, 0.0f, 1.0f);
  }
  return float4(out_scat, clamp(out_trans, 0.0f, 1.0f));
}

float4 eval_all_clouds(const VisualEnvData &ve,
                       sampler3D cloud_noise_tx,
                       float3 ray_origin,
                       float3 ray_dir,
                       float jitter,
                       int vc_steps,
                       bool probe_mode)
{
  /* Composite high-altitude 2D Cloud Layer behind lower 3D Volumetric Clouds (premultiplied). */
  float4 res = float4(0.0f, 0.0f, 0.0f, 1.0f);
  if ((ve.config.x & VE_SHADER_FLAG_CLOUD_LAYER) != 0) {
    res = eval_cloud_layer(ve, cloud_noise_tx, ray_dir);
  }
  if ((ve.config.x & VE_SHADER_FLAG_VOL_CLOUDS) != 0) {
    float4 vc = eval_volumetric_clouds(
        ve, cloud_noise_tx, ray_origin, ray_dir, jitter, vc_steps, probe_mode);
    res.rgb = res.rgb * vc.a + vc.rgb;
    res.a = res.a * vc.a;
  }
  return res;
}

/* -------------------------------------------------------------------- */
/* Compute & Probe Pipelines                                            */
/* -------------------------------------------------------------------- */

[[compute, local_size(8, 8)]]
void pbr_sky_comp([[resource_table]] const Resources &srt,
                  [[resource_table]] const draw::View &views,
                  [[global_invocation_id]] const uint3 global_id)
{
  const int2 screen_size = int2(srt.ve.config.w, int(srt.ve.screen_time.x));
  const int2 texel = int2(global_id.xy);
  if (texel.x >= screen_size.x || texel.y >= screen_size.y) {
    return;
  }

  const float raw_depth = reverse_z::read(texelFetch(srt.depth_tx, texel, 0).r);
  if (raw_depth < 0.999999f) {
    return;
  }

  const float4 bg_rgba = imageLoad(srt.color_img, texel);
  const ViewMatrices view = views.get(0);
  const float2 inv_size = 1.0f / max(float2(screen_size), float2(1.0f));
  const float2 uv = (float2(texel) + 0.5f) * inv_size;
  const float3 view_far = view.point_screen_to_view(float3(uv, 1.0f));
  const float3 V = safe_normalize((view.viewinv * float4(view_far, 0.0f)).xyz());

  float3 out_col = pbs_eval_sky_dir(srt.ve, V, true);
  if (any(isnan(out_col)) || any(isinf(out_col))) {
    return;
  }
  imageStoreFast(srt.color_img, texel, float4(out_col, bg_rgba.a));
}

[[compute, local_size(8, 8)]]
void clouds_comp([[resource_table]] CloudsTraceResources &srt,
                 [[resource_table]] const draw::View &views,
                 [[global_invocation_id]] const uint3 global_id,
                 [[local_invocation_id]] const uint3 local_id,
                 [[local_invocation_index]] const uint local_idx)
{
  const int2 full_size = srt.ve.cloud_screen.xy;
  const int2 half_size = srt.ve.cloud_screen.zw;
  const int2 tc = int2(global_id.xy);

  /* Conservative opaque-tile depth cull: covers the 8x8 half-res tile plus a 1-texel apron
   * for clouds_resolve_comp's 3x3 neighborhood clamp. 100% lossless. */
  bool any_sky = false;
  if (tc.x < half_size.x && tc.y < half_size.y) {
    const int2 max_full = max(full_size - int2(1), int2(0));
    const int2 base_fc = tc * 2;
    for (int dy = 0; dy < 2; dy++) {
      for (int dx = 0; dx < 2; dx++) {
        const int2 fc = min(base_fc + int2(dx, dy), max_full);
        if (reverse_z::read(texelFetch(srt.depth_tx, fc, 0).r) >= 0.999999f) {
          any_sky = true;
        }
      }
    }
    if (!any_sky && (local_id.x == 0u || local_id.x == 7u || local_id.y == 0u || local_id.y == 7u)) {
      const int2 off = int2(local_id.x == 0u ? -1 : (local_id.x == 7u ? 1 : 0),
                            local_id.y == 0u ? -1 : (local_id.y == 7u ? 1 : 0));
      const int2 ac = clamp(tc + off, int2(0), max(half_size - int2(1), int2(0)));
      const int2 afc = ac * 2;
      for (int dy = 0; dy < 2; dy++) {
        for (int dx = 0; dx < 2; dx++) {
          const int2 fc = min(afc + int2(dx, dy), max_full);
          if (reverse_z::read(texelFetch(srt.depth_tx, fc, 0).r) >= 0.999999f) {
            any_sky = true;
          }
        }
      }
    }
  }
  srt.tile_has_sky[local_idx] = any_sky ? 1u : 0u;
  barrier();

  /* Parallel OR reduction in LDS (64 -> 1). */
  if (local_idx < 32u) {
    srt.tile_has_sky[local_idx] |= srt.tile_has_sky[local_idx + 32u];
  }
  barrier();
  if (local_idx < 16u) {
    srt.tile_has_sky[local_idx] |= srt.tile_has_sky[local_idx + 16u];
  }
  barrier();
  if (local_idx < 8u) {
    srt.tile_has_sky[local_idx] |= srt.tile_has_sky[local_idx + 8u];
  }
  barrier();
  if (local_idx < 4u) {
    srt.tile_has_sky[local_idx] |= srt.tile_has_sky[local_idx + 4u];
  }
  barrier();
  if (local_idx < 2u) {
    srt.tile_has_sky[local_idx] |= srt.tile_has_sky[local_idx + 2u];
  }
  barrier();
  if (local_idx == 0u) {
    srt.tile_has_sky[0] |= srt.tile_has_sky[1];
  }
  barrier();

  if (tc.x >= half_size.x || tc.y >= half_size.y) {
    return;
  }
  if (srt.tile_has_sky[0] == 0u) {
    imageStoreFast(srt.out_raw_clouds_img, tc, float4(0.0f, 0.0f, 0.0f, 1.0f));
    return;
  }

  const ViewMatrices view = views.get(0);
  const float2 uv = (float2(tc) + 0.5f) / max(float2(half_size), float2(1.0f));
  const float3 view_far = view.point_screen_to_view(float3(uv, 1.0f));
  const float3 ray_dir = safe_normalize((view.viewinv * float4(view_far, 0.0f)).xyz());
  const float3 ray_origin = view.viewinv[3].xyz();

  const int frame_idx = srt.ve.config.z;
  /* Isotropic PCG2D hash dithering eliminates column-aligned vertical barcode striping. */
  uint h = uint(tc.x) * 1973u + uint(tc.y) * 9277u + uint(frame_idx & 255) * 26699u;
  h = (h ^ (h >> 13u)) * 1274126177u;
  h = h ^ (h >> 16u);
  const float jitter = float(h & 0x00FFFFFFu) * (1.0f / 16777216.0f);
  const int steps = clamp(srt.ve.config.y, 8, 64);

  const float4 cloud = eval_all_clouds(
      srt.ve, srt.cloud_noise_tx, ray_origin, ray_dir, jitter, steps, false);
  imageStoreFast(srt.out_raw_clouds_img, tc, cloud);
}

[[compute, local_size(8, 8)]]
void clouds_resolve_comp([[resource_table]] const CloudsResolveResources &srt,
                         [[resource_table]] const draw::View &views,
                         [[global_invocation_id]] const uint3 global_id)
{
  const int2 full_size = srt.ve.cloud_screen.xy;
  const int2 half_size = srt.ve.cloud_screen.zw;
  const int2 texel = int2(global_id.xy);
  if (texel.x >= full_size.x || texel.y >= full_size.y) {
    return;
  }

  const int flags = srt.ve.config.x;
  const bool vol_clouds = (flags & VE_SHADER_FLAG_VOL_CLOUDS) != 0;
  const float raw_depth = reverse_z::read(texelFetch(srt.depth_tx, texel, 0).r);
  if (raw_depth < 0.999999f) {
    if (vol_clouds) {
      imageStoreFast(srt.out_history_img, texel, float4(0.0f, 0.0f, 0.0f, -1.0f));
    }
    return;
  }

  const float2 uv = (float2(texel) + 0.5f) / max(float2(full_size), float2(1.0f));
  float4 cur = textureLod(srt.raw_clouds_tx, uv, 0.0f);

  const bool has_hist = (flags & VE_SHADER_FLAG_HAS_HISTORY) != 0 &&
                        (flags & VE_SHADER_FLAG_RESET_CLOUD_HIST) == 0 && vol_clouds;

  if (has_hist) {
    /* 3x3 neighborhood clamp around half-res cloud sample to suppress ghosting. */
    const int2 hc = clamp(texel / 2, int2(0), half_size - int2(1));
    float4 c_min = cur;
    float4 c_max = cur;
    for (int dy = -1; dy <= 1; dy++) {
      for (int dx = -1; dx <= 1; dx++) {
        float4 s = texelFetch(
            srt.raw_clouds_tx, clamp(hc + int2(dx, dy), int2(0), half_size - int2(1)), 0);
        c_min = min(c_min, s);
        c_max = max(c_max, s);
      }
    }

    const ViewMatrices view = views.get(0);
    const float3 view_far = view.point_screen_to_view(float3(uv, 1.0f));
    const float3 ray_dir = safe_normalize((view.viewinv * float4(view_far, 0.0f)).xyz());
    const float3 sky_p = view.viewinv[3].xyz() + ray_dir * 10000.0f;
    const float4 prev_clip = srt.ve.history_persmat * float4(sky_p, 1.0f);
    if (prev_clip.w > 1e-4f) {
      const float2 prev_uv = (prev_clip.xy / prev_clip.w) * 0.5f + 0.5f;
      if (all(greaterThanEqual(prev_uv, float2(0.0f))) && all(lessThan(prev_uv, float2(1.0f)))) {
        float4 hist = textureLod(srt.history_clouds_tx, prev_uv, 0.0f);
        if (hist.a >= 0.0f) {
          float4 clamped = clamp(hist, c_min, c_max);
          cur = mix(cur, clamped, 0.78f);
        }
      }
    }
  }

  cur.rgb = max(cur.rgb, float3(0.0f));
  cur.a = clamp(cur.a, 0.0f, 1.0f);
  if (vol_clouds) {
    imageStoreFast(srt.out_history_img, texel, cur);
  }
  if (cur.a >= 0.9999f && max(max(cur.r, cur.g), cur.b) <= 1e-6f) {
    return;
  }

  /* Exact premultiplied compositing (zero double-alpha darkening!). */
  const float4 bg_rgba = imageLoad(srt.color_img, texel);
  float3 out_col = bg_rgba.rgb * cur.a + cur.rgb;
  if (any(isnan(out_col)) || any(isinf(out_col))) {
    return;
  }
  imageStoreFast(srt.color_img, texel, float4(out_col, bg_rgba.a));
}

[[compute, local_size(8, 8)]]
void fog_comp([[resource_table]] const Resources &srt,
              [[resource_table]] const draw::View &views,
              [[global_invocation_id]] const uint3 global_id)
{
  const int2 screen_size = int2(srt.ve.config.w, int(srt.ve.screen_time.x));
  const int2 texel = int2(global_id.xy);
  if (texel.x >= screen_size.x || texel.y >= screen_size.y) {
    return;
  }

  const int flags = srt.ve.config.x;
  const bool fog_active = (flags & VE_SHADER_FLAG_FOG_ACTIVE) != 0;
  const bool lfog_active = (flags & VE_SHADER_FLAG_LFOG_ACTIVE) != 0;
  const bool lfog_affect_sky = (flags & VE_SHADER_FLAG_LFOG_AFFECT_SKY) != 0;
  const float raw_depth = reverse_z::read(texelFetch(srt.depth_tx, texel, 0).r);
  const bool is_sky = (raw_depth >= 0.999999f);
  if ((!fog_active && !lfog_active) || (is_sky && !(lfog_active && lfog_affect_sky))) {
    return;
  }

  const float4 base_rgba = imageLoad(srt.color_img, texel);
  const ViewMatrices view = views.get(0);
  const float2 inv_size = 1.0f / max(float2(screen_size), float2(1.0f));
  const float2 uv = (float2(texel) + 0.5f) * inv_size;
  const float3 view_pos = view.point_screen_to_view(float3(uv, min(raw_depth, 0.99999f)));
  const float3 world_pos = view.point_view_to_world(view_pos);
  const float3 ray_dir = safe_normalize((view.viewinv * float4(view_pos, 0.0f)).xyz());
  const float dist = is_sky ? 1e6f : max(length(view_pos), 0.001f);

  float3 color = base_rgba.rgb;
  const float3 sun_dir = safe_normalize(srt.ve.sun_dir_energy.xyz);
  const float sun_dot = max(dot(ray_dir, sun_dir), 0.0f);
  const float inscatter_amt = srt.ve.sun_color_inscatter.w * pow(sun_dot, 6.0f);

  if (fog_active) {
    const float f_start = srt.ve.fog_dist.x;
    const float f_end = max(srt.ve.fog_dist.y, f_start + 0.001f);
    const float f_max_dist = max(srt.ve.fog_dist.z, f_start + 0.001f);
    const float f_density = max(srt.ve.fog_color_density.w, 0.0f);
    const float base_h = srt.ve.fog_height.x;
    const float max_h = max(srt.ve.fog_height.y, base_h + 0.1f);

    const float clamped_dist = ((flags & VE_SHADER_FLAG_FOG_CLAMP_SUN) != 0) ?
                                   min(dist, f_max_dist) :
                                   dist;

    if (!is_sky) {
      float fog_fac = 0.0f;
      if ((flags & VE_SHADER_FLAG_FOG_MIST) != 0) {
        float t = clamp((clamped_dist - f_start) / (f_end - f_start), 0.0f, 1.0f);
        int falloff = int(srt.ve.fog_height.z + 0.5f);
        if (falloff == 0) {
          fog_fac = t * t;
        }
        else if (falloff == 2) {
          fog_fac = sqrt(t);
        }
        else {
          fog_fac = t;
        }
      }
      else {
        float t = clamp((clamped_dist - f_start) / (f_end - f_start), 0.0f, 1.0f);
        float exp_fac = 1.0f - exp(-f_density * max(clamped_dist - f_start, 0.0f));
        fog_fac = clamp(max(t, exp_fac), 0.0f, 1.0f);
      }

      float h_fac = 1.0f - clamp((world_pos.z - base_h) / (max_h - base_h), 0.0f, 1.0f);
      fog_fac *= mix(0.25f, 1.0f, h_fac);

      float3 f_col = srt.ve.fog_color_density.rgb + srt.ve.sun_color_inscatter.rgb * inscatter_amt;
      color = mix(color, f_col, fog_fac);
    }
  }

  if ((flags & VE_SHADER_FLAG_LFOG_ACTIVE) != 0) {
    const bool affect_sky = (flags & VE_SHADER_FLAG_LFOG_AFFECT_SKY) != 0;
    if (!is_sky || affect_sky) {
      const float lf_start = srt.ve.lfog_dist.x;
      const float lf_end = max(srt.ve.lfog_dist.y, lf_start + 0.001f);
      const float lf_opacity = clamp(srt.ve.lfog_color_opacity.w, 0.0f, 1.0f);
      const float t = is_sky ? 1.0f : clamp((dist - lf_start) / (lf_end - lf_start), 0.0f, 1.0f);
      float3 lf_col = srt.ve.lfog_color_opacity.rgb +
                      srt.ve.sun_color_inscatter.rgb * (inscatter_amt * 0.5f);
      color = mix(color, lf_col, t * lf_opacity);
    }
  }

  if (any(isnan(color)) || any(isinf(color))) {
    return;
  }
  imageStoreFast(srt.color_img, texel, float4(color, base_rgba.a));
}

struct ProbeVertOut {
  [[smooth]] float2 screen_uv;
};

[[vertex]]
void pbr_sky_probe_vert([[vertex_id]] const int vert_id,
                        [[position]] float4 &out_position,
                        [[out]] ProbeVertOut &v_out)
{
  fullscreen_vertex(vert_id, out_position, v_out.screen_uv);
}

struct ProbeFragOut {
  [[frag_color(0)]] float4 color;
};

[[fragment]]
void pbr_sky_probe_frag([[resource_table]] const ProbeResources &srt,
                        [[resource_table]] const draw::View &views,
                        [[in]] const ProbeVertOut &v_out,
                        [[out]] ProbeFragOut &frag_out)
{
  const ViewMatrices view = views.get(0);
  const float3 view_far = view.point_screen_to_view(float3(v_out.screen_uv, 1.0f));
  const float3 V = safe_normalize((view.viewinv * float4(view_far, 0.0f)).xyz());
  /* Probe bake excludes sharp solar discs to prevent double-sun lighting / fireflies. */
  float3 out_col = pbs_eval_sky_dir(srt.ve, V, false);
  /* Include Cloud Layer + lightweight Volumetric Clouds in SphereProbe for accurate reflections. */
  if ((srt.ve.config.x & (VE_SHADER_FLAG_CLOUD_LAYER | VE_SHADER_FLAG_VOL_CLOUDS)) != 0) {
    float4 cloud = eval_all_clouds(
        srt.ve, srt.cloud_noise_tx, float3(0.0f, 0.0f, 2.0f), V, 0.5f, 12, true);
    out_col = out_col * cloud.a + cloud.rgb;
  }
  if (any(isnan(out_col)) || any(isinf(out_col))) {
    out_col = float3(0.0f);
  }
  frag_out.color = float4(out_col, 1.0f);
}

}  // namespace eevee::visual_env

PipelineCompute eevee_visual_env_pbr_sky(eevee::visual_env::pbr_sky_comp);
PipelineGraphic eevee_visual_env_pbr_sky_probe(eevee::visual_env::pbr_sky_probe_vert,
                                               eevee::visual_env::pbr_sky_probe_frag);
PipelineCompute eevee_visual_env_clouds(eevee::visual_env::clouds_comp);
PipelineCompute eevee_visual_env_clouds_resolve(eevee::visual_env::clouds_resolve_comp);
PipelineCompute eevee_visual_env_fog(eevee::visual_env::fog_comp);
