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

#include "BKE_light.h"
#include "BKE_node.hh"
#include "BKE_world_expanse_clouds.hh"
#include "BKE_world_pbs_sun_tint.hh"
#include "BLI_listbase.hh"
#include "BLI_string.hh"
#include "DNA_light_types.h"
#include "DNA_node_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"
#include "DNA_world_types.h"

#include "DEG_depsgraph_query.hh"

#include "GPU_capabilities.hh"
#include "GPU_debug.hh"
#include "GPU_state.hh"
#include "GPU_texture.hh"

#include "eevee_instance.hh"
#include "eevee_visual_env.hh"

namespace blender::eevee {

namespace {

static void hash_float(uint64_t &h, float f)
{
  uint32_t bits = 0;
  std::memcpy(&bits, &f, sizeof(bits));
  h ^= uint64_t(bits) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
}

static void free_tex_if_valid(gpu::Texture *&tx)
{
  if (tx != nullptr) {
    GPU_texture_free(tx);
    tx = nullptr;
  }
}

static void upload_slot_texture(gpu::Texture *&dst_tx,
                                uint64_t &dst_hash,
                                const ExpanseSlotTexture &src,
                                const char *debug_name)
{
  if (dst_tx != nullptr && dst_hash == src.hash) {
    return;
  }
  free_tex_if_valid(dst_tx);
  const gpu::TextureFormat fmt = (src.channels == 4) ? gpu::TextureFormat::UNORM_8_8_8_8 :
                                                       gpu::TextureFormat::UNORM_8;
  if (src.depth > 1) {
    /* EEVEE invariant: always pass nullptr to GPU_texture_create_3d and upload via GPU_DATA_UBYTE. */
    dst_tx = GPU_texture_create_3d(debug_name,
                                   src.width,
                                   src.height,
                                   src.depth,
                                   1,
                                   fmt,
                                   GPU_TEXTURE_USAGE_SHADER_READ,
                                   nullptr);
    GPU_texture_update(dst_tx, GPU_DATA_UBYTE, src.data.data());
  }
  else {
    dst_tx = GPU_texture_create_2d(
        debug_name, src.width, src.height, 1, fmt, GPU_TEXTURE_USAGE_SHADER_READ, nullptr);
    GPU_texture_update(dst_tx, GPU_DATA_UBYTE, src.data.data());
  }
  dst_hash = src.hash;
}

}  // namespace

void CustomCloudLayerGPU::free_textures()
{
  for (int i = 0; i < 6; i++) {
    free_tex_if_valid(slot_tx[i]);
    slot_hash[i] = 0;
  }
  active = false;
  casts_shadows = false;
}

VisualEnvironment::~VisualEnvironment()
{
  for (int i = 0; i < VE_MAX_CUSTOM_CLOUD_LAYERS; i++) {
    custom_layers_[i].free_textures();
  }
  free_tex_if_valid(cloud_cov_tx_);
  free_tex_if_valid(cloud_base_tx_);
  free_tex_if_valid(cloud_struct_tx_);
  free_tex_if_valid(cloud_detail_tx_);
  free_tex_if_valid(cloud_warp_tx_);
  free_tex_if_valid(cloud_stbn_tx_);
  free_tex_if_valid(dummy_2d_tx_);
  free_tex_if_valid(dummy_3d_tx_);
  free_tex_if_valid(dummy_shadow_tx_);
  free_tex_if_valid(dummy_refl_tx_);
}

void VisualEnvironment::ensure_dummy_textures()
{
  if (dummy_2d_tx_ == nullptr) {
    const uint8_t zero = 0;
    dummy_2d_tx_ = GPU_texture_create_2d("VE_Dummy2D",
                                         1,
                                         1,
                                         1,
                                         gpu::TextureFormat::UNORM_8,
                                         GPU_TEXTURE_USAGE_SHADER_READ,
                                         nullptr);
    GPU_texture_update(dummy_2d_tx_, GPU_DATA_UBYTE, &zero);
  }
  if (dummy_3d_tx_ == nullptr) {
    const uint8_t zero[4] = {128, 128, 128, 0};
    dummy_3d_tx_ = GPU_texture_create_3d("VE_Dummy3D",
                                         1,
                                         1,
                                         1,
                                         1,
                                         gpu::TextureFormat::UNORM_8_8_8_8,
                                         GPU_TEXTURE_USAGE_SHADER_READ,
                                         nullptr);
    GPU_texture_update(dummy_3d_tx_, GPU_DATA_UBYTE, zero);
  }
  if (dummy_shadow_tx_ == nullptr) {
    const float white[2] = {1.0f, 1e6f};
    dummy_shadow_tx_ = GPU_texture_create_2d("VE_DummyCloudShadow",
                                             1,
                                             1,
                                             1,
                                             gpu::TextureFormat::SFLOAT_16_16,
                                             GPU_TEXTURE_USAGE_SHADER_READ,
                                             nullptr);
    GPU_texture_update(dummy_shadow_tx_, GPU_DATA_FLOAT, white);
  }
  if (dummy_refl_tx_ == nullptr) {
    const float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    dummy_refl_tx_ = GPU_texture_create_2d("VE_DummyCloudRefl",
                                           1,
                                           1,
                                           1,
                                           gpu::TextureFormat::SFLOAT_16_16_16_16,
                                           GPU_TEXTURE_USAGE_SHADER_READ,
                                           nullptr);
    GPU_texture_update(dummy_refl_tx_, GPU_DATA_FLOAT, clear);
  }
}

void VisualEnvironment::ensure_cloud_noise_textures()
{
  ensure_dummy_textures();
  if (!any_clouds_enabled() || cloud_base_tx_ != nullptr) {
    return;
  }

  /* Pull canonical tileable 6-channel Expanse noise set shared 1:1 with Cycles. */
  const ExpanseCloudNoiseSet &ns = BKE_world_expanse_clouds_noise_get();

  cloud_cov_tx_ = GPU_texture_create_2d("VE_ExpanseCov2D",
                                        EXPANSE_COV_2D_RES,
                                        EXPANSE_COV_2D_RES,
                                        1,
                                        gpu::TextureFormat::UNORM_8,
                                        GPU_TEXTURE_USAGE_SHADER_READ,
                                        nullptr);
  GPU_texture_update(cloud_cov_tx_, GPU_DATA_UBYTE, ns.cov_2d.data());

  cloud_base_tx_ = GPU_texture_create_3d("VE_ExpanseBase3D",
                                         EXPANSE_BASE_3D_RES,
                                         EXPANSE_BASE_3D_RES,
                                         EXPANSE_BASE_3D_RES,
                                         1,
                                         gpu::TextureFormat::UNORM_8,
                                         GPU_TEXTURE_USAGE_SHADER_READ,
                                         nullptr);
  GPU_texture_update(cloud_base_tx_, GPU_DATA_UBYTE, ns.base_3d.data());

  cloud_struct_tx_ = GPU_texture_create_3d("VE_ExpanseStruct3D",
                                           EXPANSE_STRUCT_3D_RES,
                                           EXPANSE_STRUCT_3D_RES,
                                           EXPANSE_STRUCT_3D_RES,
                                           1,
                                           gpu::TextureFormat::UNORM_8,
                                           GPU_TEXTURE_USAGE_SHADER_READ,
                                           nullptr);
  GPU_texture_update(cloud_struct_tx_, GPU_DATA_UBYTE, ns.struct_3d.data());

  cloud_detail_tx_ = GPU_texture_create_3d("VE_ExpanseDetail3D",
                                           EXPANSE_DETAIL_3D_RES,
                                           EXPANSE_DETAIL_3D_RES,
                                           EXPANSE_DETAIL_3D_RES,
                                           1,
                                           gpu::TextureFormat::UNORM_8,
                                           GPU_TEXTURE_USAGE_SHADER_READ,
                                           nullptr);
  GPU_texture_update(cloud_detail_tx_, GPU_DATA_UBYTE, ns.detail_3d.data());

  /* Pack normalized curl warp into portable UNORM_8_8_8_8 ([0..255] -> [-1..1] in shader). */
  std::vector<uint8_t> warp_u8(ns.warp_3d.size());
  for (size_t i = 0; i < ns.warp_3d.size(); i++) {
    int v = int(ns.warp_3d[i]) + 128;
    warp_u8[i] = uint8_t(std::clamp(v, 0, 255));
  }
  cloud_warp_tx_ = GPU_texture_create_3d("VE_ExpanseWarp3D",
                                         EXPANSE_WARP_3D_RES,
                                         EXPANSE_WARP_3D_RES,
                                         EXPANSE_WARP_3D_RES,
                                         1,
                                         gpu::TextureFormat::UNORM_8_8_8_8,
                                         GPU_TEXTURE_USAGE_SHADER_READ,
                                         nullptr);
  GPU_texture_update(cloud_warp_tx_, GPU_DATA_UBYTE, warp_u8.data());

  cloud_stbn_tx_ = GPU_texture_create_3d("VE_ExpanseSTBN3D",
                                         EXPANSE_STBN_XY_RES,
                                         EXPANSE_STBN_XY_RES,
                                         EXPANSE_STBN_Z_RES,
                                         1,
                                         gpu::TextureFormat::UNORM_8,
                                         GPU_TEXTURE_USAGE_SHADER_READ,
                                         nullptr);
  GPU_texture_update(cloud_stbn_tx_, GPU_DATA_UBYTE, ns.stbn_3d.data());
}

void VisualEnvironment::init()
{
  pbr_sky_enabled_ = false;
  cloud_layer_enabled_ = false;
  clouds_enabled_ = false;
  base_clouds_enabled_ = false;
  base_cloud_reproj_ = false;
  any_custom_reproj_ = false;
  any_cloud_reproj_ = false;
  base_cloud_shadows_enabled_ = false;
  custom_layer_count_ = 0;
  any_noise_pending_ = false;
  cloud_shadows_enabled_ = false;
  fog_enabled_ = false;
  vol_fog_enabled_ = false;
  vol_fog_rt_enabled_ = false;
  vol_fog_tag_enabled_ = false;
  if (inst_.is_light_bake || inst_.scene == nullptr || inst_.scene->world == nullptr) {
    return;
  }
  const blender::World *world = inst_.scene->world;
  const WorldVisualEnv &ve = world->visual_env;

  pbr_sky_enabled_ = (ve.override_flags & WO_VE_OV_VISUAL_ENV) != 0 &&
                     (ve.flags & WO_VE_EN_VISUAL_ENV) != 0 &&
                     ve.sky_type == WO_VE_SKY_PHYSICALLY_BASED;

  cloud_layer_enabled_ = (ve.override_flags & WO_VE_OV_CLOUD_LAYER) != 0 &&
                         (ve.flags & WO_VE_EN_CLOUD_LAYER) != 0 &&
                         (ve.flags & WO_VE_EN_VISUAL_ENV) != 0 &&
                         ve.sky_type != WO_VE_SKY_NONE && ve.cl_coverage > 1e-3f &&
                         ve.cl_opacity > 1e-3f;

  base_clouds_enabled_ = (ve.override_flags & WO_VE_OV_VOL_CLOUDS) != 0 &&
                         (ve.flags & WO_VE_EN_VOL_CLOUDS) != 0 && ve.vc_density > 1e-4f &&
                         ve.vc_coverage > 1e-3f;

  bool any_custom_shadows = false;
  for (const WorldCloudLayer &cl_ref : world->cloud_layers) {
    const WorldCloudLayer *cl = &cl_ref;
    if (custom_layer_count_ >= VE_MAX_CUSTOM_CLOUD_LAYERS) {
      break;
    }
    if ((cl->flags & WO_CLOUD_LF_ENABLED) == 0 || cl->density <= 1e-4f) {
      continue;
    }
    custom_layer_count_++;
    if ((cl->flags & WO_CLOUD_LF_CAST_SHADOWS) != 0 && cl->max_shadow_intensity > 1e-4f) {
      any_custom_shadows = true;
    }
    if ((cl->flags & WO_CLOUD_LF_REPROJECTION) != 0) {
      any_custom_reproj_ = true;
    }
  }
  clouds_enabled_ = base_clouds_enabled_ || (custom_layer_count_ > 0);
  base_cloud_reproj_ = base_clouds_enabled_ && ((ve.flags & WO_VE_VC_REPROJECTION) != 0);
  any_cloud_reproj_ = base_cloud_reproj_ || any_custom_reproj_;

  /* Free unused custom layer slots to release GPU memory immediately. */
  for (int i = custom_layer_count_; i < VE_MAX_CUSTOM_CLOUD_LAYERS; i++) {
    custom_layers_[i].free_textures();
  }
  if (custom_layer_count_ == 0) {
    custom_col_arr_[0].free();
    custom_col_arr_[1].free();
    custom_dep_arr_[0].free();
    custom_dep_arr_[1].free();
    custom_arr_layers_ = 0;
    custom_arr_extent_ = int2(0);
  }

  if (!clouds_enabled_) {
    clouds_hist_tx_[0].free();
    clouds_hist_tx_[1].free();
    clouds_depth_hist_tx_[0].free();
    clouds_depth_hist_tx_[1].free();
    cloud_shadow_tx_.free();
    cloud_shadow_tmp_tx_.free();
    prev_cloud_shadow_hash_ = 0;
    hist_extent_ = int2(0);
    hist_valid_ = false;
  }
  if (!any_clouds_enabled()) {
    cloud_refl_tx_.free();
    cloud_refl_depth_tx_.free();
    prev_cloud_refl_hash_ = 0;
  }

  const bool fog_on = (ve.override_flags & WO_VE_OV_FOG) != 0 && (ve.flags & WO_VE_EN_FOG) != 0;
  vol_fog_enabled_ = fog_on && (ve.fog_mode == WO_VE_FOG_VOLUMETRIC) && (ve.fog_density > 1e-5f) &&
                     (ve.lfog_opacity > 1e-4f);
  vol_fog_rt_enabled_ = vol_fog_enabled_ && GPU_ray_query_support() && inst_.rt_scene.enabled();
  const bool fog_ss = fog_on &&
                      (ve.fog_mode == WO_VE_FOG_MIST || ve.fog_mode == WO_VE_FOG_LINEAR) &&
                      (ve.lfog_opacity > 1e-4f);
  fog_enabled_ = fog_ss || vol_fog_enabled_;
  vol_fog_tag_enabled_ = vol_fog_enabled_ && !vol_fog_rt_enabled_;
  if (!vol_fog_enabled_) {
    vol_fog_hist_tx_[0].free();
    vol_fog_hist_tx_[1].free();
    vol_fog_depth_hist_tx_[0].free();
    vol_fog_depth_hist_tx_[1].free();
    vol_fog_hist_extent_ = int2(0);
    vol_fog_hist_valid_ = false;
    vol_fog_hash_ = 0;
    prev_vol_fog_hash_ = 0;
  }
  world_ibl_scale_ = 1.0f;
  pbs_probe_hash_ = 0;

  collect_suns();

  base_cloud_shadows_enabled_ = base_clouds_enabled_ && (ve.flags & WO_VE_VC_CLOUD_SHADOWS) != 0 &&
                                ve.vc_cloud_shadow_strength > 1e-4f && sun_count_ > 0 &&
                                primary_sun_dir_.z > 0.03f;
  cloud_shadows_enabled_ = (base_cloud_shadows_enabled_ ||
                            (any_custom_shadows && sun_count_ > 0 && primary_sun_dir_.z > 0.03f));

  uint64_t ch = 0x9b6f1a23d4e5c871ULL;
  ch ^= uint64_t(cloud_layer_enabled_ ? 1 : 0) | (uint64_t(base_clouds_enabled_ ? 2 : 0)) |
        (uint64_t(custom_layer_count_) << 2);
  ch ^= uint64_t(sun_count_) + 0x9e3779b97f4a7c15ULL + (ch << 6) + (ch >> 2);
  for (int i = 0; i < sun_count_; i++) {
    hash_float(ch, sun_dirs_energy_[i].x);
    hash_float(ch, sun_dirs_energy_[i].y);
    hash_float(ch, sun_dirs_energy_[i].z);
    hash_float(ch, sun_dirs_energy_[i].w);
    hash_float(ch, sun_colors_size_[i].x);
    hash_float(ch, sun_colors_size_[i].y);
    hash_float(ch, sun_colors_size_[i].z);
  }
  if (pbr_sky_enabled_) {
    hash_float(ch, float(ve.pbs_model));
    hash_float(ch, ve.pbs_exposure);
    hash_float(ch, ve.pbs_air_density);
    hash_float(ch, ve.pbs_air_max_altitude);
    hash_float(ch, ve.pbs_aerosol_density);
    hash_float(ch, ve.pbs_aerosol_max_altitude);
    hash_float(ch, ve.pbs_aerosol_anisotropy);
    hash_float(ch, ve.pbs_ozone_density);
  }
  const float cur_frame = (inst_.scene != nullptr) ?
                              (float(inst_.scene->r.cfra) + inst_.scene->r.subframe) :
                              0.0f;
  const float cur_fps = (inst_.scene != nullptr && inst_.scene->r.frs_sec > 0) ?
                            (float(inst_.scene->r.frs_sec) /
                             std::max(inst_.scene->r.frs_sec_base, 1e-4f)) :
                            24.0f;
  const float time_sec = cur_frame / cur_fps;
  if (cloud_layer_enabled_) {
    hash_float(ch, ve.cl_coverage);
    hash_float(ch, ve.cl_opacity);
    hash_float(ch, ve.cl_scale);
    hash_float(ch, ve.cl_softness);
    hash_float(ch, ve.cl_altitude);
    hash_float(ch, ve.cl_wind_speed);
    hash_float(ch, ve.cl_wind_dir);
    if (std::abs(ve.cl_wind_speed) > 1e-4f) {
      hash_float(ch, time_sec * ve.cl_wind_speed);
    }
    hash_float(ch, ve.cl_tint[0]);
    hash_float(ch, ve.cl_tint[1]);
    hash_float(ch, ve.cl_tint[2]);
    hash_float(ch, ve.cl_shadow_tint[0]);
    hash_float(ch, ve.cl_shadow_tint[1]);
    hash_float(ch, ve.cl_shadow_tint[2]);
  }
  if (clouds_enabled_) {
    const float sun_arr[3] = {primary_sun_dir_.x, primary_sun_dir_.y, primary_sun_dir_.z};
    const float sun_c[3] = {primary_sun_color_.x, primary_sun_color_.y, primary_sun_color_.z};
    uint64_t wh = BKE_world_expanse_world_clouds_hash(
        *world, sun_arr, sun_c, primary_sun_energy_, time_sec, 0.0f);
    ch ^= wh + 0x9e3779b97f4a7c15ULL + (ch << 6) + (ch >> 2);
    hash_float(ch, ve.vc_subresolution);
    const uint64_t ngen = BKE_world_expanse_noise_completed_generation();
    ch ^= ngen + 0x9e3779b97f4a7c15ULL + (ch << 6) + (ch >> 2);
    last_noise_gen_ = ngen;
  }
  clouds_hist_hash_ = ch;
  cloud_refl_hash_ = ch;

  if (pbr_sky_enabled_ || any_clouds_enabled()) {
    uint64_t h = 0x517cc1b727220a95ULL;
    h ^= uint64_t(pbr_sky_enabled_ ? 1 : 0);
    h ^= uint64_t(sun_count_) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    for (int i = 0; i < sun_count_; i++) {
      hash_float(h, sun_dirs_energy_[i].x);
      hash_float(h, sun_dirs_energy_[i].y);
      hash_float(h, sun_dirs_energy_[i].z);
      hash_float(h, sun_dirs_energy_[i].w);
      hash_float(h, sun_colors_size_[i].x);
      hash_float(h, sun_colors_size_[i].y);
      hash_float(h, sun_colors_size_[i].z);
    }
    if (pbr_sky_enabled_) {
      hash_float(h, float(ve.pbs_model));
      hash_float(h, ve.pbs_air_density);
      hash_float(h, ve.pbs_air_max_altitude);
      hash_float(h, ve.pbs_air_tint[0]);
      hash_float(h, ve.pbs_air_tint[1]);
      hash_float(h, ve.pbs_air_tint[2]);
      hash_float(h, ve.pbs_aerosol_density);
      hash_float(h, ve.pbs_aerosol_tint[0]);
      hash_float(h, ve.pbs_aerosol_tint[1]);
      hash_float(h, ve.pbs_aerosol_tint[2]);
      hash_float(h, ve.pbs_aerosol_anisotropy);
      hash_float(h, ve.pbs_aerosol_max_altitude);
      hash_float(h, ve.pbs_ozone_density);
      hash_float(h, ve.pbs_altitude);
      hash_float(h, ve.pbs_exposure);
      hash_float(h, ve.pbs_color_saturation);
      hash_float(h, ve.pbs_alpha_saturation);
      hash_float(h, ve.pbs_alpha_multiplier);
      hash_float(h, ve.pbs_horizon_zenith_shift);
      hash_float(h, ve.pbs_horizon_tint[0]);
      hash_float(h, ve.pbs_horizon_tint[1]);
      hash_float(h, ve.pbs_horizon_tint[2]);
      hash_float(h, ve.pbs_zenith_tint[0]);
      hash_float(h, ve.pbs_zenith_tint[1]);
      hash_float(h, ve.pbs_zenith_tint[2]);
      hash_float(h, ve.pbs_ground_color[0]);
      hash_float(h, ve.pbs_ground_color[1]);
      hash_float(h, ve.pbs_ground_color[2]);
      world_ibl_scale_ = (sun_count_ == 0) ? 0.0f : 1.0f;
    }
    h ^= ch + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    pbs_probe_hash_ = h;
  }
}

bool VisualEnvironment::world_probe_needs_update()
{
  const bool sun_active = (sun_count_ > 0);
  const bool changed = (sun_active != prev_sun_active_) ||
                       (pbs_probe_hash_ != prev_pbs_probe_hash_) ||
                       (std::fabs(world_ibl_scale_ - prev_world_ibl_scale_) > 1e-4f);
  prev_sun_active_ = sun_active;
  prev_pbs_probe_hash_ = pbs_probe_hash_;
  prev_world_ibl_scale_ = world_ibl_scale_;
  return changed;
}

void VisualEnvironment::collect_suns()
{
  struct SunEntry {
    float3 dir;
    float energy;
    float3 color;
    float angular_radius;
  };
  SunEntry suns[VE_MAX_SUN_LIGHTS];
  sun_count_ = 0;

  if (inst_.depsgraph != nullptr) {
    const int hide_flag = inst_.is_viewport() ? OB_HIDE_VIEWPORT : OB_HIDE_RENDER;
    DEGObjectIterSettings iter_settings = {};
    iter_settings.depsgraph = inst_.depsgraph;
    iter_settings.flags = DEG_OBJECT_ITER_FOR_RENDER_ENGINE_FLAGS;
    DEG_OBJECT_ITER_BEGIN (&iter_settings, ob)
    {
      if (ob == nullptr || ob->type != OB_LAMP || ob->data == nullptr) {
        continue;
      }
      if ((ob->visibility_flag & hide_flag) != 0) {
        continue;
      }
      const blender::Light *la = id_cast<const blender::Light *>(ob->data);
      if (la->type != LA_SUN) {
        continue;
      }
      const float power = BKE_light_power(*la);
      if (power <= 1e-5f) {
        continue;
      }
      const float4x4 &m = ob->object_to_world();
      const float3 dir_raw = float3(m[2][0], m[2][1], m[2][2]);
      const float dir_len = math::length(dir_raw);
      if (dir_len < 1e-6f) {
        continue;
      }
      const SunEntry entry = {
          dir_raw / dir_len,
          power,
          BKE_light_color(*la),
          math::max(la->sun_angle * 0.5f, 0.002f),
      };
      if (sun_count_ < VE_MAX_SUN_LIGHTS) {
        int pos = sun_count_++;
        while (pos > 0 && suns[pos - 1].energy < entry.energy) {
          suns[pos] = suns[pos - 1];
          pos--;
        }
        suns[pos] = entry;
      }
      else if (entry.energy > suns[VE_MAX_SUN_LIGHTS - 1].energy) {
        int pos = VE_MAX_SUN_LIGHTS - 1;
        while (pos > 0 && suns[pos - 1].energy < entry.energy) {
          suns[pos] = suns[pos - 1];
          pos--;
        }
        suns[pos] = entry;
      }
    }
    DEG_OBJECT_ITER_END;
  }

  for (int i = 0; i < VE_MAX_SUN_LIGHTS; i++) {
    if (i < sun_count_) {
      sun_dirs_energy_[i] = float4(suns[i].dir, suns[i].energy);
      sun_colors_size_[i] = float4(suns[i].color, suns[i].angular_radius);
    }
    else {
      sun_dirs_energy_[i] = float4(0.0f, 0.0f, 1.0f, 0.0f);
      sun_colors_size_[i] = float4(0.0f, 0.0f, 0.0f, 0.005f);
    }
  }
  primary_sun_dir_ = (sun_count_ > 0) ? suns[0].dir : float3(0.0f, 0.0f, 1.0f);
  primary_sun_energy_ = (sun_count_ > 0) ? suns[0].energy : 0.0f;
  primary_sun_color_ = (sun_count_ > 0) ? suns[0].color : float3(0.0f);
}

void VisualEnvironment::sync()
{
  ensure_dummy_textures();
  if (!enabled()) {
    data_.vc_shadow_right = float4(1.0f, 0.0f, 0.0f, 0.0f);
    data_.vc_params5 = float4(0.0f);
    data_.push_update();
    return;
  }
  ensure_cloud_noise_textures();

  const Scene *scene = inst_.scene;
  const blender::World *world = scene->world;
  const WorldVisualEnv &ve = world->visual_env;

  int flags = 0;
  if (pbr_sky_enabled_) {
    flags |= VE_SHADER_FLAG_PBR_SKY;
    if (ve.flags & WO_VE_PBS_SUN_DISC) {
      flags |= VE_SHADER_FLAG_PBS_SUN_DISC;
    }
  }
  if (cloud_layer_enabled_) {
    flags |= VE_SHADER_FLAG_CLOUD_LAYER;
  }
  if (base_clouds_enabled_) {
    flags |= VE_SHADER_FLAG_VOL_CLOUDS;
    if (ve.flags & WO_VE_VC_REPROJECTION) {
      flags |= VE_SHADER_FLAG_VC_REPROJECTION;
    }
    if (ve.flags & WO_VE_VC_CIRRUS_LAYER) {
      flags |= VE_SHADER_FLAG_VC_CIRRUS_LAYER;
    }
    if (ve.flags & WO_VE_VC_STOCHASTIC_COV) {
      flags |= VE_SHADER_FLAG_VC_STOCHASTIC_COV;
    }
    if (ve.flags & WO_VE_VC_STOCHASTIC_BASE) {
      flags |= VE_SHADER_FLAG_VC_STOCHASTIC_BASE;
    }
  }
  if (clouds_enabled_) {
    if (cloud_shadows_enabled_) {
      flags |= VE_SHADER_FLAG_VC_CLOUD_SHADOWS;
    }
    if (ve.flags & WO_VE_VC_INTERACTIVE_DEPTH) {
      flags |= VE_SHADER_FLAG_VC_INTERACTIVE_DEPTH;
    }
    if (inst_.is_image_render) {
      flags |= VE_SHADER_FLAG_VC_IS_IMAGE_RENDER;
    }
    if (custom_layer_count_ > 0) {
      flags |= VE_SHADER_FLAG_VC_DEFER_COMPOSITE;
    }
  }
  const bool fog_on = (ve.override_flags & WO_VE_OV_FOG) != 0 && (ve.flags & WO_VE_EN_FOG) != 0 &&
                      (ve.lfog_opacity > 1e-4f);
  if (fog_on) {
    flags |= VE_SHADER_FLAG_FOG_ACTIVE;
    if (ve.fog_mode == WO_VE_FOG_MIST) {
      flags |= VE_SHADER_FLAG_FOG_MIST;
    }
    else if (ve.fog_mode == WO_VE_FOG_VOLUMETRIC && vol_fog_enabled_) {
      flags |= VE_SHADER_FLAG_FOG_VOLUMETRIC;
    }
    if (ve.flags & WO_VE_FOG_CLAMP_SUN) {
      flags |= VE_SHADER_FLAG_FOG_CLAMP_SUN;
    }
    if (ve.flags & WO_VE_LFOG_AFFECT_SKY) {
      flags |= VE_SHADER_FLAG_FOG_AFFECT_SKY;
    }
  }

  for (int i = 0; i < VE_MAX_SUN_LIGHTS; i++) {
    data_.sun_dirs_energy[i] = sun_dirs_energy_[i];
    data_.sun_colors_size[i] = sun_colors_size_[i];
  }

  const float time_sec = float(scene->r.cfra + scene->r.subframe) /
                         math::max(float(scene->r.frs_sec) /
                                       math::max(float(scene->r.frs_sec_base), 1e-4f),
                                   1.0f);
  const float dt_sec = has_prev_time_ ? std::clamp(time_sec - prev_time_sec_, -2.0f, 2.0f) : 0.0f;
  prev_time_sec_ = time_sec;
  has_prev_time_ = true;

  float3 sun_tint = float3(1.0f);
  if (pbr_sky_enabled_ && (ve.flags & WO_VE_PBS_TINT_SUN_FROM_SKY) != 0 && sun_count_ > 0) {
    float tint_rgb[3] = {1.0f, 1.0f, 1.0f};
    BKE_world_pbs_eval_sun_tint(ve, primary_sun_dir_.z, tint_rgb);
    sun_tint = float3(tint_rgb[0], tint_rgb[1], tint_rgb[2]);
  }
  const float3 eff_sun_col = primary_sun_color_ * sun_tint;

  data_.config = int4(flags, math::clamp(ve.vc_steps, 16, 128), int(frame_counter_), 1);
  data_.screen_time = float4(1.0f, float(sun_count_), time_sec, 0.0f);
  data_.sun_dir_energy = float4(primary_sun_dir_, primary_sun_energy_);
  data_.sun_color_inscatter = float4(eff_sun_col, ve.fog_sun_inscatter);

  const float f_start = (ve.fog_mode == WO_VE_FOG_MIST) ? world->miststa : ve.fog_start;
  const float f_end = (ve.fog_mode == WO_VE_FOG_MIST) ? (world->miststa + world->mistdist) :
                                                        ve.fog_end;
  data_.fog_color_density = float4(
      ve.fog_color[0], ve.fog_color[1], ve.fog_color[2], ve.fog_density);
  data_.fog_dist = float4(f_start, f_end, ve.fog_max_distance, ve.fog_anisotropy);
  data_.fog_height = float4(ve.fog_base_height, ve.fog_max_height, float(world->mistype), 0.0f);
  data_.fog_sky_ambient_opacity = float4(
      world->horr, world->horg, world->horb, math::clamp(ve.lfog_opacity, 0.0f, 1.0f));
  data_.vol_fog_screen = float4(1.0f, 1.0f, 1.0f, 1.0f);

  data_.cl_params0 = float4(ve.cl_coverage, ve.cl_opacity, ve.cl_scale, ve.cl_softness);
  data_.cl_params1 = float4(ve.cl_altitude, ve.cl_wind_speed, ve.cl_wind_dir, 0.0f);
  data_.cl_tint = float4(ve.cl_tint[0], ve.cl_tint[1], ve.cl_tint[2], 1.0f);
  data_.cl_shadow_tint = float4(
      ve.cl_shadow_tint[0], ve.cl_shadow_tint[1], ve.cl_shadow_tint[2], 1.0f);

  /* Expanse v1.7.4 Volumetric Clouds UBO packing. */
  data_.vc_params0 = float4(ve.vc_coverage, ve.vc_density, ve.vc_bottom_altitude, ve.vc_thickness);
  data_.vc_params1 = float4(ve.vc_wind_speed, ve.vc_wind_dir, ve.vc_shape_scale, ve.vc_detail_scale);
  data_.vc_sun_light = float4(
      ve.vc_sun_light[0], ve.vc_sun_light[1], ve.vc_sun_light[2], float(ve.vc_preset));
  data_.vc_ambient_light = float4(
      ve.vc_ambient_light[0], ve.vc_ambient_light[1], ve.vc_ambient_light[2], 1.0f);
  data_.vc_params2 = float4(ve.vc_structure_intensity,
                            ve.vc_structure_multiply,
                            ve.vc_detail_intensity,
                            ve.vc_detail_multiply);
  data_.vc_params3 = float4(
      ve.vc_base_warp, ve.vc_detail_warp, ve.vc_anisotropy, ve.vc_silver_intensity);
  data_.vc_params4 = float4(ve.vc_silver_spread,
                            ve.vc_ms_receptive_field,
                            ve.vc_ms_multiplier,
                            ve.vc_shadow_persistence);
  data_.vc_params5 = float4(ve.vc_cloud_shadow_strength,
                            ve.vc_wind_skew,
                            ve.vc_cirrus_coverage,
                            ve.vc_cirrus_altitude);
  const float wind_dx = std::cos(ve.vc_wind_dir) * ve.vc_wind_speed * dt_sec;
  const float wind_dy = std::sin(ve.vc_wind_dir) * ve.vc_wind_speed * dt_sec;
  const float subres = inst_.is_image_render ? 1.0f : std::clamp(ve.vc_subresolution, 0.25f, 1.0f);
  data_.vc_reproj = float4(wind_dx, wind_dy, subres, EXPANSE_SHADOW_WORLD_EXTENT_M);

  /* Zenith-safe Cloud Shadow Map projection basis (Bug #11 fix). */
  float sh_right[3], sh_up[3];
  const float sun_arr[3] = {primary_sun_dir_.x, primary_sun_dir_.y, primary_sun_dir_.z};
  BKE_world_expanse_clouds_shadow_basis(sun_arr, sh_right, sh_up);
  const float3 cam_pos = inst_.camera.position();
  /* Snap shadow origin to 16m world grid to eliminate shadow-map shimmer during camera movement. */
  const float snap_x = std::floor(cam_pos.x / 16.0f) * 16.0f;
  const float snap_y = std::floor(cam_pos.y / 16.0f) * 16.0f;
  data_.vc_shadow_origin = float4(
      snap_x, snap_y, 0.0f, 1.0f / (EXPANSE_SHADOW_WORLD_EXTENT_M * 0.5f));
  data_.vc_shadow_right = float4(
      sh_right[0], sh_right[1], sh_right[2], cloud_shadows_enabled_ ? 1.0f : 0.0f);
  data_.vc_shadow_up = float4(sh_up[0], sh_up[1], sh_up[2], 0.0f);

  float lut_rg[32];
  BKE_world_expanse_clouds_build_height_lut(ve, lut_rg);
  for (int i = 0; i < 8; i++) {
    data_.vc_height_lut[i] = float4(
        lut_rg[i * 4 + 0], lut_rg[i * 4 + 1], lut_rg[i * 4 + 2], lut_rg[i * 4 + 3]);
  }
  data_.vc_antitile0 = float4(std::max(ve.vc_stochastic_scale, 1.0f),
                              std::clamp(ve.vc_macro_warp_strength, 0.0f, 1.0f),
                              std::clamp(ve.vc_macro_warp_scale, 0.05f, 2.0f),
                              std::clamp(ve.vc_rotation_jitter, 0.0f, 1.0f));
  data_.vc_antitile1 = float4(std::max(ve.vc_detail_fade_min, 0.0f),
                              std::max(ve.vc_detail_fade_max, ve.vc_detail_fade_min + 1.0f),
                              float(custom_layer_count_),
                              (base_clouds_enabled_ || cloud_layer_enabled_) ? 1.0f : 0.0f);

  const WorldPbsAtmCoeffs atm = BKE_world_pbs_compute_atm(ve);
  data_.pbs_params0 = float4(
      ve.pbs_air_density, ve.pbs_aerosol_density, ve.pbs_ozone_density, ve.pbs_altitude);
  data_.pbs_params1 = float4(ve.pbs_sun_size,
                             ve.pbs_sun_intensity,
                             std::pow(2.0f, ve.pbs_exposure),
                             atm.aer_anisotropy);
  data_.pbs_air_ext = float4(atm.air_ext[0], atm.air_ext[1], atm.air_ext[2], atm.air_scale_h);
  data_.pbs_air_scat = float4(atm.air_scat[0], atm.air_scat[1], atm.air_scat[2], atm.aer_scale_h);
  data_.pbs_aer_scat = float4(atm.aer_scat[0], atm.aer_scat[1], atm.aer_scat[2], atm.aer_ext);
  data_.pbs_ozone_ext = float4(
      atm.ozone_ext[0], atm.ozone_ext[1], atm.ozone_ext[2], atm.atm_radius);
  data_.pbs_horizon_tint = float4(
      ve.pbs_horizon_tint[0], ve.pbs_horizon_tint[1], ve.pbs_horizon_tint[2], atm.hz_x);
  data_.pbs_zenith_tint = float4(
      ve.pbs_zenith_tint[0], ve.pbs_zenith_tint[1], ve.pbs_zenith_tint[2], atm.hz_y);
  data_.pbs_ground_color = float4(
      ve.pbs_ground_color[0], ve.pbs_ground_color[1], ve.pbs_ground_color[2], atm.color_sat);

  const GPUSamplerState nearest = GPUSamplerState::default_sampler();
  const GPUSamplerState linear_clamp = {GPU_SAMPLER_FILTERING_LINEAR,
                                        GPU_SAMPLER_EXTEND_MODE_EXTEND,
                                        GPU_SAMPLER_EXTEND_MODE_EXTEND};
  const GPUSamplerState linear_repeat = {GPU_SAMPLER_FILTERING_LINEAR,
                                         GPU_SAMPLER_EXTEND_MODE_REPEAT,
                                         GPU_SAMPLER_EXTEND_MODE_REPEAT};
  constexpr eGPUTextureUsage rw_usage = GPU_TEXTURE_USAGE_SHADER_READ |
                                        GPU_TEXTURE_USAGE_SHADER_WRITE;

  if (cloud_shadows_enabled_) {
    if (cloud_shadow_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16,
                                   int2(VISUAL_ENV_CLOUD_SHADOW_RES, VISUAL_ENV_CLOUD_SHADOW_RES),
                                   rw_usage))
    {
      prev_cloud_shadow_hash_ = 0;
    }
    cloud_shadow_tmp_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16,
                                   int2(VISUAL_ENV_CLOUD_SHADOW_RES, VISUAL_ENV_CLOUD_SHADOW_RES),
                                   rw_usage);
    const int3 sh_disp = int3(
        math::divide_ceil(int2(VISUAL_ENV_CLOUD_SHADOW_RES), int2(VISUAL_ENV_GROUP_SIZE)), 1);

