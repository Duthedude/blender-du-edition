/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup draw
 *
 * Thin host wrapper forwarding post-processing calls to hot-reloadable du_core_fx.dll.
 */

#include "DRW_post_process.hh"

#include "du_core_fx/du_core_host.hh"

namespace blender {

void DRW_post_process_begin_view(Depsgraph *depsgraph,
                                 const Scene *scene,
                                 const float cam_world_pos[3],
                                 bool use_evaluated)
{
  du_core_host::post_process_begin_view(depsgraph, scene, cam_world_pos, use_evaluated);
}

void DRW_post_process_end_view()
{
  du_core_host::post_process_end_view();
}

const IDProperty *DRW_post_process_get_effective_group(const Scene *scene, bool use_evaluated)
{
  return du_core_host::post_process_get_effective_group(scene, use_evaluated);
}

bool DRW_post_process_is_enabled(const Scene *scene, bool use_evaluated)
{
  const DuCorePluginExports *fx = du_core_host::get_exports();
  if (!fx || !fx->is_post_process_enabled) {
    return false;
  }
  return fx->is_post_process_enabled(reinterpret_cast<const DuSceneHandle *>(scene), use_evaluated);
}

void DRW_post_process_apply_texture(const Scene *scene,
                                    gpu::Texture *color_tx,
                                    bool use_evaluated)
{
  const DuCorePluginExports *fx = du_core_host::get_exports();
  if (!fx || !fx->apply_post_process) {
    return;
  }
  DuFrameAuxContext aux{};
  if (const DuFrameAuxContext *active = du_core_host::get_active_frame_aux()) {
    aux = *active;
  }
  aux.use_evaluated = use_evaluated;
  if (!aux.debug_aov_tx) {
    aux.debug_aov_tx = reinterpret_cast<DuGpuTexture *>(du_core_host::get_debug_aov_texture());
  }
  fx->apply_post_process(reinterpret_cast<const DuSceneHandle *>(scene),
                         reinterpret_cast<DuGpuTexture *>(color_tx),
                         &aux);
}

void DRW_post_process_free()
{
  du_core_host::unload_plugin();
}

bool DRW_du_needs_cycles_aux_buffers(const Scene *scene, bool use_evaluated)
{
  return du_core_host::needs_cycles_aux_buffers(scene, use_evaluated);
}

bool DRW_du_is_pass_debug_enabled(const Scene *scene, bool use_evaluated)
{
  return du_core_host::is_pass_debug_enabled(scene, use_evaluated);
}

bool DRW_du_is_ed_decal_albedo_needed(const Scene *scene, bool use_evaluated)
{
  return du_core_host::is_ed_decal_albedo_needed(scene, use_evaluated);
}

bool DRW_du_is_ed_ao_shadow_needed(const Scene *scene, bool use_evaluated)
{
  return du_core_host::is_ed_ao_shadow_needed(scene, use_evaluated);
}

bool DRW_du_has_active_motion_blur_volumes(const Scene *scene)
{
  return du_core_host::has_active_motion_blur_volumes(scene, nullptr);
}

bool DRW_du_has_active_perf_volumetrics(const Scene *scene)
{
  return du_core_host::has_active_perf_volumetrics(scene, nullptr);
}

bool DRW_du_has_active_cycles_ve_fog(const Scene *scene)
{
  return du_core_host::has_active_cycles_ve_fog(scene);
}

void DRW_du_clear_active_frame_aux()
{
  du_core_host::clear_active_frame_aux();
}

}  // namespace blender
