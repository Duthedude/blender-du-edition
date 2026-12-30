/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup overlay
 */

#pragma once

#include "BKE_idprop.hh"
#include "BKE_image_gpu.hh"

#include "DEG_depsgraph_query.hh"

#include "DNA_object_force_types.h"
#include "DRW_render.hh"
#include "overlay_base.hh"
#include "overlay_image.hh"
#include "overlay_unity_gizmo.hh"

namespace blender::draw::overlay {

/**
 * Empty object type drawing, including image empties.
 */
class Empties : Overlay {
  friend class Cameras;
  using EmptyInstanceBuf = ShapeInstanceBuf<ExtraInstanceData>;

 private:
  /* Images added by Image > Background. Both added in preset view (like Top, Front, ..) and in
   * custom view. Object property "In Front" unchecked. */
  PassSortable images_back_ps_ = {"images_back_ps_"};
  /* All Empty images from cases of `images_ps_`, `images_blend_ps_`, `images_back_ps_`
   * with object property "In Front" checked. */
  PassSortable images_front_ps_ = {"images_front_ps_"};

  /* Images added by Empty > Image and Image > Reference with unchecked image "Opacity".
   * Object property "In Front" unchecked. */
  PassMain images_ps_ = {"images_ps_"};
  /* Images added by Empty > Image and Image > Reference with image "Opacity" checked.
   * Object property "In Front" unchecked. */
  PassSortable images_blend_ps_ = {"images_blend_ps_"};

  PassSimple ps_ = {"Empties"};

  struct CallBuffers {
    const SelectionType selection_type_;
    EmptyInstanceBuf plain_axes_buf = {selection_type_, "plain_axes_buf"};
    EmptyInstanceBuf single_arrow_buf = {selection_type_, "single_arrow_buf"};
    EmptyInstanceBuf cube_buf = {selection_type_, "cube_buf"};
    EmptyInstanceBuf circle_buf = {selection_type_, "circle_buf"};
    EmptyInstanceBuf sphere_buf = {selection_type_, "sphere_buf"};
    EmptyInstanceBuf cone_buf = {selection_type_, "cone_buf"};
    EmptyInstanceBuf arrows_buf = {selection_type_, "arrows_buf"};
    EmptyInstanceBuf image_buf = {selection_type_, "image_buf"};
  } call_buffers_;

  View::OffsetData offset_data_;
  float4x4 depth_bias_winmat_;

 public:
  Empties(const SelectionType selection_type) : call_buffers_{selection_type} {};

  void begin_sync(Resources &res, const State &state) final
  {
    enabled_ = state.is_space_v3d() && state.show_extras();

    if (!enabled_) {
      return;
    }

    offset_data_ = state.offset_data_get();

    auto init_pass = [&](PassMain &pass, DRWState draw_state) {
      pass.init();
      pass.state_set(draw_state, state.clipping_plane_count);
      pass.shader_set(res.shaders->image_plane_depth_bias.get());
      pass.push_constant("depth_bias_winmat", &depth_bias_winmat_);
      pass.bind_ubo(OVERLAY_GLOBALS_SLOT, &res.globals_buf);
      pass.bind_ubo(DRW_CLIPPING_UBO_SLOT, &res.clip_planes_buf);
      res.select_bind(pass);
    };

    auto init_sortable = [&](PassSortable &pass, DRWState draw_state) {
      pass.init();
      PassMain::Sub &sub = pass.sub("ResourceBind", -FLT_MAX);
      sub.state_set(draw_state, state.clipping_plane_count);
      res.select_bind(pass, sub);
    };

    DRWState draw_state;

    draw_state = DRW_STATE_WRITE_COLOR | DRW_STATE_WRITE_DEPTH | DRW_STATE_DEPTH_LESS;
    init_pass(images_ps_, draw_state);

    draw_state = DRW_STATE_WRITE_COLOR | DRW_STATE_DEPTH_LESS_EQUAL | DRW_STATE_BLEND_ALPHA_PREMUL;
    init_sortable(images_back_ps_, draw_state);
    init_sortable(images_blend_ps_, draw_state);

    draw_state = DRW_STATE_WRITE_COLOR | DRW_STATE_BLEND_ALPHA_PREMUL;
    init_sortable(images_front_ps_, draw_state);

    begin_sync(call_buffers_);
  }

