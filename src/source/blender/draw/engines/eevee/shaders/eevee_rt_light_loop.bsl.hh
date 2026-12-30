/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Shared unexposed linear physical hit-shading light loop for EEVEE Hardware RT (RTR & RTGI).
 * Supports Vulkan 1.2 Bindless material textures (Base Color, Roughness, Metallic, Emission,
 * Normal Map) with ray-cone mip LOD, evaluates all SUN + local lights with separate
 * diffuse/specular power factors, AREA closest-point horizon check, hard opaque shadow rays,
 * SphereProbe sky fallback on miss, and metallic diffuse bounce energy.
 */

#pragma once

#include "draw_view.bsl.hh"
#include "eevee_light_data.bsl.hh"
#include "eevee_light_lib.bsl.hh"
#include "eevee_lightprobe_sphere.bsl.hh"
#include "eevee_lightprobe_volume.bsl.hh"
#include "eevee_rt_scene_shared.hh"
#include "gpu_shader_math_vector_safe.bsl.hh"
#include "gpu_shader_utildefines.bsl.hh"

#ifndef GPU_EXT_BINDLESS
/* Stub for shader_tool.exe & non-Vulkan builds; overridden by VKDevice::extensions_define(). */
float4 du_bindless_sample(int idx, float2 uv, float lod)
{
  return float4(1.0f);
}
#endif

namespace eevee::rt_common {

struct RTSceneBuffers {
  [[storage(8, read)]] const RTInstanceData (&rt_instances)[];
  [[storage(9, read)]] const RTTriangleData (&rt_triangles)[];
  [[storage(10, read)]] const RTMaterialData (&rt_materials)[];
  [[storage(13, read)]] const RTDecalData (&rt_decals)[];
  [[storage(14, read)]] const RTMatColorOp (&rt_mat_ops)[];
};

struct RTEmissiveTriBuffer {
  [[storage(12, read)]] const RTEmissiveTriData (&rt_emissive_tris)[];
};

float2 rt_hash2_pcg(int2 px, int seed)
{
  uint x = uint(px.x) * 1664525u + uint(px.y) * 1013904223u + uint(seed) * 2246822519u;
  x ^= x >> 16u;
  x *= 0x7feb352du;
  x ^= x >> 15u;
  uint y = x * 0x846ca68bu + 0x9e3779b9u;
  y ^= y >> 16u;
  return float2(float(x & 0x00FFFFFFu), float(y & 0x00FFFFFFu)) * (1.0f / 16777216.0f);
}

int rt_pick_emissive_tri(const RTEmissiveTriBuffer &et_buf, int count, float u)
{
  int lo = 0;
  int hi = count - 1;
  for (int it = 0; it < 16 && lo < hi; it++) {
    int mid = (lo + hi) >> 1;
    if (et_buf.rt_emissive_tris[mid].e1_cdf.w < u) {
      lo = mid + 1;
    }
    else {
      hi = mid;
    }
  }
  return clamp(lo, 0, count - 1);
}

float rt_ggx_emissive_spec(
    float3 N, float3 V, float3 L, float rough, float tri_area, float cos_light, float dist)
{
  float omega_tri = clamp(tri_area * cos_light / max(dist * dist, 1e-4f), 1e-5f, 6.2831853f);
  float r_light = sqrt(clamp(omega_tri * (1.0f / 3.14159265f), 0.0f, 1.0f));
  float eff_rough = clamp(sqrt(rough * rough + r_light * r_light), 0.08f, 1.0f);
  float NdotL = max(dot(N, L), 0.0f);
  float NdotV = max(dot(N, V), 1e-4f);
  if (NdotL <= 0.0f) {
    return 0.0f;
  }
  float3 H = safe_normalize(V + L);
  float NdotH = max(dot(N, H), 0.0f);
  float a = max(eff_rough * eff_rough, 0.0064f);
  float a2 = a * a;
  float denom = NdotH * NdotH * (a2 - 1.0f) + 1.0f;
  float D = a2 / max(3.14159265f * denom * denom, 1e-6f);
  float k = (eff_rough + 1.0f);
  k = (k * k) * 0.125f;
  float G = (NdotV / (NdotV * (1.0f - k) + k)) * (NdotL / (NdotL * (1.0f - k) + k));
  float spec = ((D * G) / max(4.0f * NdotV * NdotL, 1e-4f)) * NdotL;
  float energy_cap = 2.0f / max(omega_tri, 0.04f);
  return min(spec, energy_cap);
}

float rt_decal_extract_channel(float4 c, int ch)
{
  if (ch == 1) {
    return c.g;
  }
  if (ch == 2) {
    return c.b;
  }
  if (ch == 3) {
    return c.a;
  }
  if (ch == 4) {
    return dot(c.rgb, float3(0.2126729f, 0.7151522f, 0.0721750f));
  }
  return c.r;
}

float rt_decal_soft_light_ch(float b, float s)
{
  if (s <= 0.5f) {
    return b - (1.0f - 2.0f * s) * b * (1.0f - b);
  }
  float d = (b <= 0.25f) ? (((16.0f * b - 12.0f) * b + 4.0f) * b) : sqrt(max(b, 0.0f));
  return b + (2.0f * s - 1.0f) * (d - b);
}

float3 rt_decal_blend_color(float3 base_rgb, float3 decal_rgb, int mode, float strength)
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
    res = float3(rt_decal_soft_light_ch(clamp(base_rgb.x, 0.0f, 1.0f), clamp(decal_rgb.x, 0.0f, 1.0f)),
                 rt_decal_soft_light_ch(clamp(base_rgb.y, 0.0f, 1.0f), clamp(decal_rgb.y, 0.0f, 1.0f)),
                 rt_decal_soft_light_ch(clamp(base_rgb.z, 0.0f, 1.0f), clamp(decal_rgb.z, 0.0f, 1.0f)));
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
    /* Color Burn */
    res = float3(
        (decal_rgb.x <= 1e-4f) ? 0.0f : max(1.0f - (1.0f - base_rgb.x) / decal_rgb.x, 0.0f),
        (decal_rgb.y <= 1e-4f) ? 0.0f : max(1.0f - (1.0f - base_rgb.y) / decal_rgb.y, 0.0f),
        (decal_rgb.z <= 1e-4f) ? 0.0f : max(1.0f - (1.0f - base_rgb.z) / decal_rgb.z, 0.0f));
  }
  else if (mode == 8) {
    /* Color Dodge */
    res = float3(
        (decal_rgb.x >= 0.9999f) ? 1.0f : min(base_rgb.x / max(1.0f - decal_rgb.x, 1e-4f), 1.0f),
        (decal_rgb.y >= 0.9999f) ? 1.0f : min(base_rgb.y / max(1.0f - decal_rgb.y, 1e-4f), 1.0f),
        (decal_rgb.z >= 0.9999f) ? 1.0f : min(base_rgb.z / max(1.0f - decal_rgb.z, 1e-4f), 1.0f));
  }
  else if (mode == 9) {
    res = abs(base_rgb - decal_rgb);
  }
  else if (mode == 10) {
    res = max(base_rgb - decal_rgb, float3(0.0f));
  }
  return mix(decal_rgb, res, strength);
}

bool rt_decal_project_uv_fade(const RTDecalData &d,
                              uint obj_layer_mask,
                              uint obj_coll_bits,
                              float3 P,
                              float3 geom_n,
                              float2 &r_uv,
                              float &r_fade)
{
  if (d.filter_links.x != 0 && (obj_layer_mask & d.mask_flags.z) == 0u) {
    return false;
  }
  if (d.mask_flags.w != 0u) {
    const bool in_coll = (obj_coll_bits & d.mask_flags.w) != 0u;
    if ((d.filter_links.y == 0 && !in_coll) || (d.filter_links.y == 1 && in_coll)) {
      return false;
    }
  }
  const float3 p_local = (d.world_to_decal * float4(P, 1.0f)).xyz;
  const float3 sz = max(d.size_opacity.xyz, float3(1e-4f));
  const float3 pos_ds = p_local / sz + 0.5f;
  if (pos_ds.x < 0.0f || pos_ds.x > 1.0f || pos_ds.y < 0.0f || pos_ds.y > 1.0f ||
      pos_ds.z < 0.0f || pos_ds.z > 1.0f)
  {
    return false;
  }
  const float3 d_back = safe_normalize(d.normal_to_world[2].xyz);
  const int flags0 = d.tex_ids1.w;
  const bool is_tri = (flags0 & (1 << 1)) != 0;
  float2 decal_uv_ds = pos_ds.xy;
  if (!is_tri && (flags0 & (1 << 0)) != 0) {
    const float3 d_right = safe_normalize(d.normal_to_world[0].xyz);
    const float3 d_up = safe_normalize(d.normal_to_world[1].xyz);
    const float depth_01 = 0.5f - p_local.z / sz.z;
    const float d_meters = (depth_01 - d.proj_params.y) * sz.z;
    const float2 n_xy = float2(dot(geom_n, d_right), dot(geom_n, d_up));
    const float slope_align = dot(p_local.xy, n_xy);
    const float front_w = (d_meters >= 0.0f) ?
                              1.0f :
                              clamp(-slope_align / max(0.05f * min(sz.x, sz.y), 1e-4f), 0.0f, 1.0f);
    const float2 wrap_off = n_xy * ((d_meters * front_w * d.proj_params.x) /
                                    (1.0f + max(dot(geom_n, d_back), 0.0f)));
    decal_uv_ds = (p_local.xy + wrap_off) / sz.xy + 0.5f;
  }

  if (!is_tri && (decal_uv_ds.x <= 0.0f || decal_uv_ds.x >= 1.0f || decal_uv_ds.y <= 0.0f ||
                  decal_uv_ds.y >= 1.0f))
  {
    return false;
  }

  float fade = d.size_opacity.w;
  const float edge_fade = d.fade_clip.z;
  if (edge_fade > 1e-4f) {
    float3 dist = float3(min(decal_uv_ds.x, 1.0f - decal_uv_ds.x),
                         min(decal_uv_ds.y, 1.0f - decal_uv_ds.y),
                         min(pos_ds.z, 1.0f - pos_ds.z));
    if (is_tri) {
      dist.xy = min(pos_ds.xy, 1.0f - pos_ds.xy);
    }
    const float fd = max(edge_fade * 0.5f, 1e-4f);
    const float3 ef = smoothstep(
        float3(0.0f), float3(1.0f), clamp(dist / fd, float3(0.0f), float3(1.0f)));
    fade *= (ef.x * ef.y * ef.z);
  }
  if ((flags0 & (1 << 15)) != 0) {
    const float cos_theta = dot(geom_n, d_back);
    const float cos_start = d.fade_clip.x;
    const float cos_end = d.fade_clip.y;
    fade *= (cos_start <= cos_end + 1e-5f) ? ((cos_theta >= cos_end) ? 1.0f : 0.0f) :
                                             smoothstep(cos_end, cos_start, cos_theta);
  }
  if (fade <= 1e-4f) {
    return false;
  }

  const float2 uv_scale = d.uv_scale_bias.xy;
  const float2 uv_bias = d.uv_scale_bias.zw;
  float2 uv = decal_uv_ds * uv_scale + uv_bias;
  if (is_tri) {
    float2 tri_tiling = d.proj_params.zw;
    if (tri_tiling.x == 0.0f && tri_tiling.y == 0.0f) {
      tri_tiling = float2(1.0f);
    }
    const bool is_ws = (flags0 & (1 << 2)) != 0;
    const float3 tri_co = is_ws ? P : pos_ds;
    const float3 n_loc = float3(dot(geom_n, safe_normalize(d.normal_to_world[0].xyz)),
                                dot(geom_n, safe_normalize(d.normal_to_world[1].xyz)),
                                dot(geom_n, d_back));
    const float3 an = abs(is_ws ? geom_n : n_loc);
    if (an.x >= an.y && an.x >= an.z) {
      uv = (tri_co.zy * uv_scale) * tri_tiling + uv_bias;
    }
    else if (an.y >= an.z) {
      uv = (tri_co.xz * uv_scale) * tri_tiling + uv_bias;
    }
    else {
      uv = (tri_co.xy * uv_scale) * tri_tiling + uv_bias;
    }
  }
  r_uv = uv;
  r_fade = fade;
  return true;
}

bool rt_decal_overlap_bit(const RTInstanceData &inst, int slot)
{
  if (slot >= 63) {
    return true;
  }
  return (slot < 31) ? ((inst.decal_meta.z & (1u << uint(slot + 1))) != 0u) :
                       ((inst.decal_meta.w & (1u << uint(slot - 31))) != 0u);
}

