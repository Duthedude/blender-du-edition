/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/globals.h"
#include "kernel/image.h"

#include "kernel/camera/projection.h"

#include "kernel/geom/object.h"

#include "kernel/svm/node_types.h"
#include "kernel/svm/util.h"

#include "util/color.h"
#include "util/hash.h"
#include "util/types_image.h"

CCL_NAMESPACE_BEGIN

ccl_device float4 svm_image_texture(KernelGlobals kg,
                                    ccl_private ShaderData *sd,
                                    const int id,
                                    const dual2 uv,
                                    const uint flags,
                                    const float4 missing_rgba)
{
  float4 r = kernel_image_interp_with_udim(kg, sd, id, uv, missing_rgba);
  const float alpha = r.w;

  if ((flags & NODE_IMAGE_ALPHA_UNASSOCIATE) && alpha != 1.0f && alpha != 0.0f) {
    r /= alpha;
    r.w = alpha;
  }

  if (flags & NODE_IMAGE_COMPRESS_AS_SRGB) {
    r = color_srgb_to_linear_v4(r);
  }

  return r;
}

/* Remap coordinate from 0..1 box to -1..-1 */
template<class Float3Type> ccl_device_inline Float3Type texco_remap_square(const Float3Type co)
{
  return (co - make_float3(0.5f, 0.5f, 0.5f)) * 2.0f;
}

template<class Float3Type>
ccl_device_inline auto svm_node_tex_image_mapping(const Float3Type co, const uint proj)
{
  if (proj == NODE_IMAGE_PROJ_SPHERE) {
    return map_to_sphere(texco_remap_square(co));
  }
  if (proj == NODE_IMAGE_PROJ_TUBE) {
    return map_to_tube(texco_remap_square(co));
  }

  return make_float2(co);
}

template<class Float3Type>
ccl_device_noinline void svm_node_tex_image(KernelGlobals kg,
                                            ccl_private ShaderData *sd,
                                            ccl_private float *ccl_restrict stack,
                                            const ccl_global SVMNodeTexImage &ccl_restrict node)
{
  const float3 missing = stack_load(stack, node.missing);
  const float missing_alpha = stack_load(stack, node.missing_alpha);
  const Float3Type co = stack_load<Float3Type>(stack, node.co);
  const dual2 tex_co(svm_node_tex_image_mapping(co, node.projection));

  const float4 f = svm_image_texture(
      kg, sd, node.id, tex_co, node.flags, make_float4(missing, missing_alpha));

  if (stack_valid(node.out_offset)) {
    stack_store_float3(stack, node.out_offset, make_float3(f));
  }
  if (stack_valid(node.alpha_offset)) {
    stack_store_float(stack, node.alpha_offset, f.w);
  }
}

template<class Float3Type>
ccl_device_noinline void svm_node_tex_image_box(KernelGlobals kg,
                                                ccl_private ShaderData *sd,
                                                ccl_private float *ccl_restrict stack,
                                                const ccl_global SVMNodeTexImageBox &ccl_restrict
                                                    node)
{
  /* get object space normal */
  float3 N = sd->N;

  object_inverse_normal_transform(kg, sd, &N);

  /* project from direction vector to barycentric coordinates in triangles */
  const float3 signed_N = N;

  N = fabs(N);

  N /= (N.x + N.y + N.z);

  /* basic idea is to think of this as a triangle, each corner representing
   * one of the 3 faces of the cube. in the corners we have single textures,
   * in between we blend between two textures, and in the middle we a blend
   * between three textures.
   *
   * The `Nxyz` values are the barycentric coordinates in an equilateral
   * triangle, which in case of blending, in the middle has a smaller
   * equilateral triangle where 3 textures blend. this divides things into
   * 7 zones, with an `if()` test for each zone. */

  float3 weight = make_float3(0.0f, 0.0f, 0.0f);
  const float blend = node.blend;
  const float limit = 0.5f * (1.0f + blend);

  /* first test for corners with single texture */
  if (N.x > limit * (N.x + N.y) && N.x > limit * (N.x + N.z)) {
    weight.x = 1.0f;
  }
  else if (N.y > limit * (N.x + N.y) && N.y > limit * (N.y + N.z)) {
    weight.y = 1.0f;
  }
  else if (N.z > limit * (N.x + N.z) && N.z > limit * (N.y + N.z)) {
    weight.z = 1.0f;
  }
  else if (blend > 0.0f) {
    /* in case of blending, test for mixes between two textures */
    if (N.z < (1.0f - limit) * (N.y + N.x)) {
      weight.x = N.x / (N.x + N.y);
      weight.x = saturatef((weight.x - 0.5f * (1.0f - blend)) / blend);
      weight.y = 1.0f - weight.x;
    }
    else if (N.x < (1.0f - limit) * (N.y + N.z)) {
      weight.y = N.y / (N.y + N.z);
      weight.y = saturatef((weight.y - 0.5f * (1.0f - blend)) / blend);
      weight.z = 1.0f - weight.y;
    }
    else if (N.y < (1.0f - limit) * (N.x + N.z)) {
      weight.x = N.x / (N.x + N.z);
      weight.x = saturatef((weight.x - 0.5f * (1.0f - blend)) / blend);
      weight.z = 1.0f - weight.x;
    }
    else {
      /* last case, we have a mix between three */
      weight.x = ((2.0f - limit) * N.x + (limit - 1.0f)) / (2.0f * limit - 1.0f);
      weight.y = ((2.0f - limit) * N.y + (limit - 1.0f)) / (2.0f * limit - 1.0f);
      weight.z = ((2.0f - limit) * N.z + (limit - 1.0f)) / (2.0f * limit - 1.0f);
    }
  }
  else {
    /* Desperate mode, no valid choice anyway, fall back to one side. */
    weight.x = 1.0f;
  }

  /* now fetch textures */
  float4 f = zero_float4();

  const float3 missing = stack_load(stack, node.missing);
  const float missing_alpha = stack_load(stack, node.missing_alpha);
  const dual3 co = dual3(stack_load<Float3Type>(stack, node.co));

  /* Map so that no textures are flipped, rotation is somewhat arbitrary. */
  if (weight.x > 0.0f) {
    const dual2 uv = make_float2((signed_N.x < 0.0f) ? 1.0f - co.y() : co.y(), co.z());
    f += weight.x *
         svm_image_texture(kg, sd, node.id, uv, node.flags, make_float4(missing, missing_alpha));
  }
  if (weight.y > 0.0f) {
    const dual2 uv = make_float2((signed_N.y > 0.0f) ? 1.0f - co.x() : co.x(), co.z());
    f += weight.y *
         svm_image_texture(kg, sd, node.id, uv, node.flags, make_float4(missing, missing_alpha));
  }
  if (weight.z > 0.0f) {
    const dual2 uv = make_float2((signed_N.z > 0.0f) ? 1.0f - co.y() : co.y(), co.x());
    f += weight.z *
         svm_image_texture(kg, sd, node.id, uv, node.flags, make_float4(missing, missing_alpha));
  }

  if (stack_valid(node.out_offset)) {
    stack_store_float3(stack, node.out_offset, make_float3(f.x, f.y, f.z));
  }
  if (stack_valid(node.alpha_offset)) {
    stack_store_float(stack, node.alpha_offset, f.w);
  }
}

