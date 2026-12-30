/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "eevee_vg_shared.hh"

#ifdef CREATE_INFO_RES_PASS_eevee_vg_clear
CREATE_INFO_RES_PASS_eevee_vg_clear
#endif

void main()
{
  uint idx = gl_GlobalInvocationID.x;
  uint total_pixels = uint(vg_clear_params.x);
  if (idx < total_pixels) {
    vis_buf[idx] = uint64_t(0);
    if (vg_clear_params.y != 0) {
      overdraw_buf[idx] = 0u;
    }
  }
  if (idx < 16u) {
    counters_buf[idx] = 0u;
  }
  if (idx == 0u) {
    sw_dispatch_buf[0] = 0u;
    sw_dispatch_buf[1] = 1u;
    sw_dispatch_buf[2] = 1u;
    sw_dispatch_buf[3] = 0u;
    sw_dispatch_post_buf[0] = 0u;
    sw_dispatch_post_buf[1] = 1u;
    sw_dispatch_post_buf[2] = 1u;
    sw_dispatch_post_buf[3] = 0u;
  }
  if (idx < VG_MAX_MAT_BINS) {
    mat_tile_head_buf[idx] = 0xFFFFFFFFu;
    mat_draw_indirect_buf[idx].vertex_count = 6u;
    mat_draw_indirect_buf[idx].instance_count = 0u;
    mat_draw_indirect_buf[idx].first_vertex = 0u;
    mat_draw_indirect_buf[idx].first_instance = 0u;
    mat_draw_count_buf[idx] = 0u;
  }
}
