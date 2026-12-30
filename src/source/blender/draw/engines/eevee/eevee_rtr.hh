/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "DRW_gpu_wrapper.hh"
#include "draw_pass.hh"

#include "eevee_rtr_shared.hh"

namespace blender::eevee {

using namespace draw;

class Instance;

using RTRDataBuf = draw::UniformBuffer<RTRData>;

class RayTracedReflections {
 private:
  static constexpr int SVGF_MAX_ITERS = 5;

  Instance &inst_;

  bool enabled_ = false;
  bool bypass_denoise_ = false;
  bool use_temporal_ = true;
  bool use_restir_ = true;
  bool keep_hit_dist_ = false;
  bool valid_history_ = false;
  bool restir_valid_history_ = false;
  int svgf_iterations_ = 4;
  int2 history_extent_ = int2(0);
  int2 restir_extent_ = int2(0);
  uint32_t frame_counter_ = 0;
  int mode_ = RTR_MODE_MIXED;
  int progressive_count_ = 0;
  bool has_scene_hashes_ = false;
  uint64_t last_emissive_hash_ = 0;
  uint64_t last_scene_geom_hash_ = 0;
  uint64_t last_lights_hash_ = 0;
  float4x4 history_persmat_ = float4x4::identity();
  float4x4 history_unjittered_persmat_ = float4x4::identity();

  RTRDataBuf data_;
  RTRDataBuf data_iter_[SVGF_MAX_ITERS];

  Texture dummy_zero_tx_ = {"rtr_dummy_zero_tx"};
  Texture dummy_res_f32_tx_ = {"rtr_dummy_res_f32_tx"};
  Texture dummy_res_f16_tx_ = {"rtr_dummy_res_f16_tx"};
  Texture dummy_rg16f_tx_ = {"rtr_dummy_rg16f_tx"};
  Texture dummy_r16f_tx_ = {"rtr_dummy_r16f_tx"};
  /* Zero-copy ping-pong history & SVGF moments textures (freed when disabled). */
  Texture history_tx_[2] = {{"rtr_history_0"}, {"rtr_history_1"}};
  Texture moments_tx_[2] = {{"rtr_moments_0"}, {"rtr_moments_1"}};
  int hist_idx_ = 0;

  /* ReSTIR Specular ping-pong reservoir textures for rough reflections (freed when disabled). */
  Texture restir_pos_hist_[2] = {{"rtr_res_pos_0"}, {"rtr_res_pos_1"}};
  Texture restir_rad_hist_[2] = {{"rtr_res_rad_0"}, {"rtr_res_rad_1"}};
  Texture restir_meta_hist_[2] = {{"rtr_res_meta_0"}, {"rtr_res_meta_1"}};
  int restir_hist_idx_ = 0;

  TextureFromPool raw_rtr_tx_ = {"rtr_raw_tx"};
  TextureFromPool raw_weight_tx_ = {"rtr_raw_weight_tx"};
  TextureFromPool guide_ns_tx_ = {"rtr_guide_ns_tx"};
  TextureFromPool restir_pos_tmp_ = {"rtr_res_pos_tmp"};
  TextureFromPool restir_rad_tmp_ = {"rtr_res_rad_tmp"};
  TextureFromPool restir_meta_tmp_ = {"rtr_res_meta_tmp"};
  TextureFromPool atrous_tmp_tx_ = {"rtr_atrous_tmp_tx"};
  TextureFromPool atrous_var_tx_[2] = {{"rtr_atrous_var_0"}, {"rtr_atrous_var_1"}};
  TextureFromPool resolved_rtr_tx_ = {"rtr_resolved_tx"};

