/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 */

#include <cstring>
#include <memory>

#include "BLI_time.hh"
#include "DNA_material_types.h"
#include "DNA_texture_types.h"

#include "BKE_image.hh"
#include "BKE_lib_id.hh"
#include "BKE_material.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_tree_update.hh"
#include "BKE_node_runtime.hh"
#include "BKE_scene.hh"
#include "DNA_node_types.h"

#include "eevee_instance.hh"
#include "eevee_material.hh"
#include "GPU_ray_tracing.hh"

namespace blender::eevee {

/* -------------------------------------------------------------------- */
/** \name Material
 *
 * \{ */

MaterialModule::MaterialModule(Instance &inst) : inst_(inst)
{
  {
    diffuse_mat = BKE_id_new_nomain<blender::Material>("EEVEE default diffuse");
    bNodeTree *ntree = diffuse_mat->nodetree;
    diffuse_mat->surface_render_method = MA_SURFACE_METHOD_FORWARD;

    /* Use 0.18 as it is close to middle gray. Middle gray is typically defined as 18% reflectance
     * of visible light and commonly used for VFX balls. */
    bNode *bsdf = bke::node_add_static_node(nullptr, *ntree, SH_NODE_BSDF_DIFFUSE);
    bNodeSocket *base_color = bke::node_find_socket(*bsdf, SOCK_IN, "Color"_ustr);
    copy_v3_fl((static_cast<bNodeSocketValueRGBA *>(base_color->default_value))->value, 0.18f);

    bNode *output = bke::node_add_static_node(nullptr, *ntree, SH_NODE_OUTPUT_MATERIAL);

    bke::node_add_link(*ntree,
                       *bsdf,
                       *bke::node_find_socket(*bsdf, SOCK_OUT, "BSDF"_ustr),
                       *output,
                       *bke::node_find_socket(*output, SOCK_IN, "Surface"_ustr));

    bke::node_set_active(*ntree, *output);
    BKE_ntree_update_without_main(*ntree);
  }
  {
    metallic_mat = BKE_id_new_nomain<blender::Material>("EEVEE default metal");
    bNodeTree *ntree = metallic_mat->nodetree;
    metallic_mat->surface_render_method = MA_SURFACE_METHOD_FORWARD;

    bNode *bsdf = bke::node_add_static_node(nullptr, *ntree, SH_NODE_BSDF_GLOSSY);
    bNodeSocket *base_color = bke::node_find_socket(*bsdf, SOCK_IN, "Color"_ustr);
    copy_v3_fl((static_cast<bNodeSocketValueRGBA *>(base_color->default_value))->value, 1.0f);
    bNodeSocket *roughness = bke::node_find_socket(*bsdf, SOCK_IN, "Roughness"_ustr);
    (static_cast<bNodeSocketValueFloat *>(roughness->default_value))->value = 0.0f;

    bNode *output = bke::node_add_static_node(nullptr, *ntree, SH_NODE_OUTPUT_MATERIAL);

    bke::node_add_link(*ntree,
                       *bsdf,
                       *bke::node_find_socket(*bsdf, SOCK_OUT, "BSDF"_ustr),
                       *output,
                       *bke::node_find_socket(*output, SOCK_IN, "Surface"_ustr));

    bke::node_set_active(*ntree, *output);
    BKE_ntree_update_without_main(*ntree);
  }
  {
    default_surface = reinterpret_cast<blender::Material *>(BKE_id_copy_ex(
        nullptr, &BKE_material_default_surface()->id, nullptr, LIB_ID_COPY_LOCALIZE));
    default_volume = reinterpret_cast<blender::Material *>(BKE_id_copy_ex(
        nullptr, &BKE_material_default_volume()->id, nullptr, LIB_ID_COPY_LOCALIZE));
  }
  {
    error_mat_ = BKE_id_new_nomain<blender::Material>("EEVEE default error");
    bNodeTree *ntree = error_mat_->nodetree;

    /* Use emission and output material to be compatible with both World and Material. */
    bNode *bsdf = bke::node_add_static_node(nullptr, *ntree, SH_NODE_EMISSION);
    bNodeSocket *color = bke::node_find_socket(*bsdf, SOCK_IN, "Color"_ustr);
    copy_v3_fl3(
        (static_cast<bNodeSocketValueRGBA *>(color->default_value))->value, 1.0f, 0.0f, 1.0f);

    bNode *output = bke::node_add_static_node(nullptr, *ntree, SH_NODE_OUTPUT_MATERIAL);

    bke::node_add_link(*ntree,
                       *bsdf,
                       *bke::node_find_socket(*bsdf, SOCK_OUT, "Emission"_ustr),
                       *output,
                       *bke::node_find_socket(*output, SOCK_IN, "Surface"_ustr));

    bke::node_set_active(*ntree, *output);
    BKE_ntree_update_without_main(*ntree);
  }
}

MaterialModule::~MaterialModule()
{
  decal_baked_alpha_map_.clear();
  pending_decal_alpha_bakes_.clear();
  BKE_decal_clear_active_context();
  BKE_id_free(nullptr, metallic_mat);
  BKE_id_free(nullptr, diffuse_mat);
  BKE_id_free(nullptr, default_surface);
  BKE_id_free(nullptr, default_volume);
  BKE_id_free(nullptr, error_mat_);
}

void MaterialModule::begin_sync()
{
  float frame = BKE_scene_frame_get(inst_.scene);

  Scene *scene = inst_.scene;
  bool frame_change = assign_if_different(material_frame, frame);
  bool time_change = assign_if_different(material_time, float(FRA2TIME(frame)));

  material_time_changed = (time_change || frame_change);

  inst_.uniform_data.data.scene.time = material_time;
  inst_.uniform_data.data.scene.frame = material_frame;

  queued_shaders_count = 0;
  queued_textures_count = 0;
  queued_optimize_shaders_count = 0;

  /* Collect visible native decal projectors once per sync and refresh SSBO in-place.
   * Alpha-clip decals are chained via DecalPackedParams::_pad_end (low16=bindless tex slot,
   * high16=next cutout slot) so receiver materials never recompile when decals change. */
  BKE_decal_collect_scene_projectors(inst_.depsgraph,
                                     inst_.uniform_data.decal_projectors,
                                     inst_.uniform_data.decal_collections,
                                     inst_.uniform_data.decal_topology_hash);
  inst_.uniform_data.decal_cutout_projectors.clear();
  pending_decal_alpha_bakes_.clear();
  ++decal_bake_epoch_;
  auto hash_decal_ntree = [](const bNodeTree *nt) -> uint64_t {
    uint64_t h = 1469598103934665603ULL;
    auto mix_u64 = [&](uint64_t v) { h = (h ^ v) * 1099511628211ULL; };
    auto mix_f32 = [&](float v) {
      uint32_t bits = 0;
      std::memcpy(&bits, &v, sizeof(bits));
      mix_u64(bits);
    };
    auto mix_str = [&](const char *s) {
      if (s == nullptr) {
        mix_u64(0u);
        return;
      }
      while (*s != '\0') {
        mix_u64(uint8_t(*s++));
      }
      mix_u64(0xFFu);
    };
    if (nt == nullptr) {
      return h;
    }
    mix_u64(uint64_t(nt->runtime ? nt->runtime->changed_flag : 0u));
    nt->ensure_topology_cache();
    mix_u64(uint64_t(nt->all_nodes().size()));
    mix_u64(uint64_t(nt->all_links().size()));
    for (const bNode *node : nt->all_nodes()) {
      mix_u64(uint64_t(node->identifier));
      mix_u64(uint64_t(node->type_legacy));
      mix_u64(uint64_t(node->flag & ~(NODE_SELECT | NODE_ACTIVE | NODE_COLLAPSED | NODE_PREVIEW)));
      mix_u64(uint64_t(node->custom1));
      mix_u64(uint64_t(node->custom2));
      mix_u64(uintptr_t(node->id));
      if (node->id != nullptr) {
        mix_u64(uint64_t(node->id->session_uid));
      }
      for (const bNodeSocket *sock : node->input_sockets()) {
        if (sock->default_value == nullptr) {
          continue;
        }
        if (sock->type == SOCK_FLOAT) {
          mix_f32(static_cast<const bNodeSocketValueFloat *>(sock->default_value)->value);
        }
        else if (sock->type == SOCK_RGBA) {
          const float *v = static_cast<const bNodeSocketValueRGBA *>(sock->default_value)->value;
          for (int k = 0; k < 4; k++) {
            mix_f32(v[k]);
          }
        }
        else if (sock->type == SOCK_VECTOR) {
          const float *v = static_cast<const bNodeSocketValueVector *>(sock->default_value)->value;
          for (int k = 0; k < 3; k++) {
            mix_f32(v[k]);
          }
        }
        else if (sock->type == SOCK_INT) {
          mix_u64(uint64_t(static_cast<const bNodeSocketValueInt *>(sock->default_value)->value));
        }
        else if (sock->type == SOCK_BOOLEAN) {
          mix_u64(
              uint64_t(static_cast<const bNodeSocketValueBoolean *>(sock->default_value)->value));
        }
      }
      if (node->storage != nullptr) {
        switch (node->type_legacy) {
          case SH_NODE_VALTORGB: {
            const ColorBand *cb = static_cast<const ColorBand *>(node->storage);
            mix_u64(uint64_t(cb->tot));
            mix_u64(uint64_t(cb->ipotype));
            mix_u64(uint64_t(cb->ipotype_hue));
            mix_u64(uint64_t(cb->color_mode));
            for (int k = 0; k < cb->tot && k < int(sizeof(cb->data) / sizeof(cb->data[0])); k++) {
              mix_f32(cb->data[k].pos);
              mix_f32(cb->data[k].r);
              mix_f32(cb->data[k].g);
              mix_f32(cb->data[k].b);
              mix_f32(cb->data[k].a);
            }
            break;
          }
          case SH_NODE_MIX: {
            const NodeShaderMix *mix = static_cast<const NodeShaderMix *>(node->storage);
            mix_u64(uint64_t(mix->data_type));
            mix_u64(uint64_t(mix->factor_mode));
            mix_u64(uint64_t(mix->clamp_factor));
            mix_u64(uint64_t(mix->clamp_result));
            mix_u64(uint64_t(mix->blend_type));
            break;
          }
          case SH_NODE_TEX_NOISE: {
            const NodeTexNoise *noise = static_cast<const NodeTexNoise *>(node->storage);
            mix_u64(uint64_t(noise->dimensions));
            mix_u64(uint64_t(noise->type));
            mix_u64(uint64_t(noise->normalize));
            break;
          }
          case SH_NODE_MAP_RANGE: {
            const NodeMapRange *mr = static_cast<const NodeMapRange *>(node->storage);
            mix_u64(uint64_t(mr->data_type));
            mix_u64(uint64_t(mr->interpolation_type));
            mix_u64(uint64_t(mr->clamp));
            break;
          }
          case SH_NODE_SEPARATE_COLOR:
          case SH_NODE_COMBINE_COLOR: {
            const NodeCombSepColor *csc = static_cast<const NodeCombSepColor *>(node->storage);
            mix_u64(uint64_t(csc->mode));
            break;
          }
          case SH_NODE_TEX_IMAGE: {
            const NodeTexImage *nti = static_cast<const NodeTexImage *>(node->storage);
            mix_u64(uint64_t(nti->extension));
            mix_u64(uint64_t(nti->interpolation));
            mix_u64(uint64_t(nti->projection));
            mix_f32(nti->projection_blend);
            break;
          }
          default:
            break;
        }
      }
    }
    for (const bNodeLink *link : nt->all_links()) {
      mix_u64(uint64_t(link->is_used() ? 1u : 0u));
      mix_u64(uint64_t(link->is_muted() ? 1u : 0u));
      mix_u64(uint64_t(link->fromnode ? link->fromnode->identifier : 0));
      mix_str(link->fromsock ? link->fromsock->identifier : nullptr);
      mix_u64(uint64_t(link->tonode ? link->tonode->identifier : 0));
      mix_str(link->tosock ? link->tosock->identifier : nullptr);
    }
    return h;
  };
  const int decal_count = inst_.uniform_data.decal_projectors.size();
  int cutout_head = -1;
  int prev_cutout_idx = -1;
  uint64_t cutout_state_hash = 0;
  for (int i = 0; i < decal_count; i++) {
    DecalProjectorEntry &entry = inst_.uniform_data.decal_projectors[i];
    DecalPackedParams packed = entry.params;
    uint32_t tex_slot = 0xFFFFu;
    entry.baked_alpha_gpu_tx = nullptr;
    uint64_t cutout_nt_hash = 0;
    bool cutout_queued_bake = false;
    bool cutout_uses_baked_nt = false;
    const bool is_cutout = (packed.flags0 & DECAL_FLAG0_ALPHA_CLIP) != 0 &&
                           packed.size_opacity[3] > 1e-4f;
    if (is_cutout) {
      if (entry.uses_nodetree && entry.alpha_needs_gpu_bake && entry.decal_mat != nullptr &&
          entry.decal_mat->nodetree != nullptr)
      {
        const uint64_t nt_hash = hash_decal_ntree(entry.decal_mat->nodetree);
        cutout_uses_baked_nt = true;
        cutout_nt_hash = nt_hash;
        std::unique_ptr<DecalBakedAlphaEntry> &bake_ptr =
            decal_baked_alpha_map_.lookup_or_add_default(entry.decal_mat);
        if (!bake_ptr) {
          bake_ptr = std::make_unique<DecalBakedAlphaEntry>();
        }
        bake_ptr->last_seen_epoch = decal_bake_epoch_;
        constexpr int kDecalAlphaBakeRes = 256;
        const eGPUTextureUsage bake_usage = GPU_TEXTURE_USAGE_SHADER_READ |
                                            GPU_TEXTURE_USAGE_ATTACHMENT;
        const bool created = bake_ptr->albedo_alpha_tx.ensure_2d(
            gpu::TextureFormat::UNORM_8_8_8_8, int2(kDecalAlphaBakeRes), bake_usage);
        bake_ptr->normal_rm_tx.ensure_2d(
            gpu::TextureFormat::UNORM_8_8_8_8, int2(kDecalAlphaBakeRes), bake_usage);
        bake_ptr->emission_tx.ensure_2d(
            gpu::TextureFormat::UNORM_8_8_8_8, int2(kDecalAlphaBakeRes), bake_usage);
        bool queued_bake = false;
        if (created || !bake_ptr->valid || bake_ptr->ntree_hash != nt_hash) {
          GPUMaterial *bake_gpumat = inst_.shaders.material_shader_get(
              const_cast<blender::Material *>(entry.decal_mat),
              entry.decal_mat->nodetree,
              MAT_PIPE_RT_BAKE,
              MAT_GEOM_WORLD,
              false,
              nullptr);
          if (bake_gpumat != nullptr && GPU_material_status(bake_gpumat) == GPU_MAT_SUCCESS) {
            pending_decal_alpha_bakes_.append({entry.decal_mat, nt_hash, bake_gpumat});
            /* Leave bake_ptr->valid false until render_pending_decal_alpha_bakes() actually
             * submits the GPU bake, so a second render_sync() cannot silently drop it. */
            bake_ptr->valid = false;
            queued_bake = true;
          }
        }
        cutout_queued_bake = queued_bake;
        if (bake_ptr->valid || queued_bake) {
          entry.baked_alpha_gpu_tx = bake_ptr->albedo_alpha_tx;
          const int reg_slot = GPU_bindless_texture_register(
              bake_ptr->albedo_alpha_tx, true, true);
          if (reg_slot >= 0 && reg_slot < 0xFFFF) {
            tex_slot = uint32_t(reg_slot);
            packed.flags0 |= DECAL_FLAG0_CUSTOM_ALPHA;
            packed.tex_flags |= DECAL_TEX_CUSTOM_ALPHA;
            packed.custom_alpha_channel = 3;
          }
        }
      }
      if (tex_slot == 0xFFFFu) {
        const bool use_custom = (packed.flags0 & DECAL_FLAG0_CUSTOM_ALPHA) != 0 &&
                                (packed.tex_flags & DECAL_TEX_CUSTOM_ALPHA) != 0u &&
                                entry.custom_alpha_map != nullptr;
        blender::Image *cut_img = use_custom ?
                                      entry.custom_alpha_map :
                                      ((packed.tex_flags & DECAL_TEX_BASE) != 0u ?
                                           entry.base_color_map :
                                           nullptr);
        if (cut_img != nullptr) {
          const ImageGPUTextures gpu_tex = BKE_image_acquire_gpu_material_texture(
              cut_img, nullptr, false, false);
          if (gpu_tex.texture != nullptr) {
            inst_.manager->hold_texture(gpu_tex.texture);
            const int reg_slot = GPU_bindless_texture_register(gpu_tex.texture, true, true);
            if (reg_slot >= 0 && reg_slot < 0xFFFF) {
              tex_slot = uint32_t(reg_slot);
            }
          }
          if (gpu_tex.tile_mapping != nullptr) {
            inst_.manager->hold_texture(gpu_tex.tile_mapping);
          }
        }
      }
      /* Never flash a solid box hole while a procedural Shader Editor alpha bake is pending. */
      const bool missing_required_bake = entry.uses_nodetree && entry.alpha_needs_gpu_bake &&
                                         tex_slot == 0xFFFFu;
      if (missing_required_bake) {
        packed._pad_end = int32_t(0xFFFFFFFFu);
      }
      else {
        packed._pad_end = int32_t(tex_slot | (0xFFFFu << 16));
        if (cutout_head < 0) {
          cutout_head = i;
        }
        else {
          uint32_t prev_packed = uint32_t(inst_.uniform_data.decal_buf[prev_cutout_idx]._pad_end);
          prev_packed = (prev_packed & 0xFFFFu) | (uint32_t(i) << 16);
          inst_.uniform_data.decal_buf[prev_cutout_idx]._pad_end = int32_t(prev_packed);
        }
        prev_cutout_idx = i;
        if (cutout_state_hash == 0) {
          cutout_state_hash = 1469598103934665603ULL;
        }
        const uint8_t *raw = reinterpret_cast<const uint8_t *>(&packed);
        for (size_t b = 0; b < sizeof(DecalPackedParams); b += 8) {
          uint64_t word = 0;
          std::memcpy(&word, raw + b, std::min<size_t>(8, sizeof(DecalPackedParams) - b));
          cutout_state_hash = (cutout_state_hash ^ word) * 1099511628211ULL;
        }
        if (cutout_uses_baked_nt) {
          cutout_state_hash = (cutout_state_hash ^ cutout_nt_hash) * 1099511628211ULL;
          cutout_state_hash = (cutout_state_hash ^ uint64_t(cutout_queued_bake)) *
                              1099511628211ULL;
        }
      }
    }
    else {
      packed._pad_end = int32_t(0xFFFFFFFFu);
    }
    inst_.uniform_data.decal_buf[i] = packed;
  }
  if (decal_count == 0) {
    inst_.uniform_data.decal_buf[0] = {};
    inst_.uniform_data.decal_buf[0]._pad_end = int32_t(0xFFFFFFFFu);
    decal_baked_alpha_map_.clear();
  }
  else {
    decal_baked_alpha_map_.remove_if([&](const auto &item) {
      return !item.value || (item.value->last_seen_epoch + 4 < decal_bake_epoch_);
    });
  }
  inst_.uniform_data.decal_buf.push_update();
  inst_.uniform_data.pipeline.decal_cutout_head = cutout_head;
  inst_.uniform_data.pipeline.rt_disp_blas_active =
      (inst_.rt_scene.enabled() && inst_.rt_scene.shader_displacement_enabled()) ? 1 : 0;
  inst_.uniform_data.decal_cutout_topology_hash = 0;
  BKE_decal_set_active_collections(inst_.uniform_data.decal_collections);
  BKE_decal_set_active_compile_context({});
  BKE_decal_set_active_topology_hash(0);

  if (assign_if_different(prev_decal_cutout_hash_, cutout_state_hash)) {
    inst_.shadows.reset();
    if (inst_.is_viewport()) {
      inst_.sampling.reset();
    }
  }

  material_override = DEG_get_evaluated(inst_.depsgraph, inst_.view_layer->mat_override);

  uint64_t next_update = GPU_pass_global_compilation_count();
  gpu_pass_last_update_ = gpu_pass_next_update_;
  gpu_pass_next_update_ = next_update;

  material_map_.clear();
  shader_map_.clear();
}

void MaterialModule::render_pending_decal_alpha_bakes()
{
  if (pending_decal_alpha_bakes_.is_empty()) {
    return;
  }
  float4x4 viewmat = math::from_location<float4x4>(float3(0.0f, 0.0f, -2.0f));
  float4x4 winmat = float4x4::identity();
  winmat[2][2] = -0.2f;
  winmat[3][2] = -1.0f;
  decal_bake_view_.sync(viewmat, winmat);

  for (const PendingDecalAlphaBake &task : pending_decal_alpha_bakes_) {
    if (task.mat == nullptr || task.gpumat == nullptr ||
        GPU_material_status(task.gpumat) != GPU_MAT_SUCCESS)
    {
      continue;
    }
    auto *entry_ptr = decal_baked_alpha_map_.lookup_ptr(task.mat);
    if (entry_ptr == nullptr || !(*entry_ptr)) {
      continue;
    }
    DecalBakedAlphaEntry &entry = **entry_ptr;
    decal_bake_fb_.ensure(GPU_ATTACHMENT_NONE,
                          GPU_ATTACHMENT_TEXTURE(entry.albedo_alpha_tx),
                          GPU_ATTACHMENT_TEXTURE(entry.normal_rm_tx),
                          GPU_ATTACHMENT_TEXTURE(entry.emission_tx));
    decal_bake_ps_.init();
    decal_bake_ps_.framebuffer_set(&decal_bake_fb_);
    decal_bake_ps_.state_set(DRW_STATE_WRITE_COLOR);
    decal_bake_ps_.material_set(*inst_.manager, task.gpumat, false, inst_.anisotropic_filtering);
    decal_bake_ps_.push_constant("rt_bake_proc_scale", 1.0f);
    decal_bake_ps_.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
    decal_bake_ps_.bind_resources(inst_.uniform_data);
    decal_bake_ps_.bind_resources(inst_.sampling);
    decal_bake_ps_.draw_procedural(GPU_PRIM_TRIS, 1, 3);
    decal_bake_ps_.barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_FETCH);
    inst_.manager->submit(decal_bake_ps_, decal_bake_view_);
    entry.ntree_hash = task.ntree_hash;
    entry.valid = true;
  }
  pending_decal_alpha_bakes_.clear();
}

