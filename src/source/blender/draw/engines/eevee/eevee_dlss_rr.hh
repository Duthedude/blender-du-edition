/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "DRW_gpu_wrapper.hh"
#include "draw_pass.hh"

#include "eevee_dlss_rr_shared.hh"

namespace blender::eevee {

using namespace draw;

class Instance;

using DLSSRRGuideDataBuf = draw::UniformBuffer<DLSSRRGuideData>;

class DLSSRayReconstruction {
 private:
  Instance &inst_;

  bool enabled_ = false;
  bool bypass_denoisers_ = true;
  bool use_hit_dist_ = true;
  int preset_ = 0;
  int quality_ = 0;
  int last_reset_counter_ = 0;
  bool valid_history_ = false;
  bool guides_packed_ = false;
  int2 last_render_extent_ = int2(0);
  int2 last_output_extent_ = int2(0);
  float4x4 prev_persmat_ = float4x4::identity();
  double last_time_sec_ = 0.0;

  DLSSRRGuideDataBuf guide_data_;

  TextureFromPool diff_albedo_tx_ = {"dlss_rr_diff_albedo_tx"};
  TextureFromPool spec_albedo_tx_ = {"dlss_rr_spec_albedo_tx"};
  TextureFromPool normal_rough_tx_ = {"dlss_rr_normal_rough_tx"};
  TextureFromPool lin_depth_tx_ = {"dlss_rr_lin_depth_tx"};
  TextureFromPool motion_tx_ = {"dlss_rr_motion_tx"};
  TextureFromPool spec_motion_tx_ = {"dlss_rr_spec_motion_tx"};
  TextureFromPool hit_dist_tx_ = {"dlss_rr_hit_dist_tx"};
  TextureFromPool rr_out_tx_ = {"dlss_rr_out_tx"};
  TextureFromPool rr_composed_tx_ = {"dlss_rr_composed_tx"};
  Texture dummy_r16_rw_tx_ = {"dlss_rr_dummy_r16_rw_tx"};

  gpu::Texture *rtr_hit_ptr_ = nullptr;
  gpu::Texture *hit_dist_out_ptr_ = nullptr;
  gpu::Texture *src_alpha_ptr_ = nullptr;

  PassSimple guide_pack_ps_ = {"DLSS_RR.GuidePack"};
  PassSimple compose_ps_ = {"DLSS_RR.Compose"};

  int3 render_dispatch_ = int3(1);
  int3 output_dispatch_ = int3(1);

 public:
  struct AnimHistory {
    bool valid_history = false;
    int last_reset_counter = 0;
    int2 last_render_extent = int2(0);
    int2 last_output_extent = int2(0);
    float4x4 prev_persmat = float4x4::identity();
    double last_time_sec = 0.0;
    void reset()
    {
      *this = AnimHistory();
    }
  };

  DLSSRayReconstruction(Instance &inst) : inst_(inst) {}

  void init();
  void sync();
  void swap_anim_history(AnimHistory &h);
  void reset_history();

  /* Native 1:1 DLAA path: pack guides, evaluate DLSS-RR, compose back into combined_tx. */
  void render_native(View &view, int2 extent, gpu::Texture *combined_tx);

  /* Upscaling path: pack guides while G-Buffer is live, then evaluate & upscale before Film. */
  void pack_guides(View &view, int2 render_extent);
  gpu::Texture *evaluate_upscale(View &view,
                                 int2 render_extent,
                                 int2 output_extent,
                                 gpu::Texture *src_color_tx);
  void release_frame();
  void release_f12_feature();

  bool enabled() const
  {
    return enabled_;
  }

  bool is_upscaling() const;

  float render_scale() const;

  int2 scaled_render_extent(int2 output_extent) const;

  bool bypass_rt_denoisers() const
  {
    return enabled_ && bypass_denoisers_;
  }

  bool uses_hit_dist() const
  {
    return enabled_ && use_hit_dist_;
  }
};

}  // namespace blender::eevee