  static void begin_sync(CallBuffers &call_buffers)
  {
    call_buffers.plain_axes_buf.clear();
    call_buffers.single_arrow_buf.clear();
    call_buffers.cube_buf.clear();
    call_buffers.circle_buf.clear();
    call_buffers.sphere_buf.clear();
    call_buffers.cone_buf.clear();
    call_buffers.arrows_buf.clear();
    call_buffers.image_buf.clear();
  }

  void object_sync_ex(Manager &manager,
                      const ObjectRef &ob_ref,
                      Resources &res,
                      const State &state,
                      UnityGizmos &gizmos)
  {
    if (!enabled_) {
      return;
    }

    const float4 color = res.object_wire_color(ob_ref, state);
    const select::ID select_id = res.select_id(ob_ref);
    if (ob_ref.object->empty_drawtype == OB_EMPTY_IMAGE) {
      image_sync(ob_ref, select_id, manager, res, state, call_buffers_.image_buf);
      return;
    }
    if (ob_ref.object->empty_drawtype == OB_EMPTY_DECAL) {
      float4x4 ob_mat = ob_ref.object->object_to_world();
      gizmos.append_object(
          ob_ref, res, state, ob_mat.location(), UNITY_GIZMO_DECAL_PROJECTOR, select_id);
      if (!is_gizmo_object_selected(ob_ref, state)) {
        return;
      }

      const DecalProjectorData *dp = ob_ref.object->decal_projector;
      float3 size = dp ? float3(dp->size[0], dp->size[1], dp->size[2]) : float3(1.0f);
      float3 pivot = dp ? float3(dp->pivot_offset[0], dp->pivot_offset[1], dp->pivot_offset[2]) :
                          float3(0.0f);
      if (dp && dp->scale_mode == DECAL_SCALE_INVARIANT) {
        ob_mat.x = float4(math::normalize(ob_mat.x.xyz()), 0.0f);
        ob_mat.y = float4(math::normalize(ob_mat.y.xyz()), 0.0f);
        ob_mat.z = float4(math::normalize(ob_mat.z.xyz()), 0.0f);
      }
      /* Wireframe volume box (res.shapes.cube spans [-1, 1]^3). */
      const float4x4 box_mat = ob_mat * math::from_location<float4x4>(pivot) *
                               math::from_scale<float4x4>(size * 0.5f);
      call_buffers_.cube_buf.append(ExtraInstanceData(box_mat, color, 1.0f), select_id);

      /* Projection direction arrow pointing along local -Z from the box center. */
      const float arrow_len = max_ff(size.z * 0.5f, 0.2f);
      const float4x4 arrow_mat = ob_mat * math::from_location<float4x4>(pivot) *
                                 math::from_scale<float4x4>(float3(1.0f, 1.0f, -1.0f));
      call_buffers_.single_arrow_buf.append(ExtraInstanceData(arrow_mat, color, arrow_len),
                                            select_id);

      /* Optional inner fade boundary when selected and edge_fade > 0. */
      if (dp && dp->edge_fade > 1e-3f) {
        const float inner = math::clamp(1.0f - dp->edge_fade, 0.01f, 0.999f);
        const float4x4 fade_mat = ob_mat * math::from_location<float4x4>(pivot) *
                                  math::from_scale<float4x4>(size * 0.5f * inner);
        const float4 fade_col = float4(color.x, color.y, color.z, color.w * 0.45f);
        call_buffers_.cube_buf.append(ExtraInstanceData(fade_mat, fade_col, 1.0f), select_id);
      }
      return;
    }
    if (ob_ref.object->empty_drawtype == OB_EMPTY_MOTION_BLUR) {
      const float4x4 ob_mat = ob_ref.object->object_to_world();
      gizmos.append_object(
          ob_ref, res, state, ob_mat.location(), UNITY_GIZMO_MOTION_BLUR_VOLUME, select_id);
      if (!is_gizmo_object_selected(ob_ref, state)) {
        return;
      }

      const Object *orig_ob = DEG_get_original(ob_ref.object);
      const Object *src_ob = orig_ob ? orig_ob : ob_ref.object;
      const IDProperty *root_idp = IDP_GetProperties(const_cast<ID *>(&src_ob->id));
      const IDProperty *mbv = root_idp ?
                                  IDP_GetPropertyFromGroup_null(root_idp, "motion_blur_volume") :
                                  nullptr;
      if (!mbv) {
        const IDProperty *sys_idp = IDP_ID_system_properties_get(const_cast<ID *>(&src_ob->id));
        mbv = sys_idp ? IDP_GetPropertyFromGroup_null(sys_idp, "motion_blur_volume") : nullptr;
      }
      auto mbv_int = [&](const char *name, int fb) -> int {
        const IDProperty *p = mbv ? IDP_GetPropertyFromGroup_null(mbv, name) : nullptr;
        if (!p) {
          return fb;
        }
        if (p->type == IDP_INT) {
          return IDP_int_get(p);
        }
        if (p->type == IDP_BOOLEAN) {
          return IDP_bool_get(p) ? 1 : 0;
        }
        return fb;
      };
      auto mbv_float = [&](const char *name, float fb) -> float {
        const IDProperty *p = mbv ? IDP_GetPropertyFromGroup_null(mbv, name) : nullptr;
        if (!p) {
          return fb;
        }
        if (p->type == IDP_FLOAT) {
          return IDP_float_get(p);
        }
        if (p->type == IDP_DOUBLE) {
          return float(IDP_double_get(p));
        }
        return fb;
      };

      const int shape = mbv_int("shape", 0);             /* 0 = SPHERE, 1 = BOX */
      const int dir_mode = mbv_int("direction_mode", 0); /* 0 = DIR, 1 = RADIAL, 2 = SPIN */
      const float inner_radius = math::clamp(mbv_float("inner_radius", 0.5f), 0.0f, 0.999f);
      const bool invert = mbv_int("invert_direction", 0) != 0;

      const float4 vol_col = color;

      /* Outer bounding volume: Sphere (radius 1) or Box ([-1, 1]^3). */
      if (shape == 1) {
        call_buffers_.cube_buf.append(ExtraInstanceData(ob_mat, vol_col, 1.0f), select_id);
      }
      else {
        call_buffers_.sphere_buf.append(ExtraInstanceData(ob_mat, vol_col, 1.0f), select_id);
      }

      /* Inner full-strength core radius indicator when selected. */
      if (inner_radius > 1e-3f && inner_radius < 0.999f) {
        const float inner = math::clamp(inner_radius, 0.01f, 0.995f);
        const float4 fade_col = float4(vol_col.x, vol_col.y, vol_col.z, vol_col.w * 0.45f);
        if (shape == 1) {
          call_buffers_.cube_buf.append(ExtraInstanceData(ob_mat, fade_col, inner), select_id);
        }
        else {
          call_buffers_.sphere_buf.append(ExtraInstanceData(ob_mat, fade_col, inner), select_id);
        }
      }

      /* Direction indicator inside the volume. */
      const float sgn = invert ? -1.0f : 1.0f;
      const float4 arrow_col = vol_col;
      if (dir_mode == 0) {
        /* Directional: bold 3D arrow inside sphere/box centered around origin along +/-Z. */
        const float4x4 arrow_mat = ob_mat *
                                   math::from_location<float4x4>(float3(0.0f, 0.0f, -0.55f * sgn)) *
                                   math::from_scale<float4x4>(float3(1.0f, 1.0f, sgn));
        call_buffers_.single_arrow_buf.append(ExtraInstanceData(arrow_mat, arrow_col, 1.15f),
                                              select_id);
      }
      else if (dir_mode == 1) {
        /* Radial: 6 arrows radiating outward (or inward if inverted). */
        const float3 axes[6] = {
            float3(1, 0, 0),
            float3(-1, 0, 0),
            float3(0, 1, 0),
            float3(0, -1, 0),
            float3(0, 0, 1),
            float3(0, 0, -1),
        };
        for (int a = 0; a < 6; a++) {
          const float3 dir = axes[a] * sgn;
          const float3 start = invert ? (axes[a] * 0.72f) : (axes[a] * 0.12f);
          float3 up = (std::abs(dir.z) < 0.9f) ? float3(0, 0, 1) : float3(1, 0, 0);
          float3 rx = math::normalize(math::cross(up, dir));
          float3 ry = math::cross(dir, rx);
          float4x4 rot = float4x4::identity();
          rot.x = float4(rx, 0.0f);
          rot.y = float4(ry, 0.0f);
          rot.z = float4(dir, 0.0f);
          rot.w = float4(start, 1.0f);
          call_buffers_.single_arrow_buf.append(
              ExtraInstanceData(ob_mat * rot, arrow_col, 0.58f), select_id);
        }
      }
      else {
        /* Spin: equator ring + 2 tangential arrows + spin axis arrow along +Z. */
        float4x4 ring_rot = float4x4::identity();
        ring_rot.y = float4(0.0f, 0.0f, 1.0f, 0.0f);
        ring_rot.z = float4(0.0f, -1.0f, 0.0f, 0.0f);
        call_buffers_.circle_buf.append(ExtraInstanceData(ob_mat * ring_rot, arrow_col, 0.65f),
                                        select_id);
        for (int k = 0; k < 2; k++) {
          const float sign_k = (k == 0) ? 1.0f : -1.0f;
          const float3 pos = float3(0.65f * sign_k, -0.25f * sign_k * sgn, 0.0f);
          const float3 tdir = float3(0.0f, sign_k * sgn, 0.0f);
          float4x4 tmat = float4x4::identity();
          tmat.x = float4(sign_k, 0.0f, 0.0f, 0.0f);
          tmat.y = float4(0.0f, 0.0f, 1.0f, 0.0f);
          tmat.z = float4(tdir, 0.0f);
          tmat.w = float4(pos, 1.0f);
          call_buffers_.single_arrow_buf.append(
              ExtraInstanceData(ob_mat * tmat, arrow_col, 0.50f), select_id);
        }
      }
      return;
    }
    if (ob_ref.object->empty_drawtype == OB_EMPTY_LOCAL_FOG) {
      const float4x4 raw_mat = ob_ref.object->object_to_world();
      gizmos.append_object(
          ob_ref, res, state, raw_mat.location(), UNITY_GIZMO_LOCAL_VOLUMETRIC_FOG, select_id);
      if (!is_gizmo_object_selected(ob_ref, state)) {
        return;
      }

      const Object *orig_ob = DEG_get_original(ob_ref.object);
      const Object *src_ob = orig_ob ? orig_ob : ob_ref.object;
      const IDProperty *root_idp = IDP_GetProperties(const_cast<ID *>(&src_ob->id));
      const IDProperty *lvf = root_idp ?
                                  IDP_GetPropertyFromGroup_null(root_idp, "local_volumetric_fog") :
                                  nullptr;
      if (!lvf) {
        const IDProperty *sys_idp = IDP_ID_system_properties_get(const_cast<ID *>(&src_ob->id));
        lvf = sys_idp ? IDP_GetPropertyFromGroup_null(sys_idp, "local_volumetric_fog") : nullptr;
      }
      auto lvf_int = [&](const char *name, int fb) -> int {
        const IDProperty *p = lvf ? IDP_GetPropertyFromGroup_null(lvf, name) : nullptr;
        if (!p) {
          return fb;
        }
        if (p->type == IDP_INT) {
          return IDP_int_get(p);
        }
        if (p->type == IDP_BOOLEAN) {
          return IDP_bool_get(p) ? 1 : 0;
        }
        return fb;
      };
      auto lvf_float = [&](const char *name, float fb) -> float {
        const IDProperty *p = lvf ? IDP_GetPropertyFromGroup_null(lvf, name) : nullptr;
        if (!p) {
          return fb;
        }
        if (p->type == IDP_FLOAT) {
          return IDP_float_get(p);
        }
        if (p->type == IDP_DOUBLE) {
          return float(IDP_double_get(p));
        }
        return fb;
      };
      float3 prop_size(10.0f, 10.0f, 4.0f);
      if (const IDProperty *ps = lvf ? IDP_GetPropertyFromGroup_null(lvf, "size") : nullptr) {
        if (ps->type == IDP_ARRAY && ps->len >= 3) {
          if (ps->subtype == IDP_FLOAT) {
            const float *a = static_cast<const float *>(ps->data.pointer);
            prop_size = float3(a[0], a[1], a[2]);
          }
          else if (ps->subtype == IDP_DOUBLE) {
            const double *a = static_cast<const double *>(ps->data.pointer);
            prop_size = float3(float(a[0]), float(a[1]), float(a[2]));
          }
        }
      }

      const int shape = lvf_int("shape", 0); /* 0 = BOX, 1 = SPHERE */
      const float blend_dist = math::max(0.0f, lvf_float("blend_distance", 1.5f));

      const float3 ob_scale = math::max(math::abs(math::to_scale(raw_mat)), float3(1e-4f));
      const float3 half_ext = math::max(prop_size * 0.5f * ob_scale, float3(0.05f));

      float4x4 unit_trs = float4x4::identity();
      unit_trs.x = float4(math::normalize(raw_mat.x.xyz()), 0.0f);
      unit_trs.y = float4(math::normalize(raw_mat.y.xyz()), 0.0f);
      unit_trs.z = float4(math::normalize(raw_mat.z.xyz()), 0.0f);
      unit_trs.w = float4(raw_mat.location(), 1.0f);

      if (shape == 1) {
        const float r = math::reduce_max(half_ext);
        const float4x4 sph_mat = unit_trs * math::from_scale<float4x4>(float3(r));
        call_buffers_.sphere_buf.append(ExtraInstanceData(sph_mat, color, 1.0f), select_id);
        if (blend_dist > 1e-3f && r > blend_dist + 0.02f) {
          const float4 fade_col = float4(color.x, color.y, color.z, color.w * 0.40f);
          const float4x4 in_mat = unit_trs * math::from_scale<float4x4>(float3(r - blend_dist));
          call_buffers_.sphere_buf.append(ExtraInstanceData(in_mat, fade_col, 1.0f), select_id);
        }
      }
      else {
        const float4x4 box_mat = unit_trs * math::from_scale<float4x4>(half_ext);
        call_buffers_.cube_buf.append(ExtraInstanceData(box_mat, color, 1.0f), select_id);
        if (blend_dist > 1e-3f) {
          const float3 in_half = half_ext - float3(blend_dist);
          if (in_half.x > 0.02f && in_half.y > 0.02f && in_half.z > 0.02f) {
            const float4 fade_col = float4(color.x, color.y, color.z, color.w * 0.40f);
            const float4x4 in_mat = unit_trs * math::from_scale<float4x4>(in_half);
            call_buffers_.cube_buf.append(ExtraInstanceData(in_mat, fade_col, 1.0f), select_id);
          }
        }
      }
      return;
    }
    if (ob_ref.object->empty_drawtype == OB_EMPTY_POST_PROCESS) {
      const float4x4 raw_mat = ob_ref.object->object_to_world();
      gizmos.append_object(
          ob_ref, res, state, raw_mat.location(), UNITY_GIZMO_POST_PROCESS_VOLUME, select_id);
      if (!is_gizmo_object_selected(ob_ref, state)) {
        return;
      }

      const Object *orig_ob = DEG_get_original(ob_ref.object);
      const Object *src_ob = orig_ob ? orig_ob : ob_ref.object;
      const IDProperty *root_idp = IDP_GetProperties(const_cast<ID *>(&src_ob->id));
      const IDProperty *ppv = root_idp ?
                                  IDP_GetPropertyFromGroup_null(root_idp, "post_process_volume") :
                                  nullptr;
      if (!ppv) {
        const IDProperty *sys_idp = IDP_ID_system_properties_get(const_cast<ID *>(&src_ob->id));
        ppv = sys_idp ? IDP_GetPropertyFromGroup_null(sys_idp, "post_process_volume") : nullptr;
      }
      auto ppv_int = [&](const char *name, int fb) -> int {
        const IDProperty *p = ppv ? IDP_GetPropertyFromGroup_null(ppv, name) : nullptr;
        if (!p) {
          return fb;
        }
        if (p->type == IDP_INT) {
          return IDP_int_get(p);
        }
        if (p->type == IDP_BOOLEAN) {
          return IDP_bool_get(p) ? 1 : 0;
        }
        return fb;
      };
      auto ppv_float = [&](const char *name, float fb) -> float {
        const IDProperty *p = ppv ? IDP_GetPropertyFromGroup_null(ppv, name) : nullptr;
        if (!p) {
          return fb;
        }
        if (p->type == IDP_FLOAT) {
          return IDP_float_get(p);
        }
        if (p->type == IDP_DOUBLE) {
          return float(IDP_double_get(p));
        }
        return fb;
      };

      const bool is_global = ppv_int("is_global", 0) != 0;
      if (is_global) {
        return;
      }

      float3 prop_size(6.0f, 6.0f, 4.0f);
      if (const IDProperty *ps = ppv ? IDP_GetPropertyFromGroup_null(ppv, "size") : nullptr) {
        if (ps->type == IDP_ARRAY && ps->len >= 3) {
          if (ps->subtype == IDP_FLOAT) {
            const float *a = static_cast<const float *>(ps->data.pointer);
            prop_size = float3(a[0], a[1], a[2]);
          }
          else if (ps->subtype == IDP_DOUBLE) {
            const double *a = static_cast<const double *>(ps->data.pointer);
            prop_size = float3(float(a[0]), float(a[1]), float(a[2]));
          }
        }
      }

      const int shape = ppv_int("shape", 0); /* 0 = BOX, 1 = SPHERE */
      const float blend_dist = math::max(0.0f, ppv_float("blend_distance", 1.5f));
      const float3 ob_scale = math::max(math::abs(math::to_scale(raw_mat)), float3(1e-4f));
      const float3 half_ext = math::max(prop_size * 0.5f * ob_scale, float3(0.05f));

      float4x4 unit_trs = float4x4::identity();
      unit_trs.x = float4(math::normalize(raw_mat.x.xyz()), 0.0f);
      unit_trs.y = float4(math::normalize(raw_mat.y.xyz()), 0.0f);
      unit_trs.z = float4(math::normalize(raw_mat.z.xyz()), 0.0f);
      unit_trs.w = float4(raw_mat.location(), 1.0f);

      const float4 outer_col = float4(color.x, color.y, color.z, color.w * 0.40f);
      if (shape == 1) {
        const float r = math::reduce_max(half_ext);
        const float4x4 sph_mat = unit_trs * math::from_scale<float4x4>(float3(r));
        call_buffers_.sphere_buf.append(ExtraInstanceData(sph_mat, color, 1.0f), select_id);
        if (blend_dist > 1e-3f) {
          const float4x4 out_mat = unit_trs * math::from_scale<float4x4>(float3(r + blend_dist));
          call_buffers_.sphere_buf.append(ExtraInstanceData(out_mat, outer_col, 1.0f), select_id);
        }
      }
      else {
        const float4x4 box_mat = unit_trs * math::from_scale<float4x4>(half_ext);
        call_buffers_.cube_buf.append(ExtraInstanceData(box_mat, color, 1.0f), select_id);
        if (blend_dist > 1e-3f) {
          const float3 out_half = half_ext + float3(blend_dist);
          const float4x4 out_mat = unit_trs * math::from_scale<float4x4>(out_half);
          call_buffers_.cube_buf.append(ExtraInstanceData(out_mat, outer_col, 1.0f), select_id);
        }
      }
      return;
    }
    /* Force Field / Wind Zone empties are drawn via ForceFields' Unity billboard gizmo. */
    if (ob_ref.object->pd && ob_ref.object->pd->forcefield != 0 &&
        !is_gizmo_object_selected(ob_ref, state))
    {
      return;
    }
    /* Only draw the empty overlay if it's not a collection instance and the evaluated geometry set
     * is empty. Since we draw overlays for e.g. generated geometry, it is redundant to draw the
     * empty overlay here. */
    const bool empty_has_geometry = ob_ref.object->runtime->geometry_set_eval &&
                                    !ob_ref.object->runtime->geometry_set_eval->is_empty();
    if (empty_has_geometry && ob_ref.object->instance_collection == nullptr) {
      return;
    }
    object_sync(select_id,
                ob_ref.object->object_to_world(),
                ob_ref.object->empty_drawsize,
                ob_ref.object->empty_drawtype,
                color,
                call_buffers_);
  }

