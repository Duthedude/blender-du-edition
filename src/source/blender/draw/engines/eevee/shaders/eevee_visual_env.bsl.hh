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
#include "eevee_hiz.bsl.hh"
#include "eevee_light_iter.bsl.hh"
#include "eevee_light_lib.bsl.hh"
#include "eevee_light_shared.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "eevee_rt_light_loop.bsl.hh"
#include "eevee_shadow.bsl.hh"
#include "eevee_shadow_tag_usage.bsl.hh"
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

struct VolFogTraceResources {
  [[push_constant]] const int band_offset_y;
  [[uniform(4)]] const VisualEnvData &ve;
  [[resource_table]] LightRenderData light_data;
  [[resource_table]] ShadowRenderData shadow_data;
  [[sampler(0)]] sampler2DDepth depth_tx;
  [[sampler(1)]] sampler2D cloud_shadow_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_vol_fog_img;
  [[image(1, write, SFLOAT_32)]] image2D out_vol_fog_depth_img;
};

struct VolFogTraceRTResources {
  [[push_constant]] const int band_offset_y;
  [[uniform(0)]] const VisualEnvData &ve;
  [[sampler(0)]] sampler2DDepth depth_tx;
  [[sampler(1)]] sampler2D cloud_shadow_tx;
  [[acceleration_structure(0)]] const accelerationStructure scene_tlas;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_vol_fog_img;
  [[image(1, write, SFLOAT_32)]] image2D out_vol_fog_depth_img;
};

struct VolFogTemporalResources {
  [[uniform(4)]] const VisualEnvData &ve;
  [[sampler(0)]] sampler2D raw_vol_fog_tx;
  [[sampler(1)]] sampler2D curr_depth_tx;
  [[sampler(2)]] sampler2D prev_vol_fog_tx;
  [[sampler(3)]] sampler2D prev_depth_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_hist_img;
};

struct VolFogResolveResources {
  [[uniform(4)]] const VisualEnvData &ve;
  [[sampler(1)]] sampler2DDepth depth_tx;
  [[sampler(2)]] sampler2D vol_fog_tx;
  [[sampler(3)]] sampler2D vol_fog_depth_tx;
  [[image(0, read_write, SFLOAT_16_16_16_16)]] image2D color_img;
};

struct VolFogTagResources {
  [[uniform(4)]] const VisualEnvData &ve;
  [[resource_table]] const HiZ &hiz;
};

struct CloudsTraceResources {
  [[push_constant]] const int band_offset_y;
  [[uniform(0)]] const VisualEnvData &ve;
  [[sampler(0)]] sampler2D cloud_cov_tx;
  [[sampler(1)]] sampler3D cloud_base_tx;
  [[sampler(2)]] sampler3D cloud_struct_tx;
  [[sampler(3)]] sampler3D cloud_detail_tx;
  [[sampler(4)]] sampler3D cloud_warp_tx;
  [[sampler(5)]] sampler3D cloud_stbn_tx;
  [[sampler(6)]] sampler2DDepth depth_tx;
  [[shared]] uint tile_needs_trace[64];
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_raw_clouds_img;
  [[image(1, write, SFLOAT_32)]] image2D out_raw_depth_img;
};

struct CloudsResolveResources {
  [[uniform(0)]] const VisualEnvData &ve;
  [[sampler(1)]] sampler2DDepth depth_tx;
  [[sampler(2)]] sampler2D raw_clouds_tx;
  [[sampler(3)]] sampler2D raw_depth_tx;
  [[sampler(4)]] sampler2D history_clouds_tx;
  [[sampler(5)]] sampler2D history_depth_tx;
  [[image(0, read_write, SFLOAT_16_16_16_16)]] image2D color_img;
  [[image(1, write, SFLOAT_16_16_16_16)]] image2D out_history_img;
  [[image(2, write, SFLOAT_32)]] image2D out_depth_history_img;
};

struct CloudShadowResources {
  [[uniform(0)]] const VisualEnvData &ve;
  [[sampler(0)]] sampler2D cloud_cov_tx;
  [[sampler(1)]] sampler3D cloud_base_tx;
  [[sampler(2)]] sampler3D cloud_struct_tx;
  [[sampler(3)]] sampler3D cloud_warp_tx;
  [[image(0, write, SFLOAT_16_16)]] image2D out_shadow_img;
};

struct CloudShadowBlurResources {
  [[push_constant]] const int2 blur_axis;
  [[sampler(0)]] sampler2D in_shadow_tx;
  [[image(0, write, SFLOAT_16_16)]] image2D out_shadow_img;
};

struct CloudReflResources {
  [[uniform(0)]] const VisualEnvData &ve;
  [[sampler(0)]] sampler2D cloud_cov_tx;
  [[sampler(1)]] sampler3D cloud_base_tx;
  [[sampler(2)]] sampler3D cloud_struct_tx;
  [[sampler(3)]] sampler3D cloud_detail_tx;
  [[sampler(4)]] sampler3D cloud_warp_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_refl_img;
  [[image(1, write, SFLOAT_32)]] image2D out_refl_depth_img;
};

struct CloudLayerTraceResources {
  [[push_constant]] const int band_offset_y;
  [[uniform(0)]] const VisualEnvData &ve;
  [[uniform(1)]] const CloudLayerData &cl;
  [[sampler(0)]] sampler2D slot_cov_2d;
  [[sampler(1)]] sampler2D slot_base_2d;
  [[sampler(2)]] sampler2D slot_struct_2d;
  [[sampler(3)]] sampler2D slot_detail_2d;
  [[sampler(4)]] sampler2D slot_bw_2d;
  [[sampler(5)]] sampler2D slot_dw_2d;
  [[sampler(6)]] sampler3D slot_base_3d;
  [[sampler(7)]] sampler3D slot_struct_3d;
  [[sampler(8)]] sampler3D slot_detail_3d;
  [[sampler(9)]] sampler3D slot_bw_3d;
  [[sampler(10)]] sampler3D slot_dw_3d;
  [[sampler(11)]] sampler3D cloud_stbn_tx;
  [[sampler(12)]] sampler2DDepth depth_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_raw_clouds_img;
  [[image(1, write, SFLOAT_32)]] image2D out_raw_depth_img;
};

struct CloudLayerResolveResources {
  [[uniform(0)]] const VisualEnvData &ve;
  [[uniform(1)]] const CloudLayerData &cl;
  [[sampler(1)]] sampler2DDepth depth_tx;
  [[sampler(2)]] sampler2D raw_clouds_tx;
  [[sampler(3)]] sampler2D raw_depth_tx;
  [[sampler(4)]] sampler2DArray history_col_arr;
  [[sampler(5)]] sampler2DArray history_dep_arr;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2DArray out_col_arr;
  [[image(1, write, SFLOAT_32)]] image2DArray out_dep_arr;
};

struct CloudCompositeResources {
  [[uniform(0)]] const VisualEnvData &ve;
  [[sampler(0)]] sampler2D base_clouds_tx;
  [[sampler(1)]] sampler2D base_depth_tx;
  [[sampler(2)]] sampler2DArray custom_col_arr;
  [[sampler(3)]] sampler2DArray custom_dep_arr;
  [[image(0, read_write, SFLOAT_16_16_16_16)]] image2D color_img;
};

struct CloudLayerShadowResources {
  [[uniform(0)]] const VisualEnvData &ve;
  [[uniform(1)]] const CloudLayerData &cl;
  [[sampler(0)]] sampler2D slot_cov_2d;
  [[sampler(1)]] sampler2D slot_base_2d;
  [[sampler(2)]] sampler2D slot_struct_2d;
  [[sampler(3)]] sampler2D slot_bw_2d;
  [[sampler(4)]] sampler3D slot_base_3d;
  [[sampler(5)]] sampler3D slot_struct_3d;
  [[sampler(6)]] sampler3D slot_bw_3d;
  [[image(0, read_write, SFLOAT_16_16)]] image2D shadow_img;
};

struct CloudLayerReflResources {
  [[uniform(0)]] const VisualEnvData &ve;
  [[uniform(1)]] const CloudLayerData &cl;
  [[sampler(0)]] sampler2D slot_cov_2d;
  [[sampler(1)]] sampler2D slot_base_2d;
  [[sampler(2)]] sampler2D slot_struct_2d;
  [[sampler(3)]] sampler2D slot_detail_2d;
  [[sampler(4)]] sampler2D slot_bw_2d;
  [[sampler(5)]] sampler2D slot_dw_2d;
  [[sampler(6)]] sampler3D slot_base_3d;
  [[sampler(7)]] sampler3D slot_struct_3d;
  [[sampler(8)]] sampler3D slot_detail_3d;
  [[sampler(9)]] sampler3D slot_bw_3d;
  [[sampler(10)]] sampler3D slot_dw_3d;
  [[image(0, read_write, SFLOAT_16_16_16_16)]] image2D refl_img;
  [[image(1, read_write, SFLOAT_32)]] image2D refl_depth_img;
};

struct ProbeResources {
  [[uniform(0)]] const VisualEnvData &ve;
  [[sampler(0)]] sampler2D cloud_refl_tx;
};

struct ProbeOverlayResources {
  [[uniform(0)]] const VisualEnvData &ve;
  [[sampler(0)]] sampler2D cloud_refl_tx;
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
    t_entry2 = t_exit = (t_exit2 + t_entry) * 0.5f;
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
      t_entry2 = t_exit = (t_exit2 + t_entry) * 0.5f;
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
/* Aperiodic 2D Gradient Noise / FBM (Infinite-Period Cloud Anti-Tiling) */
/* -------------------------------------------------------------------- */

float2 ve_hash22(float2 p)
{
  float3 p3 = fract(float3(p.x, p.y, p.x) * float3(0.1031f, 0.1030f, 0.0973f));
  p3 += dot(p3, float3(p3.y, p3.z, p3.x) + 33.33f);
  return fract((float2(p3.x, p3.x) + float2(p3.y, p3.z)) * float2(p3.z, p3.y)) * 2.0f - 1.0f;
}

float ve_grad_noise2d(float2 p)
{
  float2 i = floor(p);
  float2 f = fract(p);
  float2 u = f * f * f * (f * (f * 6.0f - 15.0f) + 10.0f);
  float a = dot(ve_hash22(i + float2(0.0f, 0.0f)), f - float2(0.0f, 0.0f));
  float b = dot(ve_hash22(i + float2(1.0f, 0.0f)), f - float2(1.0f, 0.0f));
  float c = dot(ve_hash22(i + float2(0.0f, 1.0f)), f - float2(0.0f, 1.0f));
  float d = dot(ve_hash22(i + float2(1.0f, 1.0f)), f - float2(1.0f, 1.0f));
  return mix(mix(a, b, u.x), mix(c, d, u.x), u.y) * 0.5f + 0.5f;
}

float ve_aperiodic_fbm2d(float2 p)
{
  float sum = 0.0f;
  float amp = 0.52f;
  float norm = 0.0f;
  for (int i = 0; i < 3; i++) {
    sum += ve_grad_noise2d(p) * amp;
    norm += amp;
    p = float2(p.x * 0.8f - p.y * 0.6f, p.x * 0.6f + p.y * 0.8f) * 2.073f +
        float2(19.17f, 7.43f);
    amp *= 0.5f;
  }
  return clamp(sum / norm, 0.0f, 1.0f);
}

/* -------------------------------------------------------------------- */
/* 2D Wispy Cloud Layer (curved dome, Expanse Coverage + Curl Warp)     */
/* -------------------------------------------------------------------- */

float4 eval_cloud_layer(const VisualEnvData &ve,
                        sampler2D cloud_cov_tx,
                        sampler3D cloud_warp_tx,
                        float3 ray_dir)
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

  const float r0 = PBS_PLANET_RADIUS;
  const float2 t_dome = pbs_intersect_sphere(PBS_PLANET_RADIUS + alt_m, ray_dir.z, r0);
  const float dist = clamp(t_dome.y, 100.0f, 140000.0f);
  const float2 dome_xy = ray_dir.xy * (dist * (scale * 0.000038f));
  const float2 wind = float2(cos(wind_dir), sin(wind_dir)) * (wind_speed * time_sec * 0.03f);

  float2 p = dome_xy + wind;
  float2 a_warp = (float2(ve_grad_noise2d(p * 0.43f + float2(7.1f, -3.4f)),
                          ve_grad_noise2d(p * 0.43f + float2(-11.7f, 13.9f))) -
                   0.5f) *
                  0.75f;
  float2 warp = textureLod(cloud_warp_tx, float3((p + a_warp * 0.5f) * 0.37f, 0.17f), 0.0f).xy *
                    2.0f -
                1.0f;
  float2 pw = p + warp * 0.24f + a_warp * 0.45f;

  float n1 = textureLod(cloud_cov_tx, pw * 0.55f, 0.0f).r;
  float2 p2 = float2(pw.x * -0.737277f - pw.y * 0.675590f,
                     pw.x * 0.675590f + pw.y * -0.737277f) *
              1.618034f;
  float n2 = textureLod(cloud_cov_tx, p2 + wind * 0.35f, 0.0f).r;
  float macro_mod = mix(0.84f, 1.16f, ve_aperiodic_fbm2d(p * 0.24f + float2(2.3f, 9.1f)));
  float base = clamp((n1 * 0.65f + n2 * 0.35f) * macro_mod, 0.0f, 1.0f);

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

