/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup draw
 *
 * Host side loader & C-API bridge for the hot-reloadable du_core_fx.dll.
 * Copies du_core_fx.dll into a shadow cache before LoadLibraryW so builds never hit file locks.
 */

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

#include "BKE_appdir.hh"
#include "BKE_collection.hh"
#include "BKE_decal_projector.hh"
#include "BKE_idprop.hh"
#include "BKE_image.hh"
#include "BKE_image_gpu.hh"
#include "BKE_light.h"
#include "BKE_object.hh"
#include "BKE_world_pbs_sun_tint.hh"

#include "BLI_listbase.hh"
#include "BLI_serialize.hh"

#include "DEG_depsgraph_query.hh"

#include "DNA_ID.h"
#include "DNA_collection_types.h"
#include "DNA_image_types.h"
#include "DNA_light_types.h"
#include "DNA_mesh_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"
#include "DNA_world_types.h"

#include "draw_cache.hh"
#include "draw_cache_impl.hh"

#include "GPU_batch.hh"
#include "GPU_compute.hh"
#include "GPU_debug.hh"
#include "GPU_framebuffer.hh"
#include "GPU_index_buffer.hh"
#include "GPU_shader.hh"
#include "GPU_state.hh"
#include "DRW_post_process.hh"
#include "BLI_math_matrix.hh"
#include "GPU_texture.hh"
#include "GPU_uniform_buffer.hh"
#include "GPU_vertex_buffer.hh"
#include "GPU_vertex_format.hh"

#include "IMB_imbuf.hh"
#include "IMB_imbuf_types.hh"

#include "gpu_shader_create_info.hh"

#include "du_core_fx/du_core_host.hh"

namespace blender::du_core_host {

namespace {

/* -------------------------------------------------------------------- */
/* Static Host Post-Processing Shader Cache                             */
/* -------------------------------------------------------------------- */

class HostPPShaderCache {
  static gpu::StaticShaderCache<HostPPShaderCache> &get_static_cache()
  {
    static gpu::StaticShaderCache<HostPPShaderCache> static_cache;
    return static_cache;
  }

 public:
  static HostPPShaderCache &get()
  {
    return get_static_cache().get();
  }
  static void release()
  {
    get_static_cache().release();
  }

  gpu::StaticShader local_exp_build = {"draw_pp_local_exp_build"};
  gpu::StaticShader local_exp_blur_x = {"draw_pp_local_exp_blur_x"};
  gpu::StaticShader local_exp_blur_y = {"draw_pp_local_exp_blur_y"};
  gpu::StaticShader local_exp_blur_z = {"draw_pp_local_exp_blur_z"};
  gpu::StaticShader local_exp_apply = {"draw_pp_local_exp_apply"};
  gpu::StaticShader bloom_prefilter = {"draw_pp_bloom_prefilter"};
  gpu::StaticShader bloom_blur = {"draw_pp_bloom_blur"};
  gpu::StaticShader bloom_upsample = {"draw_pp_bloom_upsample"};
  gpu::StaticShader lens_flare = {"draw_pp_lens_flare"};
  gpu::StaticShader uber = {"draw_pp_uber"};
  gpu::StaticShader sharpen = {"draw_pp_sharpen"};
  gpu::StaticShader film_grain = {"draw_pp_film_grain"};

  gpu::Shader *lookup(const char *info_name)
  {
    if (!info_name) {
      return nullptr;
    }
    if (STREQ(info_name, "draw_pp_local_exp_build")) {
      return local_exp_build.get();
    }
    if (STREQ(info_name, "draw_pp_local_exp_blur_x")) {
      return local_exp_blur_x.get();
    }
    if (STREQ(info_name, "draw_pp_local_exp_blur_y")) {
      return local_exp_blur_y.get();
    }
    if (STREQ(info_name, "draw_pp_local_exp_blur_z")) {
      return local_exp_blur_z.get();
    }
    if (STREQ(info_name, "draw_pp_local_exp_apply")) {
      return local_exp_apply.get();
    }
    if (STREQ(info_name, "draw_pp_bloom_prefilter")) {
      return bloom_prefilter.get();
    }
    if (STREQ(info_name, "draw_pp_bloom_blur")) {
      return bloom_blur.get();
    }
    if (STREQ(info_name, "draw_pp_bloom_upsample")) {
      return bloom_upsample.get();
    }
    if (STREQ(info_name, "draw_pp_lens_flare")) {
      return lens_flare.get();
    }
    if (STREQ(info_name, "draw_pp_uber")) {
      return uber.get();
    }
    if (STREQ(info_name, "draw_pp_sharpen")) {
      return sharpen.get();
    }
    if (STREQ(info_name, "draw_pp_film_grain")) {
      return film_grain.get();
    }
    return nullptr;
  }
};

/* -------------------------------------------------------------------- */
/* HostAPI Implementations                                              */
/* -------------------------------------------------------------------- */

static const char *host_program_dir_get()
{
  return BKE_appdir_program_dir();
}

static const IDProperty *host_get_id_pp_group_raw(const ID *id)
{
  if (id == nullptr) {
    return nullptr;
  }
  const IDProperty *sys_root = IDP_ID_system_properties_get(const_cast<ID *>(id));
  if (sys_root != nullptr) {
    const IDProperty *pp = IDP_GetPropertyFromGroup_null(sys_root, "post_processing");
    if (pp != nullptr && pp->type == IDP_GROUP) {
      return pp;
    }
  }
  const IDProperty *root = IDP_GetProperties(const_cast<ID *>(id));
  if (root != nullptr) {
    const IDProperty *pp = IDP_GetPropertyFromGroup_null(root, "post_processing");
    if (pp != nullptr && pp->type == IDP_GROUP) {
      return pp;
    }
  }
  return nullptr;
}

static const IDProperty *host_get_id_prop_any(const ID *id, const char *name)
{
  if (id == nullptr) {
    return nullptr;
  }
  const IDProperty *root = IDP_GetProperties(const_cast<ID *>(id));
  if (root != nullptr) {
    if (const IDProperty *p = IDP_GetPropertyFromGroup_null(root, name)) {
      return p;
    }
  }
  const IDProperty *sys_root = IDP_ID_system_properties_get(const_cast<ID *>(id));
  if (sys_root != nullptr) {
    if (const IDProperty *p = IDP_GetPropertyFromGroup_null(sys_root, name)) {
      return p;
    }
  }
  return nullptr;
}

struct ThreadLocalPPBlendState {
  IDProperty *blended = nullptr;
  const Scene *scene_orig = nullptr;
  const Scene *scene_eval = nullptr;

  void clear()
  {
    if (blended != nullptr) {
      IDP_FreeProperty(blended);
      blended = nullptr;
    }
    scene_orig = nullptr;
    scene_eval = nullptr;
  }

  ~ThreadLocalPPBlendState()
  {
    clear();
  }
};

static thread_local ThreadLocalPPBlendState g_tl_pp_blend;

static bool pp_str_starts_with(const char *s, const char *prefix)
{
  const size_t n = strlen(prefix);
  return strncmp(s, prefix, n) == 0;
}

static const char *pp_override_toggle_name(const std::string &ov)
{
  if (ov == "BLOOM") return "use_bloom";
  if (ov == "CHROMATIC_ABERRATION") return "use_chromatic_aberration";
  if (ov == "COLOR_ADJUSTMENTS") return "use_color_adjustments";
  if (ov == "DEPTH_OF_FIELD") return "use_dof";
  if (ov == "FILM_GRAIN") return "use_film_grain";
  if (ov == "LIFT_GAMMA_GAIN") return "use_lift_gamma_gain";
  if (ov == "SCREEN_SPACE_LENS_FLARE") return "use_lens_flare";
  if (ov == "SHADOWS_MIDTONES_HIGHLIGHTS") return "use_smh";
  if (ov == "SHARPENING_TOOLS") return "use_sharpening_tools";
  if (ov == "SPLIT_TONING") return "use_split_toning";
  if (ov == "TONEMAPPING") return "use_tonemapping";
  if (ov == "VIGNETTE") return "use_vignette";
  if (ov == "WHITE_BALANCE") return "use_white_balance";
  if (ov == "EDGE_DETECTION_OUTLINE") return "use_edge_detection";
  if (ov == "PASS_DEBUG") return "use_pass_debug";
  if (ov == "VIRTUAL_GEOMETRY") return "use_virtual_geometry";
  if (ov == "INDIRECT_LIGHTING_CONTROLLER") return "use_indirect_lighting_controller";
  if (ov == "SCREEN_SPACE_AMBIENT_OCCLUSION") return "use_ssao";
  if (ov == "SCREEN_SPACE_BENT_NORMALS") return "use_ssbn";
  if (ov == "SCREEN_SPACE_REFLECTIONS") return "use_ssr";
  if (ov == "RT_SETTINGS") return "use_rt_settings";
  if (ov == "RT_AMBIENT_OCCLUSION") return "use_rtao";
  if (ov == "RT_SHADOWS") return "use_rt_shadows";
  if (ov == "RT_DIRECT_ILLUMINATION") return "use_rtdi";
  if (ov == "RT_REFLECTIONS") return "use_rtr";
  if (ov == "RT_GLOBAL_ILLUMINATION") return "use_rtgi";
  if (ov == "RT_RAY_RECONSTRUCTION") return "use_dlss_rr";
  return nullptr;
}

static bool pp_prop_belongs_to_override(const char *prop_name, const std::string &ov)
{
  if (prop_name == nullptr || prop_name[0] == '\0') {
    return false;
  }
  if (const char *tog = pp_override_toggle_name(ov)) {
    if (STREQ(prop_name, tog)) {
      return true;
    }
  }
  if (ov == "BLOOM") return pp_str_starts_with(prop_name, "bloom_");
  if (ov == "CHROMATIC_ABERRATION") {
    return STREQ(prop_name, "ca_intensity") || STREQ(prop_name, "ca_max_samples") ||
           STREQ(prop_name, "ca_mode");
  }
  if (ov == "COLOR_ADJUSTMENTS") {
    return STREQ(prop_name, "ca_post_exposure") || STREQ(prop_name, "ca_contrast") ||
           STREQ(prop_name, "ca_color_filter") || STREQ(prop_name, "ca_hue_shift") ||
           STREQ(prop_name, "ca_saturation");
  }
  if (ov == "DEPTH_OF_FIELD") return pp_str_starts_with(prop_name, "dof_");
  if (ov == "FILM_GRAIN") return pp_str_starts_with(prop_name, "fg_");
  if (ov == "LIFT_GAMMA_GAIN") return pp_str_starts_with(prop_name, "lgg_");
  if (ov == "SCREEN_SPACE_LENS_FLARE") return pp_str_starts_with(prop_name, "lf_");
  if (ov == "SHADOWS_MIDTONES_HIGHLIGHTS") return pp_str_starts_with(prop_name, "smh_");
  if (ov == "SHARPENING_TOOLS") {
    return STREQ(prop_name, "st_cas_intensity") || STREQ(prop_name, "st_cas_radius") ||
           STREQ(prop_name, "st_enable_lce") || STREQ(prop_name, "st_lce_radius") ||
           STREQ(prop_name, "st_lce_strength") || STREQ(prop_name, "st_resolution_independent");
  }
  if (ov == "SPLIT_TONING") {
    return STREQ(prop_name, "st_balance") || STREQ(prop_name, "st_highlights") ||
           STREQ(prop_name, "st_shadows");
  }
  if (ov == "TONEMAPPING") return pp_str_starts_with(prop_name, "tm_");
  if (ov == "VIGNETTE") return pp_str_starts_with(prop_name, "vig_");
  if (ov == "WHITE_BALANCE") return pp_str_starts_with(prop_name, "wb_");
  if (ov == "EDGE_DETECTION_OUTLINE") return pp_str_starts_with(prop_name, "ed_");
  if (ov == "PASS_DEBUG") return pp_str_starts_with(prop_name, "pd_");
  if (ov == "VIRTUAL_GEOMETRY") return pp_str_starts_with(prop_name, "vg_");
  if (ov == "INDIRECT_LIGHTING_CONTROLLER") return pp_str_starts_with(prop_name, "ilc_");
  if (ov == "SCREEN_SPACE_AMBIENT_OCCLUSION") return pp_str_starts_with(prop_name, "ssao_");
  if (ov == "SCREEN_SPACE_BENT_NORMALS") return pp_str_starts_with(prop_name, "ssbn_");
  if (ov == "SCREEN_SPACE_REFLECTIONS") return pp_str_starts_with(prop_name, "ssr_");
  if (ov == "RT_SETTINGS") return pp_str_starts_with(prop_name, "rt_");
  if (ov == "RT_AMBIENT_OCCLUSION") return pp_str_starts_with(prop_name, "rtao_");
  if (ov == "RT_SHADOWS") return pp_str_starts_with(prop_name, "rts_");
  if (ov == "RT_DIRECT_ILLUMINATION") return pp_str_starts_with(prop_name, "rtdi_");
  if (ov == "RT_REFLECTIONS") return pp_str_starts_with(prop_name, "rtr_");
  if (ov == "RT_GLOBAL_ILLUMINATION") return pp_str_starts_with(prop_name, "rtgi_");
  if (ov == "RT_RAY_RECONSTRUCTION") return pp_str_starts_with(prop_name, "dlss_rr_");

  /* Dynamic Custom Pass overrides: ID is e.g. "CP_MY_FX" or custom pass ID; props start with
   * "cp_<lower>_" (including toggle "cp_<lower>_enabled"). */
  std::string lower_id = ov;
  for (char &c : lower_id) {
    c = char(tolower(static_cast<unsigned char>(c)));
  }
  const std::string pfx1 = "cp_" + lower_id + "_";
  const std::string tog1 = "cp_" + lower_id + "_enabled";
  if (pp_str_starts_with(prop_name, pfx1.c_str()) || STREQ(prop_name, tog1.c_str())) {
    return true;
  }
  return false;
}

static bool pp_prop_is_zero_neutral(const char *prop_name)
{
  return STREQ(prop_name, "bloom_intensity") || STREQ(prop_name, "ca_intensity") ||
         STREQ(prop_name, "ca_post_exposure") || STREQ(prop_name, "ca_contrast") ||
         STREQ(prop_name, "ca_hue_shift") || STREQ(prop_name, "ca_saturation") ||
         STREQ(prop_name, "fg_intensity") || STREQ(prop_name, "lf_intensity") ||
         STREQ(prop_name, "lf_streaks_intensity") || STREQ(prop_name, "st_cas_intensity") ||
         STREQ(prop_name, "st_lce_strength") || STREQ(prop_name, "vig_intensity") ||
         STREQ(prop_name, "wb_temperature") || STREQ(prop_name, "wb_tint") ||
         STREQ(prop_name, "ed_intensity") || STREQ(prop_name, "ed_ao_opacity") ||
         STREQ(prop_name, "ed_shadow_opacity") || STREQ(prop_name, "rtao_intensity") ||
         STREQ(prop_name, "ssao_intensity") || STREQ(prop_name, "ssbn_indirect_diffuse") ||
         STREQ(prop_name, "ssbn_specular_probe") || STREQ(prop_name, "ssbn_specular_occlusion") ||
         STREQ(prop_name, "ssbn_direct_micro_shadows") || STREQ(prop_name, "rtgi_intensity") ||
         STREQ(prop_name, "rtr_intensity") || STREQ(prop_name, "ssr_intensity") ||
         STREQ(prop_name, "rtdi_intensity") || STREQ(prop_name, "lgg_lift_w") ||
         STREQ(prop_name, "lgg_gamma_w") || STREQ(prop_name, "lgg_gain_w") ||
         STREQ(prop_name, "smh_shadows_w") || STREQ(prop_name, "smh_midtones_w") ||
         STREQ(prop_name, "smh_highlights_w") || STREQ(prop_name, "st_balance");
}

static bool pp_prop_is_one_neutral(const char *prop_name)
{
  return STREQ(prop_name, "ilc_indirect_diffuse_multiplier") ||
         STREQ(prop_name, "ilc_reflection_lighting_multiplier") ||
         STREQ(prop_name, "ilc_reflection_probe_intensity_multiplier") ||
         STREQ(prop_name, "ca_color_filter") || STREQ(prop_name, "lgg_lift") ||
         STREQ(prop_name, "lgg_gamma") || STREQ(prop_name, "lgg_gain") ||
         STREQ(prop_name, "smh_shadows") || STREQ(prop_name, "smh_midtones") ||
         STREQ(prop_name, "smh_highlights");
}

static bool pp_group_read_bool_raw(const IDProperty *grp, const char *name, bool fallback)
{
  if (!grp || !name) {
    return fallback;
  }
  const IDProperty *p = IDP_GetPropertyFromGroup_null(grp, name);
  if (!p) {
    return fallback;
  }
  if (p->type == IDP_BOOLEAN) {
    return IDP_bool_get(p) != 0;
  }
  if (p->type == IDP_INT) {
    return IDP_int_get(p) != 0;
  }
  return fallback;
}

static void pp_blend_single_prop(
    IDProperty *dst_group, const IDProperty *src_prop, float t, bool base_ov_enabled)
{
  if (dst_group == nullptr || src_prop == nullptr) {
    return;
  }
  IDProperty *dst_prop = IDP_GetPropertyFromGroup(dst_group, src_prop->name);

  if (src_prop->type == IDP_FLOAT || src_prop->type == IDP_DOUBLE) {
    const double sv = (src_prop->type == IDP_FLOAT) ? double(IDP_float_get(src_prop)) :
                                                      IDP_double_get(src_prop);
    double bv = sv;
    if (base_ov_enabled && dst_prop != nullptr &&
        (dst_prop->type == IDP_FLOAT || dst_prop->type == IDP_DOUBLE))
    {
      bv = (dst_prop->type == IDP_FLOAT) ? double(IDP_float_get(dst_prop)) :
                                           IDP_double_get(dst_prop);
    }
    else if (!base_ov_enabled) {
      if (pp_prop_is_zero_neutral(src_prop->name)) {
        bv = 0.0;
      }
      else if (pp_prop_is_one_neutral(src_prop->name)) {
        bv = 1.0;
      }
    }
    const double out_v = bv + (sv - bv) * double(t);
    if (dst_prop == nullptr) {
      IDProperty *copy = IDP_CopyProperty(src_prop);
      if (copy->type == IDP_FLOAT) {
        IDP_float_set(copy, float(out_v));
      }
      else {
        IDP_double_set(copy, out_v);
      }
      IDP_AddToGroup(dst_group, copy);
    }
    else if (dst_prop->type == IDP_FLOAT) {
      IDP_float_set(dst_prop, float(out_v));
    }
    else if (dst_prop->type == IDP_DOUBLE) {
      IDP_double_set(dst_prop, out_v);
    }
    else {
      IDProperty *copy = IDP_CopyProperty(src_prop);
      if (copy->type == IDP_FLOAT) {
        IDP_float_set(copy, float(out_v));
      }
      else {
        IDP_double_set(copy, out_v);
      }
      IDP_ReplaceInGroup(dst_group, copy);
    }
    return;
  }

  if (src_prop->type == IDP_ARRAY &&
      (src_prop->subtype == IDP_FLOAT || src_prop->subtype == IDP_DOUBLE))
  {
    const bool use_zero = !base_ov_enabled && pp_prop_is_zero_neutral(src_prop->name);
    const bool use_one = !base_ov_enabled && pp_prop_is_one_neutral(src_prop->name);
    const bool has_dst = base_ov_enabled && dst_prop != nullptr && dst_prop->type == IDP_ARRAY &&
                         dst_prop->len == src_prop->len &&
                         (dst_prop->subtype == IDP_FLOAT || dst_prop->subtype == IDP_DOUBLE);
    IDProperty *target = dst_prop;
    if (!has_dst) {
      IDProperty *copy = IDP_CopyProperty(src_prop);
      if (dst_prop != nullptr) {
        IDP_ReplaceInGroup(dst_group, copy);
      }
      else {
        IDP_AddToGroup(dst_group, copy);
      }
      target = copy;
    }
    for (int i = 0; i < src_prop->len; i++) {
      const double sv = (src_prop->subtype == IDP_FLOAT) ?
                            double(static_cast<const float *>(IDP_array_voidp_get(src_prop))[i]) :
                            static_cast<const double *>(IDP_array_voidp_get(src_prop))[i];
      double bv = sv;
      if (has_dst) {
        bv = (target->subtype == IDP_FLOAT) ?
                 double(static_cast<const float *>(IDP_array_voidp_get(target))[i]) :
                 static_cast<const double *>(IDP_array_voidp_get(target))[i];
      }
      else if (use_zero) {
        bv = 0.0;
      }
      else if (use_one) {
        bv = 1.0;
      }
      const double out_v = bv + (sv - bv) * double(t);
      if (target->subtype == IDP_FLOAT) {
        static_cast<float *>(IDP_array_voidp_get(target))[i] = float(out_v);
      }
      else {
        static_cast<double *>(IDP_array_voidp_get(target))[i] = out_v;
      }
    }
    return;
  }

  /* Discrete properties (bool, int, enum, string, ID pointer): apply when inside blend zone. */
  if (t >= 0.5f || !base_ov_enabled) {
    IDProperty *copy = IDP_CopyProperty(src_prop);
    if (dst_prop != nullptr) {
      IDP_ReplaceInGroup(dst_group, copy);
    }
    else {
      IDP_AddToGroup(dst_group, copy);
    }
  }
}

}  // namespace

void post_process_begin_view(Depsgraph *depsgraph,
                             const Scene *scene,
                             const float cam_world_pos[3],
                             bool use_evaluated)
{
  g_tl_pp_blend.clear();
  if (depsgraph == nullptr || scene == nullptr || cam_world_pos == nullptr) {
    return;
  }

  const float3 cam_pos(cam_world_pos[0], cam_world_pos[1], cam_world_pos[2]);

  struct ActivePPVol {
    const IDProperty *pp_group;
    std::vector<std::string> overrides;
    float t;
    int priority;
    int order;
  };
  std::vector<ActivePPVol> active_vols;
  int order_idx = 0;

  DEGObjectIterSettings iter_settings = {nullptr};
  iter_settings.depsgraph = depsgraph;
  iter_settings.flags = DEG_ITER_OBJECT_FLAG_LINKED_DIRECTLY |
                        DEG_ITER_OBJECT_FLAG_LINKED_VIA_SET | DEG_ITER_OBJECT_FLAG_VISIBLE;

  DEG_OBJECT_ITER_BEGIN (&iter_settings, ob) {
    if (ob == nullptr || ob->type != OB_EMPTY || ob->empty_drawtype != OB_EMPTY_POST_PROCESS) {
      continue;
    }
    const Object *orig_ob = DEG_get_original(ob);
    const Object *prop_ob = (use_evaluated || orig_ob == nullptr) ? ob : orig_ob;

    const IDProperty *ppv = host_get_id_prop_any(&prop_ob->id, "post_process_volume");
    if (!ppv && orig_ob && prop_ob != orig_ob) {
      ppv = host_get_id_prop_any(&orig_ob->id, "post_process_volume");
    }

    auto ppv_int = [&](const char *name, int fb) -> int {
      const IDProperty *p = ppv ? IDP_GetPropertyFromGroup_null(ppv, name) : nullptr;
      if (!p) return fb;
      if (p->type == IDP_INT) return IDP_int_get(p);
      if (p->type == IDP_BOOLEAN) return IDP_bool_get(p) ? 1 : 0;
      return fb;
    };
    auto ppv_float = [&](const char *name, float fb) -> float {
      const IDProperty *p = ppv ? IDP_GetPropertyFromGroup_null(ppv, name) : nullptr;
      if (!p) return fb;
      if (p->type == IDP_FLOAT) return IDP_float_get(p);
      if (p->type == IDP_DOUBLE) return float(IDP_double_get(p));
      return fb;
    };

    const bool is_global = ppv_int("is_global", 0) != 0;
    const float weight = std::clamp(ppv_float("weight", 1.0f), 0.0f, 1.0f);
    if (weight <= 1e-5f) {
      continue;
    }

    float t = weight;
    if (!is_global) {
      float3 prop_size(6.0f, 6.0f, 4.0f);
      if (const IDProperty *ps = ppv ? IDP_GetPropertyFromGroup_null(ppv, "size") : nullptr) {
        if (ps->type == IDP_ARRAY && ps->len >= 3) {
          if (ps->subtype == IDP_FLOAT) {
            const float *a = static_cast<const float *>(IDP_array_voidp_get(ps));
            prop_size = float3(a[0], a[1], a[2]);
          }
          else if (ps->subtype == IDP_DOUBLE) {
            const double *a = static_cast<const double *>(IDP_array_voidp_get(ps));
            prop_size = float3(float(a[0]), float(a[1]), float(a[2]));
          }
        }
      }
      const int shape = ppv_int("shape", 0); /* 0 = BOX, 1 = SPHERE */
      const float blend_dist = std::max(0.0f, ppv_float("blend_distance", 1.5f));

      const float4x4 raw_mat = ob->object_to_world();
      const float3 ob_scale = math::max(math::abs(math::to_scale(raw_mat)), float3(1e-4f));
      const float3 half_ext = math::max(prop_size * 0.5f * ob_scale, float3(0.05f));

      const float3 ax = math::normalize(raw_mat.x.xyz());
      const float3 ay = math::normalize(raw_mat.y.xyz());
      const float3 az = math::normalize(raw_mat.z.xyz());
      const float3 rel = cam_pos - raw_mat.location();
      const float3 local_p(math::dot(rel, ax), math::dot(rel, ay), math::dot(rel, az));

      float dist = 0.0f;
      if (shape == 1) {
        const float r = math::reduce_max(half_ext);
        dist = std::max(0.0f, math::length(local_p) - r);
      }
      else {
        const float3 q = math::abs(local_p) - half_ext;
        const float3 outside = math::max(q, float3(0.0f));
        dist = math::length(outside);
      }

      float factor = 0.0f;
      if (dist <= 0.0f) {
        factor = 1.0f;
      }
      else if (blend_dist > 1e-5f) {
        factor = std::clamp(1.0f - dist / blend_dist, 0.0f, 1.0f);
      }
      t = factor * weight;
      if (t <= 1e-5f) {
        continue;
      }
    }

    const IDProperty *vol_pp = host_get_id_pp_group_raw(&prop_ob->id);
    if (!vol_pp && orig_ob && prop_ob != orig_ob) {
      vol_pp = host_get_id_pp_group_raw(&orig_ob->id);
    }
    if (vol_pp == nullptr) {
      continue;
    }

    const IDProperty *ov_prop = host_get_id_prop_any(&prop_ob->id, "_post_processing_overrides");
    if (!ov_prop && orig_ob && prop_ob != orig_ob) {
      ov_prop = host_get_id_prop_any(&orig_ob->id, "_post_processing_overrides");
    }
    if (ov_prop == nullptr || ov_prop->type != IDP_STRING) {
      continue;
    }
    const char *ov_str = IDP_string_get(ov_prop);
    if (ov_str == nullptr || ov_str[0] == '\0') {
      continue;
    }

    std::vector<std::string> ov_list;
    const char *p = ov_str;
    while (*p != '\0') {
      const char *comma = strchr(p, ',');
      const size_t len = comma ? size_t(comma - p) : strlen(p);
      if (len > 0) {
        ov_list.emplace_back(p, len);
      }
      if (!comma) {
        break;
      }
      p = comma + 1;
    }
    if (ov_list.empty()) {
      continue;
    }

    active_vols.push_back(
        ActivePPVol{vol_pp, std::move(ov_list), t, ppv_int("priority", 0), order_idx++});
  }
  DEG_OBJECT_ITER_END;

  if (active_vols.empty()) {
    return;
  }

  std::stable_sort(active_vols.begin(), active_vols.end(), [](const ActivePPVol &a,
                                                              const ActivePPVol &b) {
    if (a.priority != b.priority) {
      return a.priority < b.priority;
    }
    return a.order < b.order;
  });

  const Scene *orig_scene = DEG_get_original(scene);
  const Scene *base_scene = (use_evaluated || orig_scene == nullptr) ? scene : orig_scene;
  const IDProperty *base_pp = host_get_id_pp_group_raw(&base_scene->id);
  if (!base_pp && orig_scene && base_scene != orig_scene) {
    base_pp = host_get_id_pp_group_raw(&orig_scene->id);
  }

  IDProperty *blended = nullptr;
  if (base_pp != nullptr) {
    blended = IDP_CopyProperty(base_pp);
  }
  else {
    IDPropertyTemplate val = {0};
    blended = IDP_New(IDP_GROUP, &val, "post_processing");
  }

  for (const ActivePPVol &vol : active_vols) {
    for (const std::string &ov : vol.overrides) {
      const char *tog_name = pp_override_toggle_name(ov);
      std::string cp_tog;
      if (tog_name == nullptr) {
        std::string lower_id = ov;
        for (char &c : lower_id) {
          c = char(tolower(static_cast<unsigned char>(c)));
        }
        cp_tog = "cp_" + lower_id + "_enabled";
        tog_name = cp_tog.c_str();
      }
      const bool base_en = pp_group_read_bool_raw(blended, tog_name, false);
      const bool vol_en = pp_group_read_bool_raw(vol.pp_group, tog_name, false);

      /* If volume explicitly disables an override while global had it enabled, smoothly fade out
       * continuous intensity & color properties toward neutral and disable near/above threshold. */
      const bool fading_out = base_en && !vol_en;
      const bool fading_in = !base_en && vol_en;

      if (fading_out) {
        for (IDProperty &dst_p : blended->data.group) {
          if (!pp_prop_belongs_to_override(dst_p.name, ov) || STREQ(dst_p.name, tog_name)) {
            continue;
          }
          const bool is_one = pp_prop_is_one_neutral(dst_p.name);
          const bool is_zero = pp_prop_is_zero_neutral(dst_p.name);
          if (!is_one && !is_zero) {
            continue;
          }
          const double neutral = is_one ? 1.0 : 0.0;
          if (dst_p.type == IDP_FLOAT || dst_p.type == IDP_DOUBLE) {
            const double bv = (dst_p.type == IDP_FLOAT) ? double(IDP_float_get(&dst_p)) :
                                                          IDP_double_get(&dst_p);
            const double ov_v = bv + (neutral - bv) * double(vol.t);
            if (dst_p.type == IDP_FLOAT) {
              IDP_float_set(&dst_p, float(ov_v));
            }
            else {
              IDP_double_set(&dst_p, ov_v);
            }
          }
          else if (dst_p.type == IDP_ARRAY &&
                   (dst_p.subtype == IDP_FLOAT || dst_p.subtype == IDP_DOUBLE))
          {
            for (int i = 0; i < dst_p.len; i++) {
              const double bv =
                  (dst_p.subtype == IDP_FLOAT) ?
                      double(static_cast<const float *>(IDP_array_voidp_get(&dst_p))[i]) :
                      static_cast<const double *>(IDP_array_voidp_get(&dst_p))[i];
              const double ov_v = bv + (neutral - bv) * double(vol.t);
              if (dst_p.subtype == IDP_FLOAT) {
                static_cast<float *>(IDP_array_voidp_get(&dst_p))[i] = float(ov_v);
              }
              else {
                static_cast<double *>(IDP_array_voidp_get(&dst_p))[i] = ov_v;
              }
            }
          }
        }
      }
      else {
        for (const IDProperty &prop : vol.pp_group->data.group) {
          if (!pp_prop_belongs_to_override(prop.name, ov)) {
            continue;
          }
          if (STREQ(prop.name, tog_name)) {
            continue;
          }
          pp_blend_single_prop(blended, &prop, vol.t, base_en);
        }
      }

      /* Update effective override toggle. */
      bool eff_en = base_en;
      if (fading_in) {
        eff_en = (vol.t > 1e-4f);
      }
      else if (fading_out) {
        eff_en = (vol.t < 0.99f);
      }
      else {
        eff_en = vol_en;
      }
      IDProperty *dst_tog = IDP_GetPropertyFromGroup(blended, tog_name);
      if (dst_tog != nullptr && dst_tog->type == IDP_BOOLEAN) {
        IDP_bool_set(dst_tog, eff_en);
      }
      else if (dst_tog != nullptr && dst_tog->type == IDP_INT) {
        IDP_int_set(dst_tog, eff_en ? 1 : 0);
      }
      else {
        IDPropertyTemplate vt = {0};
        vt.i = eff_en ? 1 : 0;
        IDProperty *new_tog = IDP_New(IDP_BOOLEAN, &vt, tog_name);
        if (dst_tog != nullptr) {
          IDP_ReplaceInGroup(blended, new_tog);
        }
        else {
          IDP_AddToGroup(blended, new_tog);
        }
      }
    }
  }

  g_tl_pp_blend.blended = blended;
  g_tl_pp_blend.scene_eval = scene;
  g_tl_pp_blend.scene_orig = orig_scene ? orig_scene : scene;
}

void post_process_end_view()
{
  g_tl_pp_blend.clear();
}

const IDProperty *post_process_get_effective_group(const Scene *scene, bool use_evaluated)
{
  if (scene == nullptr) {
    return nullptr;
  }
  if (g_tl_pp_blend.blended != nullptr) {
    const Scene *orig = DEG_get_original(scene);
    if (scene == g_tl_pp_blend.scene_eval || scene == g_tl_pp_blend.scene_orig ||
        (orig != nullptr && orig == g_tl_pp_blend.scene_orig))
    {
      return g_tl_pp_blend.blended;
    }
  }
  const Scene *src = use_evaluated ? scene : DEG_get_original(scene);
  if (src == nullptr) {
    src = scene;
  }
  const IDProperty *pp = host_get_id_pp_group_raw(&src->id);
  if (!pp && src != scene) {
    pp = host_get_id_pp_group_raw(&scene->id);
  }
  return pp;
}

namespace {

static const DuIDPropHandle *host_get_pp_group(const DuSceneHandle *scene_h, bool use_evaluated)
{
  const Scene *scene = reinterpret_cast<const Scene *>(scene_h);
  const IDProperty *pp = post_process_get_effective_group(scene, use_evaluated);
  return reinterpret_cast<const DuIDPropHandle *>(pp);
}

static bool host_idp_bool(const DuIDPropHandle *pp_h, const char *name, bool fallback)
{
  const IDProperty *pp = reinterpret_cast<const IDProperty *>(pp_h);
  if (!pp) {
    return fallback;
  }
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, name);
  if (!p) {
    return fallback;
  }
  if (p->type == IDP_BOOLEAN) {
    return IDP_bool_get(p) != 0;
  }
  if (p->type == IDP_INT) {
    return IDP_int_get(p) != 0;
  }
  return fallback;
}

static int host_idp_int(const DuIDPropHandle *pp_h, const char *name, int fallback)
{
  const IDProperty *pp = reinterpret_cast<const IDProperty *>(pp_h);
  if (!pp) {
    return fallback;
  }
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, name);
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

static float host_idp_float(const DuIDPropHandle *pp_h, const char *name, float fallback)
{
  const IDProperty *pp = reinterpret_cast<const IDProperty *>(pp_h);
  if (!pp) {
    return fallback;
  }
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, name);
  if (!p) {
    return fallback;
  }
  if (p->type == IDP_FLOAT) {
    return IDP_float_get(p);
  }
  if (p->type == IDP_DOUBLE) {
    return float(IDP_double_get(p));
  }
  if (p->type == IDP_INT) {
    return float(IDP_int_get(p));
  }
  return fallback;
}

static void host_idp_float_vec(const DuIDPropHandle *pp_h, const char *name, float *out, int count)
{
  const IDProperty *pp = reinterpret_cast<const IDProperty *>(pp_h);
  if (!pp) {
    return;
  }
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, name);
  if (!p || p->type != IDP_ARRAY || p->len < count) {
    return;
  }
  if (p->subtype == IDP_FLOAT) {
    const float *arr = static_cast<const float *>(IDP_array_voidp_get(p));
    for (int i = 0; i < count; i++) {
      out[i] = arr[i];
    }
  }
  else if (p->subtype == IDP_DOUBLE) {
    const double *arr = static_cast<const double *>(IDP_array_voidp_get(p));
    for (int i = 0; i < count; i++) {
      out[i] = float(arr[i]);
    }
  }
}

static DuGpuTexture *host_idp_acquire_image_gpu_tex(const DuIDPropHandle *pp_h, const char *name)
{
  const IDProperty *pp = reinterpret_cast<const IDProperty *>(pp_h);
  if (!pp) {
    return nullptr;
  }
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, name);
  if (!p || p->type != IDP_ID) {
    return nullptr;
  }
  ID *id = static_cast<ID *>(p->data.pointer);
  if (!id || GS(id->name) != ID_IM) {
    return nullptr;
  }
  gpu::Texture *tex = BKE_image_acquire_gpu_texture(reinterpret_cast<Image *>(id), nullptr);
  return reinterpret_cast<DuGpuTexture *>(tex);
}

static void host_scene_time_get(const DuSceneHandle *scene_h, int *r_frame, double *r_fps)
{
  const Scene *scene = reinterpret_cast<const Scene *>(scene_h);
  if (r_frame) {
    *r_frame = scene ? scene->r.cfra : 1;
  }
  if (r_fps) {
    double fps = 24.0;
    if (scene && scene->r.frs_sec > 0 && scene->r.frs_sec_base > 0.0) {
      fps = std::clamp(double(scene->r.frs_sec) / double(scene->r.frs_sec_base), 1.0, 120.0);
    }
    *r_fps = fps;
  }
}

static DuGpuShader *host_shader_get_static(const char *info_name)
{
  gpu::Shader *sh = HostPPShaderCache::get().lookup(info_name);
  return reinterpret_cast<DuGpuShader *>(sh);
}

