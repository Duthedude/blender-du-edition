/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup RNA
 */

#include <cfloat>
#include <cstdlib>

#include "RNA_define.hh"

#include "BLI_math_rotation_c.hh"

#include "rna_internal.hh"

#include "DNA_world_types.h"

#include "WM_types.hh"

#ifdef RNA_RUNTIME

#  include <fmt/format.h>

#  include "BKE_context.hh"
#  include "BKE_layer.hh"
#  include "BKE_main.hh"
#  include "BKE_report.hh"
#  include "BKE_texture.h"
#  include "BKE_world.h"

#  include "BLI_listbase.hh"

#  include "DNA_image_types.h"
#  include "DNA_light_types.h"
#  include "DNA_object_enums.h"
#  include "DNA_object_types.h"

#  include "DEG_depsgraph.hh"
#  include "DEG_depsgraph_build.hh"

#  include "ED_node.hh"

#  include "WM_api.hh"

namespace blender {

static PointerRNA rna_World_lighting_get(PointerRNA *ptr)
{
  return RNA_pointer_create_with_parent(*ptr, RNA_WorldLighting, ptr->owner_id);
}

static PointerRNA rna_World_mist_get(PointerRNA *ptr)
{
  return RNA_pointer_create_with_parent(*ptr, RNA_WorldMistSettings, ptr->owner_id);
}

static PointerRNA rna_World_visual_env_get(PointerRNA *ptr)
{
  World *wo = id_cast<World *>(ptr->owner_id);
  return RNA_pointer_create_with_parent(*ptr, RNA_WorldVisualEnvironment, &wo->visual_env);
}

static bool rna_World_ve_sun_poll(PointerRNA * /*ptr*/, PointerRNA value)
{
  const Object *ob = static_cast<const Object *>(value.data);
  return ob != nullptr && ob->type == OB_LAMP && ob->data != nullptr &&
         id_cast<const Light *>(ob->data)->type == LA_SUN;
}

static void rna_World_ve_update(Main *bmain, Scene *scene, PointerRNA *ptr)
{
  World *wo = id_cast<World *>(ptr->owner_id);
  BKE_world_visual_env_sync(bmain, scene, wo);
  DEG_id_tag_update(&wo->id, ID_RECALC_SYNC_TO_EVAL | ID_RECALC_SHADING);
  /* Tag all SUN lights so EEVEE and Cycles re-sync atmospheric sun tint immediately. */
  if (bmain != nullptr) {
    for (Light &la : bmain->lights) {
      if (la.type == LA_SUN) {
        DEG_id_tag_update(&la.id, ID_RECALC_SYNC_TO_EVAL);
      }
    }
  }
  WM_main_add_notifier(NC_WORLD | ND_WORLD_DRAW, wo);
  WM_main_add_notifier(NC_OBJECT | ND_DRAW, nullptr);
}

static void rna_World_ve_draw_update(Main * /*bmain*/, Scene * /*scene*/, PointerRNA *ptr)
{
  World *wo = id_cast<World *>(ptr->owner_id);
  DEG_id_tag_update(&wo->id, 0);
  WM_main_add_notifier(NC_WORLD | ND_WORLD_DRAW, wo);
  WM_main_add_notifier(NC_OBJECT | ND_DRAW, nullptr);
}

static void rna_World_ve_vc_update(Main *bmain, Scene * /*scene*/, PointerRNA *ptr)
{
  World *wo = id_cast<World *>(ptr->owner_id);
  /* Sync to evaluated World and trigger Cycles World/Sun re-sync without rebuilding world nodes. */
  DEG_id_tag_update(&wo->id, ID_RECALC_SYNC_TO_EVAL | ID_RECALC_SHADING);
  if (bmain != nullptr) {
    for (Light &la : bmain->lights) {
      if (la.type == LA_SUN) {
        DEG_id_tag_update(&la.id, ID_RECALC_SYNC_TO_EVAL);
      }
    }
  }
  WM_main_add_notifier(NC_WORLD | ND_WORLD_DRAW, wo);
  WM_main_add_notifier(NC_OBJECT | ND_DRAW, nullptr);
}

static void rna_World_ve_vc_preset_set(PointerRNA *ptr, int value)
{
  WorldVisualEnv *ve = static_cast<WorldVisualEnv *>(ptr->data);
  if (ve != nullptr) {
    BKE_world_visual_env_apply_vc_preset(*ve, value);
  }
}

static void rna_World_cloud_layer_update(Main *bmain, Scene *scene, PointerRNA *ptr)
{
  rna_World_ve_vc_update(bmain, scene, ptr);
}

static void rna_World_cloud_layer_creative_update(Main *bmain, Scene *scene, PointerRNA *ptr)
{
  WorldCloudLayer *layer = static_cast<WorldCloudLayer *>(ptr->data);
  if (layer != nullptr && layer->type == WO_CLOUD_LAYER_CREATIVE_VOLUME) {
    BKE_world_cloud_layer_sync_creative(layer);
  }
  rna_World_ve_vc_update(bmain, scene, ptr);
}

static WorldCloudLayer *rna_World_cloud_layers_new(
    World *wo, ReportList *reports, int type, const char *name)
{
  WorldCloudLayer *layer = BKE_world_cloud_layer_add(wo, type, name);
  if (layer == nullptr) {
    BKE_reportf(
        reports, RPT_WARNING, "Maximum of %d cloud layers reached", MAX_WORLD_CLOUD_LAYERS);
    return nullptr;
  }
  DEG_id_tag_update(&wo->id, ID_RECALC_SYNC_TO_EVAL | ID_RECALC_SHADING);
  WM_main_add_notifier(NC_WORLD | ND_WORLD_DRAW, wo);
  WM_main_add_notifier(NC_OBJECT | ND_DRAW, nullptr);
  return layer;
}

static WorldCloudLayer *rna_World_cloud_layers_duplicate(
    World *wo, ReportList *reports, PointerRNA *layer_ptr)
{
  const WorldCloudLayer *src = static_cast<const WorldCloudLayer *>(layer_ptr->data);
  WorldCloudLayer *dup = BKE_world_cloud_layer_duplicate(wo, src);
  if (dup == nullptr) {
    BKE_reportf(
        reports, RPT_WARNING, "Maximum of %d cloud layers reached", MAX_WORLD_CLOUD_LAYERS);
    return nullptr;
  }
  DEG_id_tag_update(&wo->id, ID_RECALC_SYNC_TO_EVAL | ID_RECALC_SHADING);
  WM_main_add_notifier(NC_WORLD | ND_WORLD_DRAW, wo);
  WM_main_add_notifier(NC_OBJECT | ND_DRAW, nullptr);
  return dup;
}

static void rna_World_cloud_layers_remove(World *wo, ReportList *reports, PointerRNA *layer_ptr)
{
  WorldCloudLayer *layer = static_cast<WorldCloudLayer *>(layer_ptr->data);
  if (!BKE_world_cloud_layer_remove(wo, layer)) {
    BKE_report(reports, RPT_ERROR, "Cloud layer not found in world");
    return;
  }
  layer_ptr->invalidate();
  DEG_id_tag_update(&wo->id, ID_RECALC_SYNC_TO_EVAL | ID_RECALC_SHADING);
  WM_main_add_notifier(NC_WORLD | ND_WORLD_DRAW, wo);
  WM_main_add_notifier(NC_OBJECT | ND_DRAW, nullptr);
}

static void rna_World_cloud_layers_move(World *wo, int from_index, int to_index)
{
  if (BKE_world_cloud_layer_move(wo, from_index, to_index)) {
    DEG_id_tag_update(&wo->id, ID_RECALC_SYNC_TO_EVAL | ID_RECALC_SHADING);
    WM_main_add_notifier(NC_WORLD | ND_WORLD_DRAW, wo);
    WM_main_add_notifier(NC_OBJECT | ND_DRAW, nullptr);
  }
}

static void rna_WorldCloudLayer_convert_to_procedural(ID *id, WorldCloudLayer *layer)
{
  BKE_world_cloud_layer_convert_creative_to_procedural(layer);
  if (id != nullptr) {
    DEG_id_tag_update(id, ID_RECALC_SYNC_TO_EVAL | ID_RECALC_SHADING);
    WM_main_add_notifier(NC_WORLD | ND_WORLD_DRAW, id);
  }
}

static int rna_World_active_cloud_layer_index_get(PointerRNA *ptr)
{
  World *wo = id_cast<World *>(ptr->owner_id);
  const int count = BLI_listbase_count(&wo->cloud_layers);
  if (count <= 0) {
    return 0;
  }
  return std::clamp(wo->active_cloud_layer, 0, count - 1);
}

static void rna_World_active_cloud_layer_index_set(PointerRNA *ptr, int value)
{
  World *wo = id_cast<World *>(ptr->owner_id);
  const int count = BLI_listbase_count(&wo->cloud_layers);
  wo->active_cloud_layer = (count > 0) ? std::clamp(value, 0, count - 1) : 0;
}

static void rna_World_active_cloud_layer_index_range(
    PointerRNA *ptr, int *min, int *max, int * /*softmin*/, int * /*softmax*/)
{
  World *wo = id_cast<World *>(ptr->owner_id);
  *min = 0;
  *max = std::max(0, BLI_listbase_count(&wo->cloud_layers) - 1);
}

static void rna_WorldCloudLayer_noise_slots_begin(CollectionPropertyIterator *iter, PointerRNA *ptr)
{
  WorldCloudLayer *layer = static_cast<WorldCloudLayer *>(ptr->data);
  rna_iterator_array_begin(iter,
                           ptr,
                           layer->noise_slots,
                           sizeof(WorldCloudNoiseSlot),
                           WO_CLOUD_NOISE_SLOT_COUNT,
                           0,
                           nullptr);
}

static PointerRNA rna_WorldCloudLayer_active_noise_slot_data_get(PointerRNA *ptr)
{
  WorldCloudLayer *layer = static_cast<WorldCloudLayer *>(ptr->data);
  const int idx = std::clamp(layer->active_noise_slot, 0, WO_CLOUD_NOISE_SLOT_COUNT - 1);
  return RNA_pointer_create_with_parent(*ptr, RNA_WorldCloudNoiseSlot, &layer->noise_slots[idx]);
}

static std::optional<std::string> rna_WorldCloudLayer_path(const PointerRNA *ptr)
{
  const World *wo = id_cast<const World *>(ptr->owner_id);
  const WorldCloudLayer *layer = static_cast<const WorldCloudLayer *>(ptr->data);
  if (wo == nullptr || layer == nullptr) {
    return std::nullopt;
  }
  int idx = 0;
  for (const WorldCloudLayer &iter : wo->cloud_layers) {
    if (&iter == layer) {
      return fmt::format("cloud_layers[{}]", idx);
    }
    idx++;
  }
  return std::nullopt;
}

static std::optional<std::string> rna_WorldCloudNoiseSlot_path(const PointerRNA *ptr)
{
  const World *wo = id_cast<const World *>(ptr->owner_id);
  const WorldCloudNoiseSlot *slot = static_cast<const WorldCloudNoiseSlot *>(ptr->data);
  if (wo == nullptr || slot == nullptr) {
    return std::nullopt;
  }
  int layer_idx = 0;
  for (const WorldCloudLayer &layer : wo->cloud_layers) {
    for (int slot_idx = 0; slot_idx < WO_CLOUD_NOISE_SLOT_COUNT; slot_idx++) {
      if (&layer.noise_slots[slot_idx] == slot) {
        return fmt::format("cloud_layers[{}].noise_slots[{}]", layer_idx, slot_idx);
      }
    }
    layer_idx++;
  }
  return std::nullopt;
}

static PointerRNA rna_WorldCloudLayer_density_curve_get(PointerRNA *ptr)
{
  WorldCloudLayer *layer = static_cast<WorldCloudLayer *>(ptr->data);
  BKE_world_cloud_layer_ensure_curves(layer);
  return RNA_pointer_create_with_parent(*ptr, RNA_CurveMapping, layer->density_curve);
}

static PointerRNA rna_WorldCloudLayer_coverage_curve_get(PointerRNA *ptr)
{
  WorldCloudLayer *layer = static_cast<WorldCloudLayer *>(ptr->data);
  BKE_world_cloud_layer_ensure_curves(layer);
  return RNA_pointer_create_with_parent(*ptr, RNA_CurveMapping, layer->coverage_curve);
}

static void rna_World_update(Main * /*bmain*/, Scene * /*scene*/, PointerRNA *ptr)
{
  World *wo = id_cast<World *>(ptr->owner_id);

  DEG_id_tag_update(&wo->id, 0);
  WM_main_add_notifier(NC_WORLD | ND_WORLD, wo);
}

#  if 0
static void rna_World_draw_update(Main * /*bmain*/, Scene * /*scene*/, PointerRNA *ptr)
{
  World *wo = (World *)ptr->owner_id;

  DEG_id_tag_update(&wo->id, 0);
  WM_main_add_notifier(NC_WORLD | ND_WORLD_DRAW, wo);
}
#  endif

static void rna_World_draw_update(Main * /*bmain*/, Scene * /*scene*/, PointerRNA *ptr)
{
  World *wo = id_cast<World *>(ptr->owner_id);

  DEG_id_tag_update(&wo->id, 0);
  WM_main_add_notifier(NC_WORLD | ND_WORLD_DRAW, wo);
  WM_main_add_notifier(NC_OBJECT | ND_DRAW, nullptr);
}

void rna_World_lightgroup_get(PointerRNA *ptr, char *value)
{
  LightgroupMembership *lgm = (id_cast<World *>(ptr->owner_id))->lightgroup;
  char value_buf[sizeof(lgm->name)];
  int len = BKE_lightgroup_membership_get(lgm, value_buf);
  memcpy(value, value_buf, len + 1);
}

int rna_World_lightgroup_length(PointerRNA *ptr)
{
  LightgroupMembership *lgm = (id_cast<World *>(ptr->owner_id))->lightgroup;
  return BKE_lightgroup_membership_length(lgm);
}

void rna_World_lightgroup_set(PointerRNA *ptr, const char *value)
{
  BKE_lightgroup_membership_set(&(id_cast<World *>(ptr->owner_id))->lightgroup, value);
}

bool rna_World_use_nodes_get(PointerRNA * /*ptr*/)
{
  /* #use_nodes is deprecated. Worlds always use nodes. */
  return true;
}

void rna_World_use_nodes_set(PointerRNA * /*ptr*/, bool /*new_value*/)
{
  /* #use_nodes is deprecated. Setting the property has no effect.
   * Note: Users will get a warning through the RNA deprecation warning, so no need to log a
   * warning here. */
}

}  // namespace blender