bool rt_decal_cutout_should_discard(const RTSceneBuffers &bufs,
                                    const RTInstanceData &inst,
                                    float3 P,
                                    float3 geom_n)
{
  int slot = bufs.rt_decals[0].counts_head.y;
  if (slot < 0) {
    return false;
  }
  for (int iter = 0; iter < 128 && slot >= 0 && slot < 128; iter++) {
    const RTDecalData d = bufs.rt_decals[slot];
    const int next_slot = d.filter_links.z;
    if (!rt_decal_overlap_bit(inst, slot)) {
      slot = next_slot;
      continue;
    }
    float2 uv;
    float fade;
    if (rt_decal_project_uv_fade(
            d, inst.decal_meta.x, inst.decal_meta.y, P, geom_n, uv, fade))
    {
      const int flags0 = d.tex_ids1.w;
      const bool use_custom = (flags0 & (1 << 3)) != 0 && (d.mask_flags.y & (1u << 1u)) != 0u &&
                              d.tex_ids0.y >= 0;
      const bool is_tri = (flags0 & (1 << 1)) != 0;
      /* Textureless cutout projector punches a solid box hole (opacity * alpha >= threshold). */
      float raw_a = 1.0f;
      if (use_custom || d.tex_ids0.x >= 0) {
        const int tex_id = use_custom ? d.tex_ids0.y : d.tex_ids0.x;
        if (is_tri) {
          const float3 p_local = (d.world_to_decal * float4(P, 1.0f)).xyz;
          const float3 sz = max(d.size_opacity.xyz, float3(1e-4f));
          const float3 pos_ds = p_local / sz + 0.5f;
          const float2 uv_scale = d.uv_scale_bias.xy;
          const float2 uv_bias = d.uv_scale_bias.zw;
          float2 tri_tiling = d.proj_params.zw;
          if (tri_tiling.x == 0.0f && tri_tiling.y == 0.0f) {
            tri_tiling = float2(1.0f);
          }
          const bool is_ws = (flags0 & (1 << 2)) != 0;
          const float3 tri_co = is_ws ? P : pos_ds;
          const float3 d_back = safe_normalize(d.normal_to_world[2].xyz);
          const float3 n_loc = float3(dot(geom_n, safe_normalize(d.normal_to_world[0].xyz)),
                                      dot(geom_n, safe_normalize(d.normal_to_world[1].xyz)),
                                      dot(geom_n, d_back));
          const float3 tri_norm = is_ws ? geom_n : n_loc;
          const float tri_sharp = max(intBitsToFloat(d.counts_head.w), 0.1f);
          float3 tri_w = pow(max(abs(tri_norm), float3(1e-4f)), float3(tri_sharp));
          tri_w /= (tri_w.x + tri_w.y + tri_w.z + 1e-5f);
          const float2 uv_x = (tri_co.zy * uv_scale) * tri_tiling + uv_bias;
          const float2 uv_y = (tri_co.xz * uv_scale) * tri_tiling + uv_bias;
          const float2 uv_z = (tri_co.xy * uv_scale) * tri_tiling + uv_bias;
          const float4 sx = du_bindless_sample(tex_id, uv_x, 0.0f);
          const float4 sy = du_bindless_sample(tex_id, uv_y, 0.0f);
          const float4 sz_s = du_bindless_sample(tex_id, uv_z, 0.0f);
          const float ax = use_custom ? rt_decal_extract_channel(sx, d.tex_ids1.y) : sx.a;
          const float ay = use_custom ? rt_decal_extract_channel(sy, d.tex_ids1.y) : sy.a;
          const float az = use_custom ? rt_decal_extract_channel(sz_s, d.tex_ids1.y) : sz_s.a;
          raw_a = ax * tri_w.x + ay * tri_w.y + az * tri_w.z;
        }
        else if (use_custom) {
          raw_a = rt_decal_extract_channel(du_bindless_sample(tex_id, uv, 0.0f), d.tex_ids1.y);
        }
        else {
          raw_a = du_bindless_sample(tex_id, uv, 0.0f).a;
        }
      }
      float active_a = clamp(raw_a * d.base_color.a * d.alpha_color_params.x, 0.0f, 1.0f);
      const float sharpness = d.alpha_color_params.y;
      if (sharpness > 1.0f) {
        const float hw = 0.5f / sharpness;
        active_a = smoothstep(clamp(0.5f - hw, 0.0f, 1.0f), clamp(0.5f + hw, 0.0f, 1.0f), active_a);
      }
      const float base_da = clamp(active_a * fade, 0.0f, 1.0f);
      if (base_da > 1e-4f && base_da >= d.fade_clip.w) {
        return true;
      }
    }
    slot = next_slot;
  }
  return false;
}

struct RTHitSurface {
  float3 P;
  float3 N_shade;
  float3 N_geom;
  float3 albedo;
  float roughness;
  float metallic;
  float3 emission;
};

/* 2-ALU linear view-space depth matching -view.point_screen_to_view(float3(uv, d_std)).z in
 * perspective, and strictly positive distance from the near plane in orthographic projection
 * (valid across the entire 3D viewport ortho frustum where near = -clip_end < 0). */
float fast_linear_z(const ViewMatrices &view, float d_std)
{
  if (view.is_perspective()) {
    float ndc_z = d_std * 2.0f - 1.0f;
    float lin_z = view.winmat[3][2] / min(ndc_z + view.winmat[2][2], -1e-6f);
    return max(lin_z, 1e-3f);
  }
  float lin_z = d_std * (2.0f / max(abs(view.winmat[2][2]), 1e-6f));
  return max(lin_z, 1e-3f);
}

/* Expected previous-camera linear depth of a world point projected by history_persmat,
 * matching fast_linear_z() in both perspective and orthographic projections. */
float expected_prev_linear_z(float4x4 history_persmat, float4 prev_clip)
{
  float3 row3_xyz = float3(history_persmat[0][3], history_persmat[1][3], history_persmat[2][3]);
  if (dot(row3_xyz, row3_xyz) > 1e-6f) {
    /* Perspective: row 3 of (prev_winmat * prev_viewmat) is -prev_viewmat_row2,
     * so prev_clip.w == -prev_vP.z exactly. */
    return (prev_clip.w > 1e-5f) ? max(prev_clip.w, 1e-3f) : -1.0f;
  }
  /* Orthographic: prev_d_std in [0..1] and |prev_winmat[2][2]| == length(row2_xyz). */
  if (abs(prev_clip.w) <= 1e-5f) {
    return -1.0f;
  }
  float prev_d_std = (prev_clip.z / prev_clip.w) * 0.5f + 0.5f;
  if (prev_d_std < -1e-4f || prev_d_std > 1.0001f) {
    return -1.0f;
  }
  float3 row2_xyz = float3(history_persmat[0][2], history_persmat[1][2], history_persmat[2][2]);
  float prev_abs_w22 = max(length(row2_xyz), 1e-6f);
  return max(clamp(prev_d_std, 0.0f, 1.0f) * (2.0f / prev_abs_w22), 1e-3f);
}

float2 oct_encode_f2(float3 n_in)
{
  float3 n = safe_normalize(n_in);
  float l1 = abs(n.x) + abs(n.y) + abs(n.z);
  float2 e = n.xy / max(l1, 1e-6f);
  if (n.z < 0.0f) {
    e = float2((1.0f - abs(e.y)) * (e.x >= 0.0f ? 1.0f : -1.0f),
               (1.0f - abs(e.x)) * (e.y >= 0.0f ? 1.0f : -1.0f));
  }
  return clamp(e, float2(-1.0f), float2(1.0f));
}

uint pack_oct_snorm16_gpu(float3 n_in)
{
  float2 e = oct_encode_f2(n_in);
  int ix = clamp(int(round(e.x * 32767.0f)), -32767, 32767);
  int iy = clamp(int(round(e.y * 32767.0f)), -32767, 32767);
  return (uint(ix) & 0xFFFFu) | ((uint(iy) & 0xFFFFu) << 16u);
}

float2 unpack_oct_snorm16(uint packed_val)
{
  int ix = int(packed_val & 0xFFFFu);
  if (ix >= 32768) {
    ix -= 65536;
  }
  int iy = int((packed_val >> 16u) & 0xFFFFu);
  if (iy >= 32768) {
    iy -= 65536;
  }
  return clamp(float2(float(ix), float(iy)) / 32767.0f, float2(-1.0f), float2(1.0f));
}

float3 oct_to_dir(float2 e)
{
  float3 n = float3(e.x, e.y, 1.0f - abs(e.x) - abs(e.y));
  if (n.z < 0.0f) {
    float tx = (1.0f - abs(n.y)) * (n.x >= 0.0f ? 1.0f : -1.0f);
    float ty = (1.0f - abs(n.x)) * (n.y >= 0.0f ? 1.0f : -1.0f);
    n.x = tx;
    n.y = ty;
  }
  return safe_normalize(n);
}

float sample_channel(float4 c, int ch)
{
  if (ch == 1) {
    return c.g;
  }
  if (ch == 2) {
    return c.b;
  }
  if (ch == 3) {
    return c.a;
  }
  return c.r;
}

float2 rt_apply_uv_mapping(float2 uv, float4 xform, float2 rot_cs, int map_type)
{
  if (map_type == 1) {
    /* NODE_MAPPING_TYPE_TEXTURE: inverse transform (translate -> rotate^-1 -> scale^-1). */
    float2 d = uv - xform.zw;
    float2 r = float2(d.x * rot_cs.x + d.y * rot_cs.y, -d.x * rot_cs.y + d.y * rot_cs.x);
    float2 s_abs = max(abs(xform.xy), float2(1e-4f));
    float2 s_sgn = float2(xform.x >= 0.0f ? 1.0f : -1.0f, xform.y >= 0.0f ? 1.0f : -1.0f);
    return (r / s_abs) * s_sgn;
  }
  float2 s = uv * xform.xy;
  float2 r = float2(s.x * rot_cs.x - s.y * rot_cs.y, s.x * rot_cs.y + s.y * rot_cs.x);
  return (map_type == 2) ? r : (r + xform.zw);
}

/* -------------------------------------------------------------------- */
/* Hardware RT Triplanar / Planar Bindless Sampling                     */
/* -------------------------------------------------------------------- */

float2 rt_tri_rot2d(float2 v, float angle)
{
  if (abs(angle) < 1e-6f) {
    return v;
  }
  float c = cos(angle);
  float s = sin(angle);
  return float2(c * v.x - s * v.y, s * v.x + c * v.y);
}

float2 rt_tri_unrot2d(float2 v, float angle)
{
  if (abs(angle) < 1e-6f) {
    return v;
  }
  float c = cos(angle);
  float s = sin(angle);
  return float2(c * v.x + s * v.y, -s * v.x + c * v.y);
}

float3 rt_tri_hash32(float2 p)
{
  float3 p3 = fract(float3(p.x, p.y, p.x) * float3(0.1031f, 0.1030f, 0.0973f));
  p3 += dot(p3, p3.yxz + 33.33f);
  return fract((p3.xxy + p3.yzz) * p3.zyx);
}

float3 rt_tri_decode_normal(float4 c, bool is_dx, bool is_packed_xy)
{
  float3 tn;
  if (is_packed_xy) {
    float2 nxy = c.xy * 2.0f - 1.0f;
    float nz = sqrt(max(1.0f - dot(nxy, nxy), 0.0f));
    tn = float3(nxy, nz);
  }
  else {
    tn = c.xyz * 2.0f - 1.0f;
  }
  if (is_dx) {
    tn.y = -tn.y;
  }
  return tn;
}

float4 rt_tri_sample_2d(int tex_id,
                        float2 uv,
                        float lod,
                        bool anti_tile,
                        float anti_scale,
                        float anti_jitter,
                        bool is_normal,
                        bool is_dx,
                        bool is_packed_xy)
{
  if (!anti_tile || anti_jitter <= 1e-5f) {
    float4 c = du_bindless_sample(tex_id, uv, lod);
    if (is_normal) {
      return float4(rt_tri_decode_normal(c, is_dx, is_packed_xy), c.a);
    }
    return c;
  }
  float freq = max(anti_scale, 0.01f);
  float2 p = uv * freq * 3.464101615f;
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
  bw = bw * bw * bw;
  bw /= max(bw.x + bw.y + bw.z, 1e-6f);
  float3 h1 = rt_tri_hash32(v1);
  float3 h2 = rt_tri_hash32(v2);
  float3 h3 = rt_tri_hash32(v3);
  float a1 = (h1.z * 2.0f - 1.0f) * 3.14159265f * anti_jitter;
  float a2 = (h2.z * 2.0f - 1.0f) * 3.14159265f * anti_jitter;
  float a3 = (h3.z * 2.0f - 1.0f) * 3.14159265f * anti_jitter;
  float4 s1 = du_bindless_sample(tex_id, rt_tri_rot2d(uv, a1) + h1.xy * anti_jitter, lod);
  float4 s2 = du_bindless_sample(tex_id, rt_tri_rot2d(uv, a2) + h2.xy * anti_jitter, lod);
  float4 s3 = du_bindless_sample(tex_id, rt_tri_rot2d(uv, a3) + h3.xy * anti_jitter, lod);
  if (is_normal) {
    float3 n1 = rt_tri_decode_normal(s1, is_dx, is_packed_xy);
    float3 n2 = rt_tri_decode_normal(s2, is_dx, is_packed_xy);
    float3 n3 = rt_tri_decode_normal(s3, is_dx, is_packed_xy);
    n1.xy = rt_tri_unrot2d(n1.xy, a1);
    n2.xy = rt_tri_unrot2d(n2.xy, a2);
    n3.xy = rt_tri_unrot2d(n3.xy, a3);
    return float4(n1 * bw.x + n2 * bw.y + n3 * bw.z, s1.a * bw.x + s2.a * bw.y + s3.a * bw.z);
  }
  return s1 * bw.x + s2 * bw.y + s3 * bw.z;
}

struct RTTriplanarSetup {
  float2 uv_x;
  float2 uv_y;
  float2 uv_z;
  float3 w;
  float3 s;
  float3 N_space;
  float3 rot;
  bool is_planar;
  int proj;
  bool obj_space;
  bool anti_tile;
  float anti_scale;
  float anti_jitter;
  bool rnm;
  bool is_dx;
};

