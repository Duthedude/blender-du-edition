/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 */

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "BKE_idprop.hh"
#include "BKE_light.h"
#include "BKE_world_pbs_sun_tint.hh"
#include "DNA_light_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"
#include "DNA_world_types.h"

#include "DEG_depsgraph_query.hh"

#include "GPU_debug.hh"
#include "GPU_state.hh"
#include "GPU_texture.hh"

#include "eevee_instance.hh"
#include "eevee_perf_volumetric.hh"

namespace blender::eevee {

namespace {

static const IDProperty *idp_find_group(const ID *id, const char *group_name)
{
  if (id == nullptr) {
    return nullptr;
  }
  const ID *orig = DEG_get_original(const_cast<ID *>(id));
  const ID *src = orig ? orig : id;
  if (const IDProperty *root = IDP_GetProperties(const_cast<ID *>(src))) {
    if (const IDProperty *g = IDP_GetPropertyFromGroup_null(root, group_name)) {
      if (g->type == IDP_GROUP) {
        return g;
      }
    }
  }
  if (const IDProperty *sys = IDP_ID_system_properties_get(const_cast<ID *>(src))) {
    if (const IDProperty *g = IDP_GetPropertyFromGroup_null(sys, group_name)) {
      if (g->type == IDP_GROUP) {
        return g;
      }
    }
  }
  return nullptr;
}

static bool idp_read_bool(const IDProperty *g, const char *name, bool fb)
{
  const IDProperty *p = g ? IDP_GetPropertyFromGroup_null(g, name) : nullptr;
  if (!p) {
    return fb;
  }
  if (p->type == IDP_BOOLEAN) {
    return IDP_bool_get(p) != 0;
  }
  if (p->type == IDP_INT) {
    return IDP_int_get(p) != 0;
  }
  return fb;
}

static int idp_read_int(const IDProperty *g, const char *name, int fb)
{
  const IDProperty *p = g ? IDP_GetPropertyFromGroup_null(g, name) : nullptr;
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
}

static float idp_read_float(const IDProperty *g, const char *name, float fb)
{
  const IDProperty *p = g ? IDP_GetPropertyFromGroup_null(g, name) : nullptr;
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
}

static float3 idp_read_vec3(const IDProperty *g, const char *name, float3 fb)
{
  const IDProperty *p = g ? IDP_GetPropertyFromGroup_null(g, name) : nullptr;
  if (!p || p->type != IDP_ARRAY || p->len < 3) {
    return fb;
  }
  if (p->subtype == IDP_FLOAT) {
    const float *a = static_cast<const float *>(p->data.pointer);
    return float3(a[0], a[1], a[2]);
  }
  if (p->subtype == IDP_DOUBLE) {
    const double *a = static_cast<const double *>(p->data.pointer);
    return float3(float(a[0]), float(a[1]), float(a[2]));
  }
  return fb;
}

static float2 idp_read_vec2(const IDProperty *g, const char *name, float2 fb)
{
  const IDProperty *p = g ? IDP_GetPropertyFromGroup_null(g, name) : nullptr;
  if (!p || p->type != IDP_ARRAY || p->len < 2) {
    return fb;
  }
  if (p->subtype == IDP_FLOAT) {
    const float *a = static_cast<const float *>(p->data.pointer);
    return float2(a[0], a[1]);
  }
  if (p->subtype == IDP_DOUBLE) {
    const double *a = static_cast<const double *>(p->data.pointer);
    return float2(float(a[0]), float(a[1]));
  }
  return fb;
}

static float uint_bits_as_float(uint32_t u)
{
  float f = 0.0f;
  std::memcpy(&f, &u, sizeof(float));
  return f;
}

}  // namespace

void PerfVolumetricModule::query_light_volumetric_bounds(const blender::Light *la,
                                                         float &r_min_range,
                                                         float &r_min_spot_tan)
{
  r_min_range = 0.0f;
  r_min_spot_tan = 0.0f;
  if (la == nullptr || la->type == LA_SUN) {
    return;
  }
  const IDProperty *pv = idp_find_group(&la->id, "perf_volumetric");
  if (!pv || !idp_read_bool(pv, "enabled", false)) {
    return;
  }
  if (idp_read_float(pv, "intensity", 1.0f) <= 1e-4f) {
    return;
  }
  const float raw_power = BKE_light_power(*la);
  if (idp_read_bool(pv, "use_light_intensity", true) && raw_power <= 1e-5f) {
    return;
  }
  const float fade_dist = math::max(0.0f, idp_read_float(pv, "fade_distance", 0.0f));
  const float auto_range = (la->mode & LA_CUSTOM_ATTENUATION) ?
                               math::max(0.5f, la->att_dist) :
                               math::clamp(
                                   std::sqrt(math::max(raw_power, 0.1f)) * 3.5f, 4.0f, 250.0f);
  r_min_range = (fade_dist > 0.0f) ? fade_dist : auto_range;

  if (la->type == LA_SPOT) {
    const int spot_shape = math::clamp(idp_read_int(pv, "spot_shape", PV_SPOT_CONE), 0, 2);
    if (spot_shape == PV_SPOT_BOX) {
      /* Box beam extends laterally right from z=0 -> allocate 5 shadow cubefaces & skip cone cull. */
      r_min_spot_tan = 11.0f;
    }
    else if (spot_shape == PV_SPOT_PYRAMID) {
      const float half_outer = math::clamp(la->spotsize * 0.5f, 0.01f, 1.55f);
      const float aspect = math::clamp(idp_read_float(pv, "pyramid_aspect", 1.0f), 0.1f, 10.0f);
      const float max_axis = math::max(aspect, 1.0f / aspect);
      r_min_spot_tan = std::tan(half_outer) * 1.45f * max_axis;
    }
  }
}

void PerfVolumetricModule::init()
{
  enabled_ = false;
  needs_shadow_tagging_ = false;
  light_count_ = 0;
  fog_count_ = 0;

  if (inst_.is_light_bake || inst_.depsgraph == nullptr) {
    return;
  }

  /* Quick pre-scan so Instance::init knows whether to request PERF_VOLUMETRIC_SHADERS. */
  const int hide_flag = inst_.is_viewport() ? OB_HIDE_VIEWPORT : OB_HIDE_RENDER;
  DEGObjectIterSettings iter_settings = {};
  iter_settings.depsgraph = inst_.depsgraph;
  iter_settings.flags = DEG_OBJECT_ITER_FOR_RENDER_ENGINE_FLAGS;
  DEG_OBJECT_ITER_BEGIN (&iter_settings, ob)
  {
    if (ob == nullptr || (ob->visibility_flag & hide_flag) != 0) {
      continue;
    }
    if (ob->type == OB_LAMP && ob->data != nullptr) {
      const blender::Light *la = id_cast<const blender::Light *>(ob->data);
      const IDProperty *pv = idp_find_group(&la->id, "perf_volumetric");
      if (pv && idp_read_bool(pv, "enabled", false) &&
          idp_read_float(pv, "intensity", 1.0f) > 1e-4f)
      {
        enabled_ = true;
        if ((la->mode & LA_SHADOW) != 0 && idp_read_bool(pv, "use_shadows", true) &&
            idp_read_float(pv, "shadow_dimmer", 1.0f) > 1e-3f)
        {
          needs_shadow_tagging_ = true;
        }
      }
    }
    else if (ob->type == OB_EMPTY && ob->empty_drawtype == OB_EMPTY_LOCAL_FOG) {
      const IDProperty *lvf = idp_find_group(&ob->id, "local_volumetric_fog");
      if (!lvf || idp_read_float(lvf, "density", 0.18f) > 1e-4f) {
        enabled_ = true;
        if (!lvf || (idp_read_bool(lvf, "receive_shadows", true) &&
                     idp_read_float(lvf, "shadow_dimmer", 0.85f) > 1e-3f))
        {
          needs_shadow_tagging_ = true;
        }
      }
    }
  }
  DEG_OBJECT_ITER_END;
}

void PerfVolumetricModule::begin_sync()
{
  /* State already pre-scanned in init(); re-verify in case of viewportdepsgraph updates. */
  if (inst_.is_light_bake) {
    enabled_ = false;
    needs_shadow_tagging_ = false;
  }
}

void PerfVolumetricModule::end_sync()
{
  light_count_ = 0;
  fog_count_ = 0;

  this->data_ = PerfVolumetricData{};
  this->data_.sun_meta = int4(0, -1, 0, 0);

  if (!enabled_ || inst_.is_light_bake || inst_.depsgraph == nullptr) {
    enabled_ = false;
    needs_shadow_tagging_ = false;
    return;
  }

  const float3 cam_pos = inst_.camera.data_get().viewinv.location();
  const int hide_flag = inst_.is_viewport() ? OB_HIDE_VIEWPORT : OB_HIDE_RENDER;
  const bool global_shadows = (inst_.scene->eevee.flag & SCE_EEVEE_SHADOW_ENABLED) != 0;

  struct FogCandidate {
    float dist_sq;
    float4 vecs[8];
  };
  std::vector<FogCandidate> fog_list;

  float best_sun_power = 0.0f;
  float3 best_sun_dir(0.0f, 0.0f, 1.0f);
  float3 best_sun_col(0.0f);
  uint32_t best_sun_res_id = 0xFFFFFFFFu;
  bool best_sun_shadow = false;

  DEGObjectIterSettings iter_settings = {};
  iter_settings.depsgraph = inst_.depsgraph;
  iter_settings.flags = DEG_OBJECT_ITER_FOR_RENDER_ENGINE_FLAGS;
  DEG_OBJECT_ITER_BEGIN (&iter_settings, ob)
  {
    if (ob == nullptr || (ob->visibility_flag & hide_flag) != 0) {
      continue;
    }

    if (ob->type == OB_LAMP && ob->data != nullptr) {
      const blender::Light *la = id_cast<const blender::Light *>(ob->data);
      const float raw_power = BKE_light_power(*la);
      const float4x4 &ob_mat = ob->object_to_world();
      const float3 pos_ws = ob_mat.location();

      float3 axis_x = math::normalize(ob_mat.x.xyz());
      float3 axis_y = math::normalize(ob_mat.y.xyz());
      float3 axis_z = math::normalize(ob_mat.z.xyz());
      if (math::length_squared(axis_z) < 1e-8f) {
        axis_z = float3(0.0f, 0.0f, 1.0f);
      }
      /* Blender lights emit along local -Z; +Z points toward the source. */
      const float3 beam_dir = -axis_z;

      float3 col = BKE_light_color(*la);
      if (la->type == LA_SUN && inst_.scene != nullptr && inst_.scene->world != nullptr) {
        float tint[3] = {1.0f, 1.0f, 1.0f};
        BKE_world_pbs_eval_sun_tint(inst_.scene->world->visual_env, axis_z.z, tint);
        col = float3(col.x * tint[0], col.y * tint[1], col.z * tint[2]);
      }

      uint32_t res_id = 0xFFFFFFFFu;
      inst_.lights.find_light_resource_id(ob, res_id);

      /* Track brightest active LA_SUN for Local Volumetric Fog sun scattering. */
      if (la->type == LA_SUN && raw_power > best_sun_power) {
        best_sun_power = raw_power;
        best_sun_dir = axis_z; /* direction TO sun */
        best_sun_col = col;
        best_sun_res_id = res_id;
        best_sun_shadow = global_shadows && ((la->mode & LA_SHADOW) != 0) &&
                          (res_id != 0xFFFFFFFFu);
      }

      /* Check per-light Performance Volumetric Light settings. */
      const IDProperty *pv = idp_find_group(&la->id, "perf_volumetric");
      if (!pv || !idp_read_bool(pv, "enabled", false) || light_count_ >= PV_MAX_LIGHTS) {
        continue;
      }

      const float user_int = math::max(0.0f, idp_read_float(pv, "intensity", 1.0f));
      if (user_int <= 1e-4f) {
        continue;
      }
      const bool use_light_int = idp_read_bool(pv, "use_light_intensity", true);
      if (use_light_int && raw_power <= 1e-5f) {
        continue;
      }

      const float fade_dist = math::max(0.0f, idp_read_float(pv, "fade_distance", 0.0f));
      const int samp_mode = idp_read_int(pv, "sampling_mode", 0); /* 0=Multi, 1=Stochastic 1-Ray */
      const int samples = (samp_mode == 1) ? 1 :
                                             math::clamp(idp_read_int(pv, "samples", 24), 8, 64);
      const float anisotropy = math::clamp(idp_read_float(pv, "anisotropy", 0.5f), -0.9f, 0.9f);
      const float depth_soft = math::clamp(idp_read_float(pv, "depth_softness", 0.15f), 0.0f, 5.0f);
      const float noise_str = math::clamp(idp_read_float(pv, "noise_strength", 0.35f), 0.0f, 1.0f);
      const float noise_scl = math::max(0.02f, idp_read_float(pv, "noise_scale", 1.0f));
      const float noise_spd = math::max(0.0f, idp_read_float(pv, "noise_speed", 0.5f));
      const bool use_shad = global_shadows && ((la->mode & LA_SHADOW) != 0) &&
                            idp_read_bool(pv, "use_shadows", true) && (res_id != 0xFFFFFFFFu);
      const float shad_dim = math::clamp(idp_read_float(pv, "shadow_dimmer", 1.0f), 0.0f, 1.0f);

      /* Auto physical range when fade_distance == 0. */
      float auto_range = (la->mode & LA_CUSTOM_ATTENUATION) ?
                             math::max(0.5f, la->att_dist) :
                             math::clamp(std::sqrt(math::max(raw_power, 0.1f)) * 3.5f, 4.0f, 250.0f);

      int pv_type = PV_LIGHT_POINT;
      int spot_shape = PV_SPOT_CONE;
      float range = (fade_dist > 0.0f) ? fade_dist : auto_range;
      float param_a = 0.0f;
      float param_b = 0.0f;
      float half_h0 = 0.5f;
      float3 right_scaled = axis_x;
      float3 up_scaled = axis_y;

      float total_int = user_int;
      if (la->type == LA_SUN) {
        pv_type = PV_LIGHT_SUN;
        range = (fade_dist > 0.0f) ? fade_dist : 150.0f;
        total_int *= use_light_int ? (raw_power * 0.25f) : 0.75f;
      }
      else {
        /* Default 10W Blender punctual/area light -> ~1.0 base volumetric scale. */
        total_int *= use_light_int ? (raw_power * 0.12f) : 1.5f;
      }

      if (la->type == LA_LOCAL) {
        pv_type = PV_LIGHT_POINT;
      }
      else if (la->type == LA_SPOT) {
        pv_type = PV_LIGHT_SPOT;
        spot_shape = math::clamp(idp_read_int(pv, "spot_shape", PV_SPOT_CONE), 0, 2);
        const float half_outer = math::clamp(la->spotsize * 0.5f, 0.01f, 1.55f);
        const float cos_outer = std::cos(half_outer);
        const float inner_ang = half_outer * (1.0f - math::clamp(la->spotblend, 0.0f, 0.999f));
        const float cos_inner = std::cos(inner_ang);
        param_a = cos_outer;
        param_b = math::max(cos_inner, cos_outer + 1e-4f);

        if (spot_shape == PV_SPOT_BOX) {
          const float2 bsz = idp_read_vec2(pv, "box_size", float2(2.0f, 2.0f));
          const float3 ob_scl = math::max(math::abs(math::to_scale(ob_mat)), float3(1e-3f));
          const float w = math::max(0.05f, bsz.x * ob_scl.x);
          const float h = math::max(0.05f, bsz.y * ob_scl.y);
          right_scaled = axis_x * (2.0f / w);
          up_scaled = axis_y * (2.0f / h);
        }
        else if (spot_shape == PV_SPOT_PYRAMID) {
          const float tan_half = std::tan(half_outer);
          const float aspect = math::clamp(idp_read_float(pv, "pyramid_aspect", 1.0f), 0.1f, 10.0f);
          float fw = 2.0f * tan_half;
          float fh = 2.0f * tan_half;
          if (aspect >= 1.0f) {
            fw *= aspect;
          }
          else {
            fh /= aspect;
          }
          right_scaled = axis_x * (2.0f / math::max(fw, 1e-3f));
          up_scaled = axis_y * (2.0f / math::max(fh, 1e-3f));
        }
        else {
          const float sin_outer = std::sqrt(math::max(1e-5f, 1.0f - cos_outer * cos_outer));
          const float cot_outer = cos_outer / sin_outer;
          right_scaled = axis_x * cot_outer;
          up_scaled = axis_y * cot_outer;
        }
      }
      else if (la->type == LA_AREA) {
        const bool is_ell = ELEM(la->area_shape, LA_AREA_DISK, LA_AREA_ELLIPSE);
        pv_type = is_ell ? PV_LIGHT_AREA_ELLIPSE : PV_LIGHT_AREA_RECT;
        const float3 ob_scl = math::max(math::abs(math::to_scale(ob_mat)), float3(1e-3f));
        const float sx = math::max(0.02f, la->area_size * ob_scl.x);
        const float sy_raw = ELEM(la->area_shape, LA_AREA_RECT, LA_AREA_ELLIPSE) ? la->area_sizey :
                                                                                   la->area_size;
        const float sy = math::max(0.02f, sy_raw * ob_scl.y);
        const float spread_clamped = math::clamp(la->area_spread, 0.01f, 2.967f); /* up to ~170 deg */
        param_a = std::tan(spread_clamped * 0.5f); /* tan_half_spread */
        param_b = sx * 0.5f;                       /* half_w0 */
        half_h0 = sy * 0.5f;                       /* half_h0 */
        right_scaled = axis_x;
        up_scaled = axis_y;
      }

      const int b = light_count_ * PV_VECS_PER_LIGHT;
      this->data_.light_params[b + 0] = float4(pos_ws, range);
      this->data_.light_params[b + 1] = float4(beam_dir, total_int);
      this->data_.light_params[b + 2] = float4(col, float(pv_type));
      this->data_.light_params[b + 3] = float4(param_a, param_b, anisotropy, depth_soft);
      this->data_.light_params[b + 4] = float4(noise_str, noise_scl, noise_spd, float(samples));
      this->data_.light_params[b + 5] = float4(
          fade_dist, shad_dim, use_shad ? 1.0f : 0.0f, uint_bits_as_float(res_id));
      this->data_.light_params[b + 6] = float4(right_scaled, float(spot_shape));
      this->data_.light_params[b + 7] = float4(up_scaled, half_h0);
      light_count_++;
    }
    else if (ob->type == OB_EMPTY && ob->empty_drawtype == OB_EMPTY_LOCAL_FOG) {
      const IDProperty *lvf = idp_find_group(&ob->id, "local_volumetric_fog");
      const float density = math::max(0.0f, idp_read_float(lvf, "density", 0.18f));
      if (density <= 1e-4f) {
        continue;
      }
      const float4x4 &ob_mat = ob->object_to_world();
      const float3 center = ob_mat.location();
      const float3 ob_scl = math::max(math::abs(math::to_scale(ob_mat)), float3(1e-4f));
      const float3 prop_sz = idp_read_vec3(lvf, "size", float3(10.0f, 10.0f, 4.0f));
      const float3 half_sz = math::max(prop_sz * 0.5f * ob_scl, float3(0.05f));

      const float3 rx = math::normalize(ob_mat.x.xyz());
      const float3 fy = math::normalize(ob_mat.y.xyz());
      const float3 uz = math::normalize(ob_mat.z.xyz());

      const int shape = math::clamp(idp_read_int(lvf, "shape", PV_FOG_BOX), 0, 1);
      const float3 albedo = math::clamp(
          idp_read_vec3(lvf, "albedo", float3(0.75f, 0.80f, 0.86f)), float3(0.0f), float3(1.0f));
      const float blend_d = math::max(0.0f, idp_read_float(lvf, "blend_distance", 1.5f));
      const float h_fall = math::clamp(idp_read_float(lvf, "height_falloff", 0.25f), 0.0f, 1.0f);
      const float d_soft = math::clamp(idp_read_float(lvf, "depth_softness", 0.60f), 0.05f, 5.0f);
      const float amb_int = math::max(0.0f, idp_read_float(lvf, "ambient_intensity", 0.35f));
      const float n_str = math::clamp(idp_read_float(lvf, "noise_strength", 0.45f), 0.0f, 1.0f);
      const float n_scl = math::max(0.02f, idp_read_float(lvf, "noise_scale", 0.25f));
      const float n_spd = math::max(0.0f, idp_read_float(lvf, "noise_speed", 0.35f));
      const int samples = math::clamp(idp_read_int(lvf, "sample_count", 16), 4, 64);

      const bool recv_sun = idp_read_bool(lvf, "receive_sun_light", true);
      const float sun_int = recv_sun ? math::max(0.0f, idp_read_float(lvf, "sun_intensity", 1.0f)) :
                                       0.0f;
      const bool recv_loc = idp_read_bool(lvf, "receive_local_lights", true);
      const float loc_int = recv_loc ?
                                math::max(0.0f, idp_read_float(lvf, "local_light_intensity", 1.0f)) :
                                0.0f;
      const float aniso = math::clamp(idp_read_float(lvf, "anisotropy", 0.55f), -0.9f, 0.9f);
      const bool recv_sh = global_shadows && idp_read_bool(lvf, "receive_shadows", true);
      const float sh_dim = recv_sh ?
                               math::clamp(idp_read_float(lvf, "shadow_dimmer", 0.85f), 0.0f, 1.0f) :
                               0.0f;

      FogCandidate fc{};
      fc.dist_sq = math::distance_squared(center, cam_pos);
      fc.vecs[0] = float4(center, float(shape));
      fc.vecs[1] = float4(rx, half_sz.x);
      fc.vecs[2] = float4(fy, half_sz.y);
      fc.vecs[3] = float4(uz, half_sz.z);
      fc.vecs[4] = float4(albedo, density);
      fc.vecs[5] = float4(blend_d, h_fall, d_soft, amb_int);
      fc.vecs[6] = float4(n_str, n_scl, n_spd, float(samples));
      fc.vecs[7] = float4(sun_int, aniso, sh_dim, loc_int);
      fog_list.push_back(fc);
    }
  }
  DEG_OBJECT_ITER_END;

  /* Sort Local Volumetric Fogs front-to-back from camera so Beer-Lambert transmittance
   * accumulates in exact ray order `inscatter += T * fog.rgb; T *= fog.a;`. */
  std::sort(fog_list.begin(), fog_list.end(), [](const FogCandidate &a, const FogCandidate &b) {
    return a.dist_sq < b.dist_sq;
  });
  fog_count_ = std::min<int>(int(fog_list.size()), PV_MAX_FOGS);
  for (int i = 0; i < fog_count_; i++) {
    const int b = i * PV_VECS_PER_FOG;
    for (int k = 0; k < 8; k++) {
      data_.fog_params[b + k] = fog_list[i].vecs[k];
    }
  }

  if (best_sun_power > 1e-5f) {
    data_.sun_meta = int4(1, int(best_sun_res_id), best_sun_shadow ? 1 : 0, 0);
    data_.sun_dir = float4(best_sun_dir, 0.0f);
    data_.sun_color = float4(best_sun_col * math::clamp(best_sun_power, 0.01f, 30.0f), 0.0f);
  }

  if (light_count_ == 0 && fog_count_ == 0) {
    enabled_ = false;
    needs_shadow_tagging_ = false;
    return;
  }

  const Scene *scene = inst_.scene;
  const float fps = math::max(
      float(scene->r.frs_sec) / math::max(float(scene->r.frs_sec_base), 1e-4f), 1.0f);
  const float time_sec = float(scene->r.cfra + scene->r.subframe) / fps;
  const int frame_idx = int(inst_.sampling.sample_index()) + int(scene->r.cfra) * 131;

  data_.counts = int4(light_count_, fog_count_, frame_idx, 1);
  data_.screen_time = float4(1.0f, time_sec, 1.0f, 1.0f);
  data_.push_update();

  const GPUSamplerState nearest = GPUSamplerState::default_sampler();

  resolve_ps_.init();
  resolve_ps_.shader_set(inst_.shaders.static_shader_get(PERF_VOLUMETRIC_RESOLVE));
  resolve_ps_.bind_ubo("pv", &data_);
  resolve_ps_.bind_resources(inst_.uniform_data);
  resolve_ps_.bind_resources(inst_.lights);
  resolve_ps_.bind_resources(inst_.shadows);
  resolve_ps_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest);
  resolve_ps_.bind_image("out_half_img", &half_tx_);
  resolve_ps_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH |
                      GPU_BARRIER_SHADER_STORAGE);
  resolve_ps_.dispatch(&half_dispatch_size_);
  resolve_ps_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);

  composite_ps_.init();
  composite_ps_.shader_set(inst_.shaders.static_shader_get(PERF_VOLUMETRIC_COMPOSITE));
  composite_ps_.bind_ubo("pv", &data_);
  composite_ps_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest);
  composite_ps_.bind_texture("half_tx", &half_tx_, nearest);
  composite_ps_.bind_image("color_img", &inst_.render_buffers.combined_tx);
  composite_ps_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
  composite_ps_.dispatch(&dispatch_size_);
  composite_ps_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
}

