/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Screen-space Edge Fusion compute shader for EEVEE.
 *
 * Detects geometric intersections between distinct objects (and optionally sharp
 * intra-object creases) in world space using radial marching + binary search refinement,
 * then blends across the seam with organic 3D FBM breakup, GBuffer albedo-based shadow
 * protection, and optional contact crevice micro-darkening.
 */

#pragma once

#include "draw_view.bsl.hh"
#include "eevee_defines.hh"
#include "eevee_edge_fusion_shared.hh"
#include "eevee_gbuffer_read.bsl.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "gpu_shader_math_vector_safe.bsl.hh"
#include "gpu_shader_utildefines.bsl.hh"

namespace eevee::edge_fusion {

static constexpr float EF_TWO_PI = 6.28318530718f;

struct Resources {
  [[uniform(0)]] const EdgeFusionData &ef;
  [[sampler(0)]] sampler2D in_color_tx;
  [[sampler(1)]] sampler2DDepth depth_tx;
  [[sampler(OBJECT_ID_TEX_SLOT)]] usampler2D object_id_tx;
  [[sampler(PREPASS_NORMAL_TEX_SLOT)]] sampler2D prepass_normal_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_color_img;
};

/* -------------------------------------------------------------------- */
/* Helpers: IGN jitter, 3D Value Noise / FBM, Debug Palette             */
/* -------------------------------------------------------------------- */

float interleaved_gradient_noise(float2 pixel_coord, int frame_index)
{
  float2 p = pixel_coord + float(frame_index & 63) * float2(5.588238f, 5.588238f);
  return fract(52.9829189f * fract(dot(p, float2(0.06711056f, 0.00583715f))));
}

float hash31(float3 p)
{
  p = fract(p * 0.1031f);
  p += dot(p, p.zyx + 31.32f);
  return fract((p.x + p.y) * p.z);
}

float noise3d(float3 x)
{
  float3 i = floor(x);
  float3 f = fract(x);
  f = f * f * (3.0f - 2.0f * f);

  float n000 = hash31(i + float3(0.0f, 0.0f, 0.0f));
  float n100 = hash31(i + float3(1.0f, 0.0f, 0.0f));
  float n010 = hash31(i + float3(0.0f, 1.0f, 0.0f));
  float n110 = hash31(i + float3(1.0f, 1.0f, 0.0f));
  float n001 = hash31(i + float3(0.0f, 0.0f, 1.0f));
  float n101 = hash31(i + float3(1.0f, 0.0f, 1.0f));
  float n011 = hash31(i + float3(0.0f, 1.0f, 1.0f));
  float n111 = hash31(i + float3(1.0f, 1.0f, 1.0f));

  float nx00 = mix(n000, n100, f.x);
  float nx10 = mix(n010, n110, f.x);
  float nx01 = mix(n001, n101, f.x);
  float nx11 = mix(n011, n111, f.x);

  float nxy0 = mix(nx00, nx10, f.y);
  float nxy1 = mix(nx01, nx11, f.y);

  return mix(nxy0, nxy1, f.z);
}

float fbm3d(float3 p)
{
  float val = 0.0f;
  val += 0.50f * noise3d(p);
  p = p * 2.03f + float3(17.1f, 31.7f, 11.3f);
  val += 0.25f * noise3d(p);
  p = p * 2.01f + float3(5.3f, 23.9f, 41.2f);
  val += 0.125f * noise3d(p);
  return val / 0.875f;
}

float3 id_to_debug_color(uint id)
{
  if (id == 0u) {
    return float3(0.08f, 0.08f, 0.10f);
  }
  /* Golden-ratio hue stepping ensures consecutive object IDs have maximally distinct hues. */
  float hue = fract(float(id) * 0.61803398875f + 0.13f);
  float sat = 0.72f + 0.22f * fract(float(id) * 0.38196601125f);
  float val = 0.78f + 0.20f * fract(float(id) * 0.75487766625f);
  float3 rgb = clamp(
      abs(mod(hue * 6.0f + float3(0.0f, 4.0f, 2.0f), 6.0f) - 3.0f) - 1.0f, 0.0f, 1.0f);
  return mix(float3(1.0f), rgb, sat) * val;
}

float3 heatmap_color(float t)
{
  t = clamp(t, 0.0f, 1.0f);
  float3 c0 = float3(0.05f, 0.15f, 0.85f);
  float3 c1 = float3(0.05f, 0.85f, 0.85f);
  float3 c2 = float3(0.20f, 0.90f, 0.20f);
  float3 c3 = float3(0.95f, 0.85f, 0.10f);
  float3 c4 = float3(0.95f, 0.15f, 0.05f);
  if (t < 0.25f) {
    return mix(c0, c1, t * 4.0f);
  }
  if (t < 0.50f) {
    return mix(c1, c2, (t - 0.25f) * 4.0f);
  }
  if (t < 0.75f) {
    return mix(c2, c3, (t - 0.50f) * 4.0f);
  }
  return mix(c3, c4, (t - 0.75f) * 4.0f);
}

float luminance(float3 c)
{
  return dot(c, float3(0.2126f, 0.7152f, 0.0722f));
}

float3 fetch_world_normal(const Resources &srt,
                          const ::gbuffer::Reader &gbuf_reader,
                          int2 texel)
{
  float3 raw_pre_n = texelFetch(srt.prepass_normal_tx, texel, 0).rgb;
  if (dot(raw_pre_n, raw_pre_n) > 1e-3f) {
    return safe_normalize(raw_pre_n * 2.0f - 1.0f);
  }
  const ::gbuffer::Header hdr = gbuf_reader.read_header(texel);
  if (!hdr.is_empty()) {
    return safe_normalize(gbuf_reader.read_normal(texel));
  }
  return float3(0.0f, 0.0f, 1.0f);
}

float3 fetch_diffuse_albedo(const ::gbuffer::Reader &gbuf_reader, int2 texel)
{
  const ::gbuffer::Layers gbuf = gbuf_reader.read_layers(texel);
  if (gbuf.header.is_empty()) {
    return float3(0.0f);
  }
  float3 albedo = float3(0.0f);
  for (int i = 0; i < 3; i++) [[unroll]] {
    const ClosureUndetermined cl = gbuf.layer[i];
    if (cl.type == CLOSURE_BSDF_DIFFUSE_ID || cl.type == CLOSURE_BSSRDF_BURLEY_ID ||
        cl.type == CLOSURE_BSDF_TRANSLUCENT_ID)
    {
      albedo += cl.color;
    }
  }
  return albedo;
}

float3 sample_linear_color(const Resources &srt, float2 pixel_pos, float2 inv_size)
{
  float2 uv = clamp((pixel_pos + 0.5f) * inv_size, inv_size * 0.5f, float2(1.0f) - inv_size * 0.5f);
  return textureLod(srt.in_color_tx, uv, 0.0f).rgb;
}

/* -------------------------------------------------------------------- */
/* Main Compute Kernel                                                  */
/* -------------------------------------------------------------------- */

[[compute, local_size(8, 8)]]
void edge_fusion_comp([[resource_table]] const Resources &srt,
                      [[resource_table]] const ::gbuffer::Reader &gbuf_reader,
                      [[resource_table]] const draw::View &views,
                      [[global_invocation_id]] const uint3 global_id)
{
  const int2 screen_size = srt.ef.screen.xy;
  const int2 texel = int2(global_id.xy);
  if (texel.x >= screen_size.x || texel.y >= screen_size.y) {
    return;
  }

  const int2 max_coord = screen_size - int2(1);
  const float2 inv_size = 1.0f / float2(screen_size);
  const float4 center_rgba = texelFetch(srt.in_color_tx, texel, 0);
  const float3 center_color = center_rgba.rgb;

  const float intensity = srt.ef.params0.x;
  const float world_radius = srt.ef.params0.y;
  const float max_dist = srt.ef.params0.z;
  const float max_screen_rad = srt.ef.params0.w;

  const float noise_intensity = srt.ef.params1.x;
  const float noise_scale = srt.ef.params1.y;
  const float shadow_protection = srt.ef.params1.z;
  const float contact_crevice = srt.ef.params1.w;

  const float intra_normal_thresh = srt.ef.params2.x;
  const float intra_depth_thresh = srt.ef.params2.y;
  const float compare_split = srt.ef.params2.z;
  const bool compare_mode = srt.ef.params2.w > 0.5f;

  const int samples = clamp(srt.ef.config.x, 4, 24);
  const int bin_steps = clamp(srt.ef.config.y, 0, 5);
  const int ef_flags = srt.ef.config.z;
  const int debug_mode = srt.ef.config.w;
  const int frame_index = srt.ef.screen.z;

  const bool use_jitter = (ef_flags & EDGE_FUSION_FLAG_JITTER) != 0;
  const bool intra_enabled = (ef_flags & EDGE_FUSION_FLAG_INTRA_OBJECT) != 0;

  /* Split-screen compare mode: left of divider shows original unmodified scene. */
  if (compare_mode) {
    float split_x = compare_split * float(screen_size.x);
    if (abs(float(texel.x) - split_x) < 1.0f) {
      imageStoreFast(srt.out_color_img, texel, float4(1.0f, 1.0f, 1.0f, center_rgba.a));
      return;
    }
    if (float(texel.x) < split_x) {
      imageStoreFast(srt.out_color_img, texel, center_rgba);
      return;
    }
  }

  /* Sky rejection (standard depth == 1.0 at far plane after reverse_z::read). */
  const float center_depth = reverse_z::read(texelFetch(srt.depth_tx, texel, 0).r);
  if (center_depth >= 0.999999f) {
    if (debug_mode != 0) {
      imageStoreFast(srt.out_color_img, texel, float4(0.0f, 0.0f, 0.0f, center_rgba.a));
    }
    else {
      imageStoreFast(srt.out_color_img, texel, center_rgba);
    }
    return;
  }

  const uint center_id = texelFetch(srt.object_id_tx, texel, 0).r;

  if (debug_mode == 1) {
    imageStoreFast(srt.out_color_img, texel, float4(id_to_debug_color(center_id), center_rgba.a));
    return;
  }

  const ViewMatrices view = views.get(0);
  const float2 center_uv = (float2(texel) + 0.5f) * inv_size;
  const float3 center_view_pos = view.point_screen_to_view(float3(center_uv, center_depth));
  const float linear_depth = max(-center_view_pos.z, 0.001f);

  if (debug_mode == 5) {
    float d_vis = 1.0f - clamp(linear_depth / max(max_dist, 0.001f), 0.0f, 1.0f);
    imageStoreFast(srt.out_color_img, texel, float4(d_vis, d_vis, d_vis, center_rgba.a));
    return;
  }

  const float3 center_normal = fetch_world_normal(srt, gbuf_reader, texel);
  if (debug_mode == 4) {
    imageStoreFast(
        srt.out_color_img, texel, float4(center_normal * 0.5f + 0.5f, center_rgba.a));
    return;
  }

  /* Unwritten object ID (e.g. raycast-hidden surface) -> pass through cleanly. */
  if (center_id == 0u) {
    if (debug_mode == 2 || debug_mode == 3) {
      imageStoreFast(srt.out_color_img, texel, float4(center_color * 0.15f, center_rgba.a));
    }
    else {
      imageStoreFast(srt.out_color_img, texel, center_rgba);
    }
    return;
  }

  /* Distance fade (perspective only; orthographic maintains uniform world-to-pixel scale). */
  const bool is_persp = view.is_perspective();
  if (is_persp && linear_depth >= max_dist) {
    if (debug_mode == 2 || debug_mode == 3) {
      imageStoreFast(srt.out_color_img, texel, float4(center_color * 0.15f, center_rgba.a));
    }
    else {
      imageStoreFast(srt.out_color_img, texel, center_rgba);
    }
    return;
  }
  const float dist_fade = is_persp ?
                              (1.0f - smoothstep(max_dist * 0.7f, max_dist, linear_depth)) :
                              1.0f;

  /* Convert world-space blend radius to screen-space pixel radius. */
  const float meters_to_pixels = is_persp ?
                                     (abs(view.winmat[1][1]) * 0.5f * float(screen_size.y) /
                                      max(linear_depth, 0.01f)) :
                                     (abs(view.winmat[1][1]) * 0.5f * float(screen_size.y));

  const float pixel_radius = min(world_radius * meters_to_pixels, max_screen_rad);
  if (pixel_radius < 0.75f) {
    if (debug_mode == 2 || debug_mode == 3) {
      imageStoreFast(srt.out_color_img, texel, float4(center_color * 0.15f, center_rgba.a));
    }
    else {
      imageStoreFast(srt.out_color_img, texel, center_rgba);
    }
    return;
  }

  /* Match effective world radius to clamped screen radius so falloff always reaches 0 smoothly
   * at pixel_radius without a hard cutoff band on close-up surfaces. */
  const float eff_world_radius = min(world_radius, pixel_radius / max(meters_to_pixels, 1e-4f));

  const float3 center_world_pos = view.point_screen_to_world(float3(center_uv, center_depth));

  const float center_lum = luminance(center_color);
  float center_alb_lum = 0.0f;
  if (shadow_protection > 0.001f) {
    center_alb_lum = luminance(fetch_diffuse_albedo(gbuf_reader, texel));
  }

  /* Spatio-temporal IGN radial rotation (converges smoothly under EEVEE TAA). */
  const float angle_step = EF_TWO_PI / float(samples);
  const float angle_jitter = use_jitter ?
                                 (interleaved_gradient_noise(float2(texel), frame_index) *
                                  angle_step) :
                                 0.0f;

  float3 accum_color = float3(0.0f);
  float3 accum_albedo = float3(0.0f);
  float accum_weight = 0.0f;
  float max_prox = 0.0f;

  const float max_valid_dist = eff_world_radius * 2.25f;
  const float max_valid_dist_sq = max_valid_dist * max_valid_dist;
  const float intra_max_dist_sq = (eff_world_radius * 1.75f) * (eff_world_radius * 1.75f);
  const float intra_plane_thresh = max(eff_world_radius * intra_depth_thresh, 0.004f);

  for (int i = 0; i < samples; i++) {
    const float angle = float(i) * angle_step + angle_jitter;
    const float2 dir = float2(cos(angle), sin(angle));

    /* Step 1: 3-step coarse search (0.33R, 0.66R, 1.0R) for seam crossing. */
    float lo_t = 0.0f;
    float hi_t = 0.0f;
    bool found = false;
    bool hit_is_intra = false;
    float3 hit_world_pos = center_world_pos;
    int2 hit_coord = texel;

    for (int s = 1; s <= 3; s++) {
      const float frac_r = float(s) * (1.0f / 3.0f);
      const float2 s_pos = float2(texel) + dir * (pixel_radius * frac_r);
      const int2 s_coord = clamp(int2(round(s_pos)), int2(0), max_coord);

      const uint s_id = texelFetch(srt.object_id_tx, s_coord, 0).r;

      if (s_id != center_id) {
        if (s_id == 0u) {
          lo_t = frac_r;
          continue;
        }
        const float s_depth = reverse_z::read(texelFetch(srt.depth_tx, s_coord, 0).r);
        if (s_depth >= 0.999999f) {
          lo_t = frac_r;
          continue;
        }
        const float2 s_uv = (float2(s_coord) + 0.5f) * inv_size;
        const float3 s_world = view.point_screen_to_world(float3(s_uv, s_depth));
        const float3 delta = s_world - center_world_pos;
        const float dist_sq = dot(delta, delta);

        /* Reject distant silhouette edges (only blend genuine 3D contact intersections). */
        if (dist_sq <= max_valid_dist_sq) {
          hi_t = frac_r;
          hit_world_pos = s_world;
          hit_coord = s_coord;
          hit_is_intra = false;
          found = true;
          break;
        }
        lo_t = frac_r;
      }
      else if (intra_enabled) {
        const float s_depth = reverse_z::read(texelFetch(srt.depth_tx, s_coord, 0).r);
        if (s_depth >= 0.999999f) {
          lo_t = frac_r;
          continue;
        }
        const float2 s_uv = (float2(s_coord) + 0.5f) * inv_size;
        const float3 s_world = view.point_screen_to_world(float3(s_uv, s_depth));
        const float3 delta = s_world - center_world_pos;
        const float dist_sq = dot(delta, delta);

        if (dist_sq <= intra_max_dist_sq) {
          const float3 s_normal = fetch_world_normal(srt, gbuf_reader, s_coord);
          const float n_dot = dot(center_normal, s_normal);
          const float plane_dev = abs(dot(delta, center_normal));
          if (n_dot < intra_normal_thresh || plane_dev > intra_plane_thresh) {
            hi_t = frac_r;
            hit_world_pos = s_world;
            hit_coord = s_coord;
            hit_is_intra = true;
            found = true;
            break;
          }
        }
        lo_t = frac_r;
      }
      else {
        lo_t = frac_r;
      }
    }

    if (!found) {
      continue;
    }

    /* Step 2: Binary search refinement to pinpoint exact seam distance. */
    for (int b = 0; b < bin_steps; b++) {
      const float mid_t = (lo_t + hi_t) * 0.5f;
      const float2 m_pos = float2(texel) + dir * (pixel_radius * mid_t);
      const int2 m_coord = clamp(int2(round(m_pos)), int2(0), max_coord);

      bool is_other = false;
      float3 m_world = hit_world_pos;

      if (!hit_is_intra) {
        const uint m_id = texelFetch(srt.object_id_tx, m_coord, 0).r;
        if (m_id != center_id && m_id != 0u) {
          const float m_depth = reverse_z::read(texelFetch(srt.depth_tx, m_coord, 0).r);
          if (m_depth < 0.999999f) {
            const float2 m_uv = (float2(m_coord) + 0.5f) * inv_size;
            m_world = view.point_screen_to_world(float3(m_uv, m_depth));
            const float3 md = m_world - center_world_pos;
            if (dot(md, md) <= max_valid_dist_sq) {
              is_other = true;
            }
          }
        }
      }
      else {
        const float m_depth = reverse_z::read(texelFetch(srt.depth_tx, m_coord, 0).r);
        if (m_depth < 0.999999f) {
          const float2 m_uv = (float2(m_coord) + 0.5f) * inv_size;
          m_world = view.point_screen_to_world(float3(m_uv, m_depth));
          const float3 md = m_world - center_world_pos;
          if (dot(md, md) <= intra_max_dist_sq) {
            const float3 m_normal = fetch_world_normal(srt, gbuf_reader, m_coord);
            if (dot(center_normal, m_normal) < intra_normal_thresh ||
                abs(dot(md, center_normal)) > intra_plane_thresh)
            {
              is_other = true;
            }
          }
        }
      }

      if (is_other) {
        hi_t = mid_t;
        hit_world_pos = m_world;
        hit_coord = m_coord;
      }
      else {
        lo_t = mid_t;
      }
    }

    /* Step 3: World-space proximity weight & 2-tap neighbor color fetch.
     * Combine world distance AND screen-ray fraction so falloff is guaranteed to hit 0.0
     * before pixel_radius even on steep grazing angles. */
    const float seam_world_dist = length(hit_world_pos - center_world_pos);
    const float world_prox = clamp(
        1.0f - (seam_world_dist / max(eff_world_radius, 0.001f)), 0.0f, 1.0f);
    const float screen_prox = clamp(1.0f - hi_t, 0.0f, 1.0f);
    const float prox = min(world_prox, screen_prox);
    if (prox <= 0.001f) {
      continue;
    }

    max_prox = max(max_prox, prox);

    /* Sample slightly inside the neighboring surface to avoid 1-px MSAA/silhouette bleed. */
    const float inner_frac = min(hi_t + 0.25f, 1.0f);
    const float2 inner_pos = float2(texel) + dir * (pixel_radius * inner_frac);
    const int2 inner_coord = clamp(int2(round(inner_pos)), int2(0), max_coord);

    float3 neighbor_col = sample_linear_color(srt, float2(hit_coord), inv_size);
    int2 alb_coord = hit_coord;

    if (!hit_is_intra) {
      const uint inner_id = texelFetch(srt.object_id_tx, inner_coord, 0).r;
      if (inner_id != center_id && inner_id != 0u) {
        const float inner_depth = reverse_z::read(texelFetch(srt.depth_tx, inner_coord, 0).r);
        if (inner_depth < 0.999999f) {
          const float2 inner_uv = (float2(inner_coord) + 0.5f) * inv_size;
          const float3 inner_world = view.point_screen_to_world(float3(inner_uv, inner_depth));
          const float3 idelta = inner_world - center_world_pos;
          if (dot(idelta, idelta) <= max_valid_dist_sq) {
            neighbor_col = 0.5f * neighbor_col +
                           0.5f * sample_linear_color(srt, inner_pos, inv_size);
            alb_coord = inner_coord;
          }
        }
      }
    }

    float3 neighbor_alb = float3(0.0f);
    if (shadow_protection > 0.001f) {
      neighbor_alb = fetch_diffuse_albedo(gbuf_reader, alb_coord);
    }

    const float ray_weight = prox * prox;
    accum_color += neighbor_col * ray_weight;
    accum_albedo += neighbor_alb * ray_weight;
    accum_weight += ray_weight;
  }

  /* Debug 2: Detected Edges */
  if (debug_mode == 2) {
    float3 dbg = mix(center_color * 0.15f, float3(1.0f, 0.35f, 0.05f), clamp(max_prox, 0.0f, 1.0f));
    imageStoreFast(srt.out_color_img, texel, float4(dbg, center_rgba.a));
    return;
  }

  if (accum_weight <= 0.0001f) {
    if (debug_mode == 3) {
      imageStoreFast(srt.out_color_img, texel, float4(center_color * 0.15f, center_rgba.a));
    }
    else {
      imageStoreFast(srt.out_color_img, texel, center_rgba);
    }
    return;
  }

  const float inv_w = 1.0f / accum_weight;
  const float3 avg_neighbor = accum_color * inv_w;
  const float3 avg_neighbor_alb = accum_albedo * inv_w;

  /* Shadow Protection (works for HDRI, directional sun, dark PBR & metals):
   * 1) Relight neighbor to match center's irradiance (clamped [0.1, 2.0] to block bright bleed
   *    into deep shadows without crushing highlights).
   * 2) Attenuate blend weight across strong irradiance/luminance boundaries (falling back to
   *    luminance-based protection when diffuse albedo is near-black). */
  float3 target_color = avg_neighbor;
  float shadow_factor = 1.0f;
  if (shadow_protection > 0.001f) {
    const float neighbor_lum = max(luminance(avg_neighbor), 1e-4f);
    const float c_lum = max(center_lum, 1e-4f);
    const float neighbor_alb_lum = luminance(avg_neighbor_alb);
    const float diffuse_trust = smoothstep(0.02f, 0.12f, min(center_alb_lum, neighbor_alb_lum));

    /* Protect dark shadows strongly against bright neighbor bleed. */
    const float dark_side_bias = (c_lum < neighbor_lum) ? 1.0f : 0.35f;

    /* Diffuse irradiance matching + shadow attenuation. */
    const float c_irr = c_lum / max(center_alb_lum, 0.04f);
    const float n_irr = neighbor_lum / max(neighbor_alb_lum, 0.04f);
    const float irr_ratio = clamp(c_irr / max(n_irr, 1e-4f), 0.1f, 2.0f);
    const float irr_diff = abs(c_irr - n_irr) / max(max(c_irr, n_irr), 0.05f);
    const float3 relit_color = min(avg_neighbor * irr_ratio, float3(65000.0f));
    const float eff_diff_prot = shadow_protection * diffuse_trust;
    target_color = mix(avg_neighbor, relit_color, eff_diff_prot);
    const float diff_shadow_factor =
        1.0f - eff_diff_prot * 0.75f * clamp((irr_diff - 0.10f) * dark_side_bias, 0.0f, 1.0f);

    /* Luminance fallback for dark materials / metals where GBuffer diffuse albedo is tiny. */
    const float lum_diff = abs(c_lum - neighbor_lum) / max(max(c_lum, neighbor_lum), 0.05f);
    const float lum_shadow_factor =
        1.0f - shadow_protection * clamp(lum_diff, 0.0f, 1.0f) * dark_side_bias;

    shadow_factor = mix(lum_shadow_factor, diff_shadow_factor, diffuse_trust);
  }

  /* Smooth Hermite curve + world-space 3D FBM organic breakup. */
  float smooth_prox = max_prox * max_prox * (3.0f - 2.0f * max_prox);
  float blend_mask = smooth_prox;

  if (noise_intensity > 0.001f) {
    const float n = fbm3d(center_world_pos * noise_scale);
    const float noise_mod = (n - 0.5f) * 2.0f * noise_intensity;
    blend_mask = clamp(blend_mask + noise_mod * smooth_prox * (1.0f - smooth_prox * 0.5f),
                       0.0f,
                       1.0f);
  }

  /* Symmetric 50/50 bidirectional cross-fade across the intersection seam. */
  const float blend_weight =
      clamp(blend_mask * 0.5f * intensity * dist_fade * shadow_factor, 0.0f, 0.5f);

  /* Debug 3: Blending Heatmap */
  if (debug_mode == 3) {
    float vis = clamp(blend_weight * 2.0f, 0.0f, 1.0f);
    float3 dbg = mix(center_color * 0.15f, heatmap_color(vis), vis);
    imageStoreFast(srt.out_color_img, texel, float4(dbg, center_rgba.a));
    return;
  }

  float3 final_color = mix(center_color, target_color, blend_weight);

  /* Optional subtle contact crevice micro-darkening along the seam. */
  if (contact_crevice > 0.001f) {
    const float crevice = mix(1.0f, 0.45f, smooth_prox * dist_fade * contact_crevice);
    final_color *= crevice;
  }

  imageStoreFast(srt.out_color_img, texel, float4(final_color, center_rgba.a));
}

}  // namespace eevee::edge_fusion

PipelineCompute eevee_edge_fusion(eevee::edge_fusion::edge_fusion_comp);
