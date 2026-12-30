/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup RNA
 *
 * Zero-DNA Virtual RNA layer exposing a Unity 6 HDRP Lit Material Inspector
 * directly on top of live Material shader node trees (Principled BSDF / Emission).
 */

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>

#include "DNA_ID.h"
#include "DNA_image_types.h"
#include "DNA_material_types.h"
#include "DNA_node_types.h"

#include "BLI_math_vector_c.hh"
#include "BLI_string_utf8.hh"
#include "BLI_string_ref.hh"

#include "RNA_define.hh"
#include "RNA_enum_types.hh"

#include "rna_internal.hh"

#include "WM_api.hh"
#include "WM_types.hh"

namespace blender {

enum {
  HDRP_UI_HDRP = 0,
  HDRP_UI_CLASSIC = 1,
};

enum {
  HDRP_SURF_OPAQUE = 0,
  HDRP_SURF_TRANSPARENT = 1,
};

enum {
  HDRP_BLEND_ALPHA = 0,
  HDRP_BLEND_PREMULTIPLY = 1,
  HDRP_BLEND_ADDITIVE = 2,
  HDRP_BLEND_MULTIPLY = 3,
};

enum {
  HDRP_MAT_STANDARD = 0,
  HDRP_MAT_SSS = 1,
  HDRP_MAT_TRANSLUCENT = 2,
  HDRP_MAT_GLASS = 3,
  HDRP_MAT_UNLIT = 4,
};

enum {
  HDRP_WF_SEPARATE = 0,
  HDRP_WF_MASK_MAP = 1,
};

enum {
  HDRP_HEIGHT_BUMP = 0,
  HDRP_HEIGHT_DISPLACEMENT = 1,
};

enum {
  HDRP_MAPPING_UV = 0,
  HDRP_MAPPING_PLANAR = 1,
  HDRP_MAPPING_TRIPLANAR = 2,
};

enum {
  HDRP_PLANAR_AXIS_Z = 0,
  HDRP_PLANAR_AXIS_X = 1,
  HDRP_PLANAR_AXIS_Y = 2,
};

enum {
  HDRP_CUSTOM_BASE = 1 << 0,
  HDRP_CUSTOM_METALLIC = 1 << 1,
  HDRP_CUSTOM_ROUGHNESS = 1 << 2,
  HDRP_CUSTOM_NORMAL = 1 << 3,
  HDRP_CUSTOM_AO = 1 << 4,
  HDRP_CUSTOM_HEIGHT = 1 << 5,
  HDRP_CUSTOM_COAT = 1 << 6,
  HDRP_CUSTOM_SSS = 1 << 7,
  HDRP_CUSTOM_EMISSION = 1 << 8,
  HDRP_CUSTOM_ALPHA = 1 << 9,
  HDRP_CUSTOM_MASK = 1 << 10,
  HDRP_CUSTOM_DETAIL_ALBEDO = 1 << 11,
  HDRP_CUSTOM_DETAIL_NORMAL = 1 << 12,
};

static const EnumPropertyItem rna_enum_hdrp_ui_mode_items[] = {
    {HDRP_UI_HDRP, "HDRP", 0, "HDRP Lit", "Unity HDRP Lit compact inspector"},
    {HDRP_UI_CLASSIC, "CLASSIC", 0, "Classic", "Standard Blender socket view"},
    {0, nullptr, 0, nullptr, nullptr},
};

static const EnumPropertyItem rna_enum_hdrp_surface_type_items[] = {
    {HDRP_SURF_OPAQUE, "OPAQUE", 0, "Opaque", "Opaque surface (dithered render method)"},
    {HDRP_SURF_TRANSPARENT, "TRANSPARENT", 0, "Transparent", "Alpha-blended transparent surface"},
    {0, nullptr, 0, nullptr, nullptr},
};

static const EnumPropertyItem rna_enum_hdrp_blend_mode_items[] = {
    {HDRP_BLEND_ALPHA, "ALPHA", 0, "Alpha", "Standard alpha blending"},
    {HDRP_BLEND_PREMULTIPLY, "PREMULTIPLY", 0, "Premultiply", "Premultiplied alpha blending"},
    {HDRP_BLEND_ADDITIVE, "ADDITIVE", 0, "Additive", "Additive light blending"},
    {HDRP_BLEND_MULTIPLY, "MULTIPLY", 0, "Multiply", "Multiplicative tint blending"},
    {0, nullptr, 0, nullptr, nullptr},
};

static const EnumPropertyItem rna_enum_hdrp_material_type_items[] = {
    {HDRP_MAT_STANDARD, "STANDARD", 0, "Standard", "Standard dielectric / metallic PBR surface"},
    {HDRP_MAT_SSS, "SSS", 0, "Subsurface Scattering", "Skin & organic subsurface scattering"},
    {HDRP_MAT_TRANSLUCENT, "TRANSLUCENT", 0, "Translucent", "Thin-walled translucent surface"},
    {HDRP_MAT_GLASS, "GLASS", 0, "Glass", "Refractive / transmissive glass surface"},
    {HDRP_MAT_UNLIT, "UNLIT", 0, "Unlit", "Unlit emissive surface"},
    {0, nullptr, 0, nullptr, nullptr},
};

static const EnumPropertyItem rna_enum_hdrp_workflow_items[] = {
    {HDRP_WF_SEPARATE, "SEPARATE", 0, "Separate PBR", "Individual Metallic, Roughness, AO maps"},
    {HDRP_WF_MASK_MAP,
     "MASK_MAP",
     0,
     "Mask Map",
     "HDRP packed RGBA Mask Map (R=Metal, G=AO, B=Detail, A=Smoothness)"},
    {0, nullptr, 0, nullptr, nullptr},
};

static const EnumPropertyItem rna_enum_hdrp_height_mode_items[] = {
    {HDRP_HEIGHT_BUMP, "BUMP", 0, "Bump", "Screen/tangent-space bump mapping"},
    {HDRP_HEIGHT_DISPLACEMENT, "DISPLACEMENT", 0, "Displacement", "Surface displacement output"},
    {0, nullptr, 0, nullptr, nullptr},
};

static const EnumPropertyItem rna_enum_hdrp_mapping_mode_items[] = {
    {HDRP_MAPPING_UV, "UV", 0, "UV", "Standard mesh UV coordinates"},
    {HDRP_MAPPING_PLANAR, "PLANAR", 0, "Planar", "Single-axis World/Object planar projection"},
    {HDRP_MAPPING_TRIPLANAR,
     "TRIPLANAR",
     0,
     "Triplanar",
     "HDRP 3-tap seamless triplanar projection (no UVs required)"},
    {0, nullptr, 0, nullptr, nullptr},
};

static const EnumPropertyItem rna_enum_hdrp_triplanar_space_items[] = {
    {SHD_TRIPLANAR_SPACE_WORLD, "WORLD", 0, "World", "Project in World Space"},
    {SHD_TRIPLANAR_SPACE_OBJECT, "OBJECT", 0, "Object", "Project in Object Space"},
    {0, nullptr, 0, nullptr, nullptr},
};

static const EnumPropertyItem rna_enum_hdrp_planar_axis_items[] = {
    {HDRP_PLANAR_AXIS_Z, "Z", 0, "Z (Top)", "Project onto XY plane (top-down)"},
    {HDRP_PLANAR_AXIS_X, "X", 0, "X", "Project onto YZ plane"},
    {HDRP_PLANAR_AXIS_Y, "Y", 0, "Y", "Project onto XZ plane"},
    {0, nullptr, 0, nullptr, nullptr},
};

static const EnumPropertyItem rna_enum_hdrp_triplanar_sample_items[] = {
    {SHD_TRIPLANAR_SAMPLE_3TAP, "TAP_3", 0, "3-Tap", "Exact 3-tap HDRP blending"},
    {SHD_TRIPLANAR_SAMPLE_1TAP, "TAP_1", 0, "1-Tap", "Fast 1-tap stochastic blending"},
    {0, nullptr, 0, nullptr, nullptr},
};

static const EnumPropertyItem rna_enum_hdrp_triplanar_normal_items[] = {
    {SHD_TRIPLANAR_NORMAL_WHITEOUT, "WHITEOUT", 0, "Whiteout", "Fast Whiteout normal blending"},
    {SHD_TRIPLANAR_NORMAL_RNM, "RNM", 0, "RNM", "Reoriented Normal Mapping (RNM)"},
    {0, nullptr, 0, nullptr, nullptr},
};

}  // namespace blender

#ifdef RNA_RUNTIME

#  include "BKE_global.hh"
#  include "BKE_idprop.hh"
#  include "BKE_image.hh"
#  include "BKE_lib_id.hh"
#  include "BKE_node.hh"
#  include "BKE_node_legacy_types.hh"
#  include "BKE_node_runtime.hh"
#  include "BKE_node_tree_update.hh"

#  include "IMB_colormanagement.hh"

#  include "DEG_depsgraph.hh"

#  include "RNA_access.hh"

namespace blender {

static constexpr const char *IDP_UI_MODE = "du_hdrp_ui_mode";
static constexpr const char *IDP_WORKFLOW = "du_hdrp_workflow";
static constexpr const char *IDP_MAT_TYPE = "du_hdrp_mat_type";
static constexpr const char *IDP_BLEND_MODE = "du_hdrp_blend_mode";
static constexpr const char *IDP_USE_SMOOTH = "du_hdrp_use_smoothness";
static constexpr const char *IDP_EMIS_MUL_BASE = "du_hdrp_emis_mul_base";
static constexpr const char *IDP_EMIS_SAVED_STR = "du_hdrp_emis_saved_str";
static constexpr const char *IDP_HEIGHT_MODE = "du_hdrp_height_mode";

/* -------------------------------------------------------------------- */
/* Lightweight IDProperty helpers (zero DNA changes) */

static int hdrp_idp_get_int(const Material *ma, const char *key, const int fallback)
{
  if (!ma || !ma->id.properties) {
    return fallback;
  }
  const IDProperty *p = IDP_GetPropertyFromGroup_null(ma->id.properties, key);
  if (!p) {
    return fallback;
  }
  if (p->type == IDP_INT) {
    return IDP_int_get(p);
  }
  if (p->type == IDP_BOOLEAN) {
    return IDP_bool_get(p) ? 1 : 0;
  }
  return fallback;
}

static void hdrp_idp_set_int(Material *ma, const char *key, const int val)
{
  if (!ma) {
    return;
  }
  IDProperty *props = IDP_EnsureProperties(&ma->id);
  IDProperty *p = IDP_GetPropertyFromGroup_null(props, key);
  if (p && p->type == IDP_INT) {
    IDP_int_set(p, val);
  }
  else {
    if (p) {
      IDP_FreeFromGroup(props, p);
    }
    IDPropertyTemplate tpl{};
    tpl.i = val;
    IDP_AddToGroup(props, IDP_New(IDP_INT, &tpl, key));
  }
}

static float hdrp_idp_get_float(const Material *ma, const char *key, const float fallback)
{
  if (!ma || !ma->id.properties) {
    return fallback;
  }
  const IDProperty *p = IDP_GetPropertyFromGroup_null(ma->id.properties, key);
  if (!p) {
    return fallback;
  }
  if (p->type == IDP_FLOAT) {
    return IDP_float_get(p);
  }
  if (p->type == IDP_DOUBLE) {
    return float(IDP_double_get(p));
  }
  return fallback;
}

static void hdrp_idp_set_float(Material *ma, const char *key, const float val)
{
  if (!ma) {
    return;
  }
  IDProperty *props = IDP_EnsureProperties(&ma->id);
  IDProperty *p = IDP_GetPropertyFromGroup_null(props, key);
  if (p && p->type == IDP_FLOAT) {
    IDP_float_set(p, val);
  }
  else if (p && p->type == IDP_DOUBLE) {
    IDP_double_set(p, double(val));
  }
  else {
    if (p) {
      IDP_FreeFromGroup(props, p);
    }
    IDPropertyTemplate tpl{};
    tpl.f = val;
    IDP_AddToGroup(props, IDP_New(IDP_FLOAT, &tpl, key));
  }
}

/* -------------------------------------------------------------------- */
/* Node socket helpers */

static bNodeSocket *sock_in(bNode *node, const UString idname)
{
  return node ? bke::node_find_socket(*node, SOCK_IN, idname) : nullptr;
}

static bNodeSocket *sock_in(bNode *node, const char *idname)
{
  return node ? bke::node_find_socket(*node, SOCK_IN, UString(idname)) : nullptr;
}

static bNodeSocket *sock_in_idx(bNode *node, int idx)
{
  if (!node) {
    return nullptr;
  }
  int i = 0;
  for (bNodeSocket &s : node->inputs) {
    if (i == idx) {
      return &s;
    }
    i++;
  }
  return nullptr;
}

static const bNodeSocket *sock_in_idx_c(const bNode *node, int idx)
{
  if (!node) {
    return nullptr;
  }
  int i = 0;
  for (const bNodeSocket &s : node->inputs) {
    if (i == idx) {
      return &s;
    }
    i++;
  }
  return nullptr;
}

static bNodeSocket *sock_out(bNode *node, const char *idname)
{
  return node ? bke::node_find_socket(*node, SOCK_OUT, UString(idname)) : nullptr;
}

static const bNodeSocket *sock_in_c(const bNode *node, const UString idname)
{
  return node ? bke::node_find_socket(*node, SOCK_IN, idname) : nullptr;
}

static const bNodeSocket *sock_in_c(const bNode *node, const char *idname)
{
  return node ? bke::node_find_socket(*node, SOCK_IN, UString(idname)) : nullptr;
}

static const bNodeSocket *sock_out_c(const bNode *node, const char *idname)
{
  return node ? bke::node_find_socket(*node, SOCK_OUT, UString(idname)) : nullptr;
}

static float get_sock_float(const bNodeSocket *s, const float fallback)
{
  if (!s || s->type != SOCK_FLOAT || !s->default_value) {
    return fallback;
  }
  return static_cast<const bNodeSocketValueFloat *>(s->default_value)->value;
}

static void set_sock_float(bNodeSocket *s, const float val)
{
  if (s && s->type == SOCK_FLOAT && s->default_value) {
    static_cast<bNodeSocketValueFloat *>(s->default_value)->value = val;
  }
}

static void get_sock_rgba(const bNodeSocket *s, float r_val[4], const float fb = 1.0f)
{
  if (!s || s->type != SOCK_RGBA || !s->default_value) {
    r_val[0] = r_val[1] = r_val[2] = fb;
    r_val[3] = 1.0f;
    return;
  }
  copy_v4_v4(r_val, static_cast<const bNodeSocketValueRGBA *>(s->default_value)->value);
}

static void set_sock_rgba(bNodeSocket *s, const float val[4])
{
  if (s && s->type == SOCK_RGBA && s->default_value) {
    copy_v4_v4(static_cast<bNodeSocketValueRGBA *>(s->default_value)->value, val);
  }
}

static void get_sock_vec(const bNodeSocket *s, float r_val[3], const float fb = 0.0f)
{
  if (!s || s->type != SOCK_VECTOR || !s->default_value) {
    r_val[0] = r_val[1] = r_val[2] = fb;
    return;
  }
  copy_v3_v3(r_val, static_cast<const bNodeSocketValueVector *>(s->default_value)->value);
}

static void set_sock_vec(bNodeSocket *s, const float val[3])
{
  if (s && s->type == SOCK_VECTOR && s->default_value) {
    copy_v3_v3(static_cast<bNodeSocketValueVector *>(s->default_value)->value, val);
  }
}

static bool get_sock_bool(const bNodeSocket *s, const bool fallback)
{
  if (!s || s->type != SOCK_BOOLEAN || !s->default_value) {
    return fallback;
  }
  return static_cast<const bNodeSocketValueBoolean *>(s->default_value)->value != 0;
}

static void set_sock_bool(bNodeSocket *s, const bool val)
{
  if (s && s->type == SOCK_BOOLEAN && s->default_value) {
    static_cast<bNodeSocketValueBoolean *>(s->default_value)->value = val ? 1 : 0;
  }
}

static bool is_hdrp_node(const bNode *node, const char *exact_name)
{
  return node && STREQ(node->name, exact_name);
}

static bNode *find_named_node(bNodeTree *ntree, const char *name)
{
  if (!ntree) {
    return nullptr;
  }
  for (bNode *n : ntree->all_nodes()) {
    if (STREQ(n->name, name)) {
      return n;
    }
  }
  return nullptr;
}

static bNode *get_or_create_named_node(
    bNodeTree *ntree, const char *name, const int type, const float loc_x, const float loc_y)
{
  bNode *n = find_named_node(ntree, name);
  if (n && n->type_legacy == type) {
    return n;
  }
  n = bke::node_add_static_node(nullptr, *ntree, type);
  if (!n) {
    return nullptr;
  }
  STRNCPY(n->name, name);
  n->location[0] = loc_x;
  n->location[1] = loc_y;
  return n;
}

static void remove_named_node(bNodeTree *ntree, const char *name)
{
  bNode *n = find_named_node(ntree, name);
  if (n) {
    bke::node_remove_node(nullptr, *ntree, *n, true, false);
  }
}

static void set_tex_image_colorspace(Image *ima, const bool is_srgb)
{
  if (!ima) {
    return;
  }
  const char *target = is_srgb ? "sRGB" : "Non-Color";
  if (!STREQ(ima->colorspace_settings.name, target)) {
    IMB_colormanagement_colorspace_settings_set(&ima->colorspace_settings, target);
    BKE_image_signal(G_MAIN, ima, nullptr, IMA_SIGNAL_COLORMANAGE);
  }
}

static void set_tex_node_image(bNode *tex_node, Image *ima, const bool is_srgb)
{
  if (!tex_node) {
    return;
  }
  ID *new_id = ima ? &ima->id : nullptr;
  if (tex_node->id != new_id) {
    if (tex_node->id) {
      id_us_min(tex_node->id);
    }
    tex_node->id = new_id;
    if (new_id) {
      id_us_plus(new_id);
    }
  }
  if (ima) {
    set_tex_image_colorspace(ima, is_srgb);
  }
}

static bNodeLink *find_input_link(bNodeTree *ntree, const bNodeSocket *in_sock)
{
  if (!ntree || !in_sock) {
    return nullptr;
  }
  for (bNodeLink &link : ntree->links) {
    if (link.tosock == in_sock && !link.is_muted()) {
      return &link;
    }
  }
  return nullptr;
}

static void replace_link(
    bNodeTree *ntree, bNode *from, bNodeSocket *from_s, bNode *to, bNodeSocket *to_s)
{
  if (!ntree || !from || !from_s || !to || !to_s) {
    return;
  }
  if (to_s->link && to_s->link->fromnode == from && to_s->link->fromsock == from_s) {
    return;
  }
  bke::node_remove_socket_links(*ntree, *to_s);
  bke::node_add_link(*ntree, *from, *from_s, *to, *to_s);
}

static bNode *get_active_output_node(bNodeTree *ntree)
{
  if (!ntree) {
    return nullptr;
  }
  bNode *fallback = nullptr;
  for (bNode *n : ntree->all_nodes()) {
    if (n->type_legacy == SH_NODE_OUTPUT_MATERIAL) {
      if (n->flag & NODE_DO_OUTPUT) {
        return n;
      }
      if (!fallback) {
        fallback = n;
      }
    }
  }
  return fallback;
}

static bool is_mix_rgba_mul(const bNode *n)
{
  if (!n || n->type_legacy != SH_NODE_MIX || !n->storage) {
    return false;
  }
  const NodeShaderMix *mix = static_cast<const NodeShaderMix *>(n->storage);
  return mix->data_type == SOCK_RGBA && mix->blend_type == MA_RAMP_MULT;
}

/* -------------------------------------------------------------------- */
/* Graph introspector */

struct HDRPGraphInfo {
  bNodeTree *ntree = nullptr;
  bNode *output = nullptr;
  bNode *root_shader = nullptr;
  bNode *principled = nullptr;
  bNode *emission_node = nullptr;
  bNode *unlit_clip_mix = nullptr;
  bNode *blend_shader = nullptr;
  bNode *mapping = nullptr;
  bNode *triplanar = nullptr;
  bNode *detail_mapping = nullptr;

  bNode *base_tex = nullptr;
  bNode *base_mul = nullptr;
  bNode *ao_tex = nullptr;
  bNode *ao_mul = nullptr;
  bNode *detail_albedo_tex = nullptr;
  bNode *detail_albedo_mix = nullptr;

  bNode *mask_tex = nullptr;
  bNode *mask_sep = nullptr;
  bNode *mask_metal_mr = nullptr;
  bNode *mask_ao_mr = nullptr;
  bNode *mask_smooth_mr = nullptr;
  bNode *mask_smooth_inv = nullptr;

  bNode *metal_tex = nullptr;
  bNode *metal_mul = nullptr;
  bNode *rough_tex = nullptr;
  bNode *rough_mul = nullptr;
  bNode *rough_inv = nullptr;
  bNode *norm_alpha_inv = nullptr;

  bNode *norm_tex = nullptr;
  bNode *norm_map = nullptr;
  bNode *detail_norm_tex = nullptr;
  bNode *detail_norm_map = nullptr;
  bNode *detail_norm_mix = nullptr;

  bNode *height_tex = nullptr;
  bNode *bump = nullptr;
  bNode *disp = nullptr;

  bNode *coat_tex = nullptr;
  bNode *sss_tex = nullptr;
  bNode *emis_tex = nullptr;
  bNode *emis_mul = nullptr;
  bNode *emis_base_mul = nullptr;
  bNode *alpha_clip = nullptr;
  bNode *alpha_mul = nullptr;

