/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup edrend
 *
 * Native C++ operators for World Visual Environment overrides and presets.
 */

#include "BLI_utildefines.hh"

#include "BKE_context.hh"
#include "BKE_world.h"

#include "DEG_depsgraph.hh"

#include "DNA_scene_types.h"
#include "DNA_world_types.h"

#include "RNA_access.hh"
#include "RNA_define.hh"
#include "RNA_prototypes.hh"

#include "WM_api.hh"
#include "WM_types.hh"

#include "render_intern.hh"

namespace blender {

static const EnumPropertyItem ve_override_items[] = {
    {WO_VE_OV_VISUAL_ENV, "VISUAL_ENV", 0, "Visual Environment", "Sky type, preset and Sun link"},
    {WO_VE_OV_PBS_SKY,
     "PBS_SKY",
     0,
     "Physically Based Sky",
     "Physically based scattering sky parameters"},
    {WO_VE_OV_CLOUD_LAYER, "CLOUD_LAYER", 0, "Cloud Layer", "Fast 2D procedural sky cloud layer"},
    {WO_VE_OV_VOL_CLOUDS,
     "VOL_CLOUDS",
     0,
     "Volumetric Clouds",
     "Raymarched volumetric clouds (EEVEE only)"},
    {WO_VE_OV_FOG, "FOG", 0, "Fog", "Volumetric, Mist or Linear atmospheric fog"},
    {WO_VE_OV_SUN_SETTINGS,
     "SUN_SETTINGS",
     0,
     "Sun & Shadows",
     "World sun extraction and shadow settings"},
    {WO_VE_OV_PROBE_DISPLAY,
     "PROBE_DISPLAY",
     0,
     "Light Probe & Display",
     "Probe resolution, viewport display and Cycles ray visibility"},
    {WO_VE_OV_CUSTOM_NODES,
     "CUSTOM_NODES",
     0,
     "Custom Nodes",
     "Direct World Surface and Volume shader node views"},
    {0, nullptr, 0, nullptr, nullptr},
};

static World *world_ve_get_target_world(bContext *C)
{
  PointerRNA ptr = CTX_data_pointer_get_type(C, "world", RNA_World);
  if (ptr.data != nullptr) {
    return static_cast<World *>(ptr.data);
  }
  Scene *scene = CTX_data_scene(C);
  return scene ? scene->world : nullptr;
}

static bool world_ve_poll(bContext *C)
{
  return world_ve_get_target_world(C) != nullptr;
}

static wmOperatorStatus world_ve_add_override_exec(bContext *C, wmOperator *op)
{
  Main *bmain = CTX_data_main(C);
  Scene *scene = CTX_data_scene(C);
  World *world = world_ve_get_target_world(C);
  if (world == nullptr) {
    return OPERATOR_CANCELLED;
  }
  const int ov = RNA_enum_get(op->ptr, "override");

  WorldVisualEnv &ve = world->visual_env;
  ve.override_flags |= ov;

  switch (ov) {
    case WO_VE_OV_VISUAL_ENV:
      ve.flags |= WO_VE_EN_VISUAL_ENV;
      break;
    case WO_VE_OV_PBS_SKY:
      ve.override_flags |= WO_VE_OV_VISUAL_ENV;
      ve.flags |= WO_VE_EN_VISUAL_ENV;
      ve.sky_type = WO_VE_SKY_PHYSICALLY_BASED;
      break;
    case WO_VE_OV_CLOUD_LAYER:
      ve.flags |= WO_VE_EN_CLOUD_LAYER;
      break;
    case WO_VE_OV_VOL_CLOUDS:
      ve.flags |= WO_VE_EN_VOL_CLOUDS;
      break;
    case WO_VE_OV_FOG:
      ve.flags |= WO_VE_EN_FOG;
      break;
    case WO_VE_OV_CUSTOM_NODES:
      ve.sky_type = WO_VE_SKY_CUSTOM;
      break;
    default:
      break;
  }

  BKE_world_visual_env_sync(bmain, scene, world);
  DEG_id_tag_update(&world->id, ID_RECALC_SYNC_TO_EVAL | ID_RECALC_SHADING);
  WM_event_add_notifier(C, NC_WORLD | ND_WORLD_DRAW, world);
  WM_event_add_notifier(C, NC_OBJECT | ND_DRAW, nullptr);
  return OPERATOR_FINISHED;
}

void WORLD_OT_visual_env_add_override(wmOperatorType *ot)
{
  ot->name = "Add Environment Override";
  ot->idname = "WORLD_OT_visual_env_add_override";
  ot->description = "Add a Visual Environment override to the current World";
  ot->poll = world_ve_poll;
  ot->exec = world_ve_add_override_exec;
  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;

  RNA_def_enum(ot->srna, "override", ve_override_items, WO_VE_OV_VISUAL_ENV, "Override", "");
}

static wmOperatorStatus world_ve_remove_override_exec(bContext *C, wmOperator *op)
{
  Main *bmain = CTX_data_main(C);
  Scene *scene = CTX_data_scene(C);
  World *world = world_ve_get_target_world(C);
  if (world == nullptr) {
    return OPERATOR_CANCELLED;
  }
  const int ov = RNA_enum_get(op->ptr, "override");

  /* Visual Environment must always remain in the stack. */
  if (ov == WO_VE_OV_VISUAL_ENV) {
    return OPERATOR_CANCELLED;
  }

  WorldVisualEnv &ve = world->visual_env;
  ve.override_flags &= ~ov;

  switch (ov) {
    case WO_VE_OV_CLOUD_LAYER:
      ve.flags &= ~WO_VE_EN_CLOUD_LAYER;
      break;
    case WO_VE_OV_VOL_CLOUDS:
      ve.flags &= ~WO_VE_EN_VOL_CLOUDS;
      break;
    case WO_VE_OV_FOG:
      ve.flags &= ~WO_VE_EN_FOG;
      break;
    default:
      break;
  }

  BKE_world_visual_env_sync(bmain, scene, world);
  DEG_id_tag_update(&world->id, ID_RECALC_SYNC_TO_EVAL | ID_RECALC_SHADING);
  WM_event_add_notifier(C, NC_WORLD | ND_WORLD_DRAW, world);
  WM_event_add_notifier(C, NC_OBJECT | ND_DRAW, nullptr);
  return OPERATOR_FINISHED;
}

void WORLD_OT_visual_env_remove_override(wmOperatorType *ot)
{
  ot->name = "Remove Environment Override";
  ot->idname = "WORLD_OT_visual_env_remove_override";
  ot->description = "Remove a Visual Environment override from the current World";
  ot->poll = world_ve_poll;
  ot->exec = world_ve_remove_override_exec;
  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;

  RNA_def_enum(ot->srna, "override", ve_override_items, WO_VE_OV_VISUAL_ENV, "Override", "");
}

static wmOperatorStatus world_ve_reset_override_exec(bContext *C, wmOperator *op)
{
  Main *bmain = CTX_data_main(C);
  Scene *scene = CTX_data_scene(C);
  World *world = world_ve_get_target_world(C);
  if (world == nullptr) {
    return OPERATOR_CANCELLED;
  }
  const int ov = RNA_enum_get(op->ptr, "override");

  BKE_world_visual_env_reset_override(bmain, scene, world, ov);
  DEG_id_tag_update(&world->id, ID_RECALC_SYNC_TO_EVAL | ID_RECALC_SHADING);
  WM_event_add_notifier(C, NC_WORLD | ND_WORLD_DRAW, world);
  WM_event_add_notifier(C, NC_OBJECT | ND_DRAW, nullptr);
  return OPERATOR_FINISHED;
}

void WORLD_OT_visual_env_reset_override(wmOperatorType *ot)
{
  ot->name = "Reset Environment Override";
  ot->idname = "WORLD_OT_visual_env_reset_override";
  ot->description = "Reset Visual Environment override parameters to defaults";
  ot->poll = world_ve_poll;
  ot->exec = world_ve_reset_override_exec;
  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;

  RNA_def_enum(ot->srna, "override", ve_override_items, WO_VE_OV_VISUAL_ENV, "Override", "");
}

}  // namespace blender
