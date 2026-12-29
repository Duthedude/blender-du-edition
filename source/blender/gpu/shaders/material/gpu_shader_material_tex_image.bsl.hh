/* SPDX-FileCopyrightText: 2019-2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "gpu_shader_bicubic_sampler.bsl.hh"
#include "gpu_shader_material_interface.bsl.hh"
#include "gpu_shader_math_constants.bsl.hh"
#include "gpu_shader_tiled_image_lookup.bsl.hh"

[[node]]
void point_texco_remap_square(float3 vin, float3 &vout)
{
  vout = vin * 2.0f - 1.0f;
}

[[node]]
void point_texco_clamp(float3 vin, sampler2D ima, float3 &vout)
{
  float2 half_texel_size = 0.5f / float2(textureSize(ima, 0).xy);
  vout = clamp(vin, half_texel_size.xyy(), 1.0f - half_texel_size.xyy);
}

[[node]]
void point_map_to_sphere(float3 vin, float3 &vout)
{
  float len = length(vin);
  float v, u;
  if (len > 0.0f) {
    if (vin.x == 0.0f && vin.y == 0.0f) {
      u = 0.0f;
    }
    else {
      u = (1.0f - atan(vin.x, vin.y) / M_PI) / 2.0f;
    }

    v = 1.0f - acos(vin.z / len) / M_PI;
  }
  else {
    v = u = 0.0f;
  }

  vout = float3(u, v, 0.0f);
}

[[node]]
void point_map_to_tube(float3 vin, float3 &vout)
{
  float u, v;
  v = (vin.z + 1.0f) * 0.5f;
  float len = sqrt(vin.x * vin.x + vin.y * vin[1]);
  if (len > 0.0f) {
    u = (1.0f - (atan(vin.x / len, vin.y / len) / M_PI)) * 0.5f;
  }
  else {
    v = u = 0.0f;
  }

  vout = float3(u, v, 0.0f);
}

[[node]]
void node_tex_image_linear(
    float3 co, sampler2D ima, [[resource_table]] KernelGlobals &kg, float4 &color, float &alpha)
{
#if defined(GPU_FRAGMENT_SHADER) || defined(GLSL_CPP_STUBS)
  float2 dx = gpu_dfdx(co.xy) * texture_lod_bias_get(kg);
  float2 dy = gpu_dfdy(co.xy) * texture_lod_bias_get(kg);

  color = textureGrad(ima, co.xy, dx, dy);
#else
  color = texture(ima, co.xy);
#endif

  alpha = color.a;
}

[[node]]
void node_tex_image_cubic(float3 co,
                          sampler2D ima,
                          [[resource_table]] KernelGlobals & /*kg*/,
                          float4 &color,
                          float &alpha)
{
  color = texture_bicubic(ima, co.xy);
  alpha = color.a;
}

[[node]]
void tex_box_sample_linear(float3 texco,
                           float3 N,
                           sampler2D ima,
                           [[resource_table]] KernelGlobals & /*kg*/,
                           float4 &color1,
                           float4 &color2,
                           float4 &color3)
{
  /* X projection */
  float2 uv = texco.yz;
  if (N.x < 0.0f) {
    uv.x = 1.0f - uv.x;
  }
  color1 = texture(ima, uv);
  /* Y projection */
  uv = texco.xz;
  if (N.y > 0.0f) {
    uv.x = 1.0f - uv.x;
  }
  color2 = texture(ima, uv);
  /* Z projection */
  uv = texco.yx;
  if (N.z > 0.0f) {
    uv.x = 1.0f - uv.x;
  }
  color3 = texture(ima, uv);
}

[[node]]
void tex_box_sample_cubic(float3 texco,
                          float3 N,
                          sampler2D ima,
                          [[resource_table]] KernelGlobals &kg,
                          float4 &color1,
                          float4 &color2,
                          float4 &color3)
{
  float alpha;
  /* X projection */
  float2 uv = texco.yz;
  if (N.x < 0.0f) {
    uv.x = 1.0f - uv.x;
  }
  node_tex_image_cubic(uv.xyy, ima, kg, color1, alpha);
  /* Y projection */
  uv = texco.xz;
  if (N.y > 0.0f) {
    uv.x = 1.0f - uv.x;
  }
  node_tex_image_cubic(uv.xyy, ima, kg, color2, alpha);
  /* Z projection */
  uv = texco.yx;
  if (N.z > 0.0f) {
    uv.x = 1.0f - uv.x;
  }
  node_tex_image_cubic(uv.xyy, ima, kg, color3, alpha);
}