#else

namespace blender {

static const EnumPropertyItem world_probe_resolution_items[] = {
    {LIGHT_PROBE_RESOLUTION_128, "128", 0, "128", ""},
    {LIGHT_PROBE_RESOLUTION_256, "256", 0, "256", ""},
    {LIGHT_PROBE_RESOLUTION_512, "512", 0, "512", ""},
    {LIGHT_PROBE_RESOLUTION_1024, "1024", 0, "1024", ""},
    {LIGHT_PROBE_RESOLUTION_2048, "2048", 0, "2048", ""},
    {LIGHT_PROBE_RESOLUTION_4096, "4096", 0, "4096", ""},
    {0, nullptr, 0, nullptr, nullptr},
};

static void rna_def_lighting(BlenderRNA *brna)
{
  StructRNA *srna;
  PropertyRNA *prop;

  srna = RNA_def_struct(brna, "WorldLighting", nullptr);
  RNA_def_struct_sdna(srna, "World");
  RNA_def_struct_nested(brna, srna, "World");
  RNA_def_struct_ui_text(srna, "Lighting", "Lighting for a World data-block");

  /* ambient occlusion */
  prop = RNA_def_property(srna, "ao_factor", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "aoenergy");
  RNA_def_property_range(prop, 0, INT_MAX);
  RNA_def_property_ui_range(prop, 0, 1, 0.1, 2);
  RNA_def_property_ui_text(prop, "Factor", "Factor for ambient occlusion blending");
  RNA_def_property_update(prop, 0, "rna_World_update");

  prop = RNA_def_property(srna, "distance", PROP_FLOAT, PROP_DISTANCE);
  RNA_def_property_float_sdna(prop, nullptr, "aodist");
  RNA_def_property_range(prop, 0, FLT_MAX);
  RNA_def_property_ui_text(
      prop, "Distance", "Length of rays, defines how far away other faces give occlusion effect");
  RNA_def_property_update(prop, 0, "rna_World_update");
}

static void rna_def_world_mist(BlenderRNA *brna)
{
  StructRNA *srna;
  PropertyRNA *prop;

  static const EnumPropertyItem falloff_items[] = {
      {WO_MIST_QUADRATIC, "QUADRATIC", 0, "Quadratic", "Use quadratic progression"},
      {WO_MIST_LINEAR, "LINEAR", 0, "Linear", "Use linear progression"},
      {WO_MIST_INVERSE_QUADRATIC,
       "INVERSE_QUADRATIC",
       0,
       "Inverse Quadratic",
       "Use inverse quadratic progression"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  srna = RNA_def_struct(brna, "WorldMistSettings", nullptr);
  RNA_def_struct_sdna(srna, "World");
  RNA_def_struct_nested(brna, srna, "World");
  RNA_def_struct_ui_text(srna, "World Mist", "Mist settings for a World data-block");

  prop = RNA_def_property(srna, "use_mist", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "mode", WO_MIST);
  RNA_def_property_ui_text(
      prop, "Use Mist", "Occlude objects with the environment color as they are further away");
  RNA_def_property_update(prop, 0, "rna_World_draw_update");

  prop = RNA_def_property(srna, "intensity", PROP_FLOAT, PROP_NONE);
  RNA_def_property_float_sdna(prop, nullptr, "misi");
  RNA_def_property_range(prop, 0, 1);
  RNA_def_property_ui_text(prop, "Minimum", "Overall minimum intensity of the mist effect");
  RNA_def_property_update(prop, 0, "rna_World_draw_update");

  prop = RNA_def_property(srna, "start", PROP_FLOAT, PROP_DISTANCE);
  RNA_def_property_float_sdna(prop, nullptr, "miststa");
  RNA_def_property_range(prop, 0, FLT_MAX);
  RNA_def_property_ui_range(prop, 0, 10000, 10, 2);
  RNA_def_property_ui_text(
      prop, "Start", "Starting distance of the mist, measured from the camera");
  RNA_def_property_update(prop, 0, "rna_World_draw_update");

  prop = RNA_def_property(srna, "depth", PROP_FLOAT, PROP_DISTANCE);
  RNA_def_property_float_sdna(prop, nullptr, "mistdist");
  RNA_def_property_range(prop, 0, FLT_MAX);
  RNA_def_property_ui_range(prop, 0, 10000, 10, 2);
  RNA_def_property_ui_text(prop, "Depth", "Distance over which the mist effect fades in");
  RNA_def_property_update(prop, 0, "rna_World_draw_update");

  prop = RNA_def_property(srna, "height", PROP_FLOAT, PROP_DISTANCE);
  RNA_def_property_float_sdna(prop, nullptr, "misthi");
  RNA_def_property_range(prop, 0, 100);
  RNA_def_property_ui_text(prop, "Height", "Control how much mist density decreases with height");
  RNA_def_property_update(prop, 0, "rna_World_update");

  prop = RNA_def_property(srna, "falloff", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "mistype");
  RNA_def_property_enum_items(prop, falloff_items);
  RNA_def_property_ui_text(prop, "Falloff", "Type of transition used to fade mist");
  RNA_def_property_update(prop, 0, "rna_World_draw_update");
}

void RNA_def_world(BlenderRNA *brna)
{
  StructRNA *srna;
  PropertyRNA *prop;

  static const float default_world_color[] = {0.05f, 0.05f, 0.05f};

  srna = RNA_def_struct(brna, "World", "ID");
  RNA_def_struct_ui_text(
      srna,
      "World",
      "World data-block describing the environment and ambient lighting of a scene");
  RNA_def_struct_ui_icon(srna, ICON_WORLD_DATA);

  rna_def_animdata_common(srna);

  /* Flags */
  prop = RNA_def_property(srna, "use_eevee_finite_volume", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", WO_USE_EEVEE_FINITE_VOLUME);
  RNA_def_property_ui_text(prop,
                           "Finite Volume",
                           "The world's volume used to be rendered by EEVEE Legacy. Conversion is "
                           "needed for it to render properly.");
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);

  /* colors */
  prop = RNA_def_property(srna, "color", PROP_FLOAT, PROP_COLOR);
  RNA_def_property_float_sdna(prop, nullptr, "horr");
  RNA_def_property_array(prop, 3);
  RNA_def_property_float_array_default(prop, default_world_color);
  RNA_def_property_ui_text(prop, "Color", "Color of the background");
  // RNA_def_property_update(prop, 0, "rna_World_update");
  /* render-only uses this */
  RNA_def_property_update(prop, 0, "rna_World_draw_update");

  /* nested structs */
  prop = RNA_def_property(srna, "light_settings", PROP_POINTER, PROP_NONE);
  RNA_def_property_flag(prop, PROP_NEVER_NULL);
  RNA_def_property_struct_type(prop, "WorldLighting");
  RNA_def_property_pointer_funcs(prop, "rna_World_lighting_get", nullptr, nullptr, nullptr);
  RNA_def_property_ui_text(prop, "Lighting", "World lighting settings");

  prop = RNA_def_property(srna, "mist_settings", PROP_POINTER, PROP_NONE);
  RNA_def_property_flag(prop, PROP_NEVER_NULL);
  RNA_def_property_struct_type(prop, "WorldMistSettings");
  RNA_def_property_pointer_funcs(prop, "rna_World_mist_get", nullptr, nullptr, nullptr);
  RNA_def_property_ui_text(prop, "Mist", "World mist settings");

  /* nodes */
  prop = RNA_def_property(srna, "node_tree", PROP_POINTER, PROP_NONE);
  RNA_def_property_pointer_sdna(prop, nullptr, "nodetree");
  RNA_def_property_clear_flag(prop, PROP_PTR_NO_OWNERSHIP);
  RNA_def_property_override_flag(prop, PROPOVERRIDE_OVERRIDABLE_LIBRARY);
  RNA_def_property_ui_text(prop, "Node Tree", "Node tree for node based worlds");

  prop = RNA_def_property(srna, "use_nodes", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "use_nodes", 1);
  RNA_def_property_clear_flag(prop, PROP_ANIMATABLE);
  RNA_def_property_flag(prop, PROP_CONTEXT_UPDATE);
  RNA_def_property_ui_text(prop, "Use Nodes", "Use shader nodes to render the world");
  RNA_def_property_boolean_funcs(prop, "rna_World_use_nodes_get", "rna_World_use_nodes_set");
  RNA_def_property_deprecated(prop,
                              "Unused but kept for compatibility reasons. Setting the property "
                              "has no effect, and getting it always returns True.",
                              500,
                              600);

  /* Lightgroup Membership */
  prop = RNA_def_property(srna, "lightgroup", PROP_STRING, PROP_NONE);
  RNA_def_property_string_funcs(
      prop, "rna_World_lightgroup_get", "rna_World_lightgroup_length", "rna_World_lightgroup_set");
  RNA_def_property_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(prop, "Lightgroup", "Lightgroup that the world belongs to");
  RNA_def_property_update(prop, 0, "rna_World_draw_update");

  /* Reflection Probe Baking. */
  prop = RNA_def_property(srna, "probe_resolution", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_sdna(prop, nullptr, "probe_resolution");
  RNA_def_property_enum_items(prop, world_probe_resolution_items);
  RNA_def_property_ui_text(prop, "Resolution", "Resolution when baked to a texture");
  RNA_def_property_update(prop, 0, "rna_World_draw_update");

  prop = RNA_def_property(srna, "sun_threshold", PROP_FLOAT, PROP_NONE);
  RNA_def_property_ui_text(prop,
                           "Sun Threshold",
                           "If non-zero, the maximum value for world contribution that will be "
                           "recorded inside the world light probe. The excess contribution is "
                           "converted to a sun light. This reduces the light bleeding caused by "
                           "very bright light sources.");
  RNA_def_property_range(prop, 0.0f, FLT_MAX);
  RNA_def_property_update(prop, 0, "rna_World_draw_update");

  prop = RNA_def_property(srna, "sun_angle", PROP_FLOAT, PROP_ANGLE);
  RNA_def_property_range(prop, DEG2RADF(0.0f), DEG2RADF(180.0f));
  RNA_def_property_ui_text(
      prop, "Sun Angle", "Angular diameter of the Sun as seen from the Earth");
  RNA_def_property_update(prop, 0, "rna_World_draw_update");

  prop = RNA_def_property(srna, "use_sun_shadow", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", WO_USE_SUN_SHADOW);
  RNA_def_property_ui_text(prop, "Use Shadow", "Enable sun shadow casting");
  RNA_def_property_update(prop, 0, "rna_World_draw_update");

  prop = RNA_def_property(srna, "sun_shadow_maximum_resolution", PROP_FLOAT, PROP_DISTANCE);
  RNA_def_property_range(prop, 0.0f, FLT_MAX);
  RNA_def_property_ui_range(prop, 0.0001f, 0.020f, 0.05f, 4);
  RNA_def_property_ui_text(prop,
                           "Shadows Resolution Limit",
                           "Maximum size of a shadow map pixel. Higher values use less memory at "
                           "the cost of shadow quality.");
  RNA_def_property_override_flag(prop, PROPOVERRIDE_OVERRIDABLE_LIBRARY);
  RNA_def_property_update(prop, 0, "rna_World_draw_update");

  prop = RNA_def_property(srna, "sun_shadow_filter_radius", PROP_FLOAT, PROP_NONE);
  RNA_def_property_range(prop, 0.0f, FLT_MAX);
  RNA_def_property_ui_range(prop, 0.0f, 5.0f, 1.0f, 2);
  RNA_def_property_ui_text(
      prop, "Shadow Filter Radius", "Blur shadow aliasing using Percentage Closer Filtering");
  RNA_def_property_override_flag(prop, PROPOVERRIDE_OVERRIDABLE_LIBRARY);
  RNA_def_property_update(prop, 0, "rna_World_draw_update");

  prop = RNA_def_property(srna, "use_sun_shadow_jitter", PROP_BOOLEAN, PROP_NONE);
  RNA_def_property_boolean_sdna(prop, nullptr, "flag", WO_USE_SUN_SHADOW_JITTER);
  RNA_def_property_ui_text(
      prop,
      "Shadow Jitter",
      "Enable jittered soft shadows to increase shadow precision (disabled in viewport unless "
      "enabled in the render settings). Has a high performance impact.");
  RNA_def_property_override_flag(prop, PROPOVERRIDE_OVERRIDABLE_LIBRARY);
  RNA_def_property_update(prop, 0, "rna_World_draw_update");

  prop = RNA_def_property(srna, "sun_shadow_jitter_overblur", PROP_FLOAT, PROP_PERCENTAGE);
  RNA_def_property_range(prop, 0.0f, 100.0f);
  RNA_def_property_ui_range(prop, 0.0f, 20.0f, 10.0f, 0);
  RNA_def_property_ui_text(
      prop,
      "Shadow Jitter Overblur",
      "Apply shadow tracing to each jittered sample to reduce under-sampling artifacts");
  RNA_def_property_override_flag(prop, PROPOVERRIDE_OVERRIDABLE_LIBRARY);
  RNA_def_property_update(prop, 0, "rna_World_draw_update");

  /* Pointer on World for Visual Environment (defined while DefRNA.laststruct == World). */
  prop = RNA_def_property(srna, "visual_environment", PROP_POINTER, PROP_NONE);
  RNA_def_property_flag(prop, PROP_NEVER_NULL);
  RNA_def_property_struct_type(prop, "WorldVisualEnvironment");
  RNA_def_property_pointer_funcs(prop, "rna_World_visual_env_get", nullptr, nullptr, nullptr);
  RNA_def_property_ui_text(prop, "Visual Environment", "Unity HDRP-style Visual Environment overrides");

  /* Collection on World for Expanse Custom Cloud Layers (defined while DefRNA.laststruct == World). */
  PropertyRNA *cloud_layers_prop = RNA_def_property(
      srna, "cloud_layers", PROP_COLLECTION, PROP_NONE);
  RNA_def_property_collection_sdna(cloud_layers_prop, nullptr, "cloud_layers", nullptr);
  RNA_def_property_struct_type(cloud_layers_prop, "WorldCloudLayer");
  RNA_def_property_ui_text(
      cloud_layers_prop, "Cloud Layers", "Custom Expanse volumetric and planar cloud layers");

  rna_def_lighting(brna);
  rna_def_world_mist(brna);

  /* Visual Environment nested struct */
  static const EnumPropertyItem ve_sky_type_items[] = {
      {WO_VE_SKY_NONE, "NONE", 0, "None", "No sky background"},
      {WO_VE_SKY_PHYSICALLY_BASED,
       "PHYSICALLY_BASED",
       0,
       "Physically Based Sky",
       "Physically based atmospheric scattering sky"},
      {WO_VE_SKY_CUSTOM,
       "CUSTOM",
       0,
       "Custom",
       "Do not modify the World shader node graph automatically"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem ve_fog_mode_items[] = {
      {WO_VE_FOG_VOLUMETRIC,
       "VOLUMETRIC",
       0,
       "Volumetric",
       "Distance-clamped Volume Scatter (safe for SUN)"},
      {WO_VE_FOG_MIST, "MIST", 0, "Mist", "Depth-based Mist fog (screen-space, EEVEE & Cycles F12)"},
      {WO_VE_FOG_LINEAR,
       "LINEAR",
       0,
       "Linear",
       "Linear height-aware distance fog (screen-space, EEVEE & Cycles F12)"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem ve_pbs_model_items[] = {
      {WO_VE_PBS_MODEL_EARTH_SIMPLE,
       "EARTH_SIMPLE",
       0,
       "Earth (Simple)",
       "Physical Earth atmosphere preset with simplified aerosol controls"},
      {WO_VE_PBS_MODEL_EARTH_ADVANCED,
       "EARTH_ADVANCED",
       0,
       "Earth (Advanced)",
       "Physical Earth atmosphere with aerosol altitude and ozone controls"},
      {WO_VE_PBS_MODEL_CUSTOM,
       "CUSTOM",
       0,
       "Custom Planet",
       "Full custom atmosphere controls (air density, altitude, tint, aerosols, ozone)"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  StructRNA *ve_srna = RNA_def_struct(brna, "WorldVisualEnvironment", nullptr);
  RNA_def_struct_sdna(ve_srna, "WorldVisualEnv");
  RNA_def_struct_nested(brna, ve_srna, "World");
  RNA_def_struct_ui_text(
      ve_srna, "Visual Environment", "Unity HDRP-style Visual Environment settings for a World");

  prop = RNA_def_property(ve_srna, "sun_object", PROP_POINTER, PROP_NONE);
  RNA_def_property_struct_type(prop, "Object");
  RNA_def_property_pointer_funcs(prop, nullptr, nullptr, nullptr, "rna_World_ve_sun_poll");
  RNA_def_property_flag(prop, PROP_EDITABLE);
  RNA_def_property_ui_text(prop, "Sun", "SUN light synchronized with sky rotation and angle");
  RNA_def_property_update(prop, 0, "rna_World_ve_update");

  prop = RNA_def_property(ve_srna, "sky_type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, ve_sky_type_items);
  RNA_def_property_ui_text(prop, "Sky Type", "Active sky branch in VE_Sky");
  RNA_def_property_update(prop, 0, "rna_World_ve_update");

  prop = RNA_def_property(ve_srna, "fog_mode", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, ve_fog_mode_items);
  RNA_def_property_ui_text(prop, "Fog Mode", "Fog evaluation mode");
  RNA_def_property_update(prop, 0, "rna_World_ve_update");

  prop = RNA_def_property(ve_srna, "pbs_model", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, ve_pbs_model_items);
  RNA_def_property_ui_text(
      prop, "Model", "Unity HDRP Physically Based Sky atmosphere complexity model");
  RNA_def_property_update(prop, 0, "rna_World_ve_update");

  /* Boolean flags */
  auto def_ve_bool = [&](const char *id,
                         const char *field,
                         int bit,
                         const char *ui_name,
                         const char *desc,
                         const char *update_cb) {
    PropertyRNA *p = RNA_def_property(ve_srna, id, PROP_BOOLEAN, PROP_NONE);
    RNA_def_property_boolean_sdna(p, nullptr, field, bit);
    RNA_def_property_ui_text(p, ui_name, desc);
    RNA_def_property_update(p, 0, update_cb);
  };

  /* Active override flags */
  def_ve_bool("has_visual_env", "override_flags", WO_VE_OV_VISUAL_ENV, "Visual Environment", "", "rna_World_ve_update");
  def_ve_bool("has_pbs_sky", "override_flags", WO_VE_OV_PBS_SKY, "Physically Based Sky", "", "rna_World_ve_update");
  def_ve_bool("has_cloud_layer", "override_flags", WO_VE_OV_CLOUD_LAYER, "Cloud Layer", "", "rna_World_ve_update");
  def_ve_bool("has_volumetric_clouds", "override_flags", WO_VE_OV_VOL_CLOUDS, "Volumetric Clouds", "", "rna_World_ve_vc_update");
  def_ve_bool("has_fog", "override_flags", WO_VE_OV_FOG, "Fog", "", "rna_World_ve_draw_update");
  def_ve_bool("has_sun_settings", "override_flags", WO_VE_OV_SUN_SETTINGS, "Sun & Shadows", "", "rna_World_ve_draw_update");
  def_ve_bool("has_probe_display", "override_flags", WO_VE_OV_PROBE_DISPLAY, "Light Probe & Display", "", "rna_World_ve_draw_update");
  def_ve_bool("has_custom_nodes", "override_flags", WO_VE_OV_CUSTOM_NODES, "Custom Nodes", "", "rna_World_ve_draw_update");

  /* Enable toggles */
  def_ve_bool("use_visual_env", "flags", WO_VE_EN_VISUAL_ENV, "Enable Visual Environment", "", "rna_World_ve_update");
  def_ve_bool("use_cloud_layer", "flags", WO_VE_EN_CLOUD_LAYER, "Enable Cloud Layer", "", "rna_World_ve_update");
  def_ve_bool("use_volumetric_clouds", "flags", WO_VE_EN_VOL_CLOUDS, "Enable Volumetric Clouds", "", "rna_World_ve_vc_update");
  def_ve_bool("vc_use_reprojection", "flags", WO_VE_VC_REPROJECTION, "Temporal Reprojection", "Use 2x2 Bayer checkerboard temporal reprojection in viewport", "rna_World_ve_vc_update");
  def_ve_bool("vc_use_cloud_shadows", "flags", WO_VE_VC_CLOUD_SHADOWS, "Cloud Shadows", "Cast sun-projected cloud shadows onto terrain, objects, RT lighting, and volumetric fog", "rna_World_ve_vc_update");
  def_ve_bool("vc_use_cirrus_layer", "flags", WO_VE_VC_CIRRUS_LAYER, "High Cirrus Layer", "Add a high-altitude wispy Cirrus layer above the main volumetric clouds", "rna_World_ve_vc_update");
  def_ve_bool("vc_interactive_depth", "flags", WO_VE_VC_INTERACTIVE_DEPTH, "Interactive Depth", "Occlude clouds against scene geometry so clouds render in front of distant terrain and support flythrough", "rna_World_ve_vc_update");
  def_ve_bool("vc_stochastic_coverage", "flags", WO_VE_VC_STOCHASTIC_COV, "Stochastic Coverage", "Use 3-tap hexagonal stochastic sampling on 2D coverage to break grid tiling", "rna_World_ve_vc_update");
  def_ve_bool("vc_stochastic_base", "flags", WO_VE_VC_STOCHASTIC_BASE, "Stochastic Base", "Use 3-tap hexagonal stochastic sampling on base 3D noise to break periodic tiling", "rna_World_ve_vc_update");
  def_ve_bool("use_fog", "flags", WO_VE_EN_FOG, "Enable Fog", "", "rna_World_ve_draw_update");
  def_ve_bool("pbs_use_sun_disc", "flags", WO_VE_PBS_SUN_DISC, "Sun Disc", "Render solar disc inside sky", "rna_World_ve_update");
  def_ve_bool("pbs_tint_sun_from_sky", "flags", WO_VE_PBS_TINT_SUN_FROM_SKY, "Atmospheric Attenuation", "Attenuate and tint Directional Lights through the atmosphere (air, aerosols, ozone, alpha)", "rna_World_ve_update");
  def_ve_bool("sync_sun_energy", "flags", WO_VE_SYNC_SUN_ENERGY, "Sync Sun Energy", "Adjust SUN energy and tint from elevation", "rna_World_ve_update");
  def_ve_bool("fog_clamp_sun_safe", "flags", WO_VE_FOG_CLAMP_SUN, "Limit Fog Distance", "Cap fog distance at Max Distance", "rna_World_ve_draw_update");
  def_ve_bool("fog_affect_sky", "flags", WO_VE_LFOG_AFFECT_SKY, "Affect Sky", "Blend atmospheric fog smoothly over the sky/horizon", "rna_World_ve_draw_update");

  auto def_ve_float = [&](const char *id,
                          PropertySubType subtype,
                          float mn,
                          float mx,
                          float uimn,
                          float uimx,
                          const char *ui_name,
                          const char *update_cb) {
    PropertyRNA *p = RNA_def_property(ve_srna, id, PROP_FLOAT, subtype);
    RNA_def_property_range(p, mn, mx);
    RNA_def_property_ui_range(p, uimn, uimx, 1.0f, 3);
    RNA_def_property_ui_text(p, ui_name, "");
    RNA_def_property_update(p, 0, update_cb);
  };

  auto def_ve_color = [&](const char *id, const char *ui_name, const char *update_cb) {
    PropertyRNA *p = RNA_def_property(ve_srna, id, PROP_FLOAT, PROP_COLOR);
    RNA_def_property_array(p, 3);
    RNA_def_property_ui_text(p, ui_name, "");
    RNA_def_property_update(p, 0, update_cb);
  };

  /* Physically Based Sky (Unity 6000.5 HDRP parity) */
  def_ve_float("pbs_sun_size", PROP_ANGLE, 0.0f, 0.5f, 0.0f, 0.1f, "Sun Size", "rna_World_ve_update");
  def_ve_float("pbs_sun_intensity", PROP_NONE, 0.0f, 100.0f, 0.0f, 10.0f, "Sun Intensity", "rna_World_ve_update");
  def_ve_float("pbs_sun_elevation", PROP_ANGLE, -1.5708f, 1.5708f, -0.5f, 1.5708f, "Sun Elevation", "rna_World_ve_update");
  def_ve_float("pbs_sun_rotation", PROP_ANGLE, -100.0f, 100.0f, -3.14159f, 3.14159f, "Sun Rotation", "rna_World_ve_update");
  def_ve_float("pbs_air_density", PROP_NONE, 0.0f, 10.0f, 0.0f, 4.0f, "Air Density", "rna_World_ve_update");
  def_ve_float("pbs_air_max_altitude", PROP_DISTANCE, 100.0f, 200000.0f, 1000.0f, 100000.0f, "Air Max Altitude", "rna_World_ve_update");
  def_ve_color("pbs_air_tint", "Air Tint", "rna_World_ve_update");
  def_ve_float("pbs_dust_density", PROP_NONE, 0.0f, 10.0f, 0.0f, 4.0f, "Dust (Legacy)", "rna_World_ve_update");
  def_ve_float("pbs_aerosol_density", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Aerosol Density", "rna_World_ve_update");
  def_ve_color("pbs_aerosol_tint", "Aerosol Tint", "rna_World_ve_update");
  def_ve_float("pbs_aerosol_anisotropy", PROP_FACTOR, -0.95f, 0.95f, -0.95f, 0.95f, "Aerosol Anisotropy", "rna_World_ve_update");
  def_ve_float("pbs_aerosol_max_altitude", PROP_DISTANCE, 100.0f, 100000.0f, 500.0f, 30000.0f, "Aerosol Max Altitude", "rna_World_ve_update");
  def_ve_float("pbs_ozone_density", PROP_FACTOR, 0.0f, 4.0f, 0.0f, 1.0f, "Ozone Density", "rna_World_ve_update");
  def_ve_float("pbs_altitude", PROP_DISTANCE, 0.0f, 60000.0f, 0.0f, 10000.0f, "Space Altitude", "rna_World_ve_update");
  def_ve_float("pbs_exposure", PROP_NONE, -16.0f, 16.0f, -8.0f, 4.0f, "Exposure", "rna_World_ve_update");
  def_ve_float("pbs_color_saturation", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Color Saturation", "rna_World_ve_update");
  def_ve_float("pbs_alpha_saturation", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Alpha Saturation", "rna_World_ve_update");
  def_ve_float("pbs_alpha_multiplier", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Alpha Multiplier", "rna_World_ve_update");
  def_ve_float("pbs_horizon_zenith_shift", PROP_FACTOR, -1.0f, 1.0f, -1.0f, 1.0f, "Horizon-Zenith Shift", "rna_World_ve_update");
  def_ve_color("pbs_horizon_tint", "Horizon Tint", "rna_World_ve_update");
  def_ve_color("pbs_zenith_tint", "Zenith Tint", "rna_World_ve_update");
  def_ve_color("pbs_ground_color", "Ground Tint", "rna_World_ve_update");

  /* Fog (Volumetric / Linear / Mist — zero shader recompile on slider drag). */
  def_ve_color("fog_color", "Tint", "rna_World_ve_draw_update");
  def_ve_float("fog_density", PROP_NONE, 0.0f, 10.0f, 0.0f, 0.2f, "Density", "rna_World_ve_draw_update");
  def_ve_float("fog_start", PROP_DISTANCE, 0.0f, 100000.0f, 0.0f, 500.0f, "Start", "rna_World_ve_draw_update");
  def_ve_float("fog_end", PROP_DISTANCE, 0.1f, 100000.0f, 1.0f, 1000.0f, "End", "rna_World_ve_draw_update");
  def_ve_float("fog_anisotropy", PROP_FACTOR, -0.9f, 0.9f, -0.9f, 0.9f, "Anisotropy", "rna_World_ve_draw_update");
  def_ve_float("fog_base_height", PROP_DISTANCE, -10000.0f, 10000.0f, -50.0f, 200.0f, "Base Height", "rna_World_ve_draw_update");
  def_ve_float("fog_max_height", PROP_DISTANCE, -10000.0f, 10000.0f, 1.0f, 500.0f, "Max Height", "rna_World_ve_draw_update");
  def_ve_float("fog_max_distance", PROP_DISTANCE, 1.0f, 100000.0f, 10.0f, 1000.0f, "Max Distance", "rna_World_ve_draw_update");
  def_ve_float("fog_sun_inscatter", PROP_FACTOR, 0.0f, 4.0f, 0.0f, 2.0f, "Sun Inscatter", "rna_World_ve_draw_update");

  /* Reuses legacy DNA lfog_opacity slot as Fog Opacity (0..1) for Linear/Mist/Volumetric max blend. */
  prop = RNA_def_property(ve_srna, "fog_opacity", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_float_sdna(prop, nullptr, "lfog_opacity");
  RNA_def_property_range(prop, 0.0f, 1.0f);
  RNA_def_property_ui_range(prop, 0.0f, 1.0f, 1.0f, 3);
  RNA_def_property_ui_text(prop, "Opacity", "Maximum fog opacity for Linear and Mist modes");
  RNA_def_property_update(prop, 0, "rna_World_ve_draw_update");

  /* Cloud Layer (2D) */
  def_ve_float("cl_coverage", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Coverage", "rna_World_ve_update");
  def_ve_float("cl_opacity", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Opacity", "rna_World_ve_update");
  def_ve_float("cl_scale", PROP_NONE, 0.2f, 40.0f, 0.5f, 12.0f, "Scale", "rna_World_ve_update");
  def_ve_float("cl_softness", PROP_FACTOR, 0.02f, 1.0f, 0.02f, 1.0f, "Softness", "rna_World_ve_update");
  def_ve_float("cl_altitude", PROP_NONE, 0.05f, 2.0f, 0.05f, 1.0f, "Altitude", "rna_World_ve_update");
  def_ve_float("cl_wind_speed", PROP_NONE, 0.0f, 20.0f, 0.0f, 4.0f, "Wind Speed", "rna_World_ve_update");
  def_ve_float("cl_wind_dir", PROP_ANGLE, -100.0f, 100.0f, -3.14159f, 3.14159f, "Wind Direction", "rna_World_ve_update");
  def_ve_color("cl_tint", "Tint", "rna_World_ve_update");
  def_ve_color("cl_shadow_tint", "Shadow Tint", "rna_World_ve_update");

  /* Volumetric Clouds (Expanse v1.7.4 HDRP port — EEVEE + Cycles + HW RT) */
  static const EnumPropertyItem vc_preset_items[] = {
      {WO_VE_VC_PRESET_CUMULUS, "CUMULUS", 0, "Cumulus", "Expanse Cumulus (flat bases, billowing sunlit towers)"},
      {WO_VE_VC_PRESET_STRATUS, "STRATUS", 0, "Stratus", "Expanse Stratus (layered overcast cloud deck)"},
      {WO_VE_VC_PRESET_CIRRUS, "CIRRUS", 0, "Cirrus", "Expanse Cirrus (high-altitude wispy ice streaks)"},
      {WO_VE_VC_PRESET_STORM, "STORM", 0, "Storm", "Expanse Storm (dense towering anvil storm clouds)"},
      {WO_VE_VC_PRESET_CUSTOM, "CUSTOM", 0, "Custom", "Custom volumetric cloud parameters"},
      {0, nullptr, 0, nullptr, nullptr},
  };
  prop = RNA_def_property(ve_srna, "vc_preset", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, vc_preset_items);
  RNA_def_property_enum_funcs(prop, nullptr, "rna_World_ve_vc_preset_set", nullptr);
  RNA_def_property_ui_text(prop, "Preset", "Expanse cloud archetype preset");
  RNA_def_property_update(prop, 0, "rna_World_ve_vc_update");

  def_ve_float("vc_coverage", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Coverage", "rna_World_ve_vc_update");
  def_ve_float("vc_density", PROP_NONE, 0.0f, 10.0f, 0.0f, 3.0f, "Density", "rna_World_ve_vc_update");
  def_ve_float("vc_bottom_altitude", PROP_DISTANCE, 10.0f, 15000.0f, 50.0f, 6000.0f, "Bottom Altitude", "rna_World_ve_vc_update");
  def_ve_float("vc_thickness", PROP_DISTANCE, 20.0f, 10000.0f, 100.0f, 4000.0f, "Thickness", "rna_World_ve_vc_update");
  def_ve_float("vc_wind_speed", PROP_NONE, 0.0f, 200.0f, 0.0f, 40.0f, "Wind Speed", "rna_World_ve_vc_update");
  def_ve_float("vc_wind_dir", PROP_ANGLE, -100.0f, 100.0f, -3.14159f, 3.14159f, "Wind Direction", "rna_World_ve_vc_update");
  def_ve_float("vc_wind_skew", PROP_FACTOR, 0.0f, 2.0f, 0.0f, 1.0f, "Wind Skew", "rna_World_ve_vc_update");
  def_ve_float("vc_shape_scale", PROP_NONE, 0.00005f, 0.05f, 0.0001f, 0.005f, "Shape Scale", "rna_World_ve_vc_update");
  def_ve_float("vc_detail_scale", PROP_NONE, 0.0002f, 0.2f, 0.0005f, 0.02f, "Detail Scale", "rna_World_ve_vc_update");
  def_ve_float("vc_structure_intensity", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 0.8f, "Structure Erosion", "rna_World_ve_vc_update");
  def_ve_float("vc_structure_multiply", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 0.6f, "Structure Multiply", "rna_World_ve_vc_update");
  def_ve_float("vc_detail_intensity", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 0.8f, "Detail Erosion", "rna_World_ve_vc_update");
  def_ve_float("vc_detail_multiply", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 0.6f, "Detail Multiply", "rna_World_ve_vc_update");
  def_ve_float("vc_base_warp", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Base Curl Warp", "rna_World_ve_vc_update");
  def_ve_float("vc_detail_warp", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Detail Curl Warp", "rna_World_ve_vc_update");
  def_ve_float("vc_anisotropy", PROP_FACTOR, -0.5f, 0.92f, 0.0f, 0.90f, "Anisotropy", "rna_World_ve_vc_update");
  def_ve_float("vc_silver_intensity", PROP_FACTOR, 0.0f, 2.0f, 0.0f, 1.0f, "Silver Lining", "rna_World_ve_vc_update");
  def_ve_float("vc_silver_spread", PROP_FACTOR, 0.05f, 0.95f, 0.05f, 0.95f, "Silver Spread", "rna_World_ve_vc_update");
  def_ve_float("vc_ms_receptive_field", PROP_NONE, 0.05f, 4.0f, 0.1f, 2.0f, "Multi-Scatter Reach", "rna_World_ve_vc_update");
  def_ve_float("vc_ms_multiplier", PROP_FACTOR, 0.0f, 0.95f, 0.0f, 0.90f, "Multi-Scatter Strength", "rna_World_ve_vc_update");
  def_ve_float("vc_shadow_persistence", PROP_FACTOR, 0.02f, 1.0f, 0.05f, 1.0f, "Shadow Persistence", "rna_World_ve_vc_update");
  def_ve_float("vc_cloud_shadow_strength", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Shadow Strength", "rna_World_ve_vc_update");
  def_ve_float("vc_anvil_amount", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Top Anvil", "rna_World_ve_vc_update");
  def_ve_float("vc_base_softness", PROP_FACTOR, 0.05f, 0.8f, 0.05f, 0.6f, "Base Softness", "rna_World_ve_vc_update");
  def_ve_float("vc_subresolution", PROP_FACTOR, 0.25f, 1.0f, 0.25f, 1.0f, "Resolution Scale", "rna_World_ve_vc_update");
  def_ve_float("vc_cirrus_coverage", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Cirrus Coverage", "rna_World_ve_vc_update");
  def_ve_float("vc_cirrus_altitude", PROP_DISTANCE, 2000.0f, 15000.0f, 3000.0f, 10000.0f, "Cirrus Altitude", "rna_World_ve_vc_update");
  def_ve_float("vc_stochastic_scale", PROP_NONE, 1.0f, 10.0f, 1.0f, 10.0f, "Stochastic Scale", "rna_World_ve_vc_update");
  def_ve_float("vc_macro_warp_strength", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Macro Warp Strength", "rna_World_ve_vc_update");
  def_ve_float("vc_macro_warp_scale", PROP_NONE, 0.05f, 2.0f, 0.1f, 1.0f, "Macro Warp Scale", "rna_World_ve_vc_update");
  def_ve_float("vc_rotation_jitter", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Rotation Jitter", "rna_World_ve_vc_update");
  def_ve_float("vc_detail_fade_min", PROP_DISTANCE, 0.0f, 200000.0f, 1000.0f, 60000.0f, "Detail Fade Min", "rna_World_ve_vc_update");
  def_ve_float("vc_detail_fade_max", PROP_DISTANCE, 100.0f, 250000.0f, 5000.0f, 100000.0f, "Detail Fade Max", "rna_World_ve_vc_update");
  def_ve_color("vc_sun_light", "Sun Light", "rna_World_ve_vc_update");
  def_ve_color("vc_ambient_light", "Ambient Light", "rna_World_ve_vc_update");

  prop = RNA_def_property(ve_srna, "vc_steps", PROP_INT, PROP_NONE);
  RNA_def_property_range(prop, 16, 192);
  RNA_def_property_ui_range(prop, 24, 128, 4, 0);
  RNA_def_property_ui_text(prop, "Steps", "Maximum raymarch step count for Volumetric Clouds");
  RNA_def_property_update(prop, 0, "rna_World_ve_vc_update");

  /* Expanse-style Custom Cloud Layers (WorldCloudNoiseSlot, WorldCloudLayer, WorldCloudLayers) */
  static const EnumPropertyItem cloud_layer_type_items[] = {
      {WO_CLOUD_LAYER_PROC_VOLUME,
       "PROCEDURAL_VOLUME",
       ICON_VOLUME_DATA,
       "Procedural Volume",
       "3D volumetric cloud layer (Box / Curved Box)"},
      {WO_CLOUD_LAYER_PROC_PLANE,
       "PROCEDURAL_PLANE",
       ICON_MESH_GRID,
       "Procedural Plane",
       "Lightweight 2D procedural cloud plane (Flat / Curved, e.g. Cirrus)"},
      {WO_CLOUD_LAYER_TEX_PLANE,
       "TEXTURE_PLANE",
       ICON_IMAGE_DATA,
       "Texture Plane",
       "2D cloud plane driven by a custom density Image"},
      {WO_CLOUD_LAYER_CREATIVE_VOLUME,
       "CREATIVE_VOLUME",
       ICON_SHADERFX,
       "Creative Volume",
       "Simplified 10-slider artistic controller driving a Procedural Volume"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem cloud_noise_slot_items[] = {
      {WO_CLOUD_NOISE_COVERAGE, "COVERAGE", 0, "Coverage", "2D macro cloud coverage map"},
      {WO_CLOUD_NOISE_BASE, "BASE", 0, "Base", "Primary cloud shape noise"},
      {WO_CLOUD_NOISE_STRUCTURE, "STRUCTURE", 0, "Structure", "Mid-frequency billow erosion noise"},
      {WO_CLOUD_NOISE_DETAIL, "DETAIL", 0, "Detail", "High-frequency wisp detail noise"},
      {WO_CLOUD_NOISE_BASE_WARP, "BASE_WARP", 0, "Base Warp", "Low-frequency curl distortion"},
      {WO_CLOUD_NOISE_DETAIL_WARP, "DETAIL_WARP", 0, "Detail Warp", "High-frequency curl distortion"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem cloud_noise_source_items[] = {
      {WO_CLOUD_NSRC_PROCEDURAL, "PROCEDURAL", 0, "Procedural", "Generate tileable procedural noise"},
      {WO_CLOUD_NSRC_IMAGE, "IMAGE", 0, "Image", "Sample an Image data-block"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem cloud_noise_type_items[] = {
      {WO_CLOUD_NT_CONSTANT, "CONSTANT", 0, "Constant", "Constant 1.0 field"},
      {WO_CLOUD_NT_VALUE, "VALUE", 0, "Value", "Tileable value FBM noise"},
      {WO_CLOUD_NT_PERLIN, "PERLIN", 0, "Perlin", "Tileable gradient Perlin FBM noise"},
      {WO_CLOUD_NT_WORLEY, "WORLEY", 0, "Worley", "Tileable cellular Worley FBM noise"},
      {WO_CLOUD_NT_INVERSE_WORLEY,
       "INVERSE_WORLEY",
       0,
       "Inverse Worley",
       "Inverted cellular Worley FBM (billowing cloud domes)"},
      {WO_CLOUD_NT_PERLIN_WORLEY,
       "PERLIN_WORLEY",
       0,
       "Perlin-Worley",
       "Perlin remapped by Inverse Worley (classic cumulus)"},
      {WO_CLOUD_NT_PERLIN_WORLEY_2,
       "PERLIN_WORLEY_2",
       0,
       "Perlin-Worley 2",
       "Blended Perlin and Inverse Worley octaves"},
      {WO_CLOUD_NT_CURL, "CURL", 0, "Curl", "Divergence-free curl vector field for warping"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem cloud_quality_items[] = {
      {WO_CLOUD_QUALITY_POTATO, "POTATO", 0, "Potato", "2D 128, 3D 32"},
      {WO_CLOUD_QUALITY_LOW, "LOW", 0, "Low", "2D 256, 3D 48"},
      {WO_CLOUD_QUALITY_MEDIUM, "MEDIUM", 0, "Medium", "2D 512, 3D 64/96"},
      {WO_CLOUD_QUALITY_HIGH, "HIGH", 0, "High", "2D 1024, 3D 128"},
      {WO_CLOUD_QUALITY_ULTRA, "ULTRA", 0, "Ultra", "2D 1024, 3D 160"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  /* WorldCloudNoiseSlot */
  StructRNA *ns_srna = RNA_def_struct(brna, "WorldCloudNoiseSlot", nullptr);
  RNA_def_struct_sdna(ns_srna, "WorldCloudNoiseSlot");
  RNA_def_struct_nested(brna, ns_srna, "World");
  RNA_def_struct_path_func(ns_srna, "rna_WorldCloudNoiseSlot_path");
  RNA_def_struct_ui_text(ns_srna, "Cloud Noise Slot", "Expanse noise slot configuration");

  prop = RNA_def_property(ns_srna, "source", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, cloud_noise_source_items);
  RNA_def_property_ui_text(prop, "Source", "Procedural noise generator or custom Image");
  RNA_def_property_update(prop, 0, "rna_World_cloud_layer_update");

  prop = RNA_def_property(ns_srna, "image", PROP_POINTER, PROP_NONE);
  RNA_def_property_struct_type(prop, "Image");
  RNA_def_property_flag(prop, PROP_EDITABLE | PROP_ID_REFCOUNT);
  RNA_def_property_ui_text(prop, "Image", "Custom noise image texture");
  RNA_def_property_update(prop, 0, "rna_World_cloud_layer_update");

  prop = RNA_def_property(ns_srna, "noise_type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, cloud_noise_type_items);
  RNA_def_property_ui_text(prop, "Noise Type", "Expanse procedural noise algorithm");
  RNA_def_property_update(prop, 0, "rna_World_cloud_layer_update");

  prop = RNA_def_property(ns_srna, "scale", PROP_FLOAT, PROP_XYZ);
  RNA_def_property_array(prop, 2);
  RNA_def_property_range(prop, 1.0f, 128.0f);
  RNA_def_property_ui_range(prop, 1.0f, 32.0f, 1.0f, 2);
  RNA_def_property_ui_text(prop, "Scale", "Base cell frequency of the 0th noise octave");
  RNA_def_property_update(prop, 0, "rna_World_cloud_layer_update");

  prop = RNA_def_property(ns_srna, "octaves", PROP_INT, PROP_NONE);
  RNA_def_property_range(prop, 1, 8);
  RNA_def_property_ui_text(prop, "Octaves", "Number of fractal octaves");
  RNA_def_property_update(prop, 0, "rna_World_cloud_layer_update");

  prop = RNA_def_property(ns_srna, "octave_scale", PROP_FLOAT, PROP_NONE);
  RNA_def_property_range(prop, 1.0f, 4.0f);
  RNA_def_property_ui_text(prop, "Octave Scale", "Frequency multiplier per octave (lacunarity)");
  RNA_def_property_update(prop, 0, "rna_World_cloud_layer_update");

  prop = RNA_def_property(ns_srna, "octave_multiplier", PROP_FLOAT, PROP_FACTOR);
  RNA_def_property_range(prop, 0.05f, 1.0f);
  RNA_def_property_ui_text(prop, "Octave Multiplier", "Amplitude multiplier per octave (persistence)");
  RNA_def_property_update(prop, 0, "rna_World_cloud_layer_update");

  prop = RNA_def_property(ns_srna, "tile", PROP_INT, PROP_NONE);
  RNA_def_property_range(prop, 1, 32);
  RNA_def_property_ui_text(prop, "Tile", "UV tiling factor for this noise slot");
  RNA_def_property_update(prop, 0, "rna_World_cloud_layer_update");

  prop = RNA_def_property(ns_srna, "velocity", PROP_FLOAT, PROP_VELOCITY);
  RNA_def_property_array(prop, 3);
  RNA_def_property_ui_range(prop, -200.0f, 200.0f, 1.0f, 2);
  RNA_def_property_ui_text(prop, "Velocity", "Drift velocity for this noise slot");
  RNA_def_property_update(prop, 0, "rna_World_cloud_layer_update");

  prop = RNA_def_property(ns_srna, "offset", PROP_FLOAT, PROP_TRANSLATION);
  RNA_def_property_array(prop, 3);
  RNA_def_property_ui_range(prop, -10000.0f, 10000.0f, 10.0f, 2);
  RNA_def_property_ui_text(prop, "Offset", "Manual sampling offset when Use Offset is active");
  RNA_def_property_update(prop, 0, "rna_World_cloud_layer_update");

  /* WorldCloudLayer */
  StructRNA *cl_srna = RNA_def_struct(brna, "WorldCloudLayer", nullptr);
  RNA_def_struct_sdna(cl_srna, "WorldCloudLayer");
  RNA_def_struct_nested(brna, cl_srna, "World");
  RNA_def_struct_path_func(cl_srna, "rna_WorldCloudLayer_path");
  RNA_def_struct_ui_text(cl_srna, "World Cloud Layer", "Expanse-style volumetric or planar cloud layer");

  prop = RNA_def_property(cl_srna, "name", PROP_STRING, PROP_NONE);
  RNA_def_property_ui_text(prop, "Name", "Cloud layer name");
  RNA_def_struct_name_property(cl_srna, prop);
  RNA_def_property_update(prop, 0, "rna_World_cloud_layer_update");

  prop = RNA_def_property(cl_srna, "type", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, cloud_layer_type_items);
  RNA_def_property_ui_text(prop, "Type", "Cloud layer geometry and control mode");
  RNA_def_property_update(prop, 0, "rna_World_cloud_layer_creative_update");

  prop = RNA_def_property(cl_srna, "quality", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, cloud_quality_items);
  RNA_def_property_ui_text(prop, "Noise Quality", "Procedural noise texture resolution preset");
  RNA_def_property_update(prop, 0, "rna_World_cloud_layer_update");

  prop = RNA_def_property(cl_srna, "active_noise_slot", PROP_ENUM, PROP_NONE);
  RNA_def_property_enum_items(prop, cloud_noise_slot_items);
  RNA_def_property_ui_text(prop, "Noise Slot", "Which of the 6 Expanse noise layers to inspect/edit");

  auto def_cl_bool = [&](const char *id, int bit, const char *ui_name, const char *desc) {
    PropertyRNA *p = RNA_def_property(cl_srna, id, PROP_BOOLEAN, PROP_NONE);
    RNA_def_property_boolean_sdna(p, nullptr, "flags", bit);
    RNA_def_property_ui_text(p, ui_name, desc);
    RNA_def_property_update(p, 0, "rna_World_cloud_layer_update");
  };
  def_cl_bool("enabled", WO_CLOUD_LF_ENABLED, "Enabled", "Enable rendering of this cloud layer");
  def_cl_bool("curved", WO_CLOUD_LF_CURVED, "Curved", "Curve layer around the planet sphere");
  def_cl_bool("infinite_extent", WO_CLOUD_LF_INFINITE_EXTENT, "Infinite Extent", "Span the full sky horizontally");
  def_cl_bool("self_shadowing", WO_CLOUD_LF_SELF_SHADOWING, "Self Shadowing", "Trace internal sun self-shadowing");
  def_cl_bool("ambient_shadowing", WO_CLOUD_LF_AMBIENT_SHADOWING, "Ambient Shadowing", "Attenuate ambient light inside dense clouds");
  def_cl_bool("cast_shadows", WO_CLOUD_LF_CAST_SHADOWS, "Cast Shadows", "Project cloud shadows onto scene, RT and volumetric fog");
  def_cl_bool("use_offset", WO_CLOUD_LF_USE_OFFSET, "Use Offset", "Use manual offsets instead of animated velocity");
  def_cl_bool("stochastic_coverage", WO_CLOUD_LF_STOCHASTIC_COV, "Stochastic Coverage", "3-tap hexagonal stochastic sampling for coverage");
  def_cl_bool("stochastic_base", WO_CLOUD_LF_STOCHASTIC_BASE, "Stochastic Base", "3-tap hexagonal stochastic sampling for base noise");
  def_cl_bool("use_reprojection", WO_CLOUD_LF_REPROJECTION, "Temporal Reprojection", "Use 2x2 Bayer checkerboard reprojection in viewport");

  auto def_cl_float = [&](const char *id,
                          PropertySubType subtype,
                          float mn,
                          float mx,
                          float uimn,
                          float uimx,
                          const char *ui_name,
                          const char *upd = "rna_World_cloud_layer_update") {
    PropertyRNA *p = RNA_def_property(cl_srna, id, PROP_FLOAT, subtype);
    RNA_def_property_range(p, mn, mx);
    RNA_def_property_ui_range(p, uimn, uimx, 1.0f, 3);
    RNA_def_property_ui_text(p, ui_name, "");
    RNA_def_property_update(p, 0, upd);
  };
  auto def_cl_vec2 = [&](const char *id,
                         PropertySubType subtype,
                         float mn,
                         float mx,
                         float uimn,
                         float uimx,
                         const char *ui_name) {
    PropertyRNA *p = RNA_def_property(cl_srna, id, PROP_FLOAT, subtype);
    RNA_def_property_array(p, 2);
    RNA_def_property_range(p, mn, mx);
    RNA_def_property_ui_range(p, uimn, uimx, 1.0f, 3);
    RNA_def_property_ui_text(p, ui_name, "");
    RNA_def_property_update(p, 0, "rna_World_cloud_layer_update");
  };
  auto def_cl_color = [&](const char *id, const char *ui_name) {
    PropertyRNA *p = RNA_def_property(cl_srna, id, PROP_FLOAT, PROP_COLOR);
    RNA_def_property_array(p, 3);
    RNA_def_property_ui_text(p, ui_name, "");
    RNA_def_property_update(p, 0, "rna_World_cloud_layer_update");
  };

  /* Geometry */
  def_cl_float("altitude", PROP_DISTANCE, 10.0f, 20000.0f, 50.0f, 12000.0f, "Altitude");
  def_cl_float("thickness", PROP_DISTANCE, 20.0f, 10000.0f, 50.0f, 5000.0f, "Thickness");
  def_cl_vec2("extent", PROP_DISTANCE, 500.0f, 200000.0f, 1000.0f, 100000.0f, "Extent");
  def_cl_float("attenuation_distance", PROP_DISTANCE, 100.0f, 200000.0f, 1000.0f, 100000.0f, "Attenuation Distance");
  def_cl_float("attenuation_bias", PROP_DISTANCE, 0.0f, 200000.0f, 0.0f, 100000.0f, "Attenuation Bias");
  def_cl_vec2("ramp_up", PROP_DISTANCE, 0.0f, 200000.0f, 0.0f, 20000.0f, "Ramp Up");
  def_cl_float("shape_scale", PROP_NONE, 0.00002f, 0.05f, 0.00005f, 0.005f, "Shape Scale");
  def_cl_float("detail_scale", PROP_NONE, 0.0001f, 0.2f, 0.0002f, 0.02f, "Detail Scale");

  /* Shape */
  def_cl_float("coverage_intensity", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Coverage Intensity");
  def_cl_float("structure_intensity", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Structure Erosion");
  def_cl_float("structure_multiply", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Structure Multiply");
  def_cl_float("detail_intensity", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Detail Erosion");
  def_cl_float("detail_multiply", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Detail Multiply");
  def_cl_float("base_warp_intensity", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Base Warp");
  def_cl_float("detail_warp_intensity", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Detail Warp");
  def_cl_vec2("wind_skew", PROP_NONE, -2.0f, 2.0f, -1.0f, 1.0f, "Wind Skew");

  /* Lighting */
  def_cl_float("density", PROP_NONE, 0.0f, 10.0f, 0.0f, 3.0f, "Density");
  def_cl_float("anisotropy", PROP_FACTOR, -0.5f, 0.92f, 0.0f, 0.9f, "Anisotropy");
  def_cl_color("extinction_color", "Extinction Color");
  def_cl_color("scattering_color", "Scattering Color");
  def_cl_float("silver_intensity", PROP_FACTOR, 0.0f, 2.0f, 0.0f, 1.0f, "Silver Lining");
  def_cl_float("silver_spread", PROP_FACTOR, 0.05f, 0.95f, 0.05f, 0.95f, "Silver Spread");
  def_cl_vec2("ambient_height_range", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Ambient Height Range");
  def_cl_vec2("ambient_strength_range", PROP_NONE, 0.0f, 4.0f, 0.0f, 2.0f, "Ambient Strength Range");
  def_cl_float("light_pollution_dimmer", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Light Pollution Dimmer");

  /* Shadows & Multi-Scattering */
  def_cl_float("max_self_shadow_distance", PROP_DISTANCE, 50.0f, 20000.0f, 100.0f, 10000.0f, "Max Self-Shadow Distance");
  def_cl_float("shadow_persistence", PROP_FACTOR, 0.02f, 1.0f, 0.05f, 1.0f, "Shadow Persistence");
  def_cl_vec2("height_shadow_range", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Height Shadow Range");
  def_cl_vec2("height_shadow_intensity", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Height Shadow Intensity");
  def_cl_float("ms_bias", PROP_FACTOR, -1.0f, 1.0f, -0.5f, 0.5f, "Multi-Scatter Bias");
  def_cl_float("ms_receptive_field", PROP_NONE, 0.0f, 4.0f, 0.0f, 2.0f, "Multi-Scatter Reach");
  def_cl_float("ms_multiplier", PROP_FACTOR, 0.0f, 0.95f, 0.0f, 0.95f, "Multi-Scatter Multiplier");
  def_cl_float("max_shadow_intensity", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Max Shadow Intensity");

  /* Anti-Tiling */
  def_cl_float("stochastic_scale", PROP_NONE, 1.0f, 10.0f, 1.0f, 10.0f, "Stochastic Scale");
  def_cl_float("macro_warp_strength", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Macro Warp Strength");
  def_cl_float("macro_warp_scale", PROP_NONE, 0.05f, 2.0f, 0.1f, 1.0f, "Macro Warp Scale");
  def_cl_float("rotation_jitter", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Rotation Jitter");
  def_cl_float("detail_fade_min", PROP_DISTANCE, 0.0f, 200000.0f, 1000.0f, 60000.0f, "Detail Fade Min");
  def_cl_float("detail_fade_max", PROP_DISTANCE, 100.0f, 250000.0f, 5000.0f, 100000.0f, "Detail Fade Max");

  /* Quality / Raymarch */
  prop = RNA_def_property(cl_srna, "coarse_step_range", PROP_INT, PROP_NONE);
  RNA_def_property_array(prop, 2);
  RNA_def_property_range(prop, 4, 256);
  RNA_def_property_ui_text(prop, "Coarse Steps", "Min/max coarse raymarch steps");
  RNA_def_property_update(prop, 0, "rna_World_cloud_layer_update");

  prop = RNA_def_property(cl_srna, "detail_step_range", PROP_INT, PROP_NONE);
  RNA_def_property_array(prop, 2);
  RNA_def_property_range(prop, 8, 256);
  RNA_def_property_ui_text(prop, "Detail Steps", "Min/max fine raymarch steps");
  RNA_def_property_update(prop, 0, "rna_World_cloud_layer_update");

  def_cl_vec2("step_distance_range", PROP_DISTANCE, 50.0f, 200000.0f, 100.0f, 50000.0f, "Step Distance Range");
  def_cl_float("max_flythrough_distance", PROP_DISTANCE, 50.0f, 200000.0f, 500.0f, 50000.0f, "Max Flythrough Distance");
  def_cl_vec2("lod_distances", PROP_DISTANCE, 0.0f, 200000.0f, 2000.0f, 60000.0f, "LOD Distances");
  def_cl_float("sample_jitter", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Sample Jitter");
  def_cl_float("pixel_jitter", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Pixel Jitter");
  def_cl_float("shadow_sample_jitter", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Shadow Sample Jitter");
  def_cl_float("media_zero_threshold", PROP_FACTOR, 0.0f, 0.1f, 0.0f, 0.01f, "Media Zero Threshold");
  def_cl_float("transmittance_zero_threshold", PROP_FACTOR, 0.0f, 0.1f, 0.0f, 0.05f, "Transmittance Zero Threshold");

  prop = RNA_def_property(cl_srna, "max_consecutive_zero_samples", PROP_INT, PROP_NONE);
  RNA_def_property_range(prop, 1, 32);
  RNA_def_property_ui_text(prop, "Max Zero Samples", "Consecutive empty steps before switching to coarse march");
  RNA_def_property_update(prop, 0, "rna_World_cloud_layer_update");

  prop = RNA_def_property(cl_srna, "reprojection_frames", PROP_INT, PROP_NONE);
  RNA_def_property_range(prop, 1, 4);
  RNA_def_property_ui_text(prop, "Reprojection Frames", "Checkerboard temporal reprojection stride");
  RNA_def_property_update(prop, 0, "rna_World_cloud_layer_update");

  /* Creative Cloud Volume 10 sliders */
  def_cl_float("creative_coverage", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Coverage", "rna_World_cloud_layer_creative_update");
  def_cl_float("creative_density", PROP_NONE, 0.0f, 10.0f, 0.0f, 3.0f, "Density", "rna_World_cloud_layer_creative_update");
  def_cl_float("creative_shadowing", PROP_FACTOR, 0.02f, 1.0f, 0.05f, 1.0f, "Shadowing", "rna_World_cloud_layer_creative_update");
  def_cl_float("creative_ambient", PROP_NONE, 0.0f, 2.0f, 0.0f, 1.0f, "Ambient", "rna_World_cloud_layer_creative_update");
  def_cl_float("creative_multi_scatter", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Multiple Scattering", "rna_World_cloud_layer_creative_update");
  def_cl_float("creative_silver_lining", PROP_FACTOR, 0.0f, 2.0f, 0.0f, 1.0f, "Silver Lining", "rna_World_cloud_layer_creative_update");
  def_cl_float("creative_silver_spread", PROP_FACTOR, 0.05f, 0.95f, 0.05f, 0.95f, "Silver Lining Spread", "rna_World_cloud_layer_creative_update");
  def_cl_float("creative_raininess", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Raininess", "rna_World_cloud_layer_creative_update");
  def_cl_float("creative_swirl", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Swirl", "rna_World_cloud_layer_creative_update");

  prop = RNA_def_property(cl_srna, "creative_wind", PROP_FLOAT, PROP_VELOCITY);
  RNA_def_property_array(prop, 3);
  RNA_def_property_ui_range(prop, -100.0f, 100.0f, 1.0f, 2);
  RNA_def_property_ui_text(prop, "Wind", "Creative wind velocity driving cloud drift");
  RNA_def_property_update(prop, 0, "rna_World_cloud_layer_creative_update");

  /* Texture Cloud Plane specific */
  prop = RNA_def_property(cl_srna, "plane_texture", PROP_POINTER, PROP_NONE);
  RNA_def_property_struct_type(prop, "Image");
  RNA_def_property_flag(prop, PROP_EDITABLE | PROP_ID_REFCOUNT);
  RNA_def_property_ui_text(prop, "Density Texture", "2D image texture used as density field for Texture Plane");
  RNA_def_property_update(prop, 0, "rna_World_cloud_layer_update");

  prop = RNA_def_property(cl_srna, "plane_tile", PROP_INT, PROP_NONE);
  RNA_def_property_range(prop, 1, 32);
  RNA_def_property_ui_text(prop, "Tile", "Texture tiling repeat count");
  RNA_def_property_update(prop, 0, "rna_World_cloud_layer_update");

  /* Height Curves */
  prop = RNA_def_property(cl_srna, "density_curve", PROP_POINTER, PROP_NONE);
  RNA_def_property_struct_type(prop, "CurveMapping");
  RNA_def_property_flag(prop, PROP_NEVER_NULL);
  RNA_def_property_pointer_funcs(
      prop, "rna_WorldCloudLayer_density_curve_get", nullptr, nullptr, nullptr);
  RNA_def_property_ui_text(prop, "Density Curve", "Cloud density profile over normalized layer height");

  prop = RNA_def_property(cl_srna, "coverage_curve", PROP_POINTER, PROP_NONE);
  RNA_def_property_struct_type(prop, "CurveMapping");
  RNA_def_property_flag(prop, PROP_NEVER_NULL);
  RNA_def_property_pointer_funcs(
      prop, "rna_WorldCloudLayer_coverage_curve_get", nullptr, nullptr, nullptr);
  RNA_def_property_ui_text(prop, "Coverage Curve", "Cloud coverage profile over normalized layer height");

  /* 6 Noise Slots collection + active slot helper */
  prop = RNA_def_property(cl_srna, "noise_slots", PROP_COLLECTION, PROP_NONE);
  RNA_def_property_struct_type(prop, "WorldCloudNoiseSlot");
  RNA_def_property_collection_funcs(prop,
                                    "rna_WorldCloudLayer_noise_slots_begin",
                                    "rna_iterator_array_next",
                                    "rna_iterator_array_end",
                                    "rna_iterator_array_get",
                                    nullptr,
                                    nullptr,
                                    nullptr,
                                    nullptr);
  RNA_def_property_ui_text(prop, "Noise Slots", "The 6 Expanse noise layers (Coverage..DetailWarp)");

  prop = RNA_def_property(cl_srna, "active_noise_slot_data", PROP_POINTER, PROP_NONE);
  RNA_def_property_struct_type(prop, "WorldCloudNoiseSlot");
  RNA_def_property_flag(prop, PROP_NEVER_NULL);
  RNA_def_property_pointer_funcs(
      prop, "rna_WorldCloudLayer_active_noise_slot_data_get", nullptr, nullptr, nullptr);
  RNA_def_property_ui_text(prop, "Active Noise Slot", "Currently selected noise slot data");

  FunctionRNA *fn_conv = RNA_def_function(
      cl_srna, "convert_to_procedural", "rna_WorldCloudLayer_convert_to_procedural");
  RNA_def_function_flag(fn_conv, FUNC_USE_SELF_ID);
  RNA_def_function_ui_description(
      fn_conv, "Bake Creative Volume sliders and switch this layer to full Procedural Volume mode");

  /* WorldCloudLayers collection on World */
  RNA_def_property_srna(cloud_layers_prop, "WorldCloudLayers");
  StructRNA *cls_srna = RNA_def_struct(brna, "WorldCloudLayers", nullptr);
  RNA_def_struct_sdna(cls_srna, "World");
  RNA_def_struct_ui_text(cls_srna, "World Cloud Layers", "Collection of Expanse custom cloud layers");

  prop = RNA_def_property(cls_srna, "active_index", PROP_INT, PROP_UNSIGNED);
  RNA_def_property_int_sdna(prop, nullptr, "active_cloud_layer");
  RNA_def_property_int_funcs(prop,
                             "rna_World_active_cloud_layer_index_get",
                             "rna_World_active_cloud_layer_index_set",
                             "rna_World_active_cloud_layer_index_range");
  RNA_def_property_ui_text(prop, "Active Cloud Layer Index", "Index of the active cloud layer");

  FunctionRNA *func = RNA_def_function(cls_srna, "new", "rna_World_cloud_layers_new");
  RNA_def_function_flag(func, FUNC_USE_REPORTS);
  RNA_def_function_ui_description(func, "Add a new Expanse cloud layer (up to 8)");
  PropertyRNA *parm = RNA_def_enum(func,
                                   "type",
                                   cloud_layer_type_items,
                                   WO_CLOUD_LAYER_PROC_VOLUME,
                                   "Type",
                                   "Cloud layer type");
  parm = RNA_def_string(func, "name", nullptr, 0, "Name", "Optional name for the new layer");
  parm = RNA_def_pointer(func, "layer", "WorldCloudLayer", "", "Newly created cloud layer");
  RNA_def_function_return(func, parm);

  func = RNA_def_function(cls_srna, "duplicate", "rna_World_cloud_layers_duplicate");
  RNA_def_function_flag(func, FUNC_USE_REPORTS);
  RNA_def_function_ui_description(func, "Duplicate an existing cloud layer");
  parm = RNA_def_pointer(func, "layer", "WorldCloudLayer", "", "Layer to duplicate");
  RNA_def_parameter_flags(parm, PROP_NEVER_NULL, PARM_REQUIRED | PARM_RNAPTR);
  parm = RNA_def_pointer(func, "new_layer", "WorldCloudLayer", "", "Duplicated cloud layer");
  RNA_def_function_return(func, parm);

  func = RNA_def_function(cls_srna, "remove", "rna_World_cloud_layers_remove");
  RNA_def_function_flag(func, FUNC_USE_REPORTS);
  RNA_def_function_ui_description(func, "Remove a cloud layer");
  parm = RNA_def_pointer(func, "layer", "WorldCloudLayer", "", "Layer to remove");
  RNA_def_parameter_flags(parm, PROP_NEVER_NULL, PARM_REQUIRED | PARM_RNAPTR);
  RNA_def_parameter_clear_flags(parm, PROP_THICK_WRAP, ParameterFlag(0));

  func = RNA_def_function(cls_srna, "move", "rna_World_cloud_layers_move");
  RNA_def_function_ui_description(func, "Move a cloud layer in the stack");
  parm = RNA_def_int(func, "from_index", 0, 0, MAX_WORLD_CLOUD_LAYERS - 1, "From", "", 0, MAX_WORLD_CLOUD_LAYERS - 1);
  RNA_def_parameter_flags(parm, PropertyFlag(0), PARM_REQUIRED);
  parm = RNA_def_int(func, "to_index", 0, 0, MAX_WORLD_CLOUD_LAYERS - 1, "To", "", 0, MAX_WORLD_CLOUD_LAYERS - 1);
  RNA_def_parameter_flags(parm, PropertyFlag(0), PARM_REQUIRED);
}

}  // namespace blender

#endif