template<class Float3Type>
ccl_device_inline auto svm_node_tex_environment_projection(Float3Type co, const uint proj)
{
  co = safe_normalize(co);
  if (proj == 0) {
    return direction_to_equirectangular(co);
  }
  return direction_to_mirrorball(co);
}

template<class Float3Type>
ccl_device_noinline void svm_node_tex_environment(
    KernelGlobals kg,
    ccl_private ShaderData *sd,
    ccl_private float *ccl_restrict stack,
    const ccl_global SVMNodeTexEnvironment &ccl_restrict node)
{
  const float3 missing = stack_load(stack, node.missing);
  const float missing_alpha = stack_load(stack, node.missing_alpha);
  const Float3Type co = stack_load<Float3Type>(stack, node.co);
  const dual2 uv(svm_node_tex_environment_projection(co, node.projection));

  const float4 f = svm_image_texture(
      kg, sd, node.id, uv, node.flags, make_float4(missing, missing_alpha));

  if (stack_valid(node.out_offset)) {
    stack_store_float3(stack, node.out_offset, make_float3(f.x, f.y, f.z));
  }
  if (stack_valid(node.alpha_offset)) {
    stack_store_float(stack, node.alpha_offset, f.w);
  }
}

/* -------------------------------------------------------------------- */
/* HDRP Triplanar / Planar Projection                                   */
/* -------------------------------------------------------------------- */

ccl_device_inline float2 ccl_triplanar_rot2d(const float2 v, const float angle)
{
  if (fabsf(angle) < 1e-6f) {
    return v;
  }
  const float c = cosf(angle);
  const float s = sinf(angle);
  return make_float2(c * v.x - s * v.y, s * v.x + c * v.y);
}

ccl_device_inline float2 ccl_triplanar_unrot2d(const float2 v, const float angle)
{
  if (fabsf(angle) < 1e-6f) {
    return v;
  }
  const float c = cosf(angle);
  const float s = sinf(angle);
  return make_float2(c * v.x + s * v.y, -s * v.x + c * v.y);
}

ccl_device_inline float3 ccl_triplanar_hash32(const float2 p)
{
  float3 p3 = make_float3(
      p.x * 0.1031f - floorf(p.x * 0.1031f),
      p.y * 0.1030f - floorf(p.y * 0.1030f),
      p.x * 0.0973f - floorf(p.x * 0.0973f));
  const float d = dot(p3, make_float3(p3.y, p3.x, p3.z) + make_float3(33.33f));
  p3 += make_float3(d);
  const float3 r = make_float3((p3.x + p3.y) * p3.z, (p3.x + p3.z) * p3.y, (p3.y + p3.z) * p3.x);
  return make_float3(r.x - floorf(r.x), r.y - floorf(r.y), r.z - floorf(r.z));
}