[[node]]
void tex_box_blend(float3 N,
                   float4 color1,
                   float4 color2,
                   float4 color3,
                   float blend,
                   float4 &color,
                   float &alpha)
{
  /* project from direction vector to barycentric coordinates in triangles */
  N = abs(N);
  N /= dot(N, float3(1.0f));

  /* basic idea is to think of this as a triangle, each corner representing
   * one of the 3 faces of the cube. in the corners we have single textures,
   * in between we blend between two textures, and in the middle we a blend
   * between three textures.
   *
   * the `Nxyz` values are the barycentric coordinates in an equilateral
   * triangle, which in case of blending, in the middle has a smaller
   * equilateral triangle where 3 textures blend. this divides things into
   * 7 zones, with an if () test for each zone
   * EDIT: Now there is only 4 if's. */

  float limit = 0.5f + 0.5f * blend;

  float3 weight;
  weight = N.xyz / (N.xyx + N.yzz);
  weight = clamp((weight - 0.5f * (1.0f - blend)) / max(1e-8f, blend), 0.0f, 1.0f);

  /* test for mixes between two textures */
  if (N.z < (1.0f - limit) * (N.y + N.x)) {
    weight.z = 0.0f;
    weight.y = 1.0f - weight.x;
  }
  else if (N.x < (1.0f - limit) * (N.y + N.z)) {
    weight.x = 0.0f;
    weight.z = 1.0f - weight.y;
  }
  else if (N.y < (1.0f - limit) * (N.x + N.z)) {
    weight.y = 0.0f;
    weight.x = 1.0f - weight.z;
  }
  else {
    /* last case, we have a mix between three */
    weight = ((2.0f - limit) * N + (limit - 1.0f)) / max(1e-8f, blend);
  }

  color = weight.x * color1 + weight.y * color2 + weight.z * color3;
  alpha = color.a;
}

[[node]]
void node_tex_image_empty(float3 /*co*/, float4 &color, float &alpha)
{
  color = float4(0.0f);
  alpha = 1.0f;
}

[[node]]
void node_tex_tile_linear(
    float3 co, sampler2DArray ima, sampler1DArray map, float4 &color, float &alpha)
{
  if (tiled_image_lookup(co, ima, map)) {
    color = texture(ima, co);
  }
  else {
    color = float4(1.0f, 0.0f, 1.0f, 1.0f);
  }

  alpha = color.a;
}

[[node]]
void node_tex_tile_cubic(
    float3 co, sampler2DArray ima, sampler1DArray map, float4 &color, float &alpha)
{
  if (tiled_image_lookup(co, ima, map)) {
    float2 tex_size = float2(textureSize(ima, 0).xy);

    co.xy *= tex_size;
    /* texel center */
    float2 tc = floor(co.xy - 0.5f) + 0.5f;
    float2 w0, w1, w2, w3;
    cubic_bspline_coefficients(co.xy - tc, w0, w1, w2, w3);

    float2 s0 = w0 + w1;
    float2 s1 = w2 + w3;

    float2 f0 = w1 / (w0 + w1);
    float2 f1 = w3 / (w2 + w3);

    float4 final_co;
    final_co.xy = tc - 1.0f + f0;
    final_co.zw = tc + 1.0f + f1;
    final_co /= tex_size.xyxy;

    color = textureLod(ima, float3(final_co.xy, co.z), 0.0f) * s0.x * s0.y;
    color += textureLod(ima, float3(final_co.zy, co.z), 0.0f) * s1.x * s0.y;
    color += textureLod(ima, float3(final_co.xw, co.z), 0.0f) * s0.x * s1.y;
    color += textureLod(ima, float3(final_co.zw, co.z), 0.0f) * s1.x * s1.y;
  }
  else {
    color = float4(1.0f, 0.0f, 1.0f, 1.0f);
  }

  alpha = color.a;
}

