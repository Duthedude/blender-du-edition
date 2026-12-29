/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "draw_model.bsl.hh"
#include "draw_view.bsl.hh"
#include "eevee_bxdf_lut_lib.bsl.hh"
#include "eevee_closure.bsl.hh"
#include "eevee_defines.hh"
#include "eevee_gbuffer_types.bsl.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "eevee_uniform.bsl.hh"
#include "gpu_shader_math_base.bsl.hh"
#include "gpu_shader_utildefines.bsl.hh"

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

namespace eevee::deferred::decal {

struct DecalLivePass {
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

float4 decal_box_project_vertex(const DecalGPUData d, const int vert_id, const ViewMatrices view)
{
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
  return reverse_z::transform(view.point_world_to_homogenous(world_pos));
}

}  // namespace eevee::deferred::decal
