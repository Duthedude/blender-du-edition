/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Screen-space Roberts-Cross / Sobel / Scharr Edge Detection Outline pass
 * ported from Unity EdgeDetectionRobertsCross.
 */

#pragma once

#include "DRW_gpu_wrapper.hh"
#include "draw_pass.hh"

#include "eevee_edge_detection_shared.hh"

namespace blender::eevee {

using namespace draw;

class Instance;

using EdgeDetectionDataBuf = draw::UniformBuffer<EdgeDetectionData>;

class EdgeDetection {
 private:
  Instance &inst_;

  bool enabled_ = false;
  bool need_decal_albedo_ = false;
  bool need_ao_shadow_ = false;
  EdgeDetectionDataBuf data_;
  Texture dummy_ao_shadow_tx_ = {"ed_dummy_ao_shadow_tx"};
  Texture dummy_u32_arr_tx_ = {"ed_dummy_u32_arr_tx"};
  TextureFromPool decal_albedo_tx_ = {"edge_detection_decal_albedo_tx"};
  TextureFromPool ao_shadow_raw_tx_ = {"edge_detection_ao_shd_raw_tx"};
  TextureFromPool ao_shadow_tx_ = {"edge_detection_ao_shd_tx"};

  gpu::Texture *cap_direct_rad_ptr_ = nullptr;
  gpu::Texture *cap_ext_ao_ptr_ = nullptr;
  gpu::Texture *cap_rts_ptr_ = nullptr;
  gpu::Texture *cap_rtdi_ptr_ = nullptr;
  gpu::Texture *decal_albedo_bind_ptr_ = nullptr;
  gpu::Texture *ao_shadow_bind_ptr_ = nullptr;

  PassSimple capture_ps_ = {"EdgeDetection.AOShadow"};
  PassSimple filter_ps_ = {"EdgeDetection.AOShadowFilter"};
  PassSimple pass_ = {"EdgeDetection"};
  int3 dispatch_size_ = int3(1);

 public:
  EdgeDetection(Instance &inst) : inst_(inst) {}

  void init();
  void sync();
  void capture_ao_shadow(View &view,
                         int2 extent,
                         gpu::Texture *direct_radiance_txs,
                         gpu::Texture *ext_ao_tx,
                         gpu::Texture *rt_shadow_tx,
                         gpu::Texture *rtdi_diff_tx);
  void render(View &view, int2 extent);

  bool enabled() const
  {
    return enabled_;
  }
  bool needs_ao_shadow() const
  {
    return enabled_ && need_ao_shadow_;
  }
};

}  // namespace blender::eevee