  int custom_bits = 0;
  bool is_unlit = false;
  bool detected_mask_workflow = false;
  bool detected_norm_alpha_rough = false;
  bool detected_smoothness = false;
};

static bNode *find_upstream_tex_simple(bNode *n, int depth = 0)
{
  if (!n || depth > 5) {
    return nullptr;
  }
  if (n->type_legacy == SH_NODE_TEX_IMAGE) {
    return n;
  }
  return nullptr;
}

static void inspect_base_chain(HDRPGraphInfo &info, bNode *start)
{
  bNode *cur = start;
  for (int i = 0; i < 6 && cur; i++) {
    if (is_hdrp_node(cur, "du_hdrp_detail_albedo_mix") ||
        (cur->type_legacy == SH_NODE_MIX && info.detail_albedo_mix == nullptr &&
         cur->storage &&
         static_cast<const NodeShaderMix *>(cur->storage)->data_type == SOCK_RGBA &&
         static_cast<const NodeShaderMix *>(cur->storage)->blend_type == MA_RAMP_LINEAR))
    {
      info.detail_albedo_mix = cur;
      const bNodeSocket *b_in = sock_in_c(cur, "B_Color");
      if (b_in && b_in->link && b_in->link->fromnode) {
        if (b_in->link->fromnode->type_legacy == SH_NODE_TEX_IMAGE) {
          info.detail_albedo_tex = b_in->link->fromnode;
        }
        else {
          info.custom_bits |= HDRP_CUSTOM_DETAIL_ALBEDO;
        }
      }
      const bNodeSocket *a_in = sock_in_c(cur, "A_Color");
      cur = (a_in && a_in->link) ? a_in->link->fromnode : nullptr;
      continue;
    }
    if (is_hdrp_node(cur, "du_hdrp_ao_mul")) {
      info.ao_mul = cur;
      const bNodeSocket *b_in = sock_in_c(cur, "B_Color");
      if (b_in && b_in->link && b_in->link->fromnode) {
        bNode *bn = b_in->link->fromnode;
        if (bn->type_legacy == SH_NODE_TEX_IMAGE) {
          info.ao_tex = bn;
        }
        else if (bn->type_legacy == SH_NODE_MAP_RANGE) {
          info.mask_ao_mr = bn;
          const bNodeSocket *v = sock_in_c(bn, "Value");
          if (v && v->link && v->link->fromnode &&
              v->link->fromnode->type_legacy == SH_NODE_SEPARATE_COLOR)
          {
            info.mask_sep = v->link->fromnode;
            info.detected_mask_workflow = true;
          }
        }
        else if (bn->type_legacy == SH_NODE_SEPARATE_COLOR) {
          info.mask_sep = bn;
          info.detected_mask_workflow = true;
        }
        else {
          info.custom_bits |= HDRP_CUSTOM_AO;
        }
      }
      const bNodeSocket *a_in = sock_in_c(cur, "A_Color");
      cur = (a_in && a_in->link) ? a_in->link->fromnode : nullptr;
      continue;
    }
    if (is_hdrp_node(cur, "du_hdrp_base_mul") || (is_mix_rgba_mul(cur) && !info.base_mul)) {
      const bNodeSocket *a_in = sock_in_c(cur, "A_Color");
      const bNodeSocket *b_in = sock_in_c(cur, "B_Color");
      bNode *a_tex = (a_in && a_in->link) ? find_upstream_tex_simple(a_in->link->fromnode) :
                                            nullptr;
      bNode *b_tex = (b_in && b_in->link) ? find_upstream_tex_simple(b_in->link->fromnode) :
                                            nullptr;
      if (a_tex && !b_in->link) {
        info.base_mul = cur;
        info.base_tex = a_tex;
        return;
      }
      if (b_tex && !a_in->link) {
        info.base_mul = cur;
        info.base_tex = b_tex;
        return;
      }
      info.custom_bits |= HDRP_CUSTOM_BASE;
      return;
    }
    if (cur->type_legacy == SH_NODE_TEX_IMAGE) {
      info.base_tex = cur;
      return;
    }
    info.custom_bits |= HDRP_CUSTOM_BASE;
    return;
  }
  if (cur) {
    info.custom_bits |= HDRP_CUSTOM_BASE;
  }
}

static void inspect_roughness_chain(HDRPGraphInfo &info, const bNodeSocket *rough_in)
{
  if (!rough_in || !rough_in->link || !rough_in->link->fromnode) {
    return;
  }
  bNode *cur = rough_in->link->fromnode;
  const bNodeSocket *cur_from = rough_in->link->fromsock;

  /* Unwrap optional Invert -> Roughness (Source Normal Alpha or Smoothness mode). */
  if (cur->type_legacy == SH_NODE_INVERT) {
    if (is_hdrp_node(cur, "du_hdrp_norm_alpha_inv")) {
      info.norm_alpha_inv = cur;
      info.detected_norm_alpha_rough = true;
    }
    else if (is_hdrp_node(cur, "du_hdrp_mask_smooth_inv")) {
      info.mask_smooth_inv = cur;
      info.detected_smoothness = true;
      info.detected_mask_workflow = true;
    }
    else {
      info.rough_inv = cur;
      info.detected_smoothness = true;
    }
    const bNodeSocket *col_in = sock_in_c(cur, "Color");
    if (!col_in || !col_in->link || !col_in->link->fromnode) {
      return;
    }
    cur = col_in->link->fromnode;
    cur_from = col_in->link->fromsock;
  }

  /* Unwrap optional Math Multiply (scalar multiplier). */
  if (cur->type_legacy == SH_NODE_MATH && int(cur->custom1) == NODE_MATH_MULTIPLY &&
      is_hdrp_node(cur, "du_hdrp_rough_mul"))
  {
    info.rough_mul = cur;
    const bNodeSocket *v0 = sock_in_c(cur, "Value");
    if (!v0 || !v0->link || !v0->link->fromnode) {
      return;
    }
    cur = v0->link->fromnode;
    cur_from = v0->link->fromsock;
  }

  /* Unwrap optional Map Range (HDRP Mask Map Smoothness remap). */
  if (cur->type_legacy == SH_NODE_MAP_RANGE) {
    const bNodeSocket *val_in = sock_in_c(cur, "Value");
    if (val_in && val_in->link && val_in->link->fromnode &&
        val_in->link->fromnode->type_legacy == SH_NODE_TEX_IMAGE && val_in->link->fromsock &&
        STREQ(val_in->link->fromsock->identifier, "Alpha"))
    {
      info.mask_smooth_mr = cur;
      info.mask_tex = val_in->link->fromnode;
      info.detected_mask_workflow = true;
      info.detected_smoothness = true;
      return;
    }
    if (is_hdrp_node(cur, "du_hdrp_mask_smooth_mr")) {
      info.mask_smooth_mr = cur;
      info.detected_mask_workflow = true;
      info.detected_smoothness = true;
      return;
    }
    info.custom_bits |= HDRP_CUSTOM_ROUGHNESS;
    return;
  }

  /* Direct Image Texture: check if it's the Normal Map's Alpha output! */
  if (cur->type_legacy == SH_NODE_TEX_IMAGE) {
    if (cur_from && STREQ(cur_from->identifier, "Alpha") &&
        (cur == info.norm_tex || info.norm_alpha_inv != nullptr))
    {
      info.detected_norm_alpha_rough = true;
      if (!info.norm_alpha_inv && info.rough_inv) {
        info.norm_alpha_inv = info.rough_inv;
        info.rough_inv = nullptr;
        info.detected_smoothness = false;
      }
    }
    else {
      info.rough_tex = cur;
    }
    return;
  }

  info.custom_bits |= HDRP_CUSTOM_ROUGHNESS;
}

static void inspect_metallic_chain(HDRPGraphInfo &info, const bNodeSocket *metal_in)
{
  if (!metal_in || !metal_in->link || !metal_in->link->fromnode) {
    return;
  }
  bNode *cur = metal_in->link->fromnode;

  if (is_hdrp_node(cur, "du_hdrp_metal_mul") && cur->type_legacy == SH_NODE_MATH &&
      int(cur->custom1) == NODE_MATH_MULTIPLY)
  {
    info.metal_mul = cur;
    const bNodeSocket *v0 = sock_in_c(cur, "Value");
    cur = (v0 && v0->link) ? v0->link->fromnode : nullptr;
    if (!cur) {
      return;
    }
  }

  if (cur->type_legacy == SH_NODE_MAP_RANGE) {
    const bNodeSocket *v = sock_in_c(cur, "Value");
    if (v && v->link && v->link->fromnode &&
        v->link->fromnode->type_legacy == SH_NODE_SEPARATE_COLOR)
    {
      info.mask_metal_mr = cur;
      info.mask_sep = v->link->fromnode;
      info.detected_mask_workflow = true;
      return;
    }
    if (is_hdrp_node(cur, "du_hdrp_mask_metal_mr")) {
      info.mask_metal_mr = cur;
      info.detected_mask_workflow = true;
      return;
    }
    info.custom_bits |= HDRP_CUSTOM_METALLIC;
    return;
  }

  if (cur->type_legacy == SH_NODE_SEPARATE_COLOR) {
    info.mask_sep = cur;
    info.detected_mask_workflow = true;
    return;
  }

  if (cur->type_legacy == SH_NODE_TEX_IMAGE) {
    info.metal_tex = cur;
    return;
  }

  info.custom_bits |= HDRP_CUSTOM_METALLIC;
}

static void inspect_normal_chain(HDRPGraphInfo &info, const bNodeSocket *norm_in)
{
  if (!norm_in || !norm_in->link || !norm_in->link->fromnode) {
    return;
  }
  bNode *cur = norm_in->link->fromnode;
  if (cur->type_legacy == SH_NODE_BUMP) {
    info.bump = cur;
    const bNodeSocket *h_in = sock_in_c(cur, "Height");
    if (h_in && h_in->link && h_in->link->fromnode) {
      if (h_in->link->fromnode->type_legacy == SH_NODE_TEX_IMAGE) {
        info.height_tex = h_in->link->fromnode;
      }
      else {
        info.custom_bits |= HDRP_CUSTOM_HEIGHT;
      }
    }
    const bNodeSocket *n_in = sock_in_c(cur, "Normal");
    cur = (n_in && n_in->link) ? n_in->link->fromnode : nullptr;
    if (!cur) {
      return;
    }
  }
  if (is_hdrp_node(cur, "du_hdrp_detail_norm_mix")) {
    info.detail_norm_mix = cur;
    const bNodeSocket *b_in = sock_in_c(cur, "B_Vector");
    if (b_in && b_in->link && b_in->link->fromnode &&
        b_in->link->fromnode->type_legacy == SH_NODE_NORMAL_MAP)
    {
      info.detail_norm_map = b_in->link->fromnode;
      const bNodeSocket *c_in = sock_in_c(info.detail_norm_map, "Color");
      if (c_in && c_in->link && c_in->link->fromnode &&
          c_in->link->fromnode->type_legacy == SH_NODE_TEX_IMAGE)
      {
        info.detail_norm_tex = c_in->link->fromnode;
      }
    }
    const bNodeSocket *a_in = sock_in_c(cur, "A_Vector");
    cur = (a_in && a_in->link) ? a_in->link->fromnode : nullptr;
    if (!cur) {
      return;
    }
  }
  if (is_hdrp_node(cur, "du_hdrp_detail_norm_map") && cur->type_legacy == SH_NODE_NORMAL_MAP) {
    info.detail_norm_map = cur;
    const bNodeSocket *c_in = sock_in_c(cur, "Color");
    if (c_in && c_in->link && c_in->link->fromnode &&
        c_in->link->fromnode->type_legacy == SH_NODE_TEX_IMAGE)
    {
      info.detail_norm_tex = c_in->link->fromnode;
    }
    return;
  }
  if (cur->type_legacy == SH_NODE_NORMAL_MAP) {
    info.norm_map = cur;
    const bNodeSocket *c_in = sock_in_c(cur, "Color");
    if (c_in && c_in->link && c_in->link->fromnode) {
      if (c_in->link->fromnode->type_legacy == SH_NODE_TEX_IMAGE) {
        info.norm_tex = c_in->link->fromnode;
      }
      else {
        info.custom_bits |= HDRP_CUSTOM_NORMAL;
      }
    }
    return;
  }
  info.custom_bits |= HDRP_CUSTOM_NORMAL;
}

static void inspect_hdrp_graph(const Material *ma, HDRPGraphInfo &info)
{
  info = {};
  if (!ma || !ma->nodetree) {
    return;
  }
  bNodeTree *ntree = ma->nodetree;
  ntree->ensure_topology_cache();

  info.ntree = ntree;
  /* Single pass over all_nodes() locates active output and all named HDRP helper nodes. */
  bNode *fallback_out = nullptr;
  for (bNode *n : ntree->all_nodes()) {
    if (n->type_legacy == SH_NODE_OUTPUT_MATERIAL) {
      if (n->flag & NODE_DO_OUTPUT) {
        info.output = n;
      }
      else if (!fallback_out) {
        fallback_out = n;
      }
    }
    else if (STRPREFIX(n->name, "du_hdrp_")) {
      if (STREQ(n->name, "du_hdrp_mapping")) {
        info.mapping = n;
      }
      else if (STREQ(n->name, "du_hdrp_triplanar")) {
        info.triplanar = n;
      }
      else if (STREQ(n->name, "du_hdrp_detail_mapping")) {
        info.detail_mapping = n;
      }
      else if (STREQ(n->name, "du_hdrp_mask_tex")) {
        info.mask_tex = n;
      }
      else if (STREQ(n->name, "du_hdrp_mask_sep")) {
        info.mask_sep = n;
      }
    }
  }
  if (!info.output) {
    info.output = fallback_out;
  }
  if (!info.output) {
    return;
  }

  const bNodeSocket *surf_in = sock_in_c(info.output, "Surface"_ustr);
  if (surf_in && surf_in->link && surf_in->link->fromnode) {
    auto inspect_unlit_clip_mix = [&](bNode *cm) {
      info.unlit_clip_mix = cm;
      if (const bNodeSocket *fac_in = sock_in_idx_c(cm, 0)) {
        if (fac_in->link && fac_in->link->fromnode) {
          bNode *an = fac_in->link->fromnode;
          if (an->type_legacy == SH_NODE_MATH &&
              ELEM(int(an->custom1), NODE_MATH_GREATER_THAN, NODE_MATH_LESS_THAN, NODE_MATH_ROUND))
          {
            info.alpha_clip = an;
          }
        }
      }
      for (const bNodeSocket *ins : cm->input_sockets()) {
        if (ins->type == SOCK_SHADER && ins->link && ins->link->fromnode &&
            ins->link->fromnode->type_legacy == SH_NODE_EMISSION)
        {
          info.emission_node = ins->link->fromnode;
          info.is_unlit = true;
        }
      }
    };

    bNode *s = surf_in->link->fromnode;
    info.root_shader = s;
    if (s->type_legacy == SH_NODE_BSDF_PRINCIPLED) {
      info.principled = s;
    }
    else if (s->type_legacy == SH_NODE_EMISSION) {
      info.emission_node = s;
      info.is_unlit = true;
    }
    else if (s->type_legacy == SH_NODE_MIX_SHADER && is_hdrp_node(s, "du_hdrp_unlit_clip_mix")) {
      inspect_unlit_clip_mix(s);
    }
    else if (ELEM(s->type_legacy, SH_NODE_ADD_SHADER, SH_NODE_MIX_SHADER)) {
      info.blend_shader = s;
      for (const bNodeSocket *ins : s->input_sockets()) {
        if (ins->type == SOCK_SHADER && ins->link && ins->link->fromnode) {
          if (ins->link->fromnode->type_legacy == SH_NODE_BSDF_PRINCIPLED) {
            info.principled = ins->link->fromnode;
          }
          else if (ins->link->fromnode->type_legacy == SH_NODE_EMISSION) {
            info.emission_node = ins->link->fromnode;
            info.is_unlit = true;
          }
          else if (ins->link->fromnode->type_legacy == SH_NODE_MIX_SHADER &&
                   is_hdrp_node(ins->link->fromnode, "du_hdrp_unlit_clip_mix"))
          {
            inspect_unlit_clip_mix(ins->link->fromnode);
          }
        }
      }
    }
    else if (s->type_legacy == SH_NODE_BSDF_TRANSPARENT && is_hdrp_node(s, "du_hdrp_transp")) {
      /* Legacy Multiply graphs wired Transparent BSDF directly to Surface; still locate the
       * underlying Principled / Unlit node so HDRP getters keep working. */
      for (bNode *n : ntree->all_nodes()) {
        if (n->type_legacy == SH_NODE_BSDF_PRINCIPLED && !info.principled) {
          info.principled = n;
        }
        else if (n->type_legacy == SH_NODE_EMISSION && is_hdrp_node(n, "du_hdrp_unlit") &&
                 !info.emission_node)
        {
          info.emission_node = n;
        }
      }
      if (!info.principled && info.emission_node) {
        info.is_unlit = true;
      }
    }
  }

  if (info.principled) {
    /* Inspect Normal BEFORE Roughness so Normal Alpha -> Roughness detection knows info.norm_tex. */
    inspect_normal_chain(info, sock_in_c(info.principled, "Normal"_ustr));

    const bNodeSocket *base_in = sock_in_c(info.principled, "Base Color"_ustr);
    if (base_in && base_in->link && base_in->link->fromnode) {
      inspect_base_chain(info, base_in->link->fromnode);
    }

    inspect_metallic_chain(info, sock_in_c(info.principled, "Metallic"_ustr));
    inspect_roughness_chain(info, sock_in_c(info.principled, "Roughness"_ustr));

    /* Coat */
    const bNodeSocket *coat_in = sock_in_c(info.principled, "Coat Weight"_ustr);
    if (coat_in && coat_in->link && coat_in->link->fromnode) {
      if (coat_in->link->fromnode->type_legacy == SH_NODE_TEX_IMAGE) {
        info.coat_tex = coat_in->link->fromnode;
      }
      else {
        info.custom_bits |= HDRP_CUSTOM_COAT;
      }
    }

    /* Subsurface */
    const bNodeSocket *sss_in = sock_in_c(info.principled, "Subsurface Weight"_ustr);
    if (sss_in && sss_in->link && sss_in->link->fromnode) {
      if (sss_in->link->fromnode->type_legacy == SH_NODE_TEX_IMAGE) {
        info.sss_tex = sss_in->link->fromnode;
      }
      else {
        info.custom_bits |= HDRP_CUSTOM_SSS;
      }
    }

    /* Emission */
    const bNodeSocket *emis_in = sock_in_c(info.principled, "Emission Color"_ustr);
    if (emis_in && emis_in->link && emis_in->link->fromnode) {
      bNode *en = emis_in->link->fromnode;
      if (is_hdrp_node(en, "du_hdrp_emis_base_mul")) {
        info.emis_base_mul = en;
        const bNodeSocket *a_in = sock_in_c(en, "A_Color"_ustr);
        en = (a_in && a_in->link) ? a_in->link->fromnode : nullptr;
      }
      if (en && (is_hdrp_node(en, "du_hdrp_emis_mul") || is_mix_rgba_mul(en))) {
        const bNodeSocket *a_in = sock_in_c(en, "A_Color"_ustr);
        const bNodeSocket *b_in = sock_in_c(en, "B_Color"_ustr);
        if (a_in && a_in->link && a_in->link->fromnode &&
            a_in->link->fromnode->type_legacy == SH_NODE_TEX_IMAGE && (!b_in || !b_in->link))
        {
          info.emis_mul = en;
          info.emis_tex = a_in->link->fromnode;
        }
        else {
          info.custom_bits |= HDRP_CUSTOM_EMISSION;
        }
      }
      else if (en && en->type_legacy == SH_NODE_TEX_IMAGE) {
        info.emis_tex = en;
      }
      else if (en) {
        info.custom_bits |= HDRP_CUSTOM_EMISSION;
      }
    }

    /* Alpha */
    const bNodeSocket *alpha_in = sock_in_c(info.principled, "Alpha"_ustr);
    if (alpha_in && alpha_in->link && alpha_in->link->fromnode) {
      bNode *an = alpha_in->link->fromnode;
      if (an->type_legacy == SH_NODE_MATH &&
          ELEM(int(an->custom1), NODE_MATH_GREATER_THAN, NODE_MATH_LESS_THAN, NODE_MATH_ROUND))
      {
        info.alpha_clip = an;
      }
      else if (an->type_legacy == SH_NODE_MATH && int(an->custom1) == NODE_MATH_MULTIPLY) {
        info.alpha_mul = an;
      }
      else if (an->type_legacy != SH_NODE_TEX_IMAGE) {
        info.custom_bits |= HDRP_CUSTOM_ALPHA;
      }
    }
  }
  else if (info.emission_node) {
    const bNodeSocket *col_in = sock_in_c(info.emission_node, "Color"_ustr);
    if (col_in && col_in->link && col_in->link->fromnode) {
      inspect_base_chain(info, col_in->link->fromnode);
    }
  }

  /* Displacement */
  const bNodeSocket *disp_in = sock_in_c(info.output, "Displacement"_ustr);
  if (disp_in && disp_in->link && disp_in->link->fromnode) {
    bNode *dn = disp_in->link->fromnode;
    if (dn->type_legacy == SH_NODE_DISPLACEMENT) {
      info.disp = dn;
      const bNodeSocket *h_in = sock_in_c(dn, "Height"_ustr);
      if (h_in && h_in->link && h_in->link->fromnode) {
        if (h_in->link->fromnode->type_legacy == SH_NODE_TEX_IMAGE) {
          info.height_tex = h_in->link->fromnode;
        }
        else {
          info.custom_bits |= HDRP_CUSTOM_HEIGHT;
        }
      }
    }
    else {
      info.custom_bits |= HDRP_CUSTOM_HEIGHT;
    }
  }

  /* Mask texture lookup via Separate Color */
  if (info.mask_sep) {
    const bNodeSocket *c_in = sock_in_c(info.mask_sep, "Color"_ustr);
    if (c_in && c_in->link && c_in->link->fromnode) {
      if (c_in->link->fromnode->type_legacy == SH_NODE_TEX_IMAGE) {
        info.mask_tex = c_in->link->fromnode;
      }
      else {
        info.custom_bits |= HDRP_CUSTOM_MASK;
      }
    }
  }

  /* Also find an existing shared Mapping or Triplanar node if not named du_hdrp_*. */
  bNode *probe_texs[] = {info.base_tex, info.norm_tex, info.mask_tex, info.rough_tex, info.emis_tex};
  for (bNode *pt : probe_texs) {
    if (!pt) {
      continue;
    }
    const bNodeSocket *vin = sock_in_c(pt, "Vector"_ustr);
    if (vin && vin->link && vin->link->fromnode) {
      bNode *fn = vin->link->fromnode;
      if (!info.triplanar && fn->type_legacy == SH_NODE_TRIPLANAR) {
        info.triplanar = fn;
      }
      else if (!info.mapping && fn->type_legacy == SH_NODE_MAPPING) {
        info.mapping = fn;
      }
    }
  }
}

/* -------------------------------------------------------------------- */
/* Node graph builders / reconcilers */

static bNode *ensure_output_and_principled(Material *ma, HDRPGraphInfo &info)
{
  if (!ma->nodetree) {
    return nullptr;
  }
  bNodeTree *ntree = ma->nodetree;
  if (!info.output) {
    info.output = bke::node_add_static_node(nullptr, *ntree, SH_NODE_OUTPUT_MATERIAL);
    if (info.output) {
      info.output->flag |= NODE_DO_OUTPUT;
      info.output->location[0] = 320.0f;
      info.output->location[1] = 200.0f;
    }
  }
  if (!info.principled) {
    for (bNode *n : ntree->all_nodes()) {
      if (n->type_legacy == SH_NODE_BSDF_PRINCIPLED) {
        info.principled = n;
        break;
      }
    }
    if (!info.principled) {
      info.principled = get_or_create_named_node(
          ntree, "du_hdrp_principled", SH_NODE_BSDF_PRINCIPLED, 0.0f, 200.0f);
    }
    if (info.output && info.principled && !info.is_unlit) {
      replace_link(ntree,
                   info.principled,
                   sock_out(info.principled, "BSDF"),
                   info.output,
                   sock_in(info.output, "Surface"));
    }
  }
  return info.principled;
}

static bNode *ensure_mapping_node(HDRPGraphInfo &info, const bool detail)
{
  bNodeTree *ntree = info.ntree;
  if (!ntree) {
    return nullptr;
  }
  bNode *anchor = (info.is_unlit && info.emission_node) ? info.emission_node : info.principled;
  const float bx = anchor ? anchor->location[0] : 0.0f;
  const float by = anchor ? anchor->location[1] : 200.0f;
  bNode *tc = get_or_create_named_node(
      ntree, "du_hdrp_texcoord", SH_NODE_TEX_COORD, bx - 1250.0f, by - 120.0f);
  bNode *&target = detail ? info.detail_mapping : info.mapping;
  if (!target) {
    target = get_or_create_named_node(ntree,
                                      detail ? "du_hdrp_detail_mapping" : "du_hdrp_mapping",
                                      SH_NODE_MAPPING,
                                      bx - 1050.0f,
                                      detail ? (by - 480.0f) : (by - 120.0f));
    if (tc && target) {
      replace_link(ntree, tc, sock_out(tc, "UV"), target, sock_in(target, "Vector"));
    }
  }
  return target;
}

static void set_triplanar_height_image(bNode *tri, Image *ima)
{
  if (!tri) {
    return;
  }
  ID *new_id = ima ? &ima->id : nullptr;
  if (tri->id == new_id) {
    return;
  }
  if (tri->id) {
    id_us_min(tri->id);
  }
  tri->id = new_id;
  if (tri->id) {
    id_us_plus(tri->id);
  }
}

static bNode *ensure_triplanar_node(HDRPGraphInfo &info)
{
  bNodeTree *ntree = info.ntree;
  if (!ntree) {
    return nullptr;
  }
  if (!info.triplanar) {
    bNode *anchor = (info.is_unlit && info.emission_node) ? info.emission_node : info.principled;
    const float bx = anchor ? anchor->location[0] : 0.0f;
    const float by = anchor ? anchor->location[1] : 200.0f;
    info.triplanar = get_or_create_named_node(
        ntree, "du_hdrp_triplanar", SH_NODE_TRIPLANAR, bx - 1080.0f, by - 120.0f);
    if (info.triplanar && info.mapping) {
      float sc[3] = {1.0f, 1.0f, 1.0f};
      float loc[3] = {0.0f, 0.0f, 0.0f};
      get_sock_vec(sock_in_c(info.mapping, "Scale"), sc, 1.0f);
      get_sock_vec(sock_in_c(info.mapping, "Location"), loc, 0.0f);
      const float tri_sc[3] = {sc[0], sc[1], sc[1]};
      const float tri_loc[3] = {loc[0], loc[1], 0.0f};
      set_sock_vec(sock_in(info.triplanar, "Tiling"), tri_sc);
      set_sock_vec(sock_in(info.triplanar, "Offset"), tri_loc);
    }
    if (info.triplanar && info.height_tex && info.height_tex->id) {
      set_triplanar_height_image(info.triplanar, reinterpret_cast<Image *>(info.height_tex->id));
    }
  }
  return info.triplanar;
}

static void connect_tex_to_mapping(HDRPGraphInfo &info, bNode *tex, const bool detail)
{
  if (!tex || !info.ntree) {
    return;
  }
  bNodeSocket *vin = sock_in(tex, "Vector");
  if (!vin) {
    return;
  }
  if (!detail && info.triplanar) {
    replace_link(info.ntree, info.triplanar, sock_out(info.triplanar, "Vector"), tex, vin);
  }
  else if (!detail && info.mapping) {
    replace_link(info.ntree, info.mapping, sock_out(info.mapping, "Vector"), tex, vin);
  }
  else if (detail && info.detail_mapping) {
    replace_link(
        info.ntree, info.detail_mapping, sock_out(info.detail_mapping, "Vector"), tex, vin);
  }
}

static bNode *ensure_mix_mul(
    bNodeTree *ntree, const char *name, const float x, const float y)
{
  bNode *n = get_or_create_named_node(ntree, name, SH_NODE_MIX, x, y);
  if (n && n->storage) {
    NodeShaderMix *mix = static_cast<NodeShaderMix *>(n->storage);
    mix->data_type = SOCK_RGBA;
    mix->blend_type = MA_RAMP_MULT;
    mix->clamp_factor = 1;
    mix->clamp_result = 0;
  }
  return n;
}

static void tag_ntree_dirty(Material *ma)
{
  if (ma && ma->nodetree) {
    BKE_ntree_update_tag_all(ma->nodetree);
  }
}

static void rna_HDRPMaterial_update(Main *bmain, Scene * /*scene*/, PointerRNA *ptr)
{
  Material *ma = id_cast<Material *>(ptr->owner_id);
  if (!ma) {
    return;
  }
  if (ma->nodetree && bmain) {
    BKE_ntree_update_after_single_tree_change(*bmain, *ma->nodetree);
  }
  DEG_id_tag_update(&ma->id, ID_RECALC_SHADING | ID_RECALC_SYNC_TO_EVAL);
  WM_main_add_notifier(NC_MATERIAL | ND_SHADING_LINKS, ma);
  WM_main_add_notifier(NC_OBJECT | ND_DRAW, nullptr);
}

static void rna_HDRPMaterial_ui_update(Main * /*bmain*/, Scene * /*scene*/, PointerRNA *ptr)
{
  Material *ma = id_cast<Material *>(ptr->owner_id);
  if (ma) {
    WM_main_add_notifier(NC_MATERIAL | ND_SHADING, ma);
  }
}

static void sync_hdrp_blend_transp(Material *ma, HDRPGraphInfo &info);

/* Rebuilds Base Color chain cleanly: BaseTex * BaseColor -> AO Mul -> Detail Mix -> Target. */
static void rebuild_base_color_chain(Material *ma, HDRPGraphInfo &info)
{
  bNodeTree *ntree = info.ntree;
  bNode *target = info.is_unlit ? info.emission_node : info.principled;
  if (!ntree || !target) {
    return;
  }
  bNodeSocket *dst = sock_in(target, info.is_unlit ? "Color" : "Base Color");
  if (!dst) {
    return;
  }
  const float bx = target->location[0];
  const float by = target->location[1];

  float tint[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  if (info.base_mul) {
    get_sock_rgba(sock_in(info.base_mul, "B_Color"), tint, 1.0f);
  }
  else if (info.base_tex) {
    /* Untinted Base Map uses neutral white; never let stale (0.8, 0.8, 0.8) socket default
     * resurrect du_hdrp_base_mul or darken assigned maps. */
    tint[0] = tint[1] = tint[2] = tint[3] = 1.0f;
  }
  else {
    get_sock_rgba(dst, tint, 0.8f);
  }

  bNode *tail = nullptr;
  bNodeSocket *tail_out = nullptr;

  if (info.base_tex) {
    const bool white_tint = (fabsf(tint[0] - 1.0f) < 1e-4f && fabsf(tint[1] - 1.0f) < 1e-4f &&
                             fabsf(tint[2] - 1.0f) < 1e-4f);
    if (white_tint && !info.base_mul) {
      tail = info.base_tex;
      tail_out = sock_out(info.base_tex, "Color");
    }
    else {
      if (!info.base_mul) {
        info.base_mul = ensure_mix_mul(ntree, "du_hdrp_base_mul", bx - 500.0f, by + 180.0f);
        set_sock_float(sock_in(info.base_mul, "Factor_Float"), 1.0f);
        set_sock_rgba(sock_in(info.base_mul, "B_Color"), tint);
      }
      replace_link(ntree,
                   info.base_tex,
                   sock_out(info.base_tex, "Color"),
                   info.base_mul,
                   sock_in(info.base_mul, "A_Color"));
      tail = info.base_mul;
      tail_out = sock_out(info.base_mul, "Result_Color");
    }
  }

  /* AO Multiply (Separate AO map OR Mask Map G channel). */
  bNode *ao_src = nullptr;
  bNodeSocket *ao_out = nullptr;
  const int wf = hdrp_idp_get_int(
      ma, IDP_WORKFLOW, info.detected_mask_workflow ? HDRP_WF_MASK_MAP : HDRP_WF_SEPARATE);
  if (wf == HDRP_WF_MASK_MAP && info.mask_sep) {
    ao_src = info.mask_ao_mr ? info.mask_ao_mr : info.mask_sep;
    ao_out = sock_out(ao_src, info.mask_ao_mr ? "Result" : "Green");
  }
  else if (info.ao_tex) {
    ao_src = info.ao_tex;
    ao_out = sock_out(info.ao_tex, "Color");
  }

  if (ao_src && ao_out) {
    if (!info.ao_mul) {
      info.ao_mul = ensure_mix_mul(ntree, "du_hdrp_ao_mul", bx - 300.0f, by + 180.0f);
      set_sock_float(sock_in(info.ao_mul, "Factor_Float"), 1.0f);
      set_sock_rgba(sock_in(info.ao_mul, "A_Color"), tint);
    }
    if (tail && tail_out) {
      replace_link(ntree, tail, tail_out, info.ao_mul, sock_in(info.ao_mul, "A_Color"));
    }
    else {
      bke::node_remove_socket_links(*ntree, *sock_in(info.ao_mul, "A_Color"));
      set_sock_rgba(sock_in(info.ao_mul, "A_Color"), tint);
    }
    replace_link(ntree, ao_src, ao_out, info.ao_mul, sock_in(info.ao_mul, "B_Color"));
    tail = info.ao_mul;
    tail_out = sock_out(info.ao_mul, "Result_Color");
  }
  else if (info.ao_mul) {
    remove_named_node(ntree, "du_hdrp_ao_mul");
    info.ao_mul = nullptr;
  }

  /* Detail Albedo Mix (Linear Light, masked by Mask Map B if present). */
  if (info.detail_albedo_tex && !info.is_unlit) {
    if (!info.detail_albedo_mix) {
      info.detail_albedo_mix = get_or_create_named_node(
          ntree, "du_hdrp_detail_albedo_mix", SH_NODE_MIX, bx - 150.0f, by + 180.0f);
      if (info.detail_albedo_mix && info.detail_albedo_mix->storage) {
        NodeShaderMix *mix = static_cast<NodeShaderMix *>(info.detail_albedo_mix->storage);
        mix->data_type = SOCK_RGBA;
        mix->blend_type = MA_RAMP_LINEAR;
        mix->clamp_factor = 1;
      }
      set_sock_float(sock_in(info.detail_albedo_mix, "Factor_Float"), 0.5f);
    }
    if (tail && tail_out) {
      replace_link(
          ntree, tail, tail_out, info.detail_albedo_mix, sock_in(info.detail_albedo_mix, "A_Color"));
    }
    else {
      bke::node_remove_socket_links(*ntree, *sock_in(info.detail_albedo_mix, "A_Color"));
      set_sock_rgba(sock_in(info.detail_albedo_mix, "A_Color"), tint);
    }
    replace_link(ntree,
                 info.detail_albedo_tex,
                 sock_out(info.detail_albedo_tex, "Color"),
                 info.detail_albedo_mix,
                 sock_in(info.detail_albedo_mix, "B_Color"));
    tail = info.detail_albedo_mix;
    tail_out = sock_out(info.detail_albedo_mix, "Result_Color");
  }
  else if (info.detail_albedo_mix) {
    remove_named_node(ntree, "du_hdrp_detail_albedo_mix");
    info.detail_albedo_mix = nullptr;
  }

  if (tail && tail_out) {
    replace_link(ntree, tail, tail_out, target, dst);
  }
  else {
    bke::node_remove_socket_links(*ntree, *dst);
    set_sock_rgba(dst, tint);
  }
  sync_hdrp_blend_transp(ma, info);
}

/* Rebuilds Normal chain: NormTex -> NormalMap -> optional DetailNormal Mix -> optional Bump -> BSDF. */
static void rebuild_normal_chain(HDRPGraphInfo &info)
{
  if (!info.ntree || !info.principled) {
    return;
  }
  bNodeTree *ntree = info.ntree;
  bNodeSocket *dst = sock_in(info.principled, "Normal");
  if (!dst) {
    return;
  }
  const float bx = info.principled->location[0];
  const float by = info.principled->location[1];

  bNode *tail = nullptr;
  bNodeSocket *tail_out = nullptr;

  if (info.norm_tex) {
    if (!info.norm_map) {
      info.norm_map = get_or_create_named_node(
          ntree, "du_hdrp_norm_map", SH_NODE_NORMAL_MAP, bx - 500.0f, by - 360.0f);
      set_sock_float(sock_in(info.norm_map, "Strength"), 1.0f);
    }
    replace_link(ntree,
                 info.norm_tex,
                 sock_out(info.norm_tex, "Color"),
                 info.norm_map,
                 sock_in(info.norm_map, "Color"));
    tail = info.norm_map;
    tail_out = sock_out(info.norm_map, "Normal");
  }
  else if (info.norm_map && is_hdrp_node(info.norm_map, "du_hdrp_norm_map")) {
    remove_named_node(ntree, "du_hdrp_norm_map");
    info.norm_map = nullptr;
  }

  if (info.detail_norm_tex) {
    if (!info.detail_norm_map) {
      info.detail_norm_map = get_or_create_named_node(
          ntree, "du_hdrp_detail_norm_map", SH_NODE_NORMAL_MAP, bx - 500.0f, by - 580.0f);
      set_sock_float(sock_in(info.detail_norm_map, "Strength"), 1.0f);
    }
    replace_link(ntree,
                 info.detail_norm_tex,
                 sock_out(info.detail_norm_tex, "Color"),
                 info.detail_norm_map,
                 sock_in(info.detail_norm_map, "Color"));
    if (tail && tail_out) {
      if (!info.detail_norm_mix) {
        info.detail_norm_mix = get_or_create_named_node(
            ntree, "du_hdrp_detail_norm_mix", SH_NODE_MIX, bx - 300.0f, by - 460.0f);
        if (info.detail_norm_mix && info.detail_norm_mix->storage) {
          NodeShaderMix *mix = static_cast<NodeShaderMix *>(info.detail_norm_mix->storage);
          mix->data_type = SOCK_VECTOR;
          mix->blend_type = MA_RAMP_BLEND;
          mix->clamp_factor = 1;
        }
        set_sock_float(sock_in(info.detail_norm_mix, "Factor_Float"), 0.5f);
      }
      replace_link(
          ntree, tail, tail_out, info.detail_norm_mix, sock_in(info.detail_norm_mix, "A_Vector"));
      replace_link(ntree,
                   info.detail_norm_map,
                   sock_out(info.detail_norm_map, "Normal"),
                   info.detail_norm_mix,
                   sock_in(info.detail_norm_mix, "B_Vector"));
      tail = info.detail_norm_mix;
      tail_out = sock_out(info.detail_norm_mix, "Result_Vector");
    }
    else {
      tail = info.detail_norm_map;
      tail_out = sock_out(info.detail_norm_map, "Normal");
    }
  }
  else {
    remove_named_node(ntree, "du_hdrp_detail_norm_mix");
    remove_named_node(ntree, "du_hdrp_detail_norm_map");
    info.detail_norm_mix = nullptr;
    info.detail_norm_map = nullptr;
  }

  if (info.bump) {
    if (tail && tail_out) {
      replace_link(ntree, tail, tail_out, info.bump, sock_in(info.bump, "Normal"));
    }
    else {
      bke::node_remove_socket_links(*ntree, *sock_in(info.bump, "Normal"));
    }
    tail = info.bump;
    tail_out = sock_out(info.bump, "Normal");
  }

  if (tail && tail_out) {
    replace_link(ntree, tail, tail_out, info.principled, dst);
  }
  else {
    bke::node_remove_socket_links(*ntree, *dst);
  }
}

/* Rebuilds Mask Map (HDRP RGBA: R=Metal, G=AO, B=Detail, A=Smoothness). */
static void reconcile_mask_map(Material *ma, HDRPGraphInfo &info, Image *ima)
{
  bNodeTree *ntree = info.ntree;
  if (!ntree || !info.principled) {
    return;
  }
  const float bx = info.principled->location[0];
  const float by = info.principled->location[1];

  if (!ima) {
    /* Remove Mask Map nodes cleanly and fall back to scalar defaults. */
    remove_named_node(ntree, "du_hdrp_mask_smooth_inv");
    remove_named_node(ntree, "du_hdrp_mask_smooth_mr");
    remove_named_node(ntree, "du_hdrp_mask_ao_mr");
    remove_named_node(ntree, "du_hdrp_mask_metal_mr");
    remove_named_node(ntree, "du_hdrp_mask_sep");
    remove_named_node(ntree, "du_hdrp_mask_tex");
    info.mask_smooth_inv = info.mask_smooth_mr = info.mask_ao_mr = info.mask_metal_mr = nullptr;
    info.mask_sep = info.mask_tex = nullptr;
    bke::node_remove_socket_links(*ntree, *sock_in(info.principled, "Metallic"));
    bke::node_remove_socket_links(*ntree, *sock_in(info.principled, "Roughness"));
    rebuild_base_color_chain(ma, info);
    return;
  }

  if (!info.mask_tex) {
    info.mask_tex = get_or_create_named_node(
        ntree, "du_hdrp_mask_tex", SH_NODE_TEX_IMAGE, bx - 800.0f, by - 80.0f);
  }
  set_tex_node_image(info.mask_tex, ima, false);
  connect_tex_to_mapping(info, info.mask_tex, false);

  if (!info.mask_sep) {
    info.mask_sep = get_or_create_named_node(
        ntree, "du_hdrp_mask_sep", SH_NODE_SEPARATE_COLOR, bx - 600.0f, by - 80.0f);
  }
  replace_link(ntree,
               info.mask_tex,
               sock_out(info.mask_tex, "Color"),
               info.mask_sep,
               sock_in(info.mask_sep, "Color"));

  /* R -> Map Range -> Metallic */
  if (!info.mask_metal_mr) {
    info.mask_metal_mr = get_or_create_named_node(
        ntree, "du_hdrp_mask_metal_mr", SH_NODE_MAP_RANGE, bx - 400.0f, by + 20.0f);
    info.mask_metal_mr->custom2 = 1;
    set_sock_float(sock_in(info.mask_metal_mr, "To Min"), 0.0f);
    set_sock_float(sock_in(info.mask_metal_mr, "To Max"), 1.0f);
  }
  replace_link(ntree,
               info.mask_sep,
               sock_out(info.mask_sep, "Red"),
               info.mask_metal_mr,
               sock_in(info.mask_metal_mr, "Value"));
  replace_link(ntree,
               info.mask_metal_mr,
               sock_out(info.mask_metal_mr, "Result"),
               info.principled,
               sock_in(info.principled, "Metallic"));

  /* G -> Map Range -> AO Multiply */
  if (!info.mask_ao_mr) {
    info.mask_ao_mr = get_or_create_named_node(
        ntree, "du_hdrp_mask_ao_mr", SH_NODE_MAP_RANGE, bx - 400.0f, by + 160.0f);
    info.mask_ao_mr->custom2 = 1;
    set_sock_float(sock_in(info.mask_ao_mr, "To Min"), 0.0f);
    set_sock_float(sock_in(info.mask_ao_mr, "To Max"), 1.0f);
  }
  replace_link(ntree,
               info.mask_sep,
               sock_out(info.mask_sep, "Green"),
               info.mask_ao_mr,
               sock_in(info.mask_ao_mr, "Value"));

  /* A -> Map Range (Smoothness) -> Invert -> Roughness */
  if (!info.mask_smooth_mr) {
    info.mask_smooth_mr = get_or_create_named_node(
        ntree, "du_hdrp_mask_smooth_mr", SH_NODE_MAP_RANGE, bx - 400.0f, by - 140.0f);
    info.mask_smooth_mr->custom2 = 1;
    set_sock_float(sock_in(info.mask_smooth_mr, "To Min"), 0.0f);
    set_sock_float(sock_in(info.mask_smooth_mr, "To Max"), 1.0f);
  }
  if (!info.mask_smooth_inv) {
    info.mask_smooth_inv = get_or_create_named_node(
        ntree, "du_hdrp_mask_smooth_inv", SH_NODE_INVERT, bx - 220.0f, by - 140.0f);
    set_sock_float(sock_in(info.mask_smooth_inv, "Fac"), 1.0f);
  }
  replace_link(ntree,
               info.mask_tex,
               sock_out(info.mask_tex, "Alpha"),
               info.mask_smooth_mr,
               sock_in(info.mask_smooth_mr, "Value"));
  replace_link(ntree,
               info.mask_smooth_mr,
               sock_out(info.mask_smooth_mr, "Result"),
               info.mask_smooth_inv,
               sock_in(info.mask_smooth_inv, "Color"));
  replace_link(ntree,
               info.mask_smooth_inv,
               sock_out(info.mask_smooth_inv, "Color"),
               info.principled,
               sock_in(info.principled, "Roughness"));

  hdrp_idp_set_int(ma, IDP_WORKFLOW, HDRP_WF_MASK_MAP);
  rebuild_base_color_chain(ma, info);
}

/* -------------------------------------------------------------------- */
/* Virtual RNA Getters & Setters */

static int rna_Material_hdrp_ui_mode_get(PointerRNA *ptr)
{
  return hdrp_idp_get_int(static_cast<const Material *>(ptr->data), IDP_UI_MODE, HDRP_UI_CLASSIC);
}

static void rna_Material_hdrp_ui_mode_set(PointerRNA *ptr, int val)
{
  hdrp_idp_set_int(static_cast<Material *>(ptr->data), IDP_UI_MODE, val);
}

static int rna_Material_hdrp_slot_is_custom_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  return info.custom_bits;
}

static int rna_Material_hdrp_surface_type_get(PointerRNA *ptr)
{
  const Material *ma = static_cast<const Material *>(ptr->data);
  return (ma->surface_render_method == MA_SURFACE_METHOD_FORWARD) ? HDRP_SURF_TRANSPARENT :
                                                                    HDRP_SURF_OPAQUE;
}

static void get_hdrp_base_surface_out(HDRPGraphInfo &info, bNode *&r_node, bNodeSocket *&r_sock)
{
  r_node = nullptr;
  r_sock = nullptr;
  if (info.is_unlit) {
    bNode *clip_mix = info.unlit_clip_mix ? info.unlit_clip_mix :
                                            find_named_node(info.ntree, "du_hdrp_unlit_clip_mix");
    if (clip_mix) {
      r_node = clip_mix;
      r_sock = sock_out(clip_mix, "Shader");
    }
    else if (info.emission_node) {
      r_node = info.emission_node;
      r_sock = sock_out(info.emission_node, "Emission");
    }
  }
  else if (info.principled) {
    r_node = info.principled;
    r_sock = sock_out(info.principled, "BSDF");
  }
}

static void sync_multiply_transp_color(HDRPGraphInfo &info, bNode *transp)
{
  if (!info.ntree || !transp) {
    return;
  }
  bNode *color_owner = info.is_unlit ? info.emission_node : info.principled;
  bNodeSocket *bc = color_owner ? sock_in(color_owner, info.is_unlit ? "Color" : "Base Color") :
                                  nullptr;
  bNodeSocket *t_col = sock_in(transp, "Color");
  if (!t_col) {
    return;
  }
  if (bNodeLink *bc_link = find_input_link(info.ntree, bc)) {
    replace_link(info.ntree, bc_link->fromnode, bc_link->fromsock, transp, t_col);
  }
  else {
    bke::node_remove_socket_links(*info.ntree, *t_col);
    float c[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    get_sock_rgba(bc, c, 1.0f);
    set_sock_rgba(t_col, c);
  }
}

static void apply_hdrp_blend_mode(Material *ma, HDRPGraphInfo &info, const int val)
{
  if (!info.ntree || !info.output) {
    return;
  }
  if (!info.is_unlit) {
    ensure_output_and_principled(ma, info);
  }
  bNode *base_sh = nullptr;
  bNodeSocket *base_out = nullptr;
  get_hdrp_base_surface_out(info, base_sh, base_out);
  if (!base_sh || !base_out) {
    return;
  }

  float saved_alpha = 1.0f;
  if (bNode *pm = find_named_node(info.ntree, "du_hdrp_blend_premult")) {
    if (pm->type_legacy == SH_NODE_MIX_SHADER) {
      saved_alpha = get_sock_float(sock_in_idx_c(pm, 0), 1.0f);
    }
    else if (info.principled) {
      saved_alpha = get_sock_float(sock_in_c(info.principled, "Alpha"), 1.0f);
    }
  }
  else if (info.principled) {
    saved_alpha = get_sock_float(sock_in_c(info.principled, "Alpha"), 1.0f);
  }
  saved_alpha = std::clamp(saved_alpha, 0.0f, 1.0f);

  if (val == HDRP_BLEND_MULTIPLY) {
    remove_named_node(info.ntree, "du_hdrp_blend_shader");
    remove_named_node(info.ntree, "du_hdrp_blend_premult");
    remove_named_node(info.ntree, "du_hdrp_premult_inv");
    bNode *transp = get_or_create_named_node(
        info.ntree, "du_hdrp_transp", SH_NODE_BSDF_TRANSPARENT, 0.0f, -60.0f);
    bNode *mix = get_or_create_named_node(
        info.ntree, "du_hdrp_blend_mul", SH_NODE_MIX_SHADER, 180.0f, 120.0f);
    sync_multiply_transp_color(info, transp);
    /* Keep base_sh wired to Mix Shader slot 1 with Fac=1 so inspect_hdrp_graph() preserves all
     * Principled/Unlit getters while outputting pure multiplicative tint transparency. */
    set_sock_float(sock_in_idx(mix, 0), 1.0f);
    replace_link(info.ntree, base_sh, base_out, mix, sock_in_idx(mix, 1));
    replace_link(info.ntree, transp, sock_out(transp, "BSDF"), mix, sock_in_idx(mix, 2));
    replace_link(
        info.ntree, mix, sock_out(mix, "Shader"), info.output, sock_in(info.output, "Surface"));
    info.blend_shader = mix;
  }
  else if (val == HDRP_BLEND_ADDITIVE) {
    remove_named_node(info.ntree, "du_hdrp_blend_mul");
    remove_named_node(info.ntree, "du_hdrp_blend_premult");
    remove_named_node(info.ntree, "du_hdrp_premult_inv");
    bNode *transp = get_or_create_named_node(
        info.ntree, "du_hdrp_transp", SH_NODE_BSDF_TRANSPARENT, 0.0f, -60.0f);
    if (bNodeSocket *t_col = sock_in(transp, "Color")) {
      bke::node_remove_socket_links(*info.ntree, *t_col);
      const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
      set_sock_rgba(t_col, white);
    }
    bNode *add = get_or_create_named_node(
        info.ntree, "du_hdrp_blend_shader", SH_NODE_ADD_SHADER, 180.0f, 120.0f);
    replace_link(info.ntree, base_sh, base_out, add, sock_in_idx(add, 0));
    replace_link(info.ntree, transp, sock_out(transp, "BSDF"), add, sock_in_idx(add, 1));
    replace_link(
        info.ntree, add, sock_out(add, "Shader"), info.output, sock_in(info.output, "Surface"));
    info.blend_shader = add;
  }
  else if (val == HDRP_BLEND_PREMULTIPLY) {
    remove_named_node(info.ntree, "du_hdrp_blend_shader");
    remove_named_node(info.ntree, "du_hdrp_blend_mul");
    bNode *transp = get_or_create_named_node(
        info.ntree, "du_hdrp_transp", SH_NODE_BSDF_TRANSPARENT, 0.0f, -60.0f);
    bNodeSocket *t_col = sock_in(transp, "Color");
    if (info.principled && !info.alpha_clip) {
      bNodeSocket *a_in = sock_in(info.principled, "Alpha");
      if (a_in) {
        if (bNodeLink *a_link = find_input_link(info.ntree, a_in)) {
          if (a_link->fromnode == info.base_tex) {
            bke::node_remove_socket_links(*info.ntree, *a_in);
          }
        }
        /* Keep Principled.Alpha = 1.0 so BSDF never emits a duplicate (1-a)*Transparent term. */
        set_sock_float(a_in, 1.0f);
      }
    }
    if (info.base_tex) {
      if (bNode *old_pm = find_named_node(info.ntree, "du_hdrp_blend_premult")) {
        if (old_pm->type_legacy != SH_NODE_ADD_SHADER) {
          remove_named_node(info.ntree, "du_hdrp_blend_premult");
        }
      }
      bNode *add = get_or_create_named_node(
          info.ntree, "du_hdrp_blend_premult", SH_NODE_ADD_SHADER, 180.0f, 120.0f);
      bNode *inv = get_or_create_named_node(
          info.ntree, "du_hdrp_premult_inv", SH_NODE_INVERT, -180.0f, -60.0f);
      set_sock_float(sock_in(inv, "Fac"), 1.0f);
      replace_link(info.ntree,
                   info.base_tex,
                   sock_out(info.base_tex, "Alpha"),
                   inv,
                   sock_in(inv, "Color"));
      replace_link(info.ntree, inv, sock_out(inv, "Color"), transp, t_col);
      replace_link(info.ntree, base_sh, base_out, add, sock_in_idx(add, 0));
      replace_link(info.ntree, transp, sock_out(transp, "BSDF"), add, sock_in_idx(add, 1));
      replace_link(
          info.ntree, add, sock_out(add, "Shader"), info.output, sock_in(info.output, "Surface"));
      info.blend_shader = add;
    }
    else {
      /* Without Base Map, wire Mix Shader(Fac=a, Transparent(1), base_sh(Alpha=1)) so output is
       * a*BSDF + (1-a)*Transparent (exact energy 1.0, never 2*(1-a)). */
      remove_named_node(info.ntree, "du_hdrp_premult_inv");
      if (bNode *old_pm = find_named_node(info.ntree, "du_hdrp_blend_premult")) {
        if (old_pm->type_legacy != SH_NODE_MIX_SHADER) {
          remove_named_node(info.ntree, "du_hdrp_blend_premult");
        }
      }
      if (t_col) {
        bke::node_remove_socket_links(*info.ntree, *t_col);
        const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        set_sock_rgba(t_col, white);
      }
      bNode *mix = get_or_create_named_node(
          info.ntree, "du_hdrp_blend_premult", SH_NODE_MIX_SHADER, 180.0f, 120.0f);
      set_sock_float(sock_in_idx(mix, 0), saved_alpha);
      replace_link(info.ntree, transp, sock_out(transp, "BSDF"), mix, sock_in_idx(mix, 1));
      replace_link(info.ntree, base_sh, base_out, mix, sock_in_idx(mix, 2));
      replace_link(
          info.ntree, mix, sock_out(mix, "Shader"), info.output, sock_in(info.output, "Surface"));
      info.blend_shader = mix;
    }
  }
  else {
    remove_named_node(info.ntree, "du_hdrp_blend_shader");
    remove_named_node(info.ntree, "du_hdrp_blend_mul");
    remove_named_node(info.ntree, "du_hdrp_blend_premult");
    remove_named_node(info.ntree, "du_hdrp_premult_inv");
    remove_named_node(info.ntree, "du_hdrp_transp");
    info.blend_shader = nullptr;
    replace_link(info.ntree, base_sh, base_out, info.output, sock_in(info.output, "Surface"));
    if (info.principled && !info.alpha_clip &&
        ma->surface_render_method == MA_SURFACE_METHOD_FORWARD)
    {
      bNodeSocket *a_in = sock_in(info.principled, "Alpha");
      if (info.base_tex) {
        if (a_in && !find_input_link(info.ntree, a_in)) {
          replace_link(
              info.ntree, info.base_tex, sock_out(info.base_tex, "Alpha"), info.principled, a_in);
        }
      }
      else if (a_in && !find_input_link(info.ntree, a_in)) {
        set_sock_float(a_in, saved_alpha);
      }
    }
  }
}

static void sync_hdrp_blend_transp(Material *ma, HDRPGraphInfo &info)
{
  if (!info.ntree || !info.output || !info.blend_shader) {
    return;
  }
  if (is_hdrp_node(info.blend_shader, "du_hdrp_blend_mul")) {
    if (bNode *transp = find_named_node(info.ntree, "du_hdrp_transp")) {
      sync_multiply_transp_color(info, transp);
    }
  }
  else if (is_hdrp_node(info.blend_shader, "du_hdrp_blend_premult")) {
    apply_hdrp_blend_mode(ma, info, HDRP_BLEND_PREMULTIPLY);
  }
}

static void rna_Material_hdrp_surface_type_set(PointerRNA *ptr, int val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (val == HDRP_SURF_TRANSPARENT) {
    ma->surface_render_method = MA_SURFACE_METHOD_FORWARD;
    const int saved_blend = hdrp_idp_get_int(ma, IDP_BLEND_MODE, HDRP_BLEND_ALPHA);
    if (saved_blend != HDRP_BLEND_ALPHA) {
      apply_hdrp_blend_mode(ma, info, saved_blend);
    }
    else if (info.principled && info.base_tex && !info.alpha_clip) {
      bNodeSocket *a_in = sock_in(info.principled, "Alpha");
      if (a_in && !find_input_link(info.ntree, a_in)) {
        replace_link(
            info.ntree, info.base_tex, sock_out(info.base_tex, "Alpha"), info.principled, a_in);
      }
    }
  }
  else {
    ma->surface_render_method = MA_SURFACE_METHOD_DEFERRED;
    if (info.ntree) {
      remove_named_node(info.ntree, "du_hdrp_blend_shader");
      remove_named_node(info.ntree, "du_hdrp_blend_mul");
      remove_named_node(info.ntree, "du_hdrp_blend_premult");
      remove_named_node(info.ntree, "du_hdrp_premult_inv");
      remove_named_node(info.ntree, "du_hdrp_transp");
      info.blend_shader = nullptr;
      bNode *base_sh = nullptr;
      bNodeSocket *base_out = nullptr;
      get_hdrp_base_surface_out(info, base_sh, base_out);
      if (info.output && base_sh && base_out) {
        replace_link(
            info.ntree, base_sh, base_out, info.output, sock_in(info.output, "Surface"));
      }
    }
    if (info.principled && !info.alpha_clip) {
      bNodeSocket *a_in = sock_in(info.principled, "Alpha");
      if (a_in) {
        if (bNodeLink *a_link = find_input_link(info.ntree, a_in)) {
          if (a_link->fromnode == info.base_tex) {
            bke::node_remove_socket_links(*info.ntree, *a_in);
          }
        }
        if (!find_input_link(info.ntree, a_in)) {
          set_sock_float(a_in, 1.0f);
        }
      }
    }
  }
  tag_ntree_dirty(ma);
}

static int rna_Material_hdrp_blend_mode_get(PointerRNA *ptr)
{
  const Material *ma = static_cast<const Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (info.blend_shader) {
    if (is_hdrp_node(info.blend_shader, "du_hdrp_blend_premult")) {
      return HDRP_BLEND_PREMULTIPLY;
    }
    if (is_hdrp_node(info.blend_shader, "du_hdrp_blend_mul")) {
      return HDRP_BLEND_MULTIPLY;
    }
    if (info.blend_shader->type_legacy == SH_NODE_ADD_SHADER) {
      return HDRP_BLEND_ADDITIVE;
    }
    if (info.blend_shader->type_legacy == SH_NODE_MIX_SHADER) {
      return hdrp_idp_get_int(ma, IDP_BLEND_MODE, HDRP_BLEND_MULTIPLY);
    }
    return hdrp_idp_get_int(ma, IDP_BLEND_MODE, HDRP_BLEND_ALPHA);
  }
  if (info.root_shader && info.root_shader->type_legacy == SH_NODE_BSDF_TRANSPARENT) {
    return HDRP_BLEND_MULTIPLY;
  }
  return hdrp_idp_get_int(ma, IDP_BLEND_MODE, HDRP_BLEND_ALPHA);
}

static void rna_Material_hdrp_blend_mode_set(PointerRNA *ptr, int val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  hdrp_idp_set_int(ma, IDP_BLEND_MODE, val);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  apply_hdrp_blend_mode(ma, info, val);
  tag_ntree_dirty(ma);
}

static bool rna_Material_hdrp_alpha_clip_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  return info.alpha_clip != nullptr;
}

static void rna_Material_hdrp_alpha_clip_set(PointerRNA *ptr, bool val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (!info.ntree) {
    return;
  }
  if (info.is_unlit && info.emission_node) {
    const int cur_blend = (ma->surface_render_method == MA_SURFACE_METHOD_FORWARD &&
                           info.blend_shader != nullptr) ?
                              rna_Material_hdrp_blend_mode_get(ptr) :
                              HDRP_BLEND_ALPHA;
    if (val) {
      if (!info.alpha_clip) {
        info.alpha_clip = get_or_create_named_node(
            info.ntree,
            "du_hdrp_alpha_clip",
            SH_NODE_MATH,
            info.emission_node->location[0] - 320.0f,
            info.emission_node->location[1] - 220.0f);
        info.alpha_clip->custom1 = NODE_MATH_GREATER_THAN;
        set_sock_float(sock_in_idx(info.alpha_clip, 0), 1.0f);
        set_sock_float(sock_in_idx(info.alpha_clip, 1), 0.5f);
      }
      if (info.base_tex) {
        replace_link(info.ntree,
                     info.base_tex,
                     sock_out(info.base_tex, "Alpha"),
                     info.alpha_clip,
                     sock_in_idx(info.alpha_clip, 0));
      }
      else {
        bNodeSocket *a0 = sock_in_idx(info.alpha_clip, 0);
        if (a0 && !find_input_link(info.ntree, a0)) {
          set_sock_float(a0, 1.0f);
        }
      }
      bNode *clip_transp = get_or_create_named_node(
          info.ntree,
          "du_hdrp_unlit_clip_transp",
          SH_NODE_BSDF_TRANSPARENT,
          info.emission_node->location[0],
          info.emission_node->location[1] - 180.0f);
      if (bNodeSocket *ct_col = sock_in(clip_transp, "Color")) {
        bke::node_remove_socket_links(*info.ntree, *ct_col);
        const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        set_sock_rgba(ct_col, white);
      }
      bNode *clip_mix = get_or_create_named_node(
          info.ntree,
          "du_hdrp_unlit_clip_mix",
          SH_NODE_MIX_SHADER,
          info.emission_node->location[0] + 180.0f,
          info.emission_node->location[1]);
      info.unlit_clip_mix = clip_mix;
      replace_link(
          info.ntree, info.alpha_clip, sock_out(info.alpha_clip, "Value"), clip_mix, sock_in_idx(clip_mix, 0));
      replace_link(
          info.ntree, clip_transp, sock_out(clip_transp, "BSDF"), clip_mix, sock_in_idx(clip_mix, 1));
      replace_link(info.ntree,
                   info.emission_node,
                   sock_out(info.emission_node, "Emission"),
                   clip_mix,
                   sock_in_idx(clip_mix, 2));
      if (cur_blend != HDRP_BLEND_ALPHA) {
        apply_hdrp_blend_mode(ma, info, cur_blend);
      }
      else if (info.output) {
        replace_link(info.ntree,
                     clip_mix,
                     sock_out(clip_mix, "Shader"),
                     info.output,
                     sock_in(info.output, "Surface"));
      }
    }
    else {
      remove_named_node(info.ntree, "du_hdrp_unlit_clip_mix");
      remove_named_node(info.ntree, "du_hdrp_unlit_clip_transp");
      info.unlit_clip_mix = nullptr;
      if (info.alpha_clip && is_hdrp_node(info.alpha_clip, "du_hdrp_alpha_clip")) {
        remove_named_node(info.ntree, "du_hdrp_alpha_clip");
      }
      info.alpha_clip = nullptr;
      if (cur_blend != HDRP_BLEND_ALPHA) {
        apply_hdrp_blend_mode(ma, info, cur_blend);
      }
      else if (info.output) {
        replace_link(info.ntree,
                     info.emission_node,
                     sock_out(info.emission_node, "Emission"),
                     info.output,
                     sock_in(info.output, "Surface"));
      }
    }
    tag_ntree_dirty(ma);
    return;
  }

  if (!ensure_output_and_principled(ma, info)) {
    return;
  }
  bNodeSocket *a_in = sock_in(info.principled, "Alpha");
  if (!a_in) {
    return;
  }
  if (val) {
    if (!info.alpha_clip) {
      info.alpha_clip = get_or_create_named_node(
          info.ntree,
          "du_hdrp_alpha_clip",
          SH_NODE_MATH,
          info.principled->location[0] - 320.0f,
          info.principled->location[1] - 220.0f);
      info.alpha_clip->custom1 = NODE_MATH_GREATER_THAN;
      set_sock_float(sock_in_idx(info.alpha_clip, 0), 1.0f);
      set_sock_float(sock_in_idx(info.alpha_clip, 1), 0.5f);
    }
    if (info.base_tex) {
      replace_link(info.ntree,
                   info.base_tex,
                   sock_out(info.base_tex, "Alpha"),
                   info.alpha_clip,
                   sock_in_idx(info.alpha_clip, 0));
    }
    else {
      bNodeSocket *a0 = sock_in_idx(info.alpha_clip, 0);
      if (a0 && !find_input_link(info.ntree, a0)) {
        set_sock_float(a0, 1.0f);
      }
    }
    replace_link(
        info.ntree, info.alpha_clip, sock_out(info.alpha_clip, "Value"), info.principled, a_in);
  }
  else {
    if (info.alpha_clip) {
      if (is_hdrp_node(info.alpha_clip, "du_hdrp_alpha_clip")) {
        remove_named_node(info.ntree, "du_hdrp_alpha_clip");
      }
      else {
        bke::node_remove_socket_links(*info.ntree, *a_in);
      }
      set_sock_float(a_in, 1.0f);
    }
  }
  tag_ntree_dirty(ma);
}

static float rna_Material_hdrp_alpha_threshold_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  if (const bNodeSocket *s1 = sock_in_idx_c(info.alpha_clip, 1)) {
    return get_sock_float(s1, 0.5f);
  }
  return 0.5f;
}