static DuGpuShader *host_shader_compile_pygpu_compute(const DuPyComputeDesc *desc)
{
  if (!desc || !desc->compute_source) {
    return nullptr;
  }
  using namespace blender::gpu::shader;
  ShaderCreateInfo info("pyGPU_Shader");
  info.local_group_size(
      std::max(1, desc->local_size_x),
      std::max(1, desc->local_size_y),
      std::max(1, desc->local_size_z));
  if (desc->typedef_source && desc->typedef_source[0] != '\0') {
    info.typedef_source_generated = desc->typedef_source;
  }
  if (desc->ubo_name && desc->ubo_type_name) {
    info.uniform_buf(desc->ubo_slot, desc->ubo_type_name, desc->ubo_name);
  }
  for (int i = 0; i < desc->sampler_count; i++) {
    const DuPySamplerBinding &b = desc->samplers[i];
    ImageType it = ImageType::Float2D;
    switch (b.type) {
      case DU_SAMP_DEPTH_2D:
        it = ImageType::Depth2D;
        break;
      case DU_SAMP_UINT_2D_ARRAY:
        it = ImageType::Uint2DArray;
        break;
      case DU_SAMP_FLOAT_2D_ARRAY:
        it = ImageType::Float2DArray;
        break;
      case DU_SAMP_UINT_2D:
        it = ImageType::Uint2D;
        break;
      default:
        it = ImageType::Float2D;
        break;
    }
    info.sampler(b.slot, it, b.name);
  }
  if (desc->out_image_name) {
    info.image(desc->out_image_slot,
               gpu::TextureFormat::SFLOAT_16_16_16_16,
               Qualifier::write,
               ImageReadWriteType::Float2D,
               desc->out_image_name);
  }
  info.compute_source_generated = desc->compute_source;

  gpu::Shader *sh = GPU_shader_create_from_info_python(
      reinterpret_cast<const GPUShaderCreateInfo *>(&info));
  return reinterpret_cast<DuGpuShader *>(sh);
}

static void host_shader_free(DuGpuShader *sh)
{
  if (sh) {
    GPU_shader_free(reinterpret_cast<gpu::Shader *>(sh));
  }
}

static void host_shader_bind(DuGpuShader *sh)
{
  if (sh) {
    GPU_shader_bind(reinterpret_cast<gpu::Shader *>(sh));
  }
}

static void host_shader_unbind()
{
  GPU_shader_unbind();
}

static void host_compute_dispatch(DuGpuShader *sh, int gx, int gy, int gz)
{
  if (sh) {
    GPU_compute_dispatch(reinterpret_cast<gpu::Shader *>(sh), uint(gx), uint(gy), uint(gz));
  }
}

static gpu::TextureFormat map_tex_fmt(uint32_t fmt)
{
  switch (fmt) {
    case DU_TEX_RGBA8_UNORM:
      return gpu::TextureFormat::UNORM_8_8_8_8;
    case DU_TEX_R32F:
      return gpu::TextureFormat::SFLOAT_32;
    case DU_TEX_UINT32_ARRAY:
      return gpu::TextureFormat::UINT_32;
    case DU_TEX_UNORM16_16_ARRAY:
      return gpu::TextureFormat::UNORM_16_16;
    default:
      return gpu::TextureFormat::SFLOAT_16_16_16_16;
  }
}

static DuGpuTexture *host_tex_create_2d(
    const char *name, int w, int h, uint32_t fmt, bool shader_write, const void *initial_data)
{
  eGPUTextureUsage usage = GPU_TEXTURE_USAGE_SHADER_READ;
  if (shader_write) {
    usage |= GPU_TEXTURE_USAGE_SHADER_WRITE | GPU_TEXTURE_USAGE_ATTACHMENT;
  }
  gpu::Texture *t = GPU_texture_create_2d(
      name, w, h, 1, map_tex_fmt(fmt), usage, static_cast<const float *>(initial_data));
  return reinterpret_cast<DuGpuTexture *>(t);
}

static DuGpuTexture *host_tex_create_3d(const char *name, int w, int h, int d, uint32_t fmt)
{
  gpu::Texture *t = GPU_texture_create_3d(name,
                                          w,
                                          h,
                                          d,
                                          1,
                                          map_tex_fmt(fmt),
                                          GPU_TEXTURE_USAGE_SHADER_READ |
                                              GPU_TEXTURE_USAGE_SHADER_WRITE,
                                          nullptr);
  return reinterpret_cast<DuGpuTexture *>(t);
}

static DuGpuTexture *host_tex_create_2d_array(
    const char *name, int w, int h, int layers, uint32_t fmt)
{
  gpu::Texture *t = GPU_texture_create_2d_array(name,
                                                w,
                                                h,
                                                layers,
                                                1,
                                                map_tex_fmt(fmt),
                                                GPU_TEXTURE_USAGE_SHADER_READ |
                                                    GPU_TEXTURE_USAGE_SHADER_WRITE,
                                                nullptr);
  return reinterpret_cast<DuGpuTexture *>(t);
}

static void host_tex_free(DuGpuTexture *tex)
{
  if (tex) {
    GPU_texture_free(reinterpret_cast<gpu::Texture *>(tex));
  }
}

static int host_tex_width(DuGpuTexture *tex)
{
  return tex ? GPU_texture_width(reinterpret_cast<gpu::Texture *>(tex)) : 0;
}

static int host_tex_height(DuGpuTexture *tex)
{
  return tex ? GPU_texture_height(reinterpret_cast<gpu::Texture *>(tex)) : 0;
}

static void host_tex_update_ubytes(DuGpuTexture *tex, const void *data)
{
  if (tex && data) {
    GPU_texture_update(reinterpret_cast<gpu::Texture *>(tex), GPU_DATA_UBYTE, data);
  }
}

static void host_tex_copy(DuGpuTexture *dst, DuGpuTexture *src)
{
  if (dst && src) {
    GPU_texture_copy(reinterpret_cast<gpu::Texture *>(dst), reinterpret_cast<gpu::Texture *>(src));
  }
}

static void host_tex_bind_ex(DuGpuTexture *tex, uint32_t filter, uint32_t wrap, int slot)
{
  if (!tex) {
    return;
  }
  const GPUSamplerState st = {
      (filter == DU_SAMPLER_LINEAR) ? GPU_SAMPLER_FILTERING_LINEAR : GPU_SAMPLER_FILTERING_DEFAULT,
      (wrap == DU_SAMPLER_REPEAT) ? GPU_SAMPLER_EXTEND_MODE_REPEAT :
                                    GPU_SAMPLER_EXTEND_MODE_EXTEND,
      (wrap == DU_SAMPLER_REPEAT) ? GPU_SAMPLER_EXTEND_MODE_REPEAT :
                                    GPU_SAMPLER_EXTEND_MODE_EXTEND};
  GPU_texture_bind_ex(reinterpret_cast<gpu::Texture *>(tex), st, slot);
}

static void host_tex_image_bind(DuGpuTexture *tex, int slot)
{
  if (tex) {
    GPU_texture_image_bind(reinterpret_cast<gpu::Texture *>(tex), slot);
  }
}

static void host_tex_image_unbind_all()
{
  GPU_texture_image_unbind_all();
}

static DuGpuUniformBuf *host_ubo_create(size_t size, const void *data, const char *name)
{
  return reinterpret_cast<DuGpuUniformBuf *>(GPU_uniformbuf_create_ex(size, data, name));
}

static void host_ubo_update(DuGpuUniformBuf *ubo, const void *data)
{
  if (ubo && data) {
    GPU_uniformbuf_update(reinterpret_cast<gpu::UniformBuf *>(ubo), data);
  }
}

static void host_ubo_bind(DuGpuUniformBuf *ubo, int slot)
{
  if (ubo) {
    GPU_uniformbuf_bind(reinterpret_cast<gpu::UniformBuf *>(ubo), slot);
  }
}

static void host_ubo_free(DuGpuUniformBuf *ubo)
{
  if (ubo) {
    GPU_uniformbuf_free(reinterpret_cast<gpu::UniformBuf *>(ubo));
  }
}

static void host_memory_barrier(uint32_t bits)
{
  GPUBarrier b = GPUBarrier(0);
  if (bits & DU_BARRIER_SHADER_IMAGE_ACCESS) {
    b |= GPU_BARRIER_SHADER_IMAGE_ACCESS;
  }
  if (bits & DU_BARRIER_TEXTURE_FETCH) {
    b |= GPU_BARRIER_TEXTURE_FETCH;
  }
  if (bits & DU_BARRIER_TEXTURE_UPDATE) {
    b |= GPU_BARRIER_TEXTURE_UPDATE;
  }
  GPU_memory_barrier(b);
}

static void host_debug_group_begin(const char *name)
{
  GPU_debug_group_begin(name ? name : "DuCoreFX");
}

static void host_debug_group_end()
{
  GPU_debug_group_end();
}

static bool host_load_disk_image_rgba8(
    const char *filepath, int *r_w, int *r_h, void **r_pixels, void **r_handle)
{
  if (!filepath || !r_w || !r_h || !r_pixels || !r_handle) {
    return false;
  }
  ImBuf *ibuf = IMB_load_image_from_filepath(filepath, ImBufFlags::Zero);
  if (!ibuf || !ibuf->byte_buffer.data || ibuf->x <= 0 || ibuf->y <= 0) {
    if (ibuf) {
      IMB_freeImBuf(ibuf);
    }
    return false;
  }
  *r_w = ibuf->x;
  *r_h = ibuf->y;
  *r_pixels = const_cast<uint8_t *>(ibuf->byte_buffer.data);
  *r_handle = ibuf;
  return true;
}

static void host_free_disk_image(void *handle)
{
  if (handle) {
    IMB_freeImBuf(static_cast<ImBuf *>(handle));
  }
}

static std::string to_lower_ascii(std::string s)
{
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
    return char((c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c);
  });
  return s;
}

static void host_parse_custom_pass_manifests(const char *dir_path,
                                             DuManifestVisitFn visit_fn,
                                             void *user_data)
{
  if (!dir_path || !visit_fn) {
    return;
  }
  namespace fs = std::filesystem;
  using namespace blender::io::serialize;

  std::error_code ec;
  const fs::path cp_dir(dir_path);
  fs::create_directories(cp_dir, ec);
  if (!fs::is_directory(cp_dir, ec)) {
    return;
  }

  for (const auto &entry : fs::directory_iterator(cp_dir, ec)) {
    if (ec || !entry.is_regular_file(ec)) {
      ec.clear();
      continue;
    }
    const fs::path p = entry.path();
    if (p.extension() != ".json") {
      continue;
    }
    std::ifstream ifs(p);
    if (!ifs) {
      continue;
    }
    JsonFormatter json;
    std::unique_ptr<Value> root_val = json.deserialize(ifs);
    const DictionaryValue *root = root_val ? root_val->as_dictionary_value() : nullptr;
    if (!root) {
      continue;
    }

    const auto id_opt = root->lookup_str("id");
    if (!id_opt || id_opt->is_empty()) {
      continue;
    }

    std::string id_str(*id_opt);
    std::string cid = to_lower_ascii(id_str);
    std::string toggle_str = std::string("cp_") + cid + "_enabled";
    std::string json_path_str = p.string();

    int stage = DU_STAGE_POST_FX;
    if (const auto stage_opt = root->lookup_str("stage")) {
      const std::string st(*stage_opt);
      if (st == "AFTER_OPAQUE") {
        stage = DU_STAGE_AFTER_OPAQUE;
      }
      else if (st == "AFTER_FOG") {
        stage = DU_STAGE_AFTER_FOG;
      }
    }

    /* Stable string storage for the duration of the visit_fn callback. */
    std::vector<std::string> str_pool;
    str_pool.reserve(64);
    auto intern = [&](std::string s) -> const char * {
      str_pool.push_back(std::move(s));
      return str_pool.back().c_str();
    };

    std::vector<DuCPParamDesc> params;
    if (const ArrayValue *params_arr = root->lookup_array("params")) {
      int auto_slot = 0;
      for (const auto &item : params_arr->elements()) {
        const DictionaryValue *pd = item ? item->as_dictionary_value() : nullptr;
        if (!pd) {
          continue;
        }
        const auto pid_opt = pd->lookup_str("id");
        const auto ptype_opt = pd->lookup_str("type");
        if (!pid_opt || !ptype_opt) {
          continue;
        }
        DuCPParamDesc out{};
        out.prop_name = intern(std::string("cp_") + cid + "_" + std::string(*pid_opt));
        out.slot = std::clamp(int(pd->lookup_int("slot").value_or(auto_slot)), 0, 15);
        auto_slot = std::min(out.slot + 1, 15);
        const std::string t(*ptype_opt);
        if (t == "INT") {
          out.type = DU_CP_INT;
          out.default_int = int(pd->lookup_int("default").value_or(0));
        }
        else if (t == "BOOL") {
          out.type = DU_CP_BOOL;
          out.default_bool = pd->lookup_bool("default").value_or(false);
        }
        else if (t == "ENUM") {
          out.type = DU_CP_ENUM;
          out.default_int = int(pd->lookup_int("default").value_or(0));
        }
        else if (t == "MINMAX" || t == "VEC2") {
          out.type = (t == "MINMAX") ? DU_CP_MINMAX : DU_CP_VEC2;
          out.default_val[0] = 0.0f;
          out.default_val[1] = 1.0f;
          if (const ArrayValue *da = pd->lookup_array("default")) {
            auto elems = da->elements();
            for (int i = 0; i < 2 && i < elems.size(); i++) {
              if (const auto *dv = elems[i]->as_double_value()) {
                out.default_val[i] = float(dv->value());
              }
              else if (const auto *iv = elems[i]->as_int_value()) {
                out.default_val[i] = float(iv->value());
              }
            }
          }
        }
        else if (t == "COLOR" || t == "VEC3" || t == "VEC4") {
          out.type = (t == "COLOR") ? DU_CP_COLOR : (t == "VEC3") ? DU_CP_VEC3 : DU_CP_VEC4;
          out.default_val[0] = out.default_val[1] = out.default_val[2] = out.default_val[3] = 1.0f;
          if (const ArrayValue *da = pd->lookup_array("default")) {
            auto elems = da->elements();
            for (int i = 0; i < 4 && i < elems.size(); i++) {
              if (const auto *dv = elems[i]->as_double_value()) {
                out.default_val[i] = float(dv->value());
              }
              else if (const auto *iv = elems[i]->as_int_value()) {
                out.default_val[i] = float(iv->value());
              }
            }
          }
        }
        else {
          out.type = DU_CP_FLOAT;
          if (const auto dopt = pd->lookup_double("default")) {
            out.default_val[0] = float(*dopt);
          }
          else if (const auto iopt = pd->lookup_int("default")) {
            out.default_val[0] = float(*iopt);
          }
        }
        params.push_back(out);
      }
    }

    std::vector<DuCPTextureDesc> textures;
    if (const ArrayValue *tex_arr = root->lookup_array("textures")) {
      int auto_slot = 0;
      for (const auto &item : tex_arr->elements()) {
        const DictionaryValue *td = item ? item->as_dictionary_value() : nullptr;
        if (!td) {
          continue;
        }
        DuCPTextureDesc out{};
        out.slot = std::clamp(int(td->lookup_int("slot").value_or(auto_slot)), 0, 3);
        auto_slot = std::min(out.slot + 1, 3);
        if (const auto fo = td->lookup_str("file")) {
          out.file = intern((cp_dir / std::string(*fo)).string());
        }
        if (const auto po = td->lookup_str("prop")) {
          out.prop = intern(std::string("cp_") + cid + "_" + std::string(*po));
        }
        out.filter = DU_SAMPLER_LINEAR;
        if (const auto filt = td->lookup_str("filter")) {
          if (std::string(*filt) == "NEAREST") {
            out.filter = DU_SAMPLER_NEAREST;
          }
        }
        out.wrap = DU_SAMPLER_CLAMP;
        if (const auto w = td->lookup_str("wrap")) {
          if (std::string(*w) == "REPEAT") {
            out.wrap = DU_SAMPLER_REPEAT;
          }
        }
        out.raw_bytes = td->lookup_bool("raw_bytes").value_or(true);
        textures.push_back(out);
      }
    }

    std::vector<DuCPBufferDesc> buffers;
    if (const ArrayValue *buf_arr = root->lookup_array("buffers")) {
      for (const auto &item : buf_arr->elements()) {
        const DictionaryValue *bd = item ? item->as_dictionary_value() : nullptr;
        if (!bd) {
          continue;
        }
        const auto nm = bd->lookup_str("name");
        if (!nm || nm->is_empty()) {
          continue;
        }
        DuCPBufferDesc out{};
        out.name = intern(std::string(*nm));
        out.scale = std::clamp(float(bd->lookup_double("scale").value_or(1.0)), 0.0625f, 1.0f);
        buffers.push_back(out);
      }
    }

    std::vector<DuCPSubPassDesc> passes;
    if (const ArrayValue *pass_arr = root->lookup_array("passes")) {
      for (const auto &item : pass_arr->elements()) {
        const DictionaryValue *pd = item ? item->as_dictionary_value() : nullptr;
        if (!pd) {
          continue;
        }
        const auto sh = pd->lookup_str("shader");
        if (!sh || sh->is_empty()) {
          continue;
        }
        DuCPSubPassDesc out{};
        out.shader_path = intern((cp_dir / std::string(*sh)).string());
        if (const auto def = pd->lookup_str("define")) {
          if (!def->is_empty()) {
            out.define_name = intern(std::string(*def));
          }
        }
        if (const ArrayValue *in_arr = pd->lookup_array("inputs")) {
          auto elems = in_arr->elements();
          for (int i = 0; i < 3 && i < elems.size(); i++) {
            if (const auto *sv = elems[i]->as_string_value()) {
              out.inputs[i] = intern(sv->value());
            }
          }
        }
        if (!out.inputs[0]) {
          out.inputs[0] = intern("SCENE");
        }
        if (const auto o = pd->lookup_str("output")) {
          out.output = intern(std::string(*o));
        }
        else {
          out.output = intern("SCENE");
        }
        passes.push_back(out);
      }
    }
    else if (const auto shader_opt = root->lookup_str("shader")) {
      /* v1 single-pass backwards compatibility */
      if (!shader_opt->is_empty()) {
        DuCPSubPassDesc out{};
        out.shader_path = intern((cp_dir / std::string(*shader_opt)).string());
        out.inputs[0] = intern("SCENE");
        out.output = intern("SCENE");
        passes.push_back(out);
      }
    }

    if (passes.empty()) {
      continue;
    }

    DuCPManifestDesc desc{};
    desc.id = id_str.c_str();
    desc.toggle_prop = toggle_str.c_str();
    desc.json_path = json_path_str.c_str();
    desc.stage = stage;
    desc.order = int(root->lookup_int("order").value_or(100));
    desc.needs_gbuffer = root->lookup_bool("needs_gbuffer").value_or(false);
    desc.needs_history = root->lookup_bool("needs_history").value_or(false);
    desc.eevee_only = root->lookup_bool("eevee_only").value_or(stage == DU_STAGE_AFTER_OPAQUE);
    desc.params = params.data();
    desc.param_count = int(params.size());
    desc.textures = textures.data();
    desc.texture_count = int(textures.size());
    desc.buffers = buffers.data();
    desc.buffer_count = int(buffers.size());
    desc.passes = passes.data();
    desc.pass_count = int(passes.size());

    visit_fn(&desc, user_data);
  }
}

static DuCoreHostAPI g_host_api = {
    DU_CORE_FX_ABI_VERSION,
    host_program_dir_get,
    host_get_pp_group,
    host_idp_bool,
    host_idp_int,
    host_idp_float,
    host_idp_float_vec,
    host_idp_acquire_image_gpu_tex,
    host_scene_time_get,
    host_shader_get_static,
    host_shader_compile_pygpu_compute,
    host_shader_free,
    host_shader_bind,
    host_shader_unbind,
    host_compute_dispatch,
    host_tex_create_2d,
    host_tex_create_3d,
    host_tex_create_2d_array,
    host_tex_free,
    host_tex_width,
    host_tex_height,
    host_tex_update_ubytes,
    host_tex_copy,
    host_tex_bind_ex,
    host_tex_image_bind,
    host_tex_image_unbind_all,
    host_ubo_create,
    host_ubo_update,
    host_ubo_bind,
    host_ubo_free,
    host_memory_barrier,
    host_debug_group_begin,
    host_debug_group_end,
    host_load_disk_image_rgba8,
    host_free_disk_image,
    host_parse_custom_pass_manifests,
};

/* -------------------------------------------------------------------- */
/* Shadow-Copy Dynamic Loader (Windows)                                 */
/* -------------------------------------------------------------------- */

static std::mutex g_dll_mutex;
#ifdef _WIN32
static HMODULE g_dll_module = nullptr;
#endif
static const DuCorePluginExports *g_exports = nullptr;
static std::string g_shadow_path;
static int64_t g_loaded_mtime_ns = 0;
static uint64_t g_loaded_size = 0;
static uint64_t g_load_seq = 0;

static std::filesystem::path find_dll_source_path()
{
  namespace fs = std::filesystem;
  std::error_code ec;
  const fs::path prog_dir(BKE_appdir_program_dir());
  const fs::path primary = prog_dir / "du_core_fx.dll";
  if (fs::is_regular_file(primary, ec)) {
    return primary;
  }
  ec.clear();
  const fs::path fallback = (prog_dir / ".." / "build" / "bin" / "du_core_fx.dll").lexically_normal();
  if (fs::is_regular_file(fallback, ec)) {
    return fallback;
  }
  return {};
}

static bool get_file_sig(const std::filesystem::path &p, int64_t &r_mtime_ns, uint64_t &r_size)
{
  namespace fs = std::filesystem;
  std::error_code ec;
  const auto mt = fs::last_write_time(p, ec);
  if (ec) {
    return false;
  }
  const auto sz = fs::file_size(p, ec);
  if (ec) {
    return false;
  }
  r_mtime_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(mt.time_since_epoch()).count();
  r_size = uint64_t(sz);
  return true;
}

static void unload_locked()
{
#ifdef _WIN32
  if (g_exports && g_exports->on_unload) {
    g_exports->on_unload();
  }
  g_exports = nullptr;
  if (g_dll_module) {
    FreeLibrary(g_dll_module);
    g_dll_module = nullptr;
  }
  if (!g_shadow_path.empty()) {
    std::error_code ec;
    std::filesystem::remove(g_shadow_path, ec);
    g_shadow_path.clear();
  }
  g_loaded_mtime_ns = 0;
  g_loaded_size = 0;
#endif
}

static void load_locked(bool force_reload)
{
#ifdef _WIN32
  namespace fs = std::filesystem;
  const fs::path src = find_dll_source_path();
  if (src.empty()) {
    return;
  }
  int64_t mt = 0;
  uint64_t sz = 0;
  if (!get_file_sig(src, mt, sz)) {
    return;
  }
  if (g_exports != nullptr && !force_reload && mt == g_loaded_mtime_ns && sz == g_loaded_size) {
    return;
  }
  if (g_exports != nullptr && mt == g_loaded_mtime_ns && sz == g_loaded_size) {
    if (g_exports->on_hot_reload) {
      g_exports->on_hot_reload();
    }
    return;
  }

  /* Shadow-copy before LoadLibraryW so du_core_fx.dll is never locked on disk. */
  std::error_code ec;
  const fs::path cache_dir = fs::path(BKE_appdir_program_dir()) / ".du_fx_cache";
  fs::create_directories(cache_dir, ec);
  ec.clear();

  const uint64_t pid = uint64_t(GetCurrentProcessId());
  const uint64_t seq = ++g_load_seq;
  const fs::path shadow = cache_dir /
                          ("du_core_fx_" + std::to_string(pid) + "_" + std::to_string(seq) +
                           ".dll");

  fs::copy_file(src, shadow, fs::copy_options::overwrite_existing, ec);
  if (ec) {
    std::cerr << "du_core_host: shadow copy failed: " << ec.message() << std::endl;
    return;
  }

  HMODULE new_mod = LoadLibraryW(shadow.wstring().c_str());
  if (!new_mod) {
    std::cerr << "du_core_host: LoadLibraryW failed for " << shadow.string() << std::endl;
    fs::remove(shadow, ec);
    return;
  }

  auto get_exports_fn = reinterpret_cast<DuCoreFxGetExportsFn>(
      GetProcAddress(new_mod, "du_core_fx_get_exports"));
  if (!get_exports_fn) {
    std::cerr << "du_core_host: missing du_core_fx_get_exports symbol" << std::endl;
    FreeLibrary(new_mod);
    fs::remove(shadow, ec);
    return;
  }

  const DuCorePluginExports *new_exports = get_exports_fn(&g_host_api);
  if (!new_exports || new_exports->abi_version != DU_CORE_FX_ABI_VERSION) {
    std::cerr << "du_core_host: ABI version mismatch" << std::endl;
    FreeLibrary(new_mod);
    fs::remove(shadow, ec);
    return;
  }

  /* Swap out old plugin cleanly. */
  unload_locked();

  g_dll_module = new_mod;
  g_exports = new_exports;
  g_shadow_path = shadow.string();
  g_loaded_mtime_ns = mt;
  g_loaded_size = sz;
#else
  (void)force_reload;
#endif
}

}  // namespace

const DuCorePluginExports *get_exports()
{
  std::lock_guard lock(g_dll_mutex);
  if (g_exports == nullptr) {
    load_locked(false);
  }
  return g_exports;
}

void reload_plugin()
{
  std::lock_guard lock(g_dll_mutex);
  load_locked(true);
}

static thread_local bool g_has_active_aux = false;
static thread_local DuFrameAuxContext g_active_aux{};
static gpu::Texture *g_debug_aov_tx = nullptr;
static int g_debug_aov_w = 0;
static int g_debug_aov_h = 0;
static gpu::Shader *g_decal_albedo_sh = nullptr;
static gpu::Texture *g_decal_albedo_tx = nullptr;
static int g_decal_albedo_w = 0;
static int g_decal_albedo_h = 0;
static gpu::Texture *g_decal_white_tx = nullptr;

static void free_decal_albedo_resources()
{
  if (g_decal_albedo_sh) {
    GPU_shader_free(g_decal_albedo_sh);
    g_decal_albedo_sh = nullptr;
  }
  if (g_decal_albedo_tx) {
    GPU_texture_free(g_decal_albedo_tx);
    g_decal_albedo_tx = nullptr;
    g_decal_albedo_w = 0;
    g_decal_albedo_h = 0;
  }
  if (g_decal_white_tx) {
    GPU_texture_free(g_decal_white_tx);
    g_decal_white_tx = nullptr;
  }
}

static void free_static_mbv_resources();
static void free_cycles_pv_resources();
static void free_cycles_ed_ao_shd_resources();
static void free_cycles_ve_fog_resources();

void unload_plugin()
{
  std::lock_guard lock(g_dll_mutex);
  if (g_debug_aov_tx) {
    GPU_texture_free(g_debug_aov_tx);
    g_debug_aov_tx = nullptr;
    g_debug_aov_w = 0;
    g_debug_aov_h = 0;
  }
  free_decal_albedo_resources();
  free_static_mbv_resources();
  free_cycles_pv_resources();
  free_cycles_ed_ao_shd_resources();
  free_cycles_ve_fog_resources();
  g_has_active_aux = false;
  g_active_aux = {};
  unload_locked();
  HostPPShaderCache::release();
}

bool is_pass_debug_enabled(const Scene *scene, bool use_evaluated)
{
  const DuIDPropHandle *pp = host_get_pp_group(reinterpret_cast<const DuSceneHandle *>(scene),
                                               use_evaluated);
  return pp != nullptr && host_idp_bool(pp, "use_pass_debug", false);
}

bool is_edge_detection_enabled(const Scene *scene, bool use_evaluated)
{
  const DuIDPropHandle *pp = host_get_pp_group(reinterpret_cast<const DuSceneHandle *>(scene),
                                               use_evaluated);
  if (!pp || !host_idp_bool(pp, "use_edge_detection", false)) {
    return false;
  }
  return host_idp_float(pp, "ed_intensity", 1.0f) > 1e-4f;
}

bool is_ed_decal_albedo_needed(const Scene *scene, bool use_evaluated)
{
  const DuIDPropHandle *pp = host_get_pp_group(reinterpret_cast<const DuSceneHandle *>(scene),
                                               use_evaluated);
  if (!pp || !host_idp_bool(pp, "use_edge_detection", false)) {
    return false;
  }
  if (host_idp_float(pp, "ed_intensity", 1.0f) <= 1e-4f) {
    return false;
  }
  /* 2 == EDGE_DETECTION_BLEND_REPLACE */
  if (host_idp_int(pp, "ed_blend_mode", 0) != 2) {
    return false;
  }
  return host_idp_bool(pp, "ed_show_decal_albedo", false) &&
         host_idp_float(pp, "ed_decal_albedo_opacity", 1.0f) > 1e-4f;
}

static bool host_ed_is_replace_mode(const DuIDPropHandle *pp_h)
{
  const IDProperty *pp = reinterpret_cast<const IDProperty *>(pp_h);
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, "ed_blend_mode");
  if (!p) {
    return false;
  }
  if (p->type == IDP_INT) {
    return IDP_int_get(p) == 2;
  }
  if (p->type == IDP_STRING) {
    const char *s = IDP_string_get(p);
    return s != nullptr && STREQ(s, "REPLACE");
  }
  return false;
}

bool is_ed_ao_shadow_needed(const Scene *scene, bool use_evaluated)
{
  const DuIDPropHandle *pp = host_get_pp_group(reinterpret_cast<const DuSceneHandle *>(scene),
                                               use_evaluated);
  if (!pp || !host_idp_bool(pp, "use_edge_detection", false)) {
    return false;
  }
  if (host_idp_float(pp, "ed_intensity", 1.0f) <= 1e-4f) {
    return false;
  }
  const bool is_replace = host_ed_is_replace_mode(pp);
  const bool use_ao = is_replace && host_idp_bool(pp, "ed_use_ao", false) &&
                      host_idp_float(pp, "ed_ao_opacity", 0.65f) > 1e-4f;
  const bool use_shd = is_replace && host_idp_bool(pp, "ed_use_shadows", false) &&
                       host_idp_float(pp, "ed_shadow_opacity", 0.55f) > 1e-4f;
  const bool use_se = host_idp_bool(pp, "ed_use_shadow_edges", false) &&
                      host_idp_float(pp, "ed_shadow_edge_strength", 1.0f) > 1e-4f;
  return use_ao || use_shd || use_se;
}

bool has_active_cycles_ve_fog(const Scene *scene)
{
  if (scene == nullptr || scene->world == nullptr) {
    return false;
  }
  const WorldVisualEnv &ve = scene->world->visual_env;
  const bool fog_on = (ve.override_flags & WO_VE_OV_FOG) != 0 &&
                      (ve.flags & WO_VE_EN_FOG) != 0 && (ve.lfog_opacity > 1e-4f);
  if (!fog_on) {
    return false;
  }
  if (ve.fog_mode == WO_VE_FOG_VOLUMETRIC) {
    return ve.fog_density > 1e-5f;
  }
  return ve.fog_mode == WO_VE_FOG_MIST || ve.fog_mode == WO_VE_FOG_LINEAR;
}

bool needs_cycles_aux_buffers(const Scene *scene, bool use_evaluated)
{
  if (is_pass_debug_enabled(scene, use_evaluated) ||
      is_edge_detection_enabled(scene, use_evaluated) ||
      has_active_motion_blur_volumes(scene, nullptr) ||
      has_active_perf_volumetrics(scene, nullptr) ||
      has_active_cycles_ve_fog(scene))
  {
    return true;
  }
  const DuCorePluginExports *fx = get_exports();
  if (!fx || !fx->query_custom_pass_requirements) {
    return false;
  }
  bool needs_gbuf = false;
  bool has_opq = false;
  bool has_fog = false;
  bool has_post = false;
  fx->query_custom_pass_requirements(reinterpret_cast<const DuSceneHandle *>(scene),
                                     use_evaluated,
                                     true,
                                     &needs_gbuf,
                                     &has_opq,
                                     &has_fog,
                                     &has_post);
  return has_fog || has_post;
}

static constexpr const char *kDecalAlbedoGLSL = R"GLSL(
float da_sat(float x) { return clamp(x, 0.0, 1.0); }
vec3 da_sat3(vec3 v) { return clamp(v, vec3(0.0), vec3(1.0)); }

float da_alpha_sharpness(float a, float sh) {
  if (sh <= 1.0) return a;
  float half_w = 0.5 / sh;
  return da_sat(smoothstep(0.5 - half_w, 0.5 + half_w, a));
}

float da_angle_fade(float start_c, float end_c, float c) {
  if (abs(start_c - end_c) < 1e-4) return (c >= start_c) ? 1.0 : 0.0;
  return da_sat((c - start_c) / (end_c - start_c));
}

float da_dist_fade(float start_d, float end_d, float d) {
  if (end_d <= start_d + 1e-4) return (d <= end_d) ? 1.0 : 0.0;
  return da_sat((end_d - d) / (end_d - start_d));
}

void main() {
  ivec2 pc = ivec2(gl_GlobalInvocationID.xy);
  int w = da.screen.x;
  int h = da.screen.y;
  if (pc.x >= w || pc.y >= h) return;

  vec4 prev = texelFetch(da_prev_tx, pc, 0);
  float d_raw = texelFetch(da_depth_tx, pc, 0).r;
  float d_std = 1.0 - d_raw;
  if (d_std >= 0.99999) {
    imageStore(da_out_img, pc, prev);
    return;
  }

  vec2 uv_scr = (vec2(pc) + 0.5) / vec2(max(w, 1), max(h, 1));
  vec4 clip = vec4(uv_scr * 2.0 - 1.0, d_std * 2.0 - 1.0, 1.0);
  vec4 vp = da.wininv * clip;
  vp /= max(abs(vp.w), 1e-6) * (vp.w < 0.0 ? -1.0 : 1.0);
  vec3 P = (da.viewinv * vp).xyz;
  vec3 cam_pos = da.viewinv[3].xyz;

  vec3 n_raw = texelFetch(da_normal_tx, pc, 0).xyz;
  vec3 geom_n = ((da.screen.z & 1) != 0) ? n_raw : (n_raw * 2.0 - 1.0);
  float nlsq = dot(geom_n, geom_n);
  geom_n = (nlsq > 1e-10) ? (geom_n * inversesqrt(nlsq)) : vec3(0.0, 0.0, 1.0);

  vec3 sz = max(da.size_opacity.xyz, vec3(1e-4));
  float opacity = da.size_opacity.w;
  vec3 p_local = (da.world_to_decal * vec4(P, 1.0)).xyz;
  vec3 pos_ds = p_local / sz + 0.5;
  if (pos_ds.x <= 0.0 || pos_ds.x >= 1.0 || pos_ds.y <= 0.0 || pos_ds.y >= 1.0 ||
      pos_ds.z <= 0.0 || pos_ds.z >= 1.0)
  {
    imageStore(da_out_img, pc, prev);
    return;
  }

  vec3 d_right = normalize(da.normal_to_world[0].xyz);
  vec3 d_up = normalize(da.normal_to_world[1].xyz);
  vec3 d_back = normalize(da.normal_to_world[2].xyz);
  vec3 n_local = normalize(vec3(dot(geom_n, d_right), dot(geom_n, d_up), dot(geom_n, d_back)));

  int flags0 = da.flags.x;
  uint tex_flags = uint(da.flags.y);
  uint affects = uint(da.flags.z);
  int alpha_ch = da.flags.w;
  if ((affects & 1u) == 0u) {
    imageStore(da_out_img, pc, prev);
    return;
  }

  bool is_triplanar = (flags0 & 2) != 0;
  bool is_triplanar_ws = (flags0 & 4) != 0;
  bool is_wrap = !is_triplanar && (flags0 & 1) != 0;

  vec2 uv_scale = da.uv_scale_bias.xy;
  vec2 uv_bias = da.uv_scale_bias.zw;
  vec2 decal_uv_ds = pos_ds.xy;
  if (is_wrap) {
    vec2 p_meters = p_local.xy;
    float depth_01 = 0.5 - p_local.z / sz.z;
    float d_meters = (depth_01 - da.proj_params0.y) * sz.z;
    vec2 n_xy = n_local.xy;
    float slope_align = dot(p_meters, n_xy);
    float front_weight = (d_meters >= 0.0) ? 1.0 : da_sat(-slope_align / max(0.05 * min(sz.x, sz.y), 1e-4));
    vec2 wrap_off = n_xy * ((d_meters * front_weight * da.proj_params0.x) / (1.0 + max(n_local.z, 0.0)));
    decal_uv_ds = (p_meters + wrap_off) / sz.xy + 0.5;
  }
  if (!is_triplanar && (decal_uv_ds.x <= 0.0 || decal_uv_ds.x >= 1.0 || decal_uv_ds.y <= 0.0 || decal_uv_ds.y >= 1.0)) {
    imageStore(da_out_img, pc, prev);
    return;
  }

  float fade = opacity;
  float edge_fade = da.pivot_edge_fade.w;
  if (edge_fade > 1e-4) {
    vec3 dist = vec3(min(decal_uv_ds.x, 1.0 - decal_uv_ds.x),
                     min(decal_uv_ds.y, 1.0 - decal_uv_ds.y),
                     min(pos_ds.z, 1.0 - pos_ds.z));
    if (is_triplanar) dist.xy = min(pos_ds.xy, 1.0 - pos_ds.xy);
    vec3 ef = smoothstep(vec3(0.0), vec3(1.0), da_sat3(dist / max(edge_fade * 0.5, 1e-4)));
    fade *= ef.x * ef.y * ef.z;
  }
  if ((flags0 & 32768) != 0) {
    fade *= da_angle_fade(da.fade_params.y, da.fade_params.x, dot(geom_n, d_back));
  }
  if (da.fade_params.z > 1e-3) {
    fade *= da_dist_fade(da.fade_params.z * da.fade_params.w, da.fade_params.z, length(P - cam_pos));
  }
  if (fade <= 1e-4) {
    imageStore(da_out_img, pc, prev);
    return;
  }

  vec4 tex_col = vec4(1.0);
  float cust_a = 1.0;
  if (is_triplanar) {
    vec2 tt = da.proj_params0.w == 0.0 && da.proj_params1.x == 0.0 ? vec2(1.0) : vec2(da.proj_params0.w, da.proj_params1.x);
    vec3 tc = is_triplanar_ws ? P : pos_ds;
    vec3 tn = is_triplanar_ws ? geom_n : n_local;
    vec3 tw = pow(max(abs(tn), vec3(1e-4)), vec3(da.proj_params0.z));
    tw /= (tw.x + tw.y + tw.z + 1e-5);
    vec2 ux = (tc.zy * uv_scale) * tt + uv_bias;
    vec2 uy = (tc.xz * uv_scale) * tt + uv_bias;
    vec2 uz = (tc.xy * uv_scale) * tt + uv_bias;
    if ((tex_flags & 1u) != 0u) {
      tex_col = texture(da_base_map, ux) * tw.x + texture(da_base_map, uy) * tw.y + texture(da_base_map, uz) * tw.z;
    }
    if ((flags0 & 8) != 0 && (tex_flags & 2u) != 0u) {
      vec4 ax = texture(da_alpha_map, ux) * tw.x + texture(da_alpha_map, uy) * tw.y + texture(da_alpha_map, uz) * tw.z;
      cust_a = (alpha_ch == 0) ? ax.r : ((alpha_ch == 1) ? ax.g : ((alpha_ch == 2) ? ax.b : ax.a));
    }
  } else {
    vec2 uv_m = decal_uv_ds * uv_scale + uv_bias;
    if ((tex_flags & 1u) != 0u) {
      tex_col = texture(da_base_map, uv_m);
    }
    if ((flags0 & 8) != 0 && (tex_flags & 2u) != 0u) {
      vec4 ax = texture(da_alpha_map, uv_m);
      cust_a = (alpha_ch == 0) ? ax.r : ((alpha_ch == 1) ? ax.g : ((alpha_ch == 2) ? ax.b : ax.a));
    }
  }

  vec3 rgb = tex_col.rgb * da.base_color.rgb;
  float a = ((flags0 & 8) != 0 && (tex_flags & 2u) != 0u) ? cust_a : tex_col.a;
  a = da_alpha_sharpness(da_sat(a * da.base_color.a * da.alpha_params.x), da.alpha_params.y);
  float w_cov = da_sat(a * fade * da.color_params.z);
  if (w_cov <= 1e-4) {
    imageStore(da_out_img, pc, prev);
    return;
  }
  if (abs(da.color_params.x - 1.0) > 1e-4) {
    rgb = pow(max(rgb, vec3(0.0)), vec3(da.color_params.x));
  }
  if (abs(da.color_params.y - 1.0) > 1e-4) {
    float lum = dot(rgb, vec3(0.2126729, 0.7151522, 0.0721750));
    rgb = mix(vec3(lum), rgb, da.color_params.y);
  }

  /* Premultiplied over compositing so overlapping decals stack cleanly. */
  vec3 out_rgb = rgb * w_cov + prev.rgb * (1.0 - w_cov);
  float out_a = w_cov + prev.a * (1.0 - w_cov);
  imageStore(da_out_img, pc, vec4(out_rgb, out_a));
}
)GLSL";