ccl_device_inline ExtensionType ccl_triplanar_image_extension(KernelGlobals kg, const int id)
{
  int tex_id = id;
  if (id < 0) {
    const int udim_id = -id - 1;
    const int num_udims = kernel_data_fetch(image_texture_udims, udim_id).tile;
    if (num_udims <= 0) {
      return EXTENSION_REPEAT;
    }
    tex_id = kernel_data_fetch(image_texture_udims, udim_id + 1).image_texture_id;
  }
  if (tex_id < 0 || tex_id == KERNEL_IMAGE_NONE) {
    return EXTENSION_REPEAT;
  }
  return ExtensionType(kernel_data_fetch(image_textures, tex_id).extension);
}

ccl_device_inline float4 ccl_triplanar_sample_uv(KernelGlobals kg,
                                                 ccl_private ShaderData *sd,
                                                 const int id,
                                                 const uint img_flags,
                                                 const float4 missing_rgba,
                                                 const ExtensionType ext,
                                                 float2 uv,
                                                 const float2 dx,
                                                 const float2 dy)
{
  switch (ext) {
    case EXTENSION_CLIP:
      if (id < 0 && (uv.x < 0.0f || uv.x > 1.0f || uv.y < 0.0f || uv.y > 1.0f)) {
        return zero_float4();
      }
      break;
    case EXTENSION_EXTEND:
      uv = make_float2(saturatef(uv.x), saturatef(uv.y));
      break;
    case EXTENSION_MIRROR: {
      const float tx = uv.x * 0.5f;
      const float ty = uv.y * 0.5f;
      const float mx = 2.0f * (tx - floorf(tx));
      const float my = 2.0f * (ty - floorf(ty));
      uv = make_float2((mx >= 1.0f) ? (2.0f - mx) : mx, (my >= 1.0f) ? (2.0f - my) : my);
      break;
    }
    case EXTENSION_REPEAT:
    default:
      uv = make_float2(uv.x - floorf(uv.x), uv.y - floorf(uv.y));
      break;
  }
  return svm_image_texture(kg, sd, id, dual2(uv, dx, dy), img_flags, missing_rgba);
}

ccl_device_inline float4 ccl_triplanar_sample_2d(KernelGlobals kg,
                                                 ccl_private ShaderData *sd,
                                                 const int id,
                                                 const uint img_flags,
                                                 const float4 missing_rgba,
                                                 const float2 uv,
                                                 const float2 dx,
                                                 const float2 dy,
                                                 const bool anti_tile,
                                                 const float anti_scale,
                                                 const float anti_jitter,
                                                 const int normal_mode)
{
  const bool is_normal = (normal_mode > 0);
  const bool is_dx = (normal_mode == 2 || normal_mode == 4);
  const ExtensionType ext = ccl_triplanar_image_extension(kg, id);

  if (!anti_tile || anti_jitter <= 1e-5f) {
    const float4 c = ccl_triplanar_sample_uv(
        kg, sd, id, img_flags, missing_rgba, ext, uv, dx, dy);
    if (is_normal) {
      float3 tn = make_float3(c.x, c.y, c.z) * 2.0f - make_float3(1.0f);
      if (is_dx) {
        tn.y = -tn.y;
      }
      return make_float4(tn.x, tn.y, tn.z, c.w);
    }
    return c;
  }

  const float freq = max(anti_scale, 0.01f);
  const float2 p = uv * (freq * 3.464101615f);
  const float2 skewed = make_float2(p.x - 0.577350269f * p.y, 1.154700538f * p.y);
  const float2 base_id = make_float2(floorf(skewed.x), floorf(skewed.y));
  const float2 f = skewed - base_id;

  float2 v1, v2, v3;
  float3 bw;
  if (f.x + f.y < 1.0f) {
    v1 = base_id;
    v2 = base_id + make_float2(1.0f, 0.0f);
    v3 = base_id + make_float2(0.0f, 1.0f);
    bw = make_float3(1.0f - f.x - f.y, f.x, f.y);
  }
  else {
    v1 = base_id + make_float2(1.0f, 1.0f);
    v2 = base_id + make_float2(1.0f, 0.0f);
    v3 = base_id + make_float2(0.0f, 1.0f);
    bw = make_float3(f.x + f.y - 1.0f, 1.0f - f.y, 1.0f - f.x);
  }

  bw = bw * bw * bw;
  bw /= max(bw.x + bw.y + bw.z, 1e-6f);

  const float3 h1 = ccl_triplanar_hash32(v1);
  const float3 h2 = ccl_triplanar_hash32(v2);
  const float3 h3 = ccl_triplanar_hash32(v3);

  const float a1 = (h1.z * 2.0f - 1.0f) * M_PI_F * anti_jitter;
  const float a2 = (h2.z * 2.0f - 1.0f) * M_PI_F * anti_jitter;
  const float a3 = (h3.z * 2.0f - 1.0f) * M_PI_F * anti_jitter;

  const float2 u1 = ccl_triplanar_rot2d(uv, a1) + make_float2(h1.x, h1.y) * anti_jitter;
  const float2 u2 = ccl_triplanar_rot2d(uv, a2) + make_float2(h2.x, h2.y) * anti_jitter;
  const float2 u3 = ccl_triplanar_rot2d(uv, a3) + make_float2(h3.x, h3.y) * anti_jitter;
  const float4 s1 = ccl_triplanar_sample_uv(
      kg, sd, id, img_flags, missing_rgba, ext, u1, ccl_triplanar_rot2d(dx, a1), ccl_triplanar_rot2d(dy, a1));
  const float4 s2 = ccl_triplanar_sample_uv(
      kg, sd, id, img_flags, missing_rgba, ext, u2, ccl_triplanar_rot2d(dx, a2), ccl_triplanar_rot2d(dy, a2));
  const float4 s3 = ccl_triplanar_sample_uv(
      kg, sd, id, img_flags, missing_rgba, ext, u3, ccl_triplanar_rot2d(dx, a3), ccl_triplanar_rot2d(dy, a3));

  if (is_normal) {
    float3 n1 = make_float3(s1.x, s1.y, s1.z) * 2.0f - make_float3(1.0f);
    float3 n2 = make_float3(s2.x, s2.y, s2.z) * 2.0f - make_float3(1.0f);
    float3 n3 = make_float3(s3.x, s3.y, s3.z) * 2.0f - make_float3(1.0f);
    if (is_dx) {
      n1.y = -n1.y;
      n2.y = -n2.y;
      n3.y = -n3.y;
    }
    const float2 r1 = ccl_triplanar_unrot2d(make_float2(n1.x, n1.y), a1);
    const float2 r2 = ccl_triplanar_unrot2d(make_float2(n2.x, n2.y), a2);
    const float2 r3 = ccl_triplanar_unrot2d(make_float2(n3.x, n3.y), a3);
    n1.x = r1.x;
    n1.y = r1.y;
    n2.x = r2.x;
    n2.y = r2.y;
    n3.x = r3.x;
    n3.y = r3.y;
    const float3 n_mix = n1 * bw.x + n2 * bw.y + n3 * bw.z;
    const float a_mix = s1.w * bw.x + s2.w * bw.y + s3.w * bw.z;
    return make_float4(n_mix.x, n_mix.y, n_mix.z, a_mix);
  }

  return s1 * bw.x + s2 * bw.y + s3 * bw.z;
}

