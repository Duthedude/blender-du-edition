/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Deferred Decal Projection Pass for EEVEE.
 *
 * Renders 3D unit boxes for each active DecalProjector, reconstructs world position from
 * HiZ depth + smooth prepass normal + object ID, and patches the GBuffer closures and
 * initial emission buffer in-place without modifying scene material shaders.
 */

#pragma once

#include "draw_model.bsl.hh"
#include "draw_view.bsl.hh"
#include "eevee_bxdf_lut_lib.bsl.hh"
#include "eevee_closure.bsl.hh"
#include "eevee_defines.hh"
#include "eevee_gbuffer_types.bsl.hh"
#include "eevee_hiz.bsl.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "eevee_utility_tx.bsl.hh"
#include "gpu_shader_math_base.bsl.hh"
#include "gpu_shader_utildefines.bsl.hh"

namespace eevee::deferred::decal {

/* Must match DecalPackedParams in BKE_decal_projector.hh. */
struct DecalGPUData {
  float4x4 world_to_decal;
  float4x4 normal_to_world;
  float4x4 decal_to_world;
  float4 size_opacity;
  float4 pivot_edge_fade;
  float4 uv_scale_bias;
  float4 fade_params;
  float4 base_color;
  float4 alpha_params;
  float4 color_params;
  float4 proj_params0;
  float4 proj_params1;
  float4 height_params;
  float4 pbr_scalar;
  float4 remap0;
  float4 remap1;
  float4 emission_color;
  uint affects_flags;
  uint tex_flags;
  uint object_layer_mask;
  uint collection_bit;
  int use_layer_mask;
  int linking_mode;
  int color_blend_mode;
  int custom_alpha_channel;
  int height_source;
  int height_channel;
  int height_parallax_mode;
  int flags0;
  int normal_blend_src;
  int proc_blend_mode;
  int bump_blend_mode;
  int _pad_end;
};

#define DECAL_TEX_BASE (1u << 0u)
#define DECAL_TEX_CUSTOM_ALPHA (1u << 1u)
#define DECAL_TEX_NORMAL (1u << 2u)
#define DECAL_TEX_HEIGHT (1u << 3u)
#define DECAL_TEX_MASK (1u << 4u)
#define DECAL_TEX_EMISSIVE (1u << 5u)

#define DECAL_AFFECT_ALBEDO (1u << 0u)
#define DECAL_AFFECT_NORMAL (1u << 1u)
#define DECAL_AFFECT_MASK (1u << 2u)
#define DECAL_AFFECT_EMISSION (1u << 3u)

#define DECAL_FLAG0_WRAP_AROUND (1 << 0)
#define DECAL_FLAG0_TRIPLANAR (1 << 1)
#define DECAL_FLAG0_TRIPLANAR_WORLD (1 << 2)
#define DECAL_FLAG0_CUSTOM_ALPHA (1 << 3)
#define DECAL_FLAG0_UNPACK_NORMAL (1 << 4)
#define DECAL_FLAG0_INVERT_NORMAL_Y (1 << 5)
#define DECAL_FLAG0_NORMAL_ADDITIVE (1 << 6)
#define DECAL_FLAG0_PROC_NORMAL (1 << 7)
#define DECAL_FLAG0_PROC_INVERT (1 << 8)
#define DECAL_FLAG0_HEIGHT_INVERT (1 << 9)
#define DECAL_FLAG0_HEIGHT_BUMP (1 << 10)
#define DECAL_FLAG0_HEIGHT_BUMP_INVERT (1 << 11)
#define DECAL_FLAG0_HEIGHT_CLIP_EDGES (1 << 12)
#define DECAL_FLAG0_NORMAL_ALPHA_ROUGHNESS (1 << 13)
#define DECAL_FLAG0_INVERT_ROUGHNESS (1 << 14)
#define DECAL_FLAG0_ANGLE_FADE (1 << 15)
#define DECAL_FLAG0_SCALE_INVARIANT (1 << 16)
#define DECAL_FLAG0_ALPHA_CLIP (1 << 17)

struct DecalPass {
  [[storage(DECAL_BUF_SLOT, read)]] const DecalGPUData (&decal_buf)[];

  [[sampler(4)]] sampler2D base_map;
  [[sampler(5)]] sampler2D alpha_map;
  [[sampler(6)]] sampler2D normal_map;
  [[sampler(7)]] sampler2D height_map;
  [[sampler(8)]] sampler2D mask_map;
  [[sampler(9)]] sampler2D emissive_map;

  [[sampler(OBJECT_ID_TEX_SLOT)]] usampler2D object_id_tx;
  [[sampler(PREPASS_NORMAL_TEX_SLOT)]] sampler2D prepass_normal_tx;

  [[image(0, read_write, SFLOAT_16_16_16_16)]] image2D combined_img;
  [[image(GBUF_CLOSURE_SLOT, read_write, UNORM_10_10_10_2)]] image2DArray gbuf_closure_img;
  [[image(GBUF_NORMAL_SLOT, read_write, UNORM_16_16)]] image2DArray gbuf_normal_img;
  [[image(GBUF_HEADER_SLOT, read_write, UINT_32)]] uimage2DArray gbuf_header_img;

