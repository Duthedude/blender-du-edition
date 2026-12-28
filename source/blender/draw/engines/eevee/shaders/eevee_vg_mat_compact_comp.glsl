/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "eevee_vg_shared.hh"

#ifdef CREATE_INFO_RES_PASS_eevee_vg_mat_compact
CREATE_INFO_RES_PASS_eevee_vg_mat_compact
#endif

/* Compacts per-material tile linked lists into contiguous flat slices in mat_tiles_flat_buf[]
 * and populates indirect draw commands + 0/1 draw counts for vkCmdDrawIndirectCount. */

void main()
{
  uint mid = gl_GlobalInvocationID.x;
  if (mid == 0u || mid >= VG_MAX_MAT_BINS) {
    return;
  }

  uint count = mat_draw_indirect_buf[mid].instance_count;
  if (count == 0u) {
    mat_draw_count_buf[mid] = 0u;
    return;
  }

  uint base = atomicAdd(counters_buf[7], count);
  if (base >= VG_MAX_MAT_TILE_NODES) {
    mat_draw_indirect_buf[mid].instance_count = 0u;
    mat_draw_count_buf[mid] = 0u;
    return;
  }
  uint clamped = min(count, VG_MAX_MAT_TILE_NODES - base);

  uint node = mat_tile_head_buf[mid];
  uint written = 0u;
  while (written < clamped && node != 0xFFFFFFFFu && node < VG_MAX_MAT_TILE_NODES) {
    uint2 entry = mat_tile_nodes_buf[node];
    mat_tiles_flat_buf[base + written] = entry.x;
    node = entry.y;
    written++;
  }

  mat_draw_indirect_buf[mid].vertex_count = 6u;
  mat_draw_indirect_buf[mid].instance_count = written;
  mat_draw_indirect_buf[mid].first_vertex = 0u;
  mat_draw_indirect_buf[mid].first_instance = base;
  mat_draw_count_buf[mid] = (written > 0u) ? 1u : 0u;
}
