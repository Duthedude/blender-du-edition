/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Native GPUMaterial deferred G-Buffer shading from Virtual Geometry (Nanite) Visibility Buffer.
 * Evaluates arbitrary Blender Shader Editor node trees (Principled BSDF, Procedural, Bump,
 * Normal Map, Mix Shader, ColorRamp, SSS, Coat, Sheen, ORCO, Object Info, AOVs, Cryptomatte)
 * with exact 2x2 quad-coherent derivatives and 100% parity with standard EEVEE meshes.
 */

#pragma once

#include "eevee_attributes_vg_lib.bsl.hh" /* IWYU pragma: export */
#include "eevee_cryptomatte.bsl.hh"
#include "eevee_gbuffer_write.bsl.hh"
#include "eevee_hiz.bsl.hh"
#include "eevee_nodetree_frag_lib.bsl.hh"
#include "eevee_sampling_lib.bsl.hh"
#include "eevee_surf_common.bsl.hh"
#include "eevee_thickness_lib.bsl.hh"
#include "eevee_vg_deferred_lib.bsl.hh"

float4 closure_to_rgba_vg(KernelGlobals &kg, ShadingData &sd, Closure /*cl*/)
{
  float4 out_color;
  out_color.rgb = sd.emission;
  out_color.a = saturate(1.0f - average(sd.transmittance));

  if (!kg.pipe.is_occupancy_pipe) [[static_branch]] {
    float noise = kg.util_tx.fetch(sd.frag_co.xy, UTIL_BLUE_NOISE_LAYER).r;
    float closure_rand = fract(noise + kg.sampling.rng_1D_get(SAMPLING_CLOSURE));
    closure_weights_reset(kg, sd, closure_rand);
  }
  else {
    closure_weights_reset(kg, sd, 0.0f);
  }
  return out_color;
}

void fragment_displacement_vg([[maybe_unused]] KernelGlobals &kg, [[maybe_unused]] ShadingData &sd)
{
#ifdef MAT_DISPLACEMENT_BUMP
  constexpr float bump_filter_width = 0.1f;
  float2 dHd;
  dF_branch(dot(nodetree_displacement(kg, sd), sd.N + dF_impl(sd.N)), bump_filter_width, dHd);
  float3 dPdx = gpu_dfdx(sd.P) * derivative_scale_get(kg);
  float3 dPdy = gpu_dfdy(sd.P) * derivative_scale_get(kg);
  float3 Rx = cross(dPdy, sd.N);
  float3 Ry = cross(sd.N, dPdx);
  float det = dot(dPdx, Rx);
  float3 surfgrad = dHd.x * Rx + dHd.y * Ry;
  float facing = sd.front_facing ? 1.0f : -1.0f;
  sd.N = normalize(bump_filter_width * abs(det) * sd.N - facing * sign(det) * surfgrad);
#endif
}

namespace eevee {

struct SurfaceVGDeferred {
  [[image(GBUF_CLOSURE_SLOT, write, UNORM_10_10_10_2)]] image2DArray gbuf_closure_img;
  [[image(GBUF_NORMAL_SLOT, write, UNORM_16_16)]] image2DArray gbuf_normal_img;
  [[image(GBUF_HEADER_SLOT, write, UINT_32)]] uimage2DArray gbuf_header_img;

  void write_closure_data(int2 texel, int layer, float4 data)
  {
    imageStoreFast(gbuf_closure_img, int3(texel, layer - GBUF_CLOSURE_FB_LAYER_COUNT), data);
  }

  void write_normal_data(int2 texel, int layer, float2 data)
  {
    imageStoreFast(gbuf_normal_img, int3(texel, layer - GBUF_NORMAL_FB_LAYER_COUNT), data.xyyy);
  }

