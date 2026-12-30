/* SPDX-FileCopyrightText: 2022-2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "draw_gsplat_lib.bsl.hh"
#include "eevee_nodetree_lib.bsl.hh"
#include "eevee_shadow_shared.hh"
#include "eevee_uniform.bsl.hh"
#include "gpu_shader_math_base.bsl.hh"
#include "gpu_shader_math_vector_safe.bsl.hh"

#if !defined(GPU_EXT_BINDLESS) && !defined(DU_BINDLESS_SAMPLE_STUB_DEFINED)
#  define DU_BINDLESS_SAMPLE_STUB_DEFINED
float4 du_bindless_sample(int idx, float2 uv, float lod)
{
  return float4(1.0f);
}
#endif

namespace eevee {

/* Common interface */
struct VertOutCommon {
  /* World Position. */
  [[smooth]] float3 P;
  /* World Normal. */
  [[smooth]] float3 N;
  /* Resource ID. */
  [[flat]] uint resource_id_raw;
  /* Inward vertex displacement depth (meters) evaluated at undisplaced vertex position. */
  [[smooth]] float disp_inward;
};

struct VertOutShadow {
  [[flat]] int shadow_view_id;
};

struct VertOutShadowClipping {
  [[smooth]] float3 position;
  [[smooth]] float3 vector;
};

struct VertOutCurves {
  [[smooth]] float3 tangent;
  [[smooth]] float3 binormal;
  [[smooth]] float time;
  [[smooth]] float time_width;
  [[smooth]] float radius;
  [[smooth]] float point_id; /* Smooth to be used for barycentric. */
  [[flat]] int strand_id;
};

struct VertOutPointcloud {
  [[smooth]] float radius;
  [[smooth]] float3 position;
  [[flat]] int id;
};

struct VertOutGSplat {
  [[smooth]] float2 billboard_co;
  [[flat]] float opacity;
};

struct VertOutClipPlane {
  [[smooth]] float clip_distance;
};

struct ClipPlane {
  [[uniform(CLIP_PLANE_BUF)]] ClipPlaneData &clip_plane;
};

struct GeomShadow {
  [[storage(SHADOW_RENDER_VIEW_BUF_SLOT,
            read)]] const ShadowRenderView (&render_view_buf)[SHADOW_VIEW_MAX];
};

void init_globals_mesh(const VertOutCommon &interp, ShadingData &sd, float3 barycentric_co)
{
  float wp_delta = 0.0f;
  float bc_delta = 0.0f;
#if defined(GPU_FRAGMENT_SHADER) || defined(GLSL_CPP_STUBS)
  wp_delta = length(gpu_dfdx(interp.P)) + length(gpu_dfdy(interp.P));
  bc_delta = length(gpu_dfdx(barycentric_co)) + length(gpu_dfdy(barycentric_co));
#endif
  float rate_of_change = wp_delta * safe_rcp(bc_delta);
  sd.barycentric_dists = rate_of_change * (1.0f - barycentric_co);
  sd.barycentric_coords = barycentric_co.xy;
}

void init_globals_curves(const VertOutCommon &interp,
                         const VertOutCurves &curve_interp,
                         ShadingData &sd,
                         const ViewMatrices view)
{
  /* Shade as a cylinder. */
  float cos_theta = curve_interp.time_width / curve_interp.radius;
  float sin_theta = sin_from_cos(cos_theta);
  sd.N = sd.Ni = normalize(interp.N * sin_theta + curve_interp.binormal * cos_theta);

  /* Costly, but follows cycles per pixel tangent space (not following curve shape). */
  float3 V = view.world_incident_vector(sd.P);
  sd.curve_T = -curve_interp.tangent;
  sd.curve_B = cross(V, sd.curve_T);
  sd.curve_N = safe_normalize(cross(sd.curve_T, sd.curve_B));

  sd.is_strand = true;
  sd.hair_diameter = curve_interp.radius * 2.0;
  sd.hair_strand_id = curve_interp.strand_id;
  sd.barycentric_coords.y = fract(curve_interp.point_id);
  sd.barycentric_coords.x = 1.0 - sd.barycentric_coords.y;
}

