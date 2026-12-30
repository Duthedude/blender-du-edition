/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/globals.h"
#include "kernel/svm/image.h"
#include "kernel/svm/node_types.h"
#include "kernel/svm/util.h"
#include "util/math.h"

CCL_NAMESPACE_BEGIN

#define CCL_DECAL_TEX_BASE (1u << 0u)
#define CCL_DECAL_TEX_CUSTOM_ALPHA (1u << 1u)
#define CCL_DECAL_TEX_NORMAL (1u << 2u)
#define CCL_DECAL_TEX_HEIGHT (1u << 3u)
#define CCL_DECAL_TEX_MASK (1u << 4u)
#define CCL_DECAL_TEX_EMISSIVE (1u << 5u)

#define CCL_DECAL_AFFECT_ALBEDO (1u << 0u)
#define CCL_DECAL_AFFECT_NORMAL (1u << 1u)
#define CCL_DECAL_AFFECT_MASK (1u << 2u)
#define CCL_DECAL_AFFECT_EMISSION (1u << 3u)

#define CCL_DECAL_FLAG0_WRAP_AROUND (1 << 0)
#define CCL_DECAL_FLAG0_TRIPLANAR (1 << 1)
#define CCL_DECAL_FLAG0_TRIPLANAR_WORLD (1 << 2)
#define CCL_DECAL_FLAG0_CUSTOM_ALPHA (1 << 3)
#define CCL_DECAL_FLAG0_UNPACK_NORMAL (1 << 4)
#define CCL_DECAL_FLAG0_INVERT_NORMAL_Y (1 << 5)
#define CCL_DECAL_FLAG0_NORMAL_ADDITIVE (1 << 6)
#define CCL_DECAL_FLAG0_PROC_NORMAL (1 << 7)
#define CCL_DECAL_FLAG0_PROC_INVERT (1 << 8)
#define CCL_DECAL_FLAG0_HEIGHT_INVERT (1 << 9)
#define CCL_DECAL_FLAG0_HEIGHT_BUMP (1 << 10)
#define CCL_DECAL_FLAG0_HEIGHT_BUMP_INVERT (1 << 11)
#define CCL_DECAL_FLAG0_HEIGHT_CLIP_EDGES (1 << 12)
#define CCL_DECAL_FLAG0_NORMAL_ALPHA_ROUGHNESS (1 << 13)
#define CCL_DECAL_FLAG0_INVERT_ROUGHNESS (1 << 14)
#define CCL_DECAL_FLAG0_ANGLE_FADE (1 << 15)
#define CCL_DECAL_FLAG0_ALPHA_CLIP (1 << 17)

ccl_device_inline float3 decal_svm_safe_normalize(const float3 v)
{
  const float len2 = dot(v, v);
  return (len2 > 1e-10f) ? (v * (1.0f / sqrtf(len2))) : make_float3(0.0f, 0.0f, 1.0f);
}

ccl_device_inline float decal_svm_smoothstep(const float e0, const float e1, const float x)
{
  const float t = saturatef((x - e0) / max(e1 - e0, 1e-5f));
  return t * t * (3.0f - 2.0f * t);
}

ccl_device_inline float decal_svm_angle_fade(const float cos_end,
                                             const float cos_start,
                                             const float cos_theta)
{
  if (cos_start <= cos_end + 1e-5f) {
    return (cos_theta >= cos_end) ? 1.0f : 0.0f;
  }
  return decal_svm_smoothstep(cos_end, cos_start, cos_theta);
}

ccl_device_inline float decal_svm_distance_fade(const float start_dist,
                                                const float draw_dist,
                                                const float dist_cam)
{
  if (start_dist >= draw_dist - 1e-4f) {
    return (dist_cam <= draw_dist) ? 1.0f : 0.0f;
  }
  return 1.0f - decal_svm_smoothstep(start_dist, draw_dist, dist_cam);
}

ccl_device_inline float decal_svm_extract_channel(const float4 c, const int ch)
{
  if (ch == 1) {
    return c.y;
  }
  if (ch == 2) {
    return c.z;
  }
  if (ch == 3) {
    return c.w;
  }
  if (ch == 4) {
    return dot(make_float3(c), make_float3(0.2126729f, 0.7151522f, 0.0721750f));
  }
  return c.x;
}

ccl_device_inline float decal_svm_alpha_sharpness(const float a, const float sharpness)
{
  if (sharpness <= 1.0f) {
    return a;
  }
  const float half_w = 0.5f / sharpness;
  return decal_svm_smoothstep(saturatef(0.5f - half_w), saturatef(0.5f + half_w), a);
}

ccl_device_inline float3 decal_svm_blend_rnm(const float3 base_n, const float3 detail_n)
{
  const float3 t = base_n + make_float3(0.0f, 0.0f, 1.0f);
  const float3 u = detail_n * make_float3(-1.0f, -1.0f, 1.0f);
  return decal_svm_safe_normalize(t * (dot(t, u) / max(t.z, 1e-4f)) - u);
}

ccl_device_inline float3 decal_svm_unpack_normal(const float4 s,
                                                 const bool unpack_rgb,
                                                 const bool invert_y)
{
  float3 n = make_float3(s) * 2.0f - make_float3(1.0f);
  if (unpack_rgb) {
    if (s.z < 0.1f && s.w > 0.01f && s.w < 0.99f) {
      const float nx = s.w * 2.0f - 1.0f;
      const float ny = s.y * 2.0f - 1.0f;
      n = make_float3(nx, ny, sqrtf(max(0.0f, 1.0f - nx * nx - ny * ny)));
    }
    else if (s.z > 0.98f || s.z < 0.02f) {
      const float nx = s.x * 2.0f - 1.0f;
      const float ny = s.y * 2.0f - 1.0f;
      n = make_float3(nx, ny, sqrtf(max(0.0f, 1.0f - nx * nx - ny * ny)));
    }
  }
  if (invert_y) {
    n.y = -n.y;
  }
  return decal_svm_safe_normalize(n);
}

