/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Shader module that manage shader libraries, deferred compilation,
 * and static shader usage.
 */

#pragma once

#include <array>

#include "BLI_enum_flags.hh"
#include "BLI_map.hh"
#include "BLI_mutex.hh"

#include "DRW_render.hh"
#include "GPU_material.hh"
#include "GPU_shader.hh"

#include "eevee_material_shared.hh"

namespace blender::eevee {

using StaticShader = gpu::StaticShader;

/* Keep alphabetical order and clean prefix. */
enum eShaderType {
  AMBIENT_OCCLUSION_PASS = 0,

  FILM_COPY,
  FILM_COMP,
  FILM_COMP_PANORAMIC,
  FILM_CRYPTOMATTE_POST,
  FILM_FRAG,
  FILM_PASS_CONVERT_COMBINED,
  FILM_PASS_CONVERT_DEPTH,
  FILM_PASS_CONVERT_VALUE,
  FILM_PASS_CONVERT_COLOR,
  FILM_PASS_CONVERT_CRYPTOMATTE,

  DEFERRED_AOV_CLEAR,
  DEFERRED_CAPTURE_EVAL,
  DEFERRED_COMBINE,
  DEFERRED_DECAL_PROJECT,
  DEFERRED_LIGHT_SINGLE,
  DEFERRED_LIGHT_DOUBLE,
  DEFERRED_LIGHT_TRIPLE,
  DEFERRED_PLANAR_EVAL,
  DEFERRED_THICKNESS_AMEND,
  DEFERRED_TILE_CLASSIFY,
  DEFERRED_TILE_CLASSIFY_FALLBACK,

  DEBUG_GBUFFER,
  DEBUG_SURFELS,
  DEBUG_IRRADIANCE_GRID,

  DISPLAY_PROBE_VOLUME,
  DISPLAY_PROBE_SPHERE,
  DISPLAY_PROBE_PLANAR,

  DOF_BOKEH_LUT,
  DOF_DOWNSAMPLE,
  DOF_FILTER,
  DOF_GATHER_BACKGROUND_LUT,
  DOF_GATHER_BACKGROUND,
  DOF_GATHER_FOREGROUND_LUT,
  DOF_GATHER_FOREGROUND,
  DOF_GATHER_HOLE_FILL,
  DOF_REDUCE,
  DOF_RESOLVE_LUT,
  DOF_RESOLVE,
  DOF_SCATTER,
  DOF_SETUP,
  DOF_STABILIZE,
  DOF_TILES_DILATE_MINABS,
  DOF_TILES_DILATE_MINMAX,
  DOF_TILES_FLATTEN,

  EDGE_FUSION,
  EDGE_DETECTION,
  EDGE_DETECTION_AO_SHADOW,
  EDGE_DETECTION_AO_SHADOW_FILTER,

  VISUAL_ENV_PBR_SKY,
  VISUAL_ENV_PBR_SKY_PROBE,
  VISUAL_ENV_CLOUDS,
  VISUAL_ENV_CLOUDS_RESOLVE,
  VISUAL_ENV_FOG,

  PERF_VOLUMETRIC_RESOLVE,
  PERF_VOLUMETRIC_COMPOSITE,

  HIZ_UPDATE,
  HIZ_UPDATE_LAYER,
  HIZ_DEBUG,

  FAST_GI_DENOISE,
  FAST_GI_RESOLVE,
  FAST_GI_SCAN,
  FAST_GI_SETUP,

  LIGHT_CULLING_DEBUG,
  LIGHT_CULLING_SELECT,
  LIGHT_CULLING_SORT,
  LIGHT_CULLING_TILE,
  LIGHT_CULLING_ZBIN,
  LIGHT_SHAPE_DISPLAY,
  LIGHT_SHADOW_SETUP,

  LIGHTPROBE_IRRADIANCE_BOUNDS,
  LIGHTPROBE_IRRADIANCE_OFFSET,
  LIGHTPROBE_IRRADIANCE_RAY,
  LIGHTPROBE_IRRADIANCE_LOAD,
  LIGHTPROBE_IRRADIANCE_WORLD,

  LOOKDEV_COPY_WORLD,
  LOOKDEV_DISPLAY,

  MOTION_BLUR_GATHER,
  MOTION_BLUR_TILE_DILATE,
  MOTION_BLUR_TILE_FLATTEN_RGBA,
  MOTION_BLUR_TILE_FLATTEN_RG,

  RAY_DENOISE_BILATERAL,
  RAY_DENOISE_SPATIAL,
  RAY_DENOISE_TEMPORAL,
  RAY_GENERATE,
  RAY_TILE_CLASSIFY,
  RAY_TILE_COMPACT,
  RAY_TRACE_FALLBACK,
  RAY_TRACE_PLANAR,
  RAY_TRACE_SCREEN,

  RENDERPASS_CLEAR,

  SPHERE_PROBE_CONVOLVE,
  SPHERE_PROBE_IRRADIANCE,
  SPHERE_PROBE_REMAP,
  SPHERE_PROBE_SELECT,
  SPHERE_PROBE_SUNLIGHT,