void init_globals_pointcloud(const VertOutPointcloud &ptcloud_interp, ShadingData &sd)
{
  sd.point_position = ptcloud_interp.position;
  sd.point_radius = ptcloud_interp.radius;
  sd.point_id = ptcloud_interp.id;
}

[[nodiscard]] ShadingData init_globals(const eevee::PipelineConstants &pipe,
                                       const eevee::Uniform &uni,
                                       const VertOutCommon &interp,
                                       const ViewMatrices view,
                                       bool front_face,
                                       float4 fragment_co)
{
  ShadingData sd;
  /* Default values. */
  sd.frag_co = fragment_co;
  sd.front_facing = front_face;
  sd.P = interp.P;
  sd.Ni = interp.N;
  sd.N = safe_normalize(interp.N);
  sd.Ng = sd.N;
  sd.is_strand = false;
  sd.hair_diameter = 0.0f;
  sd.hair_strand_id = 0;
  sd.point_position = float3(0.0f);
  sd.point_radius = 0.0f;
  sd.point_id = 0;
  if (pipe.is_shadow_pipe) [[static_branch]] {
    sd.ray_type = RAY_TYPE_SHADOW;
  }
  else if (pipe.is_capture_pipe) [[static_branch]] {
    sd.ray_type = RAY_TYPE_DIFFUSE;
  }
  else {
    sd.ray_type = uni.pipeline_buf.ray_type;
  }
  sd.ray_depth = 0.0f;
  sd.ray_length = distance(sd.P, view.position());
  sd.barycentric_coords = float2(0.0f);
  sd.barycentric_dists = float3(0.0f);
  sd.thickness = Thickness::zero();
  sd.resource_id_raw = interp.resource_id_raw;

  sd.N = (front_face) ? sd.N : -sd.N;
  sd.Ni = (front_face) ? sd.Ni : -sd.Ni;
#if defined(GPU_FRAGMENT_SHADER) || defined(GLSL_CPP_STUBS)
  sd.Ng = safe_normalize(cross(gpu_dfdx(sd.P), gpu_dfdy(sd.P)));
  if (uni.pipeline_buf.is_main_view_inverted) {
    sd.Ng = -sd.Ng;
  }
#endif
  return sd;
}

/* Avoid some compiler issue with non set interface parameters. */
void init_interface(VertOutCommon &interp, uint resource_id_raw)
{
  interp.P = float3(0.0f);
  interp.N = float3(0.0f);
  interp.resource_id_raw = resource_id_raw;
  interp.disp_inward = 0.0f;
}

float3 gsplat_amend_transmittance([[maybe_unused]] const VertOutGSplat &gsplat_interp,
                                  float3 transmittance)
{
  float alpha = draw::gsplat::evaluate_gaussian(gsplat_interp.billboard_co, gsplat_interp.opacity);
  alpha = saturate(alpha * (256.0f / 255.0f));
  return float3(1.0f) - alpha * saturate(float3(1.0f) - transmittance);
}

float decal_cutout_extract_alpha(const float4 samp, const bool use_custom, const int ch)
{
  if (!use_custom) {
    return samp.a;
  }
  if (ch == 1) {
    return samp.g;
  }
  if (ch == 2) {
    return samp.b;
  }
  if (ch == 3) {
    return samp.a;
  }
  if (ch == 4) {
    return dot(samp.rgb, float3(0.2126729f, 0.7151522f, 0.0721750f));
  }
  return samp.r;
}

float decal_cutout_sample_raw_alpha(
    const int tex_slot, const float2 uv, const bool use_custom, const int ch)
{
  return decal_cutout_extract_alpha(du_bindless_sample(tex_slot, uv, 0.0f), use_custom, ch);
}