void PerfVolumetricModule::set_view(View & /*view*/, int2 extent)
{
  if (!enabled_) {
    tag_dispatch_size_ = int3(0, 0, 0);
    return;
  }
  const Scene *scene = inst_.scene;
  const float fps = math::max(
      float(scene->r.frs_sec) / math::max(float(scene->r.frs_sec_base), 1e-4f), 1.0f);
  const float time_sec = float(scene->r.cfra + scene->r.subframe) / fps;
  const int frame_idx = int(inst_.sampling.sample_index()) + int(scene->r.cfra) * 131;

  const int2 tag_tiles = math::divide_ceil(extent, int2(PERF_VOLUMETRIC_TAG_TILE_SIZE));
  tag_dispatch_size_ = int3(
      math::divide_ceil(tag_tiles, int2(PERF_VOLUMETRIC_GROUP_SIZE)), 1);

  data_.counts = int4(light_count_, fog_count_, frame_idx, extent.x);
  data_.screen_time = float4(float(extent.y), time_sec, float(tag_tiles.x), float(tag_tiles.y));
  data_.push_update();
}

void PerfVolumetricModule::render(View &view, int2 extent)
{
  if (!enabled_ || (light_count_ == 0 && fog_count_ == 0)) {
    return;
  }

  set_view(view, extent);
  const int2 half_extent = math::max(math::divide_ceil(extent, int2(2)), int2(1));
  half_dispatch_size_ = int3(math::divide_ceil(half_extent, int2(PERF_VOLUMETRIC_GROUP_SIZE)), 1);
  dispatch_size_ = int3(math::divide_ceil(extent, int2(PERF_VOLUMETRIC_GROUP_SIZE)), 1);

  GPU_debug_group_begin("PerfVolumetric");
  half_tx_.acquire_2d(half_extent,
                      RenderBuffers::color_format,
                      GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE);
  inst_.manager->submit(resolve_ps_, view);
  inst_.manager->submit(composite_ps_, view);
  half_tx_.release();
  GPU_debug_group_end();
}

}  // namespace blender::eevee