ccl_device_inline float decal_svm_soft_light_ch(const float b, const float s)
{
  if (s <= 0.5f) {
    return b - (1.0f - 2.0f * s) * b * (1.0f - b);
  }
  const float d = (b <= 0.25f) ? (((16.0f * b - 12.0f) * b + 4.0f) * b) : sqrtf(max(b, 0.0f));
  return b + (2.0f * s - 1.0f) * (d - b);
}

ccl_device_inline float3 decal_svm_blend_color(const float3 base_rgb,
                                               const float3 decal_rgb,
                                               const int mode,
                                               const float strength)
{
  float3 res = decal_rgb;
  if (mode == 1) {
    res = base_rgb * decal_rgb;
  }
  else if (mode == 2) {
    res = base_rgb + decal_rgb;
  }
  else if (mode == 3) {
    res = one_float3() - (one_float3() - base_rgb) * (one_float3() - decal_rgb);
  }
  else if (mode == 4) {
    res = make_float3(
        (base_rgb.x < 0.5f) ? (2.0f * base_rgb.x * decal_rgb.x) :
                              (1.0f - 2.0f * (1.0f - base_rgb.x) * (1.0f - decal_rgb.x)),
        (base_rgb.y < 0.5f) ? (2.0f * base_rgb.y * decal_rgb.y) :
                              (1.0f - 2.0f * (1.0f - base_rgb.y) * (1.0f - decal_rgb.y)),
        (base_rgb.z < 0.5f) ? (2.0f * base_rgb.z * decal_rgb.z) :
                              (1.0f - 2.0f * (1.0f - base_rgb.z) * (1.0f - decal_rgb.z)));
  }
  else if (mode == 5) {
    res = make_float3(decal_svm_soft_light_ch(saturatef(base_rgb.x), saturatef(decal_rgb.x)),
                      decal_svm_soft_light_ch(saturatef(base_rgb.y), saturatef(decal_rgb.y)),
                      decal_svm_soft_light_ch(saturatef(base_rgb.z), saturatef(decal_rgb.z)));
  }
  else if (mode == 6) {
    res = make_float3(
        (decal_rgb.x < 0.5f) ? (2.0f * base_rgb.x * decal_rgb.x) :
                               (1.0f - 2.0f * (1.0f - base_rgb.x) * (1.0f - decal_rgb.x)),
        (decal_rgb.y < 0.5f) ? (2.0f * base_rgb.y * decal_rgb.y) :
                               (1.0f - 2.0f * (1.0f - base_rgb.y) * (1.0f - decal_rgb.y)),
        (decal_rgb.z < 0.5f) ? (2.0f * base_rgb.z * decal_rgb.z) :
                               (1.0f - 2.0f * (1.0f - base_rgb.z) * (1.0f - decal_rgb.z)));
  }
  else if (mode == 7) {
    res = make_float3(
        (decal_rgb.x <= 1e-4f) ? 0.0f : (1.0f - saturatef((1.0f - base_rgb.x) / decal_rgb.x)),
        (decal_rgb.y <= 1e-4f) ? 0.0f : (1.0f - saturatef((1.0f - base_rgb.y) / decal_rgb.y)),
        (decal_rgb.z <= 1e-4f) ? 0.0f : (1.0f - saturatef((1.0f - base_rgb.z) / decal_rgb.z)));
  }
  else if (mode == 8) {
    res = make_float3(
        (decal_rgb.x >= 0.9999f) ? 1.0f : saturatef(base_rgb.x / max(1.0f - decal_rgb.x, 1e-4f)),
        (decal_rgb.y >= 0.9999f) ? 1.0f : saturatef(base_rgb.y / max(1.0f - decal_rgb.y, 1e-4f)),
        (decal_rgb.z >= 0.9999f) ? 1.0f : saturatef(base_rgb.z / max(1.0f - decal_rgb.z, 1e-4f)));
  }
  else if (mode == 9) {
    res = fabs(base_rgb - decal_rgb);
  }
  else if (mode == 10) {
    res = max(base_rgb - decal_rgb, zero_float3());
  }
  return mix(decal_rgb, res, strength);
}

ccl_device_inline float4 decal_svm_sample(KernelGlobals kg,
                                          ccl_private ShaderData *sd,
                                          const ccl_global KernelDecal &d,
                                          const int slot,
                                          const float2 uv)
{
  const int img_id = d.image_ids[slot];
  if (img_id < 0) {
    return make_float4(1.0f, 1.0f, 1.0f, 1.0f);
  }
  return svm_image_texture(
      kg, sd, img_id, dual2(uv), d.image_flags[slot], make_float4(1.0f, 1.0f, 1.0f, 1.0f));
}

ccl_device_inline float decal_svm_raw_alpha(KernelGlobals kg,
                                            ccl_private ShaderData *sd,
                                            const ccl_global KernelDecal &d,
                                            const float2 uv)
{
  if ((d.flags0 & CCL_DECAL_FLAG0_CUSTOM_ALPHA) != 0 &&
      (d.tex_flags & CCL_DECAL_TEX_CUSTOM_ALPHA) != 0u)
  {
    return decal_svm_extract_channel(decal_svm_sample(kg, sd, d, 1, uv), d.custom_alpha_channel);
  }
  if ((d.tex_flags & CCL_DECAL_TEX_BASE) != 0u) {
    return decal_svm_sample(kg, sd, d, 0, uv).w;
  }
  return 1.0f;
}

