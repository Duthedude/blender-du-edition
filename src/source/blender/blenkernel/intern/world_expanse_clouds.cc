/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * Shared Expanse v1.7.4 HDRP Volumetric Clouds procedural noise synthesis,
 * parametric 16-pt Height LUT builder, and multi-threaded CPU raymarcher for Cycles.
 */

#include "BKE_world_expanse_clouds.hh"
#include "BKE_world_pbs_sun_tint.hh"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

#include "BLI_listbase.hh"
#include "BLI_math_base.hh"
#include "BLI_math_vector.hh"
#include "BLI_task.hh"

namespace blender {

namespace {

/* -------------------------------------------------------------------- */
/* Deterministic Tileable Hash, Gradient Perlin, Worley & Curl Noise    */
/* -------------------------------------------------------------------- */

static inline uint32_t pcg_hash(uint32_t v)
{
  uint32_t state = v * 747796405u + 2891336453u;
  uint32_t word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
  return (word >> 22u) ^ word;
}

static inline uint32_t hash3i(int x, int y, int z, uint32_t seed)
{
  uint32_t h = uint32_t(x) * 374761393u + uint32_t(y) * 668265263u + uint32_t(z) * 2147483647u +
               seed * 1274126177u;
  return pcg_hash(h);
}

static inline float hash_to_unorm(uint32_t h)
{
  return float(h & 0x00FFFFFFu) * (1.0f / 16777216.0f);
}

static inline float3 hash3_unorm(int x, int y, int z, uint32_t seed)
{
  uint32_t h0 = hash3i(x, y, z, seed);
  uint32_t h1 = pcg_hash(h0 ^ 0x9E3779B9u);
  uint32_t h2 = pcg_hash(h1 ^ 0x85EBCA6Bu);
  return float3(hash_to_unorm(h0), hash_to_unorm(h1), hash_to_unorm(h2));
}

static inline float3 grad3(int x, int y, int z, uint32_t seed)
{
  /* 12-edge Perlin gradient lookup for crisp isotropic tileable Perlin noise. */
  static constexpr float kGrad[16][3] = {
      {1, 1, 0},  {-1, 1, 0}, {1, -1, 0}, {-1, -1, 0}, {1, 0, 1},  {-1, 0, 1},
      {1, 0, -1}, {-1, 0, -1}, {0, 1, 1},  {0, -1, 1},  {0, 1, -1}, {0, -1, -1},
      {1, 1, 0},  {0, -1, 1}, {-1, 1, 0}, {0, -1, -1},
  };
  uint32_t idx = hash3i(x, y, z, seed) & 15u;
  return float3(kGrad[idx][0], kGrad[idx][1], kGrad[idx][2]);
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

static float tileable_perlin_3d(float3 p, int period, uint32_t seed)
{
  float3 sp = p * float(period);
  int x0 = int(std::floor(sp.x));
  int y0 = int(std::floor(sp.y));
  int z0 = int(std::floor(sp.z));
  float fx = sp.x - float(x0);
  float fy = sp.y - float(y0);
  float fz = sp.z - float(z0);

  float u = fade5(fx);
  float v = fade5(fy);
  float w = fade5(fz);

  int xi0 = wrap_i(x0, period);
  int yi0 = wrap_i(y0, period);
  int zi0 = wrap_i(z0, period);
  int xi1 = (xi0 + 1 == period) ? 0 : (xi0 + 1);
  int yi1 = (yi0 + 1 == period) ? 0 : (yi0 + 1);
  int zi1 = (zi0 + 1 == period) ? 0 : (zi0 + 1);

  auto n_corner = [&](int gx, int gy, int gz, float dx, float dy, float dz) -> float {
    float3 g = grad3(gx, gy, gz, seed);
    return g.x * dx + g.y * dy + g.z * dz;
  };

  float c000 = n_corner(xi0, yi0, zi0, fx, fy, fz);
  float c100 = n_corner(xi1, yi0, zi0, fx - 1.0f, fy, fz);
  float c010 = n_corner(xi0, yi1, zi0, fx, fy - 1.0f, fz);
  float c110 = n_corner(xi1, yi1, zi0, fx - 1.0f, fy - 1.0f, fz);
  float c001 = n_corner(xi0, yi0, zi1, fx, fy, fz - 1.0f);
  float c101 = n_corner(xi1, yi0, zi1, fx - 1.0f, fy, fz - 1.0f);
  float c011 = n_corner(xi0, yi1, zi1, fx, fy - 1.0f, fz - 1.0f);
  float c111 = n_corner(xi1, yi1, zi1, fx - 1.0f, fy - 1.0f, fz - 1.0f);

  float x00 = c000 + u * (c100 - c000);
  float x10 = c010 + u * (c110 - c010);
  float x01 = c001 + u * (c101 - c001);
  float x11 = c011 + u * (c111 - c011);
  float y0v = x00 + v * (x10 - x00);
  float y1v = x01 + v * (x11 - x01);
  float res = y0v + w * (y1v - y0v);
  return std::clamp(res * 0.72f + 0.5f, 0.0f, 1.0f);
}

static float tileable_worley_3d(float3 p, int period, uint32_t seed)
{
  float3 sp = p * float(period);
  int cx = int(std::floor(sp.x));
  int cy = int(std::floor(sp.y));
  int cz = int(std::floor(sp.z));
  float3 f(sp.x - float(cx), sp.y - float(cy), sp.z - float(cz));

  float min_d2 = 1e9f;
  for (int dz = -1; dz <= 1; dz++) {
    int wz = wrap_i(cz + dz, period);
    for (int dy = -1; dy <= 1; dy++) {
      int wy = wrap_i(cy + dy, period);
      for (int dx = -1; dx <= 1; dx++) {
        int wx = wrap_i(cx + dx, period);
        float3 jitter = hash3_unorm(wx, wy, wz, seed);
        float3 diff = float3(float(dx), float(dy), float(dz)) + jitter - f;
        float d2 = math::dot(diff, diff);
        if (d2 < min_d2) {
          min_d2 = d2;
        }
      }
    }
  }
  return std::clamp(std::sqrt(min_d2), 0.0f, 1.0f);
}

static float tileable_worley_2d(float2 p, int period, uint32_t seed)
{
  float2 sp = p * float(period);
  int cx = int(std::floor(sp.x));
  int cy = int(std::floor(sp.y));
  float2 f(sp.x - float(cx), sp.y - float(cy));

  float min_d2 = 1e9f;
  for (int dy = -1; dy <= 1; dy++) {
    int wy = wrap_i(cy + dy, period);
    for (int dx = -1; dx <= 1; dx++) {
      int wx = wrap_i(cx + dx, period);
      float3 jitter = hash3_unorm(wx, wy, 0, seed);
      float2 diff = float2(float(dx) + jitter.x, float(dy) + jitter.y) - f;
      float d2 = diff.x * diff.x + diff.y * diff.y;
      if (d2 < min_d2) {
        min_d2 = d2;
      }
    }
  }
  return std::clamp(std::sqrt(min_d2), 0.0f, 1.0f);
}

static float tileable_perlin_2d(float2 p, int period, uint32_t seed)
{
  return tileable_perlin_3d(float3(p.x, p.y, 0.25f), period, seed);
}

static inline float remap_f(float v, float in_min, float in_max, float out_min, float out_max)
{
  float denom = in_max - in_min;
  if (std::fabs(denom) < 1e-6f) {
    return out_min;
  }
  return out_min + ((v - in_min) / denom) * (out_max - out_min);
}

static float fbm_perlin_3d(float3 p, int base_period, int octaves, uint32_t seed)
{
  float sum = 0.0f;
  float amp = 0.5f;
  float norm = 0.0f;
  int per = base_period;
  for (int o = 0; o < octaves; o++) {
    sum += amp * tileable_perlin_3d(p, per, seed + uint32_t(o) * 97u);
    norm += amp;
    amp *= 0.5f;
    per *= 2;
  }
  return sum / std::max(norm, 1e-6f);
}

static float fbm_worley_3d(float3 p, int base_period, int octaves, uint32_t seed, bool invert)
{
  float sum = 0.0f;
  float amp = 0.5f;
  float norm = 0.0f;
  int per = base_period;
  for (int o = 0; o < octaves; o++) {
    float w = tileable_worley_3d(p, per, seed + uint32_t(o) * 131u);
    sum += amp * (invert ? (1.0f - w) : w);
    norm += amp;
    amp *= 0.5f;
    per *= 2;
  }
  return sum / std::max(norm, 1e-6f);
}

static inline uint8_t to_unorm8(float v)
{
  return uint8_t(std::clamp(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f), 0L, 255L));
}

static inline int8_t to_snorm8(float v)
{
  return int8_t(std::clamp(std::lround(std::clamp(v, -1.0f, 1.0f) * 127.0f), -127L, 127L));
}

/* Generate all 6 canonical Expanse procedural noise volumes once in parallel. */
static void generate_noise_set(ExpanseCloudNoiseSet &out)
{
  /* 1. Coverage 2D (512x512 R8): Expanse InverseWorley + Perlin blend for rich cumulus decks. */
  out.cov_2d.resize(size_t(EXPANSE_COV_2D_RES) * EXPANSE_COV_2D_RES);
  threading::parallel_for(IndexRange(EXPANSE_COV_2D_RES), 16, [&](const IndexRange y_range) {
    const float inv_res = 1.0f / float(EXPANSE_COV_2D_RES);
    for (const int y : y_range) {
      for (int x = 0; x < EXPANSE_COV_2D_RES; x++) {
        float2 uv((float(x) + 0.5f) * inv_res, (float(y) + 0.5f) * inv_res);
        float iw = 0.0f;
        float amp = 0.55f;
        float norm = 0.0f;
        int per = 4;
        for (int o = 0; o < 4; o++) {
          iw += amp * (1.0f - tileable_worley_2d(uv, per, 11u + uint32_t(o) * 37u));
          norm += amp;
          amp *= 0.48f;
          per *= 2;
        }
        iw /= norm;
        float pl = 0.65f * tileable_perlin_2d(uv, 4, 211u) +
                   0.35f * tileable_perlin_2d(uv, 8, 313u);
        float cov = std::clamp(remap_f(iw * 0.70f + pl * 0.30f, 0.12f, 0.90f, 0.0f, 1.0f),
                               0.0f,
                               1.0f);
        out.cov_2d[size_t(y) * EXPANSE_COV_2D_RES + x] = to_unorm8(cov);
      }
    }
  });

  /* 2. Base 3D (128^3 R8): Expanse Perlin-Worley FBM (billowy cumulus main body). */
  out.base_3d.resize(size_t(EXPANSE_BASE_3D_RES) * EXPANSE_BASE_3D_RES * EXPANSE_BASE_3D_RES);
  threading::parallel_for(IndexRange(EXPANSE_BASE_3D_RES), 4, [&](const IndexRange z_range) {
    const float inv_res = 1.0f / float(EXPANSE_BASE_3D_RES);
    for (const int z : z_range) {
      for (int y = 0; y < EXPANSE_BASE_3D_RES; y++) {
        for (int x = 0; x < EXPANSE_BASE_3D_RES; x++) {
          float3 uvw((float(x) + 0.5f) * inv_res,
                     (float(y) + 0.5f) * inv_res,
                     (float(z) + 0.5f) * inv_res);
          float perlin = fbm_perlin_3d(uvw, 4, 4, 101u);
          float worley_inv = fbm_worley_3d(uvw, 4, 3, 223u, true);
          /* Expanse PerlinWorley remap: billowy bright cores with soft Perlin contours. */
          float pw = std::clamp(remap_f(perlin, 1.0f - worley_inv, 1.0f, 0.0f, 1.0f), 0.0f, 1.0f);
          float val = std::clamp(pw * 0.65f + worley_inv * 0.35f, 0.0f, 1.0f);
          size_t idx = (size_t(z) * EXPANSE_BASE_3D_RES + y) * EXPANSE_BASE_3D_RES + x;
          out.base_3d[idx] = to_unorm8(val);
        }
      }
    }
  });

  /* 3. Structure 3D (64^3 R8): Worley FBM (mid-scale cloud cauliflower erosion). */
  out.struct_3d.resize(size_t(EXPANSE_STRUCT_3D_RES) * EXPANSE_STRUCT_3D_RES *
                       EXPANSE_STRUCT_3D_RES);
  threading::parallel_for(IndexRange(EXPANSE_STRUCT_3D_RES), 4, [&](const IndexRange z_range) {
    const float inv_res = 1.0f / float(EXPANSE_STRUCT_3D_RES);
    for (const int z : z_range) {
      for (int y = 0; y < EXPANSE_STRUCT_3D_RES; y++) {
        for (int x = 0; x < EXPANSE_STRUCT_3D_RES; x++) {
          float3 uvw((float(x) + 0.5f) * inv_res,
                     (float(y) + 0.5f) * inv_res,
                     (float(z) + 0.5f) * inv_res);
          float w = fbm_worley_3d(uvw, 4, 3, 409u, false);
          float p = fbm_perlin_3d(uvw, 4, 2, 503u);
          float v = std::clamp(w * 0.78f + p * 0.22f, 0.0f, 1.0f);
          size_t idx = (size_t(z) * EXPANSE_STRUCT_3D_RES + y) * EXPANSE_STRUCT_3D_RES + x;
          out.struct_3d[idx] = to_unorm8(v);
        }
      }
    }
  });

  /* 4. Detail 3D (64^3 R8): InverseWorley FBM (crisp fine-edge wisps). */
  out.detail_3d.resize(size_t(EXPANSE_DETAIL_3D_RES) * EXPANSE_DETAIL_3D_RES *
                       EXPANSE_DETAIL_3D_RES);
  threading::parallel_for(IndexRange(EXPANSE_DETAIL_3D_RES), 4, [&](const IndexRange z_range) {
    const float inv_res = 1.0f / float(EXPANSE_DETAIL_3D_RES);
    for (const int z : z_range) {
      for (int y = 0; y < EXPANSE_DETAIL_3D_RES; y++) {
        for (int x = 0; x < EXPANSE_DETAIL_3D_RES; x++) {
          float3 uvw((float(x) + 0.5f) * inv_res,
                     (float(y) + 0.5f) * inv_res,
                     (float(z) + 0.5f) * inv_res);
          float iw = fbm_worley_3d(uvw, 6, 3, 619u, true);
          size_t idx = (size_t(z) * EXPANSE_DETAIL_3D_RES + y) * EXPANSE_DETAIL_3D_RES + x;
          out.detail_3d[idx] = to_unorm8(iw);
        }
      }
    }
  });

  /* 5. Curl Warp 3D (64^3 RGBA8_SNORM): Bug #14 fix — divergence-free curl of 3-channel scalar
   * potential, normalized cleanly before SNORM quantization (no clipping, no 144x bloat). */
  const int w_res = EXPANSE_WARP_3D_RES;
  std::vector<float3> pot(size_t(w_res) * w_res * w_res);
  threading::parallel_for(IndexRange(w_res), 4, [&](const IndexRange z_range) {
    const float inv_res = 1.0f / float(w_res);
    for (const int z : z_range) {
      for (int y = 0; y < w_res; y++) {
        for (int x = 0; x < w_res; x++) {
          float3 uvw((float(x) + 0.5f) * inv_res,
                     (float(y) + 0.5f) * inv_res,
                     (float(z) + 0.5f) * inv_res);
          size_t idx = (size_t(z) * w_res + y) * w_res + x;
          pot[idx] = float3(fbm_perlin_3d(uvw, 4, 2, 701u),
                            fbm_perlin_3d(uvw, 4, 2, 809u),
                            fbm_perlin_3d(uvw, 4, 2, 919u));
        }
      }
    }
  });
  out.warp_3d.resize(size_t(w_res) * w_res * w_res * 4);
  threading::parallel_for(IndexRange(w_res), 4, [&](const IndexRange z_range) {
    auto at = [&](int x, int y, int z) -> float3 {
      int wx = (x + w_res) % w_res;
      int wy = (y + w_res) % w_res;
      int wz = (z + w_res) % w_res;
      return pot[(size_t(wz) * w_res + wy) * w_res + wx];
    };
    for (const int z : z_range) {
      for (int y = 0; y < w_res; y++) {
        for (int x = 0; x < w_res; x++) {
          float3 dx = at(x + 1, y, z) - at(x - 1, y, z);
          float3 dy = at(x, y + 1, z) - at(x, y - 1, z);
          float3 dz = at(x, y, z + 1) - at(x, y, z - 1);
          float3 curl(dy.z - dz.y, dz.x - dx.z, dx.y - dy.x);
          float len = math::length(curl);
          /* Smooth soft-normalization preserving relative magnitude while preventing SNORM clip. */
          float3 n_curl = (len > 1e-6f) ? (curl / (len + 0.08f)) : float3(0.0f);
          size_t base = ((size_t(z) * w_res + y) * w_res + x) * 4;
          out.warp_3d[base + 0] = to_snorm8(n_curl.x);
          out.warp_3d[base + 1] = to_snorm8(n_curl.y);
          out.warp_3d[base + 2] = to_snorm8(n_curl.z);
          out.warp_3d[base + 3] = 0;
        }
      }
    }
  });

  /* 6. Procedural Spatiotemporal Blue Noise (128x128x64 R8_UNORM):
   * Spatial high-pass blue noise (via multi-scale toroidal void-filter) combined with
   * golden-ratio low-discrepancy temporal offset across 64 slices. Clean-room, zero external
   * binaries, uniform [0..1] histogram per pixel over time. */
  const int sx = EXPANSE_STBN_XY_RES;
  const int sz = EXPANSE_STBN_Z_RES;
  std::vector<float> base_bn(size_t(sx) * sx);
  {
    /* Build 128x128 toroidal high-pass rank-equalized spatial blue noise via iterative
     * Gaussian-filtered residual ranking (4 passes produces textbook blue-noise spectrum). */
    std::vector<float> field(size_t(sx) * sx);
    std::vector<float> blur(size_t(sx) * sx);
    for (int y = 0; y < sx; y++) {
      for (int x = 0; x < sx; x++) {
        /* Interleaved gradient noise seed + PCG jitter. */
        float ign = std::fmod(52.9829189f * std::fmod(0.06711056f * float(x) +
                                                          0.00583715f * float(y),
                                                      1.0f),
                              1.0f);
        float rnd = hash_to_unorm(hash3i(x, y, 17, 1337u));
        field[size_t(y) * sx + x] = 0.65f * ign + 0.35f * rnd;
      }
    }
    for (int iter = 0; iter < 4; iter++) {
      for (int y = 0; y < sx; y++) {
        for (int x = 0; x < sx; x++) {
          float acc = 0.0f;
          for (int ky = -1; ky <= 1; ky++) {
            int wy = (y + ky + sx) % sx;
            float wy_w = (ky == 0) ? 0.5f : 0.25f;
            for (int kx = -1; kx <= 1; kx++) {
              int wx = (x + kx + sx) % sx;
              float wx_w = (kx == 0) ? 0.5f : 0.25f;
              acc += field[size_t(wy) * sx + wx] * (wx_w * wy_w);
            }
          }
          blur[size_t(y) * sx + x] = field[size_t(y) * sx + x] - acc;
        }
      }
      /* Rank-normalize to exact uniform [0, 1) distribution. */
      std::vector<uint32_t> order(size_t(sx) * sx);
      for (size_t i = 0; i < order.size(); i++) {
        order[i] = uint32_t(i);
      }
      std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
        return blur[a] < blur[b];
      });
      const float inv_n = 1.0f / float(order.size());
      for (size_t rank = 0; rank < order.size(); rank++) {
        field[order[rank]] = (float(rank) + 0.5f) * inv_n;
      }
    }
    base_bn = std::move(field);
  }

