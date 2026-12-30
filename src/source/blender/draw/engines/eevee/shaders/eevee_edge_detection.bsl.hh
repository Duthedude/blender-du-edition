/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Screen-space Roberts-Cross / Sobel / Scharr Edge Detection Outline compute shader for EEVEE.
 * Ported faithfully from Unity EdgeDetectionRobertsCross.shader (core outline features only:
 * silhouette depth edges, crease normal edges, view-angle comp, sky boundary, softness,
 * distance fade, jitter/cutout, Overlay/Multiply/Replace blend).
 */

#pragma once

#include "draw_view.bsl.hh"
#include "eevee_closure.bsl.hh"
#include "eevee_defines.hh"
#include "eevee_edge_detection_shared.hh"
#include "eevee_gbuffer_read.bsl.hh"
#include "eevee_light_data.bsl.hh"
#include "eevee_light_lib.bsl.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "eevee_shadow.bsl.hh"
#include "eevee_shadow_tracing.bsl.hh"
#include "gpu_shader_math_vector_safe.bsl.hh"
#include "gpu_shader_shared_exponent.bsl.hh"
#include "gpu_shader_utildefines.bsl.hh"

namespace eevee::edge_detection {

/* Strictly avoid reserved EEVEE sampler slots 2..7 (Util/HiZ/Shadow/Probes) and 17..19 (GBuffer). */
struct CaptureResources {
  [[uniform(0)]] const EdgeDetectionData &ed;
  [[sampler(0)]] sampler2DDepth depth_tx;
  [[sampler(1)]] sampler2D prepass_normal_tx;
  [[sampler(8)]] usampler2DArray direct_radiance_txs;
  [[sampler(9)]] sampler2D ext_ao_tx;
  [[sampler(10)]] sampler2D rt_shadow_tx;
  [[sampler(11)]] sampler2D rtdi_diff_tx;
  [[storage(11, read)]] const int4 (&rts_primary_light_buf)[];
  /* RGBA16F: r = ao_vis, g = shade_factor (albedo-free), b = cast_vis, a = lin_z */
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_raw_ao_shd_img;
};

struct FilterResources {
  [[uniform(0)]] const EdgeDetectionData &ed;
  [[sampler(0)]] sampler2D raw_ao_shd_tx;
  [[sampler(1)]] sampler2D prepass_normal_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_ao_shd_img;
};

struct Resources {
  [[uniform(0)]] const EdgeDetectionData &ed;
  [[sampler(1)]] sampler2DDepth depth_tx;
  [[sampler(2)]] sampler2D prepass_normal_tx;
  [[sampler(3)]] usampler2DArray opq_header_tx;
  [[sampler(4)]] sampler2DArray opq_normal_tx;
  [[sampler(5)]] sampler2D decal_albedo_tx;
  [[sampler(6)]] sampler2D ao_shadow_tx;
  [[image(0, read_write, SFLOAT_16_16_16_16)]] image2D color_img;
};

int2 clamp_coord(int2 c, int2 screen_size)
{
  return clamp(c, int2(0, 0), screen_size - int2(1));
}

float hash21(float2 p)
{
  p = fract(p * float2(123.34f, 456.21f));
  p += dot(p, p + 45.32f);
  return fract(p.x * p.y);
}

float noise2d(float2 uv)
{
  float2 i = floor(uv);
  float2 f = fract(uv);
  f = f * f * (3.0f - 2.0f * f);
  float a = hash21(i);
  float b = hash21(i + float2(1.0f, 0.0f));
  float c = hash21(i + float2(0.0f, 1.0f));
  float d = hash21(i + float2(1.0f, 1.0f));
  return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}

float load_depth_std(const Resources &srt, int2 c, int2 screen_size)
{
  return reverse_z::read(texelFetch(srt.depth_tx, clamp_coord(c, screen_size), 0).r);
}

bool is_sky_depth(float d_std)
{
  return d_std >= 0.999999f;
}

float load_lin_depth(const Resources &srt, const ViewMatrices &view, int2 c, int2 screen_size, float2 inv_size)
{
  int2 cc = clamp_coord(c, screen_size);
  float d = load_depth_std(srt, cc, screen_size);
  if (is_sky_depth(d)) {
    return 1e5f;
  }
  float2 uv = (float2(cc) + 0.5f) * inv_size;
  float3 vp = view.point_screen_to_view(float3(uv, d));
  return max(-vp.z, 0.001f);
}

float3 load_norm(const Resources &srt, const ::gbuffer::Reader &gbuf_reader, int2 c, int2 screen_size)
{
  int2 cc = clamp_coord(c, screen_size);
  if (is_sky_depth(load_depth_std(srt, cc, screen_size))) {
    return float3(0.0f, 0.0f, 1.0f);
  }
  /* Prefer GBuffer shading normal so Normal Maps / Bump / Bevel / Decals produce crease outlines.
   * Fall back to opaque GBuffer snapshot when a refraction layer cleared header_tx. */
  const ::gbuffer::Header hdr = gbuf_reader.read_header(cc);
  if (!hdr.is_empty()) {
    return safe_normalize(gbuf_reader.read_normal(cc));
  }
  if (texelFetch(srt.opq_header_tx, int3(cc, 0), 0).r != 0u) {
    return safe_normalize(::gbuffer::normal_unpack(texelFetch(srt.opq_normal_tx, int3(cc, 0), 0).rg));
  }
  float3 raw = texelFetch(srt.prepass_normal_tx, cc, 0).rgb;
  if (dot(raw, raw) > 1e-4f) {
    return safe_normalize(raw * 2.0f - 1.0f);
  }
  return float3(0.0f, 0.0f, 1.0f);
}

float sample_lin_depth_filtered(const Resources &srt, const ViewMatrices &view, float2 p, int2 screen_size, float2 inv_size)
{
  float2 f = floor(p);
  float2 t = p - f;
  int2 c = int2(f);
  float d00 = load_lin_depth(srt, view, c, screen_size, inv_size);
  float d10 = load_lin_depth(srt, view, c + int2(1, 0), screen_size, inv_size);
  float d01 = load_lin_depth(srt, view, c + int2(0, 1), screen_size, inv_size);
  float d11 = load_lin_depth(srt, view, c + int2(1, 1), screen_size, inv_size);
  return mix(mix(d00, d10, t.x), mix(d01, d11, t.x), t.y);
}

float3 sample_norm_filtered(const Resources &srt, const ::gbuffer::Reader &gbuf_reader, float2 p, int2 screen_size)
{
  float2 f = floor(p);
  float2 t = p - f;
  int2 c = int2(f);
  float3 n00 = load_norm(srt, gbuf_reader, c, screen_size);
  float3 n10 = load_norm(srt, gbuf_reader, c + int2(1, 0), screen_size);
  float3 n01 = load_norm(srt, gbuf_reader, c + int2(0, 1), screen_size);
  float3 n11 = load_norm(srt, gbuf_reader, c + int2(1, 1), screen_size);
  return safe_normalize(mix(mix(n00, n10, t.x), mix(n01, n11, t.x), t.y));
}

float compute_fade(float ld, float fade_start, float fade_end)
{
  return 1.0f - clamp((ld - fade_start) / max(fade_end - fade_start, 0.001f), 0.0f, 1.0f);
}

float distance_fade(const Resources &srt,
                    const ViewMatrices &view,
                    int2 c,
                    int2 screen_size,
                    float2 inv_size,
                    float contour_thick,
                    float res_scale,
                    float fade_start,
                    float fade_end)
{
  float d0 = load_depth_std(srt, c, screen_size);
  if (!is_sky_depth(d0)) {
    return compute_fade(load_lin_depth(srt, view, c, screen_size, inv_size), fade_start, fade_end);
  }
  int s = max(int(round(contour_thick * res_scale)), 1);
  float md = 1e10f;
  int2 offs[4] = {int2(-s, 0), int2(s, 0), int2(0, -s), int2(0, s)};
  for (int i = 0; i < 4; i++) [[unroll]] {
    int2 nc = c + offs[i];
    if (!is_sky_depth(load_depth_std(srt, nc, screen_size))) {
      md = min(md, load_lin_depth(srt, view, nc, screen_size, inv_size));
    }
  }
  if (md < 1e9f) {
    return compute_fade(md, fade_start, fade_end);
  }
  return 1.0f;
}

float sky_boundary(const Resources &srt, int2 pc, int2 screen_size, float sky_thick)
{
  if (sky_thick < 0.01f) {
    return 0.0f;
  }
  int s0 = max(int(round(sky_thick)), 1);
  float sky0 = is_sky_depth(load_depth_std(srt, pc, screen_size)) ? 1.0f : 0.0f;
  float skyL = is_sky_depth(load_depth_std(srt, pc + int2(-s0, 0), screen_size)) ? 1.0f : 0.0f;
  float skyR = is_sky_depth(load_depth_std(srt, pc + int2(s0, 0), screen_size)) ? 1.0f : 0.0f;
  float skyT = is_sky_depth(load_depth_std(srt, pc + int2(0, -s0), screen_size)) ? 1.0f : 0.0f;
  float skyB = is_sky_depth(load_depth_std(srt, pc + int2(0, s0), screen_size)) ? 1.0f : 0.0f;

  float eL = max(0.0f, sky0 - skyL);
  float eR = max(0.0f, sky0 - skyR);
  float eT = max(0.0f, sky0 - skyT);
  float eB = max(0.0f, sky0 - skyB);
  return sqrt(eL * eL + eR * eR + eT * eT + eB * eB);
}

float evaluate_depth_edge(const Resources &srt,
                          const ViewMatrices &view,
                          float2 center,
                          float thickness,
                          bool use_filtered,
                          int kernel_type,
                          int2 screen_size,
                          float2 inv_size)
{
  int2 ci = int2(center);
  float d0 = use_filtered ? sample_lin_depth_filtered(srt, view, center, screen_size, inv_size) :
                            load_lin_depth(srt, view, ci, screen_size, inv_size);
  float ref_d = max(d0, 0.001f);

  if (kernel_type == EDGE_DETECTION_KERNEL_ROBERTS) {
    int si = max(int(round(thickness)), 1);
    float dL = use_filtered ?
                   sample_lin_depth_filtered(srt, view, center + float2(-thickness, 0.0f), screen_size, inv_size) :
                   load_lin_depth(srt, view, ci + int2(-si, 0), screen_size, inv_size);
    float dR = use_filtered ?
                   sample_lin_depth_filtered(srt, view, center + float2(thickness, 0.0f), screen_size, inv_size) :
                   load_lin_depth(srt, view, ci + int2(si, 0), screen_size, inv_size);
    float dT = use_filtered ?
                   sample_lin_depth_filtered(srt, view, center + float2(0.0f, -thickness), screen_size, inv_size) :
                   load_lin_depth(srt, view, ci + int2(0, -si), screen_size, inv_size);
    float dB = use_filtered ?
                   sample_lin_depth_filtered(srt, view, center + float2(0.0f, thickness), screen_size, inv_size) :
                   load_lin_depth(srt, view, ci + int2(0, si), screen_size, inv_size);

    float eL = max(0.0f, d0 - dL) / ref_d;
    float eR = max(0.0f, d0 - dR) / ref_d;
    float eT = max(0.0f, d0 - dT) / ref_d;
    float eB = max(0.0f, d0 - dB) / ref_d;
    return sqrt(eL * eL + eR * eR + eT * eT + eB * eB) * 2.0f;
  }

  float s = thickness;
  int si = max(int(round(s)), 1);
  float d_TL = use_filtered ? sample_lin_depth_filtered(srt, view, center + float2(-s, -s), screen_size, inv_size) :
                              load_lin_depth(srt, view, ci + int2(-si, -si), screen_size, inv_size);
  float d_TC = use_filtered ? sample_lin_depth_filtered(srt, view, center + float2(0.0f, -s), screen_size, inv_size) :
                              load_lin_depth(srt, view, ci + int2(0, -si), screen_size, inv_size);
  float d_TR = use_filtered ? sample_lin_depth_filtered(srt, view, center + float2(s, -s), screen_size, inv_size) :
                              load_lin_depth(srt, view, ci + int2(si, -si), screen_size, inv_size);
  float d_ML = use_filtered ? sample_lin_depth_filtered(srt, view, center + float2(-s, 0.0f), screen_size, inv_size) :
                              load_lin_depth(srt, view, ci + int2(-si, 0), screen_size, inv_size);
  float d_MR = use_filtered ? sample_lin_depth_filtered(srt, view, center + float2(s, 0.0f), screen_size, inv_size) :
                              load_lin_depth(srt, view, ci + int2(si, 0), screen_size, inv_size);
  float d_BL = use_filtered ? sample_lin_depth_filtered(srt, view, center + float2(-s, s), screen_size, inv_size) :
                              load_lin_depth(srt, view, ci + int2(-si, si), screen_size, inv_size);
  float d_BC = use_filtered ? sample_lin_depth_filtered(srt, view, center + float2(0.0f, s), screen_size, inv_size) :
                              load_lin_depth(srt, view, ci + int2(0, si), screen_size, inv_size);
  float d_BR = use_filtered ? sample_lin_depth_filtered(srt, view, center + float2(s, s), screen_size, inv_size) :
                              load_lin_depth(srt, view, ci + int2(si, si), screen_size, inv_size);

  float gx, gy;
  if (kernel_type == EDGE_DETECTION_KERNEL_SOBEL) {
    gx = ((d_TR - d_TL) + 2.0f * (d_MR - d_ML) + (d_BR - d_BL)) / (4.0f * ref_d);
    gy = ((d_BL - d_TL) + 2.0f * (d_BC - d_TC) + (d_BR - d_TR)) / (4.0f * ref_d);
  }
  else {
    gx = (3.0f * (d_TR - d_TL) + 10.0f * (d_MR - d_ML) + 3.0f * (d_BR - d_BL)) / (32.0f * ref_d);
    gy = (3.0f * (d_BL - d_TL) + 10.0f * (d_BC - d_TC) + 3.0f * (d_BR - d_TR)) / (32.0f * ref_d);
  }
  return sqrt(gx * gx + gy * gy) * 2.0f;
}

float evaluate_normal_edge(const Resources &srt,
                           const ::gbuffer::Reader &gbuf_reader,
                           float2 center,
                           float thickness,
                           bool use_filtered,
                           int kernel_type,
                           int2 screen_size)
{
  int2 ci = int2(center);
  if (kernel_type == EDGE_DETECTION_KERNEL_ROBERTS) {
    int si = max(int(round(thickness)), 1);
    float3 nL = use_filtered ? sample_norm_filtered(srt, gbuf_reader, center + float2(-thickness, 0.0f), screen_size) :
                               load_norm(srt, gbuf_reader, ci + int2(-si, 0), screen_size);
    float3 nR = use_filtered ? sample_norm_filtered(srt, gbuf_reader, center + float2(thickness, 0.0f), screen_size) :
                               load_norm(srt, gbuf_reader, ci + int2(si, 0), screen_size);
    float3 nT = use_filtered ? sample_norm_filtered(srt, gbuf_reader, center + float2(0.0f, -thickness), screen_size) :
                               load_norm(srt, gbuf_reader, ci + int2(0, -si), screen_size);
    float3 nB = use_filtered ? sample_norm_filtered(srt, gbuf_reader, center + float2(0.0f, thickness), screen_size) :
                               load_norm(srt, gbuf_reader, ci + int2(0, si), screen_size);

    float3 ngx = nR - nL;
    float3 ngy = nB - nT;
    return sqrt(dot(ngx, ngx) + dot(ngy, ngy));
  }

  float s = thickness;
  int si = max(int(round(s)), 1);
  float3 n_TL = use_filtered ? sample_norm_filtered(srt, gbuf_reader, center + float2(-s, -s), screen_size) :
                               load_norm(srt, gbuf_reader, ci + int2(-si, -si), screen_size);
  float3 n_TC = use_filtered ? sample_norm_filtered(srt, gbuf_reader, center + float2(0.0f, -s), screen_size) :
                               load_norm(srt, gbuf_reader, ci + int2(0, -si), screen_size);
  float3 n_TR = use_filtered ? sample_norm_filtered(srt, gbuf_reader, center + float2(s, -s), screen_size) :
                               load_norm(srt, gbuf_reader, ci + int2(si, -si), screen_size);
  float3 n_ML = use_filtered ? sample_norm_filtered(srt, gbuf_reader, center + float2(-s, 0.0f), screen_size) :
                               load_norm(srt, gbuf_reader, ci + int2(-si, 0), screen_size);
  float3 n_MR = use_filtered ? sample_norm_filtered(srt, gbuf_reader, center + float2(s, 0.0f), screen_size) :
                               load_norm(srt, gbuf_reader, ci + int2(si, 0), screen_size);
  float3 n_BL = use_filtered ? sample_norm_filtered(srt, gbuf_reader, center + float2(-s, s), screen_size) :
                               load_norm(srt, gbuf_reader, ci + int2(-si, si), screen_size);
  float3 n_BC = use_filtered ? sample_norm_filtered(srt, gbuf_reader, center + float2(0.0f, s), screen_size) :
                               load_norm(srt, gbuf_reader, ci + int2(0, si), screen_size);
  float3 n_BR = use_filtered ? sample_norm_filtered(srt, gbuf_reader, center + float2(s, s), screen_size) :
                               load_norm(srt, gbuf_reader, ci + int2(si, si), screen_size);

  float3 ngx, ngy;
  if (kernel_type == EDGE_DETECTION_KERNEL_SOBEL) {
    ngx = ((n_TR - n_TL) + 2.0f * (n_MR - n_ML) + (n_BR - n_BL)) * 0.25f;
    ngy = ((n_BL - n_TL) + 2.0f * (n_BC - n_TC) + (n_BR - n_TR)) * 0.25f;
  }
  else {
    ngx = (3.0f * (n_TR - n_TL) + 10.0f * (n_MR - n_ML) + 3.0f * (n_BR - n_BL)) * (1.0f / 32.0f);
    ngy = (3.0f * (n_BL - n_TL) + 10.0f * (n_BC - n_TC) + 3.0f * (n_BR - n_TR)) * (1.0f / 32.0f);
  }
  return sqrt(dot(ngx, ngx) + dot(ngy, ngy));
}

float process_edge(float raw, float thresh, float strength, float remap_min, float remap_max)
{
  float e = smoothstep(thresh * 0.3f, thresh * 4.0f, raw);
  return clamp((e - remap_min) / max(remap_max - remap_min, 0.0001f), 0.0f, 1.0f) * strength;
}

float eval_shadow_mask(float shade_vis, int mode, float thresh, float soft)
{
  float s = clamp(shade_vis, 0.0f, 1.0f);
  if (mode == EDGE_DETECTION_SHADOW_SOFT) {
    float w = 0.18f + soft * 0.35f;
    return 1.0f - smoothstep(max(thresh - w, 0.0f), min(thresh + w, 1.0f), s);
  }
  float aa = max(soft * 0.25f, 0.008f);
  if (mode == EDGE_DETECTION_SHADOW_CEL_1) {
    return 1.0f - smoothstep(max(thresh - aa, 0.0f), min(thresh + aa, 1.0f), s);
  }
  if (mode == EDGE_DETECTION_SHADOW_CEL_2) {
    float t1 = thresh * 0.55f;
    float t2 = thresh;
    float lit = 0.5f * smoothstep(max(t1 - aa, 0.0f), min(t1 + aa, 1.0f), s) +
                0.5f * smoothstep(max(t2 - aa, 0.0f), min(t2 + aa, 1.0f), s);
    return 1.0f - lit;
  }
  /* CEL_3 */
  float t1 = thresh * 0.40f;
  float t2 = thresh * 0.80f;
  float t3 = min(thresh * 1.25f, 0.98f);
  float lit = (smoothstep(max(t1 - aa, 0.0f), min(t1 + aa, 1.0f), s) +
               smoothstep(max(t2 - aa, 0.0f), min(t2 + aa, 1.0f), s) +
               smoothstep(max(t3 - aa, 0.0f), min(t3 + aa, 1.0f), s)) *
              (1.0f / 3.0f);
  return 1.0f - lit;
}

float load_cast_vis_gated(const Resources &srt,
                          const ViewMatrices &view,
                          const ::gbuffer::Reader &gbuf_reader,
                          int2 c,
                          float s0,
                          float d0,
                          float3 n0,
                          int2 screen_size,
                          float2 inv_size)
{
  int2 cc = clamp_coord(c, screen_size);
  if (is_sky_depth(load_depth_std(srt, cc, screen_size))) {
    return s0;
  }
  float d_tap = load_lin_depth(srt, view, cc, screen_size, inv_size);
  if (abs(d_tap - d0) > max(d0 * 0.08f, 0.05f)) {
    return s0;
  }
  float3 n_tap = load_norm(srt, gbuf_reader, cc, screen_size);
  if (dot(n_tap, n0) < 0.5f) {
    return s0;
  }
  return clamp(texelFetch(srt.ao_shadow_tx, cc, 0).b, 0.0f, 1.0f);
}

float sample_cast_vis_gated_filt(const Resources &srt,
                                 const ViewMatrices &view,
                                 const ::gbuffer::Reader &gbuf_reader,
                                 float2 p,
                                 float s0,
                                 float d0,
                                 float3 n0,
                                 int2 screen_size,
                                 float2 inv_size)
{
  float2 f = floor(p);
  float2 t = p - f;
  int2 c = int2(f);
  float v00 = load_cast_vis_gated(srt, view, gbuf_reader, c, s0, d0, n0, screen_size, inv_size);
  float v10 = load_cast_vis_gated(
      srt, view, gbuf_reader, c + int2(1, 0), s0, d0, n0, screen_size, inv_size);
  float v01 = load_cast_vis_gated(
      srt, view, gbuf_reader, c + int2(0, 1), s0, d0, n0, screen_size, inv_size);
  float v11 = load_cast_vis_gated(
      srt, view, gbuf_reader, c + int2(1, 1), s0, d0, n0, screen_size, inv_size);
  return mix(mix(v00, v10, t.x), mix(v01, v11, t.x), t.y);
}

float evaluate_shadow_edge(const Resources &srt,
                           const ViewMatrices &view,
                           const ::gbuffer::Reader &gbuf_reader,
                           float2 center,
                           float s0,
                           float d0,
                           float3 n0,
                           float thickness,
                           bool use_filtered,
                           int kernel_type,
                           int2 screen_size,
                           float2 inv_size)
{
  int2 ci = int2(center);
  int si = max(int(round(thickness)), 1);
  if (kernel_type == EDGE_DETECTION_KERNEL_ROBERTS) {
    float sL = use_filtered ?
                   sample_cast_vis_gated_filt(
                       srt, view, gbuf_reader, center + float2(-thickness, 0.0f), s0, d0, n0, screen_size, inv_size) :
                   load_cast_vis_gated(srt, view, gbuf_reader, ci + int2(-si, 0), s0, d0, n0, screen_size, inv_size);
    float sR = use_filtered ?
                   sample_cast_vis_gated_filt(
                       srt, view, gbuf_reader, center + float2(thickness, 0.0f), s0, d0, n0, screen_size, inv_size) :
                   load_cast_vis_gated(srt, view, gbuf_reader, ci + int2(si, 0), s0, d0, n0, screen_size, inv_size);
    float sT = use_filtered ?
                   sample_cast_vis_gated_filt(
                       srt, view, gbuf_reader, center + float2(0.0f, -thickness), s0, d0, n0, screen_size, inv_size) :
                   load_cast_vis_gated(srt, view, gbuf_reader, ci + int2(0, -si), s0, d0, n0, screen_size, inv_size);
    float sB = use_filtered ?
                   sample_cast_vis_gated_filt(
                       srt, view, gbuf_reader, center + float2(0.0f, thickness), s0, d0, n0, screen_size, inv_size) :
                   load_cast_vis_gated(srt, view, gbuf_reader, ci + int2(0, si), s0, d0, n0, screen_size, inv_size);
    float gx = sR - sL;
    float gy = sB - sT;
    return sqrt(gx * gx + gy * gy);
  }
  float s = thickness;
  float vTL = use_filtered ? sample_cast_vis_gated_filt(srt, view, gbuf_reader, center + float2(-s, -s), s0, d0, n0, screen_size, inv_size) :
                             load_cast_vis_gated(srt, view, gbuf_reader, ci + int2(-si, -si), s0, d0, n0, screen_size, inv_size);
  float vTC = use_filtered ? sample_cast_vis_gated_filt(srt, view, gbuf_reader, center + float2(0.0f, -s), s0, d0, n0, screen_size, inv_size) :
                             load_cast_vis_gated(srt, view, gbuf_reader, ci + int2(0, -si), s0, d0, n0, screen_size, inv_size);
  float vTR = use_filtered ? sample_cast_vis_gated_filt(srt, view, gbuf_reader, center + float2(s, -s), s0, d0, n0, screen_size, inv_size) :
                             load_cast_vis_gated(srt, view, gbuf_reader, ci + int2(si, -si), s0, d0, n0, screen_size, inv_size);
  float vML = use_filtered ? sample_cast_vis_gated_filt(srt, view, gbuf_reader, center + float2(-s, 0.0f), s0, d0, n0, screen_size, inv_size) :
                             load_cast_vis_gated(srt, view, gbuf_reader, ci + int2(-si, 0), s0, d0, n0, screen_size, inv_size);
  float vMR = use_filtered ? sample_cast_vis_gated_filt(srt, view, gbuf_reader, center + float2(s, 0.0f), s0, d0, n0, screen_size, inv_size) :
                             load_cast_vis_gated(srt, view, gbuf_reader, ci + int2(si, 0), s0, d0, n0, screen_size, inv_size);
  float vBL = use_filtered ? sample_cast_vis_gated_filt(srt, view, gbuf_reader, center + float2(-s, s), s0, d0, n0, screen_size, inv_size) :
                             load_cast_vis_gated(srt, view, gbuf_reader, ci + int2(-si, si), s0, d0, n0, screen_size, inv_size);
  float vBC = use_filtered ? sample_cast_vis_gated_filt(srt, view, gbuf_reader, center + float2(0.0f, s), s0, d0, n0, screen_size, inv_size) :
                             load_cast_vis_gated(srt, view, gbuf_reader, ci + int2(0, si), s0, d0, n0, screen_size, inv_size);
  float vBR = use_filtered ? sample_cast_vis_gated_filt(srt, view, gbuf_reader, center + float2(s, s), s0, d0, n0, screen_size, inv_size) :
                             load_cast_vis_gated(srt, view, gbuf_reader, ci + int2(si, si), s0, d0, n0, screen_size, inv_size);
  float gx, gy;
  if (kernel_type == EDGE_DETECTION_KERNEL_SOBEL) {
    gx = ((vTR - vTL) + 2.0f * (vMR - vML) + (vBR - vBL)) * 0.25f;
    gy = ((vBL - vTL) + 2.0f * (vBC - vTC) + (vBR - vTR)) * 0.25f;
  }
  else {
    gx = (3.0f * (vTR - vTL) + 10.0f * (vMR - vML) + 3.0f * (vBR - vBL)) * (1.0f / 32.0f);
    gy = (3.0f * (vBL - vTL) + 10.0f * (vBC - vTC) + 3.0f * (vBR - vTR)) * (1.0f / 32.0f);
  }
  return sqrt(gx * gx + gy * gy);
}

/* -------------------------------------------------------------------- */
/* Pass 1: Capture AO + Albedo-Free Shadows & Cast Visibility           */
/* -------------------------------------------------------------------- */

float3 ed_load_geom_norm(sampler2D prepass_normal_tx, int2 c, int2 screen_size)
{
  float3 raw = texelFetch(prepass_normal_tx, clamp_coord(c, screen_size), 0).rgb;
  if (dot(raw, raw) > 1e-4f) {
    return safe_normalize(raw * 2.0f - 1.0f);
  }
  return float3(0.0f, 0.0f, 1.0f);
}

float ed_compute_gtao(const CaptureResources &srt,
                      const ViewMatrices &view,
                      int2 pc,
                      int2 screen_size,
                      float2 inv_size,
                      float3 vP,
                      float3 vN,
                      float radius_ws)
{
  float lin_z = max(-vP.z, 1e-3f);
  float3 V = safe_normalize(-vP);
  float proj_px = abs(view.winmat[0][0]) * 0.5f * float(screen_size.x);
  float px_rad = view.is_perspective() ? (radius_ws * proj_px / lin_z) :
                                         (radius_ws * proj_px);
  px_rad = clamp(px_rad, 3.0f, min(float(screen_size.y) * 0.2f, 128.0f));
  float ign = fract(52.9829189f * fract(0.06711056f * float(pc.x) + 0.00583715f * float(pc.y)));
  float base_ang = ign * 3.14159265f;
  float inv_rad = 1.0f / max(radius_ws, 0.01f);
  float vis = 0.0f;

  for (int d = 0; d < 4; d++) {
    float ang = base_ang + float(d) * (3.14159265f * 0.25f);
    float2 dir = float2(cos(ang), sin(ang));
    float max_sin_p = 0.0f;
    float max_sin_n = 0.0f;

    for (int s = 1; s <= 4; s++) {
      float t = (float(s) - 0.35f + ign * 0.35f) * 0.25f;
      float2 off = dir * (t * px_rad);
      for (int side = 0; side < 2; side++) {
        float sgn = (side == 0) ? 1.0f : -1.0f;
        int2 sc = clamp_coord(pc + int2(round(off * sgn)), screen_size);
        float sd = reverse_z::read(texelFetch(srt.depth_tx, sc, 0).r);
        if (is_sky_depth(sd)) {
          continue;
        }
        float2 suv = (float2(sc) + 0.5f) * inv_size;
        float3 svP = view.point_screen_to_view(float3(suv, sd));
        float3 delta = svP - vP;
        float dist = length(delta);
        if (dist <= 1e-3f || dist >= radius_ws * 2.5f) {
          continue;
        }
        float nd = dot(delta / dist, vN);
        float falloff = clamp(1.0f - dist * inv_rad * 0.65f, 0.0f, 1.0f);
        float occ = max(nd - 0.04f, 0.0f) * falloff;
        if (side == 0) {
          max_sin_p = max(max_sin_p, occ);
        }
        else {
          max_sin_n = max(max_sin_n, occ);
        }
      }
    }
    vis += 1.0f - 0.5f * (max_sin_p + max_sin_n);
  }
  return clamp(vis * 0.25f, 0.0f, 1.0f);
}

[[compute, local_size(8, 8), texture_atomic]]
void edge_detection_ao_shadow_comp([[resource_table]] const CaptureResources &srt,
                                   [[resource_table]] const LightRenderData &lights,
                                   [[resource_table]] ShadowRenderData &srd,
                                   [[resource_table]] const ::gbuffer::Reader &gbuf_reader,
                                   [[resource_table]] const draw::View &views,
                                   [[global_invocation_id]] const uint3 global_id)
{
  const int2 screen_size = srt.ed.screen.xy;
  const int2 pc = int2(global_id.xy);
  if (pc.x >= screen_size.x || pc.y >= screen_size.y) {
    return;
  }

  const float d_std = reverse_z::read(texelFetch(srt.depth_tx, pc, 0).r);
  if (is_sky_depth(d_std)) {
    imageStoreFast(srt.out_raw_ao_shd_img, pc, float4(1.0f, 1.0f, 1.0f, 1e5f));
    return;
  }

  const ViewMatrices view = views.get(0);
  const float2 inv_size = 1.0f / float2(screen_size);
  const float2 uv = (float2(pc) + 0.5f) * inv_size;
  const float3 vP = view.point_screen_to_view(float3(uv, d_std));
  const float lin_z = max(-vP.z, 1e-3f);
  const float3 P = view.point_screen_to_world(float3(uv, d_std));
  const float3 V = view.is_perspective() ? safe_normalize(view.position() - P) : view.forward();

  float3 N_geom = ed_load_geom_norm(srt.prepass_normal_tx, pc, screen_size);
  if (dot(N_geom, V) < 0.0f) {
    N_geom = -N_geom;
  }
  const ::gbuffer::Layers gbuf = gbuf_reader.read_layers(pc);
  float3 N_shade = !gbuf.header.is_empty() ? safe_normalize(gbuf_reader.read_normal(pc)) : N_geom;
  if (dot(N_shade, N_geom) < 0.0f) {
    N_shade = N_geom;
  }

  const int flags = srt.ed.config.z;
  float ao_vis = 1.0f;
  if ((flags & EDGE_DETECTION_FLAG_EXT_AO_VALID) != 0) {
    ao_vis = clamp(texelFetch(srt.ext_ao_tx, pc, 0).r, 0.0f, 1.0f);
  }
  else if ((flags & EDGE_DETECTION_FLAG_USE_AO) != 0) {
    float3 vN = safe_normalize((view.viewmat * float4(N_shade, 0.0f)).xyz);
    ao_vis = ed_compute_gtao(srt, view, pc, screen_size, inv_size, vP, vN, max(srt.ed.ao_params.z, 0.05f));
  }

  float shade_factor = 1.0f;
  float cast_vis = 1.0f;
  if ((flags & (EDGE_DETECTION_FLAG_USE_SHADOWS | EDGE_DETECTION_FLAG_USE_SHADOW_EDGES)) != 0) {
    const uchar cl_cnt = gbuf.header.closure_len();
    const uint3 bins = gbuf.header.bin_index_per_layer();
    const bool use_rtdi = (flags & EDGE_DETECTION_FLAG_USE_RTDI) != 0;
    float E_diff_shadowed = 0.0f;
    float diff_w = 0.0f;
    bool has_diffuse = false;

    for (int i = 0; i < 3; i++) [[unroll]] {
      if (i < int(cl_cnt)) {
        ClosureUndetermined cl = gbuf.layer[i];
        if (cl.type == CLOSURE_BSDF_DIFFUSE_ID || cl.type == CLOSURE_BSSRDF_BURLEY_ID ||
            cl.type == CLOSURE_BSDF_TRANSLUCENT_ID)
        {
          uint bin_i = bins[i];
          float3 d_rad = rgb9e5_decode(
              texelFetch(srt.direct_radiance_txs, int3(pc, int(bin_i)), 0).r);
          if (use_rtdi && cl.type != CLOSURE_BSDF_TRANSLUCENT_ID) {
            float4 rtdi_s = texelFetch(srt.rtdi_diff_tx, pc, 0);
            d_rad = mix(d_rad, max(rtdi_s.rgb, float3(0.0f)), clamp(rtdi_s.a, 0.0f, 1.0f));
          }
          float lum = dot(max(d_rad, float3(0.0f)), float3(0.2126f, 0.7152f, 0.0722f));
          E_diff_shadowed += lum;
          diff_w += 1.0f;
          has_diffuse = true;
        }
      }
    }
    if (diff_w > 0.0f) {
      E_diff_shadowed /= diff_w;
    }

    const bool use_rts = (flags & EDGE_DETECTION_FLAG_USE_RTS) != 0;
    const int rts_picked = use_rts ? srt.rts_primary_light_buf[0].x : -1;
    const LightCullingData &cull = lights.light_cull_buf;
    float E_inc = 0.0f;
    float E_lambert = 0.0f;
    float E_vsm_shd = 0.0f;
    float E_vsm_cast = 0.0f;

    /* Directional SUN lights first. */
    for (uint i = cull.local_lights_len; i < cull.items_count; i++) {
      const LightData l = lights.light_buf[i];
      LightVector lv = LightVector::get(l, true, P);
      float base_atten = light_attenuation_surface(l, true, lv) *
                         light_point_light(l, true, lv) * l.point_power * l.power_factor.x;
      float l_lum = dot(max(l.color, float3(0.0f)), float3(0.2126f, 0.7152f, 0.0722f)) *
                    base_atten * (1.0f / 3.14159265f);
      if (l_lum <= 1e-7f) {
        continue;
      }
      float ndotl = max(dot(N_shade, lv.L), 0.0f);
      float ng_term = smoothstep(-0.02f, 0.08f, dot(N_geom, lv.L));
      float S_l = 1.0f;
      if (use_rts && int(i) == rts_picked) {
        S_l = clamp(texelFetch(srt.rt_shadow_tx, pc, 0).r, 0.0f, 1.0f);
      }
      else if (l.tilemap_index != LIGHT_NO_SHADOW) {
        float texel_rad = shadow_texel_radius_at_position(srd.uniforms, srd.views, l, true, P);
        float3 P_off = P + N_geom * max(shadow_normal_offset(N_geom, lv.L, texel_rad),
                                        0.005f * lin_z);
        S_l = (srd.shadow_sample(true, l, P_off) <= 0.0f) ? 1.0f : 0.0f;
      }
      E_inc += l_lum;
      E_lambert += l_lum * ndotl;
      E_vsm_shd += l_lum * ndotl * S_l;
      E_vsm_cast += l_lum * S_l * ng_term;
    }

    /* Local lights (capped at 64). */
    const uint local_count = min(cull.visible_count, 64u);
    for (uint i = 0u; i < local_count; i++) {
      const LightData l = lights.light_buf[i];
      LightVector lv = is_area_light(l.type) ? LightVector::get_shape_closest(l, false, P) :
                                               LightVector::get(l, false, P);
      float base_atten = light_attenuation_surface(l, false, lv) *
                         light_point_light(l, false, lv) * l.point_power * l.power_factor.x;
      float l_lum = dot(max(l.color, float3(0.0f)), float3(0.2126f, 0.7152f, 0.0722f)) *
                    base_atten * (1.0f / 3.14159265f);
      if (l_lum <= 1e-7f) {
        continue;
      }
      float ndotl = max(dot(N_shade, lv.L), 0.0f);
      float ng_term = smoothstep(-0.02f, 0.08f, dot(N_geom, lv.L));
      float S_l = 1.0f;
      if (use_rts && int(i) == rts_picked) {
        S_l = clamp(texelFetch(srt.rt_shadow_tx, pc, 0).r, 0.0f, 1.0f);
      }
      else if (l.tilemap_index != LIGHT_NO_SHADOW) {
        float texel_rad = shadow_texel_radius_at_position(srd.uniforms, srd.views, l, false, P);
        float3 P_off = P + N_geom * max(shadow_normal_offset(N_geom, lv.L, texel_rad),
                                        0.005f * lin_z);
        S_l = (srd.shadow_sample(false, l, P_off) <= 0.0f) ? 1.0f : 0.0f;
      }
      E_inc += l_lum;
      E_lambert += l_lum * ndotl;
      E_vsm_shd += l_lum * ndotl * S_l;
      E_vsm_cast += l_lum * S_l * ng_term;
    }

    if (E_inc > 1e-6f) {
      float cast_pure = clamp(E_vsm_cast / E_inc, 0.0f, 1.0f);
      if (has_diffuse) {
        shade_factor = clamp(E_diff_shadowed / E_inc, 0.0f, 1.0f);
        float lam_ratio = E_lambert / E_inc;
        float cast_diff = (E_lambert > 1e-6f) ? clamp(E_diff_shadowed / E_lambert, 0.0f, 1.0f) :
                                                cast_pure;
        cast_vis = mix(cast_pure, cast_diff, smoothstep(0.05f, 0.18f, lam_ratio)) *
                   smoothstep(0.0f, 0.06f, lam_ratio);
      }
      else {
        shade_factor = clamp(E_vsm_shd / E_inc, 0.0f, 1.0f);
        cast_vis = cast_pure;
      }
    }
  }

  imageStoreFast(srt.out_raw_ao_shd_img, pc, float4(ao_vis, shade_factor, cast_vis, lin_z));
}

/* -------------------------------------------------------------------- */
/* Pass 2: 3x3 Bilateral Filter for AO + Shadow Channels                */
/* -------------------------------------------------------------------- */

[[compute, local_size(8, 8)]]
void edge_detection_ao_shadow_filter_comp([[resource_table]] const FilterResources &srt,
                                          [[global_invocation_id]] const uint3 global_id)
{
  const int2 screen_size = srt.ed.screen.xy;
  const int2 pc = int2(global_id.xy);
  if (pc.x >= screen_size.x || pc.y >= screen_size.y) {
    return;
  }

  float4 c0 = texelFetch(srt.raw_ao_shd_tx, pc, 0);
  if (c0.a >= 9e4f) {
    imageStoreFast(srt.out_ao_shd_img, pc, float4(1.0f, 1.0f, 1.0f, c0.a));
    return;
  }
  float3 n0 = ed_load_geom_norm(srt.prepass_normal_tx, pc, screen_size);
  float z_tol = max(c0.a * 0.05f, 0.03f);

  float3 sum_rgb = c0.rgb;
  float sum_w = 1.0f;
  for (int dy = -1; dy <= 1; dy++) {
    for (int dx = -1; dx <= 1; dx++) {
      if (dx == 0 && dy == 0) {
        continue;
      }
      int2 sc = clamp_coord(pc + int2(dx, dy), screen_size);
      float4 cs = texelFetch(srt.raw_ao_shd_tx, sc, 0);
      if (cs.a >= 9e4f || abs(cs.a - c0.a) >= z_tol) {
        continue;
      }
      float3 ns = ed_load_geom_norm(srt.prepass_normal_tx, sc, screen_size);
      float wn = pow(max(dot(n0, ns), 0.0f), 16.0f);
      float kg = ((dx == 0) ? 1.0f : 0.5f) * ((dy == 0) ? 1.0f : 0.5f);
      float w = kg * wn;
      sum_rgb += cs.rgb * w;
      sum_w += w;
    }
  }
  imageStoreFast(srt.out_ao_shd_img, pc, float4(sum_rgb / sum_w, c0.a));
}

[[compute, local_size(8, 8)]]
void edge_detection_comp([[resource_table]] const Resources &srt,
                         [[resource_table]] const ::gbuffer::Reader &gbuf_reader,
                         [[resource_table]] const draw::View &views,
                         [[global_invocation_id]] const uint3 global_id)
{
  const int2 screen_size = srt.ed.screen.xy;
  const int2 pc = int2(global_id.xy);
  if (pc.x >= screen_size.x || pc.y >= screen_size.y) {
    return;
  }

  const float2 inv_size = 1.0f / float2(screen_size);

  const float intensity = srt.ed.silhouette0.x;
  const float contour_thick = srt.ed.silhouette0.y;
  const float depth_thresh = srt.ed.silhouette0.z;
  const float view_angle_comp = srt.ed.silhouette0.w;

  const float depth_strength = srt.ed.silhouette1.x;
  const float sky_thick = srt.ed.silhouette1.y;
  const float detail_thick = srt.ed.silhouette1.z;
  const float normal_thresh = srt.ed.silhouette1.w;

  const float normal_strength = srt.ed.crease0.x;
  const float detail_intensity = srt.ed.crease0.y;
  const float edge_softness = srt.ed.crease0.z;
  const float bg_opacity = srt.ed.crease0.w;

  const float fade_start = srt.ed.fade_noise.x;
  const float fade_end = srt.ed.fade_noise.y;
  const float edge_jitter = srt.ed.fade_noise.z;
  const float noise_scale = srt.ed.fade_noise.w;

  const float noise_cutout = srt.ed.misc.x;
  const float ref_res = srt.ed.misc.y;
  const float decal_albedo_opacity = srt.ed.misc.z;
  const float depth_remap_min = srt.ed.remap.x;
  const float depth_remap_max = srt.ed.remap.y;
  const float normal_remap_min = srt.ed.remap.z;
  const float normal_remap_max = srt.ed.remap.w;

  const int blend_mode = srt.ed.config.x;
  const int kernel_type = srt.ed.config.y;
  const int flags = srt.ed.config.z;
  const int shadow_mode = srt.ed.config.w;
  const bool exclude_skybox = (flags & EDGE_DETECTION_FLAG_EXCLUDE_SKYBOX) != 0;
  const bool scale_with_res = (flags & EDGE_DETECTION_FLAG_SCALE_WITH_RES) != 0;
  const bool show_decal_albedo = (flags & EDGE_DETECTION_FLAG_SHOW_DECAL_ALBEDO) != 0;
  const bool use_ao = (flags & EDGE_DETECTION_FLAG_USE_AO) != 0;
  const bool use_shadows = (flags & EDGE_DETECTION_FLAG_USE_SHADOWS) != 0;
  const bool use_shadow_edges = (flags & EDGE_DETECTION_FLAG_USE_SHADOW_EDGES) != 0;

  const float res_scale = scale_with_res ? (float(screen_size.y) / max(ref_res, 10.0f)) : 1.0f;

  const float raw_depth = load_depth_std(srt, pc, screen_size);
  const bool is_sky = is_sky_depth(raw_depth);
  if (exclude_skybox && is_sky &&
      !(blend_mode == EDGE_DETECTION_BLEND_REPLACE && bg_opacity * intensity > 1e-5f))
  {
    return;
  }

  float4 scene = imageLoad(srt.color_img, pc);
  float4 ao_shd = float4(1.0f);
  if (!is_sky && ((blend_mode == EDGE_DETECTION_BLEND_REPLACE && (use_ao || use_shadows)) ||
                  use_shadow_edges))
  {
    ao_shd = texelFetch(srt.ao_shadow_tx, pc, 0);
  }

  if (blend_mode == EDGE_DETECTION_BLEND_REPLACE) {
    /* Preserve scene.a (transmittance in EEVEE: 0 = opaque, 1 = transparent sky). */
    scene.rgb = mix(scene.rgb, srt.ed.background_color.rgb, bg_opacity * intensity);
    if (show_decal_albedo && decal_albedo_opacity > 1e-4f && !is_sky) {
      float4 dcol = texelFetch(srt.decal_albedo_tx, pc, 0);
      if (dcol.a > 1e-4f) {
        float3 decal_rgb = dcol.rgb / max(dcol.a, 1e-4f);
        scene.rgb = mix(scene.rgb, decal_rgb, clamp(dcol.a * decal_albedo_opacity, 0.0f, 1.0f));
      }
    }
    if (!is_sky) {
      float bg_lum = clamp(dot(srt.ed.background_color.rgb, float3(0.2126f, 0.7152f, 0.0722f)) *
                               2.0f,
                           0.0f,
                           1.0f);
      if (use_shadows) {
        float shd_opac = srt.ed.shadow_params.x;
        float shd_thresh = srt.ed.shadow_params.y;
        float shd_soft = srt.ed.shadow_params.z;
        float shd_mask = eval_shadow_mask(ao_shd.g, shadow_mode, shd_thresh, shd_soft);
        float3 shd_col = srt.ed.shadow_color.rgb;
        float3 target_col = mix(shd_col, scene.rgb * shd_col, bg_lum);
        scene.rgb = mix(scene.rgb, target_col, clamp(shd_mask * shd_opac * intensity, 0.0f, 1.0f));
      }
      if (use_ao) {
        float ao_opac = srt.ed.ao_params.x;
        float ao_pow = max(srt.ed.ao_params.y, 0.05f);
        float ao_occ = clamp(1.0f - pow(max(ao_shd.r, 1e-4f), ao_pow), 0.0f, 1.0f);
        float3 ao_col = srt.ed.ao_color.rgb;
        float3 target_col = mix(ao_col, scene.rgb * ao_col, bg_lum);
        scene.rgb = mix(scene.rgb, target_col, clamp(ao_occ * ao_opac * intensity, 0.0f, 1.0f));
      }
    }
  }

  if (exclude_skybox && is_sky) {
    if (blend_mode == EDGE_DETECTION_BLEND_REPLACE) {
      imageStoreFast(srt.color_img, pc, scene);
    }
    return;
  }

  const ViewMatrices view = views.get(0);
  const float2 uv = (float2(pc) + 0.5f) * inv_size;
  float3 norm_center = load_norm(srt, gbuf_reader, pc, screen_size);
  float3 world_pos = is_sky ? float3(0.0f) : view.point_screen_to_world(float3(uv, raw_depth));
  float3 view_dir = is_sky ? float3(0.0f, 0.0f, 1.0f) :
                             (view.is_perspective() ? safe_normalize(view.position() - world_pos) :
                                                      safe_normalize(view.forward()));

  /* View-angle compensation (suppresses false depth contours on grazing floors/walls). */
  const float NdotV = clamp(abs(dot(norm_center, view_dir)), 0.0f, 1.0f);
  const float angle_factor = max(1.0f, 1.0f / max(NdotV, 0.08f));
  const float eff_depth_thresh = depth_thresh * mix(1.0f, angle_factor, view_angle_comp);

  const float eff_sil_thick = max(0.5f, contour_thick * res_scale);
  const float eff_cre_thick = max(0.5f, detail_thick * res_scale);

  const float2 noise_uv = uv * noise_scale;
  float2 center_f = float2(pc);
  bool use_filtered = false;
  if (edge_jitter > 0.001f) {
    float nX = noise2d(noise_uv) - 0.5f;
    float nY = noise2d(noise_uv + float2(17.1f, 31.7f)) - 0.5f;
    center_f += float2(nX, nY) * (edge_jitter * res_scale);
    use_filtered = true;
  }

  float raw_depth_edge = evaluate_depth_edge(
      srt, view, center_f, eff_sil_thick, use_filtered, kernel_type, screen_size, inv_size);
  float raw_norm_edge = evaluate_normal_edge(
      srt, gbuf_reader, center_f, eff_cre_thick, use_filtered, kernel_type, screen_size);

  float sil_edge = process_edge(
      raw_depth_edge, eff_depth_thresh, depth_strength, depth_remap_min, depth_remap_max);
  float cre_edge = process_edge(
      raw_norm_edge, normal_thresh, normal_strength, normal_remap_min, normal_remap_max);

  float shd_edge = 0.0f;
  const float lin_d0 = is_sky ? 1e5f : load_lin_depth(srt, view, pc, screen_size, inv_size);
  const float eff_shd_thick = max(0.5f, srt.ed.shadow_edge_params.x * res_scale);
  const float shd_edge_thresh = srt.ed.shadow_edge_params.y;
  const float shd_edge_strength = srt.ed.shadow_edge_params.z;
  if (use_shadow_edges && !is_sky && shd_edge_strength > 1e-4f) {
    float raw_se = evaluate_shadow_edge(srt,
                                        view,
                                        gbuf_reader,
                                        center_f,
                                        clamp(ao_shd.b, 0.0f, 1.0f),
                                        lin_d0,
                                        norm_center,
                                        eff_shd_thick,
                                        use_filtered,
                                        kernel_type,
                                        screen_size,
                                        inv_size);
    shd_edge = smoothstep(shd_edge_thresh * 0.4f, shd_edge_thresh * 1.8f, raw_se) *
               shd_edge_strength;
  }

  /* Optional Gaussian softness filter matching Unity ApplySoftness. */
  if (edge_softness >= 0.01f) {
    float rad = edge_softness * res_scale * 2.0f;
    float sig = max(rad * 0.5f, 0.3f);
    float inv2 = 1.0f / (2.0f * sig * sig);
    float sum_sil = sil_edge;
    float sum_cre = cre_edge;
    float sum_se = shd_edge;
    float wt = 1.0f;

    float w1 = exp(-(rad * rad) * inv2);
    float2 taps1[4] = {
        float2(-rad, 0.0f), float2(rad, 0.0f), float2(0.0f, -rad), float2(0.0f, rad)};
    for (int i = 0; i < 4; i++) {
      float d = evaluate_depth_edge(
          srt, view, center_f + taps1[i], eff_sil_thick, true, kernel_type, screen_size, inv_size);
      float n = evaluate_normal_edge(
          srt, gbuf_reader, center_f + taps1[i], eff_cre_thick, true, kernel_type, screen_size);
      sum_sil += process_edge(
                     d, eff_depth_thresh, depth_strength, depth_remap_min, depth_remap_max) *
                 w1;
      sum_cre += process_edge(
                     n, normal_thresh, normal_strength, normal_remap_min, normal_remap_max) *
                 w1;
      if (use_shadow_edges && !is_sky && shd_edge_strength > 1e-4f) {
        float rse = evaluate_shadow_edge(srt,
                                         view,
                                         gbuf_reader,
                                         center_f + taps1[i],
                                         clamp(ao_shd.b, 0.0f, 1.0f),
                                         lin_d0,
                                         norm_center,
                                         eff_shd_thick,
                                         true,
                                         kernel_type,
                                         screen_size,
                                         inv_size);
        sum_se += smoothstep(shd_edge_thresh * 0.4f, shd_edge_thresh * 1.8f, rse) *
                  shd_edge_strength * w1;
      }
      wt += w1;
    }

    float r2 = rad * 0.7071f;
    float w2 = exp(-(r2 * 1.4142f * r2 * 1.4142f) * inv2);
    float2 taps2[4] = {
        float2(-r2, -r2), float2(r2, -r2), float2(-r2, r2), float2(r2, r2)};
    for (int j = 0; j < 4; j++) {
      float d = evaluate_depth_edge(
          srt, view, center_f + taps2[j], eff_sil_thick, true, kernel_type, screen_size, inv_size);
      float n = evaluate_normal_edge(
          srt, gbuf_reader, center_f + taps2[j], eff_cre_thick, true, kernel_type, screen_size);
      sum_sil += process_edge(
                     d, eff_depth_thresh, depth_strength, depth_remap_min, depth_remap_max) *
                 w2;
      sum_cre += process_edge(
                     n, normal_thresh, normal_strength, normal_remap_min, normal_remap_max) *
                 w2;
      if (use_shadow_edges && !is_sky && shd_edge_strength > 1e-4f) {
        float rse = evaluate_shadow_edge(srt,
                                         view,
                                         gbuf_reader,
                                         center_f + taps2[j],
                                         clamp(ao_shd.b, 0.0f, 1.0f),
                                         lin_d0,
                                         norm_center,
                                         eff_shd_thick,
                                         true,
                                         kernel_type,
                                         screen_size,
                                         inv_size);
        sum_se += smoothstep(shd_edge_thresh * 0.4f, shd_edge_thresh * 1.8f, rse) *
                  shd_edge_strength * w2;
      }
      wt += w2;
    }

    sil_edge = sum_sil / wt;
    cre_edge = sum_cre / wt;
    shd_edge = sum_se / wt;
  }

  float sky_edge = 0.0f;
  if (!exclude_skybox) {
    sky_edge = sky_boundary(srt, pc, screen_size, sky_thick * res_scale) * depth_strength;
  }
  sil_edge = clamp(sqrt(sil_edge * sil_edge + sky_edge * sky_edge), 0.0f, 1.0f);

  float fade = distance_fade(
      srt, view, pc, screen_size, inv_size, contour_thick, res_scale, fade_start, fade_end);
  float fade_factor = smoothstep(0.0f, 0.3f, fade) * fade;

  sil_edge = clamp(sil_edge * fade_factor * intensity, 0.0f, 1.0f);
  cre_edge = clamp(cre_edge * fade_factor * detail_intensity * intensity, 0.0f, 1.0f);
  cre_edge = clamp(cre_edge * (1.0f - sil_edge), 0.0f, 1.0f);
  shd_edge = clamp(shd_edge * fade_factor * intensity, 0.0f, 1.0f);
  shd_edge = clamp(shd_edge * (1.0f - sil_edge) * (1.0f - cre_edge), 0.0f, 1.0f);

  if (noise_cutout > 0.001f) {
    float n_val = noise2d(noise_uv);
    float cutout = smoothstep(noise_cutout * 0.5f, noise_cutout * 0.5f + 0.5f, n_val);
    sil_edge *= cutout;
    cre_edge *= cutout;
    shd_edge *= cutout;
  }

  if (blend_mode != EDGE_DETECTION_BLEND_REPLACE && sil_edge <= 1e-6f && cre_edge <= 1e-6f &&
      shd_edge <= 1e-6f)
  {
    return;
  }

  float3 out_col;
  if (blend_mode == EDGE_DETECTION_BLEND_MULTIPLY) {
    float3 shd_tint = mix(float3(1.0f), srt.ed.shadow_edge_color.rgb, shd_edge);
    float3 crease_tint = mix(float3(1.0f), srt.ed.detail_color.rgb, cre_edge);
    float3 sil_tint = mix(float3(1.0f), srt.ed.edge_color.rgb, sil_edge);
    out_col = scene.rgb * shd_tint * crease_tint * sil_tint;
  }
  else {
    /* Overlay & Replace: layer Shadow Contour -> Crease -> Silhouette */
    float3 r = mix(scene.rgb, srt.ed.shadow_edge_color.rgb, shd_edge);
    r = mix(r, srt.ed.detail_color.rgb, cre_edge);
    out_col = mix(r, srt.ed.edge_color.rgb, sil_edge);
  }

  imageStoreFast(srt.color_img, pc, float4(out_col, scene.a));
}

}  // namespace eevee::edge_detection

PipelineCompute eevee_edge_detection_ao_shadow(
    eevee::edge_detection::edge_detection_ao_shadow_comp,
    eevee::ShadowRenderConstants{.shadow_random = false, .shadow_static_noise = true});
PipelineCompute eevee_edge_detection_ao_shadow_filter(
    eevee::edge_detection::edge_detection_ao_shadow_filter_comp);
PipelineCompute eevee_edge_detection(eevee::edge_detection::edge_detection_comp);
