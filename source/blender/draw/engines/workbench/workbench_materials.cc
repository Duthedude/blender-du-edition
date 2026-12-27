/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup draw_engine
 */

#include "workbench_private.hh"

#include "BLI_ghash.hh"
#include "BLI_hash_c.hh"
#include "BLI_math_color_c.hh"

#include "IMB_colormanagement.hh"

/* get_image */
#include "BKE_image_gpu.hh"
#include "BKE_node_legacy_types.hh"
#include "DNA_material_types.h"
#include "DNA_node_types.h"
#include "ED_uvedit.hh"

#include "BLI_set.hh"
#include "BLI_string.hh"
#include "BLI_vector.hh"

#include <cmath>
#include <unordered_map>

#include "DNA_image_types.h"
#include "DNA_texture_types.h"

#include "BKE_material.hh"
#include "BKE_node.hh"
#include "BKE_node_runtime.hh"

#include "DRW_engine.hh"
/* get_image */

namespace blender::workbench {

Material::Material(blender::Object &ob, bool random)
{
  if (random) {
    uint hash = BLI_ghashutil_strhash_p_murmur(ob.id.name);
    if (ob.id.lib) {
      hash = (hash * 13) ^ BLI_ghashutil_strhash_p_murmur(ob.id.lib->filepath);
    }
    float3 hsv = float3(BLI_hash_int_01(hash), 0.5f, 0.8f);
    hsv_to_rgb_v(hsv, base_color);
    IMB_colormanagement_rec709_to_scene_linear(base_color, base_color);
  }
  else {
    base_color = ob.color;
  }
  packed_data = Material::pack_data(0.0f, 0.4f, ob.color[3]);
}

namespace {

struct ResolvedMaterialColor {
  const blender::bNode *tex_node = nullptr;
  blender::Image *image = nullptr;
  ImageUser *iuser = nullptr;
  float3 color = float3(0.8f);
  float metallic = 0.0f;
  float roughness = 0.5f;
  float alpha = 1.0f;
  bool has_color = false;
  bool has_metallic = false;
  bool has_roughness = false;
  bool has_alpha = false;
};

struct GroupStackEntry {
  blender::bNode *group_node = nullptr;
  blender::bNodeTree *outer_tree = nullptr;
};

static blender::bNodeLink *find_used_input_link(blender::bNodeTree &ntree,
                                                const blender::bNodeSocket &in_sock)
{
  for (blender::bNodeLink &link : ntree.links) {
    if (link.tosock == &in_sock && link.is_used()) {
      return &link;
    }
  }
  return nullptr;
}

static blender::bNode *find_active_material_output(blender::bNodeTree &ntree)
{
  blender::bNode *fallback = nullptr;
  for (blender::bNode &node : ntree.nodes) {
    if (node.type_legacy != SH_NODE_OUTPUT_MATERIAL || node.is_muted()) {
      continue;
    }
    /* Prefer active output targeting All (0) or EEVEE (1) over Cycles-only (2). */
    if ((node.flag & NODE_DO_OUTPUT) && node.custom1 != 2) {
      return &node;
    }
    if (!fallback || ((node.flag & NODE_DO_OUTPUT) && !(fallback->flag & NODE_DO_OUTPUT))) {
      fallback = &node;
    }
  }
  return fallback;
}

static blender::bNode *find_active_group_output(blender::bNodeTree &ntree)
{
  blender::bNode *fallback = nullptr;
  for (blender::bNode &node : ntree.nodes) {
    if (!node.is_group_output() || node.is_muted()) {
      continue;
    }
    if (node.flag & NODE_DO_OUTPUT) {
      return &node;
    }
    if (!fallback) {
      fallback = &node;
    }
  }
  return fallback;
}

static blender::bNodeSocket *find_socket_by_identifier(blender::ListBaseT<blender::bNodeSocket> &list,
                                                     const char *identifier)
{
  for (blender::bNodeSocket &sock : list) {
    if (STREQ(sock.identifier, identifier)) {
      return &sock;
    }
  }
  return nullptr;
}

static bool trace_color_socket(blender::bNodeTree &ntree,
                               blender::bNodeSocket &in_sock,
                               int depth,
                               Vector<GroupStackEntry> &group_stack,
                               Set<const blender::bNode *> &visited,
                               ResolvedMaterialColor &r_out);

static blender::bNodeSocket *first_matching_input(blender::bNode &node, const int type)
{
  for (blender::bNodeSocket &in : node.inputs) {
    if (in.type == type) {
      return &in;
    }
  }
  for (blender::bNodeSocket &in : node.inputs) {
    return &in;
  }
  return nullptr;
}

static bool trace_from_output_socket(blender::bNodeTree &ntree,
                                     blender::bNode &fromnode,
                                     blender::bNodeSocket &fromsock,
                                     int depth,
                                     Vector<GroupStackEntry> &group_stack,
                                     Set<const blender::bNode *> &visited,
                                     ResolvedMaterialColor &r_out)
{
  if (depth > 16 || !visited.add(&fromnode)) {
    return false;
  }

  if (fromnode.is_muted()) {
    if (blender::bNodeSocket *in = first_matching_input(fromnode, fromsock.type)) {
      return trace_color_socket(ntree, *in, depth + 1, group_stack, visited, r_out);
    }
    return false;
  }

  if (fromnode.is_reroute()) {
    if (blender::bNodeSocket *in = first_matching_input(fromnode, fromsock.type)) {
      return trace_color_socket(ntree, *in, depth + 1, group_stack, visited, r_out);
    }
    return false;
  }

  if (fromnode.is_group_input() && !group_stack.is_empty()) {
    GroupStackEntry outer = group_stack.pop_last();
    if (blender::bNodeSocket *outer_in = find_socket_by_identifier(outer.group_node->inputs,
                                                                   fromsock.identifier))
    {
      bool ok = trace_color_socket(
          *outer.outer_tree, *outer_in, depth + 1, group_stack, visited, r_out);
      group_stack.append(outer);
      return ok;
    }
    group_stack.append(outer);
    return false;
  }

  if (fromnode.is_group() && fromnode.id != nullptr) {
    blender::bNodeTree *group_tree = reinterpret_cast<blender::bNodeTree *>(fromnode.id);
    if (blender::bNode *gout = find_active_group_output(*group_tree)) {
      if (blender::bNodeSocket *gout_in = find_socket_by_identifier(gout->inputs,
                                                                    fromsock.identifier))
      {
        group_stack.append({&fromnode, &ntree});
        bool ok = trace_color_socket(
            *group_tree, *gout_in, depth + 1, group_stack, visited, r_out);
        group_stack.pop_last();
        return ok;
      }
    }
    return false;
  }

  switch (fromnode.type_legacy) {
    case SH_NODE_TEX_IMAGE: {
      if (fromnode.id != nullptr && fromnode.storage != nullptr) {
        r_out.tex_node = &fromnode;
        r_out.image = reinterpret_cast<blender::Image *>(fromnode.id);
        r_out.iuser = &(static_cast<NodeTexImage *>(fromnode.storage))->iuser;
        return true;
      }
      return false;
    }
    case SH_NODE_RGB: {
      if (fromsock.type == SOCK_RGBA && fromsock.default_value != nullptr) {
        const bNodeSocketValueRGBA *rgba = static_cast<const bNodeSocketValueRGBA *>(
            fromsock.default_value);
        if (!r_out.has_color) {
          r_out.color = float3(rgba->value[0], rgba->value[1], rgba->value[2]);
          r_out.has_color = true;
        }
        return true;
      }
      return false;
    }
    case SH_NODE_MIX: {
      /* For RGBA Mix nodes, inputs A_Color / B_Color share names "A" / "B" (skip Factor). */
      blender::bNodeSocket *fac = bke::node_find_socket(fromnode, SOCK_IN, "Factor"_ustr);
      blender::bNodeSocket *a_col = nullptr;
      blender::bNodeSocket *b_col = nullptr;
      for (blender::bNodeSocket &sock : fromnode.inputs) {
        if (sock.type != SOCK_RGBA) {
          continue;
        }
        if (STREQ(sock.name, "A")) {
          a_col = &sock;
        }
        else if (STREQ(sock.name, "B")) {
          b_col = &sock;
        }
      }
      bool prefer_b = false;
      if (fac && !find_used_input_link(ntree, *fac) && fac->type == SOCK_FLOAT &&
          fac->default_value != nullptr)
      {
        const float fac_val = static_cast<const bNodeSocketValueFloat *>(fac->default_value)->value;
        if (fac_val <= 0.0f && a_col) {
          return trace_color_socket(ntree, *a_col, depth + 1, group_stack, visited, r_out);
        }
        if (fac_val >= 1.0f && b_col) {
          return trace_color_socket(ntree, *b_col, depth + 1, group_stack, visited, r_out);
        }
        prefer_b = fac_val > 0.5f;
      }
      blender::bNodeSocket *first = prefer_b ? b_col : a_col;
      blender::bNodeSocket *second = prefer_b ? a_col : b_col;
      if (first && trace_color_socket(ntree, *first, depth + 1, group_stack, visited, r_out) &&
          r_out.image)
      {
        return true;
      }
      if (second && trace_color_socket(ntree, *second, depth + 1, group_stack, visited, r_out) &&
          r_out.image)
      {
        return true;
      }
      return r_out.has_color;
    }
    case SH_NODE_MIX_RGB_LEGACY: {
      blender::bNodeSocket *c1 = bke::node_find_socket(fromnode, SOCK_IN, "Color1"_ustr);
      blender::bNodeSocket *c2 = bke::node_find_socket(fromnode, SOCK_IN, "Color2"_ustr);
      if (c1 && trace_color_socket(ntree, *c1, depth + 1, group_stack, visited, r_out) &&
          r_out.image)
      {
        return true;
      }
      if (c2 && trace_color_socket(ntree, *c2, depth + 1, group_stack, visited, r_out) &&
          r_out.image)
      {
        return true;
      }
      return r_out.has_color;
    }
    case SH_NODE_HUE_SAT:
    case SH_NODE_GAMMA:
    case SH_NODE_BRIGHTCONTRAST:
    case SH_NODE_INVERT:
    case SH_NODE_CURVE_RGB:
    case SH_NODE_RGBTOBW:
    case SH_NODE_CLAMP: {
      blender::bNodeSocket *col = bke::node_find_socket(fromnode, SOCK_IN, "Color"_ustr);
      if (!col) {
        for (blender::bNodeSocket &sock : fromnode.inputs) {
          if (sock.type == SOCK_RGBA) {
            col = &sock;
            break;
          }
        }
      }
      if (col) {
        return trace_color_socket(ntree, *col, depth + 1, group_stack, visited, r_out);
      }
      return false;
    }
    default:
      return false;
  }
}

static bool trace_color_socket(blender::bNodeTree &ntree,
                               blender::bNodeSocket &in_sock,
                               int depth,
                               Vector<GroupStackEntry> &group_stack,
                               Set<const blender::bNode *> &visited,
                               ResolvedMaterialColor &r_out)
{
  if (blender::bNodeLink *link = find_used_input_link(ntree, in_sock)) {
    if (link->fromnode && link->fromsock) {
      if (trace_from_output_socket(
              ntree, *link->fromnode, *link->fromsock, depth, group_stack, visited, r_out))
      {
        return true;
      }
    }
  }
  else if (in_sock.type == SOCK_RGBA && in_sock.default_value != nullptr && !r_out.has_color) {
    const bNodeSocketValueRGBA *rgba = static_cast<const bNodeSocketValueRGBA *>(
        in_sock.default_value);
    r_out.color = float3(rgba->value[0], rgba->value[1], rgba->value[2]);
    r_out.has_color = true;
    return true;
  }
  return false;
}

static blender::bNodeSocket *find_shader_base_color_input(blender::bNode &shader_node)
{
  if (blender::bNodeSocket *s = bke::node_find_socket(shader_node, SOCK_IN, "Base Color"_ustr)) {
    return s;
  }
  if (blender::bNodeSocket *s = bke::node_find_socket(shader_node, SOCK_IN, "Color"_ustr)) {
    return s;
  }
  return bke::node_find_socket(shader_node, SOCK_IN, "Tint"_ustr);
}

static void read_unlinked_scalar(blender::bNodeTree &ntree,
                                 blender::bNode &node,
                                 UString socket_id,
                                 float &r_val,
                                 bool &r_has)
{
  if (blender::bNodeSocket *sock = bke::node_find_socket(node, SOCK_IN, socket_id)) {
    if (!find_used_input_link(ntree, *sock) && sock->type == SOCK_FLOAT &&
        sock->default_value != nullptr)
    {
      r_val = static_cast<const bNodeSocketValueFloat *>(sock->default_value)->value;
      r_has = true;
    }
  }
}

static bool trace_shader_socket(blender::bNodeTree &ntree,
                                blender::bNodeSocket &in_sock,
                                int depth,
                                Vector<GroupStackEntry> &group_stack,
                                Set<const blender::bNode *> &visited,
                                ResolvedMaterialColor &r_out);

static bool trace_shader_output(blender::bNodeTree &ntree,
                                blender::bNode &fromnode,
                                blender::bNodeSocket &fromsock,
                                int depth,
                                Vector<GroupStackEntry> &group_stack,
                                Set<const blender::bNode *> &visited,
                                ResolvedMaterialColor &r_out)
{
  if (depth > 16 || !visited.add(&fromnode)) {
    return false;
  }

  if (fromnode.is_muted()) {
    if (blender::bNodeSocket *in = first_matching_input(fromnode, fromsock.type)) {
      return trace_shader_socket(ntree, *in, depth + 1, group_stack, visited, r_out);
    }
    return false;
  }

  if (fromnode.is_reroute()) {
    if (blender::bNodeSocket *in = first_matching_input(fromnode, fromsock.type)) {
      return trace_shader_socket(ntree, *in, depth + 1, group_stack, visited, r_out);
    }
    return false;
  }

  if (fromnode.is_group_input() && !group_stack.is_empty()) {
    GroupStackEntry outer = group_stack.pop_last();
    if (blender::bNodeSocket *outer_in = find_socket_by_identifier(outer.group_node->inputs,
                                                                   fromsock.identifier))
    {
      bool ok = trace_shader_socket(
          *outer.outer_tree, *outer_in, depth + 1, group_stack, visited, r_out);
      group_stack.append(outer);
      return ok;
    }
    group_stack.append(outer);
    return false;
  }

  if (fromnode.is_group() && fromnode.id != nullptr) {
    blender::bNodeTree *group_tree = reinterpret_cast<blender::bNodeTree *>(fromnode.id);
    if (blender::bNode *gout = find_active_group_output(*group_tree)) {
      if (blender::bNodeSocket *gout_in = find_socket_by_identifier(gout->inputs,
                                                                    fromsock.identifier))
      {
        group_stack.append({&fromnode, &ntree});
        if (trace_shader_socket(*group_tree, *gout_in, depth + 1, group_stack, visited, r_out) &&
            (r_out.image || r_out.has_color))
        {
          group_stack.pop_last();
          return true;
        }
        group_stack.pop_last();
      }
    }
    /* Also check common color sockets directly exposed on the ShaderNodeGroup wrapper. */
    for (const char *name : {"Base Color", "Diffuse", "Albedo", "Color", "Color Map"}) {
      for (blender::bNodeSocket &sock : fromnode.inputs) {
        if (sock.type == SOCK_RGBA && STREQ(sock.name, name)) {
          if (trace_color_socket(ntree, sock, depth + 1, group_stack, visited, r_out) &&
              r_out.image)
          {
            return true;
          }
        }
      }
    }
    return r_out.has_color;
  }

  if (ELEM(fromnode.type_legacy, SH_NODE_MIX_SHADER, SH_NODE_ADD_SHADER)) {
    blender::bNodeSocket *s1 = nullptr;
    blender::bNodeSocket *s2 = nullptr;
    for (blender::bNodeSocket &sock : fromnode.inputs) {
      if (sock.type != SOCK_SHADER) {
        continue;
      }
      if (!s1) {
        s1 = &sock;
      }
      else {
        s2 = &sock;
        break;
      }
    }
    if (s1 && trace_shader_socket(ntree, *s1, depth + 1, group_stack, visited, r_out) &&
        r_out.image)
    {
      return true;
    }
    if (s2 && trace_shader_socket(ntree, *s2, depth + 1, group_stack, visited, r_out) &&
        r_out.image)
    {
      return true;
    }
    return r_out.has_color;
  }

  if (fromnode.type_legacy == SH_NODE_BSDF_TRANSPARENT) {
    return false;
  }

  if (blender::bNodeSocket *col_in = find_shader_base_color_input(fromnode)) {
    read_unlinked_scalar(ntree, fromnode, "Metallic"_ustr, r_out.metallic, r_out.has_metallic);
    read_unlinked_scalar(ntree, fromnode, "Roughness"_ustr, r_out.roughness, r_out.has_roughness);
    float alpha_val = 1.0f;
    bool has_alpha = false;
    read_unlinked_scalar(ntree, fromnode, "Alpha"_ustr, alpha_val, has_alpha);
    if (has_alpha && alpha_val < 0.999f) {
      r_out.alpha = alpha_val;
      r_out.has_alpha = true;
    }
    trace_color_socket(ntree, *col_in, depth + 1, group_stack, visited, r_out);
    return r_out.image != nullptr || r_out.has_color;
  }

  return false;
}

static bool trace_shader_socket(blender::bNodeTree &ntree,
                                blender::bNodeSocket &in_sock,
                                int depth,
                                Vector<GroupStackEntry> &group_stack,
                                Set<const blender::bNode *> &visited,
                                ResolvedMaterialColor &r_out)
{
  if (blender::bNodeLink *link = find_used_input_link(ntree, in_sock)) {
    if (link->fromnode && link->fromsock) {
      return trace_shader_output(
          ntree, *link->fromnode, *link->fromsock, depth, group_stack, visited, r_out);
    }
  }
  return false;
}

static ResolvedMaterialColor resolve_material_base_color(blender::Material &mat)
{
  ResolvedMaterialColor out;
  blender::bNodeTree *ntree = mat.nodetree;
  if (ntree == nullptr) {
    return out;
  }
  blender::bNode *output = find_active_material_output(*ntree);
  if (output == nullptr) {
    return out;
  }
  blender::bNodeSocket *surface = bke::node_find_socket(*output, SOCK_IN, "Surface"_ustr);
  if (surface == nullptr) {
    return out;
  }
  Vector<GroupStackEntry> group_stack;
  Set<const blender::bNode *> visited;
  trace_shader_socket(*ntree, *surface, 0, group_stack, visited, out);
  return out;
}

struct ResolvedAlphaClip {
  const blender::bNode *tex_node = nullptr;
  blender::Image *image = nullptr;
  ImageUser *iuser = nullptr;
  float threshold = 0.5f;
  float4 uv_transform = float4(1.0f, 1.0f, 0.0f, 0.0f);
  uint8_t channel = 3; /* 0=R, 1=G, 2=B, 3=A, 4=Luma */
  bool channel_set = false;
  bool invert = false;
  bool valid = false;
};

static std::unordered_map<const blender::Material *, ResolvedAlphaClip> g_alpha_clip_cache;

static bool read_socket_default_float(const blender::bNodeSocket &sock, float &r_val)
{
  if (sock.type == SOCK_FLOAT && sock.default_value != nullptr) {
    r_val = static_cast<const bNodeSocketValueFloat *>(sock.default_value)->value;
    return true;
  }
  return false;
}

static float4 extract_mapping_uv_transform(blender::bNodeTree &ntree, const blender::bNode &tex_node)
{
  const blender::bNodeSocket *vec_in = bke::node_find_socket(tex_node, SOCK_IN, "Vector"_ustr);
  if (!vec_in) {
    return float4(1.0f, 1.0f, 0.0f, 0.0f);
  }
  const blender::bNodeSocket *cur = vec_in;
  for (int step = 0; step < 8 && cur != nullptr; step++) {
    blender::bNodeLink *link = find_used_input_link(ntree, *cur);
    if (!link || !link->fromnode) {
      break;
    }
    const blender::bNode &from = *link->fromnode;
    if (from.is_reroute() || from.is_muted()) {
      cur = first_matching_input(const_cast<blender::bNode &>(from), SOCK_VECTOR);
      continue;
    }
    if (from.type_legacy == SH_NODE_MAPPING) {
      float3 loc(0.0f);
      float3 scale(1.0f);
      if (const blender::bNodeSocket *loc_s = bke::node_find_socket(from, SOCK_IN, "Location"_ustr))
      {
        if (!find_used_input_link(ntree, *loc_s) && loc_s->type == SOCK_VECTOR &&
            loc_s->default_value != nullptr)
        {
          const float *v = static_cast<const bNodeSocketValueVector *>(loc_s->default_value)->value;
          loc = float3(v[0], v[1], v[2]);
        }
      }
      if (const blender::bNodeSocket *scale_s = bke::node_find_socket(from, SOCK_IN, "Scale"_ustr))
      {
        if (!find_used_input_link(ntree, *scale_s) && scale_s->type == SOCK_VECTOR &&
            scale_s->default_value != nullptr)
        {
          const float *v =
              static_cast<const bNodeSocketValueVector *>(scale_s->default_value)->value;
          scale = float3(v[0], v[1], v[2]);
        }
      }
      if (from.custom1 == TEXMAP_TYPE_TEXTURE) {
        const float sx = (std::fabs(scale.x) > 1e-6f) ? (1.0f / scale.x) : 1.0f;
        const float sy = (std::fabs(scale.y) > 1e-6f) ? (1.0f / scale.y) : 1.0f;
        return float4(sx, sy, -loc.x * sx, -loc.y * sy);
      }
      if (from.custom1 == TEXMAP_TYPE_VECTOR) {
        return float4(scale.x, scale.y, 0.0f, 0.0f);
      }
      /* TEXMAP_TYPE_POINT (default). */
      return float4(scale.x, scale.y, loc.x, loc.y);
    }
    break;
  }
  return float4(1.0f, 1.0f, 0.0f, 0.0f);
}

static bool trace_alpha_socket(blender::bNodeTree &ntree,
                               blender::bNodeSocket &in_sock,
                               int depth,
                               Vector<GroupStackEntry> &group_stack,
                               Set<const blender::bNode *> &visited,
                               ResolvedAlphaClip &r_out);

static bool trace_alpha_output(blender::bNodeTree &ntree,
                               blender::bNode &fromnode,
                               blender::bNodeSocket &fromsock,
                               int depth,
                               Vector<GroupStackEntry> &group_stack,
                               Set<const blender::bNode *> &visited,
                               ResolvedAlphaClip &r_out)
{
  if (depth > 16 || !visited.add(&fromnode)) {
    return false;
  }

  if (fromnode.is_muted() || fromnode.is_reroute()) {
    if (blender::bNodeSocket *in = first_matching_input(fromnode, fromsock.type)) {
      return trace_alpha_socket(ntree, *in, depth + 1, group_stack, visited, r_out);
    }
    return false;
  }

  if (fromnode.is_group_input() && !group_stack.is_empty()) {
    GroupStackEntry outer = group_stack.pop_last();
    if (blender::bNodeSocket *outer_in = find_socket_by_identifier(outer.group_node->inputs,
                                                                   fromsock.identifier))
    {
      bool ok = trace_alpha_socket(
          *outer.outer_tree, *outer_in, depth + 1, group_stack, visited, r_out);
      group_stack.append(outer);
      return ok;
    }
    group_stack.append(outer);
    return false;
  }

  if (fromnode.is_group() && fromnode.id != nullptr) {
    blender::bNodeTree *group_tree = reinterpret_cast<blender::bNodeTree *>(fromnode.id);
    if (blender::bNode *gout = find_active_group_output(*group_tree)) {
      if (blender::bNodeSocket *gout_in = find_socket_by_identifier(gout->inputs,
                                                                    fromsock.identifier))
      {
        group_stack.append({&fromnode, &ntree});
        bool ok = trace_alpha_socket(
            *group_tree, *gout_in, depth + 1, group_stack, visited, r_out);
        group_stack.pop_last();
        return ok;
      }
    }
    return false;
  }

  switch (fromnode.type_legacy) {
    case SH_NODE_TEX_IMAGE: {
      if (fromnode.id != nullptr && fromnode.storage != nullptr) {
        r_out.tex_node = &fromnode;
        r_out.image = reinterpret_cast<blender::Image *>(fromnode.id);
        r_out.iuser = &(static_cast<NodeTexImage *>(fromnode.storage))->iuser;
        r_out.uv_transform = extract_mapping_uv_transform(ntree, fromnode);
        if (STREQ(fromsock.name, "Alpha")) {
          r_out.channel = 3;
          r_out.channel_set = true;
        }
        else if (!r_out.channel_set) {
          r_out.channel = 4; /* Luma from RGB Color output. */
          r_out.channel_set = true;
        }
        r_out.valid = true;
        return true;
      }
      return false;
    }
    case SH_NODE_SEPARATE_COLOR:
    case SH_NODE_SEPRGB_LEGACY: {
      if (!r_out.channel_set) {
        if (STREQ(fromsock.name, "Red") || STREQ(fromsock.name, "R")) {
          r_out.channel = 0;
          r_out.channel_set = true;
        }
        else if (STREQ(fromsock.name, "Green") || STREQ(fromsock.name, "G")) {
          r_out.channel = 1;
          r_out.channel_set = true;
        }
        else if (STREQ(fromsock.name, "Blue") || STREQ(fromsock.name, "B")) {
          r_out.channel = 2;
          r_out.channel_set = true;
        }
      }
      blender::bNodeSocket *in_col = bke::node_find_socket(fromnode, SOCK_IN, "Color"_ustr);
      if (!in_col) {
        in_col = bke::node_find_socket(fromnode, SOCK_IN, "Image"_ustr);
      }
      if (in_col) {
        return trace_alpha_socket(ntree, *in_col, depth + 1, group_stack, visited, r_out);
      }
      return false;
    }
    case SH_NODE_INVERT: {
      float fac = 1.0f;
      if (blender::bNodeSocket *fac_s = bke::node_find_socket(fromnode, SOCK_IN, "Fac"_ustr)) {
        if (!find_used_input_link(ntree, *fac_s)) {
          read_socket_default_float(*fac_s, fac);
        }
      }
      if (fac > 0.5f) {
        r_out.invert = !r_out.invert;
      }
      if (blender::bNodeSocket *col = bke::node_find_socket(fromnode, SOCK_IN, "Color"_ustr)) {
        return trace_alpha_socket(ntree, *col, depth + 1, group_stack, visited, r_out);
      }
      return false;
    }
    case SH_NODE_MATH: {
      blender::bNodeSocket *s0 = nullptr;
      blender::bNodeSocket *s1 = nullptr;
      for (blender::bNodeSocket &sock : fromnode.inputs) {
        if (sock.type != SOCK_FLOAT) {
          continue;
        }
        if (!s0) {
          s0 = &sock;
        }
        else {
          s1 = &sock;
          break;
        }
      }
      if (!s0) {
        return false;
      }
      const bool l0 = find_used_input_link(ntree, *s0) != nullptr;
      const bool l1 = (s1 != nullptr) && (find_used_input_link(ntree, *s1) != nullptr);
      float v0 = 0.5f;
      float v1 = 0.5f;
      read_socket_default_float(*s0, v0);
      if (s1) {
        read_socket_default_float(*s1, v1);
      }

      switch (fromnode.custom1) {
        case NODE_MATH_GREATER_THAN: {
          if (l0 && !l1) {
            const float t = clamp_f(v1, 0.001f, 0.999f);
            r_out.threshold = r_out.invert ? (1.0f - t) : t;
            return trace_alpha_socket(ntree, *s0, depth + 1, group_stack, visited, r_out);
          }
          if (!l0 && l1) {
            /* v0 > tex  <=>  tex < v0 */
            r_out.invert = !r_out.invert;
            const float t = clamp_f(v0, 0.001f, 0.999f);
            r_out.threshold = r_out.invert ? (1.0f - t) : t;
            return trace_alpha_socket(ntree, *s1, depth + 1, group_stack, visited, r_out);
          }
          break;
        }
        case NODE_MATH_LESS_THAN: {
          if (l0 && !l1) {
            /* tex < v1 */
            r_out.invert = !r_out.invert;
            const float t = clamp_f(v1, 0.001f, 0.999f);
            r_out.threshold = r_out.invert ? (1.0f - t) : t;
            return trace_alpha_socket(ntree, *s0, depth + 1, group_stack, visited, r_out);
          }
          if (!l0 && l1) {
            /* v0 < tex  <=>  tex > v0 */
            const float t = clamp_f(v0, 0.001f, 0.999f);
            r_out.threshold = r_out.invert ? (1.0f - t) : t;
            return trace_alpha_socket(ntree, *s1, depth + 1, group_stack, visited, r_out);
          }
          break;
        }
        case NODE_MATH_SUBTRACT: {
          if (!l0 && l1 && std::fabs(v0 - 1.0f) < 0.05f) {
            r_out.invert = !r_out.invert;
            return trace_alpha_socket(ntree, *s1, depth + 1, group_stack, visited, r_out);
          }
          break;
        }
        case NODE_MATH_MULTIPLY: {
          const float scale = (l0 && !l1) ? v1 : ((!l0 && l1) ? v0 : 1.0f);
          if ((l0 != l1) && scale > 1e-4f) {
            const float target = r_out.invert ? (1.0f - r_out.threshold) : r_out.threshold;
            const float x_thresh = clamp_f(target / scale, 0.001f, 0.999f);
            r_out.threshold = r_out.invert ? (1.0f - x_thresh) : x_thresh;
            return trace_alpha_socket(
                ntree, l0 ? *s0 : *s1, depth + 1, group_stack, visited, r_out);
          }
          break;
        }
        case NODE_MATH_ROUND: {
          r_out.threshold = 0.5f;
          return trace_alpha_socket(ntree, *s0, depth + 1, group_stack, visited, r_out);
        }
        default:
          break;
      }
      if (l0 && trace_alpha_socket(ntree, *s0, depth + 1, group_stack, visited, r_out)) {
        return true;
      }
      if (l1 && trace_alpha_socket(ntree, *s1, depth + 1, group_stack, visited, r_out)) {
        return true;
      }
      return false;
    }
    case SH_NODE_MAP_RANGE: {
      blender::bNodeSocket *val_s = bke::node_find_socket(fromnode, SOCK_IN, "Value"_ustr);
      if (!val_s) {
        return false;
      }
      float a0 = 0.0f, a1 = 1.0f, b0 = 0.0f, b1 = 1.0f;
      if (blender::bNodeSocket *s = bke::node_find_socket(fromnode, SOCK_IN, "From Min"_ustr)) {
        read_socket_default_float(*s, a0);
      }
      if (blender::bNodeSocket *s = bke::node_find_socket(fromnode, SOCK_IN, "From Max"_ustr)) {
        read_socket_default_float(*s, a1);
      }
      if (blender::bNodeSocket *s = bke::node_find_socket(fromnode, SOCK_IN, "To Min"_ustr)) {
        read_socket_default_float(*s, b0);
      }
      if (blender::bNodeSocket *s = bke::node_find_socket(fromnode, SOCK_IN, "To Max"_ustr)) {
        read_socket_default_float(*s, b1);
      }
      if (std::fabs(b1 - b0) > 1e-5f && std::fabs(a1 - a0) > 1e-5f) {
        const float target = r_out.invert ? (1.0f - r_out.threshold) : r_out.threshold;
        const float t = (target - b0) / (b1 - b0);
        const float x_thresh = clamp_f(a0 + t * (a1 - a0), 0.001f, 0.999f);
        if ((a1 - a0) * (b1 - b0) < 0.0f) {
          r_out.invert = !r_out.invert;
        }
        r_out.threshold = r_out.invert ? (1.0f - x_thresh) : x_thresh;
      }
      return trace_alpha_socket(ntree, *val_s, depth + 1, group_stack, visited, r_out);
    }
    case SH_NODE_VALTORGB: {
      if (fromnode.storage != nullptr) {
        const ColorBand *coba = static_cast<const ColorBand *>(fromnode.storage);
        if (coba->tot >= 2) {
          const CBData &first = coba->data[0];
          const CBData &last = coba->data[coba->tot - 1];
          const float lum0 = 0.2126f * first.r + 0.7152f * first.g + 0.0722f * first.b;
          const float lum1 = 0.2126f * last.r + 0.7152f * last.g + 0.0722f * last.b;
          if (lum0 > lum1 + 0.05f) {
            r_out.invert = !r_out.invert;
          }
        }
      }
      if (blender::bNodeSocket *fac = bke::node_find_socket(fromnode, SOCK_IN, "Fac"_ustr)) {
        return trace_alpha_socket(ntree, *fac, depth + 1, group_stack, visited, r_out);
      }
      return false;
    }
    case SH_NODE_CLAMP:
    case SH_NODE_CURVE_FLOAT: {
      if (blender::bNodeSocket *val = bke::node_find_socket(fromnode, SOCK_IN, "Value"_ustr)) {
        return trace_alpha_socket(ntree, *val, depth + 1, group_stack, visited, r_out);
      }
      return false;
    }
    case SH_NODE_CURVE_RGB:
    case SH_NODE_RGBTOBW:
    case SH_NODE_GAMMA:
    case SH_NODE_BRIGHTCONTRAST:
    case SH_NODE_HUE_SAT: {
      if (blender::bNodeSocket *col = bke::node_find_socket(fromnode, SOCK_IN, "Color"_ustr)) {
        return trace_alpha_socket(ntree, *col, depth + 1, group_stack, visited, r_out);
      }
      return false;
    }
    case SH_NODE_MIX: {
      for (blender::bNodeSocket &sock : fromnode.inputs) {
        if (find_used_input_link(ntree, sock)) {
          if (trace_alpha_socket(ntree, sock, depth + 1, group_stack, visited, r_out)) {
            return true;
          }
        }
      }
      return false;
    }
    default:
      return false;
  }
}

static bool trace_alpha_socket(blender::bNodeTree &ntree,
                               blender::bNodeSocket &in_sock,
                               int depth,
                               Vector<GroupStackEntry> &group_stack,
                               Set<const blender::bNode *> &visited,
                               ResolvedAlphaClip &r_out)
{
  if (blender::bNodeLink *link = find_used_input_link(ntree, in_sock)) {
    if (link->fromnode && link->fromsock) {
      return trace_alpha_output(
          ntree, *link->fromnode, *link->fromsock, depth, group_stack, visited, r_out);
    }
  }
  return false;
}

static bool is_transparent_shader_socket(blender::bNodeTree &ntree,
                                         blender::bNodeSocket &in_sock,
                                         int depth = 0)
{
  if (depth > 8) {
    return false;
  }
  blender::bNodeLink *link = find_used_input_link(ntree, in_sock);
  if (!link || !link->fromnode) {
    return false;
  }
  blender::bNode &from = *link->fromnode;
  if (from.is_reroute() || from.is_muted()) {
    if (blender::bNodeSocket *in = first_matching_input(from, SOCK_SHADER)) {
      return is_transparent_shader_socket(ntree, *in, depth + 1);
    }
    return false;
  }
  return from.type_legacy == SH_NODE_BSDF_TRANSPARENT;
}

static bool trace_shader_alpha_clip_socket(blender::bNodeTree &ntree,
                                           blender::bNodeSocket &in_sock,
                                           int depth,
                                           Vector<GroupStackEntry> &group_stack,
                                           Set<const blender::bNode *> &visited,
                                           ResolvedAlphaClip &r_out);

static bool trace_shader_alpha_clip_output(blender::bNodeTree &ntree,
                                           blender::bNode &fromnode,
                                           blender::bNodeSocket &fromsock,
                                           int depth,
                                           Vector<GroupStackEntry> &group_stack,
                                           Set<const blender::bNode *> &visited,
                                           ResolvedAlphaClip &r_out)
{
  if (depth > 16 || !visited.add(&fromnode)) {
    return false;
  }

  if (fromnode.is_muted() || fromnode.is_reroute()) {
    if (blender::bNodeSocket *in = first_matching_input(fromnode, fromsock.type)) {
      return trace_shader_alpha_clip_socket(ntree, *in, depth + 1, group_stack, visited, r_out);
    }
    return false;
  }

  if (fromnode.is_group_input() && !group_stack.is_empty()) {
    GroupStackEntry outer = group_stack.pop_last();
    if (blender::bNodeSocket *outer_in = find_socket_by_identifier(outer.group_node->inputs,
                                                                   fromsock.identifier))
    {
      bool ok = trace_shader_alpha_clip_socket(
          *outer.outer_tree, *outer_in, depth + 1, group_stack, visited, r_out);
      group_stack.append(outer);
      return ok;
    }
    group_stack.append(outer);
    return false;
  }

  if (fromnode.is_group() && fromnode.id != nullptr) {
    blender::bNodeTree *group_tree = reinterpret_cast<blender::bNodeTree *>(fromnode.id);
    if (blender::bNode *gout = find_active_group_output(*group_tree)) {
      if (blender::bNodeSocket *gout_in = find_socket_by_identifier(gout->inputs,
                                                                    fromsock.identifier))
      {
        group_stack.append({&fromnode, &ntree});
        bool ok = trace_shader_alpha_clip_socket(
            *group_tree, *gout_in, depth + 1, group_stack, visited, r_out);
        group_stack.pop_last();
        if (ok) {
          return true;
        }
      }
    }
    return false;
  }

  if (fromnode.type_legacy == SH_NODE_MIX_SHADER) {
    blender::bNodeSocket *fac = bke::node_find_socket(fromnode, SOCK_IN, "Fac"_ustr);
    blender::bNodeSocket *s1 = nullptr;
    blender::bNodeSocket *s2 = nullptr;
    for (blender::bNodeSocket &sock : fromnode.inputs) {
      if (sock.type != SOCK_SHADER) {
        continue;
      }
      if (!s1) {
        s1 = &sock;
      }
      else {
        s2 = &sock;
        break;
      }
    }
    const bool s1_transp = s1 && is_transparent_shader_socket(ntree, *s1);
    const bool s2_transp = s2 && is_transparent_shader_socket(ntree, *s2);
    if (fac && (s1_transp != s2_transp) && find_used_input_link(ntree, *fac) != nullptr) {
      ResolvedAlphaClip cand;
      cand.threshold = 0.5f;
      cand.invert = s2_transp;
      Set<const blender::bNode *> alpha_visited;
      if (trace_alpha_socket(ntree, *fac, depth + 1, group_stack, alpha_visited, cand) &&
          cand.valid)
      {
        r_out = cand;
        return true;
      }
    }
    if (s1 && !s1_transp &&
        trace_shader_alpha_clip_socket(ntree, *s1, depth + 1, group_stack, visited, r_out))
    {
      return true;
    }
    if (s2 && !s2_transp &&
        trace_shader_alpha_clip_socket(ntree, *s2, depth + 1, group_stack, visited, r_out))
    {
      return true;
    }
    return false;
  }

  if (fromnode.type_legacy == SH_NODE_ADD_SHADER) {
    for (blender::bNodeSocket &sock : fromnode.inputs) {
      if (sock.type == SOCK_SHADER &&
          trace_shader_alpha_clip_socket(ntree, sock, depth + 1, group_stack, visited, r_out))
      {
        return true;
      }
    }
    return false;
  }

  if (blender::bNodeSocket *alpha_in = bke::node_find_socket(fromnode, SOCK_IN, "Alpha"_ustr)) {
    if (alpha_in->type == SOCK_FLOAT && find_used_input_link(ntree, *alpha_in) != nullptr) {
      ResolvedAlphaClip cand;
      cand.threshold = 0.5f;
      cand.invert = false;
      Set<const blender::bNode *> alpha_visited;
      if (trace_alpha_socket(ntree, *alpha_in, depth + 1, group_stack, alpha_visited, cand) &&
          cand.valid)
      {
        r_out = cand;
        return true;
      }
    }
  }

  return false;
}

static bool trace_shader_alpha_clip_socket(blender::bNodeTree &ntree,
                                           blender::bNodeSocket &in_sock,
                                           int depth,
                                           Vector<GroupStackEntry> &group_stack,
                                           Set<const blender::bNode *> &visited,
                                           ResolvedAlphaClip &r_out)
{
  if (blender::bNodeLink *link = find_used_input_link(ntree, in_sock)) {
    if (link->fromnode && link->fromsock) {
      return trace_shader_alpha_clip_output(
          ntree, *link->fromnode, *link->fromsock, depth, group_stack, visited, r_out);
    }
  }
  return false;
}

static ResolvedAlphaClip resolve_material_alpha_clip_cached(blender::Material *mat)
{
  if (mat == nullptr || mat->nodetree == nullptr) {
    return ResolvedAlphaClip{};
  }
  auto it = g_alpha_clip_cache.find(mat);
  if (it != g_alpha_clip_cache.end()) {
    return it->second;
  }
  ResolvedAlphaClip out;
  blender::bNodeTree *ntree = mat->nodetree;
  if (blender::bNode *output = find_active_material_output(*ntree)) {
    if (blender::bNodeSocket *surface = bke::node_find_socket(*output, SOCK_IN, "Surface"_ustr)) {
      Vector<GroupStackEntry> group_stack;
      Set<const blender::bNode *> visited;
      trace_shader_alpha_clip_socket(*ntree, *surface, 0, group_stack, visited, out);
    }
  }
  g_alpha_clip_cache.emplace(mat, out);
  return out;
}

static GPUSamplerState sampler_state_from_node(const blender::bNode *node)
{
  GPUSamplerState state = GPUSamplerState::default_sampler();
  if (!node) {
    return state;
  }
  switch (node->type_legacy) {
    case SH_NODE_TEX_IMAGE: {
      const NodeTexImage *storage = static_cast<const NodeTexImage *>(node->storage);
      const bool use_filter = (storage->interpolation != SHD_INTERP_CLOSEST);
      state.set_filtering_flag_from_test(GPU_SAMPLER_FILTERING_LINEAR, use_filter);
      switch (storage->extension) {
        case SHD_IMAGE_EXTENSION_EXTEND:
        default:
          state.extend_x = GPU_SAMPLER_EXTEND_MODE_EXTEND;
          state.extend_yz = GPU_SAMPLER_EXTEND_MODE_EXTEND;
          break;
        case SHD_IMAGE_EXTENSION_REPEAT:
          state.extend_x = GPU_SAMPLER_EXTEND_MODE_REPEAT;
          state.extend_yz = GPU_SAMPLER_EXTEND_MODE_REPEAT;
          break;
        case SHD_IMAGE_EXTENSION_MIRROR:
          state.extend_x = GPU_SAMPLER_EXTEND_MODE_MIRRORED_REPEAT;
          state.extend_yz = GPU_SAMPLER_EXTEND_MODE_MIRRORED_REPEAT;
          break;
        case SHD_IMAGE_EXTENSION_CLIP:
          state.extend_x = GPU_SAMPLER_EXTEND_MODE_CLAMP_TO_BORDER;
          state.extend_yz = GPU_SAMPLER_EXTEND_MODE_CLAMP_TO_BORDER;
          break;
      }
      break;
    }
    case SH_NODE_TEX_ENVIRONMENT: {
      const NodeTexEnvironment *storage = static_cast<const NodeTexEnvironment *>(node->storage);
      const bool use_filter = (storage->interpolation != SHD_INTERP_CLOSEST);
      state.set_filtering_flag_from_test(GPU_SAMPLER_FILTERING_LINEAR, use_filter);
      break;
    }
    default:
      break;
  }
  return state;
}

}  // namespace

void material_alpha_clip_cache_clear()
{
  g_alpha_clip_cache.clear();
}

bool object_has_alpha_clip_material(Object *ob)
{
  if (ob == nullptr || ob->totcol <= 0) {
    return false;
  }
  for (int i = 0; i < ob->totcol; i++) {
    blender::Material *mat = BKE_object_material_get_eval(ob, i + 1);
    if (mat && resolve_material_alpha_clip_cached(mat).valid) {
      return true;
    }
  }
  return false;
}

Material Material::from_preview_material(blender::Material &mat)
{
  ResolvedMaterialColor resolved = resolve_material_base_color(mat);
  Material out(mat);
  if (resolved.has_color) {
    out.base_color = resolved.color;
  }
  const float metallic = resolved.has_metallic ? resolved.metallic : mat.metallic;
  const float roughness = resolved.has_roughness ? resolved.roughness : mat.roughness;
  const float alpha = resolved.has_alpha ? resolved.alpha : mat.a;
  out.packed_data = Material::pack_data(metallic, roughness, alpha);
  return out;
}

MaterialTexture::MaterialTexture(Manager &manager,
                                 Object *ob,
                                 int material_index,
                                 bool apply_base)
    : apply_base_color(apply_base)
{
  blender::Material *mat = BKE_object_material_get_eval(ob, material_index + 1);
  const ResolvedAlphaClip resolved_alpha = resolve_material_alpha_clip_cached(mat);

  const blender::bNode *node = nullptr;
  blender::Image *image = nullptr;
  ImageUser *user = nullptr;

  if (apply_base_color) {
    if (DRW_workbench_is_preview_mode()) {
      if (mat) {
        ResolvedMaterialColor resolved = resolve_material_base_color(*mat);
        if (resolved.tex_node && resolved.image) {
          node = resolved.tex_node;
          image = resolved.image;
          user = resolved.iuser;
        }
      }
      if (!node || !image) {
        ED_object_get_active_image(ob, material_index + 1, &image, &user, &node, nullptr);
        if (image && STRPREFIX(image->colorspace_settings.name, "Non-Color")) {
          image = nullptr;
          node = nullptr;
        }
      }
    }
    else {
      ED_object_get_active_image(ob, material_index + 1, &image, &user, &node, nullptr);
      if (!node || !image) {
        if (mat) {
          ResolvedMaterialColor resolved = resolve_material_base_color(*mat);
          if (resolved.tex_node && resolved.image) {
            node = resolved.tex_node;
            image = resolved.image;
            user = resolved.iuser;
          }
        }
      }
    }
  }

  if (node && image) {
    sampler_state = sampler_state_from_node(node);
    gpu = BKE_image_acquire_gpu_material_texture(image, user, true, false);
    manager.hold_texture(gpu.texture);
    manager.hold_texture(gpu.tile_mapping);
    premultiplied = image->alpha_mode == IMA_ALPHA_PREMUL;
    alpha_cutoff = !ELEM(image->alpha_mode, IMA_ALPHA_IGNORE, IMA_ALPHA_CHANNEL_PACKED);
    alpha_threshold = alpha_cutoff ? 0.1f : -FLT_MAX;
    name = image->id.name;
  }

  if (resolved_alpha.valid && resolved_alpha.image != nullptr) {
    ImageGPUTextures a_gpu = {};
    if (apply_base_color && resolved_alpha.image == image && resolved_alpha.iuser == user &&
        gpu.texture != nullptr)
    {
      a_gpu = gpu;
    }
    else {
      a_gpu = BKE_image_acquire_gpu_material_texture(
          resolved_alpha.image, resolved_alpha.iuser, true, false);
      manager.hold_texture(a_gpu.texture);
      manager.hold_texture(a_gpu.tile_mapping);
    }

    /* Avoid binding a UDIM 2D_ARRAY image to the 2D alphaTexture sampler. */
    const bool separate_udim_mismatch =
        (a_gpu.tile_mapping != nullptr) &&
        (!apply_base_color || a_gpu.texture != gpu.texture ||
         resolved_alpha.uv_transform != float4(1.0f, 1.0f, 0.0f, 0.0f));
    if (a_gpu.texture != nullptr && !separate_udim_mismatch) {
      alpha_gpu = a_gpu;
      alpha_sampler_state = sampler_state_from_node(resolved_alpha.tex_node);
      alpha_cutoff = true;
      alpha_threshold = resolved_alpha.threshold;
      alpha_uv_transform = resolved_alpha.uv_transform;
      alpha_channel = resolved_alpha.channel;
      alpha_invert = resolved_alpha.invert;
      if (name == nullptr) {
        name = resolved_alpha.image->id.name;
      }
    }
  }
}

MaterialTexture::MaterialTexture(Manager &manager,
                                 blender::Image *image,
                                 ImageUser *user /* = nullptr */)
{
  gpu = BKE_image_acquire_gpu_material_texture(image, user, true, false);
  manager.hold_texture(gpu.texture);
  manager.hold_texture(gpu.tile_mapping);
  premultiplied = image->alpha_mode == IMA_ALPHA_PREMUL;
  alpha_cutoff = !ELEM(image->alpha_mode, IMA_ALPHA_IGNORE, IMA_ALPHA_CHANNEL_PACKED);
  alpha_threshold = alpha_cutoff ? 0.1f : -FLT_MAX;
  name = image->id.name;
}

}  // namespace blender::workbench