RTTriplanarSetup rt_triplanar_setup(const RTMaterialData &md,
                                    const RTInstanceData &inst,
                                    float3 P_ws,
                                    float3 N_ws,
                                    float3 n_local,
                                    float lod)
{
  RTTriplanarSetup tp;
  const int tflags = int(md.triplanar_params0.x + 0.5f);
  tp.obj_space = (tflags & 2) != 0;
  tp.proj = (tflags >> 2) & 3;
  tp.is_planar = (tp.proj != 0);
  tp.anti_tile = (tflags & 16) != 0;
  tp.rnm = (tflags & 32) != 0;
  tp.is_dx = (tflags & 64) != 0;
  tp.rot = md.triplanar_params1.xyz;
  tp.anti_scale = md.triplanar_params1.w;
  tp.anti_jitter = md.triplanar_params2.x;

  float3 P = tp.obj_space ? (inverse(inst.object_to_world) * float4(P_ws, 1.0f)).xyz : P_ws;
  float3 N = tp.obj_space ? safe_normalize(n_local) : safe_normalize(N_ws);
  tp.N_space = N;

  float3 tiling = float3(md.uv_transform.xy, md.triplanar_params0.z);
  float3 offset = float3(md.uv_transform.zw, md.triplanar_params0.w);
  float3 P_s = P * tiling;
  tp.s = float3(N.x >= 0.0f ? 1.0f : -1.0f, N.y >= 0.0f ? 1.0f : -1.0f, N.z >= 0.0f ? 1.0f : -1.0f);

  float sx = tp.is_planar ? 1.0f : tp.s.x;
  float sy = tp.is_planar ? -1.0f : tp.s.y;
  float sz = tp.is_planar ? 1.0f : tp.s.z;

  tp.uv_x = rt_tri_rot2d(float2(sx * P_s.y, P_s.z) + offset.yz, tp.rot.x);
  tp.uv_y = rt_tri_rot2d(float2(-sy * P_s.x, P_s.z) + offset.xz, tp.rot.y);
  tp.uv_z = rt_tri_rot2d(float2(P_s.x, sz * P_s.y) + offset.xy, tp.rot.z);

  if (tp.proj == 1) {
    tp.w = float3(0.0f, 0.0f, 1.0f);
  }
  else if (tp.proj == 2) {
    tp.w = float3(1.0f, 0.0f, 0.0f);
  }
  else if (tp.proj == 3) {
    tp.w = float3(0.0f, 1.0f, 0.0f);
  }
  else {
    float exp_b = max(md.triplanar_params0.y, 0.01f);
    tp.w = pow(max(abs(N), float3(1e-5f)), float3(exp_b));
    tp.w /= max(tp.w.x + tp.w.y + tp.w.z, 1e-6f);

    float h_contrast = max(md.triplanar_params2.y, 0.0f);
    int h_tex_id = int(md.triplanar_params2.w);
    if (h_contrast > 1e-4f && h_tex_id >= 0) {
      float hx = (tp.w.x > 1e-4f) ?
                     rt_tri_sample_2d(
                         h_tex_id, tp.uv_x, lod, tp.anti_tile, tp.anti_scale, tp.anti_jitter, false, false, false)
                         .r :
                     0.0f;
      float hy = (tp.w.y > 1e-4f) ?
                     rt_tri_sample_2d(
                         h_tex_id, tp.uv_y, lod, tp.anti_tile, tp.anti_scale, tp.anti_jitter, false, false, false)
                         .r :
                     0.0f;
      float hz = (tp.w.z > 1e-4f) ?
                     rt_tri_sample_2d(
                         h_tex_id, tp.uv_z, lod, tp.anti_tile, tp.anti_scale, tp.anti_jitter, false, false, false)
                         .r :
                     0.0f;
      float3 h_val = float3(hx, hy, hz) * max(md.triplanar_params2.z, 0.0f);
      float3 h_w = tp.w * (1.0f + h_val * h_contrast);
      float max_h = max(h_w.x, max(h_w.y, h_w.z));
      float depth = max(1.0f / (1.0f + h_contrast * 6.0f), 0.02f);
      tp.w = max(h_w - float3(max_h - depth), float3(0.0f));
      tp.w /= max(tp.w.x + tp.w.y + tp.w.z, 1e-6f);
    }
  }
  return tp;
}

float4 rt_triplanar_sample_color(const RTTriplanarSetup &tp, int tex_id, float lod)
{
  float4 acc = float4(0.0f);
  if (tp.w.x > 1e-4f) {
    acc += tp.w.x * rt_tri_sample_2d(
                        tex_id, tp.uv_x, lod, tp.anti_tile, tp.anti_scale, tp.anti_jitter, false, false, false);
  }
  if (tp.w.y > 1e-4f) {
    acc += tp.w.y * rt_tri_sample_2d(
                        tex_id, tp.uv_y, lod, tp.anti_tile, tp.anti_scale, tp.anti_jitter, false, false, false);
  }
  if (tp.w.z > 1e-4f) {
    acc += tp.w.z * rt_tri_sample_2d(
                        tex_id, tp.uv_z, lod, tp.anti_tile, tp.anti_scale, tp.anti_jitter, false, false, false);
  }
  return acc;
}

float3 rt_triplanar_blend_plane_n(
    float3 tn, float plane_rot, float3 N, float3 T, float3 B, float3 plane_N, bool use_rnm)
{
  tn.xy = rt_tri_unrot2d(tn.xy, plane_rot);
  float3 n_local = float3(dot(N, T), dot(N, B), max(dot(N, plane_N), 0.0f));
  float3 blended;
  if (use_rnm) {
    float3 t = n_local + float3(0.0f, 0.0f, 1.0f);
    float3 u = float3(-tn.x, -tn.y, max(tn.z, 0.001f));
    blended = t * (dot(t, u) / max(t.z, 1e-4f)) - u;
  }
  else {
    blended = float3(tn.x + n_local.x, tn.y + n_local.y, tn.z * n_local.z);
  }
  return blended.x * T + blended.y * B + blended.z * plane_N;
}

float3 rt_triplanar_sample_normal(const RTTriplanarSetup &tp,
                                  int norm_tex_id,
                                  float lod,
                                  float strength,
                                  float3x3 nmat,
                                  float3 N_ws,
                                  bool is_packed_xy)
{
  float sx = tp.is_planar ? 1.0f : tp.s.x;
  float sy = tp.is_planar ? -1.0f : tp.s.y;
  float sz = tp.is_planar ? 1.0f : tp.s.z;
  float3 n_acc = float3(0.0f);
  if (tp.w.x > 1e-4f) {
    float3 tn = rt_tri_sample_2d(norm_tex_id,
                                 tp.uv_x,
                                 lod,
                                 tp.anti_tile,
                                 tp.anti_scale,
                                 tp.anti_jitter,
                                 true,
                                 tp.is_dx,
                                 is_packed_xy)
                    .xyz;
    n_acc += tp.w.x * rt_triplanar_blend_plane_n(tn,
                                                 tp.rot.x,
                                                 tp.N_space,
                                                 float3(0.0f, sx, 0.0f),
                                                 float3(0.0f, 0.0f, 1.0f),
                                                 float3(tp.s.x, 0.0f, 0.0f),
                                                 tp.rnm);
  }
  if (tp.w.y > 1e-4f) {
    float3 tn = rt_tri_sample_2d(norm_tex_id,
                                 tp.uv_y,
                                 lod,
                                 tp.anti_tile,
                                 tp.anti_scale,
                                 tp.anti_jitter,
                                 true,
                                 tp.is_dx,
                                 is_packed_xy)
                    .xyz;
    n_acc += tp.w.y * rt_triplanar_blend_plane_n(tn,
                                                 tp.rot.y,
                                                 tp.N_space,
                                                 float3(-sy, 0.0f, 0.0f),
                                                 float3(0.0f, 0.0f, 1.0f),
                                                 float3(0.0f, tp.s.y, 0.0f),
                                                 tp.rnm);
  }
  if (tp.w.z > 1e-4f) {
    float3 tn = rt_tri_sample_2d(norm_tex_id,
                                 tp.uv_z,
                                 lod,
                                 tp.anti_tile,
                                 tp.anti_scale,
                                 tp.anti_jitter,
                                 true,
                                 tp.is_dx,
                                 is_packed_xy)
                    .xyz;
    n_acc += tp.w.z * rt_triplanar_blend_plane_n(tn,
                                                 tp.rot.z,
                                                 tp.N_space,
                                                 float3(1.0f, 0.0f, 0.0f),
                                                 float3(0.0f, sz, 0.0f),
                                                 float3(0.0f, 0.0f, tp.s.z),
                                                 tp.rnm);
  }
  float3 n_res = safe_normalize(n_acc);
  if (tp.obj_space) {
    n_res = safe_normalize(nmat * n_res);
  }
  float s_clamped = max(0.0f, strength);
  float n_z = max(dot(n_res, N_ws), 0.001f);
  float3 dN = n_res - N_ws * n_z;
  return safe_normalize(N_ws * mix(1.0f, n_z, clamp(s_clamped, 0.0f, 1.0f)) + dN * s_clamped);
}

/* -------------------------------------------------------------------- */
/* Tier-2 Post-Sample Color & Math Op Chain Evaluator (Blender Parity)  */
/* -------------------------------------------------------------------- */

float3 rt_rgb_to_hsv(float3 c)
{
  float4 K = float4(0.0f, -1.0f / 3.0f, 2.0f / 3.0f, -1.0f);
  float4 p = (c.g < c.b) ? float4(c.bg, K.wz) : float4(c.gb, K.xy);
  float4 q = (c.r < p.x) ? float4(p.xyw, c.r) : float4(c.r, p.yzx);
  float d = q.x - min(q.w, q.y);
  float e = 1.0e-10f;
  return float3(abs(q.z + (q.w - q.y) / (6.0f * d + e)), d / (q.x + e), q.x);
}

float3 rt_hsv_to_rgb(float3 c)
{
  float4 K = float4(1.0f, 2.0f / 3.0f, 1.0f / 3.0f, 3.0f);
  float3 p = abs(fract(c.xxx + K.xyz) * 6.0f - K.www);
  return c.z * mix(K.xxx, clamp(p - K.xxx, float3(0.0f), float3(1.0f)), c.y);
}

float3 rt_eval_mix_blend(float3 ca, float3 cb, int mode, float fac)
{
  float f = clamp(fac, 0.0f, 1.0f);
  float f_inv = 1.0f - f;
  if (mode == 0) {
    /* MA_RAMP_MIX */
    return mix(ca, cb, f);
  }
  if (mode == 1) {
    /* MA_RAMP_ADD */
    return ca + cb * f;
  }
  if (mode == 2) {
    /* MA_RAMP_MULT */
    return ca * mix(float3(1.0f), cb, f);
  }
  if (mode == 3) {
    /* MA_RAMP_SUB */
    return ca - cb * f;
  }
  if (mode == 4) {
    /* MA_RAMP_SCREEN */
    return float3(1.0f) - (float3(1.0f) - ca) * (float3(1.0f) - cb * f);
  }
  if (mode == 5) {
    /* MA_RAMP_DIV */
    return float3(
        (cb.x > 1e-6f) ? mix(ca.x, ca.x / cb.x, f) : ca.x,
        (cb.y > 1e-6f) ? mix(ca.y, ca.y / cb.y, f) : ca.y,
        (cb.z > 1e-6f) ? mix(ca.z, ca.z / cb.z, f) : ca.z);
  }
  if (mode == 6) {
    /* MA_RAMP_DIFF */
    return mix(ca, abs(ca - cb), f);
  }
  if (mode == 7) {
    /* MA_RAMP_DARK */
    return min(ca, cb * f + ca * f_inv);
  }
  if (mode == 8) {
    /* MA_RAMP_LIGHT */
    return max(ca, cb * f);
  }
  if (mode == 9) {
    /* MA_RAMP_OVERLAY */
    float3 ov = float3(
        (ca.x < 0.5f) ? (2.0f * ca.x * cb.x) : (1.0f - 2.0f * (1.0f - ca.x) * (1.0f - cb.x)),
        (ca.y < 0.5f) ? (2.0f * ca.y * cb.y) : (1.0f - 2.0f * (1.0f - ca.y) * (1.0f - cb.y)),
        (ca.z < 0.5f) ? (2.0f * ca.z * cb.z) : (1.0f - 2.0f * (1.0f - ca.z) * (1.0f - cb.z)));
    return mix(ca, ov, f);
  }
  if (mode == 10) {
    /* MA_RAMP_DODGE */
    float3 dg = float3(
        (cb.x >= 0.9999f) ? 1.0f : min(ca.x / max(1.0f - cb.x, 1e-4f), 1.0f),
        (cb.y >= 0.9999f) ? 1.0f : min(ca.y / max(1.0f - cb.y, 1e-4f), 1.0f),
        (cb.z >= 0.9999f) ? 1.0f : min(ca.z / max(1.0f - cb.z, 1e-4f), 1.0f));
    return mix(ca, dg, f);
  }
  if (mode == 11) {
    /* MA_RAMP_BURN */
    float3 bn = float3(
        (cb.x <= 1e-4f) ? 0.0f : max(1.0f - (1.0f - ca.x) / cb.x, 0.0f),
        (cb.y <= 1e-4f) ? 0.0f : max(1.0f - (1.0f - ca.y) / cb.y, 0.0f),
        (cb.z <= 1e-4f) ? 0.0f : max(1.0f - (1.0f - ca.z) / cb.z, 0.0f));
    return mix(ca, bn, f);
  }
  if (mode == 12) {
    /* MA_RAMP_HUE */
    float3 ha = rt_rgb_to_hsv(max(ca, float3(0.0f)));
    float3 hb = rt_rgb_to_hsv(max(cb, float3(0.0f)));
    if (hb.y > 1e-5f) {
      ha.x = hb.x;
    }
    return mix(ca, rt_hsv_to_rgb(ha), f);
  }
  if (mode == 13) {
    /* MA_RAMP_SAT */
    float3 ha = rt_rgb_to_hsv(max(ca, float3(0.0f)));
    float3 hb = rt_rgb_to_hsv(max(cb, float3(0.0f)));
    if (ha.y > 1e-5f) {
      ha.y = mix(ha.y, hb.y, f);
    }
    return rt_hsv_to_rgb(ha);
  }
  if (mode == 14) {
    /* MA_RAMP_VAL */
    float3 ha = rt_rgb_to_hsv(max(ca, float3(0.0f)));
    float3 hb = rt_rgb_to_hsv(max(cb, float3(0.0f)));
    ha.z = mix(ha.z, hb.z, f);
    return rt_hsv_to_rgb(ha);
  }
  if (mode == 15) {
    /* MA_RAMP_COLOR */
    float3 ha = rt_rgb_to_hsv(max(ca, float3(0.0f)));
    float3 hb = rt_rgb_to_hsv(max(cb, float3(0.0f)));
    if (hb.y > 1e-5f) {
      ha.x = hb.x;
      ha.y = hb.y;
    }
    return mix(ca, rt_hsv_to_rgb(ha), f);
  }
  if (mode == 16) {
    /* MA_RAMP_SOFT */
    float3 sc = float3(
        rt_decal_soft_light_ch(clamp(ca.x, 0.0f, 1.0f), clamp(cb.x, 0.0f, 1.0f)),
        rt_decal_soft_light_ch(clamp(ca.y, 0.0f, 1.0f), clamp(cb.y, 0.0f, 1.0f)),
        rt_decal_soft_light_ch(clamp(ca.z, 0.0f, 1.0f), clamp(cb.z, 0.0f, 1.0f)));
    return mix(ca, sc, f);
  }
  if (mode == 17) {
    /* MA_RAMP_LINEAR */
    return mix(ca, ca + 2.0f * cb - float3(1.0f), f);
  }
  return mix(ca, cb, f);
}

float rt_eval_scalar_math(float a, float b, float c, int op)
{
  if (op == 0) {
    return a + b;
  }
  if (op == 1) {
    return a - b;
  }
  if (op == 2) {
    return a * b;
  }
  if (op == 3) {
    return (abs(b) > 1e-6f) ? (a / b) : 0.0f;
  }
  if (op == 4) {
    return pow(max(a, 0.0f), b);
  }
  if (op == 5) {
    return min(a, b);
  }
  if (op == 6) {
    return max(a, b);
  }
  if (op == 7) {
    return a * b + c;
  }
  if (op == 8) {
    return abs(a);
  }
  if (op == 9) {
    return sqrt(max(a, 0.0f));
  }
  if (op == 10) {
    return (a > b) ? 1.0f : 0.0f;
  }
  if (op == 11) {
    return (a < b) ? 1.0f : 0.0f;
  }
  return a;
}

