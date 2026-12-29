/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup draw
 *
 * Host interface header for du_core_fx.dll loader.
 */

#pragma once

#include "du_core_fx/du_core_host_api.hh"

namespace blender {
struct Depsgraph;
struct IDProperty;
struct Scene;
namespace gpu {
class Texture;
}  // namespace gpu
}  // namespace blender

namespace blender::du_core_host {

void post_process_begin_view(Depsgraph *depsgraph,
                             const Scene *scene,
                             const float cam_world_pos[3],
                             bool use_evaluated);
void post_process_end_view();
const IDProperty *post_process_get_effective_group(const Scene *scene, bool use_evaluated);

const DuCorePluginExports *get_exports();
void reload_plugin();
void unload_plugin();

bool is_pass_debug_enabled(const Scene *scene, bool use_evaluated);
bool is_edge_detection_enabled(const Scene *scene, bool use_evaluated);
bool is_ed_decal_albedo_needed(const Scene *scene, bool use_evaluated);
bool is_ed_ao_shadow_needed(const Scene *scene, bool use_evaluated);
bool has_active_motion_blur_volumes(const Scene *scene, Depsgraph *depsgraph = nullptr);
bool has_active_perf_volumetrics(const Scene *scene, Depsgraph *depsgraph = nullptr);
bool has_active_cycles_ve_fog(const Scene *scene);
bool needs_cycles_aux_buffers(const Scene *scene, bool use_evaluated);
void apply_cycles_ve_fog(Depsgraph *depsgraph,
                         const Scene *scene,
                         gpu::Texture *color_tx,
                         gpu::Texture *depth_tx,
                         const float winmat[16],
                         const float viewmat[16],
                         const float viewinv[16],
                         int width,
                         int height);
void apply_cycles_perf_volumetrics(Depsgraph *depsgraph,
                                   const Scene *scene,
                                   gpu::Texture *color_tx,
                                   gpu::Texture *depth_tx,
                                   const float winmat[16],
                                   const float viewmat[16],
                                   const float viewinv[16],
                                   int width,
                                   int height);
void apply_static_motion_blur(Depsgraph *depsgraph,
                              const Scene *scene,
                              gpu::Texture *color_tx,
                              gpu::Texture *depth_tx,
                              const float winmat[16],
                              const float viewmat[16],
                              const float viewinv[16],
                              int width,
                              int height,
                              bool use_drw_cache = true);
gpu::Texture *render_decal_albedo(Depsgraph *depsgraph,
                                  const float winmat[16],
                                  const float viewmat[16],
                                  const float viewinv[16],
                                  gpu::Texture *depth_tx,
                                  gpu::Texture *normal_tx,
                                  bool normal_is_signed,
                                  int width,
                                  int height,
                                  gpu::Texture *out_override = nullptr);
gpu::Texture *render_cycles_ed_ao_shadow(Depsgraph *depsgraph,
                                         const Scene *scene,
                                         const float winmat[16],
                                         const float wininv[16],
                                         const float viewmat[16],
                                         const float viewinv[16],
                                         gpu::Texture *depth_tx,
                                         gpu::Texture *normal_tx,
                                         bool normal_is_signed,
                                         int width,
                                         int height,
                                         gpu::Texture *ao_pass_tx = nullptr,
                                         gpu::Texture *diff_dir_tx = nullptr,
                                         gpu::Texture *diff_col_tx = nullptr);
void run_cycles_custom_passes(const Scene *scene,
                              gpu::Texture *color_tx,
                              const DuFrameAuxContext *aux);
void capture_eevee_debug_aov(const Scene *scene,
                             const DuFrameAuxContext *aux,
                             int width,
                             int height);
void set_active_frame_aux(const DuFrameAuxContext *aux);
const DuFrameAuxContext *get_active_frame_aux();
gpu::Texture *get_debug_aov_texture();
void clear_active_frame_aux();

}  // namespace blender::du_core_host