  static void object_sync(const select::ID select_id,
                          const float4x4 &matrix,
                          const float draw_size,
                          const char empty_drawtype,
                          const float4 &color,
                          CallBuffers &call_buffers)
  {
    ExtraInstanceData data(matrix, color, draw_size);

    switch (empty_drawtype) {
      case OB_PLAINAXES:
        call_buffers.plain_axes_buf.append(data, select_id);
        break;
      case OB_SINGLE_ARROW:
        call_buffers.single_arrow_buf.append(data, select_id);
        break;
      case OB_CUBE:
        call_buffers.cube_buf.append(data, select_id);
        break;
      case OB_CIRCLE:
        call_buffers.circle_buf.append(data, select_id);
        break;
      case OB_EMPTY_SPHERE:
        call_buffers.sphere_buf.append(data, select_id);
        break;
      case OB_EMPTY_CONE:
        call_buffers.cone_buf.append(data, select_id);
        break;
      case OB_ARROWS:
        call_buffers.arrows_buf.append(data, select_id);
        break;
    }
  }

  void end_sync(Resources &res, const State &state) final
  {
    if (!enabled_) {
      return;
    }

    ps_.init();
    res.select_bind(ps_);
    end_sync(res, state, ps_, call_buffers_);
  }

  static void end_sync(Resources &res,
                       const State &state,
                       PassSimple::Sub &ps,
                       CallBuffers &call_buffers)
  {
    ps.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_WRITE_DEPTH | DRW_STATE_DEPTH_LESS_EQUAL,
                 state.clipping_plane_count);
    ps.shader_set(res.shaders->extra_shape.get());
    ps.bind_ubo(OVERLAY_GLOBALS_SLOT, &res.globals_buf);
    ps.bind_ubo(DRW_CLIPPING_UBO_SLOT, &res.clip_planes_buf);

