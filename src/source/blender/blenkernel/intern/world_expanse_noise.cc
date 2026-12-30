/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * Expanse v1.7.4 8-kernel tileable procedural noise generator (2D & 3D), Image slot resampler,
 * and non-blocking background cache for custom #WorldCloudLayer noise slots.
 */

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <list>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "BLI_index_range.hh"
#include "BLI_math_base.hh"
#include "BLI_math_vector.hh"
#include "BLI_math_vector_types.hh"
#include "BLI_task.hh"

#include "BKE_colortools.hh"
#include "BKE_image.hh"
#include "BKE_world_expanse_clouds.hh"

#include "DNA_color_types.h"
#include "DNA_image_types.h"

#include "IMB_imbuf.hh"
#include "IMB_imbuf_types.hh"

namespace blender {

namespace {

static inline uint32_t wang_hash(uint32_t x)
{
  x = (x ^ 61u) ^ (x >> 16u);
  x *= 9u;
  x ^= x >> 4u;
  x *= 0x27d4eb2du;
  x ^= x >> 15u;
  return x;
}

static inline uint32_t hash_2i(int x, int y, uint32_t seed)
{
  uint32_t h = uint32_t(x) * 374761393u + uint32_t(y) * 668265263u + seed * 1442695041u;
  return wang_hash(h);
}

static inline uint32_t hash_3i(int x, int y, int z, uint32_t seed)
{
  uint32_t h = uint32_t(x) * 374761393u + uint32_t(y) * 668265263u + uint32_t(z) * 2147483647u +
               seed * 1442695041u;
  return wang_hash(h);
}

static inline float u32_to_f01(uint32_t h)
{
  return float(h & 0x00FFFFFFu) * (1.0f / 16777216.0f);
}

static inline float fade5(float t)
{
  return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
}

static inline int wrap_i(int v, int period)
{
  int r = v % period;
  return (r < 0) ? (r + period) : r;
}

static inline float remap_f(float v, float a0, float a1, float b0, float b1)
{
  float denom = a1 - a0;
  if (std::fabs(denom) < 1e-6f) {
    return b0;
  }
  return b0 + ((v - a0) / denom) * (b1 - b0);
}

/* ---------- 2D Tileable Kernels ---------- */

static float value_2d_tileable(float2 p, int px, int py, uint32_t seed)
{
  int x0 = int(std::floor(p.x));
  int y0 = int(std::floor(p.y));
  float tx = fade5(p.x - float(x0));
  float ty = fade5(p.y - float(y0));
  int ix0 = wrap_i(x0, px), ix1 = wrap_i(x0 + 1, px);
  int iy0 = wrap_i(y0, py), iy1 = wrap_i(y0 + 1, py);
  float v00 = u32_to_f01(hash_2i(ix0, iy0, seed));
  float v10 = u32_to_f01(hash_2i(ix1, iy0, seed));
  float v01 = u32_to_f01(hash_2i(ix0, iy1, seed));
  float v11 = u32_to_f01(hash_2i(ix1, iy1, seed));
  float a = v00 + (v10 - v00) * tx;
  float b = v01 + (v11 - v01) * tx;
  return a + (b - a) * ty;
}

static float perlin_2d_tileable(float2 p, int px, int py, uint32_t seed)
{
  int x0 = int(std::floor(p.x));
  int y0 = int(std::floor(p.y));
  float fx = p.x - float(x0);
  float fy = p.y - float(y0);
  float tx = fade5(fx);
  float ty = fade5(fy);
  auto grad = [&](int cx, int cy, float dx, float dy) -> float {
    uint32_t h = hash_2i(wrap_i(cx, px), wrap_i(cy, py), seed);
    float ang = u32_to_f01(h) * (2.0f * float(M_PI));
    return std::cos(ang) * dx + std::sin(ang) * dy;
  };
  float n00 = grad(x0, y0, fx, fy);
  float n10 = grad(x0 + 1, y0, fx - 1.0f, fy);
  float n01 = grad(x0, y0 + 1, fx, fy - 1.0f);
  float n11 = grad(x0 + 1, y0 + 1, fx - 1.0f, fy - 1.0f);
  float nx0 = n00 + (n10 - n00) * tx;
  float nx1 = n01 + (n11 - n01) * tx;
  return std::clamp(0.5f + 0.5f * (nx0 + (nx1 - nx0) * ty), 0.0f, 1.0f);
}

static float worley_2d_tileable(float2 p, int px, int py, uint32_t seed)
{
  int cx = int(std::floor(p.x));
  int cy = int(std::floor(p.y));
  float min_d2 = 1e9f;
  for (int dy = -1; dy <= 1; dy++) {
    for (int dx = -1; dx <= 1; dx++) {
      int wx = wrap_i(cx + dx, px);
      int wy = wrap_i(cy + dy, py);
      uint32_t h = hash_2i(wx, wy, seed);
      float ox = float(cx + dx) + u32_to_f01(h);
      float oy = float(cy + dy) + u32_to_f01(wang_hash(h ^ 0x9E3779B9u));
      float ddx = ox - p.x;
      float ddy = oy - p.y;
      min_d2 = std::min(min_d2, ddx * ddx + ddy * ddy);
    }
  }
  return std::clamp(std::sqrt(min_d2), 0.0f, 1.0f);
}

/* ---------- 3D Tileable Kernels ---------- */

static float value_3d_tileable(float3 p, int px, int py, int pz, uint32_t seed)
{
  int x0 = int(std::floor(p.x));
  int y0 = int(std::floor(p.y));
  int z0 = int(std::floor(p.z));
  float tx = fade5(p.x - float(x0));
  float ty = fade5(p.y - float(y0));
  float tz = fade5(p.z - float(z0));
  int ix0 = wrap_i(x0, px), ix1 = wrap_i(x0 + 1, px);
  int iy0 = wrap_i(y0, py), iy1 = wrap_i(y0 + 1, py);
  int iz0 = wrap_i(z0, pz), iz1 = wrap_i(z0 + 1, pz);
  auto v = [&](int x, int y, int z) { return u32_to_f01(hash_3i(x, y, z, seed)); };
  float c00 = v(ix0, iy0, iz0) + (v(ix1, iy0, iz0) - v(ix0, iy0, iz0)) * tx;
  float c10 = v(ix0, iy1, iz0) + (v(ix1, iy1, iz0) - v(ix0, iy1, iz0)) * tx;
  float c01 = v(ix0, iy0, iz1) + (v(ix1, iy0, iz1) - v(ix0, iy0, iz1)) * tx;
  float c11 = v(ix0, iy1, iz1) + (v(ix1, iy1, iz1) - v(ix0, iy1, iz1)) * tx;
  float c0 = c00 + (c10 - c00) * ty;
  float c1 = c01 + (c11 - c01) * ty;
  return c0 + (c1 - c0) * tz;
}

static float perlin_3d_tileable(float3 p, int px, int py, int pz, uint32_t seed)
{
  int x0 = int(std::floor(p.x));
  int y0 = int(std::floor(p.y));
  int z0 = int(std::floor(p.z));
  float fx = p.x - float(x0);
  float fy = p.y - float(y0);
  float fz = p.z - float(z0);
  float tx = fade5(fx);
  float ty = fade5(fy);
  float tz = fade5(fz);
  static constexpr float kGrads[12][3] = {
      {1, 1, 0},  {-1, 1, 0},  {1, -1, 0}, {-1, -1, 0}, {1, 0, 1},  {-1, 0, 1},
      {1, 0, -1}, {-1, 0, -1}, {0, 1, 1},  {0, -1, 1},  {0, 1, -1}, {0, -1, -1},
  };
  auto grad = [&](int cx, int cy, int cz, float dx, float dy, float dz) -> float {
    uint32_t h = hash_3i(wrap_i(cx, px), wrap_i(cy, py), wrap_i(cz, pz), seed);
    const float *g = kGrads[h % 12u];
    return g[0] * dx + g[1] * dy + g[2] * dz;
  };
  float n000 = grad(x0, y0, z0, fx, fy, fz);
  float n100 = grad(x0 + 1, y0, z0, fx - 1.0f, fy, fz);
  float n010 = grad(x0, y0 + 1, z0, fx, fy - 1.0f, fz);
  float n110 = grad(x0 + 1, y0 + 1, z0, fx - 1.0f, fy - 1.0f, fz);
  float n001 = grad(x0, y0, z0 + 1, fx, fy, fz - 1.0f);
  float n101 = grad(x0 + 1, y0, z0 + 1, fx - 1.0f, fy, fz - 1.0f);
  float n011 = grad(x0, y0 + 1, z0 + 1, fx, fy - 1.0f, fz - 1.0f);
  float n111 = grad(x0 + 1, y0 + 1, z0 + 1, fx - 1.0f, fy - 1.0f, fz - 1.0f);

  float nx00 = n000 + (n100 - n000) * tx;
  float nx10 = n010 + (n110 - n010) * tx;
  float nx01 = n001 + (n101 - n001) * tx;
  float nx11 = n011 + (n111 - n011) * tx;
  float nxy0 = nx00 + (nx10 - nx00) * ty;
  float nxy1 = nx01 + (nx11 - nx01) * ty;
  return std::clamp(0.5f + 0.5f * (nxy0 + (nxy1 - nxy0) * tz), 0.0f, 1.0f);
}

static float worley_3d_tileable(float3 p, int px, int py, int pz, uint32_t seed)
{
  int cx = int(std::floor(p.x));
  int cy = int(std::floor(p.y));
  int cz = int(std::floor(p.z));
  float min_d2 = 1e9f;
  for (int dz = -1; dz <= 1; dz++) {
    for (int dy = -1; dy <= 1; dy++) {
      for (int dx = -1; dx <= 1; dx++) {
        int wx = wrap_i(cx + dx, px);
        int wy = wrap_i(cy + dy, py);
        int wz = wrap_i(cz + dz, pz);
        uint32_t h = hash_3i(wx, wy, wz, seed);
        float ox = float(cx + dx) + u32_to_f01(h);
        float oy = float(cy + dy) + u32_to_f01(wang_hash(h ^ 0x9E3779B9u));
        float oz = float(cz + dz) + u32_to_f01(wang_hash(h ^ 0x85EBCA6Bu));
        float ddx = ox - p.x;
        float ddy = oy - p.y;
        float ddz = oz - p.z;
        min_d2 = std::min(min_d2, ddx * ddx + ddy * ddy + ddz * ddz);
      }
    }
  }
  return std::clamp(std::sqrt(min_d2), 0.0f, 1.0f);
}

struct SlotGenSpec {
  bool is_3d = false;
  int res = 64;
  int slot_idx = 0;
  int noise_type = WO_CLOUD_NT_PERLIN;
  float scale_x = 8.0f;
  float scale_y = 8.0f;
  int octaves = 4;
  float octave_scale = 2.0f;
  float octave_multiplier = 0.5f;
  uint64_t hash = 0;
};

static float eval_fbm_2d(const SlotGenSpec &spec, float2 uv, uint32_t base_seed)
{
  if (spec.noise_type == WO_CLOUD_NT_CONSTANT) {
    return 1.0f;
  }
  const int octs = std::clamp(spec.octaves, 1, 8);
  const float lac = std::clamp(spec.octave_scale, 1.0f, 4.0f);
  const float pers = std::clamp(spec.octave_multiplier, 0.05f, 1.0f);
  float amp = 1.0f;
  float amp_sum = 0.0f;
  float acc = 0.0f;
  float freq = 1.0f;

  for (int o = 0; o < octs; o++) {
    const int px = std::max(1, int(std::round(spec.scale_x * freq)));
    const int py = std::max(1, int(std::round(spec.scale_y * freq)));
    const float2 p(uv.x * float(px), uv.y * float(py));
    const uint32_t s = base_seed + uint32_t(o) * 97u;
    float v = 0.5f;
    switch (spec.noise_type) {
      case WO_CLOUD_NT_VALUE:
        v = value_2d_tileable(p, px, py, s);
        break;
      case WO_CLOUD_NT_PERLIN:
        v = perlin_2d_tileable(p, px, py, s);
        break;
      case WO_CLOUD_NT_WORLEY:
        v = worley_2d_tileable(p, px, py, s);
        break;
      case WO_CLOUD_NT_INVERSE_WORLEY:
        v = 1.0f - worley_2d_tileable(p, px, py, s);
        break;
      case WO_CLOUD_NT_PERLIN_WORLEY: {
        float pn = perlin_2d_tileable(p, px, py, s);
        float iw = 1.0f - worley_2d_tileable(p, px, py, s + 31u);
        v = std::clamp(remap_f(pn, 1.0f - iw, 1.0f, 0.0f, 1.0f), 0.0f, 1.0f);
        break;
      }
      case WO_CLOUD_NT_PERLIN_WORLEY_2: {
        float pn = perlin_2d_tileable(p, px, py, s);
        float iw = 1.0f - worley_2d_tileable(p, px, py, s + 31u);
        v = 0.5f * pn + 0.5f * iw;
        break;
      }
      default:
        v = perlin_2d_tileable(p, px, py, s);
        break;
    }
    acc += v * amp;
    amp_sum += amp;
    amp *= pers;
    freq *= lac;
  }
  return (amp_sum > 1e-6f) ? std::clamp(acc / amp_sum, 0.0f, 1.0f) : 0.5f;
}

static float eval_fbm_3d(const SlotGenSpec &spec, float3 uvw, uint32_t base_seed)
{
  if (spec.noise_type == WO_CLOUD_NT_CONSTANT) {
    return 1.0f;
  }
  const int octs = std::clamp(spec.octaves, 1, 8);
  const float lac = std::clamp(spec.octave_scale, 1.0f, 4.0f);
  const float pers = std::clamp(spec.octave_multiplier, 0.05f, 1.0f);
  const float scale_z = 0.5f * (spec.scale_x + spec.scale_y);
  float amp = 1.0f;
  float amp_sum = 0.0f;
  float acc = 0.0f;
  float freq = 1.0f;

  for (int o = 0; o < octs; o++) {
    const int px = std::max(1, int(std::round(spec.scale_x * freq)));
    const int py = std::max(1, int(std::round(spec.scale_y * freq)));
    const int pz = std::max(1, int(std::round(scale_z * freq)));
    const float3 p(uvw.x * float(px), uvw.y * float(py), uvw.z * float(pz));
    const uint32_t s = base_seed + uint32_t(o) * 97u;
    float v = 0.5f;
    switch (spec.noise_type) {
      case WO_CLOUD_NT_VALUE:
        v = value_3d_tileable(p, px, py, pz, s);
        break;
      case WO_CLOUD_NT_PERLIN:
        v = perlin_3d_tileable(p, px, py, pz, s);
        break;
      case WO_CLOUD_NT_WORLEY:
        v = worley_3d_tileable(p, px, py, pz, s);
        break;
      case WO_CLOUD_NT_INVERSE_WORLEY:
        v = 1.0f - worley_3d_tileable(p, px, py, pz, s);
        break;
      case WO_CLOUD_NT_PERLIN_WORLEY: {
        float pn = perlin_3d_tileable(p, px, py, pz, s);
        float iw = 1.0f - worley_3d_tileable(p, px, py, pz, s + 31u);
        v = std::clamp(remap_f(pn, 1.0f - iw, 1.0f, 0.0f, 1.0f), 0.0f, 1.0f);
        break;
      }
      case WO_CLOUD_NT_PERLIN_WORLEY_2: {
        float pn = perlin_3d_tileable(p, px, py, pz, s);
        float iw = 1.0f - worley_3d_tileable(p, px, py, pz, s + 31u);
        v = 0.5f * pn + 0.5f * iw;
        break;
      }
      default:
        v = perlin_3d_tileable(p, px, py, pz, s);
        break;
    }
    acc += v * amp;
    amp_sum += amp;
    amp *= pers;
    freq *= lac;
  }
  return (amp_sum > 1e-6f) ? std::clamp(acc / amp_sum, 0.0f, 1.0f) : 0.5f;
}

static std::shared_ptr<ExpanseSlotTexture> generate_procedural_slot(const SlotGenSpec &spec)
{
  auto tex = std::make_shared<ExpanseSlotTexture>();
  const bool is_warp_slot = (spec.slot_idx == WO_CLOUD_NOISE_BASE_WARP ||
                             spec.slot_idx == WO_CLOUD_NOISE_DETAIL_WARP);
  const bool is_curl = is_warp_slot || (spec.noise_type == WO_CLOUD_NT_CURL);
  tex->width = spec.res;
  tex->height = spec.res;
  tex->depth = spec.is_3d ? spec.res : 1;
  tex->channels = is_curl ? 4 : 1;
  tex->hash = spec.hash;
  tex->data.resize(size_t(tex->width) * tex->height * tex->depth * tex->channels);

  const uint32_t seed = 1013u + uint32_t(spec.slot_idx) * 7919u;
  const float inv_r = 1.0f / float(spec.res);

  if (!spec.is_3d) {
    /* 2D generation (Coverage or Procedural Plane slots). */
    threading::parallel_for(IndexRange(spec.res), 8, [&](const IndexRange y_range) {
      for (const int y : y_range) {
        const float v = (float(y) + 0.5f) * inv_r;
        for (int x = 0; x < spec.res; x++) {
          const float u = (float(x) + 0.5f) * inv_r;
          const size_t idx = size_t(y) * spec.res + x;
          if (!is_curl) {
            float val = eval_fbm_2d(spec, float2(u, v), seed);
            tex->data[idx] = uint8_t(std::clamp(val * 255.0f + 0.5f, 0.0f, 255.0f));
          }
          else {
            const float eps = inv_r;
            SlotGenSpec s_p = spec;
            if (s_p.noise_type == WO_CLOUD_NT_CURL) {
              s_p.noise_type = WO_CLOUD_NT_PERLIN;
            }
            float px1 = eval_fbm_2d(s_p, float2(u + eps, v), seed);
            float px0 = eval_fbm_2d(s_p, float2(u - eps, v), seed);
            float py1 = eval_fbm_2d(s_p, float2(u, v + eps), seed);
            float py0 = eval_fbm_2d(s_p, float2(u, v - eps), seed);
            float2 c((py1 - py0), -(px1 - px0));
            float len = math::length(c);
            if (len > 1e-6f) {
              c /= len;
            }
            else {
              c = float2(0.0f);
            }
            uint8_t *dst = &tex->data[idx * 4];
            dst[0] = uint8_t(std::clamp((c.x * 0.5f + 0.5f) * 255.0f + 0.5f, 0.0f, 255.0f));
            dst[1] = uint8_t(std::clamp((c.y * 0.5f + 0.5f) * 255.0f + 0.5f, 0.0f, 255.0f));
            dst[2] = 128u;
            dst[3] = 255u;
          }
        }
      }
    });
    return tex;
  }

  /* 3D generation (Base, Structure, Detail, BaseWarp, DetailWarp for Volumetric layers). */
  if (!is_curl) {
    threading::parallel_for(IndexRange(spec.res), 2, [&](const IndexRange z_range) {
      for (const int z : z_range) {
        const float w = (float(z) + 0.5f) * inv_r;
        for (int y = 0; y < spec.res; y++) {
          const float v = (float(y) + 0.5f) * inv_r;
          for (int x = 0; x < spec.res; x++) {
            const float u = (float(x) + 0.5f) * inv_r;
            float val = eval_fbm_3d(spec, float3(u, v, w), seed);
            const size_t idx = (size_t(z) * spec.res + y) * spec.res + x;
            tex->data[idx] = uint8_t(std::clamp(val * 255.0f + 0.5f, 0.0f, 255.0f));
          }
        }
      }
    });
  }
  else {
    /* 3D divergence-free Curl of 3-component Perlin potential, normalized to unit length. */
    SlotGenSpec s_p = spec;
    if (s_p.noise_type == WO_CLOUD_NT_CURL) {
      s_p.noise_type = WO_CLOUD_NT_PERLIN;
      s_p.octaves = std::min(s_p.octaves, 3);
    }
    const size_t total = size_t(spec.res) * spec.res * spec.res;
    std::vector<float> pot_x(total), pot_y(total), pot_z(total);
    threading::parallel_for(IndexRange(spec.res), 2, [&](const IndexRange z_range) {
      for (const int z : z_range) {
        const float w = (float(z) + 0.5f) * inv_r;
        for (int y = 0; y < spec.res; y++) {
          const float v = (float(y) + 0.5f) * inv_r;
          for (int x = 0; x < spec.res; x++) {
            const float u = (float(x) + 0.5f) * inv_r;
            const size_t idx = (size_t(z) * spec.res + y) * spec.res + x;
            pot_x[idx] = eval_fbm_3d(s_p, float3(u, v, w), seed + 17u);
            pot_y[idx] = eval_fbm_3d(s_p, float3(u, v, w), seed + 53u);
            pot_z[idx] = eval_fbm_3d(s_p, float3(u, v, w), seed + 89u);
          }
        }
      }
    });
    const int R = spec.res;
    auto at_idx = [&](int x, int y, int z) -> size_t {
      return (size_t(wrap_i(z, R)) * R + wrap_i(y, R)) * R + wrap_i(x, R);
    };
    threading::parallel_for(IndexRange(R), 2, [&](const IndexRange z_range) {
      for (const int z : z_range) {
        for (int y = 0; y < R; y++) {
          for (int x = 0; x < R; x++) {
            float dPz_dy = pot_z[at_idx(x, y + 1, z)] - pot_z[at_idx(x, y - 1, z)];
            float dPy_dz = pot_y[at_idx(x, y, z + 1)] - pot_y[at_idx(x, y, z - 1)];
            float dPx_dz = pot_x[at_idx(x, y, z + 1)] - pot_x[at_idx(x, y, z - 1)];
            float dPz_dx = pot_z[at_idx(x + 1, y, z)] - pot_z[at_idx(x - 1, y, z)];
            float dPy_dx = pot_y[at_idx(x + 1, y, z)] - pot_y[at_idx(x - 1, y, z)];
            float dPx_dy = pot_x[at_idx(x, y + 1, z)] - pot_x[at_idx(x, y - 1, z)];
            float3 c(dPz_dy - dPy_dz, dPx_dz - dPz_dx, dPy_dx - dPx_dy);
            float len = math::length(c);
            if (len > 1e-6f) {
              c /= len;
            }
            else {
              c = float3(0.0f);
            }
            uint8_t *dst = &tex->data[at_idx(x, y, z) * 4];
            dst[0] = uint8_t(std::clamp((c.x * 0.5f + 0.5f) * 255.0f + 0.5f, 0.0f, 255.0f));
            dst[1] = uint8_t(std::clamp((c.y * 0.5f + 0.5f) * 255.0f + 0.5f, 0.0f, 255.0f));
            dst[2] = uint8_t(std::clamp((c.z * 0.5f + 0.5f) * 255.0f + 0.5f, 0.0f, 255.0f));
            dst[3] = 255u;
          }
        }
      }
    });
  }
  return tex;
}

static inline void hash_combine_u64(uint64_t &h, uint64_t v)
{
  h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
}

static inline uint64_t float_bits_u64(float f)
{
  uint32_t u = 0;
  std::memcpy(&u, &f, sizeof(u));
  return uint64_t(u);
}

static int slot_resolution_for_quality(int quality, bool is_3d, int slot_idx)
{
  const int q = std::clamp(quality, int(WO_CLOUD_QUALITY_POTATO), int(WO_CLOUD_QUALITY_ULTRA));
  if (!is_3d) {
    static constexpr int kRes2D[5] = {128, 256, 512, 1024, 1024};
    return kRes2D[q];
  }
  if (slot_idx == WO_CLOUD_NOISE_BASE) {
    static constexpr int kResBase3D[5] = {32, 48, 64, 96, 128};
    return kResBase3D[q];
  }
  static constexpr int kResDetail3D[5] = {32, 32, 48, 64, 64};
  return kResDetail3D[q];
}

static std::shared_ptr<ExpanseSlotTexture> resample_image_slot(Image *image,
                                                               bool is_3d,
                                                               int target_res,
                                                               bool is_curl,
                                                               uint64_t &r_img_hash)
{
  r_img_hash = 0;
  if (image == nullptr) {
    return nullptr;
  }
  void *lock = nullptr;
  ImBuf *ibuf = BKE_image_acquire_ibuf(image, nullptr, &lock);
  if (ibuf == nullptr || ibuf->x <= 0 || ibuf->y <= 0) {
    BKE_image_release_ibuf(image, ibuf, lock);
    return nullptr;
  }

  const int sw = ibuf->x;
  const int sh = ibuf->y;
  const float *fdata = ibuf->float_data();
  const uint8_t *bdata = ibuf->byte_data();
  const int ch = std::max(ibuf->channels, 1);

  uint64_t ih = uint64_t(uintptr_t(image));
  hash_combine_u64(ih, uint64_t(sw));
  hash_combine_u64(ih, uint64_t(sh));
  hash_combine_u64(ih, uint64_t(target_res));
  hash_combine_u64(ih, uint64_t(is_3d ? 1 : 0));
  hash_combine_u64(ih, uint64_t(is_curl ? 2 : 0));
  /* Sample 8 pixels to detect painted/reloaded image pixel edits. */
  for (int i = 0; i < 8; i++) {
    int px = (i * 37) % sw;
    int py = (i * 53) % sh;
    size_t off = (size_t(py) * sw + px) * ch;
    if (fdata) {
      hash_combine_u64(ih, float_bits_u64(fdata[off]));
    }
    else if (bdata) {
      hash_combine_u64(ih, uint64_t(bdata[off]));
    }
  }
  r_img_hash = ih;

  auto tex = std::make_shared<ExpanseSlotTexture>();
  const int res = std::min(target_res, is_3d ? 64 : 1024);
  tex->width = res;
  tex->height = res;
  tex->depth = is_3d ? res : 1;
  tex->channels = is_curl ? 4 : 1;
  tex->hash = ih;
  tex->data.resize(size_t(tex->width) * tex->height * tex->depth * tex->channels);

  auto sample_src = [&](float u, float v) -> float4 {
    float fx = (u - std::floor(u)) * float(sw) - 0.5f;
    float fy = (v - std::floor(v)) * float(sh) - 0.5f;
    int x0 = int(std::floor(fx));
    int y0 = int(std::floor(fy));
    float tx = fx - float(x0);
    float ty = fy - float(y0);
    int ix0 = wrap_i(x0, sw), ix1 = wrap_i(x0 + 1, sw);
    int iy0 = wrap_i(y0, sh), iy1 = wrap_i(y0 + 1, sh);
    auto read_px = [&](int x, int y) -> float4 {
      size_t off = (size_t(y) * sw + x) * ch;
      if (fdata) {
        float r = fdata[off];
        float g = (ch > 1) ? fdata[off + 1] : r;
        float b = (ch > 2) ? fdata[off + 2] : r;
        float a = (ch > 3) ? fdata[off + 3] : 1.0f;
        return float4(r, g, b, a);
      }
      if (bdata) {
        constexpr float s = 1.0f / 255.0f;
        float r = bdata[off] * s;
        float g = (ch > 1) ? bdata[off + 1] * s : r;
        float b = (ch > 2) ? bdata[off + 2] * s : r;
        float a = (ch > 3) ? bdata[off + 3] * s : 1.0f;
        return float4(r, g, b, a);
      }
      return float4(1.0f);
    };
    float4 c00 = read_px(ix0, iy0);
    float4 c10 = read_px(ix1, iy0);
    float4 c01 = read_px(ix0, iy1);
    float4 c11 = read_px(ix1, iy1);
    float4 a = c00 + (c10 - c00) * tx;
    float4 b = c01 + (c11 - c01) * tx;
    return a + (b - a) * ty;
  };

  const float inv_r = 1.0f / float(res);
  for (int y = 0; y < res; y++) {
    const float v = (float(y) + 0.5f) * inv_r;
    for (int x = 0; x < res; x++) {
      const float u = (float(x) + 0.5f) * inv_r;
      const float4 c = sample_src(u, v);
      const size_t xy = size_t(y) * res + x;
      if (!is_curl) {
        const float lum = std::clamp(0.299f * c.x + 0.587f * c.y + 0.114f * c.z, 0.0f, 1.0f);
        const uint8_t b = uint8_t(lum * 255.0f + 0.5f);
        if (!is_3d) {
          tex->data[xy] = b;
        }
        else {
          for (int z = 0; z < res; z++) {
            tex->data[(size_t(z) * res + y) * res + x] = b;
          }
        }
      }
      else {
        const uint8_t r8 = uint8_t(std::clamp(c.x * 255.0f + 0.5f, 0.0f, 255.0f));
        const uint8_t g8 = uint8_t(std::clamp(c.y * 255.0f + 0.5f, 0.0f, 255.0f));
        const uint8_t b8 = uint8_t(std::clamp(c.z * 255.0f + 0.5f, 0.0f, 255.0f));
        if (!is_3d) {
          uint8_t *dst = &tex->data[xy * 4];
          dst[0] = r8;
          dst[1] = g8;
          dst[2] = b8;
          dst[3] = 255u;
        }
        else {
          for (int z = 0; z < res; z++) {
            uint8_t *dst = &tex->data[((size_t(z) * res + y) * res + x) * 4];
            dst[0] = r8;
            dst[1] = g8;
            dst[2] = b8;
            dst[3] = 255u;
          }
        }
      }
    }
  }

  BKE_image_release_ibuf(image, ibuf, lock);
  return tex;
}

/* Global thread-safe cache keyed by procedural hash (dedups identical slots across layers) plus
 * per-(runtime_uid, slot_idx) last-ready fallback for non-blocking background updates. */
struct NoiseCacheManager {
  std::mutex mtx;
  std::unordered_map<uint64_t, std::shared_ptr<const ExpanseSlotTexture>> by_hash;
  std::list<uint64_t> lru;
  std::unordered_map<uint64_t, std::shared_ptr<const ExpanseSlotTexture>> last_by_slot_key;
  std::unordered_set<uint64_t> in_flight;
  std::atomic<uint64_t> completed_gen{1};
  std::atomic<bool> shutting_down{false};