  out.stbn_3d.resize(size_t(sx) * sx * sz);
  threading::parallel_for(IndexRange(sz), 4, [&](const IndexRange z_range) {
    /* Golden-ratio temporal R1 + toroidal R2 spatial shift per slice so each pixel covers [0,1)
     * uniformly over time while every single slice preserves crisp spatial blue-noise spectrum. */
    constexpr float kPhi1 = 0.61803398875f;
    constexpr float kR2x = 0.75487766625f;
    constexpr float kR2y = 0.56984029099f;
    for (const int z : z_range) {
      int ox = int(std::floor(std::fmod(float(z) * kR2x, 1.0f) * float(sx)));
      int oy = int(std::floor(std::fmod(float(z) * kR2y, 1.0f) * float(sx)));
      float t_shift = std::fmod(float(z) * kPhi1, 1.0f);
      for (int y = 0; y < sx; y++) {
        int wy = (y + oy) % sx;
        for (int x = 0; x < sx; x++) {
          int wx = (x + ox) % sx;
          float v = std::fmod(base_bn[size_t(wy) * sx + wx] + t_shift, 1.0f);
          out.stbn_3d[(size_t(z) * sx + y) * sx + x] = to_unorm8(v);
        }
      }
    }
  });
}

/* -------------------------------------------------------------------- */
/* Fast Trilinear / Bilinear Repeat Samplers for CPU Cycles Parity      */
/* -------------------------------------------------------------------- */

static inline float sample_2d_unorm(const uint8_t *data, int res, float u, float v)
{
  float fu = (u - std::floor(u)) * float(res) - 0.5f;
  float fv = (v - std::floor(v)) * float(res) - 0.5f;
  int x0 = int(std::floor(fu));
  int y0 = int(std::floor(fv));
  float tx = fu - float(x0);
  float ty = fv - float(y0);
  int mask = res - 1;
  int ix0 = x0 & mask;
  int iy0 = y0 & mask;
  int ix1 = (ix0 + 1) & mask;
  int iy1 = (iy0 + 1) & mask;

  float s00 = float(data[size_t(iy0) * res + ix0]);
  float s10 = float(data[size_t(iy0) * res + ix1]);
  float s01 = float(data[size_t(iy1) * res + ix0]);
  float s11 = float(data[size_t(iy1) * res + ix1]);
  float sx0 = s00 + tx * (s10 - s00);
  float sx1 = s01 + tx * (s11 - s01);
  return (sx0 + ty * (sx1 - sx0)) * (1.0f / 255.0f);
}

static inline float sample_3d_unorm(const uint8_t *data, int res, float3 uvw)
{
  float fu = (uvw.x - std::floor(uvw.x)) * float(res) - 0.5f;
  float fv = (uvw.y - std::floor(uvw.y)) * float(res) - 0.5f;
  float fw = (uvw.z - std::floor(uvw.z)) * float(res) - 0.5f;
  int x0 = int(std::floor(fu));
  int y0 = int(std::floor(fv));
  int z0 = int(std::floor(fw));
  float tx = fu - float(x0);
  float ty = fv - float(y0);
  float tz = fw - float(z0);
  int mask = res - 1;
  int ix0 = x0 & mask, ix1 = (ix0 + 1) & mask;
  int iy0 = y0 & mask, iy1 = (iy0 + 1) & mask;
  int iz0 = z0 & mask, iz1 = (iz0 + 1) & mask;

  size_t s = size_t(res);
  size_t s2 = s * s;
  auto at = [&](int x, int y, int z) -> float {
    return float(data[size_t(z) * s2 + size_t(y) * s + size_t(x)]);
  };

  float c000 = at(ix0, iy0, iz0), c100 = at(ix1, iy0, iz0);
  float c010 = at(ix0, iy1, iz0), c110 = at(ix1, iy1, iz0);
  float c001 = at(ix0, iy0, iz1), c101 = at(ix1, iy0, iz1);
  float c011 = at(ix0, iy1, iz1), c111 = at(ix1, iy1, iz1);

  float x00 = c000 + tx * (c100 - c000);
  float x10 = c010 + tx * (c110 - c010);
  float x01 = c001 + tx * (c101 - c001);
  float x11 = c011 + tx * (c111 - c011);
  float y0v = x00 + ty * (x10 - x00);
  float y1v = x01 + ty * (x11 - x01);
  return (y0v + tz * (y1v - y0v)) * (1.0f / 255.0f);
}

static inline float3 sample_3d_snorm3(const int8_t *data, int res, float3 uvw)
{
  float fu = (uvw.x - std::floor(uvw.x)) * float(res) - 0.5f;
  float fv = (uvw.y - std::floor(uvw.y)) * float(res) - 0.5f;
  float fw = (uvw.z - std::floor(uvw.z)) * float(res) - 0.5f;
  int x0 = int(std::floor(fu));
  int y0 = int(std::floor(fv));
  int z0 = int(std::floor(fw));
  float tx = fu - float(x0);
  float ty = fv - float(y0);
  float tz = fw - float(z0);
  int mask = res - 1;
  int ix0 = x0 & mask, ix1 = (ix0 + 1) & mask;
  int iy0 = y0 & mask, iy1 = (iy0 + 1) & mask;
  int iz0 = z0 & mask, iz1 = (iz0 + 1) & mask;

  size_t s = size_t(res);
  size_t s2 = s * s;
  auto at = [&](int x, int y, int z) -> float3 {
    const int8_t *p = data + (size_t(z) * s2 + size_t(y) * s + size_t(x)) * 4;
    return float3(float(p[0]), float(p[1]), float(p[2]));
  };

  float3 c000 = at(ix0, iy0, iz0), c100 = at(ix1, iy0, iz0);
  float3 c010 = at(ix0, iy1, iz0), c110 = at(ix1, iy1, iz0);
  float3 c001 = at(ix0, iy0, iz1), c101 = at(ix1, iy0, iz1);
  float3 c011 = at(ix0, iy1, iz1), c111 = at(ix1, iy1, iz1);

  float3 x00 = c000 + (c100 - c000) * tx;
  float3 x10 = c010 + (c110 - c010) * tx;
  float3 x01 = c001 + (c101 - c001) * tx;
  float3 x11 = c011 + (c111 - c011) * tx;
  float3 y0v = x00 + (x10 - x00) * ty;
  float3 y1v = x01 + (x11 - x01) * ty;
  return (y0v + (y1v - y0v) * tz) * (1.0f / 127.0f);
}

static inline float2 sample_height_lut(const float lut_rg[32], float h)
{
  float f = std::clamp(h, 0.0f, 1.0f) * float(EXPANSE_HEIGHT_LUT_RES - 1);
  int i0 = std::clamp(int(std::floor(f)), 0, EXPANSE_HEIGHT_LUT_RES - 1);
  int i1 = std::min(i0 + 1, EXPANSE_HEIGHT_LUT_RES - 1);
  float t = f - float(i0);
  float r = lut_rg[i0 * 2 + 0] + t * (lut_rg[i1 * 2 + 0] - lut_rg[i0 * 2 + 0]);
  float g = lut_rg[i0 * 2 + 1] + t * (lut_rg[i1 * 2 + 1] - lut_rg[i0 * 2 + 1]);
  return float2(r, g);
}

static inline float hg_phase(float cos_theta, float g)
{
  float g2 = g * g;
  float denom = std::max(1.0f + g2 - 2.0f * g * cos_theta, 1e-4f);
  return (1.0f - g2) / (4.0f * float(M_PI) * denom * std::sqrt(denom));
}

static inline float smoothstep_f(float e0, float e1, float x)
{
  float t = std::clamp((x - e0) / std::max(e1 - e0, 1e-6f), 0.0f, 1.0f);
  return t * t * (3.0f - 2.0f * t);
}

/* Bug #10 fix: Exact 2-segment spherical shell ray intersection (handles below, inside, above). */
static int intersect_cloud_shell(float3 ro_planet,
                                 float3 rd,
                                 float r_inner,
                                 float r_outer,
                                 float seg_start[2],
                                 float seg_end[2])
{
  auto solve_sphere = [&](float r, float &t0, float &t1) -> bool {
    float b = math::dot(ro_planet, rd);
    float c = math::dot(ro_planet, ro_planet) - r * r;
    float disc = b * b - c;
    if (disc < 0.0f) {
      return false;
    }
    float sq = std::sqrt(disc);
    t0 = -b - sq;
    t1 = -b + sq;
    return true;
  };

  float o0, o1;
  if (!solve_sphere(r_outer, o0, o1) || o1 <= 0.0f) {
    return 0;
  }
  float t_outer_min = std::max(o0, 0.0f);
  float t_outer_max = o1;

  float i0, i1;
  bool hit_inner = solve_sphere(r_inner, i0, i1);
  float r_cam = math::length(ro_planet);

  /* Below cloud bottom: ray enters inner sphere at i1 and exits outer sphere at o1. */
  if (r_cam < r_inner) {
    /* Also stop if ray hits planet ground before entering shell. */
    float g0, g1;
    if (solve_sphere(EXPANSE_PLANET_RADIUS_M - 500.0f, g0, g1) && g0 > 0.0f && g0 < i1) {
      return 0;
    }
    if (!hit_inner || i1 <= 0.0f || i1 >= t_outer_max) {
      return 0;
    }
    seg_start[0] = i1;
    seg_end[0] = t_outer_max;
    return 1;
  }

  /* Inside cloud shell: either 1 segment (misses inner) or 2 segments (grazes inner & re-enters). */
  if (r_cam <= r_outer) {
    if (hit_inner && i0 > 0.0f && i0 < t_outer_max) {
      seg_start[0] = 0.0f;
      seg_end[0] = i0;
      /* Check if ray passes through planet or emerges back into shell at i1. */
      float g0, g1;
      bool hits_ground = solve_sphere(EXPANSE_PLANET_RADIUS_M - 500.0f, g0, g1) && g0 > 0.0f &&
                         g0 < i1;
      if (!hits_ground && i1 > i0 && i1 < t_outer_max) {
        seg_start[1] = i1;
        seg_end[1] = t_outer_max;
        return 2;
      }
      return 1;
    }
    seg_start[0] = 0.0f;
    seg_end[0] = t_outer_max;
    return 1;
  }

  /* Above cloud top: enters at o0; if hits inner sphere at i0, stops there (or 2 segments). */
  if (hit_inner && i0 > t_outer_min && i0 < t_outer_max) {
    seg_start[0] = t_outer_min;
    seg_end[0] = i0;
    float g0, g1;
    bool hits_ground = solve_sphere(EXPANSE_PLANET_RADIUS_M - 500.0f, g0, g1) && g0 > 0.0f &&
                       g0 < i1;
    if (!hits_ground && i1 > i0 && i1 < t_outer_max) {
      seg_start[1] = i1;
      seg_end[1] = t_outer_max;
      return 2;
    }
    return 1;
  }
  seg_start[0] = t_outer_min;
  seg_end[0] = t_outer_max;
  return 1;
}

/* Shared Expanse hex-tiling stochastic + rotation-jitter UV helpers (exact parity with BSL). */
static inline float2 hash22_cpu(float2 p)
{
  float3 p3(std::fmod(p.x * 0.1031f, 1.0f),
            std::fmod(p.y * 0.1030f, 1.0f),
            std::fmod(p.x * 0.0973f, 1.0f));
  if (p3.x < 0.0f) p3.x += 1.0f;
  if (p3.y < 0.0f) p3.y += 1.0f;
  if (p3.z < 0.0f) p3.z += 1.0f;
  float d = math::dot(p3, float3(p3.y + 33.33f, p3.z + 33.33f, p3.x + 33.33f));
  p3 += float3(d);
  float rx = (p3.x + p3.y) * p3.z;
  float ry = (p3.x + p3.z) * p3.y;
  return float2(rx - std::floor(rx), ry - std::floor(ry));
}

static inline float2 rotate_2d_cpu(float2 p, float angle)
{
  float c = std::cos(angle);
  float s = std::sin(angle);
  return float2(p.x * c - p.y * s, p.x * s + p.y * c);
}

static inline void stochastic_hex_grid_cpu(float2 uv,
                                           float scale,
                                           float2 r_v[3],
                                           float r_w[3])
{
  float2 su = uv * std::max(scale, 1.0f);
  float2 skew_uv(su.x - 0.57735027f * su.y, 1.15470054f * su.y);
  float2 vx_id(std::floor(skew_uv.x), std::floor(skew_uv.y));
  float bx = skew_uv.x - vx_id.x;
  float by = skew_uv.y - vx_id.y;
  float bz = 1.0f - bx - by;
  if (bz > 0.0f) {
    r_v[0] = vx_id;
    r_v[1] = vx_id + float2(0.0f, 1.0f);
    r_v[2] = vx_id + float2(1.0f, 0.0f);
    r_w[0] = bz;
    r_w[1] = by;
    r_w[2] = bx;
  }
  else {
    r_v[0] = vx_id + float2(1.0f, 1.0f);
    r_v[1] = vx_id + float2(1.0f, 0.0f);
    r_v[2] = vx_id + float2(0.0f, 1.0f);
    r_w[0] = -bz;
    r_w[1] = 1.0f - by;
    r_w[2] = 1.0f - bx;
  }
}