static void rna_Material_hdrp_alpha_threshold_set(PointerRNA *ptr, float val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (bNodeSocket *s1 = sock_in_idx(info.alpha_clip, 1)) {
    set_sock_float(s1, std::clamp(val, 0.0f, 1.0f));
    tag_ntree_dirty(ma);
  }
}

static bool rna_Material_hdrp_double_sided_get(PointerRNA *ptr)
{
  const Material *ma = static_cast<const Material *>(ptr->data);
  return (ma->blend_flag & MA_BL_CULL_BACKFACE) == 0;
}

static void rna_Material_hdrp_double_sided_set(PointerRNA *ptr, bool val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  if (val) {
    ma->blend_flag &= ~MA_BL_CULL_BACKFACE;
  }
  else {
    ma->blend_flag |= MA_BL_CULL_BACKFACE;
  }
}

static int rna_Material_hdrp_material_type_get(PointerRNA *ptr)
{
  const Material *ma = static_cast<const Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (info.is_unlit) {
    return HDRP_MAT_UNLIT;
  }
  const int saved = hdrp_idp_get_int(ma, IDP_MAT_TYPE, -1);
  if (saved >= HDRP_MAT_STANDARD && saved <= HDRP_MAT_GLASS) {
    return saved;
  }
  if (info.principled) {
    if (get_sock_float(sock_in_c(info.principled, "Transmission Weight"), 0.0f) > 0.01f) {
      return HDRP_MAT_GLASS;
    }
    if (get_sock_float(sock_in_c(info.principled, "Subsurface Weight"), 0.0f) > 0.01f) {
      return get_sock_bool(sock_in_c(info.principled, "Thin Wall"), false) ? HDRP_MAT_TRANSLUCENT :
                                                                             HDRP_MAT_SSS;
    }
  }
  return HDRP_MAT_STANDARD;
}

