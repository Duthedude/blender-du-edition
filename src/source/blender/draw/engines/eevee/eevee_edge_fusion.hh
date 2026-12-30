/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Screen-space Edge Fusion pass that blends harsh geometric intersection seams
 * between opaque objects using depth, object IDs, prepass normals, and GBuffer albedo.
 */

#pragma once

#include "DRW_gpu_wrapper.hh"
#include "draw_pass.hh"

#include "eevee_edge_fusion_shared.hh"

namespace blender::eevee {

using namespace draw;

class Instance;

using EdgeFusionDataBuf = draw::UniformBuffer<EdgeFusionData>;

class EdgeFusion {
 private:
  Instance &inst_;

  bool enabled_ = false;
  EdgeFusionDataBuf data_;
  TextureFromPool output_tx_ = {"edge_fusion_out_tx"};

  PassSimple pass_ = {"EdgeFusion"};
  int3 dispatch_size_ = int3(1);

 public:
  EdgeFusion(Instance &inst) : inst_(inst) {}

  void init();
  void sync();
  void render(View &view, int2 extent);

  bool enabled() const
  {
    return enabled_;
  }
};

}  // namespace blender::eevee