struct alignas(16) DecalAlbedoUBO {
  float wininv[16];
  float viewinv[16];
  float world_to_decal[16];
  float normal_to_world[16];
  float size_opacity[4];
  float pivot_edge_fade[4];
  float uv_scale_bias[4];
  float fade_params[4];
  float base_color[4];
  float alpha_params[4];
  float color_params[4];
  float proj_params0[4];
  float proj_params1[4];
  int screen[4];
  int flags[4];
};

static gpu::Shader *ensure_decal_albedo_shader()
{
  if (g_decal_albedo_sh) {
    return g_decal_albedo_sh;
  }
  const DuPySamplerBinding samplers[5] = {
      {0, DU_SAMP_FLOAT_2D, "da_prev_tx"},
      {1, DU_SAMP_DEPTH_2D, "da_depth_tx"},
      {2, DU_SAMP_FLOAT_2D, "da_normal_tx"},
      {3, DU_SAMP_FLOAT_2D, "da_base_map"},
      {4, DU_SAMP_FLOAT_2D, "da_alpha_map"},
  };
  DuPyComputeDesc desc{};
  desc.typedef_source =
      "struct DecalAlbedoData {\n"
      "  mat4 wininv;\n"
      "  mat4 viewinv;\n"
      "  mat4 world_to_decal;\n"
      "  mat4 normal_to_world;\n"
      "  vec4 size_opacity;\n"
      "  vec4 pivot_edge_fade;\n"
      "  vec4 uv_scale_bias;\n"
      "  vec4 fade_params;\n"
      "  vec4 base_color;\n"
      "  vec4 alpha_params;\n"
      "  vec4 color_params;\n"
      "  vec4 proj_params0;\n"
      "  vec4 proj_params1;\n"
      "  ivec4 screen;\n"
      "  ivec4 flags;\n"
      "};\n";
  desc.ubo_type_name = "DecalAlbedoData";
  desc.ubo_name = "da";
  desc.ubo_slot = 0;
  desc.samplers = samplers;
  desc.sampler_count = 5;
  desc.out_image_slot = 0;
  desc.out_image_name = "da_out_img";
  desc.local_size_x = 8;
  desc.local_size_y = 8;
  desc.local_size_z = 1;
  desc.compute_source = kDecalAlbedoGLSL;
  g_decal_albedo_sh = reinterpret_cast<gpu::Shader *>(host_shader_compile_pygpu_compute(&desc));
  return g_decal_albedo_sh;
}

gpu::Texture *render_decal_albedo(Depsgraph *depsgraph,
                                  const float winmat_arr[16],
                                  const float viewmat_arr[16],
                                  const float viewinv_arr[16],
                                  gpu::Texture *depth_tx,
                                  gpu::Texture *normal_tx,
                                  bool normal_is_signed,
                                  int width,
                                  int height,
                                  gpu::Texture *out_override)
{
  (void)viewmat_arr;
  if (width < 1 || height < 1) {
    return nullptr;
  }

  gpu::Texture *target = out_override;
  if (!target) {
    if (!g_decal_albedo_tx || g_decal_albedo_w != width || g_decal_albedo_h != height) {
      if (g_decal_albedo_tx) {
        GPU_texture_free(g_decal_albedo_tx);
      }
      g_decal_albedo_tx = GPU_texture_create_2d(
          "du_decal_albedo_tx",
          width,
          height,
          1,
          gpu::TextureFormat::SFLOAT_16_16_16_16,
          GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE |
              GPU_TEXTURE_USAGE_ATTACHMENT,
          nullptr);
      g_decal_albedo_w = width;
      g_decal_albedo_h = height;
    }
    target = g_decal_albedo_tx;
  }

  const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  GPU_texture_clear(target, GPU_DATA_FLOAT, zero);

  if (!depsgraph || !depth_tx || !normal_tx) {
    return target;
  }

  Vector<DecalProjectorEntry> projectors;
  Vector<const Collection *> collections;
  uint64_t topo_hash = 0;
  BKE_decal_collect_scene_projectors(depsgraph, projectors, collections, topo_hash);

  bool any_albedo = false;
  for (const DecalProjectorEntry &e : projectors) {
    if (e.params.size_opacity[3] > 1e-4f && (e.params.affects_flags & 1u) != 0u) {
      any_albedo = true;
      break;
    }
  }
  if (!any_albedo) {
    return target;
  }

  gpu::Shader *sh = ensure_decal_albedo_shader();
  if (!sh) {
    std::cerr << "DA_DBG: shader compile FAILED" << std::endl;
    return target;
  }
  if (!g_decal_white_tx) {
    const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    g_decal_white_tx = GPU_texture_create_2d("du_decal_white",
                                             1,
                                             1,
                                             1,
                                             gpu::TextureFormat::SFLOAT_16_16_16_16,
                                             GPU_TEXTURE_USAGE_SHADER_READ,
                                             white);
  }

  gpu::Texture *tmp = GPU_texture_create_2d("du_decal_albedo_tmp",
                                            width,
                                            height,
                                            1,
                                            gpu::TextureFormat::SFLOAT_16_16_16_16,
                                            GPU_TEXTURE_USAGE_SHADER_READ |
                                                GPU_TEXTURE_USAGE_SHADER_WRITE,
                                            nullptr);
  if (!tmp) {
    return target;
  }

  float4x4 winmat(reinterpret_cast<const float(*)[4]>(winmat_arr));
  float4x4 wininv = math::invert(winmat);
  gpu::UniformBuf *ubo = GPU_uniformbuf_create_ex(sizeof(DecalAlbedoUBO), nullptr, "du_da_ubo");
  const GPUSamplerState samp_lin_rep = {
      GPU_SAMPLER_FILTERING_LINEAR, GPU_SAMPLER_EXTEND_MODE_REPEAT, GPU_SAMPLER_EXTEND_MODE_REPEAT};
  const GPUSamplerState samp_near_clamp = GPUSamplerState::default_sampler();

  for (const DecalProjectorEntry &e : projectors) {
    if (e.params.size_opacity[3] <= 1e-4f || (e.params.affects_flags & 1u) == 0u) {
      continue;
    }
    DecalAlbedoUBO u{};
    std::memcpy(u.wininv, wininv.base_ptr(), sizeof(u.wininv));
    std::memcpy(u.viewinv, viewinv_arr, sizeof(u.viewinv));
    std::memcpy(u.world_to_decal, &e.params.world_to_decal[0][0], sizeof(u.world_to_decal));
    std::memcpy(u.normal_to_world, &e.params.normal_to_world[0][0], sizeof(u.normal_to_world));
    std::memcpy(u.size_opacity, e.params.size_opacity, sizeof(u.size_opacity));
    std::memcpy(u.pivot_edge_fade, e.params.pivot_edge_fade, sizeof(u.pivot_edge_fade));
    std::memcpy(u.uv_scale_bias, e.params.uv_scale_bias, sizeof(u.uv_scale_bias));
    std::memcpy(u.fade_params, e.params.fade_params, sizeof(u.fade_params));
    std::memcpy(u.base_color, e.params.base_color, sizeof(u.base_color));
    std::memcpy(u.alpha_params, e.params.alpha_params, sizeof(u.alpha_params));
    std::memcpy(u.color_params, e.params.color_params, sizeof(u.color_params));
    std::memcpy(u.proj_params0, e.params.proj_params0, sizeof(u.proj_params0));
    std::memcpy(u.proj_params1, e.params.proj_params1, sizeof(u.proj_params1));
    u.screen[0] = width;
    u.screen[1] = height;
    u.screen[2] = normal_is_signed ? 1 : 0;
    u.flags[0] = e.params.flags0;
    u.flags[1] = int(e.params.tex_flags);
    u.flags[2] = int(e.params.affects_flags);
    u.flags[3] = e.params.custom_alpha_channel;

    gpu::Texture *base_t = g_decal_white_tx;
    if (e.base_color_map) {
      Image *orig_img = DEG_get_original(e.base_color_map);
      gpu::Texture *img_t = BKE_image_acquire_gpu_texture(orig_img ? orig_img : e.base_color_map,
                                                          nullptr);
      if (img_t) {
        base_t = img_t;
      }
    }
    gpu::Texture *alpha_t = g_decal_white_tx;
    if (e.custom_alpha_map) {
      Image *orig_img = DEG_get_original(e.custom_alpha_map);
      gpu::Texture *img_t = BKE_image_acquire_gpu_texture(orig_img ? orig_img : e.custom_alpha_map,
                                                          nullptr);
      if (img_t) {
        alpha_t = img_t;
      }
    }

    GPU_uniformbuf_update(ubo, &u);
    GPU_shader_bind(sh);
    GPU_uniformbuf_bind(ubo, 0);
    GPU_texture_bind_ex(target, samp_near_clamp, 0);
    GPU_texture_bind_ex(depth_tx, samp_near_clamp, 1);
    GPU_texture_bind_ex(normal_tx, samp_near_clamp, 2);
    GPU_texture_bind_ex(base_t, samp_lin_rep, 3);
    GPU_texture_bind_ex(alpha_t, samp_lin_rep, 4);
    GPU_texture_image_bind(tmp, 0);
    GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
    GPU_compute_dispatch(sh, uint((width + 7) / 8), uint((height + 7) / 8), 1);
    GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_UPDATE |
                       GPU_BARRIER_TEXTURE_FETCH);
    GPU_texture_image_unbind_all();
    GPU_texture_copy(target, tmp);
    GPU_memory_barrier(GPU_BARRIER_TEXTURE_UPDATE | GPU_BARRIER_TEXTURE_FETCH);
  }

  GPU_shader_unbind();
  GPU_uniformbuf_free(ubo);
  GPU_texture_free(tmp);
  return target;
}

/* -------------------------------------------------------------------- */
/* Static Motion Blur Volumes (Hybrid EEVEE + Cycles, Viewport & F12)   */
/* -------------------------------------------------------------------- */

static constexpr int MBV_MAX_VOLUMES = 64;
static constexpr int MBV_TILE_SIZE = 16;

struct alignas(16) MBVVolumeGPU {
  float world_to_vol[16];
  float center_strength[4]; /* xyz: center_ws, w: strength */
  float dir_falloff[4];     /* xyz: dir_ws (signed), w: falloff */
  uint32_t meta[4];         /* x: shape, y: dir_mode, z: blend | (link << 8), w: coll_bit */
};

struct alignas(16) MBVFieldUBO {
  float winmat[16];
  float wininv[16];
  float viewmat[16];
  float viewinv[16];
  float params0[4]; /* x: max_blur_px, y: depth_scale, z: gather_steps, w: 0 */
  int32_t screen[4]; /* x: w, y: h, z: vol_count, w: has_coll_mask */
  MBVVolumeGPU vols[MBV_MAX_VOLUMES];
};

struct alignas(16) MBVTileUBO {
  int32_t screen[4]; /* x: full_w, y: full_h, z: tile_w, w: tile_h */
  float params[4];   /* x: max_blur_px, y: depth_scale, z: gather_steps, w: 0 */
};

struct alignas(16) MBVMaskUBO {
  float mvp[16];
  uint32_t meta[4];
};

static gpu::Shader *g_mbv_mask_sh = nullptr;
static gpu::Shader *g_mbv_vel_sh = nullptr;
static gpu::Shader *g_mbv_vel_prep_sh = nullptr;
static gpu::Shader *g_mbv_tile_max_sh = nullptr;
static gpu::Shader *g_mbv_tile_dil_sh = nullptr;
static gpu::Shader *g_mbv_gather_sh = nullptr;
static gpu::Texture *g_mbv_dummy_u32_tx = nullptr;
static gpu::Texture *g_mbv_coll_mask_tx = nullptr;
static gpu::Texture *g_mbv_coll_depth_tx = nullptr;
static gpu::Texture *g_mbv_vel_raw_tx = nullptr;
static gpu::Texture *g_mbv_vel_tx = nullptr;
static gpu::Texture *g_mbv_src_copy_tx = nullptr;
static gpu::Texture *g_mbv_tile0_tx = nullptr;
static gpu::Texture *g_mbv_tile1_tx = nullptr;
static int g_mbv_w = 0;
static int g_mbv_h = 0;
static int g_mbv_tw = 0;
static int g_mbv_th = 0;

static void free_idle_mbv_textures()
{
  auto free_tx = [](gpu::Texture *&t) {
    if (t) {
      GPU_texture_free(t);
      t = nullptr;
    }
  };
  free_tx(g_mbv_dummy_u32_tx);
  free_tx(g_mbv_coll_mask_tx);
  free_tx(g_mbv_coll_depth_tx);
  free_tx(g_mbv_vel_raw_tx);
  free_tx(g_mbv_vel_tx);
  free_tx(g_mbv_src_copy_tx);
  free_tx(g_mbv_tile0_tx);
  free_tx(g_mbv_tile1_tx);
  g_mbv_w = g_mbv_h = g_mbv_tw = g_mbv_th = 0;
}

static void free_static_mbv_resources()
{
  auto free_sh = [](gpu::Shader *&s) {
    if (s) {
      GPU_shader_free(s);
      s = nullptr;
    }
  };
  free_sh(g_mbv_mask_sh);
  free_sh(g_mbv_vel_sh);
  free_sh(g_mbv_vel_prep_sh);
  free_sh(g_mbv_tile_max_sh);
  free_sh(g_mbv_tile_dil_sh);
  free_sh(g_mbv_gather_sh);
  free_idle_mbv_textures();
}

static const IDProperty *mbv_get_object_group(const Object *ob)
{
  if (!ob) {
    return nullptr;
  }
  const Object *orig = DEG_get_original(const_cast<Object *>(ob));
  const Object *src = orig ? orig : ob;
  const IDProperty *root = IDP_GetProperties(const_cast<ID *>(&src->id));
  if (root) {
    const IDProperty *g = IDP_GetPropertyFromGroup_null(root, "motion_blur_volume");
    if (g && g->type == IDP_GROUP) {
      return g;
    }
  }
  const IDProperty *sys_root = IDP_ID_system_properties_get(const_cast<ID *>(&src->id));
  if (sys_root) {
    const IDProperty *g = IDP_GetPropertyFromGroup_null(sys_root, "motion_blur_volume");
    if (g && g->type == IDP_GROUP) {
      return g;
    }
  }
  return nullptr;
}

/* -------------------------------------------------------------------- */
/* Cycles Edge Detection AO & Albedo-Free Shadow Pass                   */
/* -------------------------------------------------------------------- */

static constexpr int CYC_ED_MAX_LIGHTS = 12;

static gpu::Shader *g_cyc_ed_ao_shd_sh = nullptr;
static gpu::Shader *g_cyc_ed_ao_shd_filt_sh = nullptr;
static gpu::UniformBuf *g_cyc_ed_ao_shd_ubo = nullptr;
static gpu::Texture *g_cyc_ed_ao_shd_raw_tx = nullptr;
static gpu::Texture *g_cyc_ed_ao_shd_tx = nullptr;
static gpu::Texture *g_cyc_ed_white_tx = nullptr;
static int g_cyc_ed_ao_shd_w = 0;
static int g_cyc_ed_ao_shd_h = 0;

static void free_cycles_ed_ao_shd_resources()
{
  if (g_cyc_ed_ao_shd_sh) {
    GPU_shader_free(g_cyc_ed_ao_shd_sh);
    g_cyc_ed_ao_shd_sh = nullptr;
  }
  if (g_cyc_ed_ao_shd_filt_sh) {
    GPU_shader_free(g_cyc_ed_ao_shd_filt_sh);
    g_cyc_ed_ao_shd_filt_sh = nullptr;
  }
  if (g_cyc_ed_ao_shd_ubo) {
    GPU_uniformbuf_free(g_cyc_ed_ao_shd_ubo);
    g_cyc_ed_ao_shd_ubo = nullptr;
  }
  if (g_cyc_ed_ao_shd_raw_tx) {
    GPU_texture_free(g_cyc_ed_ao_shd_raw_tx);
    g_cyc_ed_ao_shd_raw_tx = nullptr;
  }
  if (g_cyc_ed_ao_shd_tx) {
    GPU_texture_free(g_cyc_ed_ao_shd_tx);
    g_cyc_ed_ao_shd_tx = nullptr;
  }
  if (g_cyc_ed_white_tx) {
    GPU_texture_free(g_cyc_ed_white_tx);
    g_cyc_ed_white_tx = nullptr;
  }
  g_cyc_ed_ao_shd_w = 0;
  g_cyc_ed_ao_shd_h = 0;
}

static constexpr const char *kCyclesEdAOShadowGLSL = R"GLSL(
ivec2 edc_clamp(ivec2 c, ivec2 sz) { return clamp(c, ivec2(0), sz - ivec2(1)); }

float edc_depth_std(ivec2 c, ivec2 sz) {
  return 1.0 - texelFetch(edc_depth_tx, edc_clamp(c, sz), 0).r;
}

bool edc_is_sky(float d_std) { return d_std >= 0.999999; }

vec3 edc_reconstruct_view(vec2 uv, float d_std) {
  vec4 clip = vec4(uv * 2.0 - 1.0, d_std * 2.0 - 1.0, 1.0);
  vec4 vp = edc.wininv * clip;
  float w = (abs(vp.w) > 1e-6) ? vp.w : 1e-6;
  return vp.xyz / w;
}

vec3 edc_load_norm(ivec2 c, ivec2 sz) {
  vec3 raw = texelFetch(edc_normal_tx, edc_clamp(c, sz), 0).xyz;
  vec3 n = ((edc.screen.z & 1) != 0) ? raw : (raw * 2.0 - 1.0);
  float lsq = dot(n, n);
  return (lsq > 1e-8) ? (n * inversesqrt(lsq)) : vec3(0.0, 0.0, 1.0);
}

float edc_gtao(ivec2 pc, ivec2 sz, vec2 inv_sz, vec3 vP, vec3 vN, float radius_ws) {
  float lin_z = max(-vP.z, 1e-3);
  bool is_persp = abs(edc.winmat[3][3]) < 0.5;
  float proj_px = abs(edc.winmat[0][0]) * 0.5 * float(sz.x);
  float px_rad = is_persp ? (radius_ws * proj_px / lin_z) : (radius_ws * proj_px);
  px_rad = clamp(px_rad, 3.0, min(float(sz.y) * 0.2, 128.0));
  float ign = fract(52.9829189 * fract(0.06711056 * float(pc.x) + 0.00583715 * float(pc.y)));
  float base_ang = ign * 3.14159265;
  float inv_rad = 1.0 / max(radius_ws, 0.01);
  float vis = 0.0;
  for (int d = 0; d < 4; d++) {
    float ang = base_ang + float(d) * 0.78539816;
    vec2 dir = vec2(cos(ang), sin(ang));
    float mp = 0.0, mn = 0.0;
    for (int s = 1; s <= 4; s++) {
      float t = (float(s) - 0.35 + ign * 0.35) * 0.25;
      vec2 off = dir * (t * px_rad);
      for (int side = 0; side < 2; side++) {
        float sgn = (side == 0) ? 1.0 : -1.0;
        ivec2 sc = edc_clamp(pc + ivec2(round(off * sgn)), sz);
        float sd = edc_depth_std(sc, sz);
        if (edc_is_sky(sd)) continue;
        vec2 suv = (vec2(sc) + 0.5) * inv_sz;
        vec3 delta = edc_reconstruct_view(suv, sd) - vP;
        float dist = length(delta);
        if (dist <= 1e-3 || dist >= radius_ws * 2.5) continue;
        float occ = max(dot(delta / dist, vN) - 0.04, 0.0) * clamp(1.0 - dist * inv_rad * 0.65, 0.0, 1.0);
        if (side == 0) mp = max(mp, occ);
        else mn = max(mn, occ);
      }
    }
    vis += 1.0 - 0.5 * (mp + mn);
  }
  return clamp(vis * 0.25, 0.0, 1.0);
}

float edc_trace_ss_shadow(ivec2 sz, vec3 P_orig, vec3 L, float max_dist, float lin_z) {
  vec4 v0 = edc.viewmat * vec4(P_orig, 1.0);
  vec4 v1 = edc.viewmat * vec4(P_orig + L * max_dist, 1.0);
  vec4 c0 = edc.winmat * v0;
  vec4 c1 = edc.winmat * v1;
  if (c0.w <= 1e-5) return 1.0;
  float max_t = 1.0;
  if (c1.w <= 0.05) {
    max_t = clamp((c0.w - 0.05) / max(c0.w - c1.w, 1e-5), 0.0, 1.0);
  }
  float base_thick = clamp(max_dist * 0.04, 0.04, 0.85);
  float dither = fract(52.9829189 * fract(0.06711056 * float(gl_GlobalInvocationID.x) +
                                          0.00583715 * float(gl_GlobalInvocationID.y)));
  for (int i = 1; i <= 24; i++) {
    float t = ((float(i) - 0.5 + dither * 0.5) / 24.0) * max_t;
    vec4 ct = mix(c0, c1, t);
    if (ct.w <= 1e-5) continue;
    vec3 ndc = ct.xyz / ct.w;
    vec2 uv = ndc.xy * 0.5 + 0.5;
    if (uv.x < 0.0 || uv.y < 0.0 || uv.x > 1.0 || uv.y > 1.0) break;
    ivec2 sp = edc_clamp(ivec2(uv * vec2(sz)), sz);
    float sd = edc_depth_std(sp, sz);
    if (edc_is_sky(sd)) continue;
    float z_scene = max(-edc_reconstruct_view((vec2(sp) + 0.5) / vec2(sz), sd).z, 1e-3);
    float z_ray = max(-mix(v0.z, v1.z, t), 1e-3);
    float dz = z_ray - z_scene;
    float thick = base_thick + z_ray * 0.025;
    if (dz > max(0.015, lin_z * 0.004) && dz < thick) {
      return 0.0;
    }
  }
  return 1.0;
}

void main() {
  ivec2 pc = ivec2(gl_GlobalInvocationID.xy);
  ivec2 sz = edc.screen.xy;
  if (pc.x >= sz.x || pc.y >= sz.y) return;

  float d_std = edc_depth_std(pc, sz);
  if (edc_is_sky(d_std)) {
    imageStore(edc_out_img, pc, vec4(1.0, 1.0, 1.0, 1e5));
    return;
  }

  vec2 inv_sz = 1.0 / vec2(max(sz, ivec2(1)));
  vec2 uv = (vec2(pc) + 0.5) * inv_sz;
  vec3 vP = edc_reconstruct_view(uv, d_std);
  float lin_z = max(-vP.z, 1e-3);
  vec3 P = (edc.viewinv * vec4(vP, 1.0)).xyz;
  vec3 V = (abs(edc.winmat[3][3]) < 0.5) ? normalize(edc.viewinv[3].xyz - P) : normalize(edc.viewinv[2].xyz);
  vec3 N = edc_load_norm(pc, sz);
  if (dot(N, V) < 0.0) N = -N;

  int flags = edc.screen.w;
  float ao_vis = 1.0;
  if ((flags & 2) != 0) {
    vec3 ao_s = max(texelFetch(edc_ao_pass_tx, pc, 0).rgb, vec3(0.0));
    ao_vis = clamp(dot(ao_s, vec3(0.2126, 0.7152, 0.0722)), 0.0, 1.0);
  } else if ((flags & 1) != 0) {
    vec3 vN = normalize((edc.viewmat * vec4(N, 0.0)).xyz);
    ao_vis = edc_gtao(pc, sz, inv_sz, vP, vN, max(edc.params.x, 0.05));
  }

  float shade_factor = 1.0;
  float cast_vis = 1.0;
  bool want_shd = (flags & 8) != 0;
  if (want_shd) {
    bool has_f12_diff = (flags & 4) != 0;
    bool has_diff_surf = false;
    float f12_diff_lum = 0.0;
    if (has_f12_diff) {
      vec3 dc = max(texelFetch(edc_diff_col_tx, pc, 0).rgb, vec3(0.0));
      vec3 dd = max(texelFetch(edc_diff_dir_tx, pc, 0).rgb, vec3(0.0));
      if (dot(dc, vec3(0.2126, 0.7152, 0.0722)) > 0.02) {
        has_diff_surf = true;
        f12_diff_lum = dot(dd, vec3(0.2126, 0.7152, 0.0722));
      }
    }

    int lcnt = clamp(edc.params.y > 0.5 ? int(edc.params.y + 0.5) : 0, 0, 12);
    float E_inc = 0.0;
    float E_lam = 0.0;
    float E_shd = 0.0;
    float E_cast = 0.0;

    for (int i = 0; i < lcnt; i++) {
      vec4 p0 = edc.lights[i * 3 + 0];
      vec4 p1 = edc.lights[i * 3 + 1];
      vec4 p2 = edc.lights[i * 3 + 2];
      int lt = int(p1.w + 0.5);
      vec3 L;
      float atten = 1.0;
      float max_d = 12.0;
      if (lt == 0) {
        L = normalize(p1.xyz);
        atten = 1.0 / 3.14159265;
        max_d = clamp(lin_z * 1.5, 4.0, 25.0);
      } else {
        vec3 to_l = p0.xyz - P;
        float dist = max(length(to_l), 1e-3);
        L = to_l / dist;
        if (dist > p0.w) continue;
        float rf = clamp(1.0 - (dist / max(p0.w, 0.1)) * (dist / max(p0.w, 0.1)), 0.0, 1.0);
        atten = (rf * rf) / (4.0 * 3.14159265 * max(dist * dist, 0.04));
        if (lt == 2) {
          float cd = dot(-L, normalize(p1.xyz));
          if (cd < p2.w) continue;
          atten *= smoothstep(p2.w, mix(p2.w, 1.0, 0.25), cd);
        }
        max_d = min(dist - 0.03, 18.0);
      }
      float l_lum = dot(max(p2.rgb, vec3(0.0)), vec3(0.2126, 0.7152, 0.0722)) * atten;
      if (l_lum <= 1e-7) continue;

      float ndl = max(dot(N, L), 0.0);
      float ng_t = smoothstep(-0.02, 0.08, dot(N, L));
      float S_l = 1.0;
      if (max_d > 0.05 && ndl > 0.005) {
        S_l = edc_trace_ss_shadow(sz, P + N * max(0.02, lin_z * 0.008), L, max_d, lin_z);
      } else if (ndl <= 0.005) {
        S_l = 0.0;
      }
      E_inc += l_lum;
      E_lam += l_lum * ndl;
      E_shd += l_lum * ndl * S_l;
      E_cast += l_lum * S_l * ng_t;
    }

    if (E_inc > 1e-6) {
      float cast_pure = clamp(E_cast / E_inc, 0.0, 1.0);
      if (has_diff_surf) {
        bool on_geom_edge = false;
        float z_jmp = max(lin_z * 0.04, 0.025);
        const ivec2 kOff4[4] = ivec2[4](ivec2(1, 0), ivec2(-1, 0), ivec2(0, 1), ivec2(0, -1));
        for (int k = 0; k < 4; k++) {
          ivec2 nc = edc_clamp(pc + kOff4[k], sz);
          float nd = edc_depth_std(nc, sz);
          if (edc_is_sky(nd)) { on_geom_edge = true; break; }
          float nz = max(-edc_reconstruct_view((vec2(nc) + 0.5) * inv_sz, nd).z, 1e-3);
          if (abs(nz - lin_z) > z_jmp || dot(edc_load_norm(nc, sz), N) < 0.82) {
            on_geom_edge = true;
            break;
          }
        }
        if (on_geom_edge) {
          shade_factor = clamp(E_shd / E_inc, 0.0, 1.0);
          cast_vis = cast_pure;
        } else {
          /* Cycles path-traced Diffuse Direct is already albedo-free irradiance! */
          shade_factor = clamp(f12_diff_lum / E_inc, 0.0, 1.0);
          float lam_r = E_lam / E_inc;
          float cast_diff = (E_lam > 1e-6) ? clamp(f12_diff_lum / E_lam, 0.0, 1.0) : cast_pure;
          cast_vis = mix(cast_pure, cast_diff, smoothstep(0.05, 0.18, lam_r)) *
                     smoothstep(0.0, 0.06, lam_r);
        }
      } else {
        shade_factor = clamp(E_shd / E_inc, 0.0, 1.0);
        cast_vis = cast_pure;
      }
    }
  }

  imageStore(edc_out_img, pc, vec4(ao_vis, shade_factor, cast_vis, lin_z));
}
)GLSL";

static constexpr const char *kCyclesEdAOShadowFilterGLSL = R"GLSL(
ivec2 edf_clamp(ivec2 c, ivec2 sz) { return clamp(c, ivec2(0), sz - ivec2(1)); }

vec3 edf_load_norm(ivec2 c, ivec2 sz) {
  vec3 raw = texelFetch(edc_normal_tx, edf_clamp(c, sz), 0).xyz;
  vec3 n = ((edc.screen.z & 1) != 0) ? raw : (raw * 2.0 - 1.0);
  float lsq = dot(n, n);
  return (lsq > 1e-8) ? (n * inversesqrt(lsq)) : vec3(0.0, 0.0, 1.0);
}

void main() {
  ivec2 pc = ivec2(gl_GlobalInvocationID.xy);
  ivec2 sz = edc.screen.xy;
  if (pc.x >= sz.x || pc.y >= sz.y) return;
  vec4 c0 = texelFetch(edc_raw_tx, pc, 0);
  if (c0.a >= 9e4) {
    imageStore(edc_out_img, pc, vec4(1.0, 1.0, 1.0, c0.a));
    return;
  }
  vec3 n0 = edf_load_norm(pc, sz);
  float z_tol = max(c0.a * 0.05, 0.03);
  vec3 sum_rgb = c0.rgb;
  float sum_w = 1.0;
  for (int dy = -1; dy <= 1; dy++) {
    for (int dx = -1; dx <= 1; dx++) {
      if (dx == 0 && dy == 0) continue;
      ivec2 sc = edf_clamp(pc + ivec2(dx, dy), sz);
      vec4 cs = texelFetch(edc_raw_tx, sc, 0);
      if (cs.a >= 9e4 || abs(cs.a - c0.a) >= z_tol) continue;
      vec3 ns = edf_load_norm(sc, sz);
      float wn = pow(max(dot(n0, ns), 0.0), 16.0);
      float kg = ((dx == 0) ? 1.0 : 0.5) * ((dy == 0) ? 1.0 : 0.5);
      float w = kg * wn;
      sum_rgb += cs.rgb * w;
      sum_w += w;
    }
  }
  imageStore(edc_out_img, pc, vec4(sum_rgb / sum_w, c0.a));
}
)GLSL";

struct alignas(16) CyclesEdAOShadowUBO {
  float winmat[16];
  float wininv[16];
  float viewmat[16];
  float viewinv[16];
  float lights[CYC_ED_MAX_LIGHTS * 3][4];
  float params[4]; /* x: ao_radius, y: light_count */
  int screen[4];   /* x: w, y: h, z: normal_signed, w: flags */
};

static bool ensure_cycles_ed_ao_shd_shaders()
{
  const char *typedef_src =
      "struct CyclesEdAOShdUBO {\n"
      "  mat4 winmat;\n"
      "  mat4 wininv;\n"
      "  mat4 viewmat;\n"
      "  mat4 viewinv;\n"
      "  vec4 lights[36];\n"
      "  vec4 params;\n"
      "  ivec4 screen;\n"
      "};\n";
  if (!g_cyc_ed_ao_shd_sh) {
    const DuPySamplerBinding samplers[5] = {
        {0, DU_SAMP_DEPTH_2D, "edc_depth_tx"},
        {1, DU_SAMP_FLOAT_2D, "edc_normal_tx"},
        {2, DU_SAMP_FLOAT_2D, "edc_ao_pass_tx"},
        {3, DU_SAMP_FLOAT_2D, "edc_diff_dir_tx"},
        {4, DU_SAMP_FLOAT_2D, "edc_diff_col_tx"},
    };
    DuPyComputeDesc desc{};
    desc.typedef_source = typedef_src;
    desc.ubo_type_name = "CyclesEdAOShdUBO";
    desc.ubo_name = "edc";
    desc.ubo_slot = 0;
    desc.samplers = samplers;
    desc.sampler_count = 5;
    desc.out_image_slot = 0;
    desc.out_image_name = "edc_out_img";
    desc.local_size_x = 8;
    desc.local_size_y = 8;
    desc.local_size_z = 1;
    desc.compute_source = kCyclesEdAOShadowGLSL;
    g_cyc_ed_ao_shd_sh = reinterpret_cast<gpu::Shader *>(host_shader_compile_pygpu_compute(&desc));
  }
  if (!g_cyc_ed_ao_shd_filt_sh) {
    const DuPySamplerBinding samplers[2] = {
        {0, DU_SAMP_FLOAT_2D, "edc_raw_tx"},
        {1, DU_SAMP_FLOAT_2D, "edc_normal_tx"},
    };
    DuPyComputeDesc desc{};
    desc.typedef_source = typedef_src;
    desc.ubo_type_name = "CyclesEdAOShdUBO";
    desc.ubo_name = "edc";
    desc.ubo_slot = 0;
    desc.samplers = samplers;
    desc.sampler_count = 2;
    desc.out_image_slot = 0;
    desc.out_image_name = "edc_out_img";
    desc.local_size_x = 8;
    desc.local_size_y = 8;
    desc.local_size_z = 1;
    desc.compute_source = kCyclesEdAOShadowFilterGLSL;
    g_cyc_ed_ao_shd_filt_sh = reinterpret_cast<gpu::Shader *>(
        host_shader_compile_pygpu_compute(&desc));
  }
  return g_cyc_ed_ao_shd_sh != nullptr && g_cyc_ed_ao_shd_filt_sh != nullptr;
}

