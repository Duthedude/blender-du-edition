/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Thin EEVEE wrapper forwarding Custom Pass Host v2 execution to du_core_fx.dll.
 */

#include <cstring>

#include "GPU_state.hh"

#include "du_core_fx/du_core_host.hh"
#include "eevee_custom_passes.hh"
#include "eevee_instance.hh"

namespace blender::eevee {

void CustomPassManager::reload_all()
{
  du_core_host::reload_plugin();
}

void CustomPassManager::free_static()
{
  du_core_host::unload_plugin();
}

bool CustomPassManager::has_stage(CustomPassStage stage) const
{
  switch (stage) {
    case CustomPassStage::AFTER_OPAQUE:
      return has_after_opaque_;
    case CustomPassStage::AFTER_FOG:
      return has_after_fog_;
    case CustomPassStage::POST_FX:
      return has_post_fx_;
  }
  return false;
}

void CustomPassManager::init()
{
  needs_gbuffer_ = false;
  has_opaque_snapshot_ = false;
  has_after_opaque_ = false;
  has_after_fog_ = false;
  has_post_fx_ = false;

  if (inst_.is_light_bake) {
    return;
  }
  const DuCorePluginExports *fx = du_core_host::get_exports();
  if (!fx || !fx->query_custom_pass_requirements) {
    return;
  }
  const bool use_eval = inst_.is_image_render || inst_.is_playback;
  fx->query_custom_pass_requirements(reinterpret_cast<const DuSceneHandle *>(inst_.scene),
                                     use_eval,
                                     false,
                                     &needs_gbuffer_,
                                     &has_after_opaque_,
                                     &has_after_fog_,
                                     &has_post_fx_);
  if (du_core_host::is_pass_debug_enabled(inst_.scene, use_eval)) {
    needs_gbuffer_ = true;
    has_after_fog_ = true;
  }
}

void CustomPassManager::end_sync()
{
  /* Manifests & shaders are hot-managed inside du_core_fx.dll. */
}

void CustomPassManager::capture_opaque_gbuffer(int2 extent)
{
  const int hdr_layers = inst_.gbuffer.header_tx.depth();
  const int nrm_layers = inst_.gbuffer.normal_tx.depth();
  if (hdr_layers <= 0 || nrm_layers <= 0) {
    return;
  }
  opaque_header_tx_.acquire_2d_array(extent,
                                     hdr_layers,
                                     gpu::TextureFormat::UINT_32,
                                     GPU_TEXTURE_USAGE_SHADER_READ |
                                         GPU_TEXTURE_USAGE_SHADER_WRITE);
  opaque_normal_tx_.acquire_2d_array(extent,
                                     nrm_layers,
                                     gpu::TextureFormat::UNORM_16_16,
                                     GPU_TEXTURE_USAGE_SHADER_READ |
                                         GPU_TEXTURE_USAGE_SHADER_WRITE);
  GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_UPDATE |
                     GPU_BARRIER_TEXTURE_FETCH);
  GPU_texture_copy(opaque_header_tx_, inst_.gbuffer.header_tx);
  GPU_texture_copy(opaque_normal_tx_, inst_.gbuffer.normal_tx);
  GPU_memory_barrier(GPU_BARRIER_TEXTURE_UPDATE | GPU_BARRIER_TEXTURE_FETCH |
                     GPU_BARRIER_SHADER_IMAGE_ACCESS);
  has_opaque_snapshot_ = true;
}

void CustomPassManager::release_opaque_gbuffer()
{
  if (has_opaque_snapshot_) {
    opaque_header_tx_.release();
    opaque_normal_tx_.release();
    has_opaque_snapshot_ = false;
  }
}

void CustomPassManager::render(CustomPassStage stage,
                               View &view,
                               int2 extent,
                               gpu::Texture *target_override)
{
  if (!has_stage(stage)) {
    return;
  }
  const DuCorePluginExports *fx = du_core_host::get_exports();
  if (!fx || !fx->run_custom_passes) {
    return;
  }

  gpu::Texture *target_tx = target_override ? target_override :
                                              static_cast<gpu::Texture *>(
                                                  inst_.render_buffers.combined_tx);
  const bool gbuf_live = (stage != CustomPassStage::POST_FX) &&
                         inst_.gbuffer.header_tx.is_valid() && inst_.gbuffer.normal_tx.is_valid();

  DuFrameAuxContext aux{};
  const float4x4 winmat = view.winmat();
  const float4x4 wininv = view.wininv();
  const float4x4 viewmat = view.viewmat();
  const float4x4 viewinv = view.viewinv();
  std::memcpy(aux.winmat, winmat.ptr(), sizeof(aux.winmat));
  std::memcpy(aux.wininv, wininv.ptr(), sizeof(aux.wininv));
  std::memcpy(aux.viewmat, viewmat.ptr(), sizeof(aux.viewmat));
  std::memcpy(aux.viewinv, viewinv.ptr(), sizeof(aux.viewinv));
  const float3 cam_pos = viewinv.location();
  aux.camera_pos[0] = cam_pos.x;
  aux.camera_pos[1] = cam_pos.y;
  aux.camera_pos[2] = cam_pos.z;
  aux.camera_pos[3] = (winmat[3][3] == 0.0f) ? 1.0f : 0.0f;
  aux.width = extent.x;
  aux.height = extent.y;
  aux.frame = inst_.scene ? inst_.scene->r.cfra : 1;
  aux.is_cycles = false;
  aux.is_image_render = inst_.is_image_render;
  aux.is_playback = inst_.is_playback;
  aux.use_evaluated = inst_.is_image_render || inst_.is_playback;
  aux.view_key = reinterpret_cast<uint64_t>(inst_.rv3d);

  aux.depth_tx = reinterpret_cast<DuGpuTexture *>(
      static_cast<gpu::Texture *>(inst_.render_buffers.depth_tx));
  aux.prepass_normal_tx = reinterpret_cast<DuGpuTexture *>(
      static_cast<gpu::Texture *>(inst_.render_buffers.prepass_normal_tx));
  aux.prepass_normal_is_signed = false;
  if (gbuf_live) {
    aux.gbuf_header_tx = reinterpret_cast<DuGpuTexture *>(
        static_cast<gpu::Texture *>(inst_.gbuffer.header_tx));
    aux.gbuf_normal_tx = reinterpret_cast<DuGpuTexture *>(
        static_cast<gpu::Texture *>(inst_.gbuffer.normal_tx));
    aux.gbuf_closure_tx = reinterpret_cast<DuGpuTexture *>(
        static_cast<gpu::Texture *>(inst_.gbuffer.closure_tx));
    if (has_opaque_snapshot_) {
      aux.opq_header_tx = reinterpret_cast<DuGpuTexture *>(
          static_cast<gpu::Texture *>(opaque_header_tx_));
      aux.opq_normal_tx = reinterpret_cast<DuGpuTexture *>(
          static_cast<gpu::Texture *>(opaque_normal_tx_));
    }
  }
  aux.velocity_tx = reinterpret_cast<DuGpuTexture *>(
      static_cast<gpu::Texture *>(inst_.render_buffers.vector_tx));
  aux.object_id_tx = reinterpret_cast<DuGpuTexture *>(
      static_cast<gpu::Texture *>(inst_.render_buffers.object_id_tx));

  fx->run_custom_passes(int(stage),
                        reinterpret_cast<const DuSceneHandle *>(inst_.scene),
                        reinterpret_cast<DuGpuTexture *>(target_tx),
                        &aux);

  if (stage == CustomPassStage::AFTER_FOG) {
    release_opaque_gbuffer();
  }
}

}  // namespace blender::eevee
