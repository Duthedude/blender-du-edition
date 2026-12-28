/* SPDX-FileCopyrightText: 2001-2002 NaN Holding BV. All rights reserved.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup DNA
 */

#pragma once

#include "BLI_enum_flags.hh"
#include "BLI_math_constants.hh"

#include "DNA_ID.h"
#include "DNA_defs.h"

namespace blender {

struct AnimData;
struct Image;
struct LightgroupMembership;
struct Object;
struct bNodeTree;

#ifndef MAX_MTEX
#  define MAX_MTEX 18
#endif

/** #World::mode */
enum eWorld_Mode : short {
  WO_MIST = 1 << 0,
  WO_MODE_UNUSED_1 = 1 << 1, /* cleared */
  WO_MODE_UNUSED_2 = 1 << 2, /* cleared */
  WO_MODE_UNUSED_3 = 1 << 3, /* cleared */
  WO_MODE_UNUSED_4 = 1 << 4, /* cleared */
  WO_MODE_UNUSED_5 = 1 << 5, /* cleared */
  WO_MODE_UNUSED_6 = 1 << 6, /* cleared */
  WO_MODE_UNUSED_7 = 1 << 7, /* cleared */
};
ENUM_OPERATORS(eWorld_Mode)

/** #World::mistype */
enum eWorld_MistType : short {
  WO_MIST_QUADRATIC = 0,
  WO_MIST_LINEAR = 1,
  WO_MIST_INVERSE_QUADRATIC = 2,
};

/** #World::flag */
enum eWorld_Flag : short {
  WO_DS_EXPAND = 1 << 0,
  /**
   * NOTE: this must have the same value as #MA_DS_SHOW_TEXS,
   * otherwise anim-editors will not read correctly.
   */
  WO_DS_SHOW_TEXS = 1 << 2,
  /**
   * World uses volume that is created in old version of EEVEE (<4.2). These volumes should be
   * converted manually. (Ref: #119734).
   */
  WO_USE_EEVEE_FINITE_VOLUME = 1 << 3,
  /**
   * Use shadowing from the extracted sun light.
   */
  WO_USE_SUN_SHADOW = 1 << 4,
  WO_USE_SUN_SHADOW_JITTER = 1 << 5,
};
ENUM_OPERATORS(eWorld_Flag)

/** #World::probe_resolution. */
enum eLightProbeResolution : int {
  LIGHT_PROBE_RESOLUTION_128 = 7,
  LIGHT_PROBE_RESOLUTION_256 = 8,
  LIGHT_PROBE_RESOLUTION_512 = 9,
  LIGHT_PROBE_RESOLUTION_1024 = 10,
  LIGHT_PROBE_RESOLUTION_2048 = 11,
  LIGHT_PROBE_RESOLUTION_4096 = 12,
};

/** #WorldVisualEnv::sky_type. */
enum eWorldVE_SkyType : int {
  WO_VE_SKY_NONE = 0,
  WO_VE_SKY_HDRI = 1,
  WO_VE_SKY_PHYSICALLY_BASED = 2,
  WO_VE_SKY_GRADIENT = 3,
  WO_VE_SKY_CUSTOM = 4,
};

/** #WorldVisualEnv::preset. */
enum eWorldVE_Preset : int {
  WO_VE_PRESET_CUSTOM = 0,
  WO_VE_PRESET_DAY = 1,
  WO_VE_PRESET_OVERCAST = 2,
  WO_VE_PRESET_SUNSET = 3,
  WO_VE_PRESET_NIGHT = 4,
};

/** #WorldVisualEnv::fog_mode. */
enum eWorldVE_FogMode : int {
  WO_VE_FOG_VOLUMETRIC = 0,
  WO_VE_FOG_MIST = 1,
  WO_VE_FOG_LINEAR = 2,
};

/** #WorldVisualEnv::pbs_model (Unity 6000.5 HDRP PhysicallyBasedSkyModel). */
enum eWorldVE_PbsModel : int {
  WO_VE_PBS_MODEL_EARTH_SIMPLE = 0,
  WO_VE_PBS_MODEL_EARTH_ADVANCED = 1,
  WO_VE_PBS_MODEL_CUSTOM = 2,
};

/** #WorldVisualEnv::override_flags (which override panels are added to the World stack). */
enum eWorldVE_OverrideFlag : int {
  WO_VE_OV_VISUAL_ENV = 1 << 0,
  WO_VE_OV_HDRI_SKY = 1 << 1,
  WO_VE_OV_PBS_SKY = 1 << 2,
  WO_VE_OV_GRADIENT_SKY = 1 << 3,
  WO_VE_OV_CLOUD_LAYER = 1 << 4,
  WO_VE_OV_VOL_CLOUDS = 1 << 5,
  WO_VE_OV_FOG = 1 << 6,
  WO_VE_OV_LINEAR_FOG = 1 << 7,
  WO_VE_OV_SUN_SETTINGS = 1 << 8,
  WO_VE_OV_PROBE_DISPLAY = 1 << 9,
  WO_VE_OV_CUSTOM_NODES = 1 << 10,
};

/** #WorldVisualEnv::flags (enable checkboxes and feature toggles). */
enum eWorldVE_Flag : int {
  WO_VE_EN_VISUAL_ENV = 1 << 0,
  WO_VE_EN_CLOUD_LAYER = 1 << 1,
  WO_VE_EN_VOL_CLOUDS = 1 << 2,
  WO_VE_EN_FOG = 1 << 3,
  WO_VE_EN_LINEAR_FOG = 1 << 4,
  WO_VE_PBS_SUN_DISC = 1 << 5,
  WO_VE_HDRI_GROUND_ALIGN = 1 << 6,
  WO_VE_SYNC_SUN_ENERGY = 1 << 7,
  WO_VE_FOG_CLAMP_SUN = 1 << 8,
  WO_VE_LFOG_AFFECT_SKY = 1 << 9,
  WO_VE_PBS_TINT_SUN_FROM_SKY = 1 << 10,
  WO_VE_VC_REPROJECTION = 1 << 11,
  WO_VE_VC_CLOUD_SHADOWS = 1 << 12,
  WO_VE_VC_CIRRUS_LAYER = 1 << 13,
  WO_VE_VC_INTERACTIVE_DEPTH = 1 << 14,
  WO_VE_VC_STOCHASTIC_COV = 1 << 15,
  WO_VE_VC_STOCHASTIC_BASE = 1 << 16,
};

/** #WorldVisualEnv::vc_preset */
enum eWorldVE_VCPreset : int {
  WO_VE_VC_PRESET_CUMULUS = 0,
  WO_VE_VC_PRESET_STRATUS = 1,
  WO_VE_VC_PRESET_CIRRUS = 2,
  WO_VE_VC_PRESET_STORM = 3,
  WO_VE_VC_PRESET_CUSTOM = 4,
};

/** Maximum number of Expanse-style custom cloud layers per World (matches Expanse kMaxCloudLayers). */
#define MAX_WORLD_CLOUD_LAYERS 8

/** #WorldCloudLayer::type */
enum eWorldCloudLayerType : int {
  WO_CLOUD_LAYER_PROC_VOLUME = 0,
  WO_CLOUD_LAYER_PROC_PLANE = 1,
  WO_CLOUD_LAYER_TEX_PLANE = 2,
  WO_CLOUD_LAYER_CREATIVE_VOLUME = 3,
};

/** #WorldCloudLayer::noise_slots indices (matches Expanse CloudNoiseLayer). */
enum eWorldCloudNoiseSlotIdx : int {
  WO_CLOUD_NOISE_COVERAGE = 0,
  WO_CLOUD_NOISE_BASE = 1,
  WO_CLOUD_NOISE_STRUCTURE = 2,
  WO_CLOUD_NOISE_DETAIL = 3,
  WO_CLOUD_NOISE_BASE_WARP = 4,
  WO_CLOUD_NOISE_DETAIL_WARP = 5,
  WO_CLOUD_NOISE_SLOT_COUNT = 6,
};

/** #WorldCloudNoiseSlot::source */
enum eWorldCloudNoiseSource : int {
  WO_CLOUD_NSRC_PROCEDURAL = 0,
  WO_CLOUD_NSRC_IMAGE = 1,
};

/** #WorldCloudNoiseSlot::noise_type (matches Expanse Datatypes.NoiseType). */
enum eWorldCloudNoiseType : int {
  WO_CLOUD_NT_CONSTANT = 0,
  WO_CLOUD_NT_VALUE = 1,
  WO_CLOUD_NT_PERLIN = 2,
  WO_CLOUD_NT_WORLEY = 3,
  WO_CLOUD_NT_INVERSE_WORLEY = 4,
  WO_CLOUD_NT_PERLIN_WORLEY = 5,
  WO_CLOUD_NT_PERLIN_WORLEY_2 = 6,
  WO_CLOUD_NT_CURL = 7,
};

/** #WorldCloudLayer::quality (matches Expanse Datatypes.Quality). */
enum eWorldCloudQuality : int {
  WO_CLOUD_QUALITY_POTATO = 0,
  WO_CLOUD_QUALITY_LOW = 1,
  WO_CLOUD_QUALITY_MEDIUM = 2,
  WO_CLOUD_QUALITY_HIGH = 3,
  WO_CLOUD_QUALITY_ULTRA = 4,
};

/** #WorldCloudLayer::flags */
enum eWorldCloudLayerFlag : int {
  WO_CLOUD_LF_ENABLED = 1 << 0,
  WO_CLOUD_LF_CURVED = 1 << 1,
  WO_CLOUD_LF_INFINITE_EXTENT = 1 << 2,
  WO_CLOUD_LF_SELF_SHADOWING = 1 << 3,
  WO_CLOUD_LF_AMBIENT_SHADOWING = 1 << 4,
  WO_CLOUD_LF_CAST_SHADOWS = 1 << 5,
  WO_CLOUD_LF_USE_OFFSET = 1 << 6,
  WO_CLOUD_LF_STOCHASTIC_COV = 1 << 7,
  WO_CLOUD_LF_STOCHASTIC_BASE = 1 << 8,
  WO_CLOUD_LF_REPROJECTION = 1 << 9,
};

/** Single noise slot inside a #WorldCloudLayer (64 bytes, 8-byte aligned). */
struct WorldCloudNoiseSlot {
  struct Image *image = nullptr;
  int source = WO_CLOUD_NSRC_PROCEDURAL;
  int noise_type = WO_CLOUD_NT_PERLIN;
  float scale[2] = {16.0f, 16.0f};
  int octaves = 4;
  float octave_scale = 2.0f;
  float octave_multiplier = 0.5f;
  int tile = 1;
  float velocity[3] = {0.0f, 0.0f, 0.0f};
  float offset[3] = {0.0f, 0.0f, 0.0f};
};

/** Custom Expanse-style cloud layer stored on #World::cloud_layers (8-byte aligned). */
struct WorldCloudLayer {
  struct WorldCloudLayer *next = nullptr;
  struct WorldCloudLayer *prev = nullptr;