    cloud_shadow_pass_.init();
    cloud_shadow_pass_.shader_set(inst_.shaders.static_shader_get(VISUAL_ENV_CLOUD_SHADOW));
    cloud_shadow_pass_.bind_ubo("ve", &data_);
    cloud_shadow_pass_.bind_texture("cloud_cov_tx", active_cov_tx(), linear_repeat);
    cloud_shadow_pass_.bind_texture("cloud_base_tx", active_base_tx(), linear_repeat);
    cloud_shadow_pass_.bind_texture("cloud_struct_tx", active_struct_tx(), linear_repeat);
    cloud_shadow_pass_.bind_texture("cloud_warp_tx", active_warp_tx(), linear_repeat);
    cloud_shadow_pass_.bind_image("out_shadow_img", &cloud_shadow_tx_);
    cloud_shadow_pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
    cloud_shadow_pass_.dispatch(sh_disp);
    cloud_shadow_pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);

    cloud_shadow_blur_h_pass_.init();
    cloud_shadow_blur_h_pass_.shader_set(
        inst_.shaders.static_shader_get(VISUAL_ENV_CLOUD_SHADOW_BLUR));
    cloud_shadow_blur_h_pass_.push_constant("blur_axis", int2(1, 0));
    cloud_shadow_blur_h_pass_.bind_texture("in_shadow_tx", &cloud_shadow_tx_, linear_clamp);
    cloud_shadow_blur_h_pass_.bind_image("out_shadow_img", &cloud_shadow_tmp_tx_);
    cloud_shadow_blur_h_pass_.dispatch(sh_disp);
    cloud_shadow_blur_h_pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);

    cloud_shadow_blur_v_pass_.init();
    cloud_shadow_blur_v_pass_.shader_set(
        inst_.shaders.static_shader_get(VISUAL_ENV_CLOUD_SHADOW_BLUR));
    cloud_shadow_blur_v_pass_.push_constant("blur_axis", int2(0, 1));
    cloud_shadow_blur_v_pass_.bind_texture("in_shadow_tx", &cloud_shadow_tmp_tx_, linear_clamp);
    cloud_shadow_blur_v_pass_.bind_image("out_shadow_img", &cloud_shadow_tx_);
    cloud_shadow_blur_v_pass_.dispatch(sh_disp);
    cloud_shadow_blur_v_pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
  }

  if (any_clouds_enabled()) {
    cloud_refl_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16_16_16,
                             int2(VISUAL_ENV_CLOUD_REFL_W, VISUAL_ENV_CLOUD_REFL_H),
                             rw_usage);
    cloud_refl_depth_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_32,
                                   int2(VISUAL_ENV_CLOUD_REFL_W, VISUAL_ENV_CLOUD_REFL_H),
                                   rw_usage);
    const int3 refl_disp = int3(
        math::divide_ceil(int2(VISUAL_ENV_CLOUD_REFL_W, VISUAL_ENV_CLOUD_REFL_H),
                          int2(VISUAL_ENV_GROUP_SIZE)),
        1);
    cloud_refl_pass_.init();
    cloud_refl_pass_.shader_set(inst_.shaders.static_shader_get(VISUAL_ENV_CLOUD_REFL));
    cloud_refl_pass_.bind_ubo("ve", &data_);
    cloud_refl_pass_.bind_texture("cloud_cov_tx", active_cov_tx(), linear_repeat);
    cloud_refl_pass_.bind_texture("cloud_base_tx", active_base_tx(), linear_repeat);
    cloud_refl_pass_.bind_texture("cloud_struct_tx", active_struct_tx(), linear_repeat);
    cloud_refl_pass_.bind_texture("cloud_detail_tx", active_detail_tx(), linear_repeat);
    cloud_refl_pass_.bind_texture("cloud_warp_tx", active_warp_tx(), linear_repeat);
    cloud_refl_pass_.bind_image("out_refl_img", &cloud_refl_tx_);
    cloud_refl_pass_.bind_image("out_refl_depth_img", &cloud_refl_depth_tx_);
    cloud_refl_pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
    cloud_refl_pass_.dispatch(refl_disp);
    cloud_refl_pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);

    clouds_probe_overlay_pass_.init();
    clouds_probe_overlay_pass_.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_DEPTH_ALWAYS |
                                         DRW_STATE_BLEND_ALPHA_PREMUL);
    clouds_probe_overlay_pass_.shader_set(
        inst_.shaders.static_shader_get(VISUAL_ENV_CLOUDS_PROBE_OVERLAY));
    clouds_probe_overlay_pass_.bind_ubo("ve", &data_);
    clouds_probe_overlay_pass_.bind_texture("cloud_refl_tx", cloud_refl_tx(), linear_clamp);
    clouds_probe_overlay_pass_.draw_procedural(GPU_PRIM_TRIS, 1, 3);
  }

  if (pbr_sky_enabled_) {
    data_.push_update();

    pbr_sky_pass_.init();
    pbr_sky_pass_.shader_set(inst_.shaders.static_shader_get(VISUAL_ENV_PBR_SKY));
    pbr_sky_pass_.bind_ubo("ve", &data_);
    pbr_sky_pass_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest);
    pbr_sky_pass_.bind_image("color_img", &inst_.render_buffers.combined_tx);
    pbr_sky_pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
    pbr_sky_pass_.dispatch(&dispatch_size_);
    pbr_sky_pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);

    pbr_sky_probe_pass_.init();
    pbr_sky_probe_pass_.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_DEPTH_ALWAYS);
    pbr_sky_probe_pass_.shader_set(inst_.shaders.static_shader_get(VISUAL_ENV_PBR_SKY_PROBE));
    pbr_sky_probe_pass_.bind_ubo("ve", &data_);
    pbr_sky_probe_pass_.bind_texture("cloud_refl_tx", cloud_refl_tx(), linear_clamp);
    pbr_sky_probe_pass_.draw_procedural(GPU_PRIM_TRIS, 1, 3);
  }

  if (any_clouds_enabled()) {
    dummy_clouds_hist_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16_16_16, int2(1, 1), rw_usage);
    dummy_clouds_depth_hist_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_32, int2(1, 1), rw_usage);
    const bool has_base_hist = clouds_hist_tx_[0].is_valid() && clouds_hist_tx_[1].is_valid() &&
                               clouds_depth_hist_tx_[0].is_valid() &&
                               clouds_depth_hist_tx_[1].is_valid();
    hist_read_ptr_ = has_base_hist ? static_cast<gpu::Texture *>(clouds_hist_tx_[hist_idx_]) :
                                     static_cast<gpu::Texture *>(dummy_clouds_hist_tx_);
    hist_write_ptr_ = has_base_hist ? static_cast<gpu::Texture *>(clouds_hist_tx_[hist_idx_ ^ 1]) :
                                      static_cast<gpu::Texture *>(dummy_clouds_hist_tx_);
    depth_hist_read_ptr_ = has_base_hist ?
                               static_cast<gpu::Texture *>(clouds_depth_hist_tx_[hist_idx_]) :
                               static_cast<gpu::Texture *>(dummy_clouds_depth_hist_tx_);
    depth_hist_write_ptr_ = has_base_hist ?
                                static_cast<gpu::Texture *>(clouds_depth_hist_tx_[hist_idx_ ^ 1]) :
                                static_cast<gpu::Texture *>(dummy_clouds_depth_hist_tx_);

    clouds_pass_.init();
    clouds_pass_.shader_set(inst_.shaders.static_shader_get(VISUAL_ENV_CLOUDS));
    clouds_pass_.push_constant("band_offset_y", &cloud_band_y_);
    clouds_pass_.bind_ubo("ve", &data_);
    clouds_pass_.bind_texture("cloud_cov_tx", active_cov_tx(), linear_repeat);
    clouds_pass_.bind_texture("cloud_base_tx", active_base_tx(), linear_repeat);
    clouds_pass_.bind_texture("cloud_struct_tx", active_struct_tx(), linear_repeat);
    clouds_pass_.bind_texture("cloud_detail_tx", active_detail_tx(), linear_repeat);
    clouds_pass_.bind_texture("cloud_warp_tx", active_warp_tx(), linear_repeat);
    clouds_pass_.bind_texture("cloud_stbn_tx", active_stbn_tx(), nearest);
    clouds_pass_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest);
    clouds_pass_.bind_image("out_raw_clouds_img", &raw_clouds_tx_);
    clouds_pass_.bind_image("out_raw_depth_img", &raw_clouds_depth_tx_);
    clouds_pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
    clouds_pass_.dispatch(&trace_dispatch_size_);

    clouds_resolve_pass_.init();
    clouds_resolve_pass_.shader_set(inst_.shaders.static_shader_get(VISUAL_ENV_CLOUDS_RESOLVE));
    clouds_resolve_pass_.bind_ubo("ve", &data_);
    clouds_resolve_pass_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest);
    clouds_resolve_pass_.bind_texture("raw_clouds_tx", &raw_clouds_tx_, linear_clamp);
    clouds_resolve_pass_.bind_texture("raw_depth_tx", &raw_clouds_depth_tx_, nearest);
    clouds_resolve_pass_.bind_texture("history_clouds_tx", &hist_read_ptr_, linear_clamp);
    clouds_resolve_pass_.bind_texture("history_depth_tx", &depth_hist_read_ptr_, nearest);
    clouds_resolve_pass_.bind_image("color_img", &inst_.render_buffers.combined_tx);
    clouds_resolve_pass_.bind_image("out_history_img", &hist_write_ptr_);
    clouds_resolve_pass_.bind_image("out_depth_history_img", &depth_hist_write_ptr_);
    clouds_resolve_pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
    clouds_resolve_pass_.dispatch(&dispatch_size_);
    clouds_resolve_pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);

    /* Sync custom Expanse cloud layers (up to 8): async viewport noise gen, per-layer passes &
     * depth-sorted compositor. */
    if (custom_layer_count_ > 0) {
      const bool allow_async = inst_.is_viewport() && !inst_.is_image_render;
      const int3 sh_disp = int3(
          math::divide_ceil(int2(VISUAL_ENV_CLOUD_SHADOW_RES), int2(VISUAL_ENV_GROUP_SIZE)), 1);
      const int3 refl_disp = int3(
          math::divide_ceil(int2(VISUAL_ENV_CLOUD_REFL_W, VISUAL_ENV_CLOUD_REFL_H),
                            int2(VISUAL_ENV_GROUP_SIZE)),
          1);

      int li = 0;
      for (const WorldCloudLayer &cl_ref : world->cloud_layers) {
        const WorldCloudLayer *cl = &cl_ref;
        if (li >= custom_layer_count_) {
          break;
        }
        if ((cl->flags & WO_CLOUD_LF_ENABLED) == 0 || cl->density <= 1e-4f) {
          continue;
        }
        CustomCloudLayerGPU &gpu_l = custom_layers_[li];
        gpu_l.active = true;
        gpu_l.is_3d = (cl->type == WO_CLOUD_LAYER_PROC_VOLUME ||
                       cl->type == WO_CLOUD_LAYER_CREATIVE_VOLUME);
        gpu_l.casts_shadows = (cl->flags & WO_CLOUD_LF_CAST_SHADOWS) != 0 &&
                              cl->max_shadow_intensity > 1e-4f;

        ExpanseLayerTextures ltex;
        BKE_world_expanse_layer_textures_acquire(*cl, allow_async, ltex);
        if (ltex.any_pending_async) {
          any_noise_pending_ = true;
        }
        static const char *kSlotNames[6] = {
            "VE_CL_Cov", "VE_CL_Base", "VE_CL_Struct", "VE_CL_Detail", "VE_CL_BW", "VE_CL_DW"};
        for (int s = 0; s < 6; s++) {
          if (ltex.slots[s]) {
            upload_slot_texture(gpu_l.slot_tx[s], gpu_l.slot_hash[s], *ltex.slots[s], kSlotNames[s]);
          }
        }

        CloudLayerData &cd = gpu_l.ubo;
        cd.layer_cfg = int4(cl->type, cl->flags, std::clamp(cl->detail_step_range[1], 16, 160), li);
        cd.geom0 = float4(cl->altitude, cl->thickness, cl->extent[0], cl->extent[1]);
        cd.geom1 = float4(
            cl->attenuation_distance, cl->attenuation_bias, cl->ramp_up[0], cl->ramp_up[1]);
        cd.scales = float4(
            cl->shape_scale, cl->detail_scale, float(std::max(cl->plane_tile, 1)), cl->media_zero_threshold);
        cd.shape0 = float4(cl->coverage_intensity,
                           cl->structure_intensity,
                           cl->structure_multiply,
                           cl->detail_intensity);
        cd.shape1 = float4(cl->detail_multiply,
                           cl->base_warp_intensity,
                           cl->detail_warp_intensity,
                           cl->wind_skew[0]);
        cd.lit0 = float4(cl->density, cl->anisotropy, cl->silver_intensity, cl->silver_spread);
        cd.ext_col = float4(
            cl->extinction_color[0], cl->extinction_color[1], cl->extinction_color[2], cl->wind_skew[1]);
        cd.scat_col = float4(cl->scattering_color[0],
                             cl->scattering_color[1],
                             cl->scattering_color[2],
                             cl->light_pollution_dimmer);
        cd.amb_range = float4(cl->ambient_height_range[0],
                              cl->ambient_height_range[1],
                              cl->ambient_strength_range[0],
                              cl->ambient_strength_range[1]);
        cd.shadow0 = float4(
            cl->max_self_shadow_distance, cl->shadow_persistence, cl->ms_bias, cl->ms_receptive_field);
        cd.shadow1 = float4(cl->ms_multiplier,
                            cl->max_shadow_intensity,
                            cl->transmittance_zero_threshold,
                            cl->sample_jitter);
        cd.antitile0 = float4(std::max(cl->stochastic_scale, 1.0f),
                              std::clamp(cl->macro_warp_strength, 0.0f, 1.0f),
                              std::clamp(cl->macro_warp_scale, 0.05f, 2.0f),
                              std::clamp(cl->rotation_jitter, 0.0f, 1.0f));
        cd.antitile1 = float4(std::max(cl->detail_fade_min, 0.0f),
                              std::max(cl->detail_fade_max, cl->detail_fade_min + 1.0f),
                              cl->max_flythrough_distance,
                              cl->shadow_sample_jitter);
        cd.slot_tiles0 = float4(float(std::max(cl->noise_slots[0].tile, 1)),
                                float(std::max(cl->noise_slots[1].tile, 1)),
                                float(std::max(cl->noise_slots[2].tile, 1)),
                                float(std::max(cl->noise_slots[3].tile, 1)));
        cd.slot_tiles1 = float4(float(std::max(cl->noise_slots[4].tile, 1)),
                                float(std::max(cl->noise_slots[5].tile, 1)),
                                float(std::max(cl->max_consecutive_zero_samples, 2)),
                                float(std::clamp(cl->reprojection_frames, 1, 4)));
        const bool use_off = (cl->flags & WO_CLOUD_LF_USE_OFFSET) != 0;
        for (int s = 0; s < 6; s++) {
          const WorldCloudNoiseSlot &ns = cl->noise_slots[s];
          if (use_off) {
            cd.slot_drift[s] = float4(ns.offset[0], ns.offset[1], ns.offset[2], 0.0f);
          }
          else {
            cd.slot_drift[s] = float4(
                ns.velocity[0] * time_sec, ns.velocity[1] * time_sec, ns.velocity[2] * time_sec, 0.0f);
          }
        }
        float c_lut[32];
        BKE_world_cloud_layer_build_height_lut(*cl, c_lut);
        for (int k = 0; k < 8; k++) {
          cd.height_lut[k] = float4(
              c_lut[k * 4 + 0], c_lut[k * 4 + 1], c_lut[k * 4 + 2], c_lut[k * 4 + 3]);
        }
        gpu_l.ubo.push_update();

        auto bind_2d = [&](int s) -> gpu::Texture * {
          return (!gpu_l.is_3d || s == 0) && gpu_l.slot_tx[s] ? gpu_l.slot_tx[s] : dummy_2d_tx_;
        };
        auto bind_3d = [&](int s) -> gpu::Texture * {
          return (gpu_l.is_3d && s > 0 && gpu_l.slot_tx[s]) ? gpu_l.slot_tx[s] : dummy_3d_tx_;
        };

        gpu_l.trace_pass.init();
        gpu_l.trace_pass.shader_set(
            inst_.shaders.static_shader_get(VISUAL_ENV_CLOUD_LAYER_TRACE));
        gpu_l.trace_pass.push_constant("band_offset_y", &cloud_band_y_);
        gpu_l.trace_pass.bind_ubo("ve", &data_);
        gpu_l.trace_pass.bind_ubo("cl", &gpu_l.ubo);
        gpu_l.trace_pass.bind_texture("slot_cov_2d", bind_2d(0), linear_repeat);
        gpu_l.trace_pass.bind_texture("slot_base_2d", bind_2d(1), linear_repeat);
        gpu_l.trace_pass.bind_texture("slot_struct_2d", bind_2d(2), linear_repeat);
        gpu_l.trace_pass.bind_texture("slot_detail_2d", bind_2d(3), linear_repeat);
        gpu_l.trace_pass.bind_texture("slot_bw_2d", bind_2d(4), linear_repeat);
        gpu_l.trace_pass.bind_texture("slot_dw_2d", bind_2d(5), linear_repeat);
        gpu_l.trace_pass.bind_texture("slot_base_3d", bind_3d(1), linear_repeat);
        gpu_l.trace_pass.bind_texture("slot_struct_3d", bind_3d(2), linear_repeat);
        gpu_l.trace_pass.bind_texture("slot_detail_3d", bind_3d(3), linear_repeat);
        gpu_l.trace_pass.bind_texture("slot_bw_3d", bind_3d(4), linear_repeat);
        gpu_l.trace_pass.bind_texture("slot_dw_3d", bind_3d(5), linear_repeat);
        gpu_l.trace_pass.bind_texture("cloud_stbn_tx", active_stbn_tx(), nearest);
        gpu_l.trace_pass.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest);
        gpu_l.trace_pass.bind_image("out_raw_clouds_img", &raw_clouds_tx_);
        gpu_l.trace_pass.bind_image("out_raw_depth_img", &raw_clouds_depth_tx_);
        gpu_l.trace_pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
        gpu_l.trace_pass.dispatch(&trace_dispatch_size_);

        gpu_l.resolve_pass.init();
        gpu_l.resolve_pass.shader_set(
            inst_.shaders.static_shader_get(VISUAL_ENV_CLOUD_LAYER_RESOLVE));
        gpu_l.resolve_pass.bind_ubo("ve", &data_);
        gpu_l.resolve_pass.bind_ubo("cl", &gpu_l.ubo);
        gpu_l.resolve_pass.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest);
        gpu_l.resolve_pass.bind_texture("raw_clouds_tx", &raw_clouds_tx_, linear_clamp);
        gpu_l.resolve_pass.bind_texture("raw_depth_tx", &raw_clouds_depth_tx_, nearest);
        gpu_l.resolve_pass.bind_texture("history_col_arr", &custom_col_read_ptr_, linear_clamp);
        gpu_l.resolve_pass.bind_texture("history_dep_arr", &custom_dep_read_ptr_, nearest);
        gpu_l.resolve_pass.bind_image("out_col_arr", &custom_col_write_ptr_);
        gpu_l.resolve_pass.bind_image("out_dep_arr", &custom_dep_write_ptr_);
        gpu_l.resolve_pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
        gpu_l.resolve_pass.dispatch(&dispatch_size_);
        gpu_l.resolve_pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);

        if (cloud_shadows_enabled_ && gpu_l.casts_shadows) {
          gpu_l.shadow_pass.init();
          gpu_l.shadow_pass.shader_set(
              inst_.shaders.static_shader_get(VISUAL_ENV_CLOUD_LAYER_SHADOW));
          gpu_l.shadow_pass.bind_ubo("ve", &data_);
          gpu_l.shadow_pass.bind_ubo("cl", &gpu_l.ubo);
          gpu_l.shadow_pass.bind_texture("slot_cov_2d", bind_2d(0), linear_repeat);
          gpu_l.shadow_pass.bind_texture("slot_base_2d", bind_2d(1), linear_repeat);
          gpu_l.shadow_pass.bind_texture("slot_struct_2d", bind_2d(2), linear_repeat);
          gpu_l.shadow_pass.bind_texture("slot_bw_2d", bind_2d(4), linear_repeat);
          gpu_l.shadow_pass.bind_texture("slot_base_3d", bind_3d(1), linear_repeat);
          gpu_l.shadow_pass.bind_texture("slot_struct_3d", bind_3d(2), linear_repeat);
          gpu_l.shadow_pass.bind_texture("slot_bw_3d", bind_3d(4), linear_repeat);
          gpu_l.shadow_pass.bind_image("shadow_img", &cloud_shadow_tx_);
          gpu_l.shadow_pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
          gpu_l.shadow_pass.dispatch(sh_disp);
          gpu_l.shadow_pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
        }

        gpu_l.refl_pass.init();
        gpu_l.refl_pass.shader_set(inst_.shaders.static_shader_get(VISUAL_ENV_CLOUD_LAYER_REFL));
        gpu_l.refl_pass.bind_ubo("ve", &data_);
        gpu_l.refl_pass.bind_ubo("cl", &gpu_l.ubo);
        gpu_l.refl_pass.bind_texture("slot_cov_2d", bind_2d(0), linear_repeat);
        gpu_l.refl_pass.bind_texture("slot_base_2d", bind_2d(1), linear_repeat);
        gpu_l.refl_pass.bind_texture("slot_struct_2d", bind_2d(2), linear_repeat);
        gpu_l.refl_pass.bind_texture("slot_detail_2d", bind_2d(3), linear_repeat);
        gpu_l.refl_pass.bind_texture("slot_bw_2d", bind_2d(4), linear_repeat);
        gpu_l.refl_pass.bind_texture("slot_dw_2d", bind_2d(5), linear_repeat);
        gpu_l.refl_pass.bind_texture("slot_base_3d", bind_3d(1), linear_repeat);
        gpu_l.refl_pass.bind_texture("slot_struct_3d", bind_3d(2), linear_repeat);
        gpu_l.refl_pass.bind_texture("slot_detail_3d", bind_3d(3), linear_repeat);
        gpu_l.refl_pass.bind_texture("slot_bw_3d", bind_3d(4), linear_repeat);
        gpu_l.refl_pass.bind_texture("slot_dw_3d", bind_3d(5), linear_repeat);
        gpu_l.refl_pass.bind_image("refl_img", &cloud_refl_tx_);
        gpu_l.refl_pass.bind_image("refl_depth_img", &cloud_refl_depth_tx_);
        gpu_l.refl_pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
        gpu_l.refl_pass.dispatch(refl_disp);
        gpu_l.refl_pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);

        li++;
      }

      if (any_noise_pending_ && inst_.is_viewport()) {
        DRW_viewport_request_redraw();
      }

      clouds_composite_pass_.init();
      clouds_composite_pass_.shader_set(
          inst_.shaders.static_shader_get(VISUAL_ENV_CLOUD_COMPOSITE));
      clouds_composite_pass_.bind_ubo("ve", &data_);
      clouds_composite_pass_.bind_texture("base_clouds_tx", &hist_write_ptr_, nearest);
      clouds_composite_pass_.bind_texture("base_depth_tx", &depth_hist_write_ptr_, nearest);
      clouds_composite_pass_.bind_texture("custom_col_arr", &custom_col_write_ptr_, nearest);
      clouds_composite_pass_.bind_texture("custom_dep_arr", &custom_dep_write_ptr_, nearest);
      clouds_composite_pass_.bind_image("color_img", &inst_.render_buffers.combined_tx);
      clouds_composite_pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
      clouds_composite_pass_.dispatch(&dispatch_size_);
      clouds_composite_pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
    }
  }

  if (cloud_shadows_enabled_) {
    uint64_t sh = cloud_refl_hash_ ^ 0x4f1bbcdcbfa54001ULL;
    sh ^= uint64_t(base_cloud_shadows_enabled_ ? 1 : 0) + (uint64_t(custom_layer_count_) << 1);
    auto mix_f = [&](float v) {
      uint32_t bits = 0;
      std::memcpy(&bits, &v, sizeof(bits));
      sh ^= uint64_t(bits) + 0x9e3779b97f4a7c15ULL + (sh << 6) + (sh >> 2);
    };
    mix_f(time_sec);
    mix_f(ve.vc_cloud_shadow_strength);
    mix_f(data_.vc_shadow_origin.x);
    mix_f(data_.vc_shadow_origin.y);
    mix_f(data_.vc_shadow_origin.z);
    mix_f(data_.vc_shadow_origin.w);
    mix_f(data_.vc_shadow_right.x);
    mix_f(data_.vc_shadow_right.y);
    mix_f(data_.vc_shadow_right.z);
    mix_f(data_.vc_shadow_up.x);
    mix_f(data_.vc_shadow_up.y);
    mix_f(data_.vc_shadow_up.z);
    mix_f(primary_sun_dir_.x);
    mix_f(primary_sun_dir_.y);
    mix_f(primary_sun_dir_.z);
    for (int i = 0; i < custom_layer_count_; i++) {
      const CustomCloudLayerGPU &gpu_l = custom_layers_[i];
      if (gpu_l.active && gpu_l.casts_shadows) {
        sh ^= uint64_t(i + 1) * 0x9e3779b97f4a7c15ULL;
        for (int s = 0; s < 6; s++) {
          sh ^= gpu_l.slot_hash[s] + 0x9e3779b97f4a7c15ULL + (sh << 6) + (sh >> 2);
        }
      }
    }
    cloud_shadow_hash_ = (sh == 0) ? 1ULL : sh;
  }
  else {
    cloud_shadow_hash_ = 0;
    prev_cloud_shadow_hash_ = 0;
  }

  if (fog_enabled_) {
    if (vol_fog_enabled_) {
      uint64_t fh = 0x7a31e9d5b2048f61ULL;
      hash_float(fh, ve.fog_color[0]);
      hash_float(fh, ve.fog_color[1]);
      hash_float(fh, ve.fog_color[2]);
      hash_float(fh, ve.fog_density);
      hash_float(fh, ve.fog_start);
      hash_float(fh, ve.fog_max_distance);
      hash_float(fh, ve.fog_anisotropy);
      hash_float(fh, ve.fog_base_height);
      hash_float(fh, ve.fog_max_height);
      hash_float(fh, ve.fog_sun_inscatter);
      hash_float(fh, ve.lfog_opacity);
      fh ^= uint64_t(flags) + 0x9e3779b97f4a7c15ULL + (fh << 6) + (fh >> 2);
      hash_float(fh, primary_sun_dir_.x);
      hash_float(fh, primary_sun_dir_.y);
      hash_float(fh, primary_sun_dir_.z);
      hash_float(fh, primary_sun_energy_);
      hash_float(fh, eff_sun_col.x);
      hash_float(fh, eff_sun_col.y);
      hash_float(fh, eff_sun_col.z);
      vol_fog_hash_ = fh;

      vol_fog_trace_pass_.init();
      vol_fog_trace_pass_.shader_set(inst_.shaders.static_shader_get(VISUAL_ENV_VOL_FOG_TRACE));
      vol_fog_trace_pass_.push_constant("band_offset_y", &vol_fog_band_y_);
      vol_fog_trace_pass_.bind_ubo("ve", &data_);
      vol_fog_trace_pass_.bind_resources(inst_.lights);
      vol_fog_trace_pass_.bind_resources(inst_.shadows);
      vol_fog_trace_pass_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest);
      vol_fog_trace_pass_.bind_texture("cloud_shadow_tx", cloud_shadow_tx(), linear_clamp);
      vol_fog_trace_pass_.bind_image("out_vol_fog_img", &vol_fog_tx_);
      vol_fog_trace_pass_.bind_image("out_vol_fog_depth_img", &vol_fog_depth_write_ptr_);
      vol_fog_trace_pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
      vol_fog_trace_pass_.dispatch(&vol_fog_half_dispatch_size_);

      vol_fog_temporal_pass_.init();
      vol_fog_temporal_pass_.shader_set(
          inst_.shaders.static_shader_get(VISUAL_ENV_VOL_FOG_TEMPORAL));
      vol_fog_temporal_pass_.bind_ubo("ve", &data_);
      vol_fog_temporal_pass_.bind_texture("raw_vol_fog_tx", &vol_fog_tx_, nearest);
      vol_fog_temporal_pass_.bind_texture("curr_depth_tx", &vol_fog_depth_write_ptr_, nearest);
      vol_fog_temporal_pass_.bind_texture("prev_vol_fog_tx", &vol_fog_hist_read_ptr_, nearest);
      vol_fog_temporal_pass_.bind_texture("prev_depth_tx", &vol_fog_depth_read_ptr_, nearest);
      vol_fog_temporal_pass_.bind_image("out_hist_img", &vol_fog_hist_write_ptr_);
      vol_fog_temporal_pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
      vol_fog_temporal_pass_.dispatch(&vol_fog_half_dispatch_size_);

      vol_fog_resolve_pass_.init();
      vol_fog_resolve_pass_.shader_set(
          inst_.shaders.static_shader_get(VISUAL_ENV_VOL_FOG_RESOLVE));
      vol_fog_resolve_pass_.bind_ubo("ve", &data_);
      vol_fog_resolve_pass_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest);
      vol_fog_resolve_pass_.bind_texture("vol_fog_tx", &vol_fog_hist_write_ptr_, nearest);
      vol_fog_resolve_pass_.bind_texture("vol_fog_depth_tx", &vol_fog_depth_write_ptr_, nearest);
      vol_fog_resolve_pass_.bind_image("color_img", &inst_.render_buffers.combined_tx);
      vol_fog_resolve_pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
      vol_fog_resolve_pass_.dispatch(&dispatch_size_);
      vol_fog_resolve_pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
    }
    else {
      fog_pass_.init();
      fog_pass_.shader_set(inst_.shaders.static_shader_get(VISUAL_ENV_FOG));
      fog_pass_.bind_ubo("ve", &data_);
      fog_pass_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest);
      fog_pass_.bind_image("color_img", &inst_.render_buffers.combined_tx);
      fog_pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
      fog_pass_.dispatch(&dispatch_size_);
      fog_pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
    }
  }
}