    call_buffers.plain_axes_buf.end_sync(ps, res.shapes.plain_axes.get());
    call_buffers.single_arrow_buf.end_sync(ps, res.shapes.single_arrow.get());
    call_buffers.cube_buf.end_sync(ps, res.shapes.cube.get());
    call_buffers.circle_buf.end_sync(ps, res.shapes.circle.get());
    call_buffers.sphere_buf.end_sync(ps, res.shapes.empty_sphere.get());
    call_buffers.cone_buf.end_sync(ps, res.shapes.empty_cone.get());
    call_buffers.arrows_buf.end_sync(ps, res.shapes.arrows.get());
    call_buffers.image_buf.end_sync(ps, res.shapes.quad_wire.get());
  }

  void pre_draw(Manager &manager, View &view) final
  {
    if (!enabled_) {
      return;
    }

    manager.generate_commands(images_back_ps_, view);
    manager.generate_commands(images_ps_, view);
    manager.generate_commands(images_blend_ps_, view);
    manager.generate_commands(images_front_ps_, view);

    depth_bias_winmat_ = offset_data_.winmat_polygon_offset(view.winmat(), -1.0f);
  }

  void draw_line(Framebuffer &framebuffer, Manager &manager, View &view) final
  {
    if (!enabled_) {
      return;
    }

    GPU_framebuffer_bind(framebuffer);
    manager.submit(ps_, view);
  }

