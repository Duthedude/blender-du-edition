/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup draw
 *
 * Shared code between host C++ and BSL compute shaders for Unity HDRP Post-Processing.
 */

#pragma once

#include "GPU_shader_shared_utils.hh"

#ifndef GPU_SHADER
namespace blender::draw::post_process {
#endif

#define PP_GROUP_SIZE 8
#define PP_LOCAL_EXP_GRID_DEPTH 32
#define PP_LOCAL_EXP_TILE_SIZE 32

#define PP_TONEMAP_NONE 0
#define PP_TONEMAP_NEUTRAL 1
#define PP_TONEMAP_ACES 2
#define PP_TONEMAP_CUSTOM 3
#define PP_TONEMAP_UNITY_BUILTIN 4
#define PP_TONEMAP_SOURCE_ENGINE 5
#define PP_TONEMAP_DOOM_2016 6

#define PP_BLOOM_ADDITIVE 0
#define PP_BLOOM_SCREEN 1
#define PP_BLOOM_SOFT_LIGHT 2
#define PP_BLOOM_LIGHTEN 3
#define PP_BLOOM_COLOR_DODGE 4

struct [[host_shared]] PostProcessLocalExpData {
  /* xy: viewport width/height, zw: 1/width, 1/height */
  float4 viewport_size;
  /* xyz: gridW, gridH, gridD, w: unused */
  float4 grid_size;
  /* x: highlightContrast, y: shadowContrast, z: detailStrength, w: blurredLumBlend */
  float4 params0;
  /* x: middleGreyBias (EV), y: maxEV, z: unused, w: unused */
  float4 params1;
};

struct [[host_shared]] PostProcessBloomData {
  /* xy: dst size, zw: src size */
  int4 size_params;
  /* x: threshold, y: knee (threshold - knee), z: knee * 2, w: 0.25 / knee */
  float4 threshold_params;
  /* x: clamp_max, y: scatter, z: step_x, w: step_y */
  float4 filter_params;
  /* x: is_horizontal (0/1), y: high_quality (0/1), z: anamorphic_x, w: anamorphic_y */
  float4 extra_params;
};

struct [[host_shared]] PostProcessFlareData {
  /* xy: dst size, z: samples, w: chroma_samples */
  int4 size_samples;
  /* x: intensity, y: first_flare, z: secondary_flare, w: warped_flare */
  float4 params1;
  /* x: vignette_effect, y: starting_position, z: scale, w: bloom_threshold */
  float4 params2;
  /* x: sample_dimmer, y: chroma_intensity, z: aspect_ratio, w: unused */
  float4 params3;
  /* x: streaks_intensity, y: streaks_length, z: streaks_orientation, w: streaks_threshold */
  float4 streak_params;
  /* xy: warped_scale, zw: unused */
  float4 warped_scale;
  /* xyz: tint_color, w: 1.0 */
  float4 tint_color;
};

struct [[host_shared]] PostProcessUberData {
  /* x: enable_ca, y: enable_bloom, z: enable_flare, w: enable_vignette */
  int4 flags0;
  /* x: enable_color_adj, y: enable_wb, z: enable_split_toning, w: enable_smh */
  int4 flags1;
  /* x: enable_lgg, y: tm_mode, z: tm_use_full_aces, w: bloom_blend_mode */
  int4 flags2;
  /* xy: img_size, z: ca_max_samples, w: enable_lut_grading */
  int4 img_params;
  /* x: ca_intensity, y: bloom_intensity, z: flare_intensity, w: post_exposure_mul */
  float4 ca_bloom_params;
  /* xyz: bloom_tint, w: bloom_threshold */
  float4 bloom_tint;
  /* x: threshold - knee, y: knee * 2, z: 0.25 / knee, w: unused */
  float4 bloom_curve;
  /* xyz: vignette_color, w: intensity */
  float4 vig_color_intensity;
  /* xy: center, z: smoothness, w: roundness */
  float4 vig_params;
  /* x: rounded_aspect, y: contrast, z: hue_shift_norm, w: saturation */
  float4 vig_extra;
  /* xyz: linear_filter, w: unused */
  float4 color_filter;
  /* xyz: lms_coeffs, w: unused */
  float4 wb_lms;
  /* xyz: shadows_srgb, w: balance (-1..1) */
  float4 split_shadows;
  /* xyz: highlights_srgb, w: unused */
  float4 split_highlights;
  /* xyz: shadows, w: shadows_start */
  float4 smh_shadows;
  /* xyz: midtones, w: shadows_end */
  float4 smh_midtones;
  /* xyz: highlights, w: highlights_start */
  float4 smh_highlights;
  /* x: highlights_end, yzw: unused */
  float4 smh_extra;
  /* xyz: lift, w: unused */
  float4 lgg_lift;
  /* xyz: gamma, w: unused */
  float4 lgg_gamma;
  /* xyz: gain, w: unused */
  float4 lgg_gain;
  /* x: invW, y: x0, z: x1, w: gamma */
  float4 hable_curve;
  /* x: offsetX, y: offsetY, z: scaleX, w: scaleY */
  float4 hable_toe_a;
  /* x: lnA, y: B, zw: unused */
  float4 hable_toe_b;
  float4 hable_mid_a;
  float4 hable_mid_b;
  float4 hable_sho_a;
  float4 hable_sho_b;
};

struct [[host_shared]] PostProcessSharpenData {
  /* xy: target img_size, z: pass_mode (0=combine, 1=lce_blur_x, 2=lce_blur_y),
   * w: combine flags (bit0=enable_lce, bit1=enable_cas). */
  int4 size_flags;
  /* Combine: x: lce_strength, y: lce_radius_px, z: cas_intensity, w: cas_radius_px.
   * Blur X/Y: x: half_res_radius_px, yzw: unused. */
  float4 params;
};

#define PP_FILM_GRAIN_THIN1 0
#define PP_FILM_GRAIN_THIN2 1
#define PP_FILM_GRAIN_MEDIUM1 2
#define PP_FILM_GRAIN_MEDIUM2 3
#define PP_FILM_GRAIN_MEDIUM3 4
#define PP_FILM_GRAIN_MEDIUM4 5
#define PP_FILM_GRAIN_MEDIUM5 6
#define PP_FILM_GRAIN_MEDIUM6 7
#define PP_FILM_GRAIN_LARGE01 8
#define PP_FILM_GRAIN_LARGE02 9
#define PP_FILM_GRAIN_CUSTOM 10

struct [[host_shared]] PostProcessFilmGrainData {
  /* xy: img_size, z: is_hdr_input (unused/reserved), w: unused */
  int4 size_flags;
  /* x: intensity * 4.0, y: response, zw: unused */
  float4 grain_params;
  /* xy: uv_scale, zw: frame_offset */
  float4 tex_params;
};

#ifndef GPU_SHADER
}  // namespace blender::draw::post_process
#endif