ccl_device_inline float3 ccl_triplanar_blend_plane_normal(float3 tn,
                                                          const float plane_rot,
                                                          const float3 N,
                                                          const float3 T,
                                                          const float3 B,
                                                          const float3 plane_N,
                                                          const int normal_mode)
{
  const float2 ur = ccl_triplanar_unrot2d(make_float2(tn.x, tn.y), plane_rot);
  tn.x = ur.x;
  tn.y = ur.y;
  const float3 n_local = make_float3(dot(N, T), dot(N, B), max(dot(N, plane_N), 0.0f));
  float3 blended;
  if (normal_mode >= 3) {
    const float3 t = n_local + make_float3(0.0f, 0.0f, 1.0f);
    const float3 u = make_float3(-tn.x, -tn.y, max(tn.z, 0.001f));
    blended = t * (dot(t, u) / max(t.z, 1e-4f)) - u;
  }
  else {
    blended = make_float3(tn.x + n_local.x, tn.y + n_local.y, tn.z * n_local.z);
  }
  return blended.x * T + blended.y * B + blended.z * plane_N;
}

ccl_device_noinline void svm_node_triplanar_uv(
    KernelGlobals kg,
    ccl_private ShaderData *sd,
    ccl_private float *ccl_restrict stack,
    const ccl_global SVMNodeTriplanarUV &ccl_restrict node)
{
  const bool obj_space = (node.flags & 1u) != 0u;
  const uint proj = (node.flags >> 1u) & 3u;
  const bool pos_linked = (node.flags & 8u) != 0u;
  const bool nor_linked = (node.flags & 16u) != 0u;

  float3 P;
  if (pos_linked) {
    P = stack_load(stack, node.pos);
  }
  else {
    dual3 P_dual = shading_position<dual3>(sd);
    if (node.bump_offset == NODE_BUMP_OFFSET_DX) {
      P_dual.val += P_dual.dx * node.bump_filter_width;
    }
    else if (node.bump_offset == NODE_BUMP_OFFSET_DY) {
      P_dual.val += P_dual.dy * node.bump_filter_width;
    }
    P = P_dual.val;
  }
  float3 N = nor_linked ? stack_load(stack, node.nor) : sd->N;
  if (obj_space && sd->object != OBJECT_NONE) {
    if (!pos_linked) {
      object_inverse_position_transform(kg, sd, &P);
    }
    if (!nor_linked) {
      object_inverse_normal_transform(kg, sd, &N);
    }
  }
  N = safe_normalize(N);

  const float3 tiling = stack_load(stack, node.tiling);
  const float3 offset = stack_load(stack, node.offset);
  const float3 rotation = stack_load(stack, node.rotation);
  const float blend = max(stack_load(stack, node.blend), 0.01f);

  const float3 P_s = P * tiling;
  const float3 s = make_float3(
      N.x >= 0.0f ? 1.0f : -1.0f, N.y >= 0.0f ? 1.0f : -1.0f, N.z >= 0.0f ? 1.0f : -1.0f);

  float3 w;
  if (proj == 1u) {
    w = make_float3(0.0f, 0.0f, 1.0f);
  }
  else if (proj == 2u) {
    w = make_float3(1.0f, 0.0f, 0.0f);
  }
  else if (proj == 3u) {
    w = make_float3(0.0f, 1.0f, 0.0f);
  }
  else {
    w = make_float3(powf(max(fabsf(N.x), 1e-5f), blend),
                    powf(max(fabsf(N.y), 1e-5f), blend),
                    powf(max(fabsf(N.z), 1e-5f), blend));
    w /= max(w.x + w.y + w.z, 1e-6f);
  }

  if (stack_valid(node.weights_offset)) {
    stack_store_float3(stack, node.weights_offset, w);
  }

  if (stack_valid(node.vector_offset)) {
    float3 out_v;
    if (proj == 1u) {
      const float2 uv = ccl_triplanar_rot2d(
          make_float2(P_s.x + offset.x, P_s.y + offset.y), rotation.z);
      out_v = make_float3(uv.x, uv.y, P_s.z + offset.z);
    }
    else if (proj == 2u) {
      const float2 uv = ccl_triplanar_rot2d(
          make_float2(P_s.y + offset.y, P_s.z + offset.z), rotation.x);
      out_v = make_float3(uv.x, uv.y, P_s.x + offset.x);
    }
    else if (proj == 3u) {
      const float2 uv = ccl_triplanar_rot2d(
          make_float2(P_s.x + offset.x, P_s.z + offset.z), rotation.y);
      out_v = make_float3(uv.x, uv.y, P_s.y + offset.y);
    }
    else if (w.x >= w.y && w.x >= w.z) {
      const float2 uv = ccl_triplanar_rot2d(
          make_float2(s.x * P_s.y + offset.y, P_s.z + offset.z), rotation.x);
      out_v = make_float3(uv.x, uv.y, P_s.x + offset.x);
    }
    else if (w.y >= w.z) {
      const float2 uv = ccl_triplanar_rot2d(
          make_float2(-s.y * P_s.x + offset.x, P_s.z + offset.z), rotation.y);
      out_v = make_float3(uv.x, uv.y, P_s.y + offset.y);
    }
    else {
      const float2 uv = ccl_triplanar_rot2d(
          make_float2(P_s.x + offset.x, s.z * P_s.y + offset.y), rotation.z);
      out_v = make_float3(uv.x, uv.y, P_s.z + offset.z);
    }
    stack_store_float3(stack, node.vector_offset, out_v);
  }
}