void VisualEnvironment::end_sync()
{
  if (!vol_fog_rt_enabled_) {
    return;
  }
  if (!inst_.rt_scene.enabled() || inst_.rt_scene.tlas() == nullptr) {
    vol_fog_rt_enabled_ = false;
    vol_fog_tag_enabled_ = vol_fog_enabled_;
    return;
  }
  const GPUSamplerState nearest = GPUSamplerState::default_sampler();
  const GPUSamplerState linear_clamp = {GPU_SAMPLER_FILTERING_LINEAR,
                                        GPU_SAMPLER_EXTEND_MODE_EXTEND,
                                        GPU_SAMPLER_EXTEND_MODE_EXTEND};
  vol_fog_trace_rt_pass_.init();
  vol_fog_trace_rt_pass_.shader_set(inst_.shaders.static_shader_get(VISUAL_ENV_VOL_FOG_TRACE_RT));
  vol_fog_trace_rt_pass_.push_constant("band_offset_y", &vol_fog_band_y_);
  vol_fog_trace_rt_pass_.bind_ubo("ve", &data_);
  vol_fog_trace_rt_pass_.bind_resources(inst_.lights);
  vol_fog_trace_rt_pass_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest);
  vol_fog_trace_rt_pass_.bind_texture("cloud_shadow_tx", cloud_shadow_tx(), linear_clamp);
  vol_fog_trace_rt_pass_.bind_tlas("scene_tlas", inst_.rt_scene.tlas());
  vol_fog_trace_rt_pass_.bind_ssbo("rt_instances", &inst_.rt_scene.instances_buf());
  vol_fog_trace_rt_pass_.bind_ssbo("rt_triangles", &inst_.rt_scene.triangles_buf());
  vol_fog_trace_rt_pass_.bind_ssbo("rt_materials", &inst_.rt_scene.materials_buf());
  vol_fog_trace_rt_pass_.bind_ssbo("rt_decals", &inst_.rt_scene.decals_buf());
  vol_fog_trace_rt_pass_.bind_ssbo("rt_mat_ops", &inst_.rt_scene.mat_ops_buf());
  vol_fog_trace_rt_pass_.bind_image("out_vol_fog_img", &vol_fog_tx_);
  vol_fog_trace_rt_pass_.bind_image("out_vol_fog_depth_img", &vol_fog_depth_write_ptr_);
  vol_fog_trace_rt_pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
  vol_fog_trace_rt_pass_.dispatch(&vol_fog_half_dispatch_size_);
}

