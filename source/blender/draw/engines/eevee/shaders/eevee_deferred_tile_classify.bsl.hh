/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "eevee_gbuffer_read.bsl.hh"
#include "eevee_gbuffer_types.bsl.hh"
#include "gpu_shader_fullscreen.bsl.hh"

namespace eevee::deferred::tiles {

[[vertex]]
void fullscreen_vert([[vertex_id]] const int vert_id, [[position]] float4 &out_position)
{
  fullscreen_vertex(vert_id, out_position);
}

struct TileClassification {
  [[compilation_constant]] bool use_stencil_ref_out;
  [[push_constant]] int current_bit;
};

/**
 * This pass load Gbuffer data and output a stencil of pixel to process for each
 * lighting complexity.
 */
[[fragment]]
void classify_tiles([[resource_table]] const TileClassification &srt,
                    [[resource_table]] const gbuffer::Reader &reader,
                    [[frag_coord]] const float4 frag_co,
                    [[frag_stencil_ref, condition(use_stencil_ref_out)]] int &stencil_ref)
{
  gbuffer::Header header = reader.read_header(int2(frag_co.xy));
  int closure_count = int(header.closure_len());
  int is_transmission = 0;
  if (header.has_transmission()) {
    is_transmission = 1 << 2;
  }

  if (srt.use_stencil_ref_out) [[static_branch]] {
    /* We have this additional guard in order for test compilation to pass on all platforms. */
#if defined(GPU_ARB_shader_stencil_export) || defined(GPU_METAL) || defined(GLSL_CPP_STUBS)
    stencil_ref = closure_count | is_transmission;
#endif
  }
  else {
    /* Instead of setting the stencil at once, we do it (literally) bit by bit.
     * Discard fragments that do not have a number of closure whose bit-pattern
     * overlap the current stencil un-masked bit. */
    if ((srt.current_bit & (closure_count | is_transmission)) == 0) {
      gpu_discard_fragment();
      return;
    }
  }
}

}  // namespace eevee::deferred::tiles

PipelineGraphic eevee_deferred_tile_classify(eevee::deferred::tiles::fullscreen_vert,
                                             eevee::deferred::tiles::classify_tiles,
                                             eevee::deferred::tiles::TileClassification{
                                                 .use_stencil_ref_out = true,
                                             });
PipelineGraphic eevee_deferred_tile_classify_fallback(eevee::deferred::tiles::fullscreen_vert,
                                                      eevee::deferred::tiles::classify_tiles,
                                                      eevee::deferred::tiles::TileClassification{
                                                          .use_stencil_ref_out = false,
                                                      });
