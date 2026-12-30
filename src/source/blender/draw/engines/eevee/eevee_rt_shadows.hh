/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "DRW_gpu_wrapper.hh"
#include "draw_pass.hh"

#include "eevee_rt_shadows_shared.hh"

namespace blender::eevee {

using namespace draw;

class Instance;

using RTShadowsDataBuf = draw::UniformBuffer<RTShadowsData>;

class RayTracedShadows {
 private:
  Instance &inst_;

  bool enabled_ = false;
  bool bypass_denoise_ = false;
  bool use_temporal_ = true;
  bool valid_history_ = false;
  int affect_mask_ = 0;
  int2 history_extent_ = int2(0);
  uint32_t frame_counter_ = 0;
  int progressive_count_ = 0;
  uint64_t last_scene_geom_hash_ = 0;
  uint64_t last_lights_hash_ = 0;
  bool has_scene_hashes_ = false;
  float4x4 history_persmat_ = float4x4::identity();
  float4x4 history_unjittered_persmat_ = float4x4::identity();

  RTShadowsDataBuf data_;
  draw::StorageBuffer<int4> primary_light_buf_ = {"RTS_PrimaryLight"};

  Texture dummy_white_tx_ = {"rts_dummy_white_tx"};
  Texture dummy_rw_tx_ = {"rts_dummy_rw_tx"};
  /* Zero-copy ping-pong history textures (freed when disabled). */
  Texture history_tx_[2] = {{"rts_history_0"}, {"rts_history_1"}};
  int hist_idx_ = 0;

  TextureFromPool raw_shadow_tx_ = {"rts_raw_shadow_tx"};
  TextureFromPool resolved_shadow_tx_ = {"rts_resolved_shadow_tx"};

  gpu::Texture *hist_read_ptr_ = nullptr;
  gpu::Texture *hist_write_ptr_ = nullptr;
  gpu::Texture *src_shadow_ptr_ = nullptr;
  gpu::Texture *depth_prev_ptr_ = nullptr;
  gpu::Texture *depth_curr_ptr_ = nullptr;

  PassSimple trace_ps_ = {"RTShadows.Trace"};
  PassSimple temporal_ps_ = {"RTShadows.Temporal"};
  PassSimple spatial_ps_ = {"RTShadows.Spatial"};

  int3 full_dispatch_ = int3(1);
  /** Trace-only dispatch (banded under TDR Protection, temporal/spatial keep #full_dispatch_). */
  int3 trace_dispatch_ = int3(1);
  /** Y offset (in pixels) of the current TDR band, referenced as a push constant. */
  int band_y_ = 0;

 public:
  RayTracedShadows(Instance &inst) : inst_(inst) {}

  void init();
  void sync();
  void render(View &view, int2 extent);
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

  int affect_mask() const
  {
    return enabled_ ? affect_mask_ : 0;
  }

  gpu::Texture **resolved_tx()
  {
    return &resolved_shadow_tx_;
  }

  gpu::Texture **dummy_white_tx()
  {
    return &dummy_white_tx_;
  }

  draw::StorageBuffer<int4> &primary_light_buf()
  {
    return primary_light_buf_;
  }
};

}  // namespace blender::eevee
