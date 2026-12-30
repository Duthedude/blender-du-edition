/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup draw
 *
 * Engine-agnostic GPU post-processing pipeline (Unity HDRP Volume Overrides port).
 * Runs in both EEVEE and Cycles (3D Viewport and F12 Render).
 */

#pragma once

namespace blender {

struct Depsgraph;
struct IDProperty;
struct Scene;

namespace gpu {
class Texture;
}  // namespace gpu

/**
 * Evaluates active Local/Global Post-Processing Volumes (OB_EMPTY_POST_PROCESS) for the
 * current camera position and caches the blended IDProperty group on the calling thread.
 */
void DRW_post_process_begin_view(Depsgraph *depsgraph,
                                 const Scene *scene,
                                 const float cam_world_pos[3],
                                 bool use_evaluated);

/** Releases the calling thread's cached blended Post-Processing Volume group. */
void DRW_post_process_end_view();

/**
 * Returns the effective (blended) `post_processing` IDProperty group for \a scene.
 * Returns the active Local Volume blended group when bound on this thread, otherwise falls back
 * to \a scene's global `post_processing` group.
 */
const IDProperty *DRW_post_process_get_effective_group(const Scene *scene, bool use_evaluated);

/**
 * Returns true if at least one post-processing override is enabled on \a scene.
 * When \a use_evaluated is false, reads directly from the original Scene ID for
 * live viewport slider updates without resetting Cycles samples.
 */
bool DRW_post_process_is_enabled(const Scene *scene, bool use_evaluated);

/**
 * Executes the enabled post-processing stages in-place on \a color_tx.
 * \a color_tx must be a 2D RGBA float/half-float texture created with
 * GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE (and copyable).
 */
void DRW_post_process_apply_texture(const Scene *scene,
                                    gpu::Texture *color_tx,
                                    bool use_evaluated);

/**
 * Cancels pending Virtual Geometry async builds and frees CPU cluster pool memory safely
 * without requiring an active GPU context (GPU SSBOs are freed on next draw).
 */
void DRW_vg_pool_clear_cpu_and_cancel();

/**
 * Releases cached post-processing GPU shaders. Called from DRW_shaders_free().
 */
void DRW_post_process_free();

/**
 * Returns true when Cycles needs auxiliary Reverse-Z depth / world-normal / object-id buffers
 * (either a non-AFTER_OPAQUE Custom Pass is active, or Pass Debug is enabled).
 */
bool DRW_du_needs_cycles_aux_buffers(const Scene *scene, bool use_evaluated);

/**
 * Returns true when Pass Debug Volume Override is enabled on \a scene.
 */
bool DRW_du_is_pass_debug_enabled(const Scene *scene, bool use_evaluated);

/**
 * Returns true when Edge Detection Replace mode requests unlit decal albedo rendering.
 */
bool DRW_du_is_ed_decal_albedo_needed(const Scene *scene, bool use_evaluated);

/**
 * Returns true when Edge Detection requests AO shading, shadow fill, or cast shadow contours.
 */
bool DRW_du_is_ed_ao_shadow_needed(const Scene *scene, bool use_evaluated);

/**
 * Returns true when Static Motion Blur Volumes are active (Motion Blur enabled & >=1 volume).
 */
bool DRW_du_has_active_motion_blur_volumes(const Scene *scene);
bool DRW_du_has_active_perf_volumetrics(const Scene *scene);
bool DRW_du_has_active_cycles_ve_fog(const Scene *scene);

/**
 * Executes Cycles F12 hybrid Custom Passes (AFTER_FOG -> POST_FX) + Post-Processing + Pass Debug
 * on \a color_tx using Cycles RenderPass buffers (\a depth_linear_data = RE_PASSNAME_DEPTH float1,
 * \a normal_ws_data = RE_PASSNAME_NORMAL float3/4).
 */
void DRW_du_run_cycles_f12_fx(Depsgraph *depsgraph,
                              const Scene *scene,
                              gpu::Texture *color_tx,
                              int width,
                              int height,
                              const float winmat[16],
                              const float viewinv[16],
                              const float *depth_linear_data,
                              int depth_channels,
                              const float *normal_ws_data,
                              int normal_channels,
                              const float *ao_data = nullptr,
                              int ao_channels = 0,
                              const float *diff_dir_data = nullptr,
                              int diff_dir_channels = 0,
                              const float *diff_col_data = nullptr,
                              int diff_col_channels = 0);

/**
 * Clears any active per-frame auxiliary buffer override after viewport post-processing finishes.
 */
void DRW_du_clear_active_frame_aux();

}  // namespace blender
