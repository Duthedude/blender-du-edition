/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 */

#include "BKE_decal_projector.hh"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "BLI_listbase.hh"
#include "BLI_map.hh"
#include "BLI_math_matrix.hh"
#include "BLI_math_vector.hh"
#include "BLI_set.hh"

#include "MEM_guardedalloc.h"

#include "DNA_collection_types.h"
#include "DNA_material_types.h"
#include "DNA_node_types.h"
#include "DNA_object_types.h"

#include "BKE_collection.hh"
#include "BKE_lib_id.hh"
#include "BKE_material.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "BKE_node_tree_update.hh"
#include "NOD_shader.h"

#include "DNA_image_types.h"

#include "DEG_depsgraph_query.hh"

namespace blender {

/* -------------------------------------------------------------------- */
/** \name Object Lifecycle
 * \{ */

void BKE_decal_projector_ensure(Object *ob)
{
  if (ob && ob->decal_projector == nullptr) {
    ob->decal_projector = MEM_new<DecalProjectorData>(__func__);
  }
}

void BKE_decal_projector_copy(Object *ob_dst, const Object *ob_src, const int copy_flags)
{
  if (ob_src->decal_projector == nullptr) {
    ob_dst->decal_projector = nullptr;
    return;
  }
  ob_dst->decal_projector = MEM_new<DecalProjectorData>(__func__, *ob_src->decal_projector);
  if ((copy_flags & LIB_ID_CREATE_NO_USER_REFCOUNT) == 0) {
    id_us_plus(id_cast<ID *>(ob_dst->decal_projector->receiver_collection));
    id_us_plus(id_cast<ID *>(ob_dst->decal_projector->material));
  }
}

void BKE_decal_projector_free(Object *ob)
{
  MEM_SAFE_DELETE(ob->decal_projector);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Material Lifecycle
 * \{ */

void BKE_decal_material_settings_ensure(Material *ma)
{
  if (ma && ma->decal_settings == nullptr) {
    ma->decal_settings = MEM_new<DecalMaterialSettings>(__func__);
  }
}

void BKE_decal_material_settings_copy(Material *ma_dst, const Material *ma_src)
{
  if (ma_src->decal_settings == nullptr) {
    ma_dst->decal_settings = nullptr;
    return;
  }
  ma_dst->decal_settings = MEM_new<DecalMaterialSettings>(__func__, *ma_src->decal_settings);
}

void BKE_decal_material_settings_free(Material *ma)
{
  MEM_SAFE_DELETE(ma->decal_settings);
}

static const bNodeLink *decal_find_input_link(const bNodeTree &ntree, const bNodeSocket &in_sock)
{
  for (const bNodeLink &link : ntree.links) {
    if (link.tosock == &in_sock && link.is_used()) {
      return &link;
    }
  }
  return nullptr;
}

static bNodeLink *decal_find_input_link_mut(bNodeTree &ntree, const bNodeSocket &in_sock)
{
  for (bNodeLink &link : ntree.links) {
    if (link.tosock == &in_sock && link.is_used()) {
      return &link;
    }
  }
  return nullptr;
}

static bNode *decal_find_active_output(const bNodeTree &ntree)
{
  const bNode *fallback = nullptr;
  for (const bNode &node : ntree.nodes) {
    if (node.type_legacy != SH_NODE_OUTPUT_MATERIAL || node.is_muted()) {
      continue;
    }
    if ((node.flag & NODE_DO_OUTPUT) && node.custom1 != 2) {
      return const_cast<bNode *>(&node);
    }
    if (!fallback || ((node.flag & NODE_DO_OUTPUT) && !(fallback->flag & NODE_DO_OUTPUT))) {
      fallback = &node;
    }
  }
  return const_cast<bNode *>(fallback);
}

static bool decal_socket_float_differs(const bNodeSocket *sock, const float expected)
{
  if (!sock || sock->type != SOCK_FLOAT || sock->default_value == nullptr) {
    return false;
  }
  const float val = static_cast<const bNodeSocketValueFloat *>(sock->default_value)->value;
  return std::fabs(val - expected) > 1e-4f;
}

static bool decal_socket_color_differs(const bNodeSocket *sock,
                                       const float r,
                                       const float g,
                                       const float b)
{
  if (!sock || sock->type != SOCK_RGBA || sock->default_value == nullptr) {
    return false;
  }
  const float *v = static_cast<const bNodeSocketValueRGBA *>(sock->default_value)->value;
  return std::fabs(v[0] - r) > 1e-4f || std::fabs(v[1] - g) > 1e-4f ||
         std::fabs(v[2] - b) > 1e-4f;
}

static bool decal_bsdf_is_untouched_default(const bNodeTree &ntree,
                                            const bNode &bsdf,
                                            const DecalMaterialSettings *dm)
{
  if (bsdf.type_legacy != SH_NODE_BSDF_PRINCIPLED) {
    return false;
  }
  for (const bNodeSocket &in : bsdf.inputs) {
    if (decal_find_input_link(ntree, in) != nullptr) {
      return false;
    }
  }
  const bNodeSocket *bc = bke::node_find_socket(bsdf, SOCK_IN, "Base Color"_ustr);
  /* Accept standard default gray (0.8) AND unlinked pure white (1.0) stamped by earlier builds. */
  const bool bc_is_default = !decal_socket_color_differs(bc, 0.8f, 0.8f, 0.8f) ||
                             !decal_socket_color_differs(bc, 1.0f, 1.0f, 1.0f);
  if (!bc_is_default) {
    return false;
  }
  const bNodeSocket *rough_sock = bke::node_find_socket(bsdf, SOCK_IN, "Roughness"_ustr);
  const bool rough_is_default = !decal_socket_float_differs(rough_sock, 0.5f) ||
                                (dm != nullptr &&
                                 !decal_socket_float_differs(rough_sock, dm->roughness));
  if (!rough_is_default) {
    return false;
  }
  if (decal_socket_float_differs(bke::node_find_socket(bsdf, SOCK_IN, "Metallic"_ustr), 0.0f) ||
      decal_socket_float_differs(bke::node_find_socket(bsdf, SOCK_IN, "Alpha"_ustr), 1.0f) ||
      decal_socket_float_differs(bke::node_find_socket(bsdf, SOCK_IN, "Emission Strength"_ustr),
                                 0.0f) ||
      decal_socket_float_differs(bke::node_find_socket(bsdf, SOCK_IN, "Coat Weight"_ustr), 0.0f))
  {
    return false;
  }
  return true;
}

bool BKE_decal_material_uses_nodetree(const Material *ma)
{
  if (ma == nullptr || ma->nodetree == nullptr) {
    return false;
  }
  const bNodeTree &ntree = *ma->nodetree;
  bNode *output = decal_find_active_output(ntree);
  if (!output) {
    return false;
  }
  bNodeSocket *surface_in = bke::node_find_socket(*output, SOCK_IN, "Surface"_ustr);
  if (!surface_in) {
    return false;
  }
  const bNodeLink *surf_link = decal_find_input_link(ntree, *surface_in);
  if (!surf_link || !surf_link->fromnode) {
    return false;
  }
  if (decal_bsdf_is_untouched_default(ntree, *surf_link->fromnode, ma->decal_settings)) {
    return false;
  }
  return true;
}

void BKE_decal_material_ensure_nodetree(Material *ma)
{
  if (!ma) {
    return;
  }
  if (!ma->nodetree) {
    ma->nodetree = bke::node_tree_add_tree_embedded(
        nullptr, &ma->id, "Shader Nodetree", "ShaderNodeTree");
    ma->use_nodes = 1;
  }
  bNodeTree *ntree = ma->nodetree;
  bNode *output = decal_find_active_output(*ntree);
  bNode *bsdf = nullptr;
  if (output) {
    if (bNodeSocket *surf_in = bke::node_find_socket(*output, SOCK_IN, "Surface"_ustr)) {
      if (bNodeLink *link = decal_find_input_link_mut(*ntree, *surf_in)) {
        if (link->fromnode) {
          /* Node tree already has a surface shader connected; leave it untouched so opening the
           * Shader Editor never overrides Inspector `decal_settings` or clobbers user graphs. */
          return;
        }
      }
    }
  }
  if (!output) {
    output = bke::node_add_static_node(nullptr, *ntree, SH_NODE_OUTPUT_MATERIAL);
    output->location[0] = 300.0f;
    output->location[1] = 300.0f;
    output->flag |= NODE_DO_OUTPUT;
  }
  if (!bsdf) {
    bsdf = bke::node_add_static_node(nullptr, *ntree, SH_NODE_BSDF_PRINCIPLED);
    bsdf->location[0] = 0.0f;
    bsdf->location[1] = 300.0f;
    bNodeSocket *bsdf_out = bke::node_find_socket(*bsdf, SOCK_OUT, "BSDF"_ustr);
    bNodeSocket *surf_in = bke::node_find_socket(*output, SOCK_IN, "Surface"_ustr);
    if (bsdf_out && surf_in) {
      bke::node_add_link(*ntree, *bsdf, *bsdf_out, *output, *surf_in);
    }
  }
  /* Keep the default Principled BSDF untouched (Base Color 0.8, unlinked) so
   * BKE_decal_material_uses_nodetree() stays false and all Decal Projector Inspector settings
   * (Base Map, Custom Alpha, Channel, Procedural Normal, etc.) continue working until the user
   * explicitly edits nodes in the Shader Editor. */
  bke::node_set_active(*ntree, *output);
  BKE_ntree_update_without_main(*ntree);
}

static Image *decal_trace_first_image(const bNodeTree &ntree,
                                      const bNodeSocket &in_sock,
                                      int depth = 0)
{
  if (depth > 8) {
    return nullptr;
  }
  const bNodeLink *link = decal_find_input_link(ntree, in_sock);
  if (!link || !link->fromnode) {
    return nullptr;
  }
  const bNode &from = *link->fromnode;
  if (from.type_legacy == SH_NODE_TEX_IMAGE && from.id != nullptr) {
    return id_cast<Image *>(from.id);
  }
  for (const bNodeSocket &sub_in : from.inputs) {
    if (Image *found = decal_trace_first_image(ntree, sub_in, depth + 1)) {
      return found;
    }
  }
  return nullptr;
}

static bool decal_trace_alpha_source(const bNodeTree &ntree,
                                     const bNodeSocket &in_sock,
                                     Image *&r_img,
                                     int &r_channel,
                                     bool &r_needs_gpu_bake)
{
  r_img = nullptr;
  r_channel = 3;
  r_needs_gpu_bake = false;

  const bNodeLink *cur_link = decal_find_input_link(ntree, in_sock);
  for (int depth = 0; depth < 8 && cur_link && cur_link->fromnode && cur_link->fromsock; depth++) {
    const bNode &from = *cur_link->fromnode;
    const bNodeSocket &from_sock = *cur_link->fromsock;
    if (from.type_legacy == NODE_REROUTE) {
      const bNodeSocket *re_in = bke::node_find_socket(from, SOCK_IN, "Input"_ustr);
      cur_link = re_in ? decal_find_input_link(ntree, *re_in) : nullptr;
      continue;
    }
    if (from.type_legacy == SH_NODE_TEX_IMAGE && from.id != nullptr) {
      r_img = id_cast<Image *>(from.id);
      r_channel = (StringRef(from_sock.identifier) == "Alpha") ? 3 : 4;
      r_needs_gpu_bake = false;
      return true;
    }
    if (ELEM(from.type_legacy, SH_NODE_SEPARATE_COLOR, SH_NODE_SEPRGB_LEGACY)) {
      if (from.type_legacy == SH_NODE_SEPARATE_COLOR && from.storage != nullptr) {
        const auto *sep_storage = static_cast<const NodeCombSepColor *>(from.storage);
        if (sep_storage->mode != NODE_COMBSEP_COLOR_RGB) {
          /* HSV / HSL modes require color-space conversion -> bake on GPU. */
          r_img = decal_trace_first_image(ntree, in_sock);
          r_channel = 4;
          r_needs_gpu_bake = true;
          return true;
        }
      }
      const StringRef sock_id = from_sock.identifier;
      int sep_ch = 0;
      if (sock_id == "Green" || sock_id == "G") {
        sep_ch = 1;
      }
      else if (sock_id == "Blue" || sock_id == "B") {
        sep_ch = 2;
      }
      const bNodeSocket *sep_in = bke::node_find_socket(from, SOCK_IN, "Color"_ustr);
      if (!sep_in) {
        sep_in = bke::node_find_socket(from, SOCK_IN, "Image"_ustr);
      }
      const bNodeLink *up_link = sep_in ? decal_find_input_link(ntree, *sep_in) : nullptr;
      for (int ud = 0; ud < 8 && up_link && up_link->fromnode && up_link->fromnode->type_legacy == NODE_REROUTE; ud++) {
        const bNodeSocket *re_in = bke::node_find_socket(*up_link->fromnode, SOCK_IN, "Input"_ustr);
        up_link = re_in ? decal_find_input_link(ntree, *re_in) : nullptr;
      }
      if (up_link && up_link->fromnode && up_link->fromnode->type_legacy == SH_NODE_TEX_IMAGE &&
          up_link->fromnode->id != nullptr)
      {
        r_img = id_cast<Image *>(up_link->fromnode->id);
        r_channel = sep_ch;
        r_needs_gpu_bake = false;
        return true;
      }
      /* Non-trivial input into Separate Color -> bake on GPU with image fallback for Cycles. */
      r_img = decal_trace_first_image(ntree, in_sock);
      r_channel = sep_ch;
      r_needs_gpu_bake = true;
      return true;
    }
    /* Math, Invert, ColorRamp, Mix, procedural textures, Triplanar, etc. */
    r_img = decal_trace_first_image(ntree, in_sock);
    r_channel = (StringRef(from_sock.identifier) == "Alpha") ? 3 : 4;
    r_needs_gpu_bake = true;
    return true;
  }
  return false;
}

/* Internal flags0 bits marking fallback Principled scalars folded into DecalPackedParams for
 * Cycles / RT / cutout / legacy paths so EEVEE's live surf_decal does not double-multiply them. */
static constexpr int32_t DECAL_FLAG0_NT_FALLBACK_COLOR = (1 << 18);
static constexpr int32_t DECAL_FLAG0_NT_FALLBACK_ALPHA = (1 << 19);

static void apply_nodetree_fallback_params(const Material *ma, DecalProjectorEntry &entry)
{
  if (!entry.uses_nodetree || !ma || !ma->nodetree) {
    return;
  }
  const bNodeTree &ntree = *ma->nodetree;
  bNode *output = decal_find_active_output(ntree);
  if (!output) {
    return;
  }
  bNodeSocket *surface_in = bke::node_find_socket(*output, SOCK_IN, "Surface"_ustr);
  const bNodeLink *surf_link = surface_in ? decal_find_input_link(ntree, *surface_in) : nullptr;
  if (!surf_link || !surf_link->fromnode) {
    return;
  }
  const bNode &surf = *surf_link->fromnode;
  DecalPackedParams &p = entry.params;

  /* Clear stale Inspector texture slots so live Shader Editor nodes always take precedence. */
  entry.normal_map = nullptr;
  entry.height_map = nullptr;
  entry.mask_map = nullptr;
  entry.emissive_map = nullptr;
  p.tex_flags &= ~(DECAL_TEX_NORMAL | DECAL_TEX_HEIGHT | DECAL_TEX_MASK | DECAL_TEX_EMISSIVE);
  p.flags0 &= ~(DECAL_FLAG0_NT_FALLBACK_COLOR | DECAL_FLAG0_NT_FALLBACK_ALPHA);

  if (surf.type_legacy == SH_NODE_BSDF_PRINCIPLED) {
    if (const bNodeSocket *bc = bke::node_find_socket(surf, SOCK_IN, "Base Color"_ustr)) {
      if (Image *img = decal_trace_first_image(ntree, *bc)) {
        entry.base_color_map = img;
        p.tex_flags |= DECAL_TEX_BASE;
      }
      else {
        /* Clear stale Inspector Base Map when Shader Editor uses a solid color or procedural. */
        entry.base_color_map = nullptr;
        p.tex_flags &= ~DECAL_TEX_BASE;
        if (!decal_find_input_link(ntree, *bc) && bc->default_value) {
          const float *v = static_cast<const bNodeSocketValueRGBA *>(bc->default_value)->value;
          p.base_color[0] = v[0];
          p.base_color[1] = v[1];
          p.base_color[2] = v[2];
          p.flags0 |= DECAL_FLAG0_NT_FALLBACK_COLOR;
        }
      }
    }
    if (const bNodeSocket *a_in = bke::node_find_socket(surf, SOCK_IN, "Alpha"_ustr)) {
      /* Clear stale Inspector Custom Alpha so Shader Editor Alpha always wins. */
      entry.custom_alpha_map = nullptr;
      p.tex_flags &= ~DECAL_TEX_CUSTOM_ALPHA;
      p.flags0 &= ~DECAL_FLAG0_CUSTOM_ALPHA;
      p.custom_alpha_channel = 3;
      entry.alpha_needs_gpu_bake = false;

      Image *alpha_img = nullptr;
      int alpha_ch = 3;
      bool needs_bake = false;
      if (decal_trace_alpha_source(ntree, *a_in, alpha_img, alpha_ch, needs_bake)) {
        entry.alpha_needs_gpu_bake = needs_bake;
        if (alpha_img != nullptr && (alpha_img != entry.base_color_map || alpha_ch != 3)) {
          entry.custom_alpha_map = alpha_img;
          p.tex_flags |= DECAL_TEX_CUSTOM_ALPHA;
          p.flags0 |= DECAL_FLAG0_CUSTOM_ALPHA;
          p.custom_alpha_channel = alpha_ch;
        }
      }
      else if (!decal_find_input_link(ntree, *a_in) && a_in->default_value) {
        const float a = static_cast<const bNodeSocketValueFloat *>(a_in->default_value)->value;
        p.size_opacity[3] *= std::clamp(a, 0.0f, 1.0f);
        p.flags0 |= DECAL_FLAG0_NT_FALLBACK_ALPHA;
      }
    }
    if (const bNodeSocket *m_in = bke::node_find_socket(surf, SOCK_IN, "Metallic"_ustr)) {
      if (!decal_find_input_link(ntree, *m_in) && m_in->default_value) {
        p.pbr_scalar[1] = static_cast<const bNodeSocketValueFloat *>(m_in->default_value)->value;
      }
    }
    if (const bNodeSocket *r_in = bke::node_find_socket(surf, SOCK_IN, "Roughness"_ustr)) {
      if (!decal_find_input_link(ntree, *r_in) && r_in->default_value) {
        p.pbr_scalar[0] = static_cast<const bNodeSocketValueFloat *>(r_in->default_value)->value;
      }
    }
    if (const bNodeSocket *n_in = bke::node_find_socket(surf, SOCK_IN, "Normal"_ustr)) {
      if (Image *img = decal_trace_first_image(ntree, *n_in)) {
        entry.normal_map = img;
        p.tex_flags |= DECAL_TEX_NORMAL;
      }
    }
    if (const bNodeSocket *ec = bke::node_find_socket(surf, SOCK_IN, "Emission Color"_ustr)) {
      if (Image *img = decal_trace_first_image(ntree, *ec)) {
        entry.emissive_map = img;
        p.tex_flags |= DECAL_TEX_EMISSIVE;
      }
      else if (ec->default_value) {
        const float *v = static_cast<const bNodeSocketValueRGBA *>(ec->default_value)->value;
        p.emission_color[0] = v[0];
        p.emission_color[1] = v[1];
        p.emission_color[2] = v[2];
      }
    }
    if (const bNodeSocket *es = bke::node_find_socket(surf, SOCK_IN, "Emission Strength"_ustr)) {
      if (!decal_find_input_link(ntree, *es) && es->default_value) {
        const float s = static_cast<const bNodeSocketValueFloat *>(es->default_value)->value;
        p.pbr_scalar[3] = s;
        if (s > 1e-4f) {
          p.affects_flags |= MA_DECAL_AFFECT_EMISSION;
        }
      }
    }
  }
  else {
    /* Non-Principled shader output: bake alpha on GPU without stale Inspector textures. */
    entry.base_color_map = nullptr;
    entry.custom_alpha_map = nullptr;
    p.tex_flags &= ~(DECAL_TEX_BASE | DECAL_TEX_CUSTOM_ALPHA);
    p.flags0 &= ~DECAL_FLAG0_CUSTOM_ALPHA;
    entry.alpha_needs_gpu_bake = true;
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Matrices & Collection
 * \{ */

static float4x4 decal_base_matrix(const Object *ob, const DecalProjectorData &dp)
{
  float4x4 mat = ob->object_to_world();
  if (dp.scale_mode == DECAL_SCALE_INVARIANT) {
    mat.x = float4(math::normalize(mat.x.xyz()), 0.0f);
    mat.y = float4(math::normalize(mat.y.xyz()), 0.0f);
    mat.z = float4(math::normalize(mat.z.xyz()), 0.0f);
  }
  return mat;
}

void BKE_decal_compute_matrices(const Object *ob,
                                float4x4 &r_world_to_decal,
                                float4x4 &r_normal_to_world,
                                float4x4 *r_decal_to_world)
{
  if (!ob || !ob->decal_projector) {
    r_world_to_decal = float4x4::identity();
    r_normal_to_world = float4x4::identity();
    if (r_decal_to_world) {
      *r_decal_to_world = float4x4::identity();
    }
    return;
  }
  const DecalProjectorData &dp = *ob->decal_projector;
  const float4x4 base = decal_base_matrix(ob, dp);
  const float4x4 pivot_mat = math::from_location<float4x4>(
      float3(dp.pivot_offset[0], dp.pivot_offset[1], dp.pivot_offset[2]));
  const float4x4 decal_to_world = base * pivot_mat;
  if (r_decal_to_world) {
    *r_decal_to_world = decal_to_world;
  }
  r_world_to_decal = math::invert(decal_to_world);

  r_normal_to_world = float4x4::identity();
  r_normal_to_world.x = float4(math::normalize(base.x.xyz()), 0.0f);
  r_normal_to_world.y = float4(math::normalize(base.y.xyz()), 0.0f);
  r_normal_to_world.z = float4(math::normalize(base.z.xyz()), 0.0f);
}

struct DecalCollectionLookup {
  /* Use standard C++ CRT allocator (not GuardedAllocator) because this struct is held by
   * static/thread_local std::shared_ptr destroyed during CRT atexit after WM_exit leak detection. */
  uint64_t generation = 0;
  std::vector<uint32_t> orig_collection_uids;
  std::unordered_map<uint32_t, uint32_t> ob_bits_by_uid;
};

static std::mutex g_decal_coll_cache_mutex;
static std::atomic<uint64_t> g_decal_coll_cache_gen{1};
static std::shared_ptr<const DecalCollectionLookup> g_decal_coll_cache;

static void populate_collection_bits_recursive(const Collection *coll,
                                               const uint32_t bit,
                                               std::unordered_set<uint32_t> &visited_uids,
                                               std::unordered_map<uint32_t, uint32_t> &r_ob_bits)
{
  if (!coll || !visited_uids.insert(coll->id.session_uid).second) {
    return;
  }
  for (const CollectionObject &cob : coll->gobject) {
    if (cob.ob != nullptr) {
      const Object *ob_orig = DEG_get_original(cob.ob);
      if (ob_orig != nullptr) {
        r_ob_bits[ob_orig->id.session_uid] |= bit;
        if (ob_orig->instance_collection != nullptr) {
          const Collection *inst_orig = DEG_get_original(ob_orig->instance_collection);
          if (inst_orig != nullptr) {
            populate_collection_bits_recursive(inst_orig, bit, visited_uids, r_ob_bits);
          }
        }
      }
    }
  }
  for (const CollectionChild &cc : coll->children) {
    if (cc.collection != nullptr) {
      const Collection *child_orig = DEG_get_original(cc.collection);
      if (child_orig != nullptr) {
        populate_collection_bits_recursive(child_orig, bit, visited_uids, r_ob_bits);
      }
    }
  }
}

static std::shared_ptr<const DecalCollectionLookup> build_decal_collection_lookup(
    const Span<const Collection *> collections, const uint64_t generation)
{
  auto lookup = std::make_shared<DecalCollectionLookup>();
  lookup->generation = generation;
  lookup->orig_collection_uids.reserve(size_t(collections.size()));
  for (const int i : collections.index_range()) {
    const Collection *coll = collections[i];
    const Collection *coll_orig = coll ? DEG_get_original(const_cast<Collection *>(coll)) :
                                         nullptr;
    lookup->orig_collection_uids.push_back(coll_orig ? coll_orig->id.session_uid : 0u);
    if (coll_orig != nullptr) {
      std::unordered_set<uint32_t> visited_uids;
      populate_collection_bits_recursive(
          coll_orig, (1u << uint32_t(i)), visited_uids, lookup->ob_bits_by_uid);
    }
  }
  return lookup;
}

static bool decal_collection_keys_match(const DecalCollectionLookup &lookup,
                                        const Span<const Collection *> collections)
{
  if (int64_t(lookup.orig_collection_uids.size()) != collections.size()) {
    return false;
  }
  for (const int i : collections.index_range()) {
    const Collection *coll_orig = collections[i] ?
                                      DEG_get_original(const_cast<Collection *>(collections[i])) :
                                      nullptr;
    const uint32_t uid = coll_orig ? coll_orig->id.session_uid : 0u;
    if (lookup.orig_collection_uids[size_t(i)] != uid) {
      return false;
    }
  }
  return true;
}

void BKE_decal_refresh_collection_lookup(const Span<const Collection *> collections)
{
  const uint64_t gen = g_decal_coll_cache_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
  if (!collections.is_empty()) {
    auto lookup = build_decal_collection_lookup(collections, gen);
    std::scoped_lock lock(g_decal_coll_cache_mutex);
    g_decal_coll_cache = std::move(lookup);
  }
  else {
    std::scoped_lock lock(g_decal_coll_cache_mutex);
    g_decal_coll_cache.reset();
  }
}
static uint64_t hash_combine_u64(uint64_t h, uint64_t v)
{
  v += 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
  return h ^ v;
}

static void fill_packed_params(const Object *ob,
                               const DecalProjectorData &dp,
                               const DecalMaterialSettings &dm,
                               const uint32_t collection_bit,
                               DecalPackedParams &p,
                               DecalProjectorEntry &entry)
{
  float4x4 w2d, n2w, d2w;
  BKE_decal_compute_matrices(ob, w2d, n2w, &d2w);
  std::memcpy(p.world_to_decal, w2d.ptr(), sizeof(p.world_to_decal));
  std::memcpy(p.normal_to_world, n2w.ptr(), sizeof(p.normal_to_world));
  std::memcpy(p.decal_to_world, d2w.ptr(), sizeof(p.decal_to_world));

  p.size_opacity[0] = std::max(dp.size[0], 1e-4f);
  p.size_opacity[1] = std::max(dp.size[1], 1e-4f);
  p.size_opacity[2] = std::max(dp.size[2], 1e-4f);
  p.size_opacity[3] = std::clamp(dp.opacity, 0.0f, 1.0f);

  p.pivot_edge_fade[0] = dp.pivot_offset[0];
  p.pivot_edge_fade[1] = dp.pivot_offset[1];
  p.pivot_edge_fade[2] = dp.pivot_offset[2];
  p.pivot_edge_fade[3] = std::clamp(dp.edge_fade, 0.0f, 1.0f);

  p.uv_scale_bias[0] = dp.uv_scale[0];
  p.uv_scale_bias[1] = dp.uv_scale[1];
  p.uv_scale_bias[2] = dp.uv_bias[0];
  p.uv_scale_bias[3] = dp.uv_bias[1];

  const float deg_to_rad = float(M_PI) / 180.0f;
  const float cos_start = std::cos(std::clamp(dp.start_angle_fade, 0.0f, 180.0f) * deg_to_rad);
  const float cos_end = std::cos(std::clamp(dp.end_angle_fade, 0.0f, 180.0f) * deg_to_rad);
  p.fade_params[0] = cos_start;
  p.fade_params[1] = cos_end;
  p.fade_params[2] = std::max(dp.draw_distance, 0.0f);
  p.fade_params[3] = std::clamp(dp.fade_scale, 0.0f, 1.0f);

  std::memcpy(p.base_color, dm.base_color, sizeof(p.base_color));
  p.alpha_params[0] = dm.alpha_multiply;
  p.alpha_params[1] = dm.alpha_sharpness;
  p.alpha_params[2] = dm.alpha_blur;
  p.alpha_params[3] = dm.color_blend_factor;

  p.color_params[0] = std::max(dm.albedo_gamma, 0.01f);
  p.color_params[1] = std::max(dm.albedo_saturation, 0.0f);
  p.color_params[2] = dm.color_alpha;
  p.color_params[3] = dm.normal_alpha;

  p.proj_params0[0] = dm.wrap_strength;
  p.proj_params0[1] = dm.wrap_depth;
  p.proj_params0[2] = std::max(dm.triplanar_sharpness, 0.1f);
  p.proj_params0[3] = dm.triplanar_tiling[0];

  p.proj_params1[0] = dm.triplanar_tiling[1];
  p.proj_params1[1] = dm.procedural_strength;
  p.proj_params1[2] = std::max(dm.procedural_distance, 0.01f);
  p.proj_params1[3] = dm.height_bump_strength;

  p.height_params[0] = std::max(dm.height_bump_distance, 0.01f);
  p.height_params[1] = dm.height_amplitude;
  p.height_params[2] = dm.height_center;
  p.height_params[3] = dm.mask_alpha;

  p.pbr_scalar[0] = dm.roughness;
  p.pbr_scalar[1] = dm.metallic;
  p.pbr_scalar[2] = dm.ao;
  p.pbr_scalar[3] = dm.emission_strength;

  p.remap0[0] = dm.roughness_remap[0];
  p.remap0[1] = dm.roughness_remap[1];
  p.remap0[2] = dm.metallic_remap[0];
  p.remap0[3] = dm.metallic_remap[1];

  p.remap1[0] = dm.ao_remap[0];
  p.remap1[1] = dm.ao_remap[1];
  p.remap1[2] = float(std::clamp(dm.pom_min_steps, 1, 128));
  p.remap1[3] = float(std::clamp(dm.pom_max_steps, std::clamp(dm.pom_min_steps, 1, 128), 128));

  p.emission_color[0] = dm.emission_color[0];
  p.emission_color[1] = dm.emission_color[1];
  p.emission_color[2] = dm.emission_color[2];
  p.emission_color[3] = std::clamp(dm.alpha_clip_threshold, 0.0f, 1.0f);

  uint32_t tex_flags = 0;
  entry.base_color_map = dm.base_color_map;
  entry.custom_alpha_map = dm.custom_alpha_map;
  entry.normal_map = dm.normal_map;
  entry.height_map = dm.height_map;
  entry.mask_map = dm.mask_map;
  entry.emissive_map = dm.emissive_map;
  if (dm.base_color_map) {
    tex_flags |= DECAL_TEX_BASE;
  }
  if (dm.custom_alpha_map) {
    tex_flags |= DECAL_TEX_CUSTOM_ALPHA;
  }
  if (dm.normal_map) {
    tex_flags |= DECAL_TEX_NORMAL;
  }
  if (dm.height_map) {
    tex_flags |= DECAL_TEX_HEIGHT;
  }
  if (dm.mask_map) {
    tex_flags |= DECAL_TEX_MASK;
  }
  if (dm.emissive_map) {
    tex_flags |= DECAL_TEX_EMISSIVE;
  }

  p.affects_flags = uint32_t(dm.affects_flags);
  p.tex_flags = tex_flags;
  p.object_layer_mask = dp.object_layer_mask;
  p.collection_bit = collection_bit;

  p.use_layer_mask = dp.use_object_layer_mask ? 1 : 0;
  p.linking_mode = dp.linking_mode;
  p.color_blend_mode = std::clamp(dm.color_blend_mode, 0, 10);
  p.custom_alpha_channel = std::clamp(dm.custom_alpha_channel, 0, 4);

  p.height_source = std::clamp(dm.height_source, 0, 3);
  p.height_channel = std::clamp(dm.height_channel, 0, 4);
  p.height_parallax_mode = std::clamp(dm.height_parallax_mode, 0, 2);

  int32_t flags0 = 0;
  if (dm.wrap_around) {
    flags0 |= DECAL_FLAG0_WRAP_AROUND;
  }
  if (dm.enable_triplanar) {
    flags0 |= DECAL_FLAG0_TRIPLANAR;
  }
  if (dm.triplanar_world_space) {
    flags0 |= DECAL_FLAG0_TRIPLANAR_WORLD;
  }
  if (dm.use_custom_alpha) {
    flags0 |= DECAL_FLAG0_CUSTOM_ALPHA;
  }
  if (dm.unpack_normal) {
    flags0 |= DECAL_FLAG0_UNPACK_NORMAL;
  }
  if (dm.invert_normal_y) {
    flags0 |= DECAL_FLAG0_INVERT_NORMAL_Y;
  }
  if (dm.normal_blend_additive) {
    flags0 |= DECAL_FLAG0_NORMAL_ADDITIVE;
  }
  if (dm.procedural_normal) {
    flags0 |= DECAL_FLAG0_PROC_NORMAL;
  }
  if (dm.procedural_invert) {
    flags0 |= DECAL_FLAG0_PROC_INVERT;
  }
  if (dm.height_invert) {
    flags0 |= DECAL_FLAG0_HEIGHT_INVERT;
  }
  if (dm.height_bump_enable) {
    flags0 |= DECAL_FLAG0_HEIGHT_BUMP;
  }
  if (dm.height_bump_invert) {
    flags0 |= DECAL_FLAG0_HEIGHT_BUMP_INVERT;
  }
  if (dm.height_clip_edges) {
    flags0 |= DECAL_FLAG0_HEIGHT_CLIP_EDGES;
  }
  if (dm.normal_alpha_roughness) {
    flags0 |= DECAL_FLAG0_NORMAL_ALPHA_ROUGHNESS;
  }
  if (dm.invert_roughness) {
    flags0 |= DECAL_FLAG0_INVERT_ROUGHNESS;
  }
  if (dp.start_angle_fade < 179.9f || dp.end_angle_fade < 179.9f) {
    flags0 |= DECAL_FLAG0_ANGLE_FADE;
  }
  if (dp.scale_mode == DECAL_SCALE_INVARIANT) {
    flags0 |= DECAL_FLAG0_SCALE_INVARIANT;
  }
  if (dm.alpha_clip) {
    flags0 |= DECAL_FLAG0_ALPHA_CLIP;
  }
  p.flags0 = flags0;

  p.normal_blend_src = dm.normal_blend_src;
  p.proc_blend_mode = dm.procedural_blend_mode;
  p.bump_blend_mode = dm.height_bump_blend_mode;
  p._pad_end = 0;
}

void BKE_decal_collect_scene_projectors(Depsgraph *depsgraph,
                                        Vector<DecalProjectorEntry> &r_projectors,
                                        Vector<const Collection *> &r_collections,
                                        uint64_t &r_topology_hash)
{
  r_projectors.clear();
  r_collections.clear();
  r_topology_hash = 0;

  if (!depsgraph) {
    return;
  }

  DEGObjectIterSettings deg_iter_settings = {nullptr};
  deg_iter_settings.depsgraph = depsgraph;
  deg_iter_settings.flags = DEG_OBJECT_ITER_FOR_RENDER_ENGINE_FLAGS;

  DEG_OBJECT_ITER_BEGIN (&deg_iter_settings, ob) {
    if (ob->type != OB_EMPTY || ob->empty_drawtype != OB_EMPTY_DECAL) {
      continue;
    }
    if (!ob->decal_projector) {
      continue;
    }
    const DecalProjectorData &dp = *ob->decal_projector;
    if (!dp.material || !dp.material->decal_settings) {
      continue;
    }
    if ((dp.material->decal_flag & MA_DECAL_IS_DECAL) == 0) {
      continue;
    }
    if (DEG_get_mode(depsgraph) == DAG_EVAL_RENDER && (ob->visibility_flag & OB_HIDE_RENDER)) {
      continue;
    }

    uint32_t coll_bit = 0;
    if (dp.receiver_collection != nullptr) {
      const Collection *orig_coll = dp.receiver_collection;
      int found_idx = -1;
      for (const int i : r_collections.index_range()) {
        if (r_collections[i] == orig_coll) {
          found_idx = i;
          break;
        }
      }
      if (found_idx == -1 && r_collections.size() < DECAL_MAX_COLLECTIONS) {
        found_idx = r_collections.size();
        r_collections.append(orig_coll);
      }
      if (found_idx >= 0) {
        coll_bit = (1u << uint32_t(found_idx));
      }
    }

    DecalProjectorEntry entry;
    /* Store persistent original Object* (never stack temp_dupli_object from DEG iterator). */
    entry.ob = DEG_get_original(ob);
    entry.decal_mat = dp.material;
    entry.session_uid = ob->id.session_uid;
    entry.draw_order = dp.draw_order;
    entry.uses_nodetree = BKE_decal_material_uses_nodetree(dp.material);
    fill_packed_params(ob, dp, *dp.material->decal_settings, coll_bit, entry.params, entry);
    apply_nodetree_fallback_params(dp.material, entry);
    r_projectors.append(entry);
  }
  DEG_OBJECT_ITER_END;

  /* Sort by index so MSVC std::stable_sort never instantiates std::aligned_storage on
   * over-aligned DecalProjectorEntry. */
  Vector<int> order(r_projectors.size());
  for (const int i : r_projectors.index_range()) {
    order[i] = i;
  }
  std::stable_sort(order.begin(), order.end(), [&](const int ia, const int ib) {
    const DecalProjectorEntry &a = r_projectors[ia];
    const DecalProjectorEntry &b = r_projectors[ib];
    if (a.draw_order != b.draw_order) {
      return a.draw_order < b.draw_order;
    }
    return a.session_uid < b.session_uid;
  });
  const int keep_count = std::min<int>(int(order.size()), DECAL_MAX_PROJECTORS);
  Vector<DecalProjectorEntry> sorted_projectors;
  sorted_projectors.reserve(keep_count);
  for (int i = 0; i < keep_count; i++) {
    sorted_projectors.append(r_projectors[order[i]]);
  }
  r_projectors = std::move(sorted_projectors);

  uint64_t h = 1469598103934665603ULL;
  h = hash_combine_u64(h, uint64_t(r_projectors.size()));
  for (const int i : r_projectors.index_range()) {
    DecalProjectorEntry &e = r_projectors[i];
    e.slot_index = i;
    h = hash_combine_u64(h, uint64_t(e.session_uid));
    h = hash_combine_u64(h, uint64_t(e.slot_index));
    h = hash_combine_u64(h, uint64_t(e.uses_nodetree ? 1u : 0u));
    h = hash_combine_u64(h, uint64_t(e.params.tex_flags));
    h = hash_combine_u64(h, uintptr_t(e.base_color_map));
    h = hash_combine_u64(h, uintptr_t(e.custom_alpha_map));
    h = hash_combine_u64(h, uintptr_t(e.normal_map));
    h = hash_combine_u64(h, uintptr_t(e.height_map));
    h = hash_combine_u64(h, uintptr_t(e.mask_map));
    h = hash_combine_u64(h, uintptr_t(e.emissive_map));
  }
  r_topology_hash = h;

  BKE_decal_refresh_collection_lookup(r_collections);
}

uint32_t BKE_decal_object_collection_bits(const Object *ob,
                                          const Span<const Collection *> collections)
{
  if (!ob || collections.is_empty()) {
    return 0;
  }

  const uint64_t cur_gen = g_decal_coll_cache_gen.load(std::memory_order_acquire);
  static thread_local std::shared_ptr<const DecalCollectionLookup> tl_lookup;
  if (!tl_lookup || tl_lookup->generation != cur_gen ||
      !decal_collection_keys_match(*tl_lookup, collections))
  {
    std::shared_ptr<const DecalCollectionLookup> shared;
    {
      std::scoped_lock lock(g_decal_coll_cache_mutex);
      shared = g_decal_coll_cache;
    }
    if (!shared || shared->generation != cur_gen ||
        !decal_collection_keys_match(*shared, collections))
    {
      shared = build_decal_collection_lookup(collections, cur_gen);
      std::scoped_lock lock(g_decal_coll_cache_mutex);
      g_decal_coll_cache = shared;
    }
    tl_lookup = std::move(shared);
  }

  const Object *ob_orig = DEG_get_original(const_cast<Object *>(ob));
  if (!ob_orig) {
    return 0u;
  }
  const auto it = tl_lookup->ob_bits_by_uid.find(ob_orig->id.session_uid);
  return (it != tl_lookup->ob_bits_by_uid.end()) ? it->second : 0u;
}

/* -------------------------------------------------------------------- */
/** \name Active EEVEE Compile Context
 * \{ */

static thread_local std::vector<DecalProjectorEntry> g_active_decal_projectors_storage;
static thread_local std::vector<const Collection *> g_active_decal_collections_storage;
static thread_local uint64_t g_active_decal_topology_hash = 0;

void BKE_decal_set_active_compile_context(Span<DecalProjectorEntry> projectors)
{
  g_active_decal_projectors_storage.assign(projectors.begin(), projectors.end());
}

Span<DecalProjectorEntry> BKE_decal_get_active_compile_context()
{
  return Span<DecalProjectorEntry>(g_active_decal_projectors_storage.data(),
                                   g_active_decal_projectors_storage.size());
}

void BKE_decal_set_active_collections(Span<const Collection *> collections)
{
  g_active_decal_collections_storage.assign(collections.begin(), collections.end());
}

Span<const Collection *> BKE_decal_get_active_collections()
{
  return Span<const Collection *>(g_active_decal_collections_storage.data(),
                                  g_active_decal_collections_storage.size());
}

void BKE_decal_set_active_topology_hash(uint64_t hash)
{
  g_active_decal_topology_hash = hash;
}

uint64_t BKE_decal_get_active_topology_hash()
{
  return g_active_decal_topology_hash;
}

void BKE_decal_clear_active_context()
{
  g_active_decal_projectors_storage.clear();
  g_active_decal_collections_storage.clear();
  g_active_decal_topology_hash = 0;
}

/* -------------------------------------------------------------------- */
/** \name Transient Node-Tree Injection (EEVEE localtree)
 * \{ */

static void copy_socket_default_to_decal_input(bNodeSocket *src_sock, bNodeSocket *dst_sock)
{
  if (!src_sock || !dst_sock || !src_sock->default_value || !dst_sock->default_value) {
    return;
  }
  if (src_sock->type == SOCK_RGBA && dst_sock->type == SOCK_RGBA) {
    std::memcpy(dst_sock->default_value, src_sock->default_value, sizeof(float[4]));
  }
  else if (src_sock->type == SOCK_VECTOR && dst_sock->type == SOCK_VECTOR) {
    std::memcpy(dst_sock->default_value, src_sock->default_value, sizeof(float[3]));
  }
  else if (src_sock->type == SOCK_FLOAT && dst_sock->type == SOCK_FLOAT) {
    *static_cast<bNodeSocketValueFloat *>(dst_sock->default_value) =
        *static_cast<bNodeSocketValueFloat *>(src_sock->default_value);
  }
}

static void inject_decals_into_principled(bNodeTree *localtree,
                                          bNode *bsdf_node,
                                          Span<DecalProjectorEntry> projectors)
{
  bNodeSocket *in_base_color = bke::node_find_socket(*bsdf_node, SOCK_IN, "Base Color"_ustr);
  bNodeSocket *in_metallic = bke::node_find_socket(*bsdf_node, SOCK_IN, "Metallic"_ustr);
  bNodeSocket *in_roughness = bke::node_find_socket(*bsdf_node, SOCK_IN, "Roughness"_ustr);
  bNodeSocket *in_alpha = bke::node_find_socket(*bsdf_node, SOCK_IN, "Alpha"_ustr);
  bNodeSocket *in_normal = bke::node_find_socket(*bsdf_node, SOCK_IN, "Normal"_ustr);
  bNodeSocket *in_emission_col = bke::node_find_socket(*bsdf_node, SOCK_IN, "Emission Color"_ustr);
  bNodeSocket *in_emission_str = bke::node_find_socket(*bsdf_node, SOCK_IN, "Emission Strength"_ustr);

  if (!in_base_color || !in_metallic || !in_roughness || !in_alpha || !in_normal ||
      !in_emission_col || !in_emission_str)
  {
    return;
  }

  auto grab_link = [&](bNodeSocket *sock) -> bNodeLink * {
    for (bNodeLink &link : localtree->links) {
      if (link.tosock == sock) {
        return &link;
      }
    }
    return nullptr;
  };

  struct ChannelState {
    bNode *from_node = nullptr;
    bNodeSocket *from_sock = nullptr;
    bNodeSocket *orig_target = nullptr;
  };

  auto detach_channel = [&](bNodeSocket *target) -> ChannelState {
    ChannelState st;
    st.orig_target = target;
    if (bNodeLink *link = grab_link(target)) {
      st.from_node = link->fromnode;
      st.from_sock = link->fromsock;
      bke::node_remove_link(localtree, *link);
    }
    return st;
  };

  ChannelState cur_base = detach_channel(in_base_color);
  ChannelState cur_metal = detach_channel(in_metallic);
  ChannelState cur_rough = detach_channel(in_roughness);
  ChannelState cur_alpha = detach_channel(in_alpha);
  ChannelState cur_normal = detach_channel(in_normal);
  ChannelState cur_emi_col = detach_channel(in_emission_col);
  ChannelState cur_emi_str = detach_channel(in_emission_str);

  for (const DecalProjectorEntry &entry : projectors) {
    bNode *decal_node = bke::node_add_static_node(nullptr, *localtree, SH_NODE_DECAL_EVALUATE);
    if (!decal_node) {
      break;
    }
    decal_node->custom1 = entry.slot_index;
    decal_node->custom2 = int(entry.params.tex_flags);

    auto *storage = MEM_new<ShaderDecalNodeStorage>(__func__);
    storage->slot_index = entry.slot_index;
    storage->slot_index_f = float(entry.slot_index);
    storage->tex_flags = entry.params.tex_flags;
    storage->base_color_map = entry.base_color_map;
    storage->custom_alpha_map = entry.custom_alpha_map;
    storage->normal_map = entry.normal_map;
    storage->height_map = entry.height_map;
    storage->mask_map = entry.mask_map;
    storage->emissive_map = entry.emissive_map;
    decal_node->storage = storage;

    auto connect_in = [&](ChannelState &st, const UString in_name, const UString out_name) {
      bNodeSocket *d_in = bke::node_find_socket(*decal_node, SOCK_IN, in_name);
      bNodeSocket *d_out = bke::node_find_socket(*decal_node, SOCK_OUT, out_name);
      if (!d_in || !d_out) {
        return;
      }
      if (st.from_node && st.from_sock) {
        bke::node_add_link(*localtree, *st.from_node, *st.from_sock, *decal_node, *d_in);
      }
      else {
        copy_socket_default_to_decal_input(st.orig_target, d_in);
      }
      st.from_node = decal_node;
      st.from_sock = d_out;
    };

    connect_in(cur_base, "Base Color"_ustr, "Base Color"_ustr);
    connect_in(cur_metal, "Metallic"_ustr, "Metallic"_ustr);
    connect_in(cur_rough, "Roughness"_ustr, "Roughness"_ustr);
    connect_in(cur_alpha, "Alpha"_ustr, "Alpha"_ustr);
    connect_in(cur_normal, "Normal"_ustr, "Normal"_ustr);
    connect_in(cur_emi_col, "Emission Color"_ustr, "Emission Color"_ustr);
    connect_in(cur_emi_str, "Emission Strength"_ustr, "Emission Strength"_ustr);
  }

  auto finish_channel = [&](const ChannelState &st, bNodeSocket *target) {
    if (st.from_node && st.from_sock) {
      bke::node_add_link(*localtree, *st.from_node, *st.from_sock, *bsdf_node, *target);
    }
  };

  finish_channel(cur_base, in_base_color);
  finish_channel(cur_metal, in_metallic);
  finish_channel(cur_rough, in_roughness);
  finish_channel(cur_alpha, in_alpha);
  finish_channel(cur_normal, in_normal);
  finish_channel(cur_emi_col, in_emission_col);
  finish_channel(cur_emi_str, in_emission_str);
}

static void collect_principled_nodes(bNodeTree *localtree,
                                     bNode *node,
                                     Set<bNode *> &visited,
                                     Vector<bNode *> &r_bsdfs,
                                     const int depth)
{
  if (!node || depth > 8 || !visited.add(node)) {
    return;
  }
  if (node->type_legacy == SH_NODE_BSDF_PRINCIPLED) {
    r_bsdfs.append(node);
    return;
  }
  for (bNodeLink &link : localtree->links) {
    if (link.tonode == node && link.tosock && link.tosock->type == SOCK_SHADER) {
      collect_principled_nodes(localtree, link.fromnode, visited, r_bsdfs, depth + 1);
    }
  }
}

void BKE_decal_inject_nodetree(bNodeTree *localtree, Span<DecalProjectorEntry> projectors)
{
  if (!localtree || projectors.is_empty()) {
    return;
  }

  bNode *output = ntreeShaderOutputNode(localtree, SHD_OUTPUT_EEVEE);
  if (!output) {
    return;
  }

  bNodeSocket *surface_in = bke::node_find_socket(*output, SOCK_IN, "Surface"_ustr);
  if (!surface_in) {
    return;
  }

  Set<bNode *> visited;
  Vector<bNode *> bsdfs;
  for (bNodeLink &link : localtree->links) {
    if (link.tosock == surface_in && link.fromnode) {
      collect_principled_nodes(localtree, link.fromnode, visited, bsdfs, 0);
    }
  }

  for (bNode *bsdf : bsdfs) {
    inject_decals_into_principled(localtree, bsdf, projectors);
  }
  if (!bsdfs.is_empty()) {
    BKE_ntree_update_without_main(*localtree);
  }
}

static void inject_eevee_cutout_into_principled(bNodeTree *localtree,
                                                bNode *bsdf_node,
                                                Span<DecalProjectorEntry> projectors)
{
  bNodeSocket *in_alpha = bke::node_find_socket(*bsdf_node, SOCK_IN, "Alpha"_ustr);
  if (!in_alpha) {
    return;
  }

  bNode *from_node = nullptr;
  bNodeSocket *from_sock = nullptr;
  for (bNodeLink &link : localtree->links) {
    if (link.tosock == in_alpha) {
      from_node = link.fromnode;
      from_sock = link.fromsock;
      bke::node_remove_link(localtree, link);
      break;
    }
  }

  bool any_added = false;
  for (const DecalProjectorEntry &entry : projectors) {
    if ((entry.params.flags0 & DECAL_FLAG0_ALPHA_CLIP) == 0 ||
        entry.params.size_opacity[3] <= 1e-4f)
    {
      continue;
    }
    bNode *decal_node = bke::node_add_static_node(nullptr, *localtree, SH_NODE_DECAL_EVALUATE);
    if (!decal_node) {
      break;
    }
    decal_node->custom1 = entry.slot_index;
    decal_node->custom2 = int(entry.params.tex_flags);

    auto *storage = MEM_new<ShaderDecalNodeStorage>(__func__);
    storage->slot_index = entry.slot_index;
    storage->slot_index_f = float(entry.slot_index);
    storage->tex_flags = entry.params.tex_flags;
    storage->flags0 = entry.params.flags0;
    storage->is_cutout_only = true;
    storage->base_color_map = entry.base_color_map;
    storage->custom_alpha_map = entry.custom_alpha_map;
    decal_node->storage = storage;

    bNodeSocket *d_in = bke::node_find_socket(*decal_node, SOCK_IN, "Alpha"_ustr);
    bNodeSocket *d_out = bke::node_find_socket(*decal_node, SOCK_OUT, "Alpha"_ustr);
    if (!d_in || !d_out) {
      continue;
    }
    if (from_node && from_sock) {
      bke::node_add_link(*localtree, *from_node, *from_sock, *decal_node, *d_in);
    }
    else {
      copy_socket_default_to_decal_input(in_alpha, d_in);
    }
    from_node = decal_node;
    from_sock = d_out;
    any_added = true;
  }

  if (any_added && from_node && from_sock) {
    bke::node_add_link(*localtree, *from_node, *from_sock, *bsdf_node, *in_alpha);
  }
}

void BKE_decal_inject_eevee_cutout(bNodeTree *localtree, Span<DecalProjectorEntry> projectors)
{
  if (!localtree || projectors.is_empty()) {
    return;
  }

  bNode *output = ntreeShaderOutputNode(localtree, SHD_OUTPUT_EEVEE);
  if (!output) {
    return;
  }

  bNodeSocket *surface_in = bke::node_find_socket(*output, SOCK_IN, "Surface"_ustr);
  if (!surface_in) {
    return;
  }

  Set<bNode *> visited;
  Vector<bNode *> bsdfs;
  for (bNodeLink &link : localtree->links) {
    if (link.tosock == surface_in && link.fromnode) {
      collect_principled_nodes(localtree, link.fromnode, visited, bsdfs, 0);
    }
  }

  for (bNode *bsdf : bsdfs) {
    inject_eevee_cutout_into_principled(localtree, bsdf, projectors);
  }
  if (!bsdfs.is_empty()) {
    BKE_ntree_update_without_main(*localtree);
  }
}

/** \} */

}  // namespace blender