void VisualEnvironment::set_view(View & /*view*/, int2 extent)
{
  if (!vol_fog_enabled_) {
    vol_fog_tag_enabled_ = false;
  }
  else {
    vol_fog_tag_enabled_ = !vol_fog_rt_enabled_;
    const int2 half_ext = math::max(int2(1, 1), math::divide_ceil(extent, int2(2)));
    const int2 tag_tiles = math::max(
        int2(1, 1), math::divide_ceil(extent, int2(VISUAL_ENV_VOL_FOG_TAG_TILE_SIZE)));
    vol_fog_tag_dispatch_size_ = int3(math::divide_ceil(tag_tiles, int2(VISUAL_ENV_GROUP_SIZE)),
                                      1);
    vol_fog_half_dispatch_size_ = int3(math::divide_ceil(half_ext, int2(VISUAL_ENV_GROUP_SIZE)),
                                       1);
    data_.vol_fog_screen = float4(
        float(half_ext.x), float(half_ext.y), float(tag_tiles.x), float(tag_tiles.y));
  }
  dispatch_size_ = int3(math::divide_ceil(extent, int2(VISUAL_ENV_GROUP_SIZE)), 1);
  data_.config.w = extent.x;
  data_.screen_time.x = float(extent.y);
  if (enabled()) {
    data_.push_update();
  }
}