static void rna_Material_hdrp_material_type_set(PointerRNA *ptr, int val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  hdrp_idp_set_int(ma, IDP_MAT_TYPE, val);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (!info.ntree) {
    return;
  }

  const bool was_unlit = info.is_unlit;
  const bool had_alpha_clip = (info.alpha_clip != nullptr);
  const int cur_blend = (ma->surface_render_method == MA_SURFACE_METHOD_FORWARD &&
                         info.blend_shader != nullptr) ?
                            rna_Material_hdrp_blend_mode_get(ptr) :
                            HDRP_BLEND_ALPHA;
  float cur_color[4] = {0.8f, 0.8f, 0.8f, 1.0f};
  if (info.base_mul) {
    get_sock_rgba(sock_in_c(info.base_mul, "B_Color"), cur_color, 1.0f);
  }
  else if (info.base_tex) {
    cur_color[0] = cur_color[1] = cur_color[2] = cur_color[3] = 1.0f;
  }
  else if (info.ao_mul) {
    get_sock_rgba(sock_in_c(info.ao_mul, "A_Color"), cur_color, 0.8f);
  }
  else if (was_unlit && info.emission_node) {
    get_sock_rgba(sock_in_c(info.emission_node, "Color"), cur_color, 1.0f);
  }
  else if (info.principled) {
    get_sock_rgba(sock_in_c(info.principled, "Base Color"), cur_color, 0.8f);
  }

  if (val == HDRP_MAT_UNLIT) {
    if (!info.emission_node) {
      info.emission_node = get_or_create_named_node(
          info.ntree, "du_hdrp_unlit", SH_NODE_EMISSION, 0.0f, 200.0f);
    }
    if (!info.emission_node) {
      return;
    }
    info.is_unlit = true;
    /* Preserve solid Base Color / Base Map / tint / AO when transitioning from Lit to Unlit. */
    set_sock_rgba(sock_in(info.emission_node, "Color"), cur_color);
    if (had_alpha_clip && info.alpha_clip) {
      if (info.principled) {
        if (bNodeSocket *p_a = sock_in(info.principled, "Alpha")) {
          bke::node_remove_socket_links(*info.ntree, *p_a);
          set_sock_float(p_a, 1.0f);
        }
      }
      bNode *clip_transp = get_or_create_named_node(
          info.ntree,
          "du_hdrp_unlit_clip_transp",
          SH_NODE_BSDF_TRANSPARENT,
          info.emission_node->location[0],
          info.emission_node->location[1] - 180.0f);
      if (bNodeSocket *ct_col = sock_in(clip_transp, "Color")) {
        bke::node_remove_socket_links(*info.ntree, *ct_col);
        const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        set_sock_rgba(ct_col, white);
      }
      bNode *clip_mix = get_or_create_named_node(
          info.ntree,
          "du_hdrp_unlit_clip_mix",
          SH_NODE_MIX_SHADER,
          info.emission_node->location[0] + 180.0f,
          info.emission_node->location[1]);
      info.unlit_clip_mix = clip_mix;
      replace_link(info.ntree,
                   info.alpha_clip,
                   sock_out(info.alpha_clip, "Value"),
                   clip_mix,
                   sock_in_idx(clip_mix, 0));
      replace_link(
          info.ntree, clip_transp, sock_out(clip_transp, "BSDF"), clip_mix, sock_in_idx(clip_mix, 1));
      replace_link(info.ntree,
                   info.emission_node,
                   sock_out(info.emission_node, "Emission"),
                   clip_mix,
                   sock_in_idx(clip_mix, 2));
    }
    if (cur_blend != HDRP_BLEND_ALPHA) {
      apply_hdrp_blend_mode(ma, info, cur_blend);
    }
    else if (info.output) {
      bNode *base_sh = nullptr;
      bNodeSocket *base_out = nullptr;
      get_hdrp_base_surface_out(info, base_sh, base_out);
      if (base_sh && base_out) {
        replace_link(
            info.ntree, base_sh, base_out, info.output, sock_in(info.output, "Surface"));
      }
    }
    rebuild_base_color_chain(ma, info);
    tag_ntree_dirty(ma);
    return;
  }

  remove_named_node(info.ntree, "du_hdrp_unlit_clip_mix");
  remove_named_node(info.ntree, "du_hdrp_unlit_clip_transp");
  info.unlit_clip_mix = nullptr;
  info.is_unlit = false;

  bNode *bsdf = ensure_output_and_principled(ma, info);
  if (!bsdf) {
    return;
  }
  if (was_unlit) {
    /* Preserve Base Map / Base Color / tint / AO / Alpha Clip when returning from Unlit to Lit. */
    set_sock_rgba(sock_in(bsdf, "Base Color"), cur_color);
    if (had_alpha_clip && info.alpha_clip) {
      replace_link(info.ntree,
                   info.alpha_clip,
                   sock_out(info.alpha_clip, "Value"),
                   bsdf,
                   sock_in(bsdf, "Alpha"));
    }
    else if (ma->surface_render_method == MA_SURFACE_METHOD_FORWARD && info.base_tex &&
             cur_blend == HDRP_BLEND_ALPHA)
    {
      replace_link(info.ntree,
                   info.base_tex,
                   sock_out(info.base_tex, "Alpha"),
                   bsdf,
                   sock_in(bsdf, "Alpha"));
    }
    rebuild_base_color_chain(ma, info);
  }
  if (cur_blend != HDRP_BLEND_ALPHA) {
    apply_hdrp_blend_mode(ma, info, cur_blend);
  }
  else if (info.output && info.root_shader != bsdf) {
    replace_link(info.ntree, bsdf, sock_out(bsdf, "BSDF"), info.output, sock_in(info.output, "Surface"));
  }
  if (val == HDRP_MAT_STANDARD) {
    set_sock_float(sock_in(bsdf, "Subsurface Weight"), 0.0f);
    set_sock_float(sock_in(bsdf, "Transmission Weight"), 0.0f);
    set_sock_bool(sock_in(bsdf, "Thin Wall"), false);
  }
  else if (val == HDRP_MAT_SSS) {
    bsdf->custom2 = SHD_SUBSURFACE_RANDOM_WALK_SKIN;
    set_sock_float(sock_in(bsdf, "Subsurface Weight"), 1.0f);
    const float rad[3] = {1.0f, 0.2f, 0.1f};
    set_sock_vec(sock_in(bsdf, "Subsurface Radius"), rad);
    set_sock_float(sock_in(bsdf, "Subsurface Scale"), 0.008f);
    set_sock_float(sock_in(bsdf, "Subsurface IOR"), 1.4f);
    set_sock_float(sock_in(bsdf, "Transmission Weight"), 0.0f);
    set_sock_bool(sock_in(bsdf, "Thin Wall"), false);
  }
  else if (val == HDRP_MAT_TRANSLUCENT) {
    set_sock_bool(sock_in(bsdf, "Thin Wall"), true);
    set_sock_float(sock_in(bsdf, "Subsurface Weight"), 0.5f);
    set_sock_float(sock_in(bsdf, "Transmission Weight"), 0.0f);
  }
  else if (val == HDRP_MAT_GLASS) {
    set_sock_float(sock_in(bsdf, "Transmission Weight"), 1.0f);
    set_sock_float(sock_in(bsdf, "Roughness"), 0.04f);
    set_sock_float(sock_in(bsdf, "IOR"), 1.45f);
    set_sock_float(sock_in(bsdf, "Subsurface Weight"), 0.0f);
    ma->blend_flag |= MA_BL_SS_REFRACTION;
  }
  tag_ntree_dirty(ma);
}

static int rna_Material_hdrp_workflow_mode_get(PointerRNA *ptr)
{
  const Material *ma = static_cast<const Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (info.detected_mask_workflow) {
    return HDRP_WF_MASK_MAP;
  }
  return hdrp_idp_get_int(ma, IDP_WORKFLOW, HDRP_WF_SEPARATE);
}

static void rna_Material_hdrp_workflow_mode_set(PointerRNA *ptr, int val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  hdrp_idp_set_int(ma, IDP_WORKFLOW, val);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (val == HDRP_WF_SEPARATE && info.mask_tex) {
    reconcile_mask_map(ma, info, nullptr);
  }
  tag_ntree_dirty(ma);
}