float3 rt_eval_color_ops(const RTSceneBuffers &bufs,
                         uint packed_range,
                         float3 col,
                         const RTTriplanarSetup &tp,
                         bool use_triplanar,
                         float2 hit_uv,
                         float tex_lod)
{
  uint count = packed_range & 0xFFu;
  if (count == 0u) {
    return col;
  }
  uint offset = packed_range >> 8u;
  count = min(count, 12u);
  for (uint i = 0u; i < count; i++) {
    const RTMatColorOp op = bufs.rt_mat_ops[offset + i];
    const int kind = op.header.x;
    const int mode = op.header.y;
    const int flags = op.header.z;
    if (kind == RT_COLOR_OP_MIX) {
      float3 other = op.p0.rgb;
      if ((flags & 4) != 0 && op.header.w >= 0) {
        other = use_triplanar ? rt_triplanar_sample_color(tp, op.header.w, tex_lod).rgb :
                                du_bindless_sample(op.header.w, hit_uv, tex_lod).rgb;
      }
      float3 ca = ((flags & 2) != 0) ? other : col;
      float3 cb = ((flags & 2) != 0) ? col : other;
      col = rt_eval_mix_blend(ca, cb, mode, op.p0.w);
      if ((flags & 1) != 0) {
        col = clamp(col, float3(0.0f), float3(1.0f));
      }
    }
    else if (kind == RT_COLOR_OP_HSV) {
      float3 hsv = rt_rgb_to_hsv(max(col, float3(0.0f)));
      hsv.x = fract(hsv.x + op.p0.x + 0.5f);
      hsv.y = clamp(hsv.y * op.p0.y, 0.0f, 1.0f);
      hsv.z = max(hsv.z * op.p0.z, 0.0f);
      col = mix(col, rt_hsv_to_rgb(hsv), clamp(op.p0.w, 0.0f, 1.0f));
    }
    else if (kind == RT_COLOR_OP_BRIGHT_CONTRAST) {
      float a = 1.0f + op.p0.y;
      float b = op.p0.x - op.p0.y * 0.5f;
      col = max(col * a + float3(b), float3(0.0f));
    }
    else if (kind == RT_COLOR_OP_GAMMA) {
      col = pow(max(col, float3(0.0f)), float3(max(op.p0.x, 1e-4f)));
    }
    else if (kind == RT_COLOR_OP_INVERT) {
      col = mix(col, float3(1.0f) - col, clamp(op.p0.x, 0.0f, 1.0f));
    }
    else if (kind == RT_COLOR_OP_MAP_RANGE) {
      float denom = op.p0.y - op.p0.x;
      float3 t = (abs(denom) > 1e-6f) ? ((col - float3(op.p0.x)) / denom) : float3(0.0f);
      if ((flags & 1) != 0) {
        t = clamp(t, float3(0.0f), float3(1.0f));
      }
      col = float3(op.p0.z) + t * (op.p0.w - op.p0.z);
    }
    else if (kind == RT_COLOR_OP_CLAMP) {
      col = clamp(col, float3(min(op.p0.x, op.p0.y)), float3(max(op.p0.x, op.p0.y)));
    }
    else if (kind == RT_COLOR_OP_MATH) {
      float v = dot(col, float3(0.2126729f, 0.7151522f, 0.0721750f));
      float a = ((flags & 2) != 0) ? op.p0.x : v;
      float b = ((flags & 2) != 0) ? v : op.p0.x;
      float r = rt_eval_scalar_math(a, b, op.p0.y, mode);
      if ((flags & 1) != 0) {
        r = clamp(r, 0.0f, 1.0f);
      }
      col = float3(r);
    }
    else if (kind == RT_COLOR_OP_COLOR_RAMP) {
      float v = dot(col, float3(0.2126729f, 0.7151522f, 0.0721750f));
      float denom = op.p1.w - op.p0.w;
      float t = (abs(denom) > 1e-6f) ? clamp((v - op.p0.w) / denom, 0.0f, 1.0f) :
                                       ((v >= op.p1.w) ? 1.0f : 0.0f);
      if (mode == 1) {
        t = t * t * (3.0f - 2.0f * t);
      }
      else if (mode == 2) {
        t = (v >= op.p1.w) ? 1.0f : 0.0f;
      }
      col = mix(op.p0.rgb, op.p1.rgb, t);
    }
  }
  return col;
}

float rt_eval_scalar_ops(const RTSceneBuffers &bufs,
                         uint packed_range,
                         float val,
                         const RTTriplanarSetup &tp,
                         bool use_triplanar,
                         float2 hit_uv,
                         float tex_lod)
{
  if ((packed_range & 0xFFu) == 0u) {
    return val;
  }
  float3 c = rt_eval_color_ops(
      bufs, packed_range, float3(val), tp, use_triplanar, hit_uv, tex_lod);
  return dot(c, float3(0.2126729f, 0.7151522f, 0.0721750f));
}

float3 rt_sample_probe_env(const LightprobeSphereRenderData &spheres,
                           SphericalHarmonicL1<float4> vol_sh,
                           float3 P,
                           float3 dir,
                           float perceptual_roughness)
{
  float3 safe_dir = safe_normalize(dir);
  float3 radiance_sh = max(vol_sh.evaluate_lambert(safe_dir).rgb, float3(0.0f));
  int probe_id = spheres.select_probe(P, 0.5f);
  if (probe_id < 0 || probe_id >= SPHERE_PROBE_MAX) {
    return any(isnan(radiance_sh)) || any(isinf(radiance_sh)) ? float3(0.0f) : radiance_sh;
  }
  SphereProbeData probe = spheres.lightprobe_sphere_buf[probe_id];
  if (probe.atlas_coord.layer == -1.0f) {
    return any(isnan(radiance_sh)) || any(isinf(radiance_sh)) ? float3(0.0f) : radiance_sh;
  }
  float fac = lightprobe::sphere::roughness_to_mix_fac(clamp(perceptual_roughness, 0.0f, 1.0f));
  /* Black/dark world with no local SphereProbe -> fall back to baked Light Probe Volume SH. */
  if (probe.influence_scale == 0.0f && probe.low_freq_light.ambient < 1e-3f) {
    fac = 1.0f;
  }
  float3 radiance_cube = float3(0.0f);
  if (fac < 1.0f) {
    /* When the infinite World Probe (influence_scale == 0) is hit by a miss ray that escaped
     * out an open window from inside an indoor LightProbeVolume, do not crush the outdoor sky
     * cubemap by the indoor origin's dark vol_sh normalization factor. */
    float norm_fac = 1.0f;
    if (probe.influence_scale > 0.0f) {
      ReflectionProbeLowFreqLight shading_sh = lightprobe::sphere::extract_low_freq_lighting(
          vol_sh);
      norm_fac = lightprobe::sphere::normalization_factor(
          safe_dir, shading_sh, probe.low_freq_light);
    }
    float3 L_par = lightprobe::sphere::parallax_eval(probe, P, safe_dir);
    float lod = lightprobe::sphere::roughness_to_lod(clamp(perceptual_roughness, 0.0f, 0.7f));
    radiance_cube = norm_fac * spheres.sample_probe(L_par, lod, probe.atlas_coord).rgb;
  }
  float3 col = mix(radiance_cube, radiance_sh, fac);
  return any(isnan(col)) || any(isinf(col)) ? float3(0.0f) : max(col, float3(0.0f));
}

float3 rt_sample_world_sky(const LightprobeSphereRenderData &spheres,
                           float3 P,
                           float3 dir,
                           float perceptual_roughness)
{
  int probe_id = spheres.select_probe(P, 0.5f);
  if (probe_id < 0 || probe_id >= SPHERE_PROBE_MAX) {
    return float3(0.0f);
  }
  SphereProbeData probe = spheres.lightprobe_sphere_buf[probe_id];
  if (probe.atlas_coord.layer == -1.0f) {
    return float3(0.0f);
  }
  float lod = lightprobe::sphere::roughness_to_lod(clamp(perceptual_roughness, 0.0f, 0.7f));
  float3 col = spheres.sample_probe(safe_normalize(dir), lod, probe.atlas_coord).rgb;
  return any(isnan(col)) || any(isinf(col)) ? float3(0.0f) : max(col, float3(0.0f));
}