gpu::Texture *render_cycles_ed_ao_shadow(Depsgraph *depsgraph,
                                         const Scene *scene,
                                         const float winmat_arr[16],
                                         const float wininv_arr[16],
                                         const float viewmat_arr[16],
                                         const float viewinv_arr[16],
                                         gpu::Texture *depth_tx,
                                         gpu::Texture *normal_tx,
                                         bool normal_is_signed,
                                         int width,
                                         int height,
                                         gpu::Texture *ao_pass_tx,
                                         gpu::Texture *diff_dir_tx,
                                         gpu::Texture *diff_col_tx)
{
  if (!scene || !depth_tx || !normal_tx || width < 1 || height < 1) {
    return nullptr;
  }
  if (!ensure_cycles_ed_ao_shd_shaders()) {
    return nullptr;
  }
  if (!g_cyc_ed_white_tx) {
    const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    g_cyc_ed_white_tx = GPU_texture_create_2d(
        "du_cyc_ed_white", 1, 1, 1, gpu::TextureFormat::SFLOAT_16_16_16_16, GPU_TEXTURE_USAGE_SHADER_READ, white);
  }
  if (!g_cyc_ed_ao_shd_tx || g_cyc_ed_ao_shd_w != width || g_cyc_ed_ao_shd_h != height) {
    if (g_cyc_ed_ao_shd_raw_tx) {
      GPU_texture_free(g_cyc_ed_ao_shd_raw_tx);
      g_cyc_ed_ao_shd_raw_tx = nullptr;
    }
    if (g_cyc_ed_ao_shd_tx) {
      GPU_texture_free(g_cyc_ed_ao_shd_tx);
      g_cyc_ed_ao_shd_tx = nullptr;
    }
    constexpr eGPUTextureUsage rw = GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE;
    g_cyc_ed_ao_shd_raw_tx = GPU_texture_create_2d(
        "du_cyc_ed_ao_shd_raw", width, height, 1, gpu::TextureFormat::SFLOAT_16_16_16_16, rw, nullptr);
    g_cyc_ed_ao_shd_tx = GPU_texture_create_2d(
        "du_cyc_ed_ao_shd", width, height, 1, gpu::TextureFormat::SFLOAT_16_16_16_16, rw, nullptr);
    if (!g_cyc_ed_ao_shd_raw_tx || !g_cyc_ed_ao_shd_tx) {
      g_cyc_ed_ao_shd_w = 0;
      g_cyc_ed_ao_shd_h = 0;
      return nullptr;
    }
    g_cyc_ed_ao_shd_w = width;
    g_cyc_ed_ao_shd_h = height;
  }

  const DuIDPropHandle *pp = host_get_pp_group(reinterpret_cast<const DuSceneHandle *>(scene),
                                               true);
  const float ao_radius = pp ? std::clamp(host_idp_float(pp, "ed_ao_radius", 0.75f), 0.05f, 10.0f) :
                               0.75f;
  const bool is_replace = pp && host_ed_is_replace_mode(pp);
  const bool want_ao = pp && is_replace && host_idp_bool(pp, "ed_use_ao", false) &&
                       host_idp_float(pp, "ed_ao_opacity", 0.65f) > 1e-4f;
  const bool want_shd = pp && ((is_replace && host_idp_bool(pp, "ed_use_shadows", false) &&
                                host_idp_float(pp, "ed_shadow_opacity", 0.55f) > 1e-4f) ||
                               (host_idp_bool(pp, "ed_use_shadow_edges", false) &&
                                host_idp_float(pp, "ed_shadow_edge_strength", 1.0f) > 1e-4f));

  CyclesEdAOShadowUBO u{};
  std::memcpy(u.winmat, winmat_arr, sizeof(u.winmat));
  std::memcpy(u.wininv, wininv_arr, sizeof(u.wininv));
  std::memcpy(u.viewmat, viewmat_arr, sizeof(u.viewmat));
  std::memcpy(u.viewinv, viewinv_arr, sizeof(u.viewinv));

  int lcnt = 0;
  if (depsgraph != nullptr && want_shd) {
    auto set_v4 = [](float dst[4], float x, float y, float z, float w) {
      dst[0] = x;
      dst[1] = y;
      dst[2] = z;
      dst[3] = w;
    };
    DEGObjectIterSettings deg_settings = {nullptr};
    deg_settings.depsgraph = depsgraph;
    deg_settings.flags = DEG_OBJECT_ITER_FOR_RENDER_ENGINE_FLAGS;
    /* Pass 1: directional suns first so bright suns always fit in CYC_ED_MAX_LIGHTS. */
    DEG_OBJECT_ITER_BEGIN (&deg_settings, ob) {
      if (lcnt >= CYC_ED_MAX_LIGHTS || !ob || ob->type != OB_LAMP || ob->data == nullptr) {
        continue;
      }
      const blender::Light *la = id_cast<const blender::Light *>(ob->data);
      if (la->type != LA_SUN) {
        continue;
      }
      const float raw_power = BKE_light_power(*la);
      if (raw_power <= 1e-5f) {
        continue;
      }
      float3 az = math::normalize(ob->object_to_world().z.xyz());
      if (math::length_squared(az) < 1e-8f) {
        az = float3(0.0f, 0.0f, 1.0f);
      }
      float3 col = BKE_light_color(*la);
      if (scene->world != nullptr) {
        float tint[3] = {1.0f, 1.0f, 1.0f};
        BKE_world_pbs_eval_sun_tint(scene->world->visual_env, az.z, tint);
        col = float3(col.x * tint[0], col.y * tint[1], col.z * tint[2]);
      }
      const int b = lcnt * 3;
      set_v4(u.lights[b + 0], 0.0f, 0.0f, 0.0f, 1e6f);
      set_v4(u.lights[b + 1], az.x, az.y, az.z, 0.0f);
      set_v4(u.lights[b + 2], col.x * raw_power, col.y * raw_power, col.z * raw_power, 0.0f);
      lcnt++;
    }
    DEG_OBJECT_ITER_END;

    DEG_OBJECT_ITER_BEGIN (&deg_settings, ob) {
      if (lcnt >= CYC_ED_MAX_LIGHTS || !ob || ob->type != OB_LAMP || ob->data == nullptr) {
        continue;
      }
      const blender::Light *la = id_cast<const blender::Light *>(ob->data);
      if (la->type == LA_SUN) {
        continue;
      }
      const float raw_power = BKE_light_power(*la);
      if (raw_power <= 1e-4f) {
        continue;
      }
      const float4x4 &ob_mat = ob->object_to_world();
      const float3 pos_ws = ob_mat.location();
      float3 az = math::normalize(ob_mat.z.xyz());
      if (math::length_squared(az) < 1e-8f) {
        az = float3(0.0f, 0.0f, 1.0f);
      }
      const float3 beam_dir = -az;
      const float3 col = BKE_light_color(*la);
      const float rng = (la->mode & LA_CUSTOM_ATTENUATION) ?
                            math::max(0.5f, la->att_dist) :
                            math::clamp(std::sqrt(raw_power / 0.01f), 2.0f, 250.0f);
      const int lt = (la->type == LA_SPOT) ? 2 : ((la->type == LA_AREA) ? 3 : 1);
      const float co = (la->type == LA_SPOT) ?
                           std::cos(math::clamp(la->spotsize * 0.5f, 0.01f, 1.55f)) :
                           0.0f;
      const int b = lcnt * 3;
      set_v4(u.lights[b + 0], pos_ws.x, pos_ws.y, pos_ws.z, rng);
      set_v4(u.lights[b + 1], beam_dir.x, beam_dir.y, beam_dir.z, float(lt));
      set_v4(u.lights[b + 2], col.x * raw_power, col.y * raw_power, col.z * raw_power, co);
      lcnt++;
    }
    DEG_OBJECT_ITER_END;
  }

  int flags = 0;
  if (want_ao) flags |= 1;
  /* Always use bounded-radius GTAO in Cycles (matches EEVEE & respects ed_ao_radius without
   * infinite-range room darkening or 16-SPP Monte-Carlo noise from SCE_PASS_AO). */
  if (want_shd && diff_dir_tx != nullptr && diff_col_tx != nullptr) flags |= 4;
  if (want_shd) flags |= 8;
  u.params[0] = ao_radius;
  u.params[1] = float(lcnt);
  u.screen[0] = width;
  u.screen[1] = height;
  u.screen[2] = normal_is_signed ? 1 : 0;
  u.screen[3] = flags;

  if (!g_cyc_ed_ao_shd_ubo) {
    g_cyc_ed_ao_shd_ubo = GPU_uniformbuf_create_ex(sizeof(u), &u, "du_cyc_ed_ao_shd_ubo");
  }
  else {
    GPU_uniformbuf_update(g_cyc_ed_ao_shd_ubo, &u);
  }
  gpu::UniformBuf *ubo = g_cyc_ed_ao_shd_ubo;
  const int gx = (width + 7) / 8;
  const int gy = (height + 7) / 8;
  const GPUSamplerState samp = GPUSamplerState::default_sampler();

  GPU_shader_bind(g_cyc_ed_ao_shd_sh);
  GPU_uniformbuf_bind(ubo, 0);
  GPU_texture_bind_ex(depth_tx, samp, 0);
  GPU_texture_bind_ex(normal_tx, samp, 1);
  GPU_texture_bind_ex(ao_pass_tx ? ao_pass_tx : g_cyc_ed_white_tx, samp, 2);
  GPU_texture_bind_ex(diff_dir_tx ? diff_dir_tx : g_cyc_ed_white_tx, samp, 3);
  GPU_texture_bind_ex(diff_col_tx ? diff_col_tx : g_cyc_ed_white_tx, samp, 4);
  GPU_texture_image_bind(g_cyc_ed_ao_shd_raw_tx, 0);
  GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
  GPU_compute_dispatch(g_cyc_ed_ao_shd_sh, gx, gy, 1);
  GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
  GPU_texture_image_unbind_all();

  GPU_shader_bind(g_cyc_ed_ao_shd_filt_sh);
  GPU_uniformbuf_bind(ubo, 0);
  GPU_texture_bind_ex(g_cyc_ed_ao_shd_raw_tx, samp, 0);
  GPU_texture_bind_ex(normal_tx, samp, 1);
  GPU_texture_image_bind(g_cyc_ed_ao_shd_tx, 0);
  GPU_compute_dispatch(g_cyc_ed_ao_shd_filt_sh, gx, gy, 1);
  GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
  GPU_texture_image_unbind_all();

  GPU_shader_unbind();
  return g_cyc_ed_ao_shd_tx;
}

bool has_active_motion_blur_volumes(const Scene *scene, Depsgraph *depsgraph)
{
  if (!scene || (scene->r.mode & R_MBLUR) == 0) {
    return false;
  }
  if (depsgraph != nullptr) {
    DEGObjectIterSettings settings = {nullptr};
    settings.depsgraph = depsgraph;
    settings.flags = DEG_OBJECT_ITER_FOR_RENDER_ENGINE_FLAGS;
    bool found = false;
    DEG_OBJECT_ITER_BEGIN (&settings, ob) {
      if (ob->type == OB_EMPTY && ob->empty_drawtype == OB_EMPTY_MOTION_BLUR) {
        found = true;
        break;
      }
    }
    DEG_OBJECT_ITER_END;
    return found;
  }
  Scene *orig = DEG_get_original(const_cast<Scene *>(scene));
  Scene *src = orig ? orig : const_cast<Scene *>(scene);
  bool found = false;
  FOREACH_SCENE_OBJECT_BEGIN (src, ob) {
    if (ob->type == OB_EMPTY && ob->empty_drawtype == OB_EMPTY_MOTION_BLUR &&
        ((ob->visibility_flag & OB_HIDE_VIEWPORT) == 0 ||
         (ob->visibility_flag & OB_HIDE_RENDER) == 0))
    {
      found = true;
      break;
    }
  }
  FOREACH_SCENE_OBJECT_END;
  return found;
}

static gpu::Shader *ensure_mbv_mask_shader()
{
  if (g_mbv_mask_sh) {
    return g_mbv_mask_sh;
  }
  using namespace blender::gpu::shader;
  static StageInterfaceInfo iface("mbv_mask_iface", "");
  static bool iface_init = false;
  if (!iface_init) {
    iface.smooth(Type::float2_t, "v_zw");
    iface_init = true;
  }
  ShaderCreateInfo info("pyGPU_Shader");
  info.typedef_source_generated =
      "struct MBVMaskUBO {\n"
      "  mat4 mvp;\n"
      "  uvec4 meta;\n"
      "};\n";
  info.uniform_buf(0, "MBVMaskUBO", "mbv_mask");
  info.sampler(0, ImageType::Depth2D, "mbv_depth_tx");
  info.vertex_in(0, Type::float3_t, "pos");
  info.vertex_out(iface);
  info.fragment_out(0, Type::uint_t, "out_mask");
  info.vertex_source_generated =
      "void main() {\n"
      "  vec4 cp = mbv_mask.mvp * vec4(pos, 1.0);\n"
      "  v_zw = cp.zw;\n"
      "  gl_Position = cp;\n"
      "}\n";
  info.fragment_source_generated =
      "void main() {\n"
      "  if (mbv_mask.meta.y != 0u) {\n"
      "    float d_raw_scene = texelFetch(mbv_depth_tx, ivec2(gl_FragCoord.xy), 0).r;\n"
      "    float d_std_frag = (v_zw.x / max(abs(v_zw.y), 1e-6) * (v_zw.y < 0.0 ? -1.0 : 1.0)) * 0.5 + 0.5;\n"
      "    float d_raw_frag = 1.0 - d_std_frag;\n"
      "    if (d_raw_scene <= 1e-7 || abs(d_raw_frag - d_raw_scene) > max(d_raw_scene * 0.025, 2e-5)) {\n"
      "      discard;\n"
      "    }\n"
      "  }\n"
      "  out_mask = mbv_mask.meta.x;\n"
      "}\n";
  g_mbv_mask_sh = GPU_shader_create_from_info_python(
      reinterpret_cast<const GPUShaderCreateInfo *>(&info));
  return g_mbv_mask_sh;
}

static constexpr const char *kMBVVelGLSL = R"GLSL(
void main() {
  ivec2 pc = ivec2(gl_GlobalInvocationID.xy);
  int w = mbv.screen.x;
  int h = mbv.screen.y;
  if (pc.x >= w || pc.y >= h) return;

  float d_raw = texelFetch(mbv_depth_tx, pc, 0).r;
  float d_std = 1.0 - d_raw;
  if (d_std >= 0.99999) {
    imageStore(mbv_vel_img, pc, vec4(0.0, 0.0, 1e4, 0.0));
    return;
  }

  vec2 uv0 = (vec2(pc) + 0.5) / vec2(max(w, 1), max(h, 1));
  vec4 clip0 = vec4(uv0 * 2.0 - 1.0, d_std * 2.0 - 1.0, 1.0);
  vec4 vp0 = mbv.wininv * clip0;
  vp0 /= max(abs(vp0.w), 1e-6) * (vp0.w < 0.0 ? -1.0 : 1.0);
  float lin_z = max(-vp0.z, 1e-3);
  vec3 P_ws = (mbv.viewinv * vp0).xyz;

  uint obj_coll_bits = (mbv.screen.w != 0) ? texelFetch(mbv_coll_mask_tx, pc, 0).r : 0u;
  bool excluded_by_coll = false;

  vec3 world_vel = vec3(0.0);
  int count = mbv.screen.z;
  for (int i = 0; i < count; i++) {
    uint coll_bit = mbv.vols[i].meta.w;
    if (coll_bit != 0u) {
      bool in_coll = (obj_coll_bits & coll_bit) != 0u;
      uint link_mode = (mbv.vols[i].meta.z >> 8u) & 0xFFu;
      if ((link_mode == 0u && !in_coll) || (link_mode == 1u && in_coll)) {
        excluded_by_coll = true;
        continue;
      }
    }

    vec3 p_loc = (mbv.vols[i].world_to_vol * vec4(P_ws, 1.0)).xyz;
    uint shape = mbv.vols[i].meta.x & 0xFFFFu;
    float inner_r = clamp(float(mbv.vols[i].meta.x >> 16u) / 65535.0, 0.0, 0.999);
    float falloff = max(mbv.vols[i].dir_falloff.w, 0.0);
    float w_fall = 1.0;
    if (shape == 1u) {
      vec3 ap = abs(p_loc);
      if (max(ap.x, max(ap.y, ap.z)) >= 1.0) {
        continue;
      }
      if (falloff > 1e-4) {
        vec3 q = max(ap - vec3(inner_r), vec3(0.0)) / max(1.0 - inner_r, 1e-4);
        float d_out = length(q);
        if (d_out >= 1.0) {
          continue;
        }
        float t = clamp(1.0 - d_out, 0.0, 1.0);
        float s = t * t * t * (t * (t * 6.0 - 15.0) + 10.0);
        w_fall = pow(max(s, 0.0), falloff);
      }
    }
    else {
      float dist = length(p_loc);
      if (dist >= 1.0) {
        continue;
      }
      if (falloff > 1e-4 && dist > inner_r) {
        float t = clamp((1.0 - dist) / max(1.0 - inner_r, 1e-4), 0.0, 1.0);
        float s = t * t * t * (t * (t * 6.0 - 15.0) + 10.0);
        w_fall = pow(max(s, 0.0), falloff);
      }
    }
    if (w_fall <= 1e-5) {
      continue;
    }

    float str = max(mbv.vols[i].center_strength.w, 0.0);
    vec3 dir_ws = mbv.vols[i].dir_falloff.xyz;
    vec3 center_ws = mbv.vols[i].center_strength.xyz;
    uint dir_mode = mbv.vols[i].meta.y;

    vec3 v_full = vec3(0.0);
    if (dir_mode == 0u) {
      v_full = dir_ws * str;
    }
    else if (dir_mode == 1u) {
      vec3 to_p = P_ws - center_ws;
      float rl = length(to_p);
      vec3 rdir = (rl > 1e-4) ? (to_p / rl) : dir_ws;
      float inv_sgn = ((mbv.vols[i].meta.z & (1u << 16u)) != 0u) ? -1.0 : 1.0;
      v_full = (rdir * inv_sgn) * str;
    }
    else {
      vec3 rel = P_ws - center_ws;
      vec3 tang = cross(dir_ws, rel);
      v_full = tang * str;
    }

    uint blend_mode = mbv.vols[i].meta.z & 0xFFu;
    if (blend_mode == 0u) {
      world_vel += v_full * w_fall;
    }
    else if (blend_mode == 1u) {
      world_vel = mix(world_vel, v_full, w_fall);
    }
    else {
      float cur_spd = length(world_vel);
      if (cur_spd > 1e-5) {
        float sub_mag = length(v_full) * w_fall;
        float new_spd = max(cur_spd - sub_mag, 0.0);
        world_vel *= (new_spd / cur_spd);
      }
    }
  }

  vec2 vel_px = vec2(0.0);
  if (dot(world_vel, world_vel) > 1e-10) {
    vec3 P1 = P_ws + world_vel;
    vec4 vp1 = mbv.viewmat * vec4(P1, 1.0);
    if (mbv.winmat[3][3] == 0.0 && vp1.z > -0.05) {
      vp1.z = -0.05;
    }
    vec4 clip1 = mbv.winmat * vp1;
    if (abs(clip1.w) > 1e-5) {
      vec2 uv1 = (clip1.xy / clip1.w) * 0.5 + 0.5;
      vel_px = (uv1 - uv0) * vec2(float(w), float(h));
      float max_px = max(mbv.params0.x, 1.0);
      float vlen = length(vel_px);
      if (vlen > max_px) {
        vel_px *= max_px / vlen;
      }
    }
  }

  float w_flag = (dot(vel_px, vel_px) >= 0.25) ? 1.0 : (excluded_by_coll ? -1.0 : 0.0);
  imageStore(mbv_vel_img, pc, vec4(vel_px, lin_z, w_flag));
}
)GLSL";

/* Tags 1..2 px silhouette-discontinuity AA fringe pixels on the background side of any closer
 * 3D mesh edge (both excluded static occluders like characters and moving foreground meshes)
 * so EEVEE TAA / Cycles 1.5px Blackman-Harris AA edge colors are never smeared into blur rays. */
static constexpr const char *kMBVVelPrepGLSL = R"GLSL(
void main() {
  ivec2 pc = ivec2(gl_GlobalInvocationID.xy);
  int fw = tile.screen.x;
  int fh = tile.screen.y;
  if (pc.x >= fw || pc.y >= fh) return;

  vec4 v = texelFetch(mbv_vel_raw_tx, pc, 0);
  float z_c = v.z;
  float static_dz = max(z_c * 0.015, 0.020);
  float sil_jump = max(z_c * 0.14, 0.18);
  bool is_moving = (v.w >= 0.5);

  bool has_closer_static = false;
  bool has_closer_moving_sil = false;
  for (int dy = -1; dy <= 1; dy++) {
    for (int dx = -1; dx <= 1; dx++) {
      if (dx == 0 && dy == 0) continue;
      ivec2 nc = clamp(pc + ivec2(dx, dy), ivec2(0), ivec2(fw - 1, fh - 1));
      vec4 nv = texelFetch(mbv_vel_raw_tx, nc, 0);
      if (nv.w <= 0.0) {
        if (nv.z < z_c - static_dz) {
          has_closer_static = true;
        }
      }
      else if (!is_moving && nv.z < z_c * 0.86 - 0.08) {
        ivec2 oc = clamp(pc - ivec2(dx, dy), ivec2(0), ivec2(fw - 1, fh - 1));
        vec4 ov = texelFetch(mbv_vel_raw_tx, oc, 0);
        float z_pred = 2.0 * z_c - min(ov.z, z_c * 2.0);
        if (z_pred - nv.z > sil_jump) {
          has_closer_moving_sil = true;
        }
      }
    }
  }

  if (is_moving && has_closer_static) {
    v.w = 2.0;
  }
  else if (!is_moving && has_closer_moving_sil) {
    v.w = -2.0;
  }
  imageStore(mbv_vel_out_img, pc, v);
}
)GLSL";

static constexpr const char *kMBVTileMaxGLSL = R"GLSL(
void main() {
  ivec2 tc = ivec2(gl_GlobalInvocationID.xy);
  int tw = tile.screen.z;
  int th = tile.screen.w;
  if (tc.x >= tw || tc.y >= th) return;

  int fw = tile.screen.x;
  int fh = tile.screen.y;
  ivec2 base = tc * 16;
  float min_mov_z = 1e4;

  for (int dy = 0; dy < 16; dy++) {
    int py = base.y + dy;
    if (py >= fh) break;
    for (int dx = 0; dx < 16; dx++) {
      int px = base.x + dx;
      if (px >= fw) break;
      vec4 v = texelFetch(mbv_vel_tx, ivec2(px, py), 0);
      if (v.w >= 0.5) {
        min_mov_z = min(min_mov_z, v.z);
      }
    }
  }

  vec2 best_v = vec2(0.0);
  float best_len2 = 0.0;
  if (min_mov_z < 9999.0) {
    float fg_z_cap = min_mov_z * 1.30 + 0.25;
    for (int dy = 0; dy < 16; dy++) {
      int py = base.y + dy;
      if (py >= fh) break;
      for (int dx = 0; dx < 16; dx++) {
        int px = base.x + dx;
        if (px >= fw) break;
        vec4 v = texelFetch(mbv_vel_tx, ivec2(px, py), 0);
        if (v.w >= 0.5 && v.z <= fg_z_cap) {
          float l2 = dot(v.xy, v.xy);
          if (l2 > best_len2) {
            best_len2 = l2;
            best_v = v.xy;
          }
        }
      }
    }
  }
  imageStore(mbv_tile_img, tc, vec4(best_v, min_mov_z, sqrt(best_len2)));
}
)GLSL";

static constexpr const char *kMBVTileDilateGLSL = R"GLSL(
bool mbv_tile_reaches(ivec2 tc, ivec2 nc, vec4 tv) {
  if (tv.w < 0.5) return false;
  if (tc == nc) return true;
  vec2 dir = tv.xy / tv.w;
  vec2 delta_px = vec2(tc - nc) * 16.0;
  float along_px = abs(dot(delta_px, dir));
  float perp_px = length(delta_px - dir * dot(delta_px, dir));
  float reach_px = tv.w * 0.5;
  return (along_px <= reach_px + 22.0) && (perp_px <= 24.0 + 0.14 * along_px);
}

void main() {
  ivec2 tc = ivec2(gl_GlobalInvocationID.xy);
  int tw = tile.screen.z;
  int th = tile.screen.w;
  if (tc.x >= tw || tc.y >= th) return;

  int rad = clamp(int(ceil((tile.params.x * 0.5) / 16.0)) + 1, 2, 9);
  vec2 anchor_v = vec2(0.0);
  float best_score = 0.0;
  float best_len = 0.0;
  float best_z = 1e4;

  for (int dy = -rad; dy <= rad; dy++) {
    for (int dx = -rad; dx <= rad; dx++) {
      ivec2 nc = clamp(tc + ivec2(dx, dy), ivec2(0), ivec2(tw - 1, th - 1));
      vec4 tv = texelFetch(mbv_tile_in_tx, nc, 0);
      if (!mbv_tile_reaches(tc, nc, tv)) continue;
      float score = tv.w / max(pow(max(tv.z, 0.35), 0.75), 0.35);
      if (score > best_score) {
        best_score = score;
        best_len = tv.w;
        best_z = tv.z;
        anchor_v = tv.xy;
      }
    }
  }

  vec2 sum_dir = vec2(0.0);
  float sum_w = 0.0;
  float layer_max_len = best_len;
  if (best_len > 1e-3) {
    vec2 anchor_dir = anchor_v / best_len;
    float z_band = best_z * 1.45 + 0.35;
    for (int dy = -rad; dy <= rad; dy++) {
      for (int dx = -rad; dx <= rad; dx++) {
        ivec2 nc = clamp(tc + ivec2(dx, dy), ivec2(0), ivec2(tw - 1, th - 1));
        vec4 tv = texelFetch(mbv_tile_in_tx, nc, 0);
        if (tv.z > z_band || !mbv_tile_reaches(tc, nc, tv)) continue;
        layer_max_len = max(layer_max_len, tv.w);
        float ratio = clamp(tv.w / max(best_len, 1e-3), 0.0, 1.25);
        float dist_fall = exp(-float(dx * dx + dy * dy) * 0.14);
        float w = pow(ratio, 3.0) * dist_fall;
        vec2 td = tv.xy / tv.w;
        if (dot(td, anchor_dir) < 0.0) td = -td;
        sum_dir += td * w;
        sum_w += w;
      }
    }
  }
  vec2 out_v = (sum_w > 1e-5 && dot(sum_dir, sum_dir) > 1e-8) ?
                   (normalize(sum_dir) * layer_max_len) :
                   anchor_v;
  imageStore(mbv_tile_out_img, tc, vec4(out_v, best_z, length(out_v)));
}
)GLSL";

static constexpr const char *kMBVGatherGLSL = R"GLSL(
vec3 mbv_encode_hdr(vec3 c) {
  /* Scalar max-channel Reinhard encoding (K=16): preserves exact RGB hue ratios at any HDR
   * emissive intensity (prevents per-channel clamping from shifting bright orange toward green
   * over blue sky) while still taming extreme Cycles fireflies. */
  vec3 p = max(c, vec3(0.0));
  float m = max(p.r, max(p.g, p.b));
  return p * (1.0 / (m + 16.0));
}

vec3 mbv_decode_hdr(vec3 y) {
  vec3 p = max(y, vec3(0.0));
  float m = min(max(p.r, max(p.g, p.b)), 0.99975);
  return p * (16.0 / max(1.0 - m, 2.5e-4));
}

float mbv_depth_eps(float z_a, float z_b, float depth_scale) {
  float eff_scale = max(depth_scale - 100.0, 0.0);
  float scale_fac = clamp(1.0 + eff_scale / 100.0, 1.0, 12.0);
  return max(min(z_a, z_b) * (0.32 / scale_fac), 0.24 / scale_fac);
}

float mbv_hann_diff_weight(float len, float off_len, float ds) {
  if (len < 0.25) {
    return (off_len < ds) ? (0.5 * clamp(1.0 - off_len / max(ds, 1e-4), 0.0, 1.0)) : 0.0;
  }
  float eff_len = max(len, ds);
  if (off_len >= eff_len) {
    return 0.0;
  }
  float u = clamp(off_len / eff_len, 0.0, 1.0);
  float bell = 1.0 + cos(3.14159265 * u);
  return bell * (ds / (2.0 * eff_len));
}

vec4 mbv_sample_tile_smooth(ivec2 pc, int tw, int th) {
  vec2 tf = (vec2(pc) + 0.5) / 16.0 - 0.5;
  ivec2 t0 = ivec2(floor(tf));
  vec2 f = clamp(tf - vec2(t0), vec2(0.0), vec2(1.0));
  vec2 sf = f * f * (3.0 - 2.0 * f);

  ivec2 c00 = clamp(t0, ivec2(0), ivec2(tw - 1, th - 1));
  ivec2 c10 = clamp(t0 + ivec2(1, 0), ivec2(0), ivec2(tw - 1, th - 1));
  ivec2 c01 = clamp(t0 + ivec2(0, 1), ivec2(0), ivec2(tw - 1, th - 1));
  ivec2 c11 = clamp(t0 + ivec2(1, 1), ivec2(0), ivec2(tw - 1, th - 1));

  vec4 v00 = texelFetch(mbv_tile_tx, c00, 0);
  vec4 v10 = texelFetch(mbv_tile_tx, c10, 0);
  vec4 v01 = texelFetch(mbv_tile_tx, c01, 0);
  vec4 v11 = texelFetch(mbv_tile_tx, c11, 0);

  vec2 ref = v00.xy;
  float ref_l = v00.w;
  if (v10.w > ref_l) { ref = v10.xy; ref_l = v10.w; }
  if (v01.w > ref_l) { ref = v01.xy; ref_l = v01.w; }
  if (v11.w > ref_l) { ref = v11.xy; ref_l = v11.w; }
  if (ref_l < 0.25) {
    return vec4(0.0, 0.0, 1e4, 0.0);
  }

  float w00 = (1.0 - sf.x) * (1.0 - sf.y) * ((v00.w >= 0.25) ? 1.0 : 0.0);
  float w10 = sf.x * (1.0 - sf.y) * ((v10.w >= 0.25) ? 1.0 : 0.0);
  float w01 = (1.0 - sf.x) * sf.y * ((v01.w >= 0.25) ? 1.0 : 0.0);
  float w11 = sf.x * sf.y * ((v11.w >= 0.25) ? 1.0 : 0.0);
  float wsum = w00 + w10 + w01 + w11;
  if (wsum <= 1e-5) {
    return vec4(0.0, 0.0, 1e4, 0.0);
  }

  vec2 d00 = (dot(v00.xy, ref) < 0.0) ? -v00.xy : v00.xy;
  vec2 d10 = (dot(v10.xy, ref) < 0.0) ? -v10.xy : v10.xy;
  vec2 d01 = (dot(v01.xy, ref) < 0.0) ? -v01.xy : v01.xy;
  vec2 d11 = (dot(v11.xy, ref) < 0.0) ? -v11.xy : v11.xy;

  vec2 b_xy = (d00 * w00 + d10 * w10 + d01 * w01 + d11 * w11) / wsum;
  float b_len = (v00.w * w00 + v10.w * w10 + v01.w * w01 + v11.w * w11) / wsum;
  float b_z = min(min(v00.z, v10.z), min(v01.z, v11.z));
  float xy_l = length(b_xy);
  vec2 out_xy = (xy_l > 1e-4) ? (b_xy * (b_len / xy_l)) : (ref * (b_len / max(ref_l, 1e-4)));
  return vec4(out_xy, b_z, b_len);
}

/* Self & exposed-background curved streamline gather along exact per-pixel velocity c_vel:
 * Accumulates strictly co-planar (same_w) and farther-behind (behind_w) samples while leaving
 * strictly-closer foreground occluders (closer_w) exclusively to mbv_gather_fg_bleed so there
 * is exact 50%/50% C0+C1 continuity across every mesh silhouette regardless of background motion. */
void mbv_gather_streamline(ivec2 pc,
                           int fw,
                           int fh,
                           float z_c,
                           vec2 c_vel,
                           float c_len,
                           int half_steps,
                           float depth_scale,
                           inout vec3 acc_self_bg,
                           inout float w_self_bg,
                           inout vec3 acc_fringe_fb,
                           inout float w_fringe_fb)
{
  vec2 c_dir = c_vel / max(c_len, 1e-5);
  float inv_steps = 1.0 / float(half_steps);
  float ds = c_len * inv_steps;
  float strict_bias = max(z_c * 0.006, 0.012);
  float strict_ramp = max(z_c * 0.025, 0.030);

  for (int sgn = -1; sgn <= 1; sgn += 2) {
    vec2 cur_dir = c_dir * float(sgn);
    vec2 f_pc = vec2(pc) + vec2(0.5);
    for (int i = 0; i < half_steps; i++) {
      float step_d = (i == 0) ? (0.5 * ds) : ds;
      f_pc += cur_dir * step_d;
      float off_len = (float(i) + 0.5) * ds;
      if (f_pc.x < 0.0 || f_pc.y < 0.0 || f_pc.x >= float(fw) || f_pc.y >= float(fh)) {
        break;
      }
      ivec2 s_pc = clamp(ivec2(floor(f_pc)), ivec2(0), ivec2(fw - 1, fh - 1));
      vec4 sv = texelFetch(mbv_vel_tx, s_pc, 0);
      vec2 s_vel = sv.xy * 0.5;
      float s_len = length(s_vel);
      float z_s = sv.z;
      float hann_w = mbv_hann_diff_weight(c_len, off_len, ds);
      if (hann_w <= 1e-6) {
        continue;
      }

      float eps_surf = mbv_depth_eps(z_c, z_s, depth_scale);

      if (sv.w <= 0.0) {
        /* Static sample: closer/co-planar static meshes (excluded characters) are occluders -> 0 weight.
         * Strictly farther static surfaces are exposed background behind moving pc! */
        if (z_s <= z_c + strict_bias) {
          continue;
        }
        float behind_w = clamp((z_s - z_c - strict_bias) / strict_ramp, 0.0, 1.0);
        float wt = behind_w * hann_w;
        vec3 s_enc = mbv_encode_hdr(texelFetch(mbv_src_tx, s_pc, 0).rgb);
        if (sv.w < -1.5) {
          acc_fringe_fb += s_enc * wt;
          w_fringe_fb += wt;
        }
        else {
          acc_self_bg += s_enc * wt;
          w_self_bg += wt;
        }
      }
      else {
        /* Moving sample: continuous partition of unity (closer_w + same_w + behind_w == 1).
         * Note behind_w is NEVER attenuated by dir_w so cross-moving backgrounds reveal at full 50%! */
        float dir_w = 1.0;
        if (s_len >= 0.25) {
          vec2 s_dir = s_vel / s_len;
          vec2 s_oriented = (dot(s_dir, cur_dir) < 0.0) ? -s_dir : s_dir;
          float align = clamp(dot(cur_dir, s_oriented), 0.0, 1.0);
          dir_w = smoothstep(0.10, 0.55, align);
          if (abs(z_s - z_c) <= eps_surf && align > 0.25) {
            cur_dir = normalize(mix(cur_dir, s_oriented, 0.30));
          }
        }
        float closer_w = clamp(
            (z_c - strict_bias - z_s) / max(eps_surf * 0.50, 1e-3), 0.0, 1.0);
        float behind_w = clamp(
            (z_s - z_c - eps_surf * 0.35) / max(eps_surf * 0.65, 1e-3), 0.0, 1.0);
        float same_w = max(1.0 - closer_w - behind_w, 0.0);
        float wt = (same_w * dir_w + behind_w) * hann_w;
        if (wt <= 1e-6) {
          continue;
        }
        vec3 s_enc = mbv_encode_hdr(texelFetch(mbv_src_tx, s_pc, 0).rgb);
        if (sv.w > 1.5) {
          acc_fringe_fb += s_enc * wt;
          w_fringe_fb += wt;
        }
        else {
          acc_self_bg += s_enc * wt;
          w_self_bg += wt;
        }
      }
    }
  }
}

/* Unconditional foreground silhouette bleed-over gather along dilated foreground velocity m_vel:
 * Gathers ONLY strictly-closer moving foreground occluders (exact complement closer_w of streamline)
 * across static, slower-moving, AND cross-moving backgrounds alike. */
void mbv_gather_fg_bleed(ivec2 pc,
                         int fw,
                         int fh,
                         float z_c,
                         bool center_static,
                         bool center_on_mov_fringe,
                         vec2 m_vel,
                         float m_len,
                         int half_steps,
                         float depth_scale,
                         inout vec3 acc_fg,
                         inout float w_fg,
                         inout vec3 acc_clean_bg,
                         inout float w_clean_bg)
{
  vec2 m_dir = m_vel / max(m_len, 1e-5);
  float inv_steps = 1.0 / float(half_steps);
  float ds = m_len * inv_steps;
  float strict_bias = max(z_c * 0.006, 0.012);
  float strict_ramp = max(z_c * 0.025, 0.030);

  for (int i = 0; i < half_steps; i++) {
    float t = (float(i) + 0.5) * inv_steps;
    float off_len = m_len * t;
    for (int sgn = -1; sgn <= 1; sgn += 2) {
      vec2 f_pc = vec2(pc) + vec2(0.5) + m_vel * (float(sgn) * t);
      if (f_pc.x < 0.0 || f_pc.y < 0.0 || f_pc.x >= float(fw) || f_pc.y >= float(fh)) {
        continue;
      }
      ivec2 s_pc = clamp(ivec2(floor(f_pc)), ivec2(0), ivec2(fw - 1, fh - 1));
      vec4 sv = texelFetch(mbv_vel_tx, s_pc, 0);
      vec2 s_vel = sv.xy * 0.5;
      float s_len = length(s_vel);
      float z_s = sv.z;

      if (sv.w >= 0.5 && sv.w < 1.5 && s_len >= 0.25) {
        float eps_surf = mbv_depth_eps(z_c, z_s, depth_scale);
        float fg_depth_w = center_static ?
                               clamp((z_c - strict_bias - z_s) / strict_ramp, 0.0, 1.0) :
                               clamp((z_c - strict_bias - z_s) / max(eps_surf * 0.50, 1e-3),
                                     0.0,
                                     1.0);
        if (fg_depth_w > 1e-5) {
          float dir_w = smoothstep(0.12, 0.55, abs(dot(m_dir, s_vel / s_len)));
          float wf = fg_depth_w * dir_w * mbv_hann_diff_weight(s_len, off_len, ds);
          if (wf > 1e-6) {
            vec3 s_enc = mbv_encode_hdr(texelFetch(mbv_src_tx, s_pc, 0).rgb);
            acc_fg += s_enc * wf;
            w_fg += wf;
          }
        }
      }
      else if (center_static && center_on_mov_fringe && sv.w > -1.5 && sv.w < 0.5 &&
               z_s >= z_c - strict_ramp)
      {
        vec3 s_enc = mbv_encode_hdr(texelFetch(mbv_src_tx, s_pc, 0).rgb);
        float wc = exp(-max(off_len - 2.5, 0.0) * 0.22);
        acc_clean_bg += s_enc * wc;
        w_clean_bg += wc;
      }
    }
  }
}

