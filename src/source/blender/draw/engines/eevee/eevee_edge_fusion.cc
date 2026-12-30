/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 */

#include "DNA_scene_edge_fusion.hh"
#include "DNA_scene_types.h"
#include "GPU_debug.hh"
#include "GPU_state.hh"

#include "eevee_edge_fusion.hh"
#include "eevee_instance.hh"

namespace blender::eevee {

void EdgeFusion::init()
{
  const SceneEEVEE &sce_eevee = inst_.scene->eevee;
  const bool flag_enabled = (sce_eevee.flag & SCE_EEVEE_EDGE_FUSION_ENABLED) != 0;
  const float intensity = eevee_ef::get_intensity(sce_eevee);
  const int debug_mode = eevee_ef::get_debug_mode(sce_eevee);
  const bool has_effect = (intensity > 1e-4f) || (debug_mode != SCE_EEVEE_EDGE_FUSION_DEBUG_NONE);
  enabled_ = !inst_.is_light_bake && flag_enabled && has_effect;
}

void EdgeFusion::sync()
{
  if (!enabled_) {
    return;
  }

  const SceneEEVEE &sce_eevee = inst_.scene->eevee;
  const int dna_flags = eevee_ef::get_flags(sce_eevee);

  data_.params0 = float4(math::clamp(eevee_ef::get_intensity(sce_eevee), 0.0f, 1.0f),
                         math::clamp(eevee_ef::get_world_radius(sce_eevee), 0.005f, 3.0f),
                         math::max(eevee_ef::get_max_distance(sce_eevee), 1.0f),
                         float(math::clamp(eevee_ef::get_max_screen_radius(sce_eevee), 2, 64)));
  data_.params1 = float4(math::clamp(eevee_ef::get_noise_intensity(sce_eevee), 0.0f, 1.0f),
                         math::clamp(eevee_ef::get_noise_scale(sce_eevee), 0.1f, 20.0f),
                         math::clamp(eevee_ef::get_shadow_protection(sce_eevee), 0.0f, 1.0f),
                         math::clamp(eevee_ef::get_contact_crevice(sce_eevee), 0.0f, 1.0f));
  data_.params2 = float4(
      math::clamp(eevee_ef::get_intra_normal_threshold(sce_eevee), 0.0f, 0.99f),
      math::clamp(eevee_ef::get_intra_depth_threshold(sce_eevee), 0.01f, 1.0f),
      math::clamp(eevee_ef::get_compare_split(sce_eevee), 0.0f, 1.0f),
      ((dna_flags & SCE_EEVEE_EDGE_FUSION_COMPARE) != 0) ? 1.0f : 0.0f);

  int ef_flags = 0;
  if ((dna_flags & SCE_EEVEE_EDGE_FUSION_JITTER) != 0) {
    ef_flags |= EDGE_FUSION_FLAG_JITTER;
  }
  if ((dna_flags & SCE_EEVEE_EDGE_FUSION_INTRA_OBJECT) != 0) {
    ef_flags |= EDGE_FUSION_FLAG_INTRA_OBJECT;
  }

  const int samples = math::clamp(eevee_ef::get_samples(sce_eevee), 4, 24);
  const int binary_steps = math::clamp(eevee_ef::get_binary_steps(sce_eevee), 0, 5);
  data_.config = int4(samples, binary_steps, ef_flags, eevee_ef::get_debug_mode(sce_eevee));

  const GPUSamplerState linear_clamp = {GPU_SAMPLER_FILTERING_LINEAR,
                                        GPU_SAMPLER_EXTEND_MODE_EXTEND,
                                        GPU_SAMPLER_EXTEND_MODE_EXTEND};
  const GPUSamplerState nearest_clamp = GPUSamplerState::default_sampler();

  pass_.init();
  pass_.shader_set(inst_.shaders.static_shader_get(EDGE_FUSION));
  pass_.bind_ubo("ef", &data_);
  pass_.bind_texture("in_color_tx", &inst_.render_buffers.combined_tx, linear_clamp);
  pass_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest_clamp);
  pass_.bind_texture("object_id_tx", &inst_.render_buffers.object_id_tx, nearest_clamp);
  pass_.bind_texture("prepass_normal_tx", &inst_.render_buffers.prepass_normal_tx, nearest_clamp);
  inst_.gbuffer.bind_resources(pass_);
  pass_.bind_image("out_color_img", &output_tx_);
  pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
  pass_.dispatch(&dispatch_size_);
  pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_UPDATE |
                GPU_BARRIER_TEXTURE_FETCH);
}

void EdgeFusion::render(View &view, int2 extent)
{
  if (!enabled_) {
    return;
  }

  data_.screen = int4(
      extent.x, extent.y, int(inst_.sampling.sample_index() & 0xFFFFu), 0);
  data_.push_update();

  dispatch_size_ = int3(math::divide_ceil(extent, int2(EDGE_FUSION_GROUP_SIZE)), 1);

  GPU_debug_group_begin("Edge Fusion");

  output_tx_.acquire_2d(extent,
                        RenderBuffers::color_format,
                        GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE);

  inst_.manager->submit(pass_, view);

  GPU_texture_copy(inst_.render_buffers.combined_tx, output_tx_);
  GPU_memory_barrier(GPU_BARRIER_TEXTURE_UPDATE | GPU_BARRIER_TEXTURE_FETCH |
                     GPU_BARRIER_SHADER_IMAGE_ACCESS);

  output_tx_.release();

  GPU_debug_group_end();
}

}  // namespace blender::eevee