/* -------------------------------------------------------------------- */
/** \name HDRP Triplanar / Planar Projection
 * \{ */

float3 triplanar_safe_normalize(float3 v)
{
  float len_sq = dot(v, v);
  return (len_sq > 1e-12f) ? (v * inversesqrt(len_sq)) : float3(0.0f, 0.0f, 1.0f);
}

float2 triplanar_rot2d(float2 v, float angle)
{
  if (abs(angle) < 1e-6f) {
    return v;
  }
  float c = cos(angle);
  float s = sin(angle);
  return float2(c * v.x - s * v.y, s * v.x + c * v.y);
}

float2 triplanar_unrot2d(float2 v, float angle)
{
  if (abs(angle) < 1e-6f) {
    return v;
  }
  float c = cos(angle);
  float s = sin(angle);
  return float2(c * v.x + s * v.y, -s * v.x + c * v.y);
}

float3 triplanar_hash32(float2 p)
{
  float3 p3 = fract(float3(p.x, p.y, p.x) * float3(0.1031f, 0.1030f, 0.0973f));
  p3 += dot(p3, p3.yxz + 33.33f);
  return fract((p3.xxy + p3.yzz) * p3.zyx);
}

float4 triplanar_sample_raw(sampler2D ima, float2 uv, float2 dx, float2 dy, bool use_cubic)
{
  if (use_cubic) {
    return texture_bicubic(ima, uv);
  }
#if defined(GPU_FRAGMENT_SHADER) || defined(GLSL_CPP_STUBS)
  return textureGrad(ima, uv, dx, dy);
#else
  return texture(ima, uv);
#endif
}

/* Stochastic hexagonal/simplex anti-tiling with analytic mipmap derivatives and proper
 * normal-map counter-rotation so rotated patches light accurately. */
float4 triplanar_sample_2d(sampler2D ima,
                           float2 uv,
                           float2 dx,
                           float2 dy,
                           bool anti_tile,
                           float anti_scale,
                           float anti_jitter,
                           bool use_cubic,
                           int normal_mode)
{
  const bool is_normal = (normal_mode > 0);
  const bool is_dx = (normal_mode == 2 || normal_mode == 4);

  if (!anti_tile || anti_jitter <= 1e-5f) {
    float4 c = triplanar_sample_raw(ima, uv, dx, dy, use_cubic);
    if (is_normal) {
      float3 tn = c.xyz * 2.0f - 1.0f;
      if (is_dx) {
        tn.y = -tn.y;
      }
      return float4(tn, c.a);
    }
    return c;
  }

  /* Skew 2D UV into equilateral simplex triangle grid. */
  float freq = max(anti_scale, 0.01f);
  float2 p = uv * freq * 3.464101615f; /* 2 * sqrt(3) */
  float2 skewed = float2(p.x - 0.577350269f * p.y, 1.154700538f * p.y);
  float2 base_id = floor(skewed);
  float2 f = fract(skewed);

  float2 v1, v2, v3;
  float3 bw;
  if (f.x + f.y < 1.0f) {
    v1 = base_id;
    v2 = base_id + float2(1.0f, 0.0f);
    v3 = base_id + float2(0.0f, 1.0f);
    bw = float3(1.0f - f.x - f.y, f.x, f.y);
  }
  else {
    v1 = base_id + float2(1.0f, 1.0f);
    v2 = base_id + float2(1.0f, 0.0f);
    v3 = base_id + float2(0.0f, 1.0f);
    bw = float3(f.x + f.y - 1.0f, 1.0f - f.y, 1.0f - f.x);
  }

  /* Contrast-preserving cubic weight sharpening avoids ghosting across hex edges. */
  bw = bw * bw * bw;
  bw /= max(bw.x + bw.y + bw.z, 1e-6f);

  float3 h1 = triplanar_hash32(v1);
  float3 h2 = triplanar_hash32(v2);
  float3 h3 = triplanar_hash32(v3);

  float a1 = (h1.z * 2.0f - 1.0f) * M_PI * anti_jitter;
  float a2 = (h2.z * 2.0f - 1.0f) * M_PI * anti_jitter;
  float a3 = (h3.z * 2.0f - 1.0f) * M_PI * anti_jitter;

  float4 s1 = triplanar_sample_raw(ima,
                                   triplanar_rot2d(uv, a1) + h1.xy * anti_jitter,
                                   triplanar_rot2d(dx, a1),
                                   triplanar_rot2d(dy, a1),
                                   use_cubic);
  float4 s2 = triplanar_sample_raw(ima,
                                   triplanar_rot2d(uv, a2) + h2.xy * anti_jitter,
                                   triplanar_rot2d(dx, a2),
                                   triplanar_rot2d(dy, a2),
                                   use_cubic);
  float4 s3 = triplanar_sample_raw(ima,
                                   triplanar_rot2d(uv, a3) + h3.xy * anti_jitter,
                                   triplanar_rot2d(dx, a3),
                                   triplanar_rot2d(dy, a3),
                                   use_cubic);

  if (is_normal) {
    float3 n1 = s1.xyz * 2.0f - 1.0f;
    float3 n2 = s2.xyz * 2.0f - 1.0f;
    float3 n3 = s3.xyz * 2.0f - 1.0f;
    if (is_dx) {
      n1.y = -n1.y;
      n2.y = -n2.y;
      n3.y = -n3.y;
    }
    n1.xy = triplanar_unrot2d(n1.xy, a1);
    n2.xy = triplanar_unrot2d(n2.xy, a2);
    n3.xy = triplanar_unrot2d(n3.xy, a3);
    float3 n_mix = n1 * bw.x + n2 * bw.y + n3 * bw.z;
    float a_mix = s1.a * bw.x + s2.a * bw.y + s3.a * bw.z;
    return float4(n_mix, a_mix);
  }

  return s1 * bw.x + s2 * bw.y + s3 * bw.z;
}