  void write_header_data(int2 texel, int layer, uint data)
  {
    imageStoreFast(gbuf_header_img, int3(texel, layer - GBUF_HEADER_FB_LAYER_COUNT), uint4(data));
  }
};

struct VGDeferredFragOut {
  [[frag_color(0)]] float4 radiance;
  [[frag_color(1), raster_order_group(DEFERRED_GBUFFER_ROG_ID)]] uint gbuf_header;
  [[frag_color(2)]] float2 gbuf_normal;
  [[frag_color(3)]] float4 gbuf_closure1;
  [[frag_color(4)]] float4 gbuf_closure2;
};

[[fragment]] void surf_vg_deferred([[resource_table]] KernelGlobals &kg,
                                   [[resource_table]] PipelineConstants &pipe,
                                   [[resource_table]] SurfaceVGDeferred &srt,
                                   [[resource_table]] const vg::VGDeferredPass &vg_srt,
                                   [[resource_table]] gbuffer::PackParameters &gbuf_params,
                                   [[resource_table]] RenderPassOutput &render_passes,
                                   [[resource_table]] CryptomatteOutput &cryptomatte,
                                   [[resource_table]] const draw::Infos &infos,
                                   [[resource_table]] const draw::View &views,
                                   [[resource_table]] const eevee::HiZ &hiz,
                                   [[resource_table]] const Uniform &uni,
                                   [[resource_table]] const Sampling &sampling,
                                   [[resource_table]] const UtilityTexture &util_tx,
                                   [[in]] const VertOutCommon &interp,
                                   [[frag_coord]] const float4 frag_co,
                                   [[out]] VGDeferredFragOut &frag_out,
                                   [[front_facing]] const bool /*front_face*/)
{
  int2 px = int2(frag_co.xy);
  int2 ext = int2(int(vg_srt.vg_u.screen_params.x), int(vg_srt.vg_u.screen_params.y));

  VGVisibleCluster vc;
  vc.instance_idx = 0u;
  vc.cluster_idx = 0u;
  uint tri_idx = 0u;

  bool is_active = vg::vg_decode_pixel_match(
      vg_srt, hiz, px, ext, vg_srt.vg_target_mat_id, vc, tri_idx);

  /* Quad-coherent helper lane recovery: if this pixel is inactive (sky or other material) but
   * another pixel in the same 2x2 quad belongs to this material, extrapolate that neighbor's
   * triangle so dFdx/dFdy, texture mipmaps, and Bump nodes match hardware rasterization 1:1. */
  if (!is_active) {
    bool quad_has_active = false;
    int2 qx = int2(px.x ^ 1, px.y);
    int2 qy = int2(px.x, px.y ^ 1);
    int2 qd = int2(px.x ^ 1, px.y ^ 1);
    if (vg::vg_decode_pixel_match(vg_srt, hiz, qx, ext, vg_srt.vg_target_mat_id, vc, tri_idx)) {
      quad_has_active = true;
    }
    else if (vg::vg_decode_pixel_match(
                 vg_srt, hiz, qy, ext, vg_srt.vg_target_mat_id, vc, tri_idx))
    {
      quad_has_active = true;
    }
    else if (vg::vg_decode_pixel_match(
                 vg_srt, hiz, qd, ext, vg_srt.vg_target_mat_id, vc, tri_idx))
    {
      quad_has_active = true;
    }
    if (!quad_has_active) {
      gpu_discard_fragment();
      return;
    }
  }

  VGInstanceData inst = vg_srt.instances_buf[vc.instance_idx];
  VGClusterGPU ch = vg_srt.clusters_buf[vc.cluster_idx];
  uint data_len = vg_srt.vg_u.pool_params.x;
  if (ch.offsets.z + tri_idx >= data_len) {
    gpu_discard_fragment();
    return;
  }

  uint idx_word = vg_srt.data_buf[ch.offsets.z + tri_idx];
  uint i0 = idx_word & 0xFFu;
  uint i1 = (idx_word >> 8u) & 0xFFu;
  uint i2 = (idx_word >> 16u) & 0xFFu;
  uint max_v = max(max(i0, i1), i2);
  if (max_v >= 64u || ch.offsets.x + max_v * 2u + 1u >= data_len ||
      ch.offsets.y + max_v * 2u + 1u >= data_len)
  {
    gpu_discard_fragment();
    return;
  }
  if ((inst.cluster_info.w & VG_INST_FLAG_NEG_SCALE) != 0u) {
    uint tmp = i1;
    i1 = i2;
    i2 = tmp;
  }

  float3 p0, p1, p2, n0, n1, n2;
  float2 uv0, uv1, uv2;
  vg::vg_load_vert_bsl(vg_srt, ch, i0, p0, n0, uv0);
  vg::vg_load_vert_bsl(vg_srt, ch, i1, p1, n1, uv1);
  vg::vg_load_vert_bsl(vg_srt, ch, i2, p2, n2, uv2);

  float4x4 mvp = vg_srt.vg_u.persmat * inst.obmat;
  float4 c0 = mvp * float4(p0, 1.0f);
  float4 c1 = mvp * float4(p1, 1.0f);
  float4 c2 = mvp * float4(p2, 1.0f);

  float2 ndc = (frag_co.xy * vg_srt.vg_u.screen_params.zw) * 2.0f - 1.0f;
  float3 bary = vg::vg_bary_homogeneous(c0, c1, c2, ndc);

  float3 lpos = p0 * bary.x + p1 * bary.y + p2 * bary.z;
  float3 wp0 = (inst.obmat * float4(p0, 1.0f)).xyz;
  float3 wp1 = (inst.obmat * float4(p1, 1.0f)).xyz;
  float3 wp2 = (inst.obmat * float4(p2, 1.0f)).xyz;
  float3 wp = wp0 * bary.x + wp1 * bary.y + wp2 * bary.z;

  float3 ln = safe_normalize(n0 * bary.x + n1 * bary.y + n2 * bary.z);
  float3 wn = vg::vg_transform_normal(inst.obmat, ln);
  float2 uv = uv0 * bary.x + uv1 * bary.y + uv2 * bary.z;

  const ViewMatrices view = views.get(0);
  float3 ng_tri = safe_normalize(cross(wp1 - wp0, wp2 - wp0));
  if (dot(ng_tri, ng_tri) < 1e-4f) {
    ng_tri = wn;
  }
  float3 V = view.world_incident_vector(wp);
  bool vg_front_face = (dot(ng_tri, V) >= 0.0f);

  /* Compute exact world-space cotangent frame matching standard EEVEE CD_TANGENT convention:
   * - Built against un-flipped world normal `wn` (node_normal_map applies FrontFacing flip via
   *   sd.front_facing).
   * - Flip `t_sign` when OBJECT_NEGATIVE_SCALE is set to cancel node_normal_map's extra B *= -1. */
  float3 dp1 = wp1 - wp0;
  float3 dp2 = wp2 - wp0;
  float2 duv1 = uv1 - uv0;
  float2 duv2 = uv2 - uv0;
  float det_uv = duv1.x * duv2.y - duv1.y * duv2.x;
  float3 n_oriented = vg_front_face ? wn : -wn;
  float3 T_ws;
  float t_sign = 1.0f;
  if (abs(det_uv) > 1e-10f) {
    float inv_det = 1.0f / det_uv;
    float3 T_raw = (dp1 * duv2.y - dp2 * duv1.y) * inv_det;
    float3 B_raw = (dp2 * duv1.x - dp1 * duv2.x) * inv_det;
    float3 T_ortho = T_raw - wn * dot(wn, T_raw);
    if (dot(T_ortho, T_ortho) > 1e-10f) {
      T_ws = safe_normalize(T_ortho);
      t_sign = (dot(cross(wn, T_ws), B_raw) < 0.0f) ? -1.0f : 1.0f;
    }
    else {
      float3 ref_v = (abs(wn.z) < 0.99f) ? float3(0.0f, 0.0f, 1.0f) : float3(1.0f, 0.0f, 0.0f);
      T_ws = safe_normalize(cross(ref_v, wn));
    }
  }
  else {
    float3 ref_v = (abs(wn.z) < 0.99f) ? float3(0.0f, 0.0f, 1.0f) : float3(1.0f, 0.0f, 0.0f);
    T_ws = safe_normalize(cross(ref_v, wn));
  }

  const uint resource_id = inst.cluster_info.z & 0x7FFFFFFFu;
  ObjectInfos object_infos = infos.get(resource_id);
  if (flag_test(object_infos.flag, OBJECT_NEGATIVE_SCALE)) {
    t_sign = -t_sign;
  }

  ShadingData sd = init_globals(pipe, uni, interp, view, vg_front_face, frag_co);
  sd.P = wp;
  sd.N = n_oriented;
  sd.Ni = n_oriented;
  sd.Ng = vg_front_face ? ng_tri : -ng_tri;
  sd.front_facing = vg_front_face;
  sd.ray_length = distance(wp, view.position());
  sd.resource_id_raw = resource_id;
  {
    float wp_delta = length(gpu_dfdx(wp)) + length(gpu_dfdy(wp));
    float bc_delta = length(gpu_dfdx(bary)) + length(gpu_dfdy(bary));
    float rate_of_change = wp_delta * safe_rcp(bc_delta);
    sd.barycentric_dists = rate_of_change * (1.0f - bary);
    sd.barycentric_coords = bary.xy;
  }

  VGPoint vp;
  vp.uv = float3(uv, 0.0f);
  vp.orco = lpos * object_infos.orco_mul + object_infos.orco_add;
  vp.tangent = float4(T_ws, t_sign);
  attrib_load(vp);

  float noise = util_tx.fetch(frag_co.xy, UTIL_BLUE_NOISE_LAYER).r;
  float closure_rand = fract(noise + sampling.rng_1D_get(SAMPLING_CLOSURE));

  fragment_displacement_vg(kg, sd);

  nodetree_surface(kg, sd, closure_rand);

  /* Discard helper lanes AFTER nodetree_surface so quad derivatives were exact,
   * and BEFORE any imageStore / cryptomatte / GBuffer / framebuffer writes. */
  if (!is_active) {
    gpu_discard_fragment();
    return;
  }

  sd.holdout = saturate(sd.holdout);

  Thickness thickness = Thickness::from(nodetree_thickness(kg, sd),
                                        ThicknessMode(kg.nt.node_tree.thickness_mode));

  float alpha = 1.0f - average(sd.transmittance);
  float alpha_rcp = safe_rcp(alpha);

  eObjectInfoFlag ob_flag = kg.object_infos_get(sd).flag;
  if (flag_test(ob_flag, OBJECT_HOLDOUT)) {
    sd.holdout = 1.0f;
    alpha_rcp = 0.0f;
  }

  sd.emission *= alpha_rcp;

  int2 out_texel = int2(frag_co.xy);
  bool use_light_linking = receiver_light_set_get(object_infos) != 0;
  bool use_terminator_offset = object_infos.shadow_terminator_normal_offset > 0.0f;

  /* ----- Render Passes output ----- */
  cryptomatte.store(out_texel, kg.nt.node_tree.crypto_hash, resource_id);
  render_passes.store_color(
      out_texel, uni.uniform_buf.render_pass.emission_id, float4(sd.emission, 1.0f));

  /* ----- GBuffer output (exact match with eevee_surf_deferred.bsl.hh) ----- */
  gbuffer::InputClosures gbuf_data;
  if (pipe.closure_bin_count == 0) [[static_branch]] {
    gbuf_data.closure[0] = ClosureUndetermined{};
  }
  for (int i = 0; i < 3; i++) [[unroll]] {
    if (pipe.closure_bin_count > i) [[static_branch]] {
      gbuf_data.closure[i] = sd.closure_get_resolved(kg.pipe, i, alpha_rcp);
    }
  }
  const bool use_object_id = pipe.use_sss || use_light_linking || use_terminator_offset;

  float3 gbuffer_dither = sampling.rng_3D_get(SAMPLING_GBUFFER_U);
  gbuffer::Packed gbuf = gbuffer::pack(
      gbuf_params, gbuf_data, sd.Ng, sd.N, thickness, use_object_id);
  if (gbuf.header != 0u && bool(kg.nt.node_tree.no_decal)) {
    gbuf.header |= gbuffer::Header::GBUFFER_NO_DECAL_BIT;
  }

  frag_out.gbuf_header = gbuf.header;
  frag_out.gbuf_closure1 = gbuffer::closure_data_layer_dither_round_to_nearest(
      gbuf.closure[0], frag_co.xy, 0u, gbuffer_dither);
  frag_out.gbuf_closure2 = gbuffer::closure_data_layer_dither_round_to_nearest(
      gbuf.closure[1], frag_co.xy, 1u, gbuffer_dither);
  frag_out.gbuf_normal = gbuf.normal[0];

  if (gbuf_params.gbuffer_layer_max >= 2) [[static_branch]] {
    if (!gbuf_params.gbuffer_simple_layout) [[static_branch]] {
      if (flag_test(gbuf.used_layers, CLOSURE_DATA_2)) {
        srt.write_closure_data(out_texel,
                               2,
                               gbuffer::closure_data_layer_dither_flush_to_zero(
                                   gbuf.closure[2], frag_co.xy, 2u, gbuffer_dither));
      }
      if (flag_test(gbuf.used_layers, CLOSURE_DATA_3)) {
        srt.write_closure_data(out_texel,
                               3,
                               gbuffer::closure_data_layer_dither_flush_to_zero(
                                   gbuf.closure[3], frag_co.xy, 3u, gbuffer_dither));
      }
    }
    if (flag_test(gbuf.used_layers, NORMAL_DATA_1)) {
      srt.write_normal_data(out_texel, 1, gbuf.normal[1]);
    }
  }
  if (gbuf_params.gbuffer_layer_max >= 3) [[static_branch]] {
    if (flag_test(gbuf.used_layers, CLOSURE_DATA_4)) {
      srt.write_closure_data(out_texel,
                             4,
                             gbuffer::closure_data_layer_dither_flush_to_zero(
                                 gbuf.closure[4], frag_co.xy, 4u, gbuffer_dither));
    }
    if (flag_test(gbuf.used_layers, CLOSURE_DATA_5)) {
      srt.write_closure_data(out_texel,
                             5,
                             gbuffer::closure_data_layer_dither_flush_to_zero(
                                 gbuf.closure[5], frag_co.xy, 5u, gbuffer_dither));
    }
    if (flag_test(gbuf.used_layers, NORMAL_DATA_2)) {
      srt.write_normal_data(out_texel, 2, gbuf.normal[2]);
    }
  }

  if (pipe.use_additional_data) [[static_branch]] {
    if (flag_test(gbuf.used_layers, ADDITIONAL_DATA)) {
      srt.write_normal_data(
          out_texel, uni.pipeline_buf.gbuffer_additional_data_layer_id, gbuf.additional_info);
    }
  }

  if (flag_test(gbuf.used_layers, OBJECT_ID)) {
    srt.write_header_data(out_texel, 1, resource_id);
  }

  frag_out.radiance = float4(sd.emission, 0.0f);
  frag_out.radiance.rgb *= 1.0f - sd.holdout;
  frag_out.radiance.a = sd.holdout;
}

}  // namespace eevee