MaterialPass MaterialModule::material_pass_get(Object *ob,
                                               blender::Material *blender_mat,
                                               eMaterialPipeline pipeline_type,
                                               eMaterialGeometry geometry_type,
                                               eMaterialProbe probe_capture)
{
  bNodeTree *ntree = (blender_mat->nodetree != nullptr) ? blender_mat->nodetree :
                                                          default_surface->nodetree;

  /* We can't defer compilation in viewport image render, since we can't re-sync.(See #130235) */
  bool use_deferred_compilation = !inst_.is_viewport_image_render;

  const bool is_volume = ELEM(pipeline_type, MAT_PIPE_VOLUME_OCCUPANCY, MAT_PIPE_VOLUME_MATERIAL);
  blender::Material *default_mat = is_volume ? default_volume : default_surface;

  MaterialPass matpass = MaterialPass();
  matpass.gpumat = inst_.shaders.material_shader_get(
      blender_mat, ntree, pipeline_type, geometry_type, use_deferred_compilation, default_mat);

  const bool is_forward = ELEM(pipeline_type,
                               MAT_PIPE_FORWARD,
                               MAT_PIPE_PREPASS_FORWARD,
                               MAT_PIPE_PREPASS_FORWARD_VELOCITY,
                               MAT_PIPE_PREPASS_OVERLAP);

  switch (GPU_material_status(matpass.gpumat)) {
    case GPU_MAT_SUCCESS: {
      /* Determine optimization status for remaining compilations counter. */
      int optimization_status = GPU_material_optimization_status(matpass.gpumat);
      if (optimization_status == GPU_MAT_OPTIMIZATION_QUEUED) {
        queued_optimize_shaders_count++;
      }
      break;
    }
    case GPU_MAT_QUEUED: {
      queued_shaders_count++;
      Vector<DecalProjectorEntry> saved(BKE_decal_get_active_compile_context());
      BKE_decal_set_active_compile_context({});
      matpass.gpumat = inst_.shaders.material_shader_get(
          default_mat, default_mat->nodetree, pipeline_type, geometry_type, false, nullptr);
      BKE_decal_set_active_compile_context(saved);
      break;
    }
    case GPU_MAT_FAILED:
    default: {
      Vector<DecalProjectorEntry> saved(BKE_decal_get_active_compile_context());
      BKE_decal_set_active_compile_context({});
      matpass.gpumat = inst_.shaders.material_shader_get(
          error_mat_, error_mat_->nodetree, pipeline_type, geometry_type, false, nullptr);
      BKE_decal_set_active_compile_context(saved);
      break;
    }
  }
  /* Returned material should be ready to be drawn. */
  BLI_assert(GPU_material_status(matpass.gpumat) == GPU_MAT_SUCCESS);

  inst_.manager->register_layer_attributes(matpass.gpumat);

  const bool is_transparent = GPU_material_flag_get(matpass.gpumat, GPU_MATFLAG_TRANSPARENT) ||
                              geometry_type == MAT_GEOM_GSPLAT;

  bool pass_updated = GPU_material_compilation_timestamp(matpass.gpumat) > gpu_pass_last_update_;

  if (inst_.is_viewport() && use_deferred_compilation && pass_updated) {
    inst_.sampling.reset();

    const bool has_displacement = GPU_material_has_displacement_output(matpass.gpumat) &&
                                  (blender_mat->displacement_method != MA_DISPLACEMENT_BUMP);
    const bool has_volume = GPU_material_has_volume_output(matpass.gpumat);

    if (((pipeline_type == MAT_PIPE_SHADOW) && (is_transparent || has_displacement)) || has_volume)
    {
      /* WORKAROUND: This is to avoid lingering shadows from default material.
       * Ideally, we should tag the caster object to update only the needed areas but that's a bit
       * more involved. */
      inst_.shadows.reset();
    }
  }

  if (is_volume || (is_forward && is_transparent)) {
    /* Sub pass is generated later. */
    matpass.sub_pass = nullptr;
  }
  else {
    const bool hide_from_raycast = ob->visibility_flag & OB_HIDE_RAYCAST;
    ShaderKey shader_key(matpass.gpumat, blender_mat, probe_capture, hide_from_raycast);

    PassMain::Sub *shader_sub = shader_map_.lookup_or_add_cb(shader_key, [&]() {
      /* First time encountering this shader. Create a sub that will contain materials using it. */
      return inst_.pipelines.material_add(
          ob, blender_mat, matpass.gpumat, pipeline_type, probe_capture);
    });

    if (shader_sub != nullptr) {
      /* Create a sub for this material as `shader_sub` is for sharing shader between materials. */
      matpass.sub_pass = &shader_sub->sub(GPU_material_get_name(matpass.gpumat));
      matpass.sub_pass->material_set(
          *inst_.manager, matpass.gpumat, true, inst_.anisotropic_filtering);
    }
    else {
      matpass.sub_pass = nullptr;
    }
  }

  return matpass;
}

