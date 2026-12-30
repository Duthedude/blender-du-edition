/* SPDX-FileCopyrightText: 2022 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "eevee_uniform_shared.hh"

namespace eevee {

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

struct Uniform {
  [[uniform(UNIFORM_BUF_SLOT)]] const UniformData &uniform_buf;
  [[uniform(PIPELINE_BUF_SLOT)]] const PipelineInfoData &pipeline_buf;
  [[uniform(RAYTRACE_BUF_SLOT)]] const RayTraceData &raytrace_buf;
  [[storage(DECAL_BUF_SLOT, read)]] const DecalGPUData (&decal_buf)[];
};

}  // namespace eevee