/* Base Map / Color / Alpha */
static PointerRNA rna_Material_hdrp_base_map_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  return RNA_id_pointer_create(info.base_tex ? info.base_tex->id : nullptr);
}

static void rna_Material_hdrp_base_map_set(PointerRNA *ptr, PointerRNA val, ReportList * /*reports*/)
{
  Material *ma = static_cast<Material *>(ptr->data);
  Image *ima = static_cast<Image *>(val.data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  bNode *target = info.is_unlit ? info.emission_node : ensure_output_and_principled(ma, info);
  if (!target) {
    return;
  }
  if (ima) {
    if (!info.base_tex) {
      info.base_tex = get_or_create_named_node(
          info.ntree,
          "du_hdrp_base_tex",
          SH_NODE_TEX_IMAGE,
          target->location[0] - 800.0f,
          target->location[1] + 220.0f);
    }
    set_tex_node_image(info.base_tex, ima, true);
    connect_tex_to_mapping(info, info.base_tex, false);
    /* Reset underlying Base Color default to white so stale (0.8, 0.8, 0.8) never darkens maps
     * or resurrects du_hdrp_base_mul when rebuild_base_color_chain() runs. */
    const float white_rgba[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    set_sock_rgba(sock_in(target, info.is_unlit ? "Color" : "Base Color"), white_rgba);
    if (info.alpha_clip) {
      replace_link(info.ntree,
                   info.base_tex,
                   sock_out(info.base_tex, "Alpha"),
                   info.alpha_clip,
                   sock_in_idx(info.alpha_clip, 0));
    }
    else if (!info.is_unlit && info.principled &&
             ma->surface_render_method == MA_SURFACE_METHOD_FORWARD &&
             !is_hdrp_node(info.blend_shader, "du_hdrp_blend_premult"))
    {
      replace_link(info.ntree,
                   info.base_tex,
                   sock_out(info.base_tex, "Alpha"),
                   info.principled,
                   sock_in(info.principled, "Alpha"));
    }
  }
  else {
    float saved[4] = {0.8f, 0.8f, 0.8f, 1.0f};
    if (info.base_mul) {
      get_sock_rgba(sock_in(info.base_mul, "B_Color"), saved, 0.8f);
      remove_named_node(info.ntree, "du_hdrp_base_mul");
      info.base_mul = nullptr;
    }
    if (info.base_tex) {
      if (is_hdrp_node(info.base_tex, "du_hdrp_base_tex")) {
        remove_named_node(info.ntree, "du_hdrp_base_tex");
      }
      info.base_tex = nullptr;
    }
    if (info.alpha_clip) {
      if (bNodeSocket *a0 = sock_in_idx(info.alpha_clip, 0)) {
        bke::node_remove_socket_links(*info.ntree, *a0);
        set_sock_float(a0, 1.0f);
      }
    }
    bNodeSocket *c_in = sock_in(target, info.is_unlit ? "Color" : "Base Color");
    bke::node_remove_socket_links(*info.ntree, *c_in);
    set_sock_rgba(c_in, saved);
  }
  rebuild_base_color_chain(ma, info);
  tag_ntree_dirty(ma);
}

static void rna_Material_hdrp_base_color_get(PointerRNA *ptr, float values[3])
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  float rgba[4] = {0.8f, 0.8f, 0.8f, 1.0f};
  if (info.base_mul) {
    get_sock_rgba(sock_in_c(info.base_mul, "B_Color"), rgba, 1.0f);
  }
  else if (info.base_tex) {
    rgba[0] = rgba[1] = rgba[2] = 1.0f;
  }
  else if (info.is_unlit && info.emission_node) {
    get_sock_rgba(sock_in_c(info.emission_node, "Color"), rgba, 1.0f);
  }
  else if (info.principled) {
    get_sock_rgba(sock_in_c(info.principled, "Base Color"), rgba, 0.8f);
  }
  copy_v3_v3(values, rgba);
}

static void rna_Material_hdrp_base_color_set(PointerRNA *ptr, const float values[3])
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  bNode *target = info.is_unlit ? info.emission_node : ensure_output_and_principled(ma, info);
  if (!target) {
    return;
  }
  float rgba[4] = {values[0], values[1], values[2], 1.0f};
  if (info.base_tex) {
    const bool white = (fabsf(values[0] - 1.0f) < 1e-4f && fabsf(values[1] - 1.0f) < 1e-4f &&
                        fabsf(values[2] - 1.0f) < 1e-4f);
    if (white) {
      if (info.base_mul) {
        remove_named_node(info.ntree, "du_hdrp_base_mul");
        info.base_mul = nullptr;
      }
      const float white_rgba[4] = {1.0f, 1.0f, 1.0f, 1.0f};
      set_sock_rgba(sock_in(target, info.is_unlit ? "Color" : "Base Color"), white_rgba);
    }
    else {
      if (!info.base_mul) {
        info.base_mul = ensure_mix_mul(info.ntree,
                                       "du_hdrp_base_mul",
                                       target->location[0] - 500.0f,
                                       target->location[1] + 180.0f);
        set_sock_float(sock_in(info.base_mul, "Factor_Float"), 1.0f);
      }
      set_sock_rgba(sock_in(info.base_mul, "B_Color"), rgba);
    }
    rebuild_base_color_chain(ma, info);
  }
  else {
    set_sock_rgba(sock_in(target, info.is_unlit ? "Color" : "Base Color"), rgba);
    if (info.ao_mul) {
      set_sock_rgba(sock_in(info.ao_mul, "A_Color"), rgba);
    }
    sync_hdrp_blend_transp(ma, info);
  }
  tag_ntree_dirty(ma);
}

static float rna_Material_hdrp_base_alpha_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  if (info.blend_shader && is_hdrp_node(info.blend_shader, "du_hdrp_blend_premult") &&
      info.blend_shader->type_legacy == SH_NODE_MIX_SHADER)
  {
    return get_sock_float(sock_in_idx_c(info.blend_shader, 0), 1.0f);
  }
  if (info.principled) {
    return get_sock_float(sock_in_c(info.principled, "Alpha"), 1.0f);
  }
  return 1.0f;
}

static void rna_Material_hdrp_base_alpha_set(PointerRNA *ptr, float val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  const float a = std::clamp(val, 0.0f, 1.0f);
  if (info.blend_shader && is_hdrp_node(info.blend_shader, "du_hdrp_blend_premult")) {
    if (info.blend_shader->type_legacy == SH_NODE_MIX_SHADER) {
      set_sock_float(sock_in_idx(info.blend_shader, 0), a);
    }
    if (info.principled && !info.alpha_clip) {
      set_sock_float(sock_in(info.principled, "Alpha"), 1.0f);
    }
    tag_ntree_dirty(ma);
    return;
  }
  if (!info.is_unlit && ensure_output_and_principled(ma, info)) {
    set_sock_float(sock_in(info.principled, "Alpha"), a);
    tag_ntree_dirty(ma);
  }
}

/* Mask Map (HDRP) + Remapping */
static PointerRNA rna_Material_hdrp_mask_map_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  return RNA_id_pointer_create(info.mask_tex ? info.mask_tex->id : nullptr);
}

static void rna_Material_hdrp_mask_map_set(PointerRNA *ptr, PointerRNA val, ReportList * /*reports*/)
{
  Material *ma = static_cast<Material *>(ptr->data);
  Image *ima = static_cast<Image *>(val.data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (!ensure_output_and_principled(ma, info)) {
    return;
  }
  reconcile_mask_map(ma, info, ima);
  tag_ntree_dirty(ma);
}

static void get_mr_minmax(bNode *mr, float values[2])
{
  if (mr && mr->type_legacy == SH_NODE_MAP_RANGE) {
    values[0] = std::clamp(get_sock_float(sock_in_c(mr, "To Min"), 0.0f), 0.0f, 1.0f);
    values[1] = std::clamp(get_sock_float(sock_in_c(mr, "To Max"), 1.0f), 0.0f, 1.0f);
  }
  else {
    values[0] = 0.0f;
    values[1] = 1.0f;
  }
}

static void set_mr_minmax(Material *ma, bNode *mr, const float values[2])
{
  if (mr && mr->type_legacy == SH_NODE_MAP_RANGE) {
    set_sock_float(sock_in(mr, "To Min"), std::clamp(values[0], 0.0f, 1.0f));
    set_sock_float(sock_in(mr, "To Max"), std::clamp(values[1], 0.0f, 1.0f));
    tag_ntree_dirty(ma);
  }
}

static void rna_Material_hdrp_metallic_remap_get(PointerRNA *ptr, float values[2])
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  get_mr_minmax(info.mask_metal_mr, values);
}

static void rna_Material_hdrp_metallic_remap_set(PointerRNA *ptr, const float values[2])
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  set_mr_minmax(ma, info.mask_metal_mr, values);
}

static void rna_Material_hdrp_smoothness_remap_get(PointerRNA *ptr, float values[2])
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  get_mr_minmax(info.mask_smooth_mr, values);
}

static void rna_Material_hdrp_smoothness_remap_set(PointerRNA *ptr, const float values[2])
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  set_mr_minmax(ma, info.mask_smooth_mr, values);
}

static void rna_Material_hdrp_ao_remap_get(PointerRNA *ptr, float values[2])
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  get_mr_minmax(info.mask_ao_mr, values);
}

static void rna_Material_hdrp_ao_remap_set(PointerRNA *ptr, const float values[2])
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  set_mr_minmax(ma, info.mask_ao_mr, values);
}

/* Separate PBR: Metallic */
static PointerRNA rna_Material_hdrp_metallic_map_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  return RNA_id_pointer_create(info.metal_tex ? info.metal_tex->id : nullptr);
}

static void rna_Material_hdrp_metallic_map_set(PointerRNA *ptr,
                                               PointerRNA val,
                                               ReportList * /*reports*/)
{
  Material *ma = static_cast<Material *>(ptr->data);
  Image *ima = static_cast<Image *>(val.data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (!ensure_output_and_principled(ma, info)) {
    return;
  }
  bNodeSocket *m_in = sock_in(info.principled, "Metallic");
  if (ima) {
    if (!info.metal_tex) {
      info.metal_tex = get_or_create_named_node(
          info.ntree,
          "du_hdrp_metal_tex",
          SH_NODE_TEX_IMAGE,
          info.principled->location[0] - 800.0f,
          info.principled->location[1] + 20.0f);
    }
    set_tex_node_image(info.metal_tex, ima, false);
    connect_tex_to_mapping(info, info.metal_tex, false);
    replace_link(info.ntree, info.metal_tex, sock_out(info.metal_tex, "Color"), info.principled, m_in);
  }
  else {
    remove_named_node(info.ntree, "du_hdrp_metal_mul");
    if (info.metal_tex && is_hdrp_node(info.metal_tex, "du_hdrp_metal_tex")) {
      remove_named_node(info.ntree, "du_hdrp_metal_tex");
    }
    bke::node_remove_socket_links(*info.ntree, *m_in);
    set_sock_float(m_in, 0.0f);
  }
  tag_ntree_dirty(ma);
}

static float rna_Material_hdrp_metallic_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  if (const bNodeSocket *s1 = sock_in_idx_c(info.metal_mul, 1)) {
    return get_sock_float(s1, 1.0f);
  }
  if (info.principled) {
    return get_sock_float(sock_in_c(info.principled, "Metallic"), 0.0f);
  }
  return 0.0f;
}

static void rna_Material_hdrp_metallic_set(PointerRNA *ptr, float val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (!ensure_output_and_principled(ma, info)) {
    return;
  }
  const float v = std::clamp(val, 0.0f, 1.0f);
  if (info.metal_tex) {
    if (!info.metal_mul) {
      info.metal_mul = get_or_create_named_node(
          info.ntree,
          "du_hdrp_metal_mul",
          SH_NODE_MATH,
          info.principled->location[0] - 420.0f,
          info.principled->location[1] + 20.0f);
      info.metal_mul->custom1 = NODE_MATH_MULTIPLY;
    }
    replace_link(info.ntree,
                 info.metal_tex,
                 sock_out(info.metal_tex, "Color"),
                 info.metal_mul,
                 sock_in_idx(info.metal_mul, 0));
    set_sock_float(sock_in_idx(info.metal_mul, 1), v);
    replace_link(info.ntree,
                 info.metal_mul,
                 sock_out(info.metal_mul, "Value"),
                 info.principled,
                 sock_in(info.principled, "Metallic"));
  }
  else {
    set_sock_float(sock_in(info.principled, "Metallic"), v);
  }
  tag_ntree_dirty(ma);
}

/* Separate PBR: Roughness / Smoothness / Normal Alpha -> Roughness */
static bool rna_Material_hdrp_use_smoothness_get(PointerRNA *ptr)
{
  const Material *ma = static_cast<const Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (info.detected_smoothness) {
    return true;
  }
  return hdrp_idp_get_int(ma, IDP_USE_SMOOTH, 0) != 0;
}

static void rna_Material_hdrp_use_smoothness_set(PointerRNA *ptr, bool val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  hdrp_idp_set_int(ma, IDP_USE_SMOOTH, val ? 1 : 0);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (info.principled && info.rough_tex) {
    bNodeSocket *r_in = sock_in(info.principled, "Roughness");
    bNode *src = info.rough_mul ? info.rough_mul : info.rough_tex;
    bNodeSocket *src_out = info.rough_mul ? sock_out(info.rough_mul, "Value") :
                                            sock_out(info.rough_tex, "Color");
    if (val) {
      if (!info.rough_inv) {
        info.rough_inv = get_or_create_named_node(
            info.ntree,
            "du_hdrp_rough_inv",
            SH_NODE_INVERT,
            info.principled->location[0] - 260.0f,
            info.principled->location[1] - 140.0f);
        set_sock_float(sock_in(info.rough_inv, "Fac"), 1.0f);
      }
      replace_link(info.ntree, src, src_out, info.rough_inv, sock_in(info.rough_inv, "Color"));
      replace_link(
          info.ntree, info.rough_inv, sock_out(info.rough_inv, "Color"), info.principled, r_in);
    }
    else {
      remove_named_node(info.ntree, "du_hdrp_rough_inv");
      replace_link(info.ntree, src, src_out, info.principled, r_in);
    }
    tag_ntree_dirty(ma);
  }
}

static bool rna_Material_hdrp_rough_from_norm_alpha_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  return info.detected_norm_alpha_rough;
}

static void rna_Material_hdrp_rough_from_norm_alpha_set(PointerRNA *ptr, bool val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (!ensure_output_and_principled(ma, info)) {
    return;
  }
  bNodeSocket *r_in = sock_in(info.principled, "Roughness");
  if (val && info.norm_tex) {
    if (!info.norm_alpha_inv) {
      info.norm_alpha_inv = get_or_create_named_node(
          info.ntree,
          "du_hdrp_norm_alpha_inv",
          SH_NODE_INVERT,
          info.principled->location[0] - 260.0f,
          info.principled->location[1] - 260.0f);
      set_sock_float(sock_in(info.norm_alpha_inv, "Fac"), 1.0f);
    }
    replace_link(info.ntree,
                 info.norm_tex,
                 sock_out(info.norm_tex, "Alpha"),
                 info.norm_alpha_inv,
                 sock_in(info.norm_alpha_inv, "Color"));
    replace_link(info.ntree,
                 info.norm_alpha_inv,
                 sock_out(info.norm_alpha_inv, "Color"),
                 info.principled,
                 r_in);
  }
  else {
    remove_named_node(info.ntree, "du_hdrp_norm_alpha_inv");
    if (info.detected_norm_alpha_rough && r_in) {
      bke::node_remove_socket_links(*info.ntree, *r_in);
      set_sock_float(r_in, 0.72f);
    }
  }
  tag_ntree_dirty(ma);
}

static PointerRNA rna_Material_hdrp_roughness_map_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  return RNA_id_pointer_create(info.rough_tex ? info.rough_tex->id : nullptr);
}

static void rna_Material_hdrp_roughness_map_set(PointerRNA *ptr,
                                                PointerRNA val,
                                                ReportList * /*reports*/)
{
  Material *ma = static_cast<Material *>(ptr->data);
  Image *ima = static_cast<Image *>(val.data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (!ensure_output_and_principled(ma, info)) {
    return;
  }
  bNodeSocket *r_in = sock_in(info.principled, "Roughness");
  if (ima) {
    remove_named_node(info.ntree, "du_hdrp_norm_alpha_inv");
    if (!info.rough_tex) {
      info.rough_tex = get_or_create_named_node(
          info.ntree,
          "du_hdrp_rough_tex",
          SH_NODE_TEX_IMAGE,
          info.principled->location[0] - 800.0f,
          info.principled->location[1] - 140.0f);
    }
    set_tex_node_image(info.rough_tex, ima, false);
    connect_tex_to_mapping(info, info.rough_tex, false);
    bNode *src = info.rough_tex;
    bNodeSocket *src_out = sock_out(info.rough_tex, "Color");
    if (info.rough_mul) {
      replace_link(info.ntree,
                   info.rough_tex,
                   sock_out(info.rough_tex, "Color"),
                   info.rough_mul,
                   sock_in_idx(info.rough_mul, 0));
      src = info.rough_mul;
      src_out = sock_out(info.rough_mul, "Value");
    }
    if (hdrp_idp_get_int(ma, IDP_USE_SMOOTH, 0) != 0 || info.detected_smoothness ||
        info.rough_inv != nullptr)
    {
      if (!info.rough_inv) {
        info.rough_inv = get_or_create_named_node(
            info.ntree,
            "du_hdrp_rough_inv",
            SH_NODE_INVERT,
            info.principled->location[0] - 260.0f,
            info.principled->location[1] - 140.0f);
        set_sock_float(sock_in(info.rough_inv, "Fac"), 1.0f);
      }
      replace_link(info.ntree, src, src_out, info.rough_inv, sock_in(info.rough_inv, "Color"));
      replace_link(
          info.ntree, info.rough_inv, sock_out(info.rough_inv, "Color"), info.principled, r_in);
    }
    else {
      replace_link(info.ntree, src, src_out, info.principled, r_in);
    }
  }
  else {
    remove_named_node(info.ntree, "du_hdrp_rough_mul");
    remove_named_node(info.ntree, "du_hdrp_rough_inv");
    if (info.rough_tex && is_hdrp_node(info.rough_tex, "du_hdrp_rough_tex")) {
      remove_named_node(info.ntree, "du_hdrp_rough_tex");
    }
    bke::node_remove_socket_links(*info.ntree, *r_in);
    set_sock_float(r_in, 0.5f);
  }
  tag_ntree_dirty(ma);
}

static float rna_Material_hdrp_roughness_get(PointerRNA *ptr)
{
  const Material *ma = static_cast<const Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  const bool as_smooth = info.detected_smoothness || (hdrp_idp_get_int(ma, IDP_USE_SMOOTH, 0) != 0);
  if (const bNodeSocket *s1 = sock_in_idx_c(info.rough_mul, 1)) {
    return get_sock_float(s1, 1.0f);
  }
  if (info.rough_tex && !info.detected_norm_alpha_rough) {
    return 1.0f;
  }
  const float r = info.principled ? get_sock_float(sock_in_c(info.principled, "Roughness"), 0.5f) :
                                    0.5f;
  return as_smooth ? (1.0f - r) : r;
}

static void rna_Material_hdrp_roughness_set(PointerRNA *ptr, float val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (!ensure_output_and_principled(ma, info)) {
    return;
  }
  const bool as_smooth = info.detected_smoothness || (hdrp_idp_get_int(ma, IDP_USE_SMOOTH, 0) != 0);
  const float v = std::clamp(val, 0.0f, 1.0f);
  if (info.rough_tex && !info.detected_norm_alpha_rough) {
    if (!info.rough_mul) {
      info.rough_mul = get_or_create_named_node(
          info.ntree,
          "du_hdrp_rough_mul",
          SH_NODE_MATH,
          info.principled->location[0] - 420.0f,
          info.principled->location[1] - 140.0f);
      info.rough_mul->custom1 = NODE_MATH_MULTIPLY;
    }
    replace_link(info.ntree,
                 info.rough_tex,
                 sock_out(info.rough_tex, "Color"),
                 info.rough_mul,
                 sock_in_idx(info.rough_mul, 0));
    set_sock_float(sock_in_idx(info.rough_mul, 1), v);
    if (info.rough_inv) {
      replace_link(info.ntree,
                   info.rough_mul,
                   sock_out(info.rough_mul, "Value"),
                   info.rough_inv,
                   sock_in(info.rough_inv, "Color"));
    }
    else {
      replace_link(info.ntree,
                   info.rough_mul,
                   sock_out(info.rough_mul, "Value"),
                   info.principled,
                   sock_in(info.principled, "Roughness"));
    }
  }
  else {
    set_sock_float(sock_in(info.principled, "Roughness"), as_smooth ? (1.0f - v) : v);
  }
  tag_ntree_dirty(ma);
}

/* AO Map + Strength */
static PointerRNA rna_Material_hdrp_ao_map_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  return RNA_id_pointer_create(info.ao_tex ? info.ao_tex->id : nullptr);
}

static void rna_Material_hdrp_ao_map_set(PointerRNA *ptr, PointerRNA val, ReportList * /*reports*/)
{
  Material *ma = static_cast<Material *>(ptr->data);
  Image *ima = static_cast<Image *>(val.data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (!ensure_output_and_principled(ma, info)) {
    return;
  }
  if (ima) {
    if (!info.ao_tex) {
      info.ao_tex = get_or_create_named_node(
          info.ntree,
          "du_hdrp_ao_tex",
          SH_NODE_TEX_IMAGE,
          info.principled->location[0] - 800.0f,
          info.principled->location[1] + 440.0f);
    }
    set_tex_node_image(info.ao_tex, ima, false);
    connect_tex_to_mapping(info, info.ao_tex, false);
  }
  else {
    if (info.ao_tex && is_hdrp_node(info.ao_tex, "du_hdrp_ao_tex")) {
      remove_named_node(info.ntree, "du_hdrp_ao_tex");
    }
    info.ao_tex = nullptr;
  }
  rebuild_base_color_chain(ma, info);
  tag_ntree_dirty(ma);
}

static float rna_Material_hdrp_ao_strength_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  if (info.ao_mul) {
    return get_sock_float(sock_in_c(info.ao_mul, "Factor_Float"), 1.0f);
  }
  return 1.0f;
}

static void rna_Material_hdrp_ao_strength_set(PointerRNA *ptr, float val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (info.ao_mul) {
    set_sock_float(sock_in(info.ao_mul, "Factor_Float"), std::clamp(val, 0.0f, 1.0f));
    tag_ntree_dirty(ma);
  }
}

/* Normal Map + Strength */
static PointerRNA rna_Material_hdrp_normal_map_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  return RNA_id_pointer_create(info.norm_tex ? info.norm_tex->id : nullptr);
}

static void rna_Material_hdrp_normal_map_set(PointerRNA *ptr,
                                             PointerRNA val,
                                             ReportList * /*reports*/)
{
  Material *ma = static_cast<Material *>(ptr->data);
  Image *ima = static_cast<Image *>(val.data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (!ensure_output_and_principled(ma, info)) {
    return;
  }
  if (ima) {
    if (!info.norm_tex) {
      info.norm_tex = get_or_create_named_node(
          info.ntree,
          "du_hdrp_norm_tex",
          SH_NODE_TEX_IMAGE,
          info.principled->location[0] - 800.0f,
          info.principled->location[1] - 360.0f);
    }
    set_tex_node_image(info.norm_tex, ima, false);
    connect_tex_to_mapping(info, info.norm_tex, false);
  }
  else {
    remove_named_node(info.ntree, "du_hdrp_norm_alpha_inv");
    if (info.norm_tex && is_hdrp_node(info.norm_tex, "du_hdrp_norm_tex")) {
      remove_named_node(info.ntree, "du_hdrp_norm_tex");
    }
    info.norm_tex = nullptr;
  }
  rebuild_normal_chain(info);
  tag_ntree_dirty(ma);
}

static float rna_Material_hdrp_normal_strength_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  if (info.norm_map) {
    return get_sock_float(sock_in_c(info.norm_map, "Strength"), 1.0f);
  }
  return 1.0f;
}

static void rna_Material_hdrp_normal_strength_set(PointerRNA *ptr, float val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (info.norm_map) {
    set_sock_float(sock_in(info.norm_map, "Strength"), std::max(val, 0.0f));
    tag_ntree_dirty(ma);
  }
}