Material &MaterialModule::material_sync(const ObjectHandle &ob_handle,
                                        blender::Material *blender_mat,
                                        eMaterialGeometry geometry_type,
                                        bool has_motion)
{
  Object *ob = ob_handle.object;
  bool hide_on_camera = ob->visibility_flag & OB_HIDE_CAMERA;

  if (geometry_type == MAT_GEOM_VOLUME) {
    MaterialKey material_key(
        blender_mat, geometry_type, MAT_PIPE_VOLUME_MATERIAL, ob->visibility_flag);
    Material &mat = material_map_.lookup_or_add_cb(material_key, [&]() {
      Material mat = {};
      mat.volume_occupancy = material_pass_get(
          ob, blender_mat, MAT_PIPE_VOLUME_OCCUPANCY, MAT_GEOM_VOLUME);
      mat.volume_material = material_pass_get(
          ob, blender_mat, MAT_PIPE_VOLUME_MATERIAL, MAT_GEOM_VOLUME);
      mat.has_volume = GPU_material_has_volume_output(mat.volume_material.gpumat);
      return mat;
    });
    return mat;
  }

  const bool use_forward_pipeline = (blender_mat->surface_render_method ==
                                     MA_SURFACE_METHOD_FORWARD);
  eMaterialPipeline surface_pipe, prepass_pipe;
  if (use_forward_pipeline) {
    surface_pipe = MAT_PIPE_FORWARD;
    prepass_pipe = has_motion ? MAT_PIPE_PREPASS_FORWARD_VELOCITY : MAT_PIPE_PREPASS_FORWARD;
  }
  else {
    surface_pipe = MAT_PIPE_DEFERRED;
    prepass_pipe = has_motion ? MAT_PIPE_PREPASS_DEFERRED_VELOCITY : MAT_PIPE_PREPASS_DEFERRED;
  }

  /**
   * NOTE: Use prepass_pipe instead of surface_pipe, since surface_pipe doesn't take velocity
   * variants into account, causing all users of the same material to use velocity or not based on
   * the first object that was synced.
   * Note that prepass already takes deferred vs forward into account.
   *
   * TODO: Find a cleaner solution.
   */
  MaterialKey material_key(blender_mat, geometry_type, prepass_pipe, ob->visibility_flag);

  Material &mat = material_map_.lookup_or_add_cb(material_key, [&]() {
    Material mat;
    if (inst_.is_baking()) {
      if (!(ob->visibility_flag & OB_HIDE_PROBE_VOLUME)) {
        mat.capture = material_pass_get(ob, blender_mat, MAT_PIPE_CAPTURE, geometry_type);
      }
      /* TODO(fclem): Still need the shading pass for correct attribute extraction. Would be better
       * to avoid this shader compilation in another context. */
      mat.shading = material_pass_get(ob, blender_mat, surface_pipe, geometry_type);
      mat.has_volume = false; /* TODO */
      mat.has_surface = GPU_material_has_surface_output(mat.shading.gpumat);
    }
    else {
      if (!hide_on_camera) {
        mat.prepass = material_pass_get(ob, blender_mat, prepass_pipe, geometry_type);
      }

      mat.shading = material_pass_get(ob, blender_mat, surface_pipe, geometry_type);
      if (hide_on_camera) {
        /* Only null the sub_pass.
         * `mat.shading.gpumat` is always needed for using the GPU_material API. */
        mat.shading.sub_pass = nullptr;
      }

      if (inst_.needs_lightprobe_sphere_passes() && !(ob->visibility_flag & OB_HIDE_PROBE_CUBEMAP))
      {
        mat.lightprobe_sphere_prepass = material_pass_get(
            ob, blender_mat, MAT_PIPE_PREPASS_DEFERRED, geometry_type, MAT_PROBE_REFLECTION);
        mat.lightprobe_sphere_shading = material_pass_get(
            ob, blender_mat, MAT_PIPE_DEFERRED, geometry_type, MAT_PROBE_REFLECTION);
      }

      if (inst_.needs_planar_probe_passes() && !(ob->visibility_flag & OB_HIDE_PROBE_PLANAR)) {
        mat.planar_probe_prepass = material_pass_get(
            ob, blender_mat, MAT_PIPE_PREPASS_PLANAR, geometry_type, MAT_PROBE_PLANAR);
        mat.planar_probe_shading = material_pass_get(
            ob, blender_mat, MAT_PIPE_DEFERRED, geometry_type, MAT_PROBE_PLANAR);
      }

      mat.has_surface = GPU_material_has_surface_output(mat.shading.gpumat);
      mat.has_volume = GPU_material_has_volume_output(mat.shading.gpumat);
      if (mat.has_volume && !hide_on_camera) {
        mat.volume_occupancy = material_pass_get(
            ob, blender_mat, MAT_PIPE_VOLUME_OCCUPANCY, geometry_type);
        mat.volume_material = material_pass_get(
            ob, blender_mat, MAT_PIPE_VOLUME_MATERIAL, geometry_type);
      }
    }

    if (!(ob->visibility_flag & OB_HIDE_SHADOW)) {
      mat.shadow = material_pass_get(ob, blender_mat, MAT_PIPE_SHADOW, geometry_type);
    }

    mat.is_alpha_blend_transparent = use_forward_pipeline &&
                                     GPU_material_flag_get(mat.shading.gpumat,
                                                           GPU_MATFLAG_TRANSPARENT);
    mat.has_transparent_shadows = blender_mat->blend_flag & MA_BL_TRANSPARENT_SHADOW &&
                                  GPU_material_flag_get(mat.shading.gpumat,
                                                        GPU_MATFLAG_TRANSPARENT);

    return mat;
  });

  return mat;
}

