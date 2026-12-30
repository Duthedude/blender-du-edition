/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup shdnodes
 *
 * Unity HDRP-style Triplanar / Planar projection node.
 * Connects directly to Image Texture -> Vector for true 3-tap (or 1-tap stochastic) triplanar
 * sampling, Whiteout/RNM normal map blending, height blending, and stochastic anti-tiling.
 */

#include "node_shader_util.hh"
#include "node_util.hh"

#include "BLI_map.hh"

#include "BKE_node_runtime.hh"

#include "DNA_image_types.h"

#include "RNA_access.hh"

#include "UI_interface_layout.hh"
#include "UI_resources.hh"

namespace blender {

namespace {

struct TriplanarGPUCompileContext {
  GPUMaterial *mat = nullptr;
  bNodeTree *tree = nullptr;
  Map<const bNode *, TriplanarGPUCacheEntry> entries;
};

thread_local TriplanarGPUCompileContext g_triplanar_ctx;

}  // namespace

void node_shader_triplanar_gpu_cache_begin(GPUMaterial *mat, bNodeTree *localtree)
{
  g_triplanar_ctx.mat = mat;
  g_triplanar_ctx.tree = localtree;
  g_triplanar_ctx.entries.clear();
  if (localtree != nullptr) {
    localtree->ensure_topology_cache();
  }
}

void node_shader_triplanar_gpu_cache_end(GPUMaterial *mat)
{
  if (g_triplanar_ctx.mat == mat) {
    g_triplanar_ctx.mat = nullptr;
    g_triplanar_ctx.tree = nullptr;
    g_triplanar_ctx.entries.clear();
  }
}

void node_shader_triplanar_gpu_cache_store(GPUMaterial *mat,
                                           const bNode *tri_node,
                                           const TriplanarGPUCacheEntry &entry)
{
  if (g_triplanar_ctx.mat == mat && tri_node != nullptr) {
    g_triplanar_ctx.entries.add_overwrite(tri_node, entry);
  }
}

const TriplanarGPUCacheEntry *node_shader_triplanar_gpu_cache_find(GPUMaterial *mat,
                                                                   const bNode *tri_node)
{
  if (g_triplanar_ctx.mat != mat || tri_node == nullptr) {
    return nullptr;
  }
  return g_triplanar_ctx.entries.lookup_ptr(tri_node);
}

static const bNodeSocket *first_socket(const ListBaseT<bNodeSocket> &list)
{
  for (const bNodeSocket &s : list) {
    return &s;
  }
  return nullptr;
}

static const bNodeSocket *muted_upstream_input(const bNode *node, const bNodeSocket *out_sock)
{
  if (node == nullptr) {
    return nullptr;
  }
  if (node->is_reroute()) {
    return first_socket(node->inputs);
  }
  if (out_sock != nullptr) {
    for (const bNodeInternalLink &ilink : node->internal_links()) {
      if (ilink.out == out_sock && ilink.in != nullptr) {
        return ilink.in;
      }
    }
  }
  return nullptr;
}

const bNode *node_shader_find_upstream_triplanar(const bNode *tex_image_node)
{
  if (tex_image_node == nullptr || tex_image_node->type_legacy != SH_NODE_TEX_IMAGE) {
    return nullptr;
  }
  const bNodeSocket *vec_sock = first_socket(tex_image_node->inputs);
  for (int depth = 0; depth < 16 && vec_sock != nullptr && vec_sock->link != nullptr; depth++) {
    const bNode *from = vec_sock->link->fromnode;
    const bNodeSocket *from_sock = vec_sock->link->fromsock;
    if (from == nullptr) {
      return nullptr;
    }
    if (from->is_reroute() || (from->flag & NODE_MUTED)) {
      vec_sock = muted_upstream_input(from, from_sock);
      continue;
    }
    if (from->type_legacy == SH_NODE_TRIPLANAR) {
      /* Only trigger triplanar image sampling when connected to the Vector output (socket 0),
       * not the Weights output (socket 1). */
      if (from_sock == nullptr || STREQ(from_sock->identifier, "Vector")) {
        return from;
      }
      return nullptr;
    }
    return nullptr;
  }
  return nullptr;
}

int node_shader_detect_downstream_triplanar_normal_mode(const bNode *tex_image_node,
                                                        const bNode *tri_node)
{
  if (tex_image_node == nullptr || tri_node == nullptr || g_triplanar_ctx.tree == nullptr) {
    return 0;
  }
  const bNodeSocket *color_out = first_socket(tex_image_node->outputs);
  if (color_out == nullptr) {
    return 0;
  }
  const NodeShaderTriplanar *tri_st = static_cast<const NodeShaderTriplanar *>(tri_node->storage);
  const bool use_rnm = (tri_st != nullptr && tri_st->normal_blend == SHD_TRIPLANAR_NORMAL_RNM);

  Vector<const bNodeSocket *> queue;
  queue.append(color_out);
  int visited = 0;
  while (!queue.is_empty() && visited < 32) {
    const bNodeSocket *cur_out = queue.pop_last();
    visited++;
    for (const bNodeLink &link : g_triplanar_ctx.tree->links) {
      if (link.fromsock != cur_out || link.tonode == nullptr || link.tosock == nullptr) {
        continue;
      }
      if ((link.flag & NODE_LINK_VALID) == 0) {
        continue;
      }
      const bNode *to = link.tonode;
      if (to->is_reroute()) {
        const bNodeSocket *next_out = first_socket(to->outputs);
        if (next_out != nullptr) {
          queue.append(next_out);
        }
        continue;
      }
      if (to->flag & NODE_MUTED) {
        for (const bNodeInternalLink &ilink : to->internal_links()) {
          if (ilink.in == link.tosock && ilink.out != nullptr) {
            queue.append(ilink.out);
          }
        }
        continue;
      }
      if (to->type_legacy == SH_NODE_NORMAL_MAP && STREQ(link.tosock->identifier, "Color")) {
        const NodeShaderNormalMap *nm = static_cast<const NodeShaderNormalMap *>(to->storage);
        if (nm != nullptr && nm->space == SHD_SPACE_TANGENT) {
          const bool is_dx = (nm->convention == SHD_NORMAL_MAP_CONVENTION_DIRECTX);
          if (use_rnm) {
            return is_dx ? 4 : 3;
          }
          return is_dx ? 2 : 1;
        }
      }
    }
  }
  return 0;
}

bool node_shader_is_triplanar_normal_input(const bNode *normal_map_node)
{
  if (normal_map_node == nullptr || normal_map_node->type_legacy != SH_NODE_NORMAL_MAP) {
    return false;
  }
  const NodeShaderNormalMap *nm = static_cast<const NodeShaderNormalMap *>(
      normal_map_node->storage);
  if (nm == nullptr || nm->space != SHD_SPACE_TANGENT) {
    return false;
  }
  const bNodeSocket *color_in = bke::node_find_socket(
      *const_cast<bNode *>(normal_map_node), SOCK_IN, "Color"_ustr);
  for (int depth = 0; depth < 16 && color_in != nullptr && color_in->link != nullptr; depth++) {
    const bNode *from = color_in->link->fromnode;
    const bNodeSocket *from_sock = color_in->link->fromsock;
    if (from == nullptr) {
      return false;
    }
    if (from->is_reroute() || (from->flag & NODE_MUTED)) {
      color_in = muted_upstream_input(from, from_sock);
      continue;
    }
    if (from->type_legacy == SH_NODE_TEX_IMAGE &&
        (from_sock == nullptr || STREQ(from_sock->identifier, "Color")))
    {
      const Image *ima = reinterpret_cast<const Image *>(from->id);
      const NodeTexImage *tex = static_cast<const NodeTexImage *>(from->storage);
      if (ima != nullptr && tex != nullptr && tex->projection == SHD_PROJ_FLAT &&
          ima->source != IMA_SRC_TILED && node_shader_find_upstream_triplanar(from) != nullptr)
      {
        return true;
      }
    }
    return false;
  }
  return false;
}

namespace nodes::node_shader_triplanar_cc {

NODE_STORAGE_FUNCS(NodeShaderTriplanar)

static void sh_node_triplanar_declare(NodeDeclarationBuilder &b)
{
  b.add_output<decl::Vector>("Vector"_ustr)
      .no_muted_links()
      .description(
          "Connect to Image Texture -> Vector for true 3-tap HDRP Triplanar sampling, or to "
          "procedural textures");
  b.add_output<decl::Vector>("Weights"_ustr)
      .no_muted_links()
      .description("Triplanar axis blend weights (X, Y, Z)");

  b.add_input<decl::Vector>("Position"_ustr)
      .hide_value()
      .description("Custom position coordinate (defaults to World or Object shading position)");
  b.add_input<decl::Vector>("Normal"_ustr)
      .hide_value()
      .description("Custom surface normal (defaults to World or Object shading normal)");
  b.add_input<decl::Vector>("Tiling"_ustr)
      .default_value({1.0f, 1.0f, 1.0f})
      .min(-10000.0f)
      .max(10000.0f)
      .subtype(PROP_XYZ)
      .description("Texture tiling scale per axis");
  b.add_input<decl::Vector>("Offset"_ustr)
      .default_value({0.0f, 0.0f, 0.0f})
      .min(-10000.0f)
      .max(10000.0f)
      .subtype(PROP_TRANSLATION)
      .description("Texture offset per axis");
  b.add_input<decl::Vector>("Rotation"_ustr)
      .default_value({0.0f, 0.0f, 0.0f})
      .min(-10000.0f)
      .max(10000.0f)
      .subtype(PROP_EULER)
      .description("2D texture rotation per projection axis (X, Y, Z planes)");
  b.add_input<decl::Float>("Blend"_ustr)
      .default_value(4.0f)
      .min(0.01f)
      .max(64.0f)
      .description("Triplanar blend sharpness exponent (higher = sharper axis transitions)");
  b.add_input<decl::Float>("Height"_ustr)
      .default_value(1.0f)
      .min(0.0f)
      .max(2.0f)
      .subtype(PROP_FACTOR)
      .description("Height modulation multiplier for height-based seam blending");
  b.add_input<decl::Float>("Height Contrast"_ustr)
      .default_value(0.0f)
      .min(0.0f)
      .max(10.0f)
      .description("Strength of height-based triplanar seam blending (0 = smooth normal blend)");
  b.add_input<decl::Float>("Anti-Tiling Scale"_ustr)
      .default_value(1.0f)
      .min(0.01f)
      .max(64.0f)
      .description("Hexagonal cell frequency for stochastic anti-tiling");
  b.add_input<decl::Float>("Anti-Tiling Jitter"_ustr)
      .default_value(1.0f)
      .min(0.0f)
      .max(1.0f)
      .subtype(PROP_FACTOR)
      .description("Amount of random offset and rotation variation for anti-tiling");
}

static void node_shader_buts_triplanar(ui::Layout &layout, bContext * /*C*/, PointerRNA *ptr)
{
  layout.prop(ptr, "space", ui::ITEM_R_SPLIT_EMPTY_NAME, "", ICON_NONE);
  layout.prop(ptr, "projection", ui::ITEM_R_SPLIT_EMPTY_NAME, "", ICON_NONE);

  if (RNA_enum_get(ptr, "projection") == SHD_TRIPLANAR_PROJ_TRIPLANAR) {
    layout.prop(ptr, "sample_mode", ui::ITEM_R_SPLIT_EMPTY_NAME, "", ICON_NONE);
    layout.prop(ptr, "normal_blend", ui::ITEM_R_SPLIT_EMPTY_NAME, "", ICON_NONE);
    layout.prop(ptr, "image", ui::ITEM_R_SPLIT_EMPTY_NAME, "Height", ICON_IMAGE_DATA);
  }
  layout.prop(ptr, "anti_tile", ui::ITEM_R_SPLIT_EMPTY_NAME, std::nullopt, ICON_NONE);
}

static void node_shader_init_triplanar(bNodeTree * /*ntree*/, bNode *node)
{
  NodeShaderTriplanar *storage = MEM_new<NodeShaderTriplanar>(__func__);
  node->storage = storage;
}

static void node_shader_update_triplanar(bNodeTree *ntree, bNode *node)
{
  const NodeShaderTriplanar &storage = node_storage(*node);
  const bool is_triplanar = (storage.projection == SHD_TRIPLANAR_PROJ_TRIPLANAR);
  const bool is_anti_tile = (storage.anti_tile != 0);

  if (bNodeSocket *sock = bke::node_find_socket(*node, SOCK_IN, "Blend"_ustr)) {
    bke::node_set_socket_availability(*ntree, *sock, is_triplanar);
  }
  if (bNodeSocket *sock = bke::node_find_socket(*node, SOCK_IN, "Height"_ustr)) {
    bke::node_set_socket_availability(*ntree, *sock, is_triplanar);
  }
  if (bNodeSocket *sock = bke::node_find_socket(*node, SOCK_IN, "Height Contrast"_ustr)) {
    bke::node_set_socket_availability(*ntree, *sock, is_triplanar);
  }
  if (bNodeSocket *sock = bke::node_find_socket(*node, SOCK_IN, "Anti-Tiling Scale"_ustr)) {
    bke::node_set_socket_availability(*ntree, *sock, is_anti_tile);
  }
  if (bNodeSocket *sock = bke::node_find_socket(*node, SOCK_IN, "Anti-Tiling Jitter"_ustr)) {
    bke::node_set_socket_availability(*ntree, *sock, is_anti_tile);
  }
}

static void copy_stack_vec3(const GPUNodeStack &st, float dst[3], const float fallback)
{
  if (const float3 *v = std::get_if<float3>(&st.value)) {
    dst[0] = v->x;
    dst[1] = v->y;
    dst[2] = v->z;
  }
  else if (const float4 *v4 = std::get_if<float4>(&st.value)) {
    dst[0] = v4->x;
    dst[1] = v4->y;
    dst[2] = v4->z;
  }
  else {
    dst[0] = dst[1] = dst[2] = fallback;
  }
}

static float read_stack_float(const GPUNodeStack &st, const float fallback)
{
  if (const float *f = std::get_if<float>(&st.value)) {
    return *f;
  }
  return fallback;
}

static GPUNodeLink *ensure_shareable_link(GPUMaterial *mat, GPUNodeLink *link, const bool is_vec3)
{
  if (link == nullptr) {
    return nullptr;
  }
  /* Wrap in a set_rgb/set_value output link so the result is guaranteed to be
   * GPU_NODE_LINK_OUTPUT and safely reusable across node_triplanar_uv and every downstream
   * Image Texture node without risking double-free in gpu_node_input_link(). */
  GPUNodeLink *out = nullptr;
  GPU_link(mat, is_vec3 ? "set_rgb" : "set_value", link, &out);
  return out;
}

static int node_shader_gpu_triplanar(GPUMaterial *mat,
                                     bNode *node,
                                     bNodeExecData * /*execdata*/,
                                     GPUNodeStack *in,
                                     GPUNodeStack *out)
{
  const NodeShaderTriplanar &storage = node_storage(*node);
  const float zero3[3] = {0.0f, 0.0f, 0.0f};

  TriplanarGPUCacheEntry entry;
  entry.tri_node = node;
  entry.pos_is_linked = (in[0].link != nullptr);
  entry.nor_is_linked = (in[1].link != nullptr);
  entry.pos_link = ensure_shareable_link(mat, in[0].link, true);
  entry.nor_link = ensure_shareable_link(mat, in[1].link, true);
  entry.tiling_link = ensure_shareable_link(mat, in[2].link, true);
  entry.offset_link = ensure_shareable_link(mat, in[3].link, true);
  entry.rotation_link = ensure_shareable_link(mat, in[4].link, true);
  entry.blend_link = ensure_shareable_link(mat, in[5].link, false);
  entry.height_link = ensure_shareable_link(mat, in[6].link, false);
  entry.height_contrast_link = ensure_shareable_link(mat, in[7].link, false);
  entry.anti_tile_scale_link = ensure_shareable_link(mat, in[8].link, false);
  entry.anti_tile_jitter_link = ensure_shareable_link(mat, in[9].link, false);
  copy_stack_vec3(in[2], entry.tiling_val, 1.0f);
  copy_stack_vec3(in[3], entry.offset_val, 0.0f);
  copy_stack_vec3(in[4], entry.rotation_val, 0.0f);
  entry.blend_val = read_stack_float(in[5], 4.0f);
  entry.height_val = read_stack_float(in[6], 1.0f);
  entry.height_contrast_val = read_stack_float(in[7], 0.0f);
  entry.anti_tile_scale_val = read_stack_float(in[8], 1.0f);
  entry.anti_tile_jitter_val = read_stack_float(in[9], 1.0f);
  entry.space = int(storage.space);
  entry.projection = int(storage.projection);
  entry.sample_mode = int(storage.sample_mode);
  entry.normal_blend = int(storage.normal_blend);
  entry.anti_tile = int(storage.anti_tile);
  entry.height_image = id_cast<Image *>(node->id);

  node_shader_triplanar_gpu_cache_store(mat, node, entry);

  float flags_vec[4] = {
      float(entry.space),
      float(entry.projection),
      entry.pos_is_linked ? 1.0f : 0.0f,
      entry.nor_is_linked ? 1.0f : 0.0f,
  };

  return GPU_link(mat,
                  "node_triplanar_uv",
                  entry.pos_link ? entry.pos_link : GPU_constant(zero3),
                  entry.nor_link ? entry.nor_link : GPU_constant(zero3),
                  entry.tiling_link ? entry.tiling_link : GPU_uniform(entry.tiling_val),
                  entry.offset_link ? entry.offset_link : GPU_uniform(entry.offset_val),
                  entry.rotation_link ? entry.rotation_link : GPU_uniform(entry.rotation_val),
                  entry.blend_link ? entry.blend_link : GPU_uniform(&entry.blend_val),
                  GPU_constant(flags_vec),
                  GPU_kernel_globals(),
                  GPU_shading_data(),
                  &out[0].link,
                  &out[1].link);
}

}  // namespace nodes::node_shader_triplanar_cc

void register_node_type_sh_triplanar()
{
  namespace file_ns = nodes::node_shader_triplanar_cc;

  static bke::bNodeType ntype;

  sh_node_type_base(&ntype, "ShaderNodeTriplanar"_ustr, SH_NODE_TRIPLANAR);
  ntype.ui_name = "Triplanar";
  ntype.ui_description =
      "HDRP-style Triplanar / Planar texture projection with 3-tap blending, RNM normal maps, "
      "height blending, and stochastic anti-tiling";
  ntype.enum_name_legacy = "TRIPLANAR";
  ntype.nclass = NODE_CLASS_OP_VECTOR;
  ntype.declare = file_ns::sh_node_triplanar_declare;
  ntype.draw_buttons = file_ns::node_shader_buts_triplanar;
  ntype.initfunc = file_ns::node_shader_init_triplanar;
  ntype.updatefunc = file_ns::node_shader_update_triplanar;
  bke::node_type_storage(
      ntype, "NodeShaderTriplanar", node_free_standard_storage, node_copy_standard_storage);
  ntype.gpu_fn = file_ns::node_shader_gpu_triplanar;
  ntype.default_width = bke::NodeWidth::_200;

  bke::node_register_type(ntype);
}

}  // namespace blender