  char name[64] = "Cloud Layer";
  int type = WO_CLOUD_LAYER_PROC_VOLUME;
  int flags = WO_CLOUD_LF_ENABLED | WO_CLOUD_LF_CURVED | WO_CLOUD_LF_INFINITE_EXTENT |
              WO_CLOUD_LF_SELF_SHADOWING | WO_CLOUD_LF_CAST_SHADOWS | WO_CLOUD_LF_REPROJECTION;
  int quality = WO_CLOUD_QUALITY_MEDIUM;
  int active_noise_slot = WO_CLOUD_NOISE_BASE;

  /* Geometry (40 bytes). */
  float altitude = 1500.0f;
  float thickness = 1400.0f;
  float extent[2] = {40000.0f, 40000.0f};
  float attenuation_distance = 25000.0f;
  float attenuation_bias = 25000.0f;
  float ramp_up[2] = {0.0f, 0.0f};
  float shape_scale = 0.00045f;
  float detail_scale = 0.0038f;

  /* Shape (40 bytes). */
  float coverage_intensity = 0.55f;
  float structure_intensity = 0.26f;
  float structure_multiply = 0.10f;
  float detail_intensity = 0.12f;
  float detail_multiply = 0.08f;
  float base_warp_intensity = 0.16f;
  float detail_warp_intensity = 0.24f;
  float wind_skew[2] = {0.35f, 0.0f};
  float _pad_shape = 0.0f;