blender::Material *MaterialModule::material_from_slot(Object *ob, int slot)
{
  blender::Material *ma = BKE_object_material_get_eval(ob, slot + 1);
  if (ma == nullptr) {
    if (ob->type == OB_VOLUME) {
      return BKE_material_default_volume();
    }
    if (ob->type == OB_POINTCLOUD) {
      PointCloud &pointcloud = DRW_object_get_data_for_drawing<PointCloud>(*ob);
      if (pointcloud.type == PointCloudType::GSplat) {
        return BKE_material_default_gsplat();
      }
    }
    return BKE_material_default_surface();
  }
  return ma;
}

MaterialArray &MaterialModule::material_array_get(const ObjectHandle &ob_handle, bool has_motion)
{
  Object *ob = ob_handle.object;

  material_array_.materials.clear();
  material_array_.gpu_materials.clear();

  const int materials_len = BKE_object_material_used_with_fallback_eval(*ob);

  for (auto i : IndexRange(materials_len)) {
    blender::Material *blender_mat = (material_override) ? material_override :
                                                           material_from_slot(ob, i);
    Material &mat = material_sync(ob_handle, blender_mat, to_material_geometry(ob), has_motion);

    /* \note Perform a whole copy since next material_sync() can move the Material memory location
     * (i.e: because of its container growing) */
    material_array_.materials.append(mat);
    material_array_.gpu_materials.append(mat.shading.gpumat);
  }
  return material_array_;
}