void VisualEnvironment::render_cloud_shadows(View &view)
{
  if (!cloud_shadows_enabled_) {
    prev_cloud_shadow_hash_ = 0;
    return;
  }
  if (cloud_shadow_tx_.is_valid() && prev_cloud_shadow_hash_ == cloud_shadow_hash_ &&
      !any_noise_pending_)
  {
    return;
  }
  data_.push_update();
  GPU_debug_group_begin("VisualEnv Cloud Shadows");
  if (base_cloud_shadows_enabled_) {
    inst_.manager->submit(cloud_shadow_pass_, view);
    inst_.tdr_split_point();
  }
  else {
    cloud_shadow_tx_.clear(float4(1.0f, 32000.0f, 0.0f, 0.0f));
  }
  for (int i = 0; i < custom_layer_count_; i++) {
    if (custom_layers_[i].active && custom_layers_[i].casts_shadows) {
      inst_.manager->submit(custom_layers_[i].shadow_pass, view);
      inst_.tdr_split_point();
    }
  }
  inst_.manager->submit(cloud_shadow_blur_h_pass_, view);
  inst_.manager->submit(cloud_shadow_blur_v_pass_, view);
  GPU_debug_group_end();
  prev_cloud_shadow_hash_ = cloud_shadow_hash_;
}

