/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Performance Volumetric Light & Local Volumetric Fog BSL compute shaders for EEVEE:
 * - Ported from Du's Unity 6 HDRP PerformanceVolumetricLight.hlsl + PerformanceLocalVolumetricFog
 * - Supports Sun (God Rays), Point, Spot (Cone / Box / Pyramid), and Area (Rect / Disk / Ellipse)
 * - Full EEVEE Virtual Shadow Map (VSM) evaluation + mid-air tilemap usage tagging pass
 * - Full Local Volumetric Fog Beer-Lambert transmittance + 3D noise + Sun & Local light scattering
 */

#pragma once

#include "draw_view.bsl.hh"
#include "eevee_defines.hh"
#include "eevee_hiz.bsl.hh"
#include "eevee_light_iter.bsl.hh"
#include "eevee_light_lib.bsl.hh"
#include "eevee_light_shared.hh"
#include "eevee_perf_volumetric_shared.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "eevee_shadow.bsl.hh"
#include "eevee_shadow_tag_usage.bsl.hh"
#include "gpu_shader_math_vector_safe.bsl.hh"
#include "gpu_shader_utildefines.bsl.hh"

namespace eevee::perf_volumetric {

struct ResolveResources {
  [[uniform(4)]] const PerfVolumetricData &pv;
  [[resource_table]] LightRenderData light_data;
  [[resource_table]] ShadowRenderData shadow_data;
  [[sampler(0)]] sampler2DDepth depth_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_half_img;
};

struct CompositeResources {
  [[uniform(4)]] const PerfVolumetricData &pv;
  [[sampler(1)]] sampler2DDepth depth_tx;
  [[sampler(2)]] sampler2D half_tx;
  [[image(0, read_write, SFLOAT_16_16_16_16)]] image2D color_img;
};

struct TagResources {
  [[uniform(4)]] const PerfVolumetricData &pv;
  [[resource_table]] const HiZ &hiz;
};

struct PerfLight {
  float3 pos_ws;
  float range;
  float3 dir_ws;
  float intensity;
  float3 color;
  int light_type;
  float param_a;
  float param_b;
  float anisotropy;
  float depth_softness;
  float noise_strength;
  float noise_scale;
  float noise_speed;
  int sample_count;
  float fade_distance;
  float shadow_dimmer;
  bool shadows_enabled;
  uint resource_id;
  float3 right_ws;
  int spot_shape;
  float3 up_ws;
  float half_h0;
};

struct PerfFog {
  float3 center_ws;
  int shape;
  float3 right_ws;
  float3 forward_ws;
  float3 up_ws;
  float3 half_size;
  float3 albedo;
  float density;
  float blend_distance;
  float height_falloff;
  float depth_softness;
  float ambient_intensity;
  float noise_strength;
  float noise_scale;
  float noise_speed;
  int sample_count;
  float sun_intensity;
  float anisotropy;
  float shadow_dimmer;
  float local_light_intensity;
};

PerfLight unpack_perf_light(const PerfVolumetricData &pv, int idx)
{
  const int b = idx * PV_VECS_PER_LIGHT;
  const float4 v0 = pv.light_params[b + 0];
  const float4 v1 = pv.light_params[b + 1];
  const float4 v2 = pv.light_params[b + 2];
  const float4 v3 = pv.light_params[b + 3];
  const float4 v4 = pv.light_params[b + 4];
  const float4 v5 = pv.light_params[b + 5];
  const float4 v6 = pv.light_params[b + 6];
  const float4 v7 = pv.light_params[b + 7];

  PerfLight l;
  l.pos_ws = v0.xyz;
  l.range = v0.w;
  l.dir_ws = v1.xyz;
  l.intensity = v1.w;
  l.color = v2.xyz;
  l.light_type = int(v2.w + 0.5f);
  l.param_a = v3.x;
  l.param_b = v3.y;
  l.anisotropy = v3.z;
  l.depth_softness = v3.w;
  l.noise_strength = v4.x;
  l.noise_scale = v4.y;
  l.noise_speed = v4.z;
  l.sample_count = int(v4.w + 0.5f);
  l.fade_distance = v5.x;
  l.shadow_dimmer = v5.y;
  l.shadows_enabled = v5.z > 0.5f;
  l.resource_id = floatBitsToUint(v5.w);
  l.right_ws = v6.xyz;
  l.spot_shape = int(v6.w + 0.5f);
  l.up_ws = v7.xyz;
  l.half_h0 = v7.w;
  return l;
}

PerfFog unpack_perf_fog(const PerfVolumetricData &pv, int idx)
{
  const int b = idx * PV_VECS_PER_FOG;
  const float4 f0 = pv.fog_params[b + 0];
  const float4 f1 = pv.fog_params[b + 1];
  const float4 f2 = pv.fog_params[b + 2];
  const float4 f3 = pv.fog_params[b + 3];
  const float4 f4 = pv.fog_params[b + 4];
  const float4 f5 = pv.fog_params[b + 5];
  const float4 f6 = pv.fog_params[b + 6];
  const float4 f7 = pv.fog_params[b + 7];

  PerfFog fog;
  fog.center_ws = f0.xyz;
  fog.shape = int(f0.w + 0.5f);
  fog.right_ws = f1.xyz;
  fog.forward_ws = f2.xyz;
  fog.up_ws = f3.xyz;
  fog.half_size = float3(f1.w, f2.w, f3.w);
  fog.albedo = f4.xyz;
  fog.density = f4.w;
  fog.blend_distance = f5.x;
  fog.height_falloff = f5.y;
  fog.depth_softness = f5.z;
  fog.ambient_intensity = f5.w;
  fog.noise_strength = f6.x;
  fog.noise_scale = f6.y;
  fog.noise_speed = f6.z;
  fog.sample_count = max(1, int(f6.w + 0.5f));
  fog.sun_intensity = f7.x;
  fog.anisotropy = f7.y;
  fog.shadow_dimmer = f7.z;
  fog.local_light_intensity = f7.w;
  return fog;
}

float pv_animated_noise(uint2 px, int frame_idx, int seed_idx)
{
  uint h = px.x * 1597334677u ^ px.y * 3812015801u ^ (uint(seed_idx) * 2654435761u);
  h = (h ^ 61u) ^ (h >> 16u);
  h *= 9u;
  h = h ^ (h >> 4u);
  h *= 0x27d4eb2du;
  h = h ^ (h >> 15u);
  uint sh = h + uint(frame_idx) * 2654435769u;
  return float(sh & 0x00FFFFFFu) * (1.0f / 16777216.0f);
}

float pv_stochastic_r2_noise(uint2 px, int frame_idx, int seed_idx)
{
  uint h = px.x * 1597334677u ^ px.y * 3812015801u ^ (uint(seed_idx) * 2654435761u);
  h = (h ^ 61u) ^ (h >> 16u);
  h *= 9u;
  h = h ^ (h >> 4u);
  h *= 0x27d4eb2du;
  h = h ^ (h >> 15u);
  float sj = float(h & 0x00FFFFFFu) * (1.0f / 16777216.0f);
  return fract(float(frame_idx) * 0.7548776662f + sj);
}

float pv_hash13(float3 p3)
{
  p3 = fract(p3 * 0.1031f);
  p3 += dot(p3, float3(p3.z, p3.y, p3.x) + 31.32f);
  return fract((p3.x + p3.y) * p3.z);
}

float pv_noise3d(float3 p)
{
  float3 i = floor(p);
  float3 f = fract(p);
  f = f * f * (3.0f - 2.0f * f);

  float n000 = pv_hash13(i + float3(0.0f, 0.0f, 0.0f));
  float n100 = pv_hash13(i + float3(1.0f, 0.0f, 0.0f));
  float n010 = pv_hash13(i + float3(0.0f, 1.0f, 0.0f));
  float n110 = pv_hash13(i + float3(1.0f, 1.0f, 0.0f));
  float n001 = pv_hash13(i + float3(0.0f, 0.0f, 1.0f));
  float n101 = pv_hash13(i + float3(1.0f, 0.0f, 1.0f));
  float n011 = pv_hash13(i + float3(0.0f, 1.0f, 1.0f));
  float n111 = pv_hash13(i + float3(1.0f, 1.0f, 1.0f));

  return mix(mix(mix(n000, n100, f.x), mix(n010, n110, f.x), f.y),
             mix(mix(n001, n101, f.x), mix(n011, n111, f.x), f.y),
             f.z);
}

float pv_turbulence(float3 pos_ws, float time_sec, float scale, float speed, float strength)
{
  if (strength <= 0.001f) {
    return 1.0f;
  }
  /* Blender Z-up drift (gentle upward dust convection). */
  float3 drift = float3(0.08f, 0.05f, 0.22f) * (time_sec * speed);
  float n = pv_noise3d(pos_ws * scale + drift);
  return mix(1.0f, n * 2.0f, strength);
}

float pv_hg_phase(float cos_theta, float g)
{
  float g2 = g * g;
  float denom = 1.0f + g2 - 2.0f * g * cos_theta;
  return (1.0f / (4.0f * 3.14159265f)) * (1.0f - g2) /
         max(0.0001f, denom * sqrt(max(0.0001f, denom)));
}

/* Locate GPU LightData inside LightCulling's culling_light_buf by unique resource_id. */
bool pv_find_gpu_light(const LightRenderData &lrd,
                       bool is_directional,
                       uint target_res_id,
                       uint &out_idx,
                       LightData &out_ld)
{
  if (target_res_id == 0xFFFFFFFFu) {
    return false;
  }
  if (is_directional) {
    const uint start = lrd.light_cull_buf.local_lights_len;
    const uint end = min(lrd.light_cull_buf.items_count, start + 16u);
    for (uint i = start; i < end; i++) {
      LightData ld = lrd.light_buf[i];
      if (ld.resource_id == target_res_id) {
        out_idx = i;
        out_ld = ld;
        return ld.tilemap_index != LIGHT_NO_SHADOW;
      }
    }
  }
  else {
    const uint count = min(lrd.light_cull_buf.visible_count, 128u);
    for (uint i = 0u; i < count; i++) {
      LightData ld = lrd.light_buf[i];
      if (ld.resource_id == target_res_id) {
        out_idx = i;
        out_ld = ld;
        return ld.tilemap_index != LIGHT_NO_SHADOW;
      }
    }
  }
  return false;
}

float pv_eval_vsm_shadow(ShadowRenderData &srd,
                         bool has_gpu_shadow,
                         bool is_directional,
                         const LightData &ld,
                         float3 P,
                         float dimmer)
{
  if (!has_gpu_shadow || dimmer <= 0.001f) {
    return 1.0f;
  }
  float delta = srd.shadow_sample(is_directional, ld, P);
  /* Note: shadow_sample returns 1e10f when a VSM tile is unallocated; treat >= 1e8f as lit. */
  float vis = (delta > 0.01f && delta < 1e8f) ? 0.0f : 1.0f;
  return mix(1.0f, vis, dimmer);
}

/* -------------------------------------------------------------------- */
/* Exact Ray-Volume Interval Computation (shared by Tagging & Resolve)  */
/* -------------------------------------------------------------------- */

float3 pv_safe_rcp3(float3 v)
{
  float rx = (abs(v.x) < 1e-6f) ? ((v.x < 0.0f) ? -1e6f : 1e6f) : (1.0f / v.x);
  float ry = (abs(v.y) < 1e-6f) ? ((v.y < 0.0f) ? -1e6f : 1e6f) : (1.0f / v.y);
  float rz = (abs(v.z) < 1e-6f) ? ((v.z < 0.0f) ? -1e6f : 1e6f) : (1.0f / v.z);
  return float3(rx, ry, rz);
}

bool pv_light_ray_interval(
    const PerfLight &light, float3 cam_pos, float3 ray_dir, float scene_dist, float &t0, float &t1)
{
  if (light.light_type == PV_LIGHT_SUN) {
    float max_d = (light.fade_distance > 0.0f) ? light.fade_distance : 150.0f;
    t0 = 0.0f;
    t1 = min(scene_dist, max_d);
    return t1 > t0;
  }

  if (light.light_type == PV_LIGHT_POINT) {
    float3 m = cam_pos - light.pos_ws;
    float b = dot(m, ray_dir);
    float c = dot(m, m) - light.range * light.range;
    float disc = b * b - c;
    if (disc < 0.0f) {
      return false;
    }
    float sd = sqrt(disc);
    t0 = max(0.0f, -b - sd);
    t1 = min(scene_dist, -b + sd);
    return t1 > t0;
  }

  if (light.light_type == PV_LIGHT_SPOT) {
    if (light.spot_shape == PV_SPOT_BOX) {
      float3 rel = cam_pos - light.pos_ws;
      float3 ro = float3(
          dot(rel, light.right_ws), dot(rel, light.up_ws), dot(rel, light.dir_ws));
      float3 rd = float3(
          dot(ray_dir, light.right_ws), dot(ray_dir, light.up_ws), dot(ray_dir, light.dir_ws));
      float3 inv_rd = pv_safe_rcp3(rd);
      float3 ta = (float3(-1.0f, -1.0f, 0.0f) - ro) * inv_rd;
      float3 tb = (float3(1.0f, 1.0f, light.range) - ro) * inv_rd;
      float3 tmin3 = min(ta, tb);
      float3 tmax3 = max(ta, tb);
      t0 = max(0.0f, max(max(tmin3.x, tmin3.y), tmin3.z));
      t1 = min(scene_dist, min(min(tmax3.x, tmax3.y), tmax3.z));
      return t1 > t0;
    }

    if (light.spot_shape == PV_SPOT_PYRAMID) {
      float3 m = cam_pos - light.pos_ws;
      float br = light.range * 1.74f;
      float b = dot(m, ray_dir);
      float c = dot(m, m) - br * br;
      float disc = b * b - c;
      if (disc < 0.0f) {
        return false;
      }
      float sd = sqrt(disc);
      t0 = max(0.0f, -b - sd);
      t1 = min(scene_dist, -b + sd);
      if (t0 >= t1) {
        return false;
      }
      float3 ro = float3(dot(m, light.right_ws), dot(m, light.up_ws), dot(m, light.dir_ws));
      float3 rd = float3(
          dot(ray_dir, light.right_ws), dot(ray_dir, light.up_ws), dot(ray_dir, light.dir_ws));
      if (abs(rd.z) > 1e-4f) {
        float ta = -ro.z / rd.z;
        float tb = (light.range - ro.z) / rd.z;
        t0 = max(t0, min(ta, tb));
        t1 = min(t1, max(ta, tb));
      }
      else if (ro.z < 0.0f || ro.z > light.range) {
        return false;
      }
      /* 4 frustum planes: |x| <= z and |y| <= z */
      float dr = rd.z - rd.x, nr = -(ro.z - ro.x);
      if (dr > 1e-5f) {
        t0 = max(t0, nr / dr);
      }
      else if (dr < -1e-5f) {
        t1 = min(t1, nr / dr);
      }
      else if (nr > 0.0f) {
        return false;
      }

      float dl = rd.z + rd.x, nl = -(ro.z + ro.x);
      if (dl > 1e-5f) {
        t0 = max(t0, nl / dl);
      }
      else if (dl < -1e-5f) {
        t1 = min(t1, nl / dl);
      }
      else if (nl > 0.0f) {
        return false;
      }

      float dt = rd.z - rd.y, nt = -(ro.z - ro.y);
      if (dt > 1e-5f) {
        t0 = max(t0, nt / dt);
      }
      else if (dt < -1e-5f) {
        t1 = min(t1, nt / dt);
      }
      else if (nt > 0.0f) {
        return false;
      }

      float db = rd.z + rd.y, nb = -(ro.z + ro.y);
      if (db > 1e-5f) {
        t0 = max(t0, nb / db);
      }
      else if (db < -1e-5f) {
        t1 = min(t1, nb / db);
      }
      else if (nb > 0.0f) {
        return false;
      }

      return t1 > t0;
    }

    /* Spot Cone */
    float3 m = cam_pos - light.pos_ws;
    float b = dot(m, ray_dir);
    float c = dot(m, m) - light.range * light.range;
    float disc = b * b - c;
    if (disc < 0.0f) {
      return false;
    }
    float sd = sqrt(disc);
    t0 = max(0.0f, -b - sd);
    t1 = min(scene_dist, -b + sd);
    if (t0 >= t1) {
      return false;
    }
    float z_cam = dot(m, light.dir_ws);
    float z_ray = dot(ray_dir, light.dir_ws);
    if (abs(z_ray) > 1e-4f) {
      float ta = -z_cam / z_ray;
      float tb = (light.range - z_cam) / z_ray;
      t0 = max(t0, min(ta, tb));
      t1 = min(t1, max(ta, tb));
      if (t0 >= t1) {
        return false;
      }
    }
    else if (z_cam < 0.0f || z_cam > light.range) {
      return false;
    }

    float cos2 = light.param_a * light.param_a;
    float A = z_ray * z_ray - cos2;
    float B = z_cam * z_ray - cos2 * b;
    float C = z_cam * z_cam - cos2 * dot(m, m);
    float dc = B * B - A * C;
    if (dc < 0.0f) {
      if (C < 0.0f || z_cam < 0.0f) {
        return false;
      }
    }
    else {
      float sdc = sqrt(dc);
      if (abs(A) > 1e-5f) {
        float r1 = (-B - sdc) / A;
        float r2 = (-B + sdc) / A;
        float tc0 = min(r1, r2);
        float tc1 = max(r1, r2);
        if (A < 0.0f) {
          t0 = max(t0, tc0);
          t1 = min(t1, tc1);
        }
        else {
          if (z_ray > 0.0f) {
            t0 = max(t0, tc1);
          }
          else {
            t1 = min(t1, tc0);
          }
        }
      }
      else if (abs(B) > 1e-5f) {
        float rl = -C / (2.0f * B);
        if (B > 0.0f) {
          t0 = max(t0, rl);
        }
        else {
          t1 = min(t1, rl);
        }
      }
    }
    return t1 > t0;
  }

  /* Area Light (Rect / Disk / Ellipse): truncated frustum expanding from (half_w0, half_h0) at z=0
   * with slope tan_half_spread = param_a over z in [0, range]. */
  float3 m = cam_pos - light.pos_ws;
  float3 ro = float3(dot(m, light.right_ws), dot(m, light.up_ws), dot(m, light.dir_ws));
  float3 rd = float3(
      dot(ray_dir, light.right_ws), dot(ray_dir, light.up_ws), dot(ray_dir, light.dir_ws));
  t0 = 0.0f;
  t1 = scene_dist;
  if (abs(rd.z) > 1e-5f) {
    float ta = -ro.z / rd.z;
    float tb = (light.range - ro.z) / rd.z;
    t0 = max(t0, min(ta, tb));
    t1 = min(t1, max(ta, tb));
  }
  else if (ro.z < 0.0f || ro.z > light.range) {
    return false;
  }
  if (t0 >= t1) {
    return false;
  }

  float tan_s = light.param_a;
  float hw0 = light.param_b;
  float hh0 = light.half_h0;

  /* |ro.x + t*rd.x| <= hw0 + (ro.z + t*rd.z)*tan_s */
  float dr = rd.z * tan_s - rd.x, nr = -(hw0 + ro.z * tan_s - ro.x);
  if (dr > 1e-5f) {
    t0 = max(t0, nr / dr);
  }
  else if (dr < -1e-5f) {
    t1 = min(t1, nr / dr);
  }
  else if (nr > 0.0f) {
    return false;
  }

  float dl = rd.z * tan_s + rd.x, nl = -(hw0 + ro.z * tan_s + ro.x);
  if (dl > 1e-5f) {
    t0 = max(t0, nl / dl);
  }
  else if (dl < -1e-5f) {
    t1 = min(t1, nl / dl);
  }
  else if (nl > 0.0f) {
    return false;
  }

  float dt = rd.z * tan_s - rd.y, nt = -(hh0 + ro.z * tan_s - ro.y);
  if (dt > 1e-5f) {
    t0 = max(t0, nt / dt);
  }
  else if (dt < -1e-5f) {
    t1 = min(t1, nt / dt);
  }
  else if (nt > 0.0f) {
    return false;
  }

  float db = rd.z * tan_s + rd.y, nb = -(hh0 + ro.z * tan_s + ro.y);
  if (db > 1e-5f) {
    t0 = max(t0, nb / db);
  }
  else if (db < -1e-5f) {
    t1 = min(t1, nb / db);
  }
  else if (nb > 0.0f) {
    return false;
  }

  return t1 > t0;
}

bool pv_fog_ray_interval(const PerfFog &fog,
                         float3 cam_pos,
                         float3 ray_dir,
                         float scene_dist,
                         float3 &local_orig,
                         float3 &local_dir,
                         float &t0,
                         float &t1)
{
  float3 rel = cam_pos - fog.center_ws;
  local_orig = float3(dot(rel, fog.right_ws), dot(rel, fog.forward_ws), dot(rel, fog.up_ws));
  local_dir = float3(
      dot(ray_dir, fog.right_ws), dot(ray_dir, fog.forward_ws), dot(ray_dir, fog.up_ws));

  float tn = 0.0f, tf = 0.0f;
  if (fog.shape == PV_FOG_SPHERE) {
    float r = max(fog.half_size.x, max(fog.half_size.y, fog.half_size.z));
    float b = dot(local_orig, local_dir);
    float c = dot(local_orig, local_orig) - r * r;
    float disc = b * b - c;
    if (disc <= 0.0f) {
      return false;
    }
    float s = sqrt(disc);
    tn = -b - s;
    tf = -b + s;
  }
  else {
    float3 inv_d = pv_safe_rcp3(local_dir);
    float3 ta = (-fog.half_size - local_orig) * inv_d;
    float3 tb = (fog.half_size - local_orig) * inv_d;
    float3 tmin3 = min(ta, tb);
    float3 tmax3 = max(ta, tb);
    tn = max(max(tmin3.x, tmin3.y), tmin3.z);
    tf = min(min(tmax3.x, tmax3.y), tmax3.z);
  }
  if (tf <= max(tn, 0.0f)) {
    return false;
  }
  t0 = max(0.0f, tn);
  t1 = min(scene_dist, tf);
  return (t1 - t0) > 0.001f;
}

bool pv_sphere_hits_segment(float3 center, float radius, float3 P0, float3 ray_dir, float seg_len)
{
  float3 rel = center - P0;
  float proj = clamp(dot(rel, ray_dir), 0.0f, seg_len);
  float3 diff = rel - ray_dir * proj;
  return dot(diff, diff) <= (radius * radius);
}

uint pv_build_active_light_mask(const LightRenderData &lrd,
                                uint vis_local,
                                float3 P0,
                                float3 ray_dir,
                                float seg_len)
{
  uint mask = 0u;
  for (uint li = 0u; li < vis_local; li++) {
    LightData ld = lrd.light_buf[li];
    float vol_r = ld.local.local.influence_radius_max;
    if (ld.local.local.influence_radius_invsqr_volume > 1e-12f) {
      vol_r = min(vol_r, inversesqrt(ld.local.local.influence_radius_invsqr_volume));
    }
    vol_r += max(ld.local.local.shape_radius, 0.0f) + 0.05f;
    if (pv_sphere_hits_segment(ld.position(), vol_r, P0, ray_dir, seg_len)) {
      mask |= (1u << li);
    }
  }
  return mask;
}

/* -------------------------------------------------------------------- */
/* Mid-Air Virtual Shadow Map (VSM) Tile Usage Tagger                   */
/* -------------------------------------------------------------------- */

[[compute, local_size(8, 8, 1)]]
void tag_usage_comp([[resource_table]] const TagResources &srt,
                    [[resource_table]] shadow::usage::TagUsage &tag,
                    [[global_invocation_id]] const uint3 global_id)
{
  const int2 tiles_sz = int2(int(srt.pv.screen_time.z), int(srt.pv.screen_time.w));
  const int2 tile_co = int2(global_id.xy);
  if (tile_co.x >= tiles_sz.x || tile_co.y >= tiles_sz.y) {
    return;
  }

  const int2 full_sz = int2(srt.pv.counts.w, int(srt.pv.screen_time.x));
  const int2 base_px = tile_co * PERF_VOLUMETRIC_TAG_TILE_SIZE;
  const int2 max_px = full_sz - int2(1);
  const int2 px = min(base_px + int2(PERF_VOLUMETRIC_TAG_TILE_SIZE / 2), max_px);
  const float2 uv = (float2(px) + 0.5f) / float2(max(full_sz, int2(1)));

  /* Sample max depth across tile center + 4 corners so tiles straddling a geometry-to-skybox
   * silhouette always tag the full mid-air ray segment over the skybox! */
  float d_std = texelFetch(srt.hiz.hiz_tx, px, 0).r;
  d_std = max(d_std, texelFetch(srt.hiz.hiz_tx, min(base_px, max_px), 0).r);
  d_std = max(d_std,
              texelFetch(srt.hiz.hiz_tx,
                         min(base_px + int2(PERF_VOLUMETRIC_TAG_TILE_SIZE - 1, 0), max_px),
                         0)
                  .r);
  d_std = max(d_std,
              texelFetch(srt.hiz.hiz_tx,
                         min(base_px + int2(0, PERF_VOLUMETRIC_TAG_TILE_SIZE - 1), max_px),
                         0)
                  .r);
  d_std = max(
      d_std,
      texelFetch(
          srt.hiz.hiz_tx,
          min(base_px + int2(PERF_VOLUMETRIC_TAG_TILE_SIZE - 1), max_px),
          0)
          .r);

  const ViewMatrices view = tag.views.get(0);
  const float3 near_vs = view.point_screen_to_view(float3(uv, 0.0f));
  const float3 cam_pos = view.is_perspective() ? view.position() :
                                                 view.point_view_to_world(near_vs);
  const float3 view_far = view.point_screen_to_view(float3(uv, 0.5f));
  const float3 ray_dir = view.is_perspective() ?
                             safe_normalize((view.viewinv * float4(view_far, 0.0f)).xyz) :
                             -view.forward();

  float scene_dist = 1e6f;
  if (d_std < 1.0f) {
    float3 hit_vs = view.point_screen_to_view(float3(uv, d_std));
    scene_dist = view.is_perspective() ? length(hit_vs) : max(near_vs.z - hit_vs.z, 0.0f);
  }
  const float tile_ang = 24.0f / float(max(full_sz.x, 1));

  const int l_count = srt.pv.counts.x;
  for (int i = 0; i < l_count; i++) {
    PerfLight l = unpack_perf_light(srt.pv, i);
    if (!l.shadows_enabled || l.shadow_dimmer <= 0.001f) {
      continue;
    }
    const bool is_dir = (l.light_type == PV_LIGHT_SUN);
    uint l_idx = 0u;
    LightData ld;
    if (!pv_find_gpu_light(tag.light_data, is_dir, l.resource_id, l_idx, ld)) {
      continue;
    }
    float t0 = 0.0f, t1 = 0.0f;
    if (!pv_light_ray_interval(l, cam_pos, ray_dir, scene_dist, t0, t1)) {
      continue;
    }
    const int kTagSteps = 8;
    const float dt = (t1 - t0) / float(kTagSteps);
    for (int s = 0; s < kTagSteps; s++) {
      float t = t0 + (float(s) + 0.5f) * dt;
      float3 P = cam_pos + ray_dir * t;
      float rad = clamp(max(t * tile_ang, 0.5f * dt), 0.15f, 4.0f);
      if (is_dir) {
        /* Must use lod_bias = 0 because directional_sample_get queries exact clipmap level + 0! */
        tag.shadow_tag_usage_tilemap_directional(l_idx, P, -ray_dir, rad, 0);
      }
      else {
        tag.tag_usage_tilemap_punctual(l_idx, P, rad, 1);
      }
    }
  }

  const int f_count = srt.pv.counts.y;
  if (f_count > 0) {
    uint sun_idx = 0u;
    LightData sun_ld;
    const bool has_sun_sh = (srt.pv.sun_meta.x != 0) && (srt.pv.sun_meta.z != 0) &&
                            pv_find_gpu_light(tag.light_data,
                                              true,
                                              uint(srt.pv.sun_meta.y),
                                              sun_idx,
                                              sun_ld);
    const uint vis_local = min(tag.light_data.light_cull_buf.visible_count, 16u);

    for (int f = 0; f < f_count; f++) {
      PerfFog fog = unpack_perf_fog(srt.pv, f);
      if (fog.shadow_dimmer <= 0.001f) {
        continue;
      }
      float3 lo, ld_v;
      float t0 = 0.0f, t1 = 0.0f;
      if (!pv_fog_ray_interval(fog, cam_pos, ray_dir, scene_dist, lo, ld_v, t0, t1)) {
        continue;
      }
      const float f_seg_len = t1 - t0;
      const uint f_light_mask = (fog.local_light_intensity > 1e-4f && vis_local > 0u) ?
                                    pv_build_active_light_mask(tag.light_data,
                                                               vis_local,
                                                               cam_pos + ray_dir * t0,
                                                               ray_dir,
                                                               f_seg_len) :
                                    0u;
      const int kFogTagSteps = 8;
      const float dt = f_seg_len / float(kFogTagSteps);
      for (int s = 0; s < kFogTagSteps; s++) {
        float t = t0 + (float(s) + 0.5f) * dt;
        float3 P = cam_pos + ray_dir * t;
        float rad = clamp(max(t * tile_ang, 0.5f * dt), 0.15f, 4.0f);
        if (has_sun_sh && fog.sun_intensity > 1e-4f) {
          tag.shadow_tag_usage_tilemap_directional(sun_idx, P, -ray_dir, rad, 0);
        }
        uint lmask = f_light_mask;
        while (lmask != 0u) {
          int li = findLSB(lmask);
          lmask &= lmask - 1u;
          tag.tag_usage_tilemap_punctual(uint(li), P, rad, 1);
        }
      }
    }
  }
}

/* -------------------------------------------------------------------- */
/* Performance Volumetric Light Evaluators                              */
/* -------------------------------------------------------------------- */

float3 pv_eval_light(const PerfLight &light,
                     LightRenderData &lrd,
                     ShadowRenderData &srd,
                     float3 cam_pos,
                     float3 ray_dir,
                     float scene_dist,
                     float jitter,
                     float time_sec)
{
  float t0 = 0.0f, t1 = 0.0f;
  if (!pv_light_ray_interval(light, cam_pos, ray_dir, scene_dist, t0, t1)) {
    return float3(0.0f);
  }

  const bool is_dir = (light.light_type == PV_LIGHT_SUN);
  uint gpu_idx = 0u;
  LightData gpu_ld;
  const bool has_gpu_sh = light.shadows_enabled &&
                          pv_find_gpu_light(lrd, is_dir, light.resource_id, gpu_idx, gpu_ld);

  const int steps = (light.sample_count <= 1) ? 1 : clamp(light.sample_count, 8, 64);
  const float dt = (t1 - t0) / float(steps);
  float3 accum = float3(0.0f);

  if (light.light_type == PV_LIGHT_SUN) {
    const float max_d = (light.fade_distance > 0.0f) ? light.fade_distance : 150.0f;
    const float phase = pv_hg_phase(dot(ray_dir, -light.dir_ws), light.anisotropy);
    for (int i = 0; i < steps; i++) {
      float t = t0 + (float(i) + jitter) * dt;
      float3 P = cam_pos + ray_dir * t;
      float norm_t = saturate(t / max_d);
      float dist_fade = (1.0f - norm_t) * (1.0f - norm_t);
      float depth_fade = saturate((scene_dist - t) / max(0.05f, light.depth_softness));
      float noise = pv_turbulence(
          P, time_sec, light.noise_scale, light.noise_speed, light.noise_strength);
      float sh = pv_eval_vsm_shadow(srd, has_gpu_sh, true, gpu_ld, P, light.shadow_dimmer);
      accum += light.color * (phase * dist_fade * noise * depth_fade * sh * dt * 0.02f);
    }
    return accum * light.intensity;
  }

  if (light.light_type == PV_LIGHT_POINT) {
    for (int i = 0; i < steps; i++) {
      float t = t0 + (float(i) + jitter) * dt;
      float3 P = cam_pos + ray_dir * t;
      float3 to_l = light.pos_ws - P;
      float dist = length(to_l);
      if (dist >= light.range) {
        continue;
      }
      float phase = pv_hg_phase(dot(ray_dir, to_l / max(dist, 1e-4f)), light.anisotropy);
      float nd = saturate(dist / light.range);
      float falloff = 1.0f / (1.0f + 2.0f * nd + 3.0f * nd * nd);
      float cutoff = 1.0f - nd;
      float dist_atten = falloff * cutoff * cutoff;
      float depth_fade = saturate((scene_dist - t) / max(0.05f, light.depth_softness));
      float noise = pv_turbulence(
          P, time_sec, light.noise_scale, light.noise_speed, light.noise_strength);
      float sh = pv_eval_vsm_shadow(srd, has_gpu_sh, false, gpu_ld, P, light.shadow_dimmer);
      accum += light.color * (dist_atten * phase * noise * depth_fade * sh * dt * 0.05f);
    }
    return accum * light.intensity;
  }

  const float phase_beam = pv_hg_phase(dot(ray_dir, -light.dir_ws), light.anisotropy);

  if (light.light_type == PV_LIGHT_SPOT) {
    if (light.spot_shape == PV_SPOT_BOX) {
      for (int i = 0; i < steps; i++) {
        float t = t0 + (float(i) + jitter) * dt;
        float3 P = cam_pos + ray_dir * t;
        float3 rel = P - light.pos_ws;
        float3 ls = float3(
            dot(rel, light.right_ws), dot(rel, light.up_ws), dot(rel, light.dir_ws));
        float2 edge = saturate(1.0f - abs(ls.xy));
        float bf = saturate(edge.x * 20.0f) * saturate(edge.y * 20.0f);
        bf = bf * bf * (3.0f - 2.0f * bf);
        float nz = saturate(ls.z / light.range);
        float da = (1.0f - nz * nz);
        da *= da;
        float depth_fade = saturate((scene_dist - t) / max(0.05f, light.depth_softness));
        float noise = pv_turbulence(
            P, time_sec, light.noise_scale, light.noise_speed, light.noise_strength);
        float sh = pv_eval_vsm_shadow(srd, has_gpu_sh, false, gpu_ld, P, light.shadow_dimmer);
        accum += light.color * (bf * da * phase_beam * noise * depth_fade * sh * dt * 0.05f);
      }
      return accum * light.intensity;
    }

    if (light.spot_shape == PV_SPOT_PYRAMID) {
      for (int i = 0; i < steps; i++) {
        float t = t0 + (float(i) + jitter) * dt;
        float3 P = cam_pos + ray_dir * t;
        float3 rel = P - light.pos_ws;
        float3 ls = float3(
            dot(rel, light.right_ws), dot(rel, light.up_ws), dot(rel, light.dir_ws));
        if (ls.z <= 1e-3f || ls.z > light.range) {
          continue;
        }
        float2 cs = ls.xy / ls.z;
        if (abs(cs.x) > 1.0f || abs(cs.y) > 1.0f) {
          continue;
        }
        float2 edge = saturate(1.0f - abs(cs));
        float bf = saturate(edge.x * 20.0f) * saturate(edge.y * 20.0f);
        bf = bf * bf * (3.0f - 2.0f * bf);
        float dist = length(rel);
        float nd = saturate(dist / light.range);
        float da = (1.0f / (1.0f + 2.0f * nd + 3.0f * nd * nd)) * square(1.0f - nd);
        float depth_fade = saturate((scene_dist - t) / max(0.05f, light.depth_softness));
        float noise = pv_turbulence(
            P, time_sec, light.noise_scale, light.noise_speed, light.noise_strength);
        float sh = pv_eval_vsm_shadow(srd, has_gpu_sh, false, gpu_ld, P, light.shadow_dimmer);
        accum += light.color * (bf * da * phase_beam * noise * depth_fade * sh * dt * 0.05f);
      }
      return accum * light.intensity;
    }

    /* Spot Cone */
    const float cos_outer = light.param_a;
    const float inv_ang = 1.0f / max(1e-4f, light.param_b - cos_outer);
    for (int i = 0; i < steps; i++) {
      float t = t0 + (float(i) + jitter) * dt;
      float3 P = cam_pos + ray_dir * t;
      float3 rel = P - light.pos_ws;
      float dist = length(rel);
      if (dist >= light.range) {
        continue;
      }
      float cos_a = dot(rel / max(dist, 1e-4f), light.dir_ws);
      if (cos_a <= cos_outer) {
        continue;
      }
      float aa = saturate((cos_a - cos_outer) * inv_ang);
      aa = aa * aa * (3.0f - 2.0f * aa);
      float nd = saturate(dist / light.range);
      float da = (1.0f / (1.0f + 2.0f * nd + 3.0f * nd * nd)) * square(1.0f - nd);
      float depth_fade = saturate((scene_dist - t) / max(0.05f, light.depth_softness));
      float noise = pv_turbulence(
          P, time_sec, light.noise_scale, light.noise_speed, light.noise_strength);
      float sh = pv_eval_vsm_shadow(srd, has_gpu_sh, false, gpu_ld, P, light.shadow_dimmer);
      accum += light.color * (aa * da * phase_beam * noise * depth_fade * sh * dt * 0.05f);
    }
    return accum * light.intensity;
  }

  /* Area Light (Rect / Disk / Ellipse) */
  const bool is_ellipse = (light.light_type == PV_LIGHT_AREA_ELLIPSE);
  const float tan_s = light.param_a;
  const float hw0 = light.param_b;
  const float hh0 = light.half_h0;
  for (int i = 0; i < steps; i++) {
    float t = t0 + (float(i) + jitter) * dt;
    float3 P = cam_pos + ray_dir * t;
    float3 rel = P - light.pos_ws;
    float3 ls = float3(
        dot(rel, light.right_ws), dot(rel, light.up_ws), dot(rel, light.dir_ws));
    if (ls.z <= 0.0f || ls.z >= light.range) {
      continue;
    }
    float hx = max(hw0 + ls.z * tan_s, 1e-4f);
    float hy = max(hh0 + ls.z * tan_s, 1e-4f);
    float2 q = float2(ls.x / hx, ls.y / hy);
    float bf = 0.0f;
    if (is_ellipse) {
      float r = length(q);
      if (r >= 1.0f) {
        continue;
      }
      bf = saturate((1.0f - r) * 5.0f);
      bf = bf * bf * (3.0f - 2.0f * bf);
    }
    else {
      if (abs(q.x) >= 1.0f || abs(q.y) >= 1.0f) {
        continue;
      }
      float2 edge = saturate((1.0f - abs(q)) * 6.0f);
      bf = edge.x * edge.y;
      bf = bf * bf * (3.0f - 2.0f * bf);
    }
    float nd = saturate(ls.z / light.range);
    float da = (1.0f / (1.0f + 2.0f * nd + 3.0f * nd * nd)) * square(1.0f - nd);
    float depth_fade = saturate((scene_dist - t) / max(0.05f, light.depth_softness));
    float noise = pv_turbulence(
        P, time_sec, light.noise_scale, light.noise_speed, light.noise_strength);
    float sh = pv_eval_vsm_shadow(srd, has_gpu_sh, false, gpu_ld, P, light.shadow_dimmer);
    accum += light.color * (bf * da * phase_beam * noise * depth_fade * sh * dt * 0.05f);
  }
  return accum * light.intensity;
}

/* -------------------------------------------------------------------- */
/* Local Volumetric Fog Evaluator (Beer-Lambert + Sun & Local Lights)   */
/* -------------------------------------------------------------------- */

float pv_eval_fog_edge_u(const PerfFog &fog, float3 lp, float sph_r)
{
  if (fog.blend_distance <= 1e-3f) {
    return 1.0f;
  }
  if (fog.shape == PV_FOG_SPHERE) {
    float eff_b = max(min(fog.blend_distance, sph_r), 1e-4f);
    return saturate((sph_r - length(lp)) / eff_b);
  }
  /* Rounded-Box Euclidean Inner-Core SDF: rounds all 12 box edges & 8 corners with radius
   * min(blend_distance, half_size), eliminating flat-wall grazing chord clipping against skybox! */
  float3 b_vec = max(min(float3(fog.blend_distance), fog.half_size), float3(1e-4f));
  float3 inner_h = max(fog.half_size - b_vec, float3(0.0f));
  float3 q = max(abs(lp) - inner_h, float3(0.0f)) / b_vec;
  return saturate(1.0f - length(q));
}

float pv_eval_fog_envelope(const PerfFog &fog, float3 lp, float sph_r)
{
  float u = pv_eval_fog_edge_u(fog, lp, sph_r);
  /* C2 quartic O(u^4) boundary profile keeps Blend Distance silky soft even at Density 50..500+
   * while reaching full 1.0 density inside the volume for 100% opaque Beer-Lambert occlusion. */
  float s = u * u * (3.0f - 2.0f * u);
  float edge_mask = s * s;
  float height_mask = 1.0f;
  if (fog.height_falloff > 1e-3f) {
    float norm_z = saturate((lp.z + fog.half_size.z) / max(2.0f * fog.half_size.z, 1e-4f));
    height_mask = pow(saturate(1.0f - norm_z), mix(0.5f, 4.0f, fog.height_falloff));
  }
  return edge_mask * height_mask;
}

float4 pv_eval_local_fog(const PerfVolumetricData &pv,
                         const PerfFog &fog,
                         LightRenderData &lrd,
                         ShadowRenderData &srd,
                         bool has_sun,
                         bool has_sun_sh,
                         const LightData &sun_ld,
                         float3 cam_pos,
                         float3 ray_dir,
                         float scene_dist,
                         float jitter,
                         float time_sec)
{
  if (fog.density <= 1e-4f) {
    return float4(0.0f, 0.0f, 0.0f, 1.0f);
  }
  float3 local_orig, local_dir;
  float t0 = 0.0f, t1 = 0.0f;
  if (!pv_fog_ray_interval(fog, cam_pos, ray_dir, scene_dist, local_orig, local_dir, t0, t1)) {
    return float4(0.0f, 0.0f, 0.0f, 1.0f);
  }

  const float sph_r = max(fog.half_size.x, max(fog.half_size.y, fog.half_size.z));

  /* Deterministic jitter-free outer-skin feather (only on the outermost 16% of Blend Distance):
   * - Early-out when t0, t1, or midpoint already hits >= 0.16 (skips golden-section search!).
   * - Otherwise 5 golden-section iterations pinpoint the grazing peak against skybox. */
  float skin_feather = 1.0f;
  float u0 = 1.0f;
  if (fog.blend_distance > 1e-3f) {
    u0 = pv_eval_fog_edge_u(fog, local_orig + local_dir * t0, sph_r);
    float u1 = pv_eval_fog_edge_u(fog, local_orig + local_dir * t1, sph_r);
    float um = pv_eval_fog_edge_u(fog, local_orig + local_dir * (0.5f * (t0 + t1)), sph_r);
    float peak_u = max(u0, max(u1, um));
    if (peak_u < 0.16f) {
      float lo_t = t0;
      float hi_t = t1;
      for (int it = 0; it < 5; it++) {
        float m1 = mix(lo_t, hi_t, 0.381966f);
        float m2 = mix(lo_t, hi_t, 0.618034f);
        float cu1 = pv_eval_fog_edge_u(fog, local_orig + local_dir * m1, sph_r);
        float cu2 = pv_eval_fog_edge_u(fog, local_orig + local_dir * m2, sph_r);
        if (cu1 < cu2) {
          lo_t = m1;
        }
        else {
          hi_t = m2;
        }
      }
      peak_u = max(peak_u,
                   pv_eval_fog_edge_u(fog, local_orig + local_dir * (0.5f * (lo_t + hi_t)), sph_r));
      if (peak_u <= 1e-5f) {
        return float4(0.0f, 0.0f, 0.0f, 1.0f);
      }
      skin_feather = smoothstep(0.0f, 0.16f, peak_u);
    }
  }

  /* When already inside the full-density core, clamp march distance to optical saturation. */
  float t_end = t1;
  if (u0 >= 0.16f && fog.height_falloff < 0.05f && fog.noise_strength < 0.8f &&
      fog.density > 2.0f)
  {
    float min_dens = fog.density * max(0.25f, 1.0f - fog.noise_strength);
    t_end = min(t1, t0 + max(0.75f, 7.0f / max(min_dens, 1e-3f)));
  }

  const float seg_len = t_end - t0;
  const int adaptive_steps = int(
      ceil(min(28.0f, float(fog.sample_count) + fog.density * seg_len * 0.25f)));
  const int steps = clamp(max(fog.sample_count, adaptive_steps), 4, 64);
  const float dt = seg_len / float(steps);

  const bool do_sun = has_sun && (fog.sun_intensity > 1e-4f);
  const float3 sun_dir = pv.sun_dir.xyz;
  const float sun_phase = do_sun ? pv_hg_phase(dot(ray_dir, sun_dir), fog.anisotropy) : 0.0f;
  const float3 sun_base = do_sun ? (pv.sun_color.xyz * (fog.sun_intensity * sun_phase)) :
                                   float3(0.0f);

  const bool do_local = fog.local_light_intensity > 1e-4f;
  const uint vis_local = do_local ? min(lrd.light_cull_buf.visible_count, 24u) : 0u;
  const uint active_light_mask = (vis_local > 0u) ?
                                     pv_build_active_light_mask(lrd,
                                                                vis_local,
                                                                cam_pos + ray_dir * t0,
                                                                ray_dir,
                                                                seg_len) :
                                     0u;

  float3 inscatter = float3(0.0f);
  float transmittance = 1.0f;
  float cached_sun_sh = 1.0f;
  uint cached_vis_mask = 0xFFFFFFFFu;
  uint cached_valid_mask = 0u;
  int active_step = 0;

  for (int s = 0; s < steps; s++) {
    float t = t0 + (float(s) + jitter) * dt;
    float3 lp = local_orig + local_dir * t;

    float env = pv_eval_fog_envelope(fog, lp, sph_r);
    if (env <= 1e-4f) {
      continue;
    }

    float3 P = cam_pos + ray_dir * t;
    float noise = pv_turbulence(
        P, time_sec, fog.noise_scale, fog.noise_speed, fog.noise_strength);

    /* Pure 3D Beer-Lambert density without fake depth_softness surface vacuum cutout
     * (which previously erased fog over ground geometry while snapping to 100% on skybox). */
    float local_density = fog.density * env * noise;
    if (local_density <= 1e-5f) {
      continue;
    }

    const bool refresh_sh = (steps <= 8) || ((active_step & 1) == 0);
    float3 step_light = float3(fog.ambient_intensity);

    if (do_sun) {
      if (refresh_sh) {
        cached_sun_sh = pv_eval_vsm_shadow(srd, has_sun_sh, true, sun_ld, P, fog.shadow_dimmer);
      }
      step_light += sun_base * cached_sun_sh;
    }

    if (active_light_mask != 0u) {
      float3 loc_sum = float3(0.0f);
      uint lmask = active_light_mask;
      while (lmask != 0u) {
        int li = findLSB(lmask);
        uint bit = 1u << uint(li);
        lmask &= lmask - 1u;

        LightData ld = lrd.light_buf[li];
        LightVector lv = LightVector::get_shape_closest(ld, false, P);
        float atten = light_attenuation_volume(ld, false, lv);
        if (atten < 1e-4f) {
          continue;
        }
        float l_sh = 1.0f;
        if (fog.shadow_dimmer > 1e-3f && ld.tilemap_index != LIGHT_NO_SHADOW) {
          if (refresh_sh || ((cached_valid_mask & bit) == 0u)) {
            float delta = srd.shadow_sample(false, ld, P);
            bool lit = !(delta > 0.01f && delta < 1e8f);
            cached_vis_mask = lit ? (cached_vis_mask | bit) : (cached_vis_mask & ~bit);
            cached_valid_mask |= bit;
          }
          float vis = ((cached_vis_mask & bit) != 0u) ? 1.0f : 0.0f;
          l_sh = mix(1.0f, vis, fog.shadow_dimmer);
        }
        float r_sq = square(ld.local.local.shape_radius);
        float d_sq = square(lv.dist);
        float geom_pow = 2.0f / max(1e-4f, d_sq + r_sq + lv.dist * sqrt(d_sq + r_sq));
        if (ld.type == LIGHT_RECT || ld.type == LIGHT_ELLIPSE) {
          geom_pow *= saturate(dot(ld.z_axis(), lv.L));
        }
        float p_val = ld.point_power * ld.power_factor.w;
        float ph = pv_hg_phase(dot(ray_dir, lv.L), fog.anisotropy);
        loc_sum += ld.color * (p_val * geom_pow * atten * l_sh * ph);
      }
      step_light += loc_sum * fog.local_light_intensity;
    }

    active_step++;
    float step_trans = exp(-local_density * dt);
    inscatter += transmittance * (fog.albedo * step_light) * (1.0f - step_trans);
    transmittance *= step_trans;
    if (transmittance < 0.005f) {
      transmittance = 0.0f;
      break;
    }
  }

  inscatter *= skin_feather;
  transmittance = mix(1.0f, transmittance, skin_feather);
  return float4(inscatter, transmittance);
}

/* -------------------------------------------------------------------- */
/* Half-Resolution Compute Resolve + Depth-Aware Bilateral Composite    */
/* -------------------------------------------------------------------- */

float pv_linear_depth(const ViewMatrices &view, float raw_d)
{
  if (raw_d <= 0.0f) {
    return 1e6f;
  }
  const float d_std = reverse_z::read(raw_d);
  return max(-view.point_screen_to_view(float3(0.5f, 0.5f, d_std)).z, 1e-4f);
}

[[compute, local_size(8, 8, 1)]]
void resolve_comp([[resource_table]] ResolveResources &srt,
                  [[resource_table]] const draw::View &views,
                  [[global_invocation_id]] const uint3 global_id)
{
  const int2 full_sz = int2(srt.pv.counts.w, int(srt.pv.screen_time.x));
  const int2 half_sz = max((full_sz + int2(1)) / 2, int2(1));
  const int2 h_pc = int2(global_id.xy);
  if (h_pc.x >= half_sz.x || h_pc.y >= half_sz.y) {
    return;
  }

  const int l_count = srt.pv.counts.x;
  const int f_count = srt.pv.counts.y;
  if (l_count <= 0 && f_count <= 0) {
    imageStoreFast(srt.out_half_img, h_pc, float4(0.0f, 0.0f, 0.0f, 1.0f));
    return;
  }

  const int2 sample_pc = min(h_pc * 2, full_sz - int2(1));
  const float raw_d = texelFetch(srt.depth_tx, sample_pc, 0).r;
  const bool is_sky = (raw_d <= 0.0f);
  const float d_std = reverse_z::read(raw_d);
  const float2 uv = (float2(sample_pc) + 0.5f) / float2(max(full_sz, int2(1)));

  const ViewMatrices view = views.get(0);
  const float3 near_vs = view.point_screen_to_view(float3(uv, 0.0f));
  const float3 cam_pos = view.is_perspective() ? view.position() :
                                                 view.point_view_to_world(near_vs);
  const float3 view_far = view.point_screen_to_view(float3(uv, 0.5f));
  const float3 ray_dir = view.is_perspective() ?
                             safe_normalize((view.viewinv * float4(view_far, 0.0f)).xyz) :
                             -view.forward();

  float scene_dist = 1e6f;
  if (!is_sky) {
    float3 hit_vs = view.point_screen_to_view(float3(uv, d_std));
    scene_dist = view.is_perspective() ? length(hit_vs) : max(near_vs.z - hit_vs.z, 0.0f);
  }

  const int frame_idx = srt.pv.counts.z;
  const float time_sec = srt.pv.screen_time.y;
  const uint2 upx = uint2(sample_pc);

  float3 total_vol_light = float3(0.0f);
  for (int i = 0; i < l_count; i++) {
    PerfLight light = unpack_perf_light(srt.pv, i);
    if (light.intensity <= 1e-4f) {
      continue;
    }
    float jitter = (light.sample_count <= 1) ? pv_stochastic_r2_noise(upx, frame_idx, i) :
                                               pv_animated_noise(upx, frame_idx, i);
    total_vol_light += pv_eval_light(
        light, srt.light_data, srt.shadow_data, cam_pos, ray_dir, scene_dist, jitter, time_sec);
  }

  float3 total_fog_inscatter = float3(0.0f);
  float total_fog_trans = 1.0f;
  if (f_count > 0) {
    uint sun_idx = 0u;
    LightData sun_ld;
    const bool has_sun = (srt.pv.sun_meta.x != 0);
    const bool has_sun_sh = has_sun && (srt.pv.sun_meta.z != 0) &&
                            pv_find_gpu_light(srt.light_data,
                                              true,
                                              uint(srt.pv.sun_meta.y),
                                              sun_idx,
                                              sun_ld);
    for (int f = 0; f < f_count; f++) {
      PerfFog fog = unpack_perf_fog(srt.pv, f);
      float fj = (fog.sample_count <= 1) ? pv_stochastic_r2_noise(upx, frame_idx, f + 32) :
                                           pv_animated_noise(upx, frame_idx, f + 32);
      float4 fog_res = pv_eval_local_fog(srt.pv,
                                         fog,
                                         srt.light_data,
                                         srt.shadow_data,
                                         has_sun,
                                         has_sun_sh,
                                         sun_ld,
                                         cam_pos,
                                         ray_dir,
                                         scene_dist,
                                         fj,
                                         time_sec);
      total_fog_inscatter += total_fog_trans * fog_res.xyz;
      total_fog_trans *= fog_res.w;
    }
  }

  float4 out_val = float4(max(total_fog_inscatter + total_vol_light, float3(0.0f)),
                          saturate(total_fog_trans));
  if (any(isnan(out_val)) || any(isinf(out_val))) {
    out_val = float4(0.0f, 0.0f, 0.0f, 1.0f);
  }
  imageStoreFast(srt.out_half_img, h_pc, out_val);
}

[[compute, local_size(8, 8, 1)]]
void composite_comp([[resource_table]] CompositeResources &srt,
                    [[resource_table]] const draw::View &views,
                    [[global_invocation_id]] const uint3 global_id)
{
  const int2 full_sz = int2(srt.pv.counts.w, int(srt.pv.screen_time.x));
  const int2 pc = int2(global_id.xy);
  if (pc.x >= full_sz.x || pc.y >= full_sz.y) {
    return;
  }

  if (srt.pv.counts.x <= 0 && srt.pv.counts.y <= 0) {
    return;
  }

  const int2 half_sz = max((full_sz + int2(1)) / 2, int2(1));
  const float2 h_pos = float2(pc) * 0.5f;
  const int2 base_h = int2(floor(h_pos));
  const float2 f = h_pos - float2(base_h);

  float4 taps[4];
  bool any_vol = false;
  for (int dy = 0; dy <= 1; dy++) {
    for (int dx = 0; dx <= 1; dx++) {
      const int2 hc = clamp(base_h + int2(dx, dy), int2(0), half_sz - int2(1));
      const float4 tap = texelFetch(srt.half_tx, hc, 0);
      taps[dy * 2 + dx] = tap;
      if (any(notEqual(tap.xyz, float3(0.0f))) || tap.w < 1.0f) {
        any_vol = true;
      }
    }
  }
  if (!any_vol) {
    return;
  }

  const ViewMatrices view = views.get(0);
  const float raw_d = texelFetch(srt.depth_tx, pc, 0).r;
  const bool is_sky = (raw_d <= 0.0f);
  const float z_full = pv_linear_depth(view, raw_d);

  float4 acc = float4(0.0f);
  float w_sum = 0.0f;
  float best_dz = 1e30f;
  float4 best_tap = float4(0.0f, 0.0f, 0.0f, 1.0f);

  for (int dy = 0; dy <= 1; dy++) {
    for (int dx = 0; dx <= 1; dx++) {
      const int2 hc = clamp(base_h + int2(dx, dy), int2(0), half_sz - int2(1));
      const int2 spc = min(hc * 2, full_sz - int2(1));
      const float tap_raw_d = texelFetch(srt.depth_tx, spc, 0).r;
      const bool tap_sky = (tap_raw_d <= 0.0f);
      const float4 tap = taps[dy * 2 + dx];

      const float bw = (dx == 0 ? (1.0f - f.x) : f.x) * (dy == 0 ? (1.0f - f.y) : f.y);
      float dw = 1.0f;
      float dz = 0.0f;
      if (is_sky != tap_sky) {
        dw = 1e-4f;
        dz = 1e6f;
      }
      else if (!is_sky) {
        const float z_tap = pv_linear_depth(view, tap_raw_d);
        dz = abs(z_full - z_tap);
        dw = exp(-dz / max(0.08f * z_full, 0.05f));
      }

      if (dz < best_dz) {
        best_dz = dz;
        best_tap = tap;
      }
      const float w = bw * dw;
      acc += tap * w;
      w_sum += w;
    }
  }

  const float4 vol = (w_sum > 1e-5f) ? (acc / w_sum) : best_tap;
  const float4 src = imageLoad(srt.color_img, pc);
  float3 out_rgb = src.xyz * vol.w + vol.xyz;
  if (any(isnan(out_rgb)) || any(isinf(out_rgb))) {
    out_rgb = src.xyz;
  }
  const float out_a = src.w * vol.w;
  imageStoreFast(srt.color_img, pc, float4(max(out_rgb, float3(0.0f)), out_a));
}

}  // namespace eevee::perf_volumetric

PipelineCompute eevee_perf_volumetric_resolve(
    eevee::perf_volumetric::resolve_comp,
    eevee::ShadowRenderConstants{.shadow_random = false, .shadow_static_noise = false});
PipelineCompute eevee_perf_volumetric_composite(eevee::perf_volumetric::composite_comp);
PipelineCompute eevee_perf_volumetric_tag_usage(eevee::perf_volumetric::tag_usage_comp);