/* Height Map + Mode + Amplitude */
static int rna_Material_hdrp_height_mode_get(PointerRNA *ptr)
{
  const Material *ma = static_cast<const Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (info.disp) {
    return HDRP_HEIGHT_DISPLACEMENT;
  }
  if (info.bump) {
    return HDRP_HEIGHT_BUMP;
  }
  return hdrp_idp_get_int(ma, IDP_HEIGHT_MODE, HDRP_HEIGHT_BUMP);
}

static void apply_height_mode(Material *ma, HDRPGraphInfo &info, const int val)
{
  if (!info.height_tex || !ensure_output_and_principled(ma, info)) {
    return;
  }
  if (val == HDRP_HEIGHT_DISPLACEMENT) {
    remove_named_node(info.ntree, "du_hdrp_bump");
    info.bump = nullptr;
    if (!info.disp) {
      info.disp = get_or_create_named_node(
          info.ntree,
          "du_hdrp_disp",
          SH_NODE_DISPLACEMENT,
          info.output->location[0] - 260.0f,
          info.output->location[1] - 220.0f);
      set_sock_float(sock_in(info.disp, "Scale"), 0.05f);
    }
    replace_link(info.ntree,
                 info.height_tex,
                 sock_out(info.height_tex, "Color"),
                 info.disp,
                 sock_in(info.disp, "Height"));
    replace_link(info.ntree,
                 info.disp,
                 sock_out(info.disp, "Displacement"),
                 info.output,
                 sock_in(info.output, "Displacement"));
  }
  else {
    remove_named_node(info.ntree, "du_hdrp_disp");
    if (info.output) {
      if (bNodeSocket *disp_in = sock_in(info.output, "Displacement")) {
        bke::node_remove_socket_links(*info.ntree, *disp_in);
      }
    }
    info.disp = nullptr;
    if (!info.bump) {
      info.bump = get_or_create_named_node(
          info.ntree,
          "du_hdrp_bump",
          SH_NODE_BUMP,
          info.principled->location[0] - 260.0f,
          info.principled->location[1] - 360.0f);
      set_sock_float(sock_in(info.bump, "Distance"), 0.05f);
    }
    replace_link(info.ntree,
                 info.height_tex,
                 sock_out(info.height_tex, "Color"),
                 info.bump,
                 sock_in(info.bump, "Height"));
  }
  rebuild_normal_chain(info);
  tag_ntree_dirty(ma);
}

static void rna_Material_hdrp_height_mode_set(PointerRNA *ptr, int val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  hdrp_idp_set_int(ma, IDP_HEIGHT_MODE, val);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  apply_height_mode(ma, info, val);
}

static PointerRNA rna_Material_hdrp_height_map_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  return RNA_id_pointer_create(info.height_tex ? info.height_tex->id : nullptr);
}

static void rna_Material_hdrp_height_map_set(PointerRNA *ptr,
                                             PointerRNA val,
                                             ReportList * /*reports*/)
{
  Material *ma = static_cast<Material *>(ptr->data);
  Image *ima = static_cast<Image *>(val.data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (!ensure_output_and_principled(ma, info)) {
    return;
  }
  if (ima) {
    if (!info.height_tex) {
      info.height_tex = get_or_create_named_node(
          info.ntree,
          "du_hdrp_height_tex",
          SH_NODE_TEX_IMAGE,
          info.principled->location[0] - 800.0f,
          info.principled->location[1] - 580.0f);
    }
    set_tex_node_image(info.height_tex, ima, false);
    connect_tex_to_mapping(info, info.height_tex, false);
    if (info.triplanar) {
      set_triplanar_height_image(info.triplanar, ima);
    }
    const int mode = info.disp ? HDRP_HEIGHT_DISPLACEMENT :
                     info.bump ? HDRP_HEIGHT_BUMP :
                                 hdrp_idp_get_int(ma, IDP_HEIGHT_MODE, HDRP_HEIGHT_BUMP);
    apply_height_mode(ma, info, mode);
  }
  else {
    remove_named_node(info.ntree, "du_hdrp_bump");
    remove_named_node(info.ntree, "du_hdrp_disp");
    if (info.output) {
      if (bNodeSocket *disp_in = sock_in(info.output, "Displacement")) {
        bke::node_remove_socket_links(*info.ntree, *disp_in);
      }
    }
    if (info.bump && !is_hdrp_node(info.bump, "du_hdrp_bump")) {
      if (bNodeSocket *h_in = sock_in(info.bump, "Height")) {
        bke::node_remove_socket_links(*info.ntree, *h_in);
      }
    }
    if (info.height_tex && is_hdrp_node(info.height_tex, "du_hdrp_height_tex")) {
      remove_named_node(info.ntree, "du_hdrp_height_tex");
    }
    if (info.triplanar && is_hdrp_node(info.triplanar, "du_hdrp_triplanar")) {
      set_triplanar_height_image(info.triplanar, nullptr);
    }
    info.bump = info.disp = info.height_tex = nullptr;
    rebuild_normal_chain(info);
    tag_ntree_dirty(ma);
  }
}

static float rna_Material_hdrp_height_amplitude_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  if (info.disp) {
    return get_sock_float(sock_in_c(info.disp, "Scale"), 0.05f);
  }
  if (info.bump) {
    return get_sock_float(sock_in_c(info.bump, "Distance"), 0.05f);
  }
  return 0.05f;
}

static void rna_Material_hdrp_height_amplitude_set(PointerRNA *ptr, float val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  const float v = std::max(val, 0.0f);
  if (info.disp) {
    set_sock_float(sock_in(info.disp, "Scale"), v);
    tag_ntree_dirty(ma);
  }
  else if (info.bump) {
    set_sock_float(sock_in(info.bump, "Distance"), v);
    tag_ntree_dirty(ma);
  }
}

/* Coat Mask + Weight */
static PointerRNA rna_Material_hdrp_coat_map_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  return RNA_id_pointer_create(info.coat_tex ? info.coat_tex->id : nullptr);
}

static void rna_Material_hdrp_coat_map_set(PointerRNA *ptr,
                                           PointerRNA val,
                                           ReportList * /*reports*/)
{
  Material *ma = static_cast<Material *>(ptr->data);
  Image *ima = static_cast<Image *>(val.data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (!ensure_output_and_principled(ma, info)) {
    return;
  }
  bNodeSocket *c_in = sock_in(info.principled, "Coat Weight");
  if (ima) {
    if (!info.coat_tex) {
      info.coat_tex = get_or_create_named_node(
          info.ntree,
          "du_hdrp_coat_tex",
          SH_NODE_TEX_IMAGE,
          info.principled->location[0] - 800.0f,
          info.principled->location[1] - 800.0f);
    }
    set_tex_node_image(info.coat_tex, ima, false);
    connect_tex_to_mapping(info, info.coat_tex, false);
    replace_link(info.ntree, info.coat_tex, sock_out(info.coat_tex, "Color"), info.principled, c_in);
  }
  else {
    if (info.coat_tex && is_hdrp_node(info.coat_tex, "du_hdrp_coat_tex")) {
      remove_named_node(info.ntree, "du_hdrp_coat_tex");
    }
    bke::node_remove_socket_links(*info.ntree, *c_in);
    set_sock_float(c_in, 0.0f);
  }
  tag_ntree_dirty(ma);
}

static float rna_Material_hdrp_coat_weight_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  return info.principled ? get_sock_float(sock_in_c(info.principled, "Coat Weight"), 0.0f) : 0.0f;
}

static void rna_Material_hdrp_coat_weight_set(PointerRNA *ptr, float val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (ensure_output_and_principled(ma, info)) {
    set_sock_float(sock_in(info.principled, "Coat Weight"), std::clamp(val, 0.0f, 1.0f));
    tag_ntree_dirty(ma);
  }
}

/* Subsurface Map + Weight/Scale/Radius */
static PointerRNA rna_Material_hdrp_sss_map_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  return RNA_id_pointer_create(info.sss_tex ? info.sss_tex->id : nullptr);
}

static void rna_Material_hdrp_sss_map_set(PointerRNA *ptr, PointerRNA val, ReportList * /*reports*/)
{
  Material *ma = static_cast<Material *>(ptr->data);
  Image *ima = static_cast<Image *>(val.data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (!ensure_output_and_principled(ma, info)) {
    return;
  }
  bNodeSocket *s_in = sock_in(info.principled, "Subsurface Weight");
  if (ima) {
    if (!info.sss_tex) {
      info.sss_tex = get_or_create_named_node(
          info.ntree,
          "du_hdrp_sss_tex",
          SH_NODE_TEX_IMAGE,
          info.principled->location[0] - 800.0f,
          info.principled->location[1] - 1020.0f);
    }
    set_tex_node_image(info.sss_tex, ima, false);
    connect_tex_to_mapping(info, info.sss_tex, false);
    replace_link(info.ntree, info.sss_tex, sock_out(info.sss_tex, "Color"), info.principled, s_in);
  }
  else {
    if (info.sss_tex && is_hdrp_node(info.sss_tex, "du_hdrp_sss_tex")) {
      remove_named_node(info.ntree, "du_hdrp_sss_tex");
    }
    bke::node_remove_socket_links(*info.ntree, *s_in);
    set_sock_float(s_in, 0.0f);
  }
  tag_ntree_dirty(ma);
}

/* Detail Albedo / Normal */
static PointerRNA rna_Material_hdrp_detail_albedo_map_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  return RNA_id_pointer_create(info.detail_albedo_tex ? info.detail_albedo_tex->id : nullptr);
}

static void rna_Material_hdrp_detail_albedo_map_set(PointerRNA *ptr,
                                                    PointerRNA val,
                                                    ReportList * /*reports*/)
{
  Material *ma = static_cast<Material *>(ptr->data);
  Image *ima = static_cast<Image *>(val.data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (!ensure_output_and_principled(ma, info)) {
    return;
  }
  if (ima) {
    if (!info.detail_albedo_tex) {
      info.detail_albedo_tex = get_or_create_named_node(
          info.ntree,
          "du_hdrp_detail_albedo_tex",
          SH_NODE_TEX_IMAGE,
          info.principled->location[0] - 800.0f,
          info.principled->location[1] + 660.0f);
    }
    set_tex_node_image(info.detail_albedo_tex, ima, true);
    connect_tex_to_mapping(info, info.detail_albedo_tex, true);
  }
  else {
    if (info.detail_albedo_tex &&
        is_hdrp_node(info.detail_albedo_tex, "du_hdrp_detail_albedo_tex"))
    {
      remove_named_node(info.ntree, "du_hdrp_detail_albedo_tex");
    }
    info.detail_albedo_tex = nullptr;
  }
  rebuild_base_color_chain(ma, info);
  tag_ntree_dirty(ma);
}

static float rna_Material_hdrp_detail_albedo_scale_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  if (info.detail_albedo_mix) {
    return get_sock_float(sock_in_c(info.detail_albedo_mix, "Factor_Float"), 0.5f);
  }
  return 0.5f;
}

static void rna_Material_hdrp_detail_albedo_scale_set(PointerRNA *ptr, float val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (info.detail_albedo_mix) {
    set_sock_float(sock_in(info.detail_albedo_mix, "Factor_Float"), std::clamp(val, 0.0f, 1.0f));
    tag_ntree_dirty(ma);
  }
}

static PointerRNA rna_Material_hdrp_detail_normal_map_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  return RNA_id_pointer_create(info.detail_norm_tex ? info.detail_norm_tex->id : nullptr);
}

static void rna_Material_hdrp_detail_normal_map_set(PointerRNA *ptr,
                                                    PointerRNA val,
                                                    ReportList * /*reports*/)
{
  Material *ma = static_cast<Material *>(ptr->data);
  Image *ima = static_cast<Image *>(val.data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (!ensure_output_and_principled(ma, info)) {
    return;
  }
  if (ima) {
    if (!info.detail_norm_tex) {
      info.detail_norm_tex = get_or_create_named_node(
          info.ntree,
          "du_hdrp_detail_norm_tex",
          SH_NODE_TEX_IMAGE,
          info.principled->location[0] - 800.0f,
          info.principled->location[1] - 1240.0f);
    }
    set_tex_node_image(info.detail_norm_tex, ima, false);
    connect_tex_to_mapping(info, info.detail_norm_tex, true);
  }
  else {
    if (info.detail_norm_tex && is_hdrp_node(info.detail_norm_tex, "du_hdrp_detail_norm_tex")) {
      remove_named_node(info.ntree, "du_hdrp_detail_norm_tex");
    }
    info.detail_norm_tex = nullptr;
  }
  rebuild_normal_chain(info);
  tag_ntree_dirty(ma);
}

static float rna_Material_hdrp_detail_normal_scale_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  if (info.detail_norm_map) {
    return get_sock_float(sock_in_c(info.detail_norm_map, "Strength"), 1.0f);
  }
  return 1.0f;
}

static void rna_Material_hdrp_detail_normal_scale_set(PointerRNA *ptr, float val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (info.detail_norm_map) {
    set_sock_float(sock_in(info.detail_norm_map, "Strength"), std::max(val, 0.0f));
    tag_ntree_dirty(ma);
  }
}

/* Tiling & Offset (Base + Detail) */
static void connect_all_base_tex_to_mapping(HDRPGraphInfo &info)
{
  bNode *texs[] = {info.base_tex,
                   info.mask_tex,
                   info.metal_tex,
                   info.rough_tex,
                   info.ao_tex,
                   info.norm_tex,
                   info.height_tex,
                   info.coat_tex,
                   info.sss_tex,
                   info.emis_tex};
  for (bNode *t : texs) {
    if (t) {
      connect_tex_to_mapping(info, t, false);
    }
  }
}

static void rna_Material_hdrp_tiling_get(PointerRNA *ptr, float values[2])
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  float sc[3] = {1.0f, 1.0f, 1.0f};
  if (info.triplanar) {
    get_sock_vec(sock_in_c(info.triplanar, "Tiling"), sc, 1.0f);
  }
  else if (info.mapping) {
    get_sock_vec(sock_in_c(info.mapping, "Scale"), sc, 1.0f);
  }
  values[0] = sc[0];
  values[1] = sc[1];
}

static void rna_Material_hdrp_tiling_set(PointerRNA *ptr, const float values[2])
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (!info.ntree) {
    return;
  }
  if (info.triplanar) {
    const float sc[3] = {values[0], values[1], values[1]};
    set_sock_vec(sock_in(info.triplanar, "Tiling"), sc);
    connect_all_base_tex_to_mapping(info);
    tag_ntree_dirty(ma);
    return;
  }
  bNode *mp = ensure_mapping_node(info, false);
  if (!mp) {
    return;
  }
  const float sc[3] = {values[0], values[1], 1.0f};
  set_sock_vec(sock_in(mp, "Scale"), sc);
  connect_all_base_tex_to_mapping(info);
  tag_ntree_dirty(ma);
}

static void rna_Material_hdrp_offset_get(PointerRNA *ptr, float values[2])
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  float loc[3] = {0.0f, 0.0f, 0.0f};
  if (info.triplanar) {
    get_sock_vec(sock_in_c(info.triplanar, "Offset"), loc, 0.0f);
  }
  else if (info.mapping) {
    get_sock_vec(sock_in_c(info.mapping, "Location"), loc, 0.0f);
  }
  values[0] = loc[0];
  values[1] = loc[1];
}

static void rna_Material_hdrp_offset_set(PointerRNA *ptr, const float values[2])
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (!info.ntree) {
    return;
  }
  if (info.triplanar) {
    const float loc[3] = {values[0], values[1], 0.0f};
    set_sock_vec(sock_in(info.triplanar, "Offset"), loc);
    connect_all_base_tex_to_mapping(info);
    tag_ntree_dirty(ma);
    return;
  }
  bNode *mp = ensure_mapping_node(info, false);
  if (!mp) {
    return;
  }
  const float loc[3] = {values[0], values[1], 0.0f};
  set_sock_vec(sock_in(mp, "Location"), loc);
  connect_all_base_tex_to_mapping(info);
  tag_ntree_dirty(ma);
}

/* Triplanar / Planar Mapping Mode & Controls */
static int rna_Material_hdrp_mapping_mode_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  if (!info.triplanar || !info.triplanar->storage) {
    return HDRP_MAPPING_UV;
  }
  const auto *st = static_cast<const NodeShaderTriplanar *>(info.triplanar->storage);
  return (st->projection == SHD_TRIPLANAR_PROJ_TRIPLANAR) ? HDRP_MAPPING_TRIPLANAR :
                                                            HDRP_MAPPING_PLANAR;
}

static void rna_Material_hdrp_mapping_mode_set(PointerRNA *ptr, int val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (!info.ntree) {
    return;
  }
  if (!info.is_unlit && !ensure_output_and_principled(ma, info)) {
    return;
  }
  if (val == HDRP_MAPPING_UV) {
    if (info.triplanar) {
      float sc[3] = {1.0f, 1.0f, 1.0f};
      float loc[3] = {0.0f, 0.0f, 0.0f};
      get_sock_vec(sock_in_c(info.triplanar, "Tiling"), sc, 1.0f);
      get_sock_vec(sock_in_c(info.triplanar, "Offset"), loc, 0.0f);
      const bool non_default = (std::abs(sc[0] - 1.0f) > 1e-4f || std::abs(sc[1] - 1.0f) > 1e-4f ||
                                std::abs(loc[0]) > 1e-4f || std::abs(loc[1]) > 1e-4f);
      bNode *tri_old = info.triplanar;
      info.triplanar = nullptr;
      if (non_default || info.mapping) {
        bNode *mp = ensure_mapping_node(info, false);
        if (mp) {
          const float m_sc[3] = {sc[0], sc[1], 1.0f};
          const float m_loc[3] = {loc[0], loc[1], 0.0f};
          set_sock_vec(sock_in(mp, "Scale"), m_sc);
          set_sock_vec(sock_in(mp, "Location"), m_loc);
        }
        connect_all_base_tex_to_mapping(info);
      }
      else {
        bNode *texs[] = {info.base_tex,
                         info.mask_tex,
                         info.metal_tex,
                         info.rough_tex,
                         info.ao_tex,
                         info.norm_tex,
                         info.height_tex,
                         info.coat_tex,
                         info.sss_tex,
                         info.emis_tex};
        for (bNode *t : texs) {
          if (t) {
            if (bNodeSocket *vin = sock_in(t, "Vector")) {
              if (vin->link && vin->link->fromnode == tri_old) {
                bke::node_remove_socket_links(*info.ntree, *vin);
              }
            }
          }
        }
      }
      if (is_hdrp_node(tri_old, "du_hdrp_triplanar")) {
        remove_named_node(info.ntree, "du_hdrp_triplanar");
      }
    }
    tag_ntree_dirty(ma);
    return;
  }

  bNode *tri = ensure_triplanar_node(info);
  if (!tri || !tri->storage) {
    return;
  }
  auto *st = static_cast<NodeShaderTriplanar *>(tri->storage);
  if (val == HDRP_MAPPING_TRIPLANAR) {
    st->projection = SHD_TRIPLANAR_PROJ_TRIPLANAR;
  }
  else {
    if (st->projection == SHD_TRIPLANAR_PROJ_TRIPLANAR) {
      st->projection = SHD_TRIPLANAR_PROJ_PLANAR_Z;
    }
  }
  BKE_ntree_update_tag_node_property(info.ntree, tri);
  connect_all_base_tex_to_mapping(info);
  tag_ntree_dirty(ma);
}

static int rna_Material_hdrp_triplanar_space_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  if (info.triplanar && info.triplanar->storage) {
    return int(static_cast<const NodeShaderTriplanar *>(info.triplanar->storage)->space);
  }
  return SHD_TRIPLANAR_SPACE_WORLD;
}

static void rna_Material_hdrp_triplanar_space_set(PointerRNA *ptr, int val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (info.triplanar && info.triplanar->storage) {
    static_cast<NodeShaderTriplanar *>(info.triplanar->storage)->space = uint8_t(val);
    tag_ntree_dirty(ma);
  }
}

static int rna_Material_hdrp_triplanar_axis_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  if (info.triplanar && info.triplanar->storage) {
    const uint8_t p = static_cast<const NodeShaderTriplanar *>(info.triplanar->storage)->projection;
    if (p == SHD_TRIPLANAR_PROJ_PLANAR_X) {
      return HDRP_PLANAR_AXIS_X;
    }
    if (p == SHD_TRIPLANAR_PROJ_PLANAR_Y) {
      return HDRP_PLANAR_AXIS_Y;
    }
  }
  return HDRP_PLANAR_AXIS_Z;
}

static void rna_Material_hdrp_triplanar_axis_set(PointerRNA *ptr, int val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (info.triplanar && info.triplanar->storage) {
    auto *st = static_cast<NodeShaderTriplanar *>(info.triplanar->storage);
    st->projection = (val == HDRP_PLANAR_AXIS_X) ? SHD_TRIPLANAR_PROJ_PLANAR_X :
                     (val == HDRP_PLANAR_AXIS_Y) ? SHD_TRIPLANAR_PROJ_PLANAR_Y :
                                                   SHD_TRIPLANAR_PROJ_PLANAR_Z;
    BKE_ntree_update_tag_node_property(info.ntree, info.triplanar);
    tag_ntree_dirty(ma);
  }
}

static int rna_Material_hdrp_triplanar_sample_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  if (info.triplanar && info.triplanar->storage) {
    return int(static_cast<const NodeShaderTriplanar *>(info.triplanar->storage)->sample_mode);
  }
  return SHD_TRIPLANAR_SAMPLE_3TAP;
}

static void rna_Material_hdrp_triplanar_sample_set(PointerRNA *ptr, int val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (info.triplanar && info.triplanar->storage) {
    static_cast<NodeShaderTriplanar *>(info.triplanar->storage)->sample_mode = uint8_t(val);
    tag_ntree_dirty(ma);
  }
}

static int rna_Material_hdrp_triplanar_normal_blend_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  if (info.triplanar && info.triplanar->storage) {
    return int(static_cast<const NodeShaderTriplanar *>(info.triplanar->storage)->normal_blend);
  }
  return SHD_TRIPLANAR_NORMAL_WHITEOUT;
}

static void rna_Material_hdrp_triplanar_normal_blend_set(PointerRNA *ptr, int val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (info.triplanar && info.triplanar->storage) {
    static_cast<NodeShaderTriplanar *>(info.triplanar->storage)->normal_blend = uint8_t(val);
    tag_ntree_dirty(ma);
  }
}

static float rna_Material_hdrp_triplanar_blend_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  return info.triplanar ? get_sock_float(sock_in_c(info.triplanar, "Blend"), 4.0f) : 4.0f;
}

static void rna_Material_hdrp_triplanar_blend_set(PointerRNA *ptr, float val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (info.triplanar) {
    set_sock_float(sock_in(info.triplanar, "Blend"), std::clamp(val, 0.01f, 64.0f));
    tag_ntree_dirty(ma);
  }
}

static float rna_Material_hdrp_triplanar_height_contrast_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  return info.triplanar ? get_sock_float(sock_in_c(info.triplanar, "Height Contrast"), 0.0f) :
                          0.0f;
}

static void rna_Material_hdrp_triplanar_height_contrast_set(PointerRNA *ptr, float val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (info.triplanar) {
    set_sock_float(sock_in(info.triplanar, "Height Contrast"), std::clamp(val, 0.0f, 10.0f));
    tag_ntree_dirty(ma);
  }
}

static float rna_Material_hdrp_triplanar_rotation_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  float rot[3] = {0.0f, 0.0f, 0.0f};
  if (info.triplanar) {
    get_sock_vec(sock_in_c(info.triplanar, "Rotation"), rot, 0.0f);
  }
  return rot[2];
}

static void rna_Material_hdrp_triplanar_rotation_set(PointerRNA *ptr, float val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (info.triplanar) {
    const float rot[3] = {val, val, val};
    set_sock_vec(sock_in(info.triplanar, "Rotation"), rot);
    tag_ntree_dirty(ma);
  }
}

static bool rna_Material_hdrp_triplanar_anti_tile_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  if (info.triplanar && info.triplanar->storage) {
    return static_cast<const NodeShaderTriplanar *>(info.triplanar->storage)->anti_tile != 0;
  }
  return false;
}

static void rna_Material_hdrp_triplanar_anti_tile_set(PointerRNA *ptr, bool val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (info.triplanar && info.triplanar->storage) {
    static_cast<NodeShaderTriplanar *>(info.triplanar->storage)->anti_tile = val ? 1 : 0;
    BKE_ntree_update_tag_node_property(info.ntree, info.triplanar);
    tag_ntree_dirty(ma);
  }
}