void VisualEnvironment::render_cloud_refl(View &view, bool force)
{
  if (!any_clouds_enabled()) {
    return;
  }
  if (!force && cloud_refl_tx_.is_valid() && prev_cloud_refl_hash_ == cloud_refl_hash_) {
    return;
  }
  data_.push_update();
  GPU_debug_group_begin("VisualEnv Cloud Reflection Map");
  if (base_clouds_enabled_ || cloud_layer_enabled_) {
    inst_.manager->submit(cloud_refl_pass_, view);
    inst_.tdr_split_point();
  }
  else {
    cloud_refl_tx_.clear(float4(0.0f, 0.0f, 0.0f, 1.0f));
    cloud_refl_depth_tx_.clear(float4(1e7f, 0.0f, 0.0f, 0.0f));
  }
  for (int i = 0; i < custom_layer_count_; i++) {
    if (custom_layers_[i].active) {
      inst_.manager->submit(custom_layers_[i].refl_pass, view);
      inst_.tdr_split_point();
    }
  }
  GPU_debug_group_end();
  prev_cloud_refl_hash_ = cloud_refl_hash_;
}

void VisualEnvironment::render_pbr_sky(View &view, int2 extent)
{
  if (!pbr_sky_enabled_ || inst_.film.background_opacity_get() <= 1e-4f) {
    return;
  }
  data_.config.w = extent.x;
  data_.screen_time.x = float(extent.y);
  data_.push_update();

  dispatch_size_ = int3(math::divide_ceil(extent, int2(VISUAL_ENV_GROUP_SIZE)), 1);

  GPU_debug_group_begin("VisualEnv PBR Sky");
  inst_.manager->submit(pbr_sky_pass_, view);
  GPU_debug_group_end();
}

