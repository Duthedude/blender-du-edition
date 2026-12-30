/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Visual Environment compute passes for EEVEE:
 * - Physically Based Sky (Unity HDRP port) + live World SphereProbe bake
 * - Expanse v1.7.4 Volumetric Clouds (6-channel tileable procedural noises, 16-pt Height LUT,
 *   STBN blue noise, interactive depth occlusion & flythrough, 5-tap Catmull-Rom + depth-bilateral
 *   temporal reprojection, Cloud Shadow Map + Blur, Cloud Reflection Map for IBL/RTR/RTGI)
 * - 2D Cloud Layer & Screen-space / Volumetric Fog
 */

#pragma once

#include "DRW_gpu_wrapper.hh"
#include "draw_pass.hh"

#include "eevee_visual_env_shared.hh"

namespace blender::eevee {

using namespace draw;

class Instance;

using VisualEnvDataBuf = draw::UniformBuffer<VisualEnvData>;
using CloudLayerDataBuf = draw::UniformBuffer<CloudLayerData>;

struct CustomCloudLayerGPU {
  bool active = false;
  bool is_3d = true;
  bool casts_shadows = false;
  CloudLayerDataBuf ubo;
  gpu::Texture *slot_tx[6] = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
  uint64_t slot_hash[6] = {0, 0, 0, 0, 0, 0};
  PassSimple trace_pass = {"VE_CloudLayerTrace"};
  PassSimple resolve_pass = {"VE_CloudLayerResolve"};
  PassSimple shadow_pass = {"VE_CloudLayerShadow"};
  PassSimple refl_pass = {"VE_CloudLayerRefl"};

  void free_textures();
};

class VisualEnvironment {
 private:
  Instance &inst_;

  bool pbr_sky_enabled_ = false;
  bool cloud_layer_enabled_ = false;
  bool clouds_enabled_ = false;
  bool base_clouds_enabled_ = false;
  bool base_cloud_reproj_ = false;
  bool any_custom_reproj_ = false;
  bool any_cloud_reproj_ = false;
  bool base_cloud_shadows_enabled_ = false;
  int custom_layer_count_ = 0;
  uint64_t last_noise_gen_ = 0;
  bool any_noise_pending_ = false;
  bool cloud_shadows_enabled_ = false;
  bool fog_enabled_ = false;
  bool vol_fog_enabled_ = false;
  bool vol_fog_rt_enabled_ = false;
  bool vol_fog_tag_enabled_ = false;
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
  uint64_t cloud_refl_hash_ = 0;
  uint64_t prev_cloud_refl_hash_ = 0;
  uint64_t cloud_shadow_hash_ = 0;
  uint64_t prev_cloud_shadow_hash_ = 0;
  VisualEnvDataBuf data_;

  TextureFromPool raw_clouds_tx_ = {"visual_env_raw_clouds_tx"};
  TextureFromPool raw_clouds_depth_tx_ = {"visual_env_raw_clouds_depth_tx"};
  TextureFromPool vol_fog_tx_ = {"visual_env_vol_fog_tx"};

  /* Expanse 6-channel canonical GPU noise set (uploaded lazily once from BKE singleton). */
  gpu::Texture *cloud_cov_tx_ = nullptr;
  gpu::Texture *cloud_base_tx_ = nullptr;
  gpu::Texture *cloud_struct_tx_ = nullptr;
  gpu::Texture *cloud_detail_tx_ = nullptr;
  gpu::Texture *cloud_warp_tx_ = nullptr;
  gpu::Texture *cloud_stbn_tx_ = nullptr;
  gpu::Texture *dummy_2d_tx_ = nullptr;
  gpu::Texture *dummy_3d_tx_ = nullptr;
  gpu::Texture *dummy_shadow_tx_ = nullptr;
  gpu::Texture *dummy_refl_tx_ = nullptr;

  /* Persistent Cloud Shadow Map (512^2 RG16F + ping-pong blur) & Reflection Map (512x256 RGBA16F). */
  draw::Texture cloud_shadow_tx_ = {"VE_CloudShadow"};
  draw::Texture cloud_shadow_tmp_tx_ = {"VE_CloudShadowTmp"};
  draw::Texture cloud_refl_tx_ = {"VE_CloudRefl"};
  draw::Texture cloud_refl_depth_tx_ = {"VE_CloudReflDepth"};