  gpu::Texture *hist_read_ptr_ = nullptr;
  gpu::Texture *hist_write_ptr_ = nullptr;
  gpu::Texture *mom_read_ptr_ = nullptr;
  gpu::Texture *mom_write_ptr_ = nullptr;
  gpu::Texture *atrous_init_ptr_ = nullptr;
  gpu::Texture *atrous_var_init_ptr_ = nullptr;
  gpu::Texture *atrous_src_ptr_[SVGF_MAX_ITERS] = {};
  gpu::Texture *atrous_dst_ptr_[SVGF_MAX_ITERS] = {};
  gpu::Texture *atrous_var_src_ptr_[SVGF_MAX_ITERS] = {};
  gpu::Texture *atrous_var_dst_ptr_[SVGF_MAX_ITERS] = {};
  gpu::Texture *res_pos_prev_ptr_ = nullptr;
  gpu::Texture *res_rad_prev_ptr_ = nullptr;
  gpu::Texture *res_meta_prev_ptr_ = nullptr;
  gpu::Texture *res_pos_tmp_ptr_ = nullptr;
  gpu::Texture *res_rad_tmp_ptr_ = nullptr;
  gpu::Texture *res_meta_tmp_ptr_ = nullptr;
  gpu::Texture *res_pos_out_ptr_ = nullptr;
  gpu::Texture *res_rad_out_ptr_ = nullptr;
  gpu::Texture *res_meta_out_ptr_ = nullptr;
  gpu::Texture *depth_prev_ptr_ = nullptr;
  gpu::Texture *depth_curr_ptr_ = nullptr;
  gpu::Texture *feedback_ptr_ = nullptr;
  gpu::Texture *rtao_ptr_ = nullptr;
  gpu::Texture *rtgi_ptr_ = nullptr;
  gpu::Texture *rtdi_diff_ptr_ = nullptr;
  gpu::Texture *guide_ns_in_ptr_ = nullptr;
  gpu::Texture *guide_ns_out_ptr_ = nullptr;

  PassSimple trace_ps_ = {"RTR.Trace"};
  PassSimple restir_spatial_ps_ = {"RTR.ReSTIR.Spatial"};
  PassSimple temporal_ps_ = {"RTR.Temporal"};
  PassSimple spatial_ps_[SVGF_MAX_ITERS] = {{"RTR.SVGF.0"},
                                            {"RTR.SVGF.1"},
                                            {"RTR.SVGF.2"},
                                            {"RTR.SVGF.3"},
                                            {"RTR.SVGF.4"}};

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
    Texture history_tx[2] = {{"rtr_ah_hist_0"}, {"rtr_ah_hist_1"}};
    Texture moments_tx[2] = {{"rtr_ah_mom_0"}, {"rtr_ah_mom_1"}};
    Texture restir_pos_hist[2] = {{"rtr_ah_rpos_0"}, {"rtr_ah_rpos_1"}};
    Texture restir_rad_hist[2] = {{"rtr_ah_rrad_0"}, {"rtr_ah_rrad_1"}};
    Texture restir_meta_hist[2] = {{"rtr_ah_rmeta_0"}, {"rtr_ah_rmeta_1"}};
    void free()
    {
      for (int i = 0; i < 2; i++) {
        history_tx[i].free();
        moments_tx[i].free();
        restir_pos_hist[i].free();
        restir_rad_hist[i].free();
        restir_meta_hist[i].free();
      }
      valid_history = false;
      restir_valid_history = false;
      has_scene_hashes = false;
      progressive_count = 0;
      history_extent = int2(0);
      restir_extent = int2(0);
    }
  };

  RayTracedReflections(Instance &inst) : inst_(inst) {}

  void init();
  void sync();
  void render(View &view, int2 extent, gpu::Texture *prev_radiance_tx = nullptr);
  void release_frame();
  void release_hit_dist();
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

  float max_roughness() const
  {
    return data_.params0.y;
  }

  bool needs_feedback() const
  {
    return enabled_ && mode_ == RTR_MODE_MIXED;
  }

  gpu::Texture **resolved_tx()
  {
    return &resolved_rtr_tx_;
  }

  gpu::Texture **hit_dist_tx()
  {
    return &raw_rtr_tx_;
  }

  gpu::Texture **dummy_zero_tx()
  {
    return &dummy_zero_tx_;
  }
};

}  // namespace blender::eevee