float3 triplanar_blend_plane_normal(
    float3 tn, float plane_rot, float3 N, float3 T, float3 B, float3 plane_N, int normal_mode)
{
  tn.xy = triplanar_unrot2d(tn.xy, plane_rot);
  float3 n_local = float3(dot(N, T), dot(N, B), max(dot(N, plane_N), 0.0f));
  float3 blended;
  if (normal_mode >= 3) {
    /* RNM (Reoriented Normal Mapping, BarrГ©-Brisebois & Hill / Ben Golus). */
    float3 t = n_local + float3(0.0f, 0.0f, 1.0f);
    float3 u = float3(-tn.x, -tn.y, max(tn.z, 0.001f));
    blended = t * (dot(t, u) / max(t.z, 1e-4f)) - u;
  }
  else {
    /* Whiteout normal blending. */
    blended = float3(tn.x + n_local.x, tn.y + n_local.y, tn.z * n_local.z);
  }
  return blended.x * T + blended.y * B + blended.z * plane_N;
}

[[node]]
void node_triplanar_uv(float3 in_pos,
                       float3 in_nor,
                       float3 tiling,
                       float3 offset,
                       float3 rotation,
                       float blend,
                       float4 flags,
                       [[resource_table]] KernelGlobals &kg,
                       const ShadingData &sd,
                       float3 &out_vector,
                       float3 &out_weights)
{
  const int space = int(flags.x + 0.5f);
  const int proj = int(flags.y + 0.5f);
  const bool pos_linked = (flags.z > 0.5f);
  const bool nor_linked = (flags.w > 0.5f);

  const ObjectMatrices obj = kg.object_matrices_get(sd);
  float3 P = pos_linked ? in_pos :
                          ((space == 1) ? (obj.model_inverse * float4(sd.P, 1.0f)).xyz : sd.P);
  if (!pos_linked) {
    P += dF_impl(P);
  }
  float3 N = nor_linked ?
                 triplanar_safe_normalize(in_nor) :
                 ((space == 1) ? triplanar_safe_normalize(sd.N * to_float3x3(obj.model)) :
                                 triplanar_safe_normalize(sd.N));

  float3 P_s = P * tiling;
  float3 s = float3(N.x >= 0.0f ? 1.0f : -1.0f,
                    N.y >= 0.0f ? 1.0f : -1.0f,
                    N.z >= 0.0f ? 1.0f : -1.0f);

  float3 w;
  if (proj == 1) {
    w = float3(0.0f, 0.0f, 1.0f);
  }
  else if (proj == 2) {
    w = float3(1.0f, 0.0f, 0.0f);
  }
  else if (proj == 3) {
    w = float3(0.0f, 1.0f, 0.0f);
  }
  else {
    float exp_b = max(blend, 0.01f);
    w = pow(max(abs(N), float3(1e-5f)), float3(exp_b));
    w /= max(w.x + w.y + w.z, 1e-6f);
  }

  out_weights = w;

  /* Dominant plane projected UV for procedural nodes (Noise, Voronoi, Checker, Brick). */
  if (proj == 1) {
    float2 uv = triplanar_rot2d(float2(P_s.x, P_s.y) + offset.xy, rotation.z);
    out_vector = float3(uv, P_s.z + offset.z);
  }
  else if (proj == 2) {
    float2 uv = triplanar_rot2d(float2(P_s.y, P_s.z) + offset.yz, rotation.x);
    out_vector = float3(uv, P_s.x + offset.x);
  }
  else if (proj == 3) {
    float2 uv = triplanar_rot2d(float2(P_s.x, P_s.z) + offset.xz, rotation.y);
    out_vector = float3(uv, P_s.y + offset.y);
  }
  else {
    if (w.x >= w.y && w.x >= w.z) {
      float2 uv = triplanar_rot2d(float2(s.x * P_s.y, P_s.z) + offset.yz, rotation.x);
      out_vector = float3(uv, P_s.x + offset.x);
    }
    else if (w.y >= w.z) {
      float2 uv = triplanar_rot2d(float2(-s.y * P_s.x, P_s.z) + offset.xz, rotation.y);
      out_vector = float3(uv, P_s.y + offset.y);
    }
    else {
      float2 uv = triplanar_rot2d(float2(P_s.x, s.z * P_s.y) + offset.xy, rotation.z);
      out_vector = float3(uv, P_s.z + offset.z);
    }
  }
}