  /* Lighting (64 bytes). */
  float density = 1.25f;
  float anisotropy = 0.66f;
  float extinction_color[3] = {1.0f, 1.0f, 1.0f};
  float scattering_color[3] = {1.0f, 1.0f, 1.0f};
  float silver_intensity = 0.30f;
  float silver_spread = 0.35f;
  float ambient_height_range[2] = {0.0f, 1.0f};
  float ambient_strength_range[2] = {0.38f, 1.0f};
  float light_pollution_dimmer = 1.0f;
  float _pad_lit = 0.0f;

  /* Shadows & Multi-Scattering (40 bytes). */
  float max_self_shadow_distance = 4000.0f;
  float shadow_persistence = 0.18f;
  float height_shadow_range[2] = {0.0f, 1.0f};
  float height_shadow_intensity[2] = {0.25f, 1.0f};
  float ms_bias = 0.03f;
  float ms_receptive_field = 1.0f;
  float ms_multiplier = 0.65f;
  float max_shadow_intensity = 0.75f;

  /* Anti-Tiling (24 bytes). */
  float stochastic_scale = 3.464f;
  float macro_warp_strength = 0.42f;
  float macro_warp_scale = 0.37f;
  float rotation_jitter = 0.25f;
  float detail_fade_min = 12000.0f;
  float detail_fade_max = 38000.0f;