void main() {
  ivec2 pc = ivec2(gl_GlobalInvocationID.xy);
  int fw = tile.screen.x;
  int fh = tile.screen.y;
  if (pc.x >= fw || pc.y >= fh) return;

  vec4 tv = mbv_sample_tile_smooth(pc, tile.screen.z, tile.screen.w);
  vec4 cv = texelFetch(mbv_vel_tx, pc, 0);

  vec2 c_vel = cv.xy * 0.5;
  float c_len = (cv.w >= 0.5) ? length(c_vel) : 0.0;
  vec2 m_vel = tv.xy * 0.5;
  float m_len = length(m_vel);
  if (max(m_len, c_len) < 0.25) {
    return;
  }
  vec4 c_col = texelFetch(mbv_src_tx, pc, 0);

  float z_c = cv.z;
  float depth_scale = max(tile.params.y, 0.1);
  float step_mult = clamp(tile.params.z / 12.0, 1.0, 2.0);
  bool center_static = (c_len < 0.25);
  bool center_on_mov_fringe = (cv.w < -1.5);

  vec3 acc_self_bg = vec3(0.0);
  float w_self_bg = 0.0;
  vec3 acc_fringe_fb = vec3(0.0);
  float w_fringe_fb = 0.0;

  if (!center_static) {
    int c_steps = clamp(int(ceil(c_len * step_mult)), 10, 32);
    mbv_gather_streamline(pc,
                          fw,
                          fh,
                          z_c,
                          c_vel,
                          c_len,
                          c_steps,
                          depth_scale,
                          acc_self_bg,
                          w_self_bg,
                          acc_fringe_fb,
                          w_fringe_fb);
  }

  vec3 acc_fg = vec3(0.0);
  float w_fg = 0.0;
  vec3 acc_clean_bg = vec3(0.0);
  float w_clean_bg = 0.0;

  if (m_len >= 0.25) {
    int m_steps = clamp(int(ceil(m_len * step_mult)), 10, 32);
    mbv_gather_fg_bleed(pc,
                        fw,
                        fh,
                        z_c,
                        center_static,
                        center_on_mov_fringe,
                        m_vel,
                        m_len,
                        m_steps,
                        depth_scale,
                        acc_fg,
                        w_fg,
                        acc_clean_bg,
                        w_clean_bg);
  }

  if (center_static && w_fg <= 1e-4) {
    imageStore(mbv_out_img, pc, c_col);
    return;
  }

  vec3 c_enc = mbv_encode_hdr(c_col.rgb);
  vec3 bg_layer = c_enc;
  if (center_static) {
    if (center_on_mov_fringe && w_clean_bg > 1e-4) {
      vec3 clean_bg = acc_clean_bg / w_clean_bg;
      bg_layer = mix(c_enc, clean_bg, clamp(w_fg * 2.5, 0.0, 1.0));
    }
  }
  else {
    /* Use clean (non-AA-fringe) taps whenever available; fall back smoothly only inside tiny <3px gaps. */
    if (w_self_bg >= 0.08) {
      bg_layer = acc_self_bg / w_self_bg;
    }
    else if (w_self_bg + w_fringe_fb > 1e-4) {
      vec3 comb = (acc_self_bg + acc_fringe_fb) / (w_self_bg + w_fringe_fb);
      float clean_t = clamp(w_self_bg / 0.08, 0.0, 1.0);
      vec3 clean_avg = (w_self_bg > 1e-4) ? (acc_self_bg / w_self_bg) : comb;
      bg_layer = mix(comb, clean_avg, clean_t);
    }
    else {
      bg_layer = (cv.w > 1.5) ? c_enc : c_enc;
    }
  }

  float fg_alpha = clamp(w_fg, 0.0, 1.0);
  vec3 fg_contrib = (w_fg > 1.0) ? (acc_fg / w_fg) : acc_fg;
  vec3 out_enc = fg_contrib + bg_layer * (1.0 - fg_alpha);
  vec3 final_rgb = mbv_decode_hdr(out_enc);

  if (any(isnan(final_rgb)) || any(isinf(final_rgb))) {
    final_rgb = c_col.rgb;
  }
  imageStore(mbv_out_img, pc, vec4(final_rgb, c_col.a));
}
)GLSL";

static bool ensure_mbv_shaders()
{
  if (!g_mbv_vel_sh) {
    const DuPySamplerBinding samplers[2] = {
        {0, DU_SAMP_DEPTH_2D, "mbv_depth_tx"},
        {1, DU_SAMP_UINT_2D, "mbv_coll_mask_tx"},
    };
    DuPyComputeDesc desc{};
    desc.typedef_source =
        "struct MBVVolumeGPU {\n"
        "  mat4 world_to_vol;\n"
        "  vec4 center_strength;\n"
        "  vec4 dir_falloff;\n"
        "  uvec4 meta;\n"
        "};\n"
        "struct MBVFieldUBO {\n"
        "  mat4 winmat;\n"
        "  mat4 wininv;\n"
        "  mat4 viewmat;\n"
        "  mat4 viewinv;\n"
        "  vec4 params0;\n"
        "  ivec4 screen;\n"
        "  MBVVolumeGPU vols[64];\n"
        "};\n";
    desc.ubo_type_name = "MBVFieldUBO";
    desc.ubo_name = "mbv";
    desc.ubo_slot = 0;
    desc.samplers = samplers;
    desc.sampler_count = 2;
    desc.out_image_slot = 0;
    desc.out_image_name = "mbv_vel_img";
    desc.local_size_x = 8;
    desc.local_size_y = 8;
    desc.local_size_z = 1;
    desc.compute_source = kMBVVelGLSL;
    g_mbv_vel_sh = reinterpret_cast<gpu::Shader *>(host_shader_compile_pygpu_compute(&desc));
  }
  if (!g_mbv_vel_prep_sh) {
    const DuPySamplerBinding samplers[1] = {{0, DU_SAMP_FLOAT_2D, "mbv_vel_raw_tx"}};
    DuPyComputeDesc desc{};
    desc.typedef_source =
        "struct MBVTileUBO {\n"
        "  ivec4 screen;\n"
        "  vec4 params;\n"
        "};\n";
    desc.ubo_type_name = "MBVTileUBO";
    desc.ubo_name = "tile";
    desc.ubo_slot = 0;
    desc.samplers = samplers;
    desc.sampler_count = 1;
    desc.out_image_slot = 0;
    desc.out_image_name = "mbv_vel_out_img";
    desc.local_size_x = 8;
    desc.local_size_y = 8;
    desc.local_size_z = 1;
    desc.compute_source = kMBVVelPrepGLSL;
    g_mbv_vel_prep_sh = reinterpret_cast<gpu::Shader *>(host_shader_compile_pygpu_compute(&desc));
  }
  if (!g_mbv_tile_max_sh) {
    const DuPySamplerBinding samplers[1] = {{0, DU_SAMP_FLOAT_2D, "mbv_vel_tx"}};
    DuPyComputeDesc desc{};
    desc.typedef_source =
        "struct MBVTileUBO {\n"
        "  ivec4 screen;\n"
        "  vec4 params;\n"
        "};\n";
    desc.ubo_type_name = "MBVTileUBO";
    desc.ubo_name = "tile";
    desc.ubo_slot = 0;
    desc.samplers = samplers;
    desc.sampler_count = 1;
    desc.out_image_slot = 0;
    desc.out_image_name = "mbv_tile_img";
    desc.local_size_x = 8;
    desc.local_size_y = 8;
    desc.local_size_z = 1;
    desc.compute_source = kMBVTileMaxGLSL;
    g_mbv_tile_max_sh = reinterpret_cast<gpu::Shader *>(host_shader_compile_pygpu_compute(&desc));
  }
  if (!g_mbv_tile_dil_sh) {
    const DuPySamplerBinding samplers[1] = {{0, DU_SAMP_FLOAT_2D, "mbv_tile_in_tx"}};
    DuPyComputeDesc desc{};
    desc.typedef_source =
        "struct MBVTileUBO {\n"
        "  ivec4 screen;\n"
        "  vec4 params;\n"
        "};\n";
    desc.ubo_type_name = "MBVTileUBO";
    desc.ubo_name = "tile";
    desc.ubo_slot = 0;
    desc.samplers = samplers;
    desc.sampler_count = 1;
    desc.out_image_slot = 0;
    desc.out_image_name = "mbv_tile_out_img";
    desc.local_size_x = 8;
    desc.local_size_y = 8;
    desc.local_size_z = 1;
    desc.compute_source = kMBVTileDilateGLSL;
    g_mbv_tile_dil_sh = reinterpret_cast<gpu::Shader *>(host_shader_compile_pygpu_compute(&desc));
  }
  if (!g_mbv_gather_sh) {
    const DuPySamplerBinding samplers[3] = {
        {0, DU_SAMP_FLOAT_2D, "mbv_src_tx"},
        {1, DU_SAMP_FLOAT_2D, "mbv_vel_tx"},
        {2, DU_SAMP_FLOAT_2D, "mbv_tile_tx"},
    };
    DuPyComputeDesc desc{};
    desc.typedef_source =
        "struct MBVTileUBO {\n"
        "  ivec4 screen;\n"
        "  vec4 params;\n"
        "};\n";
    desc.ubo_type_name = "MBVTileUBO";
    desc.ubo_name = "tile";
    desc.ubo_slot = 0;
    desc.samplers = samplers;
    desc.sampler_count = 3;
    desc.out_image_slot = 0;
    desc.out_image_name = "mbv_out_img";
    desc.local_size_x = 8;
    desc.local_size_y = 8;
    desc.local_size_z = 1;
    desc.compute_source = kMBVGatherGLSL;
    g_mbv_gather_sh = reinterpret_cast<gpu::Shader *>(host_shader_compile_pygpu_compute(&desc));
  }
  return g_mbv_vel_sh && g_mbv_vel_prep_sh && g_mbv_tile_max_sh && g_mbv_tile_dil_sh &&
         g_mbv_gather_sh;
}

void apply_static_motion_blur(Depsgraph *depsgraph,
                              const Scene *scene,
                              gpu::Texture *color_tx,
                              gpu::Texture *depth_tx,
                              const float winmat_arr[16],
                              const float viewmat_arr[16],
                              const float viewinv_arr[16],
                              int width,
                              int height,
                              bool use_drw_cache)
{
  if (!depsgraph || !scene || !color_tx || !depth_tx || width < 1 || height < 1) {
    return;
  }
  if ((scene->r.mode & R_MBLUR) == 0) {
    if (g_mbv_w > 0 || g_mbv_dummy_u32_tx) {
      free_idle_mbv_textures();
    }
    return;
  }

  struct CollectedVol {
    int priority;
    uint32_t uid;
    MBVVolumeGPU gpu;
  };
  std::vector<CollectedVol> collected;
  Vector<const Collection *> mbv_collections;

  DEGObjectIterSettings deg_settings = {nullptr};
  deg_settings.depsgraph = depsgraph;
  deg_settings.flags = DEG_OBJECT_ITER_FOR_RENDER_ENGINE_FLAGS;

  DEG_OBJECT_ITER_BEGIN (&deg_settings, ob) {
    if (ob->type != OB_EMPTY || ob->empty_drawtype != OB_EMPTY_MOTION_BLUR) {
      continue;
    }
    const IDProperty *mbv = mbv_get_object_group(ob);
    const DuIDPropHandle *mbv_h = reinterpret_cast<const DuIDPropHandle *>(mbv);
    const int shape = mbv ? host_idp_int(mbv_h, "shape", 0) : 0;
    const int dir_mode = mbv ? host_idp_int(mbv_h, "direction_mode", 0) : 0;
    const int blend_mode = mbv ? host_idp_int(mbv_h, "blend_mode", 0) : 0;
    const float strength = mbv ? std::max(host_idp_float(mbv_h, "strength", 0.20f), 0.0f) : 0.20f;
    const float inner_radius = mbv ?
                                   std::clamp(
                                       host_idp_float(mbv_h, "inner_radius", 0.50f), 0.0f, 0.999f) :
                                   0.50f;
    const float falloff = mbv ? std::max(host_idp_float(mbv_h, "falloff", 1.0f), 0.0f) : 1.0f;
    const bool invert = mbv ? host_idp_bool(mbv_h, "invert_direction", false) : false;
    const int priority = mbv ? host_idp_int(mbv_h, "priority", 0) : 0;
    const int linking_mode = mbv ? host_idp_int(mbv_h, "linking_mode", 0) : 0;

    if (strength <= 1e-5f && blend_mode != 1) {
      continue;
    }

    uint32_t coll_bit = 0u;
    if (mbv) {
      const IDProperty *cp = IDP_GetPropertyFromGroup_null(mbv, "receiver_collection");
      if (cp && cp->type == IDP_ID && cp->data.pointer != nullptr) {
        ID *cid = static_cast<ID *>(cp->data.pointer);
        if (GS(cid->name) == ID_GR) {
          const Collection *col = reinterpret_cast<const Collection *>(cid);
          const Collection *orig_col = DEG_get_original(const_cast<Collection *>(col));
          const Collection *key_col = orig_col ? orig_col : col;
          int found_slot = -1;
          for (int k = 0; k < mbv_collections.size(); k++) {
            if (mbv_collections[k] == key_col) {
              found_slot = k;
              break;
            }
          }
          if (found_slot < 0 && mbv_collections.size() < DECAL_MAX_COLLECTIONS) {
            found_slot = int(mbv_collections.size());
            mbv_collections.append(key_col);
          }
          if (found_slot >= 0) {
            coll_bit = (1u << uint32_t(found_slot));
          }
        }
      }
    }

    const float4x4 obmat = ob->object_to_world();
    const float4x4 inv_mat = math::invert(obmat);
    const float3 center_ws = obmat.location();
    const float3 z_axis = obmat.z_axis();
    const float z_len = math::length(z_axis);
    float3 dir_ws = (z_len > 1e-6f) ? (z_axis / z_len) : float3(0.0f, 0.0f, 1.0f);
    if (invert) {
      dir_ws = -dir_ws;
    }

    CollectedVol cv{};
    cv.priority = priority;
    cv.uid = ob->id.session_uid;
    std::memcpy(cv.gpu.world_to_vol, inv_mat.base_ptr(), sizeof(cv.gpu.world_to_vol));
    cv.gpu.center_strength[0] = center_ws.x;
    cv.gpu.center_strength[1] = center_ws.y;
    cv.gpu.center_strength[2] = center_ws.z;
    cv.gpu.center_strength[3] = strength;
    cv.gpu.dir_falloff[0] = dir_ws.x;
    cv.gpu.dir_falloff[1] = dir_ws.y;
    cv.gpu.dir_falloff[2] = dir_ws.z;
    cv.gpu.dir_falloff[3] = falloff;
    const uint32_t inner_u16 = uint32_t(
        std::clamp(int(std::lround(inner_radius * 65535.0f)), 0, 65535));
    cv.gpu.meta[0] = (uint32_t(shape) & 0xFFFFu) | (inner_u16 << 16u);
    cv.gpu.meta[1] = uint32_t(dir_mode);
    cv.gpu.meta[2] = (uint32_t(blend_mode) & 0xFFu) | ((uint32_t(linking_mode) & 0xFFu) << 8u) |
                     (invert ? (1u << 16u) : 0u);
    cv.gpu.meta[3] = coll_bit;
    collected.push_back(cv);
  }
  DEG_OBJECT_ITER_END;

  if (collected.empty()) {
    if (g_mbv_w > 0 || g_mbv_dummy_u32_tx) {
      free_idle_mbv_textures();
    }
    return;
  }

  std::sort(collected.begin(), collected.end(), [](const CollectedVol &a, const CollectedVol &b) {
    if (a.priority != b.priority) {
      return a.priority < b.priority;
    }
    return a.uid < b.uid;
  });
  if (int(collected.size()) > MBV_MAX_VOLUMES) {
    collected.resize(MBV_MAX_VOLUMES);
  }

  if (!ensure_mbv_shaders()) {
    return;
  }

  const int tw = (width + MBV_TILE_SIZE - 1) / MBV_TILE_SIZE;
  const int th = (height + MBV_TILE_SIZE - 1) / MBV_TILE_SIZE;

  if (g_mbv_w != width || g_mbv_h != height || !g_mbv_vel_raw_tx || !g_mbv_vel_tx ||
      !g_mbv_src_copy_tx)
  {
    if (g_mbv_vel_raw_tx) GPU_texture_free(g_mbv_vel_raw_tx);
    if (g_mbv_vel_tx) GPU_texture_free(g_mbv_vel_tx);
    if (g_mbv_src_copy_tx) GPU_texture_free(g_mbv_src_copy_tx);
    if (g_mbv_coll_mask_tx) GPU_texture_free(g_mbv_coll_mask_tx);
    if (g_mbv_coll_depth_tx) GPU_texture_free(g_mbv_coll_depth_tx);
    g_mbv_coll_mask_tx = nullptr;
    g_mbv_coll_depth_tx = nullptr;
    g_mbv_vel_raw_tx = GPU_texture_create_2d("du_mbv_vel_raw_tx",
                                             width,
                                             height,
                                             1,
                                             gpu::TextureFormat::SFLOAT_16_16_16_16,
                                             GPU_TEXTURE_USAGE_SHADER_READ |
                                                 GPU_TEXTURE_USAGE_SHADER_WRITE,
                                             nullptr);
    g_mbv_vel_tx = GPU_texture_create_2d("du_mbv_vel_tx",
                                         width,
                                         height,
                                         1,
                                         gpu::TextureFormat::SFLOAT_16_16_16_16,
                                         GPU_TEXTURE_USAGE_SHADER_READ |
                                             GPU_TEXTURE_USAGE_SHADER_WRITE,
                                         nullptr);
    g_mbv_src_copy_tx = GPU_texture_create_2d("du_mbv_src_copy_tx",
                                              width,
                                              height,
                                              1,
                                              gpu::TextureFormat::SFLOAT_16_16_16_16,
                                              GPU_TEXTURE_USAGE_SHADER_READ |
                                                  GPU_TEXTURE_USAGE_SHADER_WRITE |
                                                  GPU_TEXTURE_USAGE_ATTACHMENT,
                                              nullptr);
    g_mbv_w = width;
    g_mbv_h = height;
  }
  if (g_mbv_tw != tw || g_mbv_th != th || !g_mbv_tile0_tx || !g_mbv_tile1_tx) {
    if (g_mbv_tile0_tx) GPU_texture_free(g_mbv_tile0_tx);
    if (g_mbv_tile1_tx) GPU_texture_free(g_mbv_tile1_tx);
    g_mbv_tile0_tx = GPU_texture_create_2d("du_mbv_tile0_tx",
                                           tw,
                                           th,
                                           1,
                                           gpu::TextureFormat::SFLOAT_16_16_16_16,
                                           GPU_TEXTURE_USAGE_SHADER_READ |
                                               GPU_TEXTURE_USAGE_SHADER_WRITE,
                                           nullptr);
    g_mbv_tile1_tx = GPU_texture_create_2d("du_mbv_tile1_tx",
                                           tw,
                                           th,
                                           1,
                                           gpu::TextureFormat::SFLOAT_16_16_16_16,
                                           GPU_TEXTURE_USAGE_SHADER_READ |
                                               GPU_TEXTURE_USAGE_SHADER_WRITE,
                                           nullptr);
    g_mbv_tw = tw;
    g_mbv_th = th;
  }
  if (!g_mbv_dummy_u32_tx) {
    g_mbv_dummy_u32_tx = GPU_texture_create_2d("du_mbv_dummy_u32",
                                               1,
                                               1,
                                               1,
                                               gpu::TextureFormat::UINT_32,
                                               GPU_TEXTURE_USAGE_SHADER_READ,
                                               nullptr);
    const uint32_t z4[4] = {0u, 0u, 0u, 0u};
    GPU_texture_clear(g_mbv_dummy_u32_tx, GPU_DATA_UINT, z4);
  }

  float4x4 winmat(reinterpret_cast<const float(*)[4]>(winmat_arr));
  float4x4 viewmat(reinterpret_cast<const float(*)[4]>(viewmat_arr));
  float4x4 wininv = math::invert(winmat);
  float4x4 viewproj = winmat * viewmat;

  GPU_debug_group_begin("Static Motion Blur Volumes");

  /* Optional per-pixel collection bitmask raster pass (only when >=1 volume uses Collection). */
  const bool has_coll_mask = !mbv_collections.is_empty();
  gpu::Texture *coll_mask_bind = g_mbv_dummy_u32_tx;
  if (has_coll_mask) {
    gpu::Shader *mask_sh = ensure_mbv_mask_shader();
    if (mask_sh) {
      if (!g_mbv_coll_mask_tx) {
        g_mbv_coll_mask_tx = GPU_texture_create_2d("du_mbv_coll_mask_tx",
                                                   width,
                                                   height,
                                                   1,
                                                   gpu::TextureFormat::UINT_32,
                                                   GPU_TEXTURE_USAGE_SHADER_READ |
                                                       GPU_TEXTURE_USAGE_ATTACHMENT,
                                                   nullptr);
      }
      if (!g_mbv_coll_depth_tx) {
        g_mbv_coll_depth_tx = GPU_texture_create_2d("du_mbv_coll_depth_tx",
                                                    width,
                                                    height,
                                                    1,
                                                    gpu::TextureFormat::SFLOAT_32_DEPTH,
                                                    GPU_TEXTURE_USAGE_ATTACHMENT,
                                                    nullptr);
      }
      const uint32_t zero_u[4] = {0u, 0u, 0u, 0u};
      GPU_texture_clear(g_mbv_coll_mask_tx, GPU_DATA_UINT, zero_u);
      gpu::FrameBuffer *mask_fb = GPU_framebuffer_create("du_mbv_mask_fb");
      GPU_framebuffer_texture_attach(mask_fb, g_mbv_coll_depth_tx, 0, 0);
      GPU_framebuffer_texture_attach(mask_fb, g_mbv_coll_mask_tx, 0, 0);
      GPU_framebuffer_bind(mask_fb);
      GPU_framebuffer_viewport_set(mask_fb, 0, 0, width, height);
      GPU_framebuffer_clear_depth(mask_fb, 1.0f);

      GPU_depth_test(GPU_DEPTH_LESS_EQUAL);
      GPU_depth_mask(true);
      GPU_color_mask(true, true, true, true);
      GPU_blend(GPU_BLEND_NONE);
      GPU_face_culling(GPU_CULL_NONE);

      gpu::UniformBuf *mask_ubo = GPU_uniformbuf_create_ex(
          sizeof(MBVMaskUBO), nullptr, "du_mbv_mask_ubo");
      const GPUSamplerState mask_samp_near = GPUSamplerState::default_sampler();
      GPU_shader_bind(mask_sh);
      GPU_uniformbuf_bind(mask_ubo, 0);
      GPU_texture_bind_ex(depth_tx, mask_samp_near, 0);

      /* Build an isolated per-pass object -> MBV collection bitmask map so we never clobber the
       * global decal collection cache (BKE_decal_refresh_collection_lookup). */
      blender::Map<const Object *, uint32_t> mbv_obj_bits;
      std::function<void(const Collection *, uint32_t, int)> collect_mbv_bits =
          [&](const Collection *coll, uint32_t bit, int depth) {
            if (!coll || depth > 16) {
              return;
            }
            for (const CollectionObject &cob : coll->gobject) {
              if (cob.ob) {
                mbv_obj_bits.lookup_or_add(cob.ob, 0u) |= bit;
                mbv_obj_bits.lookup_or_add(DEG_get_original(cob.ob), 0u) |= bit;
                if (cob.ob->instance_collection) {
                  collect_mbv_bits(cob.ob->instance_collection, bit, depth + 1);
                }
              }
            }
            for (const CollectionChild &child : coll->children) {
              collect_mbv_bits(child.collection, bit, depth + 1);
            }
          };
      for (int ci = 0; ci < mbv_collections.size() && ci < 32; ci++) {
        collect_mbv_bits(mbv_collections[ci], (1u << uint32_t(ci)), 0);
      }

      DEG_OBJECT_ITER_BEGIN (&deg_settings, ob) {
        if (ob->type != OB_MESH || (ob->visibility_flag & OB_HIDE_CAMERA) != 0) {
          continue;
        }
        const uint32_t bits = mbv_obj_bits.lookup_default(ob, 0u) |
                              mbv_obj_bits.lookup_default(DEG_get_original(ob), 0u);
        /* In EEVEE (use_drw_cache), mbv_mask_sh already depth-tests against the scene depth_tx,
         * so meshes not belonging to any MBV receiver collection (bits == 0) write 0 onto an
         * already-cleared 0 buffer and never need to be rasterized. */
        if (use_drw_cache && bits == 0u) {
          continue;
        }
        gpu::Batch *temp_batch = nullptr;
        gpu::Batch *geom = nullptr;
        if (use_drw_cache) {
          geom = draw::DRW_cache_mesh_surface_get(ob);
        }
        else {
          const Mesh *mesh = BKE_object_get_evaluated_mesh(ob);
          if (!mesh && ob->data && GS(ob->data->name) == ID_ME) {
            mesh = reinterpret_cast<const Mesh *>(ob->data);
          }
          if (mesh) {
            const Span<float3> positions = mesh->vert_positions();
            const Span<int> corner_verts = mesh->corner_verts();
            const Span<int3> corner_tris = mesh->corner_tris();
            if (!positions.is_empty() && !corner_tris.is_empty()) {
              static const GPUVertFormat pos_fmt = GPU_vertformat_from_attribute(
                  "pos", gpu::VertAttrType::SFLOAT_32_32_32);
              gpu::VertBuf *vbo = GPU_vertbuf_create_with_format(pos_fmt);
              GPU_vertbuf_data_alloc(*vbo, uint(positions.size()));
              vbo->data<float3>().copy_from(positions);

              GPUIndexBufBuilder elb;
              GPU_indexbuf_init(
                  &elb, GPU_PRIM_TRIS, uint(corner_tris.size()), uint(positions.size()));
              for (const int3 &tri : corner_tris) {
                GPU_indexbuf_add_tri_verts(&elb,
                                           uint(corner_verts[tri[0]]),
                                           uint(corner_verts[tri[1]]),
                                           uint(corner_verts[tri[2]]));
              }
              gpu::IndexBuf *ibo = GPU_indexbuf_build(&elb);
              temp_batch = GPU_batch_create_ex(
                  GPU_PRIM_TRIS, vbo, ibo, GPU_BATCH_OWNS_VBO | GPU_BATCH_OWNS_INDEX);
              geom = temp_batch;
            }
          }
        }
        if (!geom) {
          continue;
        }
        const float4x4 mvp = viewproj * ob->object_to_world();
        MBVMaskUBO mu{};
        std::memcpy(mu.mvp, mvp.base_ptr(), sizeof(mu.mvp));
        mu.meta[0] = bits;
        mu.meta[1] = use_drw_cache ? 1u : 0u;
        GPU_uniformbuf_update(mask_ubo, &mu);
        GPU_batch_set_shader(geom, mask_sh);
        GPU_batch_draw(geom);
        if (temp_batch) {
          GPU_batch_discard(temp_batch);
        }
      }
      DEG_OBJECT_ITER_END;

      GPU_shader_unbind();
      GPU_depth_test(GPU_DEPTH_NONE);
      GPU_framebuffer_restore();
      GPU_framebuffer_free(mask_fb);
      GPU_uniformbuf_free(mask_ubo);
      GPU_memory_barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_TEXTURE_UPDATE);
      coll_mask_bind = g_mbv_coll_mask_tx;
    }
  }

  /* Pass 1: Build screen-space velocity buffer from active Static Motion Blur Volumes. */
  const float max_blur_px = (scene->eevee.motion_blur_max > 0) ?
                                std::clamp(std::max(float(scene->eevee.motion_blur_max), 96.0f),
                                           32.0f,
                                           256.0f) :
                                128.0f;
  const float depth_scale = std::max(scene->eevee.motion_blur_depth_scale, 0.1f);
  const float gather_half_steps = float(std::clamp(scene->eevee.motion_blur_steps * 6, 12, 24));

  MBVFieldUBO field_u{};
  std::memcpy(field_u.winmat, winmat_arr, sizeof(field_u.winmat));
  std::memcpy(field_u.wininv, wininv.base_ptr(), sizeof(field_u.wininv));
  std::memcpy(field_u.viewmat, viewmat_arr, sizeof(field_u.viewmat));
  std::memcpy(field_u.viewinv, viewinv_arr, sizeof(field_u.viewinv));
  field_u.params0[0] = max_blur_px;
  field_u.params0[1] = depth_scale;
  field_u.params0[2] = gather_half_steps;
  field_u.screen[0] = width;
  field_u.screen[1] = height;
  field_u.screen[2] = int32_t(collected.size());
  field_u.screen[3] = (coll_mask_bind == g_mbv_coll_mask_tx) ? 1 : 0;
  for (size_t i = 0; i < collected.size(); i++) {
    field_u.vols[i] = collected[i].gpu;
  }

  gpu::UniformBuf *field_ubo = GPU_uniformbuf_create_ex(
      sizeof(MBVFieldUBO), &field_u, "du_mbv_field_ubo");
  const GPUSamplerState samp_near = GPUSamplerState::default_sampler();
  const GPUSamplerState samp_lin = {
      GPU_SAMPLER_FILTERING_LINEAR, GPU_SAMPLER_EXTEND_MODE_EXTEND, GPU_SAMPLER_EXTEND_MODE_EXTEND};

  MBVTileUBO tile_u{};
  tile_u.screen[0] = width;
  tile_u.screen[1] = height;
  tile_u.screen[2] = tw;
  tile_u.screen[3] = th;
  tile_u.params[0] = max_blur_px;
  tile_u.params[1] = depth_scale;
  tile_u.params[2] = gather_half_steps;
  gpu::UniformBuf *tile_ubo = GPU_uniformbuf_create_ex(
      sizeof(MBVTileUBO), &tile_u, "du_mbv_tile_ubo");

  GPU_shader_bind(g_mbv_vel_sh);
  GPU_uniformbuf_bind(field_ubo, 0);
  GPU_texture_bind_ex(depth_tx, samp_near, 0);
  GPU_texture_bind_ex(coll_mask_bind, samp_near, 1);
  GPU_texture_image_bind(g_mbv_vel_raw_tx, 0);
  GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
  GPU_compute_dispatch(g_mbv_vel_sh, uint((width + 7) / 8), uint((height + 7) / 8), 1);
  GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);

  GPU_shader_bind(g_mbv_vel_prep_sh);
  GPU_uniformbuf_bind(tile_ubo, 0);
  GPU_texture_bind_ex(g_mbv_vel_raw_tx, samp_near, 0);
  GPU_texture_image_bind(g_mbv_vel_tx, 0);
  GPU_compute_dispatch(g_mbv_vel_prep_sh, uint((width + 7) / 8), uint((height + 7) / 8), 1);
  GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);

  GPU_shader_bind(g_mbv_tile_max_sh);
  GPU_uniformbuf_bind(tile_ubo, 0);
  GPU_texture_bind_ex(g_mbv_vel_tx, samp_near, 0);
  GPU_texture_image_bind(g_mbv_tile0_tx, 0);
  GPU_compute_dispatch(g_mbv_tile_max_sh, uint((tw + 7) / 8), uint((th + 7) / 8), 1);
  GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);

  GPU_shader_bind(g_mbv_tile_dil_sh);
  GPU_uniformbuf_bind(tile_ubo, 0);
  GPU_texture_bind_ex(g_mbv_tile0_tx, samp_near, 0);
  GPU_texture_image_bind(g_mbv_tile1_tx, 0);
  GPU_compute_dispatch(g_mbv_tile_dil_sh, uint((tw + 7) / 8), uint((th + 7) / 8), 1);
  GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);

  /* Pass 4: McGuire 2012 depth-aware symmetric scatter-as-gather directly into color_tx. */
  GPU_texture_copy(g_mbv_src_copy_tx, color_tx);
  GPU_memory_barrier(GPU_BARRIER_TEXTURE_UPDATE | GPU_BARRIER_TEXTURE_FETCH);

  GPU_shader_bind(g_mbv_gather_sh);
  GPU_uniformbuf_bind(tile_ubo, 0);
  GPU_texture_bind_ex(g_mbv_src_copy_tx, samp_lin, 0);
  GPU_texture_bind_ex(g_mbv_vel_tx, samp_near, 1);
  GPU_texture_bind_ex(g_mbv_tile1_tx, samp_near, 2);
  GPU_texture_image_bind(color_tx, 0);
  GPU_compute_dispatch(g_mbv_gather_sh, uint((width + 7) / 8), uint((height + 7) / 8), 1);
  GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);

  GPU_texture_image_unbind_all();
  GPU_shader_unbind();
  GPU_uniformbuf_free(tile_ubo);
  GPU_uniformbuf_free(field_ubo);
  GPU_debug_group_end();
}

/* -------------------------------------------------------------------- */
/* Cycles Hybrid Performance Volumetric Light & Local Volumetric Fog    */
/* -------------------------------------------------------------------- */

static constexpr int CYC_PV_MAX_LIGHTS = 16;
static constexpr int CYC_PV_MAX_FOGS = 16;
static constexpr int CYC_PV_MAX_LOCAL_SCENE_LIGHTS = 24;

struct alignas(16) CycPerfVolUBO {
  float viewproj[16];
  float wininv[16];
  float viewinv[16];
  int32_t counts[4];      /* x: pv_light_count, y: fog_count, z: frame_idx, w: local_scene_count */
  float screen_time[4];   /* x: width, y: height, z: time_sec, w: is_persp (1/0) */
  float sun_dir[4];       /* xyz: dir TO sun, w: has_sun (1/0) */
  float sun_color[4];     /* xyz: sun_col * clamped_power, w: sun_casts_shadow (1/0) */
  float light_params[128][4];
  float fog_params[128][4];
  float local_lights[72][4]; /* 24 * 3 vec4: [0]=pos,range; [1]=dir,type; [2]=col*pow,cos_outer */
};

static gpu::Shader *g_cyc_pv_sh = nullptr;
static gpu::Shader *g_cyc_pv_comp_sh = nullptr;
static gpu::UniformBuf *g_cyc_pv_ubo = nullptr;
static gpu::Texture *g_cyc_pv_copy_tx = nullptr;
static gpu::Texture *g_cyc_pv_half_tx = nullptr;
static int g_cyc_pv_w = 0;
static int g_cyc_pv_h = 0;

static void free_cycles_pv_resources()
{
  if (g_cyc_pv_sh) {
    GPU_shader_free(g_cyc_pv_sh);
    g_cyc_pv_sh = nullptr;
  }
  if (g_cyc_pv_comp_sh) {
    GPU_shader_free(g_cyc_pv_comp_sh);
    g_cyc_pv_comp_sh = nullptr;
  }
  if (g_cyc_pv_ubo) {
    GPU_uniformbuf_free(g_cyc_pv_ubo);
    g_cyc_pv_ubo = nullptr;
  }
  if (g_cyc_pv_copy_tx) {
    GPU_texture_free(g_cyc_pv_copy_tx);
    g_cyc_pv_copy_tx = nullptr;
  }
  if (g_cyc_pv_half_tx) {
    GPU_texture_free(g_cyc_pv_half_tx);
    g_cyc_pv_half_tx = nullptr;
  }
  g_cyc_pv_w = 0;
  g_cyc_pv_h = 0;
}