ccl_device_inline float decal_svm_blurred_alpha(KernelGlobals kg,
                                                ccl_private ShaderData *sd,
                                                const ccl_global KernelDecal &d,
                                                const float2 uv)
{
  const float blur = d.alpha_params.z;
  if (blur <= 0.001f) {
    return decal_svm_raw_alpha(kg, sd, d, uv);
  }
  const int slot = ((d.flags0 & CCL_DECAL_FLAG0_CUSTOM_ALPHA) != 0 &&
                    (d.tex_flags & CCL_DECAL_TEX_CUSTOM_ALPHA) != 0u) ?
                       1 :
                       0;
  const float2 o = make_float2(d.texel_size[slot * 2], d.texel_size[slot * 2 + 1]) * blur;
  float a = decal_svm_raw_alpha(kg, sd, d, uv) * 0.227027f;
  a += (decal_svm_raw_alpha(kg, sd, d, uv + make_float2(o.x, 0.0f)) +
        decal_svm_raw_alpha(kg, sd, d, uv - make_float2(o.x, 0.0f))) *
       0.1945946f;
  a += (decal_svm_raw_alpha(kg, sd, d, uv + make_float2(0.0f, o.y)) +
        decal_svm_raw_alpha(kg, sd, d, uv - make_float2(0.0f, o.y))) *
       0.1945946f;
  a += (decal_svm_raw_alpha(kg, sd, d, uv + make_float2(o.x, o.y)) +
        decal_svm_raw_alpha(kg, sd, d, uv - make_float2(o.x, o.y))) *
       0.0945946f;
  a += (decal_svm_raw_alpha(kg, sd, d, uv + make_float2(-o.x, o.y)) +
        decal_svm_raw_alpha(kg, sd, d, uv + make_float2(o.x, -o.y))) *
       0.0945946f;
  return a;
}

ccl_device_inline float decal_svm_active_alpha(KernelGlobals kg,
                                               ccl_private ShaderData *sd,
                                               const ccl_global KernelDecal &d,
                                               const float2 uv)
{
  const float a = saturatef(decal_svm_blurred_alpha(kg, sd, d, uv) * d.base_color.w *
                            d.alpha_params.x);
  return decal_svm_alpha_sharpness(a, d.alpha_params.y);
}

ccl_device_inline float3 decal_svm_proc_normal(KernelGlobals kg,
                                               ccl_private ShaderData *sd,
                                               const ccl_global KernelDecal &d,
                                               const float2 uv)
{
  const int slot = ((d.flags0 & CCL_DECAL_FLAG0_CUSTOM_ALPHA) != 0 &&
                    (d.tex_flags & CCL_DECAL_TEX_CUSTOM_ALPHA) != 0u) ?
                       1 :
                       0;
  const float dist = max(d.proj_params1.z, 0.01f);
  const float2 delta = make_float2(d.texel_size[slot * 2], d.texel_size[slot * 2 + 1]) * dist;
  const float tl = decal_svm_active_alpha(kg, sd, d, uv + make_float2(-delta.x, delta.y));
  const float t = decal_svm_active_alpha(kg, sd, d, uv + make_float2(0.0f, delta.y));
  const float tr = decal_svm_active_alpha(kg, sd, d, uv + make_float2(delta.x, delta.y));
  const float l = decal_svm_active_alpha(kg, sd, d, uv + make_float2(-delta.x, 0.0f));
  const float r = decal_svm_active_alpha(kg, sd, d, uv + make_float2(delta.x, 0.0f));
  const float bl = decal_svm_active_alpha(kg, sd, d, uv + make_float2(-delta.x, -delta.y));
  const float b = decal_svm_active_alpha(kg, sd, d, uv + make_float2(0.0f, -delta.y));
  const float br = decal_svm_active_alpha(kg, sd, d, uv + make_float2(delta.x, -delta.y));
  float dx = ((tr + 2.0f * r + br) - (tl + 2.0f * l + bl)) * 0.25f;
  float dy = ((tl + 2.0f * t + tr) - (bl + 2.0f * b + br)) * 0.25f;
  if ((d.flags0 & CCL_DECAL_FLAG0_PROC_INVERT) != 0) {
    dx = -dx;
    dy = -dy;
  }
  return decal_svm_safe_normalize(
      make_float3(-dx * d.proj_params1.y, -dy * d.proj_params1.y, 1.0f));
}

ccl_device_inline float decal_svm_height(KernelGlobals kg,
                                         ccl_private ShaderData *sd,
                                         const ccl_global KernelDecal &d,
                                         const float2 uv)
{
  float h = 0.5f;
  if (d.height_source == 0 && (d.tex_flags & CCL_DECAL_TEX_HEIGHT) != 0u) {
    h = decal_svm_extract_channel(decal_svm_sample(kg, sd, d, 3, uv), d.height_channel);
  }
  else if (d.height_source == 1) {
    h = decal_svm_raw_alpha(kg, sd, d, uv);
  }
  else if (d.height_source == 2 && (d.tex_flags & CCL_DECAL_TEX_BASE) != 0u) {
    h = decal_svm_sample(kg, sd, d, 0, uv).w;
  }
  else if (d.height_source == 3 && (d.tex_flags & CCL_DECAL_TEX_NORMAL) != 0u) {
    h = decal_svm_sample(kg, sd, d, 2, uv).w;
  }
  if ((d.flags0 & CCL_DECAL_FLAG0_HEIGHT_INVERT) != 0) {
    h = 1.0f - h;
  }
  return h;
}