  /* Quality / Raymarch (64 bytes). */
  int coarse_step_range[2] = {16, 32};
  int detail_step_range[2] = {48, 80};
  float step_distance_range[2] = {125.0f, 20000.0f};
  float max_flythrough_distance = 10000.0f;
  float lod_distances[2] = {15000.0f, 30000.0f};
  float sample_jitter = 0.5f;
  float pixel_jitter = 0.0f;
  float shadow_sample_jitter = 1.0f;
  float media_zero_threshold = 0.0001f;
  float transmittance_zero_threshold = 0.015f;
  int max_consecutive_zero_samples = 6;
  int reprojection_frames = 2;

  /* Creative Cloud Volume 10 sliders (48 bytes). */
  float creative_coverage = 0.60f;
  float creative_density = 1.25f;
  float creative_shadowing = 0.22f;
  float creative_ambient = 0.45f;
  float creative_multi_scatter = 0.50f;
  float creative_silver_lining = 0.35f;
  float creative_silver_spread = 0.35f;
  float creative_raininess = 0.0f;
  float creative_swirl = 0.16f;
  float creative_wind[3] = {8.0f, 2.0f, 0.0f};

  /* Texture Cloud Plane specific (24 bytes on 64-bit, 16 bytes on 32-bit; even pointer count). */
  struct Image *plane_texture = nullptr;
  void *_pad_plane_ptr = nullptr;
  int plane_tile = 1;
  int _pad_plane = 0;

  /* Height Profile Curves (16 bytes). */
  struct CurveMapping *density_curve = nullptr;
  struct CurveMapping *coverage_curve = nullptr;

  /* 6 Expanse Noise Slots (384 bytes). */
  WorldCloudNoiseSlot noise_slots[6];

  /* Runtime stable identifier for async noise cache lookup (8 bytes). */
  uint64_t runtime_uid = 0;
};

/** Unity HDRP-style Visual Environment settings stored natively on World. */
struct WorldVisualEnv {
#ifdef __cplusplus
  DNA_DEFINE_CXX_METHODS(WorldVisualEnv)
#endif

  struct Object *sun_object = nullptr;
  struct Image *hdri_image = nullptr;

  int override_flags = WO_VE_OV_VISUAL_ENV;
  int flags = WO_VE_EN_VISUAL_ENV | WO_VE_PBS_SUN_DISC | WO_VE_FOG_CLAMP_SUN |
              WO_VE_PBS_TINT_SUN_FROM_SKY | WO_VE_VC_REPROJECTION | WO_VE_VC_CLOUD_SHADOWS |
              WO_VE_VC_INTERACTIVE_DEPTH;
  int sky_type = WO_VE_SKY_CUSTOM;
  int preset = WO_VE_PRESET_CUSTOM;
  int fog_mode = WO_VE_FOG_LINEAR;
  int vc_steps = 64;

  /* HDRI Sky parameters (preserved across sky_type switches). */
  float hdri_exposure = 0.0f;
  float hdri_rotation = 0.0f;
  float hdri_tint[3] = {1.0f, 1.0f, 1.0f};
  float hdri_ground_align = 0.0f;

