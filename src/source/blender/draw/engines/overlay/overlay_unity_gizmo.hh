/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup overlay
 */

#pragma once

#include <algorithm>
#include <utility>

#include "overlay_base.hh"

namespace blender::draw::overlay {

static inline bool is_gizmo_object_selected(const ObjectRef &ob_ref, const State &state)
{
  return ((ob_ref.object->base_flag & BASE_SELECTED) != 0) ||
         ob_ref.is_active(state.object_active);
}

/**
 * Unity-style 2D camera-facing billboard gizmo icons for scene objects
 * (Lights, Decal Projectors, Cameras, Light Probes, Speakers, Force Fields).
 */
class UnityGizmos : Overlay {
 private:
  struct PendingItem {
    UnityGizmoInstanceData data;
    select::ID select_id;
    float view_z = 0.0f;
  };

  Vector<PendingItem> pending_;
  StorageVectorBuffer<UnityGizmoInstanceData> data_buf_ = {"unity_gizmo_data_buf"};
  select::SelectBuf select_buf_;
  PassSimple ps_ = {"UnityGizmos"};

 public:
  UnityGizmos(const SelectionType selection_type) : select_buf_(selection_type) {}

  void begin_sync(Resources & /*res*/, const State &state) final
  {
    enabled_ = state.is_space_v3d() && state.show_extras();
    pending_.clear();
    data_buf_.clear();
    select_buf_.select_clear();
  }

  void append_object(const ObjectRef &ob_ref,
                     Resources &res,
                     const State &state,
                     const float3 &world_pos,
                     const UnityGizmoIcon icon,
                     const select::ID select_id,
                     const float size_px = 40.0f)
  {
    if (!enabled_) {
      return;
    }
    const bool is_sel = is_gizmo_object_selected(ob_ref, state);
    float3 tint_rgb(0.98f, 0.98f, 0.98f);
    if (is_sel) {
      const float3 sel_col = res.object_wire_color(ob_ref, state).xyz();
      tint_rgb = math::interpolate(sel_col, float3(1.0f), 0.15f);
    }

    UnityGizmoInstanceData inst{};
    inst.pos_and_size = float4(world_pos, size_px * U.pixelsize);
    inst.color_and_icon = float4(tint_rgb, float(uint32_t(icon)));
    inst.rim_color = float4(0.0f);
    pending_.append({inst, select_id, 0.0f});
  }

  void append_light(const ObjectRef &ob_ref,
                    Resources &res,
                    const State &state,
                    const float3 &world_pos,
                    const UnityGizmoIcon icon,
                    const float3 &raw_light_rgb,
                    const select::ID select_id,
                    const float size_px = 42.0f)
  {
    if (!enabled_) {
      return;
    }
    float3 lcol = math::max(raw_light_rgb, float3(0.0f));
    const float max_c = math::reduce_max(lcol);
    if (max_c > 1.0f) {
      lcol /= max_c;
    }
    else if (max_c < 0.15f) {
      const float3 unit_hue = (max_c > 1e-4f) ? (lcol / max_c) : float3(1.0f);
      lcol = math::interpolate(float3(0.24f), unit_hue * 0.24f, max_c / 0.15f);
    }

    const bool is_sel = is_gizmo_object_selected(ob_ref, state);
    const float4 rim = is_sel ? float4(res.object_wire_color(ob_ref, state).xyz(), 1.0f) :
                                float4(0.0f);

    UnityGizmoInstanceData inst{};
    inst.pos_and_size = float4(world_pos, size_px * U.pixelsize);
    inst.color_and_icon = float4(lcol, float(uint32_t(icon)));
    inst.rim_color = rim;
    pending_.append({inst, select_id, 0.0f});
  }

  void end_sync(Resources &res, const State &state) final
  {
    if (!enabled_) {
      return;
    }

    ps_.init();
    Texture &gizmo_tx = Resources::shared_unity_gizmo_tx();
    if (pending_.is_empty() || !gizmo_tx.is_valid()) {
      return;
    }

    /* Painter's-order back-to-front sort along view axis (camera_forward points toward camera). */
    if (pending_.size() > 1 && !res.is_selection()) {
      const float3 cam_pos = state.camera_position;
      const float3 cam_z = state.camera_forward;
      for (PendingItem &it : pending_) {
        it.view_z = math::dot(cam_z, it.data.pos_and_size.xyz() - cam_pos);
      }
      std::stable_sort(pending_.begin(),
                       pending_.end(),
                       [](const PendingItem &a, const PendingItem &b) {
                         return a.view_z < b.view_z;
                       });
    }

    for (const PendingItem &it : pending_) {
      select_buf_.select_append(it.select_id);
      data_buf_.append(it.data);
    }

    const DRWState draw_state = res.is_selection() ?
                                    (DRW_STATE_DEPTH_LESS_EQUAL) :
                                    (DRW_STATE_WRITE_COLOR | DRW_STATE_DEPTH_LESS_EQUAL |
                                     DRW_STATE_BLEND_ALPHA_PREMUL);
    ps_.state_set(draw_state, state.clipping_plane_count);
    ps_.shader_set(res.shaders->unity_gizmo.get());
    ps_.bind_ubo(OVERLAY_GLOBALS_SLOT, &res.globals_buf);
    ps_.bind_ubo(DRW_CLIPPING_UBO_SLOT, &res.clip_planes_buf);
    res.select_bind(ps_);
    select_buf_.select_bind(ps_);
    data_buf_.push_update();
    ps_.bind_ssbo("data_buf", &data_buf_);

    const GPUSamplerState sampler = {GPU_SAMPLER_FILTERING_LINEAR | GPU_SAMPLER_FILTERING_MIPMAP,
                                     GPU_SAMPLER_EXTEND_MODE_EXTEND,
                                     GPU_SAMPLER_EXTEND_MODE_EXTEND};
    ps_.bind_texture("gizmo_tx", &Resources::shared_unity_gizmo_tx(), sampler);
    ps_.draw_procedural(GPU_PRIM_TRIS, uint(data_buf_.size()), 6);
  }

  void draw_line(Framebuffer &framebuffer, Manager &manager, View &view) final
  {
    if (!enabled_ || data_buf_.is_empty()) {
      return;
    }

    GPU_framebuffer_bind(framebuffer);
    manager.submit(ps_, view);
  }
};

}  // namespace blender::draw::overlay