RTHitSurface rt_fetch_hit_surface(const RTSceneBuffers &bufs,
                                  int inst_id,
                                  int prim_id,
                                  float2 bary,
                                  float3 ray_origin,
                                  float3 ray_dir,
                                  float hit_t,
                                  float ray_cone_roughness)
{
  RTHitSurface s;
  s.P = ray_origin + ray_dir * hit_t;
  s.N_geom = -ray_dir;
  s.N_shade = -ray_dir;
  s.albedo = float3(0.5f);
  s.roughness = 0.5f;
  s.metallic = 0.0f;
  s.emission = float3(0.0f);

  const RTInstanceData inst = bufs.rt_instances[max(inst_id, 0)];
  s.albedo = clamp(inst.fallback_albedo_roughness.rgb, float3(0.0f), float3(1.0f));
  s.roughness = clamp(inst.fallback_albedo_roughness.a, 0.02f, 1.0f);
  s.emission = max(inst.fallback_emission_metallic.rgb, float3(0.0f));
  s.metallic = clamp(inst.fallback_emission_metallic.a, 0.0f, 1.0f);

  const uint tri_offset = inst.offsets.x;
  const uint tri_count = inst.offsets.y;
  const uint mat_offset = inst.offsets.z;
  const uint mat_count = inst.offsets.w;
  bool mat_no_decals = false;

  if (mat_count != 0u && tri_count > 0u && prim_id >= 0 && uint(prim_id) < tri_count) {
    const RTTriangleData td = bufs.rt_triangles[tri_offset + uint(prim_id)];
    const float w1 = bary.x;
    const float w2 = bary.y;
    const float w0 = max(1.0f - w1 - w2, 0.0f);

    float3 n0 = oct_to_dir(unpack_oct_snorm16(td.packed_normals_mat.x));
    float3 n1 = oct_to_dir(unpack_oct_snorm16(td.packed_normals_mat.y));
    float3 n2 = oct_to_dir(unpack_oct_snorm16(td.packed_normals_mat.z));
    float3 n_local = n0 * w0 + n1 * w1 + n2 * w2;
    float3 ng_local = td.geom_normal_uv2.xyz;

    float3x3 nmat = float3x3(
        inst.normal_to_world[0].xyz, inst.normal_to_world[1].xyz, inst.normal_to_world[2].xyz);
    s.N_geom = safe_normalize(nmat * ng_local);
    s.N_shade = safe_normalize(nmat * n_local);
    if (dot(s.N_shade, s.N_shade) < 1e-4f) {
      s.N_shade = s.N_geom;
    }

    const uint mat_slot = min(td.packed_normals_mat.w, mat_count - 1u);
    const RTMaterialData md = bufs.rt_materials[mat_offset + mat_slot];
    mat_no_decals = (int(md.alpha_params.w + 0.5f) & 8) != 0;
    s.albedo = clamp(md.albedo_roughness.rgb, float3(0.0f), float3(1.0f));
    s.roughness = clamp(md.albedo_roughness.a, 0.02f, 1.0f);
    s.emission = max(md.emission_metallic.rgb, float3(0.0f));
    s.metallic = clamp(md.emission_metallic.a, 0.0f, 1.0f);

    /* Physically calibrated ray-cone mip LOD (~0.0009 rad/px + GGX alpha r^2 spread): keeps
     * mirror and sharp glossy reflections at full native MIP 0 up to ~8m while pre-filtering
     * distant textures and rough RTGI bounces cleanly without moire. */
    float cone_width = max(
        hit_t * (0.0009f + ray_cone_roughness * ray_cone_roughness * 0.35f), 1e-5f);
    float tex_lod = clamp(log2(max(cone_width * 128.0f, 1.0f)), 0.0f, 6.0f);

    float2 uv0 = unpackHalf2x16(td.packed_uv01_tangent.x);
    float2 uv1 = unpackHalf2x16(td.packed_uv01_tangent.y);
    float2 uv2 = unpackHalf2x16(floatBitsToUint(td.geom_normal_uv2.w));
    float2 raw_uv = uv0 * w0 + uv1 * w1 + uv2 * w2;
    const int map_types = int(md.normal_params.w + 0.5f);
    float2 hit_uv = rt_apply_uv_mapping(
        raw_uv, md.uv_transform, md.uv_rot_base_nrm.xy, map_types & 3);
    float2 nrm_uv = rt_apply_uv_mapping(
        raw_uv, md.uv_transform_nrm, md.uv_rot_base_nrm.zw, (map_types >> 2) & 3);

    const int packed_flags = int(md.normal_params.z + 0.5f);
    const int rough_chan = packed_flags & 3;
    const bool rough_invert = (packed_flags & 4) != 0;
    const int met_chan = (packed_flags >> 3) & 3;
    const bool is_triplanar = (int(md.triplanar_params0.x + 0.5f) & 1) != 0;
    const bool is_baked_packed = (md.color_ops.w & RT_MAT_FLAG_BAKED_PACKED_NRM_RM) != 0u;
    if ((md.color_ops.w & RT_MAT_FLAG_BAKED_USE_RAW_UV) != 0u) {
      hit_uv = raw_uv;
      nrm_uv = raw_uv;
    }

    if (is_triplanar) {
      RTTriplanarSetup tp = rt_triplanar_setup(md, inst, s.P, s.N_shade, n_local, tex_lod);
      if (md.tex_ids.x >= 0) {
        float4 tex_c = rt_triplanar_sample_color(tp, md.tex_ids.x, tex_lod);
        float3 graded = rt_eval_color_ops(
            bufs, md.color_ops.x, tex_c.rgb, tp, true, hit_uv, tex_lod);
        s.albedo = clamp(graded * md.albedo_roughness.rgb, float3(0.0f), float3(1.0f));
      }
      if (is_baked_packed && int(md.normal_params.x) >= 0) {
        const int nrm_rm_id = int(md.normal_params.x);
        float4 nrm_rm = rt_triplanar_sample_color(tp, nrm_rm_id, tex_lod);
        s.roughness = clamp(nrm_rm.b, 0.02f, 1.0f);
        s.metallic = clamp(nrm_rm.a, 0.0f, 1.0f);
        if (ray_cone_roughness < 0.35f) {
          float strength = clamp(md.normal_params.y, 0.0f, 10.0f);
          s.N_shade = rt_triplanar_sample_normal(
              tp, nrm_rm_id, tex_lod, strength, nmat, s.N_shade, true);
        }
      }
      else {
        if (md.tex_ids.y >= 0) {
          float rv = sample_channel(rt_triplanar_sample_color(tp, md.tex_ids.y, tex_lod), rough_chan);
          if (rough_invert) {
            rv = 1.0f - rv;
          }
          rv = rt_eval_scalar_ops(bufs, md.color_ops.y, rv, tp, true, hit_uv, tex_lod);
          s.roughness = clamp(rv, 0.02f, 1.0f);
        }
        if (md.tex_ids.z >= 0) {
          float mv = sample_channel(rt_triplanar_sample_color(tp, md.tex_ids.z, tex_lod), met_chan);
          mv = rt_eval_scalar_ops(bufs, md.color_ops.z, mv, tp, true, hit_uv, tex_lod);
          s.metallic = clamp(mv, 0.0f, 1.0f);
        }
        const int norm_tex_id = int(md.normal_params.x);
        if (norm_tex_id >= 0 && ray_cone_roughness < 0.35f) {
          float strength = clamp(md.normal_params.y, 0.0f, 10.0f);
          s.N_shade = rt_triplanar_sample_normal(
              tp, norm_tex_id, tex_lod, strength, nmat, s.N_shade, false);
        }
      }
      if (md.tex_ids.w >= 0) {
        float4 ec = rt_triplanar_sample_color(tp, md.tex_ids.w, tex_lod);
        s.emission = max(ec.rgb * md.emission_metallic.rgb, float3(0.0f));
      }
      if (md.uv_rot_alpha.z >= -0.5f) {
        const int em_str_tex_id = int(md.uv_rot_alpha.z + 0.5f);
        const int em_sf = int(md.uv_rot_alpha.w + 0.5f);
        float4 es = rt_triplanar_sample_color(tp, em_str_tex_id, tex_lod);
        float em_mask = ((em_sf & 8) != 0) ? dot(es.rgb, float3(0.2126f, 0.7152f, 0.0722f)) :
                                             sample_channel(es, em_sf & 3);
        if ((em_sf & 4) != 0) {
          em_mask = 1.0f - em_mask;
        }
        s.emission *= max(em_mask, 0.0f);
      }
    }
    else {
      RTTriplanarSetup dummy_tp;
      if (md.tex_ids.x >= 0) {
        float4 tex_c = du_bindless_sample(md.tex_ids.x, hit_uv, tex_lod);
        float3 graded = rt_eval_color_ops(
            bufs, md.color_ops.x, tex_c.rgb, dummy_tp, false, hit_uv, tex_lod);
        s.albedo = clamp(graded * md.albedo_roughness.rgb, float3(0.0f), float3(1.0f));
      }
      if (is_baked_packed && int(md.normal_params.x) >= 0) {
        float4 nrm_rm = du_bindless_sample(int(md.normal_params.x), nrm_uv, tex_lod);
        s.roughness = clamp(nrm_rm.b, 0.02f, 1.0f);
        s.metallic = clamp(nrm_rm.a, 0.0f, 1.0f);
        if (ray_cone_roughness < 0.35f) {
          float3x3 omat = float3x3(inst.object_to_world[0].xyz,
                                   inst.object_to_world[1].xyz,
                                   inst.object_to_world[2].xyz);
          float det_sign = (determinant(omat) < 0.0f) ? -1.0f : 1.0f;
          float3 t_local = oct_to_dir(unpack_oct_snorm16(td.packed_uv01_tangent.z));
          float3 T_ws = safe_normalize(omat * t_local);
          T_ws = safe_normalize(T_ws - s.N_shade * dot(s.N_shade, T_ws));
          float t_sign = ((td.packed_uv01_tangent.w != 0u) ? 1.0f : -1.0f) * det_sign;
          float3 B_ws = cross(s.N_shade, T_ws) * t_sign;
          float2 nxy = nrm_rm.rg * 2.0f - 1.0f;
          float nz = sqrt(max(1.0f - dot(nxy, nxy), 0.0025f));
          s.N_shade = safe_normalize(T_ws * nxy.x + B_ws * nxy.y + s.N_shade * nz);
        }
      }
      else {
        if (md.tex_ids.y >= 0) {
          float rv = sample_channel(du_bindless_sample(md.tex_ids.y, hit_uv, tex_lod), rough_chan);
          if (rough_invert) {
            rv = 1.0f - rv;
          }
          rv = rt_eval_scalar_ops(bufs, md.color_ops.y, rv, dummy_tp, false, hit_uv, tex_lod);
          s.roughness = clamp(rv, 0.02f, 1.0f);
        }
        if (md.tex_ids.z >= 0) {
          float mv = sample_channel(du_bindless_sample(md.tex_ids.z, hit_uv, tex_lod), met_chan);
          mv = rt_eval_scalar_ops(bufs, md.color_ops.z, mv, dummy_tp, false, hit_uv, tex_lod);
          s.metallic = clamp(mv, 0.0f, 1.0f);
        }
        const int norm_tex_id = int(md.normal_params.x);
        if (norm_tex_id >= 0 && ray_cone_roughness < 0.35f) {
          float3x3 omat = float3x3(inst.object_to_world[0].xyz,
                                   inst.object_to_world[1].xyz,
                                   inst.object_to_world[2].xyz);
          float det_sign = (determinant(omat) < 0.0f) ? -1.0f : 1.0f;
          float3 t_local = oct_to_dir(unpack_oct_snorm16(td.packed_uv01_tangent.z));
          float3 T_ws = safe_normalize(omat * t_local);
          T_ws = safe_normalize(T_ws - s.N_shade * dot(s.N_shade, T_ws));
          float t_sign = ((td.packed_uv01_tangent.w != 0u) ? 1.0f : -1.0f) * det_sign;
          float3 B_ws = cross(s.N_shade, T_ws) * t_sign;
          float3 ts_n = du_bindless_sample(norm_tex_id, nrm_uv, tex_lod).xyz * 2.0f - 1.0f;
          if ((packed_flags & 32) != 0) {
            ts_n.y = -ts_n.y;
          }
          float strength = clamp(md.normal_params.y, 0.0f, 10.0f);
          ts_n.xy *= strength;
          s.N_shade = safe_normalize(T_ws * ts_n.x + B_ws * ts_n.y + s.N_shade * max(ts_n.z, 0.01f));
        }
      }
      if (md.tex_ids.w >= 0) {
        float4 ec = du_bindless_sample(md.tex_ids.w, hit_uv, tex_lod);
        s.emission = max(ec.rgb * md.emission_metallic.rgb, float3(0.0f));
      }
      if (md.uv_rot_alpha.z >= -0.5f) {
        const int em_str_tex_id = int(md.uv_rot_alpha.z + 0.5f);
        const int em_sf = int(md.uv_rot_alpha.w + 0.5f);
        float4 es = du_bindless_sample(em_str_tex_id, hit_uv, tex_lod);
        float em_mask = ((em_sf & 8) != 0) ? dot(es.rgb, float3(0.2126f, 0.7152f, 0.0722f)) :
                                             sample_channel(es, em_sf & 3);
        if ((em_sf & 4) != 0) {
          em_mask = 1.0f - em_mask;
        }
        s.emission *= max(em_mask, 0.0f);
      }
    }
  }
  else if (mat_count != 0u) {
    /* Graceful fallback when a mega-scene exceeds RT_MAX_TRIANGLES (tri_count == 0):
     * still evaluate slot-0 Triplanar / scalar material parameters so objects never flash pure
     * white in RT reflections. */
    const RTMaterialData md = bufs.rt_materials[mat_offset];
    mat_no_decals = (int(md.alpha_params.w + 0.5f) & 8) != 0;
    s.albedo = clamp(md.albedo_roughness.rgb, float3(0.0f), float3(1.0f));
    s.roughness = clamp(md.albedo_roughness.a, 0.02f, 1.0f);
    s.emission = max(md.emission_metallic.rgb, float3(0.0f));
    s.metallic = clamp(md.emission_metallic.a, 0.0f, 1.0f);
    const bool is_triplanar = (int(md.triplanar_params0.x + 0.5f) & 1) != 0;
    if (is_triplanar) {
      float cone_width = max(
          hit_t * (0.0009f + ray_cone_roughness * ray_cone_roughness * 0.35f), 1e-5f);
      float tex_lod = clamp(log2(max(cone_width * 128.0f, 1.0f)), 0.0f, 6.0f);
      float3 n_local = safe_normalize(
          to_float3x3(inverse(inst.object_to_world)) * s.N_geom);
      RTTriplanarSetup tp = rt_triplanar_setup(md, inst, s.P, s.N_geom, n_local, tex_lod);
      if (md.tex_ids.x >= 0) {
        s.albedo = clamp(
            rt_triplanar_sample_color(tp, md.tex_ids.x, tex_lod).rgb * md.albedo_roughness.rgb,
            float3(0.0f),
            float3(1.0f));
      }
      const bool is_baked_packed = (md.color_ops.w & RT_MAT_FLAG_BAKED_PACKED_NRM_RM) != 0u;
      if (is_baked_packed && int(md.normal_params.x) >= 0) {
        float4 nrm_rm = rt_triplanar_sample_color(tp, int(md.normal_params.x), tex_lod);
        s.roughness = clamp(nrm_rm.b, 0.02f, 1.0f);
        s.metallic = clamp(nrm_rm.a, 0.0f, 1.0f);
      }
      else {
        const int packed_flags = int(md.normal_params.z + 0.5f);
        const int rough_chan = packed_flags & 3;
        const bool rough_invert = (packed_flags & 4) != 0;
        const int met_chan = (packed_flags >> 3) & 3;
        if (md.tex_ids.y >= 0) {
          float rv = sample_channel(rt_triplanar_sample_color(tp, md.tex_ids.y, tex_lod), rough_chan);
          s.roughness = clamp(rough_invert ? (1.0f - rv) : rv, 0.02f, 1.0f);
        }
        if (md.tex_ids.z >= 0) {
          s.metallic = clamp(
              sample_channel(rt_triplanar_sample_color(tp, md.tex_ids.z, tex_lod), met_chan),
              0.0f,
              1.0f);
        }
      }
      if (md.tex_ids.w >= 0) {
        s.emission = max(
            rt_triplanar_sample_color(tp, md.tex_ids.w, tex_lod).rgb * md.emission_metallic.rgb,
            float3(0.0f));
      }
    }
  }

  /* Two-sided normal flip so single-sided planes always shade facing the ray. */
  if (dot(s.N_geom, -ray_dir) < 0.0f) {
    s.N_geom = -s.N_geom;
    s.N_shade = -s.N_shade;
  }
  if (dot(s.N_shade, s.N_geom) < 0.0f) {
    s.N_shade = s.N_geom;
  }

  /* Apply projected non-cutout Decal Projectors in draw order so decals appear in RT
   * reflections and contribute color/emission to RTGI bounces! */
  const int decal_count = bufs.rt_decals[0].counts_head.x;
  const bool hit_receives_decals = ((inst.decal_meta.z & 1u) != 0u) && !mat_no_decals;
  if (hit_receives_decals && decal_count > 0) {
    float cone_width = max(
        hit_t * (0.0009f + ray_cone_roughness * ray_cone_roughness * 0.35f), 1e-5f);
    float d_lod = clamp(log2(max(cone_width * 128.0f, 1.0f)), 0.0f, 6.0f);
    const int loop_n = min(decal_count, 128);
    for (int di = 0; di < loop_n; di++) {
      if (!rt_decal_overlap_bit(inst, di)) {
        continue;
      }
      const RTDecalData d = bufs.rt_decals[di];
      const int flags0 = d.tex_ids1.w;
      /* Alpha Clip decals are pure cutout projectors; never paint unclipped fringes on RT hits. */
      if ((flags0 & (1 << 17)) != 0) {
        continue;
      }
      float2 uv;
      float fade;
      if (!rt_decal_project_uv_fade(
              d, inst.decal_meta.x, inst.decal_meta.y, s.P, s.N_geom, uv, fade))
      {
        continue;
      }
      const bool use_custom_a = (flags0 & (1 << 3)) != 0 &&
                                (d.mask_flags.y & (1u << 1u)) != 0u && d.tex_ids0.y >= 0;
      float4 base_samp = (d.tex_ids0.x >= 0) ? du_bindless_sample(d.tex_ids0.x, uv, d_lod) :
                                               float4(1.0f);
      float raw_a = use_custom_a ?
                        rt_decal_extract_channel(
                            du_bindless_sample(d.tex_ids0.y, uv, d_lod), d.tex_ids1.y) :
                        ((d.tex_ids0.x >= 0) ? base_samp.a : 1.0f);
      float active_a = clamp(raw_a * d.base_color.a * d.alpha_color_params.x, 0.0f, 1.0f);
      const float sharpness = d.alpha_color_params.y;
      if (sharpness > 1.0f) {
        const float hw = 0.5f / sharpness;
        active_a = smoothstep(clamp(0.5f - hw, 0.0f, 1.0f), clamp(0.5f + hw, 0.0f, 1.0f), active_a);
      }
      const float base_da = clamp(active_a * fade, 0.0f, 1.0f);
      if (base_da <= 1e-4f) {
        continue;
      }
      const uint affects = d.mask_flags.x;
      if ((affects & (1u << 0u)) != 0u) {
        float3 col = base_samp.rgb * d.base_color.rgb;
        const float gamma = max(d.emission_color.w, 1e-3f);
        if (abs(gamma - 1.0f) > 1e-3f) {
          col = pow(max(col, float3(0.0f)), float3(gamma));
        }
        const float sat = intBitsToFloat(d.counts_head.z);
        if (abs(sat - 1.0f) > 1e-3f) {
          float luma = dot(col, float3(0.2126729f, 0.7151522f, 0.0721750f));
          col = max(mix(float3(luma), col, sat), float3(0.0f));
        }
        float3 blended = rt_decal_blend_color(
            s.albedo, col, d.tex_ids1.z, clamp(d.alpha_color_params.z, 0.0f, 1.0f));
        s.albedo = clamp(
            mix(s.albedo, blended, clamp(base_da * d.alpha_color_params.w, 0.0f, 1.0f)),
            float3(0.0f),
            float3(1.0f));
      }
      float4 norm_samp = float4(0.5f, 0.5f, 1.0f, 1.0f);
      const bool has_norm_tex = (d.tex_ids0.z >= 0);
      if (has_norm_tex && ((affects & (1u << 1u)) != 0u || (flags0 & (1 << 13)) != 0)) {
        norm_samp = du_bindless_sample(d.tex_ids0.z, uv, d_lod);
      }
      if ((affects & (1u << 1u)) != 0u && has_norm_tex && ray_cone_roughness < 0.35f) {
        float3 n_ts = norm_samp.xyz * 2.0f - 1.0f;
        if ((flags0 & (1 << 4)) != 0) {
          if (norm_samp.b < 0.1f && norm_samp.a > 0.01f && norm_samp.a < 0.99f) {
            float nx = norm_samp.a * 2.0f - 1.0f;
            float ny = norm_samp.g * 2.0f - 1.0f;
            n_ts = float3(nx, ny, sqrt(max(0.0f, 1.0f - nx * nx - ny * ny)));
          }
          else if (norm_samp.b > 0.98f || norm_samp.b < 0.02f) {
            float nx = norm_samp.r * 2.0f - 1.0f;
            float ny = norm_samp.g * 2.0f - 1.0f;
            n_ts = float3(nx, ny, sqrt(max(0.0f, 1.0f - nx * nx - ny * ny)));
          }
        }
        if ((flags0 & (1 << 5)) != 0) {
          n_ts.y = -n_ts.y;
        }
        n_ts = safe_normalize(n_ts);
        float3 dT = safe_normalize(d.normal_to_world[0].xyz);
        dT = safe_normalize(dT - s.N_shade * dot(s.N_shade, dT));
        float3 dB = safe_normalize(cross(s.N_shade, dT));
        float3 n_ws = safe_normalize(dT * n_ts.x + dB * n_ts.y + s.N_shade * max(n_ts.z, 0.01f));
        s.N_shade = safe_normalize(
            mix(s.N_shade, n_ws, clamp(base_da * d.pbr_params.w, 0.0f, 1.0f)));
      }
      if ((affects & (1u << 2u)) != 0u) {
        float rough_val = d.pbr_params.x;
        float met_val = d.pbr_params.y;
        float mask_blend = base_da;
        float d_ao = 1.0f;
        const bool has_mask_tex = (d.tex_ids0.w >= 0);
        if (has_mask_tex) {
          float4 ms = du_bindless_sample(d.tex_ids0.w, uv, d_lod);
          mask_blend *= clamp(ms.b, 0.0f, 1.0f);
          met_val = mix(d.remap_params.z, d.remap_params.w, ms.r);
          d_ao = ms.g;
          rough_val = ms.a;
        }
        const bool use_na_rough = (flags0 & (1 << 13)) != 0 && has_norm_tex;
        if (use_na_rough) {
          rough_val = norm_samp.a;
        }
        if ((flags0 & (1 << 14)) != 0) {
          rough_val = 1.0f - rough_val;
        }
        if (has_mask_tex || use_na_rough) {
          rough_val = mix(d.remap_params.x, d.remap_params.y, rough_val);
        }
        float mask_w = clamp(mask_blend * d.pbr_params.z, 0.0f, 1.0f);
        s.albedo *= mix(1.0f, d_ao, mask_w);
        s.roughness = clamp(mix(s.roughness, rough_val, mask_w), 0.02f, 1.0f);
        s.metallic = clamp(mix(s.metallic, met_val, mask_w), 0.0f, 1.0f);
      }
      if ((affects & (1u << 3u)) != 0u) {
        float3 em_tex = (d.tex_ids1.x >= 0) ? du_bindless_sample(d.tex_ids1.x, uv, d_lod).rgb :
                                              float3(1.0f);
        s.emission += max(em_tex * d.emission_color.rgb, float3(0.0f)) * base_da;
      }
    }
  }
  return s;
}