[[node]]
void node_tex_image_triplanar(float3 in_pos,
                              float3 in_nor,
                              float3 tiling,
                              float3 offset,
                              float3 rotation,
                              float blend,
                              float height_mul,
                              float height_contrast,
                              float anti_tile_scale,
                              float anti_tile_jitter,
                              float4 flags0,
                              float4 flags1,
                              float has_height_ima,
                              sampler2D ima,
                              sampler2D height_ima,
                              [[resource_table]] KernelGlobals &kg,
                              const ShadingData &sd,
                              float4 &color,
                              float &alpha)
{
  const int space = int(flags0.x + 0.5f);
  const int proj = int(flags0.y + 0.5f);
  const int sample_mode = int(flags0.z + 0.5f);
  const int normal_mode = int(flags0.w + 0.5f);

  const bool anti_tile = (flags1.x > 0.5f);
  const bool use_cubic = (flags1.y > 0.5f);
  const bool pos_linked = (flags1.z > 0.5f);
  const bool nor_linked = (flags1.w > 0.5f);
  const bool use_height_ima = (has_height_ima > 0.5f);
  const bool is_normal = (normal_mode > 0);

  const ObjectMatrices obj = kg.object_matrices_get(sd);
  float3 P = pos_linked ? in_pos :
                          ((space == 1) ? (obj.model_inverse * float4(sd.P, 1.0f)).xyz : sd.P);
  if (!pos_linked) {
    P += dF_impl(P);
  }
  float3 N = nor_linked ?
                 triplanar_safe_normalize(in_nor) :
                 ((space == 1) ? triplanar_safe_normalize(sd.N * to_float3x3(obj.model)) :
                                 triplanar_safe_normalize(sd.N));

  float3 P_s = P * tiling;
  float3 s = float3(N.x >= 0.0f ? 1.0f : -1.0f,
                    N.y >= 0.0f ? 1.0f : -1.0f,
                    N.z >= 0.0f ? 1.0f : -1.0f);

  float3 dPdx = float3(0.0f);
  float3 dPdy = float3(0.0f);
#if defined(GPU_FRAGMENT_SHADER) || defined(GLSL_CPP_STUBS)
  float lod_bias = texture_lod_bias_get(kg);
  dPdx = gpu_dfdx(P_s) * lod_bias;
  dPdy = gpu_dfdy(P_s) * lod_bias;
#endif

  /* Compute projection plane UVs, analytic screen-space derivatives (free of sign-flip seams),
   * and right-handed tangent frames (T, B, PlaneN). */
  const bool is_planar = (proj != 0);
  float sx = is_planar ? 1.0f : s.x;
  float sy = is_planar ? -1.0f : s.y;
  float sz = is_planar ? 1.0f : s.z;

  float2 uv_x = triplanar_rot2d(float2(sx * P_s.y, P_s.z) + offset.yz, rotation.x);
  float2 dx_x = triplanar_rot2d(float2(sx * dPdx.y, dPdx.z), rotation.x);
  float2 dy_x = triplanar_rot2d(float2(sx * dPdy.y, dPdy.z), rotation.x);

  float2 uv_y = triplanar_rot2d(float2(-sy * P_s.x, P_s.z) + offset.xz, rotation.y);
  float2 dx_y = triplanar_rot2d(float2(-sy * dPdx.x, dPdx.z), rotation.y);
  float2 dy_y = triplanar_rot2d(float2(-sy * dPdy.x, dPdy.z), rotation.y);

  float2 uv_z = triplanar_rot2d(float2(P_s.x, sz * P_s.y) + offset.xy, rotation.z);
  float2 dx_z = triplanar_rot2d(float2(dPdx.x, sz * dPdx.y), rotation.z);
  float2 dy_z = triplanar_rot2d(float2(dPdy.x, sz * dPdy.y), rotation.z);

  /* Single-axis Planar X / Y / Z mode (fast 1-tap). */
  if (is_planar) {
    float4 samp;
    float3 T, B, pN;
    float p_rot;
    if (proj == 2) {
      samp = triplanar_sample_2d(
          ima, uv_x, dx_x, dy_x, anti_tile, anti_tile_scale, anti_tile_jitter, use_cubic, normal_mode);
      T = float3(0.0f, 1.0f, 0.0f);
      B = float3(0.0f, 0.0f, 1.0f);
      pN = float3(s.x, 0.0f, 0.0f);
      p_rot = rotation.x;
    }
    else if (proj == 3) {
      samp = triplanar_sample_2d(
          ima, uv_y, dx_y, dy_y, anti_tile, anti_tile_scale, anti_tile_jitter, use_cubic, normal_mode);
      T = float3(1.0f, 0.0f, 0.0f);
      B = float3(0.0f, 0.0f, 1.0f);
      pN = float3(0.0f, s.y, 0.0f);
      p_rot = rotation.y;
    }
    else {
      samp = triplanar_sample_2d(
          ima, uv_z, dx_z, dy_z, anti_tile, anti_tile_scale, anti_tile_jitter, use_cubic, normal_mode);
      T = float3(1.0f, 0.0f, 0.0f);
      B = float3(0.0f, 1.0f, 0.0f);
      pN = float3(0.0f, 0.0f, s.z);
      p_rot = rotation.z;
    }

    alpha = samp.a;
    if (is_normal) {
      float3 n_res = triplanar_safe_normalize(
          triplanar_blend_plane_normal(samp.xyz, p_rot, N, T, B, pN, normal_mode));
      if (space == 1) {
        n_res = triplanar_safe_normalize(n_res * to_float3x3(obj.model_inverse));
      }
      color = float4(n_res * 0.5f + 0.5f, alpha);
    }
    else {
      color = samp;
    }
    return;
  }

  /* Triplanar blend weights. */
  float exp_b = max(blend, 0.01f);
  float3 w = pow(max(abs(N), float3(1e-5f)), float3(exp_b));
  w /= max(w.x + w.y + w.z, 1e-6f);

  const float h_contrast = max(height_contrast, 0.0f);
  const float h_mul = max(height_mul, 0.0f);

  /* Optional shared Height Map sampling BEFORE 1-tap stochastic choice so 1-tap & 3-tap
   * share identical height-driven axis probabilities. */
  if (h_contrast > 1e-4f && use_height_ima) {
    float hx = (w.x > 1e-4f) ? triplanar_sample_2d(height_ima,
                                                   uv_x,
                                                   dx_x,
                                                   dy_x,
                                                   anti_tile,
                                                   anti_tile_scale,
                                                   anti_tile_jitter,
                                                   false,
                                                   0)
                                   .r :
                               0.0f;
    float hy = (w.y > 1e-4f) ? triplanar_sample_2d(height_ima,
                                                   uv_y,
                                                   dx_y,
                                                   dy_y,
                                                   anti_tile,
                                                   anti_tile_scale,
                                                   anti_tile_jitter,
                                                   false,
                                                   0)
                                   .r :
                               0.0f;
    float hz = (w.z > 1e-4f) ? triplanar_sample_2d(height_ima,
                                                   uv_z,
                                                   dx_z,
                                                   dy_z,
                                                   anti_tile,
                                                   anti_tile_scale,
                                                   anti_tile_jitter,
                                                   false,
                                                   0)
                                   .r :
                               0.0f;
    float3 h_val = float3(hx, hy, hz) * h_mul;
    float3 h_w = w * (1.0f + h_val * h_contrast);
    float max_h = max(h_w.x, max(h_w.y, h_w.z));
    float depth = max(1.0f / (1.0f + h_contrast * 6.0f), 0.02f);
    w = max(h_w - float3(max_h - depth), float3(0.0f));
    w /= max(w.x + w.y + w.z, 1e-6f);
  }

  /* 1-Tap Stochastic mode: unbiased Monte Carlo plane selection via IGN + subpixel jitter.
   * Disabled in vertex shaders (no frag_co/screen derivatives -> deterministic 3-Tap for displacement). */
#if defined(GPU_FRAGMENT_SHADER)
  if (sample_mode == 1) {
    float2 px = floor(sd.frag_co.xy);
    float ign = fract(52.9829189f * fract(dot(px, float2(0.06711056f, 0.00583715f))));
    float px_scale = max(length(gpu_dfdx(sd.P)) + length(gpu_dfdy(sd.P)), 1e-6f);
    float sub_jitter = fract(dot(sd.P / px_scale, float3(0.371f, 0.593f, 0.817f)));
    float xi = fract(ign + sub_jitter);
    float4 samp;
    float3 T, B, pN;
    float p_rot;
    if (xi < w.x) {
      samp = triplanar_sample_2d(
          ima, uv_x, dx_x, dy_x, anti_tile, anti_tile_scale, anti_tile_jitter, use_cubic, normal_mode);
      T = float3(0.0f, s.x, 0.0f);
      B = float3(0.0f, 0.0f, 1.0f);
      pN = float3(s.x, 0.0f, 0.0f);
      p_rot = rotation.x;
    }
    else if (xi < w.x + w.y) {
      samp = triplanar_sample_2d(
          ima, uv_y, dx_y, dy_y, anti_tile, anti_tile_scale, anti_tile_jitter, use_cubic, normal_mode);
      T = float3(-s.y, 0.0f, 0.0f);
      B = float3(0.0f, 0.0f, 1.0f);
      pN = float3(0.0f, s.y, 0.0f);
      p_rot = rotation.y;
    }
    else {
      samp = triplanar_sample_2d(
          ima, uv_z, dx_z, dy_z, anti_tile, anti_tile_scale, anti_tile_jitter, use_cubic, normal_mode);
      T = float3(1.0f, 0.0f, 0.0f);
      B = float3(0.0f, s.z, 0.0f);
      pN = float3(0.0f, 0.0f, s.z);
      p_rot = rotation.z;
    }

    alpha = samp.a;
    if (is_normal) {
      float3 n_res = triplanar_safe_normalize(
          triplanar_blend_plane_normal(samp.xyz, p_rot, N, T, B, pN, normal_mode));
      if (space == 1) {
        n_res = triplanar_safe_normalize(n_res * to_float3x3(obj.model_inverse));
      }
      color = float4(n_res * 0.5f + 0.5f, alpha);
    }
    else {
      color = samp;
    }
    return;
  }
#endif

  /* True 3-Tap HDRP Triplanar sampling (skip negligible axes for performance on flat faces). */
  float4 sx_c = float4(0.0f);
  float4 sy_c = float4(0.0f);
  float4 sz_c = float4(0.0f);

  if (w.x > 1e-4f) {
    sx_c = triplanar_sample_2d(
        ima, uv_x, dx_x, dy_x, anti_tile, anti_tile_scale, anti_tile_jitter, use_cubic, normal_mode);
  }
  if (w.y > 1e-4f) {
    sy_c = triplanar_sample_2d(
        ima, uv_y, dx_y, dy_y, anti_tile, anti_tile_scale, anti_tile_jitter, use_cubic, normal_mode);
  }
  if (w.z > 1e-4f) {
    sz_c = triplanar_sample_2d(
        ima, uv_z, dx_z, dy_z, anti_tile, anti_tile_scale, anti_tile_jitter, use_cubic, normal_mode);
  }

  /* Fallback self-height blend from tap luminance when Height Contrast > 0 and no shared
   * Height Map image is assigned (color/scalar textures only). */
  if (h_contrast > 1e-4f && !use_height_ima && !is_normal) {
    const float3 luma_w = float3(0.2126f, 0.7152f, 0.0722f);
    float3 h_val = float3(dot(sx_c.rgb, luma_w), dot(sy_c.rgb, luma_w), dot(sz_c.rgb, luma_w)) *
                   h_mul;
    float3 h_w = w * (1.0f + max(h_val, float3(0.0f)) * h_contrast);
    float max_h = max(h_w.x, max(h_w.y, h_w.z));
    float depth = max(1.0f / (1.0f + h_contrast * 6.0f), 0.02f);
    w = max(h_w - float3(max_h - depth), float3(0.0f));
    w /= max(w.x + w.y + w.z, 1e-6f);
  }

  if (is_normal) {
    float3 nx = (w.x > 1e-4f) ?
                    triplanar_blend_plane_normal(sx_c.xyz,
                                                 rotation.x,
                                                 N,
                                                 float3(0.0f, s.x, 0.0f),
                                                 float3(0.0f, 0.0f, 1.0f),
                                                 float3(s.x, 0.0f, 0.0f),
                                                 normal_mode) :
                    float3(0.0f);
    float3 ny = (w.y > 1e-4f) ?
                    triplanar_blend_plane_normal(sy_c.xyz,
                                                 rotation.y,
                                                 N,
                                                 float3(-s.y, 0.0f, 0.0f),
                                                 float3(0.0f, 0.0f, 1.0f),
                                                 float3(0.0f, s.y, 0.0f),
                                                 normal_mode) :
                    float3(0.0f);
    float3 nz = (w.z > 1e-4f) ?
                    triplanar_blend_plane_normal(sz_c.xyz,
                                                 rotation.z,
                                                 N,
                                                 float3(1.0f, 0.0f, 0.0f),
                                                 float3(0.0f, s.z, 0.0f),
                                                 float3(0.0f, 0.0f, s.z),
                                                 normal_mode) :
                    float3(0.0f);

    float3 n_res = triplanar_safe_normalize(nx * w.x + ny * w.y + nz * w.z);
    if (space == 1) {
      n_res = triplanar_safe_normalize(n_res * to_float3x3(obj.model_inverse));
    }
    alpha = sx_c.a * w.x + sy_c.a * w.y + sz_c.a * w.z;
    color = float4(n_res * 0.5f + 0.5f, alpha);
  }
  else {
    color = sx_c * w.x + sy_c * w.y + sz_c * w.z;
    alpha = color.a;
  }
}

/** \} */