static const IDProperty *pv_find_idp_group(const ID *id, const char *group_name)
{
  if (!id) {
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

static float3 pv_read_vec3(const IDProperty *g, const char *name, float3 fb)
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

static float2 pv_read_vec2(const IDProperty *g, const char *name, float2 fb)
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

static bool pv_object_has_active_volumetric(const Object *ob)
{
  if (!ob) {
    return false;
  }
  if (ob->type == OB_LAMP && ob->data != nullptr) {
    const blender::Light *la = id_cast<const blender::Light *>(ob->data);
    const IDProperty *pv = pv_find_idp_group(&la->id, "perf_volumetric");
    const DuIDPropHandle *h = reinterpret_cast<const DuIDPropHandle *>(pv);
    return pv != nullptr && host_idp_bool(h, "enabled", false) &&
           host_idp_float(h, "intensity", 1.0f) > 1e-4f;
  }
  if (ob->type == OB_EMPTY && ob->empty_drawtype == OB_EMPTY_LOCAL_FOG) {
    const IDProperty *lvf = pv_find_idp_group(&ob->id, "local_volumetric_fog");
    const DuIDPropHandle *h = reinterpret_cast<const DuIDPropHandle *>(lvf);
    return !lvf || host_idp_float(h, "density", 0.18f) > 1e-4f;
  }
  return false;
}

bool has_active_perf_volumetrics(const Scene *scene, Depsgraph *depsgraph)
{
  if (!scene) {
    return false;
  }
  if (depsgraph != nullptr) {
    DEGObjectIterSettings settings = {nullptr};
    settings.depsgraph = depsgraph;
    settings.flags = DEG_OBJECT_ITER_FOR_RENDER_ENGINE_FLAGS;
    bool found = false;
    DEG_OBJECT_ITER_BEGIN (&settings, ob) {
      if (pv_object_has_active_volumetric(ob)) {
        found = true;
        break;
      }
    }
    DEG_OBJECT_ITER_END;
    return found;
  }
  Scene *orig = DEG_get_original(const_cast<Scene *>(scene));
  Scene *src = orig ? orig : const_cast<Scene *>(scene);
  bool found = false;
  FOREACH_SCENE_OBJECT_BEGIN (src, ob) {
    if (((ob->visibility_flag & OB_HIDE_VIEWPORT) == 0 ||
         (ob->visibility_flag & OB_HIDE_RENDER) == 0) &&
        pv_object_has_active_volumetric(ob))
    {
      found = true;
      break;
    }
  }
  FOREACH_SCENE_OBJECT_END;
  return found;
}

static constexpr const char *kCycPerfVolGLSL_A = R"GLSL(
float pv_sat(float x) { return clamp(x, 0.0, 1.0); }
vec2 pv_sat2(vec2 v) { return clamp(v, vec2(0.0), vec2(1.0)); }
vec3 pv_sat3(vec3 v) { return clamp(v, vec3(0.0), vec3(1.0)); }
vec3 pv_safe_rcp(vec3 v) {
  return vec3(
    (abs(v.x) < 1e-6) ? ((v.x < 0.0) ? -1e6 : 1e6) : (1.0 / v.x),
    (abs(v.y) < 1e-6) ? ((v.y < 0.0) ? -1e6 : 1e6) : (1.0 / v.y),
    (abs(v.z) < 1e-6) ? ((v.z < 0.0) ? -1e6 : 1e6) : (1.0 / v.z)
  );
}

float pv_anim_noise(uvec2 px, int frame_idx, int seed_idx) {
  uint h = px.x * 1597334677u ^ px.y * 3812015801u ^ (uint(seed_idx) * 2654435761u);
  h = (h ^ 61u) ^ (h >> 16u);
  h *= 9u;
  h = h ^ (h >> 4u);
  h *= 0x27d4eb2du;
  h = h ^ (h >> 15u);
  uint sh = h + uint(frame_idx) * 2654435769u;
  return float(sh & 0x00FFFFFFu) * (1.0 / 16777216.0);
}

float pv_r2_noise(uvec2 px, int frame_idx, int seed_idx) {
  uint h = px.x * 1597334677u ^ px.y * 3812015801u ^ (uint(seed_idx) * 2654435761u);
  h = (h ^ 61u) ^ (h >> 16u);
  h *= 9u;
  h = h ^ (h >> 4u);
  h *= 0x27d4eb2du;
  h = h ^ (h >> 15u);
  float sj = float(h & 0x00FFFFFFu) * (1.0 / 16777216.0);
  return fract(float(frame_idx) * 0.7548776662 + sj);
}

float pv_hash13(vec3 p3) {
  p3 = fract(p3 * 0.1031);
  p3 += dot(p3, p3.zyx + 31.32);
  return fract((p3.x + p3.y) * p3.z);
}

float pv_noise3d(vec3 p) {
  vec3 i = floor(p);
  vec3 f = fract(p);
  f = f * f * (3.0 - 2.0 * f);
  float n000 = pv_hash13(i + vec3(0.0, 0.0, 0.0));
  float n100 = pv_hash13(i + vec3(1.0, 0.0, 0.0));
  float n010 = pv_hash13(i + vec3(0.0, 1.0, 0.0));
  float n110 = pv_hash13(i + vec3(1.0, 1.0, 0.0));
  float n001 = pv_hash13(i + vec3(0.0, 0.0, 1.0));
  float n101 = pv_hash13(i + vec3(1.0, 0.0, 1.0));
  float n011 = pv_hash13(i + vec3(0.0, 1.0, 1.0));
  float n111 = pv_hash13(i + vec3(1.0, 1.0, 1.0));
  return mix(mix(mix(n000, n100, f.x), mix(n010, n110, f.x), f.y),
             mix(mix(n001, n101, f.x), mix(n011, n111, f.x), f.y), f.z);
}

float pv_turb(vec3 pos_ws, float time_sec, float scale, float speed, float strength) {
  if (strength <= 0.001) return 1.0;
  vec3 drift = vec3(0.08, 0.05, 0.22) * (time_sec * speed);
  return mix(1.0, pv_noise3d(pos_ws * scale + drift) * 2.0, strength);
}

float pv_hg_phase(float cos_t, float g) {
  float g2 = g * g;
  float denom = 1.0 + g2 - 2.0 * g * cos_t;
  return (1.0 / (4.0 * 3.14159265)) * (1.0 - g2) / max(0.0001, denom * sqrt(max(0.0001, denom)));
}

vec3 pv_unproject_ws(vec2 uv, float d_std) {
  vec4 clip = vec4(uv * 2.0 - 1.0, d_std * 2.0 - 1.0, 1.0);
  vec4 vp = pv.wininv * clip;
  vp /= max(abs(vp.w), 1e-6) * (vp.w < 0.0 ? -1.0 : 1.0);
  return (pv.viewinv * vp).xyz;
}

float pv_ss_shadow(vec3 P, vec3 L, float max_dist, float dimmer, int w, int h) {
  if (dimmer <= 0.001) return 1.0;
  float trace_len = min(max_dist, 12.0);
  if (trace_len <= 0.04) return 1.0;
  float vis = 1.0;
  for (int k = 1; k <= 8; k++) {
    float t = trace_len * (float(k) / 8.0);
    vec3 Ps = P + L * t;
    vec4 cs = pv.viewproj * vec4(Ps, 1.0);
    if (cs.w <= 1e-4) continue;
    vec3 ndc = cs.xyz / cs.w;
    vec2 uvs = ndc.xy * 0.5 + 0.5;
    if (uvs.x < 0.002 || uvs.x > 0.998 || uvs.y < 0.002 || uvs.y > 0.998) continue;
    float d_ray_std = ndc.z * 0.5 + 0.5;
    ivec2 spx = clamp(ivec2(uvs * vec2(w, h)), ivec2(0), ivec2(w - 1, h - 1));
    float d_buf_std = 1.0 - texelFetch(pv_depth_tx, spx, 0).r;
    if (d_buf_std >= 0.99999) continue;
    vec4 vp_ray = pv.wininv * vec4(ndc, 1.0);
    vp_ray /= max(abs(vp_ray.w), 1e-6) * (vp_ray.w < 0.0 ? -1.0 : 1.0);
    vec4 vp_buf = pv.wininv * vec4(uvs * 2.0 - 1.0, d_buf_std * 2.0 - 1.0, 1.0);
    vp_buf /= max(abs(vp_buf.w), 1e-6) * (vp_buf.w < 0.0 ? -1.0 : 1.0);
    float z_ray = -vp_ray.z;
    float z_buf = -vp_buf.z;
    float dz = z_ray - z_buf;
    float thick = max(1.25, z_buf * 0.18);
    if (dz > 0.035 && dz < thick) {
      vis = 0.0;
      break;
    }
  }
  return mix(1.0, vis, dimmer);
}

bool pv_light_interval(int b, vec3 cam_pos, vec3 ray_dir, float scene_dist, out float t0, out float t1) {
  vec3 l_pos = pv.light_params[b + 0].xyz;
  float l_range = pv.light_params[b + 0].w;
  vec3 l_dir = pv.light_params[b + 1].xyz;
  int l_type = int(pv.light_params[b + 2].w + 0.5);
  float param_a = pv.light_params[b + 3].x;
  float param_b = pv.light_params[b + 3].y;
  float fade_d = pv.light_params[b + 5].x;
  vec3 r_ws = pv.light_params[b + 6].xyz;
  int sp_shape = int(pv.light_params[b + 6].w + 0.5);
  vec3 u_ws = pv.light_params[b + 7].xyz;
  float hh0 = pv.light_params[b + 7].w;

  if (l_type == 0) {
    float md = (fade_d > 0.0) ? fade_d : 150.0;
    t0 = 0.0;
    t1 = min(scene_dist, md);
    return t1 > t0;
  }
  if (l_type == 1) {
    vec3 m = cam_pos - l_pos;
    float qb = dot(m, ray_dir);
    float qc = dot(m, m) - l_range * l_range;
    float disc = qb * qb - qc;
    if (disc < 0.0) return false;
    float sd = sqrt(disc);
    t0 = max(0.0, -qb - sd);
    t1 = min(scene_dist, -qb + sd);
    return t1 > t0;
  }
  if (l_type == 2) {
    if (sp_shape == 1) {
      vec3 rel = cam_pos - l_pos;
      vec3 ro = vec3(dot(rel, r_ws), dot(rel, u_ws), dot(rel, l_dir));
      vec3 rd = vec3(dot(ray_dir, r_ws), dot(ray_dir, u_ws), dot(ray_dir, l_dir));
      vec3 inv = pv_safe_rcp(rd);
      vec3 ta = (vec3(-1.0, -1.0, 0.0) - ro) * inv;
      vec3 tb = (vec3(1.0, 1.0, l_range) - ro) * inv;
      vec3 mn = min(ta, tb);
      vec3 mx = max(ta, tb);
      t0 = max(0.0, max(max(mn.x, mn.y), mn.z));
      t1 = min(scene_dist, min(min(mx.x, mx.y), mx.z));
      return t1 > t0;
    }
    if (sp_shape == 2) {
      vec3 m = cam_pos - l_pos;
      float br = l_range * 1.74;
      float qb = dot(m, ray_dir);
      float qc = dot(m, m) - br * br;
      float disc = qb * qb - qc;
      if (disc < 0.0) return false;
      float sd = sqrt(disc);
      t0 = max(0.0, -qb - sd);
      t1 = min(scene_dist, -qb + sd);
      if (t0 >= t1) return false;
      vec3 ro = vec3(dot(m, r_ws), dot(m, u_ws), dot(m, l_dir));
      vec3 rd = vec3(dot(ray_dir, r_ws), dot(ray_dir, u_ws), dot(ray_dir, l_dir));
      if (abs(rd.z) > 1e-4) {
        float ta = -ro.z / rd.z;
        float tb = (l_range - ro.z) / rd.z;
        t0 = max(t0, min(ta, tb));
        t1 = min(t1, max(ta, tb));
      } else if (ro.z < 0.0 || ro.z > l_range) return false;
      float dr = rd.z - rd.x, nr = -(ro.z - ro.x);
      if (dr > 1e-5) t0 = max(t0, nr / dr); else if (dr < -1e-5) t1 = min(t1, nr / dr); else if (nr > 0.0) return false;
      float dl = rd.z + rd.x, nl = -(ro.z + ro.x);
      if (dl > 1e-5) t0 = max(t0, nl / dl); else if (dl < -1e-5) t1 = min(t1, nl / dl); else if (nl > 0.0) return false;
      float dt = rd.z - rd.y, nt = -(ro.z - ro.y);
      if (dt > 1e-5) t0 = max(t0, nt / dt); else if (dt < -1e-5) t1 = min(t1, nt / dt); else if (nt > 0.0) return false;
      float db = rd.z + rd.y, nb = -(ro.z + ro.y);
      if (db > 1e-5) t0 = max(t0, nb / db); else if (db < -1e-5) t1 = min(t1, nb / db); else if (nb > 0.0) return false;
      return t1 > t0;
    }
    vec3 m = cam_pos - l_pos;
    float qb = dot(m, ray_dir);
    float qc = dot(m, m) - l_range * l_range;
    float disc = qb * qb - qc;
    if (disc < 0.0) return false;
    float sd = sqrt(disc);
    t0 = max(0.0, -qb - sd);
    t1 = min(scene_dist, -qb + sd);
    if (t0 >= t1) return false;
    float zc = dot(m, l_dir), zr = dot(ray_dir, l_dir);
    if (abs(zr) > 1e-4) {
      float ta = -zc / zr, tb = (l_range - zc) / zr;
      t0 = max(t0, min(ta, tb));
      t1 = min(t1, max(ta, tb));
      if (t0 >= t1) return false;
    } else if (zc < 0.0 || zc > l_range) return false;
    float cos2 = param_a * param_a;
    float A = zr * zr - cos2;
    float B = zc * zr - cos2 * qb;
    float C = zc * zc - cos2 * dot(m, m);
    float dc = B * B - A * C;
    if (dc < 0.0) {
      if (C < 0.0 || zc < 0.0) return false;
    } else {
      float sdc = sqrt(dc);
      if (abs(A) > 1e-5) {
        float r1 = (-B - sdc) / A, r2 = (-B + sdc) / A;
        float tc0 = min(r1, r2), tc1 = max(r1, r2);
        if (A < 0.0) { t0 = max(t0, tc0); t1 = min(t1, tc1); }
        else { if (zr > 0.0) t0 = max(t0, tc1); else t1 = min(t1, tc0); }
      } else if (abs(B) > 1e-5) {
        float rl = -C / (2.0 * B);
        if (B > 0.0) t0 = max(t0, rl); else t1 = min(t1, rl);
      }
    }
    return t1 > t0;
  }
  vec3 m = cam_pos - l_pos;
  vec3 ro = vec3(dot(m, r_ws), dot(m, u_ws), dot(m, l_dir));
  vec3 rd = vec3(dot(ray_dir, r_ws), dot(ray_dir, u_ws), dot(ray_dir, l_dir));
  t0 = 0.0;
  t1 = scene_dist;
  if (abs(rd.z) > 1e-5) {
    float ta = -ro.z / rd.z, tb = (l_range - ro.z) / rd.z;
    t0 = max(t0, min(ta, tb));
    t1 = min(t1, max(ta, tb));
  } else if (ro.z < 0.0 || ro.z > l_range) return false;
  if (t0 >= t1) return false;
  float ts = param_a, hw0 = param_b;
  float dr = rd.z * ts - rd.x, nr = -(hw0 + ro.z * ts - ro.x);
  if (dr > 1e-5) t0 = max(t0, nr / dr); else if (dr < -1e-5) t1 = min(t1, nr / dr); else if (nr > 0.0) return false;
  float dl = rd.z * ts + rd.x, nl = -(hw0 + ro.z * ts + ro.x);
  if (dl > 1e-5) t0 = max(t0, nl / dl); else if (dl < -1e-5) t1 = min(t1, nl / dl); else if (nl > 0.0) return false;
  float dt = rd.z * ts - rd.y, nt = -(hh0 + ro.z * ts - ro.y);
  if (dt > 1e-5) t0 = max(t0, nt / dt); else if (dt < -1e-5) t1 = min(t1, nt / dt); else if (nt > 0.0) return false;
  float db = rd.z * ts + rd.y, nb = -(hh0 + ro.z * ts + ro.y);
  if (db > 1e-5) t0 = max(t0, nb / db); else if (db < -1e-5) t1 = min(t1, nb / db); else if (nb > 0.0) return false;
  return t1 > t0;
}
)GLSL";

static constexpr const char *kCycPerfVolGLSL_B = R"GLSL(
vec3 pv_eval_light_cyc(int b, vec3 cam_pos, vec3 ray_dir, float scene_dist, float jitter, float time_sec, int w, int h) {
  float t0, t1;
  if (!pv_light_interval(b, cam_pos, ray_dir, scene_dist, t0, t1)) return vec3(0.0);

  vec3 l_pos = pv.light_params[b + 0].xyz;
  float l_range = pv.light_params[b + 0].w;
  vec3 l_dir = pv.light_params[b + 1].xyz;
  float l_int = pv.light_params[b + 1].w;
  vec3 l_col = pv.light_params[b + 2].xyz;
  int l_type = int(pv.light_params[b + 2].w + 0.5);
  float param_a = pv.light_params[b + 3].x;
  float param_b = pv.light_params[b + 3].y;
  float aniso = pv.light_params[b + 3].z;
  float d_soft = pv.light_params[b + 3].w;
  float n_str = pv.light_params[b + 4].x;
  float n_scl = pv.light_params[b + 4].y;
  float n_spd = pv.light_params[b + 4].z;
  int sc = int(pv.light_params[b + 4].w + 0.5);
  float fade_d = pv.light_params[b + 5].x;
  float sh_dim = (pv.light_params[b + 5].z > 0.5) ? pv.light_params[b + 5].y : 0.0;
  vec3 r_ws = pv.light_params[b + 6].xyz;
  int sp_shape = int(pv.light_params[b + 6].w + 0.5);
  vec3 u_ws = pv.light_params[b + 7].xyz;
  float hh0 = pv.light_params[b + 7].w;

  int steps = (sc <= 1) ? 1 : clamp(sc, 8, 64);
  float dt = (t1 - t0) / float(steps);
  vec3 accum = vec3(0.0);

  if (l_type == 0) {
    float md = (fade_d > 0.0) ? fade_d : 150.0;
    float ph = pv_hg_phase(dot(ray_dir, -l_dir), aniso);
    for (int i = 0; i < steps; i++) {
      float t = t0 + (float(i) + jitter) * dt;
      vec3 P = cam_pos + ray_dir * t;
      float nt = pv_sat(t / md);
      float df = (1.0 - nt) * (1.0 - nt);
      float dpf = pv_sat((scene_dist - t) / max(0.05, d_soft));
      float ns = pv_turb(P, time_sec, n_scl, n_spd, n_str);
      float sh = pv_ss_shadow(P, -l_dir, 10.0, sh_dim, w, h);
      accum += l_col * (ph * df * ns * dpf * sh * dt * 0.02);
    }
    return accum * l_int;
  }
  if (l_type == 1) {
    for (int i = 0; i < steps; i++) {
      float t = t0 + (float(i) + jitter) * dt;
      vec3 P = cam_pos + ray_dir * t;
      vec3 to_l = l_pos - P;
      float dist = length(to_l);
      if (dist >= l_range) continue;
      vec3 L = to_l / max(dist, 1e-4);
      float ph = pv_hg_phase(dot(ray_dir, L), aniso);
      float nd = pv_sat(dist / l_range);
      float da = (1.0 / (1.0 + 2.0 * nd + 3.0 * nd * nd)) * (1.0 - nd) * (1.0 - nd);
      float dpf = pv_sat((scene_dist - t) / max(0.05, d_soft));
      float ns = pv_turb(P, time_sec, n_scl, n_spd, n_str);
      float sh = pv_ss_shadow(P, L, dist, sh_dim, w, h);
      accum += l_col * (da * ph * ns * dpf * sh * dt * 0.05);
    }
    return accum * l_int;
  }
  float ph_b = pv_hg_phase(dot(ray_dir, -l_dir), aniso);
  if (l_type == 2) {
    if (sp_shape == 1) {
      for (int i = 0; i < steps; i++) {
        float t = t0 + (float(i) + jitter) * dt;
        vec3 P = cam_pos + ray_dir * t;
        vec3 rel = P - l_pos;
        vec3 ls = vec3(dot(rel, r_ws), dot(rel, u_ws), dot(rel, l_dir));
        vec2 edge = pv_sat2(vec2(1.0) - abs(ls.xy));
        float bf = pv_sat(edge.x * 20.0) * pv_sat(edge.y * 20.0);
        bf = bf * bf * (3.0 - 2.0 * bf);
        float nz = pv_sat(ls.z / l_range);
        float da = (1.0 - nz * nz); da *= da;
        float dpf = pv_sat((scene_dist - t) / max(0.05, d_soft));
        float ns = pv_turb(P, time_sec, n_scl, n_spd, n_str);
        float dist = max(length(rel), 1e-4);
        float sh = pv_ss_shadow(P, -rel / dist, dist, sh_dim, w, h);
        accum += l_col * (bf * da * ph_b * ns * dpf * sh * dt * 0.05);
      }
      return accum * l_int;
    }
    if (sp_shape == 2) {
      for (int i = 0; i < steps; i++) {
        float t = t0 + (float(i) + jitter) * dt;
        vec3 P = cam_pos + ray_dir * t;
        vec3 rel = P - l_pos;
        vec3 ls = vec3(dot(rel, r_ws), dot(rel, u_ws), dot(rel, l_dir));
        if (ls.z <= 1e-3 || ls.z > l_range) continue;
        vec2 cs = ls.xy / ls.z;
        if (abs(cs.x) > 1.0 || abs(cs.y) > 1.0) continue;
        vec2 edge = pv_sat2(vec2(1.0) - abs(cs));
        float bf = pv_sat(edge.x * 20.0) * pv_sat(edge.y * 20.0);
        bf = bf * bf * (3.0 - 2.0 * bf);
        float dist = length(rel);
        float nd = pv_sat(dist / l_range);
        float da = (1.0 / (1.0 + 2.0 * nd + 3.0 * nd * nd)) * (1.0 - nd) * (1.0 - nd);
        float dpf = pv_sat((scene_dist - t) / max(0.05, d_soft));
        float ns = pv_turb(P, time_sec, n_scl, n_spd, n_str);
        float sh = pv_ss_shadow(P, -rel / max(dist, 1e-4), dist, sh_dim, w, h);
        accum += l_col * (bf * da * ph_b * ns * dpf * sh * dt * 0.05);
      }
      return accum * l_int;
    }
    float inv_a = 1.0 / max(1e-4, param_b - param_a);
    for (int i = 0; i < steps; i++) {
      float t = t0 + (float(i) + jitter) * dt;
      vec3 P = cam_pos + ray_dir * t;
      vec3 rel = P - l_pos;
      float dist = length(rel);
      if (dist >= l_range) continue;
      float ca = dot(rel / max(dist, 1e-4), l_dir);
      if (ca <= param_a) continue;
      float aa = pv_sat((ca - param_a) * inv_a);
      aa = aa * aa * (3.0 - 2.0 * aa);
      float nd = pv_sat(dist / l_range);
      float da = (1.0 / (1.0 + 2.0 * nd + 3.0 * nd * nd)) * (1.0 - nd) * (1.0 - nd);
      float dpf = pv_sat((scene_dist - t) / max(0.05, d_soft));
      float ns = pv_turb(P, time_sec, n_scl, n_spd, n_str);
      float sh = pv_ss_shadow(P, -rel / max(dist, 1e-4), dist, sh_dim, w, h);
      accum += l_col * (aa * da * ph_b * ns * dpf * sh * dt * 0.05);
    }
    return accum * l_int;
  }
  bool is_ell = (l_type == 4);
  for (int i = 0; i < steps; i++) {
    float t = t0 + (float(i) + jitter) * dt;
    vec3 P = cam_pos + ray_dir * t;
    vec3 rel = P - l_pos;
    vec3 ls = vec3(dot(rel, r_ws), dot(rel, u_ws), dot(rel, l_dir));
    if (ls.z <= 0.0 || ls.z >= l_range) continue;
    float hx = max(param_b + ls.z * param_a, 1e-4);
    float hy = max(hh0 + ls.z * param_a, 1e-4);
    vec2 q = vec2(ls.x / hx, ls.y / hy);
    float bf = 0.0;
    if (is_ell) {
      float r = length(q);
      if (r >= 1.0) continue;
      bf = pv_sat((1.0 - r) * 5.0);
      bf = bf * bf * (3.0 - 2.0 * bf);
    } else {
      if (abs(q.x) >= 1.0 || abs(q.y) >= 1.0) continue;
      vec2 edge = pv_sat2((vec2(1.0) - abs(q)) * 6.0);
      bf = edge.x * edge.y;
      bf = bf * bf * (3.0 - 2.0 * bf);
    }
    float nd = pv_sat(ls.z / l_range);
    float da = (1.0 / (1.0 + 2.0 * nd + 3.0 * nd * nd)) * (1.0 - nd) * (1.0 - nd);
    float dpf = pv_sat((scene_dist - t) / max(0.05, d_soft));
    float ns = pv_turb(P, time_sec, n_scl, n_spd, n_str);
    float dist = max(length(rel), 1e-4);
    float sh = pv_ss_shadow(P, -rel / dist, dist, sh_dim, w, h);
    accum += l_col * (bf * da * ph_b * ns * dpf * sh * dt * 0.05);
  }
  return accum * l_int;
}
)GLSL";

static constexpr const char *kCycPerfVolGLSL_C = R"GLSL(
float pv_fog_u_cyc(int shape, vec3 hsz, float sph_r, float blend_d, vec3 lp) {
  if (blend_d <= 1e-3) return 1.0;
  if (shape == 1) {
    return pv_sat((sph_r - length(lp)) / max(min(blend_d, sph_r), 1e-4));
  }
  vec3 bv = max(min(vec3(blend_d), hsz), vec3(1e-4));
  vec3 ih = max(hsz - bv, vec3(0.0));
  vec3 q = max(abs(lp) - ih, vec3(0.0)) / bv;
  return pv_sat(1.0 - length(q));
}

float pv_fog_env_cyc(int shape, vec3 hsz, float sph_r, float blend_d, float h_fall, vec3 lp) {
  float u = pv_fog_u_cyc(shape, hsz, sph_r, blend_d, lp);
  float s = u * u * (3.0 - 2.0 * u);
  float em = s * s;
  float hm = 1.0;
  if (h_fall > 1e-3) {
    float nz = pv_sat((lp.z + hsz.z) / max(2.0 * hsz.z, 1e-4));
    hm = pow(pv_sat(1.0 - nz), mix(0.5, 4.0, h_fall));
  }
  return em * hm;
}

vec4 pv_eval_fog_cyc(int b, vec3 cam_pos, vec3 ray_dir, float scene_dist, float jitter, float time_sec, int w, int h) {
  vec3 center = pv.fog_params[b + 0].xyz;
  int shape = int(pv.fog_params[b + 0].w + 0.5);
  vec3 rx = pv.fog_params[b + 1].xyz;
  vec3 fy = pv.fog_params[b + 2].xyz;
  vec3 uz = pv.fog_params[b + 3].xyz;
  vec3 hsz = vec3(pv.fog_params[b + 1].w, pv.fog_params[b + 2].w, pv.fog_params[b + 3].w);
  vec3 alb = pv.fog_params[b + 4].xyz;
  float dens = pv.fog_params[b + 4].w;
  if (dens <= 1e-4) return vec4(0.0, 0.0, 0.0, 1.0);
  float blend_d = pv.fog_params[b + 5].x;
  float h_fall = pv.fog_params[b + 5].y;
  float amb_int = pv.fog_params[b + 5].w;
  float n_str = pv.fog_params[b + 6].x;
  float n_scl = pv.fog_params[b + 6].y;
  float n_spd = pv.fog_params[b + 6].z;
  int base_steps = clamp(int(pv.fog_params[b + 6].w + 0.5), 4, 64);
  float sun_int = pv.fog_params[b + 7].x;
  float aniso = pv.fog_params[b + 7].y;
  float sh_dim = pv.fog_params[b + 7].z;
  float loc_int = pv.fog_params[b + 7].w;

  vec3 rel = cam_pos - center;
  vec3 lo = vec3(dot(rel, rx), dot(rel, fy), dot(rel, uz));
  vec3 ld = vec3(dot(ray_dir, rx), dot(ray_dir, fy), dot(ray_dir, uz));
  float tn, tf;
  float sph_r = max(hsz.x, max(hsz.y, hsz.z));
  if (shape == 1) {
    float qb = dot(lo, ld);
    float qc = dot(lo, lo) - sph_r * sph_r;
    if (qb * qb - qc <= 0.0) return vec4(0.0, 0.0, 0.0, 1.0);
    float s = sqrt(qb * qb - qc);
    tn = -qb - s; tf = -qb + s;
  } else {
    vec3 inv = pv_safe_rcp(ld);
    vec3 ta = (-hsz - lo) * inv;
    vec3 tb = (hsz - lo) * inv;
    vec3 mn = min(ta, tb), mx = max(ta, tb);
    tn = max(max(mn.x, mn.y), mn.z);
    tf = min(min(mx.x, mx.y), mx.z);
  }
  if (tf <= max(tn, 0.0)) return vec4(0.0, 0.0, 0.0, 1.0);
  float t0 = max(0.0, tn);
  float t1 = min(scene_dist, tf);
  float seg_len = t1 - t0;
  if (seg_len <= 0.001) return vec4(0.0, 0.0, 0.0, 1.0);

  float skin_f = 1.0;
  float u0 = 1.0;
  if (blend_d > 1e-3) {
    u0 = pv_fog_u_cyc(shape, hsz, sph_r, blend_d, lo + ld * t0);
    float u1 = pv_fog_u_cyc(shape, hsz, sph_r, blend_d, lo + ld * t1);
    float um = pv_fog_u_cyc(shape, hsz, sph_r, blend_d, lo + ld * (0.5 * (t0 + t1)));
    float pu = max(u0, max(u1, um));
    if (pu < 0.16) {
      float lt = t0, ht = t1;
      for (int it = 0; it < 5; it++) {
        float m1 = mix(lt, ht, 0.381966);
        float m2 = mix(lt, ht, 0.618034);
        if (pv_fog_u_cyc(shape, hsz, sph_r, blend_d, lo + ld * m1) <
            pv_fog_u_cyc(shape, hsz, sph_r, blend_d, lo + ld * m2)) {
          lt = m1;
        } else {
          ht = m2;
        }
      }
      pu = max(pu, pv_fog_u_cyc(shape, hsz, sph_r, blend_d, lo + ld * (0.5 * (lt + ht))));
      if (pu <= 1e-5) return vec4(0.0, 0.0, 0.0, 1.0);
      skin_f = smoothstep(0.0, 0.16, pu);
    }
  }

  float t_end = t1;
  if (u0 >= 0.16 && h_fall < 0.05 && n_str < 0.8 && dens > 2.0) {
    float min_dens = dens * max(0.25, 1.0 - n_str);
    t_end = min(t1, t0 + max(0.75, 7.0 / max(min_dens, 1e-3)));
  }
  seg_len = t_end - t0;

  int ad_steps = int(ceil(min(28.0, float(base_steps) + dens * seg_len * 0.25)));
  int steps = clamp(max(base_steps, ad_steps), 4, 64);
  float dt = seg_len / float(steps);
  bool do_sun = (pv.sun_dir.w > 0.5) && (sun_int > 1e-4);
  vec3 sun_base = do_sun ? (pv.sun_color.xyz * (sun_int * pv_hg_phase(dot(ray_dir, pv.sun_dir.xyz), aniso))) : vec3(0.0);
  int loc_cnt = (loc_int > 1e-4) ? min(pv.counts.w, 24) : 0;

  uint active_mask = 0u;
  vec3 seg_p0 = cam_pos + ray_dir * t0;
  for (int li = 0; li < loc_cnt; li++) {
    int lb = li * 3;
    vec3 lp_ws = pv.local_lights[lb + 0].xyz;
    float lrng = pv.local_lights[lb + 0].w;
    vec3 lrel = lp_ws - seg_p0;
    float proj = clamp(dot(lrel, ray_dir), 0.0, seg_len);
    vec3 diff = lrel - ray_dir * proj;
    if (dot(diff, diff) <= (lrng * lrng)) {
      active_mask |= (1u << uint(li));
    }
  }

  vec3 inscatter = vec3(0.0);
  float trans = 1.0;
  float cached_sun_sh = 1.0;
  uint cached_vis_mask = 0xFFFFFFFFu;
  uint cached_valid_mask = 0u;
  int active_step = 0;
  for (int s = 0; s < steps; s++) {
    float t = t0 + (float(s) + jitter) * dt;
    vec3 lp = lo + ld * t;
    float env = pv_fog_env_cyc(shape, hsz, sph_r, blend_d, h_fall, lp);
    if (env <= 1e-4) continue;
    vec3 P = cam_pos + ray_dir * t;
    float ns = pv_turb(P, time_sec, n_scl, n_spd, n_str);
    float ldens = dens * env * ns;
    if (ldens <= 1e-5) continue;

    bool refresh_sh = (steps <= 8) || ((active_step & 1) == 0);
    vec3 step_l = vec3(amb_int);
    if (do_sun) {
      if (refresh_sh) {
        cached_sun_sh = (pv.sun_color.w > 0.5) ? pv_ss_shadow(P, pv.sun_dir.xyz, 10.0, sh_dim, w, h) : 1.0;
      }
      step_l += sun_base * cached_sun_sh;
    }
    if (active_mask != 0u) {
      vec3 loc_sum = vec3(0.0);
      uint lmask = active_mask;
      while (lmask != 0u) {
        int li = findLSB(lmask);
        uint bit = 1u << uint(li);
        lmask &= lmask - 1u;
        int lb = li * 3;
        vec3 lp_ws = pv.local_lights[lb + 0].xyz;
        float lrng = pv.local_lights[lb + 0].w;
        vec3 to_l = lp_ws - P;
        float dist = length(to_l);
        if (dist >= lrng) continue;
        vec3 L = to_l / max(dist, 1e-4);
        vec3 ldir = pv.local_lights[lb + 1].xyz;
        int lt = int(pv.local_lights[lb + 1].w + 0.5);
        float att = 1.0;
        if (lt == 2) {
          float co = pv.local_lights[lb + 2].w;
          float ca = dot(-L, ldir);
          if (ca <= co) continue;
          att = pv_sat((ca - co) / max(1e-3, 1.0 - co));
        } else if (lt == 3) {
          float ca = dot(-L, ldir);
          if (ca <= 0.0) continue;
          att = ca;
        }
        float nd = pv_sat(dist / lrng);
        float win = (1.0 - nd * nd); win *= win;
        float inv_sq = 1.0 / max(0.05, dist * dist * 4.0 * 3.14159265);
        float ph = pv_hg_phase(dot(ray_dir, L), aniso);
        float lsh = 1.0;
        if (sh_dim > 0.001) {
          if (refresh_sh || ((cached_valid_mask & bit) == 0u)) {
            float raw_sh = pv_ss_shadow(P, L, dist, 1.0, w, h);
            cached_vis_mask = (raw_sh > 0.5) ? (cached_vis_mask | bit) : (cached_vis_mask & ~bit);
            cached_valid_mask |= bit;
          }
          float vis = ((cached_vis_mask & bit) != 0u) ? 1.0 : 0.0;
          lsh = mix(1.0, vis, sh_dim);
        }
        loc_sum += pv.local_lights[lb + 2].xyz * (inv_sq * win * att * ph * lsh);
      }
      step_l += loc_sum * loc_int;
    }

    active_step++;
    float st = exp(-ldens * dt);
    inscatter += trans * (alb * step_l) * (1.0 - st);
    trans *= st;
    if (trans < 0.005) { trans = 0.0; break; }
  }
  inscatter *= skin_f;
  trans = mix(1.0, trans, skin_f);
  return vec4(inscatter, trans);
}

void main() {
  ivec2 h_pc = ivec2(gl_GlobalInvocationID.xy);
  int w = int(pv.screen_time.x);
  int h = int(pv.screen_time.y);
  int hw = max((w + 1) / 2, 1);
  int hh = max((h + 1) / 2, 1);
  if (h_pc.x >= hw || h_pc.y >= hh) return;

  int l_cnt = pv.counts.x;
  int f_cnt = pv.counts.y;
  if (l_cnt <= 0 && f_cnt <= 0) {
    imageStore(pv_out_img, h_pc, vec4(0.0, 0.0, 0.0, 1.0));
    return;
  }

  ivec2 pc = min(h_pc * 2, ivec2(w - 1, h - 1));
  float d_raw = texelFetch(pv_depth_tx, pc, 0).r;
  bool is_sky = (d_raw <= 0.0);
  float d_std = 1.0 - d_raw;
  vec2 uv = (vec2(pc) + 0.5) / vec2(max(w, 1), max(h, 1));
  vec2 ndc = uv * 2.0 - 1.0;
  bool is_persp = (pv.screen_time.w > 0.5);
  vec4 vnear4 = pv.wininv * vec4(ndc, -1.0, 1.0);
  vec3 near_vs = vnear4.xyz / (max(abs(vnear4.w), 1e-6) * (vnear4.w < 0.0 ? -1.0 : 1.0));
  vec3 cam_pos = is_persp ? pv.viewinv[3].xyz : (pv.viewinv * vec4(near_vs, 1.0)).xyz;
  vec4 vfar = pv.wininv * vec4(ndc, 0.0, 1.0);
  vfar /= max(abs(vfar.w), 1e-6) * (vfar.w < 0.0 ? -1.0 : 1.0);
  vec3 ray_dir = is_persp ? normalize((pv.viewinv * vec4(vfar.xyz, 0.0)).xyz) :
                            -normalize(pv.viewinv[2].xyz);

  float scene_dist = 1e6;
  if (!is_sky) {
    vec4 vp = pv.wininv * vec4(ndc, d_std * 2.0 - 1.0, 1.0);
    vp /= max(abs(vp.w), 1e-6) * (vp.w < 0.0 ? -1.0 : 1.0);
    scene_dist = is_persp ? length(vp.xyz) : max(near_vs.z - vp.z, 0.0);
  }

  int f_idx = pv.counts.z;
  float t_sec = pv.screen_time.z;
  uvec2 upx = uvec2(pc);

  vec3 vol_light = vec3(0.0);
  for (int i = 0; i < l_cnt; i++) {
    int b = i * 8;
    if (pv.light_params[b + 1].w <= 1e-4) continue;
    int sc = int(pv.light_params[b + 4].w + 0.5);
    float jit = (sc <= 1) ? pv_r2_noise(upx, f_idx, i) : pv_anim_noise(upx, f_idx, i);
    vol_light += pv_eval_light_cyc(b, cam_pos, ray_dir, scene_dist, jit, t_sec, w, h);
  }

  vec3 fog_ins = vec3(0.0);
  float fog_tr = 1.0;
  for (int f = 0; f < f_cnt; f++) {
    int b = f * 8;
    int sc = int(pv.fog_params[b + 6].w + 0.5);
    float jit = (sc <= 1) ? pv_r2_noise(upx, f_idx, f + 32) : pv_anim_noise(upx, f_idx, f + 32);
    vec4 fr = pv_eval_fog_cyc(b, cam_pos, ray_dir, scene_dist, jit, t_sec, w, h);
    fog_ins += fog_tr * fr.xyz;
    fog_tr *= fr.w;
  }

  vec4 out_val = vec4(max(fog_ins + vol_light, vec3(0.0)), pv_sat(fog_tr));
  if (any(isnan(out_val)) || any(isinf(out_val))) {
    out_val = vec4(0.0, 0.0, 0.0, 1.0);
  }
  imageStore(pv_out_img, h_pc, out_val);
}
)GLSL";

static constexpr const char *kCycPerfVolCompGLSL = R"GLSL(
float pv_lin_z_cyc(float raw_d) {
  if (raw_d <= 0.0) return 1e6;
  float d_std = 1.0 - raw_d;
  vec4 vp = pv.wininv * vec4(0.0, 0.0, d_std * 2.0 - 1.0, 1.0);
  vp /= max(abs(vp.w), 1e-6) * (vp.w < 0.0 ? -1.0 : 1.0);
  return max(-vp.z, 1e-4);
}

void main() {
  ivec2 pc = ivec2(gl_GlobalInvocationID.xy);
  int w = int(pv.screen_time.x);
  int h = int(pv.screen_time.y);
  if (pc.x >= w || pc.y >= h) return;

  if (pv.counts.x <= 0 && pv.counts.y <= 0) {
    return;
  }

  int hw = max((w + 1) / 2, 1);
  int hh = max((h + 1) / 2, 1);
  vec2 h_pos = vec2(pc) * 0.5;
  ivec2 base_h = ivec2(floor(h_pos));
  vec2 fr = h_pos - vec2(base_h);

  vec4 taps[4];
  bool any_vol = false;
  for (int dy = 0; dy <= 1; dy++) {
    for (int dx = 0; dx <= 1; dx++) {
      ivec2 hc = clamp(base_h + ivec2(dx, dy), ivec2(0), ivec2(hw - 1, hh - 1));
      vec4 tap = texelFetch(pv_half_tx, hc, 0);
      taps[dy * 2 + dx] = tap;
      if (any(notEqual(tap.xyz, vec3(0.0))) || tap.w < 1.0) {
        any_vol = true;
      }
    }
  }
  if (!any_vol) {
    return;
  }

  float raw_d = texelFetch(pv_depth_tx, pc, 0).r;
  bool is_sky = (raw_d <= 0.0);
  float z_full = pv_lin_z_cyc(raw_d);

  vec4 acc = vec4(0.0);
  float w_sum = 0.0;
  float best_dz = 1e30;
  vec4 best_tap = vec4(0.0, 0.0, 0.0, 1.0);

  for (int dy = 0; dy <= 1; dy++) {
    for (int dx = 0; dx <= 1; dx++) {
      ivec2 hc = clamp(base_h + ivec2(dx, dy), ivec2(0), ivec2(hw - 1, hh - 1));
      ivec2 spc = min(hc * 2, ivec2(w - 1, h - 1));
      float trd = texelFetch(pv_depth_tx, spc, 0).r;
      bool tsky = (trd <= 0.0);
      vec4 tap = taps[dy * 2 + dx];
      float bw = (dx == 0 ? (1.0 - fr.x) : fr.x) * (dy == 0 ? (1.0 - fr.y) : fr.y);
      float dw = 1.0;
      float dz = 0.0;
      if (is_sky != tsky) {
        dw = 1e-4;
        dz = 1e6;
      } else if (!is_sky) {
        float z_tap = pv_lin_z_cyc(trd);
        dz = abs(z_full - z_tap);
        dw = exp(-dz / max(0.08 * z_full, 0.05));
      }
      if (dz < best_dz) {
        best_dz = dz;
        best_tap = tap;
      }
      float wt = bw * dw;
      acc += tap * wt;
      w_sum += wt;
    }
  }

  vec4 vol = (w_sum > 1e-5) ? (acc / w_sum) : best_tap;
  vec4 src = imageLoad(pv_out_img, pc);
  vec3 out_rgb = src.rgb * vol.w + vol.xyz;
  if (any(isnan(out_rgb)) || any(isinf(out_rgb))) {
    return;
  }
  /* Preserve additive volumetric light beams on Transparent Film (R_ALPHAPREMUL) sky pixels. */
  float beam_peak = max(max(vol.x, vol.y), vol.z);
  float beam_a = clamp(beam_peak / (1.0 + beam_peak), 0.0, 1.0);
  float ext_a = 1.0 - (1.0 - clamp(src.a, 0.0, 1.0)) * vol.w;
  float out_a = clamp(max(ext_a, beam_a), 0.0, 1.0);
  imageStore(pv_out_img, pc, vec4(max(out_rgb, vec3(0.0)), out_a));
}
)GLSL";