ccl_device_noinline void svm_node_tex_image_triplanar(
    KernelGlobals kg,
    ccl_private ShaderData *sd,
    ccl_private float *ccl_restrict stack,
    const ccl_global SVMNodeTexImageTriplanar &ccl_restrict node)
{
  const bool obj_space = (node.tri_flags & 1u) != 0u;
  const uint proj = (node.tri_flags >> 1u) & 3u;
  const bool one_tap = (node.tri_flags & 8u) != 0u &&
                       (node.bump_offset == NODE_BUMP_OFFSET_CENTER);
  const bool anti_tile = (node.tri_flags & 16u) != 0u;
  const int normal_mode = int((node.tri_flags >> 5u) & 7u);
  const bool pos_linked = (node.tri_flags & 256u) != 0u;
  const bool nor_linked = (node.tri_flags & 512u) != 0u;
  const bool is_normal = (normal_mode > 0);
  const bool is_planar = (proj != 0u);

  const dual3 P_dual = shading_position<dual3>(sd);
  float3 P = pos_linked ? stack_load(stack, node.pos) : P_dual.val;
  float3 dPdx = P_dual.dx;
  float3 dPdy = P_dual.dy;
  if (!pos_linked) {
    if (node.bump_offset == NODE_BUMP_OFFSET_DX) {
      P += dPdx * node.bump_filter_width;
    }
    else if (node.bump_offset == NODE_BUMP_OFFSET_DY) {
      P += dPdy * node.bump_filter_width;
    }
  }
  float3 N = nor_linked ? stack_load(stack, node.nor) : sd->N;
  if (obj_space && sd->object != OBJECT_NONE) {
    if (!pos_linked) {
      object_inverse_position_transform(kg, sd, &P);
    }
    object_inverse_dir_transform(kg, sd, &dPdx);
    object_inverse_dir_transform(kg, sd, &dPdy);
    if (!nor_linked) {
      object_inverse_normal_transform(kg, sd, &N);
    }
  }
  N = safe_normalize(N);

  const float3 tiling = stack_load(stack, node.tiling);
  const float3 offset = stack_load(stack, node.offset);
  const float3 rotation = stack_load(stack, node.rotation);
  const float blend_val = stack_load(stack, node.blend);
  const float height_mul_val = stack_load(stack, node.height_mul);
  const float height_contrast_val = stack_load(stack, node.height_contrast);
  const float anti_tile_scale_val = stack_load(stack, node.anti_tile_scale);
  const float anti_tile_jitter_val = stack_load(stack, node.anti_tile_jitter);
  const float3 P_s = P * tiling;
  dPdx = dPdx * tiling;
  dPdy = dPdy * tiling;

  const float3 s = make_float3(
      N.x >= 0.0f ? 1.0f : -1.0f, N.y >= 0.0f ? 1.0f : -1.0f, N.z >= 0.0f ? 1.0f : -1.0f);
  const float sx = is_planar ? 1.0f : s.x;
  const float sy = is_planar ? -1.0f : s.y;
  const float sz = is_planar ? 1.0f : s.z;

  const float2 uv_x = ccl_triplanar_rot2d(
      make_float2(sx * P_s.y + offset.y, P_s.z + offset.z), rotation.x);
  const float2 dx_x = ccl_triplanar_rot2d(make_float2(sx * dPdx.y, dPdx.z), rotation.x);
  const float2 dy_x = ccl_triplanar_rot2d(make_float2(sx * dPdy.y, dPdy.z), rotation.x);

  const float2 uv_y = ccl_triplanar_rot2d(
      make_float2(-sy * P_s.x + offset.x, P_s.z + offset.z), rotation.y);
  const float2 dx_y = ccl_triplanar_rot2d(make_float2(-sy * dPdx.x, dPdx.z), rotation.y);
  const float2 dy_y = ccl_triplanar_rot2d(make_float2(-sy * dPdy.x, dPdy.z), rotation.y);

  const float2 uv_z = ccl_triplanar_rot2d(
      make_float2(P_s.x + offset.x, sz * P_s.y + offset.y), rotation.z);
  const float2 dx_z = ccl_triplanar_rot2d(make_float2(dPdx.x, sz * dPdx.y), rotation.z);
  const float2 dy_z = ccl_triplanar_rot2d(make_float2(dPdy.x, sz * dPdy.y), rotation.z);

  const float3 missing = stack_load(stack, node.missing);
  const float missing_alpha = stack_load(stack, node.missing_alpha);
  const float4 missing_rgba = make_float4(missing.x, missing.y, missing.z, missing_alpha);

  float4 out_c;

  if (is_planar) {
    float4 samp;
    float3 T, B, pN;
    float p_rot;
    if (proj == 2u) {
      samp = ccl_triplanar_sample_2d(kg,
                                     sd,
                                     node.id,
                                     node.img_flags,
                                     missing_rgba,
                                     uv_x,
                                     dx_x,
                                     dy_x,
                                     anti_tile,
                                     anti_tile_scale_val,
                                     anti_tile_jitter_val,
                                     normal_mode);
      T = make_float3(0.0f, 1.0f, 0.0f);
      B = make_float3(0.0f, 0.0f, 1.0f);
      pN = make_float3(s.x, 0.0f, 0.0f);
      p_rot = rotation.x;
    }
    else if (proj == 3u) {
      samp = ccl_triplanar_sample_2d(kg,
                                     sd,
                                     node.id,
                                     node.img_flags,
                                     missing_rgba,
                                     uv_y,
                                     dx_y,
                                     dy_y,
                                     anti_tile,
                                     anti_tile_scale_val,
                                     anti_tile_jitter_val,
                                     normal_mode);
      T = make_float3(1.0f, 0.0f, 0.0f);
      B = make_float3(0.0f, 0.0f, 1.0f);
      pN = make_float3(0.0f, s.y, 0.0f);
      p_rot = rotation.y;
    }
    else {
      samp = ccl_triplanar_sample_2d(kg,
                                     sd,
                                     node.id,
                                     node.img_flags,
                                     missing_rgba,
                                     uv_z,
                                     dx_z,
                                     dy_z,
                                     anti_tile,
                                     anti_tile_scale_val,
                                     anti_tile_jitter_val,
                                     normal_mode);
      T = make_float3(1.0f, 0.0f, 0.0f);
      B = make_float3(0.0f, 1.0f, 0.0f);
      pN = make_float3(0.0f, 0.0f, s.z);
      p_rot = rotation.z;
    }
    if (is_normal) {
      float3 n_res = safe_normalize(ccl_triplanar_blend_plane_normal(
          make_float3(samp.x, samp.y, samp.z), p_rot, N, T, B, pN, normal_mode));
      if (obj_space && sd->object != OBJECT_NONE) {
        object_normal_transform(kg, sd, &n_res);
        n_res = safe_normalize(n_res);
      }
      out_c = make_float4(n_res.x * 0.5f + 0.5f, n_res.y * 0.5f + 0.5f, n_res.z * 0.5f + 0.5f, samp.w);
    }
    else {
      out_c = samp;
    }
  }
  else {
    const float exp_b = max(blend_val, 0.01f);
    float3 w = make_float3(powf(max(fabsf(N.x), 1e-5f), exp_b),
                           powf(max(fabsf(N.y), 1e-5f), exp_b),
                           powf(max(fabsf(N.z), 1e-5f), exp_b));
    w /= max(w.x + w.y + w.z, 1e-6f);

    const float h_contrast = max(height_contrast_val, 0.0f);
    const float h_mul = max(height_mul_val, 0.0f);
    const bool use_height_ima = (node.height_id >= 0);

    if (h_contrast > 1e-4f && use_height_ima) {
      const float4 h_miss = make_float4(0.5f, 0.5f, 0.5f, 1.0f);
      const uint h_img_flags = ((node.tri_flags & 1024u) != 0u) ? NODE_IMAGE_COMPRESS_AS_SRGB : 0u;
      const float hx = (w.x > 1e-4f) ? ccl_triplanar_sample_2d(kg,
                                                               sd,
                                                               node.height_id,
                                                               h_img_flags,
                                                               h_miss,
                                                               uv_x,
                                                               dx_x,
                                                               dy_x,
                                                               anti_tile,
                                                               anti_tile_scale_val,
                                                               anti_tile_jitter_val,
                                                               0)
                                           .x :
                                       0.0f;
      const float hy = (w.y > 1e-4f) ? ccl_triplanar_sample_2d(kg,
                                                               sd,
                                                               node.height_id,
                                                               h_img_flags,
                                                               h_miss,
                                                               uv_y,
                                                               dx_y,
                                                               dy_y,
                                                               anti_tile,
                                                               anti_tile_scale_val,
                                                               anti_tile_jitter_val,
                                                               0)
                                           .x :
                                       0.0f;
      const float hz = (w.z > 1e-4f) ? ccl_triplanar_sample_2d(kg,
                                                               sd,
                                                               node.height_id,
                                                               h_img_flags,
                                                               h_miss,
                                                               uv_z,
                                                               dx_z,
                                                               dy_z,
                                                               anti_tile,
                                                               anti_tile_scale_val,
                                                               anti_tile_jitter_val,
                                                               0)
                                           .x :
                                       0.0f;
      const float3 h_val = make_float3(hx, hy, hz) * h_mul;
      const float3 h_w = w * (make_float3(1.0f) + max(h_val, zero_float3()) * h_contrast);
      const float max_h = max(h_w.x, max(h_w.y, h_w.z));
      const float depth = max(1.0f / (1.0f + h_contrast * 6.0f), 0.02f);
      w = max(h_w - make_float3(max_h - depth), zero_float3());
      w /= max(w.x + w.y + w.z, 1e-6f);
    }

    if (one_tap) {
      /* Object-space stable hash with Cycles Bake (ray_length == 0) fallback. */
      const float ray_jitter = (sd->ray_length > 0.0f) ? (sd->ray_length * 131.0f) :
                                                         (sd->u * 997.0f + sd->v * 577.0f);
      const float xi = hash_float3_to_float(P * 4096.0f + make_float3(ray_jitter));
      float4 samp;
      float3 T, B, pN;
      float p_rot;
      if (xi < w.x) {
        samp = ccl_triplanar_sample_2d(kg,
                                       sd,
                                       node.id,
                                       node.img_flags,
                                       missing_rgba,
                                       uv_x,
                                       dx_x,
                                       dy_x,
                                       anti_tile,
                                       anti_tile_scale_val,
                                       anti_tile_jitter_val,
                                       normal_mode);
        T = make_float3(0.0f, s.x, 0.0f);
        B = make_float3(0.0f, 0.0f, 1.0f);
        pN = make_float3(s.x, 0.0f, 0.0f);
        p_rot = rotation.x;
      }
      else if (xi < w.x + w.y) {
        samp = ccl_triplanar_sample_2d(kg,
                                       sd,
                                       node.id,
                                       node.img_flags,
                                       missing_rgba,
                                       uv_y,
                                       dx_y,
                                       dy_y,
                                       anti_tile,
                                       anti_tile_scale_val,
                                       anti_tile_jitter_val,
                                       normal_mode);
        T = make_float3(-s.y, 0.0f, 0.0f);
        B = make_float3(0.0f, 0.0f, 1.0f);
        pN = make_float3(0.0f, s.y, 0.0f);
        p_rot = rotation.y;
      }
      else {
        samp = ccl_triplanar_sample_2d(kg,
                                       sd,
                                       node.id,
                                       node.img_flags,
                                       missing_rgba,
                                       uv_z,
                                       dx_z,
                                       dy_z,
                                       anti_tile,
                                       anti_tile_scale_val,
                                       anti_tile_jitter_val,
                                       normal_mode);
        T = make_float3(1.0f, 0.0f, 0.0f);
        B = make_float3(0.0f, s.z, 0.0f);
        pN = make_float3(0.0f, 0.0f, s.z);
        p_rot = rotation.z;
      }
      if (is_normal) {
        float3 n_res = safe_normalize(ccl_triplanar_blend_plane_normal(
            make_float3(samp.x, samp.y, samp.z), p_rot, N, T, B, pN, normal_mode));
        if (obj_space && sd->object != OBJECT_NONE) {
          object_normal_transform(kg, sd, &n_res);
          n_res = safe_normalize(n_res);
        }
        out_c = make_float4(n_res.x * 0.5f + 0.5f, n_res.y * 0.5f + 0.5f, n_res.z * 0.5f + 0.5f, samp.w);
      }
      else {
        out_c = samp;
      }
    }
    else {
      float4 sx_c = zero_float4();
      float4 sy_c = zero_float4();
      float4 sz_c = zero_float4();
      if (w.x > 1e-4f) {
        sx_c = ccl_triplanar_sample_2d(kg,
                                       sd,
                                       node.id,
                                       node.img_flags,
                                       missing_rgba,
                                       uv_x,
                                       dx_x,
                                       dy_x,
                                       anti_tile,
                                       anti_tile_scale_val,
                                       anti_tile_jitter_val,
                                       normal_mode);
      }
      if (w.y > 1e-4f) {
        sy_c = ccl_triplanar_sample_2d(kg,
                                       sd,
                                       node.id,
                                       node.img_flags,
                                       missing_rgba,
                                       uv_y,
                                       dx_y,
                                       dy_y,
                                       anti_tile,
                                       anti_tile_scale_val,
                                       anti_tile_jitter_val,
                                       normal_mode);
      }
      if (w.z > 1e-4f) {
        sz_c = ccl_triplanar_sample_2d(kg,
                                       sd,
                                       node.id,
                                       node.img_flags,
                                       missing_rgba,
                                       uv_z,
                                       dx_z,
                                       dy_z,
                                       anti_tile,
                                       anti_tile_scale_val,
                                       anti_tile_jitter_val,
                                       normal_mode);
      }

      if (h_contrast > 1e-4f && !use_height_ima && !is_normal) {
        const float3 luma_w = make_float3(0.2126f, 0.7152f, 0.0722f);
        const float3 h_val = make_float3(dot(make_float3(sx_c.x, sx_c.y, sx_c.z), luma_w),
                                         dot(make_float3(sy_c.x, sy_c.y, sy_c.z), luma_w),
                                         dot(make_float3(sz_c.x, sz_c.y, sz_c.z), luma_w)) *
                             h_mul;
        const float3 h_w = w * (make_float3(1.0f) + max(h_val, zero_float3()) * h_contrast);
        const float max_h = max(h_w.x, max(h_w.y, h_w.z));
        const float depth = max(1.0f / (1.0f + h_contrast * 6.0f), 0.02f);
        w = max(h_w - make_float3(max_h - depth), zero_float3());
        w /= max(w.x + w.y + w.z, 1e-6f);
      }

      if (is_normal) {
        const float3 nx = (w.x > 1e-4f) ? ccl_triplanar_blend_plane_normal(
                                              make_float3(sx_c.x, sx_c.y, sx_c.z),
                                              rotation.x,
                                              N,
                                              make_float3(0.0f, s.x, 0.0f),
                                              make_float3(0.0f, 0.0f, 1.0f),
                                              make_float3(s.x, 0.0f, 0.0f),
                                              normal_mode) :
                                          zero_float3();
        const float3 ny = (w.y > 1e-4f) ? ccl_triplanar_blend_plane_normal(
                                              make_float3(sy_c.x, sy_c.y, sy_c.z),
                                              rotation.y,
                                              N,
                                              make_float3(-s.y, 0.0f, 0.0f),
                                              make_float3(0.0f, 0.0f, 1.0f),
                                              make_float3(0.0f, s.y, 0.0f),
                                              normal_mode) :
                                          zero_float3();
        const float3 nz = (w.z > 1e-4f) ? ccl_triplanar_blend_plane_normal(
                                              make_float3(sz_c.x, sz_c.y, sz_c.z),
                                              rotation.z,
                                              N,
                                              make_float3(1.0f, 0.0f, 0.0f),
                                              make_float3(0.0f, s.z, 0.0f),
                                              make_float3(0.0f, 0.0f, s.z),
                                              normal_mode) :
                                          zero_float3();
        float3 n_res = safe_normalize(nx * w.x + ny * w.y + nz * w.z);
        if (obj_space && sd->object != OBJECT_NONE) {
          object_normal_transform(kg, sd, &n_res);
          n_res = safe_normalize(n_res);
        }
        const float alpha_mix = sx_c.w * w.x + sy_c.w * w.y + sz_c.w * w.z;
        out_c = make_float4(n_res.x * 0.5f + 0.5f, n_res.y * 0.5f + 0.5f, n_res.z * 0.5f + 0.5f, alpha_mix);
      }
      else {
        out_c = sx_c * w.x + sy_c * w.y + sz_c * w.z;
      }
    }
  }

  if (stack_valid(node.out_offset)) {
    stack_store_float3(stack, node.out_offset, make_float3(out_c.x, out_c.y, out_c.z));
  }
  if (stack_valid(node.alpha_offset)) {
    stack_store_float(stack, node.alpha_offset, out_c.w);
  }
}

CCL_NAMESPACE_END
