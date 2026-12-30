/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "DRW_gpu_wrapper.hh"
#include "draw_pass.hh"

#include "eevee_rtao_shared.hh"
#include "eevee_ssao_shared.hh"

namespace blender::eevee {

using namespace draw;

class Instance;

using SSAOTraceDataBuf = draw::UniformBuffer<SSAOTraceData>;
using SSAOResolveDataBuf = draw::UniformBuffer<RTAOData>;

class ScreenSpaceAO {
 private:
  static constexpr int SVGF_MAX_ITERS = 5;

  Instance &inst_;

  bool enabled_ = false;
  bool valid_history_ = false;
  bool use_temporal_ = true;
  int mode_ = SSAO_MODE_GROUND_TRUTH;
  int svgf_iterations_ = 4;
  int2 history_extent_ = int2(0);
  uint32_t frame_counter_ = 0;
  uint64_t prev_params_hash_ = 0;
  float4x4 history_persmat_ = float4x4::identity();
  float4x4 history_unjittered_persmat_ = float4x4::identity();

  SSAOTraceDataBuf trace_data_;
  SSAOResolveDataBuf data_;
  SSAOResolveDataBuf data_iter_[SVGF_MAX_ITERS];

  /* Persistent ping-pong history textures (owned independently of RTSceneManager). */
  Texture dummy_rw_tx_ = {"ssao_dummy_rw_tx"};
  Texture dummy_bent_rw_tx_ = {"ssao_dummy_bent_rw_tx"};
  Texture history_tx_[2] = {{"ssao_history_0"}, {"ssao_history_1"}};
  Texture history_bent_tx_[2] = {{"ssao_hist_bent_0"}, {"ssao_hist_bent_1"}};
  Texture lin_depth_tx_[2] = {{"ssao_lin_depth_0"}, {"ssao_lin_depth_1"}};
  int hist_idx_ = 0;

  TextureFromPool raw_ao_tx_ = {"ssao_raw_tx"};
  TextureFromPool guide_ns_tx_ = {"ssao_guide_ns_tx"};
  TextureFromPool atrous_tmp_tx_ = {"ssao_atrous_tmp_tx"};
  TextureFromPool bent_tmp_tx_ = {"ssao_bent_tmp_tx"};
  TextureFromPool resolved_bent_tx_ = {"ssao_resolved_bent_tx"};
  TextureFromPool resolved_ao_tx_ = {"ssao_resolved_tx"};

  gpu::Texture *hist_read_ptr_ = nullptr;
  gpu::Texture *hist_write_ptr_ = nullptr;
  gpu::Texture *hist_bent_read_ptr_ = nullptr;
  gpu::Texture *hist_bent_write_ptr_ = nullptr;
  gpu::Texture *depth_prev_ptr_ = nullptr;
  gpu::Texture *depth_curr_ptr_ = nullptr;
  gpu::Texture *atrous_init_ptr_ = nullptr;
  gpu::Texture *bent_init_ptr_ = nullptr;
  gpu::Texture *atrous_src_ptr_[SVGF_MAX_ITERS] = {};
  gpu::Texture *atrous_dst_ptr_[SVGF_MAX_ITERS] = {};
  gpu::Texture *bent_src_ptr_[SVGF_MAX_ITERS] = {};
  gpu::Texture *bent_dst_ptr_[SVGF_MAX_ITERS] = {};

  float intensity_ = 1.0f;
  float radius_ = 1.5f;
  float direct_strength_ = 0.0f;
  float specular_occlusion_ = 0.5f;

  PassSimple trace_ps_ = {"SSAO.Trace"};
  PassSimple temporal_ps_ = {"SSAO.Temporal"};
  PassSimple spatial_ps_[SVGF_MAX_ITERS] = {{"SSAO.SVGF.0"},
                                            {"SSAO.SVGF.1"},
                                            {"SSAO.SVGF.2"},
                                            {"SSAO.SVGF.3"},
                                            {"SSAO.SVGF.4"}};

  int3 trace_dispatch_ = int3(1);
  int3 full_dispatch_ = int3(1);

  void free_history();

 public:
  ScreenSpaceAO(Instance &inst) : inst_(inst) {}

  void init();
  void sync();
  void render(View &view, int2 extent);
  void release_ao_frame();
  void release_frame();

  bool enabled() const
  {
    return enabled_;
  }

  gpu::Texture **resolved_tx()
  {
    return &resolved_ao_tx_;
  }

  gpu::Texture **resolved_bent_tx()
  {
    return &resolved_bent_tx_;
  }

  gpu::Texture **dummy_bent_tx()
  {
    return &dummy_bent_rw_tx_;
  }
};

}  // namespace blender::eevee