struct alignas(16) CycVEFogUBO {
  float wininv[16];
  float viewinv[16];
  float cam_pos[4];
  int screen_mode[4]; /* x=w, y=h, z=fog_mode, w=flags (bit0:affect_sky, bit1:use_pbs, bit2:has_sun) */
  int counts[4];      /* x=local_light_count, y=mist_type, z=0, w=0 */
  float fog_col_dens[4];
  float fog_dist_aniso[4];
  float fog_height_op[4]; /* x=base_h, y=max_h, z=sun_inscatter, w=fog_opacity */
  float sun_dir_energy[4];
  float sun_col_vol[4];   /* rgb=eff_sun_col, w=primary_sun_vol_fac */
  float sky_amb_z[4];
  float sky_amb_px[4];
  float sky_amb_nx[4];
  float sky_amb_py[4];
  float sky_amb_ny[4];
  float local_lights[64][4]; /* Up to 16 local lights x 4 vec4s */
};

static gpu::Shader *g_cyc_ve_fog_sh = nullptr;

static void free_cycles_ve_fog_resources()
{
  if (g_cyc_ve_fog_sh) {
    GPU_shader_free(g_cyc_ve_fog_sh);
    g_cyc_ve_fog_sh = nullptr;
  }
}

static constexpr const char *kCycVEFogGLSL = R"GLSL(
float vef_hg(float cos_t, float g) {
  float g2 = g * g;
  float denom = 1.0 + g2 - 2.0 * g * cos_t;
  return (1.0 / 12.5663706) * (1.0 - g2) / max(0.0001, denom * sqrt(max(0.0001, denom)));
}

float vef_dual_phase(float cos_t, float anisotropy) {
  float g_fwd = clamp(anisotropy, -0.85, 0.85);
  float g_wide = -0.25 * abs(g_fwd);
  float p_fwd = vef_hg(cos_t, g_fwd);
  float p_wide = vef_hg(cos_t, g_wide);
  return min(mix(p_wide, p_fwd, 0.72), 1.8);
}

void vef_step_params(float t0, float seg_len, int k_steps, float u, out float r_t, out float r_dt) {
  float near_s = max(2.0, seg_len * 0.015);
  float log_k = log(1.0 + seg_len / near_s);
  float exp_lu = exp(log_k * u);
  r_t = t0 + near_s * (exp_lu - 1.0);
  r_dt = (near_s * log_k * exp_lu) / float(k_steps);
}

vec3 vef_sky_ambient(vec3 ray_dir) {
  bool use_pbs = (vef.screen_mode.w & 2) != 0;
  if (!use_pbs) {
    return max(vef.sky_amb_z.rgb, vec3(0.02));
  }
  vec2 hxy = ray_dir.xy;
  float hlen2 = dot(hxy, hxy);
  vec3 sky_h;
  if (hlen2 > 1e-6) {
    hxy *= inversesqrt(hlen2);
    vec3 sx = (hxy.x >= 0.0) ? vef.sky_amb_px.rgb : vef.sky_amb_nx.rgb;
    vec3 sy = (hxy.y >= 0.0) ? vef.sky_amb_py.rgb : vef.sky_amb_ny.rgb;
    sky_h = sx * (hxy.x * hxy.x) + sy * (hxy.y * hxy.y);
  }
  else {
    sky_h = 0.25 * (vef.sky_amb_px.rgb + vef.sky_amb_nx.rgb + vef.sky_amb_py.rgb +
                    vef.sky_amb_ny.rgb);
  }
  return max((vef.sky_amb_z.rgb * 0.42 + sky_h * 0.58) * 0.48, vec3(0.004));
}

void main() {
  ivec2 pc = ivec2(gl_GlobalInvocationID.xy);
  int w = vef.screen_mode.x;
  int h = vef.screen_mode.y;
  if (pc.x >= w || pc.y >= h) {
    return;
  }

  float raw_d = texelFetch(vef_depth_tx, pc, 0).r;
  float d_std = 1.0 - raw_d;
  bool is_sky = (d_std >= 0.999999);
  int fog_mode = vef.screen_mode.z;
  int flags = vef.screen_mode.w;
  bool affect_sky = (flags & 1) != 0;
  bool has_sun = (flags & 4) != 0;

  float fog_opacity = clamp(vef.fog_height_op.w, 0.0, 1.0);
  if (fog_opacity <= 1e-4 || (is_sky && !affect_sky)) {
    return;
  }

  vec2 uv = (vec2(pc) + 0.5) / vec2(max(w, 1), max(h, 1));
  vec2 ndc = uv * 2.0 - 1.0;
  bool is_persp = (vef.cam_pos.w > 0.5);
  vec4 vnear4 = vef.wininv * vec4(ndc, -1.0, 1.0);
  vec3 near_vs = vnear4.xyz / ((abs(vnear4.w) < 1e-6) ? 1e-6 : vnear4.w);
  vec3 cam_pos = is_persp ? vef.cam_pos.xyz : (vef.viewinv * vec4(near_vs, 1.0)).xyz;
  vec4 vpos4 = vef.wininv * vec4(ndc, min(d_std, 0.99999) * 2.0 - 1.0, 1.0);
  vec3 view_pos = vpos4.xyz / ((abs(vpos4.w) < 1e-6) ? 1e-6 : vpos4.w);
  vec3 world_pos = (vef.viewinv * vec4(view_pos, 1.0)).xyz;
  vec3 ray_dir = is_persp ? normalize((vef.viewinv * vec4(view_pos, 0.0)).xyz) :
                            -normalize(vef.viewinv[2].xyz);
  float scene_dist = is_sky ? 1e6 :
                              (is_persp ? max(length(view_pos), 0.001) :
                                          max(near_vs.z - view_pos.z, 0.001));

  vec4 src = imageLoad(vef_color_img, pc);
  vec3 col = src.rgb;
  float out_a = clamp(src.a, 0.0, 1.0);

  if (fog_mode == 0) {
    /* Volumetric Fog matching EEVEE vol_fog_trace_comp. */
    float dens = max(vef.fog_col_dens.w, 0.0);
    float t0 = max(vef.fog_dist_aniso.x, 0.0);
    float max_d = max(vef.fog_dist_aniso.z, t0 + 1.0);
    float t1 = is_sky ? max_d : min(scene_dist, max_d);
    if (dens <= 1e-5 || t1 <= t0 + 1e-3) {
      return;
    }
    float seg_len = t1 - t0;
    vec3 fog_albedo = vef.fog_col_dens.rgb;
    float aniso = clamp(vef.fog_dist_aniso.w, -0.9, 0.9);
    float base_h = vef.fog_height_op.x;
    float height_span = max(vef.fog_height_op.y - base_h, 0.5);
    float inv_h_span = 2.5 / height_span;
    vec3 sky_amb = vef_sky_ambient(ray_dir);

    vec3 sun_dir = normalize(vef.sun_dir_energy.xyz);
    float sun_energy = min(max(vef.sun_dir_energy.w, 0.0), 500.0);
    float sun_inscatter = max(vef.fog_height_op.z, 0.0);
    float sun_vol_fac = max(vef.sun_col_vol.w, 0.0);
    bool active_sun = has_sun && (sun_energy > 1e-4) && (sun_inscatter > 1e-4) &&
                      (sun_vol_fac > 1e-5);
    float sun_phase = vef_dual_phase(dot(ray_dir, sun_dir), aniso);
    vec3 sun_base = active_sun ?
                        (vef.sun_col_vol.rgb *
                         (sun_energy * sun_vol_fac * 1.5 * sun_phase * sun_inscatter)) :
                        vec3(0.0);

    int loc_count = vef.counts.x;
    int kSteps = 48;
    vec3 inscatter = vec3(0.0);
    float trans = 1.0;

    for (int s = 0; s < kSteps; s++) {
      float u = (float(s) + 0.5) / float(kSteps);
      float t;
      float dt;
      vef_step_params(t0, seg_len, kSteps, u, t, dt);
      vec3 P = cam_pos + ray_dir * t;
      float h_above = max(P.z - base_h, 0.0);
      float sigma = dens * exp(-h_above * inv_h_span);
      if (sigma <= 1e-6) {
        continue;
      }

      vec3 step_light = sky_amb + sun_base;
      if (loc_count > 0) {
        vec3 loc_sum = vec3(0.0);
        for (int li = 0; li < loc_count; li++) {
          int lb = li * 4;
          vec3 lp = vef.local_lights[lb + 0].xyz;
          float lrng = vef.local_lights[lb + 0].w;
          vec3 to_l = lp - P;
          float d_sq = dot(to_l, to_l);
          float dist = sqrt(max(d_sq, 1e-8));
          if (lrng > 0.0 && dist >= lrng) {
            continue;
          }
          vec3 L = to_l / dist;
          vec3 z_axis = vef.local_lights[lb + 1].xyz;
          int lt = int(vef.local_lights[lb + 1].w + 0.5);
          float atten = 1.0;
          if (lrng > 0.0) {
            float nd = clamp(dist / lrng, 0.0, 1.0);
            float win = 1.0 - nd * nd;
            atten = win * win;
          }
          if (lt == 2) {
            float cos_outer = vef.local_lights[lb + 3].x;
            float cos_inner = vef.local_lights[lb + 3].y;
            float ca = dot(z_axis, L);
            if (ca <= cos_outer) {
              continue;
            }
            atten *= (cos_inner > cos_outer + 1e-4) ?
                         smoothstep(cos_outer, cos_inner, ca) :
                         1.0;
          }
          float r_sq = vef.local_lights[lb + 3].z;
          float geom_pow = 2.0 / max(1e-4, d_sq + r_sq + dist * sqrt(d_sq + r_sq));
          if (lt == 3) {
            geom_pow *= clamp(dot(z_axis, L), 0.0, 1.0);
          }
          float ph = vef_dual_phase(dot(ray_dir, L), aniso);
          loc_sum += vef.local_lights[lb + 2].rgb * (geom_pow * atten * ph);
        }
        step_light += loc_sum;
      }

      float step_trans = exp(-sigma * dt);
      inscatter += trans * (fog_albedo * step_light) * (1.0 - step_trans);
      trans *= step_trans;
      if (trans < 0.005) {
        trans = 0.0;
        break;
      }
    }

    inscatter *= fog_opacity;
    trans = mix(1.0, trans, fog_opacity);
    col = col * trans + inscatter;
    out_a = 1.0 - (1.0 - out_a) * trans;
  }
  else {
    /* Pure Linear / Mist matching EEVEE fog_comp (eevee_visual_env.bsl.hh:3000-3050). */
    float f_start = vef.fog_dist_aniso.x;
    float f_end = max(vef.fog_dist_aniso.y, f_start + 0.001);
    float base_h = vef.fog_height_op.x;
    float max_h = max(vef.fog_height_op.y, base_h + 0.5);

    float t = is_sky ? 1.0 : clamp((scene_dist - f_start) / (f_end - f_start), 0.0, 1.0);
    float fog_fac = t;
    if (fog_mode == 1) {
      int mtype = vef.counts.y;
      if (mtype == 0) {
        fog_fac = t * t;
      }
      else if (mtype == 2) {
        fog_fac = sqrt(t);
      }
    }

    if (is_sky) {
      fog_fac *= exp(-max(ray_dir.z, 0.0) * 4.5);
    }
    else {
      float h_above = max(world_pos.z - base_h, 0.0);
      fog_fac *= exp(-2.0 * h_above / (max_h - base_h));
    }

    fog_fac = clamp(fog_fac * fog_opacity, 0.0, 1.0);

    vec3 sun_col = has_sun ? vef.sun_col_vol.rgb : vec3(0.0);
    vec3 sun_dir = normalize(vef.sun_dir_energy.xyz);
    float sun_energy = min(max(vef.sun_dir_energy.w, 0.0), 25.0);
    float sun_dot = max(dot(ray_dir, sun_dir), 0.0);
    float inscatter_amt = vef.fog_height_op.z * pow(sun_dot, 6.0) * min(sun_energy * 0.25, 2.0);
    vec3 f_col = vef.fog_col_dens.rgb + sun_col * inscatter_amt;

    col = mix(col, f_col, fog_fac);
    out_a = 1.0 - (1.0 - out_a) * (1.0 - fog_fac);
  }

  if (!any(isnan(col)) && !any(isinf(col))) {
    imageStore(vef_color_img, pc, vec4(max(col, vec3(0.0)), clamp(out_a, 0.0, 1.0)));
  }
}
)GLSL";

static bool ensure_cyc_ve_fog_shader()
{
  if (g_cyc_ve_fog_sh) {
    return true;
  }
  static constexpr const char *kUboSrc =
      "struct CycVEFogUBO {\n"
      "  mat4 wininv;\n"
      "  mat4 viewinv;\n"
      "  vec4 cam_pos;\n"
      "  ivec4 screen_mode;\n"
      "  ivec4 counts;\n"
      "  vec4 fog_col_dens;\n"
      "  vec4 fog_dist_aniso;\n"
      "  vec4 fog_height_op;\n"
      "  vec4 sun_dir_energy;\n"
      "  vec4 sun_col_vol;\n"
      "  vec4 sky_amb_z;\n"
      "  vec4 sky_amb_px;\n"
      "  vec4 sky_amb_nx;\n"
      "  vec4 sky_amb_py;\n"
      "  vec4 sky_amb_ny;\n"
      "  vec4 local_lights[64];\n"
      "};\n";
  using namespace blender::gpu::shader;
  ShaderCreateInfo info("pyGPU_Shader");
  info.local_group_size(8, 8, 1);
  info.typedef_source_generated = kUboSrc;
  info.uniform_buf(0, "CycVEFogUBO", "vef");
  info.sampler(0, ImageType::Depth2D, "vef_depth_tx");
  info.image(0,
             gpu::TextureFormat::SFLOAT_16_16_16_16,
             Qualifier::read_write,
             ImageReadWriteType::Float2D,
             "vef_color_img");
  info.compute_source_generated = kCycVEFogGLSL;
  g_cyc_ve_fog_sh = GPU_shader_create_from_info_python(
      reinterpret_cast<const GPUShaderCreateInfo *>(&info));
  return g_cyc_ve_fog_sh != nullptr;
}

struct CycPbsSunEntry {
  float3 dir;
  float energy;
  float3 color;
  float vol_fac;
};

static float3 eval_pbs_sky_dir_cpu(const WorldVisualEnv &ve,
                                   const WorldPbsAtmCoeffs &atm,
                                   const CycPbsSunEntry *suns,
                                   int sun_count,
                                   const float3 V_in)
{
  constexpr float kPi = 3.14159265359f;
  constexpr float kPlanetRadius = 6378100.0f;
  constexpr float kOzoneMinAlt = 20000.0f;
  constexpr float kOzoneWidth = 20000.0f;
  constexpr float kOzoneStart = 6398100.0f;
  constexpr float kOzoneEnd = 6418100.0f;
  constexpr float kIsoPhase = 0.07957747154f;

  const float v_len2 = math::length_squared(V_in);
  const float3 V = (v_len2 > 1e-10f) ? (V_in / std::sqrt(v_len2)) : float3(0.0f, 0.0f, 1.0f);
  const float3 up(0.0f, 0.0f, 1.0f);

  const float air_falloff = 1.0f / std::max(atm.air_scale_h, 10.0f);
  const float aer_falloff = 1.0f / std::max(atm.aer_scale_h, 10.0f);
  const float aer_g = std::clamp(atm.aer_anisotropy, -0.95f, 0.95f);
  const float aer_phase_const = (3.0f / (8.0f * kPi)) * (1.0f - aer_g * aer_g) /
                                (2.0f + aer_g * aer_g);
  const float3 air_ext(atm.air_ext[0], atm.air_ext[1], atm.air_ext[2]);
  const float3 air_scat(atm.air_scat[0], atm.air_scat[1], atm.air_scat[2]);
  const float3 aer_scat(atm.aer_scat[0], atm.aer_scat[1], atm.aer_scat[2]);
  const float3 ozone_ext(atm.ozone_ext[0], atm.ozone_ext[1], atm.ozone_ext[2]);
  const float atm_radius = std::max(atm.atm_radius, kPlanetRadius + 1000.0f);

  auto intersect_sphere = [](float sphere_r, float cos_chi, float radial_dist) -> float2 {
    const float ratio = sphere_r / std::max(radial_dist, 1.0f);
    const float d = ratio * ratio - std::clamp(1.0f - cos_chi * cos_chi, 0.0f, 1.0f);
    if (d < 0.0f) {
      return float2(-1.0f, -1.0f);
    }
    const float sd = std::sqrt(d);
    return float2(radial_dist * (-cos_chi - sd), radial_dist * (-cos_chi + sd));
  };
  auto cos_horizon = [](float r) -> float {
    const float sin_hor = std::min(kPlanetRadius / std::max(r, kPlanetRadius), 1.0f);
    return -std::sqrt(std::max(1.0f - sin_hor * sin_hor, 0.0f));
  };
  auto chapman_upper = [](float z, float c) -> float {
    const float n = 0.761643f * ((1.0f + 2.0f * z) - (c * c * z));
    const float d = c * z + std::sqrt(std::max(z * (1.47721f + 0.273828f * (c * c * z)), 1e-6f));
    return 0.5f * c + (n / std::max(d, 1e-6f));
  };
  auto chapman_horiz = [](float z) -> float {
    const float inv_sqrt_z = 1.0f / std::sqrt(std::max(z, 1e-6f));
    const float s = z * inv_sqrt_z;
    return 0.626657f * (inv_sqrt_z + 2.0f * s);
  };
  auto ozone_density = [](float h) -> float {
    const float s = 2.0f / kOzoneWidth;
    const float o = -2.0f * kOzoneMinAlt / kOzoneWidth - 1.0f;
    return std::clamp(1.0f - std::fabs(h * s + o), 0.0f, 1.0f);
  };
  auto sun_transmittance = [&](float cos_theta, float r) -> float3 {
    if (cos_theta < cos_horizon(r)) {
      return float3(0.0f);
    }
    const float zx = air_falloff * r;
    const float zy = aer_falloff * r;
    const float Zx = air_falloff * kPlanetRadius;
    const float Zy = aer_falloff * kPlanetRadius;
    const float sin_theta = std::sqrt(std::clamp(1.0f - cos_theta * cos_theta, 0.0f, 1.0f));
    float chx = chapman_upper(zx, std::fabs(cos_theta)) * std::exp(std::min(Zx - zx, 40.0f));
    float chy = chapman_upper(zy, std::fabs(cos_theta)) * std::exp(std::min(Zy - zy, 40.0f));
    if (cos_theta < 0.0f) {
      const float z0x = zx * sin_theta;
      const float z0y = zy * sin_theta;
      chx = std::max(2.0f * chapman_horiz(z0x) * std::exp(std::min(Zx - z0x, 40.0f)) - chx, 0.0f);
      chy = std::max(2.0f * chapman_horiz(z0y) * std::exp(std::min(Zy - z0y, 40.0f)) - chy, 0.0f);
    }
    const float2 t_in = intersect_sphere(kOzoneStart, cos_theta, r);
    const float2 t_out = intersect_sphere(kOzoneEnd, cos_theta, r);
    float te1, tx1, te2, tx2;
    if (t_in.x < 0.0f && t_in.y >= 0.0f) {
      te1 = t_in.y;
      tx2 = std::max(t_out.y, te1);
      te2 = tx1 = (tx2 + te1) * 0.5f;
    }
    else {
      te1 = std::max(t_out.x, 0.0f);
      tx1 = (t_in.x >= 0.0f) ? t_in.x : std::max(t_out.y, 0.0f);
      if (t_in.x >= 0.0f && t_out.y > t_in.y) {
        te2 = t_in.y;
        tx2 = t_out.y;
      }
      else {
        tx2 = tx1;
        te2 = tx1 = (tx2 + te1) * 0.5f;
      }
    }
    float oz = 0.0f;
    const float dt1 = std::max(tx1 - te1, 0.0f) * 0.5f;
    const float dt2 = std::max(tx2 - te2, 0.0f) * 0.5f;
    for (int i = 0; i < 2; i++) {
      const float f = (float(i) + 0.5f) * 0.5f;
      const float t1 = te1 + (tx1 - te1) * f;
      const float t2 = te2 + (tx2 - te2) * f;
      const float h1 = std::sqrt(std::max(r * r + t1 * (2.0f * r * cos_theta + t1), 0.0f)) -
                       kPlanetRadius;
      const float h2 = std::sqrt(std::max(r * r + t2 * (2.0f * r * cos_theta + t2), 0.0f)) -
                       kPlanetRadius;
      oz += ozone_density(h1) * dt1 + ozone_density(h2) * dt2;
    }
    oz *= 0.6f;
    const float3 od = air_ext * (chx * atm.air_scale_h) + float3(atm.aer_ext * (chy * atm.aer_scale_h)) +
                      ozone_ext * oz;
    return float3(std::exp(-od.x), std::exp(-od.y), std::exp(-od.z));
  };

  const float cam_alt = std::max(ve.pbs_altitude, 1.0f);
  const float r0 = kPlanetRadius + cam_alt;
  const float3 O = up * r0;
  const float cos_chi = math::dot(up, V);
  const float cos_hor = cos_horizon(r0);
  const float2 t_atm = intersect_sphere(atm_radius, cos_chi, r0);
  float t_exit = std::max(t_atm.y, 0.0f);
  float3 ground_rad(0.0f);

  float3 sun_cols[4] = {};
  float sun_ray_phase[4] = {};
  float sun_mie_phase[4] = {};
  for (int li = 0; li < sun_count && li < 4; li++) {
    const float ldv = math::dot(suns[li].dir, V);
    sun_cols[li] = suns[li].color * suns[li].energy;
    sun_ray_phase[li] = (3.0f / (16.0f * kPi)) * (1.0f + ldv * ldv);
    const float denom = std::max(1.0f + aer_g * aer_g - 2.0f * aer_g * ldv, 1e-4f);
    sun_mie_phase[li] = aer_phase_const * ((1.0f + ldv * ldv) / (denom * std::sqrt(denom)));
  }

  float3 sky_color(0.0f);
  float3 trans(1.0f);
  const float3 g_alb(ve.pbs_ground_color[0], ve.pbs_ground_color[1], ve.pbs_ground_color[2]);

  if (sun_count > 0) {
    constexpr int kSamples = 24;
    for (int s = 0; s < kSamples; s++) {
      const float f0 = float(s) / float(kSamples);
      const float f1 = float(s + 1) / float(kSamples);
      const float t0 = f0 * f0 * t_exit;
      const float t1 = f1 * f1 * t_exit;
      const float t = 0.5f * (t0 + t1);
      const float dt = t1 - t0;

      const float3 P = O + V * t;
      const float r = std::max(math::length(P), kPlanetRadius);
      const float3 N = P / r;
      const float height = r - kPlanetRadius;

      const float d_air = std::exp(-height * air_falloff);
      const float d_aer = std::exp(-height * aer_falloff);
      const float3 air_s = air_scat * d_air;
      const float3 aer_s = aer_scat * d_aer;
      const float3 scat_ms = air_s + aer_s;
      const float3 sigma_e = air_ext * d_air + float3(atm.aer_ext * d_aer) +
                             ozone_ext * ozone_density(height);
      const float3 seg_t(
          std::exp(-sigma_e.x * dt), std::exp(-sigma_e.y * dt), std::exp(-sigma_e.z * dt));

      float3 S(0.0f);
      const float3 ray_frac(air_s.x / std::max(sigma_e.x, 1e-12f),
                            air_s.y / std::max(sigma_e.y, 1e-12f),
                            air_s.z / std::max(sigma_e.z, 1e-12f));
      for (int li = 0; li < sun_count && li < 4; li++) {
        const float cos_sun = math::dot(N, suns[li].dir);
        const float3 sun_t = sun_transmittance(cos_sun, r);
        const float3 single_s = sun_t * (air_s * sun_ray_phase[li] + aer_s * sun_mie_phase[li]);
        const float ms_elev = std::max(cos_sun, 0.0f);
        const float3 ms_lum = (sun_t * (ray_frac * 0.22f + g_alb * (0.08f * ms_elev)) +
                               ray_frac * (0.04f * std::max(cos_sun + 0.2f, 0.0f))) *
                              kIsoPhase;
        S += sun_cols[li] * (single_s + ms_lum * scat_ms * 1.4f);
      }

      const float3 s_int((S.x - S.x * seg_t.x) / std::max(sigma_e.x, 1e-12f),
                         (S.y - S.y * seg_t.y) / std::max(sigma_e.y, 1e-12f),
                         (S.z - S.z * seg_t.z) / std::max(sigma_e.z, 1e-12f));
      sky_color += trans * s_int;
      trans *= seg_t;
    }
  }

  float3 out_col = sky_color + ground_rad * trans;
  const float lum = 0.2126f * out_col.x + 0.7152f * out_col.y + 0.0722f * out_col.z;
  out_col = float3(lum + (out_col.x - lum) * atm.color_sat,
                   lum + (out_col.y - lum) * atm.color_sat,
                   lum + (out_col.z - lum) * atm.color_sat);

  const float hor_angle = std::acos(std::clamp(cos_hor, -1.0f, 1.0f));
  const float chi_angle = std::acos(std::clamp(cos_chi, -1.0f, 1.0f));
  const float nrm_angle = std::clamp((hor_angle - chi_angle) / std::max(hor_angle, 1e-4f), 0.0f, 1.0f);
  const float lt = std::clamp(std::exp(atm.hz_x * nrm_angle) * atm.hz_y - atm.hz_y, 0.0f, 1.0f);
  out_col *= float3(ve.pbs_horizon_tint[0] + (ve.pbs_zenith_tint[0] - ve.pbs_horizon_tint[0]) * lt,
                    ve.pbs_horizon_tint[1] + (ve.pbs_zenith_tint[1] - ve.pbs_horizon_tint[1]) * lt,
                    ve.pbs_horizon_tint[2] + (ve.pbs_zenith_tint[2] - ve.pbs_horizon_tint[2]) * lt);
  out_col *= std::pow(2.0f, ve.pbs_exposure);
  return out_col;
}

void apply_cycles_ve_fog(Depsgraph *depsgraph,
                         const Scene *scene,
                         gpu::Texture *color_tx,
                         gpu::Texture *depth_tx,
                         const float winmat_arr[16],
                         const float /*viewmat_arr*/[16],
                         const float viewinv_arr[16],
                         int width,
                         int height)
{
  if (!scene || !scene->world || !color_tx || !depth_tx || width < 1 || height < 1 ||
      !has_active_cycles_ve_fog(scene) || !ensure_cyc_ve_fog_shader())
  {
    return;
  }

  const World *world = scene->world;
  const WorldVisualEnv &ve = world->visual_env;
  const bool pbr_sky_enabled = (ve.override_flags & WO_VE_OV_VISUAL_ENV) != 0 &&
                               (ve.flags & WO_VE_EN_VISUAL_ENV) != 0 &&
                               ve.sky_type == WO_VE_SKY_PHYSICALLY_BASED;
  const int hide_flag = (depsgraph != nullptr && DEG_get_mode(depsgraph) == DAG_EVAL_RENDER) ?
                            OB_HIDE_RENDER :
                            OB_HIDE_VIEWPORT;

  float4x4 winmat(reinterpret_cast<const float(*)[4]>(winmat_arr));
  float4x4 viewinv(reinterpret_cast<const float(*)[4]>(viewinv_arr));
  float4x4 wininv = math::invert(winmat);
  const float3 cam_pos = viewinv.location();

  CycVEFogUBO u{};
  std::memcpy(u.wininv, wininv.base_ptr(), sizeof(u.wininv));
  std::memcpy(u.viewinv, viewinv_arr, sizeof(u.viewinv));
  u.cam_pos[0] = cam_pos.x;
  u.cam_pos[1] = cam_pos.y;
  u.cam_pos[2] = cam_pos.z;
  u.cam_pos[3] = (winmat[3][3] == 0.0f) ? 1.0f : 0.0f;

  CycPbsSunEntry suns[4] = {};
  int sun_count = 0;
  int loc_count = 0;
  constexpr int kMaxLocalLights = 16;

  if (depsgraph != nullptr) {
    DEGObjectIterSettings deg_settings = {nullptr};
    deg_settings.depsgraph = depsgraph;
    deg_settings.flags = DEG_OBJECT_ITER_FOR_RENDER_ENGINE_FLAGS;
    DEG_OBJECT_ITER_BEGIN (&deg_settings, ob) {
      if (ob == nullptr || ob->type != OB_LAMP || ob->data == nullptr) {
        continue;
      }
      if ((ob->visibility_flag & hide_flag) != 0) {
        continue;
      }
      const blender::Light *la = id_cast<const blender::Light *>(ob->data);
      const float power = BKE_light_power(*la);
      if (power <= 1e-5f) {
        continue;
      }
      const float4x4 &m = ob->object_to_world();
      if (la->type == LA_SUN) {
        const float3 dir_raw(m[2][0], m[2][1], m[2][2]);
        const float dir_len = math::length(dir_raw);
        if (dir_len < 1e-6f) {
          continue;
        }
        const CycPbsSunEntry entry = {
            dir_raw / dir_len,
            power,
            BKE_light_color(*la),
            std::max(la->volume_fac, 0.0f),
        };
        if (sun_count < 4) {
          int pos = sun_count++;
          while (pos > 0 && suns[pos - 1].energy < entry.energy) {
            suns[pos] = suns[pos - 1];
            pos--;
          }
          suns[pos] = entry;
        }
        else if (entry.energy > suns[3].energy) {
          int pos = 3;
          while (pos > 0 && suns[pos - 1].energy < entry.energy) {
            suns[pos] = suns[pos - 1];
            pos--;
          }
          suns[pos] = entry;
        }
      }
      else if (ve.fog_mode == WO_VE_FOG_VOLUMETRIC && loc_count < kMaxLocalLights) {
        const float vol_fac = std::max(la->volume_fac, 0.0f);
        if (vol_fac <= 1e-5f) {
          continue;
        }
        const float3 pos_ws = m.location();
        float3 z_axis = math::normalize(m.z.xyz());
        if (math::length_squared(z_axis) < 1e-8f) {
          z_axis = float3(0.0f, 0.0f, 1.0f);
        }
        const float rng = (la->mode & LA_CUSTOM_ATTENUATION) ?
                              std::max(0.5f, la->att_dist) :
                              -1.0f;
        const int lt = (la->type == LA_SPOT) ? 2 : ((la->type == LA_AREA) ? 3 : 1);
        float rad = std::max(la->radius, 0.01f);
        float p_val = power * (0.25f / float(M_PI)) * vol_fac;
        float cos_outer = 0.0f;
        float cos_inner = 0.0f;
        if (la->type == LA_SPOT) {
          const float half_ang = std::clamp(la->spotsize * 0.5f, 0.01f, 1.55f);
          cos_outer = std::cos(half_ang);
          cos_inner = std::cos(std::clamp(half_ang * (1.0f - la->spotblend), 0.0f, half_ang));
        }
        else if (la->type == LA_AREA) {
          const float3 ob_scale = math::max(math::abs(math::to_scale(m)), float3(1e-3f));
          const float sx = std::max(la->area_size * ob_scale.x, 0.01f);
          const float sy_raw = (la->area_shape == LA_AREA_SQUARE ||
                                la->area_shape == LA_AREA_DISK) ?
                                   la->area_size :
                                   la->area_sizey;
          const float sy = std::max(sy_raw * ob_scale.y, 0.01f);
          const float area_rect = sx * sy;
          rad = std::max(0.001f, std::hypot(sx * 0.5f, sy * 0.5f) * 0.5f);
          /* Match EEVEE Light::point_radiance_get() MRP scaling so volume brightness scales
           * physically with power rather than collapsing/exploding with 1 / area. */
          const float tmp = float(M_PI_2) / (float(M_PI_2) + std::sqrt(area_rect));
          const float mrp_scaling = tmp + (1.0f - tmp) * float(M_1_PI);
          float area_power = power;
          if (la->mode & LA_UNNORMALIZED) {
            float norm_area = area_rect;
            if (la->area_shape == LA_AREA_DISK || la->area_shape == LA_AREA_ELLIPSE) {
              norm_area *= float(M_PI) * 0.25f;
            }
            area_power *= norm_area;
          }
          p_val = area_power * float(M_1_PI) * mrp_scaling * vol_fac;
        }
        const float3 col = BKE_light_color(*la);
        const int lb = loc_count * 4;
        u.local_lights[lb + 0][0] = pos_ws.x;
        u.local_lights[lb + 0][1] = pos_ws.y;
        u.local_lights[lb + 0][2] = pos_ws.z;
        u.local_lights[lb + 0][3] = rng;
        u.local_lights[lb + 1][0] = z_axis.x;
        u.local_lights[lb + 1][1] = z_axis.y;
        u.local_lights[lb + 1][2] = z_axis.z;
        u.local_lights[lb + 1][3] = float(lt);
        u.local_lights[lb + 2][0] = col.x * p_val;
        u.local_lights[lb + 2][1] = col.y * p_val;
        u.local_lights[lb + 2][2] = col.z * p_val;
        u.local_lights[lb + 2][3] = 0.0f;
        u.local_lights[lb + 3][0] = cos_outer;
        u.local_lights[lb + 3][1] = cos_inner;
        u.local_lights[lb + 3][2] = rad * rad;
        u.local_lights[lb + 3][3] = 0.0f;
        loc_count++;
      }
    }
    DEG_OBJECT_ITER_END;
  }

  const float3 primary_sun_dir = (sun_count > 0) ? suns[0].dir : float3(0.0f, 0.0f, 1.0f);
  const float primary_sun_energy = (sun_count > 0) ? suns[0].energy : 0.0f;
  const float primary_sun_vol_fac = (sun_count > 0) ? suns[0].vol_fac : 0.0f;
  float3 eff_sun_col(0.0f);
  if (sun_count > 0) {
    float sun_tint[3] = {1.0f, 1.0f, 1.0f};
    if (pbr_sky_enabled && (ve.flags & WO_VE_PBS_TINT_SUN_FROM_SKY) != 0) {
      BKE_world_pbs_eval_sun_tint(ve, primary_sun_dir.z, sun_tint);
    }
    eff_sun_col = float3(suns[0].color.x * sun_tint[0],
                         suns[0].color.y * sun_tint[1],
                         suns[0].color.z * sun_tint[2]);
  }

  int flags = 0;
  if ((ve.flags & WO_VE_LFOG_AFFECT_SKY) != 0) flags |= 1;
  if (pbr_sky_enabled) flags |= 2;
  if (sun_count > 0) flags |= 4;
  u.screen_mode[0] = width;
  u.screen_mode[1] = height;
  u.screen_mode[2] = ve.fog_mode;
  u.screen_mode[3] = flags;
  u.counts[0] = loc_count;
  u.counts[1] = int(world->mistype);
  u.counts[2] = 0;
  u.counts[3] = 0;

  u.fog_col_dens[0] = ve.fog_color[0];
  u.fog_col_dens[1] = ve.fog_color[1];
  u.fog_col_dens[2] = ve.fog_color[2];
  u.fog_col_dens[3] = ve.fog_density;

  const float f_start = (ve.fog_mode == WO_VE_FOG_MIST) ? world->miststa : ve.fog_start;
  const float f_end = (ve.fog_mode == WO_VE_FOG_MIST) ? (world->miststa + world->mistdist) :
                                                        ve.fog_end;
  u.fog_dist_aniso[0] = f_start;
  u.fog_dist_aniso[1] = f_end;
  u.fog_dist_aniso[2] = ve.fog_max_distance;
  u.fog_dist_aniso[3] = ve.fog_anisotropy;

  u.fog_height_op[0] = ve.fog_base_height;
  u.fog_height_op[1] = ve.fog_max_height;
  u.fog_height_op[2] = ve.fog_sun_inscatter;
  u.fog_height_op[3] = std::clamp(ve.lfog_opacity, 0.0f, 1.0f);

  u.sun_dir_energy[0] = primary_sun_dir.x;
  u.sun_dir_energy[1] = primary_sun_dir.y;
  u.sun_dir_energy[2] = primary_sun_dir.z;
  u.sun_dir_energy[3] = primary_sun_energy;

  u.sun_col_vol[0] = eff_sun_col.x;
  u.sun_col_vol[1] = eff_sun_col.y;
  u.sun_col_vol[2] = eff_sun_col.z;
  u.sun_col_vol[3] = primary_sun_vol_fac;

  auto store_v3 = [](float dst[4], const float3 &v) {
    dst[0] = v.x;
    dst[1] = v.y;
    dst[2] = v.z;
    dst[3] = 0.0f;
  };
  if (ve.fog_mode == WO_VE_FOG_VOLUMETRIC) {
    if (pbr_sky_enabled) {
      const WorldPbsAtmCoeffs atm = BKE_world_pbs_compute_atm(ve);
      store_v3(u.sky_amb_z, eval_pbs_sky_dir_cpu(ve, atm, suns, sun_count, float3(0.0f, 0.0f, 1.0f)));
      store_v3(u.sky_amb_px, eval_pbs_sky_dir_cpu(ve, atm, suns, sun_count, float3(1.0f, 0.0f, 0.14f)));
      store_v3(u.sky_amb_nx, eval_pbs_sky_dir_cpu(ve, atm, suns, sun_count, float3(-1.0f, 0.0f, 0.14f)));
      store_v3(u.sky_amb_py, eval_pbs_sky_dir_cpu(ve, atm, suns, sun_count, float3(0.0f, 1.0f, 0.14f)));
      store_v3(u.sky_amb_ny, eval_pbs_sky_dir_cpu(ve, atm, suns, sun_count, float3(0.0f, -1.0f, 0.14f)));
    }
    else {
      const float3 hor(std::max(world->horr, 0.02f),
                       std::max(world->horg, 0.02f),
                       std::max(world->horb, 0.02f));
      store_v3(u.sky_amb_z, hor);
      store_v3(u.sky_amb_px, hor);
      store_v3(u.sky_amb_nx, hor);
      store_v3(u.sky_amb_py, hor);
      store_v3(u.sky_amb_ny, hor);
    }
  }

  gpu::UniformBuf *ubo = GPU_uniformbuf_create_ex(sizeof(u), &u, "du_cyc_vef_ubo");
  GPU_debug_group_begin("Cycles Visual Env Fog");
  GPU_shader_bind(g_cyc_ve_fog_sh);
  GPU_uniformbuf_bind(ubo, 0);
  GPU_texture_bind_ex(depth_tx, GPUSamplerState::default_sampler(), 0);
  GPU_texture_image_bind(color_tx, 0);
  GPU_compute_dispatch(g_cyc_ve_fog_sh, (width + 7) / 8, (height + 7) / 8, 1);
  GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
  GPU_texture_image_unbind_all();
  GPU_shader_unbind();
  GPU_debug_group_end();
  GPU_uniformbuf_free(ubo);
}