  static constexpr size_t kMaxCachedEntries = 64;

  void insert_locked(uint64_t h,
                     uint64_t slot_key,
                     const std::shared_ptr<const ExpanseSlotTexture> &tex)
  {
    by_hash[h] = tex;
    lru.remove(h);
    lru.push_front(h);
    while (by_hash.size() > kMaxCachedEntries && !lru.empty()) {
      uint64_t old_h = lru.back();
      lru.pop_back();
      by_hash.erase(old_h);
    }
    if (slot_key != 0) {
      last_by_slot_key[slot_key] = tex;
    }
  }
};

struct NoiseCacheHolder {
  std::shared_ptr<NoiseCacheManager> mgr = std::make_shared<NoiseCacheManager>();
  ~NoiseCacheHolder()
  {
    if (mgr) {
      mgr->shutting_down.store(true, std::memory_order_release);
    }
  }
};

static std::shared_ptr<NoiseCacheManager> noise_cache_get_shared()
{
  static NoiseCacheHolder holder;
  return holder.mgr;
}

static std::shared_ptr<const ExpanseSlotTexture> make_fallback_canonical_slot(bool is_3d,
                                                                              int slot_idx)
{
  const ExpanseCloudNoiseSet &ns = BKE_world_expanse_clouds_noise_get();
  auto tex = std::make_shared<ExpanseSlotTexture>();
  tex->hash = 0xCAFE0000ULL | (uint64_t(is_3d ? 1 : 0) << 8) | uint64_t(slot_idx);
  const bool is_warp = (slot_idx == WO_CLOUD_NOISE_BASE_WARP ||
                        slot_idx == WO_CLOUD_NOISE_DETAIL_WARP);
  if (!is_3d) {
    tex->width = EXPANSE_COV_2D_RES;
    tex->height = EXPANSE_COV_2D_RES;
    tex->depth = 1;
    tex->channels = is_warp ? 4 : 1;
    if (!is_warp) {
      tex->data = ns.cov_2d;
    }
    else {
      tex->width = EXPANSE_WARP_3D_RES;
      tex->height = EXPANSE_WARP_3D_RES;
      tex->data.resize(size_t(EXPANSE_WARP_3D_RES) * EXPANSE_WARP_3D_RES * 4);
      for (size_t i = 0; i < size_t(EXPANSE_WARP_3D_RES) * EXPANSE_WARP_3D_RES; i++) {
        tex->data[i * 4 + 0] = uint8_t(int(ns.warp_3d[i * 4 + 0]) + 128);
        tex->data[i * 4 + 1] = uint8_t(int(ns.warp_3d[i * 4 + 1]) + 128);
        tex->data[i * 4 + 2] = 128u;
        tex->data[i * 4 + 3] = 255u;
      }
    }
    return tex;
  }
  if (is_warp) {
    tex->width = tex->height = tex->depth = EXPANSE_WARP_3D_RES;
    tex->channels = 4;
    tex->data.resize(ns.warp_3d.size());
    for (size_t i = 0; i < ns.warp_3d.size(); i++) {
      tex->data[i] = uint8_t(std::clamp(int(ns.warp_3d[i]) + 128, 0, 255));
    }
  }
  else if (slot_idx == WO_CLOUD_NOISE_BASE) {
    tex->width = tex->height = tex->depth = EXPANSE_BASE_3D_RES;
    tex->channels = 1;
    tex->data = ns.base_3d;
  }
  else if (slot_idx == WO_CLOUD_NOISE_STRUCTURE) {
    tex->width = tex->height = tex->depth = EXPANSE_STRUCT_3D_RES;
    tex->channels = 1;
    tex->data = ns.struct_3d;
  }
  else {
    tex->width = tex->height = tex->depth = EXPANSE_DETAIL_3D_RES;
    tex->channels = 1;
    tex->data = ns.detail_3d;
  }
  return tex;
}

}  // namespace

uint64_t BKE_world_expanse_noise_completed_generation()
{
  return noise_cache_get_shared()->completed_gen.load(std::memory_order_acquire);
}

void BKE_world_expanse_layer_textures_acquire(const WorldCloudLayer &layer,
                                              bool allow_async,
                                              ExpanseLayerTextures &r_out)
{
  r_out.any_pending_async = false;
  r_out.plane_tex.reset();

  const bool layer_is_3d = (layer.type == WO_CLOUD_LAYER_PROC_VOLUME ||
                            layer.type == WO_CLOUD_LAYER_CREATIVE_VOLUME);
  std::shared_ptr<NoiseCacheManager> mgr_ptr = noise_cache_get_shared();
  NoiseCacheManager &mgr = *mgr_ptr;

  /* Texture Cloud Plane: resample plane_texture directly (synchronously on caller thread). */
  if (layer.type == WO_CLOUD_LAYER_TEX_PLANE) {
    const int res = slot_resolution_for_quality(layer.quality, false, WO_CLOUD_NOISE_BASE);
    uint64_t img_h = 0;
    auto img_tex = resample_image_slot(layer.plane_texture, false, res, false, img_h);
    if (img_tex) {
      r_out.plane_tex = img_tex;
    }
    else {
      /* Fallback to canonical 2D coverage if user hasn't picked an Image yet. */
      r_out.plane_tex = make_fallback_canonical_slot(false, WO_CLOUD_NOISE_COVERAGE);
    }
    for (int i = 0; i < WO_CLOUD_NOISE_SLOT_COUNT; i++) {
      r_out.slots[i] = r_out.plane_tex;
    }
    return;
  }

  for (int i = 0; i < WO_CLOUD_NOISE_SLOT_COUNT; i++) {
    const WorldCloudNoiseSlot &slot = layer.noise_slots[i];
    const bool slot_is_3d = layer_is_3d && (i != WO_CLOUD_NOISE_COVERAGE);
    const bool is_warp = (i == WO_CLOUD_NOISE_BASE_WARP || i == WO_CLOUD_NOISE_DETAIL_WARP);
    const bool is_curl = is_warp || (slot.noise_type == WO_CLOUD_NT_CURL);
    const int res = slot_resolution_for_quality(layer.quality, slot_is_3d, i);
    const uint64_t slot_key = (layer.runtime_uid << 4) | uint64_t(i);

    if (slot.source == WO_CLOUD_NSRC_IMAGE && slot.image != nullptr) {
      uint64_t img_h = 0;
      auto img_tex = resample_image_slot(slot.image, slot_is_3d, res, is_curl, img_h);
      if (img_tex) {
        r_out.slots[i] = img_tex;
        continue;
      }
    }

    SlotGenSpec spec;
    spec.is_3d = slot_is_3d;
    spec.res = res;
    spec.slot_idx = i;
    spec.noise_type = slot.noise_type;
    spec.scale_x = std::clamp(slot.scale[0], 1.0f, 128.0f);
    spec.scale_y = std::clamp(slot.scale[1], 1.0f, 128.0f);
    spec.octaves = std::clamp(slot.octaves, 1, 8);
    spec.octave_scale = std::clamp(slot.octave_scale, 1.0f, 4.0f);
    spec.octave_multiplier = std::clamp(slot.octave_multiplier, 0.05f, 1.0f);

    uint64_t h = 0xB4A7C31199F02135ULL;
    hash_combine_u64(h, uint64_t(spec.is_3d ? 1 : 0));
    hash_combine_u64(h, uint64_t(spec.res));
    hash_combine_u64(h, uint64_t(spec.slot_idx));
    hash_combine_u64(h, uint64_t(spec.noise_type));
    hash_combine_u64(h, float_bits_u64(spec.scale_x));
    hash_combine_u64(h, float_bits_u64(spec.scale_y));
    hash_combine_u64(h, uint64_t(spec.octaves));
    hash_combine_u64(h, float_bits_u64(spec.octave_scale));
    hash_combine_u64(h, float_bits_u64(spec.octave_multiplier));
    spec.hash = h;

    std::shared_ptr<const ExpanseSlotTexture> found;
    std::shared_ptr<const ExpanseSlotTexture> fallback;
    bool need_spawn = false;

    {
      std::lock_guard<std::mutex> lock(mgr.mtx);
      auto it = mgr.by_hash.find(h);
      if (it != mgr.by_hash.end()) {
        found = it->second;
        if (slot_key != 0) {
          mgr.last_by_slot_key[slot_key] = found;
        }
      }
      else if (allow_async) {
        auto fb_it = mgr.last_by_slot_key.find(slot_key);
        if (fb_it != mgr.last_by_slot_key.end() && fb_it->second->depth == (slot_is_3d ? fb_it->second->width : 1) &&
            fb_it->second->channels == (is_curl ? 4 : 1))
        {
          fallback = fb_it->second;
        }
        if (!mgr.shutting_down.load(std::memory_order_acquire) &&
            mgr.in_flight.find(h) == mgr.in_flight.end())
        {
          mgr.in_flight.insert(h);
          need_spawn = true;
        }
      }
    }

    if (found) {
      r_out.slots[i] = found;
      continue;
    }

    if (allow_async) {
      if (need_spawn) {
        std::thread([mgr_ptr, spec, slot_key]() {
          if (mgr_ptr->shutting_down.load(std::memory_order_acquire)) {
            return;
          }
          auto built = generate_procedural_slot(spec);
          if (mgr_ptr->shutting_down.load(std::memory_order_acquire)) {
            return;
          }
          {
            std::lock_guard<std::mutex> lock(mgr_ptr->mtx);
            if (!mgr_ptr->shutting_down.load(std::memory_order_acquire)) {
              mgr_ptr->insert_locked(spec.hash, slot_key, built);
            }
            mgr_ptr->in_flight.erase(spec.hash);
          }
          mgr_ptr->completed_gen.fetch_add(1, std::memory_order_release);
        }).detach();
      }
      r_out.slots[i] = fallback ? fallback : make_fallback_canonical_slot(slot_is_3d, i);
      r_out.any_pending_async = true;
    }
    else {
      /* Synchronous generation for F12 & Cycles parity. */
      auto built = generate_procedural_slot(spec);
      {
        std::lock_guard<std::mutex> lock(mgr.mtx);
        mgr.insert_locked(spec.hash, slot_key, built);
      }
      r_out.slots[i] = built;
    }
  }
}

void BKE_world_cloud_layer_build_height_lut(const WorldCloudLayer &layer, float r_lut_rg[32])
{
  for (int i = 0; i < EXPANSE_HEIGHT_LUT_RES; i++) {
    const float h = float(i) / float(EXPANSE_HEIGHT_LUT_RES - 1);
    float d = 1.0f;
    float c = 1.0f;
    if (layer.density_curve != nullptr) {
      BKE_curvemapping_init(layer.density_curve);
      d = std::clamp(BKE_curvemapping_evaluateF(layer.density_curve, 0, h), 0.0f, 1.0f);
    }
    else {
      d = std::clamp(std::sin(h * float(M_PI)), 0.0f, 1.0f);
    }
    if (layer.coverage_curve != nullptr) {
      BKE_curvemapping_init(layer.coverage_curve);
      c = std::clamp(BKE_curvemapping_evaluateF(layer.coverage_curve, 0, h), 0.0f, 1.0f);
    }
    else {
      c = std::clamp(1.0f - 0.6f * h, 0.0f, 1.0f);
    }
    r_lut_rg[i * 2 + 0] = d;
    r_lut_rg[i * 2 + 1] = c;
  }
}

}  // namespace blender