  float2 s_off = sun_dir.xy * 0.16f;
  float n_sun = textureLod(cloud_cov_tx, (pw + s_off) * 0.55f, 0.0f).r;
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
/* Expanse v1.7.4 Volumetric Clouds (All 16 Audited Bugs Fixed)         */
/* -------------------------------------------------------------------- */

static constexpr float EXPANSE_R_PLANET = 6360000.0f;

float expanse_remap(float v, float in_min, float in_max, float out_min, float out_max)
{
  float d = in_max - in_min;
  return (abs(d) < 1e-6f) ? out_min : (out_min + ((v - in_min) / d) * (out_max - out_min));
}

float2 expanse_sample_height_lut(const VisualEnvData &ve, float h)
{
  float f = clamp(h, 0.0f, 1.0f) * 15.0f;
  int i0 = clamp(int(floor(f)), 0, 15);
  int i1 = min(i0 + 1, 15);
  float t = f - float(i0);
  float4 p0 = ve.vc_height_lut[i0 >> 1];
  float2 v0 = ((i0 & 1) == 0) ? p0.xy : p0.zw;
  float4 p1 = ve.vc_height_lut[i1 >> 1];
  float2 v1 = ((i1 & 1) == 0) ? p1.xy : p1.zw;
  return mix(v0, v1, t);
}

/* Bug #10 fix: exact 2-segment spherical shell ray intersection (below / inside / above). */
int expanse_intersect_shell(float3 ro_planet,
                            float3 rd,
                            float r_inner,
                            float r_outer,
                            float &s0,
                            float &e0,
                            float &s1,
                            float &e1)
{
  s0 = 0.0f;
  e0 = 0.0f;
  s1 = 0.0f;
  e1 = 0.0f;
  float b_o = dot(ro_planet, rd);
  float c_o = dot(ro_planet, ro_planet) - r_outer * r_outer;
  float disc_o = b_o * b_o - c_o;
  if (disc_o < 0.0f) {
    return 0;
  }
  float sq_o = sqrt(disc_o);
  float o0 = -b_o - sq_o;
  float o1 = -b_o + sq_o;
  if (o1 <= 0.0f) {
    return 0;
  }
  float t_outer_min = max(o0, 0.0f);
  float t_outer_max = o1;

  float c_i = dot(ro_planet, ro_planet) - r_inner * r_inner;
  float disc_i = b_o * b_o - c_i;
  bool hit_inner = (disc_i >= 0.0f);
  float sq_i = hit_inner ? sqrt(max(disc_i, 0.0f)) : 0.0f;
  float i0 = -b_o - sq_i;
  float i1 = -b_o + sq_i;

  float r_g = EXPANSE_R_PLANET - 500.0f;
  float c_g = dot(ro_planet, ro_planet) - r_g * r_g;
  float disc_g = b_o * b_o - c_g;
  float g0 = (disc_g >= 0.0f) ? (-b_o - sqrt(max(disc_g, 0.0f))) : -1.0f;

  float r_cam = length(ro_planet);
  if (r_cam < r_inner) {
    if ((disc_g >= 0.0f && g0 > 0.0f && g0 < i1) || !hit_inner || i1 <= 0.0f || i1 >= t_outer_max)
    {
      return 0;
    }
    s0 = i1;
    e0 = t_outer_max;
    return 1;
  }

  if (r_cam <= r_outer) {
    if (hit_inner && i0 > 0.0f && i0 < t_outer_max) {
      s0 = 0.0f;
      e0 = i0;
      bool hits_grd = (disc_g >= 0.0f && g0 > 0.0f && g0 < i1);
      if (!hits_grd && i1 > i0 && i1 < t_outer_max) {
        s1 = i1;
        e1 = t_outer_max;
        return 2;
      }
      return 1;
    }
    s0 = 0.0f;
    e0 = t_outer_max;
    return 1;
  }

  if (hit_inner && i0 > t_outer_min && i0 < t_outer_max) {
    s0 = t_outer_min;
    e0 = i0;
    bool hits_grd = (disc_g >= 0.0f && g0 > 0.0f && g0 < i1);
    if (!hits_grd && i1 > i0 && i1 < t_outer_max) {
      s1 = i1;
      e1 = t_outer_max;
      return 2;
    }
    return 1;
  }
  s0 = t_outer_min;
  e0 = t_outer_max;
  return 1;
}

/* Expanse v1.7.4 density cascade: low3D (0) -> med3D (1) -> hi3D (2).
 * Fixes bugs #1 (2x hi3D), #2 (swapped avg), #3 (wrong overload), #14 (curl), #15 (early-out). */
/* Shared Expanse Anti-Tiling helpers (exact parity with CPU world_expanse_clouds.cc). */
float2 expanse_hash22(float2 p)
{
  float3 p3 = fract(float3(p.x, p.y, p.x) * float3(0.1031f, 0.1030f, 0.0973f));
  p3 += dot(p3, float3(p3.y, p3.z, p3.x) + 33.33f);
  return fract(float2((p3.x + p3.y) * p3.z, (p3.x + p3.z) * p3.y));
}

float2 expanse_rotate_2d(float2 p, float angle)
{
  float c = cos(angle);
  float s = sin(angle);
  return float2(p.x * c - p.y * s, p.x * s + p.y * c);
}

void expanse_stochastic_hex_grid(float2 uv,
                                 float scale,
                                 float2 &v0,
                                 float2 &v1,
                                 float2 &v2,
                                 float3 &w)
{
  float2 su = uv * max(scale, 1.0f);
  float2 skew_uv = float2(su.x - 0.57735027f * su.y, 1.15470054f * su.y);
  float2 vx_id = floor(skew_uv);
  float3 bary = float3(fract(skew_uv), 0.0f);
  bary.z = 1.0f - bary.x - bary.y;
  if (bary.z > 0.0f) {
    v0 = vx_id;
    v1 = vx_id + float2(0.0f, 1.0f);
    v2 = vx_id + float2(1.0f, 0.0f);
    w = float3(bary.z, bary.y, bary.x);
  }
  else {
    v0 = vx_id + float2(1.0f, 1.0f);
    v1 = vx_id + float2(1.0f, 0.0f);
    v2 = vx_id + float2(0.0f, 1.0f);
    w = float3(-bary.z, 1.0f - bary.y, 1.0f - bary.x);
  }
}

float expanse_sample_2d_antitile(sampler2D tx,
                                 float2 uv,
                                 bool use_stoch,
                                 float stoch_scale,
                                 float rot_jitter)
{
  if (!use_stoch && rot_jitter <= 1e-4f) {
    return textureLod(tx, uv, 0.0f).r;
  }
  float2 v0, v1, v2;
  float3 w;
  float sc = use_stoch ? max(stoch_scale, 1.0f) : 1.732f;
  expanse_stochastic_hex_grid(uv, sc, v0, v1, v2, w);

  float2 r0 = expanse_hash22(v0);
  float2 r1 = expanse_hash22(v1);
  float2 r2 = expanse_hash22(v2);
  float2 u0 = uv, u1 = uv, u2 = uv;
  if (rot_jitter > 1e-4f) {
    u0 = expanse_rotate_2d(u0, (r0.x * 2.0f - 1.0f) * PBS_PI * rot_jitter);
    u1 = expanse_rotate_2d(u1, (r1.x * 2.0f - 1.0f) * PBS_PI * rot_jitter);
    u2 = expanse_rotate_2d(u2, (r2.x * 2.0f - 1.0f) * PBS_PI * rot_jitter);
  }
  float acc = textureLod(tx, u0 + r0, 0.0f).r * w.x + textureLod(tx, u1 + r1, 0.0f).r * w.y +
              textureLod(tx, u2 + r2, 0.0f).r * w.z;
  float w_len = max(length(w), 0.58f);
  return clamp(0.5f + (acc - 0.5f) / w_len, 0.0f, 1.0f);
}

float expanse_sample_3d_antitile(sampler3D tx,
                                 float3 uvw,
                                 bool use_stoch,
                                 float stoch_scale,
                                 float rot_jitter)
{
  if (!use_stoch && rot_jitter <= 1e-4f) {
    return textureLod(tx, uvw, 0.0f).r;
  }
  float2 v0, v1, v2;
  float3 w;
  float sc = use_stoch ? max(stoch_scale, 1.0f) : 1.732f;
  expanse_stochastic_hex_grid(uvw.xy, sc, v0, v1, v2, w);

  float2 r0 = expanse_hash22(v0);
  float2 r1 = expanse_hash22(v1);
  float2 r2 = expanse_hash22(v2);
  float2 u0 = uvw.xy, u1 = uvw.xy, u2 = uvw.xy;
  if (rot_jitter > 1e-4f) {
    u0 = expanse_rotate_2d(u0, (r0.x * 2.0f - 1.0f) * PBS_PI * rot_jitter);
    u1 = expanse_rotate_2d(u1, (r1.x * 2.0f - 1.0f) * PBS_PI * rot_jitter);
    u2 = expanse_rotate_2d(u2, (r2.x * 2.0f - 1.0f) * PBS_PI * rot_jitter);
  }
  float acc = textureLod(tx, float3(u0 + r0, uvw.z), 0.0f).r * w.x +
              textureLod(tx, float3(u1 + r1, uvw.z), 0.0f).r * w.y +
              textureLod(tx, float3(u2 + r2, uvw.z), 0.0f).r * w.z;
  float w_len = max(length(w), 0.58f);
  return clamp(0.5f + (acc - 0.5f) / w_len, 0.0f, 1.0f);
}

float expanse_sample_density(const VisualEnvData &ve,
                             sampler2D cloud_cov_tx,
                             sampler3D cloud_base_tx,
                             sampler3D cloud_struct_tx,
                             sampler3D cloud_detail_tx,
                             sampler3D cloud_warp_tx,
                             float3 p_world,
                             float2 wind_off_xy,
                             float2 wind_dir_v,
                             float r_inner,
                             float inv_thickness,
                             float horz_atten,
                             float detail_fade,
                             int detail_level)
{
  float3 p_planet = p_world + float3(0.0f, 0.0f, EXPANSE_R_PLANET);
  float r = length(p_planet);
  float h = (r - r_inner) * inv_thickness;
  if (h <= 0.0f || h >= 1.0f) {
    return 0.0f;
  }

  float2 lut = expanse_sample_height_lut(ve, h);
  float density_grad = lut.x;
  float cov_grad = lut.y;
  if (density_grad <= 1e-4f || cov_grad <= 1e-4f) {
    return 0.0f;
  }

  float shape_scale = max(ve.vc_params1.z, 1e-5f);
  float detail_scale = max(ve.vc_params1.w, 1e-5f);
  float thickness = max(ve.vc_params0.w, 50.0f);

  bool stoch_cov = (ve.config.x & VE_SHADER_FLAG_VC_STOCHASTIC_COV) != 0;
  bool stoch_base = (ve.config.x & VE_SHADER_FLAG_VC_STOCHASTIC_BASE) != 0;
  float stoch_scale = max(ve.vc_antitile0.x, 1.0f);
  float mw_strength = clamp(ve.vc_antitile0.y, 0.0f, 1.0f);
  float mw_scale = clamp(ve.vc_antitile0.z, 0.05f, 2.0f);
  float rot_jitter = clamp(ve.vc_antitile0.w, 0.0f, 1.0f);

  float2 skew_xy = wind_dir_v * (h * ve.vc_params5.y * thickness * 0.5f);
  float2 p_xy = p_world.xy + wind_off_xy - skew_xy;

  /* Dual-scale + Stochastic + Rotation-Jitter 2D Coverage sample. */
  float cov_scale = shape_scale * 0.22f;
  float2 cov_uv0 = p_xy * cov_scale;
  float2 cov_uv1 = float2(p_xy.x * 0.809f - p_xy.y * 0.588f,
                          p_xy.x * 0.588f + p_xy.y * 0.809f) *
                       (cov_scale * mw_scale) +
                   float2(0.37f, 0.71f);
  float cov_s0 = expanse_sample_2d_antitile(
      cloud_cov_tx, cov_uv0, stoch_cov, stoch_scale, rot_jitter);
  float cov_s1 = textureLod(cloud_cov_tx, cov_uv1, 0.0f).r;
  float cov_sample = cov_s0 * 0.68f + cov_s1 * 0.32f;

  float cov_i = clamp(ve.vc_params0.x, 0.0f, 1.0f);
  float cov = clamp((cov_i * cov_i) * (cov_sample * cov_grad) * 6.5f + cov_i * cov_grad * 0.32f,
                    0.0f,
                    1.0f);
  if (cov <= 1e-4f) {
    return 0.0f;
  }

  float3 base_uvw = float3(p_xy * shape_scale, h * (thickness * shape_scale));
  base_uvw.xy += float2(cov_s1 - 0.5f, (cov_s0 - cov_s1) * 0.5f) * mw_strength;
  float base_warp = ve.vc_params3.x;
  if (base_warp > 1e-4f) {
    float3 w = textureLod(cloud_warp_tx, base_uvw * 0.85f, 0.0f).xyz * 2.0f - 1.0f;
    base_uvw += w * (base_warp * 0.28f);
  }
  float base_val = expanse_sample_3d_antitile(
      cloud_base_tx, base_uvw, stoch_base, stoch_scale, rot_jitter);
  float low_lod = clamp(expanse_remap(base_val, 1.0f - cov, 1.0f, 0.0f, 1.0f), 0.0f, 1.0f) *
                  density_grad * horz_atten;
  if (low_lod <= 1e-4f || detail_level == 0 || detail_fade <= 0.01f) {
    return low_lod;
  }

  /* Structure erosion (med3D, modulated by Detail Fade Distance). */
  float3 struct_uvw = base_uvw * 2.35f + float3(wind_off_xy * (shape_scale * 0.35f), 0.0f);
  float struct_val = textureLod(cloud_struct_tx, struct_uvw, 0.0f).r;
  float med_lod = low_lod;
  float str_i = ve.vc_params2.x * detail_fade;
  float str_m = ve.vc_params2.y * detail_fade;
  if (str_i > 1e-4f) {
    float erode = str_i * (1.0f - struct_val) * density_grad * horz_atten;
    med_lod = clamp(expanse_remap(med_lod, erode, 1.0f, 0.0f, 1.0f), 0.0f, 1.0f);
  }
  if (str_m > 1e-4f && med_lod > 1e-4f) {
    med_lod *= pow(max(struct_val, 1e-4f), 2.5f * str_m);
  }
  if (med_lod <= 1e-4f || detail_level == 1) {
    return med_lod;
  }

  /* Fine detail erosion (hi3D, modulated by Detail Fade Distance). */
  float3 det_uvw = float3(p_xy * detail_scale, h * (thickness * detail_scale));
  float det_warp = ve.vc_params3.y;
  if (det_warp > 1e-4f) {
    float3 dw = textureLod(cloud_warp_tx, det_uvw * 0.5f, 0.0f).xyz * 2.0f - 1.0f;
    det_uvw += dw * (det_warp * 0.25f);
  }
  float det_val = textureLod(cloud_detail_tx, det_uvw, 0.0f).r;
  float hi_lod = med_lod;
  float det_i = ve.vc_params2.z * detail_fade;
  float det_m = ve.vc_params2.w * detail_fade;
  if (det_i > 1e-4f) {
    float erode_d = det_i * det_val * density_grad * horz_atten;
    hi_lod = clamp(expanse_remap(hi_lod, erode_d, 1.0f, 0.0f, 1.0f), 0.0f, 1.0f);
  }
  if (det_m > 1e-4f && hi_lod > 1e-4f) {
    hi_lod *= pow(max(1.0f - det_val, 1e-4f), 2.0f * det_m);
  }
  return hi_lod;
}

float4 expanse_eval_high_cirrus(const VisualEnvData &ve,
                                sampler2D cloud_cov_tx,
                                sampler3D cloud_warp_tx,
                                float3 ro_planet,
                                float3 rd,
                                float3 sun_dir,
                                float3 sun_col,
                                float3 sky_amb,
                                float2 wind_off_xy,
                                float max_t)
{
  float cirrus_cov = ve.vc_params5.z;
  if ((ve.config.x & VE_SHADER_FLAG_VC_CIRRUS_LAYER) == 0 || cirrus_cov <= 1e-3f || rd.z <= 0.015f)
  {
    return float4(0.0f, 0.0f, 0.0f, 1.0f);
  }
  float r_c = EXPANSE_R_PLANET + max(ve.vc_params5.w, 2500.0f);
  float b = dot(ro_planet, rd);
  float c = dot(ro_planet, ro_planet) - r_c * r_c;
  float disc = b * b - c;
  if (disc <= 0.0f) {
    return float4(0.0f, 0.0f, 0.0f, 1.0f);
  }
  float t = -b + sqrt(disc);
  if (t <= 0.0f || t > min(180000.0f, max_t)) {
    return float4(0.0f, 0.0f, 0.0f, 1.0f);
  }
  float3 hit_w = (ro_planet + rd * t) - float3(0.0f, 0.0f, EXPANSE_R_PLANET);
  float2 p = hit_w.xy + wind_off_xy * 1.4f;
  float2 uv_m = float2(p.x * 0.000045f, p.y * 0.00018f);
  float3 cw = textureLod(cloud_warp_tx, float3(p * 0.00008f, 0.35f), 0.0f).xyz * 2.0f - 1.0f;
  uv_m += cw.xy * 0.14f;
  float s0 = textureLod(cloud_cov_tx, uv_m, 0.0f).r;
  float s1 = textureLod(cloud_cov_tx, uv_m * float2(2.3f, 1.9f) + float2(0.19f, -0.31f), 0.0f).r;
  float wisp = clamp(
      expanse_remap(s0 * 0.65f + s1 * 0.35f, 1.0f - cirrus_cov * 0.92f, 1.0f, 0.0f, 1.0f),
      0.0f,
      1.0f);
  float hf = smoothstep(0.015f, 0.16f, rd.z);
  float od = wisp * wisp * 0.85f * hf;
  if (od <= 1e-4f) {
    return float4(0.0f, 0.0f, 0.0f, 1.0f);
  }
  float cos_theta = dot(rd, sun_dir);
  float phase = max(hg_phase(cos_theta, 0.72f), 0.35f * hg_phase(cos_theta, 0.92f));
  float T = exp(-od);
  float3 lit = sun_col * (phase * 1.45f) + sky_amb * 0.85f;
  return float4(max(lit * (1.0f - T), float3(0.0f)), T);
}

/* Main Expanse volumetric raymarcher with coarse-to-fine empty-space skipping,
 * interactive depth bounding, deep PBS aerial perspective (Bug #12 safe), and weighted depth
 * output (Bug #4 fixed). */
float4 expanse_eval_volumetric_clouds(const VisualEnvData &ve,
                                      sampler2D cloud_cov_tx,
                                      sampler3D cloud_base_tx,
                                      sampler3D cloud_struct_tx,
                                      sampler3D cloud_detail_tx,
                                      sampler3D cloud_warp_tx,
                                      float3 ray_origin,
                                      float3 ray_dir,
                                      float max_scene_dist,
                                      float jitter,
                                      int max_steps,
                                      bool fast_mode,
                                      float &r_cloud_depth)
{
  r_cloud_depth = 1e7f;
  const float cov = clamp(ve.vc_params0.x, 0.0f, 1.0f);
  const float density_mul = max(ve.vc_params0.y, 0.0f);
  if (cov <= 0.001f || density_mul <= 1e-4f) {
    return float4(0.0f, 0.0f, 0.0f, 1.0f);
  }

  const float bottom_alt = max(ve.vc_params0.z, 20.0f);
  const float thickness = max(ve.vc_params0.w, 50.0f);
  const float r_inner = EXPANSE_R_PLANET + bottom_alt;
  const float r_outer = r_inner + thickness;
  const float inv_thickness = 1.0f / thickness;

  const float wind_speed = ve.vc_params1.x;
  const float wind_dir = ve.vc_params1.y;
  const float time_sec = ve.screen_time.z;
  const float2 wind_dir_v = float2(cos(wind_dir), sin(wind_dir));
  const float2 wind_off_xy = wind_dir_v * (wind_speed * time_sec);

  float3 sun_dir, sun_col, amb_col;
  compute_cloud_lighting(ve, ve.vc_sun_light.rgb, ve.vc_ambient_light.rgb, sun_dir, sun_col, amb_col);

  const float3 ro_planet = ray_origin + float3(0.0f, 0.0f, EXPANSE_R_PLANET);
  float4 cirrus = fast_mode ?
                      float4(0.0f, 0.0f, 0.0f, 1.0f) :
                      expanse_eval_high_cirrus(ve,
                                               cloud_cov_tx,
                                               cloud_warp_tx,
                                               ro_planet,
                                               ray_dir,
                                               sun_dir,
                                               sun_col,
                                               amb_col,
                                               wind_off_xy,
                                               max_scene_dist);

  float seg_s0, seg_e0, seg_s1, seg_e1;
  int seg_count = expanse_intersect_shell(
      ro_planet, ray_dir, r_inner, r_outer, seg_s0, seg_e0, seg_s1, seg_e1);
  if (seg_count == 0) {
    return cirrus;
  }

  /* Hoist loop invariants (Bug #16 fix). */
  const float cos_theta = dot(ray_dir, sun_dir);
  const float g_main = clamp(ve.vc_params3.z, -0.9f, 0.95f);
  const float silver_int = max(ve.vc_params3.w, 0.0f);
  const float g_silver = clamp(0.99f - ve.vc_params4.x, -0.9f, 0.985f);
  const float phase_sun_0 = max(hg_phase(cos_theta, g_main),
                                silver_int * hg_phase(cos_theta, g_silver));
  const float phase_back = hg_phase(cos_theta, -0.25f);
  const float phase_0 = 0.85f * phase_sun_0 + 0.15f * phase_back;

  /* Strictly positive multi-scattering octaves (Bug #5 fix — zero log(mfp)<=0 collapse). */
  const float ms_rf = clamp(ve.vc_params4.y, 0.0f, 3.0f);
  const float ms_a = clamp(0.45f + 0.35f * ve.vc_params4.z, 0.10f, 0.88f);
  const float ms_b = clamp(ve.vc_params4.w, 0.05f, 0.85f);
  const float phase_1 = hg_phase(cos_theta, g_main * 0.50f);
  const float phase_2 = hg_phase(cos_theta, g_main * 0.25f);
  const float phase_3 = PBS_ISOTROPIC_PHASE;

  const float extinction_scale = density_mul * 0.035f;
  const float sun_horizon = smoothstep(-0.06f, 0.12f, sun_dir.z);
  const float3 ground_bounce = ve.pbs_ground_color.rgb;
  const bool has_sun = (ve.screen_time.y > 0.5f) && (sun_horizon > 1e-3f);
  const int shadow_taps = fast_mode ? 2 : 4;
  const int detail_lod = fast_mode ? 1 : 2;
  const float sh_fracs[4] = {0.06f, 0.18f, 0.42f, 0.85f};
  const float sh_weights[4] = {0.08f, 0.16f, 0.28f, 0.48f};

  float3 scattered = float3(0.0f);
  float transmittance = 1.0f;
  float t_weighted = 0.0f;
  float w_sum = 0.0f;

  for (int seg = 0; seg < seg_count && transmittance > 0.01f; seg++) {
    float t0 = (seg == 0) ? seg_s0 : seg_s1;
    float t1 = (seg == 0) ? seg_e0 : seg_e1;
    t1 = min(t1, min(t0 + (fast_mode ? 45000.0f : 90000.0f), max_scene_dist));
    float seg_len = t1 - t0;
    if (seg_len <= 1.0f) {
      continue;
    }

    int steps = (seg_count == 1) ? max_steps : max(12, max_steps / 2);
    float fine_dt = seg_len / float(steps);
    float t = t0 + jitter * fine_dt;
    bool in_cloud = false;
    int empty_streak = 0;
    int iter_budget = steps + 16;

    for (int it = 0; it < iter_budget && t < t1 && transmittance > 0.01f; it++) {
      float cur_dt = in_cloud ? fine_dt : min(fine_dt * 2.2f, t1 - t + 1e-3f);
      float3 pos = ray_origin + ray_dir * t;
      float horz_dist = length(pos.xy - ray_origin.xy);
      float horz_atten = exp(-max(horz_dist - 18000.0f, 0.0f) * 0.000022f);
      if (horz_atten <= 0.01f) {
        break;
      }
      float df_min = max(ve.vc_antitile1.x, 0.0f);
      float df_max = max(ve.vc_antitile1.y, df_min + 1.0f);
      float detail_fade = 1.0f - smoothstep(df_min, df_max, horz_dist);

      if (!in_cloud) {
        float low_d = expanse_sample_density(ve,
                                             cloud_cov_tx,
                                             cloud_base_tx,
                                             cloud_struct_tx,
                                             cloud_detail_tx,
                                             cloud_warp_tx,
                                             pos,
                                             wind_off_xy,
                                             wind_dir_v,
                                             r_inner,
                                             inv_thickness,
                                             horz_atten,
                                             detail_fade,
                                             0);
        if (low_d > 1e-4f) {
          /* Back up half a coarse step and enter fine detail march cleanly. */
          t = max(t0, t - cur_dt * 0.5f);
          in_cloud = true;
          empty_streak = 0;
          continue;
        }
        t += cur_dt;
        continue;
      }

      float d = expanse_sample_density(ve,
                                       cloud_cov_tx,
                                       cloud_base_tx,
                                       cloud_struct_tx,
                                       cloud_detail_tx,
                                       cloud_warp_tx,
                                       pos,
                                       wind_off_xy,
                                       wind_dir_v,
                                       r_inner,
                                       inv_thickness,
                                       horz_atten,
                                       detail_fade,
                                       detail_lod);
      if (d <= 1e-4f) {
        empty_streak++;
        if (empty_streak >= 6) {
          in_cloud = false;
        }
        t += fine_dt;
        continue;
      }
      empty_streak = 0;

      float sigma_t = d * extinction_scale;
      float step_od = sigma_t * fine_dt;
      float step_T = exp(-step_od);

      /* 4-step exponential sun self-shadowing (Expanse selfShadow3D). */
      float sun_od = 0.0f;
      if (has_sun) {
        for (int k = 0; k < shadow_taps; k++) {
          float3 sp = pos + sun_dir * (sh_fracs[k] * thickness);
          int sh_lod = (k < 2 && !fast_mode) ? 1 : 0;
          float sd = expanse_sample_density(ve,
                                            cloud_cov_tx,
                                            cloud_base_tx,
                                            cloud_struct_tx,
                                            cloud_detail_tx,
                                            cloud_warp_tx,
                                            sp,
                                            wind_off_xy,
                                            wind_dir_v,
                                            r_inner,
                                            inv_thickness,
                                            horz_atten,
                                            detail_fade,
                                            sh_lod);
          sun_od += sd * extinction_scale * (sh_weights[k] * thickness);
        }
      }

      float scatter_sun = exp(-sun_od) * phase_0;
      if (ms_rf > 1e-4f) {
        float ms = ms_a * exp(-sun_od * ms_b) * phase_1 +
                   (ms_a * ms_a) * exp(-sun_od * (ms_b * ms_b)) * phase_2 +
                   (ms_a * ms_a * ms_a) * exp(-sun_od * (ms_b * ms_b * ms_b)) * phase_3;
        scatter_sun += ms_rf * ms;
      }
      float powder = 1.0f - 0.65f * exp(-sun_od * 2.0f);
      float powder_blend = mix(1.0f, powder, clamp(0.5f - 0.5f * cos_theta, 0.0f, 1.0f));

      float h_norm = clamp(
          (length(pos + float3(0.0f, 0.0f, EXPANSE_R_PLANET)) - r_inner) * inv_thickness,
          0.0f,
          1.0f);
      float amb_height = mix(0.35f, 1.0f, pow(max(h_norm, 1e-4f), 0.7f));
      float3 ground_lit = ground_bounce * ((1.0f - h_norm) * 0.18f * sun_horizon);
      float3 S = sun_col * (scatter_sun * powder_blend * sun_horizon * 3.2f) +
                 amb_col * amb_height + ground_lit;

      float dT = transmittance * (1.0f - step_T);
      scattered += S * dT;
      /* Bug #4 fix: weighted distance includes full march_start + t_rel! */
      t_weighted += t * dT;
      w_sum += dT;
      transmittance *= step_T;
      t += fine_dt;
    }
  }

  /* Bug #6 fix: safe weighted depth & transmittance without normalize(0) NaN. */
  if (w_sum > 1e-5f) {
    r_cloud_depth = t_weighted / w_sum;
  }

  /* Deep PBS Aerial Perspective (Bug #12 fix: Taylor safe when abs(dy) < 1e-4). */
  if ((ve.config.x & VE_SHADER_FLAG_PBR_SKY) != 0 && w_sum > 1e-5f) {
    const PbsAtmosphere atm = pbs_make_atmosphere(ve);
    float ap_dist = min(r_cloud_depth, 120000.0f);
    float3 ext_avg = atm.air_ext + float3(atm.aer_ext);
    float dy = ray_dir.z * ap_dist / max(atm.air_scale_h, 100.0f);
    float hf = (abs(dy) < 1e-4f) ? (1.0f - 0.5f * dy) : ((1.0f - exp(-dy)) / dy);
    float3 ap_T = exp(-ext_avg * (ap_dist * clamp(hf, 0.0f, 1.0f) * 0.55f));
    float3 sky_haze = pbs_eval_sky_dir(ve, ray_dir, false);
    float3 blend_in = (float3(1.0f) - ap_T) * (1.0f - transmittance);
    scattered = scattered * ap_T + sky_haze * blend_in;
  }

  /* Smoothly collapse deep optical transmittance tail (< 6% -> exact 0 at <= 1.8%) so HDR sun
   * discs cannot bleed as bright pinpricks through thick storm/overcast cloud decks. */
  if (transmittance < 0.06f) {
    transmittance *= smoothstep(0.018f, 0.06f, transmittance);
  }

  /* Composite High Cirrus behind main volumetric clouds. */
  scattered += cirrus.rgb * transmittance;
  transmittance *= cirrus.a;

  if (any(isnan(scattered)) || any(isinf(scattered)) || isnan(transmittance) ||
      isinf(transmittance))
  {
    r_cloud_depth = 1e7f;
    return float4(0.0f, 0.0f, 0.0f, 1.0f);
  }
  return float4(max(scattered, float3(0.0f)), clamp(transmittance, 0.0f, 1.0f));
}

float4 eval_all_clouds(const VisualEnvData &ve,
                       sampler2D cloud_cov_tx,
                       sampler3D cloud_base_tx,
                       sampler3D cloud_struct_tx,
                       sampler3D cloud_detail_tx,
                       sampler3D cloud_warp_tx,
                       float3 ray_origin,
                       float3 ray_dir,
                       float max_scene_dist,
                       float jitter,
                       int vc_steps,
                       bool fast_mode,
                       float &r_cloud_depth)
{
  r_cloud_depth = 1e7f;
  float4 res = float4(0.0f, 0.0f, 0.0f, 1.0f);
  if ((ve.config.x & VE_SHADER_FLAG_CLOUD_LAYER) != 0 && max_scene_dist > 50000.0f) {
    res = eval_cloud_layer(ve, cloud_cov_tx, cloud_warp_tx, ray_dir);
  }
  if ((ve.config.x & VE_SHADER_FLAG_VOL_CLOUDS) != 0) {
    float4 vc = expanse_eval_volumetric_clouds(ve,
                                               cloud_cov_tx,
                                               cloud_base_tx,
                                               cloud_struct_tx,
                                               cloud_detail_tx,
                                               cloud_warp_tx,
                                               ray_origin,
                                               ray_dir,
                                               max_scene_dist,
                                               jitter,
                                               vc_steps,
                                               fast_mode,
                                               r_cloud_depth);
    res.rgb = res.rgb * vc.a + vc.rgb;
    res.a = res.a * vc.a;
  }
  return res;
}

/* Shared Cloud Shadow Map lookup used by Volumetric Fog, Deferred, Forward, and HW RT. */
float expanse_sample_cloud_shadow(const VisualEnvData &ve,
                                  sampler2D cloud_shadow_tx,
                                  float3 world_pos)
{
  if (ve.vc_shadow_right.w < 0.5f) {
    return 1.0f;
  }
  float3 L = safe_normalize(ve.sun_dir_energy.xyz);
  if (L.z <= 0.03f) {
    return 1.0f;
  }
  /* Project world_pos along sun ray onto the shadow plane passing through vc_shadow_origin. */
  float3 rel = world_pos - ve.vc_shadow_origin.xyz;
  float3 rel_proj = rel - L * dot(rel, L);
  float inv_half = ve.vc_shadow_origin.w;
  float2 uv = float2(dot(rel_proj, ve.vc_shadow_right.xyz),
                     dot(rel_proj, ve.vc_shadow_up.xyz)) *
                  (inv_half * 0.5f) +
              0.5f;
  if (any(lessThan(uv, float2(0.0f))) || any(greaterThan(uv, float2(1.0f)))) {
    return 1.0f;
  }
  return clamp(textureLod(cloud_shadow_tx, uv, 0.0f).r, 0.0f, 1.0f);
}

/* Equirectangular mapping matching Cycles World & cloud_refl_comp 1:1. */
float2 expanse_dir_to_equirect_uv(float3 dir)
{
  float3 d = safe_normalize(dir);
  float phi = atan(d.y, d.x);
  float u = 0.5f - phi * (0.5f / PBS_PI);
  float v = 1.0f - acos(clamp(d.z, -1.0f, 1.0f)) * PBS_INV_PI;
  return float2(fract(u), clamp(v, 0.0f, 1.0f));
}

/* Bug #8 fix: 5-tap Catmull-Rom filter (10 bilinear fetches vs 18) applied strictly to RGB
 * so negative filter lobes NEVER ring depth or transmittance! */
float3 expanse_catmull_rom_5tap_rgb(sampler2D tex, float2 uv, float2 tex_size)
{
  float2 inv_size = 1.0f / max(tex_size, float2(1.0f));
  float2 sample_pos = uv * tex_size;
  float2 tc1 = floor(sample_pos - 0.5f) + 0.5f;
  float2 f = sample_pos - tc1;
  float2 f2 = f * f;
  float2 f3 = f2 * f;

  float2 w0 = f2 - 0.5f * (f3 + f);
  float2 w1 = 1.5f * f3 - 2.5f * f2 + 1.0f;
  float2 w3 = 0.5f * (f3 - f2);
  float2 w2 = 1.0f - w0 - w1 - w3;

  float2 w12 = w1 + w2;
  float2 tc0 = (tc1 - 1.0f) * inv_size;
  float2 tc3 = (tc1 + 2.0f) * inv_size;
  float2 tc12 = (tc1 + w2 / max(w12, float2(1e-5f))) * inv_size;

  float3 c0 = textureLod(tex, float2(tc12.x, tc0.y), 0.0f).rgb;
  float3 c1 = textureLod(tex, float2(tc0.x, tc12.y), 0.0f).rgb;
  float3 c2 = textureLod(tex, float2(tc12.x, tc12.y), 0.0f).rgb;
  float3 c3 = textureLod(tex, float2(tc3.x, tc12.y), 0.0f).rgb;
  float3 c4 = textureLod(tex, float2(tc12.x, tc3.y), 0.0f).rgb;

  float s0 = w12.x * w0.y;
  float s1 = w0.x * w12.y;
  float s2 = w12.x * w12.y;
  float s3 = w3.x * w12.y;
  float s4 = w12.x * w3.y;
  float w_tot = max(s0 + s1 + s2 + s3 + s4, 1e-5f);
  return max((c0 * s0 + c1 * s1 + c2 * s2 + c3 * s3 + c4 * s4) / w_tot, float3(0.0f));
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
  const int2 trace_size = srt.ve.cloud_screen.zw;
  const int2 tc = int2(global_id.x, global_id.y + uint(srt.band_offset_y));
  const int flags = srt.ve.config.x;
  const bool interactive = (flags & VE_SHADER_FLAG_VC_INTERACTIVE_DEPTH) != 0 &&
                           (flags & VE_SHADER_FLAG_VOL_CLOUDS) != 0;
  const ViewMatrices view = views.get(0);
  const float3 ray_origin = view.viewinv[3].xyz();

  /* Sub-pixel 2x2 Bayer offset for temporal viewport reprojection (0,0 in F12 / full-res). */
  const int frame_idx = srt.ve.config.z;
  const bool subres_bayer = ((flags & VE_SHADER_FLAG_VC_IS_IMAGE_RENDER) == 0) &&
                            ((flags & VE_SHADER_FLAG_VC_REPROJECTION) != 0) &&
                            (trace_size.x < full_size.x);
  int2 bayer_off = int2(0, 0);
  if (subres_bayer) {
    int phase = frame_idx & 3;
    bayer_off = (phase == 0) ? int2(0, 0) :
                (phase == 1) ? int2(1, 1) :
                (phase == 2) ? int2(1, 0) :
                               int2(0, 1);
  }
  const float2 scale_to_full = float2(full_size) / max(float2(trace_size), float2(1.0f));
  const int2 full_px = clamp(
      int2(floor((float2(tc) + 0.5f) * scale_to_full)) + bayer_off,
      int2(0),
      max(full_size - int2(1), int2(0)));

  /* Conservative tile culling (supports interactive depth + flythrough!). */
  bool needs_trace = false;
  float scene_dist = 1e7f;
  if (tc.x < trace_size.x && tc.y < trace_size.y) {
    const float raw_d = reverse_z::read(texelFetch(srt.depth_tx, full_px, 0).r);
    if (raw_d >= 0.999999f) {
      needs_trace = true;
      scene_dist = 1e7f;
    }
    else if (interactive) {
      const float2 uv_p = (float2(full_px) + 0.5f) / max(float2(full_size), float2(1.0f));
      float3 vs_p = view.point_screen_to_view(float3(uv_p, raw_d));
      scene_dist = view.is_perspective() ? length(vs_p) : max(-vs_p.z, 0.0f);
      /* Trace whenever camera is inside/above cloud deck OR geometry is far enough to reach it. */
      float min_dist_to_deck = max(srt.ve.vc_params0.z - ray_origin.z, 0.0f);
      if (scene_dist > min_dist_to_deck * 0.95f || ray_origin.z >= srt.ve.vc_params0.z - 5.0f) {
        needs_trace = true;
      }
    }
    else {
      /* Check 2x2 neighborhood for sky pixels when interactive depth is disabled. */
      const int2 max_full = max(full_size - int2(1), int2(0));
      const int2 base_fc = min(int2(floor(float2(tc) * scale_to_full)), max_full);
      for (int dy = 0; dy < 2; dy++) {
        for (int dx = 0; dx < 2; dx++) {
          if (reverse_z::read(texelFetch(srt.depth_tx, min(base_fc + int2(dx, dy), max_full), 0).r) >=
              0.999999f)
          {
            needs_trace = true;
          }
        }
      }
    }
  }
  srt.tile_needs_trace[local_idx] = needs_trace ? 1u : 0u;
  barrier();
  if (local_idx < 32u) { srt.tile_needs_trace[local_idx] |= srt.tile_needs_trace[local_idx + 32u]; }
  barrier();
  if (local_idx < 16u) { srt.tile_needs_trace[local_idx] |= srt.tile_needs_trace[local_idx + 16u]; }
  barrier();
  if (local_idx < 8u) { srt.tile_needs_trace[local_idx] |= srt.tile_needs_trace[local_idx + 8u]; }
  barrier();
  if (local_idx < 4u) { srt.tile_needs_trace[local_idx] |= srt.tile_needs_trace[local_idx + 4u]; }
  barrier();
  if (local_idx < 2u) { srt.tile_needs_trace[local_idx] |= srt.tile_needs_trace[local_idx + 2u]; }
  barrier();
  if (local_idx == 0u) { srt.tile_needs_trace[0] |= srt.tile_needs_trace[1]; }
  barrier();

  if (tc.x >= trace_size.x || tc.y >= trace_size.y) {
    return;
  }
  if (srt.tile_needs_trace[0] == 0u || (interactive && !needs_trace)) {
    imageStoreFast(srt.out_raw_clouds_img, tc, float4(0.0f, 0.0f, 0.0f, 1.0f));
    imageStoreFast(srt.out_raw_depth_img, tc, float4(1e7f, 0.0f, 0.0f, 0.0f));
    return;
  }

  const float2 uv = (float2(full_px) + 0.5f) / max(float2(full_size), float2(1.0f));
  const float3 view_far = view.point_screen_to_view(float3(uv, 1.0f));
  const float3 ray_dir = safe_normalize((view.viewinv * float4(view_far, 0.0f)).xyz());

  /* Procedural Spatiotemporal Blue Noise (128x128x64) for crisp temporal convergence. */
  const float jitter = texelFetch(
                           srt.cloud_stbn_tx, int3(tc.x & 127, tc.y & 127, frame_idx & 63), 0)
                           .r;
  const int steps = clamp(srt.ve.config.y, 16, 128);

  float cloud_depth = 1e7f;
  const float4 cloud = eval_all_clouds(srt.ve,
                                       srt.cloud_cov_tx,
                                       srt.cloud_base_tx,
                                       srt.cloud_struct_tx,
                                       srt.cloud_detail_tx,
                                       srt.cloud_warp_tx,
                                       ray_origin,
                                       ray_dir,
                                       interactive ? scene_dist : 1e7f,
                                       jitter,
                                       steps,
                                       false,
                                       cloud_depth);
  imageStoreFast(srt.out_raw_clouds_img, tc, cloud);
  imageStoreFast(srt.out_raw_depth_img, tc, float4(cloud_depth, 0.0f, 0.0f, 0.0f));
}

[[compute, local_size(8, 8)]]
void clouds_resolve_comp([[resource_table]] const CloudsResolveResources &srt,
                         [[resource_table]] const draw::View &views,
                         [[global_invocation_id]] const uint3 global_id)
{
  const int2 full_size = srt.ve.cloud_screen.xy;
  const int2 trace_size = srt.ve.cloud_screen.zw;
  const int2 texel = int2(global_id.xy);
  if (texel.x >= full_size.x || texel.y >= full_size.y) {
    return;
  }

  const int flags = srt.ve.config.x;
  const bool vol_clouds = (flags & VE_SHADER_FLAG_VOL_CLOUDS) != 0;
  const bool base_reproj = vol_clouds && ((flags & VE_SHADER_FLAG_VC_REPROJECTION) != 0) &&
                           ((flags & VE_SHADER_FLAG_VC_IS_IMAGE_RENDER) == 0);
  const bool defer_comp = (flags & VE_SHADER_FLAG_VC_DEFER_COMPOSITE) != 0;
  const bool write_hist = base_reproj || defer_comp;
  const bool interactive = (flags & VE_SHADER_FLAG_VC_INTERACTIVE_DEPTH) != 0 && vol_clouds;
  const float raw_depth = reverse_z::read(texelFetch(srt.depth_tx, texel, 0).r);
  const bool is_sky = (raw_depth >= 0.999999f);

  if (!is_sky && !interactive) {
    if (write_hist) {
      imageStoreFast(srt.out_history_img, texel, float4(0.0f, 0.0f, 0.0f, -1.0f));
      imageStoreFast(srt.out_depth_history_img, texel, float4(1e7f, 0.0f, 0.0f, 0.0f));
    }
    return;
  }

  const ViewMatrices view = views.get(0);
  const float2 uv = (float2(texel) + 0.5f) / max(float2(full_size), float2(1.0f));
  float full_scene_dist = 1e7f;
  if (!is_sky) {
    float3 vs_p = view.point_screen_to_view(float3(uv, raw_depth));
    full_scene_dist = view.is_perspective() ? length(vs_p) : max(-vs_p.z, 0.0f);
  }

  /* Depth-aware 3x3 bilateral upsample from trace buffer (prevents foreground silhouette halos). */
  const float2 trace_f = uv * float2(trace_size) - 0.5f;
  const int2 base_tc = clamp(int2(round(trace_f)), int2(0), max(trace_size - int2(1), int2(0)));
  const int2 max_tc = max(trace_size - int2(1), int2(0));

  float4 cur;
  float cur_depth;
  if (trace_size.x == full_size.x && trace_size.y == full_size.y) {
    cur = texelFetch(srt.raw_clouds_tx, texel, 0);
    cur_depth = texelFetch(srt.raw_depth_tx, texel, 0).r;
  }
  else {
    float4 acc_c = float4(0.0f);
    float acc_d = 0.0f;
    float w_tot = 0.0f;
    float2 scale_to_full = float2(full_size) / max(float2(trace_size), float2(1.0f));
    for (int dy = -1; dy <= 1; dy++) {
      for (int dx = -1; dx <= 1; dx++) {
        int2 tc = clamp(base_tc + int2(dx, dy), int2(0), max_tc);
        float4 s = texelFetch(srt.raw_clouds_tx, tc, 0);
        float sd = texelFetch(srt.raw_depth_tx, tc, 0).r;
        int2 spx = clamp(int2((float2(tc) + 0.5f) * scale_to_full),
                         int2(0),
                         max(full_size - int2(1), int2(0)));
        float s_raw_d = reverse_z::read(texelFetch(srt.depth_tx, spx, 0).r);
        bool s_sky = (s_raw_d >= 0.999999f);
        float sw = (dx == 0 && dy == 0) ? 1.0f : ((dx == 0 || dy == 0) ? 0.5f : 0.25f);
        if (is_sky != s_sky) {
          sw *= 1e-4f;
        }
        else if (!is_sky) {
          float2 suv = (float2(spx) + 0.5f) / max(float2(full_size), float2(1.0f));
          float3 svs = view.point_screen_to_view(float3(suv, s_raw_d));
          float s_dist = view.is_perspective() ? length(svs) : max(-svs.z, 0.0f);
          float dz = abs(full_scene_dist - s_dist);
          sw *= exp(-dz / max(0.08f * full_scene_dist, 1.0f));
        }
        acc_c += s * sw;
        acc_d += sd * sw;
        w_tot += sw;
      }
    }
    cur = (w_tot > 1e-5f) ? (acc_c / w_tot) : textureLod(srt.raw_clouds_tx, uv, 0.0f);
    cur_depth = (w_tot > 1e-5f) ? (acc_d / w_tot) : texelFetch(srt.raw_depth_tx, base_tc, 0).r;
  }

  /* Temporal reprojection (Bug #8 5-tap Catmull-Rom on RGB only, Bug #9 fixed int2 3x3 clamp,
   * Bug #16 wind-compensated reprojection using real cloud hit depth). */
  const bool has_hist = (flags & VE_SHADER_FLAG_HAS_HISTORY) != 0 &&
                        (flags & VE_SHADER_FLAG_RESET_CLOUD_HIST) == 0 && base_reproj;

  if (has_hist) {
    float4 c_min = cur;
    float4 c_max = cur;
    for (int dy = -1; dy <= 1; dy++) {
      for (int dx = -1; dx <= 1; dx++) {
        int2 nc = clamp(base_tc + int2(dx, dy), int2(0), max_tc);
        float4 s = texelFetch(srt.raw_clouds_tx, nc, 0);
        c_min = min(c_min, s);
        c_max = max(c_max, s);
      }
    }

    const float3 view_far = view.point_screen_to_view(float3(uv, 1.0f));
    const float3 ray_dir = safe_normalize((view.viewinv * float4(view_far, 0.0f)).xyz());
    float reproj_dist = clamp(cur_depth, 20.0f, 50000.0f);
    float3 cloud_p = view.viewinv[3].xyz() + ray_dir * reproj_dist -
                     float3(srt.ve.vc_reproj.x, srt.ve.vc_reproj.y, 0.0f);
    const float4 prev_clip = srt.ve.history_persmat * float4(cloud_p, 1.0f);
    if (prev_clip.w > 1e-4f) {
      const float2 prev_uv = (prev_clip.xy / prev_clip.w) * 0.5f + 0.5f;
      if (all(greaterThanEqual(prev_uv, float2(0.0f))) && all(lessThan(prev_uv, float2(1.0f)))) {
        float hist_a = textureLod(srt.history_clouds_tx, prev_uv, 0.0f).a;
        if (hist_a >= 0.0f) {
          float3 hist_rgb = expanse_catmull_rom_5tap_rgb(
              srt.history_clouds_tx, prev_uv, float2(full_size));
          float4 hist = float4(hist_rgb, hist_a);
          /* Safe padded variance AABB clamp (prevents clamping collapse / rcp(0) NaN). */
          float4 pad = max((c_max - c_min) * 0.08f, float4(1e-4f));
          float4 clamped = clamp(hist, max(c_min - pad, float4(0.0f)), c_max + pad);
          float blend = (trace_size.x < full_size.x) ? 0.84f : 0.72f;
          cur = mix(cur, clamped, blend);
          float prev_d = textureLod(srt.history_depth_tx, prev_uv, 0.0f).r;
          if (prev_d < 5e6f && cur_depth < 5e6f) {
            cur_depth = mix(cur_depth, prev_d, blend);
          }
        }
      }
    }
  }

  cur.rgb = max(cur.rgb, float3(0.0f));
  cur.a = clamp(cur.a, 0.0f, 1.0f);
  if (write_hist) {
    imageStoreFast(srt.out_history_img, texel, cur);
    imageStoreFast(srt.out_depth_history_img, texel, float4(cur_depth, 0.0f, 0.0f, 0.0f));
  }
  if (defer_comp) {
    return;
  }
  if (cur.a >= 0.9999f && max(max(cur.r, cur.g), cur.b) <= 1e-6f) {
    return;
  }

  /* Exact premultiplied compositing preserving combined_tx.a (transmittance invariant!). */
  const float4 bg_rgba = imageLoad(srt.color_img, texel);
  float3 out_col = bg_rgba.rgb * cur.a + cur.rgb;
  if (any(isnan(out_col)) || any(isinf(out_col))) {
    return;
  }
  imageStoreFast(srt.color_img, texel, float4(out_col, bg_rgba.a));
}

[[compute, local_size(8, 8)]]
void cloud_shadow_comp([[resource_table]] const CloudShadowResources &srt,
                       [[global_invocation_id]] const uint3 global_id)
{
  const int2 tc = int2(global_id.xy);
  if (tc.x >= VISUAL_ENV_CLOUD_SHADOW_RES || tc.y >= VISUAL_ENV_CLOUD_SHADOW_RES) {
    return;
  }

  const float3 L = safe_normalize(srt.ve.sun_dir_energy.xyz);
  const float strength = clamp(srt.ve.vc_params5.x, 0.0f, 1.0f);
  if (L.z <= 0.03f || strength <= 1e-4f || srt.ve.vc_params0.x <= 1e-4f ||
      srt.ve.vc_params0.y <= 1e-4f)
  {
    imageStoreFast(srt.out_shadow_img, tc, float4(1.0f, 1e6f, 0.0f, 0.0f));
    return;
  }

  const float2 uv = ((float2(tc) + 0.5f) / float(VISUAL_ENV_CLOUD_SHADOW_RES)) * 2.0f - 1.0f;
  const float edge_d = max(abs(uv.x), abs(uv.y));
  const float edge_fade = 1.0f - smoothstep(0.85f, 1.0f, edge_d);
  if (edge_fade <= 1e-4f) {
    imageStoreFast(srt.out_shadow_img, tc, float4(1.0f, 1e6f, 0.0f, 0.0f));
    return;
  }

  const float half_ext = srt.ve.vc_reproj.w * 0.5f;
  const float3 p_plane = srt.ve.vc_shadow_origin.xyz +
                         srt.ve.vc_shadow_right.xyz * (uv.x * half_ext) +
                         srt.ve.vc_shadow_up.xyz * (uv.y * half_ext);

  const float bottom_alt = max(srt.ve.vc_params0.z, 20.0f);
  const float thickness = max(srt.ve.vc_params0.w, 50.0f);
  const float r_inner = EXPANSE_R_PLANET + bottom_alt;
  const float inv_thickness = 1.0f / thickness;
  const float extinction_scale = max(srt.ve.vc_params0.y, 0.0f) * 0.035f;

  const float wind_speed = srt.ve.vc_params1.x;
  const float wind_dir = srt.ve.vc_params1.y;
  const float time_sec = srt.ve.screen_time.z;
  const float2 wind_dir_v = float2(cos(wind_dir), sin(wind_dir));
  const float2 wind_off_xy = wind_dir_v * (wind_speed * time_sec);

  const float t_bot = (bottom_alt - p_plane.z) / L.z;
  const float t_top = (bottom_alt + thickness - p_plane.z) / L.z;
  const float span = min(max(t_top - t_bot, 1.0f), thickness * 8.0f);
  const int kShadowSteps = 8;
  const float ds = span / float(kShadowSteps);

  float od = 0.0f;
  float min_hit = 1e6f;
  for (int k = 0; k < kShadowSteps; k++) {
    float tk = t_bot + (float(k) + 0.5f) * ds;
    float3 p = p_plane + L * tk;
    /* Bug #3 fix: explicit med3D (detail_level=1) without wasted Detail3D fetches. */
    float d = expanse_sample_density(srt.ve,
                                     srt.cloud_cov_tx,
                                     srt.cloud_base_tx,
                                     srt.cloud_struct_tx,
                                     srt.cloud_struct_tx,
                                     srt.cloud_warp_tx,
                                     p,
                                     wind_off_xy,
                                     wind_dir_v,
                                     r_inner,
                                     inv_thickness,
                                     1.0f,
                                     1.0f,
                                     1);
    if (d > 1e-4f) {
      od += d * extinction_scale * ds;
      min_hit = min(min_hit, max(tk, 0.0f));
    }
  }

  float T = exp(-od * 0.72f);
  float final_T = mix(1.0f, T, strength * edge_fade);
  /* Bug #13 fix: clamp hit_dist to fp16-safe range [0..32000]. */
  imageStoreFast(srt.out_shadow_img, tc, float4(clamp(final_T, 0.0f, 1.0f), min(min_hit, 32000.0f), 0.0f, 0.0f));
}

[[compute, local_size(8, 8)]]
void cloud_shadow_blur_comp([[resource_table]] const CloudShadowBlurResources &srt,
                            [[global_invocation_id]] const uint3 global_id)
{
  const int2 tc = int2(global_id.xy);
  if (tc.x >= VISUAL_ENV_CLOUD_SHADOW_RES || tc.y >= VISUAL_ENV_CLOUD_SHADOW_RES) {
    return;
  }
  const float kW[5] = {0.06136f, 0.24477f, 0.38774f, 0.24477f, 0.06136f};
  const float inv_res = 1.0f / float(VISUAL_ENV_CLOUD_SHADOW_RES);
  float t_acc = 0.0f;
  float d_min = 32000.0f;
  /* Bug #13 fix: clamp-to-edge sampling with +0.5 texel center + min() depth merge. */
  for (int k = -2; k <= 2; k++) {
    float2 uv = (float2(tc + srt.blur_axis * k) + 0.5f) * inv_res;
    float2 s = textureLod(srt.in_shadow_tx, clamp(uv, float2(0.0f), float2(1.0f)), 0.0f).rg;
    t_acc += s.r * kW[k + 2];
    d_min = min(d_min, s.g);
  }
  imageStoreFast(srt.out_shadow_img, tc, float4(clamp(t_acc, 0.0f, 1.0f), d_min, 0.0f, 0.0f));
}

[[compute, local_size(8, 8)]]
void cloud_refl_comp([[resource_table]] const CloudReflResources &srt,
                     [[global_invocation_id]] const uint3 global_id)
{
  const int2 tc = int2(global_id.xy);
  if (tc.x >= VISUAL_ENV_CLOUD_REFL_W || tc.y >= VISUAL_ENV_CLOUD_REFL_H) {
    return;
  }

  const float u = (float(tc.x) + 0.5f) / float(VISUAL_ENV_CLOUD_REFL_W);
  const float v = (float(tc.y) + 0.5f) / float(VISUAL_ENV_CLOUD_REFL_H);
  const float theta = (1.0f - v) * PBS_PI;
  const float phi = (0.5f - u) * (2.0f * PBS_PI);
  const float sin_t = sin(theta);
  const float3 ray_dir = float3(sin_t * cos(phi), sin_t * sin(phi), cos(theta));

  if (ray_dir.z < -0.05f) {
    imageStoreFast(srt.out_refl_img, tc, float4(0.0f, 0.0f, 0.0f, 1.0f));
    imageStoreFast(srt.out_refl_depth_img, tc, float4(1e7f, 0.0f, 0.0f, 0.0f));
    return;
  }

  float cloud_depth = 1e7f;
  float4 cloud = eval_all_clouds(srt.ve,
                                 srt.cloud_cov_tx,
                                 srt.cloud_base_tx,
                                 srt.cloud_struct_tx,
                                 srt.cloud_detail_tx,
                                 srt.cloud_warp_tx,
                                 float3(0.0f, 0.0f, 2.0f),
                                 ray_dir,
                                 1e7f,
                                 0.5f,
                                 24,
                                 true,
                                 cloud_depth);
  imageStoreFast(srt.out_refl_img, tc, cloud);
  imageStoreFast(srt.out_refl_depth_img, tc, float4(cloud_depth, 0.0f, 0.0f, 0.0f));
}

/* -------------------------------------------------------------------- */
/* Expanse Custom Cloud Layers (Volume / Creative / Proc Plane / Tex)   */
/* -------------------------------------------------------------------- */

float2 cl_sample_height_lut(const CloudLayerData &cl, float h)
{
  float f = clamp(h, 0.0f, 1.0f) * 15.0f;
  int i0 = clamp(int(floor(f)), 0, 15);
  int i1 = min(i0 + 1, 15);
  float t = f - float(i0);
  float4 p0 = cl.height_lut[i0 >> 1];
  float4 p1 = cl.height_lut[i1 >> 1];
  float2 v0 = ((i0 & 1) == 0) ? p0.xy : p0.zw;
  float2 v1 = ((i1 & 1) == 0) ? p1.xy : p1.zw;
  return mix(v0, v1, t);
}

float cl_horizontal_atten(const CloudLayerData &cl, float2 rel_xy)
{
  float dist = length(rel_xy);
  float att = exp(-max(dist - max(cl.geom1.y, 0.0f), 0.0f) / max(cl.geom1.x, 100.0f));
  if (cl.geom1.w > cl.geom1.z + 1e-3f) {
    att *= smoothstep(cl.geom1.z, cl.geom1.w, dist);
  }
  if ((cl.layer_cfg.y & VE_CL_FLAG_INFINITE_EXTENT) == 0) {
    float ex = max(cl.geom0.z * 0.5f, 100.0f);
    float ey = max(cl.geom0.w * 0.5f, 100.0f);
    float fx = 1.0f - smoothstep(ex * 0.8f, ex, abs(rel_xy.x));
    float fy = 1.0f - smoothstep(ey * 0.8f, ey, abs(rel_xy.y));
    att *= fx * fy;
  }
  return att;
}

float cl_sample_density_3d(const CloudLayerData &cl,
                           sampler2D slot_cov_2d,
                           sampler3D slot_base_3d,
                           sampler3D slot_struct_3d,
                           sampler3D slot_detail_3d,
                           sampler3D slot_bw_3d,
                           sampler3D slot_dw_3d,
                           float3 p_world,
                           float horz_atten,
                           float detail_fade,
                           int detail_level)
{
  bool curved = (cl.layer_cfg.y & VE_CL_FLAG_CURVED) != 0;
  float bottom_alt = max(cl.geom0.x, 10.0f);
  float thickness = max(cl.geom0.y, 20.0f);
  float inv_thickness = 1.0f / thickness;

  float h = curved ?
                (length(p_world + float3(0.0f, 0.0f, EXPANSE_R_PLANET)) -
                 (EXPANSE_R_PLANET + bottom_alt)) *
                    inv_thickness :
                (p_world.z - bottom_alt) * inv_thickness;
  if (h <= 0.0f || h >= 1.0f) {
    return 0.0f;
  }

  float2 lut = cl_sample_height_lut(cl, h);
  float density_grad = lut.x;
  float cov_grad = lut.y;
  if (density_grad <= 1e-4f || cov_grad <= 1e-4f) {
    return 0.0f;
  }

  float shape_scale = max(cl.scales.x, 1e-5f);
  float detail_scale = max(cl.scales.y, 1e-5f);
  bool stoch_cov = (cl.layer_cfg.y & VE_CL_FLAG_STOCHASTIC_COV) != 0;
  bool stoch_base = (cl.layer_cfg.y & VE_CL_FLAG_STOCHASTIC_BASE) != 0;
  float stoch_scale = max(cl.antitile0.x, 1.0f);
  float mw_strength = clamp(cl.antitile0.y, 0.0f, 1.0f);
  float mw_scale = clamp(cl.antitile0.z, 0.05f, 2.0f);
  float rot_jitter = clamp(cl.antitile0.w, 0.0f, 1.0f);

  float2 skew_xy = float2(cl.shape1.w, cl.ext_col.w) * (h * thickness * 0.5f);
  float2 p_cov_xy = p_world.xy + cl.slot_drift[0].xy - skew_xy;
  float cov_scale = shape_scale * 0.22f * max(cl.slot_tiles0.x, 1.0f);
  float2 cov_uv0 = p_cov_xy * cov_scale;
  float2 cov_uv1 = float2(p_cov_xy.x * 0.809f - p_cov_xy.y * 0.588f,
                          p_cov_xy.x * 0.588f + p_cov_xy.y * 0.809f) *
                       (cov_scale * mw_scale) +
                   float2(0.37f, 0.71f);
  float cov_s0 = expanse_sample_2d_antitile(
      slot_cov_2d, cov_uv0, stoch_cov, stoch_scale, rot_jitter);
  float cov_s1 = textureLod(slot_cov_2d, cov_uv1, 0.0f).r;
  float cov_sample = cov_s0 * 0.68f + cov_s1 * 0.32f;

  float cov_i = clamp(cl.shape0.x, 0.0f, 1.0f);
  float cov = clamp((cov_i * cov_i) * (cov_sample * cov_grad) * 6.5f + cov_i * cov_grad * 0.32f,
                    0.0f,
                    1.0f);
  if (cov <= 1e-4f) {
    return 0.0f;
  }

  float base_tile = max(cl.slot_tiles0.y, 1.0f);
  float2 p_base_xy = p_world.xy + cl.slot_drift[1].xy - skew_xy;
  float3 base_uvw = float3(p_base_xy * (shape_scale * base_tile),
                           (h * thickness + cl.slot_drift[1].z) * (shape_scale * base_tile));
  base_uvw.xy += float2(cov_s1 - 0.5f, (cov_s0 - cov_s1) * 0.5f) * mw_strength;
  if (cl.shape1.y > 1e-4f) {
    float3 bw_uvw = (base_uvw + cl.slot_drift[4].xyz * shape_scale) *
                    (0.85f * max(cl.slot_tiles1.x, 1.0f));
    float3 warp = textureLod(slot_bw_3d, bw_uvw, 0.0f).xyz * 2.0f - 1.0f;
    base_uvw += warp * (cl.shape1.y * 0.28f);
  }
  float base_val = expanse_sample_3d_antitile(
      slot_base_3d, base_uvw, stoch_base, stoch_scale, rot_jitter);
  float low_lod = clamp(expanse_remap(base_val, 1.0f - cov, 1.0f, 0.0f, 1.0f), 0.0f, 1.0f) *
                  density_grad * horz_atten;
  if (low_lod <= cl.scales.w || detail_level == 0 || detail_fade <= 0.01f) {
    return low_lod;
  }

  float3 struct_uvw = base_uvw * (2.35f * max(cl.slot_tiles0.z, 1.0f)) +
                      cl.slot_drift[2].xyz * (shape_scale * 0.35f);
  float struct_val = textureLod(slot_struct_3d, struct_uvw, 0.0f).r;
  float med_lod = low_lod;
  float str_i = cl.shape0.y * detail_fade;
  float str_m = cl.shape0.z * detail_fade;
  if (str_i > 1e-4f) {
    med_lod = clamp(
        expanse_remap(med_lod, str_i * (1.0f - struct_val) * density_grad * horz_atten, 1.0f, 0.0f, 1.0f),
        0.0f,
        1.0f);
  }
  if (str_m > 1e-4f && med_lod > 1e-4f) {
    med_lod *= pow(max(struct_val, 1e-4f), 2.5f * str_m);
  }
  if (med_lod <= cl.scales.w || detail_level == 1) {
    return med_lod;
  }

  float det_tile = max(cl.slot_tiles0.w, 1.0f);
  float3 det_uvw = float3((p_world.xy + cl.slot_drift[3].xy - skew_xy) * (detail_scale * det_tile),
                          (h * thickness + cl.slot_drift[3].z) * (detail_scale * det_tile));
  if (cl.shape1.z > 1e-4f) {
    float3 dw_uvw = (det_uvw + cl.slot_drift[5].xyz * detail_scale) *
                    (0.5f * max(cl.slot_tiles1.y, 1.0f));
    float3 dw = textureLod(slot_dw_3d, dw_uvw, 0.0f).xyz * 2.0f - 1.0f;
    det_uvw += dw * (cl.shape1.z * 0.25f);
  }
  float det_val = textureLod(slot_detail_3d, det_uvw, 0.0f).r;
  float hi_lod = med_lod;
  float det_i = cl.shape0.w * detail_fade;
  float det_m = cl.shape1.x * detail_fade;
  if (det_i > 1e-4f) {
    hi_lod = clamp(
        expanse_remap(hi_lod, det_i * det_val * density_grad * horz_atten, 1.0f, 0.0f, 1.0f),
        0.0f,
        1.0f);
  }
  if (det_m > 1e-4f && hi_lod > 1e-4f) {
    hi_lod *= pow(max(1.0f - det_val, 1e-4f), 2.0f * det_m);
  }
  return hi_lod;
}

float cl_sample_density_2d(const CloudLayerData &cl,
                           sampler2D slot_cov_2d,
                           sampler2D slot_base_2d,
                           sampler2D slot_struct_2d,
                           sampler2D slot_detail_2d,
                           sampler2D slot_bw_2d,
                           sampler2D slot_dw_2d,
                           float2 p_xy,
                           float horz_atten,
                           float detail_fade)
{
  float shape_scale = max(cl.scales.x, 1e-5f);
  float detail_scale = max(cl.scales.y, 1e-5f);
  bool stoch_cov = (cl.layer_cfg.y & VE_CL_FLAG_STOCHASTIC_COV) != 0;
  bool stoch_base = (cl.layer_cfg.y & VE_CL_FLAG_STOCHASTIC_BASE) != 0;
  float stoch_scale = max(cl.antitile0.x, 1.0f);
  float mw_strength = clamp(cl.antitile0.y, 0.0f, 1.0f);
  float mw_scale = clamp(cl.antitile0.z, 0.05f, 2.0f);
  float rot_jitter = clamp(cl.antitile0.w, 0.0f, 1.0f);

  if (cl.layer_cfg.x == 2) {
    /* Texture Cloud Plane: direct 2D density image with anti-tiling. */
    float2 uv = (p_xy + cl.slot_drift[1].xy) * (shape_scale * max(cl.scales.z, 1.0f));
    float val = expanse_sample_2d_antitile(
        slot_base_2d, uv, stoch_base || stoch_cov, stoch_scale, rot_jitter);
    return clamp(val, 0.0f, 1.0f) * horz_atten;
  }

  float2 p_cov = p_xy + cl.slot_drift[0].xy;
  float cov_scale = shape_scale * 0.28f * max(cl.slot_tiles0.x, 1.0f);
  float2 cov_uv0 = p_cov * cov_scale;
  float2 cov_uv1 = float2(p_cov.x * 0.809f - p_cov.y * 0.588f,
                          p_cov.x * 0.588f + p_cov.y * 0.809f) *
                       (cov_scale * mw_scale) +
                   float2(0.37f, 0.71f);
  float cov_s0 = expanse_sample_2d_antitile(
      slot_cov_2d, cov_uv0, stoch_cov, stoch_scale, rot_jitter);
  float cov_s1 = textureLod(slot_cov_2d, cov_uv1, 0.0f).r;
  float cov_sample = cov_s0 * 0.68f + cov_s1 * 0.32f;

  float cov_i = clamp(cl.shape0.x, 0.0f, 1.0f);
  float cov = clamp(cov_i * cov_i * cov_sample * 5.2f + cov_i * 0.25f, 0.0f, 1.0f);
  if (cov <= 1e-4f) {
    return 0.0f;
  }

  float base_tile = max(cl.slot_tiles0.y, 1.0f);
  float2 base_uv = (p_xy + cl.slot_drift[1].xy) * (shape_scale * base_tile);
  base_uv += float2(cov_s1 - 0.5f, (cov_s0 - cov_s1) * 0.5f) * mw_strength;
  if (cl.shape1.y > 1e-4f) {
    float2 bw_uv = (base_uv + cl.slot_drift[4].xy * shape_scale) *
                   (0.85f * max(cl.slot_tiles1.x, 1.0f));
    float2 w2 = textureLod(slot_bw_2d, bw_uv, 0.0f).xy * 2.0f - 1.0f;
    base_uv += w2 * (cl.shape1.y * 0.28f);
  }
  float base_val = expanse_sample_2d_antitile(
      slot_base_2d, base_uv, stoch_base, stoch_scale, rot_jitter);
  float d = clamp(expanse_remap(base_val, 1.0f - cov, 1.0f, 0.0f, 1.0f), 0.0f, 1.0f) * horz_atten;
  if (d <= 1e-4f || detail_fade <= 0.01f) {
    return d;
  }
  float str_i = cl.shape0.y * detail_fade;
  float str_m = cl.shape0.z * detail_fade;
  if (str_i > 1e-4f || str_m > 1e-4f) {
    float sv = textureLod(
                   slot_struct_2d,
                   base_uv * (2.2f * max(cl.slot_tiles0.z, 1.0f)) + cl.slot_drift[2].xy * shape_scale,
                   0.0f)
                   .r;
    if (str_i > 1e-4f) {
      d = clamp(expanse_remap(d, str_i * (1.0f - sv) * horz_atten, 1.0f, 0.0f, 1.0f), 0.0f, 1.0f);
    }
    if (str_m > 1e-4f && d > 1e-4f) {
      d *= pow(max(sv, 1e-4f), 2.5f * str_m);
    }
  }
  float det_i = cl.shape0.w * detail_fade;
  float det_m = cl.shape1.x * detail_fade;
  if (d > 1e-4f && (det_i > 1e-4f || det_m > 1e-4f)) {
    float2 duv = (p_xy + cl.slot_drift[3].xy) * (detail_scale * max(cl.slot_tiles0.w, 1.0f));
    if (cl.shape1.z > 1e-4f) {
      float2 dw = textureLod(slot_dw_2d, duv * 0.5f, 0.0f).xy * 2.0f - 1.0f;
      duv += dw * (cl.shape1.z * 0.25f);
    }
    float dv = textureLod(slot_detail_2d, duv, 0.0f).r;
    if (det_i > 1e-4f) {
      d = clamp(expanse_remap(d, det_i * dv * horz_atten, 1.0f, 0.0f, 1.0f), 0.0f, 1.0f);
    }
    if (det_m > 1e-4f && d > 1e-4f) {
      d *= pow(max(1.0f - dv, 1e-4f), 2.0f * det_m);
    }
  }
  return d;
}

float4 cl_eval_custom_layer(const VisualEnvData &ve,
                            const CloudLayerData &cl,
                            sampler2D slot_cov_2d,
                            sampler2D slot_base_2d,
                            sampler2D slot_struct_2d,
                            sampler2D slot_detail_2d,
                            sampler2D slot_bw_2d,
                            sampler2D slot_dw_2d,
                            sampler3D slot_base_3d,
                            sampler3D slot_struct_3d,
                            sampler3D slot_detail_3d,
                            sampler3D slot_bw_3d,
                            sampler3D slot_dw_3d,
                            float3 ray_origin,
                            float3 ray_dir,
                            float max_scene_dist,
                            float jitter,
                            bool fast_mode,
                            float &r_hit_depth)
{
  r_hit_depth = 1e7f;
  if ((cl.layer_cfg.y & VE_CL_FLAG_ENABLED) == 0 || cl.lit0.x <= 1e-4f) {
    return float4(0.0f, 0.0f, 0.0f, 1.0f);
  }

  float3 sun_dir, base_sun_col, base_amb_col;
  compute_cloud_lighting(ve, float3(1.0f), float3(1.0f), sun_dir, base_sun_col, base_amb_col);
  float3 albedo = max(cl.scat_col.rgb, float3(0.0f)) / max(cl.ext_col.rgb, float3(0.01f));
  float3 sun_col = base_sun_col * albedo;
  float3 amb_col = base_amb_col * albedo * clamp(cl.scat_col.w, 0.0f, 2.0f);

  float cos_theta = dot(ray_dir, sun_dir);
  float g_main = clamp(cl.lit0.y, -0.5f, 0.92f);
  float g_silver = clamp(1.0f - cl.lit0.w * 0.45f, 0.55f, 0.96f);
  float phase_0 = max(hg_phase(cos_theta, g_main), max(cl.lit0.z, 0.0f) * hg_phase(cos_theta, g_silver));
  float phase_1 = hg_phase(cos_theta, g_main * 0.50f);
  float phase_2 = hg_phase(cos_theta, g_main * 0.25f);
  float phase_3 = PBS_ISOTROPIC_PHASE;
  float sun_horizon = smoothstep(-0.06f, 0.12f, sun_dir.z);
  bool has_sun = (ve.screen_time.y > 0.5f) && (sun_horizon > 1e-3f);
  bool curved = (cl.layer_cfg.y & VE_CL_FLAG_CURVED) != 0;
  float alt = max(cl.geom0.x, 10.0f);
  float df_min = max(cl.antitile1.x, 0.0f);
  float df_max = max(cl.antitile1.y, df_min + 1.0f);

  /* 2D Cloud Plane path (Procedural Plane = 1, Texture Plane = 2). */
  if (cl.layer_cfg.x == 1 || cl.layer_cfg.x == 2) {
    float t_hit = -1.0f;
    if (curved) {
      float3 ro_p = ray_origin + float3(0.0f, 0.0f, EXPANSE_R_PLANET);
      float r_c = EXPANSE_R_PLANET + alt;
      float b = dot(ro_p, ray_dir);
      float c = dot(ro_p, ro_p) - r_c * r_c;
      float disc = b * b - c;
      if (disc <= 0.0f) {
        return float4(0.0f, 0.0f, 0.0f, 1.0f);
      }
      float sq = sqrt(disc);
      float t0 = -b - sq;
      float t1 = -b + sq;
      t_hit = (t0 > 0.0f) ? t0 : t1;
    }
    else {
      if (abs(ray_dir.z) < 1e-4f) {
        return float4(0.0f, 0.0f, 0.0f, 1.0f);
      }
      t_hit = (alt - ray_origin.z) / ray_dir.z;
    }
    if (t_hit <= 0.0f || t_hit > min(180000.0f, max_scene_dist)) {
      return float4(0.0f, 0.0f, 0.0f, 1.0f);
    }
    float3 hit_p = ray_origin + ray_dir * t_hit;
    float2 rel_xy = hit_p.xy - ray_origin.xy;
    float horz_atten = cl_horizontal_atten(cl, rel_xy);
    if (horz_atten <= 1e-4f) {
      return float4(0.0f, 0.0f, 0.0f, 1.0f);
    }
    float detail_fade = 1.0f - smoothstep(df_min, df_max, length(rel_xy));
    float d = cl_sample_density_2d(cl,
                                   slot_cov_2d,
                                   slot_base_2d,
                                   slot_struct_2d,
                                   slot_detail_2d,
                                   slot_bw_2d,
                                   slot_dw_2d,
                                   hit_p.xy,
                                   horz_atten,
                                   detail_fade);
    if (d <= 1e-4f) {
      return float4(0.0f, 0.0f, 0.0f, 1.0f);
    }
    float od = d * cl.lit0.x * 1.4f;
    float T = exp(-od);
    float sun_od = 0.0f;
    if ((cl.layer_cfg.y & VE_CL_FLAG_SELF_SHADOWING) != 0 && has_sun) {
      float2 sh_step = sun_dir.xy * (max(cl.shadow0.x, 100.0f) * 0.15f);
      float d_sh = cl_sample_density_2d(cl,
                                        slot_cov_2d,
                                        slot_base_2d,
                                        slot_struct_2d,
                                        slot_detail_2d,
                                        slot_bw_2d,
                                        slot_dw_2d,
                                        hit_p.xy + sh_step,
                                        horz_atten,
                                        detail_fade);
      sun_od = d_sh * cl.lit0.x * 2.2f * clamp(cl.shadow0.y, 0.02f, 1.0f);
    }
    float3 lit = sun_col * (exp(-sun_od) * phase_0 * sun_horizon * 2.6f) + amb_col * cl.amb_range.w;
    float3 rad = max(lit * (1.0f - T), float3(0.0f));
    if (T < 0.06f) {
      T *= smoothstep(0.018f, 0.06f, T);
    }
    r_hit_depth = t_hit;
    if ((ve.config.x & VE_SHADER_FLAG_PBR_SKY) != 0) {
      const PbsAtmosphere atm = pbs_make_atmosphere(ve);
      float ap_dist = min(t_hit, 120000.0f);
      float3 ext_avg = atm.air_ext + float3(atm.aer_ext);
      float dy = ray_dir.z * ap_dist / max(atm.air_scale_h, 100.0f);
      float hf = (abs(dy) < 1e-4f) ? (1.0f - 0.5f * dy) : ((1.0f - exp(-dy)) / dy);
      float3 ap_T = exp(-ext_avg * (ap_dist * clamp(hf, 0.0f, 1.0f) * 0.55f));
      float3 sky_haze = pbs_eval_sky_dir(ve, ray_dir, false);
      rad = rad * ap_T + sky_haze * ((float3(1.0f) - ap_T) * (1.0f - T));
    }
    return float4(rad, clamp(T, 0.0f, 1.0f));
  }

  /* 3D Volumetric Cloud path (Procedural Volume = 0, Creative Volume = 3). */
  float thickness = max(cl.geom0.y, 20.0f);
  float seg_s0 = 0.0f, seg_e0 = 0.0f, seg_s1 = 0.0f, seg_e1 = 0.0f;
  int seg_count = 0;
  if (curved) {
    float3 ro_planet = ray_origin + float3(0.0f, 0.0f, EXPANSE_R_PLANET);
    seg_count = expanse_intersect_shell(ro_planet,
                                        ray_dir,
                                        EXPANSE_R_PLANET + alt,
                                        EXPANSE_R_PLANET + alt + thickness,
                                        seg_s0,
                                        seg_e0,
                                        seg_s1,
                                        seg_e1);
  }
  else {
    if (abs(ray_dir.z) < 1e-5f) {
      if (ray_origin.z >= alt && ray_origin.z <= alt + thickness) {
        seg_s0 = 0.0f;
        seg_e0 = max(cl.antitile1.z, 10000.0f);
        seg_count = 1;
      }
    }
    else {
      float t_a = (alt - ray_origin.z) / ray_dir.z;
      float t_b = (alt + thickness - ray_origin.z) / ray_dir.z;
      float t_min = max(min(t_a, t_b), 0.0f);
      float t_max = max(t_a, t_b);
      if (t_max > t_min + 1.0f) {
        seg_s0 = t_min;
        seg_e0 = min(t_max, t_min + 90000.0f);
        seg_count = 1;
      }
    }
  }
  if (seg_count == 0) {
    return float4(0.0f, 0.0f, 0.0f, 1.0f);
  }

  float extinction_scale = cl.lit0.x * 0.035f;
  float ms_rf = max(cl.shadow0.w, 0.0f);
  float ms_a = clamp(cl.shadow1.x, 0.0f, 0.95f);
  float ms_b = clamp(cl.shadow0.y, 0.02f, 1.0f);
  int max_steps = fast_mode ? 24 : clamp(cl.layer_cfg.z, 16, 160);
  bool do_self_sh = (cl.layer_cfg.y & VE_CL_FLAG_SELF_SHADOWING) != 0 && has_sun;
  bool do_amb_sh = (cl.layer_cfg.y & VE_CL_FLAG_AMBIENT_SHADOWING) != 0;
  float sh_dist_max = min(max(cl.shadow0.x, 50.0f), thickness * 2.0f);
  int shadow_taps = fast_mode ? 2 : 4;
  int detail_lod = fast_mode ? 1 : 2;
  int max_consec_zero = max(int(cl.slot_tiles1.z), 2);
  float t_zero = max(cl.shadow1.z, 0.005f);
  float sh_fracs[4] = {0.06f, 0.18f, 0.42f, 0.85f};
  float sh_weights[4] = {0.08f, 0.16f, 0.28f, 0.48f};
  float3 ground_bounce = ve.pbs_ground_color.rgb;

  float3 scattered = float3(0.0f);
  float transmittance = 1.0f;
  float t_weighted = 0.0f;
  float w_sum = 0.0f;

  for (int seg = 0; seg < seg_count && transmittance > t_zero; seg++) {
    float t0 = (seg == 0) ? seg_s0 : seg_s1;
    float t1 = (seg == 0) ? seg_e0 : seg_e1;
    t1 = min(t1, min(t0 + (fast_mode ? 45000.0f : 90000.0f), max_scene_dist));
    float seg_len = t1 - t0;
    if (seg_len <= 1.0f) {
      continue;
    }
    int steps = (seg_count == 1) ? max_steps : max(12, max_steps / 2);
    float fine_dt = seg_len / float(steps);
    float t = t0 + jitter * cl.shadow1.w * fine_dt;
    bool in_cloud = false;
    int empty_streak = 0;
    int iter_budget = steps + 16;

    for (int it = 0; it < iter_budget && t < t1 && transmittance > t_zero; it++) {
      float cur_dt = in_cloud ? fine_dt : min(fine_dt * 2.2f, t1 - t + 1e-3f);
      float3 pos = ray_origin + ray_dir * t;
      float2 rel_xy = pos.xy - ray_origin.xy;
      float horz_dist = length(rel_xy);
      float horz_atten = cl_horizontal_atten(cl, rel_xy);
      if (horz_atten <= 0.01f) {
        if ((cl.layer_cfg.y & VE_CL_FLAG_INFINITE_EXTENT) != 0 &&
            horz_dist > cl.geom1.y + cl.geom1.x * 4.0f)
        {
          break;
        }
        t += cur_dt;
        continue;
      }
      float detail_fade = 1.0f - smoothstep(df_min, df_max, horz_dist);

      if (!in_cloud) {
        float low_d = cl_sample_density_3d(cl,
                                           slot_cov_2d,
                                           slot_base_3d,
                                           slot_struct_3d,
                                           slot_detail_3d,
                                           slot_bw_3d,
                                           slot_dw_3d,
                                           pos,
                                           horz_atten,
                                           detail_fade,
                                           0);
        if (low_d > cl.scales.w) {
          t = max(t0, t - cur_dt * 0.5f);
          in_cloud = true;
          empty_streak = 0;
          continue;
        }
        t += cur_dt;
        continue;
      }

      float d = cl_sample_density_3d(cl,
                                     slot_cov_2d,
                                     slot_base_3d,
                                     slot_struct_3d,
                                     slot_detail_3d,
                                     slot_bw_3d,
                                     slot_dw_3d,
                                     pos,
                                     horz_atten,
                                     detail_fade,
                                     detail_lod);
      if (d <= cl.scales.w) {
        empty_streak++;
        if (empty_streak >= max_consec_zero) {
          in_cloud = false;
        }
        t += fine_dt;
        continue;
      }
      empty_streak = 0;

      float step_T = exp(-d * extinction_scale * fine_dt);
      float sun_od = 0.0f;
      if (do_self_sh) {
        for (int k = 0; k < shadow_taps; k++) {
          float3 sp = pos + sun_dir * (sh_fracs[k] * sh_dist_max);
          int sh_lod = (k < 2 && !fast_mode) ? 1 : 0;
          float sd = cl_sample_density_3d(cl,
                                          slot_cov_2d,
                                          slot_base_3d,
                                          slot_struct_3d,
                                          slot_detail_3d,
                                          slot_bw_3d,
                                          slot_dw_3d,
                                          sp,
                                          horz_atten,
                                          detail_fade,
                                          sh_lod);
          sun_od += sd * extinction_scale * (sh_weights[k] * sh_dist_max);
        }
      }

      float scatter_sun = exp(-sun_od) * phase_0;
      if (ms_rf > 1e-4f) {
        float ms = ms_a * exp(-sun_od * ms_b) * phase_1 +
                   (ms_a * ms_a) * exp(-sun_od * (ms_b * ms_b)) * phase_2 +
                   (ms_a * ms_a * ms_a) * exp(-sun_od * (ms_b * ms_b * ms_b)) * phase_3;
        scatter_sun += ms_rf * max(ms + cl.shadow0.z * 0.1f, 0.0f);
      }
      float powder = 1.0f - 0.65f * exp(-sun_od * 2.0f);
      float powder_blend = mix(1.0f, powder, clamp(0.5f - 0.5f * cos_theta, 0.0f, 1.0f));

      float h_norm = curved ?
                         clamp((length(pos + float3(0.0f, 0.0f, EXPANSE_R_PLANET)) -
                                (EXPANSE_R_PLANET + alt)) /
                                   thickness,
                               0.0f,
                               1.0f) :
                         clamp((pos.z - alt) / thickness, 0.0f, 1.0f);
      float amb_t = smoothstep(cl.amb_range.x, max(cl.amb_range.y, cl.amb_range.x + 1e-3f), h_norm);
      float amb_h = mix(cl.amb_range.z, cl.amb_range.w, amb_t);
      if (do_amb_sh) {
        amb_h *= exp(-d * 0.45f);
      }
      float3 ground_lit = ground_bounce * ((1.0f - h_norm) * 0.18f * sun_horizon);
      float3 S = sun_col * (scatter_sun * powder_blend * sun_horizon * 3.2f) + amb_col * amb_h +
                 ground_lit;

      float dT = transmittance * (1.0f - step_T);
      scattered += S * dT;
      t_weighted += t * dT;
      w_sum += dT;
      transmittance *= step_T;
      t += fine_dt;
    }
  }

  if (w_sum > 1e-5f) {
    r_hit_depth = t_weighted / w_sum;
  }
  if ((ve.config.x & VE_SHADER_FLAG_PBR_SKY) != 0 && w_sum > 1e-5f) {
    const PbsAtmosphere atm = pbs_make_atmosphere(ve);
    float ap_dist = min(r_hit_depth, 120000.0f);
    float3 ext_avg = atm.air_ext + float3(atm.aer_ext);
    float dy = ray_dir.z * ap_dist / max(atm.air_scale_h, 100.0f);
    float hf = (abs(dy) < 1e-4f) ? (1.0f - 0.5f * dy) : ((1.0f - exp(-dy)) / dy);
    float3 ap_T = exp(-ext_avg * (ap_dist * clamp(hf, 0.0f, 1.0f) * 0.55f));
    float3 sky_haze = pbs_eval_sky_dir(ve, ray_dir, false);
    scattered = scattered * ap_T + sky_haze * ((float3(1.0f) - ap_T) * (1.0f - transmittance));
  }
  if (transmittance < 0.06f) {
    transmittance *= smoothstep(0.018f, 0.06f, transmittance);
  }
  if (any(isnan(scattered)) || any(isinf(scattered)) || isnan(transmittance) ||
      isinf(transmittance))
  {
    r_hit_depth = 1e7f;
    return float4(0.0f, 0.0f, 0.0f, 1.0f);
  }
  return float4(max(scattered, float3(0.0f)), clamp(transmittance, 0.0f, 1.0f));
}

[[compute, local_size(8, 8)]]
void cloud_layer_trace_comp([[resource_table]] const CloudLayerTraceResources &srt,
                            [[resource_table]] const draw::View &views,
                            [[global_invocation_id]] const uint3 global_id)
{
  const int2 full_size = srt.ve.cloud_screen.xy;
  const int2 trace_size = srt.ve.cloud_screen.zw;
  const int2 tc = int2(global_id.x, global_id.y + uint(srt.band_offset_y));
  if (tc.x >= trace_size.x || tc.y >= trace_size.y) {
    return;
  }

  const ViewMatrices view = views.get(0);
  const float3 ray_origin = view.viewinv[3].xyz();
  const int frame_idx = srt.ve.config.z;
  const bool use_bayer = ((srt.ve.config.x & VE_SHADER_FLAG_VC_IS_IMAGE_RENDER) == 0) &&
                         ((srt.cl.layer_cfg.y & VE_CL_FLAG_REPROJECTION) != 0) &&
                         (trace_size.x < full_size.x);
  int2 sub_off = int2(0, 0);
  if (use_bayer) {
    int phase = (frame_idx + srt.cl.layer_cfg.w) & 3;
    sub_off = (phase == 0) ? int2(0, 0) :
              (phase == 1) ? int2(1, 1) :
              (phase == 2) ? int2(1, 0) :
                             int2(0, 1);
  }
  const float2 scale_to_full = float2(full_size) / max(float2(trace_size), float2(1.0f));
  const int2 full_px = min(int2(floor(float2(tc) * scale_to_full)) + sub_off,
                           max(full_size - int2(1), int2(0)));

  const bool interactive = (srt.ve.config.x & VE_SHADER_FLAG_VC_INTERACTIVE_DEPTH) != 0;
  const float raw_d = reverse_z::read(texelFetch(srt.depth_tx, full_px, 0).r);
  const bool is_sky = (raw_d >= 0.999999f);
  if (!is_sky && !interactive) {
    imageStoreFast(srt.out_raw_clouds_img, tc, float4(0.0f, 0.0f, 0.0f, 1.0f));
    imageStoreFast(srt.out_raw_depth_img, tc, float4(1e7f, 0.0f, 0.0f, 0.0f));
    return;
  }

  const float2 uv = (float2(full_px) + 0.5f) / max(float2(full_size), float2(1.0f));
  float scene_dist = 1e7f;
  if (!is_sky) {
    float3 vs_p = view.point_screen_to_view(float3(uv, raw_d));
    scene_dist = view.is_perspective() ? length(vs_p) : max(-vs_p.z, 0.0f);
  }
  const float3 view_far = view.point_screen_to_view(float3(uv, 1.0f));
  const float3 ray_dir = safe_normalize((view.viewinv * float4(view_far, 0.0f)).xyz());
  const float jitter = texelFetch(
                           srt.cloud_stbn_tx, int3(tc.x & 127, tc.y & 127, frame_idx & 63), 0)
                           .r;

  float hit_depth = 1e7f;
  float4 cloud = cl_eval_custom_layer(srt.ve,
                                      srt.cl,
                                      srt.slot_cov_2d,
                                      srt.slot_base_2d,
                                      srt.slot_struct_2d,
                                      srt.slot_detail_2d,
                                      srt.slot_bw_2d,
                                      srt.slot_dw_2d,
                                      srt.slot_base_3d,
                                      srt.slot_struct_3d,
                                      srt.slot_detail_3d,
                                      srt.slot_bw_3d,
                                      srt.slot_dw_3d,
                                      ray_origin,
                                      ray_dir,
                                      interactive ? scene_dist : 1e7f,
                                      jitter,
                                      false,
                                      hit_depth);
  imageStoreFast(srt.out_raw_clouds_img, tc, cloud);
  imageStoreFast(srt.out_raw_depth_img, tc, float4(hit_depth, 0.0f, 0.0f, 0.0f));
}

[[compute, local_size(8, 8)]]
void cloud_layer_resolve_comp([[resource_table]] const CloudLayerResolveResources &srt,
                              [[resource_table]] const draw::View &views,
                              [[global_invocation_id]] const uint3 global_id)
{
  const int2 full_size = srt.ve.cloud_screen.xy;
  const int2 trace_size = srt.ve.cloud_screen.zw;
  const int2 texel = int2(global_id.xy);
  const int slice = srt.cl.layer_cfg.w;
  if (texel.x >= full_size.x || texel.y >= full_size.y) {
    return;
  }

  const int flags = srt.ve.config.x;
  const bool interactive = (flags & VE_SHADER_FLAG_VC_INTERACTIVE_DEPTH) != 0;
  const float raw_depth = reverse_z::read(texelFetch(srt.depth_tx, texel, 0).r);
  const bool is_sky = (raw_depth >= 0.999999f);
  if (!is_sky && !interactive) {
    imageStoreFast(srt.out_col_arr, int3(texel, slice), float4(0.0f, 0.0f, 0.0f, 1.0f));
    imageStoreFast(srt.out_dep_arr, int3(texel, slice), float4(1e7f, 0.0f, 0.0f, 0.0f));
    return;
  }

  const ViewMatrices view = views.get(0);
  const float2 uv = (float2(texel) + 0.5f) / max(float2(full_size), float2(1.0f));
  float full_scene_dist = 1e7f;
  if (!is_sky) {
    float3 vs_p = view.point_screen_to_view(float3(uv, raw_depth));
    full_scene_dist = view.is_perspective() ? length(vs_p) : max(-vs_p.z, 0.0f);
  }

  const float2 trace_f = uv * float2(trace_size) - 0.5f;
  const int2 base_tc = clamp(int2(round(trace_f)), int2(0), max(trace_size - int2(1), int2(0)));
  const int2 max_tc = max(trace_size - int2(1), int2(0));

  float4 cur;
  float cur_depth;
  if (trace_size.x == full_size.x && trace_size.y == full_size.y) {
    cur = texelFetch(srt.raw_clouds_tx, texel, 0);
    cur_depth = texelFetch(srt.raw_depth_tx, texel, 0).r;
  }
  else {
    float4 acc_c = float4(0.0f);
    float acc_d = 0.0f;
    float w_tot = 0.0f;
    float2 scale_to_full = float2(full_size) / max(float2(trace_size), float2(1.0f));
    for (int dy = -1; dy <= 1; dy++) {
      for (int dx = -1; dx <= 1; dx++) {
        int2 tc = clamp(base_tc + int2(dx, dy), int2(0), max_tc);
        float4 s = texelFetch(srt.raw_clouds_tx, tc, 0);
        float sd = texelFetch(srt.raw_depth_tx, tc, 0).r;
        int2 spx = clamp(int2((float2(tc) + 0.5f) * scale_to_full),
                         int2(0),
                         max(full_size - int2(1), int2(0)));
        float s_raw_d = reverse_z::read(texelFetch(srt.depth_tx, spx, 0).r);
        bool s_sky = (s_raw_d >= 0.999999f);
        float sw = (dx == 0 && dy == 0) ? 1.0f : ((dx == 0 || dy == 0) ? 0.5f : 0.25f);
        if (is_sky != s_sky) {
          sw *= 1e-4f;
        }
        else if (!is_sky) {
          float2 suv = (float2(spx) + 0.5f) / max(float2(full_size), float2(1.0f));
          float3 svs = view.point_screen_to_view(float3(suv, s_raw_d));
          float s_dist = view.is_perspective() ? length(svs) : max(-svs.z, 0.0f);
          sw *= exp(-abs(full_scene_dist - s_dist) / max(0.08f * full_scene_dist, 1.0f));
        }
        acc_c += s * sw;
        acc_d += sd * sw;
        w_tot += sw;
      }
    }
    cur = (w_tot > 1e-5f) ? (acc_c / w_tot) : textureLod(srt.raw_clouds_tx, uv, 0.0f);
    cur_depth = (w_tot > 1e-5f) ? (acc_d / w_tot) : texelFetch(srt.raw_depth_tx, base_tc, 0).r;
  }

  const bool has_hist = (flags & VE_SHADER_FLAG_HAS_HISTORY) != 0 &&
                        (flags & VE_SHADER_FLAG_RESET_CLOUD_HIST) == 0 &&
                        ((srt.cl.layer_cfg.y & VE_CL_FLAG_REPROJECTION) != 0);
  if (has_hist) {
    float4 c_min = cur, c_max = cur;
    for (int dy = -1; dy <= 1; dy++) {
      for (int dx = -1; dx <= 1; dx++) {
        float4 s = texelFetch(srt.raw_clouds_tx, clamp(base_tc + int2(dx, dy), int2(0), max_tc), 0);
        c_min = min(c_min, s);
        c_max = max(c_max, s);
      }
    }
    const float3 view_far = view.point_screen_to_view(float3(uv, 1.0f));
    const float3 ray_dir = safe_normalize((view.viewinv * float4(view_far, 0.0f)).xyz());
    float3 cloud_p = view.viewinv[3].xyz() + ray_dir * clamp(cur_depth, 20.0f, 50000.0f);
    const float4 prev_clip = srt.ve.history_persmat * float4(cloud_p, 1.0f);
    if (prev_clip.w > 1e-4f) {
      const float2 prev_uv = (prev_clip.xy / prev_clip.w) * 0.5f + 0.5f;
      if (all(greaterThanEqual(prev_uv, float2(0.0f))) && all(lessThan(prev_uv, float2(1.0f)))) {
        float4 hist = textureLod(srt.history_col_arr, float3(prev_uv, float(slice)), 0.0f);
        if (hist.a >= 0.0f) {
          float4 pad = max((c_max - c_min) * 0.08f, float4(1e-4f));
          float4 clamped = clamp(hist, max(c_min - pad, float4(0.0f)), c_max + pad);
          float blend = (trace_size.x < full_size.x) ? 0.84f : 0.72f;
          cur = mix(cur, clamped, blend);
          float prev_d = textureLod(srt.history_dep_arr, float3(prev_uv, float(slice)), 0.0f).r;
          if (prev_d < 5e6f && cur_depth < 5e6f) {
            cur_depth = mix(cur_depth, prev_d, blend);
          }
        }
      }
    }
  }

  cur.rgb = max(cur.rgb, float3(0.0f));
  cur.a = clamp(cur.a, 0.0f, 1.0f);
  imageStoreFast(srt.out_col_arr, int3(texel, slice), cur);
  imageStoreFast(srt.out_dep_arr, int3(texel, slice), float4(cur_depth, 0.0f, 0.0f, 0.0f));
}

[[compute, local_size(8, 8)]]
void cloud_composite_comp([[resource_table]] const CloudCompositeResources &srt,
                          [[global_invocation_id]] const uint3 global_id)
{
  const int2 full_size = srt.ve.cloud_screen.xy;
  const int2 texel = int2(global_id.xy);
  if (texel.x >= full_size.x || texel.y >= full_size.y) {
    return;
  }

  const int custom_count = clamp(int(srt.ve.vc_antitile1.z + 0.5f), 0, VE_MAX_CUSTOM_CLOUD_LAYERS);
  const bool base_active = (srt.ve.vc_antitile1.w > 0.5f);

  float4 cols[9];
  float deps[9];
  int n = 0;

  if (base_active) {
    float4 bc = texelFetch(srt.base_clouds_tx, texel, 0);
    float bd = texelFetch(srt.base_depth_tx, texel, 0).r;
    if (bc.a >= 0.0f && (bc.a < 0.9999f || max(max(bc.r, bc.g), bc.b) > 1e-6f)) {
      cols[n] = float4(max(bc.rgb, float3(0.0f)), clamp(bc.a, 0.0f, 1.0f));
      deps[n] = bd;
      n++;
    }
  }
  for (int i = 0; i < custom_count; i++) {
    float4 cc = texelFetch(srt.custom_col_arr, int3(texel, i), 0);
    float cd = texelFetch(srt.custom_dep_arr, int3(texel, i), 0).r;
    if (cc.a >= 0.0f && (cc.a < 0.9999f || max(max(cc.r, cc.g), cc.b) > 1e-6f)) {
      cols[n] = float4(max(cc.rgb, float3(0.0f)), clamp(cc.a, 0.0f, 1.0f));
      deps[n] = cd;
      n++;
    }
  }
  if (n == 0) {
    return;
  }

  /* Insertion sort front-to-back by depth (exact Expanse CloudCompositor ordering). */
  for (int i = 1; i < n; i++) {
    float4 kc = cols[i];
    float kd = deps[i];
    int j = i - 1;
    while (j >= 0 && deps[j] > kd) {
      cols[j + 1] = cols[j];
      deps[j + 1] = deps[j];
      j--;
    }
    cols[j + 1] = kc;
    deps[j + 1] = kd;
  }

  float3 acc_rgb = float3(0.0f);
  float acc_T = 1.0f;
  for (int i = 0; i < n; i++) {
    acc_rgb += cols[i].rgb * acc_T;
    acc_T *= cols[i].a;
  }

  const float4 bg_rgba = imageLoad(srt.color_img, texel);
  float3 out_col = bg_rgba.rgb * acc_T + acc_rgb;
  if (any(isnan(out_col)) || any(isinf(out_col))) {
    return;
  }
  imageStoreFast(srt.color_img, texel, float4(out_col, bg_rgba.a));
}

[[compute, local_size(8, 8)]]
void cloud_layer_shadow_comp([[resource_table]] const CloudLayerShadowResources &srt,
                             [[global_invocation_id]] const uint3 global_id)
{
  const int2 tc = int2(global_id.xy);
  if (tc.x >= VISUAL_ENV_CLOUD_SHADOW_RES || tc.y >= VISUAL_ENV_CLOUD_SHADOW_RES) {
    return;
  }
  const float3 L = safe_normalize(srt.ve.sun_dir_energy.xyz);
  const float strength = clamp(srt.cl.shadow1.y, 0.0f, 1.0f);
  if (L.z <= 0.03f || strength <= 1e-4f || srt.cl.lit0.x <= 1e-4f) {
    return;
  }
  const float2 uv = ((float2(tc) + 0.5f) / float(VISUAL_ENV_CLOUD_SHADOW_RES)) * 2.0f - 1.0f;
  const float edge_fade = 1.0f - smoothstep(0.85f, 1.0f, max(abs(uv.x), abs(uv.y)));
  if (edge_fade <= 1e-4f) {
    return;
  }

  const float half_ext = srt.ve.vc_reproj.w * 0.5f;
  const float3 p_plane = srt.ve.vc_shadow_origin.xyz +
                         srt.ve.vc_shadow_right.xyz * (uv.x * half_ext) +
                         srt.ve.vc_shadow_up.xyz * (uv.y * half_ext);
  const float alt = max(srt.cl.geom0.x, 10.0f);
  const float thickness = max(srt.cl.geom0.y, 20.0f);
  float od = 0.0f;
  float min_hit = 32000.0f;

  if (srt.cl.layer_cfg.x == 1 || srt.cl.layer_cfg.x == 2) {
    float t_hit = (alt - p_plane.z) / L.z;
    float3 hp = p_plane + L * t_hit;
    float d = cl_sample_density_2d(srt.cl,
                                   srt.slot_cov_2d,
                                   srt.slot_base_2d,
                                   srt.slot_struct_2d,
                                   srt.slot_struct_2d,
                                   srt.slot_bw_2d,
                                   srt.slot_bw_2d,
                                   hp.xy,
                                   1.0f,
                                   1.0f);
    if (d > 1e-4f) {
      od = d * srt.cl.lit0.x * 1.4f;
      min_hit = min(min_hit, max(t_hit, 0.0f));
    }
  }
  else {
    float t_bot = (alt - p_plane.z) / L.z;
    float t_top = (alt + thickness - p_plane.z) / L.z;
    float span = min(max(t_top - t_bot, 1.0f), thickness * 8.0f);
    float ds = span / 8.0f;
    float ext_scale = srt.cl.lit0.x * 0.035f;
    for (int k = 0; k < 8; k++) {
      float tk = t_bot + (float(k) + 0.5f) * ds;
      float3 p = p_plane + L * tk;
      float d = cl_sample_density_3d(srt.cl,
                                     srt.slot_cov_2d,
                                     srt.slot_base_3d,
                                     srt.slot_struct_3d,
                                     srt.slot_struct_3d,
                                     srt.slot_bw_3d,
                                     srt.slot_bw_3d,
                                     p,
                                     1.0f,
                                     1.0f,
                                     1);
      if (d > 1e-4f) {
        od += d * ext_scale * ds;
        min_hit = min(min_hit, max(tk, 0.0f));
      }
    }
  }
  float T_layer = mix(1.0f, exp(-od * 0.72f), strength * edge_fade);
  float4 cur = imageLoad(srt.shadow_img, tc);
  imageStoreFast(
      srt.shadow_img, tc, float4(clamp(cur.r * T_layer, 0.0f, 1.0f), min(cur.g, min_hit), 0.0f, 0.0f));
}

[[compute, local_size(8, 8)]]
void cloud_layer_refl_comp([[resource_table]] const CloudLayerReflResources &srt,
                           [[global_invocation_id]] const uint3 global_id)
{
  const int2 tc = int2(global_id.xy);
  if (tc.x >= VISUAL_ENV_CLOUD_REFL_W || tc.y >= VISUAL_ENV_CLOUD_REFL_H) {
    return;
  }
  const float u = (float(tc.x) + 0.5f) / float(VISUAL_ENV_CLOUD_REFL_W);
  const float v = (float(tc.y) + 0.5f) / float(VISUAL_ENV_CLOUD_REFL_H);
  const float theta = (1.0f - v) * PBS_PI;
  const float phi = (0.5f - u) * (2.0f * PBS_PI);
  const float sin_t = sin(theta);
  const float3 ray_dir = float3(sin_t * cos(phi), sin_t * sin(phi), cos(theta));
  if (ray_dir.z < -0.05f) {
    return;
  }

  float hit_d = 1e7f;
  float4 c_new = cl_eval_custom_layer(srt.ve,
                                      srt.cl,
                                      srt.slot_cov_2d,
                                      srt.slot_base_2d,
                                      srt.slot_struct_2d,
                                      srt.slot_detail_2d,
                                      srt.slot_bw_2d,
                                      srt.slot_dw_2d,
                                      srt.slot_base_3d,
                                      srt.slot_struct_3d,
                                      srt.slot_detail_3d,
                                      srt.slot_bw_3d,
                                      srt.slot_dw_3d,
                                      float3(0.0f, 0.0f, 2.0f),
                                      ray_dir,
                                      1e7f,
                                      0.5f,
                                      true,
                                      hit_d);
  if (c_new.a >= 0.9999f && max(max(c_new.r, c_new.g), c_new.b) <= 1e-6f) {
    return;
  }
  float4 c_old = imageLoad(srt.refl_img, tc);
  float old_d = imageLoad(srt.refl_depth_img, tc).r;
  float4 merged;
  if (hit_d < old_d) {
    /* New layer is in front of existing layers. */
    merged = float4(c_new.rgb + c_old.rgb * c_new.a, c_new.a * c_old.a);
  }
  else {
    /* New layer is behind existing layers. */
    merged = float4(c_old.rgb + c_new.rgb * c_old.a, c_old.a * c_new.a);
  }
  imageStoreFast(srt.refl_img, tc, merged);
  imageStoreFast(srt.refl_depth_img, tc, float4(min(old_d, hit_d), 0.0f, 0.0f, 0.0f));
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
  const bool affect_sky = (flags & VE_SHADER_FLAG_FOG_AFFECT_SKY) != 0;
  const float raw_depth = reverse_z::read(texelFetch(srt.depth_tx, texel, 0).r);
  const bool is_sky = (raw_depth >= 0.999999f);
  if (!fog_active || (is_sky && !affect_sky)) {
    return;
  }

  const float fog_opacity = clamp(srt.ve.fog_sky_ambient_opacity.w, 0.0f, 1.0f);
  if (fog_opacity <= 1e-4f) {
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

  const float f_start = srt.ve.fog_dist.x;
  const float f_end = max(srt.ve.fog_dist.y, f_start + 0.001f);
  const float base_h = srt.ve.fog_height.x;
  const float max_h = max(srt.ve.fog_height.y, base_h + 0.5f);

  float fog_fac = 0.0f;
  const float t = is_sky ? 1.0f : clamp((dist - f_start) / (f_end - f_start), 0.0f, 1.0f);
  if ((flags & VE_SHADER_FLAG_FOG_MIST) != 0) {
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
    /* Pure Linear ramp: 0 at Start, fog_opacity at End (never hijacked by density or 200m clamp). */
    fog_fac = t;
  }

  if (is_sky) {
    /* Smooth horizon elevation band when affecting sky so upper zenith & clouds stay natural. */
    fog_fac *= exp(-max(ray_dir.z, 0.0f) * 4.5f);
  }
  else {
    /* Smooth physical exponential height attenuation above base_h (no hard shelf cutoff). */
    float h_above = max(world_pos.z - base_h, 0.0f);
    float h_fac = exp(-2.0f * h_above / (max_h - base_h));
    fog_fac *= h_fac;
  }

  fog_fac = clamp(fog_fac * fog_opacity, 0.0f, 1.0f);

  const float3 sun_dir = safe_normalize(srt.ve.sun_dir_energy.xyz);
  const float sun_energy = min(max(srt.ve.sun_dir_energy.w, 0.0f), 25.0f);
  const float sun_dot = max(dot(ray_dir, sun_dir), 0.0f);
  const float inscatter_amt = srt.ve.sun_color_inscatter.w * pow(sun_dot, 6.0f) *
                              min(sun_energy * 0.25f, 2.0f);
  const float3 f_col = srt.ve.fog_color_density.rgb + srt.ve.sun_color_inscatter.rgb * inscatter_amt;
  const float3 color = mix(base_rgba.rgb, f_col, fog_fac);

  if (any(isnan(color)) || any(isinf(color))) {
    return;
  }
  imageStoreFast(srt.color_img, texel, float4(color, base_rgba.a));
}

/* -------------------------------------------------------------------- */
/* Native EEVEE World Volumetric Fog (Half-Res RT/VSM + Temporal + Bilateral) */
/* -------------------------------------------------------------------- */

float ve_vol_fog_jitter(int2 px, int frame_idx)
{
  /* Interleaved Gradient Noise (spatial blue-noise) + golden-ratio temporal sequence. */
  float ign = fract(52.9829189f * fract(0.06711056f * float(px.x) + 0.00583715f * float(px.y)));
  return fract(ign + float(frame_idx & 1023) * 0.61803398875f);
}

float ve_vol_fog_hg_phase(float cos_theta, float g)
{
  float g2 = g * g;
  float denom = 1.0f + g2 - 2.0f * g * cos_theta;
  return (1.0f / (4.0f * 3.14159265f)) * (1.0f - g2) /
         max(0.0001f, denom * sqrt(max(0.0001f, denom)));
}

float ve_vol_fog_dual_phase(float cos_theta, float anisotropy)
{
  /* Energy-conserving dual-lobe HG (forward Mie peak + soft wide lobe) with anti-clipping cap. */
  float g_fwd = clamp(anisotropy, -0.85f, 0.85f);
  float g_wide = -0.25f * abs(g_fwd);
  float p_fwd = ve_vol_fog_hg_phase(cos_theta, g_fwd);
  float p_wide = ve_vol_fog_hg_phase(cos_theta, g_wide);
  return min(mix(p_wide, p_fwd, 0.72f), 1.8f);
}

void ve_vol_fog_step_params(float t0, float seg_len, int k_steps, float u, float &r_t, float &r_dt)
{
  /* Camera-anchored logarithmic depth slices: dense near-camera resolution even when max_d is large. */
  const float near_s = max(2.0f, seg_len * 0.015f);
  const float log_k = log(1.0f + seg_len / near_s);
  const float exp_lu = exp(log_k * u);
  r_t = t0 + near_s * (exp_lu - 1.0f);
  r_dt = (near_s * log_k * exp_lu) / float(k_steps);
}

float3 ve_vol_fog_sky_ambient(const VisualEnvData &ve, float3 ray_dir)
{
  if ((ve.config.x & VE_SHADER_FLAG_PBR_SKY) != 0) {
    float3 sky_z = pbs_eval_sky_dir(ve, float3(0.0f, 0.0f, 1.0f), false);
    float3 horiz_dir = safe_normalize(float3(ray_dir.x, ray_dir.y, 0.14f));
    float3 sky_h = pbs_eval_sky_dir(ve, horiz_dir, false);
    /* Exposure-invariant hemisphere sky radiance (no low hard ceiling that breaks under negative EV). */
    return max((sky_z * 0.42f + sky_h * 0.58f) * 0.48f, float3(0.004f));
  }
  return max(ve.fog_sky_ambient_opacity.rgb, float3(0.02f));
}

float ve_vol_fog_linear_depth(const ViewMatrices &view, float raw_d)
{
  if (raw_d <= 0.0f) {
    return 1e6f;
  }
  const float d_std = reverse_z::read(raw_d);
  return max(-view.point_screen_to_view(float3(0.5f, 0.5f, d_std)).z, 1e-4f);
}

bool ve_vol_fog_find_primary_sun(const LightRenderData &lrd, uint &out_idx, LightData &out_ld)
{
  const uint start = lrd.light_cull_buf.local_lights_len;
  const uint end = min(lrd.light_cull_buf.items_count, start + 16u);
  float best_pow = -1.0f;
  bool found = false;
  for (uint i = start; i < end; i++) {
    LightData ld = lrd.light_buf[i];
    float p = max(ld.color.x, max(ld.color.y, ld.color.z)) * max(ld.point_power, 0.0f);
    if (!found || p > best_pow) {
      best_pow = p;
      out_idx = i;
      out_ld = ld;
      found = true;
    }
  }
  return found;
}

uint ve_vol_fog_active_light_mask(const LightRenderData &lrd,
                                  uint vis_local,
                                  float3 P0,
                                  float3 ray_dir,
                                  float seg_len)
{
  uint mask = 0u;
  for (uint li = 0u; li < vis_local; li++) {
    LightData ld = lrd.light_buf[li];
    if (eevee::light::power_get(ld, LIGHT_VOLUME) <= 1e-5f) {
      continue;
    }
    float vol_r = ld.local.local.influence_radius_max;
    if (ld.local.local.influence_radius_invsqr_volume > 1e-12f) {
      vol_r = min(vol_r, inversesqrt(ld.local.local.influence_radius_invsqr_volume));
    }
    vol_r += max(ld.local.local.shape_radius, 0.0f) + 0.05f;
    float3 rel = ld.position() - P0;
    float proj = clamp(dot(rel, ray_dir), 0.0f, seg_len);
    float3 diff = rel - ray_dir * proj;
    if (dot(diff, diff) <= (vol_r * vol_r)) {
      mask |= (1u << li);
    }
  }
  return mask;
}

[[compute, local_size(8, 8, 1)]]
void vol_fog_tag_comp([[resource_table]] const VolFogTagResources &srt,
                      [[resource_table]] shadow::usage::TagUsage &tag,
                      [[global_invocation_id]] const uint3 global_id)
{
  const int2 tiles_sz = int2(int(srt.ve.vol_fog_screen.z), int(srt.ve.vol_fog_screen.w));
  const int2 tile_co = int2(global_id.xy);
  if (tile_co.x >= tiles_sz.x || tile_co.y >= tiles_sz.y) {
    return;
  }

  const int2 full_sz = int2(srt.ve.config.w, int(srt.ve.screen_time.x));
  const int2 base_px = tile_co * VISUAL_ENV_VOL_FOG_TAG_TILE_SIZE;
  const int2 max_px = full_sz - int2(1);
  const int2 px = min(base_px + int2(VISUAL_ENV_VOL_FOG_TAG_TILE_SIZE / 2), max_px);
  const float2 uv = (float2(px) + 0.5f) / float2(max(full_sz, int2(1)));

  /* Separate farthest geometry depth from sky so silhouette tiles never drop VSM tagging. */
  float d_samples[5];
  d_samples[0] = texelFetch(srt.hiz.hiz_tx, px, 0).r;
  d_samples[1] = texelFetch(srt.hiz.hiz_tx, min(base_px, max_px), 0).r;
  d_samples[2] = texelFetch(
      srt.hiz.hiz_tx, min(base_px + int2(VISUAL_ENV_VOL_FOG_TAG_TILE_SIZE - 1, 0), max_px), 0).r;
  d_samples[3] = texelFetch(
      srt.hiz.hiz_tx, min(base_px + int2(0, VISUAL_ENV_VOL_FOG_TAG_TILE_SIZE - 1), max_px), 0).r;
  d_samples[4] = texelFetch(
      srt.hiz.hiz_tx,
      min(base_px + int2(VISUAL_ENV_VOL_FOG_TAG_TILE_SIZE - 1), max_px),
      0).r;

  bool any_sky = false;
  float d_max_geom = -1.0f;
  for (int i = 0; i < 5; i++) {
    if (d_samples[i] >= 1.0f) {
      any_sky = true;
    }
    else {
      d_max_geom = max(d_max_geom, d_samples[i]);
    }
  }

  const ViewMatrices view = tag.views.get(0);
  const float3 near_vs = view.point_screen_to_view(float3(uv, 0.0f));
  const float3 cam_pos = view.is_perspective() ? view.position() :
                                                 view.point_view_to_world(near_vs);
  const float3 view_far = view.point_screen_to_view(float3(uv, 0.5f));
  const float3 ray_dir = view.is_perspective() ?
                             safe_normalize((view.viewinv * float4(view_far, 0.0f)).xyz) :
                             -view.forward();

  const float t0 = max(srt.ve.fog_dist.x, 0.0f);
  const float max_d = max(srt.ve.fog_dist.z, t0 + 1.0f);
  const bool affect_sky = (srt.ve.config.x & VE_SHADER_FLAG_FOG_AFFECT_SKY) != 0;

  float t1 = 0.0f;
  if (affect_sky && any_sky) {
    t1 = max_d;
  }
  else if (d_max_geom >= 0.0f) {
    float3 hit_vs = view.point_screen_to_view(float3(uv, d_max_geom));
    float geom_dist = view.is_perspective() ? length(hit_vs) : max(near_vs.z - hit_vs.z, 0.0f);
    t1 = min(geom_dist, max_d);
  }
  if (t1 <= t0 + 0.05f) {
    return;
  }

  uint sun_idx = 0u;
  LightData sun_ld;
  const bool has_sun_sh = ve_vol_fog_find_primary_sun(tag.light_data, sun_idx, sun_ld) &&
                          (sun_ld.tilemap_index != LIGHT_NO_SHADOW) &&
                          (sun_ld.power_factor.w > 1e-5f);
  const uint vis_local = min(tag.light_data.light_cull_buf.visible_count, 16u);
  const uint l_mask = (vis_local > 0u) ?
                          ve_vol_fog_active_light_mask(
                              tag.light_data, vis_local, cam_pos + ray_dir * t0, ray_dir, t1 - t0) :
                          0u;
  if (!has_sun_sh && l_mask == 0u) {
    return;
  }

  const float tile_ang = 24.0f / float(max(full_sz.x, 1));
  const float seg_len = t1 - t0;
  const int kTagSteps = 24;
  for (int s = 0; s < kTagSteps; s++) {
    float u = (float(s) + 0.5f) / float(kTagSteps);
    float t, dt;
    ve_vol_fog_step_params(t0, seg_len, kTagSteps, u, t, dt);
    float3 P = cam_pos + ray_dir * t;
    float rad = clamp(max(t * tile_ang, 0.75f * dt), 0.15f, 32.0f);
    if (has_sun_sh) {
      tag.shadow_tag_usage_tilemap_directional(sun_idx, P, -ray_dir, rad, 1);
    }
    uint lm = l_mask;
    while (lm != 0u) {
      int li = findLSB(lm);
      lm &= lm - 1u;
      tag.tag_usage_tilemap_punctual(uint(li), P, rad, 1);
    }
  }
}

[[compute, local_size(8, 8, 1)]]
void vol_fog_trace_comp([[resource_table]] VolFogTraceResources &srt,
                        [[resource_table]] const draw::View &views,
                        [[global_invocation_id]] const uint3 global_id)
{
  const int2 full_sz = int2(srt.ve.config.w, int(srt.ve.screen_time.x));
  const int2 half_sz = max(int2(int(srt.ve.vol_fog_screen.x), int(srt.ve.vol_fog_screen.y)),
                           int2(1));
  const int2 h_pc = int2(global_id.x, global_id.y + uint(srt.band_offset_y));
  if (h_pc.x >= half_sz.x || h_pc.y >= half_sz.y) {
    return;
  }

  const int2 sample_pc = min(h_pc * 2, full_sz - int2(1));
  const float raw_d = texelFetch(srt.depth_tx, sample_pc, 0).r;
  const bool is_sky = (raw_d <= 0.0f);
  const ViewMatrices view = views.get(0);
  const float lin_z = is_sky ? -1.0f : ve_vol_fog_linear_depth(view, raw_d);
  imageStoreFast(srt.out_vol_fog_depth_img, h_pc, float4(lin_z, 0.0f, 0.0f, 0.0f));

  const float fog_density = max(srt.ve.fog_color_density.w, 0.0f);
  const float fog_opacity = clamp(srt.ve.fog_sky_ambient_opacity.w, 0.0f, 1.0f);
  const bool affect_sky = (srt.ve.config.x & VE_SHADER_FLAG_FOG_AFFECT_SKY) != 0;
  if (fog_density <= 1e-5f || fog_opacity <= 1e-4f || (is_sky && !affect_sky)) {
    imageStoreFast(srt.out_vol_fog_img, h_pc, float4(0.0f, 0.0f, 0.0f, 1.0f));
    return;
  }

  const float d_std = reverse_z::read(raw_d);
  const float2 uv = (float2(sample_pc) + 0.5f) / float2(max(full_sz, int2(1)));
  const float3 near_vs = view.point_screen_to_view(float3(uv, 0.0f));
  const float3 cam_pos = view.is_perspective() ? view.position() :
                                                 view.point_view_to_world(near_vs);
  const float3 view_far = view.point_screen_to_view(float3(uv, 0.5f));
  const float3 ray_dir = view.is_perspective() ?
                             safe_normalize((view.viewinv * float4(view_far, 0.0f)).xyz) :
                             -view.forward();

  float scene_dist = 1e6f;
  if (!is_sky) {
    float3 hit_vs = view.point_screen_to_view(float3(uv, d_std));
    scene_dist = view.is_perspective() ? length(hit_vs) : max(near_vs.z - hit_vs.z, 0.0f);
  }

  const float t0 = max(srt.ve.fog_dist.x, 0.0f);
  const float max_d = max(srt.ve.fog_dist.z, t0 + 1.0f);
  const float t1 = is_sky ? max_d : min(scene_dist, max_d);
  if (t1 <= t0 + 1e-3f) {
    imageStoreFast(srt.out_vol_fog_img, h_pc, float4(0.0f, 0.0f, 0.0f, 1.0f));
    return;
  }

  const float seg_len = t1 - t0;
  const float3 fog_albedo = srt.ve.fog_color_density.rgb;
  const float anisotropy = clamp(srt.ve.fog_dist.w, -0.9f, 0.9f);
  const float base_h = srt.ve.fog_height.x;
  const float height_span = max(srt.ve.fog_height.y - base_h, 0.5f);
  const float inv_h_span = 2.5f / height_span;
  const float3 sky_amb = ve_vol_fog_sky_ambient(srt.ve, ray_dir);

  const float3 sun_dir = safe_normalize(srt.ve.sun_dir_energy.xyz);
  const float sun_energy = min(max(srt.ve.sun_dir_energy.w, 0.0f), 500.0f);
  const float sun_inscatter = max(srt.ve.sun_color_inscatter.w, 0.0f);
  const bool has_sun = (srt.ve.screen_time.y > 0.5f) && (sun_energy > 1e-4f) &&
                       (sun_inscatter > 1e-4f);
  uint sun_idx = 0u;
  LightData sun_ld;
  const bool has_primary_sun = has_sun &&
                               ve_vol_fog_find_primary_sun(srt.light_data, sun_idx, sun_ld);
  const bool has_sun_sh = has_primary_sun && (sun_ld.tilemap_index != LIGHT_NO_SHADOW);
  const float sun_vol_fac = has_primary_sun ? max(sun_ld.power_factor.w, 0.0f) : 1.0f;
  const float sun_phase = ve_vol_fog_dual_phase(dot(ray_dir, sun_dir), anisotropy);
  const float3 sun_base = (has_sun && sun_vol_fac > 1e-5f) ?
                              (srt.ve.sun_color_inscatter.rgb *
                               (sun_energy * sun_vol_fac * 1.5f * sun_phase * sun_inscatter)) :
                              float3(0.0f);

  const uint vis_local = min(srt.light_data.light_cull_buf.visible_count, 16u);
  const uint active_light_mask = (vis_local > 0u) ?
                                     ve_vol_fog_active_light_mask(
                                         srt.light_data,
                                         vis_local,
                                         cam_pos + ray_dir * t0,
                                         ray_dir,
                                         seg_len) :
                                     0u;

  const int kSteps = 48;
  const float jitter = ve_vol_fog_jitter(h_pc, srt.ve.config.z);

  float3 inscatter = float3(0.0f);
  float transmittance = 1.0f;
  float cached_sun_vis = 1.0f;
  uint cached_vis_mask = 0xFFFFFFFFu;

  for (int s = 0; s < kSteps; s++) {
    float u = (float(s) + jitter) / float(kSteps);
    float t, dt;
    ve_vol_fog_step_params(t0, seg_len, kSteps, u, t, dt);
    float3 P = cam_pos + ray_dir * t;

    float h_above = max(P.z - base_h, 0.0f);
    float h_atten = exp(-h_above * inv_h_span);
    float sigma = fog_density * h_atten;
    if (sigma <= 1e-6f) {
      continue;
    }

    float3 step_light = sky_amb;
    if (has_sun && sun_vol_fac > 1e-5f) {
      if (has_sun_sh) {
        float delta = srt.shadow_data.shadow_sample(true, sun_ld, P);
        if (delta < 1e8f) {
          cached_sun_vis = (delta > 0.02f) ? 0.0f : 1.0f;
        }
      }
      float cloud_sh = expanse_sample_cloud_shadow(srt.ve, srt.cloud_shadow_tx, P);
      step_light += sun_base * ((has_sun_sh ? cached_sun_vis : 1.0f) * cloud_sh);
    }

    if (active_light_mask != 0u) {
      float3 loc_sum = float3(0.0f);
      uint lmask = active_light_mask;
      while (lmask != 0u) {
        int li = findLSB(lmask);
        uint bit = 1u << uint(li);
        lmask &= lmask - 1u;

        LightData ld = srt.light_data.light_buf[li];
        LightVector lv = LightVector::get_shape_closest(ld, false, P);
        float atten = light_attenuation_volume(ld, false, lv);
        if (atten < 1e-4f) {
          continue;
        }
        float l_vis = 1.0f;
        if (ld.tilemap_index != LIGHT_NO_SHADOW) {
          float delta = srt.shadow_data.shadow_sample(false, ld, P);
          if (delta < 1e8f) {
            bool lit = !(delta > 0.02f);
            cached_vis_mask = lit ? (cached_vis_mask | bit) : (cached_vis_mask & ~bit);
          }
          l_vis = ((cached_vis_mask & bit) != 0u) ? 1.0f : 0.0f;
        }
        float r_sq = square(ld.local.local.shape_radius);
        float d_sq = square(lv.dist);
        float geom_pow = 2.0f / max(1e-4f, d_sq + r_sq + lv.dist * sqrt(d_sq + r_sq));
        if (ld.type == LIGHT_RECT || ld.type == LIGHT_ELLIPSE) {
          geom_pow *= saturate(dot(ld.z_axis(), lv.L));
        }
        float p_val = ld.point_power * ld.power_factor.w;
        float ph = ve_vol_fog_dual_phase(dot(ray_dir, lv.L), anisotropy);
        loc_sum += ld.color * (p_val * geom_pow * atten * l_vis * ph);
      }
      step_light += loc_sum;
    }

    float step_trans = exp(-sigma * dt);
    inscatter += transmittance * (fog_albedo * step_light) * (1.0f - step_trans);
    transmittance *= step_trans;
    if (transmittance < 0.005f) {
      transmittance = 0.0f;
      break;
    }
  }

  inscatter *= fog_opacity;
  transmittance = mix(1.0f, transmittance, fog_opacity);

  float4 out_val = float4(max(inscatter, float3(0.0f)), saturate(transmittance));
  if (any(isnan(out_val)) || any(isinf(out_val))) {
    out_val = float4(0.0f, 0.0f, 0.0f, 1.0f);
  }
  imageStoreFast(srt.out_vol_fog_img, h_pc, out_val);
}

[[compute, local_size(8, 8, 1)]]
void vol_fog_trace_rt_comp([[resource_table]] const VolFogTraceRTResources &srt,
                           [[resource_table]] const rt_common::RTSceneBuffers &rt_bufs,
                           [[resource_table]] const LightRenderData &light_data,
                           [[resource_table]] const draw::View &views,
                           [[global_invocation_id]] const uint3 global_id)
{
  const int2 full_sz = int2(srt.ve.config.w, int(srt.ve.screen_time.x));
  const int2 half_sz = max(int2(int(srt.ve.vol_fog_screen.x), int(srt.ve.vol_fog_screen.y)),
                           int2(1));
  const int2 h_pc = int2(global_id.x, global_id.y + uint(srt.band_offset_y));
  if (h_pc.x >= half_sz.x || h_pc.y >= half_sz.y) {
    return;
  }

  const int2 sample_pc = min(h_pc * 2, full_sz - int2(1));
  const float raw_d = texelFetch(srt.depth_tx, sample_pc, 0).r;
  const bool is_sky = (raw_d <= 0.0f);
  const ViewMatrices view = views.get(0);
  const float lin_z = is_sky ? -1.0f : ve_vol_fog_linear_depth(view, raw_d);
  imageStoreFast(srt.out_vol_fog_depth_img, h_pc, float4(lin_z, 0.0f, 0.0f, 0.0f));

  const float fog_density = max(srt.ve.fog_color_density.w, 0.0f);
  const float fog_opacity = clamp(srt.ve.fog_sky_ambient_opacity.w, 0.0f, 1.0f);
  const bool affect_sky = (srt.ve.config.x & VE_SHADER_FLAG_FOG_AFFECT_SKY) != 0;
  if (fog_density <= 1e-5f || fog_opacity <= 1e-4f || (is_sky && !affect_sky)) {
    imageStoreFast(srt.out_vol_fog_img, h_pc, float4(0.0f, 0.0f, 0.0f, 1.0f));
    return;
  }

  const float d_std = reverse_z::read(raw_d);
  const float2 uv = (float2(sample_pc) + 0.5f) / float2(max(full_sz, int2(1)));
  const float3 near_vs = view.point_screen_to_view(float3(uv, 0.0f));
  const float3 cam_pos = view.is_perspective() ? view.position() :
                                                 view.point_view_to_world(near_vs);
  const float3 view_far = view.point_screen_to_view(float3(uv, 0.5f));
  const float3 ray_dir = view.is_perspective() ?
                             safe_normalize((view.viewinv * float4(view_far, 0.0f)).xyz) :
                             -view.forward();

  float scene_dist = 1e6f;
  if (!is_sky) {
    float3 hit_vs = view.point_screen_to_view(float3(uv, d_std));
    scene_dist = view.is_perspective() ? length(hit_vs) : max(near_vs.z - hit_vs.z, 0.0f);
  }

  const float t0 = max(srt.ve.fog_dist.x, 0.0f);
  const float max_d = max(srt.ve.fog_dist.z, t0 + 1.0f);
  const float t1 = is_sky ? max_d : min(scene_dist, max_d);
  if (t1 <= t0 + 1e-3f) {
    imageStoreFast(srt.out_vol_fog_img, h_pc, float4(0.0f, 0.0f, 0.0f, 1.0f));
    return;
  }

  const float seg_len = t1 - t0;
  const float3 fog_albedo = srt.ve.fog_color_density.rgb;
  const float anisotropy = clamp(srt.ve.fog_dist.w, -0.9f, 0.9f);
  const float base_h = srt.ve.fog_height.x;
  const float height_span = max(srt.ve.fog_height.y - base_h, 0.5f);
  const float inv_h_span = 2.5f / height_span;
  const float3 sky_amb = ve_vol_fog_sky_ambient(srt.ve, ray_dir);

  const float3 sun_dir = safe_normalize(srt.ve.sun_dir_energy.xyz);
  const float sun_energy = min(max(srt.ve.sun_dir_energy.w, 0.0f), 500.0f);
  const float sun_inscatter = max(srt.ve.sun_color_inscatter.w, 0.0f);
  const bool has_sun = (srt.ve.screen_time.y > 0.5f) && (sun_energy > 1e-4f) &&
                       (sun_inscatter > 1e-4f);
  uint sun_idx = 0u;
  LightData sun_ld;
  const bool has_primary_sun = has_sun &&
                               ve_vol_fog_find_primary_sun(light_data, sun_idx, sun_ld);
  const bool has_sun_sh = has_primary_sun && (sun_ld.tilemap_index != LIGHT_NO_SHADOW);
  const float sun_vol_fac = has_primary_sun ? max(sun_ld.power_factor.w, 0.0f) : 1.0f;
  const float sun_phase = ve_vol_fog_dual_phase(dot(ray_dir, sun_dir), anisotropy);
  const float3 sun_base = (has_sun && sun_vol_fac > 1e-5f) ?
                              (srt.ve.sun_color_inscatter.rgb *
                               (sun_energy * sun_vol_fac * 1.5f * sun_phase * sun_inscatter)) :
                              float3(0.0f);

  const uint vis_local = min(light_data.light_cull_buf.visible_count, 16u);
  const uint active_light_mask = (vis_local > 0u) ?
                                     ve_vol_fog_active_light_mask(
                                         light_data,
                                         vis_local,
                                         cam_pos + ray_dir * t0,
                                         ray_dir,
                                         seg_len) :
                                     0u;

  const int kSteps = 48;
  const float jitter = ve_vol_fog_jitter(h_pc, srt.ve.config.z);

  float3 inscatter = float3(0.0f);
  float transmittance = 1.0f;

  for (int s = 0; s < kSteps; s++) {
    float u = (float(s) + jitter) / float(kSteps);
    float t, dt;
    ve_vol_fog_step_params(t0, seg_len, kSteps, u, t, dt);
    float3 P = cam_pos + ray_dir * t;

    float h_above = max(P.z - base_h, 0.0f);
    float h_atten = exp(-h_above * inv_h_span);
    float sigma = fog_density * h_atten;
    if (sigma <= 1e-6f) {
      continue;
    }

    float3 step_light = sky_amb;
    if (has_sun && sun_vol_fac > 1e-5f) {
      float sun_vis = 1.0f;
      if (has_sun_sh) {
        sun_vis = rt_common::rt_trace_shadow_transmittance(
            srt.scene_tlas, rt_bufs, gpu_RayFlagsTerminateOnFirstHit, P, 0.02f, sun_dir, 2000.0f);
      }
      float cloud_sh = expanse_sample_cloud_shadow(srt.ve, srt.cloud_shadow_tx, P);
      step_light += sun_base * (sun_vis * cloud_sh);
    }

    if (active_light_mask != 0u) {
      float3 loc_sum = float3(0.0f);
      uint lmask = active_light_mask;
      while (lmask != 0u) {
        int li = findLSB(lmask);
        lmask &= lmask - 1u;

        LightData ld = light_data.light_buf[li];
        LightVector lv = LightVector::get_shape_closest(ld, false, P);
        float atten = light_attenuation_volume(ld, false, lv);
        if (atten < 1e-4f) {
          continue;
        }
        float l_vis = 1.0f;
        if (ld.tilemap_index != LIGHT_NO_SHADOW) {
          float l_tmax = max(lv.dist - 0.04f, 0.01f);
          if (l_tmax > 0.02f) {
            l_vis = rt_common::rt_trace_shadow_transmittance(
                srt.scene_tlas, rt_bufs, gpu_RayFlagsTerminateOnFirstHit, P, 0.02f, lv.L, l_tmax);
          }
        }
        float r_sq = square(ld.local.local.shape_radius);
        float d_sq = square(lv.dist);
        float geom_pow = 2.0f / max(1e-4f, d_sq + r_sq + lv.dist * sqrt(d_sq + r_sq));
        if (ld.type == LIGHT_RECT || ld.type == LIGHT_ELLIPSE) {
          geom_pow *= saturate(dot(ld.z_axis(), lv.L));
        }
        float p_val = ld.point_power * ld.power_factor.w;
        float ph = ve_vol_fog_dual_phase(dot(ray_dir, lv.L), anisotropy);
        loc_sum += ld.color * (p_val * geom_pow * atten * l_vis * ph);
      }
      step_light += loc_sum;
    }

    float step_trans = exp(-sigma * dt);
    inscatter += transmittance * (fog_albedo * step_light) * (1.0f - step_trans);
    transmittance *= step_trans;
    if (transmittance < 0.005f) {
      transmittance = 0.0f;
      break;
    }
  }

  inscatter *= fog_opacity;
  transmittance = mix(1.0f, transmittance, fog_opacity);

  float4 out_val = float4(max(inscatter, float3(0.0f)), saturate(transmittance));
  if (any(isnan(out_val)) || any(isinf(out_val))) {
    out_val = float4(0.0f, 0.0f, 0.0f, 1.0f);
  }
  imageStoreFast(srt.out_vol_fog_img, h_pc, out_val);
}

[[compute, local_size(8, 8, 1)]]
void vol_fog_temporal_comp([[resource_table]] const VolFogTemporalResources &srt,
                           [[resource_table]] const draw::View &views,
                           [[global_invocation_id]] const uint3 global_id)
{
  const int2 full_sz = int2(srt.ve.config.w, int(srt.ve.screen_time.x));
  const int2 half_sz = max(int2(int(srt.ve.vol_fog_screen.x), int(srt.ve.vol_fog_screen.y)),
                           int2(1));
  const int2 h_pc = int2(global_id.xy);
  if (h_pc.x >= half_sz.x || h_pc.y >= half_sz.y) {
    return;
  }

  const float4 cur_raw = texelFetch(srt.raw_vol_fog_tx, h_pc, 0);
  const float cur_z = texelFetch(srt.curr_depth_tx, h_pc, 0).r;
  const bool is_sky = (cur_z < 0.0f);

  /* Depth-consistent 3x3 spatial filter + neighborhood AABB (strictly never mixes sky & geometry). */
  float4 nb_min = cur_raw;
  float4 nb_max = cur_raw;
  float4 filt_acc = cur_raw;
  float filt_w = 1.0f;
  for (int dy = -1; dy <= 1; dy++) {
    for (int dx = -1; dx <= 1; dx++) {
      if (dx == 0 && dy == 0) {
        continue;
      }
      int2 nc = clamp(h_pc + int2(dx, dy), int2(0), half_sz - int2(1));
      float nz = texelFetch(srt.curr_depth_tx, nc, 0).r;
      bool n_sky = (nz < 0.0f);
      if (n_sky != is_sky) {
        continue;
      }
      float dw = 1.0f;
      if (!is_sky) {
        float dz = abs(nz - cur_z);
        if (dz > max(0.08f * cur_z, 0.08f)) {
          continue;
        }
        dw = exp(-dz / max(0.03f * cur_z, 0.02f));
      }
      float4 nv = texelFetch(srt.raw_vol_fog_tx, nc, 0);
      nb_min = min(nb_min, nv);
      nb_max = max(nb_max, nv);
      float sw = (dx == 0 || dy == 0) ? 0.5f : 0.25f;
      float w = sw * dw;
      filt_acc += nv * w;
      filt_w += w;
    }
  }
  const float4 cur_filt = filt_acc / filt_w;

  const bool has_hist = (srt.ve.config.x & VE_SHADER_FLAG_VOL_FOG_HAS_HIST) != 0;
  if (!has_hist) {
    imageStoreFast(srt.out_hist_img, h_pc, cur_filt);
    return;
  }

  const int2 sample_pc = min(h_pc * 2, full_sz - int2(1));
  const float2 uv = (float2(sample_pc) + 0.5f) / float2(max(full_sz, int2(1)));
  const ViewMatrices view = views.get(0);
  const float3 view_far = view.point_screen_to_view(float3(uv, 0.5f));
  const float3 ray_dir = view.is_perspective() ?
                             safe_normalize((view.viewinv * float4(view_far, 0.0f)).xyz) :
                             -view.forward();
  float3 P_reproj;
  if (is_sky) {
    P_reproj = view.position() + ray_dir * 1000.0f;
  }
  else {
    float3 v_dir = view.is_perspective() ? safe_normalize(view_far) : float3(0.0f, 0.0f, -1.0f);
    float3 v_pos = view.is_perspective() ? (v_dir * (cur_z / max(-v_dir.z, 1e-4f))) :
                                           float3(view_far.xy, -cur_z);
    P_reproj = view.point_view_to_world(v_pos);
  }

  float4 prev_clip = srt.ve.history_persmat * float4(P_reproj, 1.0f);
  if (prev_clip.w <= 1e-5f) {
    imageStoreFast(srt.out_hist_img, h_pc, cur_filt);
    return;
  }
  float2 prev_uv = (prev_clip.xy / prev_clip.w) * 0.5f + 0.5f;
  if (any(lessThan(prev_uv, float2(0.0f))) || any(greaterThan(prev_uv, float2(1.0f)))) {
    imageStoreFast(srt.out_hist_img, h_pc, cur_filt);
    return;
  }

  /* Depth-aware bilinear reprojection from previous half-res frame. */
  float2 pf = prev_uv * float2(half_sz) - 0.5f;
  int2 p0 = int2(floor(pf));
  float2 frac_p = clamp(pf - float2(p0), float2(0.0f), float2(1.0f));
  float4 h_acc = float4(0.0f);
  float h_w = 0.0f;
  for (int dy = 0; dy <= 1; dy++) {
    for (int dx = 0; dx <= 1; dx++) {
      int2 pc_h = clamp(p0 + int2(dx, dy), int2(0), half_sz - int2(1));
      float pz = texelFetch(srt.prev_depth_tx, pc_h, 0).r;
      bool p_sky = (pz < 0.0f);
      if (p_sky != is_sky) {
        continue;
      }
      float dw = 1.0f;
      if (!is_sky) {
        float dz = abs(pz - cur_z);
        if (dz > max(0.06f * cur_z, 0.06f)) {
          continue;
        }
        dw = exp(-dz / max(0.03f * cur_z, 0.02f));
      }
      float bw = (dx == 0 ? (1.0f - frac_p.x) : frac_p.x) *
                 (dy == 0 ? (1.0f - frac_p.y) : frac_p.y);
      float w = bw * dw;
      h_acc += texelFetch(srt.prev_vol_fog_tx, pc_h, 0) * w;
      h_w += w;
    }
  }

  if (h_w <= 1e-4f) {
    imageStoreFast(srt.out_hist_img, h_pc, cur_filt);
    return;
  }

  float4 hist = h_acc / h_w;
  float4 pad = (nb_max - nb_min) * 0.05f;
  hist = clamp(hist, max(nb_min - pad, float4(0.0f)), nb_max + pad);
  float4 blended = mix(hist, cur_filt, 0.14f);
  if (any(isnan(blended)) || any(isinf(blended))) {
    blended = cur_filt;
  }
  blended.xyz = max(blended.xyz, float3(0.0f));
  blended.w = saturate(blended.w);
  imageStoreFast(srt.out_hist_img, h_pc, blended);
}

[[compute, local_size(8, 8, 1)]]
void vol_fog_resolve_comp([[resource_table]] VolFogResolveResources &srt,
                          [[resource_table]] const draw::View &views,
                          [[global_invocation_id]] const uint3 global_id)
{
  const int2 full_sz = int2(srt.ve.config.w, int(srt.ve.screen_time.x));
  const int2 pc = int2(global_id.xy);
  if (pc.x >= full_sz.x || pc.y >= full_sz.y) {
    return;
  }

  const float fog_density = max(srt.ve.fog_color_density.w, 0.0f);
  const float fog_opacity = clamp(srt.ve.fog_sky_ambient_opacity.w, 0.0f, 1.0f);
  if (fog_density <= 1e-5f || fog_opacity <= 1e-4f) {
    return;
  }

  const int2 half_sz = max(int2(int(srt.ve.vol_fog_screen.x), int(srt.ve.vol_fog_screen.y)),
                           int2(1));
  const float raw_d = texelFetch(srt.depth_tx, pc, 0).r;
  const bool is_sky = (raw_d <= 0.0f);
  const bool affect_sky = (srt.ve.config.x & VE_SHADER_FLAG_FOG_AFFECT_SKY) != 0;
  if (is_sky && !affect_sky) {
    return;
  }

  const ViewMatrices view = views.get(0);
  const float z_full = is_sky ? -1.0f : ve_vol_fog_linear_depth(view, raw_d);

  /* Strict 3x3 depth-aware bilateral upsample (zero cross-bleed between sky & foreground geometry). */
  const int2 center_h = clamp(pc / 2, int2(0), half_sz - int2(1));
  float4 acc = float4(0.0f);
  float w_sum = 0.0f;
  float best_dz = 1e30f;
  float4 best_tap = float4(0.0f, 0.0f, 0.0f, 1.0f);
  bool found_same_class = false;

  for (int dy = -1; dy <= 1; dy++) {
    for (int dx = -1; dx <= 1; dx++) {
      const int2 hc = clamp(center_h + int2(dx, dy), int2(0), half_sz - int2(1));
      const float z_tap = texelFetch(srt.vol_fog_depth_tx, hc, 0).r;
      const bool tap_sky = (z_tap < 0.0f);
      if (is_sky != tap_sky) {
        continue;
      }
      const float4 tap = texelFetch(srt.vol_fog_tx, hc, 0);
      const int2 spc = min(hc * 2, full_sz - int2(1));
      const float2 dpx = float2(pc - spc);
      const float sw = exp(-dot(dpx, dpx) * 0.35f);
      float dw = 1.0f;
      float dz = 0.0f;
      if (!is_sky) {
        dz = abs(z_full - z_tap);
        if (dz < best_dz) {
          best_dz = dz;
          best_tap = tap;
          found_same_class = true;
        }
        if (dz > max(0.15f * z_full, 0.15f)) {
          continue;
        }
        dw = exp(-dz / max(0.025f * z_full, 0.02f));
      }
      else if (!found_same_class) {
        best_dz = 0.0f;
        best_tap = tap;
        found_same_class = true;
      }
      const float w = sw * dw;
      acc += tap * w;
      w_sum += w;
    }
  }

  float4 fog;
  if (w_sum > 1e-5f) {
    fog = acc / w_sum;
  }
  else if (found_same_class && (is_sky || best_dz < max(0.5f * z_full, 0.5f))) {
    fog = best_tap;
  }
  else if (!is_sky) {
    /* 1-pixel thin foreground geometry (twigs/wires) surrounded by sky: analytical ambient fog
     * avoids pasting 200m of bright sky fog onto a 3m branch. */
    const float d_std = reverse_z::read(raw_d);
    const float2 uv = (float2(pc) + 0.5f) / float2(max(full_sz, int2(1)));
    const float3 hit_vs = view.point_screen_to_view(float3(uv, d_std));
    const float scene_dist = view.is_perspective() ? length(hit_vs) : max(-hit_vs.z, 0.0f);
    const float t0 = max(srt.ve.fog_dist.x, 0.0f);
    const float max_d = max(srt.ve.fog_dist.z, t0 + 1.0f);
    const float seg = max(min(scene_dist, max_d) - t0, 0.0f);
    if (seg <= 1e-3f) {
      return;
    }
    const float3 view_far = view.point_screen_to_view(float3(uv, 0.5f));
    const float3 ray_dir = view.is_perspective() ?
                               safe_normalize((view.viewinv * float4(view_far, 0.0f)).xyz) :
                               -view.forward();
    const float3 P_mid = view.position() + ray_dir * (t0 + seg * 0.5f);
    const float base_h = srt.ve.fog_height.x;
    const float height_span = max(srt.ve.fog_height.y - base_h, 0.5f);
    const float sigma = fog_density * exp(-max(P_mid.z - base_h, 0.0f) * (2.5f / height_span));
    const float T = mix(1.0f, exp(-sigma * seg), fog_opacity);
    const float3 amb = ve_vol_fog_sky_ambient(srt.ve, ray_dir);
    fog = float4(srt.ve.fog_color_density.rgb * amb * (1.0f - T), T);
  }
  else {
    return;
  }

  const float4 src = imageLoad(srt.color_img, pc);
  float3 out_rgb = src.xyz * fog.w + fog.xyz;
  if (any(isnan(out_rgb)) || any(isinf(out_rgb))) {
    return;
  }
  imageStoreFast(srt.color_img, pc, float4(max(out_rgb, float3(0.0f)), src.w));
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
  /* 1-tap lookup from equirectangular Expanse Cloud Reflection Map (6x faster than cubemap march). */
  if ((srt.ve.config.x & (VE_SHADER_FLAG_CLOUD_LAYER | VE_SHADER_FLAG_VOL_CLOUDS)) != 0 ||
      srt.ve.vc_antitile1.z > 0.5f)
  {
    float2 eq_uv = expanse_dir_to_equirect_uv(V);
    float4 cloud = textureLod(srt.cloud_refl_tx, eq_uv, 0.0f);
    out_col = out_col * clamp(cloud.a, 0.0f, 1.0f) + max(cloud.rgb, float3(0.0f));
  }
  if (any(isnan(out_col)) || any(isinf(out_col))) {
    out_col = float3(0.0f);
  }
  frag_out.color = float4(out_col, 1.0f);
}

[[fragment]]
void clouds_probe_overlay_frag([[resource_table]] const ProbeOverlayResources &srt,
                               [[resource_table]] const draw::View &views,
                               [[in]] const ProbeVertOut &v_out,
                               [[out]] ProbeFragOut &frag_out)
{
  const ViewMatrices view = views.get(0);
  const float3 view_far = view.point_screen_to_view(float3(v_out.screen_uv, 1.0f));
  const float3 V = safe_normalize((view.viewinv * float4(view_far, 0.0f)).xyz());
  float2 eq_uv = expanse_dir_to_equirect_uv(V);
  float4 cloud = textureLod(srt.cloud_refl_tx, eq_uv, 0.0f);
  float3 col = max(cloud.rgb, float3(0.0f));
  float alpha = clamp(1.0f - cloud.a, 0.0f, 1.0f);
  if (any(isnan(col)) || any(isinf(col)) || isnan(alpha)) {
    col = float3(0.0f);
    alpha = 0.0f;
  }
  /* Premultiplied alpha blend: out = col + dst * (1 - alpha) = col + dst * transmittance. */
  frag_out.color = float4(col, alpha);
}

}  // namespace eevee::visual_env

PipelineCompute eevee_visual_env_pbr_sky(eevee::visual_env::pbr_sky_comp);
PipelineGraphic eevee_visual_env_pbr_sky_probe(eevee::visual_env::pbr_sky_probe_vert,
                                               eevee::visual_env::pbr_sky_probe_frag);
PipelineGraphic eevee_visual_env_clouds_probe_overlay(eevee::visual_env::pbr_sky_probe_vert,
                                                      eevee::visual_env::clouds_probe_overlay_frag);
PipelineCompute eevee_visual_env_clouds(eevee::visual_env::clouds_comp);
PipelineCompute eevee_visual_env_clouds_resolve(eevee::visual_env::clouds_resolve_comp);
PipelineCompute eevee_visual_env_cloud_shadow(eevee::visual_env::cloud_shadow_comp);
PipelineCompute eevee_visual_env_cloud_shadow_blur(eevee::visual_env::cloud_shadow_blur_comp);
PipelineCompute eevee_visual_env_cloud_refl(eevee::visual_env::cloud_refl_comp);
PipelineCompute eevee_visual_env_cloud_layer_trace(eevee::visual_env::cloud_layer_trace_comp);
PipelineCompute eevee_visual_env_cloud_layer_resolve(eevee::visual_env::cloud_layer_resolve_comp);
PipelineCompute eevee_visual_env_cloud_composite(eevee::visual_env::cloud_composite_comp);
PipelineCompute eevee_visual_env_cloud_layer_shadow(eevee::visual_env::cloud_layer_shadow_comp);
PipelineCompute eevee_visual_env_cloud_layer_refl(eevee::visual_env::cloud_layer_refl_comp);
PipelineCompute eevee_visual_env_fog(eevee::visual_env::fog_comp);
PipelineCompute eevee_visual_env_vol_fog_trace(
    eevee::visual_env::vol_fog_trace_comp,
    eevee::ShadowRenderConstants{.shadow_random = false, .shadow_static_noise = false});
PipelineCompute eevee_visual_env_vol_fog_trace_rt(eevee::visual_env::vol_fog_trace_rt_comp);
PipelineCompute eevee_visual_env_vol_fog_temporal(eevee::visual_env::vol_fog_temporal_comp);
PipelineCompute eevee_visual_env_vol_fog_resolve(eevee::visual_env::vol_fog_resolve_comp);
PipelineCompute eevee_visual_env_vol_fog_tag(eevee::visual_env::vol_fog_tag_comp);