  /* Per-layer GPU state (up to VE_MAX_CUSTOM_CLOUD_LAYERS = 8) & 2D array history for compositor. */
  CustomCloudLayerGPU custom_layers_[VE_MAX_CUSTOM_CLOUD_LAYERS];
  draw::Texture custom_col_arr_[2] = {{"VE_CustomCloudsCol0"}, {"VE_CustomCloudsCol1"}};
  draw::Texture custom_dep_arr_[2] = {{"VE_CustomCloudsDep0"}, {"VE_CustomCloudsDep1"}};
  gpu::Texture *custom_col_read_ptr_ = nullptr;
  gpu::Texture *custom_col_write_ptr_ = nullptr;
  gpu::Texture *custom_dep_read_ptr_ = nullptr;
  gpu::Texture *custom_dep_write_ptr_ = nullptr;
  int custom_arr_layers_ = 0;
  int2 custom_arr_extent_ = int2(0);

  /* Zero-copy ping-pong history for temporal Volumetric Clouds (separate RGB+T and Depth). */
  draw::Texture clouds_hist_tx_[2] = {{"VE_CloudsHist0"}, {"VE_CloudsHist1"}};
  draw::Texture clouds_depth_hist_tx_[2] = {{"VE_CloudsDepthHist0"}, {"VE_CloudsDepthHist1"}};
  draw::Texture dummy_clouds_hist_tx_ = {"VE_DummyCloudsHist"};
  draw::Texture dummy_clouds_depth_hist_tx_ = {"VE_DummyCloudsDepthHist"};
  gpu::Texture *hist_read_ptr_ = nullptr;
  gpu::Texture *hist_write_ptr_ = nullptr;
  gpu::Texture *depth_hist_read_ptr_ = nullptr;
  gpu::Texture *depth_hist_write_ptr_ = nullptr;
  int hist_idx_ = 0;
  int2 hist_extent_ = int2(0);
  bool hist_valid_ = false;
  uint32_t frame_counter_ = 0;
  float4x4 history_persmat_ = float4x4::identity();
  float prev_time_sec_ = 0.0f;
  bool has_prev_time_ = false;

  /* Zero-copy ping-pong history for temporal half-res Volumetric Fog. */
  draw::Texture vol_fog_hist_tx_[2] = {{"VE_VolFogHist0"}, {"VE_VolFogHist1"}};
  draw::Texture vol_fog_depth_hist_tx_[2] = {{"VE_VolFogDepth0"}, {"VE_VolFogDepth1"}};
  gpu::Texture *vol_fog_hist_read_ptr_ = nullptr;
  gpu::Texture *vol_fog_hist_write_ptr_ = nullptr;
  gpu::Texture *vol_fog_depth_read_ptr_ = nullptr;
  gpu::Texture *vol_fog_depth_write_ptr_ = nullptr;
  int vol_fog_hist_idx_ = 0;
  int2 vol_fog_hist_extent_ = int2(0);
  bool vol_fog_hist_valid_ = false;
  uint64_t vol_fog_hash_ = 0;
  uint64_t prev_vol_fog_hash_ = 0;
  float4x4 vol_fog_history_persmat_ = float4x4::identity();

  PassSimple pbr_sky_pass_ = {"VisualEnvPbrSky"};
  PassSimple pbr_sky_probe_pass_ = {"VisualEnvPbrSkyProbe"};
  PassSimple clouds_probe_overlay_pass_ = {"VisualEnvCloudsProbeOverlay"};
  PassSimple cloud_shadow_pass_ = {"VisualEnvCloudShadow"};
  PassSimple cloud_shadow_blur_h_pass_ = {"VisualEnvCloudShadowBlurH"};
  PassSimple cloud_shadow_blur_v_pass_ = {"VisualEnvCloudShadowBlurV"};
  PassSimple cloud_refl_pass_ = {"VisualEnvCloudRefl"};
  PassSimple clouds_pass_ = {"VisualEnvCloudsTrace"};
  PassSimple clouds_resolve_pass_ = {"VisualEnvCloudsResolve"};
  PassSimple clouds_composite_pass_ = {"VisualEnvCloudsComposite"};
  PassSimple fog_pass_ = {"VisualEnvFog"};
  PassSimple vol_fog_trace_pass_ = {"VisualEnvVolFogTrace"};
  PassSimple vol_fog_trace_rt_pass_ = {"VisualEnvVolFogTraceRT"};
  PassSimple vol_fog_temporal_pass_ = {"VisualEnvVolFogTemporal"};
  PassSimple vol_fog_resolve_pass_ = {"VisualEnvVolFogResolve"};
  int3 dispatch_size_ = int3(1);
  int3 trace_dispatch_size_ = int3(1);
  int3 vol_fog_half_dispatch_size_ = int3(1);
  int3 vol_fog_tag_dispatch_size_ = int3(1);
  int cloud_band_y_ = 0;
  int vol_fog_band_y_ = 0;

