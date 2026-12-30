/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup edmesh
 */

#include <string>

#include "BKE_context.hh"
#include "BKE_main.hh"
#include "BKE_mesh.hh"
#include "BKE_object.hh"
#include "BKE_report.hh"
#include "BKE_virtual_geometry.hh"

#include "BLI_listbase.hh"

#include "DEG_depsgraph.hh"

#include "DNA_mesh_types.h"
#include "DNA_object_types.h"

#include "DRW_post_process.hh"

#include "ED_object.hh"
#include "ED_screen.hh"

#include "RNA_access.hh"
#include "RNA_define.hh"

#include "WM_api.hh"
#include "WM_types.hh"

#include "mesh_intern.hh"

namespace blender {

static Mesh *active_mesh_get(bContext *C)
{
  Object *ob = CTX_data_active_object(C);
  if (ob == nullptr || ob->type != OB_MESH || ob->data == nullptr) {
    return nullptr;
  }
  return id_cast<Mesh *>(ob->data);
}

static bool vg_mesh_poll(bContext *C)
{
  Object *ob = CTX_data_active_object(C);
  return ob != nullptr && ob->type == OB_MESH && ob->data != nullptr &&
         ob->mode == OB_MODE_OBJECT && CTX_data_edit_object(C) == nullptr;
}

static bool vg_mesh_convert_poll(bContext *C)
{
  if (!vg_mesh_poll(C)) {
    return false;
  }
  const Mesh *mesh = active_mesh_get(C);
  if (mesh == nullptr) {
    return false;
  }
  if (BKE_mesh_vg_is_enabled(mesh)) {
    CTX_wm_operator_poll_msg_set(
        C, "Mesh is already converted to Virtual Geometry; use Rebuild or Restore instead");
    return false;
  }
  return true;
}

static bool vg_mesh_enabled_poll(bContext *C)
{
  if (!vg_mesh_poll(C)) {
    return false;
  }
  const Mesh *mesh = active_mesh_get(C);
  return mesh != nullptr && BKE_mesh_vg_is_enabled(mesh);
}

static wmOperatorStatus vg_convert_exec(bContext *C, wmOperator *op)
{
  Mesh *mesh = active_mesh_get(C);
  if (mesh == nullptr) {
    return OPERATOR_CANCELLED;
  }
  if (BKE_mesh_vg_is_enabled(mesh)) {
    BKE_report(op->reports,
               RPT_WARNING,
               "Mesh is already converted to Virtual Geometry; use Rebuild or Restore instead");
    return OPERATOR_CANCELLED;
  }
  const uint32_t proxy_tris = uint32_t(RNA_int_get(op->ptr, "proxy_tris"));
  const uint32_t rt_lod_tris = uint32_t(RNA_int_get(op->ptr, "rt_lod_tris"));
  std::string err;
  if (!BKE_mesh_vg_build(CTX_data_main(C), mesh, proxy_tris, rt_lod_tris, &err)) {
    BKE_reportf(op->reports, RPT_ERROR, "Virtual Geometry build failed: %s", err.c_str());
    return OPERATOR_CANCELLED;
  }
  DEG_id_tag_update(&mesh->id, ID_RECALC_GEOMETRY);
  WM_event_add_notifier(C, NC_GEOM | ND_DATA, mesh);
  WM_event_add_notifier(C, NC_OBJECT | ND_DRAW, CTX_data_active_object(C));
  return OPERATOR_FINISHED;
}

void MESH_OT_vg_convert(wmOperatorType *ot)
{
  ot->name = "Convert to Virtual Geometry";
  ot->description =
      "Build a seamless clustered DAG (.vgbin) and replace the mesh in RAM with a "
      "lightweight proxy";
  ot->idname = "MESH_OT_vg_convert";
  ot->poll = vg_mesh_convert_poll;
  ot->exec = vg_convert_exec;
  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;

  RNA_def_int(ot->srna,
              "proxy_tris",
              1500,
              64,
              20000,
              "Proxy Triangles",
              "Target triangle count for the lightweight CPU/fallback proxy mesh",
              64,
              10000);
  RNA_def_int(ot->srna,
              "rt_lod_tris",
              8000,
              256,
              65000,
              "RT-LOD Triangles",
              "Target triangle count for the RTSceneManager TLAS slice",
              256,
              65000);
}

static wmOperatorStatus vg_restore_exec(bContext *C, wmOperator *op)
{
  Mesh *mesh = active_mesh_get(C);
  if (mesh == nullptr) {
    return OPERATOR_CANCELLED;
  }
  std::string err;
  if (!BKE_mesh_vg_restore(CTX_data_main(C), mesh, &err)) {
    BKE_reportf(op->reports, RPT_ERROR, "Virtual Geometry restore failed: %s", err.c_str());
    return OPERATOR_CANCELLED;
  }
  DEG_id_tag_update(&mesh->id, ID_RECALC_GEOMETRY);
  WM_event_add_notifier(C, NC_GEOM | ND_DATA, mesh);
  WM_event_add_notifier(C, NC_OBJECT | ND_DRAW, CTX_data_active_object(C));
  return OPERATOR_FINISHED;
}

void MESH_OT_vg_restore(wmOperatorType *ot)
{
  ot->name = "Restore Full Mesh";
  ot->description = "Restore the full original mesh geometry from the .vgbin backup";
  ot->idname = "MESH_OT_vg_restore";
  ot->poll = vg_mesh_enabled_poll;
  ot->exec = vg_restore_exec;
  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;
}

static wmOperatorStatus vg_rebuild_exec(bContext *C, wmOperator *op)
{
  Mesh *mesh = active_mesh_get(C);
  if (mesh == nullptr) {
    return OPERATOR_CANCELLED;
  }
  if (!BKE_mesh_vg_is_enabled(mesh)) {
    BKE_report(op->reports, RPT_WARNING, "Mesh is not converted to Virtual Geometry");
    return OPERATOR_CANCELLED;
  }
  const uint32_t proxy_tris = uint32_t(RNA_int_get(op->ptr, "proxy_tris"));
  const uint32_t rt_lod_tris = uint32_t(RNA_int_get(op->ptr, "rt_lod_tris"));
  std::string err;
  if (!BKE_mesh_vg_rebuild(CTX_data_main(C), mesh, proxy_tris, rt_lod_tris, &err)) {
    BKE_reportf(op->reports, RPT_ERROR, "Virtual Geometry rebuild failed: %s", err.c_str());
    return OPERATOR_CANCELLED;
  }
  DEG_id_tag_update(&mesh->id, ID_RECALC_GEOMETRY);
  WM_event_add_notifier(C, NC_GEOM | ND_DATA, mesh);
  WM_event_add_notifier(C, NC_OBJECT | ND_DRAW, CTX_data_active_object(C));
  return OPERATOR_FINISHED;
}

void MESH_OT_vg_rebuild(wmOperatorType *ot)
{
  ot->name = "Rebuild Virtual Geometry";
  ot->description = "Rebuild the .vgbin DAG cache from the stored original mesh backup";
  ot->idname = "MESH_OT_vg_rebuild";
  ot->poll = vg_mesh_enabled_poll;
  ot->exec = vg_rebuild_exec;
  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;

  RNA_def_int(ot->srna, "proxy_tris", 1500, 64, 20000, "Proxy Triangles", "", 64, 10000);
  RNA_def_int(ot->srna, "rt_lod_tris", 8000, 256, 65000, "RT-LOD Triangles", "", 256, 65000);
}

static wmOperatorStatus vg_restore_all_exec(bContext *C, wmOperator * /*op*/)
{
  Main *bmain = CTX_data_main(C);
  if (bmain == nullptr) {
    return OPERATOR_CANCELLED;
  }
  bool any_restored = false;
  bool any_obj_changed = false;
  for (Mesh &mesh : bmain->meshes) {
    if (BKE_mesh_vg_is_enabled(&mesh)) {
      if (BKE_mesh_vg_restore(bmain, &mesh, nullptr)) {
        DEG_id_tag_update(&mesh.id, ID_RECALC_GEOMETRY);
        WM_event_add_notifier(C, NC_GEOM | ND_DATA, &mesh);
        any_restored = true;
      }
    }
  }
  for (Object &ob : bmain->objects) {
    if (ob.type != OB_MESH) {
      continue;
    }
    const bool had_vg_flag = (ob.visibility_flag & (OB_VG_STATIC_ON | OB_VG_STATIC_OFF)) != 0;
    if (had_vg_flag) {
      ob.visibility_flag &= ~(OB_VG_STATIC_ON | OB_VG_STATIC_OFF);
      DEG_id_tag_update(&ob.id, ID_RECALC_SYNC_TO_EVAL | ID_RECALC_SHADING);
      any_obj_changed = true;
    }
    else if (any_restored) {
      DEG_id_tag_update(&ob.id, ID_RECALC_GEOMETRY);
    }
  }
  DRW_vg_pool_clear_cpu_and_cancel();
  if (any_restored || any_obj_changed) {
    WM_event_add_notifier(C, NC_OBJECT | ND_DRAW, nullptr);
  }
  WM_event_add_notifier(C, NC_SCENE | ND_OB_VISIBLE, CTX_data_scene(C));
  return OPERATOR_FINISHED;
}

void MESH_OT_vg_restore_all(wmOperatorType *ot)
{
  ot->name = "Restore All Virtual Geometry Meshes";
  ot->description = "Restore all virtualized meshes in the file back to their full original geometry";
  ot->idname = "MESH_OT_vg_restore_all";
  ot->exec = vg_restore_all_exec;
  ot->flag = OPTYPE_INTERNAL;
}

}  // namespace blender