ccl_device_inline float3 decal_svm_height_bump(KernelGlobals kg,
                                               ccl_private ShaderData *sd,
                                               const ccl_global KernelDecal &d,
                                               const float2 uv)
{
  int slot = 0;
  if (d.height_source == 0 && (d.tex_flags & CCL_DECAL_TEX_HEIGHT) != 0u) {
    slot = 3;
  }
  else if (d.height_source == 1 && (d.flags0 & CCL_DECAL_FLAG0_CUSTOM_ALPHA) != 0 &&
           (d.tex_flags & CCL_DECAL_TEX_CUSTOM_ALPHA) != 0u)
  {
    slot = 1;
  }
  else if (d.height_source == 3 && (d.tex_flags & CCL_DECAL_TEX_NORMAL) != 0u) {
    slot = 2;
  }
  const float dist = max(d.height_params.x, 0.01f);
  const float2 delta = make_float2(d.texel_size[slot * 2], d.texel_size[slot * 2 + 1]) * dist;
  const float tl = decal_svm_height(kg, sd, d, uv + make_float2(-delta.x, delta.y));
  const float t = decal_svm_height(kg, sd, d, uv + make_float2(0.0f, delta.y));
  const float tr = decal_svm_height(kg, sd, d, uv + make_float2(delta.x, delta.y));
  const float l = decal_svm_height(kg, sd, d, uv + make_float2(-delta.x, 0.0f));
  const float r = decal_svm_height(kg, sd, d, uv + make_float2(delta.x, 0.0f));
  const float bl = decal_svm_height(kg, sd, d, uv + make_float2(-delta.x, -delta.y));
  const float b = decal_svm_height(kg, sd, d, uv + make_float2(0.0f, -delta.y));
  const float br = decal_svm_height(kg, sd, d, uv + make_float2(delta.x, -delta.y));
  float dx = ((tr + 2.0f * r + br) - (tl + 2.0f * l + bl)) * 0.25f;
  float dy = ((tl + 2.0f * t + tr) - (bl + 2.0f * b + br)) * 0.25f;
  if ((d.flags0 & CCL_DECAL_FLAG0_HEIGHT_BUMP_INVERT) != 0) {
    dx = -dx;
    dy = -dy;
  }
  return decal_svm_safe_normalize(
      make_float3(-dx * d.proj_params1.w, -dy * d.proj_params1.w, 1.0f));
}

ccl_device_inline float2 decal_svm_apply_pom(KernelGlobals kg,
                                             ccl_private ShaderData *sd,
                                             const ccl_global KernelDecal &d,
                                             const float2 uv,
                                             const float3 view_dir_ts,
                                             const float2 uv_scale)
{
  const float amp = d.height_params.y;
  const float center = d.height_params.z;
  if (d.height_parallax_mode <= 0 || amp <= 1e-5f) {
    return uv;
  }
  const float abs_vz = fabsf(view_dir_ts.z);
  const float grazing_fade = decal_svm_smoothstep(0.05f, 0.25f, abs_vz);
  if (grazing_fade <= 1e-4f) {
    return uv;
  }
  const float2 span = (make_float2(view_dir_ts.x, view_dir_ts.y) / max(abs_vz, 0.15f)) *
                      (amp * grazing_fade) * uv_scale;
  if (d.height_parallax_mode == 1) {
    return uv + span * (decal_svm_height(kg, sd, d, uv) - center);
  }
  const int min_steps = clamp(int(d.remap1.z + 0.5f), 2, 64);
  const int max_steps = clamp(int(d.remap1.w + 0.5f), min_steps, 128);
  const int num_steps = int(
      floorf(mix(float(max_steps), float(min_steps), saturatef(abs_vz)) + 0.5f));
  const float layer_step = 1.0f / float(num_steps);
  const float2 delta_uv = span * layer_step;

  float curr_layer = 1.0f;
  float2 curr_uv = uv + span * (1.0f - center);
  float curr_h = decal_svm_height(kg, sd, d, curr_uv);
  float prev_layer = curr_layer;
  float2 prev_uv = curr_uv;
  float prev_h = curr_h;

  for (int i = 0; i < num_steps; i++) {
    if (curr_h >= curr_layer) {
      break;
    }
    prev_layer = curr_layer;
    prev_uv = curr_uv;
    prev_h = curr_h;
    curr_layer -= layer_step;
    curr_uv = curr_uv - delta_uv;
    curr_h = decal_svm_height(kg, sd, d, curr_uv);
  }

  const float2 mid_uv = 0.5f * (prev_uv + curr_uv);
  const float mid_layer = 0.5f * (prev_layer + curr_layer);
  const float mid_h = decal_svm_height(kg, sd, d, mid_uv);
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

  const float after_diff = curr_h - curr_layer;
  const float before_diff = prev_layer - prev_h;
  const float w = saturatef(before_diff / max(after_diff + before_diff, 1e-5f));
  return mix(prev_uv, curr_uv, w);
}

