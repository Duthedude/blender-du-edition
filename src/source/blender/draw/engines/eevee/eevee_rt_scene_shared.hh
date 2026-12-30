/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Shared host/shader structures for the EEVEE Hardware Ray Tracing scene manager.
 */

#pragma once

#include "GPU_shader_shared_utils.hh"

#ifndef GPU_SHADER
namespace blender::eevee {
#endif

#define RT_INSTANCE_MASK_ALL 0xFFu
#define RT_INSTANCE_MASK_SHADOW_CASTER (1u << 0)
#define RT_INSTANCE_MASK_AO (1u << 1)
#define RT_INSTANCE_MASK_REFLECTION (1u << 2)
#define RT_INSTANCE_MASK_GI (1u << 3)

struct [[host_shared]] RTGlobalSettingsData {
  /* x: ray_bias, y: max_ray_distance, z: gi_clamp_value, w: ambient_probe_dimmer */
  float4 params0;
  /* x: instance_count, y: tri_count, z: mat_count, w: flags (bit0: cull_backfaces, bit1: hw_supported) */
  int4 counts_flags;
};

/* Indexed directly via rayQueryGetIntersectionInstanceId(rq, true). */
struct [[host_shared]] RTInstanceData {
  float4x4 object_to_world;
  float4x4 normal_to_world;
  /* x: tri_offset, y: tri_count, z: mat_offset, w: mat_count (0 = invalid/fallback) */
  uint4 offsets;
  /* Fallback color and roughness if mesh has no cached triangle table. */
  float4 fallback_albedo_roughness;
  float4 fallback_emission_metallic;
  /* x: decal_layer_mask, y: decal_collection_bits, z: flags (bit 0: receive_decals), w: unused */
  uint4 decal_meta;
};

/* Compact bindless-ready Decal Projector entry for all EEVEE HW RT passes. */
struct [[host_shared]] RTDecalData {
  float4x4 world_to_decal;
  float4x4 normal_to_world;
  /* xyz: size, w: opacity */
  float4 size_opacity;
  /* xy: uv_scale, zw: uv_bias */
  float4 uv_scale_bias;
  /* x: cos_start_angle, y: cos_end_angle, z: edge_fade, w: alpha_clip_threshold */
  float4 fade_clip;
  /* rgb: base_color, a: base_color.a */
  float4 base_color;
  /* x: alpha_multiply, y: alpha_sharpness, z: color_blend_factor, w: color_alpha */
  float4 alpha_color_params;
  /* x: wrap_strength, y: wrap_depth, z: tri_tiling.x, w: tri_tiling.y */
  float4 proj_params;
  /* x: roughness, y: metallic, z: mask_alpha, w: normal_alpha */
  float4 pbr_params;
  /* xy: roughness_remap, zw: metallic_remap */
  float4 remap_params;
  /* rgb: emission_color * emission_strength, a: albedo_gamma */
  float4 emission_color;
  /* x: base_tex, y: alpha_tex, z: normal_tex, w: mask_tex (-1 = none) */
  int4 tex_ids0;
  /* x: emissive_tex (-1 = none), y: custom_alpha_channel, z: color_blend_mode, w: flags0 */
  int4 tex_ids1;
  /* x: affects_flags, y: tex_flags, z: object_layer_mask, w: collection_bit */
  uint4 mask_flags;
  /* x: use_layer_mask, y: linking_mode (0=include, 1=exclude), z: next_cutout (-1 end), w: normal_blend_src */
  int4 filter_links;
  /* Slot 0 only: x: total_decals, y: cutout_head (-1 = none); z: albedo_saturation (floatBitsToInt), w: pad */
  int4 counts_head;
};

/* Compact per-triangle data for hit-point normal/UV/tangent interpolation (48 bytes). */
struct [[host_shared]] RTTriangleData {
  /* Octahedral local-space normals of v0, v1, v2 packed as 2x snorm16 in xyz; w = mat_slot. */
  uint4 packed_normals_mat;
  /* xyz: flat geometric normal in local space; w: packed half2 UV of v2 (via floatBitsToUint). */
  float4 geom_normal_uv2;
  /* x: packed half2 UV of v0, y: packed half2 UV of v1, z: packed oct tangent, w: tangent_sign. */
  uint4 packed_uv01_tangent;
};

/* Physical material parameters + Vulkan 1.2 bindless texture slots (224 bytes). */
struct [[host_shared]] RTMaterialData {
  /* rgb: base_color (linear factor/tint), a: perceptual_roughness */
  float4 albedo_roughness;
  /* rgb: emission (linear physical radiance), a: metallic */
  float4 emission_metallic;
  /* x: base_color_tex_id, y: roughness_tex_id, z: metallic_tex_id, w: emission_tex_id (-1 = none) */
  int4 tex_ids;
  /* xy: base/default uv_scale, zw: base/default uv_offset */
  float4 uv_transform;
  /* xy: normal uv_scale, zw: normal uv_offset */
  float4 uv_transform_nrm;
  /* xy: alpha uv_scale, zw: alpha uv_offset */
  float4 uv_transform_alpha;
  /* x: normal_tex_id (-1 = none), y: normal_strength,
   * z: packed channel/invert flags (bits 0..1: rough_ch, bit 2: rough_inv, bits 3..4: met_ch,
   *    bit 5: normal_is_dx),
   * w: packed base/normal/alpha mapping types (bits 0..1: base, 2..3: nrm, 4..5: alpha;
   *    0 = POINT, 1 = TEXTURE_INV, 2 = VECTOR) */
  float4 normal_params;
  /* x: alpha_tex_id (-1 = none), y: alpha_cutoff (default 0.5),
   * z: alpha_const (when alpha_tex_id < 0) or alpha_scale (when alpha_tex_id >= 0, default 1.0),
   * w: packed alpha flags (bits 0..1: alpha_ch, bit 2: alpha_inv, bit 3: disable_decals,
   *    bit 4: opaque_shadow when MA_BL_TRANSPARENT_SHADOW is off,
   *    bit 5: binary_cutoff for explicit Math Greater/Less Than clip, bit 6: refractive) */
  float4 alpha_params;
  /* x: base cos(rz), y: base sin(rz), z: nrm cos(rz), w: nrm sin(rz) */
  float4 uv_rot_base_nrm;
  /* x: alpha cos(rz), y: alpha sin(rz),
   * z: emission_strength_tex_id (-1 = none),
   * w: emission_strength_flags (bits 0..1: ch, bit 2: invert, bit 3: rgb_luma) */
  float4 uv_rot_alpha;
  /* x: packed flags (bit0: triplanar, bit1: obj_space, bits2..3: proj, bit4: anti_tile,
   *                  bit5: rnm_normal, bit6: dx_normal),
   * y: blend exponent, z: tiling.z, w: offset.z */
  float4 triplanar_params0;
  /* xyz: rotation radians (X, Y, Z planes), w: anti_tile_scale */
  float4 triplanar_params1;
  /* x: anti_tile_jitter, y: height_contrast, z: height_mul, w: height_tex_id (-1 = none) */
  float4 triplanar_params2;
  /* x: base color op range ((off<<8)|cnt), y: rough op range, z: metal op range,
   * w: extra flags (bit0: baked packed normal/rough/metal in normal_params.x,
   *                 bit1: baked raw UV (bypass uv_transform)) */
  uint4 color_ops;
};

#define RT_MAT_FLAG_BAKED_PACKED_NRM_RM (1u << 0)
#define RT_MAT_FLAG_BAKED_USE_RAW_UV (1u << 1)

#define RT_COLOR_OP_MIX 1
#define RT_COLOR_OP_HSV 2
#define RT_COLOR_OP_BRIGHT_CONTRAST 3
#define RT_COLOR_OP_GAMMA 4
#define RT_COLOR_OP_INVERT 5
#define RT_COLOR_OP_MAP_RANGE 6
#define RT_COLOR_OP_CLAMP 7
#define RT_COLOR_OP_MATH 8
#define RT_COLOR_OP_COLOR_RAMP 9

/* Compact post-sample node-graph color/math op for Triplanar & hybrid RT shading (48 bytes). */
struct [[host_shared]] RTMatColorOp {
  /* x: op_type, y: mode/blend_type, z: flags (bit0: clamp_res, bit1: swap_ab, bit2: tex_b),
   * w: aux_tex_id (-1 = none) */
  int4 header;
  float4 p0;
  float4 p1;
};

#define RT_MAX_EMISSIVE_TRIS 32768
#define RT_EMISSIVE_FLAG_SINGLE_SIDED (1u << 0)

/* World-space emissive triangle entry for CDF importance sampling in RTDI (80 bytes). */
struct [[host_shared]] RTEmissiveTriData {
  /* xyz: world-space v0, w: tri_area */
  float4 v0_area;
  /* xyz: world-space edge1 (v1 - v0), w: cdf_upper (normalized 0..1) */
  float4 e1_cdf;
  /* xyz: world-space edge2 (v2 - v0), w: selection probability P(tri) = power / total_power */
  float4 e2_weight;
  /* xyz: linear emission radiance (RGB * Strength), w: tex_id (float, -1 if untextured) */
  float4 emission_tex;
  /* x: packed half2 mapped uv0, y: packed half2 mapped uv1, z: packed half2 mapped uv2,
   * w: flags (bit 0: SINGLE_SIDED, bits 1..4: em_str_flags, bits 8..23: em_str_tex_id + 1 or 0) */
  uint4 uv_flags;
};

#ifndef GPU_SHADER
}  // namespace blender::eevee
#endif