  /* Physically Based Sky parameters. */
  float pbs_sun_size = DEG2RADF(0.545f);
  float pbs_sun_intensity = 1.0f;
  float pbs_sun_elevation = DEG2RADF(30.0f);
  float pbs_sun_rotation = 0.0f;
  float pbs_air_density = 1.0f;
  float pbs_dust_density = 1.0f;
  float pbs_ozone_density = 1.0f;
  float pbs_altitude = 100.0f;
  float pbs_exposure = 0.0f;
  float pbs_horizon_tint[3] = {1.0f, 1.0f, 1.0f};
  float pbs_zenith_tint[3] = {1.0f, 1.0f, 1.0f};
  float pbs_ground_color[3] = {0.12f, 0.10f, 0.09f};

  /* Gradient Sky parameters. */
  float grad_top[3] = {0.10f, 0.24f, 0.55f};
  float grad_middle[3] = {0.55f, 0.72f, 0.90f};
  float grad_bottom[3] = {0.18f, 0.16f, 0.14f};
  float grad_diffusion = 1.0f;
  float grad_exposure = 0.0f;

  /* Fog override (Volumetric / Mist / Linear). */
  float fog_color[3] = {0.62f, 0.72f, 0.86f};
  float fog_density = 0.015f;
  float fog_start = 10.0f;
  float fog_end = 180.0f;
  float fog_anisotropy = 0.3f;
  float fog_base_height = 0.0f;
  float fog_max_height = 60.0f;
  float fog_max_distance = 200.0f;
  float fog_sun_inscatter = 0.35f;

  /* Independent Linear Fog override. */
  float lfog_color[3] = {0.68f, 0.76f, 0.88f};
  float lfog_start = 15.0f;
  float lfog_end = 150.0f;
  float lfog_opacity = 0.75f;

  /* 2D procedural Cloud Layer (VE_Clouds node group, EEVEE + Cycles). */
  float cl_coverage = 0.45f;
  float cl_opacity = 0.85f;
  float cl_scale = 3.5f;
  float cl_softness = 0.35f;
  float cl_altitude = 0.15f;
  float cl_wind_speed = 0.15f;
  float cl_wind_dir = 0.0f;
  float cl_tint[3] = {1.0f, 1.0f, 1.0f};
  float cl_shadow_tint[3] = {0.42f, 0.48f, 0.58f};

  /* Volumetric Clouds (Expanse v1.7.4 HDRP port — EEVEE + Cycles + HW RT). */
  float vc_coverage = 0.45f;
  float vc_density = 1.0f;
  float vc_bottom_altitude = 900.0f;
  float vc_thickness = 1200.0f;
  float vc_wind_speed = 8.0f;
  float vc_wind_dir = 0.0f;
  float vc_shape_scale = 0.00045f;
  float vc_detail_scale = 0.0038f;
  float vc_sun_light[3] = {1.0f, 0.97f, 0.92f};
  float vc_ambient_light[3] = {0.42f, 0.54f, 0.72f};
  float _pad = 0.0f;

  /* Unity 6000.5 HDRP Physically Based Sky extended atmosphere & artistic overrides. */
  int pbs_model = WO_VE_PBS_MODEL_EARTH_ADVANCED;
  float pbs_air_max_altitude = 55262.0f;
  float pbs_air_tint[3] = {1.0f, 1.0f, 1.0f};
  float pbs_aerosol_density = 0.011928f;
  float pbs_aerosol_tint[3] = {0.9f, 0.9f, 0.9f};
  float pbs_aerosol_anisotropy = 0.8f;
  float pbs_aerosol_max_altitude = 8289.3f;
  float pbs_color_saturation = 1.0f;
  float pbs_alpha_saturation = 1.0f;
  float pbs_alpha_multiplier = 1.0f;
  float pbs_horizon_zenith_shift = 0.0f;
  float _pad2 = 0.0f;

