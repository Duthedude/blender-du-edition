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

#  include "BKE_context.hh"
#  include "BKE_layer.hh"
#  include "BKE_main.hh"
#  include "BKE_texture.h"
#  include "BKE_world.h"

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
  DEG_id_tag_update(&wo->id, ID_RECALC_SHADING);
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
  def_ve_bool("has_volumetric_clouds", "override_flags", WO_VE_OV_VOL_CLOUDS, "Volumetric Clouds", "", "rna_World_ve_draw_update");
  def_ve_bool("has_fog", "override_flags", WO_VE_OV_FOG, "Fog", "", "rna_World_ve_update");
  def_ve_bool("has_linear_fog", "override_flags", WO_VE_OV_LINEAR_FOG, "Linear Fog", "", "rna_World_ve_draw_update");
  def_ve_bool("has_sun_settings", "override_flags", WO_VE_OV_SUN_SETTINGS, "Sun & Shadows", "", "rna_World_ve_draw_update");
  def_ve_bool("has_probe_display", "override_flags", WO_VE_OV_PROBE_DISPLAY, "Light Probe & Display", "", "rna_World_ve_draw_update");
  def_ve_bool("has_custom_nodes", "override_flags", WO_VE_OV_CUSTOM_NODES, "Custom Nodes", "", "rna_World_ve_draw_update");

  /* Enable toggles */
  def_ve_bool("use_visual_env", "flags", WO_VE_EN_VISUAL_ENV, "Enable Visual Environment", "", "rna_World_ve_update");
  def_ve_bool("use_cloud_layer", "flags", WO_VE_EN_CLOUD_LAYER, "Enable Cloud Layer", "", "rna_World_ve_update");
  def_ve_bool("use_volumetric_clouds", "flags", WO_VE_EN_VOL_CLOUDS, "Enable Volumetric Clouds", "", "rna_World_ve_draw_update");
  def_ve_bool("use_fog", "flags", WO_VE_EN_FOG, "Enable Fog", "", "rna_World_ve_update");
  def_ve_bool("use_linear_fog", "flags", WO_VE_EN_LINEAR_FOG, "Enable Linear Fog", "", "rna_World_ve_draw_update");
  def_ve_bool("pbs_use_sun_disc", "flags", WO_VE_PBS_SUN_DISC, "Sun Disc", "Render solar disc inside sky", "rna_World_ve_update");
  def_ve_bool("pbs_tint_sun_from_sky", "flags", WO_VE_PBS_TINT_SUN_FROM_SKY, "Atmospheric Attenuation", "Attenuate and tint Directional Lights through the atmosphere (air, aerosols, ozone, alpha)", "rna_World_ve_update");
  def_ve_bool("sync_sun_energy", "flags", WO_VE_SYNC_SUN_ENERGY, "Sync Sun Energy", "Adjust SUN energy and tint from elevation", "rna_World_ve_update");
  def_ve_bool("fog_clamp_sun_safe", "flags", WO_VE_FOG_CLAMP_SUN, "Safe Distance Clamp", "Clamp volumetric fog to 0 beyond Max Distance so SUN is never extinguished", "rna_World_ve_update");
  def_ve_bool("lfog_affect_sky", "flags", WO_VE_LFOG_AFFECT_SKY, "Affect Sky", "Blend linear fog over sky pixels too", "rna_World_ve_draw_update");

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

  /* Fog */
  def_ve_color("fog_color", "Tint", "rna_World_ve_update");
  def_ve_float("fog_density", PROP_NONE, 0.0f, 10.0f, 0.0f, 0.2f, "Density", "rna_World_ve_update");
  def_ve_float("fog_start", PROP_DISTANCE, 0.0f, 100000.0f, 0.0f, 500.0f, "Start", "rna_World_ve_update");
  def_ve_float("fog_end", PROP_DISTANCE, 0.1f, 100000.0f, 1.0f, 1000.0f, "End", "rna_World_ve_update");
  def_ve_float("fog_anisotropy", PROP_FACTOR, -0.9f, 0.9f, -0.9f, 0.9f, "Anisotropy", "rna_World_ve_update");
  def_ve_float("fog_base_height", PROP_DISTANCE, -10000.0f, 10000.0f, -50.0f, 200.0f, "Base Height", "rna_World_ve_update");
  def_ve_float("fog_max_height", PROP_DISTANCE, -10000.0f, 10000.0f, 1.0f, 500.0f, "Max Height", "rna_World_ve_update");
  def_ve_float("fog_max_distance", PROP_DISTANCE, 1.0f, 100000.0f, 10.0f, 1000.0f, "Max Distance", "rna_World_ve_update");
  def_ve_float("fog_sun_inscatter", PROP_FACTOR, 0.0f, 4.0f, 0.0f, 1.0f, "Sun Inscatter", "rna_World_ve_draw_update");

  /* Linear Fog */
  def_ve_color("lfog_color", "Color", "rna_World_ve_draw_update");
  def_ve_float("lfog_start", PROP_DISTANCE, 0.0f, 100000.0f, 0.0f, 500.0f, "Start Distance", "rna_World_ve_draw_update");
  def_ve_float("lfog_end", PROP_DISTANCE, 0.1f, 100000.0f, 1.0f, 1000.0f, "End Distance", "rna_World_ve_draw_update");
  def_ve_float("lfog_opacity", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Opacity", "rna_World_ve_draw_update");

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

  /* Volumetric Clouds (EEVEE BSL) */
  def_ve_float("vc_coverage", PROP_FACTOR, 0.0f, 1.0f, 0.0f, 1.0f, "Coverage", "rna_World_ve_draw_update");
  def_ve_float("vc_density", PROP_NONE, 0.0f, 10.0f, 0.0f, 3.0f, "Density", "rna_World_ve_draw_update");
  def_ve_float("vc_bottom_altitude", PROP_DISTANCE, 10.0f, 5000.0f, 20.0f, 1000.0f, "Bottom Altitude", "rna_World_ve_draw_update");
  def_ve_float("vc_thickness", PROP_DISTANCE, 10.0f, 5000.0f, 20.0f, 1000.0f, "Thickness", "rna_World_ve_draw_update");
  def_ve_float("vc_wind_speed", PROP_NONE, 0.0f, 100.0f, 0.0f, 20.0f, "Wind Speed", "rna_World_ve_draw_update");
  def_ve_float("vc_wind_dir", PROP_ANGLE, -100.0f, 100.0f, -3.14159f, 3.14159f, "Wind Direction", "rna_World_ve_draw_update");
  def_ve_float("vc_shape_scale", PROP_NONE, 0.0001f, 0.1f, 0.0005f, 0.01f, "Shape Scale", "rna_World_ve_draw_update");
  def_ve_float("vc_detail_scale", PROP_NONE, 0.0005f, 0.5f, 0.002f, 0.05f, "Detail Scale", "rna_World_ve_draw_update");
  def_ve_color("vc_sun_light", "Sun Light", "rna_World_ve_draw_update");
  def_ve_color("vc_ambient_light", "Ambient Light", "rna_World_ve_draw_update");

  prop = RNA_def_property(ve_srna, "vc_steps", PROP_INT, PROP_NONE);
  RNA_def_property_range(prop, 8, 64);
  RNA_def_property_ui_text(prop, "Steps", "Raymarch step count for Volumetric Clouds");
  RNA_def_property_update(prop, 0, "rna_World_ve_draw_update");

  /* Pointer on World */
  prop = RNA_def_property(srna, "visual_environment", PROP_POINTER, PROP_NONE);
  RNA_def_property_flag(prop, PROP_NEVER_NULL);
  RNA_def_property_struct_type(prop, "WorldVisualEnvironment");
  RNA_def_property_pointer_funcs(prop, "rna_World_visual_env_get", nullptr, nullptr, nullptr);
  RNA_def_property_ui_text(prop, "Visual Environment", "Unity HDRP-style Visual Environment overrides");
}

}  // namespace blender

#endif
