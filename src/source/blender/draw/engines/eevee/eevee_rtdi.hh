/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "DRW_gpu_wrapper.hh"
#include "draw_pass.hh"

#include "eevee_rtdi_shared.hh"

namespace blender::eevee {

using namespace draw;

class Instance;

using RTDIDataBuf = draw::UniformBuffer<RTDIData>;

class RayTracedDirectIllum {
 private:
  static constexpr int SVGF_MAX_ITERS = 5;

  Instance &inst_;

  bool enabled_ = false;
  bool bypass_denoise_ = false;
  bool emissive_lights_ = false;
  bool use_restir_ = true;
  bool active_restir_ = false;
  bool valid_history_ = false;
  bool restir_valid_history_ = false;
  int svgf_iterations_ = 4;
  int2 history_extent_ = int2(0);
  int2 restir_extent_ = int2(0);
  uint32_t frame_counter_ = 0;
  int progressive_count_ = 0;
  bool has_scene_hashes_ = false;
  uint64_t last_emissive_hash_ = 0;
  uint64_t last_scene_geom_hash_ = 0;
  uint64_t last_lights_hash_ = 0;
  float4x4 history_persmat_ = float4x4::identity();
  float4x4 history_unjittered_persmat_ = float4x4::identity();

  RTDIDataBuf data_;
  RTDIDataBuf data_iter_[SVGF_MAX_ITERS];

  Texture dummy_zero_tx_ = {"rtdi_dummy_zero_tx"};
  Texture dummy_res_rw_tx_ = {"rtdi_dummy_res_rw_tx"};
  /* Zero-copy ping-pong history & SVGF moments textures (freed when disabled). */
  Texture history_diff_tx_[2] = {{"rtdi_hist_diff_0"}, {"rtdi_hist_diff_1"}};
  Texture history_spec_tx_[2] = {{"rtdi_hist_spec_0"}, {"rtdi_hist_spec_1"}};
  Texture moments_diff_tx_[2] = {{"rtdi_mom_diff_0"}, {"rtdi_mom_diff_1"}};
  Texture moments_spec_tx_[2] = {{"rtdi_mom_spec_0"}, {"rtdi_mom_spec_1"}};
  int hist_idx_ = 0;

  /* ReSTIR DI ping-pong reservoir textures at trace resolution (freed when disabled). */
  Texture restir_res0_hist_[2] = {{"rtdi_res0_hist_0"}, {"rtdi_res0_hist_1"}};
  Texture restir_res1_hist_[2] = {{"rtdi_res1_hist_0"}, {"rtdi_res1_hist_1"}};
  int restir_hist_idx_ = 0;

  TextureFromPool raw_diff_tx_ = {"rtdi_raw_diff_tx"};
  TextureFromPool raw_spec_tx_ = {"rtdi_raw_spec_tx"};
  TextureFromPool guide_closure_tx_ = {"rtdi_guide_closure_tx"};
  TextureFromPool restir_res0_tmp_ = {"rtdi_res0_tmp"};
  TextureFromPool restir_res1_tmp_ = {"rtdi_res1_tmp"};
  TextureFromPool atrous_diff_tmp_ = {"rtdi_atrous_diff_tmp"};
  TextureFromPool atrous_spec_tmp_ = {"rtdi_atrous_spec_tmp"};
  TextureFromPool resolved_diff_tx_ = {"rtdi_resolved_diff_tx"};
  TextureFromPool resolved_spec_tx_ = {"rtdi_resolved_spec_tx"};

  gpu::Texture *hist_diff_read_ptr_ = nullptr;
  gpu::Texture *hist_diff_write_ptr_ = nullptr;
  gpu::Texture *hist_spec_read_ptr_ = nullptr;
  gpu::Texture *hist_spec_write_ptr_ = nullptr;
  gpu::Texture *mom_diff_read_ptr_ = nullptr;
  gpu::Texture *mom_diff_write_ptr_ = nullptr;
  gpu::Texture *mom_spec_read_ptr_ = nullptr;
  gpu::Texture *mom_spec_write_ptr_ = nullptr;
  gpu::Texture *atrous_diff_init_ptr_ = nullptr;
  gpu::Texture *atrous_spec_init_ptr_ = nullptr;
  gpu::Texture *atrous_diff_src_ptr_[SVGF_MAX_ITERS] = {};
  gpu::Texture *atrous_diff_dst_ptr_[SVGF_MAX_ITERS] = {};
  gpu::Texture *atrous_spec_src_ptr_[SVGF_MAX_ITERS] = {};
  gpu::Texture *atrous_spec_dst_ptr_[SVGF_MAX_ITERS] = {};
  gpu::Texture *res0_prev_ptr_ = nullptr;
  gpu::Texture *res1_prev_ptr_ = nullptr;
  gpu::Texture *res0_tmp_ptr_ = nullptr;
  gpu::Texture *res1_tmp_ptr_ = nullptr;
  gpu::Texture *res0_out_ptr_ = nullptr;
  gpu::Texture *res1_out_ptr_ = nullptr;
  gpu::Texture *depth_prev_ptr_ = nullptr;
  gpu::Texture *depth_curr_ptr_ = nullptr;
  gpu::Texture *guide_closure_ptr_ = nullptr;