  /* Expanse v1.7.4 Volumetric Clouds extended parameters (80 bytes, 8-byte aligned). */
  int vc_preset = WO_VE_VC_PRESET_CUMULUS;
  float vc_structure_intensity = 0.26f;
  float vc_structure_multiply = 0.10f;
  float vc_detail_intensity = 0.12f;
  float vc_detail_multiply = 0.08f;
  float vc_base_warp = 0.16f;
  float vc_detail_warp = 0.24f;
  float vc_anisotropy = 0.66f;
  float vc_silver_intensity = 0.30f;
  float vc_silver_spread = 0.35f;
  float vc_ms_receptive_field = 1.0f;
  float vc_ms_multiplier = 0.65f;
  float vc_shadow_persistence = 0.16f;
  float vc_cloud_shadow_strength = 0.75f;
  float vc_anvil_amount = 0.22f;
  float vc_base_softness = 0.20f;
  float vc_wind_skew = 0.35f;
  float vc_subresolution = 0.5f;
  float vc_cirrus_coverage = 0.28f;
  float vc_cirrus_altitude = 5200.0f;

  /* Expanse Anti-Tiling parameters for the base Volumetric Clouds layer (32 bytes, 8B aligned). */
  float vc_stochastic_scale = 3.464f;
  float vc_macro_warp_strength = 0.42f;
  float vc_macro_warp_scale = 0.37f;
  float vc_rotation_jitter = 0.25f;
  float vc_detail_fade_min = 12000.0f;
  float vc_detail_fade_max = 38000.0f;
  float _pad_vc_at[2] = {0.0f, 0.0f};
};

/**
 * World defines general modeling data such as a background fill,
 * gravity, color model etc. It mixes rendering data and modeling data. */
struct World {
#ifdef __cplusplus
  DNA_DEFINE_CXX_METHODS(World)
  /** See #ID_Type comment for why this is here. */
  static constexpr ID_Type id_type = ID_WO;
#endif

  ID id;
  /** Animation data (must be immediately after id for utilities to use it). */
  struct AnimData *adt = nullptr;

  char _pad0[4] = {};
  short texact = 0;
  eWorld_MistType mistype = WO_MIST_QUADRATIC;

  float horr = 0.05f, horg = 0.05f, horb = 0.05f;

  /**
   * Exposure is a multiplication factor. Unused now, but maybe back later.
   * Kept in to be upward compatible.
   */
  float exposure = 0, exp = 0, range = 0;

  /**
   * Some world modes
   * bit 0: Do mist
   */
  eWorld_Mode mode = {};

  /** Assorted settings. */
  eWorld_Flag flag = WO_USE_SUN_SHADOW;

  float misi = 0, miststa = 5.0f, mistdist = 25.0f, misthi = 0;

  /** Ambient occlusion. */
  float aodist = 10.0f, aoenergy = 1.0f;

  /** Eevee settings. */
  /** Resolution of the world probe when baked to a texture. */
  eLightProbeResolution probe_resolution = LIGHT_PROBE_RESOLUTION_1024;
  /** Threshold for sun extraction. */
  float sun_threshold = 10.0f;
  /** Angle for sun extraction. */
  float sun_angle = DEG2RADF(0.526f);
  /** Shadow properties for sun extraction. */
  float sun_shadow_maximum_resolution = 0.001f;
  float sun_shadow_jitter_overblur = 10.0f;
  float sun_shadow_filter_radius = 1.0f;

  short pr_texture = 0;
  DNA_DEPRECATED short use_nodes = 0;

  /* previews */
  struct PreviewImage *preview = nullptr;

  /* #World::use_nodes is deprecated so it's not possible to create an embedded node tree from
   * the UI or Python API by setting `use_nodes = True`. Therefore, #nodetree is required to never
   * be nullptr. */
  struct bNodeTree *nodetree = nullptr;

  /** Light-group membership information. */
  struct LightgroupMembership *lightgroup = nullptr;

  /** Native Visual Environment (Unity HDRP-style overrides). */
  WorldVisualEnv visual_env;

  /** Expanse-style custom cloud layers (up to MAX_WORLD_CLOUD_LAYERS = 8). */
  ListBaseT<WorldCloudLayer> cloud_layers = {nullptr, nullptr};
  int active_cloud_layer = 0;
  int _pad_cloud_layers = 0;

  void *_pad1 = nullptr;

  /** Runtime. */
  ListBaseT<LinkData> gpumaterial = {nullptr, nullptr};
  /* The Depsgraph::update_count when this World was last updated. */
  uint64_t last_update = 0;
};

}  // namespace blender