static float sample_2d_unorm_antitile(const uint8_t *data,
                                      int res,
                                      float2 uv,
                                      bool use_stochastic,
                                      float stoch_scale,
                                      float rot_jitter)
{
  if (!use_stochastic && rot_jitter <= 1e-4f) {
    return sample_2d_unorm(data, res, uv.x, uv.y);
  }
  float2 v[3];
  float w[3];
  const float sc = use_stochastic ? std::max(stoch_scale, 1.0f) : 1.732f;
  stochastic_hex_grid_cpu(uv, sc, v, w);
  float acc = 0.0f;
  for (int i = 0; i < 3; i++) {
    float2 rnd = hash22_cpu(v[i]);
    float2 u_i = uv;
    if (rot_jitter > 1e-4f) {
      float ang = (rnd.x * 2.0f - 1.0f) * float(M_PI) * rot_jitter;
      u_i = rotate_2d_cpu(u_i, ang);
    }
    u_i += rnd;
    acc += sample_2d_unorm(data, res, u_i.x, u_i.y) * w[i];
  }
  float w_len = std::sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
  return std::clamp(0.5f + (acc - 0.5f) / std::max(w_len, 0.58f), 0.0f, 1.0f);
}

static float sample_3d_unorm_antitile(const uint8_t *data,
                                      int res,
                                      float3 uvw,
                                      bool use_stochastic,
                                      float stoch_scale,
                                      float rot_jitter)
{
  if (!use_stochastic && rot_jitter <= 1e-4f) {
    return sample_3d_unorm(data, res, uvw);
  }
  float2 v[3];
  float w[3];
  const float sc = use_stochastic ? std::max(stoch_scale, 1.0f) : 1.732f;
  stochastic_hex_grid_cpu(float2(uvw.x, uvw.y), sc, v, w);
  float acc = 0.0f;
  for (int i = 0; i < 3; i++) {
    float2 rnd = hash22_cpu(v[i]);
    float2 xy(uvw.x, uvw.y);
    if (rot_jitter > 1e-4f) {
      float ang = (rnd.x * 2.0f - 1.0f) * float(M_PI) * rot_jitter;
      xy = rotate_2d_cpu(xy, ang);
    }
    xy += rnd;
    acc += sample_3d_unorm(data, res, float3(xy.x, xy.y, uvw.z)) * w[i];
  }
  float w_len = std::sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
  return std::clamp(0.5f + (acc - 0.5f) / std::max(w_len, 0.58f), 0.0f, 1.0f);
}

static inline float sample_2d_slot(const ExpanseSlotTexture &tex,
                                   float2 uv,
                                   bool use_stoch,
                                   float stoch_scale,
                                   float rot_jitter)
{
  auto sample_raw = [&](float2 q) -> float {
    int res = tex.width;
    float fu = (q.x - std::floor(q.x)) * float(res) - 0.5f;
    float fv = (q.y - std::floor(q.y)) * float(res) - 0.5f;
    int x0 = int(std::floor(fu));
    int y0 = int(std::floor(fv));
    float tx = fu - float(x0);
    float ty = fv - float(y0);
    auto wr = [&](int a) -> int {
      int r = a % res;
      return (r < 0) ? (r + res) : r;
    };
    int ix0 = wr(x0), ix1 = wr(x0 + 1);
    int iy0 = wr(y0), iy1 = wr(y0 + 1);
    const size_t ch = size_t(std::max(tex.channels, 1));
    auto at = [&](int x, int y) -> float {
      return float(tex.data[(size_t(y) * size_t(res) + size_t(x)) * ch]);
    };
    float c00 = at(ix0, iy0);
    float c10 = at(ix1, iy0);
    float c01 = at(ix0, iy1);
    float c11 = at(ix1, iy1);
    float a = c00 + (c10 - c00) * tx;
    float b = c01 + (c11 - c01) * tx;
    return (a + (b - a) * ty) * (1.0f / 255.0f);
  };
  if (!use_stoch && rot_jitter <= 1e-4f) {
    return sample_raw(uv);
  }
  float2 v[3];
  float w[3];
  const float sc = use_stoch ? std::max(stoch_scale, 1.0f) : 1.732f;
  stochastic_hex_grid_cpu(uv, sc, v, w);
  float acc = 0.0f;
  for (int i = 0; i < 3; i++) {
    float2 rnd = hash22_cpu(v[i]);
    float2 u_i = uv;
    if (rot_jitter > 1e-4f) {
      u_i = rotate_2d_cpu(u_i, (rnd.x * 2.0f - 1.0f) * float(M_PI) * rot_jitter);
    }
    acc += sample_raw(u_i + rnd) * w[i];
  }
  float w_len = std::sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
  return std::clamp(0.5f + (acc - 0.5f) / std::max(w_len, 0.58f), 0.0f, 1.0f);
}

static inline float3 sample_2d_slot_curl(const ExpanseSlotTexture &tex, float2 uv)
{
  int res = tex.width;
  float fu = (uv.x - std::floor(uv.x)) * float(res) - 0.5f;
  float fv = (uv.y - std::floor(uv.y)) * float(res) - 0.5f;
  int x0 = int(std::floor(fu));
  int y0 = int(std::floor(fv));
  float tx = fu - float(x0);
  float ty = fv - float(y0);
  auto wr = [&](int a) -> int {
    int r = a % res;
    return (r < 0) ? (r + res) : r;
  };
  int ix0 = wr(x0), ix1 = wr(x0 + 1);
  int iy0 = wr(y0), iy1 = wr(y0 + 1);
  auto at = [&](int x, int y) -> float3 {
    const size_t idx = size_t(y) * size_t(res) + size_t(x);
    if (tex.channels < 4) {
      float v = float(tex.data[idx * size_t(std::max(tex.channels, 1))]) * (2.0f / 255.0f) - 1.0f;
      return float3(v, v, v);
    }
    const uint8_t *p = &tex.data[idx * 4];
    return float3(float(p[0]), float(p[1]), float(p[2])) * (2.0f / 255.0f) - float3(1.0f);
  };
  float3 a = at(ix0, iy0) + (at(ix1, iy0) - at(ix0, iy0)) * tx;
  float3 b = at(ix0, iy1) + (at(ix1, iy1) - at(ix0, iy1)) * tx;
  return a + (b - a) * ty;
}

static inline float sample_3d_slot(const ExpanseSlotTexture &tex,
                                   float3 uvw,
                                   bool use_stoch,
                                   float stoch_scale,
                                   float rot_jitter)
{
  auto sample_raw = [&](float3 q) -> float {
    int res = tex.width;
    float fu = (q.x - std::floor(q.x)) * float(res) - 0.5f;
    float fv = (q.y - std::floor(q.y)) * float(res) - 0.5f;
    float fw = (q.z - std::floor(q.z)) * float(res) - 0.5f;
    int x0 = int(std::floor(fu));
    int y0 = int(std::floor(fv));
    int z0 = int(std::floor(fw));
    float tx = fu - float(x0);
    float ty = fv - float(y0);
    float tz = fw - float(z0);
    auto wr = [&](int a) -> int {
      int r = a % res;
      return (r < 0) ? (r + res) : r;
    };
    int ix0 = wr(x0), ix1 = wr(x0 + 1);
    int iy0 = wr(y0), iy1 = wr(y0 + 1);
    int iz0 = wr(z0), iz1 = wr(z0 + 1);
    size_t s = size_t(res), s2 = s * s;
    const size_t ch = size_t(std::max(tex.channels, 1));
    auto at = [&](int x, int y, int z) -> float {
      return float(tex.data[(size_t(z) * s2 + size_t(y) * s + size_t(x)) * ch]);
    };
    float x00 = at(ix0, iy0, iz0) + (at(ix1, iy0, iz0) - at(ix0, iy0, iz0)) * tx;
    float x10 = at(ix0, iy1, iz0) + (at(ix1, iy1, iz0) - at(ix0, iy1, iz0)) * tx;
    float x01 = at(ix0, iy0, iz1) + (at(ix1, iy0, iz1) - at(ix0, iy0, iz1)) * tx;
    float x11 = at(ix0, iy1, iz1) + (at(ix1, iy1, iz1) - at(ix0, iy1, iz1)) * tx;
    float y0v = x00 + (x10 - x00) * ty;
    float y1v = x01 + (x11 - x01) * ty;
    return (y0v + (y1v - y0v) * tz) * (1.0f / 255.0f);
  };
  if (!use_stoch && rot_jitter <= 1e-4f) {
    return sample_raw(uvw);
  }
  float2 v[3];
  float w[3];
  const float sc = use_stoch ? std::max(stoch_scale, 1.0f) : 1.732f;
  stochastic_hex_grid_cpu(float2(uvw.x, uvw.y), sc, v, w);
  float acc = 0.0f;
  for (int i = 0; i < 3; i++) {
    float2 rnd = hash22_cpu(v[i]);
    float2 xy(uvw.x, uvw.y);
    if (rot_jitter > 1e-4f) {
      xy = rotate_2d_cpu(xy, (rnd.x * 2.0f - 1.0f) * float(M_PI) * rot_jitter);
    }
    acc += sample_raw(float3(xy.x + rnd.x, xy.y + rnd.y, uvw.z)) * w[i];
  }
  float w_len = std::sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
  return std::clamp(0.5f + (acc - 0.5f) / std::max(w_len, 0.58f), 0.0f, 1.0f);
}

static inline float3 sample_3d_slot_curl(const ExpanseSlotTexture &tex, float3 uvw)
{
  int res = tex.width;
  float fu = (uvw.x - std::floor(uvw.x)) * float(res) - 0.5f;
  float fv = (uvw.y - std::floor(uvw.y)) * float(res) - 0.5f;
  float fw = (uvw.z - std::floor(uvw.z)) * float(res) - 0.5f;
  int x0 = int(std::floor(fu));
  int y0 = int(std::floor(fv));
  int z0 = int(std::floor(fw));
  float tx = fu - float(x0);
  float ty = fv - float(y0);
  float tz = fw - float(z0);
  auto wr = [&](int a) -> int {
    int r = a % res;
    return (r < 0) ? (r + res) : r;
  };
  int ix0 = wr(x0), ix1 = wr(x0 + 1);
  int iy0 = wr(y0), iy1 = wr(y0 + 1);
  int iz0 = wr(z0), iz1 = wr(z0 + 1);
  size_t s = size_t(res), s2 = s * s;
  auto at = [&](int x, int y, int z) -> float3 {
    const size_t idx = size_t(z) * s2 + size_t(y) * s + size_t(x);
    if (tex.channels < 4) {
      float v = float(tex.data[idx * size_t(std::max(tex.channels, 1))]) * (2.0f / 255.0f) - 1.0f;
      return float3(v, v, v);
    }
    const uint8_t *p = &tex.data[idx * 4];
    return float3(float(p[0]), float(p[1]), float(p[2])) * (2.0f / 255.0f) - float3(1.0f);
  };
  float3 x00 = at(ix0, iy0, iz0) + (at(ix1, iy0, iz0) - at(ix0, iy0, iz0)) * tx;
  float3 x10 = at(ix0, iy1, iz0) + (at(ix1, iy1, iz0) - at(ix0, iy1, iz0)) * tx;
  float3 x01 = at(ix0, iy0, iz1) + (at(ix1, iy0, iz1) - at(ix0, iy0, iz1)) * tx;
  float3 x11 = at(ix0, iy1, iz1) + (at(ix1, iy1, iz1) - at(ix0, iy1, iz1)) * tx;
  float3 y0v = x00 + (x10 - x00) * ty;
  float3 y1v = x01 + (x11 - x01) * ty;
  return y0v + (y1v - y0v) * tz;
}

/* Expanse v1.7.4 Density Cascade (all bugs #1, #2, #3, #10, #15 fixed + full Anti-Tiling).
 * detail_level: 0 = low3D, 1 = med3D, 2 = hi3D. */
static float sample_expanse_density_cpu(const ExpanseCloudNoiseSet &ns,
                                        const WorldVisualEnv &ve,
                                        const float height_lut_rg[32],
                                        float3 p_world,
                                        float3 wind_off,
                                        float2 wind_dir_v,
                                        float r_inner,
                                        float inv_thickness,
                                        float horz_atten,
                                        float detail_fade,
                                        int detail_level)
{
  float3 p_planet = p_world + float3(0.0f, 0.0f, EXPANSE_PLANET_RADIUS_M);
  float r = math::length(p_planet);
  float h = (r - r_inner) * inv_thickness;
  if (h <= 0.0f || h >= 1.0f) {
    return 0.0f;
  }

  float2 lut = sample_height_lut(height_lut_rg, h);
  float density_grad = lut.x;
  float cov_grad = lut.y;
  if (density_grad <= 1e-4f || cov_grad <= 1e-4f) {
    return 0.0f;
  }

  float shape_scale = std::max(ve.vc_shape_scale, 1e-5f);
  float detail_scale = std::max(ve.vc_detail_scale, 1e-5f);
  float thickness = std::max(ve.vc_thickness, 50.0f);

  const bool stoch_cov = (ve.flags & WO_VE_VC_STOCHASTIC_COV) != 0;
  const bool stoch_base = (ve.flags & WO_VE_VC_STOCHASTIC_BASE) != 0;
  const float stoch_scale = std::max(ve.vc_stochastic_scale, 1.0f);
  const float mw_strength = std::clamp(ve.vc_macro_warp_strength, 0.0f, 1.0f);
  const float mw_scale = std::clamp(ve.vc_macro_warp_scale, 0.05f, 2.0f);
  const float rot_jitter = std::clamp(ve.vc_rotation_jitter, 0.0f, 1.0f);

  /* Wind skew tilts tall cumulus towers downwind with height. */
  float2 skew_xy = wind_dir_v * (h * ve.vc_wind_skew * thickness * 0.5f);
  float2 p_xy(p_world.x + wind_off.x - skew_xy.x, p_world.y + wind_off.y - skew_xy.y);

  /* Dual-scale + Stochastic + Rotation-Jitter 2D Coverage sample. */
  float cov_scale = shape_scale * 0.22f;
  float2 cov_uv0(p_xy.x * cov_scale, p_xy.y * cov_scale);
  float2 cov_uv1((p_xy.x * 0.809f - p_xy.y * 0.588f) * (cov_scale * mw_scale) + 0.37f,
                 (p_xy.x * 0.588f + p_xy.y * 0.809f) * (cov_scale * mw_scale) + 0.71f);
  float cov_s0 = sample_2d_unorm_antitile(
      ns.cov_2d.data(), EXPANSE_COV_2D_RES, cov_uv0, stoch_cov, stoch_scale, rot_jitter);
  float cov_s1 = sample_2d_unorm(ns.cov_2d.data(), EXPANSE_COV_2D_RES, cov_uv1.x, cov_uv1.y);
  float cov_sample = cov_s0 * 0.68f + cov_s1 * 0.32f;

  float cov_i = std::clamp(ve.vc_coverage, 0.0f, 1.0f);
  float cov = std::clamp((cov_i * cov_i) * (cov_sample * cov_grad) * 6.5f +
                             cov_i * cov_grad * 0.32f,
                         0.0f,
                         1.0f);
  if (cov <= 1e-4f) {
    return 0.0f;
  }

  /* Isotropic 3D base coordinates + configurable Macro Warp + Curl warp (Expanse BaseWarp). */
  float3 base_uvw(p_xy.x * shape_scale + (cov_s1 - 0.5f) * mw_strength,
                  p_xy.y * shape_scale + ((cov_s0 - cov_s1) * 0.5f) * mw_strength,
                  h * (thickness * shape_scale));
  if (ve.vc_base_warp > 1e-4f) {
    float3 warp = sample_3d_snorm3(ns.warp_3d.data(), EXPANSE_WARP_3D_RES, base_uvw * 0.85f);
    base_uvw += warp * (ve.vc_base_warp * 0.28f);
  }
  float base_val = sample_3d_unorm_antitile(
      ns.base_3d.data(), EXPANSE_BASE_3D_RES, base_uvw, stoch_base, stoch_scale, rot_jitter);
  float low_lod = std::clamp(remap_f(base_val, 1.0f - cov, 1.0f, 0.0f, 1.0f), 0.0f, 1.0f) *
                  density_grad * horz_atten;
  if (low_lod <= 1e-4f || detail_level == 0 || detail_fade <= 0.01f) {
    return low_lod;
  }

  /* Structure erosion (Expanse med3D, modulated by Detail Fade Distance). */
  float3 struct_uvw = base_uvw * 2.35f + float3(wind_off.x * shape_scale * 0.35f,
                                                wind_off.y * shape_scale * 0.35f,
                                                0.0f);
  float struct_val = sample_3d_unorm(ns.struct_3d.data(), EXPANSE_STRUCT_3D_RES, struct_uvw);
  float med_lod = low_lod;
  const float str_i = ve.vc_structure_intensity * detail_fade;
  const float str_m = ve.vc_structure_multiply * detail_fade;
  if (str_i > 1e-4f) {
    float erode = str_i * (1.0f - struct_val) * density_grad * horz_atten;
    med_lod = std::clamp(remap_f(med_lod, erode, 1.0f, 0.0f, 1.0f), 0.0f, 1.0f);
  }
  if (str_m > 1e-4f && med_lod > 1e-4f) {
    med_lod *= std::pow(std::max(struct_val, 1e-4f), 2.5f * str_m);
  }
  if (med_lod <= 1e-4f || detail_level == 1) {
    return med_lod;
  }

  /* Fine detail erosion with DetailWarp (Expanse hi3D, modulated by Detail Fade Distance). */
  float3 det_uvw(p_xy.x * detail_scale, p_xy.y * detail_scale, h * (thickness * detail_scale));
  if (ve.vc_detail_warp > 1e-4f) {
    float3 dwarp = sample_3d_snorm3(ns.warp_3d.data(), EXPANSE_WARP_3D_RES, det_uvw * 0.5f);
    det_uvw += dwarp * (ve.vc_detail_warp * 0.25f);
  }
  float det_val = sample_3d_unorm(ns.detail_3d.data(), EXPANSE_DETAIL_3D_RES, det_uvw);
  float hi_lod = med_lod;
  const float det_i = ve.vc_detail_intensity * detail_fade;
  const float det_m = ve.vc_detail_multiply * detail_fade;
  if (det_i > 1e-4f) {
    float erode_d = det_i * det_val * density_grad * horz_atten;
    hi_lod = std::clamp(remap_f(hi_lod, erode_d, 1.0f, 0.0f, 1.0f), 0.0f, 1.0f);
  }
  if (det_m > 1e-4f && hi_lod > 1e-4f) {
    hi_lod *= std::pow(std::max(1.0f - det_val, 1e-4f), 2.0f * det_m);
  }
  return hi_lod;
}

