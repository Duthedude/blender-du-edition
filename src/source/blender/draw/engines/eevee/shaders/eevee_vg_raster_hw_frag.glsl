/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "eevee_vg_shared.hh"

#ifdef CREATE_INFO_RES_PASS_eevee_vg_raster_hw
CREATE_INFO_RES_PASS_eevee_vg_raster_hw
#endif

void main()
{
  if ((v_flags & VG_CLUSTER_FLAG_SINGLE_SIDED) != 0u && !gl_FrontFacing) {
    return;
  }
  int2 px = int2(gl_FragCoord.xy);
  uint width = uint(vg_u.screen_params.x);
  uint height = uint(vg_u.screen_params.y);
  if (px.x < 0 || px.y < 0 || uint(px.x) >= width || uint(px.y) >= height) {
    return;
  }
  float depth_rev_z = gl_FragCoord.z;
  if (depth_rev_z <= 0.0 || depth_rev_z > 1.0) {
    return;
  }
  uint dbits = floatBitsToUint(clamp(depth_rev_z, 1e-7, 1.0));
  uint payload = ((v_vis_cluster_idx + 1u) << 7) | (v_tri_idx & 0x7Fu);
  uint64_t packed_vis = (uint64_t(dbits) << 32) | uint64_t(payload);
  uint pidx = uint(px.y) * width + uint(px.x);
  atomicMax(vis_buf[pidx], packed_vis);
  if (vg_u.counts_flags.w == VG_DEBUG_OVERDRAW) {
    atomicAdd(overdraw_buf[pidx], 1u);
  }
}