  [[push_constant]] int decal_idx;
};

float decal_sat(float x)
{
  return clamp(x, 0.0f, 1.0f);
}

float3 decal_sat3(float3 x)
{
  return clamp(x, float3(0.0f), float3(1.0f));
}

float3 decal_safe_normalize(float3 v)
{
  float len2 = dot(v, v);
  return (len2 > 1e-10f) ? (v * inversesqrt(len2)) : float3(0.0f, 0.0f, 1.0f);
}

float decal_angle_fade(float cos_end, float cos_start, float cos_theta)
{
  if (cos_start <= cos_end + 1e-5f) {
    return (cos_theta >= cos_end) ? 1.0f : 0.0f;
  }
  return smoothstep(cos_end, cos_start, cos_theta);
}

float decal_distance_fade(float start_dist, float draw_dist, float dist_cam)
{
  if (start_dist >= draw_dist - 1e-4f) {
    return (dist_cam <= draw_dist) ? 1.0f : 0.0f;
  }
  return 1.0f - smoothstep(start_dist, draw_dist, dist_cam);
}

float decal_extract_channel(float4 c, int channel)
{
  if (channel == 1) {
    return c.g;
  }
  if (channel == 2) {
    return c.b;
  }
  if (channel == 3) {
    return c.a;
  }
  if (channel == 4) {
    return dot(c.rgb, float3(0.2126729f, 0.7151522f, 0.0721750f));
  }
  return c.r;
}

float decal_apply_alpha_sharpness(float a, float sharpness)
{
  if (sharpness <= 1.0f) {
    return a;
  }
  float half_w = 0.5f / sharpness;
  return smoothstep(decal_sat(0.5f - half_w), decal_sat(0.5f + half_w), a);
}

float3 decal_blend_normals_rnm(float3 base_n, float3 detail_n)
{
  float3 t = base_n + float3(0.0f, 0.0f, 1.0f);
  float3 u = detail_n * float3(-1.0f, -1.0f, 1.0f);
  return decal_safe_normalize(t * (dot(t, u) / max(t.z, 1e-4f)) - u);
}

float3 decal_unpack_normal(float4 sample_col, bool unpack_rgb, bool invert_y)
{
  float3 n = sample_col.xyz * 2.0f - 1.0f;
  if (unpack_rgb) {
    /* Detect DXT5nm/BC5-style packed normals where Z is constant ~0 or ~1. */
    if (sample_col.b < 0.1f && sample_col.a > 0.01f && sample_col.a < 0.99f) {
      float nx = sample_col.a * 2.0f - 1.0f;
      float ny = sample_col.g * 2.0f - 1.0f;
      n = float3(nx, ny, sqrt(max(0.0f, 1.0f - nx * nx - ny * ny)));
    }
    else if (sample_col.b > 0.98f || sample_col.b < 0.02f) {
      float nx = sample_col.r * 2.0f - 1.0f;
      float ny = sample_col.g * 2.0f - 1.0f;
      n = float3(nx, ny, sqrt(max(0.0f, 1.0f - nx * nx - ny * ny)));
    }
  }
  if (invert_y) {
    n.y = -n.y;
  }
  return decal_safe_normalize(n);
}

float decal_blend_soft_light_ch(float b, float s)
{
  if (s <= 0.5f) {
    return b - (1.0f - 2.0f * s) * b * (1.0f - b);
  }
  float d = (b <= 0.25f) ? (((16.0f * b - 12.0f) * b + 4.0f) * b) : sqrt(max(b, 0.0f));
  return b + (2.0f * s - 1.0f) * (d - b);
}

float3 decal_blend_color(float3 base_rgb, float3 decal_rgb, int mode, float strength)
{
  float3 res = decal_rgb;
  if (mode == 1) {
    res = base_rgb * decal_rgb;
  }
  else if (mode == 2) {
    res = base_rgb + decal_rgb;
  }
  else if (mode == 3) {
    res = float3(1.0f) - (float3(1.0f) - base_rgb) * (float3(1.0f) - decal_rgb);
  }
  else if (mode == 4) {
    res = float3((base_rgb.x < 0.5f) ? (2.0f * base_rgb.x * decal_rgb.x) :
                                       (1.0f - 2.0f * (1.0f - base_rgb.x) * (1.0f - decal_rgb.x)),
                 (base_rgb.y < 0.5f) ? (2.0f * base_rgb.y * decal_rgb.y) :
                                       (1.0f - 2.0f * (1.0f - base_rgb.y) * (1.0f - decal_rgb.y)),
                 (base_rgb.z < 0.5f) ? (2.0f * base_rgb.z * decal_rgb.z) :
                                       (1.0f - 2.0f * (1.0f - base_rgb.z) * (1.0f - decal_rgb.z)));
  }
  else if (mode == 5) {
    res = float3(decal_blend_soft_light_ch(decal_sat(base_rgb.x), decal_sat(decal_rgb.x)),
                 decal_blend_soft_light_ch(decal_sat(base_rgb.y), decal_sat(decal_rgb.y)),
                 decal_blend_soft_light_ch(decal_sat(base_rgb.z), decal_sat(decal_rgb.z)));
  }
  else if (mode == 6) {
    res = float3((decal_rgb.x < 0.5f) ? (2.0f * base_rgb.x * decal_rgb.x) :
                                        (1.0f - 2.0f * (1.0f - base_rgb.x) * (1.0f - decal_rgb.x)),
                 (decal_rgb.y < 0.5f) ? (2.0f * base_rgb.y * decal_rgb.y) :
                                        (1.0f - 2.0f * (1.0f - base_rgb.y) * (1.0f - decal_rgb.y)),
                 (decal_rgb.z < 0.5f) ? (2.0f * base_rgb.z * decal_rgb.z) :
                                        (1.0f - 2.0f * (1.0f - base_rgb.z) * (1.0f - decal_rgb.z)));
  }
  else if (mode == 7) {
    res = float3((decal_rgb.x <= 1e-4f) ? 0.0f : (1.0f - decal_sat((1.0f - base_rgb.x) / decal_rgb.x)),
                 (decal_rgb.y <= 1e-4f) ? 0.0f : (1.0f - decal_sat((1.0f - base_rgb.y) / decal_rgb.y)),
                 (decal_rgb.z <= 1e-4f) ? 0.0f : (1.0f - decal_sat((1.0f - base_rgb.z) / decal_rgb.z)));
  }
  else if (mode == 8) {
    res = float3((decal_rgb.x >= 0.9999f) ? 1.0f : decal_sat(base_rgb.x / max(1.0f - decal_rgb.x, 1e-4f)),
                 (decal_rgb.y >= 0.9999f) ? 1.0f : decal_sat(base_rgb.y / max(1.0f - decal_rgb.y, 1e-4f)),
                 (decal_rgb.z >= 0.9999f) ? 1.0f : decal_sat(base_rgb.z / max(1.0f - decal_rgb.z, 1e-4f)));
  }
  else if (mode == 9) {
    res = abs(base_rgb - decal_rgb);
  }
  else if (mode == 10) {
    res = max(base_rgb - decal_rgb, float3(0.0f));
  }
  return mix(decal_rgb, res, strength);
}

float2 decal_texel_size(sampler2D img)
{
  int2 sz = textureSize(img, 0);
  if (sz.x <= 0 || sz.y <= 0) {
    return float2(1.0f / 1024.0f);
  }
  return float2(1.0f / float(sz.x), 1.0f / float(sz.y));
}

float decal_sample_raw_alpha(const DecalGPUData d,
                             float2 uv,
                             float2 ddx_uv,
                             float2 ddy_uv,
                             sampler2D base_map,
                             sampler2D alpha_map)
{
  bool use_custom = (d.flags0 & DECAL_FLAG0_CUSTOM_ALPHA) != 0;
  if (use_custom && (d.tex_flags & DECAL_TEX_CUSTOM_ALPHA) != 0u) {
    return decal_extract_channel(textureGrad(alpha_map, uv, ddx_uv, ddy_uv), d.custom_alpha_channel);
  }
  if ((d.tex_flags & DECAL_TEX_BASE) != 0u) {
    return textureGrad(base_map, uv, ddx_uv, ddy_uv).a;
  }
  return 1.0f;
}

float decal_sample_blurred_alpha(const DecalGPUData d,
                                 float2 uv,
                                 float2 ddx_uv,
                                 float2 ddy_uv,
                                 sampler2D base_map,
                                 sampler2D alpha_map)
{
  float blur = d.alpha_params.z;
  if (blur <= 0.001f) {
    return decal_sample_raw_alpha(d, uv, ddx_uv, ddy_uv, base_map, alpha_map);
  }
  bool use_custom = (d.flags0 & DECAL_FLAG0_CUSTOM_ALPHA) != 0 &&
                    (d.tex_flags & DECAL_TEX_CUSTOM_ALPHA) != 0u;
  float2 texel = use_custom ? decal_texel_size(alpha_map) : decal_texel_size(base_map);
  float2 o = texel * blur;
  float a = decal_sample_raw_alpha(d, uv, ddx_uv, ddy_uv, base_map, alpha_map) * 0.227027f;
  a += (decal_sample_raw_alpha(d, uv + float2(o.x, 0.0f), ddx_uv, ddy_uv, base_map, alpha_map) +
        decal_sample_raw_alpha(d, uv - float2(o.x, 0.0f), ddx_uv, ddy_uv, base_map, alpha_map)) *
       0.1945946f;
  a += (decal_sample_raw_alpha(d, uv + float2(0.0f, o.y), ddx_uv, ddy_uv, base_map, alpha_map) +
        decal_sample_raw_alpha(d, uv - float2(0.0f, o.y), ddx_uv, ddy_uv, base_map, alpha_map)) *
       0.1945946f;
  a += (decal_sample_raw_alpha(d, uv + float2(o.x, o.y), ddx_uv, ddy_uv, base_map, alpha_map) +
        decal_sample_raw_alpha(d, uv - float2(o.x, o.y), ddx_uv, ddy_uv, base_map, alpha_map)) *
       0.0945946f;
  a += (decal_sample_raw_alpha(d, uv + float2(-o.x, o.y), ddx_uv, ddy_uv, base_map, alpha_map) +
        decal_sample_raw_alpha(d, uv + float2(o.x, -o.y), ddx_uv, ddy_uv, base_map, alpha_map)) *
       0.0945946f;
  return a;
}

float decal_sample_active_alpha(const DecalGPUData d,
                                float2 uv,
                                float2 ddx_uv,
                                float2 ddy_uv,
                                sampler2D base_map,
                                sampler2D alpha_map)
{
  float a = decal_sample_blurred_alpha(d, uv, ddx_uv, ddy_uv, base_map, alpha_map);
  a = decal_sat(a * d.base_color.a * d.alpha_params.x);
  return decal_apply_alpha_sharpness(a, d.alpha_params.y);
}

float3 decal_compute_proc_normal(const DecalGPUData d,
                                 float2 uv,
                                 float2 ddx_uv,
                                 float2 ddy_uv,
                                 sampler2D base_map,
                                 sampler2D alpha_map)
{
  bool use_custom = (d.flags0 & DECAL_FLAG0_CUSTOM_ALPHA) != 0 &&
                    (d.tex_flags & DECAL_TEX_CUSTOM_ALPHA) != 0u;
  float2 texel = use_custom ? decal_texel_size(alpha_map) : decal_texel_size(base_map);
  float2 delta = texel * max(d.proj_params1.z, 0.01f);

  float tl = decal_sample_active_alpha(d, uv + float2(-delta.x, delta.y), ddx_uv, ddy_uv, base_map, alpha_map);
  float t = decal_sample_active_alpha(d, uv + float2(0.0f, delta.y), ddx_uv, ddy_uv, base_map, alpha_map);
  float tr = decal_sample_active_alpha(d, uv + float2(delta.x, delta.y), ddx_uv, ddy_uv, base_map, alpha_map);
  float l = decal_sample_active_alpha(d, uv + float2(-delta.x, 0.0f), ddx_uv, ddy_uv, base_map, alpha_map);
  float r = decal_sample_active_alpha(d, uv + float2(delta.x, 0.0f), ddx_uv, ddy_uv, base_map, alpha_map);
  float bl = decal_sample_active_alpha(d, uv + float2(-delta.x, -delta.y), ddx_uv, ddy_uv, base_map, alpha_map);
  float b = decal_sample_active_alpha(d, uv + float2(0.0f, -delta.y), ddx_uv, ddy_uv, base_map, alpha_map);
  float br = decal_sample_active_alpha(d, uv + float2(delta.x, -delta.y), ddx_uv, ddy_uv, base_map, alpha_map);

  float dx = ((tr + 2.0f * r + br) - (tl + 2.0f * l + bl)) * 0.25f;
  float dy = ((tl + 2.0f * t + tr) - (bl + 2.0f * b + br)) * 0.25f;
  if ((d.flags0 & DECAL_FLAG0_PROC_INVERT) != 0) {
    dx = -dx;
    dy = -dy;
  }
  return decal_safe_normalize(float3(-dx * d.proj_params1.y, -dy * d.proj_params1.y, 1.0f));
}

float decal_sample_height(const DecalGPUData d,
                          float2 uv,
                          float2 ddx_uv,
                          float2 ddy_uv,
                          sampler2D base_map,
                          sampler2D alpha_map,
                          sampler2D normal_map,
                          sampler2D height_map)
{
  float h = 0.5f;
  if (d.height_source == 0 && (d.tex_flags & DECAL_TEX_HEIGHT) != 0u) {
    h = decal_extract_channel(textureGrad(height_map, uv, ddx_uv, ddy_uv), d.height_channel);
  }
  else if (d.height_source == 1) {
    h = decal_sample_raw_alpha(d, uv, ddx_uv, ddy_uv, base_map, alpha_map);
  }
  else if (d.height_source == 2 && (d.tex_flags & DECAL_TEX_BASE) != 0u) {
    h = textureGrad(base_map, uv, ddx_uv, ddy_uv).a;
  }
  else if (d.height_source == 3 && (d.tex_flags & DECAL_TEX_NORMAL) != 0u) {
    h = textureGrad(normal_map, uv, ddx_uv, ddy_uv).a;
  }
  if ((d.flags0 & DECAL_FLAG0_HEIGHT_INVERT) != 0) {
    h = 1.0f - h;
  }
  return h;
}

float2 decal_height_texel_size(const DecalGPUData d,
                               sampler2D base_map,
                               sampler2D alpha_map,
                               sampler2D normal_map,
                               sampler2D height_map)
{
  if (d.height_source == 0 && (d.tex_flags & DECAL_TEX_HEIGHT) != 0u) {
    return decal_texel_size(height_map);
  }
  if (d.height_source == 1 && (d.flags0 & DECAL_FLAG0_CUSTOM_ALPHA) != 0 &&
      (d.tex_flags & DECAL_TEX_CUSTOM_ALPHA) != 0u)
  {
    return decal_texel_size(alpha_map);
  }
  if (d.height_source == 3 && (d.tex_flags & DECAL_TEX_NORMAL) != 0u) {
    return decal_texel_size(normal_map);
  }
  return decal_texel_size(base_map);
}

float3 decal_compute_height_bump(const DecalGPUData d,
                                 float2 uv,
                                 float2 ddx_uv,
                                 float2 ddy_uv,
                                 sampler2D base_map,
                                 sampler2D alpha_map,
                                 sampler2D normal_map,
                                 sampler2D height_map)
{
  float2 texel = decal_height_texel_size(d, base_map, alpha_map, normal_map, height_map);
  float2 delta = texel * max(d.height_params.x, 0.01f);

  float tl = decal_sample_height(d, uv + float2(-delta.x, delta.y), ddx_uv, ddy_uv, base_map, alpha_map, normal_map, height_map);
  float t = decal_sample_height(d, uv + float2(0.0f, delta.y), ddx_uv, ddy_uv, base_map, alpha_map, normal_map, height_map);
  float tr = decal_sample_height(d, uv + float2(delta.x, delta.y), ddx_uv, ddy_uv, base_map, alpha_map, normal_map, height_map);
  float l = decal_sample_height(d, uv + float2(-delta.x, 0.0f), ddx_uv, ddy_uv, base_map, alpha_map, normal_map, height_map);
  float r = decal_sample_height(d, uv + float2(delta.x, 0.0f), ddx_uv, ddy_uv, base_map, alpha_map, normal_map, height_map);
  float bl = decal_sample_height(d, uv + float2(-delta.x, -delta.y), ddx_uv, ddy_uv, base_map, alpha_map, normal_map, height_map);
  float b = decal_sample_height(d, uv + float2(0.0f, -delta.y), ddx_uv, ddy_uv, base_map, alpha_map, normal_map, height_map);
  float br = decal_sample_height(d, uv + float2(delta.x, -delta.y), ddx_uv, ddy_uv, base_map, alpha_map, normal_map, height_map);

  float dx = ((tr + 2.0f * r + br) - (tl + 2.0f * l + bl)) * 0.25f;
  float dy = ((tl + 2.0f * t + tr) - (bl + 2.0f * b + br)) * 0.25f;
  if ((d.flags0 & DECAL_FLAG0_HEIGHT_BUMP_INVERT) != 0) {
    dx = -dx;
    dy = -dy;
  }
  return decal_safe_normalize(float3(-dx * d.proj_params1.w, -dy * d.proj_params1.w, 1.0f));
}

float2 decal_apply_pom(const DecalGPUData d,
                       float2 uv,
                       float3 view_dir_ts,
                       float2 uv_scale,
                       float2 ddx_uv,
                       float2 ddy_uv,
                       sampler2D base_map,
                       sampler2D alpha_map,
                       sampler2D normal_map,
                       sampler2D height_map)
{
  float amp = d.height_params.y;
  float center = d.height_params.z;
  if (d.height_parallax_mode <= 0 || amp <= 1e-5f) {
    return uv;
  }
  float abs_vz = abs(view_dir_ts.z);
  float grazing_fade = smoothstep(0.05f, 0.25f, abs_vz);
  if (grazing_fade <= 1e-4f) {
    return uv;
  }
  float2 span = (view_dir_ts.xy / max(abs_vz, 0.15f)) * (amp * grazing_fade) * uv_scale;

  if (d.height_parallax_mode == 1) {
    float h = decal_sample_height(d, uv, ddx_uv, ddy_uv, base_map, alpha_map, normal_map, height_map);
    return uv + span * (h - center);
  }

  int min_steps = clamp(int(d.remap1.z + 0.5f), 2, 64);
  int max_steps = clamp(int(d.remap1.w + 0.5f), min_steps, 128);
  int num_steps = int(round(mix(float(max_steps), float(min_steps), decal_sat(abs_vz))));

  float layer_step = 1.0f / float(num_steps);
  float2 delta_uv = span * layer_step;

  float curr_layer = 1.0f;
  float2 curr_uv = uv + span * (1.0f - center);
  float curr_h = decal_sample_height(d, curr_uv, ddx_uv, ddy_uv, base_map, alpha_map, normal_map, height_map);

  float prev_layer = curr_layer;
  float2 prev_uv = curr_uv;
  float prev_h = curr_h;

  for (int i = 0; i < 128; i++) {
    if (i >= num_steps || curr_h >= curr_layer) {
      break;
    }
    prev_layer = curr_layer;
    prev_uv = curr_uv;
    prev_h = curr_h;
    curr_layer -= layer_step;
    curr_uv -= delta_uv;
    curr_h = decal_sample_height(d, curr_uv, ddx_uv, ddy_uv, base_map, alpha_map, normal_map, height_map);
  }

  float2 mid_uv = 0.5f * (prev_uv + curr_uv);
  float mid_layer = 0.5f * (prev_layer + curr_layer);
  float mid_h = decal_sample_height(d, mid_uv, ddx_uv, ddy_uv, base_map, alpha_map, normal_map, height_map);
  if (mid_h >= mid_layer) {
    curr_uv = mid_uv;
    curr_layer = mid_layer;
    curr_h = mid_h;
  }
  else {
    prev_uv = mid_uv;
    prev_layer = mid_layer;
    prev_h = mid_h;
  }

  float after_diff = curr_h - curr_layer;
  float before_diff = prev_layer - prev_h;
  float weight = decal_sat(before_diff / max(after_diff + before_diff, 1e-5f));
  return mix(prev_uv, curr_uv, weight);
}

bool decal_receiver_passes(const DecalGPUData d, const ObjectInfos oi)
{
  if (d.use_layer_mask != 0 && (oi.decal_layer_mask & d.object_layer_mask) == 0u) {
    return false;
  }
  if (d.collection_bit != 0u) {
    bool in_coll = (oi.decal_collection_bits & d.collection_bit) != 0u;
    if (d.linking_mode == 0 && !in_coll) {
      return false;
    }
    if (d.linking_mode == 1 && in_coll) {
      return false;
    }
  }
  return true;
}

float3 decal_f_brdf_multi_scatter(float3 f0, float3 f90, eevee::lut::GGXBrdfData lut)
{
  float3 fss_ess = f0 * lut.scale + f90 * lut.bias;
  float ess = lut.scale + lut.bias;
  float ems = 1.0f - ess;
  float3 favg = f0 + (f90 - f0) / 21.0f;
  return fss_ess / max(float3(1.0f) - ems * favg, float3(1e-4f));
}

float3 decal_f82_tint(float3 f0, float3 f82, float cos_theta, eevee::lut::GGXBrdfData lut)
{
  float3 reflectance = decal_f_brdf_multi_scatter(f0, float3(1.0f), lut);
  constexpr float f = 6.0f / 7.0f;
  constexpr float f5 = (f * f) * (f * f) * f;
  constexpr float f6 = (f * f) * (f * f) * (f * f);
  float3 f_schlick = mix(f0, float3(1.0f), f5);
  float3 b = f_schlick * (7.0f / f6) * (1.0f - f82);
  return max(reflectance - b * lut.metal_bias, float3(0.0f));
}

ClosureUndetermined decal_unpack_gbuf_closure(gbuffer::GBufferMode bin_mode,
                                              float3 N,
                                              float4 data0,
                                              float4 data1)
{
  ClosureUndetermined cl = closure_new(gbuffer::mode_to_closure_type(uint(bin_mode)));
  cl.color = gbuffer::closure_color_unpack(data0);
  cl.N = N;
  switch (bin_mode) {
    case gbuffer::GBUF_REFLECTION:
      gbuffer::Reflection::unpack_additional(cl, data1);
      break;
    case gbuffer::GBUF_REFLECTION_COLORLESS:
      gbuffer::ReflectionColorless::unpack_additional(cl, data0);
      break;
    case gbuffer::GBUF_REFRACTION:
      gbuffer::Refraction::unpack_additional(cl, data1);
      break;
    case gbuffer::GBUF_REFRACTION_COLORLESS:
      gbuffer::RefractionColorless::unpack_additional(cl, data0);
      break;
    case gbuffer::GBUF_THIN_REFRACTION:
      gbuffer::ThinRefraction::unpack_additional(cl, data1);
      break;
    case gbuffer::GBUF_THIN_REFRACTION_COLORLESS:
      gbuffer::ThinRefractionColorless::unpack_additional(cl, data0);
      break;
    case gbuffer::GBUF_SUBSURFACE:
      gbuffer::Subsurface::unpack_additional(cl, data1);
      break;
    default:
      break;
  }
  return cl;
}

gbuffer::ClosurePacking decal_pack_gbuf_closure(ClosureUndetermined cl)
{
  gbuffer::ClosurePacking cl_packed;
  cl_packed.mode = gbuffer::closure_type_to_mode(cl.type, gbuffer::color_is_grayscale(cl.color));
  if (cl.weight() <= CLOSURE_WEIGHT_CUTOFF || cl.type == CLOSURE_NONE_ID) {
    cl_packed.mode = gbuffer::GBUF_NONE;
  }
  cl_packed.N = cl.N;
  cl_packed.data0 = gbuffer::closure_color_pack(cl.color);
  cl_packed.data1 = float4(0.0f);
  switch (cl_packed.mode) {
    case gbuffer::GBUF_REFLECTION:
      gbuffer::Reflection::pack_additional(cl_packed, cl);
      break;
    case gbuffer::GBUF_REFLECTION_COLORLESS:
      gbuffer::ReflectionColorless::pack_additional(cl_packed, cl);
      break;
    case gbuffer::GBUF_REFRACTION:
      gbuffer::Refraction::pack_additional(cl_packed, cl);
      break;
    case gbuffer::GBUF_REFRACTION_COLORLESS:
      gbuffer::RefractionColorless::pack_additional(cl_packed, cl);
      break;
    case gbuffer::GBUF_THIN_REFRACTION:
      gbuffer::ThinRefraction::pack_additional(cl_packed, cl);
      break;
    case gbuffer::GBUF_THIN_REFRACTION_COLORLESS:
      gbuffer::ThinRefractionColorless::pack_additional(cl_packed, cl);
      break;
    case gbuffer::GBUF_SUBSURFACE:
      gbuffer::Subsurface::pack_additional(cl_packed, cl);
      break;
    default:
      break;
  }
  return cl_packed;
}

float3 decal_tangent_plane_step(const ViewMatrices &view,
                                float2 next_screen_uv,
                                float3 P,
                                float3 geom_n,
                                float3 fallback_dP)
{
  float3 P0 = view.point_screen_to_world(float3(next_screen_uv, 0.1f));
  float3 P1 = view.point_screen_to_world(float3(next_screen_uv, 0.9f));
  float3 R = P1 - P0;
  float r_len2 = dot(R, R);
  if (r_len2 <= 1e-12f) {
    return fallback_dP;
  }
  float denom = dot(R, geom_n);
  if (abs(denom) <= 0.02f * sqrt(r_len2)) {
    return fallback_dP;
  }
  float t = dot(P - P0, geom_n) / denom;
  float3 dP = (P0 + R * t) - P;
  float max_len = max(length(fallback_dP) * 4.0f, 0.5f);
  float dp_len = length(dP);
  if (dp_len > max_len && dp_len > 1e-6f) {
    dP *= max_len / dp_len;
  }
  return dP;
}

[[vertex]] void deferred_decal_vert([[vertex_id]] const int vert_id,
                                    [[resource_table]] const draw::View &views,
                                    [[resource_table]] const DecalPass &srt,
                                    [[position]] float4 &out_position)
{
  const DecalGPUData d = srt.decal_buf[srt.decal_idx];
  const float3x3 upper = float3x3(
      d.decal_to_world[0].xyz, d.decal_to_world[1].xyz, d.decal_to_world[2].xyz);
  int vid = vert_id;
  if (determinant(upper) < 0.0f) {
    int rem = vert_id % 3;
    vid = (rem == 1) ? (vert_id + 1) : ((rem == 2) ? (vert_id - 1) : vert_id);
  }

  /* 36-vertex unit cube [-0.5, 0.5]^3 with outward CCW winding. */
  const float3 corners[8] = {
      float3(-0.5f, -0.5f, -0.5f),
      float3(0.5f, -0.5f, -0.5f),
      float3(0.5f, 0.5f, -0.5f),
      float3(-0.5f, 0.5f, -0.5f),
      float3(-0.5f, -0.5f, 0.5f),
      float3(0.5f, -0.5f, 0.5f),
      float3(0.5f, 0.5f, 0.5f),
      float3(-0.5f, 0.5f, 0.5f),
  };
  const int indices[36] = {
      /* -Z */ 0, 2, 1, 0, 3, 2,
      /* +Z */ 4, 5, 6, 4, 6, 7,
      /* -Y */ 0, 1, 5, 0, 5, 4,
      /* +Y */ 3, 7, 6, 3, 6, 2,
      /* -X */ 0, 4, 7, 0, 7, 3,
      /* +X */ 1, 2, 6, 1, 6, 5,
  };

  float3 box_local = corners[indices[vid]] * max(d.size_opacity.xyz, float3(1e-4f));
  float3 world_pos = (d.decal_to_world * float4(box_local, 1.0f)).xyz;
  const ViewMatrices view = views.get(0);
  out_position = reverse_z::transform(view.point_world_to_homogenous(world_pos));
}

[[fragment]] void deferred_decal_frag([[frag_coord]] const float4 frag_co,
                                      [[resource_table]] const draw::View &views,
                                      [[resource_table]] const draw::Infos &obj_infos,
                                      [[resource_table]] const eevee::HiZ &hiz,
                                      [[resource_table]] const UtilityTexture &util_tx,
                                      [[resource_table]] const DecalPass &srt)
{
  const DecalGPUData d = srt.decal_buf[srt.decal_idx];
  float opacity = d.size_opacity.w;
  if (opacity <= 1e-4f) {
    return;
  }
  /* Alpha Clip decals are pure cutout projectors handled in Prepass/Shadow/RT; never paint
   * unclipped fringes onto surviving geometry or onto background surfaces inside the box. */
  if ((d.flags0 & DECAL_FLAG0_ALPHA_CLIP) != 0) {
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
  if (!decal_receiver_passes(d, oi)) {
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
  float3 geom_n = (dot(raw_pre_n, raw_pre_n) > 1e-3f) ? decal_safe_normalize(raw_pre_n * 2.0f - 1.0f) :
                                                        gbuf_base_N;
  float3 Ng = hdr.geometry_normal(gbuf_base_N);

  float3 d_right = decal_safe_normalize(d.normal_to_world[0].xyz);
  float3 d_up = decal_safe_normalize(d.normal_to_world[1].xyz);
  float3 d_back = decal_safe_normalize(d.normal_to_world[2].xyz);
  float3 n_local = decal_safe_normalize(
      float3(dot(geom_n, d_right), dot(geom_n, d_up), dot(geom_n, d_back)));

  bool is_triplanar = (d.flags0 & DECAL_FLAG0_TRIPLANAR) != 0;
  bool is_triplanar_ws = (d.flags0 & DECAL_FLAG0_TRIPLANAR_WORLD) != 0;
  bool is_wrap = !is_triplanar && (d.flags0 & DECAL_FLAG0_WRAP_AROUND) != 0;

  float2 uv_scale = d.uv_scale_bias.xy;
  float2 uv_bias = d.uv_scale_bias.zw;
  float2 decal_uv_ds = pos_ds.xy;
  float3 wrap_t = d_right;
  float3 wrap_b = d_up;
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
                             decal_sat(-slope_align / max(0.05f * min(sz.x, sz.y), 1e-4f));
    float2 wrap_offset = n_xy * ((d_meters * front_weight * d.proj_params0.x) /
                                 (1.0f + max(cos_theta, 0.0f)));
    decal_uv_ds = (p_meters + wrap_offset) / sz.xy + 0.5f;

    float c = dot(wrap_n, geom_n);
    if (c > -0.99f) {
      float inv_one_plus_c = 1.0f / max(1.0f + c, 1e-3f);
      wrap_t = decal_safe_normalize(
          wrap_t - (dot(wrap_t, geom_n) * inv_one_plus_c) * (wrap_n + geom_n));
      wrap_b = decal_safe_normalize(
          wrap_b - (dot(wrap_b, geom_n) * inv_one_plus_c) * (wrap_n + geom_n));
      wrap_n = geom_n;
    }
    else {
      wrap_t = -wrap_t;
      wrap_n = -wrap_n;
    }
  }

  if (!is_triplanar && (decal_uv_ds.x <= 0.0f || decal_uv_ds.x >= 1.0f ||
                        decal_uv_ds.y <= 0.0f || decal_uv_ds.y >= 1.0f))
  {
    return;
  }

  float fade = opacity;

  float edge_fade = d.pivot_edge_fade.w;
  if (edge_fade > 1e-4f) {
    float3 dist = float3(min(decal_uv_ds.x, 1.0f - decal_uv_ds.x),
                         min(decal_uv_ds.y, 1.0f - decal_uv_ds.y),
                         min(pos_ds.z, 1.0f - pos_ds.z));
    if (is_triplanar) {
      dist.xy = min(pos_ds.xy, 1.0f - pos_ds.xy);
    }
    float3 ef = smoothstep(
        float3(0.0f), float3(1.0f), decal_sat3(dist / max(edge_fade * 0.5f, 1e-4f)));
    fade *= (ef.x * ef.y * ef.z);
  }

  if ((d.flags0 & DECAL_FLAG0_ANGLE_FADE) != 0) {
    float cos_theta = dot(geom_n, d_back);
    fade *= decal_angle_fade(d.fade_params.y, d.fade_params.x, cos_theta);
  }

  float draw_dist = d.fade_params.z;
  if (draw_dist > 1e-3f && view.is_perspective()) {
    float dist_cam = length(P - view.position());
    float start_dist = draw_dist * d.fade_params.w;
    fade *= decal_distance_fade(start_dist, draw_dist, dist_cam);
  }

  if (fade <= 1e-4f) {
    return;
  }

  float2 uv_main = decal_uv_ds * uv_scale + uv_bias;
  float2 tri_tiling = float2(d.proj_params0.w, d.proj_params1.x);
  if (tri_tiling.x == 0.0f && tri_tiling.y == 0.0f) {
    tri_tiling = float2(1.0f);
  }
  float3 tri_coord = is_triplanar_ws ? P : pos_ds;
  float3 tri_norm = is_triplanar_ws ? geom_n : n_local;
  float3 tri_w = pow(max(abs(tri_norm), float3(1e-4f)), float3(d.proj_params0.z));
  tri_w /= (tri_w.x + tri_w.y + tri_w.z + 1e-5f);

  float2 uv_x = (tri_coord.zy * uv_scale) * tri_tiling + uv_bias;
  float2 uv_y = (tri_coord.xz * uv_scale) * tri_tiling + uv_bias;
  float2 uv_z = (tri_coord.xy * uv_scale) * tri_tiling + uv_bias;

  /* Analytic tangent-plane ray-intersection screen derivatives (halo-free at silhouettes). */
  float3 V = decal_safe_normalize(view.world_incident_vector(P));
  float cam_dist = max(length(P - view.position()), 0.05f);
  float approx_px = cam_dist * inv_vp.y;
  float3 fallback_dx = decal_safe_normalize(cross(geom_n, view.up())) * approx_px;
  float3 fallback_dy = decal_safe_normalize(cross(cross(view.up(), view.forward()), geom_n)) * approx_px;
  float3 dP_dx = decal_tangent_plane_step(view, screen_uv + float2(inv_vp.x, 0.0f), P, geom_n, fallback_dx);
  float3 dP_dy = decal_tangent_plane_step(view, screen_uv + float2(0.0f, inv_vp.y), P, geom_n, fallback_dy);

  float2 uv_ddx = float2(0.0f);
  float2 uv_ddy = float2(0.0f);
  float2 uvx_ddx = float2(0.0f);
  float2 uvx_ddy = float2(0.0f);
  float2 uvy_ddx = float2(0.0f);
  float2 uvy_ddy = float2(0.0f);
  float2 uvz_ddx = float2(0.0f);
  float2 uvz_ddy = float2(0.0f);

  if (is_triplanar) {
    float3 dt_dx = is_triplanar_ws ? dP_dx : ((d.world_to_decal * float4(dP_dx, 0.0f)).xyz / sz);
    float3 dt_dy = is_triplanar_ws ? dP_dy : ((d.world_to_decal * float4(dP_dy, 0.0f)).xyz / sz);
    uvx_ddx = (dt_dx.zy * uv_scale) * tri_tiling;
    uvx_ddy = (dt_dy.zy * uv_scale) * tri_tiling;
    uvy_ddx = (dt_dx.xz * uv_scale) * tri_tiling;
    uvy_ddy = (dt_dy.xz * uv_scale) * tri_tiling;
    uvz_ddx = (dt_dx.xy * uv_scale) * tri_tiling;
    uvz_ddy = (dt_dy.xy * uv_scale) * tri_tiling;
  }
  else {
    float3 dp_loc_dx = (d.world_to_decal * float4(dP_dx, 0.0f)).xyz;
    float3 dp_loc_dy = (d.world_to_decal * float4(dP_dy, 0.0f)).xyz;
    float2 world_scale_xy = max(float2(length(d.decal_to_world[0].xyz),
                                       length(d.decal_to_world[1].xyz)),
                                float2(1e-4f));
    float2 ws_size_xy = sz.xy * world_scale_xy;
    float2 ds_dx = is_wrap ? float2(dot(dP_dx, wrap_t), dot(dP_dx, wrap_b)) / ws_size_xy :
                             (dp_loc_dx.xy / sz.xy);
    float2 ds_dy = is_wrap ? float2(dot(dP_dy, wrap_t), dot(dP_dy, wrap_b)) / ws_size_xy :
                             (dp_loc_dy.xy / sz.xy);
    uv_ddx = ds_dx * uv_scale;
    uv_ddy = ds_dy * uv_scale;
  }

  /* Parallax / POM */
  if (d.height_parallax_mode > 0 && d.height_params.y > 1e-5f) {
    if (is_triplanar) {
      float3 s_axis = is_triplanar_ws ? sign(geom_n) : sign(n_local);
      s_axis = float3((s_axis.x == 0.0f) ? 1.0f : s_axis.x,
                      (s_axis.y == 0.0f) ? 1.0f : s_axis.y,
                      (s_axis.z == 0.0f) ? 1.0f : s_axis.z);
      float3 V_space = is_triplanar_ws ?
                           V :
                           float3(dot(V, d_right), dot(V, d_up), dot(V, d_back));
      float2 sc_tri = abs(uv_scale * tri_tiling);
      uv_x = decal_apply_pom(d, uv_x, float3(V_space.z, V_space.y, V_space.x * s_axis.x), sc_tri, uvx_ddx, uvx_ddy, srt.base_map, srt.alpha_map, srt.normal_map, srt.height_map);
      uv_y = decal_apply_pom(d, uv_y, float3(V_space.x, V_space.z, V_space.y * s_axis.y), sc_tri, uvy_ddx, uvy_ddy, srt.base_map, srt.alpha_map, srt.normal_map, srt.height_map);
      uv_z = decal_apply_pom(d, uv_z, float3(V_space.x, V_space.y, V_space.z * s_axis.z), sc_tri, uvz_ddx, uvz_ddy, srt.base_map, srt.alpha_map, srt.normal_map, srt.height_map);
    }
    else {
      float3 V_ts = is_wrap ? float3(dot(V, wrap_t), dot(V, wrap_b), dot(V, wrap_n)) :
                              float3(dot(V, d_right), dot(V, d_up), dot(V, d_back));
      uv_main = decal_apply_pom(d, uv_main, V_ts, abs(uv_scale), uv_ddx, uv_ddy, srt.base_map, srt.alpha_map, srt.normal_map, srt.height_map);
      if ((d.flags0 & DECAL_FLAG0_HEIGHT_CLIP_EDGES) != 0) {
        float2 uv_min = min(uv_bias, uv_bias + uv_scale);
        float2 uv_max = max(uv_bias, uv_bias + uv_scale);
        if (uv_main.x < uv_min.x || uv_main.x > uv_max.x || uv_main.y < uv_min.y || uv_main.y > uv_max.y) {
          return;
        }
      }
    }
  }

  /* Base color & active alpha. */
  float4 tex_col = float4(1.0f);
  if ((d.tex_flags & DECAL_TEX_BASE) != 0u) {
    if (is_triplanar) {
      float4 cx = textureGrad(srt.base_map, uv_x, uvx_ddx, uvx_ddy);
      float4 cy = textureGrad(srt.base_map, uv_y, uvy_ddx, uvy_ddy);
      float4 cz = textureGrad(srt.base_map, uv_z, uvz_ddx, uvz_ddy);
      tex_col = cx * tri_w.x + cy * tri_w.y + cz * tri_w.z;
    }
    else {
      tex_col = textureGrad(srt.base_map, uv_main, uv_ddx, uv_ddy);
    }
  }

  float3 decal_rgb = tex_col.rgb * d.base_color.rgb;
  float active_alpha = tex_col.a;
  if (d.alpha_params.z > 0.001f || (d.flags0 & DECAL_FLAG0_CUSTOM_ALPHA) != 0) {
    if (is_triplanar) {
      float ax = decal_sample_blurred_alpha(d, uv_x, uvx_ddx, uvx_ddy, srt.base_map, srt.alpha_map);
      float ay = decal_sample_blurred_alpha(d, uv_y, uvy_ddx, uvy_ddy, srt.base_map, srt.alpha_map);
      float az = decal_sample_blurred_alpha(d, uv_z, uvz_ddx, uvz_ddy, srt.base_map, srt.alpha_map);
      active_alpha = ax * tri_w.x + ay * tri_w.y + az * tri_w.z;
    }
    else {
      active_alpha = decal_sample_blurred_alpha(d, uv_main, uv_ddx, uv_ddy, srt.base_map, srt.alpha_map);
    }
  }
  active_alpha = decal_sat(active_alpha * d.base_color.a * d.alpha_params.x);
  active_alpha = decal_apply_alpha_sharpness(active_alpha, d.alpha_params.y);

  float base_decal_alpha = decal_sat(active_alpha * fade);
  if (base_decal_alpha <= 1e-4f) {
    return;
  }

  if (abs(d.color_params.x - 1.0f) > 1e-4f) {
    decal_rgb = pow(max(decal_rgb, float3(0.0f)), float3(d.color_params.x));
  }
  if (abs(d.color_params.y - 1.0f) > 1e-4f) {
    float luma = dot(decal_rgb, float3(0.2126729f, 0.7151522f, 0.0721750f));
    decal_rgb = mix(float3(luma), decal_rgb, d.color_params.y);
  }

  bool affects_albedo = (d.affects_flags & DECAL_AFFECT_ALBEDO) != 0u;
  bool affects_mask = (d.affects_flags & DECAL_AFFECT_MASK) != 0u;
  bool affects_normal = (d.affects_flags & DECAL_AFFECT_NORMAL) != 0u;
  bool affects_emission = (d.affects_flags & DECAL_AFFECT_EMISSION) != 0u;

  float color_w = affects_albedo ? decal_sat(base_decal_alpha * d.color_params.z) : 0.0f;

  /* Mask / Metallic / Roughness / AO */
  float mask_blend = base_decal_alpha;
  float d_metal = d.pbr_scalar.y;
  float d_ao = d.pbr_scalar.z;
  float d_rough = d.pbr_scalar.x;
  float mask_w = 0.0f;
  if (affects_mask) {
    if ((d.tex_flags & DECAL_TEX_MASK) != 0u) {
      float4 m;
      if (is_triplanar) {
        m = textureGrad(srt.mask_map, uv_x, uvx_ddx, uvx_ddy) * tri_w.x +
            textureGrad(srt.mask_map, uv_y, uvy_ddx, uvy_ddy) * tri_w.y +
            textureGrad(srt.mask_map, uv_z, uvz_ddx, uvz_ddy) * tri_w.z;
      }
      else {
        m = textureGrad(srt.mask_map, uv_main, uv_ddx, uv_ddy);
      }
      mask_blend *= m.b;
      d_metal = mix(d.remap0.z, d.remap0.w, m.r);
      d_ao = mix(d.remap1.x, d.remap1.y, m.g);
      d_rough = m.a;
    }

    if ((d.flags0 & DECAL_FLAG0_NORMAL_ALPHA_ROUGHNESS) != 0 &&
        (d.tex_flags & DECAL_TEX_NORMAL) != 0u)
    {
      if (is_triplanar) {
        d_rough = textureGrad(srt.normal_map, uv_x, uvx_ddx, uvx_ddy).a * tri_w.x +
                  textureGrad(srt.normal_map, uv_y, uvy_ddx, uvy_ddy).a * tri_w.y +
                  textureGrad(srt.normal_map, uv_z, uvz_ddx, uvz_ddy).a * tri_w.z;
      }
      else {
        d_rough = textureGrad(srt.normal_map, uv_main, uv_ddx, uv_ddy).a;
      }
    }

    if ((d.flags0 & DECAL_FLAG0_INVERT_ROUGHNESS) != 0) {
      d_rough = 1.0f - d_rough;
    }
    if ((d.tex_flags & DECAL_TEX_MASK) != 0u ||
        ((d.flags0 & DECAL_FLAG0_NORMAL_ALPHA_ROUGHNESS) != 0 &&
         (d.tex_flags & DECAL_TEX_NORMAL) != 0u))
    {
      d_rough = mix(d.remap0.x, d.remap0.y, d_rough);
    }

    mask_w = decal_sat(mask_blend * d.height_params.w);
  }

  /* Emission (computed here, written into combined_img after any unlit albedo blend). */
  bool has_decal_emi = false;
  float3 decal_emi_add = float3(0.0f);
  if (affects_emission) {
    float3 emi = d.emission_color.rgb;
    if ((d.tex_flags & DECAL_TEX_EMISSIVE) != 0u) {
      if (is_triplanar) {
        emi *= textureGrad(srt.emissive_map, uv_x, uvx_ddx, uvx_ddy).rgb * tri_w.x +
               textureGrad(srt.emissive_map, uv_y, uvy_ddx, uvy_ddy).rgb * tri_w.y +
               textureGrad(srt.emissive_map, uv_z, uvz_ddx, uvz_ddy).rgb * tri_w.z;
      }
      else {
        emi *= textureGrad(srt.emissive_map, uv_main, uv_ddx, uv_ddy).rgb;
      }
    }
    float emi_str = d.pbr_scalar.w * base_decal_alpha;
    if (emi_str > 1e-5f) {
      decal_emi_add = emi * emi_str;
      has_decal_emi = true;
    }
  }

  /* Normal / Height Bump / Procedural Normal */
  bool has_base_n = false;
  bool n_add = (d.flags0 & DECAL_FLAG0_NORMAL_ADDITIVE) != 0;
  float norm_w = 0.0f;
  float3 n_ts = float3(0.0f, 0.0f, 1.0f);
  float3 n_x = float3(0.0f, 0.0f, 1.0f);
  float3 n_y = float3(0.0f, 0.0f, 1.0f);
  float3 n_z = float3(0.0f, 0.0f, 1.0f);
  float3 s_tri = float3(1.0f);

  if (affects_normal) {
    bool use_proc = (d.flags0 & DECAL_FLAG0_PROC_NORMAL) != 0 && d.proj_params1.y > 1e-4f;
    bool proc_add = (d.proc_blend_mode != 0);
    bool unpack_rgb = (d.flags0 & DECAL_FLAG0_UNPACK_NORMAL) != 0;
    bool invert_y = (d.flags0 & DECAL_FLAG0_INVERT_NORMAL_Y) != 0;

    if ((d.tex_flags & DECAL_TEX_NORMAL) != 0u && (!use_proc || proc_add)) {
      has_base_n = true;
      if (is_triplanar) {
        n_x = decal_unpack_normal(textureGrad(srt.normal_map, uv_x, uvx_ddx, uvx_ddy), unpack_rgb, invert_y);
        n_y = decal_unpack_normal(textureGrad(srt.normal_map, uv_y, uvy_ddx, uvy_ddy), unpack_rgb, invert_y);
        n_z = decal_unpack_normal(textureGrad(srt.normal_map, uv_z, uvz_ddx, uvz_ddy), unpack_rgb, invert_y);
      }
      else {
        n_ts = decal_unpack_normal(textureGrad(srt.normal_map, uv_main, uv_ddx, uv_ddy), unpack_rgb, invert_y);
      }
    }

    if ((d.flags0 & DECAL_FLAG0_HEIGHT_BUMP) != 0 && d.proj_params1.w > 1e-4f) {
      bool bump_replace = (d.bump_blend_mode != 0) || !has_base_n;
      if (is_triplanar) {
        float3 bx = decal_compute_height_bump(d, uv_x, uvx_ddx, uvx_ddy, srt.base_map, srt.alpha_map, srt.normal_map, srt.height_map);
        float3 by = decal_compute_height_bump(d, uv_y, uvy_ddx, uvy_ddy, srt.base_map, srt.alpha_map, srt.normal_map, srt.height_map);
        float3 bz = decal_compute_height_bump(d, uv_z, uvz_ddx, uvz_ddy, srt.base_map, srt.alpha_map, srt.normal_map, srt.height_map);
        n_x = bump_replace ? bx : decal_blend_normals_rnm(n_x, bx);
        n_y = bump_replace ? by : decal_blend_normals_rnm(n_y, by);
        n_z = bump_replace ? bz : decal_blend_normals_rnm(n_z, bz);
      }
      else {
        float3 b_ts = decal_compute_height_bump(d, uv_main, uv_ddx, uv_ddy, srt.base_map, srt.alpha_map, srt.normal_map, srt.height_map);
        n_ts = bump_replace ? b_ts : decal_blend_normals_rnm(n_ts, b_ts);
      }
      has_base_n = true;
    }

    if (use_proc) {
      bool p_add = proc_add && has_base_n;
      if (is_triplanar) {
        float3 px = decal_compute_proc_normal(d, uv_x, uvx_ddx, uvx_ddy, srt.base_map, srt.alpha_map);
        float3 py = decal_compute_proc_normal(d, uv_y, uvy_ddx, uvy_ddy, srt.base_map, srt.alpha_map);
        float3 pz = decal_compute_proc_normal(d, uv_z, uvz_ddx, uvz_ddy, srt.base_map, srt.alpha_map);
        n_x = p_add ? decal_blend_normals_rnm(n_x, px) : px;
        n_y = p_add ? decal_blend_normals_rnm(n_y, py) : py;
        n_z = p_add ? decal_blend_normals_rnm(n_z, pz) : pz;
      }
      else {
        float3 p_ts = decal_compute_proc_normal(d, uv_main, uv_ddx, uv_ddy, srt.base_map, srt.alpha_map);
        n_ts = p_add ? decal_blend_normals_rnm(n_ts, p_ts) : p_ts;
      }
      has_base_n = true;
    }

    if (has_base_n) {
      float n_alpha = (d.normal_blend_src != 0) ? mask_blend : base_decal_alpha;
      float n_str = max(d.color_params.w, 0.0f);
      norm_w = n_alpha * n_str;
      if (is_triplanar) {
        float3 s = is_triplanar_ws ? sign(geom_n) : sign(n_local);
        s_tri = float3((s.x == 0.0f) ? 1.0f : s.x,
                       (s.y == 0.0f) ? 1.0f : s.y,
                       (s.z == 0.0f) ? 1.0f : s.z);
      }
    }
  }

  /* If no GBuffer attributes are affected (e.g. Emission-only decal), flush emission and exit. */
  if (!affects_albedo && !affects_mask && !(affects_normal && has_base_n)) {
    if (has_decal_emi) {
      float4 prev_c = imageLoad(srt.combined_img, texel);
      prev_c.rgb += decal_emi_add * (1.0f - prev_c.a);
      imageStore(srt.combined_img, texel, prev_c);
    }
    return;
  }

  float norm_blend = decal_sat(norm_w);
  float n_xy_scale = max(d.color_params.w, 1.0f);
  float3 n_add_pert = float3(0.0f);
  float3 n_rep_world = geom_n;
  if (affects_normal && has_base_n && norm_w > 1e-5f) {
    if (is_triplanar) {
      if (n_add) {
        float3 vp_x = float3(0.0f, n_x.y, n_x.x);
        float3 vp_y = float3(n_y.x, 0.0f, n_y.y);
        float3 vp_z = float3(n_z.x, n_z.y, 0.0f);
        float3 vp = vp_x * tri_w.x + vp_y * tri_w.y + vp_z * tri_w.z;
        float3 vp_ws = is_triplanar_ws ? vp : (d_right * vp.x + d_up * vp.y + d_back * vp.z);
        n_add_pert = vp_ws * norm_w;
      }
      else {
        float3 nx_s = decal_safe_normalize(float3(n_x.xy * n_xy_scale, n_x.z));
        float3 ny_s = decal_safe_normalize(float3(n_y.xy * n_xy_scale, n_y.z));
        float3 nz_s = decal_safe_normalize(float3(n_z.xy * n_xy_scale, n_z.z));
        float3 wx = float3(nx_s.z * s_tri.x, nx_s.y, nx_s.x);
        float3 wy = float3(ny_s.x, ny_s.z * s_tri.y, ny_s.y);
        float3 wz = float3(nz_s.x, nz_s.y, nz_s.z * s_tri.z);
        float3 n_sp = decal_safe_normalize(wx * tri_w.x + wy * tri_w.y + wz * tri_w.z);
        n_rep_world = is_triplanar_ws ?
                          n_sp :
                          decal_safe_normalize(d_right * n_sp.x + d_up * n_sp.y + d_back * n_sp.z);
      }
    }
    else {
      float3 t_axis = is_wrap ? wrap_t : d_right;
      float3 b_axis = is_wrap ? wrap_b : d_up;
      float3 n_axis = is_wrap ? wrap_n : d_back;
      if (n_add) {
        n_add_pert = (t_axis * n_ts.x + b_axis * n_ts.y) * norm_w;
      }
      else {
        float3 ns = decal_safe_normalize(float3(n_ts.xy * n_xy_scale, n_ts.z));
        n_rep_world = decal_safe_normalize(t_axis * ns.x + b_axis * ns.y + n_axis * ns.z);
      }
    }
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
    closures[b] = decal_unpack_gbuf_closure(mode, n_cl, d0, d1);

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

  /* Patch Albedo, Metallic, Roughness, AO into Diffuse / Reflection closures. */
  if (is_unlit) {
    /* Unlit / Emission / Shader-to-RGB surface: tint combined buffer directly and keep GBUF_UNLIT
     * so scene lights do not bleed onto unlit receivers. Add decal emission AFTER albedo blend so
     * unlit receivers preserve 100% of the decal's emission even at color_w == 1.0. */
    if ((affects_albedo && color_w > 1e-5f) || has_decal_emi) {
      float4 prev_c = imageLoad(srt.combined_img, texel);
      if (affects_albedo && color_w > 1e-5f) {
        float3 blended = decal_blend_color(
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
    if (affects_albedo || affects_mask) {
    float3 orig_refract_col = (refract_bin >= 0) ? closures[refract_bin].color : float3(0.0f);
    if (diff_bin2 >= 0 && affects_albedo && color_w > 1e-5f) {
      closures[diff_bin2].color *= (1.0f - color_w);
      if (max(max(closures[diff_bin2].color.r, closures[diff_bin2].color.g),
              closures[diff_bin2].color.b) <= CLOSURE_WEIGHT_CUTOFF)
      {
        closures[diff_bin2] = closure_new(ClosureType(CLOSURE_NONE_ID));
      }
    }
    if (refract_bin >= 0 && affects_albedo && color_w > 1e-5f) {
      closures[refract_bin].color *= (1.0f - color_w);
      if (max(max(closures[refract_bin].color.r, closures[refract_bin].color.g),
              closures[refract_bin].color.b) <= CLOSURE_WEIGHT_CUTOFF)
      {
        closures[refract_bin] = closure_new(ClosureType(CLOSURE_NONE_ID));
      }
    }
    if (coat_bin >= 0) {
      float coat_atten = 1.0f - max(affects_albedo ? color_w : 0.0f, affects_mask ? mask_w : 0.0f);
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
    float3 R_diel_base = decal_f_brdf_multi_scatter(float3(0.04f), float3(1.0f), lut_base);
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
    if (affects_albedo && color_w > 1e-5f) {
      blended_albedo = decal_blend_color(
          base_albedo, decal_rgb, d.color_blend_mode, d.alpha_params.w);
      new_albedo = mix(base_albedo, blended_albedo, color_w);
    }

    if (affects_mask && mask_w > 1e-5f) {
      float ao_fac = mix(1.0f, d_ao, mask_w);
      new_albedo *= ao_fac;
      float new_metal = mix(base_metal, d_metal, mask_w);
      float new_rough = mix(base_rough, d_rough, mask_w);

      eevee::lut::GGXBrdfData lut_new = eevee::lut::GGXBrdfData::sample_utility_tx(
          util_tx, NV, new_rough);
      float3 R_diel_new = decal_f_brdf_multi_scatter(float3(0.04f), float3(1.0f), lut_new);
      float k_spec_new = max(1.0f - max(max(R_diel_new.r, R_diel_new.g), R_diel_new.b), 0.04f);
      float3 R_metal_new = decal_f82_tint(saturate(new_albedo), float3(1.0f), NV, lut_new);

      /* On pure refractive receivers without a diffuse bin, refraction already holds (1 - color_w)
       * so only the decal coverage (color_w) contributes new diffuse energy. */
      float3 diff_albedo_eff = (diff_bin < 0 && refract_bin >= 0) ?
                                   ((affects_albedo ? (blended_albedo * color_w) : float3(0.0f)) *
                                    ao_fac) :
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
    else if (affects_albedo && color_w > 1e-5f) {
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
        float3 refl_blend = decal_blend_color(
            closures[refl_bin].color, decal_rgb, d.color_blend_mode, d.alpha_params.w);
        float3 full_m = mix(closures[refl_bin].color, refl_blend, color_w);
        closures[refl_bin].color = mix(closures[refl_bin].color, full_m, base_metal);
      }
    }
    }
  }

  /* Patch Normals onto all active closures. */
  if (affects_normal && has_base_n && norm_w > 1e-5f) {
    for (int b = 0; b < 3; b++) {
      if (closures[b].type == CLOSURE_NONE_ID) {
        continue;
      }
      closures[b].N = n_add ? decal_safe_normalize(closures[b].N + n_add_pert) :
                              decal_safe_normalize(mix(closures[b].N, n_rep_world, norm_blend));
    }
    if (hdr.bin_type(0u) == gbuffer::GBUF_UNLIT) {
      gbuf_base_N = n_add ? decal_safe_normalize(gbuf_base_N + n_add_pert) :
                            decal_safe_normalize(mix(gbuf_base_N, n_rep_world, norm_blend));
    }
  }

  /* Pack updated closures into layer order cleanly and store back to GBuffer. */
  gbuffer::Header new_hdr = gbuffer::Header::zero();
  new_hdr.use_object_id_set(hdr.use_object_id());
  new_hdr.no_decal_set(!hdr.receive_decals());

  gbuffer::ClosurePacking packed_bins[3];
  for (int b = 0; b < 3; b++) {
    packed_bins[b] = decal_pack_gbuf_closure(closures[b]);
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
    imageStore(srt.gbuf_normal_img, int3(texel, i), float4(gbuffer::normal_pack(out_normals[i]), 0.0f, 0.0f));
  }

  float4 cl_layers[6];
  for (int i = 0; i < 6; i++) {
    cl_layers[i] = float4(0.0f);
  }
  bool cl_write[6];
  for (int i = 0; i < 6; i++) {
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

}  // namespace eevee::deferred::decal

PipelineGraphic eevee_deferred_decal(eevee::deferred::decal::deferred_decal_vert,
                                     eevee::deferred::decal::deferred_decal_frag);
