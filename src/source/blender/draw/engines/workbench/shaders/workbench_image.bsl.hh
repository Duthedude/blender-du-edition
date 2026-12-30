/* SPDX-FileCopyrightText: 2020-2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "gpu_shader_compat.hh"

namespace workbench::color {

struct Texture {
  [[sampler(WB_TEXTURE_SLOT) /*, frequency(batch)*/]] sampler2D imageTexture;
  [[sampler(WB_TILE_ARRAY_SLOT) /*, frequency(batch)*/]] sampler2DArray imageTileArray;
  [[sampler(WB_TILE_DATA_SLOT) /*, frequency(batch)*/]] sampler1DArray imageTileData;
  [[sampler(WB_ALPHA_TEXTURE_SLOT) /*, frequency(batch)*/]] sampler2D alphaTexture;
  [[push_constant]] bool is_image_tile;
  [[push_constant]] bool image_premult;
  [[push_constant]] float image_transparency_cutoff;
  /* Packed flags:
   * bit 0: apply_base_color (1 = TEXTURE color mode, 0 = Solid/Material/Object/Random alpha clip)
   * bit 1: use_separate_alpha_tex (sample alphaTexture instead of imageTexture)
   * bit 2: invert_alpha (1.0 - a)
   * bits 3..5: alpha_channel (0=R, 1=G, 2=B, 3=A, 4=Luma) */
  [[push_constant]] int image_alpha_flags;
  [[push_constant]] float4 alpha_uv_transform;
};

/* TODO(fclem): deduplicate code. */
bool tile_lookup(float3 &co, sampler1DArray map)
{
  float2 tile_pos = floor(co.xy);

  if (tile_pos.x < 0 || tile_pos.y < 0 || tile_pos.x >= 10) {
    return false;
  }

  float tile = 10.0f * tile_pos.y + tile_pos.x;
  if (tile >= textureSize(map, 0).x) {
    return false;
  }

  /* Fetch tile information. */
  float tile_layer = texelFetch(map, int2(int(tile), 0), 0).x;
  if (tile_layer < 0.0f) {
    return false;
  }

  float4 tile_info = texelFetch(map, int2(int(tile), 1), 0);

  co = float3(((co.xy - tile_pos) * tile_info.zw) + tile_info.xy, tile_layer);
  return true;
}

float image_extract_alpha_channel(float4 s, int channel)
{
  if (channel == 0) {
    return s.r;
  }
  if (channel == 1) {
    return s.g;
  }
  if (channel == 2) {
    return s.b;
  }
  if (channel == 4) {
    return dot(s.rgb, float3(0.2126f, 0.7152f, 0.0722f));
  }
  return s.a;
}

float3 image_color([[resource_table]] Texture &srt, float2 uvs, float3 fallback_color)
{
  const bool apply_base = (srt.image_alpha_flags & 1) != 0;
  const bool use_sep_alpha = (srt.image_alpha_flags & 2) != 0;
  const bool invert_alpha = (srt.image_alpha_flags & 4) != 0;
  const int alpha_chan = (srt.image_alpha_flags >> 3) & 7;
  const bool do_clip = srt.image_transparency_cutoff > -1e10f;

  float4 color = float4(fallback_color, 1.0f);
  if (apply_base || (do_clip && !use_sep_alpha)) {
    float3 co = float3(uvs, 0.0f);
    if (srt.is_image_tile) {
      if (tile_lookup(co, srt.imageTileData)) {
        color = texture(srt.imageTileArray, co);
      }
      else {
        color = float4(1.0f, 0.0f, 1.0f, 1.0f);
      }
    }
    else {
      color = texture(srt.imageTexture, uvs);
    }

    /* Un-pre-multiply if stored multiplied, since straight alpha is expected by shaders. */
    if (srt.image_premult && !(color.a == 0.0f || color.a == 1.0f)) {
      color.rgb /= color.a;
    }
  }

  if (do_clip) {
    float4 alpha_samp = color;
    if (use_sep_alpha) {
      float2 a_uv = uvs * srt.alpha_uv_transform.xy + srt.alpha_uv_transform.zw;
      alpha_samp = texture(srt.alphaTexture, a_uv);
    }
    float a = image_extract_alpha_channel(alpha_samp, alpha_chan);
    if (invert_alpha) {
      a = 1.0f - a;
    }
    if (a < srt.image_transparency_cutoff) {
      gpu_discard_fragment();
    }
  }

  return apply_base ? color.rgb : fallback_color;
}

}  // namespace workbench::color
