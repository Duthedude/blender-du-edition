/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "GPU_shader_shared.hh"

struct [[host_shared]] DLSSRRGuideData {
  float4x4 prev_persmat;
  float4x4 curr_persmat;
  /* x: render_w, y: render_h, z: flags (bit 0 = has_rtr_hit_dist, bit 1 = has_prev_persmat, bit 2 = use_interframe_mv), w: unused */
  int4 config;
  /* x: output_w, y: output_h, z: unused, w: unused */
  int4 out_extent;
};

#define DLSS_RR_FLAG_HAS_RTR_HIT_DIST (1 << 0)
#define DLSS_RR_FLAG_HAS_PREV_PERSMAT (1 << 1)
#define DLSS_RR_FLAG_USE_INTERFRAME_MV (1 << 2)