  PassSimple trace_ps_ = {"RTDI.Trace"};
  PassSimple restir_spatial_ps_ = {"RTDI.ReSTIR.Spatial"};
  PassSimple temporal_ps_ = {"RTDI.Temporal"};
  PassSimple spatial_ps_[SVGF_MAX_ITERS] = {{"RTDI.SVGF.0"},
                                            {"RTDI.SVGF.1"},
                                            {"RTDI.SVGF.2"},
                                            {"RTDI.SVGF.3"},
                                            {"RTDI.SVGF.4"}};

  int3 trace_dispatch_ = int3(1);
  int3 full_dispatch_ = int3(1);
  /** Y offset (in trace pixels) of the current TDR band, referenced as a push constant. */
  int band_y_ = 0;

 public:
  struct AnimHistory {
    bool valid_history = false;
    bool restir_valid_history = false;
    int hist_idx = 0;
    int restir_hist_idx = 0;
    int2 history_extent = int2(0);
    int2 restir_extent = int2(0);
    uint32_t frame_counter = 0;
    int progressive_count = 0;
    bool has_scene_hashes = false;
    uint64_t last_emissive_hash = 0;
    uint64_t last_scene_geom_hash = 0;
    uint64_t last_lights_hash = 0;
    float4x4 history_persmat = float4x4::identity();
    float4x4 history_unjittered_persmat = float4x4::identity();
    Texture history_diff_tx[2] = {{"rtdi_ah_diff_0"}, {"rtdi_ah_diff_1"}};
    Texture history_spec_tx[2] = {{"rtdi_ah_spec_0"}, {"rtdi_ah_spec_1"}};
    Texture moments_diff_tx[2] = {{"rtdi_ah_mdiff_0"}, {"rtdi_ah_mdiff_1"}};
    Texture moments_spec_tx[2] = {{"rtdi_ah_mspec_0"}, {"rtdi_ah_mspec_1"}};
    Texture restir_res0_hist[2] = {{"rtdi_ah_res0_0"}, {"rtdi_ah_res0_1"}};
    Texture restir_res1_hist[2] = {{"rtdi_ah_res1_0"}, {"rtdi_ah_res1_1"}};
    void free()
    {
      for (int i = 0; i < 2; i++) {
        history_diff_tx[i].free();
        history_spec_tx[i].free();
        moments_diff_tx[i].free();
        moments_spec_tx[i].free();
        restir_res0_hist[i].free();
        restir_res1_hist[i].free();
      }
      valid_history = false;
      restir_valid_history = false;
      has_scene_hashes = false;
      progressive_count = 0;
      history_extent = int2(0);
      restir_extent = int2(0);
    }
  };

  RayTracedDirectIllum(Instance &inst) : inst_(inst) {}

  void init();
  void sync();
  void render(View &view, int2 extent);
  void release_frame();
  void free_history();
  void swap_anim_history(AnimHistory &h);
  void reset_for_camera_cut();

  void set_bypass_denoise(bool bypass)
  {
    bypass_denoise_ = bypass;
  }

  bool enabled() const
  {
    return enabled_;
  }

  bool emissive_lights_enabled() const
  {
    return enabled_ && emissive_lights_;
  }

  float intensity() const
  {
    return data_.params0.x;
  }

  float max_distance() const
  {
    return data_.params0.y;
  }

  float clamp_value() const
  {
    return data_.params1.w;
  }

  int emissive_samples() const
  {
    return data_.config.y;
  }

  gpu::Texture **resolved_diff_tx()
  {
    return &resolved_diff_tx_;
  }

  gpu::Texture **resolved_spec_tx()
  {
    return &resolved_spec_tx_;
  }

  gpu::Texture **dummy_zero_tx()
  {
    return &dummy_zero_tx_;
  }
};

}  // namespace blender::eevee