void VisualEnvironment::render_clouds(View &view, int2 extent)
{
  if (!any_clouds_enabled() || inst_.film.background_opacity_get() <= 1e-4f) {
    return;
  }

  const float subres = std::clamp(data_.vc_reproj.z, 0.25f, 1.0f);
  const int2 trace_ext = math::max(
      int2(1, 1),
      int2(int(std::ceil(float(extent.x) * subres)), int(std::ceil(float(extent.y) * subres))));
  constexpr eGPUTextureUsage rw_usage = GPU_TEXTURE_USAGE_SHADER_READ |
                                        GPU_TEXTURE_USAGE_SHADER_WRITE;

  const bool use_base_reproj = base_cloud_reproj_ && !inst_.is_image_render;
  const bool use_reproj = any_cloud_reproj_ && !inst_.is_image_render;
  const bool need_base_hist = use_base_reproj || (custom_layer_count_ > 0 &&
                                                  (base_clouds_enabled_ || cloud_layer_enabled_));
  const float4x4 curr_persmat = view.persmat();
  const bool hist_hash_changed = (clouds_hist_hash_ != prev_clouds_hist_hash_);

  if (use_reproj && hist_valid_ && !hist_hash_changed) {
    data_.config.x |= VE_SHADER_FLAG_HAS_HISTORY;
    data_.config.x &= ~VE_SHADER_FLAG_RESET_CLOUD_HIST;
  }
  else {
    data_.config.x &= ~VE_SHADER_FLAG_HAS_HISTORY;
    data_.config.x |= VE_SHADER_FLAG_RESET_CLOUD_HIST;
  }

  if (need_base_hist) {
    const bool r0 = clouds_hist_tx_[0].ensure_2d(
        gpu::TextureFormat::SFLOAT_16_16_16_16, extent, rw_usage);
    const bool r1 = clouds_hist_tx_[1].ensure_2d(
        gpu::TextureFormat::SFLOAT_16_16_16_16, extent, rw_usage);
    const bool d0 = clouds_depth_hist_tx_[0].ensure_2d(
        gpu::TextureFormat::SFLOAT_32, extent, rw_usage);
    const bool d1 = clouds_depth_hist_tx_[1].ensure_2d(
        gpu::TextureFormat::SFLOAT_32, extent, rw_usage);
    if (r0 || r1 || d0 || d1 || hist_extent_ != extent || hist_hash_changed) {
      clouds_hist_tx_[0].clear(float4(0.0f, 0.0f, 0.0f, -1.0f));
      clouds_hist_tx_[1].clear(float4(0.0f, 0.0f, 0.0f, -1.0f));
      clouds_depth_hist_tx_[0].clear(float4(1e7f));
      clouds_depth_hist_tx_[1].clear(float4(1e7f));
      hist_valid_ = false;
      hist_extent_ = extent;
      data_.config.x &= ~VE_SHADER_FLAG_HAS_HISTORY;
      data_.config.x |= VE_SHADER_FLAG_RESET_CLOUD_HIST;
    }
    hist_read_ptr_ = clouds_hist_tx_[hist_idx_];
    hist_write_ptr_ = clouds_hist_tx_[hist_idx_ ^ 1];
    depth_hist_read_ptr_ = clouds_depth_hist_tx_[hist_idx_];
    depth_hist_write_ptr_ = clouds_depth_hist_tx_[hist_idx_ ^ 1];
  }
  else {
    if (clouds_hist_tx_[0].is_valid()) {
      clouds_hist_tx_[0].free();
      clouds_hist_tx_[1].free();
      clouds_depth_hist_tx_[0].free();
      clouds_depth_hist_tx_[1].free();
      hist_extent_ = int2(0);
    }
    hist_read_ptr_ = dummy_clouds_hist_tx_;
    hist_write_ptr_ = dummy_clouds_hist_tx_;
    depth_hist_read_ptr_ = dummy_clouds_depth_hist_tx_;
    depth_hist_write_ptr_ = dummy_clouds_depth_hist_tx_;
  }

  if (custom_layer_count_ > 0) {
    const bool c0 = custom_col_arr_[0].ensure_2d_array(
        gpu::TextureFormat::SFLOAT_16_16_16_16, extent, custom_layer_count_, rw_usage);
    const bool c1 = custom_col_arr_[1].ensure_2d_array(
        gpu::TextureFormat::SFLOAT_16_16_16_16, extent, custom_layer_count_, rw_usage);
    const bool e0 = custom_dep_arr_[0].ensure_2d_array(
        gpu::TextureFormat::SFLOAT_32, extent, custom_layer_count_, rw_usage);
    const bool e1 = custom_dep_arr_[1].ensure_2d_array(
        gpu::TextureFormat::SFLOAT_32, extent, custom_layer_count_, rw_usage);
    if (c0 || c1 || e0 || e1 || custom_arr_layers_ != custom_layer_count_ ||
        custom_arr_extent_ != extent || hist_hash_changed)
    {
      custom_col_arr_[0].clear(float4(0.0f, 0.0f, 0.0f, -1.0f));
      custom_col_arr_[1].clear(float4(0.0f, 0.0f, 0.0f, -1.0f));
      custom_dep_arr_[0].clear(float4(1e7f));
      custom_dep_arr_[1].clear(float4(1e7f));
      custom_arr_layers_ = custom_layer_count_;
      custom_arr_extent_ = extent;
      hist_valid_ = false;
      data_.config.x &= ~VE_SHADER_FLAG_HAS_HISTORY;
      data_.config.x |= VE_SHADER_FLAG_RESET_CLOUD_HIST;
    }
    custom_col_read_ptr_ = custom_col_arr_[hist_idx_];
    custom_col_write_ptr_ = custom_col_arr_[hist_idx_ ^ 1];
    custom_dep_read_ptr_ = custom_dep_arr_[hist_idx_];
    custom_dep_write_ptr_ = custom_dep_arr_[hist_idx_ ^ 1];
  }
  prev_clouds_hist_hash_ = clouds_hist_hash_;

  data_.config.z = int(frame_counter_++);
  data_.config.w = extent.x;
  data_.screen_time.x = float(extent.y);
  data_.cloud_screen = int4(extent.x, extent.y, trace_ext.x, trace_ext.y);
  data_.history_persmat = history_persmat_;
  data_.push_update();

  trace_dispatch_size_ = int3(math::divide_ceil(trace_ext, int2(VISUAL_ENV_GROUP_SIZE)), 1);
  dispatch_size_ = int3(math::divide_ceil(extent, int2(VISUAL_ENV_GROUP_SIZE)), 1);

  GPU_debug_group_begin("VisualEnv Clouds");
  raw_clouds_tx_.acquire_2d(trace_ext, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);
  raw_clouds_depth_tx_.acquire_2d(trace_ext, gpu::TextureFormat::SFLOAT_32, rw_usage);

  const int64_t trace_px = int64_t(trace_ext.x) * int64_t(trace_ext.y);
  const int cloud_min_bands = (inst_.is_image_render && trace_px >= 2000000) ?
                                  ((trace_px >= 8000000) ? 4 : 2) :
                                  1;
  if (base_clouds_enabled_ || cloud_layer_enabled_) {
    inst_.tdr_submit_banded(clouds_pass_,
                            view,
                            trace_dispatch_size_,
                            cloud_band_y_,
                            trace_ext,
                            VISUAL_ENV_GROUP_SIZE,
                            cloud_min_bands);
    inst_.tdr_split_point();
    inst_.manager->submit(clouds_resolve_pass_, view);
  }
  if (custom_layer_count_ > 0) {
    for (int i = 0; i < custom_layer_count_; i++) {
      if (custom_layers_[i].active) {
        inst_.tdr_submit_banded(custom_layers_[i].trace_pass,
                                view,
                                trace_dispatch_size_,
                                cloud_band_y_,
                                trace_ext,
                                VISUAL_ENV_GROUP_SIZE,
                                cloud_min_bands);
        inst_.tdr_split_point();
        inst_.manager->submit(custom_layers_[i].resolve_pass, view);
        inst_.tdr_split_point();
      }
    }
    inst_.manager->submit(clouds_composite_pass_, view);
  }

  raw_clouds_depth_tx_.release();
  raw_clouds_tx_.release();

  if (use_reproj || custom_layer_count_ > 0) {
    hist_idx_ ^= 1;
    history_persmat_ = curr_persmat;
  }
  hist_valid_ = use_reproj;
  GPU_debug_group_end();
}