static bool ensure_cyc_pv_shader()
{
  static constexpr const char *kUboSrc =
      "struct CycPerfVolUBO {\n"
      "  mat4 viewproj;\n"
      "  mat4 wininv;\n"
      "  mat4 viewinv;\n"
      "  ivec4 counts;\n"
      "  vec4 screen_time;\n"
      "  vec4 sun_dir;\n"
      "  vec4 sun_color;\n"
      "  vec4 light_params[128];\n"
      "  vec4 fog_params[128];\n"
      "  vec4 local_lights[72];\n"
      "};\n";
  if (!g_cyc_pv_sh) {
    const DuPySamplerBinding samplers[1] = {
        {0, DU_SAMP_DEPTH_2D, "pv_depth_tx"},
    };
    DuPyComputeDesc desc{};
    desc.typedef_source = kUboSrc;
    desc.ubo_type_name = "CycPerfVolUBO";
    desc.ubo_name = "pv";
    desc.ubo_slot = 0;
    desc.samplers = samplers;
    desc.sampler_count = 1;
    desc.out_image_slot = 0;
    desc.out_image_name = "pv_out_img";
    const std::string full_src = std::string(kCycPerfVolGLSL_A) + kCycPerfVolGLSL_B +
                                 kCycPerfVolGLSL_C;
    desc.local_size_x = 8;
    desc.local_size_y = 8;
    desc.local_size_z = 1;
    desc.compute_source = full_src.c_str();
    g_cyc_pv_sh = reinterpret_cast<gpu::Shader *>(host_shader_compile_pygpu_compute(&desc));
  }
  if (!g_cyc_pv_comp_sh) {
    using namespace blender::gpu::shader;
    ShaderCreateInfo info("pyGPU_Shader");
    info.local_group_size(8, 8, 1);
    info.typedef_source_generated = kUboSrc;
    info.uniform_buf(0, "CycPerfVolUBO", "pv");
    info.sampler(0, ImageType::Depth2D, "pv_depth_tx");
    info.sampler(1, ImageType::Float2D, "pv_half_tx");
    info.image(0,
               gpu::TextureFormat::SFLOAT_16_16_16_16,
               Qualifier::read_write,
               ImageReadWriteType::Float2D,
               "pv_out_img");
    info.compute_source_generated = kCycPerfVolCompGLSL;
    g_cyc_pv_comp_sh = GPU_shader_create_from_info_python(
        reinterpret_cast<const GPUShaderCreateInfo *>(&info));
  }
  return g_cyc_pv_sh != nullptr && g_cyc_pv_comp_sh != nullptr;
}

void apply_cycles_perf_volumetrics(Depsgraph *depsgraph,
                                   const Scene *scene,
                                   gpu::Texture *color_tx,
                                   gpu::Texture *depth_tx,
                                   const float winmat_arr[16],
                                   const float viewmat_arr[16],
                                   const float viewinv_arr[16],
                                   int width,
                                   int height)
{
  if (!depsgraph || !scene || !color_tx || !depth_tx || width < 1 || height < 1) {
    return;
  }

  float4x4 winmat(reinterpret_cast<const float(*)[4]>(winmat_arr));
  float4x4 viewmat(reinterpret_cast<const float(*)[4]>(viewmat_arr));
  float4x4 viewinv(reinterpret_cast<const float(*)[4]>(viewinv_arr));
  float4x4 wininv = math::invert(winmat);
  float4x4 viewproj = winmat * viewmat;
  const float3 cam_pos = viewinv.location();

  CycPerfVolUBO u{};
  std::memcpy(u.viewproj, viewproj.base_ptr(), sizeof(u.viewproj));
  std::memcpy(u.wininv, wininv.base_ptr(), sizeof(u.wininv));
  std::memcpy(u.viewinv, viewinv_arr, sizeof(u.viewinv));

  struct FogCand {
    float dist_sq;
    float vecs[8][4];
  };
  std::vector<FogCand> fogs;

  int pv_light_cnt = 0;
  int loc_scene_cnt = 0;
  float best_sun_pow = 0.0f;
  float3 best_sun_dir(0.0f, 0.0f, 1.0f);
  float3 best_sun_col(0.0f);
  bool best_sun_sh = false;

  auto set_v4 = [](float dst[4], float x, float y, float z, float w) {
    dst[0] = x;
    dst[1] = y;
    dst[2] = z;
    dst[3] = w;
  };

  DEGObjectIterSettings deg_settings = {nullptr};
  deg_settings.depsgraph = depsgraph;
  deg_settings.flags = DEG_OBJECT_ITER_FOR_RENDER_ENGINE_FLAGS;

  DEG_OBJECT_ITER_BEGIN (&deg_settings, ob) {
    if (!ob || (ob->visibility_flag & OB_HIDE_CAMERA) != 0) {
      /* Lights/Empties don't normally set OB_HIDE_CAMERA; check viewport/render via iterator. */
    }
    if (ob->type == OB_LAMP && ob->data != nullptr) {
      const blender::Light *la = id_cast<const blender::Light *>(ob->data);
      const float raw_power = BKE_light_power(*la);
      const float4x4 &ob_mat = ob->object_to_world();
      const float3 pos_ws = ob_mat.location();
      float3 ax = math::normalize(ob_mat.x.xyz());
      float3 ay = math::normalize(ob_mat.y.xyz());
      float3 az = math::normalize(ob_mat.z.xyz());
      if (math::length_squared(az) < 1e-8f) {
        az = float3(0.0f, 0.0f, 1.0f);
      }
      const float3 beam_dir = -az;
      float3 col = BKE_light_color(*la);
      if (la->type == LA_SUN && scene->world != nullptr) {
        float tint[3] = {1.0f, 1.0f, 1.0f};
        BKE_world_pbs_eval_sun_tint(scene->world->visual_env, az.z, tint);
        col = float3(col.x * tint[0], col.y * tint[1], col.z * tint[2]);
      }

      if (la->type == LA_SUN && raw_power > best_sun_pow) {
        best_sun_pow = raw_power;
        best_sun_dir = az;
        best_sun_col = col;
        best_sun_sh = (la->mode & LA_SHADOW) != 0;
      }
      else if (la->type != LA_SUN && raw_power > 1e-4f &&
               loc_scene_cnt < CYC_PV_MAX_LOCAL_SCENE_LIGHTS)
      {
        const float rng = (la->mode & LA_CUSTOM_ATTENUATION) ?
                              math::max(0.5f, la->att_dist) :
                              math::clamp(std::sqrt(raw_power / 0.01f), 2.0f, 250.0f);
        const int lt = (la->type == LA_SPOT) ? 2 : ((la->type == LA_AREA) ? 3 : 1);
        const float co = (la->type == LA_SPOT) ?
                             std::cos(math::clamp(la->spotsize * 0.5f, 0.01f, 1.55f)) :
                             0.0f;
        const int lb = loc_scene_cnt * 3;
        set_v4(u.local_lights[lb + 0], pos_ws.x, pos_ws.y, pos_ws.z, rng);
        set_v4(u.local_lights[lb + 1], beam_dir.x, beam_dir.y, beam_dir.z, float(lt));
        set_v4(u.local_lights[lb + 2], col.x * raw_power, col.y * raw_power, col.z * raw_power, co);
        loc_scene_cnt++;
      }

      const IDProperty *pv = pv_find_idp_group(&la->id, "perf_volumetric");
      const DuIDPropHandle *pvh = reinterpret_cast<const DuIDPropHandle *>(pv);
      if (!pv || !host_idp_bool(pvh, "enabled", false) || pv_light_cnt >= CYC_PV_MAX_LIGHTS) {
        continue;
      }
      const float user_int = std::max(0.0f, host_idp_float(pvh, "intensity", 1.0f));
      if (user_int <= 1e-4f) {
        continue;
      }
      const bool use_light_int = host_idp_bool(pvh, "use_light_intensity", true);
      if (use_light_int && raw_power <= 1e-5f) {
        continue;
      }

      const float fade_dist = std::max(0.0f, host_idp_float(pvh, "fade_distance", 0.0f));
      const int samp_mode = host_idp_int(pvh, "sampling_mode", 0);
      const int samples = (samp_mode == 1) ?
                              1 :
                              std::clamp(host_idp_int(pvh, "samples", 24), 8, 64);
      const float aniso = std::clamp(host_idp_float(pvh, "anisotropy", 0.5f), -0.9f, 0.9f);
      const float d_soft = std::clamp(host_idp_float(pvh, "depth_softness", 0.15f), 0.0f, 5.0f);
      const float n_str = std::clamp(host_idp_float(pvh, "noise_strength", 0.35f), 0.0f, 1.0f);
      const float n_scl = std::max(0.02f, host_idp_float(pvh, "noise_scale", 1.0f));
      const float n_spd = std::max(0.0f, host_idp_float(pvh, "noise_speed", 0.5f));
      const bool use_sh = ((la->mode & LA_SHADOW) != 0) && host_idp_bool(pvh, "use_shadows", true);
      const float sh_dim = std::clamp(host_idp_float(pvh, "shadow_dimmer", 1.0f), 0.0f, 1.0f);

      const float auto_range = (la->mode & LA_CUSTOM_ATTENUATION) ?
                                   std::max(0.5f, la->att_dist) :
                                   std::clamp(
                                       std::sqrt(std::max(raw_power, 0.1f)) * 3.5f, 4.0f, 250.0f);
      int pv_type = 1;
      int sp_shape = 0;
      float range = (fade_dist > 0.0f) ? fade_dist : auto_range;
      float param_a = 0.0f, param_b = 0.0f, half_h0 = 0.5f;
      float3 r_scl = ax, u_scl = ay;
      float total_int = user_int;
      if (la->type == LA_SUN) {
        pv_type = 0;
        range = (fade_dist > 0.0f) ? fade_dist : 150.0f;
        total_int *= use_light_int ? (raw_power * 0.25f) : 0.75f;
      }
      else {
        total_int *= use_light_int ? (raw_power * 0.12f) : 1.5f;
      }

      if (la->type == LA_SPOT) {
        pv_type = 2;
        sp_shape = std::clamp(host_idp_int(pvh, "spot_shape", 0), 0, 2);
        const float ho = std::clamp(la->spotsize * 0.5f, 0.01f, 1.55f);
        const float co = std::cos(ho);
        const float ia = ho * (1.0f - std::clamp(la->spotblend, 0.0f, 0.999f));
        param_a = co;
        param_b = std::max(std::cos(ia), co + 1e-4f);
        if (sp_shape == 1) {
          const float2 bsz = pv_read_vec2(pv, "box_size", float2(2.0f, 2.0f));
          const float3 obs = math::max(math::abs(math::to_scale(ob_mat)), float3(1e-3f));
          r_scl = ax * (2.0f / std::max(0.05f, bsz.x * obs.x));
          u_scl = ay * (2.0f / std::max(0.05f, bsz.y * obs.y));
        }
        else if (sp_shape == 2) {
          const float th = std::tan(ho);
          const float asp = std::clamp(host_idp_float(pvh, "pyramid_aspect", 1.0f), 0.1f, 10.0f);
          float fw = 2.0f * th, fh = 2.0f * th;
          if (asp >= 1.0f) fw *= asp;
          else fh /= asp;
          r_scl = ax * (2.0f / std::max(fw, 1e-3f));
          u_scl = ay * (2.0f / std::max(fh, 1e-3f));
        }
        else {
          const float cot = co / std::sqrt(std::max(1e-5f, 1.0f - co * co));
          r_scl = ax * cot;
          u_scl = ay * cot;
        }
      }
      else if (la->type == LA_AREA) {
        const bool is_ell = ELEM(la->area_shape, LA_AREA_DISK, LA_AREA_ELLIPSE);
        pv_type = is_ell ? 4 : 3;
        const float3 obs = math::max(math::abs(math::to_scale(ob_mat)), float3(1e-3f));
        const float sx = std::max(0.02f, la->area_size * obs.x);
        const float sy_raw = ELEM(la->area_shape, LA_AREA_RECT, LA_AREA_ELLIPSE) ? la->area_sizey :
                                                                                   la->area_size;
        const float sy = std::max(0.02f, sy_raw * obs.y);
        param_a = std::tan(std::clamp(la->area_spread, 0.01f, 2.967f) * 0.5f);
        param_b = sx * 0.5f;
        half_h0 = sy * 0.5f;
      }

      const int b = pv_light_cnt * 8;
      set_v4(u.light_params[b + 0], pos_ws.x, pos_ws.y, pos_ws.z, range);
      set_v4(u.light_params[b + 1], beam_dir.x, beam_dir.y, beam_dir.z, total_int);
      set_v4(u.light_params[b + 2], col.x, col.y, col.z, float(pv_type));
      set_v4(u.light_params[b + 3], param_a, param_b, aniso, d_soft);
      set_v4(u.light_params[b + 4], n_str, n_scl, n_spd, float(samples));
      set_v4(u.light_params[b + 5], fade_dist, sh_dim, use_sh ? 1.0f : 0.0f, 0.0f);
      set_v4(u.light_params[b + 6], r_scl.x, r_scl.y, r_scl.z, float(sp_shape));
      set_v4(u.light_params[b + 7], u_scl.x, u_scl.y, u_scl.z, half_h0);
      pv_light_cnt++;
    }
    else if (ob->type == OB_EMPTY && ob->empty_drawtype == OB_EMPTY_LOCAL_FOG) {
      const IDProperty *lvf = pv_find_idp_group(&ob->id, "local_volumetric_fog");
      const DuIDPropHandle *fh = reinterpret_cast<const DuIDPropHandle *>(lvf);
      const float dens = lvf ? std::max(0.0f, host_idp_float(fh, "density", 0.18f)) : 0.18f;
      if (dens <= 1e-4f) {
        continue;
      }
      const float4x4 &ob_mat = ob->object_to_world();
      const float3 center = ob_mat.location();
      const float3 obs = math::max(math::abs(math::to_scale(ob_mat)), float3(1e-4f));
      const float3 psz = pv_read_vec3(lvf, "size", float3(10.0f, 10.0f, 4.0f));
      const float3 hsz = math::max(psz * 0.5f * obs, float3(0.05f));
      const float3 rx = math::normalize(ob_mat.x.xyz());
      const float3 fy = math::normalize(ob_mat.y.xyz());
      const float3 uz = math::normalize(ob_mat.z.xyz());

      const int shape = lvf ? std::clamp(host_idp_int(fh, "shape", 0), 0, 1) : 0;
      const float3 alb = math::clamp(
          pv_read_vec3(lvf, "albedo", float3(0.75f, 0.80f, 0.86f)), float3(0.0f), float3(1.0f));
      const float blend_d = lvf ? std::max(0.0f, host_idp_float(fh, "blend_distance", 1.5f)) : 1.5f;
      const float h_fall = lvf ? std::clamp(host_idp_float(fh, "height_falloff", 0.25f), 0.0f, 1.0f) : 0.25f;
      const float d_soft = lvf ? std::clamp(host_idp_float(fh, "depth_softness", 0.60f), 0.05f, 5.0f) : 0.60f;
      const float amb_int = lvf ? std::max(0.0f, host_idp_float(fh, "ambient_intensity", 0.35f)) : 0.35f;
      const float n_str = lvf ? std::clamp(host_idp_float(fh, "noise_strength", 0.45f), 0.0f, 1.0f) : 0.45f;
      const float n_scl = lvf ? std::max(0.02f, host_idp_float(fh, "noise_scale", 0.25f)) : 0.25f;
      const float n_spd = lvf ? std::max(0.0f, host_idp_float(fh, "noise_speed", 0.35f)) : 0.35f;
      const int samples = lvf ? std::clamp(host_idp_int(fh, "sample_count", 16), 4, 64) : 16;
      const bool r_sun = !lvf || host_idp_bool(fh, "receive_sun_light", true);
      const float sun_int = r_sun ? (lvf ? std::max(0.0f, host_idp_float(fh, "sun_intensity", 1.0f)) : 1.0f) : 0.0f;
      const bool r_loc = !lvf || host_idp_bool(fh, "receive_local_lights", true);
      const float loc_int = r_loc ? (lvf ? std::max(0.0f, host_idp_float(fh, "local_light_intensity", 1.0f)) : 1.0f) : 0.0f;
      const float aniso = lvf ? std::clamp(host_idp_float(fh, "anisotropy", 0.55f), -0.9f, 0.9f) : 0.55f;
      const bool r_sh = !lvf || host_idp_bool(fh, "receive_shadows", true);
      const float sh_dim = r_sh ? (lvf ? std::clamp(host_idp_float(fh, "shadow_dimmer", 0.85f), 0.0f, 1.0f) : 0.85f) : 0.0f;

      FogCand fc{};
      fc.dist_sq = math::distance_squared(center, cam_pos);
      set_v4(fc.vecs[0], center.x, center.y, center.z, float(shape));
      set_v4(fc.vecs[1], rx.x, rx.y, rx.z, hsz.x);
      set_v4(fc.vecs[2], fy.x, fy.y, fy.z, hsz.y);
      set_v4(fc.vecs[3], uz.x, uz.y, uz.z, hsz.z);
      set_v4(fc.vecs[4], alb.x, alb.y, alb.z, dens);
      set_v4(fc.vecs[5], blend_d, h_fall, d_soft, amb_int);
      set_v4(fc.vecs[6], n_str, n_scl, n_spd, float(samples));
      set_v4(fc.vecs[7], sun_int, aniso, sh_dim, loc_int);
      fogs.push_back(fc);
    }
  }
  DEG_OBJECT_ITER_END;

  std::sort(fogs.begin(), fogs.end(), [](const FogCand &a, const FogCand &b) {
    return a.dist_sq < b.dist_sq;
  });
  const int fog_cnt = std::min<int>(int(fogs.size()), CYC_PV_MAX_FOGS);
  if (pv_light_cnt == 0 && fog_cnt == 0) {
    if (g_cyc_pv_copy_tx) {
      GPU_texture_free(g_cyc_pv_copy_tx);
      g_cyc_pv_copy_tx = nullptr;
    }
    if (g_cyc_pv_half_tx) {
      GPU_texture_free(g_cyc_pv_half_tx);
      g_cyc_pv_half_tx = nullptr;
    }
    g_cyc_pv_w = g_cyc_pv_h = 0;
    return;
  }
  if (!ensure_cyc_pv_shader()) {
    return;
  }

  for (int i = 0; i < fog_cnt; i++) {
    for (int k = 0; k < 8; k++) {
      std::memcpy(u.fog_params[i * 8 + k], fogs[i].vecs[k], sizeof(float) * 4);
    }
  }

  if (best_sun_pow > 1e-5f) {
    const float cp = std::clamp(best_sun_pow, 0.01f, 30.0f);
    set_v4(u.sun_dir, best_sun_dir.x, best_sun_dir.y, best_sun_dir.z, 1.0f);
    set_v4(u.sun_color,
           best_sun_col.x * cp,
           best_sun_col.y * cp,
           best_sun_col.z * cp,
           best_sun_sh ? 1.0f : 0.0f);
  }

  const float fps = std::max(
      float(scene->r.frs_sec) / std::max(float(scene->r.frs_sec_base), 1e-4f), 1.0f);
  const float time_sec = float(scene->r.cfra + scene->r.subframe) / fps;
  u.counts[0] = pv_light_cnt;
  u.counts[1] = fog_cnt;
  u.counts[2] = int32_t(scene->r.cfra) * 131;
  u.counts[3] = loc_scene_cnt;
  u.screen_time[0] = float(width);
  u.screen_time[1] = float(height);
  u.screen_time[2] = time_sec;
  u.screen_time[3] = (winmat[3][3] == 0.0f) ? 1.0f : 0.0f;

  const int half_w = std::max((width + 1) / 2, 1);
  const int half_h = std::max((height + 1) / 2, 1);
  if (g_cyc_pv_w != width || g_cyc_pv_h != height || !g_cyc_pv_half_tx) {
    if (g_cyc_pv_copy_tx) {
      GPU_texture_free(g_cyc_pv_copy_tx);
      g_cyc_pv_copy_tx = nullptr;
    }
    if (g_cyc_pv_half_tx) {
      GPU_texture_free(g_cyc_pv_half_tx);
      g_cyc_pv_half_tx = nullptr;
    }
    g_cyc_pv_half_tx = GPU_texture_create_2d("du_cyc_pv_half_tx",
                                             half_w,
                                             half_h,
                                             1,
                                             GPU_texture_format(color_tx),
                                             GPU_TEXTURE_USAGE_SHADER_READ |
                                                 GPU_TEXTURE_USAGE_SHADER_WRITE,
                                             nullptr);
    if (!g_cyc_pv_half_tx) {
      g_cyc_pv_w = 0;
      g_cyc_pv_h = 0;
      return;
    }
    g_cyc_pv_w = width;
    g_cyc_pv_h = height;
  }

  GPU_debug_group_begin("Cycles Perf Volumetrics");

  if (!g_cyc_pv_ubo) {
    g_cyc_pv_ubo = GPU_uniformbuf_create_ex(sizeof(CycPerfVolUBO), &u, "du_cyc_pv_ubo");
  }
  else {
    GPU_uniformbuf_update(g_cyc_pv_ubo, &u);
  }
  gpu::UniformBuf *ubo = g_cyc_pv_ubo;
  const GPUSamplerState samp_near = GPUSamplerState::default_sampler();

  /* Pass 1: Half-resolution volumetric raymarch. */
  GPU_shader_bind(g_cyc_pv_sh);
  GPU_uniformbuf_bind(ubo, 0);
  GPU_texture_bind_ex(depth_tx, samp_near, 0);
  GPU_texture_image_bind(g_cyc_pv_half_tx, 0);
  GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
  GPU_compute_dispatch(g_cyc_pv_sh, uint((half_w + 7) / 8), uint((half_h + 7) / 8), 1);
  GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);

  /* Pass 2: In-place full-resolution depth-aware bilateral composite (zero copy). */
  GPU_shader_bind(g_cyc_pv_comp_sh);
  GPU_uniformbuf_bind(ubo, 0);
  GPU_texture_bind_ex(depth_tx, samp_near, 0);
  GPU_texture_bind_ex(g_cyc_pv_half_tx, samp_near, 1);
  GPU_texture_image_bind(color_tx, 0);
  GPU_compute_dispatch(g_cyc_pv_comp_sh, uint((width + 7) / 8), uint((height + 7) / 8), 1);
  GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);

  GPU_texture_image_unbind_all();
  GPU_shader_unbind();
  GPU_debug_group_end();
}

void run_cycles_custom_passes(const Scene *scene,
                              gpu::Texture *color_tx,
                              const DuFrameAuxContext *aux)
{
  if (!color_tx || !aux) {
    return;
  }
  const DuCorePluginExports *fx = get_exports();
  if (!fx || !fx->run_custom_passes) {
    return;
  }
  fx->run_custom_passes(DU_STAGE_AFTER_FOG,
                        reinterpret_cast<const DuSceneHandle *>(scene),
                        reinterpret_cast<DuGpuTexture *>(color_tx),
                        aux);
  fx->run_custom_passes(DU_STAGE_POST_FX,
                        reinterpret_cast<const DuSceneHandle *>(scene),
                        reinterpret_cast<DuGpuTexture *>(color_tx),
                        aux);
}

void capture_eevee_debug_aov(const Scene *scene,
                             const DuFrameAuxContext *aux,
                             int width,
                             int height)
{
  if (!aux || width < 1 || height < 1) {
    return;
  }
  const DuCorePluginExports *fx = get_exports();
  if (!fx || !fx->run_custom_passes) {
    return;
  }
  if (!g_debug_aov_tx || g_debug_aov_w != width || g_debug_aov_h != height) {
    if (g_debug_aov_tx) {
      GPU_texture_free(g_debug_aov_tx);
    }
    g_debug_aov_tx = GPU_texture_create_2d(
        "du_pass_debug_aov",
        width,
        height,
        1,
        gpu::TextureFormat::SFLOAT_16_16_16_16,
        GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE |
            GPU_TEXTURE_USAGE_ATTACHMENT,
        nullptr);
    g_debug_aov_w = width;
    g_debug_aov_h = height;
  }
  /* Stage 3 = DU_STAGE_CAPTURE_DEBUG_AOV (handled inside du_core_fx.dll). */
  fx->run_custom_passes(3,
                        reinterpret_cast<const DuSceneHandle *>(scene),
                        reinterpret_cast<DuGpuTexture *>(g_debug_aov_tx),
                        aux);
}

void set_active_frame_aux(const DuFrameAuxContext *aux)
{
  if (aux) {
    g_active_aux = *aux;
    g_has_active_aux = true;
  }
  else {
    g_has_active_aux = false;
    g_active_aux = {};
  }
}

const DuFrameAuxContext *get_active_frame_aux()
{
  return g_has_active_aux ? &g_active_aux : nullptr;
}

gpu::Texture *get_debug_aov_texture()
{
  return g_debug_aov_tx;
}

void clear_active_frame_aux()
{
  g_has_active_aux = false;
  g_active_aux = {};
}

}  // namespace blender::du_core_host

namespace blender {

void DRW_du_run_cycles_f12_fx(Depsgraph *depsgraph,
                              const Scene *scene,
                              gpu::Texture *color_tx,
                              int width,
                              int height,
                              const float winmat_arr[16],
                              const float viewinv_arr[16],
                              const float *depth_linear_data,
                              int depth_channels,
                              const float *normal_ws_data,
                              int normal_channels,
                              const float *ao_data,
                              int ao_channels,
                              const float *diff_dir_data,
                              int diff_dir_channels,
                              const float *diff_col_data,
                              int diff_col_channels)
{
  if (!scene || !color_tx || width < 1 || height < 1) {
    return;
  }
  DuFrameAuxContext aux{};
  std::memcpy(aux.winmat, winmat_arr, sizeof(aux.winmat));
  std::memcpy(aux.viewinv, viewinv_arr, sizeof(aux.viewinv));
  float4x4 winmat(reinterpret_cast<const float(*)[4]>(winmat_arr));
  float4x4 viewinv(reinterpret_cast<const float(*)[4]>(viewinv_arr));
  float4x4 wininv = math::invert(winmat);
  float4x4 viewmat = math::invert(viewinv);
  std::memcpy(aux.wininv, wininv.ptr(), sizeof(aux.wininv));
  std::memcpy(aux.viewmat, viewmat.ptr(), sizeof(aux.viewmat));
  float3 cam_pos = viewinv.location();
  aux.camera_pos[0] = cam_pos.x;
  aux.camera_pos[1] = cam_pos.y;
  aux.camera_pos[2] = cam_pos.z;
  aux.camera_pos[3] = (winmat[3][3] == 0.0f) ? 1.0f : 0.0f;
  aux.width = width;
  aux.height = height;
  aux.frame = scene->r.cfra;
  aux.is_cycles = true;
  aux.is_image_render = true;
  aux.is_playback = false;
  aux.use_evaluated = true;
  aux.prepass_normal_is_signed = true;

  gpu::Texture *depth_lin_tx = nullptr;
  gpu::Texture *depth_revz_tx = nullptr;
  gpu::Texture *normal_tx = nullptr;
  gpu::FrameBuffer *depth_fb = nullptr;

  const size_t total = size_t(width) * size_t(height);

  if (depth_linear_data && depth_channels >= 1) {
    std::vector<float> z1(total);
    for (size_t i = 0; i < total; i++) {
      z1[i] = depth_linear_data[i * size_t(depth_channels)];
    }
    depth_lin_tx = GPU_texture_create_2d("du_cyc_f12_zlin",
                                         width,
                                         height,
                                         1,
                                         gpu::TextureFormat::SFLOAT_32,
                                         GPU_TEXTURE_USAGE_SHADER_READ,
                                         z1.data());
    depth_revz_tx = GPU_texture_create_2d("du_cyc_f12_zrev",
                                          width,
                                          height,
                                          1,
                                          gpu::TextureFormat::SFLOAT_32_DEPTH,
                                          GPU_TEXTURE_USAGE_SHADER_READ |
                                              GPU_TEXTURE_USAGE_ATTACHMENT,
                                          nullptr);
    if (depth_lin_tx && depth_revz_tx) {
      gpu::Shader *sh = GPU_shader_create_from_info_name("draw_external_depth_to_revz");
      if (sh) {
        struct alignas(16) DepthUBO {
          float winmat[16];
          float wininv[16];
          float viewmat[16];
          float viewinv[16];
          float cam_pos[4];
          int size_flags[4];
        } u{};
        std::memcpy(u.winmat, aux.winmat, sizeof(u.winmat));
        std::memcpy(u.wininv, aux.wininv, sizeof(u.wininv));
        std::memcpy(u.viewmat, aux.viewmat, sizeof(u.viewmat));
        std::memcpy(u.viewinv, aux.viewinv, sizeof(u.viewinv));
        std::memcpy(u.cam_pos, aux.camera_pos, sizeof(u.cam_pos));
        u.size_flags[0] = width;
        u.size_flags[1] = height;

        gpu::UniformBuf *ubo = GPU_uniformbuf_create_ex(sizeof(u), &u, "du_zrev_ubo");
        depth_fb = GPU_framebuffer_create("du_zrev_fb");
        GPU_framebuffer_texture_attach(depth_fb, depth_revz_tx, 0, 0);
        GPU_framebuffer_bind(depth_fb);
        GPU_framebuffer_viewport_set(depth_fb, 0, 0, width, height);
        GPU_depth_test(GPU_DEPTH_ALWAYS);
        GPU_depth_mask(true);
        GPU_color_mask(false, false, false, false);
        GPU_shader_bind(sh);
        GPU_uniformbuf_bind(ubo, 0);
        GPU_texture_bind_ex(depth_lin_tx, GPUSamplerState::default_sampler(), 0);
        gpu::Batch *tri = GPU_batch_procedural_triangles_get();
        GPU_batch_set_shader(tri, sh);
        GPU_batch_draw_range(tri, 0, 3);
        GPU_shader_unbind();
        GPU_color_mask(true, true, true, true);
        GPU_depth_test(GPU_DEPTH_NONE);
        GPU_framebuffer_restore();
        GPU_framebuffer_free(depth_fb);
        GPU_uniformbuf_free(ubo);
        GPU_shader_free(sh);
        GPU_memory_barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_TEXTURE_UPDATE);
        aux.depth_tx = reinterpret_cast<DuGpuTexture *>(depth_revz_tx);
      }
    }
  }

  if (normal_ws_data && normal_channels >= 3) {
    std::vector<float> n4(total * 4);
    for (size_t i = 0; i < total; i++) {
      n4[i * 4 + 0] = normal_ws_data[i * size_t(normal_channels) + 0];
      n4[i * 4 + 1] = normal_ws_data[i * size_t(normal_channels) + 1];
      n4[i * 4 + 2] = normal_ws_data[i * size_t(normal_channels) + 2];
      n4[i * 4 + 3] = (normal_channels >= 4) ? normal_ws_data[i * size_t(normal_channels) + 3] :
                                               1.0f;
    }
    normal_tx = GPU_texture_create_2d("du_cyc_f12_nrm",
                                      width,
                                      height,
                                      1,
                                      gpu::TextureFormat::SFLOAT_32_32_32_32,
                                      GPU_TEXTURE_USAGE_SHADER_READ,
                                      n4.data());
    aux.prepass_normal_tx = reinterpret_cast<DuGpuTexture *>(normal_tx);
  }

  if (du_core_host::is_ed_decal_albedo_needed(scene, true) && depth_revz_tx && normal_tx) {
    gpu::Texture *da_tx = du_core_host::render_decal_albedo(
        depsgraph,
        aux.winmat,
        aux.viewmat,
        aux.viewinv,
        depth_revz_tx,
        normal_tx,
        true,
        width,
        height);
    aux.decal_albedo_tx = reinterpret_cast<DuGpuTexture *>(da_tx);
    GPU_flush();
  }

  gpu::Texture *ao_pass_tx = nullptr;
  gpu::Texture *diff_dir_tx = nullptr;
  gpu::Texture *diff_col_tx = nullptr;
  if (du_core_host::is_ed_ao_shadow_needed(scene, true) && depth_revz_tx && normal_tx) {
    auto upload_rgba = [&](const char *name, const float *src, int ch) -> gpu::Texture * {
      if (!src || ch < 1) {
        return nullptr;
      }
      std::vector<float> buf(total * 4);
      for (size_t i = 0; i < total; i++) {
        const float *p = src + i * size_t(ch);
        buf[i * 4 + 0] = p[0];
        buf[i * 4 + 1] = (ch >= 2) ? p[1] : p[0];
        buf[i * 4 + 2] = (ch >= 3) ? p[2] : p[0];
        buf[i * 4 + 3] = (ch >= 4) ? p[3] : 1.0f;
      }
      return GPU_texture_create_2d(name,
                                   width,
                                   height,
                                   1,
                                   gpu::TextureFormat::SFLOAT_16_16_16_16,
                                   GPU_TEXTURE_USAGE_SHADER_READ,
                                   buf.data());
    };
    ao_pass_tx = upload_rgba("du_cyc_f12_ao", ao_data, ao_channels);
    diff_dir_tx = upload_rgba("du_cyc_f12_dd", diff_dir_data, diff_dir_channels);
    diff_col_tx = upload_rgba("du_cyc_f12_dc", diff_col_data, diff_col_channels);
    gpu::Texture *as_tx = du_core_host::render_cycles_ed_ao_shadow(depsgraph,
                                                                   scene,
                                                                   aux.winmat,
                                                                   aux.wininv,
                                                                   aux.viewmat,
                                                                   aux.viewinv,
                                                                   depth_revz_tx,
                                                                   normal_tx,
                                                                   true,
                                                                   width,
                                                                   height,
                                                                   ao_pass_tx,
                                                                   diff_dir_tx,
                                                                   diff_col_tx);
    aux.ed_ao_shadow_tx = reinterpret_cast<DuGpuTexture *>(as_tx);
    GPU_flush();
  }

  if (du_core_host::has_active_cycles_ve_fog(scene) && depth_revz_tx) {
    du_core_host::apply_cycles_ve_fog(depsgraph,
                                      scene,
                                      color_tx,
                                      depth_revz_tx,
                                      aux.winmat,
                                      aux.viewmat,
                                      aux.viewinv,
                                      width,
                                      height);
    GPU_flush();
  }

  if (du_core_host::has_active_perf_volumetrics(scene, depsgraph) && depth_revz_tx) {
    du_core_host::apply_cycles_perf_volumetrics(depsgraph,
                                                scene,
                                                color_tx,
                                                depth_revz_tx,
                                                aux.winmat,
                                                aux.viewmat,
                                                aux.viewinv,
                                                width,
                                                height);
    GPU_flush();
  }

  if (du_core_host::has_active_motion_blur_volumes(scene, depsgraph) && depth_revz_tx) {
    du_core_host::apply_static_motion_blur(depsgraph,
                                           scene,
                                           color_tx,
                                           depth_revz_tx,
                                           aux.winmat,
                                           aux.viewmat,
                                           aux.viewinv,
                                           width,
                                           height,
                                           false);
    GPU_flush();
  }

  du_core_host::run_cycles_custom_passes(scene, color_tx, &aux);
  GPU_flush();
  {
    struct ActiveAuxScopeGuard {
      explicit ActiveAuxScopeGuard(const DuFrameAuxContext *ctx)
      {
        du_core_host::set_active_frame_aux(ctx);
      }
      ~ActiveAuxScopeGuard()
      {
        du_core_host::clear_active_frame_aux();
      }
    } aux_guard(&aux);
    DRW_post_process_apply_texture(scene, color_tx, true);
    GPU_flush();
  }

  if (ao_pass_tx) GPU_texture_free(ao_pass_tx);
  if (diff_dir_tx) GPU_texture_free(diff_dir_tx);
  if (diff_col_tx) GPU_texture_free(diff_col_tx);
  if (normal_tx) GPU_texture_free(normal_tx);
  if (depth_revz_tx) GPU_texture_free(depth_revz_tx);
  if (depth_lin_tx) GPU_texture_free(depth_lin_tx);
}

}  // namespace blender