  void collect_suns();
  void ensure_cloud_noise_textures();
  void ensure_dummy_textures();

  gpu::Texture *active_cov_tx() const
  {
    return cloud_cov_tx_ ? cloud_cov_tx_ : dummy_2d_tx_;
  }
  gpu::Texture *active_base_tx() const
  {
    return cloud_base_tx_ ? cloud_base_tx_ : dummy_3d_tx_;
  }
  gpu::Texture *active_struct_tx() const
  {
    return cloud_struct_tx_ ? cloud_struct_tx_ : dummy_3d_tx_;
  }
  gpu::Texture *active_detail_tx() const
  {
    return cloud_detail_tx_ ? cloud_detail_tx_ : dummy_3d_tx_;
  }
  gpu::Texture *active_warp_tx() const
  {
    return cloud_warp_tx_ ? cloud_warp_tx_ : dummy_3d_tx_;
  }
  gpu::Texture *active_stbn_tx() const
  {
    return cloud_stbn_tx_ ? cloud_stbn_tx_ : dummy_3d_tx_;
  }

 public:
  VisualEnvironment(Instance &inst) : inst_(inst) {}
  ~VisualEnvironment();

  void init();
  void sync();
  void end_sync();
  void set_view(View &view, int2 extent);
  void disable_tag_for_probe()
  {
    vol_fog_tag_enabled_ = false;
  }
  void render_cloud_shadows(View &view);
  void render_cloud_refl(View &view, bool force = false);
  void render_pbr_sky(View &view, int2 extent);
  void render_pbr_sky_probe(View &view);
  void render_clouds_probe_overlay(View &view);
  void render_clouds(View &view, int2 extent);
  void render_fog(View &view, int2 extent);

  bool needs_shadow_tagging() const
  {
    return vol_fog_enabled_ && vol_fog_tag_enabled_;
  }
  VisualEnvDataBuf &ubo_data()
  {
    return data_;
  }
  int3 *vol_fog_tag_dispatch_ptr()
  {
    return &vol_fog_tag_dispatch_size_;
  }

  /** Safe non-null Cloud Shadow Map (RG16F: r = sun transmittance [0..1], g = hit dist). */
  gpu::Texture *cloud_shadow_tx()
  {
    ensure_dummy_textures();
    if (cloud_shadows_enabled_ && cloud_shadow_tx_.is_valid()) {
      return cloud_shadow_tx_;
    }
    return dummy_shadow_tx_;
  }
  /** Safe non-null Equirectangular Cloud Reflection Map (RGBA16F: rgb = inscatter, a = T). */
  gpu::Texture *cloud_refl_tx()
  {
    ensure_dummy_textures();
    if (any_clouds_enabled() && cloud_refl_tx_.is_valid()) {
      return cloud_refl_tx_;
    }
    return dummy_refl_tx_;
  }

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
  bool base_clouds_enabled() const
  {
    return base_clouds_enabled_;
  }
  bool cloud_shadows_enabled() const
  {
    return cloud_shadows_enabled_;
  }
  bool any_clouds_enabled() const
  {
    return cloud_layer_enabled_ || clouds_enabled_;
  }
  bool fog_enabled() const
  {
    return fog_enabled_;
  }
  bool vol_fog_enabled() const
  {
    return vol_fog_enabled_;
  }
  bool vol_fog_rt_enabled() const
  {
    return vol_fog_rt_enabled_;
  }
  bool vol_fog_uses_vsm() const
  {
    return vol_fog_enabled_ && !vol_fog_rt_enabled_;
  }
  bool enabled() const
  {
    return pbr_sky_enabled_ || cloud_layer_enabled_ || clouds_enabled_ || fog_enabled_;
  }
};

}  // namespace blender::eevee
