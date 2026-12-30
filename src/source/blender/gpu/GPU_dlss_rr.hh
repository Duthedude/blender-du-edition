/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup gpu
 *
 * Cross-backend API for NVIDIA DLSS Ray Reconstruction (DLSS-D / Vulkan NGX).
 */

#pragma once

#include "BLI_math_vector_types.hh"
#include "GPU_texture.hh"

namespace blender::gpu {

enum class GPUDLSSRRPreset : int {
  AUTO = 0,
  TRANSFORMER_E = 1,
  CNN_D = 2,
  RR2_F = 3,
};

enum class GPUDLSSRRQuality : int {
  DLAA = 0,
  QUALITY = 1,
  BALANCED = 2,
  PERFORMANCE = 3,
  ULTRA_PERFORMANCE = 4,
};

struct GPUDLSSRREvalDesc {
  Texture *color_in = nullptr;         /* RGBA16F HDR noisy (render_extent) */
  Texture *color_out = nullptr;        /* RGBA16F HDR denoised/upscaled (output_extent) */
  Texture *diffuse_albedo = nullptr;   /* RGBA16F (render_extent) */
  Texture *specular_albedo = nullptr;  /* RGBA16F (render_extent) */
  Texture *normal_roughness = nullptr;    /* RGBA16F (camera-space normal xyz + roughness w, render_extent) */
  Texture *linear_depth = nullptr;        /* R32F linear meters (render_extent) */
  Texture *motion_vectors = nullptr;      /* RG16F pixel delta (prev - curr, render_extent) */
  Texture *spec_motion_vectors = nullptr; /* RG16F reflection motion vectors (optional, render_extent) */
  Texture *spec_hit_dist = nullptr;       /* R16F optional (nullable, render_extent) */
  int2 render_extent = int2(0);
  int2 output_extent = int2(0);
  float2 jitter_px = float2(0.0f); /* [-0.5 .. +0.5] render pixels */
  float2 mv_scale = float2(1.0f);
  float frame_delta_ms = 16.67f;
  GPUDLSSRRPreset preset = GPUDLSSRRPreset::AUTO;
  GPUDLSSRRQuality quality = GPUDLSSRRQuality::DLAA;
  bool reset_history = false;
  bool invert_y = true;
};

bool GPU_dlss_rr_is_supported();
const char *GPU_dlss_rr_status_string();
bool GPU_dlss_rr_evaluate(const GPUDLSSRREvalDesc &desc);
void GPU_dlss_rr_release_feature();

}  // namespace blender::gpu