/* Optional High Cirrus layer above the main volumetric cloud shell. */
static void eval_high_cirrus_cpu(const ExpanseCloudNoiseSet &ns,
                                 const WorldVisualEnv &ve,
                                 float3 ro_planet,
                                 float3 rd,
                                 float3 sun_dir,
                                 float3 sun_rad,
                                 float3 sky_amb,
                                 float2 wind_off_xy,
                                 float3 &r_rad,
                                 float &r_trans)
{
  r_rad = float3(0.0f);
  r_trans = 1.0f;
  if ((ve.flags & WO_VE_VC_CIRRUS_LAYER) == 0 || ve.vc_cirrus_coverage <= 1e-3f || rd.z <= 0.015f) {
    return;
  }
  float r_cirrus = EXPANSE_PLANET_RADIUS_M + std::max(ve.vc_cirrus_altitude, 2500.0f);
  float b = math::dot(ro_planet, rd);
  float c = math::dot(ro_planet, ro_planet) - r_cirrus * r_cirrus;
  float disc = b * b - c;
  if (disc <= 0.0f) {
    return;
  }
  float t = -b + std::sqrt(disc);
  if (t <= 0.0f || t > 180000.0f) {
    return;
  }
  float3 hit_w = (ro_planet + rd * t) - float3(0.0f, 0.0f, EXPANSE_PLANET_RADIUS_M);
  float2 p = float2(hit_w.x + wind_off_xy.x * 1.4f, hit_w.y + wind_off_xy.y * 1.4f);

  /* Anisotropic wispy cirrus streaks using Coverage + Curl warp. */
  float2 uv_main(p.x * 0.000045f, p.y * 0.00018f);
  float3 cw = sample_3d_snorm3(ns.warp_3d.data(),
                               EXPANSE_WARP_3D_RES,
                               float3(p.x * 0.00008f, p.y * 0.00008f, 0.35f));
  uv_main.x += cw.x * 0.14f;
  uv_main.y += cw.y * 0.14f;
  float s0 = sample_2d_unorm(ns.cov_2d.data(), EXPANSE_COV_2D_RES, uv_main.x, uv_main.y);
  float s1 = sample_2d_unorm(ns.cov_2d.data(),
                             EXPANSE_COV_2D_RES,
                             uv_main.x * 2.3f + 0.19f,
                             uv_main.y * 1.9f - 0.31f);
  float wisp = std::clamp(remap_f(s0 * 0.65f + s1 * 0.35f,
                                  1.0f - ve.vc_cirrus_coverage * 0.92f,
                                  1.0f,
                                  0.0f,
                                  1.0f),
                          0.0f,
                          1.0f);
  float horizon_fade = smoothstep_f(0.015f, 0.16f, rd.z);
  float od = wisp * wisp * 0.85f * horizon_fade;
  if (od <= 1e-4f) {
    return;
  }
  float cos_theta = math::dot(rd, sun_dir);
  float phase = std::max(hg_phase(cos_theta, 0.72f), 0.35f * hg_phase(cos_theta, 0.92f));
  float T = std::exp(-od);
  float3 lit = sun_rad * (phase * 1.45f) + sky_amb * 0.85f;
  r_rad = lit * (1.0f - T);
  r_trans = T;
}

}  // namespace

/* -------------------------------------------------------------------- */
/* Public API                                                           */
/* -------------------------------------------------------------------- */

const ExpanseCloudNoiseSet &BKE_world_expanse_clouds_noise_get()
{
  static ExpanseCloudNoiseSet g_noise;
  static std::once_flag g_once;
  std::call_once(g_once, []() { generate_noise_set(g_noise); });
  return g_noise;
}

void BKE_world_expanse_clouds_build_height_lut(const WorldVisualEnv &ve, float r_lut_rg[32])
{
  const float base_soft = std::clamp(ve.vc_base_softness, 0.02f, 0.65f);
  const float anvil = std::clamp(ve.vc_anvil_amount, 0.0f, 1.0f);
  const int preset = ve.vc_preset;

  for (int i = 0; i < EXPANSE_HEIGHT_LUT_RES; i++) {
    const float h = (float(i) + 0.5f) / float(EXPANSE_HEIGHT_LUT_RES);
    float d_curve = 1.0f;
    float c_curve = 1.0f;

    if (preset == WO_VE_VC_PRESET_STRATUS) {
      /* Broad flat cloud deck with gentle base & top roll-off. */
      float bottom = smoothstep_f(0.0f, std::max(0.18f, base_soft), h);
      float top = 1.0f - smoothstep_f(0.72f, 1.0f, h);
      d_curve = bottom * top;
      c_curve = smoothstep_f(0.0f, 0.14f, h) * (1.0f - smoothstep_f(0.80f, 1.0f, h));
    }
    else if (preset == WO_VE_VC_PRESET_CIRRUS) {
      /* Thin delicate high-altitude veil centered around h = 0.5. */
      float bell = std::exp(-((h - 0.5f) * (h - 0.5f)) / 0.065f);
      d_curve = bell;
      c_curve = smoothstep_f(0.05f, 0.35f, h) * (1.0f - smoothstep_f(0.65f, 0.95f, h));
    }
    else if (preset == WO_VE_VC_PRESET_STORM) {
      /* Heavy flat base, towering dense core, wide storm anvil flare near top. */
      float bottom = smoothstep_f(0.02f, std::max(0.08f, base_soft * 0.75f), h);
      float top = 1.0f - smoothstep_f(0.84f, 1.0f, h);
      float anvil_lobe = anvil * std::exp(-((h - 0.80f) * (h - 0.80f)) / 0.016f);
      d_curve = std::clamp(bottom * top * (0.88f + 0.32f * anvil_lobe), 0.0f, 1.0f);
      float core_cov = smoothstep_f(0.02f, 0.12f, h) * (1.0f - 0.38f * smoothstep_f(0.28f, 0.72f, h));
      c_curve = std::clamp((core_cov + 0.55f * anvil_lobe) * (1.0f - smoothstep_f(0.90f, 1.0f, h)),
                           0.0f,
                           1.0f);
    }
    else {
      /* Cumulus (default) & Custom: crisp flat condensation base + billowing tapered towers +
       * optional anvil crown spread. */
      float bottom = smoothstep_f(0.02f, std::max(0.08f, base_soft), h);
      float top = 1.0f - smoothstep_f(0.76f, 1.0f, h);
      float anvil_lobe = anvil * std::exp(-((h - 0.78f) * (h - 0.78f)) / 0.018f);
      d_curve = std::clamp(bottom * top, 0.0f, 1.0f);
      /* Coverage narrows gradually toward cloud peaks like real cumulus, flaring if anvil > 0. */
      float base_cov = smoothstep_f(0.02f, 0.12f, h);
      float taper = 1.0f - 0.55f * smoothstep_f(0.22f, 0.88f, h);
      c_curve = std::clamp(
          (base_cov * taper + 0.45f * anvil_lobe) * (1.0f - smoothstep_f(0.88f, 1.0f, h)),
          0.0f,
          1.0f);
    }

    r_lut_rg[i * 2 + 0] = std::clamp(d_curve, 0.0f, 1.0f);
    r_lut_rg[i * 2 + 1] = std::clamp(c_curve, 0.0f, 1.0f);
  }
}

void BKE_world_expanse_clouds_shadow_basis(const float sun_dir[3],
                                           float r_right[3],
                                           float r_up[3])
{
  /* Bug #11 fix: avoid cross(L, (0,0,1)) singularity when sun is at zenith. */
  float3 L = math::normalize(float3(sun_dir[0], sun_dir[1], sun_dir[2]));
  float3 ref = (std::fabs(L.z) > 0.99f) ? float3(1.0f, 0.0f, 0.0f) : float3(0.0f, 0.0f, 1.0f);
  float3 right = math::normalize(math::cross(ref, L));
  float3 up = math::cross(L, right);
  r_right[0] = right.x;
  r_right[1] = right.y;
  r_right[2] = right.z;
  r_up[0] = up.x;
  r_up[1] = up.y;
  r_up[2] = up.z;
}

uint64_t BKE_world_expanse_clouds_hash(const WorldVisualEnv &ve,
                                       const float sun_dir[3],
                                       const float sun_color[3],
                                       float sun_energy,
                                       float time_sec,
                                       float cam_alt_m)
{
  uint64_t h = 14695981039346656037ULL;
  auto mix_u32 = [&](uint32_t v) {
    h ^= uint64_t(v);
    h *= 1099511628211ULL;
  };
  auto mix_f = [&](float f) {
    uint32_t u = 0;
    memcpy(&u, &f, sizeof(u));
    mix_u32(u);
  };
  mix_u32(uint32_t(ve.override_flags));
  mix_u32(uint32_t(ve.flags));
  mix_u32(uint32_t(ve.vc_preset));
  mix_u32(uint32_t(ve.vc_steps));
  mix_f(ve.vc_coverage);
  mix_f(ve.vc_density);
  mix_f(ve.vc_bottom_altitude);
  mix_f(ve.vc_thickness);
  mix_f(ve.vc_wind_speed);
  mix_f(ve.vc_wind_dir);
  mix_f(ve.vc_shape_scale);
  mix_f(ve.vc_detail_scale);
  mix_f(ve.vc_sun_light[0]);
  mix_f(ve.vc_sun_light[1]);
  mix_f(ve.vc_sun_light[2]);
  mix_f(ve.vc_ambient_light[0]);
  mix_f(ve.vc_ambient_light[1]);
  mix_f(ve.vc_ambient_light[2]);
  mix_f(ve.vc_structure_intensity);
  mix_f(ve.vc_structure_multiply);
  mix_f(ve.vc_detail_intensity);
  mix_f(ve.vc_detail_multiply);
  mix_f(ve.vc_base_warp);
  mix_f(ve.vc_detail_warp);
  mix_f(ve.vc_anisotropy);
  mix_f(ve.vc_silver_intensity);
  mix_f(ve.vc_silver_spread);
  mix_f(ve.vc_ms_receptive_field);
  mix_f(ve.vc_ms_multiplier);
  mix_f(ve.vc_shadow_persistence);
  mix_f(ve.vc_cloud_shadow_strength);
  mix_f(ve.vc_anvil_amount);
  mix_f(ve.vc_base_softness);
  mix_f(ve.vc_wind_skew);
  mix_f(ve.vc_cirrus_coverage);
  mix_f(ve.vc_cirrus_altitude);
  mix_f(ve.vc_stochastic_scale);
  mix_f(ve.vc_macro_warp_strength);
  mix_f(ve.vc_macro_warp_scale);
  mix_f(ve.vc_rotation_jitter);
  mix_f(ve.vc_detail_fade_min);
  mix_f(ve.vc_detail_fade_max);
  mix_f(sun_dir[0]);
  mix_f(sun_dir[1]);
  mix_f(sun_dir[2]);
  mix_f(sun_color[0]);
  mix_f(sun_color[1]);
  mix_f(sun_color[2]);
  mix_f(sun_energy);
  mix_f(std::floor(time_sec * 30.0f));
  mix_f(std::floor(cam_alt_m * 0.25f));
  return h;
}