ccl_device_noinline void svm_node_decal_evaluate(KernelGlobals kg,
                                                 ccl_private ShaderData *sd,
                                                 ccl_private float *ccl_restrict stack,
                                                 const ccl_global SVMNodeDecalEval &ccl_restrict node)
{
  float3 base_out = stack_load(stack, node.base_color_in);
  float metal_out = stack_load(stack, node.metallic_in);
  float rough_out = stack_load(stack, node.roughness_in);
  float alpha_out = stack_load(stack, node.alpha_in);
  float3 norm_out = stack_valid(node.normal_in) ? stack_load_float3(stack, node.normal_in) : sd->N;
  float3 emi_col_out = stack_load(stack, node.emission_color_in);
  float emi_str_out = stack_load(stack, node.emission_strength_in);

  const int num_decals = kernel_data.integrator.num_decals;
  if (num_decals > 0 && sd->object != OBJECT_NONE) {
    const ccl_global KernelObject &kobj = kernel_data_fetch(objects, sd->object);
    /* Smooth interpolated vertex normal (unperturbed by decals/bump) for wrap/triplanar/fade. */
    const float3 geom_n = (dot(sd->N, sd->N) > 1e-10f) ? decal_svm_safe_normalize(sd->N) :
                                                         decal_svm_safe_normalize(sd->Ng);
    const float3 V = decal_svm_safe_normalize(sd->wi);
    const Transform c2w = kernel_data.cam.cameratoworld;
    const float3 cam_pos = make_float3(c2w.x.w, c2w.y.w, c2w.z.w);
    float dist_cam = -1.0f;

    for (int di = 0; di < num_decals; di++) {
      const ccl_global KernelDecal &d = kernel_data_fetch(decals, di);

      /* World-space AABB early reject before loading matrices or sampling textures. */
      if (sd->P.x < d.bbox_min.x || sd->P.x > d.bbox_max.x || sd->P.y < d.bbox_min.y ||
          sd->P.y > d.bbox_max.y || sd->P.z < d.bbox_min.z || sd->P.z > d.bbox_max.z)
      {
        continue;
      }

      const float opacity = d.size_opacity.w;
      if (opacity <= 1e-4f) {
        continue;
      }

      if (d.use_layer_mask != 0 && (kobj.decal_layer_mask & d.object_layer_mask) == 0u) {
        continue;
      }
      if (d.collection_bit != 0u) {
        const bool in_coll = (kobj.decal_collection_bits & d.collection_bit) != 0u;
        if ((d.linking_mode == 0 && !in_coll) || (d.linking_mode == 1 && in_coll)) {
          continue;
        }
      }

      const Transform w2d = d.world_to_decal;
      const Transform n2w = d.normal_to_world;
      const float3 p_local = transform_point(&w2d, sd->P);
      const float3 sz = max(make_float3(d.size_opacity), make_float3(1e-4f));
      const float3 pos_ds = p_local / sz + make_float3(0.5f);

      if (pos_ds.x < 0.0f || pos_ds.x > 1.0f || pos_ds.y < 0.0f || pos_ds.y > 1.0f ||
          pos_ds.z < 0.0f || pos_ds.z > 1.0f)
      {
        continue;
      }

      const bool is_tri = (d.flags0 & CCL_DECAL_FLAG0_TRIPLANAR) != 0;
      const bool is_tri_ws = (d.flags0 & CCL_DECAL_FLAG0_TRIPLANAR_WORLD) != 0;
      const bool is_wrap = !is_tri && (d.flags0 & CCL_DECAL_FLAG0_WRAP_AROUND) != 0;

      const float3 d_right = decal_svm_safe_normalize(
          transform_direction(&n2w, make_float3(1, 0, 0)));
      const float3 d_up = decal_svm_safe_normalize(transform_direction(&n2w, make_float3(0, 1, 0)));
      const float3 d_back = decal_svm_safe_normalize(
          transform_direction(&n2w, make_float3(0, 0, 1)));
      const float3 n_local = decal_svm_safe_normalize(
          make_float3(dot(geom_n, d_right), dot(geom_n, d_up), dot(geom_n, d_back)));

      float2 decal_uv_ds = make_float2(pos_ds.x, pos_ds.y);
      float3 wrap_t = d_right;
      float3 wrap_b = d_up;
      float3 wrap_n = d_back;

      if (is_wrap) {
        const float2 p_meters = make_float2(p_local.x, p_local.y);
        const float depth_01 = 0.5f - p_local.z / sz.z;
        const float d_meters = (depth_01 - d.proj_params0.y) * sz.z;
        const float2 n_xy = make_float2(n_local.x, n_local.y);
        const float slope_align = dot(p_meters, n_xy);
        const float front_w = (d_meters >= 0.0f) ?
                                  1.0f :
                                  saturatef(-slope_align / max(0.05f * min(sz.x, sz.y), 1e-4f));
        const float2 wrap_ofs = n_xy * ((d_meters * front_w * d.proj_params0.x) /
                                        (1.0f + max(n_local.z, 0.0f)));
        decal_uv_ds = (p_meters + wrap_ofs) / make_float2(sz.x, sz.y) + make_float2(0.5f);

        const float c = dot(wrap_n, geom_n);
        if (c > -0.99f) {
          const float inv_1pc = 1.0f / max(1.0f + c, 1e-3f);
          wrap_t = decal_svm_safe_normalize(wrap_t -
                                            (dot(wrap_t, geom_n) * inv_1pc) * (wrap_n + geom_n));
          wrap_b = decal_svm_safe_normalize(wrap_b -
                                            (dot(wrap_b, geom_n) * inv_1pc) * (wrap_n + geom_n));
          wrap_n = geom_n;
        }
        else {
          wrap_t = -wrap_t;
          wrap_n = -wrap_n;
        }
      }

      if (!is_tri && (decal_uv_ds.x <= 0.0f || decal_uv_ds.x >= 1.0f || decal_uv_ds.y <= 0.0f ||
                      decal_uv_ds.y >= 1.0f))
      {
        continue;
      }

      float fade = opacity;
      const float edge_fade = d.pivot_edge_fade.w;
      if (edge_fade > 1e-4f) {
        const float dx = is_tri ? min(pos_ds.x, 1.0f - pos_ds.x) :
                                  min(decal_uv_ds.x, 1.0f - decal_uv_ds.x);
        const float dy = is_tri ? min(pos_ds.y, 1.0f - pos_ds.y) :
                                  min(decal_uv_ds.y, 1.0f - decal_uv_ds.y);
        const float dz = min(pos_ds.z, 1.0f - pos_ds.z);
        const float fd = max(edge_fade * 0.5f, 1e-4f);
        fade *= decal_svm_smoothstep(0.0f, 1.0f, saturatef(dx / fd)) *
                decal_svm_smoothstep(0.0f, 1.0f, saturatef(dy / fd)) *
                decal_svm_smoothstep(0.0f, 1.0f, saturatef(dz / fd));
      }
      if ((d.flags0 & CCL_DECAL_FLAG0_ANGLE_FADE) != 0) {
        fade *= decal_svm_angle_fade(d.fade_params.y, d.fade_params.x, dot(geom_n, d_back));
      }
      const float draw_dist = d.fade_params.z;
      if (draw_dist > 1e-3f) {
        if (dist_cam < 0.0f) {
          dist_cam = len(sd->P - cam_pos);
        }
        fade *= decal_svm_distance_fade(draw_dist * d.fade_params.w, draw_dist, dist_cam);
      }

      if (fade <= 1e-4f) {
        continue;
      }

      const float2 uv_scale = make_float2(d.uv_scale_bias.x, d.uv_scale_bias.y);
      const float2 uv_bias = make_float2(d.uv_scale_bias.z, d.uv_scale_bias.w);
      float2 uv_main = decal_uv_ds * uv_scale + uv_bias;

      float2 tri_tiling = make_float2(d.proj_params0.w, d.proj_params1.x);
      if (tri_tiling.x == 0.0f && tri_tiling.y == 0.0f) {
        tri_tiling = make_float2(1.0f);
      }
      const float3 tri_co = is_tri_ws ? sd->P : pos_ds;
      const float3 tri_n = is_tri_ws ? geom_n : n_local;
      float3 tri_w = make_float3(0.0f);
      if (is_tri) {
        const float sharp = d.proj_params0.z;
        tri_w = make_float3(powf(max(fabsf(tri_n.x), 1e-4f), sharp),
                            powf(max(fabsf(tri_n.y), 1e-4f), sharp),
                            powf(max(fabsf(tri_n.z), 1e-4f), sharp));
        tri_w /= (tri_w.x + tri_w.y + tri_w.z + 1e-5f);
      }
      float2 uv_x = (make_float2(tri_co.z, tri_co.y) * uv_scale) * tri_tiling + uv_bias;
      float2 uv_y = (make_float2(tri_co.x, tri_co.z) * uv_scale) * tri_tiling + uv_bias;
      float2 uv_z = (make_float2(tri_co.x, tri_co.y) * uv_scale) * tri_tiling + uv_bias;

      bool clipped = false;
      if (d.height_parallax_mode > 0 && d.height_params.y > 1e-5f) {
        if (is_tri) {
          const float3 sx = make_float3(tri_n.x < 0.0f ? -1.0f : 1.0f,
                                        tri_n.y < 0.0f ? -1.0f : 1.0f,
                                        tri_n.z < 0.0f ? -1.0f : 1.0f);
          const float3 Vs = is_tri_ws ? V :
                                        make_float3(dot(V, d_right), dot(V, d_up), dot(V, d_back));
          const float2 sc_t = fabs(uv_scale * tri_tiling);
          uv_x = decal_svm_apply_pom(kg, sd, d, uv_x, make_float3(Vs.z, Vs.y, Vs.x * sx.x), sc_t);
          uv_y = decal_svm_apply_pom(kg, sd, d, uv_y, make_float3(Vs.x, Vs.z, Vs.y * sx.y), sc_t);
          uv_z = decal_svm_apply_pom(kg, sd, d, uv_z, make_float3(Vs.x, Vs.y, Vs.z * sx.z), sc_t);
        }
        else {
          const float3 Vts = is_wrap ? make_float3(dot(V, wrap_t), dot(V, wrap_b), dot(V, wrap_n)) :
                                       make_float3(dot(V, d_right), dot(V, d_up), dot(V, d_back));
          uv_main = decal_svm_apply_pom(kg, sd, d, uv_main, Vts, fabs(uv_scale));
          if ((d.flags0 & CCL_DECAL_FLAG0_HEIGHT_CLIP_EDGES) != 0) {
            const float2 uv_min = min(uv_bias, uv_bias + uv_scale);
            const float2 uv_max = max(uv_bias, uv_bias + uv_scale);
            if (uv_main.x < uv_min.x || uv_main.x > uv_max.x || uv_main.y < uv_min.y ||
                uv_main.y > uv_max.y)
            {
              clipped = true;
            }
          }
        }
      }

      if (clipped) {
        continue;
      }

      float4 tex_col = make_float4(1.0f, 1.0f, 1.0f, 1.0f);
      if ((d.tex_flags & CCL_DECAL_TEX_BASE) != 0u) {
        if (is_tri) {
          tex_col = decal_svm_sample(kg, sd, d, 0, uv_x) * tri_w.x +
                    decal_svm_sample(kg, sd, d, 0, uv_y) * tri_w.y +
                    decal_svm_sample(kg, sd, d, 0, uv_z) * tri_w.z;
        }
        else {
          tex_col = decal_svm_sample(kg, sd, d, 0, uv_main);
        }
      }

      float3 decal_rgb = make_float3(tex_col) * make_float3(d.base_color);
      float active_a = tex_col.w;
      if (d.alpha_params.z > 0.001f || (d.flags0 & CCL_DECAL_FLAG0_CUSTOM_ALPHA) != 0) {
        if (is_tri) {
          active_a = decal_svm_blurred_alpha(kg, sd, d, uv_x) * tri_w.x +
                     decal_svm_blurred_alpha(kg, sd, d, uv_y) * tri_w.y +
                     decal_svm_blurred_alpha(kg, sd, d, uv_z) * tri_w.z;
        }
        else {
          active_a = decal_svm_blurred_alpha(kg, sd, d, uv_main);
        }
      }
      active_a = decal_svm_alpha_sharpness(
          saturatef(active_a * d.base_color.w * d.alpha_params.x), d.alpha_params.y);
      const float base_da = saturatef(active_a * fade);

      if (base_da <= 1e-4f) {
        continue;
      }

      if ((d.flags0 & CCL_DECAL_FLAG0_ALPHA_CLIP) != 0) {
        const float clip_thresh = d.emission_color.w;
        if (base_da >= clip_thresh) {
          alpha_out = 0.0f;
        }
        /* Alpha Clip decals are pure cutout projectors; never paint unclipped fringes below
         * threshold onto surviving or background surfaces. */
        continue;
      }

      if (fabsf(d.color_params.x - 1.0f) > 1e-4f) {
        const float g = d.color_params.x;
        decal_rgb = make_float3(powf(max(decal_rgb.x, 0.0f), g),
                                powf(max(decal_rgb.y, 0.0f), g),
                                powf(max(decal_rgb.z, 0.0f), g));
      }
      if (fabsf(d.color_params.y - 1.0f) > 1e-4f) {
        const float luma = dot(decal_rgb, make_float3(0.2126729f, 0.7151522f, 0.0721750f));
        decal_rgb = mix(make_float3(luma), decal_rgb, d.color_params.y);
      }
      if ((d.affects_flags & CCL_DECAL_AFFECT_ALBEDO) != 0u) {
        const float cw = saturatef(base_da * d.color_params.z);
        const float3 bl = decal_svm_blend_color(
            base_out, decal_rgb, d.color_blend_mode, d.alpha_params.w);
        base_out = mix(base_out, bl, cw);
      }

      float mask_blend = base_da;
      if ((d.affects_flags & CCL_DECAL_AFFECT_MASK) != 0u) {
        float d_rough = d.pbr_scalar.x;
        float d_metal = d.pbr_scalar.y;
        float d_ao = d.pbr_scalar.z;
        const bool has_mask = (d.tex_flags & CCL_DECAL_TEX_MASK) != 0u;
        const bool has_norm = (d.tex_flags & CCL_DECAL_TEX_NORMAL) != 0u;
        if (has_mask) {
          const float4 m = is_tri ? (decal_svm_sample(kg, sd, d, 4, uv_x) * tri_w.x +
                                     decal_svm_sample(kg, sd, d, 4, uv_y) * tri_w.y +
                                     decal_svm_sample(kg, sd, d, 4, uv_z) * tri_w.z) :
                                    decal_svm_sample(kg, sd, d, 4, uv_main);
          mask_blend *= m.z;
          d_metal = mix(d.remap0.z, d.remap0.w, m.x);
          d_ao = mix(d.remap1.x, d.remap1.y, m.y);
          d_rough = m.w;
        }
        const bool use_na = (d.flags0 & CCL_DECAL_FLAG0_NORMAL_ALPHA_ROUGHNESS) != 0 && has_norm;
        if (use_na) {
          d_rough = is_tri ? (decal_svm_sample(kg, sd, d, 2, uv_x).w * tri_w.x +
                              decal_svm_sample(kg, sd, d, 2, uv_y).w * tri_w.y +
                              decal_svm_sample(kg, sd, d, 2, uv_z).w * tri_w.z) :
                             decal_svm_sample(kg, sd, d, 2, uv_main).w;
        }
        if ((d.flags0 & CCL_DECAL_FLAG0_INVERT_ROUGHNESS) != 0) {
          d_rough = 1.0f - d_rough;
        }
        if (has_mask || use_na) {
          d_rough = mix(d.remap0.x, d.remap0.y, d_rough);
        }
        const float mw = saturatef(mask_blend * d.height_params.w);
        metal_out = mix(metal_out, d_metal, mw);
        rough_out = mix(rough_out, d_rough, mw);
        base_out *= mix(1.0f, d_ao, mw);
      }

      if ((d.affects_flags & CCL_DECAL_AFFECT_NORMAL) != 0u) {
        const bool use_proc = (d.flags0 & CCL_DECAL_FLAG0_PROC_NORMAL) != 0 &&
                              d.proj_params1.y > 1e-4f;
        const bool proc_add = (d.proc_blend_mode != 0);
        const bool unpack_rgb = (d.flags0 & CCL_DECAL_FLAG0_UNPACK_NORMAL) != 0;
        const bool invert_y = (d.flags0 & CCL_DECAL_FLAG0_INVERT_NORMAL_Y) != 0;
        bool has_bn = false;
        float3 n_ts = make_float3(0.0f, 0.0f, 1.0f);
        float3 n_x = n_ts, n_y = n_ts, n_z = n_ts;

        if ((d.tex_flags & CCL_DECAL_TEX_NORMAL) != 0u && (!use_proc || proc_add)) {
          has_bn = true;
          if (is_tri) {
            n_x = decal_svm_unpack_normal(
                decal_svm_sample(kg, sd, d, 2, uv_x), unpack_rgb, invert_y);
            n_y = decal_svm_unpack_normal(
                decal_svm_sample(kg, sd, d, 2, uv_y), unpack_rgb, invert_y);
            n_z = decal_svm_unpack_normal(
                decal_svm_sample(kg, sd, d, 2, uv_z), unpack_rgb, invert_y);
          }
          else {
            n_ts = decal_svm_unpack_normal(
                decal_svm_sample(kg, sd, d, 2, uv_main), unpack_rgb, invert_y);
          }
        }
        if ((d.flags0 & CCL_DECAL_FLAG0_HEIGHT_BUMP) != 0 && d.proj_params1.w > 1e-4f) {
          const bool b_rep = (d.bump_blend_mode != 0) || !has_bn;
          if (is_tri) {
            const float3 bx = decal_svm_height_bump(kg, sd, d, uv_x);
            const float3 by = decal_svm_height_bump(kg, sd, d, uv_y);
            const float3 bz = decal_svm_height_bump(kg, sd, d, uv_z);
            n_x = b_rep ? bx : decal_svm_blend_rnm(n_x, bx);
            n_y = b_rep ? by : decal_svm_blend_rnm(n_y, by);
            n_z = b_rep ? bz : decal_svm_blend_rnm(n_z, bz);
          }
          else {
            const float3 bt = decal_svm_height_bump(kg, sd, d, uv_main);
            n_ts = b_rep ? bt : decal_svm_blend_rnm(n_ts, bt);
          }
          has_bn = true;
        }
        if (use_proc) {
          const bool pa = proc_add && has_bn;
          if (is_tri) {
            const float3 px = decal_svm_proc_normal(kg, sd, d, uv_x);
            const float3 py = decal_svm_proc_normal(kg, sd, d, uv_y);
            const float3 pz = decal_svm_proc_normal(kg, sd, d, uv_z);
            n_x = pa ? decal_svm_blend_rnm(n_x, px) : px;
            n_y = pa ? decal_svm_blend_rnm(n_y, py) : py;
            n_z = pa ? decal_svm_blend_rnm(n_z, pz) : pz;
          }
          else {
            const float3 pt = decal_svm_proc_normal(kg, sd, d, uv_main);
            n_ts = pa ? decal_svm_blend_rnm(n_ts, pt) : pt;
          }
          has_bn = true;
        }
        if (has_bn) {
          const float n_alpha = (d.normal_blend_src != 0) ? mask_blend : base_da;
          const float n_str = max(d.color_params.w, 0.0f);
          const float nw = n_alpha * n_str;
          const float n_blend = saturatef(nw);
          const float n_xy_scale = max(n_str, 1.0f);
          const bool n_add = (d.flags0 & CCL_DECAL_FLAG0_NORMAL_ADDITIVE) != 0;
          if (is_tri) {
            const float3 s = make_float3(
                tri_n.x < 0.0f ? -1.0f : 1.0f, tri_n.y < 0.0f ? -1.0f : 1.0f, tri_n.z < 0.0f ? -1.0f : 1.0f);
            if (n_add) {
              const float3 vp = make_float3(0.0f, n_x.y, n_x.x) * tri_w.x +
                                make_float3(n_y.x, 0.0f, n_y.y) * tri_w.y +
                                make_float3(n_z.x, n_z.y, 0.0f) * tri_w.z;
              const float3 vp_ws = is_tri_ws ? vp : (d_right * vp.x + d_up * vp.y + d_back * vp.z);
              norm_out = decal_svm_safe_normalize(norm_out + vp_ws * nw);
            }
            else {
              const float3 nx_s = decal_svm_safe_normalize(
                  make_float3(n_x.x * n_xy_scale, n_x.y * n_xy_scale, n_x.z));
              const float3 ny_s = decal_svm_safe_normalize(
                  make_float3(n_y.x * n_xy_scale, n_y.y * n_xy_scale, n_y.z));
              const float3 nz_s = decal_svm_safe_normalize(
                  make_float3(n_z.x * n_xy_scale, n_z.y * n_xy_scale, n_z.z));
              const float3 n_sp = decal_svm_safe_normalize(
                  make_float3(nx_s.z * s.x, nx_s.y, nx_s.x) * tri_w.x +
                  make_float3(ny_s.x, ny_s.z * s.y, ny_s.y) * tri_w.y +
                  make_float3(nz_s.x, nz_s.y, nz_s.z * s.z) * tri_w.z);
              const float3 nw_vec = is_tri_ws ? n_sp :
                                                decal_svm_safe_normalize(
                                                    d_right * n_sp.x + d_up * n_sp.y + d_back * n_sp.z);
              norm_out = decal_svm_safe_normalize(mix(norm_out, nw_vec, n_blend));
            }
          }
          else {
            const float3 ta = is_wrap ? wrap_t : d_right;
            const float3 ba = is_wrap ? wrap_b : d_up;
            const float3 na = is_wrap ? wrap_n : d_back;
            if (n_add) {
              norm_out = decal_svm_safe_normalize(norm_out + (ta * n_ts.x + ba * n_ts.y) * nw);
            }
            else {
              const float3 ns = decal_svm_safe_normalize(
                  make_float3(n_ts.x * n_xy_scale, n_ts.y * n_xy_scale, n_ts.z));
              const float3 nw_vec = decal_svm_safe_normalize(ta * ns.x + ba * ns.y + na * ns.z);
              norm_out = decal_svm_safe_normalize(mix(norm_out, nw_vec, n_blend));
            }
          }
        }
      }

      if ((d.affects_flags & CCL_DECAL_AFFECT_EMISSION) != 0u) {
        float3 emi = make_float3(d.emission_color);
        if ((d.tex_flags & CCL_DECAL_TEX_EMISSIVE) != 0u) {
          emi *= is_tri ? (make_float3(decal_svm_sample(kg, sd, d, 5, uv_x)) * tri_w.x +
                           make_float3(decal_svm_sample(kg, sd, d, 5, uv_y)) * tri_w.y +
                           make_float3(decal_svm_sample(kg, sd, d, 5, uv_z)) * tri_w.z) :
                          make_float3(decal_svm_sample(kg, sd, d, 5, uv_main));
        }
        const float3 next_e = emi_col_out * emi_str_out + emi * (d.pbr_scalar.w * base_da);
        const float max_c = max(max(next_e.x, next_e.y), next_e.z);
        if (max_c > 1e-5f) {
          emi_col_out = next_e / max_c;
          emi_str_out = max_c;
        }
      }
    }
  }

  if (stack_valid(node.base_color_out)) {
    stack_store_float3(stack, node.base_color_out, base_out);
  }
  if (stack_valid(node.metallic_out)) {
    stack_store_float(stack, node.metallic_out, metal_out);
  }
  if (stack_valid(node.roughness_out)) {
    stack_store_float(stack, node.roughness_out, rough_out);
  }
  if (stack_valid(node.alpha_out)) {
    stack_store_float(stack, node.alpha_out, alpha_out);
  }
  if (stack_valid(node.normal_out)) {
    stack_store_float3(stack, node.normal_out, norm_out);
  }
  if (stack_valid(node.emission_color_out)) {
    stack_store_float3(stack, node.emission_color_out, emi_col_out);
  }
  if (stack_valid(node.emission_strength_out)) {
    stack_store_float(stack, node.emission_strength_out, emi_str_out);
  }
}

CCL_NAMESPACE_END
