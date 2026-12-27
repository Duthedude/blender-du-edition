/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * Pure C++ builder for Unity HDRP-style Visual Environment on World IDs.
 * Manages non-destructive named NodeGroups (VE_Sky, VE_Clouds, VE_Fog) so both
 * EEVEE and Cycles render the exact same environment graph without overwriting
 * user nodes when Sky Type is set to Custom.
 */

#include <algorithm>
#include <cmath>
#include <cstring>

#include "BLI_listbase.hh"
#include "BLI_math_base.hh"
#include "BLI_math_matrix.hh"
#include "BLI_math_vector.hh"
#include "BLI_string_utf8.hh"

#include "BKE_collection.hh"
#include "BKE_colortools.hh"
#include "BKE_colorband.hh"
#include "BKE_idtype.hh"
#include "BKE_lib_id.hh"
#include "BKE_light.h"
#include "BKE_main.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "BKE_node_tree_update.hh"
#include "BKE_object.hh"
#include "BKE_object_types.hh"
#include "BKE_world.h"

#include "DEG_depsgraph.hh"
#include "DEG_depsgraph_build.hh"

#include "DNA_collection_types.h"
#include "DNA_image_types.h"
#include "DNA_layer_types.h"
#include "DNA_light_types.h"
#include "DNA_material_types.h"
#include "DNA_node_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"
#include "DNA_world_types.h"

#include "MEM_guardedalloc.h"

#include "NOD_shader.h"

