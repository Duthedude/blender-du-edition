/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include <array>

#include "DRW_gpu_wrapper.hh"
#include "draw_pass.hh"

#include "eevee_ssr_shared.hh"

namespace blender::eevee {

using namespace draw;

class Instance;

using SSRDataBuf = draw::UniformBuffer<SSRData>;

class ScreenSpaceReflections {
 private:
  static constexpr int SVGF_MAX_ITERS = 5;

  Instance &inst_;

  bool enabled_ = false;
  bool valid_history_ = false;
  bool restir_valid_history_ = false;
  bool has_scene_color_ = false;
  bool need_scene_color_ = true;
  bool use_temporal_ = true;
  bool use_restir_hist_ = true;
  int mode_ = SSR_MODE_RESTIR;
  int svgf_iterations_ = 4;
  int progressive_count_ = 0;
  int debug_mode_ = 0;
  int2 history_extent_ = int2(0);
  int2 restir_extent_ = int2(0);
  int2 min_hiz_mip0_extent_ = int2(0);
  int2 scene_color_extent_ = int2(0);
  uint32_t frame_counter_ = 0;
  uint64_t prev_params_hash_ = 0;
  float4x4 history_persmat_ = float4x4::identity();
  float4x4 history_unjittered_persmat_ = float4x4::identity();
  float4x4 prev_scene_persmat_ = float4x4::identity();
  float4x4 prev_scene_viewmat_ = float4x4::identity();

  SSRDataBuf data_;
  SSRDataBuf data_iter_[SVGF_MAX_ITERS];

  int4 min_hiz_mip_info_[SSR_MIN_HIZ_MIPS] = {};
  int4 scene_mip_info_[SSR_SCENE_COLOR_MIPS] = {};

  Texture dummy_zero_tx_ = {"ssr_dummy_zero_tx"};
  Texture dummy_bent_tx_ = {"ssr_dummy_bent_tx"};
  Texture dummy_u32_arr_tx_ = {"ssr_dummy_u32_arr_tx"};
  Texture dummy_res_f32_tx_ = {"ssr_dummy_res_f32_tx"};
  Texture dummy_res_f16_tx_ = {"ssr_dummy_res_f16_tx"};
  Texture dummy_rg16f_tx_ = {"ssr_dummy_rg16f_tx"};
  Texture dummy_r16f_tx_ = {"ssr_dummy_r16f_tx"};

  /* Self-owned persistent history & pyramid textures (independent of RTSceneManager). */
  Texture min_hiz_tx_ = {"ssr_min_hiz_tx"};
  std::array<gpu::Texture *, SSR_MIN_HIZ_MIPS> min_hiz_mip_ref_ = {};
  std::array<gpu::Texture *, SSR_MIN_HIZ_MIPS> min_hiz_src_ptr_ = {};

  Texture prev_scene_color_tx_ = {"ssr_prev_scene_color_tx"};
  std::array<gpu::Texture *, SSR_SCENE_COLOR_MIPS> scene_color_mip_ref_ = {};
  std::array<gpu::Texture *, SSR_SCENE_COLOR_MIPS> scene_color_src_ptr_ = {};

  Texture history_tx_[2] = {{"ssr_history_0"}, {"ssr_history_1"}};
  Texture moments_tx_[2] = {{"ssr_moments_0"}, {"ssr_moments_1"}};
  Texture lin_depth_tx_[2] = {{"ssr_lin_depth_0"}, {"ssr_lin_depth_1"}};
  int hist_idx_ = 0;

  Texture restir_pos_hist_[2] = {{"ssr_res_pos_0"}, {"ssr_res_pos_1"}};
  Texture restir_rad_hist_[2] = {{"ssr_res_rad_0"}, {"ssr_res_rad_1"}};
  Texture restir_meta_hist_[2] = {{"ssr_res_meta_0"}, {"ssr_res_meta_1"}};
  int restir_hist_idx_ = 0;