void VisualEnvironment::render_fog(View &view, int2 extent)
{
  if (!fog_enabled_) {
    return;
  }
  const int2 half_ext = math::max(int2(1, 1), math::divide_ceil(extent, int2(2)));
  const int2 tag_tiles = math::max(
      int2(1, 1), math::divide_ceil(extent, int2(VISUAL_ENV_VOL_FOG_TAG_TILE_SIZE)));
  data_.config.z = int(frame_counter_++);
  data_.config.w = extent.x;
  data_.screen_time.x = float(extent.y);
  data_.vol_fog_screen = float4(
      float(half_ext.x), float(half_ext.y), float(tag_tiles.x), float(tag_tiles.y));

  dispatch_size_ = int3(math::divide_ceil(extent, int2(VISUAL_ENV_GROUP_SIZE)), 1);
  vol_fog_half_dispatch_size_ = int3(math::divide_ceil(half_ext, int2(VISUAL_ENV_GROUP_SIZE)), 1);

  if (vol_fog_enabled_) {
    constexpr eGPUTextureUsage rw_usage = GPU_TEXTURE_USAGE_SHADER_READ |
                                          GPU_TEXTURE_USAGE_SHADER_WRITE;
    const bool r0 = vol_fog_hist_tx_[0].ensure_2d(
        gpu::TextureFormat::SFLOAT_16_16_16_16, half_ext, rw_usage);
    const bool r1 = vol_fog_hist_tx_[1].ensure_2d(
        gpu::TextureFormat::SFLOAT_16_16_16_16, half_ext, rw_usage);
    const bool d0 = vol_fog_depth_hist_tx_[0].ensure_2d(
        gpu::TextureFormat::SFLOAT_32, half_ext, rw_usage);
    const bool d1 = vol_fog_depth_hist_tx_[1].ensure_2d(
        gpu::TextureFormat::SFLOAT_32, half_ext, rw_usage);

    uint64_t dyn_hash = vol_fog_hash_ ^ inst_.lights.state_hash();
    if (vol_fog_rt_enabled_) {
      dyn_hash ^= inst_.rt_scene.scene_geom_hash() * 0x9e3779b97f4a7c15ULL;
    }
    if (r0 || r1 || d0 || d1 || vol_fog_hist_extent_ != half_ext ||
        dyn_hash != prev_vol_fog_hash_)
    {
      vol_fog_hist_tx_[0].clear(float4(0.0f, 0.0f, 0.0f, 1.0f));
      vol_fog_hist_tx_[1].clear(float4(0.0f, 0.0f, 0.0f, 1.0f));
      vol_fog_depth_hist_tx_[0].clear(float4(-1.0f));
      vol_fog_depth_hist_tx_[1].clear(float4(-1.0f));
      vol_fog_hist_extent_ = half_ext;
      vol_fog_hist_valid_ = false;
      prev_vol_fog_hash_ = dyn_hash;
    }

    const bool use_hist = !inst_.is_image_render && vol_fog_hist_valid_;
    if (use_hist) {
      data_.config.x |= VE_SHADER_FLAG_VOL_FOG_HAS_HIST;
    }
    else {
      data_.config.x &= ~VE_SHADER_FLAG_VOL_FOG_HAS_HIST;
    }
    data_.history_persmat = vol_fog_history_persmat_;
    data_.push_update();

    vol_fog_hist_read_ptr_ = vol_fog_hist_tx_[vol_fog_hist_idx_];
    vol_fog_hist_write_ptr_ = vol_fog_hist_tx_[vol_fog_hist_idx_ ^ 1];
    vol_fog_depth_read_ptr_ = vol_fog_depth_hist_tx_[vol_fog_hist_idx_];
    vol_fog_depth_write_ptr_ = vol_fog_depth_hist_tx_[vol_fog_hist_idx_ ^ 1];

    GPU_debug_group_begin("VisualEnv Volumetric Fog");
    vol_fog_tx_.acquire_2d(half_ext, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);
    const int64_t half_px = int64_t(half_ext.x) * int64_t(half_ext.y);
    if (vol_fog_rt_enabled_ && inst_.rt_scene.tlas() != nullptr) {
      const int rt_fog_min_bands = (half_px >= 4000000) ? 8 : ((half_px >= 900000) ? 4 : 2);
      inst_.tdr_submit_banded(vol_fog_trace_rt_pass_,
                              view,
                              vol_fog_half_dispatch_size_,
                              vol_fog_band_y_,
                              half_ext,
                              VISUAL_ENV_GROUP_SIZE,
                              rt_fog_min_bands);
    }
    else {
      const int vsm_fog_min_bands = (half_px >= 2000000) ? 4 : ((half_px >= 900000) ? 2 : 1);
      inst_.tdr_submit_banded(vol_fog_trace_pass_,
                              view,
                              vol_fog_half_dispatch_size_,
                              vol_fog_band_y_,
                              half_ext,
                              VISUAL_ENV_GROUP_SIZE,
                              vsm_fog_min_bands);
    }
    inst_.tdr_split_point();
    inst_.manager->submit(vol_fog_temporal_pass_, view);
    inst_.manager->submit(vol_fog_resolve_pass_, view);
    vol_fog_tx_.release();
    GPU_debug_group_end();

    vol_fog_hist_idx_ ^= 1;
    vol_fog_history_persmat_ = view.persmat();
    vol_fog_hist_valid_ = !inst_.is_image_render;
  }
  else {
    data_.push_update();
    GPU_debug_group_begin("VisualEnv Fog");
    inst_.manager->submit(fog_pass_, view);
    GPU_debug_group_end();
  }
}

void VisualEnvironment::render_pbr_sky_probe(View &view)
{
  if (!pbr_sky_enabled_) {
    return;
  }
  data_.push_update();
  inst_.manager->submit(pbr_sky_probe_pass_, view);
}

void VisualEnvironment::render_clouds_probe_overlay(View &view)
{
  if (!any_clouds_enabled()) {
    return;
  }
  data_.push_update();
  inst_.manager->submit(clouds_probe_overlay_pass_, view);
}

}  // namespace blender::eevee
