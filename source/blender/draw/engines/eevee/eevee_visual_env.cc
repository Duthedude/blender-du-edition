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
#include "BKE_world_pbs_sun_tint.hh"
#include "BLI_string.hh"
#include "BLI_task.hh"
#include "DNA_light_types.h"
#include "DNA_node_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"
#include "DNA_world_types.h"

#include "DEG_depsgraph_query.hh"

#include "GPU_debug.hh"
#include "GPU_state.hh"
#include "GPU_texture.hh"

#include "eevee_instance.hh"
#include "eevee_visual_env.hh"

namespace blender::eevee {

namespace {

static uint32_t hash3u(int x, int y, int z, uint32_t seed)
{
  uint32_t h = uint32_t(x) * 374761393u + uint32_t(y) * 668265263u + uint32_t(z) * 2147483647u +
               seed * 1274126177u;
  h = (h ^ (h >> 13)) * 1274126177u;
  return h ^ (h >> 16);
}

static float hash3f(int x, int y, int z, uint32_t seed)
{
  return float(hash3u(x, y, z, seed) & 0x00FFFFFFu) / float(0x01000000u);
}

static int wrap_i(int v, int period)
{
  int m = v % period;
  return (m < 0) ? (m + period) : m;
}

static float fade_quint(float t)
{
  return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
}

static float grad_dot(uint32_t h, float x, float y, float z)
{
  switch (h & 15u) {
    case 0:
      return x + y;
    case 1:
      return -x + y;
    case 2:
      return x - y;
    case 3:
      return -x - y;
    case 4:
      return x + z;
    case 5:
      return -x + z;
    case 6:
      return x - z;
    case 7:
      return -x - z;
    case 8:
      return y + z;
    case 9:
      return -y + z;
    case 10:
      return y - z;
    case 11:
      return -y - z;
    case 12:
      return y + x;
    case 13:
      return -y + z;
    case 14:
      return y - x;
    default:
      return -y - z;
  }
}

static float tileable_perlin3d(float x, float y, float z, int period, uint32_t seed)
{
  const float sx = x * float(period);
  const float sy = y * float(period);
  const float sz = z * float(period);
  const int ix = int(std::floor(sx));
  const int iy = int(std::floor(sy));
  const int iz = int(std::floor(sz));
  const float fx = sx - float(ix);
  const float fy = sy - float(iy);
  const float fz = sz - float(iz);
  const float u = fade_quint(fx);
  const float v = fade_quint(fy);
  const float w = fade_quint(fz);

  const int x0 = wrap_i(ix, period);
  const int x1 = wrap_i(ix + 1, period);
  const int y0 = wrap_i(iy, period);
  const int y1 = wrap_i(iy + 1, period);
  const int z0 = wrap_i(iz, period);
  const int z1 = wrap_i(iz + 1, period);

  const float c000 = grad_dot(hash3u(x0, y0, z0, seed), fx, fy, fz);
  const float c100 = grad_dot(hash3u(x1, y0, z0, seed), fx - 1.0f, fy, fz);
  const float c010 = grad_dot(hash3u(x0, y1, z0, seed), fx, fy - 1.0f, fz);
  const float c110 = grad_dot(hash3u(x1, y1, z0, seed), fx - 1.0f, fy - 1.0f, fz);
  const float c001 = grad_dot(hash3u(x0, y0, z1, seed), fx, fy, fz - 1.0f);
  const float c101 = grad_dot(hash3u(x1, y0, z1, seed), fx - 1.0f, fy, fz - 1.0f);
  const float c011 = grad_dot(hash3u(x0, y1, z1, seed), fx, fy - 1.0f, fz - 1.0f);
  const float c111 = grad_dot(hash3u(x1, y1, z1, seed), fx - 1.0f, fy - 1.0f, fz - 1.0f);

  const float nx00 = c000 + (c100 - c000) * u;
  const float nx10 = c010 + (c110 - c010) * u;
  const float nx01 = c001 + (c101 - c001) * u;
  const float nx11 = c011 + (c111 - c011) * u;
  const float nxy0 = nx00 + (nx10 - nx00) * v;
  const float nxy1 = nx01 + (nx11 - nx01) * v;
  const float val = nxy0 + (nxy1 - nxy0) * w;
  return std::clamp(val * 0.5f + 0.5f, 0.0f, 1.0f);
}

static float tileable_worley3d(float x, float y, float z, int freq, uint32_t seed)
{
  const float sx = x * float(freq);
  const float sy = y * float(freq);
  const float sz = z * float(freq);
  const int ix = int(std::floor(sx));
  const int iy = int(std::floor(sy));
  const int iz = int(std::floor(sz));
  const float fx = sx - float(ix);
  const float fy = sy - float(iy);
  const float fz = sz - float(iz);

  float min_d2 = 1e9f;
  for (int dz = -1; dz <= 1; dz++) {
    for (int dy = -1; dy <= 1; dy++) {
      for (int dx = -1; dx <= 1; dx++) {
        const int cx = wrap_i(ix + dx, freq);
        const int cy = wrap_i(iy + dy, freq);
        const int cz = wrap_i(iz + dz, freq);
        const float px = float(dx) + hash3f(cx, cy, cz, seed);
        const float py = float(dy) + hash3f(cx, cy, cz, seed + 101u);
        const float pz = float(dz) + hash3f(cx, cy, cz, seed + 211u);
        const float vx = px - fx;
        const float vy = py - fy;
        const float vz = pz - fz;
        const float d2 = vx * vx + vy * vy + vz * vz;
        if (d2 < min_d2) {
          min_d2 = d2;
        }
      }
    }
  }
  return 1.0f - std::clamp(std::sqrt(min_d2), 0.0f, 1.0f);
}

static float remap_clamped(float val, float lo, float hi)
{
  return std::clamp((val - lo) / std::max(hi - lo, 1e-4f), 0.0f, 1.0f);
}

static uint8_t to_u8(float v)
{
  return uint8_t(std::clamp(int(std::lround(v * 255.0f)), 0, 255));
}

static void hash_float(uint64_t &h, float f)
{
  uint32_t bits = 0;
  std::memcpy(&bits, &f, sizeof(bits));
  h ^= uint64_t(bits) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
}

}  // namespace

VisualEnvironment::~VisualEnvironment()
{
  if (cloud_noise_3d_tx_ != nullptr) {
    GPU_texture_free(cloud_noise_3d_tx_);
    cloud_noise_3d_tx_ = nullptr;
  }
  if (dummy_noise_3d_tx_ != nullptr) {
    GPU_texture_free(dummy_noise_3d_tx_);
    dummy_noise_3d_tx_ = nullptr;
  }
}

void VisualEnvironment::ensure_cloud_noise_textures()
{
  if (dummy_noise_3d_tx_ == nullptr) {
    const uint8_t zero[4] = {0, 0, 0, 0};
    dummy_noise_3d_tx_ = GPU_texture_create_3d("VE_CloudNoiseDummy",
                                               1,
                                               1,
                                               1,
                                               1,
                                               gpu::TextureFormat::UNORM_8_8_8_8,
                                               GPU_TEXTURE_USAGE_SHADER_READ,
                                               nullptr);
    GPU_texture_update(dummy_noise_3d_tx_, GPU_DATA_UBYTE, zero);
  }
  if (!any_clouds_enabled() || cloud_noise_3d_tx_ != nullptr) {
    return;
  }

  /* Bake a seamless tileable 64^3 Perlin-Worley + Worley FBM 3D texture once on CPU (~10 ms). */
  constexpr int N = 64;
  std::vector<uint8_t> pixels(size_t(N) * N * N * 4);
  const float inv_n = 1.0f / float(N);

  threading::parallel_for(IndexRange(N), 4, [&](const IndexRange z_range) {
    for (int z : z_range) {
      const float fz = (float(z) + 0.5f) * inv_n;
      for (int y = 0; y < N; y++) {
        const float fy = (float(y) + 0.5f) * inv_n;
        for (int x = 0; x < N; x++) {
          const float fx = (float(x) + 0.5f) * inv_n;

          const float p_fbm = tileable_perlin3d(fx, fy, fz, 4, 17u) * 0.55f +
                              tileable_perlin3d(fx, fy, fz, 8, 53u) * 0.30f +
                              tileable_perlin3d(fx, fy, fz, 16, 97u) * 0.15f;

          const float w4 = tileable_worley3d(fx, fy, fz, 4, 131u);
          const float w8 = tileable_worley3d(fx, fy, fz, 8, 257u);
          const float w16 = tileable_worley3d(fx, fy, fz, 16, 509u);

          const float w_low = w4 * 0.625f + w8 * 0.25f + w16 * 0.125f;
          const float w_hi = w8 * 0.65f + w16 * 0.35f;

          /* Horizon/HDRP Perlin-Worley billowing cumulus shape spanning full [0..1] range. */
          const float perlin_worley = remap_clamped(p_fbm, -(1.0f - w_low) * 0.45f, 0.92f);
          const float shaped = std::pow(
              remap_clamped(perlin_worley * 0.72f + w_low * 0.28f, 0.22f, 0.88f), 1.15f);

          const size_t idx = (size_t(z) * N * N + size_t(y) * N + size_t(x)) * 4;
          pixels[idx + 0] = to_u8(shaped);
          pixels[idx + 1] = to_u8(w_low);
          pixels[idx + 2] = to_u8(w_hi);
          pixels[idx + 3] = to_u8(p_fbm);
        }
      }
    }
  });

  cloud_noise_3d_tx_ = GPU_texture_create_3d("VE_CloudNoise3D",
                                             N,
                                             N,
                                             N,
                                             1,
                                             gpu::TextureFormat::UNORM_8_8_8_8,
                                             GPU_TEXTURE_USAGE_SHADER_READ,
                                             nullptr);
  GPU_texture_update(cloud_noise_3d_tx_, GPU_DATA_UBYTE, pixels.data());
}

void VisualEnvironment::init()
{
  pbr_sky_enabled_ = false;
  cloud_layer_enabled_ = false;
  clouds_enabled_ = false;
  fog_enabled_ = false;
  if (inst_.is_light_bake || inst_.scene == nullptr || inst_.scene->world == nullptr) {
    return;
  }
  const WorldVisualEnv &ve = inst_.scene->world->visual_env;

  pbr_sky_enabled_ = (ve.override_flags & WO_VE_OV_VISUAL_ENV) != 0 &&
                     (ve.flags & WO_VE_EN_VISUAL_ENV) != 0 &&
                     ve.sky_type == WO_VE_SKY_PHYSICALLY_BASED;

  cloud_layer_enabled_ = (ve.override_flags & WO_VE_OV_CLOUD_LAYER) != 0 &&
                         (ve.flags & WO_VE_EN_CLOUD_LAYER) != 0 &&
                         (ve.flags & WO_VE_EN_VISUAL_ENV) != 0 &&
                         ve.sky_type != WO_VE_SKY_NONE && ve.cl_coverage > 1e-3f &&
                         ve.cl_opacity > 1e-3f;

  clouds_enabled_ = (ve.override_flags & WO_VE_OV_VOL_CLOUDS) != 0 &&
                    (ve.flags & WO_VE_EN_VOL_CLOUDS) != 0 && ve.vc_density > 1e-4f &&
                    ve.vc_coverage > 1e-3f;

  if (!clouds_enabled_) {
    clouds_hist_tx_[0].free();
    clouds_hist_tx_[1].free();
    hist_extent_ = int2(0);
    hist_valid_ = false;
  }

  const bool fog_ss = (ve.override_flags & WO_VE_OV_FOG) != 0 &&
                      (ve.flags & WO_VE_EN_FOG) != 0 &&
                      (ve.fog_mode == WO_VE_FOG_MIST || ve.fog_mode == WO_VE_FOG_LINEAR);
  const bool lfog_ss = (ve.override_flags & WO_VE_OV_LINEAR_FOG) != 0 &&
                       (ve.flags & WO_VE_EN_LINEAR_FOG) != 0 && ve.lfog_opacity > 1e-4f;
  fog_enabled_ = fog_ss || lfog_ss;
  world_ibl_scale_ = 1.0f;
  pbs_probe_hash_ = 0;

  collect_suns();

  uint64_t ch = 0x9b6f1a23d4e5c871ULL;
  ch ^= uint64_t(cloud_layer_enabled_ ? 1 : 0) + (uint64_t(clouds_enabled_ ? 2 : 0));
  /* Reset temporal cloud history whenever lighting/sun/exposure changes (prevents sunset/night ghosting). */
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
  if (cloud_layer_enabled_) {
    hash_float(ch, ve.cl_coverage);
    hash_float(ch, ve.cl_opacity);
    hash_float(ch, ve.cl_scale);
    hash_float(ch, ve.cl_softness);
    hash_float(ch, ve.cl_altitude);
    hash_float(ch, ve.cl_wind_speed);
    hash_float(ch, ve.cl_wind_dir);
    hash_float(ch, ve.cl_tint[0]);
    hash_float(ch, ve.cl_tint[1]);
    hash_float(ch, ve.cl_tint[2]);
    hash_float(ch, ve.cl_shadow_tint[0]);
    hash_float(ch, ve.cl_shadow_tint[1]);
    hash_float(ch, ve.cl_shadow_tint[2]);
  }
  if (clouds_enabled_) {
    hash_float(ch, ve.vc_coverage);
    hash_float(ch, ve.vc_density);
    hash_float(ch, ve.vc_bottom_altitude);
    hash_float(ch, ve.vc_thickness);
    hash_float(ch, ve.vc_wind_speed);
    hash_float(ch, ve.vc_wind_dir);
    hash_float(ch, ve.vc_shape_scale);
    hash_float(ch, ve.vc_detail_scale);
    hash_float(ch, ve.vc_sun_light[0]);
    hash_float(ch, ve.vc_sun_light[1]);
    hash_float(ch, ve.vc_sun_light[2]);
    hash_float(ch, ve.vc_ambient_light[0]);
    hash_float(ch, ve.vc_ambient_light[1]);
    hash_float(ch, ve.vc_ambient_light[2]);
  }
  clouds_hist_hash_ = ch;

  if (pbr_sky_enabled_) {
    uint64_t h = 0x517cc1b727220a95ULL;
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
    /* Include cloud settings so reflections & RTGI update immediately on cloud edits. */
    h ^= ch + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    pbs_probe_hash_ = h;
    world_ibl_scale_ = (sun_count_ == 0) ? 0.0f : 1.0f;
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
  if (!enabled()) {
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
  if (clouds_enabled_) {
    flags |= VE_SHADER_FLAG_VOL_CLOUDS;
  }
  const bool fog_ss = (ve.override_flags & WO_VE_OV_FOG) != 0 &&
                      (ve.flags & WO_VE_EN_FOG) != 0 &&
                      (ve.fog_mode == WO_VE_FOG_MIST || ve.fog_mode == WO_VE_FOG_LINEAR);
  if (fog_ss) {
    flags |= VE_SHADER_FLAG_FOG_ACTIVE;
    if (ve.fog_mode == WO_VE_FOG_MIST) {
      flags |= VE_SHADER_FLAG_FOG_MIST;
    }
    if (ve.flags & WO_VE_FOG_CLAMP_SUN) {
      flags |= VE_SHADER_FLAG_FOG_CLAMP_SUN;
    }
  }
  const bool lfog_ss = (ve.override_flags & WO_VE_OV_LINEAR_FOG) != 0 &&
                       (ve.flags & WO_VE_EN_LINEAR_FOG) != 0 && ve.lfog_opacity > 1e-4f;
  if (lfog_ss) {
    flags |= VE_SHADER_FLAG_LFOG_ACTIVE;
    if (ve.flags & WO_VE_LFOG_AFFECT_SKY) {
      flags |= VE_SHADER_FLAG_LFOG_AFFECT_SKY;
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

  data_.config = int4(flags, math::clamp(ve.vc_steps, 8, 64), int(frame_counter_), 1);
  data_.screen_time = float4(1.0f, float(sun_count_), time_sec, 0.0f);
  data_.sun_dir_energy = float4(primary_sun_dir_, primary_sun_energy_);
  data_.sun_color_inscatter = float4(primary_sun_color_, ve.fog_sun_inscatter);

  const float f_start = (ve.fog_mode == WO_VE_FOG_MIST) ? world->miststa : ve.fog_start;
  const float f_end = (ve.fog_mode == WO_VE_FOG_MIST) ? (world->miststa + world->mistdist) :
                                                        ve.fog_end;
  data_.fog_color_density = float4(
      ve.fog_color[0], ve.fog_color[1], ve.fog_color[2], ve.fog_density);
  data_.fog_dist = float4(f_start, f_end, ve.fog_max_distance, ve.fog_anisotropy);
  data_.fog_height = float4(ve.fog_base_height, ve.fog_max_height, float(world->mistype), 0.0f);

  data_.lfog_color_opacity = float4(
      ve.lfog_color[0], ve.lfog_color[1], ve.lfog_color[2], ve.lfog_opacity);
  data_.lfog_dist = float4(ve.lfog_start, ve.lfog_end, 0.0f, 0.0f);

  data_.cl_params0 = float4(ve.cl_coverage, ve.cl_opacity, ve.cl_scale, ve.cl_softness);
  data_.cl_params1 = float4(ve.cl_altitude, ve.cl_wind_speed, ve.cl_wind_dir, 0.0f);
  data_.cl_tint = float4(ve.cl_tint[0], ve.cl_tint[1], ve.cl_tint[2], 1.0f);
  data_.cl_shadow_tint = float4(
      ve.cl_shadow_tint[0], ve.cl_shadow_tint[1], ve.cl_shadow_tint[2], 1.0f);

  data_.vc_params0 = float4(ve.vc_coverage, ve.vc_density, ve.vc_bottom_altitude, ve.vc_thickness);
  data_.vc_params1 = float4(ve.vc_wind_speed, ve.vc_wind_dir, ve.vc_shape_scale, ve.vc_detail_scale);
  data_.vc_sun_light = float4(ve.vc_sun_light[0], ve.vc_sun_light[1], ve.vc_sun_light[2], 1.0f);
  data_.vc_ambient_light = float4(
      ve.vc_ambient_light[0], ve.vc_ambient_light[1], ve.vc_ambient_light[2], 1.0f);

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
  gpu::Texture *noise_tx = active_cloud_noise_tx();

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
    pbr_sky_probe_pass_.bind_texture("cloud_noise_tx", noise_tx, linear_repeat);
    pbr_sky_probe_pass_.draw_procedural(GPU_PRIM_TRIS, 1, 3);
  }

  if (any_clouds_enabled()) {
    dummy_clouds_hist_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16_16_16,
                                    int2(1, 1),
                                    GPU_TEXTURE_USAGE_SHADER_READ |
                                        GPU_TEXTURE_USAGE_SHADER_WRITE);
    hist_read_ptr_ = clouds_enabled_ ? static_cast<gpu::Texture *>(clouds_hist_tx_[hist_idx_]) :
                                       static_cast<gpu::Texture *>(dummy_clouds_hist_tx_);
    hist_write_ptr_ = clouds_enabled_ ?
                          static_cast<gpu::Texture *>(clouds_hist_tx_[hist_idx_ ^ 1]) :
                          static_cast<gpu::Texture *>(dummy_clouds_hist_tx_);

    clouds_pass_.init();
    clouds_pass_.shader_set(inst_.shaders.static_shader_get(VISUAL_ENV_CLOUDS));
    clouds_pass_.bind_ubo("ve", &data_);
    clouds_pass_.bind_texture("cloud_noise_tx", noise_tx, linear_repeat);
    clouds_pass_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest);
    clouds_pass_.bind_image("out_raw_clouds_img", &raw_clouds_tx_);
    clouds_pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
    clouds_pass_.dispatch(&half_dispatch_size_);

    clouds_resolve_pass_.init();
    clouds_resolve_pass_.shader_set(inst_.shaders.static_shader_get(VISUAL_ENV_CLOUDS_RESOLVE));
    clouds_resolve_pass_.bind_ubo("ve", &data_);
    clouds_resolve_pass_.bind_texture("depth_tx", &inst_.render_buffers.depth_tx, nearest);
    clouds_resolve_pass_.bind_texture("raw_clouds_tx", &raw_clouds_tx_, linear_clamp);
    clouds_resolve_pass_.bind_texture("history_clouds_tx", &hist_read_ptr_, linear_clamp);
    clouds_resolve_pass_.bind_image("color_img", &inst_.render_buffers.combined_tx);
    clouds_resolve_pass_.bind_image("out_history_img", &hist_write_ptr_);
    clouds_resolve_pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
    clouds_resolve_pass_.dispatch(&dispatch_size_);
    clouds_resolve_pass_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
  }

  if (fog_enabled_) {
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

  const int2 half_ext = math::max(int2(1, 1), math::divide_ceil(extent, int2(2)));
  constexpr eGPUTextureUsage rw_usage = GPU_TEXTURE_USAGE_SHADER_READ |
                                        GPU_TEXTURE_USAGE_SHADER_WRITE;

  const float4x4 curr_persmat = view.persmat();
  if (clouds_enabled_) {
    const bool r0 = clouds_hist_tx_[0].ensure_2d(
        gpu::TextureFormat::SFLOAT_16_16_16_16, extent, rw_usage);
    const bool r1 = clouds_hist_tx_[1].ensure_2d(
        gpu::TextureFormat::SFLOAT_16_16_16_16, extent, rw_usage);
    if (r0 || r1 || hist_extent_ != extent || clouds_hist_hash_ != prev_clouds_hist_hash_) {
      clouds_hist_tx_[0].clear(float4(0.0f, 0.0f, 0.0f, -1.0f));
      clouds_hist_tx_[1].clear(float4(0.0f, 0.0f, 0.0f, -1.0f));
      hist_valid_ = false;
      hist_extent_ = extent;
      prev_clouds_hist_hash_ = clouds_hist_hash_;
    }

    if (hist_valid_) {
      data_.config.x |= VE_SHADER_FLAG_HAS_HISTORY;
      data_.config.x &= ~VE_SHADER_FLAG_RESET_CLOUD_HIST;
    }
    else {
      data_.config.x &= ~VE_SHADER_FLAG_HAS_HISTORY;
      data_.config.x |= VE_SHADER_FLAG_RESET_CLOUD_HIST;
    }
    hist_read_ptr_ = clouds_hist_tx_[hist_idx_];
    hist_write_ptr_ = clouds_hist_tx_[hist_idx_ ^ 1];
  }
  else {
    data_.config.x &= ~VE_SHADER_FLAG_HAS_HISTORY;
    data_.config.x |= VE_SHADER_FLAG_RESET_CLOUD_HIST;
    hist_read_ptr_ = dummy_clouds_hist_tx_;
    hist_write_ptr_ = dummy_clouds_hist_tx_;
  }
  data_.config.z = int(frame_counter_++);
  data_.config.w = extent.x;
  data_.screen_time.x = float(extent.y);
  data_.cloud_screen = int4(extent.x, extent.y, half_ext.x, half_ext.y);
  data_.history_persmat = history_persmat_;
  data_.push_update();

  half_dispatch_size_ = int3(math::divide_ceil(half_ext, int2(VISUAL_ENV_GROUP_SIZE)), 1);
  dispatch_size_ = int3(math::divide_ceil(extent, int2(VISUAL_ENV_GROUP_SIZE)), 1);

  GPU_debug_group_begin("VisualEnv Clouds");
  raw_clouds_tx_.acquire_2d(half_ext, gpu::TextureFormat::SFLOAT_16_16_16_16, rw_usage);

  inst_.manager->submit(clouds_pass_, view);
  inst_.manager->submit(clouds_resolve_pass_, view);

  raw_clouds_tx_.release();

  if (clouds_enabled_) {
    hist_idx_ ^= 1;
    history_persmat_ = curr_persmat;
    hist_valid_ = true;
  }
  GPU_debug_group_end();
}

void VisualEnvironment::render_fog(View &view, int2 extent)
{
  if (!fog_enabled_) {
    return;
  }
  data_.config.w = extent.x;
  data_.screen_time.x = float(extent.y);
  data_.push_update();

  dispatch_size_ = int3(math::divide_ceil(extent, int2(VISUAL_ENV_GROUP_SIZE)), 1);

  GPU_debug_group_begin("VisualEnv Fog");
  inst_.manager->submit(fog_pass_, view);
  GPU_debug_group_end();
}

void VisualEnvironment::render_pbr_sky_probe(View &view)
{
  if (!pbr_sky_enabled_) {
    return;
  }
  data_.push_update();
  inst_.manager->submit(pbr_sky_probe_pass_, view);
}

}  // namespace blender::eevee