  TextureFromPool raw_ssr_tx_ = {"ssr_raw_tx"};
  TextureFromPool post_reuse_ssr_tx_ = {"ssr_post_reuse_tx"};
  TextureFromPool raw_weight_tx_ = {"ssr_raw_weight_tx"};
  TextureFromPool guide_ns_tx_ = {"ssr_guide_ns_tx"};
  TextureFromPool restir_pos_tmp_ = {"ssr_res_pos_tmp"};
  TextureFromPool restir_rad_tmp_ = {"ssr_res_rad_tmp"};
  TextureFromPool restir_meta_tmp_ = {"ssr_res_meta_tmp"};
  TextureFromPool atrous_tmp_tx_ = {"ssr_atrous_tmp_tx"};
  TextureFromPool atrous_var_tx_[2] = {{"ssr_atrous_var_0"}, {"ssr_atrous_var_1"}};
  TextureFromPool resolved_ssr_tx_ = {"ssr_resolved_tx"};

  gpu::Texture *direct_rad_ptr_ = nullptr;
  gpu::Texture *ind_rad_ptr_[3] = {nullptr, nullptr, nullptr};
  gpu::Texture *emission_ptr_ = nullptr;
  gpu::Texture *prev_scene_color_bind_ptr_ = nullptr;
  gpu::Texture *hist_read_ptr_ = nullptr;
  gpu::Texture *hist_write_ptr_ = nullptr;
  gpu::Texture *mom_read_ptr_ = nullptr;
  gpu::Texture *mom_write_ptr_ = nullptr;
  gpu::Texture *depth_prev_ptr_ = nullptr;
  gpu::Texture *depth_curr_ptr_ = nullptr;
  gpu::Texture *post_reuse_src_ptr_ = nullptr;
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
  gpu::Texture *guide_ns_in_ptr_ = nullptr;
  gpu::Texture *guide_ns_out_ptr_ = nullptr;

  PassSimple min_hiz_ps_[SSR_MIN_HIZ_MIPS] = {{"SSR.MinHiZ.0"},
                                              {"SSR.MinHiZ.1"},
                                              {"SSR.MinHiZ.2"},
                                              {"SSR.MinHiZ.3"},
                                              {"SSR.MinHiZ.4"},
                                              {"SSR.MinHiZ.5"}};
  PassSimple scene_mip_ps_[SSR_SCENE_COLOR_MIPS] = {{"SSR.SceneMip.0"},
                                                    {"SSR.SceneMip.1"},
                                                    {"SSR.SceneMip.2"},
                                                    {"SSR.SceneMip.3"},
                                                    {"SSR.SceneMip.4"}};
  PassSimple trace_ps_ = {"SSR.Trace"};
  PassSimple resolve_ps_ = {"SSR.Resolve"};
  PassSimple temporal_ps_ = {"SSR.Temporal"};
  PassSimple spatial_ps_[SVGF_MAX_ITERS] = {{"SSR.SVGF.0"},
                                            {"SSR.SVGF.1"},
                                            {"SSR.SVGF.2"},
                                            {"SSR.SVGF.3"},
                                            {"SSR.SVGF.4"}};

  int3 min_hiz_dispatch_[SSR_MIN_HIZ_MIPS] = {};
  int3 scene_mip_dispatch_[SSR_SCENE_COLOR_MIPS] = {};
  int3 trace_dispatch_ = int3(1);
  int3 full_dispatch_ = int3(1);

  void free_history();
  void free_temporal_history();
  void free_restir_history();
  void ensure_dummy_textures();

 public:
  ScreenSpaceReflections(Instance &inst) : inst_(inst) {}

  void init();
  void sync();
  void render(View &view,
              int2 extent,
              gpu::Texture *direct_radiance_txs,
              gpu::Texture *indirect_1_tx,
              gpu::Texture *indirect_2_tx,
              gpu::Texture *indirect_3_tx,
              gpu::Texture *emission_tx);
  void capture_scene_color(View &view, int2 extent, gpu::Texture *combined_tx);
  void release_frame();

  bool enabled() const
  {
    return enabled_;
  }

  float max_roughness() const
  {
    return data_.params0.y;
  }

  gpu::Texture **resolved_tx()
  {
    return &resolved_ssr_tx_;
  }
};

}  // namespace blender::eevee