float decal_cutout_sample_blurred_alpha(const DecalGPUData d,
                                        const int tex_slot,
                                        const float2 uv,
                                        const bool use_custom,
                                        const int ch)
{
  const float blur = d.alpha_params.z;
  if (blur <= 0.001f) {
    return decal_cutout_sample_raw_alpha(tex_slot, uv, use_custom, ch);
  }
  /* Match eevee_deferred_decal.bsl.hh 9-tap Gaussian-weighted alpha blur kernel. */
  const float2 o = float2(1.0f / 1024.0f) * blur;
  float a = decal_cutout_sample_raw_alpha(tex_slot, uv, use_custom, ch) * 0.227027f;
  a += (decal_cutout_sample_raw_alpha(tex_slot, uv + float2(o.x, 0.0f), use_custom, ch) +
        decal_cutout_sample_raw_alpha(tex_slot, uv - float2(o.x, 0.0f), use_custom, ch)) *
       0.1945946f;
  a += (decal_cutout_sample_raw_alpha(tex_slot, uv + float2(0.0f, o.y), use_custom, ch) +
        decal_cutout_sample_raw_alpha(tex_slot, uv - float2(0.0f, o.y), use_custom, ch)) *
       0.1945946f;
  a += (decal_cutout_sample_raw_alpha(tex_slot, uv + float2(o.x, o.y), use_custom, ch) +
        decal_cutout_sample_raw_alpha(tex_slot, uv - float2(o.x, o.y), use_custom, ch)) *
       0.0945946f;
  a += (decal_cutout_sample_raw_alpha(tex_slot, uv + float2(-o.x, o.y), use_custom, ch) +
        decal_cutout_sample_raw_alpha(tex_slot, uv + float2(o.x, -o.y), use_custom, ch)) *
       0.0945946f;
  return a;
}

float decal_cutout_sample_height(const DecalGPUData d,
                                 const int tex_slot,
                                 const float2 uv,
                                 const bool use_custom,
                                 const int ch)
{
  float h = 0.5f;
  if (d.height_source == 1) {
    h = decal_cutout_sample_raw_alpha(tex_slot, uv, use_custom, ch);
  }
  else if (d.height_source == 2 && !use_custom && (d.tex_flags & (1u << 0u)) != 0u) {
    h = du_bindless_sample(tex_slot, uv, 0.0f).a;
  }
  if ((d.flags0 & (1 << 9)) != 0) {
    h = 1.0f - h;
  }
  return h;
}

float2 decal_cutout_apply_pom(const DecalGPUData d,
                              const int tex_slot,
                              const float2 uv,
                              const float3 view_dir_ts,
                              const float2 uv_scale,
                              const bool use_custom,
                              const int ch)
{
  const float amp = d.height_params.y;
  const float center = d.height_params.z;
  if (d.height_parallax_mode <= 0 || amp <= 1e-5f) {
    return uv;
  }
  const float abs_vz = abs(view_dir_ts.z);
  const float grazing_fade = smoothstep(0.05f, 0.25f, abs_vz);
  if (grazing_fade <= 1e-4f) {
    return uv;
  }
  const float2 span = (view_dir_ts.xy / max(abs_vz, 0.15f)) * (amp * grazing_fade) * uv_scale;

  if (d.height_parallax_mode == 1) {
    const float h = decal_cutout_sample_height(d, tex_slot, uv, use_custom, ch);
    return uv + span * (h - center);
  }

  const int min_steps = clamp(int(d.remap1.z + 0.5f), 2, 64);
  const int max_steps = clamp(int(d.remap1.w + 0.5f), min_steps, 128);
  const int num_steps = int(round(mix(float(max_steps), float(min_steps), saturate(abs_vz))));

  const float layer_step = 1.0f / float(num_steps);
  const float2 delta_uv = span * layer_step;

  float curr_layer = 1.0f;
  float2 curr_uv = uv + span * (1.0f - center);
  float curr_h = decal_cutout_sample_height(d, tex_slot, curr_uv, use_custom, ch);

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
    curr_h = decal_cutout_sample_height(d, tex_slot, curr_uv, use_custom, ch);
  }

  const float2 mid_uv = 0.5f * (prev_uv + curr_uv);
  const float mid_layer = 0.5f * (prev_layer + curr_layer);
  const float mid_h = decal_cutout_sample_height(d, tex_slot, mid_uv, use_custom, ch);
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
  const float weight = saturate(before_diff / max(after_diff + before_diff, 1e-5f));
  return mix(prev_uv, curr_uv, weight);
}

