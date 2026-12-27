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
              WO_VE_PBS_TINT_SUN_FROM_SKY;
  int sky_type = WO_VE_SKY_CUSTOM;
  int preset = WO_VE_PRESET_CUSTOM;
  int fog_mode = WO_VE_FOG_LINEAR;
  int vc_steps = 24;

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

  /* Volumetric Clouds (EEVEE-only BSL raymarcher). */
  float vc_coverage = 0.48f;
  float vc_density = 0.8f;
  float vc_bottom_altitude = 120.0f;
  float vc_thickness = 180.0f;
  float vc_wind_speed = 4.0f;
  float vc_wind_dir = 0.0f;
  float vc_shape_scale = 0.0025f;
  float vc_detail_scale = 0.012f;
  float vc_sun_light[3] = {1.0f, 0.96f, 0.88f};
  float vc_ambient_light[3] = {0.38f, 0.48f, 0.65f};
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

  void *_pad1 = nullptr;

  /** Runtime. */
  ListBaseT<LinkData> gpumaterial = {nullptr, nullptr};
  /* The Depsgraph::update_count when this World was last updated. */
  uint64_t last_update = 0;
};

}  // namespace blender
