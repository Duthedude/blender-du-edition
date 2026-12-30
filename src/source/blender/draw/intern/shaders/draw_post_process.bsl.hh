/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Engine-agnostic Unity HDRP Post-Processing compute shader suite.
 * Covers:
 *  - UE5-style 3D Bilateral Grid Adaptive Local Tonemapping
 *  - Bloom (13-tap Karis CoD:AW prefilter, 9-tap Gaussian blur, 9-tap tent upsample)
 *  - Screen Space Lens Flare (regular, reversed, warped polar, streaks, chroma)
 *  - UberPost (Chromatic Aberration, Bloom composite with 5 blend modes, Flare,
 *    Procedural Vignette, Color Adjustments, White Balance CAT02, Split Toning,
 *    SMH, LGG, Tonemapping: None / Neutral / ACES / Custom / Unity Built-IN /
 *    Source Engine / DOOM 2016)
 *  - Sharpening Tools (LCE + AMD FidelityFX CAS)
 */

#pragma once

#include "draw_post_process_shared.hh"
#include "gpu_shader_compat.hh"

namespace draw::post_process {

/* -------------------------------------------------------------------- */
/* Common Math & Color Helpers (exact Unity Core Color.hlsl ports)      */
/* -------------------------------------------------------------------- */

float pp_max3(float a, float b, float c)
{
  return max(a, max(b, c));
}

float pp_luma(float3 c)
{
  return dot(c, float3(0.2126729f, 0.7151522f, 0.0721750f));
}

float3 pp_safe_rgb(float3 c)
{
  /* Guard against NaN/Inf from extreme HDR renders. */
  bool bad = (c.r != c.r) || (c.g != c.g) || (c.b != c.b) ||
             (abs(c.r) > 65000.0f) || (abs(c.g) > 65000.0f) || (abs(c.b) > 65000.0f);
  if (bad) {
    return float3(0.0f);
  }
  return max(c, float3(0.0f));
}

float3 pp_quadratic_threshold(float3 color, float threshold, float3 curve)
{
  float br = pp_max3(color.r, color.g, color.b);
  float rq = clamp(br - curve.x, 0.0f, curve.y);
  rq = curve.z * rq * rq;
  color *= max(rq, br - threshold) / max(br, 1e-4f);
  return color;
}

float3 pp_linear_to_lms(float3 x)
{
  return float3(
      dot(float3(3.90405e-1f, 5.49941e-1f, 8.92632e-3f), x),
      dot(float3(7.08416e-2f, 9.63172e-1f, 1.35775e-3f), x),
      dot(float3(2.31082e-2f, 1.28021e-1f, 9.36245e-1f), x));
}

float3 pp_lms_to_linear(float3 x)
{
  return float3(
      dot(float3(2.85847f, -1.62879f, -2.48910e-2f), x),
      dot(float3(-2.10182e-1f, 1.15820f, 3.24281e-4f), x),
      dot(float3(-4.18120e-2f, -1.18169e-1f, 1.06867f), x));
}

float3 pp_linear_to_logc(float3 x)
{
  const float a = 5.555556f;
  const float b = 0.047996f;
  const float c = 0.244161f;
  const float d = 0.386036f;
  const float inv_ln10 = 0.43429448f;
  return c * (log(max(a * x + b, float3(1e-6f))) * inv_ln10) + d;
}

float3 pp_logc_to_linear(float3 x)
{
  const float a = 5.555556f;
  const float b = 0.047996f;
  const float c = 0.244161f;
  const float d = 0.386036f;
  return (pow(float3(10.0f), (x - d) / c) - b) / a;
}

float3 pp_soft_light(float3 base, float3 blend)
{
  float3 r1 = 2.0f * base * blend + base * base * (1.0f - 2.0f * blend);
  float3 r2 = sqrt(max(base, float3(0.0f))) * (2.0f * blend - 1.0f) + 2.0f * base * (1.0f - blend);
  float3 t = step(float3(0.5f), blend);
  return r2 * t + (1.0f - t) * r1;
}

float3 pp_rgb_to_hsv(float3 c)
{
  const float4 K = float4(0.0f, -1.0f / 3.0f, 2.0f / 3.0f, -1.0f);
  float4 p = mix(float4(c.bg, K.wz), float4(c.gb, K.xy), step(c.b, c.g));
  float4 q = mix(float4(p.xyw, c.r), float4(c.r, p.yzx), step(p.x, c.r));
  float d = q.x - min(q.w, q.y);
  const float e = 1.0e-4f;
  return float3(abs(q.z + (q.w - q.y) / (6.0f * d + e)), d / (q.x + e), q.x);
}

float3 pp_hsv_to_rgb(float3 c)
{
  const float4 K = float4(1.0f, 2.0f / 3.0f, 1.0f / 3.0f, 3.0f);
  float3 p = abs(fract(c.xxx + K.xyz) * 6.0f - K.www);
  return c.z * mix(K.xxx, clamp(p - K.xxx, 0.0f, 1.0f), c.y);
}

/* Analytic RGB spectral weights matching Unity's default 3-px spectral LUT (R -> G -> B). */
float3 pp_spectral_filter(float t)
{
  t = clamp(t, 0.0f, 1.0f);
  float r = clamp(1.0f - abs(t - 0.16f) * 3.0f, 0.0f, 1.0f);
  float g = clamp(1.0f - abs(t - 0.50f) * 2.5f, 0.0f, 1.0f);
  float b = clamp(1.0f - abs(t - 0.84f) * 3.0f, 0.0f, 1.0f);
  return float3(r, g, b);
}

/* -------------------------------------------------------------------- */
/* Tonemapping Helpers (Unity HableCurve + ACES RRT/ODT)                */
/* -------------------------------------------------------------------- */

float pp_eval_hable_segment(float x, float4 seg_a, float2 seg_b)
{
  float x0 = (x - seg_a.x) * seg_a.z;
  float y0 = 0.0f;
  if (x0 > 0.0f) {
    y0 = exp(clamp(seg_b.x + seg_b.y * log(x0), -20.0f, 20.0f));
  }
  return y0 * seg_a.w + seg_a.y;
}

float pp_eval_hable_channel(float x, const PostProcessUberData &u)
{
  float norm_x = max(x, 0.0f) * u.hable_curve.x;
  if (norm_x < u.hable_curve.y) {
    return pp_eval_hable_segment(norm_x, u.hable_toe_a, u.hable_toe_b.xy);
  }
  if (norm_x < u.hable_curve.z) {
    return pp_eval_hable_segment(norm_x, u.hable_mid_a, u.hable_mid_b.xy);
  }
  return pp_eval_hable_segment(norm_x, u.hable_sho_a, u.hable_sho_b.xy);
}

float3 pp_hable_tonemap(float3 color, const PostProcessUberData &u)
{
  return max(float3(pp_eval_hable_channel(color.r, u),
                    pp_eval_hable_channel(color.g, u),
                    pp_eval_hable_channel(color.b, u)),
             float3(0.0f));
}

float3 pp_linear_srgb_to_aces_ap0(float3 c)
{
  /* sRGB/Rec.709 (D65) -> ACES AP0 (D60) */
  return float3(
      dot(float3(0.4397010f, 0.3829780f, 0.1773350f), c),
      dot(float3(0.0897923f, 0.8134230f, 0.0967616f), c),
      dot(float3(0.0175440f, 0.1115440f, 0.8707040f), c));
}

float3 pp_aces_ap0_to_ap1(float3 c)
{
  return float3(
      dot(float3(1.4514393161f, -0.2365107469f, -0.2149285693f), c),
      dot(float3(-0.0765537734f, 1.1762296998f, -0.0996759264f), c),
      dot(float3(0.0083161484f, -0.0060324498f, 0.9977163014f), c));
}

float3 pp_aces_ap1_to_linear_srgb(float3 c)
{
  return float3(
      dot(float3(1.7050509927f, -0.6217921207f, -0.0832588720f), c),
      dot(float3(-0.1302564175f, 1.1408047366f, -0.0105483191f), c),
      dot(float3(-0.0240033568f, -0.1289689761f, 1.1529723329f), c));
}

float pp_rgb_to_saturation(float3 rgb)
{
  float mi = min(rgb.r, min(rgb.g, rgb.b));
  float ma = max(rgb.r, max(rgb.g, rgb.b));
  return (max(ma, 1e-4f) - max(mi, 1e-4f)) / max(ma, 1e-2f);
}

float pp_rgb_to_hue(float3 rgb)
{
  if (rgb.r == rgb.g && rgb.g == rgb.b) {
    return 0.0f;
  }
  float hue = atan(sqrt(3.0f) * (rgb.g - rgb.b), 2.0f * rgb.r - rgb.g - rgb.b) * 57.2957795f;
  if (hue < 0.0f) {
    hue += 360.0f;
  }
  return hue;
}

float pp_rgb_to_yc(float3 rgb)
{
  const float yc_radius_weight = 1.75f;
  float chroma = sqrt(rgb.b * (rgb.b - rgb.g) + rgb.g * (rgb.g - rgb.r) + rgb.r * (rgb.r - rgb.b));
  return (rgb.b + rgb.g + rgb.r + yc_radius_weight * chroma) / 3.0f;
}

float pp_sigmoid_shaper(float x)
{
  float t = max(1.0f - abs(x * 0.5f), 0.0f);
  float y = 1.0f + sign(x) * (1.0f - t * t);
  return y * 0.5f;
}

float pp_glow_fwd(float yc_in, float glow_gain_in, float glow_mid)
{
  if (yc_in <= 2.0f / 3.0f * glow_mid) {
    return glow_gain_in;
  }
  if (yc_in >= 2.0f * glow_mid) {
    return 0.0f;
  }
  return glow_gain_in * (glow_mid / max(yc_in, 1e-5f) - 0.5f);
}

float3 pp_aces_tonemap(float3 color_lin, bool use_full)
{
  /* Unity HDRP ACES RRT+ODT fit (Stephen Hill / BakingLab). */
  float3 aces = pp_linear_srgb_to_aces_ap0(max(color_lin, float3(0.0f)));

  if (use_full) {
    /* Glow module */
    float sat = pp_rgb_to_saturation(aces);
    float yc_in = pp_rgb_to_yc(aces);
    float s = pp_sigmoid_shaper((sat - 0.4f) / 0.2f);
    float added_glow = 1.0f + pp_glow_fwd(yc_in, 0.05f * s, 0.08f);
    aces *= added_glow;

    /* Red modifier */
    float hue = pp_rgb_to_hue(aces);
    float centered = hue;
    if (centered < -180.0f) {
      centered += 360.0f;
    }
    else if (centered > 180.0f) {
      centered -= 360.0f;
    }
    float hw = smoothstep(0.0f, 1.0f, 1.0f - abs(2.0f * centered / 135.0f));
    hw *= hw;
    aces.r += hw * sat * (0.03f - aces.r) * (1.0f - 0.82f);
  }

  float3 acescg = max(pp_aces_ap0_to_ap1(aces), float3(0.0f));
  float y = dot(acescg, float3(0.2722287168f, 0.6740817658f, 0.0536895174f));
  acescg = mix(float3(y), acescg, 0.96f);

  /* RRT & ODT rational polynomial */
  const float a = 0.0245786f;
  const float b = 0.000090537f;
  const float c = 0.983729f;
  const float d = 0.4329510f;
  const float e = 0.238081f;
  float3 num = acescg * (acescg + a) - b;
  float3 den = acescg * (c * acescg + d) + e;
  float3 odt = clamp(num / max(den, float3(1e-6f)), 0.0f, 1.0f);

  /* ODT sat factor */
  float oy = dot(odt, float3(0.2722287168f, 0.6740817658f, 0.0536895174f));
  odt = mix(float3(oy), odt, 0.93f);

  return max(pp_aces_ap1_to_linear_srgb(odt), float3(0.0f));
}

/* -------------------------------------------------------------------- */
/* 1. Adaptive Local Tonemapping (UE5-style 3D Bilateral Grid)          */
/* -------------------------------------------------------------------- */

struct LocalExpBuildResources {
  [[uniform(0)]] const PostProcessLocalExpData &le;
  [[sampler(0)]] sampler2D in_color_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image3D out_grid_img;
  [[image(1, write, SFLOAT_16_16_16_16)]] image2D out_lum_img;
};

[[compute, local_size(8, 8)]]
void local_exp_build_comp([[resource_table]] const LocalExpBuildResources &srt,
                          [[global_invocation_id]] const uint3 gid)
{
  const int2 grid_xy = int2(srt.le.grid_size.xy);
  const int2 tile = int2(gid.xy);
  if (tile.x >= grid_xy.x || tile.y >= grid_xy.y) {
    return;
  }

  const int2 vp_max = max(int2(srt.le.viewport_size.xy), int2(1)) - int2(1);
  const int2 tile_origin = tile * PP_LOCAL_EXP_TILE_SIZE;
  const float log_min = -10.0f;
  const float log_max = 10.0f;
  const float inv_range = 1.0f / 20.0f;

  float2 slices[PP_LOCAL_EXP_GRID_DEPTH];
  for (int z = 0; z < PP_LOCAL_EXP_GRID_DEPTH; z++) {
    slices[z] = float2(0.0f);
  }

  float tile_log_sum = 0.0f;
  float tile_weight = 0.0f;

  for (int ty = 0; ty < 8; ty++) {
    int py = min(tile_origin.y + ty * 4 + 2, vp_max.y);
    for (int tx = 0; tx < 8; tx++) {
      int px = min(tile_origin.x + tx * 4 + 2, vp_max.x);
      float3 rgb = pp_safe_rgb(texelFetch(srt.in_color_tx, int2(px, py), 0).rgb);
      float lum = max(pp_luma(rgb), 1e-5f);
      float log_lum = clamp(log2(lum), log_min, log_max);

      float z_norm = clamp((log_lum - log_min) * inv_range, 0.0f, 1.0f) *
                     float(PP_LOCAL_EXP_GRID_DEPTH - 1);
      int z0 = int(floor(z_norm));
      int z1 = min(z0 + 1, PP_LOCAL_EXP_GRID_DEPTH - 1);
      float f = z_norm - float(z0);
      float w0 = 1.0f - f;
      float w1 = f;

      slices[z0] += float2(log_lum * w0, w0);
      slices[z1] += float2(log_lum * w1, w1);

      tile_log_sum += log_lum;
      tile_weight += 1.0f;
    }
  }

  for (int z = 0; z < PP_LOCAL_EXP_GRID_DEPTH; z++) {
    imageStore(srt.out_grid_img, int3(tile.x, tile.y, z), float4(slices[z].x, slices[z].y, 0.0f, 0.0f));
  }

  float avg_log = (tile_weight > 0.0f) ? (tile_log_sum / tile_weight) : -2.4739312f;
  imageStore(srt.out_lum_img, tile, float4(avg_log, 0.0f, 0.0f, 0.0f));
}

struct LocalExpBlurResources {
  [[uniform(0)]] const PostProcessLocalExpData &le;
  [[sampler(0)]] sampler3D in_grid_tx;
  [[sampler(1)]] sampler2D in_lum_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image3D out_grid_img;
  [[image(1, write, SFLOAT_16_16_16_16)]] image2D out_lum_img;
};

[[compute, local_size(8, 8)]]
void local_exp_blur_x_comp([[resource_table]] const LocalExpBlurResources &srt,
                           [[global_invocation_id]] const uint3 gid)
{
  const int3 grid_dim = int3(srt.le.grid_size.xyz);
  const int3 coord = int3(gid);
  if (coord.x >= grid_dim.x || coord.y >= grid_dim.y || coord.z >= grid_dim.z) {
    return;
  }

  const float k[5] = {0.06136f, 0.24477f, 0.38774f, 0.24477f, 0.06136f};
  const int max_x = grid_dim.x - 1;

  float2 sum = float2(0.0f);
  for (int i = -2; i <= 2; i++) {
    int sx = clamp(coord.x + i, 0, max_x);
    sum += texelFetch(srt.in_grid_tx, int3(sx, coord.y, coord.z), 0).rg * k[i + 2];
  }
  imageStore(srt.out_grid_img, coord, float4(sum.x, sum.y, 0.0f, 0.0f));

  if (coord.z == 0) {
    float lum_sum = 0.0f;
    for (int j = -2; j <= 2; j++) {
      int sx = clamp(coord.x + j, 0, max_x);
      lum_sum += texelFetch(srt.in_lum_tx, int2(sx, coord.y), 0).r * k[j + 2];
    }
    imageStore(srt.out_lum_img, coord.xy, float4(lum_sum, 0.0f, 0.0f, 0.0f));
  }
}

[[compute, local_size(8, 8)]]
void local_exp_blur_y_comp([[resource_table]] const LocalExpBlurResources &srt,
                           [[global_invocation_id]] const uint3 gid)
{
  const int3 grid_dim = int3(srt.le.grid_size.xyz);
  const int3 coord = int3(gid);
  if (coord.x >= grid_dim.x || coord.y >= grid_dim.y || coord.z >= grid_dim.z) {
    return;
  }

  const float k[5] = {0.06136f, 0.24477f, 0.38774f, 0.24477f, 0.06136f};
  const int max_y = grid_dim.y - 1;

  float2 sum = float2(0.0f);
  for (int i = -2; i <= 2; i++) {
    int sy = clamp(coord.y + i, 0, max_y);
    sum += texelFetch(srt.in_grid_tx, int3(coord.x, sy, coord.z), 0).rg * k[i + 2];
  }
  imageStore(srt.out_grid_img, coord, float4(sum.x, sum.y, 0.0f, 0.0f));

  if (coord.z == 0) {
    float lum_sum = 0.0f;
    for (int j = -2; j <= 2; j++) {
      int sy = clamp(coord.y + j, 0, max_y);
      lum_sum += texelFetch(srt.in_lum_tx, int2(coord.x, sy), 0).r * k[j + 2];
    }
    imageStore(srt.out_lum_img, coord.xy, float4(lum_sum, 0.0f, 0.0f, 0.0f));
  }
}

[[compute, local_size(8, 8)]]
void local_exp_blur_z_comp([[resource_table]] const LocalExpBlurResources &srt,
                           [[global_invocation_id]] const uint3 gid)
{
  const int3 grid_dim = int3(srt.le.grid_size.xyz);
  const int3 coord = int3(gid);
  if (coord.x >= grid_dim.x || coord.y >= grid_dim.y || coord.z >= grid_dim.z) {
    return;
  }

  const float k[5] = {0.06136f, 0.24477f, 0.38774f, 0.24477f, 0.06136f};
  const int max_z = grid_dim.z - 1;

  float2 sum = float2(0.0f);
  for (int i = -2; i <= 2; i++) {
    int sz = clamp(coord.z + i, 0, max_z);
    sum += texelFetch(srt.in_grid_tx, int3(coord.x, coord.y, sz), 0).rg * k[i + 2];
  }
  imageStore(srt.out_grid_img, coord, float4(sum.x, sum.y, 0.0f, 0.0f));
}

struct LocalExpApplyResources {
  [[uniform(0)]] const PostProcessLocalExpData &le;
  [[sampler(0)]] sampler2D in_color_tx;
  [[sampler(1)]] sampler3D in_grid_tx;
  [[sampler(2)]] sampler2D in_lum_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_color_img;
};

[[compute, local_size(8, 8)]]
void local_exp_apply_comp([[resource_table]] const LocalExpApplyResources &srt,
                          [[global_invocation_id]] const uint3 gid)
{
  const int2 vp_dim = int2(srt.le.viewport_size.xy);
  const int2 coord = int2(gid.xy);
  if (coord.x >= vp_dim.x || coord.y >= vp_dim.y) {
    return;
  }

  float4 src = texelFetch(srt.in_color_tx, coord, 0);
  float3 rgb = pp_safe_rgb(src.rgb);

  float lum = max(pp_luma(rgb), 1e-5f);
  float log_lum = log2(lum);

  float2 uv = (float2(coord) + 0.5f) * srt.le.viewport_size.zw;
  float z_coord = clamp((log_lum + 10.0f) * (1.0f / 20.0f), 0.0f, 1.0f);
  float z_uv = (z_coord * float(PP_LOCAL_EXP_GRID_DEPTH - 1) + 0.5f) /
               float(PP_LOCAL_EXP_GRID_DEPTH);

  float2 grid_sample = textureLod(srt.in_grid_tx, float3(uv, z_uv), 0.0f).rg;
  float bilateral_base = (grid_sample.y > 1e-5f) ? (grid_sample.x / grid_sample.y) : log_lum;
  float blurred_base = textureLod(srt.in_lum_tx, uv, 0.0f).r;

  float base_log_lum = mix(bilateral_base, blurred_base, srt.le.params0.w);
  float detail_log_lum = log_lum - base_log_lum;

  float log_mid_grey = -2.4739312f + srt.le.params1.x;
  float base_delta = base_log_lum - log_mid_grey;
  float contrast_scale = (base_delta >= 0.0f) ? srt.le.params0.x : srt.le.params0.y;
  float compressed_base = log_mid_grey + base_delta * contrast_scale;

  float target_log_lum = compressed_base + detail_log_lum * srt.le.params0.z;
  float max_ev = srt.le.params1.y;
  float log_scale = clamp(target_log_lum - log_lum, -max_ev, max_ev);

  float black_guard = smoothstep(0.0f, 0.0005f, lum);
  float exposure_scale = mix(1.0f, exp2(log_scale), black_guard);

  imageStore(srt.out_color_img, coord, float4(max(rgb * exposure_scale, float3(0.0f)), src.a));
}

/* -------------------------------------------------------------------- */
/* 2. Bloom (13-tap Karis Prefilter, 9-tap Gaussian, 9-tap Tent)        */
/* -------------------------------------------------------------------- */

struct BloomResources {
  [[uniform(0)]] const PostProcessBloomData &bl;
  [[sampler(0)]] sampler2D in_tx;
  [[sampler(1)]] sampler2D high_mip_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_img;
};

float3 pp_bloom_karis_box(float3 c0, float3 c1, float3 c2, float3 c3)
{
  float w0 = 1.0f / (1.0f + pp_max3(c0.r, c0.g, c0.b));
  float w1 = 1.0f / (1.0f + pp_max3(c1.r, c1.g, c1.b));
  float w2 = 1.0f / (1.0f + pp_max3(c2.r, c2.g, c2.b));
  float w3 = 1.0f / (1.0f + pp_max3(c3.r, c3.g, c3.b));
  return (c0 * w0 + c1 * w1 + c2 * w2 + c3 * w3) / max(w0 + w1 + w2 + w3, 1e-4f);
}

[[compute, local_size(8, 8)]]
void bloom_prefilter_comp([[resource_table]] const BloomResources &srt,
                          [[global_invocation_id]] const uint3 gid)
{
  const int2 dst_size = srt.bl.size_params.xy;
  const int2 coord = int2(gid.xy);
  if (coord.x >= dst_size.x || coord.y >= dst_size.y) {
    return;
  }

  const float2 uv = (float2(coord) + 0.5f) / float2(dst_size);
  const float2 ts = float2(srt.bl.filter_params.z, srt.bl.filter_params.w);

  /* CoD:AW 13-tap downsample with Karis weighting */
  float3 A = pp_safe_rgb(textureLod(srt.in_tx, uv + ts * float2(-2.0f, -2.0f), 0.0f).rgb);
  float3 B = pp_safe_rgb(textureLod(srt.in_tx, uv + ts * float2(0.0f, -2.0f), 0.0f).rgb);
  float3 C = pp_safe_rgb(textureLod(srt.in_tx, uv + ts * float2(2.0f, -2.0f), 0.0f).rgb);
  float3 D = pp_safe_rgb(textureLod(srt.in_tx, uv + ts * float2(-1.0f, -1.0f), 0.0f).rgb);
  float3 E = pp_safe_rgb(textureLod(srt.in_tx, uv + ts * float2(1.0f, -1.0f), 0.0f).rgb);
  float3 F = pp_safe_rgb(textureLod(srt.in_tx, uv + ts * float2(-2.0f, 0.0f), 0.0f).rgb);
  float3 G = pp_safe_rgb(textureLod(srt.in_tx, uv, 0.0f).rgb);
  float3 H = pp_safe_rgb(textureLod(srt.in_tx, uv + ts * float2(2.0f, 0.0f), 0.0f).rgb);
  float3 I = pp_safe_rgb(textureLod(srt.in_tx, uv + ts * float2(-1.0f, 1.0f), 0.0f).rgb);
  float3 J = pp_safe_rgb(textureLod(srt.in_tx, uv + ts * float2(1.0f, 1.0f), 0.0f).rgb);
  float3 K = pp_safe_rgb(textureLod(srt.in_tx, uv + ts * float2(-2.0f, 2.0f), 0.0f).rgb);
  float3 L = pp_safe_rgb(textureLod(srt.in_tx, uv + ts * float2(0.0f, 2.0f), 0.0f).rgb);
  float3 M = pp_safe_rgb(textureLod(srt.in_tx, uv + ts * float2(2.0f, 2.0f), 0.0f).rgb);

  float clamp_max = srt.bl.filter_params.x;
  A = min(A, float3(clamp_max));
  B = min(B, float3(clamp_max));
  C = min(C, float3(clamp_max));
  D = min(D, float3(clamp_max));
  E = min(E, float3(clamp_max));
  F = min(F, float3(clamp_max));
  G = min(G, float3(clamp_max));
  H = min(H, float3(clamp_max));
  I = min(I, float3(clamp_max));
  J = min(J, float3(clamp_max));
  K = min(K, float3(clamp_max));
  L = min(L, float3(clamp_max));
  M = min(M, float3(clamp_max));

  float3 col = pp_bloom_karis_box(D, E, I, J) * 0.5f;
  col += pp_bloom_karis_box(A, B, F, G) * 0.125f;
  col += pp_bloom_karis_box(B, C, G, H) * 0.125f;
  col += pp_bloom_karis_box(F, G, K, L) * 0.125f;
  col += pp_bloom_karis_box(G, H, L, M) * 0.125f;

  col = pp_quadratic_threshold(col, srt.bl.threshold_params.x, srt.bl.threshold_params.yzw);
  imageStore(srt.out_img, coord, float4(max(col, float3(0.0f)), 1.0f));
}

[[compute, local_size(8, 8)]]
void bloom_blur_comp([[resource_table]] const BloomResources &srt,
                     [[global_invocation_id]] const uint3 gid)
{
  const int2 dst_size = srt.bl.size_params.xy;
  const int2 coord = int2(gid.xy);
  if (coord.x >= dst_size.x || coord.y >= dst_size.y) {
    return;
  }

  const float2 uv = (float2(coord) + 0.5f) / float2(dst_size);
  const bool horiz = srt.bl.extra_params.x > 0.5f;
  const float2 step_uv = horiz ? float2(srt.bl.filter_params.z * srt.bl.extra_params.z, 0.0f) :
                                 float2(0.0f, srt.bl.filter_params.w * srt.bl.extra_params.w);

  /* Unity HDRP 9-tap separable Gaussian */
  float3 c0 = textureLod(srt.in_tx, uv - step_uv * 4.0f, 0.0f).rgb;
  float3 c1 = textureLod(srt.in_tx, uv - step_uv * 3.0f, 0.0f).rgb;
  float3 c2 = textureLod(srt.in_tx, uv - step_uv * 2.0f, 0.0f).rgb;
  float3 c3 = textureLod(srt.in_tx, uv - step_uv * 1.0f, 0.0f).rgb;
  float3 c4 = textureLod(srt.in_tx, uv, 0.0f).rgb;
  float3 c5 = textureLod(srt.in_tx, uv + step_uv * 1.0f, 0.0f).rgb;
  float3 c6 = textureLod(srt.in_tx, uv + step_uv * 2.0f, 0.0f).rgb;
  float3 c7 = textureLod(srt.in_tx, uv + step_uv * 3.0f, 0.0f).rgb;
  float3 c8 = textureLod(srt.in_tx, uv + step_uv * 4.0f, 0.0f).rgb;

  float3 out_c = c4 * 0.2734375f + (c3 + c5) * 0.21875f + (c2 + c6) * 0.109375f +
                 (c1 + c7) * 0.03125f + (c0 + c8) * 0.00390625f;

  imageStore(srt.out_img, coord, float4(max(out_c, float3(0.0f)), 1.0f));
}

[[compute, local_size(8, 8)]]
void bloom_upsample_comp([[resource_table]] const BloomResources &srt,
                         [[global_invocation_id]] const uint3 gid)
{
  const int2 dst_size = srt.bl.size_params.xy;
  const int2 coord = int2(gid.xy);
  if (coord.x >= dst_size.x || coord.y >= dst_size.y) {
    return;
  }

  const float2 uv = (float2(coord) + 0.5f) / float2(dst_size);
  const float2 ts = float2(srt.bl.filter_params.z, srt.bl.filter_params.w);
  const float scatter = srt.bl.filter_params.y;

  float3 low = textureLod(srt.in_tx, uv + ts * float2(-1.0f, -1.0f), 0.0f).rgb * 1.0f +
               textureLod(srt.in_tx, uv + ts * float2(0.0f, -1.0f), 0.0f).rgb * 2.0f +
               textureLod(srt.in_tx, uv + ts * float2(1.0f, -1.0f), 0.0f).rgb * 1.0f +
               textureLod(srt.in_tx, uv + ts * float2(-1.0f, 0.0f), 0.0f).rgb * 2.0f +
               textureLod(srt.in_tx, uv, 0.0f).rgb * 4.0f +
               textureLod(srt.in_tx, uv + ts * float2(1.0f, 0.0f), 0.0f).rgb * 2.0f +
               textureLod(srt.in_tx, uv + ts * float2(-1.0f, 1.0f), 0.0f).rgb * 1.0f +
               textureLod(srt.in_tx, uv + ts * float2(0.0f, 1.0f), 0.0f).rgb * 2.0f +
               textureLod(srt.in_tx, uv + ts * float2(1.0f, 1.0f), 0.0f).rgb * 1.0f;
  low *= (1.0f / 16.0f);

  float3 high = textureLod(srt.high_mip_tx, uv, 0.0f).rgb;
  float3 out_c = mix(high, low, scatter);

  imageStore(srt.out_img, coord, float4(max(out_c, float3(0.0f)), 1.0f));
}

/* -------------------------------------------------------------------- */
/* 3. Screen Space Lens Flare (Unity HDRP port)                         */
/* -------------------------------------------------------------------- */

struct FlareResources {
  [[uniform(0)]] const PostProcessFlareData &lf;
  [[sampler(0)]] sampler2D in_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_img;
};

float2 pp_flare_scale_uv(float2 uv, float scale, bool invert, bool polar, float2 warped_scale)
{
  if (polar) {
    float inv_s = 1.0f / max(scale, 1e-4f);
    float2 p = float2(warped_scale.x * (2.0f * inv_s) * (uv.x - 0.5f),
                      warped_scale.y * (2.0f * inv_s) * (uv.y - 0.5f));
    float r = sqrt(max(dot(p, p), 0.0f)) / 1.41421356f;
    float a = (atan(p.x, p.y) + 3.14159265f) / 6.2831853f;
    return float2(1.0f - a, invert ? (1.0f - r) : r);
  }
  uv = (uv - 0.5f) / max(scale, 1e-4f) + 0.5f;
  if (invert) {
    uv = 1.0f - uv;
  }
  return uv;
}

float3 pp_flare_sample(const FlareResources &srt, float2 uv, float scale, bool polar)
{
  bool invert = scale < 0.0f;
  float sign_scale = (scale < 0.0f) ? -1.0f : 1.0f;
  float chroma_int = srt.lf.params3.y;
  bool use_ca = chroma_int > 1e-4f;

  float2 coords = 2.0f * uv - 1.0f;
  float2 end = uv - coords * dot(coords, coords) * chroma_int * 0.08f;
  float2 diff = end - uv;

  if (abs(scale - 1.0f) > 1e-4f || polar) {
    uv = pp_flare_scale_uv(uv, max(abs(scale), 0.05f), invert, polar, srt.lf.warped_scale.xy);
  }

  int ca_samples = use_ca ? clamp(srt.lf.size_samples.w, 3, 8) : 1;
  float2 delta = diff / float(ca_samples);

  float3 sum = float3(0.0f);
  float3 fsum = float3(0.0f);
  for (int i = 0; i < ca_samples; i++) {
    float2 suv = clamp(uv, float2(0.0f), float2(1.0f));
    float3 s = pp_safe_rgb(textureLod(srt.in_tx, suv, 0.0f).rgb);
    /* Fade cleanly near UV border to avoid stretched edge streaks. */
    float2 edge = smoothstep(float2(0.0f), float2(0.08f), uv) *
                  smoothstep(float2(0.0f), float2(0.08f), float2(1.0f) - uv);
    s *= edge.x * edge.y;
    s *= srt.lf.tint_color.rgb;
    float3 filt = use_ca ? pp_spectral_filter((float(i) + 0.5f) / float(ca_samples)) : float3(1.0f);
    sum += s * filt;
    fsum += filt;
    uv += sign_scale * delta;
  }
  return sum / max(fsum, float3(1e-4f));
}

[[compute, local_size(8, 8)]]
void lens_flare_comp([[resource_table]] const FlareResources &srt,
                     [[global_invocation_id]] const uint3 gid)
{
  const int2 dst_size = srt.lf.size_samples.xy;
  const int2 coord = int2(gid.xy);
  if (coord.x >= dst_size.x || coord.y >= dst_size.y) {
    return;
  }

  const float2 uv = (float2(coord) + 0.5f) / float2(dst_size);
  const float aspect = srt.lf.params3.z;
  float2 center_vec = uv - 0.5f;
  center_vec.x *= aspect;
  float dist = length(center_vec);
  float vig = mix(1.0f, smoothstep(0.0f, 0.55f, dist), srt.lf.params2.x);

  const int samples = clamp(srt.lf.size_samples.z, 1, 3);
  const float dimmer = srt.lf.params3.x;
  const float start_pos = srt.lf.params2.y;
  const float flare_scale = srt.lf.params2.z;
  const float first_int = srt.lf.params1.y;
  const float second_int = srt.lf.params1.z;
  const float warped_int = srt.lf.params1.w;

  float3 accum = float3(0.0f);
  float cur_dim = 1.0f;
  for (int i = 0; i < samples; i++) {
    float s = start_pos + float(i) * (flare_scale - 1.0f) * 0.5f;
    if (first_int > 1e-4f) {
      accum += pp_flare_sample(srt, uv, s, false) * (first_int * cur_dim * 0.1f);
    }
    if (second_int > 1e-4f) {
      accum += pp_flare_sample(srt, uv, -s, false) * (second_int * cur_dim * 0.1f);
    }
    if (warped_int > 1e-4f) {
      accum += pp_flare_sample(srt, uv, s * 1.15f, true) * (warped_int * cur_dim * 0.06f);
    }
    cur_dim *= dimmer;
  }
  accum *= vig;

  /* Directional streaks */
  const float streak_int = srt.lf.streak_params.x;
  if (streak_int > 1e-4f) {
    float streak_len = srt.lf.streak_params.y;
    float angle = srt.lf.streak_params.z * 0.0174532925f;
    float streak_thr = srt.lf.streak_params.w;
    float2 dir = float2(cos(angle), sin(angle));
    float3 st = float3(0.0f);
    float w_sum = 0.0f;
    const int taps = 12;
    for (int k = -taps; k <= taps; k++) {
      float f = float(k) / float(taps);
      float2 suv = uv + dir * (f * streak_len * 0.45f);
      if (suv.x >= 0.0f && suv.x <= 1.0f && suv.y >= 0.0f && suv.y <= 1.0f) {
        float3 sc = pp_safe_rgb(textureLod(srt.in_tx, suv, 0.0f).rgb);
        float l = pp_luma(sc);
        float mask = max(l - streak_thr, 0.0f) / max(l, 1e-4f);
        float w = exp(-abs(f) * 3.0f);
        st += sc * mask * w;
        w_sum += w;
      }
    }
    if (w_sum > 1e-4f) {
      accum += (st / w_sum) * srt.lf.tint_color.rgb * streak_int * 0.65f;
    }
  }

  imageStore(srt.out_img, coord, float4(max(accum * srt.lf.params1.x, float3(0.0f)), 1.0f));
}

/* -------------------------------------------------------------------- */
/* 4. UberPost (CA + Bloom + Flare + Vignette + Color Grading + TM)     */
/* -------------------------------------------------------------------- */

struct UberResources {
  [[uniform(0)]] const PostProcessUberData &u;
  [[sampler(0)]] sampler2D in_color_tx;
  [[sampler(1)]] sampler2D bloom_tx;
  [[sampler(2)]] sampler2D flare_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_color_img;
};

[[compute, local_size(8, 8)]]
void uber_comp([[resource_table]] const UberResources &srt,
               [[global_invocation_id]] const uint3 gid)
{
  const int2 img_size = srt.u.img_params.xy;
  const int2 coord = int2(gid.xy);
  if (coord.x >= img_size.x || coord.y >= img_size.y) {
    return;
  }

  const float2 uv = (float2(coord) + 0.5f) / float2(img_size);
  float4 color_rgba = texelFetch(srt.in_color_tx, coord, 0);
  float3 color = pp_safe_rgb(color_rgba.rgb);

  /* 1. Chromatic Aberration (Playdead / Unity HDRP: 1 = Radial, 2 = Horizontal-only) */
  if (srt.u.flags0.x != 0) {
    float ca_amount = srt.u.ca_bloom_params.x * 0.05f;
    float2 coords = 2.0f * uv - 1.0f;
    float2 diff = (srt.u.flags0.x == 2) ?
                      float2(-coords.x * (coords.x * coords.x) * ca_amount, 0.0f) :
                      (-coords * dot(coords, coords) * ca_amount);
    int max_samples = clamp(srt.u.img_params.z, 3, 24);
    int samples = clamp(int(length(float2(img_size) * diff * 0.5f)), 3, max_samples);
    float2 delta = diff / float(samples);
    float2 pos = uv;
    float3 sum = float3(0.0f);
    float3 fsum = float3(0.0f);
    for (int i = 0; i < samples; i++) {
      float t = (float(i) + 0.5f) / float(samples);
      float3 s = pp_safe_rgb(textureLod(srt.in_color_tx, clamp(pos, float2(0.0f), float2(1.0f)), 0.0f).rgb);
      float3 filt = pp_spectral_filter(t);
      sum += s * filt;
      fsum += filt;
      pos += delta;
    }
    color = sum / max(fsum, float3(1e-4f));
  }

  /* 2. Bloom composite (5 Unity HDRP blend modes) */
  if (srt.u.flags0.y != 0) {
    float3 bloom = pp_safe_rgb(textureLod(srt.bloom_tx, uv, 0.0f).rgb);
    float raw_int = srt.u.ca_bloom_params.y;
    float eff_int = clamp(raw_int, 0.0f, 1.0f);
    if (raw_int > 1.0f) {
      bloom *= raw_int;
    }
    float3 bloom_tinted = bloom * srt.u.bloom_tint.rgb;
    int blend_mode = srt.u.flags2.w;

    if (blend_mode == PP_BLOOM_ADDITIVE) {
      float3 thr = pp_quadratic_threshold(color, srt.u.bloom_tint.w, srt.u.bloom_curve.xyz);
      color = mix(color, max(color - thr, float3(0.0f)) + bloom_tinted, eff_int);
    }
    else {
      float3 blended = color;
      if (blend_mode == PP_BLOOM_SCREEN) {
        float3 c = clamp(color, 0.0f, 1.0f);
        float3 b = clamp(bloom_tinted, 0.0f, 1.0f);
        float3 s_ldr = 1.0f - (1.0f - c) * (1.0f - b);
        blended = s_ldr + max(float3(0.0f), color - 1.0f) + max(float3(0.0f), bloom_tinted - 1.0f);
      }
      else if (blend_mode == PP_BLOOM_SOFT_LIGHT) {
        float3 c = clamp(color, 0.0f, 1.0f);
        float3 b = clamp(bloom_tinted, 0.0f, 1.0f);
        float3 soft_lift = b * (sqrt(c) - c) + (b * b) * (1.0f - c) * 0.35f;
        float3 sl = c + max(soft_lift, float3(0.0f));
        blended = sl + max(float3(0.0f), color - 1.0f) + max(float3(0.0f), bloom_tinted - 1.0f);
      }
      else if (blend_mode == PP_BLOOM_LIGHTEN) {
        blended = max(color, bloom_tinted);
      }
      else if (blend_mode == PP_BLOOM_COLOR_DODGE) {
        float3 b = clamp(bloom_tinted, 0.0f, 1.0f);
        float3 cd = color / max(float3(1.0f) - b, float3(0.05f));
        blended = cd + max(float3(0.0f), bloom_tinted - 1.0f);
      }
      color = mix(color, blended, eff_int);
    }
  }

  /* 3. Screen Space Lens Flare composite */
  if (srt.u.flags0.z != 0) {
    float3 flare = pp_safe_rgb(textureLod(srt.flare_tx, uv, 0.0f).rgb);
    color += flare * srt.u.ca_bloom_params.z;
  }

  /* 4. Vignette (Unity HDRP Procedural) */
  if (srt.u.flags0.w != 0) {
    float2 d = abs(uv - srt.u.vig_params.xy) * (srt.u.vig_color_intensity.w * 3.0f);
    d.x *= srt.u.vig_extra.x;
    d = pow(clamp(d, 0.0f, 1.0f), float2(max(srt.u.vig_params.w, 1e-4f)));
    float vfactor = pow(clamp(1.0f - dot(d, d), 0.0f, 1.0f), max(srt.u.vig_params.z, 1e-4f));
    color *= mix(srt.u.vig_color_intensity.rgb, float3(1.0f), vfactor);
  }

  /* 5. Color Grading (exact Unity LutBuilder3D.compute order) */
  if (srt.u.flags1.x != 0) {
    color *= srt.u.ca_bloom_params.w; /* Post Exposure */
  }

  if (srt.u.flags1.y != 0) {
    /* White Balance (CAT02 LMS) */
    float3 lms = pp_linear_to_lms(color);
    lms *= srt.u.wb_lms.rgb;
    color = pp_lms_to_linear(lms);
  }

  if (srt.u.flags1.x != 0) {
    /* Contrast in LogC space around ACEScc midgray (0.4135884) */
    const float midgray = 0.4135884f;
    float3 clog = pp_linear_to_logc(max(color, float3(0.0f)));
    clog = (clog - midgray) * srt.u.vig_extra.y + midgray;
    color = pp_logc_to_linear(clog);
    /* Color Filter */
    color *= srt.u.color_filter.rgb;
    color = max(color, float3(0.0f));
  }

  if (srt.u.flags1.z != 0) {
    /* Split Toning (gamma 2.2 SoftLight) */
    float balance = srt.u.split_shadows.w;
    float3 cg = pow(max(color, float3(0.0f)), float3(1.0f / 2.2f));
    float l = clamp(pp_luma(clamp(cg, 0.0f, 1.0f)) + balance, 0.0f, 1.0f);
    float3 ss = mix(float3(0.5f), srt.u.split_shadows.rgb, 1.0f - l);
    float3 sh = mix(float3(0.5f), srt.u.split_highlights.rgb, l);
    cg = pp_soft_light(cg, ss);
    cg = pp_soft_light(cg, sh);
    color = pow(max(cg, float3(0.0f)), float3(2.2f));
  }

  if (srt.u.flags1.w != 0) {
    /* Shadows, Midtones, Highlights */
    float l = pp_luma(color);
    float sh_start = srt.u.smh_shadows.w;
    float sh_end = max(srt.u.smh_midtones.w, sh_start + 1e-4f);
    float hi_start = srt.u.smh_highlights.w;
    float hi_end = max(srt.u.smh_extra.x, hi_start + 1e-4f);
    float sf = 1.0f - smoothstep(sh_start, sh_end, l);
    float hf = smoothstep(hi_start, hi_end, l);
    float mf = 1.0f - sf - hf;
    color = color * srt.u.smh_shadows.rgb * sf +
            color * srt.u.smh_midtones.rgb * mf +
            color * srt.u.smh_highlights.rgb * hf;
  }

  if (srt.u.flags2.x != 0) {
    /* Lift, Gamma, Gain */
    color = color * srt.u.lgg_gain.rgb + srt.u.lgg_lift.rgb;
    color = sign(color) * pow(max(abs(color), float3(1e-6f)), srt.u.lgg_gamma.rgb);
    color = max(color, float3(0.0f));
  }

  if (srt.u.flags1.x != 0) {
    /* HSV Hue Shift + Global Saturation */
    if (abs(srt.u.vig_extra.z) > 1e-5f) {
      float3 hsv = pp_rgb_to_hsv(color);
      hsv.x = fract(hsv.x + srt.u.vig_extra.z + 1.0f);
      color = pp_hsv_to_rgb(hsv);
    }
    float l = pp_luma(color);
    color = max(float3(l) + srt.u.vig_extra.w * (color - float3(l)), float3(0.0f));
  }

  /* 6. Tonemapping */
  int tm_mode = srt.u.flags2.y;
  if (tm_mode == PP_TONEMAP_ACES) {
    color = pp_aces_tonemap(color, srt.u.flags2.z != 0);
  }
  else if (tm_mode == PP_TONEMAP_NEUTRAL || tm_mode == PP_TONEMAP_CUSTOM ||
           tm_mode == PP_TONEMAP_UNITY_BUILTIN || tm_mode == PP_TONEMAP_SOURCE_ENGINE ||
           tm_mode == PP_TONEMAP_DOOM_2016)
  {
    color = pp_hable_tonemap(color, srt.u);
  }

  imageStore(srt.out_color_img, coord, float4(pp_safe_rgb(color), color_rgba.a));
}

/* -------------------------------------------------------------------- */
/* 5. Sharpening Tools (Perceptual HDR Separable LCE + Anti-Ringing CAS)*/
/* -------------------------------------------------------------------- */

struct SharpenResources {
  [[uniform(0)]] const PostProcessSharpenData &sh;
  [[sampler(0)]] sampler2D in_color_tx;
  [[sampler(1)]] sampler2D blur_luma_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_color_img;
};

/* Exposure-invariant perceptual Log2-EV mapping:
 * The +0.02 pedestal acts as a natural shadow noise floor so near-black render
 * grain never looks like a multi-stop edge, while every real stop (2x brightness)
 * maps uniformly to +1.0 EV from shadows up to physical-sky HDR (100+ W/sr). */
float pp_luma_to_ev(float lum)
{
  return log2(max(lum, 0.0f) + 0.02f);
}

float pp_sample_ev_texel(const SharpenResources &srt, int2 coord, int2 max_coord)
{
  int2 c = clamp(coord, int2(0), max_coord);
  float3 rgb = pp_safe_rgb(texelFetch(srt.in_color_tx, c, 0).rgb);
  return pp_luma_to_ev(pp_luma(rgb));
}

float pp_sample_ev_uv(const SharpenResources &srt, float2 uv)
{
  float3 rgb = pp_safe_rgb(
      textureLod(srt.in_color_tx, clamp(uv, float2(0.0f), float2(1.0f)), 0.0f).rgb);
  return pp_luma_to_ev(pp_luma(rgb));
}

[[compute, local_size(8, 8)]]
void sharpen_comp([[resource_table]] const SharpenResources &srt,
                  [[global_invocation_id]] const uint3 gid)
{
  const int2 img_size = srt.sh.size_flags.xy;
  const int2 coord = int2(gid.xy);
  if (coord.x >= img_size.x || coord.y >= img_size.y) {
    return;
  }

  const int pass_mode = srt.sh.size_flags.z;
  const float2 ts = 1.0f / float2(img_size);
  const float2 uv = (float2(coord) + 0.5f) * ts;

  /* Pass 1 & 2: Half-res 13-tap separable optical Gaussian blur in Log2-EV space.
   * Eliminates sparse-grid ringing/ghosting at all radii and resolutions (720p..8K). */
  if (pass_mode == 1 || pass_mode == 2) {
    const float half_r = max(srt.sh.params.x, 0.5f);
    const float step_px = max(half_r / 5.0f, 1.0f);
    const float sigma = max(half_r * 0.55f, 0.75f);
    const float inv_2sigma2 = 0.5f / (sigma * sigma);
    const float2 dir = (pass_mode == 1) ? float2(ts.x * step_px, 0.0f) :
                                          float2(0.0f, ts.y * step_px);

    float sum = 0.0f;
    float wsum = 0.0f;
    for (int k = -6; k <= 6; k++) {
      float dk = float(k) * step_px;
      float wt = exp(-(dk * dk) * inv_2sigma2);
      float2 suv = clamp(uv + dir * float(k), float2(0.0f), float2(1.0f));
      float val;
      if (pass_mode == 1) {
        val = pp_luma_to_ev(pp_luma(pp_safe_rgb(textureLod(srt.in_color_tx, suv, 0.0f).rgb)));
      }
      else {
        val = textureLod(srt.in_color_tx, suv, 0.0f).r;
      }
      sum += val * wt;
      wsum += wt;
    }
    float blurred = sum / max(wsum, 1e-6f);
    imageStore(srt.out_color_img, coord, float4(blurred, blurred, blurred, 1.0f));
    return;
  }

  /* Pass 0: Full-res combined Photographic LCE + Exposure-Invariant Anti-Ringing CAS. */
  const int flags = srt.sh.size_flags.w;
  const bool do_lce = (flags & 1) != 0;
  const bool do_cas = (flags & 2) != 0;

  const float4 src = texelFetch(srt.in_color_tx, coord, 0);
  const float3 src_rgb = pp_safe_rgb(src.rgb);
  const float lum_c = pp_luma(src_rgb);
  const float ev_c = pp_luma_to_ev(lum_c);

  float delta_ev = 0.0f;

  /* A. Local Contrast Enhancement (optical Gaussian clarity in EV stops, zero halos) */
  if (do_lce) {
    const float ev_blur = textureLod(srt.blur_luma_tx, uv, 0.0f).r;
    const float detail = ev_c - ev_blur;
    const float abs_d = abs(detail);

    /* Noise coring (<0.04 EV ignored) + silhouette halo limiter (>1.2 EV damped). */
    const float noise_gate = smoothstep(0.03f, 0.14f, abs_d);
    const float halo_limiter = 1.0f / (1.0f + (abs_d * 1.35f) * (abs_d * 1.35f));

    float lce_ev = detail * (srt.sh.params.x * 0.55f) * noise_gate * halo_limiter;
    delta_ev += clamp(lce_ev, -0.45f, 0.45f);
  }

  /* B. Contrast-Adaptive Sharpening (CAS + FSR-RCAS Anti-Ringing in Log2-EV space) */
  if (do_cas) {
    const float intensity = clamp(srt.sh.params.z, 0.0f, 1.0f);
    const float req_rad = max(srt.sh.params.w, 0.35f);
    /* Never skip adjacent pixels (>1.45 px causes double-edge ghosting at 4K!). */
    const float cas_step = clamp(req_rad, 0.35f, 1.45f);
    const bool exact_1px = abs(cas_step - 1.0f) < 0.02f;

    float la, lb, lc, ld, le, lf, lg, lh, li;
    le = ev_c;
    if (exact_1px) {
      const int2 max_c = img_size - int2(1);
      la = pp_sample_ev_texel(srt, coord + int2(-1, -1), max_c);
      lb = pp_sample_ev_texel(srt, coord + int2(0, -1), max_c);
      lc = pp_sample_ev_texel(srt, coord + int2(1, -1), max_c);
      ld = pp_sample_ev_texel(srt, coord + int2(-1, 0), max_c);
      lf = pp_sample_ev_texel(srt, coord + int2(1, 0), max_c);
      lg = pp_sample_ev_texel(srt, coord + int2(-1, 1), max_c);
      lh = pp_sample_ev_texel(srt, coord + int2(0, 1), max_c);
      li = pp_sample_ev_texel(srt, coord + int2(1, 1), max_c);
    }
    else {
      const float2 s_uv = ts * cas_step;
      la = pp_sample_ev_uv(srt, uv + float2(-s_uv.x, -s_uv.y));
      lb = pp_sample_ev_uv(srt, uv + float2(0.0f, -s_uv.y));
      lc = pp_sample_ev_uv(srt, uv + float2(s_uv.x, -s_uv.y));
      ld = pp_sample_ev_uv(srt, uv + float2(-s_uv.x, 0.0f));
      lf = pp_sample_ev_uv(srt, uv + float2(s_uv.x, 0.0f));
      lg = pp_sample_ev_uv(srt, uv + float2(-s_uv.x, s_uv.y));
      lh = pp_sample_ev_uv(srt, uv + float2(0.0f, s_uv.y));
      li = pp_sample_ev_uv(srt, uv + float2(s_uv.x, s_uv.y));
    }

    const float mn_cross = min(min(min(lb, ld), min(lf, lh)), le);
    const float mx_cross = max(max(max(lb, ld), max(lf, lh)), le);
    const float mn_box = min(mn_cross, min(min(la, lc), min(lg, li)));
    const float mx_box = max(mx_cross, max(max(la, lc), max(lg, li)));

    /* Soft local contrast in EV stops (exposure-invariant across all HDR ranges). */
    const float range_cross = mx_cross - mn_cross;
    const float range_soft = 0.5f * (range_cross + (mx_box - mn_box));

    /* Noise coring (smooth gradients/skies/dark noise untouched) +
     * true contrast-adaptive attenuation (sharpens soft detail, spares harsh edges). */
    const float noise_gate = smoothstep(0.03f, 0.14f, range_cross);
    const float contrast_adapt = 1.0f / (1.0f + (range_soft * 0.65f) * (range_soft * 0.65f));

    /* Smooth linear 0..1 intensity (zero sudden jump at low slider values). */
    const float peak = -0.18f * intensity;
    const float w = peak * noise_gate * contrast_adapt;

    float ev_cas = ((lb + ld + lf + lh) * w + le) / (1.0f + 4.0f * w);

    /* Strict RCAS-style anti-ringing neighborhood clamp: physically prevents halos. */
    const float margin = min(range_cross * 0.05f, 0.08f) * intensity;
    ev_cas = clamp(ev_cas, mn_cross - margin, mx_cross + margin);

    delta_ev += (ev_cas - le);
  }

  /* Hue-preserving multiplicative reconstruction: ratio = 2^delta_ev,
   * zero chroma fringing, zero singularity on pure black or bright HDR. */
  float3 out_c = src_rgb;
  if (abs(delta_ev) > 1e-5f) {
    const float ratio = exp2(clamp(delta_ev, -0.75f, 0.75f));
    out_c = src_rgb * ratio;
  }

  imageStore(srt.out_color_img, coord, float4(pp_safe_rgb(out_c), src.a));
}

/* -------------------------------------------------------------------- */
/* 6. Film Grain (Unity HDRP FinalPass port)                            */
/* -------------------------------------------------------------------- */

struct FilmGrainResources {
  [[uniform(0)]] const PostProcessFilmGrainData &fg;
  [[sampler(0)]] sampler2D in_color_tx;
  [[sampler(1)]] sampler2D grain_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_color_img;
};

[[compute, local_size(8, 8)]]
void film_grain_comp([[resource_table]] const FilmGrainResources &srt,
                     [[global_invocation_id]] const uint3 gid)
{
  const int2 img_size = srt.fg.size_flags.xy;
  const int2 coord = int2(gid.xy);
  if (coord.x >= img_size.x || coord.y >= img_size.y) {
    return;
  }

  const float2 uv = (float2(coord) + 0.5f) / float2(img_size);
  float4 src = texelFetch(srt.in_color_tx, coord, 0);
  float3 color = max(pp_safe_rgb(src.rgb), float3(0.0f));

  /* Exact Unity HDRP FinalPass.shader formula:
   * grain in [0;1] with neutral at 0.5 -> remap to [-1;1].
   * Preset PNGs are RGB grayscale (R == G == B) loaded as raw UNORM bytes. */
  float2 grain_uv = uv * srt.fg.tex_params.xy + srt.fg.tex_params.zw;
  float grain = textureLod(srt.grain_tx, grain_uv, 0.0f).r;
  grain = (grain - 0.5f) * 2.0f;

  /* Luminance noisiness response curve (higher response -> less grain in highlights). */
  float lum = pp_luma(color);
  lum = 1.0f - sqrt(clamp(lum, 0.0f, 1.0f));
  lum = mix(1.0f, lum, srt.fg.grain_params.y);

  color = max(color + color * grain * srt.fg.grain_params.x * lum, float3(0.0f));

  imageStore(srt.out_color_img, coord, float4(pp_safe_rgb(color), src.a));
}

}  // namespace draw::post_process

PipelineCompute draw_pp_local_exp_build(draw::post_process::local_exp_build_comp);
PipelineCompute draw_pp_local_exp_blur_x(draw::post_process::local_exp_blur_x_comp);
PipelineCompute draw_pp_local_exp_blur_y(draw::post_process::local_exp_blur_y_comp);
PipelineCompute draw_pp_local_exp_blur_z(draw::post_process::local_exp_blur_z_comp);
PipelineCompute draw_pp_local_exp_apply(draw::post_process::local_exp_apply_comp);
PipelineCompute draw_pp_bloom_prefilter(draw::post_process::bloom_prefilter_comp);
PipelineCompute draw_pp_bloom_blur(draw::post_process::bloom_blur_comp);
PipelineCompute draw_pp_bloom_upsample(draw::post_process::bloom_upsample_comp);
PipelineCompute draw_pp_lens_flare(draw::post_process::lens_flare_comp);
PipelineCompute draw_pp_uber(draw::post_process::uber_comp);
PipelineCompute draw_pp_sharpen(draw::post_process::sharpen_comp);
PipelineCompute draw_pp_film_grain(draw::post_process::film_grain_comp);