  void draw_background_images(Framebuffer &framebuffer, Manager &manager, View &view)
  {
    if (!enabled_) {
      return;
    }

    GPU_framebuffer_bind(framebuffer);
    manager.submit_only(images_back_ps_, view);
  }

  void draw_images(Framebuffer &framebuffer, Manager &manager, View &view)
  {
    if (!enabled_) {
      return;
    }

    GPU_framebuffer_bind(framebuffer);

    manager.submit_only(images_ps_, view);
    manager.submit_only(images_blend_ps_, view);
  }

  void draw_in_front_images(Framebuffer &framebuffer, Manager &manager, View &view)
  {
    if (!enabled_) {
      return;
    }

    GPU_framebuffer_bind(framebuffer);

    manager.submit_only(images_front_ps_, view);
  }

 private:
  void image_sync(const ObjectRef &ob_ref,
                  select::ID select_id,
                  Manager &manager,
                  Resources &res,
                  const State &state,
                  EmptyInstanceBuf &empty_image_buf)
  {
    Object *ob = ob_ref.object;
    gpu::Texture *tex = nullptr;
    blender::Image *ima = id_cast<blender::Image *>(ob_ref.object->data);
    float4x4 mat;

    const bool show_frame = BKE_object_empty_image_frame_is_visible_in_view3d(ob, state.rv3d);
    const bool show_image = show_frame &&
                            BKE_object_empty_image_data_is_visible_in_view3d(ob, state.rv3d);
    const bool use_alpha_blend = (ob_ref.object->empty_image_flag &
                                  OB_EMPTY_IMAGE_USE_ALPHA_BLEND) != 0;
    const bool use_alpha_premult = ima && (ima->alpha_mode == IMA_ALPHA_PREMUL);

    if (!show_frame) {
      return;
    }

    {
      /* Calling #BKE_image_get_size may free the texture. Get the size from 'tex' instead,
       * see: #59347 */
      int2 size = int2(0);
      if (ima != nullptr) {
        ImageUser iuser = *ob->iuser;
        Images::stereo_setup(state.scene, state.v3d, ima, &iuser);
        tex = BKE_image_acquire_gpu_texture(ima, &iuser);
        if (tex) {
          DRW_manager_get()->hold_texture(tex);
          size = int2(GPU_texture_original_width(tex), GPU_texture_original_height(tex));
        }
      }
      CLAMP_MIN(size.x, 1);
      CLAMP_MIN(size.y, 1);

      float2 image_aspect;
      calc_image_aspect(ima, size, image_aspect);

      mat = ob->object_to_world();
      mat.x_axis() *= image_aspect.x * 0.5f * ob->empty_drawsize;
      mat.y_axis() *= image_aspect.y * 0.5f * ob->empty_drawsize;
      mat.location() += (mat.x_axis() * (ob->ima_ofs[0] * 2.0f + 1.0f) +
                         mat.y_axis() * (ob->ima_ofs[1] * 2.0f + 1.0f));
    }

    if (show_frame) {
      const float4 color = res.object_wire_color(ob_ref, state);
      empty_image_buf.append(ExtraInstanceData(mat, color, 1.0f), select_id);
    }

    if (show_image && tex && ((ob->color[3] > 0.0f) || !use_alpha_blend)) {
      /* Use the actual depth if we are doing depth tests to determine the distance to the
       * object. */
      const eObject_EmptyImageDepth depth_mode = state.is_depth_only_drawing ?
                                                     OB_EMPTY_IMAGE_DEPTH_DEFAULT :
                                                     ob->empty_image_depth;
      PassMain::Sub &pass = create_subpass(state, *ob, use_alpha_blend, mat, res);
      pass.bind_texture("img_tx", tex);
      pass.push_constant("img_premultiplied", use_alpha_premult);
      pass.push_constant("img_alpha_blend", use_alpha_blend);
      pass.push_constant("is_camera_background", false);
      pass.push_constant("depth_set", depth_mode != OB_EMPTY_IMAGE_DEPTH_DEFAULT);
      pass.push_constant("ucolor", float4(ob->color));
      ResourceHandleRange res_handle = manager.resource_handle(mat);
      pass.draw(res.shapes.quad_solid.get(), res_handle, select_id.get());
    }
  }