void BKE_world_expanse_clouds_eval_ray(const WorldVisualEnv &ve,
                                       const float height_lut_rg[32],
                                       const float ray_origin[3],
                                       const float ray_dir[3],
                                       const float sun_dir_in[3],
                                       const float sun_color_in[3],
                                       float sun_energy,
                                       const float sky_ambient_in[3],
                                       float time_sec,
                                       float r_radiance[3],
                                       float *r_transmittance,
                                       float *r_hit_depth)
{
  if (r_hit_depth != nullptr) {
    *r_hit_depth = 1e30f;
  }
  const ExpanseCloudNoiseSet &ns = BKE_world_expanse_clouds_noise_get();

  float3 ro(ray_origin[0], ray_origin[1], ray_origin[2]);
  float3 rd = math::normalize(float3(ray_dir[0], ray_dir[1], ray_dir[2]));
  float3 sun_dir = math::normalize(float3(sun_dir_in[0], sun_dir_in[1], sun_dir_in[2]));
  float3 sun_col = float3(sun_color_in[0], sun_color_in[1], sun_color_in[2]) *
                   float3(ve.vc_sun_light[0], ve.vc_sun_light[1], ve.vc_sun_light[2]) *
                   std::max(sun_energy, 0.0f);
  float3 sky_amb = float3(sky_ambient_in[0], sky_ambient_in[1], sky_ambient_in[2]) *
                   float3(ve.vc_ambient_light[0], ve.vc_ambient_light[1], ve.vc_ambient_light[2]);

  const float bottom_alt = std::max(ve.vc_bottom_altitude, 20.0f);
  const float thickness = std::max(ve.vc_thickness, 50.0f);
  const float r_inner = EXPANSE_PLANET_RADIUS_M + bottom_alt;
  const float r_outer = r_inner + thickness;
  const float inv_thickness = 1.0f / thickness;

  float2 wind_dir_v(std::cos(ve.vc_wind_dir), std::sin(ve.vc_wind_dir));
  float3 wind_off(wind_dir_v.x * ve.vc_wind_speed * time_sec,
                  wind_dir_v.y * ve.vc_wind_speed * time_sec,
                  0.0f);

  float3 ro_planet = ro + float3(0.0f, 0.0f, EXPANSE_PLANET_RADIUS_M);

  /* Evaluate optional high cirrus behind/above main volumetric cloud shell. */
  float3 cirrus_rad(0.0f);
  float cirrus_T = 1.0f;
  eval_high_cirrus_cpu(ns,
                       ve,
                       ro_planet,
                       rd,
                       sun_dir,
                       sun_col,
                       sky_amb,
                       float2(wind_off.x, wind_off.y),
                       cirrus_rad,
                       cirrus_T);

  float seg_start[2] = {0.0f, 0.0f};
  float seg_end[2] = {0.0f, 0.0f};
  const int seg_count = intersect_cloud_shell(ro_planet, rd, r_inner, r_outer, seg_start, seg_end);

  if (seg_count == 0 || ve.vc_coverage <= 1e-4f || ve.vc_density <= 1e-4f) {
    r_radiance[0] = cirrus_rad.x;
    r_radiance[1] = cirrus_rad.y;
    r_radiance[2] = cirrus_rad.z;
    *r_transmittance = cirrus_T;
    return;
  }

  /* Hoist loop invariants (Bug #16 fix). */
  const float cos_theta = math::dot(rd, sun_dir);
  const float g_main = std::clamp(ve.vc_anisotropy, -0.9f, 0.95f);
  const float g_silver = std::clamp(0.99f - ve.vc_silver_spread, -0.9f, 0.985f);
  const float phase_sun_0 = std::max(hg_phase(cos_theta, g_main),
                                     ve.vc_silver_intensity * hg_phase(cos_theta, g_silver));
  const float phase_back = hg_phase(cos_theta, -0.25f);
  const float phase_0 = 0.85f * phase_sun_0 + 0.15f * phase_back;

  /* Multi-scattering octaves (Bug #5 fix — strictly positive, zero log/div-by-0 collapse). */
  const float ms_a = std::clamp(0.45f + 0.35f * ve.vc_ms_multiplier, 0.10f, 0.88f);
  const float ms_b = std::clamp(ve.vc_shadow_persistence, 0.05f, 0.85f);
  const float ms_rf = std::clamp(ve.vc_ms_receptive_field, 0.0f, 3.0f);
  const float phase_1 = hg_phase(cos_theta, g_main * 0.50f);
  const float phase_2 = hg_phase(cos_theta, g_main * 0.25f);
  const float phase_3 = 1.0f / (4.0f * float(M_PI));

  const float extinction_scale = std::max(ve.vc_density, 0.0f) * 0.035f;
  const int max_steps = std::clamp(ve.vc_steps, 16, 128);
  const float sun_horizon = smoothstep_f(-0.06f, 0.12f, sun_dir.z);
  const float3 ground_bounce(ve.pbs_ground_color[0], ve.pbs_ground_color[1], ve.pbs_ground_color[2]);

  static constexpr float kShadowFracs[4] = {0.06f, 0.18f, 0.42f, 0.85f};
  static constexpr float kShadowWeights[4] = {0.08f, 0.16f, 0.28f, 0.48f};

  float3 accum_rad(0.0f);
  float transmittance = 1.0f;
  float t_weighted = 0.0f;
  float w_sum = 0.0f;
  const float df_min = std::max(ve.vc_detail_fade_min, 0.0f);
  const float df_max = std::max(ve.vc_detail_fade_max, df_min + 1.0f);

  for (int seg = 0; seg < seg_count && transmittance > 0.01f; seg++) {
    float t0 = seg_start[seg];
    float t1 = std::min(seg_end[seg], t0 + 90000.0f);
    float seg_len = t1 - t0;
    if (seg_len <= 1.0f) {
      continue;
    }

    int steps = (seg_count == 1) ? max_steps : std::max(12, max_steps / 2);
    float step_len = seg_len / float(steps);
    float t = t0 + step_len * 0.5f;

    for (int s = 0; s < steps && transmittance > 0.01f; s++, t += step_len) {
      float3 p = ro + rd * t;
      /* Smooth horizon distance attenuation (Expanse attenuationDistance). */
      float horz_dist = std::hypot(p.x - ro.x, p.y - ro.y);
      float horz_atten = std::exp(-std::max(horz_dist - 18000.0f, 0.0f) * 0.000022f);
      if (horz_atten <= 0.01f) {
        break;
      }
      float detail_fade = 1.0f - smoothstep_f(df_min, df_max, horz_dist);

      /* Coarse-to-fine early out via lowLOD check before full hiLOD. */
      float low_d = sample_expanse_density_cpu(ns,
                                               ve,
                                               height_lut_rg,
                                               p,
                                               wind_off,
                                               wind_dir_v,
                                               r_inner,
                                               inv_thickness,
                                               horz_atten,
                                               detail_fade,
                                               0);
      if (low_d <= 1e-4f) {
        continue;
      }

      float d = sample_expanse_density_cpu(ns,
                                           ve,
                                           height_lut_rg,
                                           p,
                                           wind_off,
                                           wind_dir_v,
                                           r_inner,
                                           inv_thickness,
                                           horz_atten,
                                           detail_fade,
                                           2);
      if (d <= 1e-4f) {
        continue;
      }

      float sigma_t = d * extinction_scale;
      float step_od = sigma_t * step_len;
      float step_T = std::exp(-step_od);

      /* 4-step exponential sun self-shadowing (Expanse selfShadow3D). */
      float sun_od = 0.0f;
      if (sun_horizon > 1e-3f && sun_energy > 1e-4f) {
        for (int k = 0; k < 4; k++) {
          float sd_dist = kShadowFracs[k] * thickness;
          float3 sp = p + sun_dir * sd_dist;
          int sh_lod = (k < 2) ? 1 : 0;
          float sd = sample_expanse_density_cpu(ns,
                                               ve,
                                               height_lut_rg,
                                               sp,
                                               wind_off,
                                               wind_dir_v,
                                               r_inner,
                                               inv_thickness,
                                               horz_atten,
                                               detail_fade,
                                               sh_lod);
          sun_od += sd * extinction_scale * (kShadowWeights[k] * thickness);
        }
      }

      /* Multi-octave scattering + Beer-Powder sculptural contrast. */
      float scatter_sun = std::exp(-sun_od) * phase_0;
      if (ms_rf > 1e-4f) {
        float ms = ms_a * std::exp(-sun_od * ms_b) * phase_1 +
                   (ms_a * ms_a) * std::exp(-sun_od * (ms_b * ms_b)) * phase_2 +
                   (ms_a * ms_a * ms_a) * std::exp(-sun_od * (ms_b * ms_b * ms_b)) * phase_3;
        scatter_sun += ms_rf * ms;
      }
      float powder = 1.0f - 0.65f * std::exp(-sun_od * 2.0f);
      float powder_blend = 1.0f + (powder - 1.0f) * std::clamp(0.5f - 0.5f * cos_theta, 0.0f, 1.0f);

      float h_norm = std::clamp(
          (math::length(p + float3(0.0f, 0.0f, EXPANSE_PLANET_RADIUS_M)) - r_inner) * inv_thickness,
          0.0f,
          1.0f);
      float amb_height = 0.35f + 0.65f * std::pow(h_norm, 0.7f);
      float3 ground_lit = ground_bounce * ((1.0f - h_norm) * 0.18f * sun_horizon);
      float3 S = sun_col * (scatter_sun * powder_blend * sun_horizon * 3.2f) +
                 sky_amb * amb_height + ground_lit;

      /* Energy-conserving analytical step integration (Sebastian Hillaire). */
      float dT = transmittance * (1.0f - step_T);
      accum_rad += S * dT;
      t_weighted += t * dT;
      w_sum += dT;
      transmittance *= step_T;
    }
  }

  /* Smoothly collapse deep optical transmittance tail (< 6% -> exact 0 at <= 1.8%) so HDR sun
   * discs cannot bleed as bright pinpricks through thick storm/overcast cloud decks. */
  if (transmittance < 0.06f) {
    transmittance *= smoothstep_f(0.018f, 0.06f, transmittance);
  }

  /* Composite High Cirrus behind the main volumetric clouds. */
  accum_rad += cirrus_rad * transmittance;
  transmittance *= cirrus_T;

  r_radiance[0] = accum_rad.x;
  r_radiance[1] = accum_rad.y;
  r_radiance[2] = accum_rad.z;
  *r_transmittance = std::clamp(transmittance, 0.0f, 1.0f);
  if (r_hit_depth != nullptr) {
    *r_hit_depth = (w_sum > 1e-5f) ? (t_weighted / w_sum) : 1e7f;
  }
}

void BKE_world_expanse_clouds_eval_envmap(const WorldVisualEnv &ve,
                                          const float sun_dir[3],
                                          const float sun_color[3],
                                          float sun_energy,
                                          const float sky_ambient[3],
                                          float time_sec,
                                          float cam_alt_m,
                                          bool apply_pbs_ap,
                                          int width,
                                          int height,
                                          float *r_rgba_out)
{
  /* Ensure noise singleton is initialized before launching parallel threads. */
  (void)BKE_world_expanse_clouds_noise_get();

  float lut_rg[32];
  BKE_world_expanse_clouds_build_height_lut(ve, lut_rg);

  const WorldPbsAtmCoeffs atm = BKE_world_pbs_compute_atm(ve);
  const float ray_origin[3] = {0.0f, 0.0f, std::max(cam_alt_m, 0.0f)};

  threading::parallel_for(IndexRange(height), 4, [&](const IndexRange y_range) {
    for (const int y : y_range) {
      /* Blender Cycles equirectangular mapping: v = 0 -> -Z (nadir), v = 1 -> +Z (zenith). */
      const float v = (float(y) + 0.5f) / float(height);
      const float theta = (1.0f - v) * float(M_PI); /* 0 at zenith (+Z), pi at nadir (-Z) */
      const float sin_t = std::sin(theta);
      const float cos_t = std::cos(theta);

      for (int x = 0; x < width; x++) {
        float *dst = r_rgba_out + (size_t(y) * width + x) * 4;
        if (cos_t < -0.05f && cam_alt_m < ve.vc_bottom_altitude) {
          dst[0] = 0.0f;
          dst[1] = 0.0f;
          dst[2] = 0.0f;
          dst[3] = 1.0f;
          continue;
        }
        const float u = (float(x) + 0.5f) / float(width);
        const float phi = (0.5f - u) * (2.0f * float(M_PI));
        const float rd[3] = {sin_t * std::cos(phi), sin_t * std::sin(phi), cos_t};

        float rad[3] = {0.0f, 0.0f, 0.0f};
        float T = 1.0f;
        BKE_world_expanse_clouds_eval_ray(ve,
                                          lut_rg,
                                          ray_origin,
                                          rd,
                                          sun_dir,
                                          sun_color,
                                          sun_energy,
                                          sky_ambient,
                                          time_sec,
                                          rad,
                                          &T);

        /* Optional analytical PBS horizon aerial perspective fade (Bug #12 safe dy==0 limit). */
        if (apply_pbs_ap && T < 0.9999f) {
          float sin_elev = std::max(rd[2], 0.015f);
          float approx_dist = std::min(
              std::max(ve.vc_bottom_altitude - cam_alt_m, 200.0f) / sin_elev, 120000.0f);
          float ext_avg = (atm.air_ext[0] + atm.air_ext[1] + atm.air_ext[2]) * 0.3333f +
                          atm.aer_ext;
          /* Safe Taylor height-fog optical depth factor without dy == 0 singularity. */
          float dy = rd[2] * approx_dist / std::max(atm.air_scale_h, 100.0f);
          float hf = (std::fabs(dy) < 1e-4f) ? (1.0f - 0.5f * dy) :
                                               ((1.0f - std::exp(-dy)) / dy);
          float ap_T = std::exp(-ext_avg * approx_dist * std::clamp(hf, 0.0f, 1.0f) * 0.55f);
          float blend_in = 1.0f - ap_T;
          /* Blend cloud radiance smoothly toward horizon haze without losing alpha opacity. */
          rad[0] = rad[0] * ap_T + sky_ambient[0] * 0.65f * blend_in * (1.0f - T);
          rad[1] = rad[1] * ap_T + sky_ambient[1] * 0.65f * blend_in * (1.0f - T);
          rad[2] = rad[2] * ap_T + sky_ambient[2] * 0.65f * blend_in * (1.0f - T);
        }

        dst[0] = std::isfinite(rad[0]) ? std::max(rad[0], 0.0f) : 0.0f;
        dst[1] = std::isfinite(rad[1]) ? std::max(rad[1], 0.0f) : 0.0f;
        dst[2] = std::isfinite(rad[2]) ? std::max(rad[2], 0.0f) : 0.0f;
        dst[3] = std::isfinite(T) ? std::clamp(T, 0.0f, 1.0f) : 1.0f;
      }
    }
  });
}

void BKE_world_expanse_clouds_eval_shadow_map(const WorldVisualEnv &ve,
                                              const float sun_dir_in[3],
                                              const float center_xy[2],
                                              float time_sec,
                                              int res,
                                              float *r_transmittance_out)
{
  const ExpanseCloudNoiseSet &ns = BKE_world_expanse_clouds_noise_get();

  float lut_rg[32];
  BKE_world_expanse_clouds_build_height_lut(ve, lut_rg);

  float right_arr[3], up_arr[3];
  BKE_world_expanse_clouds_shadow_basis(sun_dir_in, right_arr, up_arr);
  float3 L = math::normalize(float3(sun_dir_in[0], sun_dir_in[1], sun_dir_in[2]));
  float3 R(right_arr[0], right_arr[1], right_arr[2]);
  float3 U(up_arr[0], up_arr[1], up_arr[2]);

  const float bottom_alt = std::max(ve.vc_bottom_altitude, 20.0f);
  const float thickness = std::max(ve.vc_thickness, 50.0f);
  const float r_inner = EXPANSE_PLANET_RADIUS_M + bottom_alt;
  const float inv_thickness = 1.0f / thickness;
  const float extinction_scale = std::max(ve.vc_density, 0.0f) * 0.035f;
  const float strength = std::clamp(ve.vc_cloud_shadow_strength, 0.0f, 1.0f);

  float2 wind_dir_v(std::cos(ve.vc_wind_dir), std::sin(ve.vc_wind_dir));
  float3 wind_off(wind_dir_v.x * ve.vc_wind_speed * time_sec,
                  wind_dir_v.y * ve.vc_wind_speed * time_sec,
                  0.0f);

  std::vector<float> raw(size_t(res) * res, 1.0f);

  if (L.z > 0.03f && strength > 1e-4f && ve.vc_coverage > 1e-4f && ve.vc_density > 1e-4f) {
    const float half_ext = EXPANSE_SHADOW_WORLD_EXTENT_M * 0.5f;
    const float3 origin(center_xy[0], center_xy[1], 0.0f);

    threading::parallel_for(IndexRange(res), 16, [&](const IndexRange y_range) {
      for (const int y : y_range) {
        float v = ((float(y) + 0.5f) / float(res)) * 2.0f - 1.0f;
        for (int x = 0; x < res; x++) {
          float u = ((float(x) + 0.5f) / float(res)) * 2.0f - 1.0f;
          /* Smooth edge fade to 1.0 near outer 15% border so shadow map never has a hard box. */
          float edge_d = std::max(std::fabs(u), std::fabs(v));
          float edge_fade = 1.0f - smoothstep_f(0.85f, 1.0f, edge_d);
          if (edge_fade <= 1e-4f) {
            raw[size_t(y) * res + x] = 1.0f;
            continue;
          }

          /* Ray starts on ground plane along sun projection and marches through cloud shell. */
          float3 p_plane = origin + R * (u * half_ext) + U * (v * half_ext);
          float t_bot = (bottom_alt - p_plane.z) / L.z;
          float t_top = (bottom_alt + thickness - p_plane.z) / L.z;
          float span = std::min(std::max(t_top - t_bot, 1.0f), thickness * 8.0f);
          constexpr int kShadowSteps = 8;
          float ds = span / float(kShadowSteps);

          float od = 0.0f;
          for (int k = 0; k < kShadowSteps; k++) {
            float tk = t_bot + (float(k) + 0.5f) * ds;
            float3 p = p_plane + L * tk;
            float d = sample_expanse_density_cpu(ns,
                                                 ve,
                                                 lut_rg,
                                                 p,
                                                 wind_off,
                                                 wind_dir_v,
                                                 r_inner,
                                                 inv_thickness,
                                                 1.0f,
                                                 1.0f,
                                                 1);
            od += d * extinction_scale * ds;
          }
          float T = std::exp(-od * 0.72f);
          raw[size_t(y) * res + x] = 1.0f - (1.0f - T) * strength * edge_fade;
        }
      }
    });
  }

  /* Separable 5-tap clamp-to-edge Gaussian blur (Bug #13 fix: clamp, no wrap bleed). */
  std::vector<float> tmp(size_t(res) * res, 1.0f);
  static constexpr float kW[5] = {0.06136f, 0.24477f, 0.38774f, 0.24477f, 0.06136f};
  threading::parallel_for(IndexRange(res), 16, [&](const IndexRange y_range) {
    for (const int y : y_range) {
      const float *src = raw.data() + size_t(y) * res;
      float *dst = tmp.data() + size_t(y) * res;
      for (int x = 0; x < res; x++) {
        float acc = 0.0f;
        for (int k = -2; k <= 2; k++) {
          int cx = std::clamp(x + k, 0, res - 1);
          acc += src[cx] * kW[k + 2];
        }
        dst[x] = acc;
      }
    }
  });
  threading::parallel_for(IndexRange(res), 16, [&](const IndexRange y_range) {
    for (const int y : y_range) {
      float *dst = r_transmittance_out + size_t(y) * res;
      for (int x = 0; x < res; x++) {
        float acc = 0.0f;
        for (int k = -2; k <= 2; k++) {
          int cy = std::clamp(y + k, 0, res - 1);
          acc += tmp[size_t(cy) * res + x] * kW[k + 2];
        }
        dst[x] = std::clamp(acc, 0.0f, 1.0f);
      }
    }
  });
}

/* -------------------------------------------------------------------- */
/* Multi-Layer Expanse Cloud System (Custom Layers + World Compositor)  */
/* -------------------------------------------------------------------- */

bool BKE_world_expanse_has_any_clouds(const World *world)
{
  if (world == nullptr) {
    return false;
  }
  const WorldVisualEnv &ve = world->visual_env;
  if ((ve.override_flags & WO_VE_OV_VOL_CLOUDS) != 0 && (ve.flags & WO_VE_EN_VOL_CLOUDS) != 0 &&
      ve.vc_density > 1e-4f && ve.vc_coverage > 1e-3f)
  {
    return true;
  }
  for (const WorldCloudLayer &layer_ref : world->cloud_layers) {
    const WorldCloudLayer *layer = &layer_ref;
    if ((layer->flags & WO_CLOUD_LF_ENABLED) != 0 && layer->density > 1e-4f) {
      return true;
    }
  }
  return false;
}