  SHADOW_CLIPMAP_CLEAR,
  SHADOW_DEBUG,
  SHADOW_PAGE_ALLOCATE,
  SHADOW_PAGE_CLEAR,
  SHADOW_PAGE_DEFRAG,
  SHADOW_PAGE_FREE,
  SHADOW_PAGE_MASK,
  SHADOW_TILEMAP_AMEND,
  SHADOW_TILEMAP_BOUNDS,
  SHADOW_TILEMAP_FINALIZE,
  SHADOW_TILEMAP_RENDERMAP,
  SHADOW_TILEMAP_INIT,
  SHADOW_TILEMAP_TAG_UPDATE,
  SHADOW_TILEMAP_TAG_UPDATE_PROPAGATE,
  SHADOW_TILEMAP_TAG_USAGE_OPAQUE,
  SHADOW_TILEMAP_TAG_USAGE_SURFELS,
  SHADOW_TILEMAP_TAG_USAGE_TRANSPARENT,
  SHADOW_TILEMAP_TAG_USAGE_VOLUME,
  SHADOW_TILEMAP_TAG_USAGE_PERF_VOLUMETRIC,
  SHADOW_VIEW_VISIBILITY,

  SUBSURFACE_CONVOLVE,
  SUBSURFACE_SETUP,

  SURFEL_CLUSTER_BUILD,
  SURFEL_LIGHT,
  SURFEL_LIST_BUILD,
  SURFEL_LIST_FLATTEN,
  SURFEL_LIST_PREFIX,
  SURFEL_LIST_PREPARE,
  SURFEL_LIST_SORT,
  SURFEL_RAY,

  TRANSPARENCY_RESOLVE,

  VERTEX_COPY,

  VOLUME_INTEGRATION,
  VOLUME_OCCUPANCY_CONVERT,
  VOLUME_RESOLVE,
  VOLUME_SCATTER,
  VOLUME_SCATTER_WITH_LIGHTS,

  RTAO_TRACE,
  RTAO_TEMPORAL,
  RTAO_SPATIAL,

  RT_SHADOWS_TRACE,
  RT_SHADOWS_TEMPORAL,
  RT_SHADOWS_SPATIAL,

  RTR_TRACE,
  RTR_RESTIR_SPATIAL,
  RTR_TEMPORAL,
  RTR_SPATIAL,

  RTGI_TRACE,
  RTGI_RESTIR_SPATIAL,
  RTGI_TEMPORAL,
  RTGI_SPATIAL,

  RTDI_TRACE,
  RTDI_RESTIR_SPATIAL,
  RTDI_TEMPORAL,
  RTDI_SPATIAL,

  DLSS_RR_GUIDE_PACK,
  DLSS_RR_COMPOSE,

  SSAO_TRACE,
  RAY_DENOISE_SVGF_ATROUS,

  SSR_MIN_HIZ,
  SSR_SCENE_MIP,
  SSR_TRACE,
  SSR_RESOLVE,
  SSR_TEMPORAL,
  SSR_SPATIAL,

  VISUAL_ENV_VOL_FOG_TRACE,
  VISUAL_ENV_VOL_FOG_TRACE_RT,
  VISUAL_ENV_VOL_FOG_TEMPORAL,
  VISUAL_ENV_VOL_FOG_RESOLVE,
  VISUAL_ENV_VOL_FOG_TAG,
  VISUAL_ENV_CLOUD_SHADOW,
  VISUAL_ENV_CLOUD_SHADOW_BLUR,
  VISUAL_ENV_CLOUD_REFL,
  VISUAL_ENV_CLOUDS_PROBE_OVERLAY,
  VISUAL_ENV_CLOUD_LAYER_TRACE,
  VISUAL_ENV_CLOUD_LAYER_RESOLVE,
  VISUAL_ENV_CLOUD_COMPOSITE,
  VISUAL_ENV_CLOUD_LAYER_SHADOW,
  VISUAL_ENV_CLOUD_LAYER_REFL,

  RT_DISP_NORMALS,

