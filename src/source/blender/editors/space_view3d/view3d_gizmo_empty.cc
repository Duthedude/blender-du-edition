/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup spview3d
 */

#include "BLI_listbase.hh"
#include "BLI_math_matrix_c.hh"
#include "BLI_math_vector_c.hh"

#include "BKE_context.hh"
#include "BKE_image.hh"
#include "BKE_layer.hh"
#include "BKE_lib_id.hh"
#include "BKE_object.hh"

#include "DEG_depsgraph.hh"

#include "DNA_object_types.h"

#include "ED_gizmo_library.hh"

#include "UI_resources.hh"

#include "MEM_guardedalloc.h"

#include "RNA_access.hh"
#include "RNA_define.hh"

#include "WM_api.hh"
#include "WM_types.hh"

#include "view3d_intern.hh" /* own include */

namespace blender {

/* -------------------------------------------------------------------- */
/** \name Empty Image Gizmos
 * \{ */

struct EmptyImageWidgetGroup {
  wmGizmo *gizmo;
  struct {
    Object *ob;
    float dims[2];
  } state;
};

/* translate callbacks */
static void gizmo_empty_image_prop_matrix_get(const wmGizmo *gz,
                                              wmGizmoProperty *gz_prop,
                                              void *value_p)
{
  float (*matrix)[4] = static_cast<float (*)[4]>(value_p);
  BLI_assert(gz_prop->type->array_length == 16);
  EmptyImageWidgetGroup *igzgroup = static_cast<EmptyImageWidgetGroup *>(
      gz_prop->custom_func.user_data);
  const Object *ob = igzgroup->state.ob;

  unit_m4(matrix);
  matrix[0][0] = ob->empty_drawsize;
  matrix[1][1] = ob->empty_drawsize;

  float dims[2] = {0.0f, 0.0f};
  RNA_float_get_array(gz->ptr, "dimensions", dims);
  dims[0] *= ob->empty_drawsize;
  dims[1] *= ob->empty_drawsize;

  matrix[3][0] = (ob->ima_ofs[0] * dims[0]) + (0.5f * dims[0]);
  matrix[3][1] = (ob->ima_ofs[1] * dims[1]) + (0.5f * dims[1]);
}

static void gizmo_empty_image_prop_matrix_set(const wmGizmo *gz,
                                              wmGizmoProperty *gz_prop,
                                              const void *value_p)
{
  const float (*matrix)[4] = static_cast<const float (*)[4]>(value_p);
  BLI_assert(gz_prop->type->array_length == 16);
  EmptyImageWidgetGroup *igzgroup = static_cast<EmptyImageWidgetGroup *>(
      gz_prop->custom_func.user_data);
  Object *ob = igzgroup->state.ob;

  ob->empty_drawsize = matrix[0][0];
  DEG_id_tag_update(&ob->id, ID_RECALC_TRANSFORM);
  WM_main_add_notifier(NC_OBJECT | ND_TRANSFORM, ob);

  float dims[2];
  RNA_float_get_array(gz->ptr, "dimensions", dims);
  dims[0] *= ob->empty_drawsize;
  dims[1] *= ob->empty_drawsize;

  ob->ima_ofs[0] = (matrix[3][0] - (0.5f * dims[0])) / dims[0];
  ob->ima_ofs[1] = (matrix[3][1] - (0.5f * dims[1])) / dims[1];
}

static bool WIDGETGROUP_empty_image_poll(const bContext *C, wmGizmoGroupType * /*gzgt*/)
{
  View3D *v3d = CTX_wm_view3d(C);
  RegionView3D *rv3d = CTX_wm_region_view3d(C);

  if (v3d->gizmo_flag & (V3D_GIZMO_HIDE | V3D_GIZMO_HIDE_CONTEXT)) {
    return false;
  }
  if ((v3d->gizmo_show_empty & V3D_GIZMO_SHOW_EMPTY_IMAGE) == 0) {
    return false;
  }

  const Main *bmain = CTX_data_main(C);
  const Scene *scene = CTX_data_scene(C);
  ViewLayer *view_layer = CTX_data_view_layer(C);
  BKE_view_layer_synced_ensure(*bmain, scene, view_layer);
  Base *base = BKE_view_layer_active_base_get(view_layer);
  if (base && BASE_SELECTABLE(v3d, base)) {
    const Object *ob = base->object;
    if (ob->type == OB_EMPTY) {
      if (ob->empty_drawtype == OB_EMPTY_IMAGE) {
        if (BKE_object_empty_image_frame_is_visible_in_view3d(ob, rv3d)) {
          if (BKE_id_is_editable(CTX_data_main(C), &ob->id)) {
            return true;
          }
        }
      }
    }
  }
  return false;
}

static void WIDGETGROUP_empty_image_setup(const bContext * /*C*/, wmGizmoGroup *gzgroup)
{
  EmptyImageWidgetGroup *igzgroup = MEM_new_uninitialized<EmptyImageWidgetGroup>(__func__);
  igzgroup->gizmo = WM_gizmo_new("GIZMO_GT_cage_2d", gzgroup, nullptr);
  wmGizmo *gz = igzgroup->gizmo;
  RNA_enum_set(gz->ptr, "transform", ED_GIZMO_CAGE_XFORM_FLAG_SCALE);

  gzgroup->customdata = igzgroup;

  WM_gizmo_set_flag(gz, WM_GIZMO_DRAW_HOVER, true);

  ui::theme::get_color_3fv(TH_GIZMO_PRIMARY, gz->color);
  ui::theme::get_color_3fv(TH_GIZMO_HI, gz->color_hi);

  /* All gizmos must perform undo. */
  for (wmGizmo &gz : gzgroup->gizmos) {
    WM_gizmo_set_flag(&gz, WM_GIZMO_NEEDS_UNDO, true);
  }
}

static void WIDGETGROUP_empty_image_refresh(const bContext *C, wmGizmoGroup *gzgroup)
{
  EmptyImageWidgetGroup *igzgroup = static_cast<EmptyImageWidgetGroup *>(gzgroup->customdata);
  wmGizmo *gz = igzgroup->gizmo;
  const Main *bmain = CTX_data_main(C);
  const Scene *scene = CTX_data_scene(C);
  ViewLayer *view_layer = CTX_data_view_layer(C);
  BKE_view_layer_synced_ensure(*bmain, scene, view_layer);
  Object *ob = BKE_view_layer_active_object_get(view_layer);

  copy_m4_m4(gz->matrix_basis, ob->object_to_world().ptr());

  RNA_enum_set(gz->ptr,
               "transform",
               ED_GIZMO_CAGE_XFORM_FLAG_TRANSLATE | ED_GIZMO_CAGE_XFORM_FLAG_SCALE |
                   ED_GIZMO_CAGE_XFORM_FLAG_SCALE_UNIFORM);

  igzgroup->state.ob = ob;

  /* Use dimensions for aspect. */
  if (ob->data != nullptr) {
    const Image *image = id_cast<const Image *>(ob->data);
    ImageUser iuser = *ob->iuser;
    float size[2];
    BKE_image_get_size_fl(id_cast<Image *>(ob->data), &iuser, size);

    /* Get the image aspect even if the buffer is invalid */
    if (image->aspx > image->aspy) {
      size[1] *= image->aspy / image->aspx;
    }
    else if (image->aspx < image->aspy) {
      size[0] *= image->aspx / image->aspy;
    }

    const float dims_max = max_ff(size[0], size[1]);
    igzgroup->state.dims[0] = size[0] / dims_max;
    igzgroup->state.dims[1] = size[1] / dims_max;
  }
  else {
    copy_v2_fl(igzgroup->state.dims, 1.0f);
  }
  RNA_float_set_array(gz->ptr, "dimensions", igzgroup->state.dims);

  wmGizmoPropertyFnParams params{};
  params.value_get_fn = gizmo_empty_image_prop_matrix_get;
  params.value_set_fn = gizmo_empty_image_prop_matrix_set;
  params.range_get_fn = nullptr;
  params.user_data = igzgroup;
  WM_gizmo_target_property_def_func(gz, "matrix", &params);
}

void VIEW3D_GGT_empty_image(wmGizmoGroupType *gzgt)
{
  gzgt->name = "Area Light Widgets";
  gzgt->idname = "VIEW3D_GGT_empty_image";

  gzgt->flag |= (WM_GIZMOGROUPTYPE_PERSISTENT | WM_GIZMOGROUPTYPE_3D | WM_GIZMOGROUPTYPE_DEPTH_3D);

  gzgt->poll = WIDGETGROUP_empty_image_poll;
  gzgt->setup = WIDGETGROUP_empty_image_setup;
  gzgt->setup_keymap = WM_gizmogroup_setup_keymap_generic_maybe_drag;
  gzgt->refresh = WIDGETGROUP_empty_image_refresh;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Decal Projector 3D Box Gizmos
 * \{ */

static int g_decal_gizmo_mode = 0; /* 0: Stretch UV, 1: Crop UV, 2: Pivot + UV */

int ED_view3d_decal_gizmo_mode_get()
{
  return g_decal_gizmo_mode;
}

void ED_view3d_decal_gizmo_mode_set(const int mode)
{
  g_decal_gizmo_mode = clamp_i(mode, 0, 2);
}

struct DecalProjectorWidgetGroup {
  wmGizmo *cage_gizmo;
  struct {
    Object *ob;
  } state;
};

static void gizmo_decal_prop_matrix_get(const wmGizmo * /*gz*/,
                                        wmGizmoProperty *gz_prop,
                                        void *value_p)
{
  float (*matrix)[4] = static_cast<float (*)[4]>(value_p);
  BLI_assert(gz_prop->type->array_length == 16);
  auto *dgz = static_cast<DecalProjectorWidgetGroup *>(gz_prop->custom_func.user_data);
  const Object *ob = dgz->state.ob;
  const DecalProjectorData *dp = ob ? ob->decal_projector : nullptr;
  unit_m4(matrix);
  if (!dp) {
    return;
  }
  matrix[0][0] = max_ff(dp->size[0], 0.001f);
  matrix[1][1] = max_ff(dp->size[1], 0.001f);
  matrix[2][2] = max_ff(dp->size[2], 0.001f);
  matrix[3][0] = dp->pivot_offset[0];
  matrix[3][1] = dp->pivot_offset[1];
  matrix[3][2] = dp->pivot_offset[2];
}

static void gizmo_decal_prop_matrix_set(const wmGizmo * /*gz*/,
                                        wmGizmoProperty *gz_prop,
                                        const void *value_p)
{
  const float (*matrix)[4] = static_cast<const float (*)[4]>(value_p);
  BLI_assert(gz_prop->type->array_length == 16);
  auto *dgz = static_cast<DecalProjectorWidgetGroup *>(gz_prop->custom_func.user_data);
  Object *ob = dgz->state.ob;
  if (!ob || !ob->decal_projector) {
    return;
  }
  DecalProjectorData &dp = *ob->decal_projector;

  const float old_size[2] = {max_ff(dp.size[0], 1e-4f), max_ff(dp.size[1], 1e-4f)};
  const float old_pivot[2] = {dp.pivot_offset[0], dp.pivot_offset[1]};

  const float new_size[3] = {
      max_ff(len_v3(matrix[0]), 0.001f),
      max_ff(len_v3(matrix[1]), 0.001f),
      max_ff(len_v3(matrix[2]), 0.001f),
  };
  const float new_pivot[3] = {matrix[3][0], matrix[3][1], matrix[3][2]};

  if (g_decal_gizmo_mode == 1 || g_decal_gizmo_mode == 2) {
    for (int i = 0; i < 2; i++) {
      const float ratio = new_size[i] / old_size[i];
      const float old_scale = dp.uv_scale[i];
      dp.uv_scale[i] = old_scale * ratio;
      dp.uv_bias[i] += old_scale * (0.5f * (1.0f - ratio) + (new_pivot[i] - old_pivot[i]) / old_size[i]);
    }
  }

  copy_v3_v3(dp.size, new_size);
  copy_v3_v3(dp.pivot_offset, new_pivot);

  DEG_id_tag_update(&ob->id, ID_RECALC_TRANSFORM);
  WM_main_add_notifier(NC_OBJECT | ND_TRANSFORM, ob);
  WM_main_add_notifier(NC_MATERIAL | ND_SHADING, nullptr);
}

static bool WIDGETGROUP_empty_decal_poll(const bContext *C, wmGizmoGroupType * /*gzgt*/)
{
  View3D *v3d = CTX_wm_view3d(C);
  if (v3d->gizmo_flag & (V3D_GIZMO_HIDE | V3D_GIZMO_HIDE_CONTEXT)) {
    return false;
  }
  const Main *bmain = CTX_data_main(C);
  const Scene *scene = CTX_data_scene(C);
  ViewLayer *view_layer = CTX_data_view_layer(C);
  BKE_view_layer_synced_ensure(*bmain, scene, view_layer);
  Base *base = BKE_view_layer_active_base_get(view_layer);
  if (base && BASE_SELECTABLE(v3d, base)) {
    const Object *ob = base->object;
    if (ob->type == OB_EMPTY && ob->empty_drawtype == OB_EMPTY_DECAL && ob->decal_projector &&
        BKE_id_is_editable(bmain, &ob->id))
    {
      return true;
    }
  }
  return false;
}

static void WIDGETGROUP_empty_decal_setup(const bContext * /*C*/, wmGizmoGroup *gzgroup)
{
  auto *dgz = MEM_new_uninitialized<DecalProjectorWidgetGroup>(__func__);
  dgz->cage_gizmo = WM_gizmo_new("GIZMO_GT_cage_3d", gzgroup, nullptr);
  wmGizmo *gz = dgz->cage_gizmo;
  RNA_enum_set(gz->ptr, "draw_style", ED_GIZMO_CAGE3D_STYLE_BOX);
  RNA_enum_set(gz->ptr, "draw_options", ED_GIZMO_CAGE_DRAW_FLAG_XFORM_CENTER_HANDLE);
  RNA_enum_set(gz->ptr,
               "transform",
               ED_GIZMO_CAGE_XFORM_FLAG_SCALE | ED_GIZMO_CAGE_XFORM_FLAG_TRANSLATE |
                   ED_GIZMO_CAGE_XFORM_FLAG_SCALE_UNIFORM);
  static const float unit_dims[3] = {1.0f, 1.0f, 1.0f};
  RNA_float_set_array(gz->ptr, "dimensions", unit_dims);

  gzgroup->customdata = dgz;
  WM_gizmo_set_flag(gz, WM_GIZMO_DRAW_HOVER, true);
  WM_gizmo_set_flag(gz, WM_GIZMO_NEEDS_UNDO, true);

  ui::theme::get_color_3fv(TH_GIZMO_PRIMARY, gz->color);
  ui::theme::get_color_3fv(TH_GIZMO_HI, gz->color_hi);
}

static void WIDGETGROUP_empty_decal_refresh(const bContext *C, wmGizmoGroup *gzgroup)
{
  auto *dgz = static_cast<DecalProjectorWidgetGroup *>(gzgroup->customdata);
  wmGizmo *gz = dgz->cage_gizmo;
  const Main *bmain = CTX_data_main(C);
  const Scene *scene = CTX_data_scene(C);
  ViewLayer *view_layer = CTX_data_view_layer(C);
  BKE_view_layer_synced_ensure(*bmain, scene, view_layer);
  Object *ob = BKE_view_layer_active_object_get(view_layer);
  if (!ob || !ob->decal_projector) {
    return;
  }

  float mat[4][4];
  copy_m4_m4(mat, ob->object_to_world().ptr());
  if (ob->decal_projector->scale_mode == DECAL_SCALE_INVARIANT) {
    normalize_v3(mat[0]);
    normalize_v3(mat[1]);
    normalize_v3(mat[2]);
  }
  copy_m4_m4(gz->matrix_basis, mat);

  int xform = ED_GIZMO_CAGE_XFORM_FLAG_TRANSLATE;
  if (g_decal_gizmo_mode != 2) {
    xform |= ED_GIZMO_CAGE_XFORM_FLAG_SCALE | ED_GIZMO_CAGE_XFORM_FLAG_SCALE_UNIFORM;
  }
  RNA_enum_set(gz->ptr, "transform", xform);

  dgz->state.ob = ob;

  wmGizmoPropertyFnParams params{};
  params.value_get_fn = gizmo_decal_prop_matrix_get;
  params.value_set_fn = gizmo_decal_prop_matrix_set;
  params.range_get_fn = nullptr;
  params.user_data = dgz;
  WM_gizmo_target_property_def_func(gz, "matrix", &params);
}

void VIEW3D_GGT_empty_decal(wmGizmoGroupType *gzgt)
{
  gzgt->name = "Decal Projector Widgets";
  gzgt->idname = "VIEW3D_GGT_empty_decal";
  gzgt->flag |= (WM_GIZMOGROUPTYPE_PERSISTENT | WM_GIZMOGROUPTYPE_3D | WM_GIZMOGROUPTYPE_DEPTH_3D);
  gzgt->poll = WIDGETGROUP_empty_decal_poll;
  gzgt->setup = WIDGETGROUP_empty_decal_setup;
  gzgt->setup_keymap = WM_gizmogroup_setup_keymap_generic_maybe_drag;
  gzgt->refresh = WIDGETGROUP_empty_decal_refresh;
}

static wmOperatorStatus view3d_decal_gizmo_mode_set_exec(bContext *C, wmOperator *op)
{
  const int mode = RNA_enum_get(op->ptr, "mode");
  ED_view3d_decal_gizmo_mode_set(mode);
  WM_event_add_notifier(C, NC_SPACE | ND_SPACE_VIEW3D, nullptr);
  return OPERATOR_FINISHED;
}

void VIEW3D_OT_decal_gizmo_mode_set(wmOperatorType *ot)
{
  static const EnumPropertyItem mode_items[] = {
      {0, "STRETCH", 0, "Stretch UV", "Stretch decal UVs when resizing the projection box"},
      {1, "CROP", 0, "Crop UV", "Crop decal artwork without stretching when resizing"},
      {2, "PIVOT", 0, "Pivot", "Move projection pivot while preserving world UV alignment"},
      {0, nullptr, 0, nullptr, nullptr},
  };
  ot->name = "Set Decal Gizmo Mode";
  ot->idname = "VIEW3D_OT_decal_gizmo_mode_set";
  ot->description = "Switch the active 3D gizmo edit mode for Decal Projectors";
  ot->exec = view3d_decal_gizmo_mode_set_exec;
  ot->flag = OPTYPE_REGISTER;
  RNA_def_enum(ot->srna, "mode", mode_items, 0, "Mode", "");
}

/** \} */

}  // namespace blender