bool BKE_world_expanse_has_any_cloud_shadows(const World *world)
{
  if (world == nullptr) {
    return false;
  }
  const WorldVisualEnv &ve = world->visual_env;
  if ((ve.override_flags & WO_VE_OV_VOL_CLOUDS) != 0 && (ve.flags & WO_VE_EN_VOL_CLOUDS) != 0 &&
      (ve.flags & WO_VE_VC_CLOUD_SHADOWS) != 0 && ve.vc_cloud_shadow_strength > 1e-4f &&
      ve.vc_density > 1e-4f && ve.vc_coverage > 1e-3f)
  {
    return true;
  }
  for (const WorldCloudLayer &layer_ref : world->cloud_layers) {
    const WorldCloudLayer *layer = &layer_ref;
    if ((layer->flags & WO_CLOUD_LF_ENABLED) != 0 &&
        (layer->flags & WO_CLOUD_LF_CAST_SHADOWS) != 0 && layer->max_shadow_intensity > 1e-4f &&
        layer->density > 1e-4f)
    {
      return true;
    }
  }
  return false;
}

uint64_t BKE_world_expanse_world_clouds_hash(const World &world,
                                             const float sun_dir[3],
                                             const float sun_color[3],
                                             float sun_energy,
                                             float time_sec,
                                             float cam_alt_m)
{
  uint64_t h = BKE_world_expanse_clouds_hash(
      world.visual_env, sun_dir, sun_color, sun_energy, time_sec, cam_alt_m);
  auto mix_u32 = [&](uint32_t v) {
    h ^= uint64_t(v);
    h *= 1099511628211ULL;
  };
  auto mix_f = [&](float f) {
    uint32_t u = 0;
    memcpy(&u, &f, sizeof(u));
    mix_u32(u);
  };
  int count = 0;
  for (const WorldCloudLayer &l_ref : world.cloud_layers) {
    const WorldCloudLayer *l = &l_ref;
    if (count++ >= MAX_WORLD_CLOUD_LAYERS) {
      break;
    }
    mix_u32(uint32_t(l->type));
    mix_u32(uint32_t(l->flags));
    mix_u32(uint32_t(l->quality));
    mix_f(l->altitude);
    mix_f(l->thickness);
    mix_f(l->extent[0]);
    mix_f(l->extent[1]);
    mix_f(l->attenuation_distance);
    mix_f(l->attenuation_bias);
    mix_f(l->ramp_up[0]);
    mix_f(l->ramp_up[1]);
    mix_f(l->shape_scale);
    mix_f(l->detail_scale);
    mix_f(l->coverage_intensity);
    mix_f(l->structure_intensity);
    mix_f(l->structure_multiply);
    mix_f(l->detail_intensity);
    mix_f(l->detail_multiply);
    mix_f(l->base_warp_intensity);
    mix_f(l->detail_warp_intensity);
    mix_f(l->wind_skew[0]);
    mix_f(l->wind_skew[1]);
    mix_f(l->density);
    mix_f(l->anisotropy);
    mix_f(l->extinction_color[0]);
    mix_f(l->extinction_color[1]);
    mix_f(l->extinction_color[2]);
    mix_f(l->scattering_color[0]);
    mix_f(l->scattering_color[1]);
    mix_f(l->scattering_color[2]);
    mix_f(l->silver_intensity);
    mix_f(l->silver_spread);
    mix_f(l->ambient_height_range[0]);
    mix_f(l->ambient_height_range[1]);
    mix_f(l->ambient_strength_range[0]);
    mix_f(l->ambient_strength_range[1]);
    mix_f(l->light_pollution_dimmer);
    mix_f(l->max_self_shadow_distance);
    mix_f(l->shadow_persistence);
    mix_f(l->ms_bias);
    mix_f(l->ms_receptive_field);
    mix_f(l->ms_multiplier);
    mix_f(l->max_shadow_intensity);
    mix_f(l->stochastic_scale);
    mix_f(l->macro_warp_strength);
    mix_f(l->macro_warp_scale);
    mix_f(l->rotation_jitter);
    mix_f(l->detail_fade_min);
    mix_f(l->detail_fade_max);
    mix_u32(uint32_t(l->plane_tile));
    mix_u32(uint32_t(uintptr_t(l->plane_texture) & 0xFFFFFFFFu));
    float lut[32];
    BKE_world_cloud_layer_build_height_lut(*l, lut);
    for (int i = 0; i < 32; i++) {
      mix_f(lut[i]);
    }
    for (int s = 0; s < WO_CLOUD_NOISE_SLOT_COUNT; s++) {
      const WorldCloudNoiseSlot &ns = l->noise_slots[s];
      mix_u32(uint32_t(ns.source));
      mix_u32(uint32_t(ns.noise_type));
      mix_f(ns.scale[0]);
      mix_f(ns.scale[1]);
      mix_u32(uint32_t(ns.octaves));
      mix_f(ns.octave_scale);
      mix_f(ns.octave_multiplier);
      mix_u32(uint32_t(ns.tile));
      mix_f(ns.velocity[0]);
      mix_f(ns.velocity[1]);
      mix_f(ns.velocity[2]);
      mix_f(ns.offset[0]);
      mix_f(ns.offset[1]);
      mix_f(ns.offset[2]);
      mix_u32(uint32_t(uintptr_t(ns.image) & 0xFFFFFFFFu));
    }
  }
  return h;
}

static inline float3 layer_slot_drift(const WorldCloudLayer &layer, int slot_idx, float time_sec)
{
  const WorldCloudNoiseSlot &s = layer.noise_slots[slot_idx];
  if ((layer.flags & WO_CLOUD_LF_USE_OFFSET) != 0) {
    return float3(s.offset[0], s.offset[1], s.offset[2]);
  }
  return float3(s.velocity[0] * time_sec, s.velocity[1] * time_sec, s.velocity[2] * time_sec);
}

static inline float layer_horizontal_atten(const WorldCloudLayer &layer, float2 rel_xy)
{
  float dist = math::length(rel_xy);
  float att = std::exp(-std::max(dist - std::max(layer.attenuation_bias, 0.0f), 0.0f) /
                       std::max(layer.attenuation_distance, 100.0f));
  if (layer.ramp_up[1] > layer.ramp_up[0] + 1e-3f) {
    att *= smoothstep_f(layer.ramp_up[0], layer.ramp_up[1], dist);
  }
  if ((layer.flags & WO_CLOUD_LF_INFINITE_EXTENT) == 0) {
    float ex = std::max(layer.extent[0] * 0.5f, 100.0f);
    float ey = std::max(layer.extent[1] * 0.5f, 100.0f);
    float fx = 1.0f - smoothstep_f(ex * 0.8f, ex, std::fabs(rel_xy.x));
    float fy = 1.0f - smoothstep_f(ey * 0.8f, ey, std::fabs(rel_xy.y));
    att *= fx * fy;
  }
  return att;
}

static float sample_custom_layer_density_3d(const WorldCloudLayer &layer,
                                            const ExpanseLayerTextures &tex,
                                            const float height_lut_rg[32],
                                            float3 p_world,
                                            float time_sec,
                                            float horz_atten,
                                            float detail_fade,
                                            int detail_level)
{
  const bool curved = (layer.flags & WO_CLOUD_LF_CURVED) != 0;
  const float bottom_alt = std::max(layer.altitude, 10.0f);
  const float thickness = std::max(layer.thickness, 20.0f);
  const float inv_thickness = 1.0f / thickness;

  float h = 0.0f;
  if (curved) {
    float3 p_planet = p_world + float3(0.0f, 0.0f, EXPANSE_PLANET_RADIUS_M);
    h = (math::length(p_planet) - (EXPANSE_PLANET_RADIUS_M + bottom_alt)) * inv_thickness;
  }
  else {
    h = (p_world.z - bottom_alt) * inv_thickness;
  }
  if (h <= 0.0f || h >= 1.0f) {
    return 0.0f;
  }

  float2 lut = sample_height_lut(height_lut_rg, h);
  float density_grad = lut.x;
  float cov_grad = lut.y;
  if (density_grad <= 1e-4f || cov_grad <= 1e-4f) {
    return 0.0f;
  }

  const float shape_scale = std::max(layer.shape_scale, 1e-5f);
  const float detail_scale = std::max(layer.detail_scale, 1e-5f);
  const bool stoch_cov = (layer.flags & WO_CLOUD_LF_STOCHASTIC_COV) != 0;
  const bool stoch_base = (layer.flags & WO_CLOUD_LF_STOCHASTIC_BASE) != 0;
  const float stoch_scale = std::max(layer.stochastic_scale, 1.0f);
  const float mw_strength = std::clamp(layer.macro_warp_strength, 0.0f, 1.0f);
  const float mw_scale = std::clamp(layer.macro_warp_scale, 0.05f, 2.0f);
  const float rot_jitter = std::clamp(layer.rotation_jitter, 0.0f, 1.0f);

  float2 skew_xy(layer.wind_skew[0] * h * thickness * 0.5f,
                 layer.wind_skew[1] * h * thickness * 0.5f);
  float3 d_cov = layer_slot_drift(layer, WO_CLOUD_NOISE_COVERAGE, time_sec);
  float3 d_base = layer_slot_drift(layer, WO_CLOUD_NOISE_BASE, time_sec);
  float2 p_cov_xy(p_world.x + d_cov.x - skew_xy.x, p_world.y + d_cov.y - skew_xy.y);

  const float cov_tile = float(std::max(layer.noise_slots[WO_CLOUD_NOISE_COVERAGE].tile, 1));
  const float cov_scale = shape_scale * 0.22f * cov_tile;
  float2 cov_uv0(p_cov_xy.x * cov_scale, p_cov_xy.y * cov_scale);
  float2 cov_uv1((p_cov_xy.x * 0.809f - p_cov_xy.y * 0.588f) * (cov_scale * mw_scale) + 0.37f,
                 (p_cov_xy.x * 0.588f + p_cov_xy.y * 0.809f) * (cov_scale * mw_scale) + 0.71f);
  const ExpanseSlotTexture &t_cov = *tex.slots[WO_CLOUD_NOISE_COVERAGE];
  float cov_s0 = sample_2d_slot(t_cov, cov_uv0, stoch_cov, stoch_scale, rot_jitter);
  float cov_s1 = sample_2d_slot(t_cov, cov_uv1, false, 1.0f, 0.0f);
  float cov_sample = cov_s0 * 0.68f + cov_s1 * 0.32f;

  float cov_i = std::clamp(layer.coverage_intensity, 0.0f, 1.0f);
  float cov = std::clamp((cov_i * cov_i) * (cov_sample * cov_grad) * 6.5f +
                             cov_i * cov_grad * 0.32f,
                         0.0f,
                         1.0f);
  if (cov <= 1e-4f) {
    return 0.0f;
  }

  const float base_tile = float(std::max(layer.noise_slots[WO_CLOUD_NOISE_BASE].tile, 1));
  float2 p_base_xy(p_world.x + d_base.x - skew_xy.x, p_world.y + d_base.y - skew_xy.y);
  float3 base_uvw(p_base_xy.x * shape_scale * base_tile + (cov_s1 - 0.5f) * mw_strength,
                  p_base_xy.y * shape_scale * base_tile + ((cov_s0 - cov_s1) * 0.5f) * mw_strength,
                  (h * thickness + d_base.z) * shape_scale * base_tile);
  if (layer.base_warp_intensity > 1e-4f) {
    float3 d_bw = layer_slot_drift(layer, WO_CLOUD_NOISE_BASE_WARP, time_sec);
    float bw_tile = float(std::max(layer.noise_slots[WO_CLOUD_NOISE_BASE_WARP].tile, 1));
    float3 bw_uvw = (base_uvw + d_bw * shape_scale) * (0.85f * bw_tile);
    float3 warp = sample_3d_slot_curl(*tex.slots[WO_CLOUD_NOISE_BASE_WARP], bw_uvw);
    base_uvw += warp * (layer.base_warp_intensity * 0.28f);
  }
  float base_val = sample_3d_slot(
      *tex.slots[WO_CLOUD_NOISE_BASE], base_uvw, stoch_base, stoch_scale, rot_jitter);
  float low_lod = std::clamp(remap_f(base_val, 1.0f - cov, 1.0f, 0.0f, 1.0f), 0.0f, 1.0f) *
                  density_grad * horz_atten;
  if (low_lod <= layer.media_zero_threshold || detail_level == 0 || detail_fade <= 0.01f) {
    return low_lod;
  }

  float3 d_str = layer_slot_drift(layer, WO_CLOUD_NOISE_STRUCTURE, time_sec);
  float str_tile = float(std::max(layer.noise_slots[WO_CLOUD_NOISE_STRUCTURE].tile, 1));
  float3 struct_uvw = base_uvw * (2.35f * str_tile) + d_str * (shape_scale * 0.35f);
  float struct_val = sample_3d_slot(*tex.slots[WO_CLOUD_NOISE_STRUCTURE], struct_uvw, false, 1.0f, 0.0f);
  float med_lod = low_lod;
  float str_i = layer.structure_intensity * detail_fade;
  float str_m = layer.structure_multiply * detail_fade;
  if (str_i > 1e-4f) {
    float erode = str_i * (1.0f - struct_val) * density_grad * horz_atten;
    med_lod = std::clamp(remap_f(med_lod, erode, 1.0f, 0.0f, 1.0f), 0.0f, 1.0f);
  }
  if (str_m > 1e-4f && med_lod > 1e-4f) {
    med_lod *= std::pow(std::max(struct_val, 1e-4f), 2.5f * str_m);
  }
  if (med_lod <= layer.media_zero_threshold || detail_level == 1) {
    return med_lod;
  }

  float3 d_det = layer_slot_drift(layer, WO_CLOUD_NOISE_DETAIL, time_sec);
  float det_tile = float(std::max(layer.noise_slots[WO_CLOUD_NOISE_DETAIL].tile, 1));
  float3 det_uvw((p_world.x + d_det.x - skew_xy.x) * detail_scale * det_tile,
                 (p_world.y + d_det.y - skew_xy.y) * detail_scale * det_tile,
                 (h * thickness + d_det.z) * detail_scale * det_tile);
  if (layer.detail_warp_intensity > 1e-4f) {
    float3 d_dw = layer_slot_drift(layer, WO_CLOUD_NOISE_DETAIL_WARP, time_sec);
    float dw_tile = float(std::max(layer.noise_slots[WO_CLOUD_NOISE_DETAIL_WARP].tile, 1));
    float3 dw_uvw = (det_uvw + d_dw * detail_scale) * (0.5f * dw_tile);
    float3 dwarp = sample_3d_slot_curl(*tex.slots[WO_CLOUD_NOISE_DETAIL_WARP], dw_uvw);
    det_uvw += dwarp * (layer.detail_warp_intensity * 0.25f);
  }
  float det_val = sample_3d_slot(*tex.slots[WO_CLOUD_NOISE_DETAIL], det_uvw, false, 1.0f, 0.0f);
  float hi_lod = med_lod;
  float det_i = layer.detail_intensity * detail_fade;
  float det_m = layer.detail_multiply * detail_fade;
  if (det_i > 1e-4f) {
    float erode_d = det_i * det_val * density_grad * horz_atten;
    hi_lod = std::clamp(remap_f(hi_lod, erode_d, 1.0f, 0.0f, 1.0f), 0.0f, 1.0f);
  }
  if (det_m > 1e-4f && hi_lod > 1e-4f) {
    hi_lod *= std::pow(std::max(1.0f - det_val, 1e-4f), 2.0f * det_m);
  }
  return hi_lod;
}