Material MaterialModule::material_get(const ObjectHandle &ob_handle,
                                      bool has_motion,
                                      int mat_nr,
                                      eMaterialGeometry geometry_type)
{
  blender::Material *blender_mat = (material_override) ?
                                       material_override :
                                       material_from_slot(ob_handle.object, mat_nr);

  return material_sync(ob_handle, blender_mat, geometry_type, has_motion);
}

ShaderGroups MaterialModule::default_materials_load(bool block_until_ready)
{
  bool shaders_are_ready = true;
  auto request_shader =
      [&](blender::Material *mat, eMaterialPipeline pipeline, eMaterialGeometry geom) {
        GPUMaterial *gpu_mat = inst_.shaders.material_shader_get(
            mat, mat->nodetree, pipeline, geom, !block_until_ready, nullptr);
        shaders_are_ready = shaders_are_ready && GPU_material_status(gpu_mat) == GPU_MAT_SUCCESS;
      };

  request_shader(default_surface, MAT_PIPE_PREPASS_DEFERRED, MAT_GEOM_MESH);
  request_shader(default_surface, MAT_PIPE_PREPASS_DEFERRED_VELOCITY, MAT_GEOM_MESH);
  request_shader(default_surface, MAT_PIPE_DEFERRED, MAT_GEOM_MESH);
  request_shader(default_surface, MAT_PIPE_SHADOW, MAT_GEOM_MESH);

  return shaders_are_ready ? DEFAULT_MATERIALS : NONE;
}

/** \} */

}  // namespace blender::eevee