void rt_eval_ggx_split(float3 N,
                       float3 V,
                       float3 L,
                       float3 albedo,
                       float rough,
                       float metallic,
                       float3 &r_diff,
                       float3 &r_spec)
{
  r_diff = float3(0.0f);
  r_spec = float3(0.0f);
  float NdotL = max(dot(N, L), 0.0f);
  float NdotV = max(dot(N, V), 1e-4f);
  if (NdotL <= 0.0f) {
    return;
  }
  float3 H = safe_normalize(V + L);
  float NdotH = max(dot(N, H), 0.0f);
  float VdotH = max(dot(V, H), 0.0f);

  float a = max(rough * rough, 0.002f);
  float a2 = a * a;
  float denom = NdotH * NdotH * (a2 - 1.0f) + 1.0f;
  float D = a2 / max(3.14159265f * denom * denom, 1e-6f);

  float k = (rough + 1.0f);
  k = (k * k) * 0.125f;
  float G_v = NdotV / (NdotV * (1.0f - k) + k);
  float G_l = NdotL / (NdotL * (1.0f - k) + k);
  float G = G_v * G_l;

  float3 F0 = mix(float3(0.04f), albedo, metallic);
  float3 F = F0 + (float3(1.0f) - F0) * pow(clamp(1.0f - VdotH, 0.0f, 1.0f), 5.0f);

  r_spec = ((D * G * F) / max(4.0f * NdotV * NdotL, 1e-4f)) * NdotL;
  float3 kD = (float3(1.0f) - F) * (1.0f - metallic);
  r_diff = (kD * albedo * (1.0f / 3.14159265f)) * NdotL;
}

/* Candidate alpha-cutout test for non-opaque rayQuery traversal (foliage/hair/cards + Decal
 * Projector Alpha Clip cutouts). */
bool rt_candidate_alpha_pass(const RTSceneBuffers &bufs,
                             int inst_id,
                             int prim_id,
                             float2 bary,
                             float3 ray_origin,
                             float3 ray_dir,
                             float cand_t)
{
  const RTInstanceData inst = bufs.rt_instances[max(inst_id, 0)];
  const uint tri_offset = inst.offsets.x;
  const uint tri_count = inst.offsets.y;
  const uint mat_offset = inst.offsets.z;
  const uint mat_count = inst.offsets.w;
  if (mat_count == 0u || tri_count == 0u || prim_id < 0 || uint(prim_id) >= tri_count) {
    return true;
  }
  const RTTriangleData td = bufs.rt_triangles[tri_offset + uint(prim_id)];
  const uint mat_slot = min(td.packed_normals_mat.w, mat_count - 1u);
  const RTMaterialData md = bufs.rt_materials[mat_offset + mat_slot];
  const int aflags = int(md.alpha_params.w + 0.5f);
  const int alpha_tex_id = int(md.alpha_params.x);
  if (alpha_tex_id < 0) {
    if (md.alpha_params.z < md.alpha_params.y) {
      return false;
    }
  }
  else {
    const float w1 = bary.x;
    const float w2 = bary.y;
    const float w0 = max(1.0f - w1 - w2, 0.0f);
    float a;
    if ((int(md.triplanar_params0.x + 0.5f) & 1) != 0) {
      const float3 P_hit = ray_origin + ray_dir * cand_t;
      float3x3 nmat = float3x3(
          inst.normal_to_world[0].xyz, inst.normal_to_world[1].xyz, inst.normal_to_world[2].xyz);
      float3 N_ws = safe_normalize(nmat * td.geom_normal_uv2.xyz);
      RTTriplanarSetup tp = rt_triplanar_setup(md, inst, P_hit, N_ws, td.geom_normal_uv2.xyz, 0.0f);
      a = sample_channel(rt_triplanar_sample_color(tp, alpha_tex_id, 0.0f), aflags & 3);
    }
    else {
      float2 uv0 = unpackHalf2x16(td.packed_uv01_tangent.x);
      float2 uv1 = unpackHalf2x16(td.packed_uv01_tangent.y);
      float2 uv2 = unpackHalf2x16(floatBitsToUint(td.geom_normal_uv2.w));
      float2 raw_uv = uv0 * w0 + uv1 * w1 + uv2 * w2;
      const int map_types = int(md.normal_params.w + 0.5f);
      float2 hit_uv = rt_apply_uv_mapping(
          raw_uv, md.uv_transform_alpha, md.uv_rot_alpha.xy, (map_types >> 4) & 3);
      a = sample_channel(du_bindless_sample(alpha_tex_id, hit_uv, 0.0f), aflags & 3);
    }
    if ((aflags & 4) != 0) {
      a = 1.0f - a;
    }
    if ((aflags & 32) == 0) {
      a *= md.alpha_params.z;
    }
    if (a < md.alpha_params.y) {
      return false;
    }
  }
  /* Evaluate active Decal Projector Alpha Clip cutouts (skip if material disables decals). */
  if (bufs.rt_decals[0].counts_head.y >= 0 && (inst.decal_meta.z & 1u) != 0u && (aflags & 8) == 0) {
    const float3 P_hit = ray_origin + ray_dir * cand_t;
    float3x3 nmat = float3x3(
        inst.normal_to_world[0].xyz, inst.normal_to_world[1].xyz, inst.normal_to_world[2].xyz);
    float3 N_geom = safe_normalize(nmat * td.geom_normal_uv2.xyz);
    if (dot(N_geom, -ray_dir) < 0.0f) {
      N_geom = -N_geom;
    }
    if (rt_decal_cutout_should_discard(bufs, inst, P_hit, N_geom)) {
      return false;
    }
  }
  return true;
}

/* Continuous shadow opacity (0.0 = transparent, 1.0 = solid) for shadow rays.
 * Respects Material.use_transparent_shadow (bit 4: opaque_shadow), explicit Math Greater/Less
 * Than binary cutoff (bit 5: binary_cutoff), Decal Projector Alpha Clip cutouts, and continuous
 * Principled/Mix Alpha so semi-transparent materials (including Alpha < 0.5) cast accurate
 * attenuated shadows instead of disappearing below 0.5. */
float rt_candidate_shadow_alpha(const RTSceneBuffers &bufs,
                                int inst_id,
                                int prim_id,
                                float2 bary,
                                float3 ray_origin,
                                float3 ray_dir,
                                float cand_t)
{
  const RTInstanceData inst = bufs.rt_instances[max(inst_id, 0)];
  const uint tri_offset = inst.offsets.x;
  const uint tri_count = inst.offsets.y;
  const uint mat_offset = inst.offsets.z;
  const uint mat_count = inst.offsets.w;
  if (mat_count == 0u || tri_count == 0u || prim_id < 0 || uint(prim_id) >= tri_count) {
    return 1.0f;
  }
  const RTTriangleData td = bufs.rt_triangles[tri_offset + uint(prim_id)];
  const uint mat_slot = min(td.packed_normals_mat.w, mat_count - 1u);
  const RTMaterialData md = bufs.rt_materials[mat_offset + mat_slot];
  const int aflags = int(md.alpha_params.w + 0.5f);

  float alpha = 1.0f;
  if ((aflags & 16) == 0) {
    const int alpha_tex_id = int(md.alpha_params.x);
    if (alpha_tex_id < 0) {
      alpha = clamp(md.alpha_params.z, 0.0f, 1.0f);
      if ((aflags & 32) != 0) {
        alpha = (alpha >= md.alpha_params.y) ? 1.0f : 0.0f;
      }
    }
    else {
      const float w1 = bary.x;
      const float w2 = bary.y;
      const float w0 = max(1.0f - w1 - w2, 0.0f);
      float a;
      if ((int(md.triplanar_params0.x + 0.5f) & 1) != 0) {
        const float3 P_hit = ray_origin + ray_dir * cand_t;
        float3x3 nmat = float3x3(inst.normal_to_world[0].xyz,
                                 inst.normal_to_world[1].xyz,
                                 inst.normal_to_world[2].xyz);
        float3 N_ws = safe_normalize(nmat * td.geom_normal_uv2.xyz);
        RTTriplanarSetup tp = rt_triplanar_setup(
            md, inst, P_hit, N_ws, td.geom_normal_uv2.xyz, 0.0f);
        a = sample_channel(rt_triplanar_sample_color(tp, alpha_tex_id, 0.0f), aflags & 3);
      }
      else {
        float2 uv0 = unpackHalf2x16(td.packed_uv01_tangent.x);
        float2 uv1 = unpackHalf2x16(td.packed_uv01_tangent.y);
        float2 uv2 = unpackHalf2x16(floatBitsToUint(td.geom_normal_uv2.w));
        float2 raw_uv = uv0 * w0 + uv1 * w1 + uv2 * w2;
        const int map_types = int(md.normal_params.w + 0.5f);
        float2 hit_uv = rt_apply_uv_mapping(
            raw_uv, md.uv_transform_alpha, md.uv_rot_alpha.xy, (map_types >> 4) & 3);
        a = sample_channel(du_bindless_sample(alpha_tex_id, hit_uv, 0.0f), aflags & 3);
      }
      if ((aflags & 4) != 0) {
        a = 1.0f - a;
      }
      if ((aflags & 32) != 0) {
        alpha = (a >= md.alpha_params.y) ? 1.0f : 0.0f;
      }
      else {
        alpha = clamp(a * md.alpha_params.z, 0.0f, 1.0f);
      }
    }
  }
  if (alpha <= 1e-4f) {
    return 0.0f;
  }
  /* Evaluate active Decal Projector Alpha Clip cutouts (skip if material disables decals). */
  if (bufs.rt_decals[0].counts_head.y >= 0 && (inst.decal_meta.z & 1u) != 0u && (aflags & 8) == 0) {
    const float3 P_hit = ray_origin + ray_dir * cand_t;
    float3x3 nmat = float3x3(
        inst.normal_to_world[0].xyz, inst.normal_to_world[1].xyz, inst.normal_to_world[2].xyz);
    float3 N_geom = safe_normalize(nmat * td.geom_normal_uv2.xyz);
    if (dot(N_geom, -ray_dir) < 0.0f) {
      N_geom = -N_geom;
    }
    if (rt_decal_cutout_should_discard(bufs, inst, P_hit, N_geom)) {
      return 0.0f;
    }
  }
  return alpha;
}