static float sample_custom_plane_density_2d(const WorldCloudLayer &layer,
                                            const ExpanseLayerTextures &tex,
                                            float2 p_xy,
                                            float time_sec,
                                            float horz_atten,
                                            float detail_fade)
{
  const float shape_scale = std::max(layer.shape_scale, 1e-5f);
  const float detail_scale = std::max(layer.detail_scale, 1e-5f);
  const bool stoch_cov = (layer.flags & WO_CLOUD_LF_STOCHASTIC_COV) != 0;
  const bool stoch_base = (layer.flags & WO_CLOUD_LF_STOCHASTIC_BASE) != 0;
  const float stoch_scale = std::max(layer.stochastic_scale, 1.0f);
  const float mw_strength = std::clamp(layer.macro_warp_strength, 0.0f, 1.0f);
  const float mw_scale = std::clamp(layer.macro_warp_scale, 0.05f, 2.0f);
  const float rot_jitter = std::clamp(layer.rotation_jitter, 0.0f, 1.0f);

  if (layer.type == WO_CLOUD_LAYER_TEX_PLANE) {
    float3 d0 = layer_slot_drift(layer, WO_CLOUD_NOISE_BASE, time_sec);
    float tile = float(std::max(layer.plane_tile, 1));
    float2 uv((p_xy.x + d0.x) * shape_scale * tile, (p_xy.y + d0.y) * shape_scale * tile);
    float val = sample_2d_slot(
        *tex.plane_tex, uv, stoch_base || stoch_cov, stoch_scale, rot_jitter);
    return std::clamp(val, 0.0f, 1.0f) * horz_atten;
  }

  /* Procedural Cloud Plane (2D 6-slot Expanse cascade). */
  float3 d_cov = layer_slot_drift(layer, WO_CLOUD_NOISE_COVERAGE, time_sec);
  float3 d_base = layer_slot_drift(layer, WO_CLOUD_NOISE_BASE, time_sec);
  float cov_tile = float(std::max(layer.noise_slots[WO_CLOUD_NOISE_COVERAGE].tile, 1));
  float cov_scale = shape_scale * 0.28f * cov_tile;
  float2 p_cov(p_xy.x + d_cov.x, p_xy.y + d_cov.y);
  float2 cov_uv0 = p_cov * cov_scale;
  float2 cov_uv1((p_cov.x * 0.809f - p_cov.y * 0.588f) * (cov_scale * mw_scale) + 0.37f,
                 (p_cov.x * 0.588f + p_cov.y * 0.809f) * (cov_scale * mw_scale) + 0.71f);
  const ExpanseSlotTexture &t_cov = *tex.slots[WO_CLOUD_NOISE_COVERAGE];
  float cov_s0 = sample_2d_slot(t_cov, cov_uv0, stoch_cov, stoch_scale, rot_jitter);
  float cov_s1 = sample_2d_slot(t_cov, cov_uv1, false, 1.0f, 0.0f);
  float cov_sample = cov_s0 * 0.68f + cov_s1 * 0.32f;

  float cov_i = std::clamp(layer.coverage_intensity, 0.0f, 1.0f);
  float cov = std::clamp(cov_i * cov_i * cov_sample * 5.2f + cov_i * 0.25f, 0.0f, 1.0f);
  if (cov <= 1e-4f) {
    return 0.0f;
  }

  float base_tile = float(std::max(layer.noise_slots[WO_CLOUD_NOISE_BASE].tile, 1));
  float2 base_uv((p_xy.x + d_base.x) * shape_scale * base_tile + (cov_s1 - 0.5f) * mw_strength,
                 (p_xy.y + d_base.y) * shape_scale * base_tile +
                     ((cov_s0 - cov_s1) * 0.5f) * mw_strength);
  if (layer.base_warp_intensity > 1e-4f) {
    float3 d_bw = layer_slot_drift(layer, WO_CLOUD_NOISE_BASE_WARP, time_sec);
    float bw_tile = float(std::max(layer.noise_slots[WO_CLOUD_NOISE_BASE_WARP].tile, 1));
    float3 w2 = sample_2d_slot_curl(*tex.slots[WO_CLOUD_NOISE_BASE_WARP],
                                    (base_uv + float2(d_bw.x, d_bw.y) * shape_scale) *
                                        (0.85f * bw_tile));
    base_uv += float2(w2.x, w2.y) * (layer.base_warp_intensity * 0.28f);
  }
  float base_val = sample_2d_slot(
      *tex.slots[WO_CLOUD_NOISE_BASE], base_uv, stoch_base, stoch_scale, rot_jitter);
  float d = std::clamp(remap_f(base_val, 1.0f - cov, 1.0f, 0.0f, 1.0f), 0.0f, 1.0f) * horz_atten;
  if (d <= 1e-4f || detail_fade <= 0.01f) {
    return d;
  }
  float str_i = layer.structure_intensity * detail_fade;
  float str_m = layer.structure_multiply * detail_fade;
  if (str_i > 1e-4f || str_m > 1e-4f) {
    float3 d_str = layer_slot_drift(layer, WO_CLOUD_NOISE_STRUCTURE, time_sec);
    float str_tile = float(std::max(layer.noise_slots[WO_CLOUD_NOISE_STRUCTURE].tile, 1));
    float sv = sample_2d_slot(*tex.slots[WO_CLOUD_NOISE_STRUCTURE],
                              base_uv * (2.2f * str_tile) + float2(d_str.x, d_str.y) * shape_scale,
                              false,
                              1.0f,
                              0.0f);
    if (str_i > 1e-4f) {
      d = std::clamp(remap_f(d, str_i * (1.0f - sv) * horz_atten, 1.0f, 0.0f, 1.0f), 0.0f, 1.0f);
    }
    if (str_m > 1e-4f && d > 1e-4f) {
      d *= std::pow(std::max(sv, 1e-4f), 2.5f * str_m);
    }
  }
  float det_i = layer.detail_intensity * detail_fade;
  float det_m = layer.detail_multiply * detail_fade;
  if (d > 1e-4f && (det_i > 1e-4f || det_m > 1e-4f)) {
    float3 d_det = layer_slot_drift(layer, WO_CLOUD_NOISE_DETAIL, time_sec);
    float det_tile = float(std::max(layer.noise_slots[WO_CLOUD_NOISE_DETAIL].tile, 1));
    float2 duv((p_xy.x + d_det.x) * detail_scale * det_tile,
               (p_xy.y + d_det.y) * detail_scale * det_tile);
    if (layer.detail_warp_intensity > 1e-4f) {
      float3 dw = sample_2d_slot_curl(*tex.slots[WO_CLOUD_NOISE_DETAIL_WARP], duv * 0.5f);
      duv += float2(dw.x, dw.y) * (layer.detail_warp_intensity * 0.25f);
    }
    float dv = sample_2d_slot(*tex.slots[WO_CLOUD_NOISE_DETAIL], duv, false, 1.0f, 0.0f);
    if (det_i > 1e-4f) {
      d = std::clamp(remap_f(d, det_i * dv * horz_atten, 1.0f, 0.0f, 1.0f), 0.0f, 1.0f);
    }
    if (det_m > 1e-4f && d > 1e-4f) {
      d *= std::pow(std::max(1.0f - dv, 1e-4f), 2.0f * det_m);
    }
  }
  return d;
}

void BKE_world_expanse_layer_eval_ray(const WorldCloudLayer &layer,
                                      const ExpanseLayerTextures &tex,
                                      const float height_lut_rg[32],
                                      const float ray_origin[3],
                                      const float ray_dir[3],
                                      const float sun_dir_in[3],
                                      const float sun_color_in[3],
                                      float sun_energy,
                                      const float sky_ambient_in[3],
                                      const float ground_color_in[3],
                                      float time_sec,
                                      float r_radiance[3],
                                      float *r_transmittance,
                                      float *r_hit_depth)
{
  r_radiance[0] = r_radiance[1] = r_radiance[2] = 0.0f;
  *r_transmittance = 1.0f;
  if (r_hit_depth) {
    *r_hit_depth = 1e7f;
  }
  if ((layer.flags & WO_CLOUD_LF_ENABLED) == 0 || layer.density <= 1e-4f) {
    return;
  }

  float3 ro(ray_origin[0], ray_origin[1], ray_origin[2]);
  float3 rd = math::normalize(float3(ray_dir[0], ray_dir[1], ray_dir[2]));
  float3 sun_dir = math::normalize(float3(sun_dir_in[0], sun_dir_in[1], sun_dir_in[2]));
  float3 ext_col(std::max(layer.extinction_color[0], 0.01f),
                 std::max(layer.extinction_color[1], 0.01f),
                 std::max(layer.extinction_color[2], 0.01f));
  float3 scat_col(std::max(layer.scattering_color[0], 0.0f),
                  std::max(layer.scattering_color[1], 0.0f),
                  std::max(layer.scattering_color[2], 0.0f));
  float3 albedo = scat_col / ext_col;
  float3 sun_col = float3(sun_color_in[0], sun_color_in[1], sun_color_in[2]) * albedo *
                   std::max(sun_energy, 0.0f);
  float3 sky_amb = float3(sky_ambient_in[0], sky_ambient_in[1], sky_ambient_in[2]) * albedo *
                   std::clamp(layer.light_pollution_dimmer, 0.0f, 2.0f);
  float3 ground_bounce(ground_color_in[0], ground_color_in[1], ground_color_in[2]);

  const float cos_theta = math::dot(rd, sun_dir);
  const float g_main = std::clamp(layer.anisotropy, -0.5f, 0.92f);
  const float g_silver = std::clamp(1.0f - layer.silver_spread * 0.45f, 0.55f, 0.96f);
  const float silver_i = std::max(layer.silver_intensity, 0.0f);
  const float phase_0 = std::max(hg_phase(cos_theta, g_main),
                                 silver_i * hg_phase(cos_theta, g_silver));
  const float phase_1 = hg_phase(cos_theta, g_main * 0.50f);
  const float phase_2 = hg_phase(cos_theta, g_main * 0.25f);
  const float phase_3 = 1.0f / (4.0f * float(M_PI));

  const float sun_horizon = smoothstep_f(-0.06f, 0.12f, sun_dir.z);
  const bool curved = (layer.flags & WO_CLOUD_LF_CURVED) != 0;
  const float alt = std::max(layer.altitude, 10.0f);
  const float df_min = std::max(layer.detail_fade_min, 0.0f);
  const float df_max = std::max(layer.detail_fade_max, df_min + 1.0f);

  /* --- 2D Plane Path (Procedural Plane or Texture Plane) --- */
  if (layer.type == WO_CLOUD_LAYER_PROC_PLANE || layer.type == WO_CLOUD_LAYER_TEX_PLANE) {
    float t_hit = -1.0f;
    if (curved) {
      float3 ro_p = ro + float3(0.0f, 0.0f, EXPANSE_PLANET_RADIUS_M);
      float r_c = EXPANSE_PLANET_RADIUS_M + alt;
      float b = math::dot(ro_p, rd);
      float c = math::dot(ro_p, ro_p) - r_c * r_c;
      float disc = b * b - c;
      if (disc <= 0.0f) {
        return;
      }
      float sq = std::sqrt(disc);
      float t0 = -b - sq;
      float t1 = -b + sq;
      t_hit = (t0 > 0.0f) ? t0 : t1;
    }
    else {
      if (std::fabs(rd.z) < 1e-4f) {
        return;
      }
      t_hit = (alt - ro.z) / rd.z;
    }
    if (t_hit <= 0.0f || t_hit > 180000.0f) {
      return;
    }
    float3 hit_p = ro + rd * t_hit;
    float2 rel_xy(hit_p.x - ro.x, hit_p.y - ro.y);
    float horz_dist = math::length(rel_xy);
    float horz_atten = layer_horizontal_atten(layer, rel_xy);
    if (horz_atten <= 1e-4f) {
      return;
    }
    float detail_fade = 1.0f - smoothstep_f(df_min, df_max, horz_dist);
    float d = sample_custom_plane_density_2d(
        layer, tex, float2(hit_p.x, hit_p.y), time_sec, horz_atten, detail_fade);
    if (d <= 1e-4f) {
      return;
    }
    float od = d * layer.density * 1.4f;
    float T = std::exp(-od);
    float sun_od = 0.0f;
    if ((layer.flags & WO_CLOUD_LF_SELF_SHADOWING) != 0 && sun_horizon > 1e-3f && sun_energy > 1e-4f)
    {
      float2 sh_step = float2(sun_dir.x, sun_dir.y) * (std::max(layer.max_self_shadow_distance, 100.0f) * 0.15f);
      float d_sh = sample_custom_plane_density_2d(
          layer, tex, float2(hit_p.x + sh_step.x, hit_p.y + sh_step.y), time_sec, horz_atten, detail_fade);
      sun_od = d_sh * layer.density * 2.2f * std::clamp(layer.shadow_persistence, 0.02f, 1.0f);
    }
    float scatter_sun = std::exp(-sun_od) * phase_0;
    float3 lit = sun_col * (scatter_sun * sun_horizon * 2.6f) +
                 sky_amb * layer.ambient_strength_range[1];
    float3 rad = lit * (1.0f - T);
    if (T < 0.06f) {
      T *= smoothstep_f(0.018f, 0.06f, T);
    }
    r_radiance[0] = std::max(rad.x, 0.0f);
    r_radiance[1] = std::max(rad.y, 0.0f);
    r_radiance[2] = std::max(rad.z, 0.0f);
    *r_transmittance = std::clamp(T, 0.0f, 1.0f);
    if (r_hit_depth) {
      *r_hit_depth = t_hit;
    }
    return;
  }

  /* --- 3D Volumetric Path (Procedural Volume & Creative Volume) --- */
  const float thickness = std::max(layer.thickness, 20.0f);
  float seg_start[2], seg_end[2];
  int seg_count = 0;
  if (curved) {
    float3 ro_planet = ro + float3(0.0f, 0.0f, EXPANSE_PLANET_RADIUS_M);
    seg_count = intersect_cloud_shell(ro_planet,
                                      rd,
                                      EXPANSE_PLANET_RADIUS_M + alt,
                                      EXPANSE_PLANET_RADIUS_M + alt + thickness,
                                      seg_start,
                                      seg_end);
  }
  else {
    /* Flat slab intersection z in [alt, alt + thickness]. */
    if (std::fabs(rd.z) < 1e-5f) {
      if (ro.z >= alt && ro.z <= alt + thickness) {
        seg_start[0] = 0.0f;
        seg_end[0] = std::max(layer.max_flythrough_distance, 10000.0f);
        seg_count = 1;
      }
    }
    else {
      float t_a = (alt - ro.z) / rd.z;
      float t_b = (alt + thickness - ro.z) / rd.z;
      float t_min = std::max(std::min(t_a, t_b), 0.0f);
      float t_max = std::max(t_a, t_b);
      if (t_max > t_min + 1.0f) {
        seg_start[0] = t_min;
        seg_end[0] = std::min(t_max, t_min + 90000.0f);
        seg_count = 1;
      }
    }
  }
  if (seg_count == 0) {
    return;
  }

  const float extinction_scale = layer.density * 0.035f;
  const float ms_rf = std::max(layer.ms_receptive_field, 0.0f);
  const float ms_a = std::clamp(layer.ms_multiplier, 0.0f, 0.95f);
  const float ms_b = std::clamp(layer.shadow_persistence, 0.02f, 1.0f);
  const int max_steps = std::clamp(layer.detail_step_range[1], 16, 160);
  const bool do_self_sh = (layer.flags & WO_CLOUD_LF_SELF_SHADOWING) != 0;
  const bool do_amb_sh = (layer.flags & WO_CLOUD_LF_AMBIENT_SHADOWING) != 0;
  const float sh_dist_max = std::min(std::max(layer.max_self_shadow_distance, 50.0f), thickness * 2.0f);
  static constexpr float kShadowFracs[4] = {0.06f, 0.18f, 0.42f, 0.85f};
  static constexpr float kShadowWeights[4] = {0.08f, 0.16f, 0.28f, 0.48f};

  float3 accum_rad(0.0f);
  float transmittance = 1.0f;
  float t_weighted = 0.0f;
  float w_sum = 0.0f;

  for (int seg = 0; seg < seg_count && transmittance > layer.transmittance_zero_threshold; seg++) {
    float t0 = seg_start[seg];
    float t1 = std::min(seg_end[seg], t0 + 90000.0f);
    float seg_len = t1 - t0;
    if (seg_len <= 1.0f) {
      continue;
    }
    int steps = (seg_count == 1) ? max_steps : std::max(12, max_steps / 2);
    float step_len = seg_len / float(steps);
    float t = t0 + step_len * 0.5f;

    for (int s = 0; s < steps && transmittance > layer.transmittance_zero_threshold;
         s++, t += step_len)
    {
      float3 p = ro + rd * t;
      float2 rel_xy(p.x - ro.x, p.y - ro.y);
      float horz_dist = math::length(rel_xy);
      float horz_atten = layer_horizontal_atten(layer, rel_xy);
      if (horz_atten <= 0.01f) {
        if ((layer.flags & WO_CLOUD_LF_INFINITE_EXTENT) != 0 &&
            horz_dist > layer.attenuation_bias + layer.attenuation_distance * 4.0f)
        {
          break;
        }
        continue;
      }
      float detail_fade = 1.0f - smoothstep_f(df_min, df_max, horz_dist);

      float low_d = sample_custom_layer_density_3d(
          layer, tex, height_lut_rg, p, time_sec, horz_atten, detail_fade, 0);
      if (low_d <= layer.media_zero_threshold) {
        continue;
      }
      float d = sample_custom_layer_density_3d(
          layer, tex, height_lut_rg, p, time_sec, horz_atten, detail_fade, 2);
      if (d <= layer.media_zero_threshold) {
        continue;
      }

      float sigma_t = d * extinction_scale;
      float step_od = sigma_t * step_len;
      float step_T = std::exp(-step_od);

      float sun_od = 0.0f;
      if (do_self_sh && sun_horizon > 1e-3f && sun_energy > 1e-4f) {
        for (int k = 0; k < 4; k++) {
          float3 sp = p + sun_dir * (kShadowFracs[k] * sh_dist_max);
          int sh_lod = (k < 2) ? 1 : 0;
          float sd = sample_custom_layer_density_3d(
              layer, tex, height_lut_rg, sp, time_sec, horz_atten, detail_fade, sh_lod);
          sun_od += sd * extinction_scale * (kShadowWeights[k] * sh_dist_max);
        }
      }

      float scatter_sun = std::exp(-sun_od) * phase_0;
      if (ms_rf > 1e-4f) {
        float ms = ms_a * std::exp(-sun_od * ms_b) * phase_1 +
                   (ms_a * ms_a) * std::exp(-sun_od * (ms_b * ms_b)) * phase_2 +
                   (ms_a * ms_a * ms_a) * std::exp(-sun_od * (ms_b * ms_b * ms_b)) * phase_3;
        scatter_sun += ms_rf * std::max(ms + layer.ms_bias * 0.1f, 0.0f);
      }
      float powder = 1.0f - 0.65f * std::exp(-sun_od * 2.0f);
      float powder_blend = 1.0f + (powder - 1.0f) * std::clamp(0.5f - 0.5f * cos_theta, 0.0f, 1.0f);

      float h_norm = curved ?
                         std::clamp((math::length(p + float3(0.0f, 0.0f, EXPANSE_PLANET_RADIUS_M)) -
                                     (EXPANSE_PLANET_RADIUS_M + alt)) /
                                        thickness,
                                    0.0f,
                                    1.0f) :
                         std::clamp((p.z - alt) / thickness, 0.0f, 1.0f);
      float amb_t = smoothstep_f(layer.ambient_height_range[0],
                                 std::max(layer.ambient_height_range[1], layer.ambient_height_range[0] + 1e-3f),
                                 h_norm);
      float amb_height = layer.ambient_strength_range[0] +
                         (layer.ambient_strength_range[1] - layer.ambient_strength_range[0]) * amb_t;
      if (do_amb_sh) {
        amb_height *= std::exp(-d * 0.45f);
      }
      float3 ground_lit = ground_bounce * ((1.0f - h_norm) * 0.18f * sun_horizon);
      float3 S = sun_col * (scatter_sun * powder_blend * sun_horizon * 3.2f) +
                 sky_amb * amb_height + ground_lit;

      float dT = transmittance * (1.0f - step_T);
      accum_rad += S * dT;
      t_weighted += t * dT;
      w_sum += dT;
      transmittance *= step_T;
    }
  }

  if (transmittance < 0.06f) {
    transmittance *= smoothstep_f(0.018f, 0.06f, transmittance);
  }
  r_radiance[0] = std::max(accum_rad.x, 0.0f);
  r_radiance[1] = std::max(accum_rad.y, 0.0f);
  r_radiance[2] = std::max(accum_rad.z, 0.0f);
  *r_transmittance = std::clamp(transmittance, 0.0f, 1.0f);
  if (r_hit_depth) {
    *r_hit_depth = (w_sum > 1e-5f) ? (t_weighted / w_sum) : 1e7f;
  }
}

