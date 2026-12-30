/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * Shared Expanse v1.7.4 HDRP Volumetric Clouds core:
 * - Deterministic tileable 6-channel procedural noise generator (Coverage 2D, Base 3D,
 *   Structure 3D, Detail 3D, normalized Curl Warp 3D, procedural STBN 128x128x64).
 * - Parametric 16-point Expanse Height LUT (densityCurve, coverageCurve).
 * - Safe zenith-aware Cloud Shadow Map basis.
 * - Multi-threaded CPU Expanse raymarcher & cloud shadow evaluator for Cycles parity.
 */

#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "DNA_world_types.h"

namespace blender {

constexpr int EXPANSE_COV_2D_RES = 512;
constexpr int EXPANSE_BASE_3D_RES = 128;
constexpr int EXPANSE_STRUCT_3D_RES = 64;
constexpr int EXPANSE_DETAIL_3D_RES = 64;
constexpr int EXPANSE_WARP_3D_RES = 64;
constexpr int EXPANSE_STBN_XY_RES = 128;
constexpr int EXPANSE_STBN_Z_RES = 64;
constexpr int EXPANSE_HEIGHT_LUT_RES = 16;

constexpr float EXPANSE_PLANET_RADIUS_M = 6360000.0f;
constexpr float EXPANSE_SHADOW_WORLD_EXTENT_M = 16000.0f;

/** Immutable process-cached 6-channel noise volume set shared identically by EEVEE & Cycles. */
struct ExpanseCloudNoiseSet {
  /* 512x512 R8_UNORM: tileable 2D coverage FBM. */
  std::vector<uint8_t> cov_2d;
  /* 128^3 R8_UNORM: tileable 3D Perlin-Worley base shape. */
  std::vector<uint8_t> base_3d;
  /* 64^3 R8_UNORM: tileable 3D Worley mid-scale structure erosion. */
  std::vector<uint8_t> struct_3d;
  /* 64^3 R8_UNORM: tileable 3D InverseWorley fine detail erosion. */
  std::vector<uint8_t> detail_3d;
  /* 64^3 RGBA8_SNORM (4 bytes/voxel): unit-normalized 3D Curl warp vector (xyz, 0). */
  std::vector<int8_t> warp_3d;
  /* 128x128x64 R8_UNORM: procedural spatiotemporal blue noise. */
  std::vector<uint8_t> stbn_3d;
};

/** Immutable generated noise or resampled image buffer for one slot of a #WorldCloudLayer. */
struct ExpanseSlotTexture {
  int width = 1;
  int height = 1;
  int depth = 1;     /* 1 for 2D textures, >1 for 3D textures. */
  int channels = 1;  /* 1 = R8_UNORM, 4 = RGBA8_UNORM (Curl packed 0..255). */
  uint64_t hash = 0;
  std::vector<uint8_t> data;
};

/** Snapshot of all 6 slot textures (plus optional Texture Plane image) for a #WorldCloudLayer. */
struct ExpanseLayerTextures {
  std::shared_ptr<const ExpanseSlotTexture> slots[WO_CLOUD_NOISE_SLOT_COUNT];
  std::shared_ptr<const ExpanseSlotTexture> plane_tex;
  bool any_pending_async = false;
};

/** Returns (lazily generating once in parallel) the shared canonical Expanse noise textures. */
const ExpanseCloudNoiseSet &BKE_world_expanse_clouds_noise_get();

/**
 * Acquires the 6 noise slot textures (and Texture Plane texture if applicable) for `layer`.
 * When `allow_async` is true (viewport), modified procedural slots regenerate on background
 * threads while returning the previous texture immediately (`r_out.any_pending_async = true`).
 * When `allow_async` is false (F12 / Cycles), computes synchronously so render is exact.
 */
void BKE_world_expanse_layer_textures_acquire(const WorldCloudLayer &layer,
                                              bool allow_async,
                                              ExpanseLayerTextures &r_out);

/** Monotonically increasing counter bumped whenever any background noise job finishes. */
uint64_t BKE_world_expanse_noise_completed_generation();

/**
 * Generates the 16-entry Expanse Height LUT (`r = density_curve`, `g = coverage_curve`,
 * interleaved 32 floats) from `(vc_preset, vc_base_softness, vc_anvil_amount)`.
 */
void BKE_world_expanse_clouds_build_height_lut(const WorldVisualEnv &ve, float r_lut_rg[32]);

/**
 * Evaluates a #WorldCloudLayer's CurveMappings (`density_curve`, `coverage_curve`) into
 * a 16-entry interleaved RG float LUT (`32` floats).
 */
void BKE_world_cloud_layer_build_height_lut(const WorldCloudLayer &layer, float r_lut_rg[32]);

/**
 * Computes a zenith-safe orthonormal projection basis `(r_right, r_up)` perpendicular to
 * `sun_dir` (direction TO sun, normalized) for Cloud Shadow Map sampling/rendering.
 */
void BKE_world_expanse_clouds_shadow_basis(const float sun_dir[3],
                                           float r_right[3],
                                           float r_up[3]);

/** Hash of all WorldVisualEnv cloud parameters + sun state + time for cache invalidation. */
uint64_t BKE_world_expanse_clouds_hash(const WorldVisualEnv &ve,
                                       const float sun_dir[3],
                                       const float sun_color[3],
                                       float sun_energy,
                                       float time_sec,
                                       float cam_alt_m);

/** Hash of World base clouds PLUS all enabled custom #WorldCloudLayer entries. */
uint64_t BKE_world_expanse_world_clouds_hash(const World &world,
                                             const float sun_dir[3],
                                             const float sun_color[3],
                                             float sun_energy,
                                             float time_sec,
                                             float cam_alt_m);

/** Returns true if the World has any enabled base OR custom Expanse cloud layers. */
bool BKE_world_expanse_has_any_clouds(const World *world);

/** Returns true if the World has any enabled cloud layer casting shadows. */
bool BKE_world_expanse_has_any_cloud_shadows(const World *world);

/**
 * Evaluates a single world-space ray `(ray_origin, ray_dir)` through the Expanse volumetric
 * cloud shell (and optional High Cirrus layer), returning linear cloud in-scattered radiance
 * (`r_radiance[3]`) and transmittance (`*r_transmittance`, `1.0` = clear sky, `0.0` = opaque).
 */
void BKE_world_expanse_clouds_eval_ray(const WorldVisualEnv &ve,
                                       const float height_lut_rg[32],
                                       const float ray_origin[3],
                                       const float ray_dir[3],
                                       const float sun_dir[3],
                                       const float sun_color[3],
                                       float sun_energy,
                                       const float sky_ambient[3],
                                       float time_sec,
                                       float r_radiance[3],
                                       float *r_transmittance,
                                       float *r_hit_depth = nullptr);

/**
 * Evaluates a single custom #WorldCloudLayer (Volume, Creative Volume, Procedural Plane, or
 * Texture Plane) along a ray, outputting linear radiance, transmittance, and weighted hit depth.
 */
void BKE_world_expanse_layer_eval_ray(const WorldCloudLayer &layer,
                                      const ExpanseLayerTextures &tex,
                                      const float height_lut_rg[32],
                                      const float ray_origin[3],
                                      const float ray_dir[3],
                                      const float sun_dir[3],
                                      const float sun_color[3],
                                      float sun_energy,
                                      const float sky_ambient[3],
                                      const float ground_color[3],
                                      float time_sec,
                                      float r_radiance[3],
                                      float *r_transmittance,
                                      float *r_hit_depth);

/**
 * Renders an equirectangular `width x height` RGBA32F Expanse cloud map in parallel for Cycles
 * (base layer only; preserved for backward compatibility).
 */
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
                                          float *r_rgba_out);

/**
 * Renders an equirectangular `width x height` RGBA32F Expanse cloud map in parallel for Cycles,
 * depth-sorting and compositing the base layer plus all enabled custom #WorldCloudLayer entries.
 */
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
                                         float *r_rgba_out);

/**
 * Renders a `res x res` R32F sun-projected Expanse Cloud Shadow Map (blurred, clamp-to-edge)
 * for the base layer.
 */
void BKE_world_expanse_clouds_eval_shadow_map(const WorldVisualEnv &ve,
                                              const float sun_dir[3],
                                              const float center_xy[2],
                                              float time_sec,
                                              int res,
                                              float *r_transmittance_out);

/**
 * Renders a combined `res x res` R32F sun-projected Cloud Shadow Map multiplying transmittance
 * of the base layer (if casting shadows) and all enabled custom layers with `Cast Shadows`.
 */
void BKE_world_expanse_world_eval_shadow_map(const World &world,
                                             const float sun_dir[3],
                                             const float center_xy[2],
                                             float time_sec,
                                             int res,
                                             float *r_transmittance_out);

}  // namespace blender