  MAX_SHADER_TYPE,
};

/**
 * Bitmask representing the shader categories.
 * This allows the loading of certain parts of the engine to kick-in as soon as the shaders that
 * depends on it are compiled.
 */
enum ShaderGroups : uint64_t {
  NONE = 0,
  DEFERRED_LIGHTING_SHADERS = 1ull << 0,
  DEFERRED_CAPTURE_SHADERS = 1ull << 1,
  DEFERRED_PLANAR_SHADERS = 1ull << 2,
  DEPTH_OF_FIELD_SHADERS = 1ull << 3,
  HIZ_SHADERS = 1ull << 4,
  FAST_GI_SHADERS = 1ull << 5,
  LIGHT_CULLING_SHADERS = 1ull << 6,
  IRRADIANCE_BAKE_SHADERS = 1ull << 7,
  SPHERE_PROBE_SHADERS = 1ull << 8,
  SHADOW_SHADERS = 1ull << 9,
  AMBIENT_OCCLUSION_SHADERS = 1ull << 10,
  MOTION_BLUR_SHADERS = 1ull << 11,
  RAYTRACING_SHADERS = 1ull << 12,
  FILM_SHADERS = 1ull << 13,
  SUBSURFACE_SHADERS = 1ull << 14,
  SURFEL_SHADERS = 1ull << 15,
  VERTEX_COPY_SHADERS = 1ull << 16,
  VOLUME_EVAL_SHADERS = 1ull << 17,
  DEFAULT_MATERIALS = 1ull << 18,
  WORLD_SHADERS = 1ull << 19,
  MATERIAL_SHADERS = 1ull << 20,
  VOLUME_PROBE_SHADERS = 1ull << 21,
  EDGE_FUSION_SHADERS = 1ull << 22,
  VISUAL_ENV_SHADERS = 1ull << 23,
  EDGE_DETECTION_SHADERS = 1ull << 24,
  RTAO_SHADERS = 1ull << 25,
  RT_SHADOWS_SHADERS = 1ull << 26,
  RTR_SHADERS = 1ull << 27,
  RTGI_SHADERS = 1ull << 28,
  RTDI_SHADERS = 1ull << 29,
  DLSS_RR_SHADERS = 1ull << 30,
  PERF_VOLUMETRIC_SHADERS = 1ull << 31,
  SSAO_SHADERS = 1ull << 32,
  SSR_SHADERS = 1ull << 33,
  VISUAL_ENV_RT_SHADERS = 1ull << 34,
};
ENUM_OPERATORS(ShaderGroups)

/**
 * Shader module. shared between instances.
 */
class ShaderModule {
 private:
  std::array<StaticShader, MAX_SHADER_TYPE> shaders_;

  Mutex mutex_;

  class SpecializationsKey {
   private:
    uint64_t hash_value_;

   public:
    SpecializationsKey(int render_buffers_shadow_id,
                       int shadow_ray_count,
                       int shadow_ray_step_count,
                       bool use_split_indirect,
                       bool use_lightprobe_eval)
    {
      BLI_assert(render_buffers_shadow_id >= -1);
      BLI_assert(shadow_ray_count >= 1 && shadow_ray_count <= 4);
      BLI_assert(shadow_ray_step_count >= 1 && shadow_ray_step_count <= 16);
      BLI_assert(uint64_t(use_split_indirect) >= 0 && uint64_t(use_split_indirect) <= 1);
      hash_value_ = render_buffers_shadow_id + 1;
      hash_value_ = (hash_value_ << 2) | (shadow_ray_count - 1);
      hash_value_ = (hash_value_ << 4) | (shadow_ray_step_count - 1);
      hash_value_ = (hash_value_ << 1) | uint64_t(use_split_indirect);
      hash_value_ = (hash_value_ << 1) | uint64_t(use_lightprobe_eval);
    }

    uint64_t hash() const
    {
      return hash_value_;
    }

    bool operator==(const SpecializationsKey &k) const
    {
      return hash_value_ == k.hash_value_;
    }
  };

  Map<SpecializationsKey, Vector<AsyncSpecializationHandle>> specialization_handles_;

  static gpu::StaticShaderCache<ShaderModule> &get_static_cache()
  {
    /** Shared shader module across all engine instances. */
    static gpu::StaticShaderCache<ShaderModule> static_cache;
    return static_cache;
  }

 public:
  ShaderModule();
  ~ShaderModule();

  /* Trigger async compilation for the given shaders groups. */
  ShaderGroups static_shaders_load_async(ShaderGroups request_bits)
  {
    return static_shaders_load(request_bits, false);
  }
  /* Wait for async compilation to finish for the given shaders groups.
   * If shaders are not scheduled to async compile, this will do blocking compilation. */
  ShaderGroups static_shaders_wait_ready(ShaderGroups request_bits)
  {
    return static_shaders_load(request_bits, true);
  }

  bool request_specializations(bool block_until_ready,
                               int render_buffers_shadow_id,
                               int shadow_ray_count,
                               int shadow_ray_step_count,
                               bool use_split_indirect,
                               bool use_lightprobe_eval);

  gpu::Shader *static_shader_get(eShaderType shader_type);
  GPUMaterial *material_shader_get(blender::Material *blender_mat,
                                   bNodeTree *nodetree,
                                   eMaterialPipeline pipeline_type,
                                   eMaterialGeometry geometry_type,
                                   bool deferred_compilation,
                                   blender::Material *default_mat);
  GPUMaterial *world_shader_get(blender::World *blender_world,
                                bNodeTree *nodetree,
                                eMaterialPipeline pipeline_type,
                                bool deferred_compilation);

  void material_create_info_amend(GPUMaterial *mat, GPUCodegenOutput *codegen);

  /** Only to be used by Instance constructor. */
  static ShaderModule *module_get();
  static void module_free();
  static void module_reload_if_allocated();
  void reload_static_shaders();

 private:
  const char *static_shader_create_info_name_get(eShaderType shader_type);
  ShaderGroups static_shaders_load(ShaderGroups request_bits, bool block_until_ready);
  void material_create_info_pipelines_amend(eMaterialGeometry geometry_type,
                                            eMaterialPipeline pipeline_type,
                                            gpu::shader::ShaderCreateInfo &r_info);
};

}  // namespace blender::eevee