void BKE_world_expanse_world_eval_envmap(const World &world,
                                         const float sun_dir[3],
                                         const float sun_color[3],
                                         float sun_energy,
                                         const float sky_ambient[3],
                                         float time_sec,
                                         float cam_alt_m,
                                         bool apply_pbs_ap,
                                         int width,
                                         int height,
                                         float *r_rgba_out)
{
  (void)BKE_world_expanse_clouds_noise_get();

  const WorldVisualEnv &ve = world.visual_env;
  const bool base_on = (ve.override_flags & WO_VE_OV_VOL_CLOUDS) != 0 &&
                       (ve.flags & WO_VE_EN_VOL_CLOUDS) != 0 && ve.vc_density > 1e-4f &&
                       ve.vc_coverage > 1e-3f;

  struct ActiveLayerPrep {
    const WorldCloudLayer *layer = nullptr;
    ExpanseLayerTextures tex;
    float lut_rg[32];
  };
  std::vector<ActiveLayerPrep> layers;
  layers.reserve(MAX_WORLD_CLOUD_LAYERS);
  for (const WorldCloudLayer &l_ref : world.cloud_layers) {
    const WorldCloudLayer *l = &l_ref;
    if (int(layers.size()) >= MAX_WORLD_CLOUD_LAYERS) {
      break;
    }
    if ((l->flags & WO_CLOUD_LF_ENABLED) == 0 || l->density <= 1e-4f) {
      continue;
    }
    ActiveLayerPrep prep;
    prep.layer = l;
    /* Synchronous for Cycles so F12 renders final custom noise textures. */
    BKE_world_expanse_layer_textures_acquire(*l, false, prep.tex);
    BKE_world_cloud_layer_build_height_lut(*l, prep.lut_rg);
    layers.push_back(std::move(prep));
  }

  /* Fast path when no custom layers are active: identical to base envmap. */
  if (layers.empty()) {
    if (base_on) {
      BKE_world_expanse_clouds_eval_envmap(ve,
                                           sun_dir,
                                           sun_color,
                                           sun_energy,
                                           sky_ambient,
                                           time_sec,
                                           cam_alt_m,
                                           apply_pbs_ap,
                                           width,
                                           height,
                                           r_rgba_out);
    }
    else {
      for (size_t i = 0; i < size_t(width) * height; i++) {
        r_rgba_out[i * 4 + 0] = 0.0f;
        r_rgba_out[i * 4 + 1] = 0.0f;
        r_rgba_out[i * 4 + 2] = 0.0f;
        r_rgba_out[i * 4 + 3] = 1.0f;
      }
    }
    return;
  }

  float base_lut_rg[32];
  if (base_on) {
    BKE_world_expanse_clouds_build_height_lut(ve, base_lut_rg);
  }
  const WorldPbsAtmCoeffs atm = BKE_world_pbs_compute_atm(ve);
  const float ray_origin[3] = {0.0f, 0.0f, std::max(cam_alt_m, 0.0f)};

  threading::parallel_for(IndexRange(height), 4, [&](const IndexRange y_range) {
    struct RaySample {
      float rad[3] = {0.0f, 0.0f, 0.0f};
      float T = 1.0f;
      float depth = 1e30f;
    };
    RaySample samples[MAX_WORLD_CLOUD_LAYERS + 1];

    for (const int y : y_range) {
      const float v = (float(y) + 0.5f) / float(height);
      const float theta = (1.0f - v) * float(M_PI);
      const float sin_t = std::sin(theta);
      const float cos_t = std::cos(theta);

      for (int x = 0; x < width; x++) {
        float *dst = r_rgba_out + (size_t(y) * width + x) * 4;
        const float u = (float(x) + 0.5f) / float(width);
        const float phi = (0.5f - u) * (2.0f * float(M_PI));
        const float rd[3] = {sin_t * std::cos(phi), sin_t * std::sin(phi), cos_t};

        int n_samp = 0;
        if (base_on) {
          RaySample &rs = samples[n_samp++];
          rs.rad[0] = rs.rad[1] = rs.rad[2] = 0.0f;
          rs.T = 1.0f;
          rs.depth = 1e30f;
          BKE_world_expanse_clouds_eval_ray(ve,
                                            base_lut_rg,
                                            ray_origin,
                                            rd,
                                            sun_dir,
                                            sun_color,
                                            sun_energy,
                                            sky_ambient,
                                            time_sec,
                                            rs.rad,
                                            &rs.T,
                                            &rs.depth);
        }
        for (const ActiveLayerPrep &prep : layers) {
          RaySample &rs = samples[n_samp++];
          rs.rad[0] = rs.rad[1] = rs.rad[2] = 0.0f;
          rs.T = 1.0f;
          rs.depth = 1e30f;
          BKE_world_expanse_layer_eval_ray(*prep.layer,
                                           prep.tex,
                                           prep.lut_rg,
                                           ray_origin,
                                           rd,
                                           sun_dir,
                                           sun_color,
                                           sun_energy,
                                           sky_ambient,
                                           ve.pbs_ground_color,
                                           time_sec,
                                           rs.rad,
                                           &rs.T,
                                           &rs.depth);
        }

        /* Insertion sort front-to-back by hit depth (max 9 items, branch-cheap). */
        for (int i = 1; i < n_samp; i++) {
          RaySample key = samples[i];
          int j = i - 1;
          while (j >= 0 && samples[j].depth > key.depth) {
            samples[j + 1] = samples[j];
            j--;
          }
          samples[j + 1] = key;
        }

        float acc_r = 0.0f, acc_g = 0.0f, acc_b = 0.0f;
        float acc_T = 1.0f;
        float first_depth = 1e7f;
        for (int i = 0; i < n_samp; i++) {
          if (samples[i].T < 0.9999f) {
            if (first_depth > 1e6f) {
              first_depth = samples[i].depth;
            }
            acc_r += samples[i].rad[0] * acc_T;
            acc_g += samples[i].rad[1] * acc_T;
            acc_b += samples[i].rad[2] * acc_T;
            acc_T *= samples[i].T;
          }
        }

        if (apply_pbs_ap && acc_T < 0.9999f) {
          float ap_dist = std::min(first_depth, 120000.0f);
          float ext_avg = (atm.air_ext[0] + atm.air_ext[1] + atm.air_ext[2]) * 0.3333f +
                          atm.aer_ext;
          float dy = rd[2] * ap_dist / std::max(atm.air_scale_h, 100.0f);
          float hf = (std::fabs(dy) < 1e-4f) ? (1.0f - 0.5f * dy) :
                                               ((1.0f - std::exp(-dy)) / dy);
          float ap_T = std::exp(-ext_avg * ap_dist * std::clamp(hf, 0.0f, 1.0f) * 0.55f);
          float blend_in = (1.0f - ap_T) * (1.0f - acc_T);
          acc_r = acc_r * ap_T + sky_ambient[0] * 0.65f * blend_in;
          acc_g = acc_g * ap_T + sky_ambient[1] * 0.65f * blend_in;
          acc_b = acc_b * ap_T + sky_ambient[2] * 0.65f * blend_in;
        }

        dst[0] = std::isfinite(acc_r) ? std::max(acc_r, 0.0f) : 0.0f;
        dst[1] = std::isfinite(acc_g) ? std::max(acc_g, 0.0f) : 0.0f;
        dst[2] = std::isfinite(acc_b) ? std::max(acc_b, 0.0f) : 0.0f;
        dst[3] = std::isfinite(acc_T) ? std::clamp(acc_T, 0.0f, 1.0f) : 1.0f;
      }
    }
  });
}

void BKE_world_expanse_world_eval_shadow_map(const World &world,
                                             const float sun_dir_in[3],
                                             const float center_xy[2],
                                             float time_sec,
                                             int res,
                                             float *r_transmittance_out)
{
  const WorldVisualEnv &ve = world.visual_env;
  const bool base_casts = (ve.override_flags & WO_VE_OV_VOL_CLOUDS) != 0 &&
                          (ve.flags & WO_VE_EN_VOL_CLOUDS) != 0 &&
                          (ve.flags & WO_VE_VC_CLOUD_SHADOWS) != 0 &&
                          ve.vc_cloud_shadow_strength > 1e-4f && ve.vc_density > 1e-4f &&
                          ve.vc_coverage > 1e-3f;

  if (base_casts) {
    BKE_world_expanse_clouds_eval_shadow_map(
        ve, sun_dir_in, center_xy, time_sec, res, r_transmittance_out);
  }
  else {
    std::fill_n(r_transmittance_out, size_t(res) * res, 1.0f);
  }

  float3 L = math::normalize(float3(sun_dir_in[0], sun_dir_in[1], sun_dir_in[2]));
  if (L.z <= 0.03f) {
    return;
  }

  float right_arr[3], up_arr[3];
  BKE_world_expanse_clouds_shadow_basis(sun_dir_in, right_arr, up_arr);
  float3 R(right_arr[0], right_arr[1], right_arr[2]);
  float3 U(up_arr[0], up_arr[1], up_arr[2]);
  const float half_ext = EXPANSE_SHADOW_WORLD_EXTENT_M * 0.5f;
  const float3 origin(center_xy[0], center_xy[1], 0.0f);

  int count = 0;
  for (const WorldCloudLayer &layer_ref : world.cloud_layers) {
    const WorldCloudLayer *layer = &layer_ref;
    if (count++ >= MAX_WORLD_CLOUD_LAYERS) {
      break;
    }
    if ((layer->flags & WO_CLOUD_LF_ENABLED) == 0 ||
        (layer->flags & WO_CLOUD_LF_CAST_SHADOWS) == 0 || layer->max_shadow_intensity <= 1e-4f ||
        layer->density <= 1e-4f)
    {
      continue;
    }

    ExpanseLayerTextures tex;
    BKE_world_expanse_layer_textures_acquire(*layer, false, tex);
    float lut_rg[32];
    BKE_world_cloud_layer_build_height_lut(*layer, lut_rg);

    const float alt = std::max(layer->altitude, 10.0f);
    const float thickness = std::max(layer->thickness, 20.0f);
    const float ext_scale = layer->density * 0.035f;
    const float strength = std::clamp(layer->max_shadow_intensity, 0.0f, 1.0f);
    const bool is_plane = (layer->type == WO_CLOUD_LAYER_PROC_PLANE ||
                           layer->type == WO_CLOUD_LAYER_TEX_PLANE);

    std::vector<float> raw(size_t(res) * res, 1.0f);
    threading::parallel_for(IndexRange(res), 16, [&](const IndexRange y_range) {
      for (const int y : y_range) {
        float v = ((float(y) + 0.5f) / float(res)) * 2.0f - 1.0f;
        for (int x = 0; x < res; x++) {
          float u = ((float(x) + 0.5f) / float(res)) * 2.0f - 1.0f;
          float edge_fade = 1.0f - smoothstep_f(0.85f, 1.0f, std::max(std::fabs(u), std::fabs(v)));
          if (edge_fade <= 1e-4f) {
            continue;
          }
          float3 p_plane = origin + R * (u * half_ext) + U * (v * half_ext);
          float od = 0.0f;
          if (is_plane) {
            float t_hit = (alt - p_plane.z) / L.z;
            float3 hp = p_plane + L * t_hit;
            float d = sample_custom_plane_density_2d(
                *layer, tex, float2(hp.x, hp.y), time_sec, 1.0f, 1.0f);
            od = d * layer->density * 1.4f;
          }
          else {
            float t_bot = (alt - p_plane.z) / L.z;
            float t_top = (alt + thickness - p_plane.z) / L.z;
            float span = std::min(std::max(t_top - t_bot, 1.0f), thickness * 8.0f);
            float ds = span / 8.0f;
            for (int k = 0; k < 8; k++) {
              float3 p = p_plane + L * (t_bot + (float(k) + 0.5f) * ds);
              float d = sample_custom_layer_density_3d(
                  *layer, tex, lut_rg, p, time_sec, 1.0f, 1.0f, 1);
              od += d * ext_scale * ds;
            }
          }
          float T = std::exp(-od * 0.72f);
          raw[size_t(y) * res + x] = 1.0f - (1.0f - T) * strength * edge_fade;
        }
      }
    });

    /* Separable clamp-to-edge Gaussian blur and multiply into combined shadow map. */
    std::vector<float> tmp(size_t(res) * res, 1.0f);
    static constexpr float kW[5] = {0.06136f, 0.24477f, 0.38774f, 0.24477f, 0.06136f};
    threading::parallel_for(IndexRange(res), 16, [&](const IndexRange y_range) {
      for (const int y : y_range) {
        const float *src = raw.data() + size_t(y) * res;
        float *dst = tmp.data() + size_t(y) * res;
        for (int x = 0; x < res; x++) {
          float acc = 0.0f;
          for (int k = -2; k <= 2; k++) {
            acc += src[std::clamp(x + k, 0, res - 1)] * kW[k + 2];
          }
          dst[x] = acc;
        }
      }
    });
    threading::parallel_for(IndexRange(res), 16, [&](const IndexRange y_range) {
      for (const int y : y_range) {
        float *dst = r_transmittance_out + size_t(y) * res;
        for (int x = 0; x < res; x++) {
          float acc = 0.0f;
          for (int k = -2; k <= 2; k++) {
            acc += tmp[size_t(std::clamp(y + k, 0, res - 1)) * res + x] * kW[k + 2];
          }
          dst[x] = std::clamp(dst[x] * acc, 0.0f, 1.0f);
        }
      }
    });
  }
}

}  // namespace blender