float rt_trace_shadow_transmittance(const accelerationStructure tlas,
                                    const RTSceneBuffers &rt_bufs,
                                    uint ray_flags,
                                    float3 orig,
                                    float t_min,
                                    float3 dir,
                                    float t_max)
{
#ifdef GPU_EXT_RAY_QUERY
  if (t_max <= t_min) {
    return 1.0f;
  }
  rayQuery sq;
  rayQueryInitialize(sq, tlas, ray_flags, 1u, orig, t_min, dir, t_max);
  float transmittance = 1.0f;
  int alpha_skips = 0;
  while (rayQueryProceed(sq)) {
    if (rayQueryGetIntersectionType(sq, false) == gpu_RayQueryCandidateIntersectionTriangle) {
      float alpha = rt_candidate_shadow_alpha(rt_bufs,
                                              rayQueryGetIntersectionInstanceId(sq, false),
                                              rayQueryGetIntersectionPrimitiveIndex(sq, false),
                                              rayQueryGetIntersectionBarycentrics(sq, false),
                                              orig,
                                              dir,
                                              rayQueryGetIntersectionT(sq, false));
      if (alpha >= 0.995f) {
        rayQueryConfirmIntersection(sq);
        rayQueryTerminate(sq);
        return 0.0f;
      }
      if (alpha > 1e-4f) {
        transmittance *= (1.0f - alpha);
        if (transmittance <= 0.005f) {
          rayQueryConfirmIntersection(sq);
          rayQueryTerminate(sq);
          return 0.0f;
        }
      }
      if (++alpha_skips >= 32) {
        break;
      }
    }
  }
  if (rayQueryGetIntersectionType(sq, true) != gpu_RayQueryCommittedIntersectionNone) {
    return 0.0f;
  }
  return transmittance;
#else
  return 1.0f;
#endif
}

void rt_eval_single_light_split(const accelerationStructure tlas,
                                const RTSceneBuffers &rt_bufs,
                                const LightData &l,
                                const bool is_sun,
                                const RTHitSurface &surf,
                                float3 P_orig,
                                float3 V_to_cam,
                                float bias,
                                float max_dist,
                                float3 &r_diff_lit,
                                float3 &r_spec_lit)
{
  r_diff_lit = float3(0.0f);
  r_spec_lit = float3(0.0f);
  const bool is_area = !is_sun && is_area_light(l.type);
  const LightVector lv = is_area ? LightVector::get_shape_closest(l, false, surf.P) :
                                   LightVector::get(l, is_sun, surf.P);
  if (dot(surf.N_geom, lv.L) <= 0.0f || dot(surf.N_shade, lv.L) <= 0.0f) {
    return;
  }

  /* Use point_power (exact irradiance/intensity) * light_point_light (1/d^2 + area cos)
   * instead of LTC shape_power (~18,000x for SUN). */
  float base_atten = light_attenuation_surface(l, is_sun, lv) *
                     light_point_light(l, is_sun, lv) * l.point_power;
  float diff_atten = base_atten * l.power_factor.x;
  float spec_atten = base_atten * l.power_factor.y;
  if (max(diff_atten, spec_atten) < 1e-5f) {
    return;
  }

  float3 diff_brdf;
  float3 spec_brdf;
  rt_eval_ggx_split(
      surf.N_shade, V_to_cam, lv.L, surf.albedo, surf.roughness, surf.metallic, diff_brdf, spec_brdf);
  const float3 cand_diff = l.color * (diff_brdf * diff_atten);
  const float3 cand_spec = l.color * (spec_brdf * spec_atten);
  if (max(max(cand_diff.x, cand_diff.y), cand_diff.z) < 1e-5f &&
      max(max(cand_spec.x, cand_spec.y), cand_spec.z) < 1e-5f)
  {
    return;
  }

  float shadow_vis = 1.0f;
#ifdef GPU_EXT_RAY_QUERY
  if (l.tilemap_index != LIGHT_NO_SHADOW) {
    const uint shadow_flags = gpu_RayFlagsTerminateOnFirstHit;
    float t_max = is_sun ? max_dist : max(lv.dist - bias * 2.0f, bias);
    const float shadow_t_min = min(bias * 0.15f, 1e-4f);
    shadow_vis = rt_trace_shadow_transmittance(
        tlas, rt_bufs, shadow_flags, P_orig, shadow_t_min, lv.L, t_max);
    if (shadow_vis <= 1e-4f) {
      return;
    }
  }
#endif

  r_diff_lit = cand_diff * shadow_vis;
  r_spec_lit = cand_spec * shadow_vis;
}

void rt_eval_emissive_tri_direct(const accelerationStructure tlas,
                                 const RTSceneBuffers &rt_bufs,
                                 const RTEmissiveTriBuffer &et_buf,
                                 int em_count,
                                 int em_samples,
                                 const RTHitSurface &surf,
                                 float3 P_orig,
                                 float3 V_to_cam,
                                 float eff_bias,
                                 float max_dist,
                                 float em_scale,
                                 float clamp_val,
                                 uint ray_flags,
                                 bool eval_diff,
                                 bool eval_spec,
                                 int2 rng_tc,
                                 int rng_seed,
                                 float3 &r_diff,
                                 float3 &r_spec)
{
  r_diff = float3(0.0f);
  r_spec = float3(0.0f);
  if (em_count <= 0 || em_scale <= 0.0f || (!eval_diff && !eval_spec)) {
    return;
  }
  const int num_samples = clamp(em_samples, 1, 4);
  const float t_min = eff_bias * 0.25f;
  const uint shadow_flags = ray_flags | gpu_RayFlagsTerminateOnFirstHit;
  float3 diff_acc = float3(0.0f);
  float3 spec_acc = float3(0.0f);

  for (int s = 0; s < num_samples; s++) {
    float2 u_sel = rt_hash2_pcg(rng_tc, rng_seed + s * 53 + 19);
    float2 u_tri = rt_hash2_pcg(rng_tc, rng_seed + s * 67 + 37);
    int idx = rt_pick_emissive_tri(et_buf, em_count, u_sel.x);
    const RTEmissiveTriData tri = et_buf.rt_emissive_tris[idx];
    float su = sqrt(clamp(u_tri.x, 0.0f, 1.0f));
    float b1 = 1.0f - su;
    float b2 = u_tri.y * su;

    float3 Lp = tri.v0_area.xyz + tri.e1_cdf.xyz * b1 + tri.e2_weight.xyz * b2;
    float3 to_l = Lp - P_orig;
    float dist = length(to_l);
    if (dist <= eff_bias * 4.0f || dist > max_dist) {
      continue;
    }
    float3 L = to_l / dist;
    if (dot(surf.N_geom, L) <= 1e-4f) {
      continue;
    }
    float3 tri_n = safe_normalize(cross(tri.e1_cdf.xyz, tri.e2_weight.xyz));
    bool single_sided = (tri.uv_flags.w & RT_EMISSIVE_FLAG_SINGLE_SIDED) != 0u;
    float cos_light = single_sided ? dot(tri_n, -L) : abs(dot(tri_n, -L));
    if (cos_light <= 1e-3f) {
      continue;
    }

    float3 em_rgb = max(tri.emission_tex.rgb, float3(0.0f));
    const uint em_str_enc = (tri.uv_flags.w >> 8u) & 0xFFFFu;
    if (tri.emission_tex.w >= -0.5f || em_str_enc != 0u) {
      float2 uv0 = unpackHalf2x16(tri.uv_flags.x);
      float2 uv1 = unpackHalf2x16(tri.uv_flags.y);
      float2 uv2 = unpackHalf2x16(tri.uv_flags.z);
      float2 tri_uv = uv0 * (1.0f - b1 - b2) + uv1 * b1 + uv2 * b2;
      if (tri.emission_tex.w >= -0.5f) {
        int em_tex_id = int(tri.emission_tex.w + 0.5f);
        em_rgb *= max(du_bindless_sample(em_tex_id, tri_uv, 0.0f).rgb, float3(0.0f));
      }
      if (em_str_enc != 0u) {
        int em_str_tex_id = int(em_str_enc) - 1;
        uint em_sf = (tri.uv_flags.w >> 1u) & 15u;
        float4 es = du_bindless_sample(em_str_tex_id, tri_uv, 0.0f);
        float em_mask;
        if ((em_sf & 8u) != 0u) {
          em_mask = dot(es.rgb, float3(0.2126f, 0.7152f, 0.0722f));
        }
        else {
          uint ch = em_sf & 3u;
          em_mask = (ch == 0u) ? es.r : ((ch == 1u) ? es.g : ((ch == 2u) ? es.b : es.a));
        }
        if ((em_sf & 4u) != 0u) {
          em_mask = 1.0f - em_mask;
        }
        em_rgb *= max(em_mask, 0.0f);
      }
    }
    if (max(max(em_rgb.r, em_rgb.g), em_rgb.b) <= 1e-5f) {
      continue;
    }

    float shadow_vis = 1.0f;
#ifdef GPU_EXT_RAY_QUERY
    float t_max = max(dist - max(eff_bias * 2.5f, dist * 0.004f), t_min);
    if (t_max > t_min) {
      shadow_vis = rt_trace_shadow_transmittance(tlas, rt_bufs, shadow_flags, P_orig, t_min, L, t_max);
      if (shadow_vis <= 1e-4f) {
        continue;
      }
    }
#endif

    float geom = cos_light / max(dist * dist, 0.01f);
    float3 rad = em_rgb * (em_scale * geom * shadow_vis);
    float pdf_area = max(tri.e2_weight.w, 1e-7f) / max(tri.v0_area.w, 1e-6f);
    float inv_pdf = 1.0f / pdf_area;

    if (eval_diff) {
      float3 cd = rad * (max(dot(surf.N_shade, L), 0.0f) * (1.0f / 3.14159265f)) * inv_pdf;
      float md = max(max(cd.r, cd.g), cd.b);
      if (!any(isnan(cd)) && !any(isinf(cd))) {
        if (clamp_val > 0.0f && md > clamp_val) {
          cd *= clamp_val / md;
        }
        diff_acc += max(cd, float3(0.0f));
      }
    }
    if (eval_spec) {
      float3 cs = rad *
                  rt_ggx_emissive_spec(surf.N_shade,
                                       V_to_cam,
                                       L,
                                       surf.roughness,
                                       tri.v0_area.w,
                                       cos_light,
                                       dist) *
                  inv_pdf;
      float ms = max(max(cs.r, cs.g), cs.b);
      if (!any(isnan(cs)) && !any(isinf(cs))) {
        if (clamp_val > 0.0f && ms > clamp_val) {
          cs *= clamp_val / ms;
        }
        spec_acc += max(cs, float3(0.0f));
      }
    }
  }

  float inv_n = 1.0f / float(num_samples);
  r_diff = diff_acc * inv_n;
  r_spec = spec_acc * inv_n;
}

float3 rt_eval_hit_lights_ext(const accelerationStructure tlas,
                              const RTSceneBuffers &rt_bufs,
                              const LightRenderData &lights,
                              const LightprobeSphereRenderData &spheres,
                              const LightprobeVolumeRenderData &volumes,
                              const RTHitSurface &surf,
                              float3 V_to_cam,
                              float bias,
                              float max_dist,
                              float gi_clamp,
                              float ambient_dimmer,
                              bool include_metallic_bounce,
                              bool include_sky_specular,
                              float ao_vis,
                              float ao_direct_str,
                              float ao_spec_str,
                              bool has_gi_override,
                              float3 gi_override_rad,
                              bool has_rtdi_diff,
                              float3 rtdi_diff_rad,
                              float direct_scale,
                              float3 extra_direct_diff,
                              float3 extra_direct_spec,
                              float cloud_sun_vis)
{
  /* Strictly unexposed linear physical radiance. */
  float3 bounce_lit = float3(0.0f);
  const float3 P_orig = surf.P + surf.N_geom * bias + V_to_cam * (bias * 0.30f);

  const float ao_v = clamp(ao_vis, 0.0f, 1.0f);
  const float3 safe_alb = clamp(surf.albedo, float3(0.0f), float3(1.0f));
  float3 ao_a = 2.0404f * safe_alb - 0.3324f;
  float3 ao_b = -4.7951f * safe_alb + 0.6417f;
  float3 ao_c = 2.7552f * safe_alb + 0.6903f;
  float3 diff_ao = max(float3(ao_v), ((ao_v * ao_a + ao_b) * ao_v + ao_c) * ao_v);

  /* 1. Ambient / RTGI irradiance (falls back to baked Light Probe Volume SH when RTGI absent). */
  const float amb_scale = max(ambient_dimmer, 0.0f);
  const bool need_vol_sh = (amb_scale > 1e-5f) && (!has_gi_override || include_sky_specular);
  SphericalHarmonicL1<float4> hit_vol_sh;
  if (need_vol_sh) {
    hit_vol_sh = volumes.sample_probe_no_dithered(surf.P, V_to_cam, surf.N_geom);
    if (gi_clamp > 0.0f) {
      hit_vol_sh = spherical_harmonics::clamp_energy(hit_vol_sh, gi_clamp);
    }
  }
  float3 diff_amb = has_gi_override ? gi_override_rad :
                                      (need_vol_sh ?
                                           (max(hit_vol_sh.evaluate_lambert(surf.N_shade).rgb,
                                                float3(0.0f)) *
                                            amb_scale) :
                                           float3(0.0f));
  diff_amb = (any(isnan(diff_amb)) || any(isinf(diff_amb))) ? float3(0.0f) : (diff_amb * diff_ao);

  float3 diff_k = float3(1.0f - surf.metallic);
  float3 F_hit = mix(float3(0.04f), surf.albedo, surf.metallic);
  if (include_sky_specular) {
    /* Roughness-attenuated Schlick Fresnel environment reflection on final bounce so reflected
     * metals (chrome spheres/guns/trim) and glossy surfaces do not collapse into dark matte grey. */
    float NdotV_hit = clamp(dot(surf.N_shade, V_to_cam), 0.0f, 1.0f);
    float3 F0_hit = mix(float3(0.04f), surf.albedo, surf.metallic);
    F_hit = F0_hit + (max(float3(1.0f - surf.roughness), F0_hit) - F0_hit) *
                         pow(1.0f - NdotV_hit, 5.0f);
    if (amb_scale > 1e-5f) {
      float3 R_hit = reflect(-V_to_cam, surf.N_shade);
      float3 sky_spec = rt_sample_probe_env(spheres, hit_vol_sh, surf.P, R_hit, surf.roughness) *
                        amb_scale;
      if (ao_spec_str > 0.0f) {
        float spec_ao = clamp(
            pow(max(NdotV_hit + ao_v, 0.0f), exp2(-16.0f * surf.roughness - 1.0f)) - 1.0f + ao_v,
            0.0f,
            1.0f);
        sky_spec *= mix(1.0f, spec_ao, ao_spec_str);
      }
      bounce_lit += sky_spec * F_hit;
    }
    diff_k = (float3(1.0f) - F_hit) * (1.0f - surf.metallic);
  }
  float3 eff_diff_albedo = surf.albedo * diff_k;
  if (include_metallic_bounce && !include_sky_specular) {
    /* HDRP metallic bounce interaction: rough/colored metals contribute tinted indirect energy. */
    eff_diff_albedo += surf.albedo * surf.metallic * mix(0.35f, 1.0f, surf.roughness) * 0.5f;
  }
  bounce_lit += diff_amb * eff_diff_albedo;

  const float3 direct_ao_fac = mix(float3(1.0f), diff_ao, clamp(ao_direct_str, 0.0f, 1.0f));
  const float dir_s = max(direct_scale, 0.0f);

  /* Reuse screen-space RTDI diffuse irradiance when available; otherwise add extra emissive
   * triangle direct lighting traced for this hit. */
  if (has_rtdi_diff) {
    bounce_lit += max(rtdi_diff_rad, float3(0.0f)) * eff_diff_albedo * direct_ao_fac;
  }
  else {
    bounce_lit += max(extra_direct_diff, float3(0.0f)) * eff_diff_albedo * direct_ao_fac;
  }
  if (include_sky_specular) {
    bounce_lit += max(extra_direct_spec, float3(0.0f)) * F_hit;
  }

  /* 2. Evaluate ALL directional SUN lights first so >=64 local lights never drop the sun! */
  const LightCullingData &cull = lights.light_cull_buf;
  for (uint i = cull.local_lights_len; i < cull.items_count; i++) {
    float3 ld, ls;
    rt_eval_single_light_split(
        tlas, rt_bufs, lights.light_buf[i], true, surf, P_orig, V_to_cam, bias, max_dist, ld, ls);
    /* Suppress mirror-angle specular fireflies on diffuse GI hits while keeping full specular for
     * RTR reflection hits (include_sky_specular == true). */
    float3 ls_eff = include_sky_specular ? ls : min(ls, ld * 0.5f + float3(0.25f));
    float cs_vis = clamp(cloud_sun_vis, 0.0f, 1.0f);
    bounce_lit += has_rtdi_diff ? (ls_eff * (dir_s * cs_vis)) :
                                  ((ld * direct_ao_fac + ls_eff) * (dir_s * cs_vis));
  }

  /* 3. Evaluate local lights (capped at 64 for bounded RT hit-shading cost). */
  const uint local_count = min(cull.visible_count, 64u);
  for (uint i = 0u; i < local_count; i++) {
    float3 ld, ls;
    rt_eval_single_light_split(
        tlas, rt_bufs, lights.light_buf[i], false, surf, P_orig, V_to_cam, bias, max_dist, ld, ls);
    float3 ls_eff = include_sky_specular ? ls : min(ls, ld * 0.5f + float3(0.25f));
    bounce_lit += has_rtdi_diff ? (ls_eff * dir_s) : ((ld * direct_ao_fac + ls_eff) * dir_s);
  }

  /* Clamp bounce fireflies ONLY so emissive shader Strength scales linearly without hitting
   * gi_clamp (keep a high NaN/Inf safety ceiling for emission). */
  float max_b = max(max(bounce_lit.r, bounce_lit.g), bounce_lit.b);
  if (max_b > gi_clamp && gi_clamp > 0.0f) {
    bounce_lit *= gi_clamp / max_b;
  }
  float3 em = (any(isnan(surf.emission)) || any(isinf(surf.emission))) ?
                  float3(0.0f) :
                  max(surf.emission, float3(0.0f));
  const float em_cap = max(gi_clamp * 32.0f, 1000.0f);
  float max_e = max(max(em.r, em.g), em.b);
  if (max_e > em_cap) {
    em *= em_cap / max_e;
  }
  float3 total = bounce_lit + em;
  return any(isnan(total)) || any(isinf(total)) ? float3(0.0f) : max(total, float3(0.0f));
}

