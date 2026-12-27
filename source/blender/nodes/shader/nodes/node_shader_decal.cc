/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup shdnodes
 *
 * Internal native shader node that evaluates one Decal Projector onto Principled BSDF inputs.
 */

#include "node_shader_util.hh"

#include "MEM_guardedalloc.h"

#include "BKE_decal_projector.hh"

namespace blender {

namespace nodes::node_shader_decal_cc {

static void node_declare(NodeDeclarationBuilder &b)
{
  b.add_input<decl::Color>("Base Color"_ustr).default_value({0.8f, 0.8f, 0.8f, 1.0f});
  b.add_input<decl::Float>("Metallic"_ustr).default_value(0.0f).min(0.0f).max(1.0f);
  b.add_input<decl::Float>("Roughness"_ustr).default_value(0.5f).min(0.0f).max(1.0f);
  b.add_input<decl::Float>("Alpha"_ustr).default_value(1.0f).min(0.0f).max(1.0f);
  b.add_input<decl::Vector>("Normal"_ustr).min(-1.0f).max(1.0f).hide_value();
  b.add_input<decl::Color>("Emission Color"_ustr).default_value({0.0f, 0.0f, 0.0f, 1.0f});
  b.add_input<decl::Float>("Emission Strength"_ustr).default_value(0.0f).min(0.0f);

  b.add_output<decl::Color>("Base Color"_ustr);
  b.add_output<decl::Float>("Metallic"_ustr);
  b.add_output<decl::Float>("Roughness"_ustr);
  b.add_output<decl::Float>("Alpha"_ustr);
  b.add_output<decl::Vector>("Normal"_ustr);
  b.add_output<decl::Color>("Emission Color"_ustr);
  b.add_output<decl::Float>("Emission Strength"_ustr);
}

static void node_free_storage(bNode *node)
{
  if (node->storage) {
    MEM_delete(static_cast<ShaderDecalNodeStorage *>(node->storage));
    node->storage = nullptr;
  }
}

static void node_copy_storage(bNodeTree * /*dst_ntree*/, bNode *dst_node, const bNode *src_node)
{
  if (src_node->storage) {
    dst_node->storage = MEM_new<ShaderDecalNodeStorage>(
        __func__, *static_cast<const ShaderDecalNodeStorage *>(src_node->storage));
  }
}

static int gpu_shader_decal_evaluate(GPUMaterial *mat,
                                     bNode *node,
                                     bNodeExecData * /*execdata*/,
                                     GPUNodeStack *in,
                                     GPUNodeStack *out)
{
  if (!in[4].link) {
    GPU_link(mat, "world_normals_get", GPU_shading_data(), &in[4].link);
  }

  ShaderDecalNodeStorage *st = static_cast<ShaderDecalNodeStorage *>(node->storage);
  static const float k_zero_slot = 0.0f;
  const float *slot_f_ptr = st ? &st->slot_index_f : &k_zero_slot;

  if (st && st->is_cutout_only) {
    const bool use_custom = (st->flags0 & DECAL_FLAG0_CUSTOM_ALPHA) != 0 &&
                            (st->tex_flags & DECAL_TEX_CUSTOM_ALPHA) != 0u &&
                            st->custom_alpha_map != nullptr;
    Image *cut_img = use_custom ? st->custom_alpha_map :
                     ((st->tex_flags & DECAL_TEX_BASE) != 0u ? st->base_color_map : nullptr);
    if (!cut_img) {
      return GPU_stack_link(mat,
                            node,
                            "node_decal_cutout_eval_notex",
                            in,
                            out,
                            GPU_constant(slot_f_ptr),
                            GPU_kernel_globals(),
                            GPU_shading_data());
    }
    GPUSamplerState sampler = GPUSamplerState::default_sampler();
    sampler.extend_x = GPU_SAMPLER_EXTEND_MODE_REPEAT;
    sampler.extend_yz = GPU_SAMPLER_EXTEND_MODE_REPEAT;
    sampler.filtering = GPU_SAMPLER_FILTERING_ANISOTROPIC_ENABLE | GPU_SAMPLER_FILTERING_LINEAR |
                        GPU_SAMPLER_FILTERING_MIPMAP;
    GPUNodeLink *alpha_link = GPU_image(mat, cut_img, nullptr, sampler);
    return GPU_stack_link(mat,
                          node,
                          "node_decal_cutout_eval",
                          in,
                          out,
                          GPU_constant(slot_f_ptr),
                          alpha_link,
                          GPU_kernel_globals(),
                          GPU_shading_data());
  }

  if (!st || st->tex_flags == 0u) {
    return GPU_stack_link(mat,
                          node,
                          "node_decal_evaluate_notex",
                          in,
                          out,
                          GPU_constant(slot_f_ptr),
                          GPU_kernel_globals(),
                          GPU_shading_data());
  }

  Image *any_img = st->base_color_map ? st->base_color_map :
                   st->custom_alpha_map ? st->custom_alpha_map :
                   st->normal_map ? st->normal_map :
                   st->height_map ? st->height_map :
                   st->mask_map ? st->mask_map :
                                  st->emissive_map;

  GPUSamplerState sampler = GPUSamplerState::default_sampler();
  sampler.extend_x = GPU_SAMPLER_EXTEND_MODE_REPEAT;
  sampler.extend_yz = GPU_SAMPLER_EXTEND_MODE_REPEAT;
  sampler.filtering = GPU_SAMPLER_FILTERING_ANISOTROPIC_ENABLE | GPU_SAMPLER_FILTERING_LINEAR |
                      GPU_SAMPLER_FILTERING_MIPMAP;

  auto bind_img = [&](Image *img) -> GPUNodeLink * {
    return GPU_image(mat, img ? img : any_img, nullptr, sampler);
  };

  GPUNodeLink *base_link = bind_img(st->base_color_map);
  GPUNodeLink *alpha_link = bind_img(st->custom_alpha_map);
  GPUNodeLink *normal_link = bind_img(st->normal_map);
  GPUNodeLink *height_link = bind_img(st->height_map);
  GPUNodeLink *mask_link = bind_img(st->mask_map);
  GPUNodeLink *emi_link = bind_img(st->emissive_map);

  return GPU_stack_link(mat,
                        node,
                        "node_decal_evaluate",
                        in,
                        out,
                        GPU_constant(slot_f_ptr),
                        base_link,
                        alpha_link,
                        normal_link,
                        height_link,
                        mask_link,
                        emi_link,
                        GPU_kernel_globals(),
                        GPU_shading_data());
}

}  // namespace nodes::node_shader_decal_cc

void register_node_type_sh_decal_evaluate()
{
  namespace file_ns = nodes::node_shader_decal_cc;

  static bke::bNodeType ntype;

  sh_node_type_base(&ntype, "ShaderNodeDecalEvaluate"_ustr, SH_NODE_DECAL_EVALUATE);
  ntype.ui_name = "Decal Evaluate";
  ntype.ui_description = "Internal native decal projector evaluator";
  ntype.nclass = NODE_CLASS_SHADER;
  ntype.declare = file_ns::node_declare;
  ntype.gpu_fn = file_ns::gpu_shader_decal_evaluate;
  ntype.no_muting = true;
  bke::node_type_storage(
      ntype, "", file_ns::node_free_storage, file_ns::node_copy_storage);

  bke::node_register_type(ntype);
}

}  // namespace blender
