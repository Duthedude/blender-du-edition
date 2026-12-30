/* SPDX-FileCopyrightText: 2005 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup nodes
 */

#pragma once

#include <cfloat>
#include <optional>

#include "BLI_listbase.hh"        // IWYU pragma: export
#include "BLI_math_constants.hh"  // IWYU pragma: export

#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"  // IWYU pragma: export

#include "DNA_node_types.h"

#include "GPU_material.hh"

#include "NOD_socket_declarations.hh"  // IWYU pragma: export

#include "node_shader_register.hh"  // IWYU pragma: export

#ifdef WITH_MATERIALX
#  include "materialx/node_parser.h"  // IWYU pragma: export
#else
#  define NODE_SHADER_MATERIALX_BEGIN bke::NodeMaterialXFunction node_shader_materialx = nullptr;
#  define NODE_SHADER_MATERIALX_END
#endif

namespace blender {

struct bContext;
struct bNodeExecContext;
struct bNodeTreeExec;
struct GPUNodeLink;
struct GPUNodeStack;
struct GPUMaterial;

bool sh_node_poll_default(const bke::bNodeType *ntype,
                          const bNodeTree *ntree,
                          const char **r_disabled_hint);
void sh_node_type_base(bke::bNodeType *ntype,
                       UString idname,
                       std::optional<int16_t> legacy_type = std::nullopt);
void sh_geo_node_type_base(bke::bNodeType *ntype,
                           UString idname,
                           std::optional<int16_t> legacy_type = std::nullopt);
void common_node_type_base(bke::bNodeType *ntype,
                           UString idname,
                           std::optional<int16_t> legacy_type = std::nullopt);
bool line_style_shader_nodes_poll(const bContext *C);
bool world_shader_nodes_poll(const bContext *C);
bool object_shader_nodes_poll(const bContext *C);
bool object_cycles_shader_nodes_poll(const bContext *C);
bool object_eevee_shader_nodes_poll(const bContext *C);

/* ********* exec data struct, remains internal *********** */

struct XYZ_to_RGB /* Transposed #imbuf_xyz_to_rgb, passed as 3x vec3. */
{
  float r[3], g[3], b[3];
};

void node_gpu_stack_from_data(GPUNodeStack *gs, bNodeSocket *socket, bNodeStack *ns);
void node_data_from_gpu_stack(bNodeStack *ns, GPUNodeStack *gs);
void node_shader_gpu_bump_tex_coord(GPUMaterial *mat, bNode *node, GPUNodeLink **link);
void node_shader_gpu_default_tex_coord(GPUMaterial *mat, bNode *node, GPUNodeLink **link);
void node_shader_gpu_tex_mapping(GPUMaterial *mat,
                                 bNode *node,
                                 GPUNodeStack *in,
                                 GPUNodeStack *out);

bNodeTreeExec *ntreeShaderBeginExecTree_internal(bNodeExecContext *context,
                                                 bNodeTree *ntree,
                                                 bNodeInstanceKey parent_key);
void ntreeShaderEndExecTree_internal(bNodeTreeExec *exec);

/* If depth_level is not null, only nodes where `node->runtime->tmp_flag == depth_level` will be
 * executed. This allows finer control over node execution order without modifying the tree
 * topology. */
void ntreeExecGPUNodes(bNodeTreeExec *exec,
                       GPUMaterial *mat,
                       bNode *output_node,
                       const int *depth_level = nullptr);

void get_XYZ_to_RGB_for_gpu(XYZ_to_RGB *data);

/* Link search callback that ignores the "Weight" socket in shader nodes.
 * These sockets are never available and must be ignored to avoid invalid link operations. */
void search_link_ops_for_shader_bsdf_node(nodes::GatherLinkSearchOpParams &params);

/* Link search callback that ignores the "LightIndex", "ShaderZoneIO", and "Weight" socket in
 * shader nodes. These sockets are never available and must be ignored to avoid invalid link
 * operations. */
void search_link_ops_for_shader_material_lighting_node(nodes::GatherLinkSearchOpParams &params);

struct Image;

struct TriplanarGPUCacheEntry {
  const bNode *tri_node = nullptr;
  /* Non-null only when an upstream GPU_NODE_LINK_OUTPUT is connected to that socket. */
  GPUNodeLink *pos_link = nullptr;
  GPUNodeLink *nor_link = nullptr;
  GPUNodeLink *tiling_link = nullptr;
  GPUNodeLink *offset_link = nullptr;
  GPUNodeLink *rotation_link = nullptr;
  GPUNodeLink *blend_link = nullptr;
  GPUNodeLink *height_link = nullptr;
  GPUNodeLink *height_contrast_link = nullptr;
  GPUNodeLink *anti_tile_scale_link = nullptr;
  GPUNodeLink *anti_tile_jitter_link = nullptr;
  /* Copied default values used to construct fresh per-call GPU_uniform links safely. */
  float tiling_val[3] = {1.0f, 1.0f, 1.0f};
  float offset_val[3] = {0.0f, 0.0f, 0.0f};
  float rotation_val[3] = {0.0f, 0.0f, 0.0f};
  float blend_val = 4.0f;
  float height_val = 1.0f;
  float height_contrast_val = 0.0f;
  float anti_tile_scale_val = 1.0f;
  float anti_tile_jitter_val = 1.0f;
  bool pos_is_linked = false;
  bool nor_is_linked = false;
  int space = 0;
  int projection = 0;
  int sample_mode = 0;
  int normal_blend = 0;
  int anti_tile = 0;
  Image *height_image = nullptr;
};

void node_shader_triplanar_gpu_cache_begin(GPUMaterial *mat, bNodeTree *localtree);
void node_shader_triplanar_gpu_cache_end(GPUMaterial *mat);
void node_shader_triplanar_gpu_cache_store(GPUMaterial *mat,
                                           const bNode *tri_node,
                                           const TriplanarGPUCacheEntry &entry);
const TriplanarGPUCacheEntry *node_shader_triplanar_gpu_cache_find(GPUMaterial *mat,
                                                                   const bNode *tri_node);
const bNode *node_shader_find_upstream_triplanar(const bNode *tex_image_node);
int node_shader_detect_downstream_triplanar_normal_mode(const bNode *tex_image_node,
                                                        const bNode *tri_node);
bool node_shader_is_triplanar_normal_input(const bNode *normal_map_node);

}  // namespace blender