namespace blender {

namespace {

static inline void set_rgb(float dst[3], float r, float g, float b)
{
  dst[0] = r;
  dst[1] = g;
  dst[2] = b;
}

static inline void copy_rgb(float dst[3], const float src[3])
{
  dst[0] = src[0];
  dst[1] = src[1];
  dst[2] = src[2];
}

static bNodeSocket *find_avail_socket(bNode *node, int in_out, StringRefNull name, int prefer_type = -1)
{
  if (node == nullptr) {
    return nullptr;
  }
  ListBaseT<bNodeSocket> &list = (in_out == SOCK_IN) ? node->inputs : node->outputs;
  bNodeSocket *fallback = nullptr;
  for (bNodeSocket *sock = list.first(); sock != nullptr; sock = sock->next)
  {
    if (STREQ(sock->name, name.c_str()) || STREQ(sock->identifier, name.c_str())) {
      if (prefer_type >= 0 && sock->type == prefer_type) {
        return sock;
      }
      if (fallback == nullptr && (sock->flag & SOCK_UNAVAIL) == 0) {
        fallback = sock;
      }
    }
  }
  return fallback;
}

static void set_socket_float(bNode *node, int in_out, StringRefNull name, float val)
{
  if (bNodeSocket *sock = find_avail_socket(node, in_out, name, SOCK_FLOAT)) {
    static_cast<bNodeSocketValueFloat *>(sock->default_value)->value = val;
  }
}

static void set_socket_vec3(bNode *node, int in_out, StringRefNull name, const float v[3])
{
  if (bNodeSocket *sock = find_avail_socket(node, in_out, name, SOCK_VECTOR)) {
    auto *sv = static_cast<bNodeSocketValueVector *>(sock->default_value);
    sv->value[0] = v[0];
    sv->value[1] = v[1];
    sv->value[2] = v[2];
  }
}

static void set_socket_rgba(
    bNode *node, int in_out, StringRefNull name, const float rgb[3], float a = 1.0f)
{
  if (bNodeSocket *sock = find_avail_socket(node, in_out, name, SOCK_RGBA)) {
    auto *sv = static_cast<bNodeSocketValueRGBA *>(sock->default_value);
    sv->value[0] = rgb[0];
    sv->value[1] = rgb[1];
    sv->value[2] = rgb[2];
    sv->value[3] = a;
  }
}

static void remove_links_to_socket(bNodeTree *ntree, bNodeSocket *sock)
{
  if (ntree == nullptr || sock == nullptr) {
    return;
  }
  for (bNodeLink *link = ntree->links.first(); link != nullptr;) {
    bNodeLink *next = link->next;
    if (link->tosock == sock) {
      bke::node_remove_link(ntree, *link);
    }
    link = next;
  }
}

static bNode *find_node_by_name_ci(bNodeTree *ntree, StringRefNull name)
{
  if (ntree == nullptr) {
    return nullptr;
  }
  for (bNode *node = ntree->nodes.first(); node != nullptr; node = node->next) {
    if (STREQ(node->name, name.c_str())) {
      return node;
    }
  }
  return nullptr;
}

static bNodeTree *get_or_create_group_tree(Main *bmain, bNodeTree *parent_ntree, const char *name)
{
  if (bNode *existing = find_node_by_name_ci(parent_ntree, name)) {
    if (existing->type_legacy == NODE_GROUP && existing->id != nullptr) {
      return reinterpret_cast<bNodeTree *>(existing->id);
    }
  }
  if (bmain != nullptr) {
    if (bNodeTree *found = reinterpret_cast<bNodeTree *>(
            BKE_libblock_find_name(bmain, ID_NT, name)))
    {
      if (found->type == NTREE_SHADER) {
        return found;
      }
    }
    return bke::node_tree_add_tree(bmain, name, ntreeType_Shader->idname.ref());
  }
  return nullptr;
}

static void clear_node_tree(bNodeTree *ntree)
{
  for (bNodeLink *link = ntree->links.first(); link != nullptr;) {
    bNodeLink *next = link->next;
    bke::node_remove_link(ntree, *link);
    link = next;
  }
  for (bNode *node = ntree->nodes.first(); node != nullptr;) {
    bNode *next = node->next;
    bke::node_remove_node(nullptr, *ntree, *node, false);
    node = next;
  }
}

static bNode *add_shader_node(bNodeTree *ntree, const char *idname, const char *name, float x, float y)
{
  bNode *node = bke::node_add_node(nullptr, *ntree, UString(idname));
  if (node == nullptr) {
    return nullptr;
  }
  STRNCPY_UTF8(node->name, name);
  node->location[0] = x;
  node->location[1] = y;
  return node;
}

static void link_sockets(bNodeTree *ntree,
                         bNode *from,
                         StringRefNull from_name,
                         bNode *to,
                         StringRefNull to_name,
                         int prefer_from = -1,
                         int prefer_to = -1)
{
  if (from == nullptr || to == nullptr) {
    return;
  }
  bNodeSocket *fs = find_avail_socket(from, SOCK_OUT, from_name, prefer_from);
  bNodeSocket *ts = find_avail_socket(to, SOCK_IN, to_name, prefer_to);
  if (fs != nullptr && ts != nullptr) {
    bke::node_add_link(*ntree, *from, *fs, *to, *ts);
  }
}

static void ensure_interface_socket(bNodeTree *ntree,
                                    const char *name,
                                    const char *socket_type,
                                    NodeTreeInterfaceSocketFlag flag)
{
  bool found = false;
  ntree->tree_interface.foreach_item([&](bNodeTreeInterfaceItem &item) {
    if (item.item_type == NodeTreeInterfaceItemType::Socket) {
      auto *sock = reinterpret_cast<bNodeTreeInterfaceSocket *>(&item);
      if (sock->name() == name &&
          (sock->flag & (NODE_INTERFACE_SOCKET_INPUT | NODE_INTERFACE_SOCKET_OUTPUT)) == flag)
      {
        found = true;
        return false;
      }
    }
    return true;
  });
  if (!found) {
    ntree->tree_interface.add_socket(name, "", socket_type, flag, nullptr);
  }
}

static void rebuild_ve_sky(bNodeTree *sky_tree,
                           const WorldVisualEnv &ve,
                           bool has_visible_sun,
                           float primary_sun_energy)
{
  clear_node_tree(sky_tree);
  ensure_interface_socket(sky_tree, "Surface", "NodeSocketShader", NODE_INTERFACE_SOCKET_OUTPUT);

  bNode *gout = add_shader_node(sky_tree, "NodeGroupOutput", "Group Output", 650.0f, 0.0f);
  bNode *bg = add_shader_node(sky_tree, "ShaderNodeBackground", "VE_BG", 400.0f, 0.0f);
  link_sockets(sky_tree, bg, "Background", gout, "Surface");

  const bool enabled = (ve.flags & WO_VE_EN_VISUAL_ENV) != 0;
  if (!enabled || ve.sky_type == WO_VE_SKY_NONE) {
    const float black[3] = {0.0f, 0.0f, 0.0f};
    set_socket_rgba(bg, SOCK_IN, "Color", black);
    set_socket_float(bg, SOCK_IN, "Strength", 0.0f);
    return;
  }

  if (ve.sky_type == WO_VE_SKY_PHYSICALLY_BASED) {
    if (!has_visible_sun) {
      const float black[3] = {0.0f, 0.0f, 0.0f};
      set_socket_rgba(bg, SOCK_IN, "Color", black);
      set_socket_float(bg, SOCK_IN, "Strength", 0.0f);
      return;
    }
    bNode *sky = add_shader_node(sky_tree, "ShaderNodeTexSky", "VE_Nishita", -220.0f, 0.0f);
    bNode *tc = add_shader_node(sky_tree, "ShaderNodeTexCoord", "VE_TC", -480.0f, -180.0f);
    bNode *sep = add_shader_node(sky_tree, "ShaderNodeSeparateXYZ", "VE_SepZ", -300.0f, -180.0f);
    bNode *tint_mix = add_shader_node(sky_tree, "ShaderNodeMix", "VE_SkyTint", -40.0f, -160.0f);
    bNode *mul = add_shader_node(sky_tree, "ShaderNodeMix", "VE_SkyMul", 180.0f, 0.0f);

    if (sky && sky->storage) {
      auto *tex = static_cast<NodeTexSky *>(sky->storage);
      tex->sky_model = SHD_SKY_MULTIPLE_SCATTERING;
      /* NEVER bake a sun disc into World shader: direct sunlight comes strictly from scene LA_SUN
       * lights (prevents phantom 2nd sun and matches Unity HDRP). */
      tex->sun_disc = 0;
      tex->sun_size = ve.pbs_sun_size;
      tex->sun_intensity = ve.pbs_sun_intensity;
      tex->sun_elevation = ve.pbs_sun_elevation;
      tex->sun_rotation = ve.pbs_sun_rotation;
      tex->air_density = ve.pbs_air_density;
      tex->aerosol_density = ve.pbs_dust_density;
      tex->ozone_density = ve.pbs_ozone_density;
      tex->altitude = ve.pbs_altitude;
      tex->ground_albedo = std::clamp(
          0.2126f * ve.pbs_ground_color[0] + 0.7152f * ve.pbs_ground_color[1] +
              0.0722f * ve.pbs_ground_color[2],
          0.0f,
          1.0f);
    }
    if (tint_mix && tint_mix->storage) {
      auto *data = static_cast<NodeShaderMix *>(tint_mix->storage);
      data->data_type = SOCK_RGBA;
      data->blend_type = MA_RAMP_BLEND;
      data->clamp_factor = 1;
      set_socket_rgba(tint_mix, SOCK_IN, "A", ve.pbs_horizon_tint);
      set_socket_rgba(tint_mix, SOCK_IN, "B", ve.pbs_zenith_tint);
    }
    if (mul && mul->storage) {
      auto *data = static_cast<NodeShaderMix *>(mul->storage);
      data->data_type = SOCK_RGBA;
      data->blend_type = MA_RAMP_MULT;
      data->clamp_result = 0;
      set_socket_float(mul, SOCK_IN, "Factor", 1.0f);
    }
    link_sockets(sky_tree, tc, "Generated", sep, "Vector");
    link_sockets(sky_tree, sep, "Z", tint_mix, "Factor", SOCK_FLOAT, SOCK_FLOAT);
    link_sockets(sky_tree, sky, "Color", mul, "A", SOCK_RGBA, SOCK_RGBA);
    link_sockets(sky_tree, tint_mix, "Result", mul, "B", SOCK_RGBA, SOCK_RGBA);
    link_sockets(sky_tree, mul, "Result", bg, "Color", SOCK_RGBA, SOCK_RGBA);
    /* Physically calibrated to match pbr_sky_comp at PBS_SKY_RADIANCE_SCALE = 1.0f. */
    set_socket_float(
        bg, SOCK_IN, "Strength", primary_sun_energy * 0.0024f * std::pow(2.0f, ve.pbs_exposure));
    return;
  }
}

static bNodeSocket *socket_at_index(ListBaseT<bNodeSocket> &list, int idx)
{
  int i = 0;
  for (bNodeSocket *s = list.first(); s != nullptr; s = s->next, i++) {
    if (i == idx) {
      return s;
    }
  }
  return nullptr;
}

static void update_ve_clouds_sockets(bNodeTree *cloud_tree,
                                     const WorldVisualEnv &ve,
                                     const Scene *scene,
                                     const bool has_sun,
                                     const float sun_energy)
{
  bNode *max_z = find_node_by_name_ci(cloud_tree, "VE_MaxZ");
  bNode *map = find_node_by_name_ci(cloud_tree, "VE_CloudMap");
  bNode *mask_r = find_node_by_name_ci(cloud_tree, "VE_CloudCov");
  bNode *horiz = find_node_by_name_ci(cloud_tree, "VE_Horizon");
  bNode *mul_op = find_node_by_name_ci(cloud_tree, "VE_MulOp");
  bNode *col_mix = find_node_by_name_ci(cloud_tree, "VE_ColMix");
  bNode *cloud_bg = find_node_by_name_ci(cloud_tree, "VE_CloudBG");

  const float frame_time = scene ?
                               (float(scene->r.cfra + scene->r.subframe) /
                                math::max(float(scene->r.frs_sec) /
                                              math::max(float(scene->r.frs_sec_base), 1e-4f),
                                          1.0f)) :
                               0.0f;
  const float wind_x = std::cos(ve.cl_wind_dir) * ve.cl_wind_speed * frame_time;
  const float wind_y = std::sin(ve.cl_wind_dir) * ve.cl_wind_speed * frame_time;

  if (max_z) {
    max_z->custom1 = NODE_MATH_MAXIMUM;
    set_socket_float(max_z, SOCK_IN, "Value_001", math::max(ve.cl_altitude, 0.05f));
  }
  if (map) {
    const float loc[3] = {wind_x, wind_y, 0.0f};
    const float sc[3] = {ve.cl_scale * 0.25f, ve.cl_scale * 0.25f, 1.0f};
    set_socket_vec3(map, SOCK_IN, "Location", loc);
    set_socket_vec3(map, SOCK_IN, "Scale", sc);
  }
  if (mask_r) {
    /* Exact 0..1 coverage remap: cov=0 -> fully clear, cov=1 -> fully overcast. */
    const float cov = std::clamp(ve.cl_coverage, 0.0f, 1.0f);
    const float soft = math::max(ve.cl_softness * 0.35f, 0.015f);
    const float thresh = (1.0f + soft) * (1.0f - cov) + (-soft) * cov;
    set_socket_float(mask_r, SOCK_IN, "From Min", thresh - soft);
    set_socket_float(mask_r, SOCK_IN, "From Max", thresh + soft);
  }
  if (horiz) {
    set_socket_float(horiz, SOCK_IN, "From Min", 0.02f);
    set_socket_float(horiz, SOCK_IN, "From Max", 0.20f);
  }
  if (mul_op) {
    mul_op->custom1 = NODE_MATH_MULTIPLY;
    const float cov_op = (ve.cl_coverage <= 1e-3f) ? 0.0f : std::clamp(ve.cl_opacity, 0.0f, 1.0f);
    set_socket_float(mul_op, SOCK_IN, "Value_001", cov_op);
  }
  if (col_mix && col_mix->storage) {
    auto *data = static_cast<NodeShaderMix *>(col_mix->storage);
    data->data_type = SOCK_RGBA;
    data->blend_type = MA_RAMP_BLEND;
    data->clamp_factor = 1;
    set_socket_rgba(col_mix, SOCK_IN, "A", ve.cl_shadow_tint);
    set_socket_rgba(col_mix, SOCK_IN, "B", ve.cl_tint);
  }
  if (cloud_bg) {
    /* Physically match PBS Sky / Sun brightness & exposure (0 at night when no sun). */
    const bool use_pbs = (ve.sky_type == WO_VE_SKY_PHYSICALLY_BASED);
    const float exp_mul = use_pbs ? std::pow(2.0f, ve.pbs_exposure) : 1.0f;
    const float bg_str = use_pbs ? (has_sun ? (sun_energy * 0.25f * exp_mul) : 0.0f) :
                                   (has_sun ? math::max(sun_energy * 0.35f, 0.4f) : 1.0f);
    set_socket_float(cloud_bg, SOCK_IN, "Strength", bg_str);
  }
}

static void rebuild_ve_clouds(bNodeTree *cloud_tree,
                              const WorldVisualEnv &ve,
                              const Scene *scene,
                              const bool has_sun,
                              const float sun_energy)
{
  /* In-place non-destructive update when VE_Clouds nodes already exist (avoids full recompile
   * churn on every slider drag). */
  if (find_node_by_name_ci(cloud_tree, "VE_CloudMix") != nullptr &&
      find_node_by_name_ci(cloud_tree, "VE_CloudBG") != nullptr &&
      find_node_by_name_ci(cloud_tree, "VE_CloudCov") != nullptr)
  {
    update_ve_clouds_sockets(cloud_tree, ve, scene, has_sun, sun_energy);
    return;
  }

  clear_node_tree(cloud_tree);
  ensure_interface_socket(cloud_tree, "Sky", "NodeSocketShader", NODE_INTERFACE_SOCKET_INPUT);
  ensure_interface_socket(cloud_tree, "Surface", "NodeSocketShader", NODE_INTERFACE_SOCKET_OUTPUT);

  bNode *gin = add_shader_node(cloud_tree, "NodeGroupInput", "Group Input", -800.0f, 180.0f);
  bNode *gout = add_shader_node(cloud_tree, "NodeGroupOutput", "Group Output", 760.0f, 80.0f);
  bNode *mix_sh = add_shader_node(cloud_tree, "ShaderNodeMixShader", "VE_CloudMix", 520.0f, 80.0f);
  bNode *cloud_bg = add_shader_node(cloud_tree, "ShaderNodeBackground", "VE_CloudBG", 280.0f, -60.0f);

  bNode *tc = add_shader_node(cloud_tree, "ShaderNodeTexCoord", "VE_CloudTC", -960.0f, -140.0f);
  bNode *sep = add_shader_node(cloud_tree, "ShaderNodeSeparateXYZ", "VE_CloudSep", -760.0f, -140.0f);
  bNode *max_z = add_shader_node(cloud_tree, "ShaderNodeMath", "VE_MaxZ", -560.0f, -220.0f);
  bNode *div_x = add_shader_node(cloud_tree, "ShaderNodeMath", "VE_DivX", -360.0f, -80.0f);
  bNode *div_y = add_shader_node(cloud_tree, "ShaderNodeMath", "VE_DivY", -360.0f, -240.0f);
  bNode *comb = add_shader_node(cloud_tree, "ShaderNodeCombineXYZ", "VE_Comb", -180.0f, -160.0f);
  bNode *map = add_shader_node(cloud_tree, "ShaderNodeMapping", "VE_CloudMap", 0.0f, -160.0f);
  bNode *noise = add_shader_node(cloud_tree, "ShaderNodeTexNoise", "VE_CloudNoise", -200.0f, -400.0f);
  bNode *mask_r = add_shader_node(cloud_tree, "ShaderNodeMapRange", "VE_CloudCov", 40.0f, -400.0f);
  bNode *horiz = add_shader_node(cloud_tree, "ShaderNodeMapRange", "VE_Horizon", -360.0f, -420.0f);
  bNode *mul_h = add_shader_node(cloud_tree, "ShaderNodeMath", "VE_MulH", 260.0f, -320.0f);
  bNode *mul_op = add_shader_node(cloud_tree, "ShaderNodeMath", "VE_MulOp", 420.0f, -320.0f);
  bNode *col_mix = add_shader_node(cloud_tree, "ShaderNodeMix", "VE_ColMix", 80.0f, -60.0f);

  if (div_x) {
    div_x->custom1 = NODE_MATH_DIVIDE;
  }
  if (div_y) {
    div_y->custom1 = NODE_MATH_DIVIDE;
  }
  if (noise) {
    set_socket_float(noise, SOCK_IN, "Scale", 1.8f);
    set_socket_float(noise, SOCK_IN, "Detail", 7.0f);
    set_socket_float(noise, SOCK_IN, "Roughness", 0.56f);
    set_socket_float(noise, SOCK_IN, "Distortion", 0.35f);
  }
  if (mul_h) {
    mul_h->custom1 = NODE_MATH_MULTIPLY;
  }

  update_ve_clouds_sockets(cloud_tree, ve, scene, has_sun, sun_energy);

  link_sockets(cloud_tree, tc, "Generated", sep, "Vector");
  link_sockets(cloud_tree, sep, "Z", max_z, "Value");
  link_sockets(cloud_tree, sep, "X", div_x, "Value");
  link_sockets(cloud_tree, max_z, "Value", div_x, "Value_001");
  link_sockets(cloud_tree, sep, "Y", div_y, "Value");
  link_sockets(cloud_tree, max_z, "Value", div_y, "Value_001");
  link_sockets(cloud_tree, div_x, "Value", comb, "X");
  link_sockets(cloud_tree, div_y, "Value", comb, "Y");
  link_sockets(cloud_tree, comb, "Vector", map, "Vector");
  link_sockets(cloud_tree, map, "Vector", noise, "Vector");
  link_sockets(cloud_tree, noise, "Fac", mask_r, "Value");
  link_sockets(cloud_tree, sep, "Z", horiz, "Value");
  link_sockets(cloud_tree, mask_r, "Result", mul_h, "Value");
  link_sockets(cloud_tree, horiz, "Result", mul_h, "Value_001");
  link_sockets(cloud_tree, mul_h, "Value", mul_op, "Value");
  link_sockets(cloud_tree, noise, "Fac", col_mix, "Factor", SOCK_FLOAT, SOCK_FLOAT);
  link_sockets(cloud_tree, col_mix, "Result", cloud_bg, "Color", SOCK_RGBA, SOCK_RGBA);

  if (gin && mix_sh && cloud_bg && mul_op && gout) {
    if (bNodeSocket *in_sky = find_avail_socket(gin, SOCK_OUT, "Sky")) {
      if (bNodeSocket *s1 = socket_at_index(mix_sh->inputs, 1)) {
        bke::node_add_link(*cloud_tree, *gin, *in_sky, *mix_sh, *s1);
      }
    }
    if (bNodeSocket *bg_out = find_avail_socket(cloud_bg, SOCK_OUT, "Background")) {
      if (bNodeSocket *s2 = socket_at_index(mix_sh->inputs, 2)) {
        bke::node_add_link(*cloud_tree, *cloud_bg, *bg_out, *mix_sh, *s2);
      }
    }
    link_sockets(cloud_tree, mul_op, "Value", mix_sh, "Fac");
    link_sockets(cloud_tree, mix_sh, "Shader", gout, "Surface");
  }
}

static void rebuild_ve_fog(bNodeTree *fog_tree, const WorldVisualEnv &ve)
{
  clear_node_tree(fog_tree);
  ensure_interface_socket(fog_tree, "Volume", "NodeSocketShader", NODE_INTERFACE_SOCKET_OUTPUT);

  bNode *gout = add_shader_node(fog_tree, "NodeGroupOutput", "Group Output", 580.0f, 0.0f);
  bNode *vs = add_shader_node(fog_tree, "ShaderNodeVolumeScatter", "VE_VolScatter", 320.0f, 0.0f);
  bNode *cam = add_shader_node(fog_tree, "ShaderNodeCameraData", "VE_CamData", -420.0f, 100.0f);
  bNode *dist_r = add_shader_node(fog_tree, "ShaderNodeMapRange", "VE_DistClamp", -180.0f, 100.0f);
  bNode *geom = add_shader_node(fog_tree, "ShaderNodeNewGeometry", "VE_Geom", -420.0f, -140.0f);
  bNode *sep = add_shader_node(fog_tree, "ShaderNodeSeparateXYZ", "VE_PosZ", -220.0f, -140.0f);
  bNode *h_r = add_shader_node(fog_tree, "ShaderNodeMapRange", "VE_Height", -20.0f, -140.0f);
  bNode *mul_dh = add_shader_node(fog_tree, "ShaderNodeMath", "VE_MulDH", 120.0f, 0.0f);
  bNode *mul_d = add_shader_node(fog_tree, "ShaderNodeMath", "VE_MulDen", 120.0f, -160.0f);

  set_socket_rgba(vs, SOCK_IN, "Color", ve.fog_color);
  set_socket_float(vs, SOCK_IN, "Anisotropy", std::clamp(ve.fog_anisotropy, -0.9f, 0.9f));

  if (dist_r) {
    /* Safe clamp to 0 beyond fog_max_distance so infinite SUN rays are never extinguished. */
    const float max_d = (ve.flags & WO_VE_FOG_CLAMP_SUN) ?
                            math::max(ve.fog_max_distance, ve.fog_start + 1.0f) :
                            math::max(ve.fog_end, ve.fog_start + 1.0f);
    set_socket_float(dist_r, SOCK_IN, "From Min", math::max(ve.fog_start, 0.0f));
    set_socket_float(dist_r, SOCK_IN, "From Max", max_d);
    set_socket_float(dist_r, SOCK_IN, "To Min", 1.0f);
    set_socket_float(dist_r, SOCK_IN, "To Max", 0.0f);
  }
  if (h_r) {
    const float max_h = math::max(ve.fog_max_height, ve.fog_base_height + 0.5f);
    set_socket_float(h_r, SOCK_IN, "From Min", ve.fog_base_height);
    set_socket_float(h_r, SOCK_IN, "From Max", max_h);
    set_socket_float(h_r, SOCK_IN, "To Min", 1.0f);
    set_socket_float(h_r, SOCK_IN, "To Max", 0.0f);
  }
  if (mul_dh) {
    mul_dh->custom1 = NODE_MATH_MULTIPLY;
  }
  if (mul_d) {
    mul_d->custom1 = NODE_MATH_MULTIPLY;
    set_socket_float(mul_d, SOCK_IN, "Value_001", math::max(ve.fog_density, 0.0f));
  }

  link_sockets(fog_tree, cam, "View Z Depth", dist_r, "Value");
  link_sockets(fog_tree, geom, "Position", sep, "Vector");
  link_sockets(fog_tree, sep, "Z", h_r, "Value");
  link_sockets(fog_tree, dist_r, "Result", mul_dh, "Value");
  link_sockets(fog_tree, h_r, "Result", mul_dh, "Value_001");
  link_sockets(fog_tree, mul_dh, "Value", mul_d, "Value");
  link_sockets(fog_tree, mul_d, "Value", vs, "Density");
  link_sockets(fog_tree, vs, "Volume", gout, "Volume");
}

}  // namespace

void BKE_world_visual_env_sync_sun(World *world)
{
  if (world == nullptr) {
    return;
  }
  WorldVisualEnv &ve = world->visual_env;
  Object *sun_ob = ve.sun_object;
  if (sun_ob == nullptr || sun_ob->type != OB_LAMP || sun_ob->data == nullptr) {
    return;
  }
  Light *light = id_cast<Light *>(sun_ob->data);
  if (light->type != LA_SUN) {
    return;
  }

  const float4x4 &obmat = sun_ob->object_to_world();
  /* Local +Z points from scene toward the sun disk for a Blender SUN light. */
  const float3 to_sun = math::normalize(float3(obmat[2][0], obmat[2][1], obmat[2][2]));
  const float elevation = std::asin(std::clamp(to_sun.z, -1.0f, 1.0f));
  const float rotation = std::atan2(-to_sun.x, to_sun.y);

  ve.pbs_sun_elevation = elevation;
  ve.pbs_sun_rotation = rotation;
  ve.pbs_sun_size = light->sun_angle;

  if (ve.flags & WO_VE_SYNC_SUN_ENERGY) {
    const float h = std::clamp(to_sun.z, 0.0f, 1.0f);
    if (to_sun.z < -0.05f) {
      light->energy = 0.08f;
      light->r = 0.35f;
      light->g = 0.45f;
      light->b = 0.85f;
    }
    else {
      light->energy = 0.8f + 4.2f * std::pow(h, 0.45f);
      const float warm = 1.0f - std::clamp(h / 0.35f, 0.0f, 1.0f);
      light->r = 1.0f;
      light->g = 1.0f - 0.35f * warm;
      light->b = 1.0f - 0.72f * warm;
    }
  }
}

static bool sync_ve_from_scene_suns(const Scene *scene, World *world, float &r_primary_energy)
{
  r_primary_energy = 0.0f;
  if (scene == nullptr || world == nullptr) {
    return false;
  }
  WorldVisualEnv &ve = world->visual_env;

  /* Derive Nishita / World-probe sky direction from the brightest visible LA_SUN in scene
   * without mutating any Directional Light's transform, energy or color (Unity HDRP parity). */
  const Object *best_sun = nullptr;
  float best_energy = 0.0f;
  FOREACH_SCENE_OBJECT_BEGIN (const_cast<Scene *>(scene), ob) {
    if (ob->type == OB_LAMP && ob->data != nullptr && (ob->visibility_flag & OB_HIDE_VIEWPORT) == 0)
    {
      const Light *la = id_cast<const Light *>(ob->data);
      if (la->type == LA_SUN) {
        const float power = BKE_light_power(*la);
        if (power > best_energy) {
          best_energy = power;
          best_sun = ob;
        }
      }
    }
  }
  FOREACH_SCENE_OBJECT_END;

  if (best_sun == nullptr) {
    return false;
  }
  r_primary_energy = best_energy;
  const Light *light = id_cast<const Light *>(best_sun->data);
  const float4x4 &obmat = best_sun->object_to_world();
  const float3 to_sun_raw = float3(obmat[2][0], obmat[2][1], obmat[2][2]);
  if (math::length(to_sun_raw) < 1e-6f) {
    return true;
  }
  const float3 to_sun = math::normalize(to_sun_raw);
  ve.pbs_sun_elevation = std::asin(std::clamp(to_sun.z, -1.0f, 1.0f));
  ve.pbs_sun_rotation = std::atan2(-to_sun.x, to_sun.y);
  ve.pbs_sun_size = light->sun_angle;
  return true;
}

void BKE_world_visual_env_ensure_sun(Main *bmain, Scene *scene, World *world)
{
  if (bmain == nullptr || scene == nullptr || world == nullptr) {
    return;
  }
  WorldVisualEnv &ve = world->visual_env;

  /* If ANY Directional Light (LA_SUN) already exists in the scene, do not create another one. */
  FOREACH_SCENE_OBJECT_BEGIN (const_cast<Scene *>(scene), ob) {
    if (ob->type == OB_LAMP && ob->data != nullptr) {
      const Light *la = id_cast<const Light *>(ob->data);
      if (la->type == LA_SUN) {
        return;
      }
    }
  }
  FOREACH_SCENE_OBJECT_END;

  /* Create a new Directional Light (SUN) in the Scene Collection root. */
  Light *sun_light = static_cast<Light *>(BKE_id_new(bmain, ID_LA, "Directional Light"));
  if (sun_light == nullptr) {
    return;
  }
  sun_light->type = LA_SUN;
  sun_light->energy = 4.0f;
  sun_light->r = 1.0f;
  sun_light->g = 0.96f;
  sun_light->b = 0.90f;
  sun_light->sun_angle = ve.pbs_sun_size;

  Object *sun_ob = BKE_object_add_only_object(bmain, OB_LAMP, "Directional Light");
  if (sun_ob == nullptr) {
    return;
  }
  sun_ob->data = id_cast<ID *>(sun_light);
  sun_ob->loc[0] = 0.0f;
  sun_ob->loc[1] = 0.0f;
  sun_ob->loc[2] = 10.0f;
  /* Match default elevation (~30 deg above horizon) and slight azimuth. */
  sun_ob->rot[0] = DEG2RADF(90.0f) - ve.pbs_sun_elevation;
  sun_ob->rot[1] = 0.0f;
  sun_ob->rot[2] = ve.pbs_sun_rotation;
  if (sun_ob->runtime != nullptr) {
    BKE_object_to_mat4(sun_ob, sun_ob->runtime->object_to_world.ptr());
  }

  if (scene->master_collection != nullptr) {
    BKE_collection_object_add(bmain, scene->master_collection, sun_ob);
  }
  ve.sun_object = sun_ob;
  DEG_id_tag_update(&sun_ob->id, ID_RECALC_TRANSFORM);
  DEG_id_tag_update(&scene->id, ID_RECALC_SYNC_TO_EVAL);
  DEG_relations_tag_update(bmain);
}

void BKE_world_visual_env_sync(Main *bmain, Scene *scene, World *world)
{
  if (world == nullptr || world->nodetree == nullptr) {
    return;
  }
  WorldVisualEnv &ve = world->visual_env;

  /* Visual Environment is always in the stack; strip removed HDRI/Gradient Sky types. */
  ve.override_flags |= WO_VE_OV_VISUAL_ENV;
  ve.override_flags &= ~(WO_VE_OV_HDRI_SKY | WO_VE_OV_GRADIENT_SKY);
  if (ve.sky_type == WO_VE_SKY_HDRI || ve.sky_type == WO_VE_SKY_GRADIENT) {
    ve.sky_type = WO_VE_SKY_CUSTOM;
  }

  /* Custom mode is strictly non-destructive: preserve user's node graph, and allow Cloud Layer
   * to splice/unsplice VE_Clouds cleanly right before World Output.Surface. */
  if (ve.sky_type == WO_VE_SKY_CUSTOM) {
    bNodeTree *ntree = world->nodetree;
    bNode *out = find_node_by_name_ci(ntree, "World Output");
    bNodeSocket *surf_in = out ? find_avail_socket(out, SOCK_IN, "Surface") : nullptr;
    if (surf_in == nullptr) {
      return;
    }

    float primary_sun_energy = 0.0f;
    const bool has_visible_sun = sync_ve_from_scene_suns(scene, world, primary_sun_energy);

    bNode *src = nullptr;
    bNodeSocket *src_sock = nullptr;
    for (bNodeLink *link = ntree->links.first(); link != nullptr; link = link->next) {
      if (link->tosock == surf_in) {
        src = link->fromnode;
        src_sock = link->fromsock;
        break;
      }
    }

    /* Restore default Background if switching back from Physically Based Sky / None. */
    if (src != nullptr && STREQ(src->name, "VE_Sky")) {
      remove_links_to_socket(ntree, surf_in);
      bNode *bg = find_node_by_name_ci(ntree, "Background");
      if (bg == nullptr) {
        bg = add_shader_node(ntree, "ShaderNodeBackground", "Background", 200.0f, 0.0f);
      }
      if (bg != nullptr) {
        link_sockets(ntree, bg, "Background", out, "Surface");
        src = bg;
        src_sock = find_avail_socket(bg, SOCK_OUT, "Background");
      }
    }

    const bool use_cloud_layer = (ve.override_flags & WO_VE_OV_CLOUD_LAYER) != 0 &&
                                 (ve.flags & WO_VE_EN_CLOUD_LAYER) != 0 &&
                                 (ve.flags & WO_VE_EN_VISUAL_ENV) != 0;
    bNode *cloud_node = find_node_by_name_ci(ntree, "VE_Clouds");
    if (use_cloud_layer) {
      char cloud_name[64];
      SNPRINTF_UTF8(cloud_name, "VE_Clouds_%s", world->id.name + 2);
      bNodeTree *cloud_tree = get_or_create_group_tree(bmain, ntree, cloud_name);
      if (cloud_tree != nullptr) {
        rebuild_ve_clouds(cloud_tree, ve, scene, has_visible_sun, primary_sun_energy);
        if (bmain != nullptr) {
          BKE_ntree_update_after_single_tree_change(*bmain, *cloud_tree);
        }
        if (cloud_node == nullptr) {
          cloud_node = add_shader_node(ntree, "ShaderNodeGroup", "VE_Clouds", 280.0f, 80.0f);
        }
        if (cloud_node != nullptr) {
          cloud_node->id = reinterpret_cast<ID *>(cloud_tree);
          bke::node_declaration_ensure(*ntree, *cloud_node);
          bNodeSocket *cloud_in = find_avail_socket(cloud_node, SOCK_IN, "Sky");
          if (src != nullptr && src != cloud_node && src_sock != nullptr && cloud_in != nullptr) {
            remove_links_to_socket(ntree, cloud_in);
            bke::node_add_link(*ntree, *src, *src_sock, *cloud_node, *cloud_in);
          }
          if (src != cloud_node) {
            remove_links_to_socket(ntree, surf_in);
            link_sockets(ntree, cloud_node, "Surface", out, "Surface");
          }
          BKE_ntree_update_tag_node_property(ntree, cloud_node);
        }
      }
    }
    else if (cloud_node != nullptr) {
      /* Unsplice VE_Clouds cleanly, restoring whatever fed its Sky socket (or Background). */
      bNode *orig_src = nullptr;
      bNodeSocket *orig_sock = nullptr;
      bNodeSocket *cloud_in = find_avail_socket(cloud_node, SOCK_IN, "Sky");
      if (cloud_in != nullptr) {
        for (bNodeLink *link = ntree->links.first(); link != nullptr; link = link->next) {
          if (link->tosock == cloud_in) {
            orig_src = link->fromnode;
            orig_sock = link->fromsock;
            break;
          }
        }
      }
      if (src == cloud_node) {
        remove_links_to_socket(ntree, surf_in);
        if (orig_src != nullptr && orig_sock != nullptr && !STREQ(orig_src->name, "VE_Sky")) {
          bke::node_add_link(*ntree, *orig_src, *orig_sock, *out, *surf_in);
        }
        else {
          bNode *bg = find_node_by_name_ci(ntree, "Background");
          if (bg == nullptr) {
            bg = add_shader_node(ntree, "ShaderNodeBackground", "Background", 200.0f, 0.0f);
          }
          if (bg != nullptr) {
            link_sockets(ntree, bg, "Background", out, "Surface");
          }
        }
      }
      bke::node_remove_node(bmain, *ntree, *cloud_node, true);
    }

    if (bmain != nullptr) {
      BKE_ntree_update_after_single_tree_change(*bmain, *ntree);
    }
    DEG_id_tag_update(&world->id, ID_RECALC_SHADING);
    return;
  }

  /* Automatically create a Directional Light when Physically Based Sky is active and none exist. */
  if (ve.sky_type == WO_VE_SKY_PHYSICALLY_BASED && (ve.flags & WO_VE_EN_VISUAL_ENV) != 0) {
    BKE_world_visual_env_ensure_sun(bmain, scene, world);
  }

  float primary_sun_energy = 0.0f;
  const bool has_visible_sun = sync_ve_from_scene_suns(scene, world, primary_sun_energy);

  bNodeTree *ntree = world->nodetree;
  bNode *out = find_node_by_name_ci(ntree, "World Output");
  if (out == nullptr) {
    out = add_shader_node(ntree, "ShaderNodeOutputWorld", "World Output", 480.0f, 0.0f);
  }
  if (out == nullptr) {
    return;
  }

  char sky_name[64];
  char cloud_name[64];
  char fog_name[64];
  SNPRINTF_UTF8(sky_name, "VE_Sky_%s", world->id.name + 2);
  SNPRINTF_UTF8(cloud_name, "VE_Clouds_%s", world->id.name + 2);
  SNPRINTF_UTF8(fog_name, "VE_Fog_%s", world->id.name + 2);

  /* Remove previous links into World Output only; preserve unrelated user nodes. */
  remove_links_to_socket(ntree, find_avail_socket(out, SOCK_IN, "Surface"));
  remove_links_to_socket(ntree, find_avail_socket(out, SOCK_IN, "Volume"));

  /* 1. VE_Sky node group */
  bNodeTree *sky_tree = get_or_create_group_tree(bmain, ntree, sky_name);
  bNode *sky_node = find_node_by_name_ci(ntree, "VE_Sky");
  if (sky_tree != nullptr) {
    rebuild_ve_sky(sky_tree, ve, has_visible_sun, primary_sun_energy);
    BKE_ntree_update_after_single_tree_change(*bmain, *sky_tree);
    if (sky_node == nullptr) {
      sky_node = add_shader_node(ntree, "ShaderNodeGroup", "VE_Sky", -200.0f, 80.0f);
    }
    if (sky_node != nullptr) {
      sky_node->id = reinterpret_cast<ID *>(sky_tree);
      bke::node_declaration_ensure(*ntree, *sky_node);
      BKE_ntree_update_tag_node_property(ntree, sky_node);
      BKE_ntree_update_after_single_tree_change(*bmain, *ntree);
    }
  }

  /* 2. VE_Clouds 2D procedural layer */
  const bool use_cloud_layer = (ve.override_flags & WO_VE_OV_CLOUD_LAYER) != 0 &&
                               (ve.flags & WO_VE_EN_CLOUD_LAYER) != 0 &&
                               (ve.flags & WO_VE_EN_VISUAL_ENV) != 0 &&
                               ve.sky_type != WO_VE_SKY_NONE;
  if (use_cloud_layer && sky_node != nullptr) {
    bNodeTree *cloud_tree = get_or_create_group_tree(bmain, ntree, cloud_name);
    bNode *cloud_node = find_node_by_name_ci(ntree, "VE_Clouds");
    if (cloud_tree != nullptr) {
      rebuild_ve_clouds(cloud_tree, ve, scene, has_visible_sun, primary_sun_energy);
      BKE_ntree_update_after_single_tree_change(*bmain, *cloud_tree);
      if (cloud_node == nullptr) {
        cloud_node = add_shader_node(ntree, "ShaderNodeGroup", "VE_Clouds", 140.0f, 80.0f);
      }
      if (cloud_node != nullptr) {
        cloud_node->id = reinterpret_cast<ID *>(cloud_tree);
        bke::node_declaration_ensure(*ntree, *cloud_node);
        BKE_ntree_update_tag_node_property(ntree, cloud_node);
        link_sockets(ntree, sky_node, "Surface", cloud_node, "Sky");
        link_sockets(ntree, cloud_node, "Surface", out, "Surface");
      }
    }
  }
  else {
    if (bNode *cloud_node = find_node_by_name_ci(ntree, "VE_Clouds")) {
      bke::node_remove_node(bmain, *ntree, *cloud_node, true);
    }
    if (sky_node != nullptr) {
      link_sockets(ntree, sky_node, "Surface", out, "Surface");
    }
  }

  /* 3. VE_Fog (Volumetric mode only; Mist & Linear run in screen-space C++ shaders). */
  const bool use_vol_fog = (ve.override_flags & WO_VE_OV_FOG) != 0 &&
                           (ve.flags & WO_VE_EN_FOG) != 0 &&
                           ve.fog_mode == WO_VE_FOG_VOLUMETRIC;
  if (use_vol_fog) {
    bNodeTree *fog_tree = get_or_create_group_tree(bmain, ntree, fog_name);
    bNode *fog_node = find_node_by_name_ci(ntree, "VE_Fog");
    if (fog_tree != nullptr) {
      rebuild_ve_fog(fog_tree, ve);
      BKE_ntree_update_after_single_tree_change(*bmain, *fog_tree);
      if (fog_node == nullptr) {
        fog_node = add_shader_node(ntree, "ShaderNodeGroup", "VE_Fog", 140.0f, -180.0f);
      }
      if (fog_node != nullptr) {
        fog_node->id = reinterpret_cast<ID *>(fog_tree);
        bke::node_declaration_ensure(*ntree, *fog_node);
        BKE_ntree_update_tag_node_property(ntree, fog_node);
        BKE_ntree_update_after_single_tree_change(*bmain, *ntree);
        link_sockets(ntree, fog_node, "Volume", out, "Volume");
      }
    }
  }

  BKE_ntree_update_after_single_tree_change(*bmain, *ntree);
  DEG_id_tag_update(&world->id, ID_RECALC_SHADING);
}

void BKE_world_visual_env_reset_override(Main *bmain,
                                         Scene *scene,
                                         World *world,
                                         int override_flag)
{
  if (world == nullptr) {
    return;
  }
  WorldVisualEnv &ve = world->visual_env;
  const WorldVisualEnv def;

  switch (override_flag) {
    case WO_VE_OV_VISUAL_ENV:
      ve.override_flags |= WO_VE_OV_VISUAL_ENV;
      ve.flags |= WO_VE_EN_VISUAL_ENV;
      ve.sky_type = WO_VE_SKY_CUSTOM;
      ve.preset = WO_VE_PRESET_CUSTOM;
      ve.sun_object = nullptr;
      ve.flags &= ~WO_VE_SYNC_SUN_ENERGY;
      break;
    case WO_VE_OV_PBS_SKY:
      ve.pbs_model = def.pbs_model;
      ve.pbs_sun_size = def.pbs_sun_size;
      ve.pbs_sun_intensity = def.pbs_sun_intensity;
      ve.pbs_sun_elevation = def.pbs_sun_elevation;
      ve.pbs_sun_rotation = def.pbs_sun_rotation;
      ve.pbs_air_density = def.pbs_air_density;
      ve.pbs_air_max_altitude = def.pbs_air_max_altitude;
      copy_rgb(ve.pbs_air_tint, def.pbs_air_tint);
      ve.pbs_dust_density = def.pbs_dust_density;
      ve.pbs_aerosol_density = def.pbs_aerosol_density;
      copy_rgb(ve.pbs_aerosol_tint, def.pbs_aerosol_tint);
      ve.pbs_aerosol_anisotropy = def.pbs_aerosol_anisotropy;
      ve.pbs_aerosol_max_altitude = def.pbs_aerosol_max_altitude;
      ve.pbs_ozone_density = def.pbs_ozone_density;
      ve.pbs_altitude = def.pbs_altitude;
      ve.pbs_exposure = def.pbs_exposure;
      ve.pbs_color_saturation = def.pbs_color_saturation;
      ve.pbs_alpha_saturation = def.pbs_alpha_saturation;
      ve.pbs_alpha_multiplier = def.pbs_alpha_multiplier;
      ve.pbs_horizon_zenith_shift = def.pbs_horizon_zenith_shift;
      copy_rgb(ve.pbs_horizon_tint, def.pbs_horizon_tint);
      copy_rgb(ve.pbs_zenith_tint, def.pbs_zenith_tint);
      copy_rgb(ve.pbs_ground_color, def.pbs_ground_color);
      ve.flags |= WO_VE_PBS_SUN_DISC | WO_VE_PBS_TINT_SUN_FROM_SKY;
      break;
    case WO_VE_OV_CLOUD_LAYER:
      ve.cl_coverage = def.cl_coverage;
      ve.cl_opacity = def.cl_opacity;
      ve.cl_scale = def.cl_scale;
      ve.cl_softness = def.cl_softness;
      ve.cl_altitude = def.cl_altitude;
      ve.cl_wind_speed = def.cl_wind_speed;
      ve.cl_wind_dir = def.cl_wind_dir;
      copy_rgb(ve.cl_tint, def.cl_tint);
      copy_rgb(ve.cl_shadow_tint, def.cl_shadow_tint);
      break;
    case WO_VE_OV_VOL_CLOUDS:
      ve.vc_coverage = def.vc_coverage;
      ve.vc_density = def.vc_density;
      ve.vc_bottom_altitude = def.vc_bottom_altitude;
      ve.vc_thickness = def.vc_thickness;
      ve.vc_wind_speed = def.vc_wind_speed;
      ve.vc_wind_dir = def.vc_wind_dir;
      ve.vc_shape_scale = def.vc_shape_scale;
      ve.vc_detail_scale = def.vc_detail_scale;
      copy_rgb(ve.vc_sun_light, def.vc_sun_light);
      copy_rgb(ve.vc_ambient_light, def.vc_ambient_light);
      ve.vc_steps = def.vc_steps;
      break;
    case WO_VE_OV_FOG:
      ve.fog_mode = def.fog_mode;
      copy_rgb(ve.fog_color, def.fog_color);
      ve.fog_density = def.fog_density;
      ve.fog_start = def.fog_start;
      ve.fog_end = def.fog_end;
      ve.fog_anisotropy = def.fog_anisotropy;
      ve.fog_base_height = def.fog_base_height;
      ve.fog_max_height = def.fog_max_height;
      ve.fog_max_distance = def.fog_max_distance;
      ve.fog_sun_inscatter = def.fog_sun_inscatter;
      ve.flags |= WO_VE_FOG_CLAMP_SUN;
      break;
    case WO_VE_OV_LINEAR_FOG:
      copy_rgb(ve.lfog_color, def.lfog_color);
      ve.lfog_start = def.lfog_start;
      ve.lfog_end = def.lfog_end;
      ve.lfog_opacity = def.lfog_opacity;
      ve.flags &= ~WO_VE_LFOG_AFFECT_SKY;
      break;
    case WO_VE_OV_SUN_SETTINGS:
      world->sun_threshold = 10.0f;
      world->sun_angle = DEG2RADF(0.526f);
      world->sun_shadow_maximum_resolution = 0.001f;
      world->sun_shadow_jitter_overblur = 10.0f;
      world->sun_shadow_filter_radius = 1.0f;
      world->flag |= WO_USE_SUN_SHADOW;
      world->flag &= ~WO_USE_SUN_SHADOW_JITTER;
      break;
    case WO_VE_OV_PROBE_DISPLAY:
      world->probe_resolution = LIGHT_PROBE_RESOLUTION_1024;
      set_rgb(&world->horr, 0.05f, 0.05f, 0.05f);
      break;
    default:
      break;
  }

  BKE_world_visual_env_sync(bmain, scene, world);
}

}  // namespace blender