/**
 * Evaluates active Alpha Clip decal projectors using decal_buf linked list (head in
 * uni.pipeline_buf.decal_cutout_head, next/bindless slot packed in _pad_end).
 * Returns true if the fragment should be discarded.
 */
bool decal_cutout_should_discard_view(const Uniform &uni,
                                      const ObjectInfos oi,
                                      const float3 P,
                                      const float3 N,
                                      const bool front_face,
                                      const float3 cam_pos,
                                      const bool check_cam_dist,
                                      const float3 view_dir)
{
#ifdef MAT_NO_DECAL
  return false;
#else
  int slot = uni.pipeline_buf.decal_cutout_head;
  if (slot < 0) {
    return false;
  }
  const float3 geom_n = front_face ? safe_normalize(N) : -safe_normalize(N);
  const bool has_view_dir = dot(view_dir, view_dir) > 1e-4f;
  for (int iter = 0; iter < 128 && slot >= 0 && slot < 128; iter++) {
    const DecalGPUData d = uni.decal_buf[slot];
    const uint packed_meta = uint(d._pad_end);
    const int tex_slot = int(packed_meta & 0xFFFFu);
    const int next_raw = int((packed_meta >> 16) & 0xFFFFu);
    const int next_slot = (next_raw == 0xFFFF) ? -1 : next_raw;

    if (d.use_layer_mask != 0 && (oi.decal_layer_mask & d.object_layer_mask) == 0u) {
      slot = next_slot;
      continue;
    }
    if (d.collection_bit != 0u) {
      const bool in_coll = (oi.decal_collection_bits & d.collection_bit) != 0u;
      if ((d.linking_mode == 0 && !in_coll) || (d.linking_mode == 1 && in_coll)) {
        slot = next_slot;
        continue;
      }
    }

    const float3 p_local = (d.world_to_decal * float4(P, 1.0f)).xyz;
    const float3 sz = max(d.size_opacity.xyz, float3(1e-4f));
    const float3 pos_ds = p_local / sz + 0.5f;
    if (pos_ds.x >= 0.0f && pos_ds.x <= 1.0f && pos_ds.y >= 0.0f && pos_ds.y <= 1.0f &&
        pos_ds.z >= 0.0f && pos_ds.z <= 1.0f)
    {
      const float3 d_right = safe_normalize(d.normal_to_world[0].xyz);
      const float3 d_up = safe_normalize(d.normal_to_world[1].xyz);
      const float3 d_back = safe_normalize(d.normal_to_world[2].xyz);
      const bool is_tri = (d.flags0 & (1 << 1)) != 0;
      const bool is_wrap = !is_tri && (d.flags0 & (1 << 0)) != 0;
      float2 decal_uv_ds = pos_ds.xy;
      float3 wrap_t = d_right;
      float3 wrap_b = d_up;
      float3 wrap_n = d_back;
      if (is_wrap) {
        const float depth_01 = 0.5f - p_local.z / sz.z;
        const float d_meters = (depth_01 - d.proj_params0.y) * sz.z;
        const float2 n_xy = float2(dot(geom_n, d_right), dot(geom_n, d_up));
        const float slope_align = dot(p_local.xy, n_xy);
        const float front_w = (d_meters >= 0.0f) ?
                                  1.0f :
                                  saturate(-slope_align / max(0.05f * min(sz.x, sz.y), 1e-4f));
        const float2 wrap_off = n_xy * ((d_meters * front_w * d.proj_params0.x) /
                                        (1.0f + max(dot(geom_n, d_back), 0.0f)));
        decal_uv_ds = (p_local.xy + wrap_off) / sz.xy + 0.5f;

        const float c = dot(wrap_n, geom_n);
        if (c > -0.99f) {
          const float inv_one_plus_c = 1.0f / max(1.0f + c, 1e-3f);
          wrap_t = safe_normalize(
              wrap_t - (dot(wrap_t, geom_n) * inv_one_plus_c) * (wrap_n + geom_n));
          wrap_b = safe_normalize(
              wrap_b - (dot(wrap_b, geom_n) * inv_one_plus_c) * (wrap_n + geom_n));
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
        slot = next_slot;
        continue;
      }

      float fade = d.size_opacity.w;
      const float edge_fade = d.pivot_edge_fade.w;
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
      if ((d.flags0 & (1 << 15)) != 0) {
        const float cos_theta = dot(geom_n, d_back);
        const float cos_start = d.fade_params.x;
        const float cos_end = d.fade_params.y;
        fade *= (cos_start <= cos_end + 1e-5f) ? ((cos_theta >= cos_end) ? 1.0f : 0.0f) :
                                                 smoothstep(cos_end, cos_start, cos_theta);
      }
      if (check_cam_dist && d.fade_params.z > 1e-3f) {
        const float draw_dist = d.fade_params.z;
        const float dist_cam = length(P - cam_pos);
        const float start_dist = draw_dist * d.fade_params.w;
        fade *= (start_dist >= draw_dist - 1e-4f) ?
                    ((dist_cam <= draw_dist) ? 1.0f : 0.0f) :
                    (1.0f - smoothstep(start_dist, draw_dist, dist_cam));
      }

      if (fade > 1e-4f) {
        /* Textureless cutout projector punches a solid box hole (opacity * alpha >= threshold). */
        float raw_a = 1.0f;
        bool pom_clipped = false;
        if (tex_slot != 0xFFFF) {
          const float2 uv_scale = d.uv_scale_bias.xy;
          const float2 uv_bias = d.uv_scale_bias.zw;
          const bool use_custom = (d.flags0 & (1 << 3)) != 0 && (d.tex_flags & (1u << 1u)) != 0u;
          const int alpha_ch = d.custom_alpha_channel;
          const bool can_pom = has_view_dir && d.height_parallax_mode > 0 &&
                               d.height_params.y > 1e-5f &&
                               (d.height_source == 1 ||
                                (d.height_source == 2 && !use_custom &&
                                 (d.tex_flags & (1u << 0u)) != 0u));
          if (is_tri) {
            float2 tri_tiling = float2(d.proj_params0.w, d.proj_params1.x);
            if (tri_tiling.x == 0.0f && tri_tiling.y == 0.0f) {
              tri_tiling = float2(1.0f);
            }
            const bool is_ws = (d.flags0 & (1 << 2)) != 0;
            const float3 tri_co = is_ws ? P : pos_ds;
            const float3 n_loc = float3(dot(geom_n, d_right), dot(geom_n, d_up), dot(geom_n, d_back));
            const float3 tri_norm = is_ws ? geom_n : n_loc;
            float3 tri_w = pow(max(abs(tri_norm), float3(1e-4f)),
                               float3(max(d.proj_params0.z, 1e-2f)));
            tri_w /= (tri_w.x + tri_w.y + tri_w.z + 1e-5f);
            float2 uv_x = (tri_co.zy * uv_scale) * tri_tiling + uv_bias;
            float2 uv_y = (tri_co.xz * uv_scale) * tri_tiling + uv_bias;
            float2 uv_z = (tri_co.xy * uv_scale) * tri_tiling + uv_bias;
            if (can_pom) {
              float3 s_axis = sign(tri_norm);
              s_axis = float3((s_axis.x == 0.0f) ? 1.0f : s_axis.x,
                              (s_axis.y == 0.0f) ? 1.0f : s_axis.y,
                              (s_axis.z == 0.0f) ? 1.0f : s_axis.z);
              const float3 V_space = is_ws ?
                                         view_dir :
                                         float3(dot(view_dir, d_right),
                                                dot(view_dir, d_up),
                                                dot(view_dir, d_back));
              const float2 sc_tri = abs(uv_scale * tri_tiling);
              uv_x = decal_cutout_apply_pom(d,
                                            tex_slot,
                                            uv_x,
                                            float3(V_space.z, V_space.y, V_space.x * s_axis.x),
                                            sc_tri,
                                            use_custom,
                                            alpha_ch);
              uv_y = decal_cutout_apply_pom(d,
                                            tex_slot,
                                            uv_y,
                                            float3(V_space.x, V_space.z, V_space.y * s_axis.y),
                                            sc_tri,
                                            use_custom,
                                            alpha_ch);
              uv_z = decal_cutout_apply_pom(d,
                                            tex_slot,
                                            uv_z,
                                            float3(V_space.x, V_space.y, V_space.z * s_axis.z),
                                            sc_tri,
                                            use_custom,
                                            alpha_ch);
            }
            const float ax = decal_cutout_sample_blurred_alpha(
                d, tex_slot, uv_x, use_custom, alpha_ch);
            const float ay = decal_cutout_sample_blurred_alpha(
                d, tex_slot, uv_y, use_custom, alpha_ch);
            const float az = decal_cutout_sample_blurred_alpha(
                d, tex_slot, uv_z, use_custom, alpha_ch);
            raw_a = ax * tri_w.x + ay * tri_w.y + az * tri_w.z;
          }
          else {
            float2 uv = decal_uv_ds * uv_scale + uv_bias;
            if (can_pom) {
              const float3 V_ts = is_wrap ?
                                      float3(dot(view_dir, wrap_t),
                                             dot(view_dir, wrap_b),
                                             dot(view_dir, wrap_n)) :
                                      float3(dot(view_dir, d_right),
                                             dot(view_dir, d_up),
                                             dot(view_dir, d_back));
              uv = decal_cutout_apply_pom(
                  d, tex_slot, uv, V_ts, abs(uv_scale), use_custom, alpha_ch);
              if ((d.flags0 & (1 << 12)) != 0) {
                const float2 uv_min = min(uv_bias, uv_bias + uv_scale);
                const float2 uv_max = max(uv_bias, uv_bias + uv_scale);
                if (uv.x < uv_min.x || uv.x > uv_max.x || uv.y < uv_min.y || uv.y > uv_max.y) {
                  pom_clipped = true;
                }
              }
            }
            if (!pom_clipped) {
              raw_a = decal_cutout_sample_blurred_alpha(d, tex_slot, uv, use_custom, alpha_ch);
            }
          }
        }
        if (!pom_clipped) {
          float active_a = saturate(raw_a * d.base_color.a * d.alpha_params.x);
          const float sharpness = d.alpha_params.y;
          if (sharpness > 1.0f) {
            const float hw = 0.5f / sharpness;
            active_a = smoothstep(saturate(0.5f - hw), saturate(0.5f + hw), active_a);
          }
          const float base_da = saturate(active_a * fade);
          if (base_da > 1e-4f && base_da >= d.emission_color.w) {
            return true;
          }
        }
      }
    }
    slot = next_slot;
  }
  return false;
#endif
}

bool decal_cutout_should_discard(const Uniform &uni,
                                 const ObjectInfos oi,
                                 const float3 P,
                                 const float3 N,
                                 const bool front_face,
                                 const float3 cam_pos,
                                 const bool check_cam_dist)
{
  const float3 view_dir = check_cam_dist ? safe_normalize(cam_pos - P) : float3(0.0f);
  return decal_cutout_should_discard_view(
      uni, oi, P, N, front_face, cam_pos, check_cam_dist, view_dir);
}

}  // namespace eevee

float3 shadow_position_vector_get(float3 view_position, ShadowRenderView view)
{
  if (view.is_directional) {
    return float3(0.0f, 0.0f, -view_position.z - view.clip_near);
  }
  return view_position;
}

/* In order to support physical clipping, we pass a vector to the fragment shader that then clips
 * each fragment using a unit sphere test. This allows to support both point light and area light
 * clipping at the same time. */
float3 shadow_clip_vector_get(float3 view_position, float clip_distance_inv)
{
  if (clip_distance_inv == 0.0f) {
    /* No clipping. */
    return float3(2.0f);
  }
  /* Punctual shadow case. */
  return view_position * clip_distance_inv;
}
