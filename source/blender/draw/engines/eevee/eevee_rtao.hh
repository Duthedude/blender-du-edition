/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "DRW_gpu_wrapper.hh"
#include "draw_pass.hh"

#include "eevee_rtao_shared.hh"

namespace blender::eevee {

using namespace draw;

class Instance;

using RTAODataBuf = draw::UniformBuffer<RTAOData>;

class RayTracedAO {
 private:
  static constexpr int SVGF_MAX_ITERS = 5;

  Instance &inst_;

  bool enabled_ = false;
  bool bypass_denoise_ = false;
  bool use_temporal_ = true;
  bool valid_history_ = false;
  int svgf_iterations_ = 4;
  int progressive_count_ = 0;
  uint64_t last_scene_geom_hash_ = 0;
  bool has_scene_hash_ = false;
  int2 history_extent_ = int2(0);
  uint32_t frame_counter_ = 0;
  float4x4 history_persmat_ = float4x4::identity();
  float4x4 history_unjittered_persmat_ = float4x4::identity();

  RTAODataBuf data_;
  RTAODataBuf data_iter_[SVGF_MAX_ITERS];

  Texture dummy_white_tx_ = {"rtao_dummy_white_tx"};
  Texture dummy_rw_tx_ = {"rtao_dummy_rw_tx"};
  Texture dummy_bent_rw_tx_ = {"rtao_dummy_bent_rw_tx"};
  /* Zero-copy ping-pong history textures: RGBA16F (vis, hit_norm, moment2, history_len). */
  Texture history_tx_[2] = {{"rtao_history_0"}, {"rtao_history_1"}};
  /* Persistent RG16F octahedral world-space Bent Normal history. */
  Texture history_bent_tx_[2] = {{"rtao_hist_bent_0"}, {"rtao_hist_bent_1"}};
  int hist_idx_ = 0;

  TextureFromPool raw_ao_tx_ = {"rtao_raw_tx"};
  TextureFromPool guide_ns_tx_ = {"rtao_guide_ns_tx"};
  TextureFromPool atrous_tmp_tx_ = {"rtao_atrous_tmp_tx"};
  TextureFromPool bent_tmp_tx_ = {"rtao_bent_tmp_tx"};
  TextureFromPool resolved_bent_tx_ = {"rtao_resolved_bent_tx"};
  TextureFromPool resolved_ao_tx_ = {"rtao_resolved_tx"};

  gpu::Texture *hist_read_ptr_ = nullptr;
  gpu::Texture *hist_write_ptr_ = nullptr;
  gpu::Texture *hist_bent_read_ptr_ = nullptr;
  gpu::Texture *hist_bent_write_ptr_ = nullptr;
  gpu::Texture *atrous_init_ptr_ = nullptr;
  gpu::Texture *bent_init_ptr_ = nullptr;
  gpu::Texture *atrous_src_ptr_[SVGF_MAX_ITERS] = {};
  gpu::Texture *atrous_dst_ptr_[SVGF_MAX_ITERS] = {};
  gpu::Texture *bent_src_ptr_[SVGF_MAX_ITERS] = {};
  gpu::Texture *bent_dst_ptr_[SVGF_MAX_ITERS] = {};
  gpu::Texture *depth_prev_ptr_ = nullptr;
  gpu::Texture *depth_curr_ptr_ = nullptr;

  float intensity_ = 1.0f;
  float max_length_ = 2.5f;
  float falloff_power_ = 1.0f;
  float direct_strength_ = 0.0f;
  float specular_occlusion_ = 0.65f;

  PassSimple trace_ps_ = {"RTAO.Trace"};
  PassSimple temporal_ps_ = {"RTAO.Temporal"};
  PassSimple spatial_ps_[SVGF_MAX_ITERS] = {{"RTAO.SVGF.0"},
                                            {"RTAO.SVGF.1"},
                                            {"RTAO.SVGF.2"},
                                            {"RTAO.SVGF.3"},
                                            {"RTAO.SVGF.4"}};

  int3 trace_dispatch_ = int3(1);
  int3 full_dispatch_ = int3(1);
  /** Y offset (in trace pixels) of the current TDR band, referenced as a push constant. */
  int band_y_ = 0;

 public:
  RayTracedAO(Instance &inst) : inst_(inst) {}

  void init();
  void sync();
  void render(View &view, int2 extent);
  void release_ao_frame();
  void release_frame();
  void free_history();

  void set_bypass_denoise(bool bypass)
  {
    bypass_denoise_ = bypass;
  }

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

  gpu::Texture **dummy_white_tx()
  {
    return &dummy_white_tx_;
  }

  gpu::Texture **dummy_bent_tx()
  {
    return &dummy_bent_rw_tx_;
  }

  float intensity() const
  {
    return intensity_;
  }
  float max_length() const
  {
    return max_length_;
  }
  float falloff_power() const
  {
    return falloff_power_;
  }
  float direct_strength() const
  {
    return direct_strength_;
  }
  float specular_occlusion() const
  {
    return specular_occlusion_;
  }
};

}  // namespace blender::eevee