float3 rt_eval_hit_lights(const accelerationStructure tlas,
                          const RTSceneBuffers &rt_bufs,
                          const LightRenderData &lights,
                          const LightprobeSphereRenderData &spheres,
                          const LightprobeVolumeRenderData &volumes,
                          const RTHitSurface &surf,
                          float3 V_to_cam,
                          float bias,
                          float max_dist,
                          float gi_clamp,
                          float ambient_dimmer,
                          bool include_metallic_bounce,
                          bool include_sky_specular,
                          float cloud_sun_vis)
{
  return rt_eval_hit_lights_ext(tlas,
                                rt_bufs,
                                lights,
                                spheres,
                                volumes,
                                surf,
                                V_to_cam,
                                bias,
                                max_dist,
                                gi_clamp,
                                ambient_dimmer,
                                include_metallic_bounce,
                                include_sky_specular,
                                1.0f,
                                0.0f,
                                0.0f,
                                false,
                                float3(0.0f),
                                false,
                                float3(0.0f),
                                1.0f,
                                float3(0.0f),
                                float3(0.0f),
                                cloud_sun_vis);
}

/* Exact ray-vs-light intersection for glossy/mirror RTR primary rays so analytic LTC glare
 * never leaks through closer occluders (e.g., characters standing under an AREA light). */
bool rt_intersect_lights(const LightRenderData &lights,
                         float3 orig,
                         float3 dir,
                         bool hit_geom,
                         float geom_hit_t,
                         float &r_light_t,
                         float3 &r_light_rad)
{
  const LightCullingData &cull = lights.light_cull_buf;
  float best_t = hit_geom ? geom_hit_t : 1e30f;
  bool found = false;
  float3 best_rad = float3(0.0f);

  /* 1. Local lights (AREA rect/ellipse, POINT/SPOT sphere/disk). */
  const uint local_count = min(cull.visible_count, 64u);
  for (uint i = 0u; i < local_count; i++) {
    const LightData l = lights.light_buf[i];
    if (l.power_factor.y <= 0.0f || l.shape_power <= 0.0f) {
      continue;
    }
    if (is_area_light(l.type)) {
      float denom = dot(dir, l.z_axis());
      if (denom <= 1e-6f) {
        continue;
      }
      float t = dot(l.position() - orig, l.z_axis()) / denom;
      if (t <= 0.0f || t >= best_t) {
        continue;
      }
      float3 hp = orig + dir * t - l.position();
      float2 half_sz = max(l.area.size, float2(1e-5f));
      float2 lp = float2(dot(hp, l.x_axis()), dot(hp, l.y_axis())) / half_sz;
      bool inside = (l.type == LIGHT_ELLIPSE) ? (dot(lp, lp) <= 1.0f) :
                                                (abs(lp.x) <= 1.0f && abs(lp.y) <= 1.0f);
      if (inside) {
        best_t = t;
        best_rad = l.color * (l.shape_power * l.power_factor.y);
        found = true;
      }
    }
    else if (is_point_light(l.type)) {
      float r = max(l.local.local.shape_radius, 0.001f);
      float3 oc = orig - l.position();
      float b = dot(oc, dir);
      float c = dot(oc, oc) - r * r;
      float h = b * b - c;
      if (h < 0.0f) {
        continue;
      }
      float t = -b - sqrt(h);
      if (t <= 0.0f) {
        t = -b + sqrt(h);
      }
      if (t <= 0.0f || t >= best_t) {
        continue;
      }
      float atten = l.power_factor.y;
      if (is_spot_light(l.type)) {
        atten *= light_spot_attenuation(l, dir);
      }
      if (atten > 0.0f) {
        best_t = t;
        best_rad = l.color * (l.shape_power * atten);
        found = true;
      }
    }
  }

  /* 2. Directional SUN disks only when no geometry or closer local light blocked the ray. */
  if (!hit_geom && !found) {
    for (uint i = cull.local_lights_len; i < cull.items_count; i++) {
      const LightData l = lights.light_buf[i];
      if (l.power_factor.y <= 0.0f || l.shape_power <= 0.0f) {
        continue;
      }
      float sun_cos = cos_from_tan(l.sun.shape_radius);
      if (dot(dir, l.sun.direction) >= sun_cos) {
        best_t = 1e6f;
        best_rad = l.color * (l.shape_power * l.power_factor.y);
        found = true;
        break;
      }
    }
  }

  if (found) {
    r_light_t = best_t;
    r_light_rad = any(isnan(best_rad)) || any(isinf(best_rad)) ? float3(0.0f) :
                                                                 max(best_rad, float3(0.0f));
  }
  return found;
}

/* -------------------------------------------------------------------- */
/* Shared SVGF (Spatiotemporal Variance-Guided Filtering) Utilities     */
/* -------------------------------------------------------------------- */

float svgf_luma(float3 c)
{
  return dot(max(c, float3(0.0f)), float3(0.2126729f, 0.7151522f, 0.0721750f));
}

/* NaN-safe & denormal-safe 2x15-bit octahedral normal packed into a normal finite float32. */
float svgf_pack_normal_f32(float3 n_in)
{
  float2 e = oct_encode_f2(n_in);
  uint ux = uint(clamp(round((e.x * 0.5f + 0.5f) * 30000.0f), 0.0f, 30000.0f));
  uint uy = uint(clamp(round((e.y * 0.5f + 0.5f) * 30000.0f), 0.0f, 30000.0f));
  return uintBitsToFloat(0x40000000u | ux | (uy << 15u));
}

float3 svgf_unpack_normal_f32(float packed_f)
{
  uint bits = floatBitsToUint(packed_f);
  if ((bits & 0x40000000u) == 0u) {
    return float3(0.0f, 0.0f, 1.0f);
  }
  float ex = (float(bits & 0x7FFFu) * (1.0f / 30000.0f)) * 2.0f - 1.0f;
  float ey = (float((bits >> 15u) & 0x7FFFu) * (1.0f / 30000.0f)) * 2.0f - 1.0f;
  return oct_to_dir(clamp(float2(ex, ey), float2(-1.0f), float2(1.0f)));
}

bool svgf_is_sky_zn(float2 zn)
{
  return (floatBitsToUint(zn.y) & 0x40000000u) == 0u;
}

float4 svgf_pack_depth_normal(float lin_z, float3 N_geom)
{
  return float4(lin_z, svgf_pack_normal_f32(N_geom), 0.0f, 0.0f);
}

/* Pack RTDI diffuse normal (2x12b), specular normal (2x12b), and roughness (10b) into RG32F. */
float4 svgf_pack_rtdi_guide(float3 Nd, float3 Ns, float rough)
{
  float2 ed = oct_encode_f2(Nd);
  float2 es = oct_encode_f2(Ns);
  uint uxd = uint(clamp(round((ed.x * 0.5f + 0.5f) * 4095.0f), 0.0f, 4095.0f));
  uint uyd = uint(clamp(round((ed.y * 0.5f + 0.5f) * 4095.0f), 0.0f, 4095.0f));
  uint uxs = uint(clamp(round((es.x * 0.5f + 0.5f) * 4095.0f), 0.0f, 4095.0f));
  uint uys = uint(clamp(round((es.y * 0.5f + 0.5f) * 4095.0f), 0.0f, 4095.0f));
  uint qr = uint(clamp(round(clamp(rough, 0.0f, 1.0f) * 900.0f), 0.0f, 900.0f));
  uint b0 = 0x40000000u | uxd | (uyd << 12u) | ((qr >> 5u) << 24u);
  uint b1 = 0x40000000u | uxs | (uys << 12u) | ((qr & 31u) << 24u);
  return float4(uintBitsToFloat(b0), uintBitsToFloat(b1), 0.0f, 0.0f);
}

void svgf_unpack_rtdi_guide(
    float2 g, float3 fallback_N, float3 &r_Nd, float3 &r_Ns, float &r_rough)
{
  uint b0 = floatBitsToUint(g.x);
  uint b1 = floatBitsToUint(g.y);
  if ((b0 & 0x40000000u) == 0u || (b1 & 0x40000000u) == 0u) {
    r_Nd = fallback_N;
    r_Ns = fallback_N;
    r_rough = 0.5f;
    return;
  }
  float2 ed = float2(float(b0 & 0xFFFu), float((b0 >> 12u) & 0xFFFu)) * (2.0f / 4095.0f) - 1.0f;
  float2 es = float2(float(b1 & 0xFFFu), float((b1 >> 12u) & 0xFFFu)) * (2.0f / 4095.0f) - 1.0f;
  uint qr = (((b0 >> 24u) & 31u) << 5u) | ((b1 >> 24u) & 31u);
  r_Nd = oct_to_dir(ed);
  r_Ns = oct_to_dir(es);
  r_rough = clamp(float(qr) * (1.0f / 900.0f), 0.02f, 1.0f);
}

bool svgf_reproj_consistent(float2 prev_zn,
                            float cur_z,
                            float3 cur_N,
                            float rel_z_thresh,
                            float n_dot_thresh)
{
  if (svgf_is_sky_zn(prev_zn) || cur_z <= 0.0f) {
    return false;
  }
  if (abs(prev_zn.x - cur_z) / max(cur_z, 0.05f) >= rel_z_thresh) {
    return false;
  }
  float3 prev_N = svgf_unpack_normal_f32(prev_zn.y);
  if (dot(cur_N, prev_N) < n_dot_thresh) {
    return false;
  }
  return true;
}

/* Min-side screen-space linear depth gradient: tracks sloped floors/walls cleanly without
 * blowing up across object silhouettes. */
float2 svgf_depth_grad(float lin_z, float z_xp, float z_xm, float z_yp, float z_ym)
{
  return float2(min(abs(z_xp - lin_z), abs(lin_z - z_xm)),
                min(abs(z_yp - lin_z), abs(lin_z - z_ym)));
}

/* Plane-aware SVGF depth edge-stopping weight. */
float svgf_weight_depth(float lin_z, float sample_z, int2 off, float2 grad_z, float phi_z)
{
  float expected_dz = abs(float(off.x)) * grad_z.x + abs(float(off.y)) * grad_z.y;
  float denom = max(phi_z * expected_dz, 0.0f) + max(lin_z * 0.012f, 1e-4f);
  return exp(-abs(sample_z - lin_z) / denom);
}

/* SVGF normal edge-stopping weight. */
float svgf_weight_normal(float3 N0, float3 sN, float phi_n)
{
  return pow(max(dot(N0, sN), 0.0f), phi_n);
}

/* Variance-guided SVGF luminance edge-stopping weight. */
float svgf_weight_luma(float l0, float ls, float filtered_var, float phi_l)
{
  float sigma = sqrt(max(filtered_var, 0.0f));
  return exp(-abs(l0 - ls) / max(phi_l * sigma + 1e-4f, 1e-4f));
}

}  // namespace eevee::rt_common