/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Performance Volumetric Light & Local Volumetric Fog module for EEVEE.
 */

#pragma once

#include "DNA_light_types.h"
#include "DRW_gpu_wrapper.hh"
#include "draw_pass.hh"

#include "eevee_perf_volumetric_shared.hh"

namespace blender::eevee {

using namespace draw;

class Instance;

using PerfVolumetricDataBuf = draw::UniformBuffer<PerfVolumetricData>;

class PerfVolumetricModule {
 private:
  Instance &inst_;

  bool enabled_ = false;
  bool needs_shadow_tagging_ = false;
  int light_count_ = 0;
  int fog_count_ = 0;

  PerfVolumetricDataBuf data_;
  TextureFromPool half_tx_ = {"perf_volumetric_half_tx"};

  PassSimple resolve_ps_ = {"PerfVolumetric.Resolve"};
  PassSimple composite_ps_ = {"PerfVolumetric.Composite"};
  int3 half_dispatch_size_ = int3(1, 1, 1);
  int3 dispatch_size_ = int3(1, 1, 1);
  int3 tag_dispatch_size_ = int3(1, 1, 1);

 public:
  PerfVolumetricModule(Instance &inst) : inst_(inst) {}

  void init();
  void begin_sync();
  void end_sync();
  void set_view(View &view, int2 extent);
  void render(View &view, int2 extent);

  bool enabled() const
  {
    return enabled_;
  }

  bool needs_shadow_tagging() const
  {
    return enabled_ && needs_shadow_tagging_;
  }

  PerfVolumetricDataBuf &ubo_data()
  {
    return data_;
  }

  int3 *shadow_tag_dispatch_ptr()
  {
    return &tag_dispatch_size_;
  }

  void disable_tag_for_probe()
  {
    tag_dispatch_size_ = int3(0, 0, 0);
  }

  /** Query Performance Volumetric range & minimum spot_tan overrides on a Blender Light. */
  static void query_light_volumetric_bounds(const blender::Light *la,
                                            float &r_min_range,
                                            float &r_min_spot_tan);
};

}  // namespace blender::eevee