static float rna_Material_hdrp_triplanar_anti_scale_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  return info.triplanar ? get_sock_float(sock_in_c(info.triplanar, "Anti-Tiling Scale"), 1.0f) :
                          1.0f;
}

static void rna_Material_hdrp_triplanar_anti_scale_set(PointerRNA *ptr, float val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (info.triplanar) {
    set_sock_float(sock_in(info.triplanar, "Anti-Tiling Scale"), std::clamp(val, 0.01f, 64.0f));
    tag_ntree_dirty(ma);
  }
}

static float rna_Material_hdrp_triplanar_anti_jitter_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  return info.triplanar ? get_sock_float(sock_in_c(info.triplanar, "Anti-Tiling Jitter"), 1.0f) :
                          1.0f;
}

static void rna_Material_hdrp_triplanar_anti_jitter_set(PointerRNA *ptr, float val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (info.triplanar) {
    set_sock_float(sock_in(info.triplanar, "Anti-Tiling Jitter"), std::clamp(val, 0.0f, 1.0f));
    tag_ntree_dirty(ma);
  }
}

static void rna_Material_hdrp_detail_tiling_get(PointerRNA *ptr, float values[2])
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  float sc[3] = {1.0f, 1.0f, 1.0f};
  if (info.detail_mapping) {
    get_sock_vec(sock_in_c(info.detail_mapping, "Scale"), sc, 1.0f);
  }
  values[0] = sc[0];
  values[1] = sc[1];
}

static void rna_Material_hdrp_detail_tiling_set(PointerRNA *ptr, const float values[2])
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (!info.ntree) {
    return;
  }
  bNode *mp = ensure_mapping_node(info, true);
  if (!mp) {
    return;
  }
  const float sc[3] = {values[0], values[1], 1.0f};
  set_sock_vec(sock_in(mp, "Scale"), sc);
  if (info.detail_albedo_tex) {
    connect_tex_to_mapping(info, info.detail_albedo_tex, true);
  }
  if (info.detail_norm_tex) {
    connect_tex_to_mapping(info, info.detail_norm_tex, true);
  }
  tag_ntree_dirty(ma);
}

static void rna_Material_hdrp_detail_offset_get(PointerRNA *ptr, float values[2])
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  float loc[3] = {0.0f, 0.0f, 0.0f};
  if (info.detail_mapping) {
    get_sock_vec(sock_in_c(info.detail_mapping, "Location"), loc, 0.0f);
  }
  values[0] = loc[0];
  values[1] = loc[1];
}

static void rna_Material_hdrp_detail_offset_set(PointerRNA *ptr, const float values[2])
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (!info.ntree) {
    return;
  }
  bNode *mp = ensure_mapping_node(info, true);
  if (!mp) {
    return;
  }
  const float loc[3] = {values[0], values[1], 0.0f};
  set_sock_vec(sock_in(mp, "Location"), loc);
  if (info.detail_albedo_tex) {
    connect_tex_to_mapping(info, info.detail_albedo_tex, true);
  }
  if (info.detail_norm_tex) {
    connect_tex_to_mapping(info, info.detail_norm_tex, true);
  }
  tag_ntree_dirty(ma);
}

/* Emission */
static bool rna_Material_hdrp_use_emission_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  if (info.is_unlit && info.emission_node) {
    return get_sock_float(sock_in_c(info.emission_node, "Strength"), 1.0f) > 1e-4f;
  }
  if (info.principled) {
    return get_sock_float(sock_in_c(info.principled, "Emission Strength"), 0.0f) > 1e-4f ||
           info.emis_tex != nullptr;
  }
  return false;
}

static void rna_Material_hdrp_use_emission_set(PointerRNA *ptr, bool val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (info.is_unlit && info.emission_node) {
    bNodeSocket *es = sock_in(info.emission_node, "Strength");
    if (!val) {
      const float cur = get_sock_float(es, 1.0f);
      if (cur > 1e-4f) {
        hdrp_idp_set_float(ma, IDP_EMIS_SAVED_STR, cur);
      }
      set_sock_float(es, 0.0f);
    }
    else {
      const float saved = hdrp_idp_get_float(ma, IDP_EMIS_SAVED_STR, 1.0f);
      set_sock_float(es, saved > 1e-4f ? saved : 1.0f);
    }
    tag_ntree_dirty(ma);
    return;
  }
  if (!ensure_output_and_principled(ma, info)) {
    return;
  }
  bNodeSocket *es = sock_in(info.principled, "Emission Strength");
  if (!val) {
    const float cur = get_sock_float(es, 0.0f);
    if (cur > 1e-4f) {
      hdrp_idp_set_float(ma, IDP_EMIS_SAVED_STR, cur);
    }
    set_sock_float(es, 0.0f);
  }
  else {
    const float saved = hdrp_idp_get_float(ma, IDP_EMIS_SAVED_STR, 1.0f);
    set_sock_float(es, saved > 1e-4f ? saved : 1.0f);
  }
  tag_ntree_dirty(ma);
}

static void rebuild_emission_chain(Material *ma, HDRPGraphInfo &info)
{
  if (!info.ntree || !info.principled) {
    return;
  }
  bNodeTree *ntree = info.ntree;
  bNodeSocket *e_in = sock_in(info.principled, "Emission Color");
  const float bx = info.principled->location[0];
  const float by = info.principled->location[1];

  float col[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  if (info.emis_mul) {
    get_sock_rgba(sock_in(info.emis_mul, "B_Color"), col, 1.0f);
  }
  else if (info.emis_tex) {
    col[0] = col[1] = col[2] = col[3] = 1.0f;
  }
  else {
    get_sock_rgba(e_in, col, 1.0f);
  }

  bNode *tail = nullptr;
  bNodeSocket *tail_out = nullptr;
  if (info.emis_tex) {
    const bool white = (fabsf(col[0] - 1.0f) < 1e-4f && fabsf(col[1] - 1.0f) < 1e-4f &&
                        fabsf(col[2] - 1.0f) < 1e-4f);
    if (white && !info.emis_mul) {
      tail = info.emis_tex;
      tail_out = sock_out(info.emis_tex, "Color");
    }
    else {
      if (!info.emis_mul) {
        info.emis_mul = ensure_mix_mul(ntree, "du_hdrp_emis_mul", bx - 500.0f, by - 1460.0f);
        set_sock_float(sock_in(info.emis_mul, "Factor_Float"), 1.0f);
        set_sock_rgba(sock_in(info.emis_mul, "B_Color"), col);
      }
      replace_link(ntree,
                   info.emis_tex,
                   sock_out(info.emis_tex, "Color"),
                   info.emis_mul,
                   sock_in(info.emis_mul, "A_Color"));
      tail = info.emis_mul;
      tail_out = sock_out(info.emis_mul, "Result_Color");
    }
  }

  const bool mul_base = hdrp_idp_get_int(ma, IDP_EMIS_MUL_BASE, 0) != 0;
  if (mul_base) {
    if (!info.emis_base_mul) {
      info.emis_base_mul = ensure_mix_mul(
          ntree, "du_hdrp_emis_base_mul", bx - 280.0f, by - 1460.0f);
      set_sock_float(sock_in(info.emis_base_mul, "Factor_Float"), 1.0f);
    }
    if (tail && tail_out) {
      replace_link(ntree, tail, tail_out, info.emis_base_mul, sock_in(info.emis_base_mul, "A_Color"));
    }
    else {
      bke::node_remove_socket_links(*ntree, *sock_in(info.emis_base_mul, "A_Color"));
      set_sock_rgba(sock_in(info.emis_base_mul, "A_Color"), col);
    }
    bNodeSocket *bc = sock_in(info.principled, "Base Color");
    if (bc && bc->link) {
      replace_link(ntree,
                   bc->link->fromnode,
                   bc->link->fromsock,
                   info.emis_base_mul,
                   sock_in(info.emis_base_mul, "B_Color"));
    }
    else {
      float bcol[4] = {0.8f, 0.8f, 0.8f, 1.0f};
      get_sock_rgba(bc, bcol, 0.8f);
      set_sock_rgba(sock_in(info.emis_base_mul, "B_Color"), bcol);
    }
    tail = info.emis_base_mul;
    tail_out = sock_out(info.emis_base_mul, "Result_Color");
  }
  else if (info.emis_base_mul) {
    remove_named_node(ntree, "du_hdrp_emis_base_mul");
    info.emis_base_mul = nullptr;
  }

  if (tail && tail_out) {
    replace_link(ntree, tail, tail_out, info.principled, e_in);
  }
  else {
    bke::node_remove_socket_links(*ntree, *e_in);
    set_sock_rgba(e_in, col);
  }
}

static PointerRNA rna_Material_hdrp_emission_map_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  return RNA_id_pointer_create(info.emis_tex ? info.emis_tex->id : nullptr);
}

static void rna_Material_hdrp_emission_map_set(PointerRNA *ptr,
                                               PointerRNA val,
                                               ReportList * /*reports*/)
{
  Material *ma = static_cast<Material *>(ptr->data);
  Image *ima = static_cast<Image *>(val.data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (!ensure_output_and_principled(ma, info)) {
    return;
  }
  if (ima) {
    if (!info.emis_tex) {
      info.emis_tex = get_or_create_named_node(
          info.ntree,
          "du_hdrp_emis_tex",
          SH_NODE_TEX_IMAGE,
          info.principled->location[0] - 800.0f,
          info.principled->location[1] - 1460.0f);
    }
    set_tex_node_image(info.emis_tex, ima, true);
    connect_tex_to_mapping(info, info.emis_tex, false);
    const float white_rgba[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    set_sock_rgba(sock_in(info.principled, "Emission Color"), white_rgba);
    if (get_sock_float(sock_in(info.principled, "Emission Strength"), 0.0f) <= 1e-4f) {
      set_sock_float(sock_in(info.principled, "Emission Strength"), 1.0f);
    }
  }
  else {
    remove_named_node(info.ntree, "du_hdrp_emis_mul");
    info.emis_mul = nullptr;
    if (info.emis_tex && is_hdrp_node(info.emis_tex, "du_hdrp_emis_tex")) {
      remove_named_node(info.ntree, "du_hdrp_emis_tex");
    }
    info.emis_tex = nullptr;
  }
  rebuild_emission_chain(ma, info);
  tag_ntree_dirty(ma);
}

static void rna_Material_hdrp_emission_color_get(PointerRNA *ptr, float values[3])
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  float rgba[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  if (info.emis_mul) {
    get_sock_rgba(sock_in_c(info.emis_mul, "B_Color"), rgba, 1.0f);
  }
  else if (info.emis_tex) {
    rgba[0] = rgba[1] = rgba[2] = 1.0f;
  }
  else if (info.principled) {
    get_sock_rgba(sock_in_c(info.principled, "Emission Color"), rgba, 1.0f);
  }
  copy_v3_v3(values, rgba);
}

static void rna_Material_hdrp_emission_color_set(PointerRNA *ptr, const float values[3])
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (!ensure_output_and_principled(ma, info)) {
    return;
  }
  float rgba[4] = {values[0], values[1], values[2], 1.0f};
  if (info.emis_tex) {
    const bool white = (fabsf(values[0] - 1.0f) < 1e-4f && fabsf(values[1] - 1.0f) < 1e-4f &&
                        fabsf(values[2] - 1.0f) < 1e-4f);
    if (white) {
      if (info.emis_mul) {
        remove_named_node(info.ntree, "du_hdrp_emis_mul");
        info.emis_mul = nullptr;
      }
      const float white_rgba[4] = {1.0f, 1.0f, 1.0f, 1.0f};
      set_sock_rgba(sock_in(info.principled, "Emission Color"), white_rgba);
    }
    else {
      if (!info.emis_mul) {
        info.emis_mul = ensure_mix_mul(info.ntree,
                                       "du_hdrp_emis_mul",
                                       info.principled->location[0] - 500.0f,
                                       info.principled->location[1] - 1460.0f);
        set_sock_float(sock_in(info.emis_mul, "Factor_Float"), 1.0f);
      }
      set_sock_rgba(sock_in(info.emis_mul, "B_Color"), rgba);
    }
    rebuild_emission_chain(ma, info);
  }
  else {
    set_sock_rgba(sock_in(info.principled, "Emission Color"), rgba);
  }
  tag_ntree_dirty(ma);
}

static float rna_Material_hdrp_emission_intensity_get(PointerRNA *ptr)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  if (info.is_unlit && info.emission_node) {
    return get_sock_float(sock_in_c(info.emission_node, "Strength"), 1.0f);
  }
  if (info.principled) {
    return get_sock_float(sock_in_c(info.principled, "Emission Strength"), 0.0f);
  }
  return 0.0f;
}

static void rna_Material_hdrp_emission_intensity_set(PointerRNA *ptr, float val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  const float v = std::max(val, 0.0f);
  if (info.is_unlit && info.emission_node) {
    set_sock_float(sock_in(info.emission_node, "Strength"), v);
  }
  else if (ensure_output_and_principled(ma, info)) {
    set_sock_float(sock_in(info.principled, "Emission Strength"), v);
    if (v > 1e-4f) {
      hdrp_idp_set_float(ma, IDP_EMIS_SAVED_STR, v);
    }
  }
  tag_ntree_dirty(ma);
}

static bool rna_Material_hdrp_emis_mul_base_get(PointerRNA *ptr)
{
  const Material *ma = static_cast<const Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  return info.emis_base_mul != nullptr || hdrp_idp_get_int(ma, IDP_EMIS_MUL_BASE, 0) != 0;
}

static void rna_Material_hdrp_emis_mul_base_set(PointerRNA *ptr, bool val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  hdrp_idp_set_int(ma, IDP_EMIS_MUL_BASE, val ? 1 : 0);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  rebuild_emission_chain(ma, info);
  tag_ntree_dirty(ma);
}

/* Direct scalar/vector Principled BSDF pass-throughs */
static float hdrp_bsdf_float_get(PointerRNA *ptr, const char *sock, const float fb)
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  return info.principled ? get_sock_float(sock_in_c(info.principled, sock), fb) : fb;
}

static void hdrp_bsdf_float_set(PointerRNA *ptr, const char *sock, const float val)
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (ensure_output_and_principled(ma, info)) {
    set_sock_float(sock_in(info.principled, sock), val);
    tag_ntree_dirty(ma);
  }
}

static float rna_Material_hdrp_sss_weight_get(PointerRNA *p) { return hdrp_bsdf_float_get(p, "Subsurface Weight", 0.0f); }
static void rna_Material_hdrp_sss_weight_set(PointerRNA *p, float v) { hdrp_bsdf_float_set(p, "Subsurface Weight", std::clamp(v, 0.0f, 1.0f)); }
static float rna_Material_hdrp_sss_scale_get(PointerRNA *p) { return hdrp_bsdf_float_get(p, "Subsurface Scale", 0.008f); }
static void rna_Material_hdrp_sss_scale_set(PointerRNA *p, float v) { hdrp_bsdf_float_set(p, "Subsurface Scale", std::max(v, 0.0f)); }
static void rna_Material_hdrp_sss_radius_get(PointerRNA *ptr, float values[3])
{
  HDRPGraphInfo info;
  inspect_hdrp_graph(static_cast<const Material *>(ptr->data), info);
  if (info.principled) {
    get_sock_vec(sock_in_c(info.principled, "Subsurface Radius"), values, 0.2f);
  }
  else {
    values[0] = 1.0f;
    values[1] = 0.2f;
    values[2] = 0.1f;
  }
}
static void rna_Material_hdrp_sss_radius_set(PointerRNA *ptr, const float values[3])
{
  Material *ma = static_cast<Material *>(ptr->data);
  HDRPGraphInfo info;
  inspect_hdrp_graph(ma, info);
  if (ensure_output_and_principled(ma, info)) {
    set_sock_vec(sock_in(info.principled, "Subsurface Radius"), values);
    tag_ntree_dirty(ma);
  }
}

static float rna_Material_hdrp_coat_roughness_get(PointerRNA *p) { return hdrp_bsdf_float_get(p, "Coat Roughness", 0.03f); }
static void rna_Material_hdrp_coat_roughness_set(PointerRNA *p, float v) { hdrp_bsdf_float_set(p, "Coat Roughness", std::clamp(v, 0.0f, 1.0f)); }
static float rna_Material_hdrp_transmission_get(PointerRNA *p) { return hdrp_bsdf_float_get(p, "Transmission Weight", 0.0f); }
static void rna_Material_hdrp_transmission_set(PointerRNA *p, float v) { hdrp_bsdf_float_set(p, "Transmission Weight", std::clamp(v, 0.0f, 1.0f)); }
static float rna_Material_hdrp_ior_get(PointerRNA *p) { return hdrp_bsdf_float_get(p, "IOR", 1.5f); }
static void rna_Material_hdrp_ior_set(PointerRNA *p, float v) { hdrp_bsdf_float_set(p, "IOR", std::max(v, 1.0f)); }
static float rna_Material_hdrp_spec_ior_level_get(PointerRNA *p) { return hdrp_bsdf_float_get(p, "Specular IOR Level", 0.5f); }
static void rna_Material_hdrp_spec_ior_level_set(PointerRNA *p, float v) { hdrp_bsdf_float_set(p, "Specular IOR Level", std::clamp(v, 0.0f, 1.0f)); }
static float rna_Material_hdrp_sheen_weight_get(PointerRNA *p) { return hdrp_bsdf_float_get(p, "Sheen Weight", 0.0f); }
static void rna_Material_hdrp_sheen_weight_set(PointerRNA *p, float v) { hdrp_bsdf_float_set(p, "Sheen Weight", std::clamp(v, 0.0f, 1.0f)); }
static float rna_Material_hdrp_sheen_roughness_get(PointerRNA *p) { return hdrp_bsdf_float_get(p, "Sheen Roughness", 0.5f); }
static void rna_Material_hdrp_sheen_roughness_set(PointerRNA *p, float v) { hdrp_bsdf_float_set(p, "Sheen Roughness", std::clamp(v, 0.0f, 1.0f)); }
static float rna_Material_hdrp_anisotropic_get(PointerRNA *p) { return hdrp_bsdf_float_get(p, "Anisotropic", 0.0f); }
static void rna_Material_hdrp_anisotropic_set(PointerRNA *p, float v) { hdrp_bsdf_float_set(p, "Anisotropic", std::clamp(v, 0.0f, 1.0f)); }
static float rna_Material_hdrp_aniso_rot_get(PointerRNA *p) { return hdrp_bsdf_float_get(p, "Anisotropic Rotation", 0.0f); }
static void rna_Material_hdrp_aniso_rot_set(PointerRNA *p, float v) { hdrp_bsdf_float_set(p, "Anisotropic Rotation", std::clamp(v, 0.0f, 1.0f)); }
static float rna_Material_hdrp_thin_film_thick_get(PointerRNA *p) { return hdrp_bsdf_float_get(p, "Thin Film Thickness", 0.0f); }
static void rna_Material_hdrp_thin_film_thick_set(PointerRNA *p, float v) { hdrp_bsdf_float_set(p, "Thin Film Thickness", std::max(v, 0.0f)); }
static float rna_Material_hdrp_thin_film_ior_get(PointerRNA *p) { return hdrp_bsdf_float_get(p, "Thin Film IOR", 1.33f); }
static void rna_Material_hdrp_thin_film_ior_set(PointerRNA *p, float v) { hdrp_bsdf_float_set(p, "Thin Film IOR", std::max(v, 1.0f)); }

}  // namespace blender

#endif /* RNA_RUNTIME */

#ifndef RNA_RUNTIME

namespace blender {

static void def_hdrp_img_prop(StructRNA *srna,
                              const char *name,
                              const char *ui_name,
                              const char *ui_desc,
                              const char *getter,
                              const char *setter)
{
  PropertyRNA *prop = RNA_def_property(srna, name, PROP_POINTER, PROP_NONE);
  RNA_def_property_struct_type(prop, "Image");
  RNA_def_property_flag(prop, PROP_EDITABLE);
  RNA_def_property_pointer_funcs(prop, getter, setter, nullptr, nullptr);
  RNA_def_property_ui_text(prop, ui_name, ui_desc);
  RNA_def_property_update(prop, NC_MATERIAL | ND_SHADING_LINKS, "rna_HDRPMaterial_update");
}

static void def_hdrp_float_prop(StructRNA *srna,
                                const char *name,
                                const char *ui_name,
                                const char *ui_desc,
                                const char *getter,
                                const char *setter,
                                const float min_v,
                                const float max_v,
                                const float soft_max_v,
                                const PropertySubType subtype = PROP_FACTOR)
{
  PropertyRNA *prop = RNA_def_property(srna, name, PROP_FLOAT, subtype);
  RNA_def_property_float_funcs(prop, getter, setter, nullptr);
  RNA_def_property_range(prop, min_v, max_v);
  RNA_def_property_ui_range(prop, min_v, soft_max_v, 1, 3);
  RNA_def_property_ui_text(prop, ui_name, ui_desc);
  RNA_def_property_update(prop, NC_MATERIAL | ND_SHADING, "rna_HDRPMaterial_update");
}

static void def_hdrp_minmax_prop(StructRNA *srna,
                                 const char *name,
                                 const char *ui_name,
                                 const char *ui_desc,
                                 const char *getter,
                                 const char *setter)
{
  PropertyRNA *prop = RNA_def_property(srna, name, PROP_FLOAT, PROP_NONE);
  RNA_def_property_array(prop, 2);
  RNA_def_property_float_funcs(prop, getter, setter, nullptr);
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 1, 2);
  RNA_def_property_ui_text(prop, ui_name, ui_desc);
  RNA_def_property_update(prop, NC_MATERIAL | ND_SHADING, "rna_HDRPMaterial_update");
}

