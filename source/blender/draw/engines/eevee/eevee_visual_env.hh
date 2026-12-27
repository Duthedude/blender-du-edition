/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Visual Environment compute passes for EEVEE:
 * - Physically Based Sky (Unity HDRP port) + live World SphereProbe bake
 * - 2D Cloud Layer (curved dome cirrus/altostratus) & 3D Volumetric Clouds (64^3 Perlin-Worley
 *   LUT, curved planet shell, half-res + temporal reprojection, Beer-Powder + multi-scattering)
 * - Screen-space Fog / Linear Fog (never extinguishes SUN)
 */

#pragma once

#include "DRW_gpu_wrapper.hh"
#include "draw_pass.hh"

#include "eevee_visual_env_shared.hh"

namespace blender::eevee {

using namespace draw;

class Instance;

using VisualEnvDataBuf = draw::UniformBuffer<VisualEnvData>;

class VisualEnvironment {
 private:
  Instance &inst_;

  bool pbr_sky_enabled_ = false;
  bool cloud_layer_enabled_ = false;
  bool clouds_enabled_ = false;
  bool fog_enabled_ = false;
  int sun_count_ = 0;
  bool prev_sun_active_ = false;
  float primary_sun_energy_ = 0.0f;
  float3 primary_sun_dir_ = float3(0.0f, 0.0f, 1.0f);
  float3 primary_sun_color_ = float3(0.0f);
  float4 sun_dirs_energy_[4] = {};
  float4 sun_colors_size_[4] = {};
  float world_ibl_scale_ = 1.0f;
  float prev_world_ibl_scale_ = -1.0f;
  uint64_t pbs_probe_hash_ = 0;
  uint64_t prev_pbs_probe_hash_ = 0;
  uint64_t clouds_hist_hash_ = 0;
  uint64_t prev_clouds_hist_hash_ = 0;
  VisualEnvDataBuf data_;
  TextureFromPool raw_clouds_tx_ = {"visual_env_raw_clouds_tx"};

  /* Tileable 64^3 RGBA8 Perlin-Worley + Worley FBM 3D noise texture for Volumetric Clouds. */
  gpu::Texture *cloud_noise_3d_tx_ = nullptr;
  gpu::Texture *dummy_noise_3d_tx_ = nullptr;

  /* Zero-copy ping-pong history for half-res temporal Volumetric Clouds. */
  draw::Texture clouds_hist_tx_[2] = {{"VE_CloudsHist0"}, {"VE_CloudsHist1"}};
  draw::Texture dummy_clouds_hist_tx_ = {"VE_DummyCloudsHist"};
  gpu::Texture *hist_read_ptr_ = nullptr;
  gpu::Texture *hist_write_ptr_ = nullptr;
  int hist_idx_ = 0;
  int2 hist_extent_ = int2(0);
  bool hist_valid_ = false;
  uint32_t frame_counter_ = 0;
  float4x4 history_persmat_ = float4x4::identity();

  PassSimple pbr_sky_pass_ = {"VisualEnvPbrSky"};
  PassSimple pbr_sky_probe_pass_ = {"VisualEnvPbrSkyProbe"};
  PassSimple clouds_pass_ = {"VisualEnvCloudsTrace"};
  PassSimple clouds_resolve_pass_ = {"VisualEnvCloudsResolve"};
  PassSimple fog_pass_ = {"VisualEnvFog"};
  int3 dispatch_size_ = int3(1);
  int3 half_dispatch_size_ = int3(1);

  void collect_suns();
  void ensure_cloud_noise_textures();
  gpu::Texture *active_cloud_noise_tx() const
  {
    return cloud_noise_3d_tx_ ? cloud_noise_3d_tx_ : dummy_noise_3d_tx_;
  }

 public:
  VisualEnvironment(Instance &inst) : inst_(inst) {}
  ~VisualEnvironment();

  void init();
  void sync();
  void render_pbr_sky(View &view, int2 extent);
  void render_pbr_sky_probe(View &view);
  void render_clouds(View &view, int2 extent);
  void render_fog(View &view, int2 extent);

  bool pbr_sky_enabled() const
  {
    return pbr_sky_enabled_;
  }
  bool has_active_sun() const
  {
    return sun_count_ > 0;
  }
  int sun_count() const
  {
    return sun_count_;
  }
  float primary_sun_energy() const
  {
    return primary_sun_energy_;
  }
  float world_ibl_scale() const
  {
    return world_ibl_scale_;
  }
  bool world_probe_needs_update();
  bool cloud_layer_enabled() const
  {
    return cloud_layer_enabled_;
  }
  bool clouds_enabled() const
  {
    return clouds_enabled_;
  }
  bool any_clouds_enabled() const
  {
    return cloud_layer_enabled_ || clouds_enabled_;
  }
  bool fog_enabled() const
  {
    return fog_enabled_;
  }
  bool enabled() const
  {
    return pbr_sky_enabled_ || cloud_layer_enabled_ || clouds_enabled_ || fog_enabled_;
  }
};

}  // namespace blender::eevee