  PassMain::Sub &create_subpass(const State &state,
                                const Object &ob,
                                const bool use_alpha_blend,
                                const float4x4 &mat,
                                Resources &res)
  {
    const bool in_front = state.use_in_front && (ob.dtx & OB_DRAW_IN_FRONT);
    if (in_front) {
      return create_subpass(state, mat, res, images_front_ps_, true);
    }
    const eObject_EmptyImageDepth depth_mode = state.is_depth_only_drawing ?
                                                   OB_EMPTY_IMAGE_DEPTH_DEFAULT :
                                                   ob.empty_image_depth;
    switch (depth_mode) {
      case OB_EMPTY_IMAGE_DEPTH_BACK:
        return create_subpass(state, mat, res, images_back_ps_, false);
      case OB_EMPTY_IMAGE_DEPTH_FRONT:
        return create_subpass(state, mat, res, images_front_ps_, true);
      case OB_EMPTY_IMAGE_DEPTH_DEFAULT:
      default:
        return use_alpha_blend ? create_subpass(state, mat, res, images_blend_ps_, true) :
                                 images_ps_;
    }
  }

  PassMain::Sub &create_subpass(const State &state,
                                const float4x4 &mat,
                                Resources &res,
                                PassSortable &parent,
                                bool depth_bias)
  {
    const float3 tmp = state.camera_position - mat.location();
    const float z = -math::dot(state.camera_forward, tmp);
    PassMain::Sub &sub = parent.sub("Sub", z);
    if (depth_bias) {
      sub.shader_set(res.shaders->image_plane_depth_bias.get());
      sub.push_constant("depth_bias_winmat", &depth_bias_winmat_);
    }
    else {
      sub.shader_set(res.shaders->image_plane.get());
    }
    sub.bind_ubo(OVERLAY_GLOBALS_SLOT, &res.globals_buf);
    sub.bind_ubo(DRW_CLIPPING_UBO_SLOT, &res.clip_planes_buf);
    return sub;
  };

  static void calc_image_aspect(blender::Image *ima, const int2 &size, float2 &r_image_aspect)
  {
    /* if no image, make it a 1x1 empty square, honor scale & offset */
    const float2 ima_dim = ima ? float2(size.x, size.y) : float2(1.0f);

    /* Get the image aspect even if the buffer is invalid */
    float2 sca(1.0f);
    if (ima) {
      if (ima->aspx > ima->aspy) {
        sca.y = ima->aspy / ima->aspx;
      }
      else if (ima->aspx < ima->aspy) {
        sca.x = ima->aspx / ima->aspy;
      }
    }

    const float2 scale_inv(ima_dim.x * sca.x, ima_dim.y * sca.y);
    r_image_aspect = (scale_inv.x > scale_inv.y) ? float2(1.0f, scale_inv.y / scale_inv.x) :
                                                   float2(scale_inv.x / scale_inv.y, 1.0f);
  }
};

}  // namespace blender::draw::overlay