void rna_def_material_hdrp(StructRNA *srna)
{
  PropertyRNA *prop;

  /* UI & Surface Options */
  prop = RNA_def_property(srna, "hdrp_ui_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, rna_enum_hdrp_ui_mode_items);
  RNA_def_property_enum_funcs(
      prop, "rna_Material_hdrp_ui_mode_get", "rna_Material_hdrp_ui_mode_set", nullptr);
  RNA_def_property_ui_text(prop, "Material UI", "Switch between HDRP Lit and Classic socket views");
  RNA_def_property_update(prop, NC_MATERIAL | ND_SHADING, "rna_HDRPMaterial_ui_update");

  prop = RNA_def_property(srna, "hdrp_slot_is_custom", PROP_INT, PROP_NONE);
  RNA_def_property_clear_flag(prop, PROP_EDITABLE);
  RNA_def_property_int_funcs(prop, "rna_Material_hdrp_slot_is_custom_get", nullptr, nullptr);
  RNA_def_property_ui_text(prop, "Custom Slots", "Bitmask of custom procedural shader inputs");

  prop = RNA_def_property(srna, "hdrp_surface_type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, rna_enum_hdrp_surface_type_items);
  RNA_def_property_enum_funcs(
      prop, "rna_Material_hdrp_surface_type_get", "rna_Material_hdrp_surface_type_set", nullptr);
  RNA_def_property_ui_text(prop, "Surface Type", "Opaque or Transparent surface rendering");
  RNA_def_property_update(prop, NC_MATERIAL | ND_SHADING_LINKS, "rna_HDRPMaterial_update");

  prop = RNA_def_property(srna, "hdrp_blend_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, rna_enum_hdrp_blend_mode_items);
  RNA_def_property_enum_funcs(
      prop, "rna_Material_hdrp_blend_mode_get", "rna_Material_hdrp_blend_mode_set", nullptr);
  RNA_def_property_ui_text(prop, "Blending Mode", "Transparency blend mode");
  RNA_def_property_update(prop, NC_MATERIAL | ND_SHADING_LINKS, "rna_HDRPMaterial_update");

  prop = RNA_def_property(srna, "hdrp_alpha_clip", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(
      prop, "rna_Material_hdrp_alpha_clip_get", "rna_Material_hdrp_alpha_clip_set");
  RNA_def_property_ui_text(prop, "Alpha Clipping", "Cut out pixels below Threshold");
  RNA_def_property_update(prop, NC_MATERIAL | ND_SHADING_LINKS, "rna_HDRPMaterial_update");

  def_hdrp_float_prop(srna,
                      "hdrp_alpha_threshold",
                      "Threshold",
                      "Alpha cutoff threshold",
                      "rna_Material_hdrp_alpha_threshold_get",
                      "rna_Material_hdrp_alpha_threshold_set",
                      0.0f,
                      1.0f,
                      1.0f);

  prop = RNA_def_property(srna, "hdrp_double_sided", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(
      prop, "rna_Material_hdrp_double_sided_get", "rna_Material_hdrp_double_sided_set");
  RNA_def_property_ui_text(prop, "Double-Sided", "Disable backface culling for camera view");
  RNA_def_property_update(prop, NC_MATERIAL | ND_SHADING, "rna_HDRPMaterial_update");

  prop = RNA_def_property(srna, "hdrp_material_type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, rna_enum_hdrp_material_type_items);
  RNA_def_property_enum_funcs(
      prop, "rna_Material_hdrp_material_type_get", "rna_Material_hdrp_material_type_set", nullptr);
  RNA_def_property_ui_text(prop, "Material Type", "Shading model preset");
  RNA_def_property_update(prop, NC_MATERIAL | ND_SHADING_LINKS, "rna_HDRPMaterial_update");

  prop = RNA_def_property(srna, "hdrp_workflow_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, rna_enum_hdrp_workflow_items);
  RNA_def_property_enum_funcs(
      prop, "rna_Material_hdrp_workflow_mode_get", "rna_Material_hdrp_workflow_mode_set", nullptr);
  RNA_def_property_ui_text(prop, "Workflow", "Separate PBR maps or HDRP packed RGBA Mask Map");
  RNA_def_property_update(prop, NC_MATERIAL | ND_SHADING_LINKS, "rna_HDRPMaterial_update");

  /* Surface Inputs: Base */
  def_hdrp_img_prop(srna,
                    "hdrp_base_map",
                    "Base Map",
                    "Albedo / Base Color texture (sRGB)",
                    "rna_Material_hdrp_base_map_get",
                    "rna_Material_hdrp_base_map_set");

  prop = RNA_def_property(srna, "hdrp_base_color", PROP_FLOAT, PROP_COLOR);
  RNA_def_property_array(prop, 3);
  RNA_def_property_float_funcs(
      prop, "rna_Material_hdrp_base_color_get", "rna_Material_hdrp_base_color_set", nullptr);
  RNA_def_property_range(prop, 0.0f, FLT_MAX);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 1, 3);
  RNA_def_property_ui_text(prop, "Base Color", "Base color or tint multiplied over Base Map");
  RNA_def_property_update(prop, NC_MATERIAL | ND_SHADING, "rna_HDRPMaterial_update");

  def_hdrp_float_prop(srna,
                      "hdrp_base_alpha",
                      "Alpha",
                      "Surface alpha opacity",
                      "rna_Material_hdrp_base_alpha_get",
                      "rna_Material_hdrp_base_alpha_set",
                      0.0f,
                      1.0f,
                      1.0f);

  /* Mask Map (HDRP RGBA) */
  def_hdrp_img_prop(srna,
                    "hdrp_mask_map",
                    "Mask Map",
                    "Packed RGBA Mask Map (R=Metal, G=AO, B=Detail, A=Smoothness)",
                    "rna_Material_hdrp_mask_map_get",
                    "rna_Material_hdrp_mask_map_set");
  def_hdrp_minmax_prop(srna,
                       "hdrp_metallic_remap",
                       "Metallic Remap",
                       "Output range for Mask Map Metallic (R)",
                       "rna_Material_hdrp_metallic_remap_get",
                       "rna_Material_hdrp_metallic_remap_set");
  def_hdrp_minmax_prop(srna,
                       "hdrp_smoothness_remap",
                       "Smoothness Remap",
                       "Output range for Mask Map Smoothness (A)",
                       "rna_Material_hdrp_smoothness_remap_get",
                       "rna_Material_hdrp_smoothness_remap_set");
  def_hdrp_minmax_prop(srna,
                       "hdrp_ao_remap",
                       "AO Remap",
                       "Output range for Mask Map Ambient Occlusion (G)",
                       "rna_Material_hdrp_ao_remap_get",
                       "rna_Material_hdrp_ao_remap_set");

  /* Separate PBR maps */
  def_hdrp_img_prop(srna,
                    "hdrp_metallic_map",
                    "Metallic Map",
                    "Metallic mask texture (Non-Color)",
                    "rna_Material_hdrp_metallic_map_get",
                    "rna_Material_hdrp_metallic_map_set");
  def_hdrp_float_prop(srna,
                      "hdrp_metallic",
                      "Metallic",
                      "Metallic factor or multiplier",
                      "rna_Material_hdrp_metallic_get",
                      "rna_Material_hdrp_metallic_set",
                      0.0f,
                      1.0f,
                      1.0f);

  def_hdrp_img_prop(srna,
                    "hdrp_roughness_map",
                    "Roughness Map",
                    "Roughness or Smoothness map (Non-Color)",
                    "rna_Material_hdrp_roughness_map_get",
                    "rna_Material_hdrp_roughness_map_set");
  def_hdrp_float_prop(srna,
                      "hdrp_smoothness",
                      "Roughness",
                      "Roughness / Smoothness value or multiplier",
                      "rna_Material_hdrp_roughness_get",
                      "rna_Material_hdrp_roughness_set",
                      0.0f,
                      1.0f,
                      1.0f);

  prop = RNA_def_property(srna, "hdrp_use_smoothness", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(
      prop, "rna_Material_hdrp_use_smoothness_get", "rna_Material_hdrp_use_smoothness_set");
  RNA_def_property_ui_text(
      prop, "Smoothness", "Invert Roughness map to use Unity Smoothness (1 - Roughness)");
  RNA_def_property_update(prop, NC_MATERIAL | ND_SHADING_LINKS, "rna_HDRPMaterial_update");

  prop = RNA_def_property(srna, "hdrp_roughness_from_normal_alpha", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(prop,
                                 "rna_Material_hdrp_rough_from_norm_alpha_get",
                                 "rna_Material_hdrp_rough_from_norm_alpha_set");
  RNA_def_property_ui_text(
      prop, "Normal Alpha", "Drive Roughness from inverted Normal Map Alpha (Source convention)");
  RNA_def_property_update(prop, NC_MATERIAL | ND_SHADING_LINKS, "rna_HDRPMaterial_update");

  def_hdrp_img_prop(srna,
                    "hdrp_ao_map",
                    "Ambient Occlusion",
                    "Ambient Occlusion map multiplied into Base Color (Non-Color)",
                    "rna_Material_hdrp_ao_map_get",
                    "rna_Material_hdrp_ao_map_set");
  def_hdrp_float_prop(srna,
                      "hdrp_ao_strength",
                      "AO Intensity",
                      "Strength of Ambient Occlusion multiplication",
                      "rna_Material_hdrp_ao_strength_get",
                      "rna_Material_hdrp_ao_strength_set",
                      0.0f,
                      1.0f,
                      1.0f);

  def_hdrp_img_prop(srna,
                    "hdrp_normal_map",
                    "Normal Map",
                    "Tangent-space Normal Map (Non-Color)",
                    "rna_Material_hdrp_normal_map_get",
                    "rna_Material_hdrp_normal_map_set");
  def_hdrp_float_prop(srna,
                      "hdrp_normal_strength",
                      "Normal Strength",
                      "Normal Map strength",
                      "rna_Material_hdrp_normal_strength_get",
                      "rna_Material_hdrp_normal_strength_set",
                      0.0f,
                      10.0f,
                      2.0f,
                      PROP_NONE);

  def_hdrp_img_prop(srna,
                    "hdrp_height_map",
                    "Height Map",
                    "Height / Bump / Displacement map (Non-Color)",
                    "rna_Material_hdrp_height_map_get",
                    "rna_Material_hdrp_height_map_set");
  prop = RNA_def_property(srna, "hdrp_height_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, rna_enum_hdrp_height_mode_items);
  RNA_def_property_enum_funcs(
      prop, "rna_Material_hdrp_height_mode_get", "rna_Material_hdrp_height_mode_set", nullptr);
  RNA_def_property_ui_text(prop, "Height Mode", "Use Height Map as Bump or Displacement");
  RNA_def_property_update(prop, NC_MATERIAL | ND_SHADING_LINKS, "rna_HDRPMaterial_update");
  def_hdrp_float_prop(srna,
                      "hdrp_height_amplitude",
                      "Amplitude",
                      "Bump distance or Displacement scale",
                      "rna_Material_hdrp_height_amplitude_get",
                      "rna_Material_hdrp_height_amplitude_set",
                      0.0f,
                      10.0f,
                      0.5f,
                      PROP_DISTANCE);

  def_hdrp_img_prop(srna,
                    "hdrp_coat_map",
                    "Coat Mask",
                    "Clear Coat weight mask (Non-Color)",
                    "rna_Material_hdrp_coat_map_get",
                    "rna_Material_hdrp_coat_map_set");
  def_hdrp_float_prop(srna,
                      "hdrp_coat_weight",
                      "Coat Mask",
                      "Clear Coat intensity",
                      "rna_Material_hdrp_coat_weight_get",
                      "rna_Material_hdrp_coat_weight_set",
                      0.0f,
                      1.0f,
                      1.0f);
  def_hdrp_float_prop(srna,
                      "hdrp_coat_roughness",
                      "Coat Roughness",
                      "Clear Coat roughness",
                      "rna_Material_hdrp_coat_roughness_get",
                      "rna_Material_hdrp_coat_roughness_set",
                      0.0f,
                      1.0f,
                      1.0f);

  def_hdrp_img_prop(srna,
                    "hdrp_subsurface_map",
                    "Subsurface Map",
                    "Subsurface Scattering weight mask (Non-Color)",
                    "rna_Material_hdrp_sss_map_get",
                    "rna_Material_hdrp_sss_map_set");
  def_hdrp_float_prop(srna,
                      "hdrp_sss_weight",
                      "SSS Weight",
                      "Subsurface scattering blend weight",
                      "rna_Material_hdrp_sss_weight_get",
                      "rna_Material_hdrp_sss_weight_set",
                      0.0f,
                      1.0f,
                      1.0f);
  def_hdrp_float_prop(srna,
                      "hdrp_sss_scale",
                      "SSS Scale",
                      "Subsurface scattering radius scale",
                      "rna_Material_hdrp_sss_scale_get",
                      "rna_Material_hdrp_sss_scale_set",
                      0.0f,
                      10.0f,
                      0.1f,
                      PROP_DISTANCE);
  prop = RNA_def_property(srna, "hdrp_sss_radius", PROP_FLOAT, PROP_COLOR);
  RNA_def_property_array(prop, 3);
  RNA_def_property_float_funcs(
      prop, "rna_Material_hdrp_sss_radius_get", "rna_Material_hdrp_sss_radius_set", nullptr);
  RNA_def_property_range(prop, 0.0f, 100.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 1, 3);
  RNA_def_property_ui_text(prop, "SSS Radius", "Per-channel subsurface scattering radius");
  RNA_def_property_update(prop, NC_MATERIAL | ND_SHADING, "rna_HDRPMaterial_update");

  /* Tiling & Offset */
  prop = RNA_def_property(srna, "hdrp_mapping_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, rna_enum_hdrp_mapping_mode_items);
  RNA_def_property_enum_funcs(
      prop, "rna_Material_hdrp_mapping_mode_get", "rna_Material_hdrp_mapping_mode_set", nullptr);
  RNA_def_property_ui_text(prop, "Mapping", "Coordinate mapping mode for base surface textures");
  RNA_def_property_update(prop, NC_MATERIAL | ND_SHADING_LINKS, "rna_HDRPMaterial_update");

  prop = RNA_def_property(srna, "hdrp_triplanar_space", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, rna_enum_hdrp_triplanar_space_items);
  RNA_def_property_enum_funcs(prop,
                              "rna_Material_hdrp_triplanar_space_get",
                              "rna_Material_hdrp_triplanar_space_set",
                              nullptr);
  RNA_def_property_ui_text(prop, "Space", "World or Object space for planar/triplanar projection");
  RNA_def_property_update(prop, NC_MATERIAL | ND_SHADING, "rna_HDRPMaterial_update");

  prop = RNA_def_property(srna, "hdrp_triplanar_axis", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, rna_enum_hdrp_planar_axis_items);
  RNA_def_property_enum_funcs(prop,
                              "rna_Material_hdrp_triplanar_axis_get",
                              "rna_Material_hdrp_triplanar_axis_set",
                              nullptr);
  RNA_def_property_ui_text(prop, "Axis", "Projection axis for Planar mapping");
  RNA_def_property_update(prop, NC_MATERIAL | ND_SHADING, "rna_HDRPMaterial_update");

  prop = RNA_def_property(srna, "hdrp_triplanar_sample_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, rna_enum_hdrp_triplanar_sample_items);
  RNA_def_property_enum_funcs(prop,
                              "rna_Material_hdrp_triplanar_sample_get",
                              "rna_Material_hdrp_triplanar_sample_set",
                              nullptr);
  RNA_def_property_ui_text(prop, "Sampling", "3-Tap exact HDRP or 1-Tap stochastic triplanar");
  RNA_def_property_update(prop, NC_MATERIAL | ND_SHADING, "rna_HDRPMaterial_update");

  prop = RNA_def_property(srna, "hdrp_triplanar_normal_blend", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, rna_enum_hdrp_triplanar_normal_items);
  RNA_def_property_enum_funcs(prop,
                              "rna_Material_hdrp_triplanar_normal_blend_get",
                              "rna_Material_hdrp_triplanar_normal_blend_set",
                              nullptr);
  RNA_def_property_ui_text(prop, "Normal Blend", "Triplanar normal map blending algorithm");
  RNA_def_property_update(prop, NC_MATERIAL | ND_SHADING, "rna_HDRPMaterial_update");

  def_hdrp_float_prop(srna,
                      "hdrp_triplanar_blend",
                      "Blend",
                      "Triplanar transition sharpness exponent",
                      "rna_Material_hdrp_triplanar_blend_get",
                      "rna_Material_hdrp_triplanar_blend_set",
                      0.01f,
                      64.0f,
                      16.0f,
                      PROP_NONE);
  def_hdrp_float_prop(srna,
                      "hdrp_triplanar_height_contrast",
                      "Height Blend",
                      "Height-based triplanar seam contrast",
                      "rna_Material_hdrp_triplanar_height_contrast_get",
                      "rna_Material_hdrp_triplanar_height_contrast_set",
                      0.0f,
                      10.0f,
                      5.0f,
                      PROP_NONE);
  def_hdrp_float_prop(srna,
                      "hdrp_triplanar_rotation",
                      "Rotation",
                      "2D texture rotation angle for planar/triplanar projection",
                      "rna_Material_hdrp_triplanar_rotation_get",
                      "rna_Material_hdrp_triplanar_rotation_set",
                      -1000.0f,
                      1000.0f,
                      6.2831853f,
                      PROP_ANGLE);

  prop = RNA_def_property(srna, "hdrp_triplanar_anti_tile", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(prop,
                                 "rna_Material_hdrp_triplanar_anti_tile_get",
                                 "rna_Material_hdrp_triplanar_anti_tile_set");
  RNA_def_property_ui_text(prop, "Anti-Tiling", "Enable stochastic hexagonal anti-tiling");
  RNA_def_property_update(prop, NC_MATERIAL | ND_SHADING, "rna_HDRPMaterial_update");

  def_hdrp_float_prop(srna,
                      "hdrp_triplanar_anti_tile_scale",
                      "Scale",
                      "Anti-tiling hex cell frequency",
                      "rna_Material_hdrp_triplanar_anti_scale_get",
                      "rna_Material_hdrp_triplanar_anti_scale_set",
                      0.01f,
                      64.0f,
                      16.0f,
                      PROP_NONE);
  def_hdrp_float_prop(srna,
                      "hdrp_triplanar_anti_tile_jitter",
                      "Jitter",
                      "Anti-tiling random offset and rotation variation",
                      "rna_Material_hdrp_triplanar_anti_jitter_get",
                      "rna_Material_hdrp_triplanar_anti_jitter_set",
                      0.0f,
                      1.0f,
                      1.0f,
                      PROP_FACTOR);

  prop = RNA_def_property(srna, "hdrp_tiling", PROP_FLOAT, PROP_XYZ);
  RNA_def_property_array(prop, 2);
  RNA_def_property_float_funcs(
      prop, "rna_Material_hdrp_tiling_get", "rna_Material_hdrp_tiling_set", nullptr);
  RNA_def_property_ui_text(prop, "Tiling", "UV scale for base maps");
  RNA_def_property_update(prop, NC_MATERIAL | ND_SHADING, "rna_HDRPMaterial_update");

  prop = RNA_def_property(srna, "hdrp_offset", PROP_FLOAT, PROP_XYZ);
  RNA_def_property_array(prop, 2);
  RNA_def_property_float_funcs(
      prop, "rna_Material_hdrp_offset_get", "rna_Material_hdrp_offset_set", nullptr);
  RNA_def_property_ui_text(prop, "Offset", "UV offset for base maps");
  RNA_def_property_update(prop, NC_MATERIAL | ND_SHADING, "rna_HDRPMaterial_update");

  /* Detail Inputs */
  def_hdrp_img_prop(srna,
                    "hdrp_detail_albedo_map",
                    "Detail Albedo",
                    "Detail Albedo overlay texture (sRGB)",
                    "rna_Material_hdrp_detail_albedo_map_get",
                    "rna_Material_hdrp_detail_albedo_map_set");
  def_hdrp_float_prop(srna,
                      "hdrp_detail_albedo_scale",
                      "Detail Scale",
                      "Detail Albedo blend strength",
                      "rna_Material_hdrp_detail_albedo_scale_get",
                      "rna_Material_hdrp_detail_albedo_scale_set",
                      0.0f,
                      1.0f,
                      1.0f);
  def_hdrp_img_prop(srna,
                    "hdrp_detail_normal_map",
                    "Detail Normal",
                    "Detail tangent-space Normal Map (Non-Color)",
                    "rna_Material_hdrp_detail_normal_map_get",
                    "rna_Material_hdrp_detail_normal_map_set");
  def_hdrp_float_prop(srna,
                      "hdrp_detail_normal_scale",
                      "Normal Scale",
                      "Detail Normal strength",
                      "rna_Material_hdrp_detail_normal_scale_get",
                      "rna_Material_hdrp_detail_normal_scale_set",
                      0.0f,
                      10.0f,
                      2.0f,
                      PROP_NONE);
  prop = RNA_def_property(srna, "hdrp_detail_tiling", PROP_FLOAT, PROP_XYZ);
  RNA_def_property_array(prop, 2);
  RNA_def_property_float_funcs(
      prop, "rna_Material_hdrp_detail_tiling_get", "rna_Material_hdrp_detail_tiling_set", nullptr);
  RNA_def_property_ui_text(prop, "Detail Tiling", "UV scale for detail maps");
  RNA_def_property_update(prop, NC_MATERIAL | ND_SHADING, "rna_HDRPMaterial_update");

  prop = RNA_def_property(srna, "hdrp_detail_offset", PROP_FLOAT, PROP_XYZ);
  RNA_def_property_array(prop, 2);
  RNA_def_property_float_funcs(
      prop, "rna_Material_hdrp_detail_offset_get", "rna_Material_hdrp_detail_offset_set", nullptr);
  RNA_def_property_ui_text(prop, "Detail Offset", "UV offset for detail maps");
  RNA_def_property_update(prop, NC_MATERIAL | ND_SHADING, "rna_HDRPMaterial_update");

  /* Emission Inputs */
  prop = RNA_def_property(srna, "hdrp_use_emission", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(
      prop, "rna_Material_hdrp_use_emission_get", "rna_Material_hdrp_use_emission_set");
  RNA_def_property_ui_text(prop, "Use Emission", "Enable surface light emission");
  RNA_def_property_update(prop, NC_MATERIAL | ND_SHADING, "rna_HDRPMaterial_update");

  def_hdrp_img_prop(srna,
                    "hdrp_emission_map",
                    "Emissive Map",
                    "Emission color texture (sRGB)",
                    "rna_Material_hdrp_emission_map_get",
                    "rna_Material_hdrp_emission_map_set");
  prop = RNA_def_property(srna, "hdrp_emission_color", PROP_FLOAT, PROP_COLOR);
  RNA_def_property_array(prop, 3);
  RNA_def_property_float_funcs(
      prop, "rna_Material_hdrp_emission_color_get", "rna_Material_hdrp_emission_color_set", nullptr);
  RNA_def_property_range(prop, 0.0f, FLT_MAX);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 1, 3);
  RNA_def_property_ui_text(prop, "Emissive Color", "Emission color or tint");
  RNA_def_property_update(prop, NC_MATERIAL | ND_SHADING, "rna_HDRPMaterial_update");

  def_hdrp_float_prop(srna,
                      "hdrp_emission_intensity",
                      "Intensity",
                      "Emission Strength (directly affects EEVEE, Cycles, RTGI & RTDI)",
                      "rna_Material_hdrp_emission_intensity_get",
                      "rna_Material_hdrp_emission_intensity_set",
                      0.0f,
                      1000000.0f,
                      20.0f,
                      PROP_NONE);

  prop = RNA_def_property(srna, "hdrp_emission_multiply_base", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_funcs(
      prop, "rna_Material_hdrp_emis_mul_base_get", "rna_Material_hdrp_emis_mul_base_set");
  RNA_def_property_ui_text(
      prop, "Multiply with Base", "Multiply emission color by the material Base Color");
  RNA_def_property_update(prop, NC_MATERIAL | ND_SHADING_LINKS, "rna_HDRPMaterial_update");

  /* Advanced Principled BSDF controls */
  def_hdrp_float_prop(srna,
                      "hdrp_transmission_weight",
                      "Transmission",
                      "Glass / transmission weight",
                      "rna_Material_hdrp_transmission_get",
                      "rna_Material_hdrp_transmission_set",
                      0.0f,
                      1.0f,
                      1.0f);
  def_hdrp_float_prop(srna,
                      "hdrp_ior",
                      "IOR",
                      "Index of Refraction",
                      "rna_Material_hdrp_ior_get",
                      "rna_Material_hdrp_ior_set",
                      1.0f,
                      10.0f,
                      3.0f,
                      PROP_NONE);
  def_hdrp_float_prop(srna,
                      "hdrp_specular_ior_level",
                      "Specular IOR Level",
                      "Specular intensity adjustment (0.5 = physically neutral)",
                      "rna_Material_hdrp_spec_ior_level_get",
                      "rna_Material_hdrp_spec_ior_level_set",
                      0.0f,
                      1.0f,
                      1.0f);
  def_hdrp_float_prop(srna,
                      "hdrp_sheen_weight",
                      "Sheen Weight",
                      "Fabric / fiber sheen weight",
                      "rna_Material_hdrp_sheen_weight_get",
                      "rna_Material_hdrp_sheen_weight_set",
                      0.0f,
                      1.0f,
                      1.0f);
  def_hdrp_float_prop(srna,
                      "hdrp_sheen_roughness",
                      "Sheen Roughness",
                      "Fabric sheen roughness",
                      "rna_Material_hdrp_sheen_roughness_get",
                      "rna_Material_hdrp_sheen_roughness_set",
                      0.0f,
                      1.0f,
                      1.0f);
  def_hdrp_float_prop(srna,
                      "hdrp_anisotropic",
                      "Anisotropy",
                      "Specular anisotropy factor",
                      "rna_Material_hdrp_anisotropic_get",
                      "rna_Material_hdrp_anisotropic_set",
                      0.0f,
                      1.0f,
                      1.0f);
  def_hdrp_float_prop(srna,
                      "hdrp_anisotropic_rotation",
                      "Aniso Rotation",
                      "Anisotropy rotation angle",
                      "rna_Material_hdrp_aniso_rot_get",
                      "rna_Material_hdrp_aniso_rot_set",
                      0.0f,
                      1.0f,
                      1.0f);
  def_hdrp_float_prop(srna,
                      "hdrp_thin_film_thickness",
                      "Film Thickness",
                      "Iridescent thin film thickness (nm)",
                      "rna_Material_hdrp_thin_film_thick_get",
                      "rna_Material_hdrp_thin_film_thick_set",
                      0.0f,
                      100000.0f,
                      2000.0f,
                      PROP_WAVELENGTH);
  def_hdrp_float_prop(srna,
                      "hdrp_thin_film_ior",
                      "Film IOR",
                      "Thin film index of refraction",
                      "rna_Material_hdrp_thin_film_ior_get",
                      "rna_Material_hdrp_thin_film_ior_set",
                      1.0f,
                      5.0f,
                      2.5f,
                      PROP_NONE);
}

}  // namespace blender

#endif /* !RNA_RUNTIME */
