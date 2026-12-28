/* SPDX-FileCopyrightText: 2001-2002 NaN Holding BV. All rights reserved.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 */

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <optional>

#include "MEM_guardedalloc.h"

/* Allow using deprecated functionality for .blend file I/O. */
#define DNA_DEPRECATED_ALLOW

#include "DNA_color_types.h"
#include "DNA_layer_types.h"
#include "DNA_scene_types.h"
#include "DNA_world_types.h"

#include "BLI_listbase.hh"
#include "BLI_string.hh"
#include "BLI_string_utf8.hh"
#include "BLI_utildefines.hh"

#include "BKE_colortools.hh"
#include "BKE_icons.hh"
#include "BKE_idtype.hh"
#include "BKE_lib_id.hh"
#include "BKE_lib_query.hh"
#include "BKE_node.hh"
#include "BKE_preview_image.hh"
#include "BKE_world.h"

#include "BLT_translation.hh"

#include "DRW_engine.hh"

#include "DEG_depsgraph.hh"

#include "GPU_material.hh"

#include "BLO_read_write.hh"

#include "NOD_shader.h"

namespace blender {

/** Free (or release) any data used by this world (does not free the world itself). */
static void world_free_data(ID *id)
{
  World *wrld = id_cast<World *>(id);

  /* is no lib link block, but world extension */
  if (wrld->nodetree) {
    bke::node_tree_free_embedded_tree(wrld->nodetree);
    MEM_delete(wrld->nodetree);
    wrld->nodetree = nullptr;
  }

  GPU_material_free(&wrld->gpumaterial);

  BKE_icon_id_delete(id_cast<ID *>(wrld));
  BKE_previewimg_id_free(&wrld->id);

  MEM_SAFE_DELETE(wrld->lightgroup);

  for (WorldCloudLayer &layer : wrld->cloud_layers.items_mutable()) {
    BKE_world_cloud_layer_free(&layer);
  }
  BLI_listbase_clear(&wrld->cloud_layers);
}

static void world_init_data(ID *id)
{
  World *wrld = id_cast<World *>(id);
  INIT_DEFAULT_STRUCT_AFTER(wrld, id);

  wrld->nodetree = bke::node_tree_add_tree_embedded(
      nullptr, &wrld->id, "World Nodetree", ntreeType_Shader->idname.ref());
}

/**
 * Only copy internal data of World ID from source
 * to already allocated/initialized destination.
 * You probably never want to use that directly,
 * use #BKE_id_copy or #BKE_id_copy_ex for typical needs.
 *
 * WARNING! This function will not handle ID user count!
 *
 * \param flag: Copying options (see BKE_lib_id.hh's LIB_ID_COPY_... flags for more).
 */
static void world_copy_data(Main *bmain,
                            std::optional<Library *> owner_library,
                            ID *id_dst,
                            const ID *id_src,
                            const int flag)
{
  World *wrld_dst = id_cast<World *>(id_dst);
  const World *wrld_src = id_cast<const World *>(id_src);

  const bool is_localized = (flag & LIB_ID_CREATE_LOCAL) != 0;
  /* Never handle user-count here for own sub-data. */
  const int flag_subdata = flag | LIB_ID_CREATE_NO_USER_REFCOUNT;
  /* Always need allocation of the embedded ID data. */
  const int flag_embedded_id_data = flag_subdata & ~LIB_ID_CREATE_NO_ALLOCATE;

  if (wrld_src->nodetree) {
    if (is_localized) {
      wrld_dst->nodetree = bke::node_tree_localize(wrld_src->nodetree, &wrld_dst->id);
    }
    else {
      BKE_id_copy_in_lib(bmain,
                         owner_library,
                         &wrld_src->nodetree->id,
                         &wrld_dst->id,
                         reinterpret_cast<ID **>(&wrld_dst->nodetree),
                         flag_embedded_id_data);
    }
  }

  wrld_dst->gpumaterial.clear_no_delete();

  if ((flag & LIB_ID_COPY_NO_PREVIEW) == 0) {
    BKE_previewimg_id_copy(&wrld_dst->id, &wrld_src->id);
  }
  else {
    wrld_dst->preview = nullptr;
  }

  if (wrld_src->lightgroup) {
    wrld_dst->lightgroup = MEM_dupalloc(wrld_src->lightgroup);
  }

  BLI_listbase_clear(&wrld_dst->cloud_layers);
  for (const WorldCloudLayer &src_ref : wrld_src->cloud_layers) {
    const WorldCloudLayer *src_layer = &src_ref;
    WorldCloudLayer *dst_layer = MEM_dupalloc(src_layer);
    dst_layer->next = dst_layer->prev = nullptr;
    dst_layer->density_curve = src_layer->density_curve ?
                                   BKE_curvemapping_copy(src_layer->density_curve) :
                                   nullptr;
    dst_layer->coverage_curve = src_layer->coverage_curve ?
                                    BKE_curvemapping_copy(src_layer->coverage_curve) :
                                    nullptr;
    BKE_world_cloud_layer_ensure_curves(dst_layer);
    BLI_addtail(&wrld_dst->cloud_layers, dst_layer);
  }
  wrld_dst->active_cloud_layer = wrld_src->active_cloud_layer;
}

static void world_foreach_id(ID *id, LibraryForeachIDData *data)
{
  World *world = reinterpret_cast<World *>(id);

  if (world->nodetree) {
    /* nodetree **are owned by IDs**, treat them as mere sub-data and not real ID! */
    BKE_LIB_FOREACHID_PROCESS_FUNCTION_CALL(
        data, BKE_library_foreach_ID_embedded(data, (ID **)&world->nodetree));
  }
  BKE_LIB_FOREACHID_PROCESS_IDSUPER(data, world->visual_env.sun_object, IDWALK_CB_NOP);
  BKE_LIB_FOREACHID_PROCESS_IDSUPER(data, world->visual_env.hdri_image, IDWALK_CB_USER);
  for (WorldCloudLayer &layer_ref : world->cloud_layers) {
    WorldCloudLayer *layer = &layer_ref;
    BKE_LIB_FOREACHID_PROCESS_IDSUPER(data, layer->plane_texture, IDWALK_CB_USER);
    for (int i = 0; i < WO_CLOUD_NOISE_SLOT_COUNT; i++) {
      BKE_LIB_FOREACHID_PROCESS_IDSUPER(data, layer->noise_slots[i].image, IDWALK_CB_USER);
    }
  }
}

static void world_foreach_working_space_color(ID *id, const IDTypeForeachColorFunctionCallback &fn)
{
  World *world = reinterpret_cast<World *>(id);

  fn.single(&world->horr);
}

static void world_blend_write(BlendWriter *writer, ID *id, const void *id_address)
{
  World *wrld = id_cast<World *>(id);

  /* Clean up runtime data, important in undo case to reduce false detection of changed
   * datablocks. */
  wrld->gpumaterial.clear_no_delete();
  wrld->last_update = 0;

  /* Set deprecated #use_nodes for forward compatibility. */
  wrld->use_nodes = true;

  /* write LibData */
  writer->write_id_struct(id_address, wrld);
  BKE_id_blend_write(writer, &wrld->id);

  /* nodetree is integral part of world, no libdata */
  if (wrld->nodetree) {
    BLO_Write_IDBuffer temp_embedded_id_buffer{wrld->nodetree->id, writer};
    bNodeTree *temp_ntree = reinterpret_cast<bNodeTree *>(temp_embedded_id_buffer.get());
    writer->write_embedded_id_struct(wrld->nodetree, temp_ntree);
    bke::node_tree_blend_write(writer, temp_ntree);
  }

  BKE_previewimg_blend_write(writer, wrld->preview);

  if (wrld->lightgroup) {
    writer->write_struct(wrld->lightgroup);
  }

  writer->write_struct_list(&wrld->cloud_layers);
  for (WorldCloudLayer &layer_ref : wrld->cloud_layers) {
    WorldCloudLayer *layer = &layer_ref;
    if (layer->density_curve) {
      BKE_curvemapping_blend_write(writer, layer->density_curve);
    }
    if (layer->coverage_curve) {
      BKE_curvemapping_blend_write(writer, layer->coverage_curve);
    }
  }
}

static void world_blend_read_data(BlendDataReader *reader, ID *id)
{
  World *wrld = id_cast<World *>(id);

  BLO_read_struct(reader, PreviewImage, &wrld->preview);
  BKE_previewimg_blend_read(reader, wrld->preview);
  wrld->gpumaterial.clear_no_delete();

  BLO_read_struct(reader, LightgroupMembership, &wrld->lightgroup);

  BLO_read_struct_list(reader, WorldCloudLayer, &wrld->cloud_layers);
  static std::atomic<uint64_t> s_read_uid_counter{1};
  for (WorldCloudLayer &layer_ref : wrld->cloud_layers) {
    WorldCloudLayer *layer = &layer_ref;
    BLO_read_struct(reader, CurveMapping, &layer->density_curve);
    if (layer->density_curve) {
      BKE_curvemapping_blend_read(reader, layer->density_curve);
    }
    BLO_read_struct(reader, CurveMapping, &layer->coverage_curve);
    if (layer->coverage_curve) {
      BKE_curvemapping_blend_read(reader, layer->coverage_curve);
    }
    BKE_world_cloud_layer_ensure_curves(layer);
    if (layer->stochastic_scale <= 0.0f) {
      const WorldCloudLayer def;
      layer->stochastic_scale = def.stochastic_scale;
      layer->macro_warp_strength = def.macro_warp_strength;
      layer->macro_warp_scale = def.macro_warp_scale;
      layer->rotation_jitter = def.rotation_jitter;
      layer->detail_fade_min = def.detail_fade_min;
      layer->detail_fade_max = def.detail_fade_max;
    }
    layer->runtime_uid = s_read_uid_counter.fetch_add(1, std::memory_order_relaxed);
  }

  /* Initialize Visual Environment defaults for legacy .blend / startup.blend files where the
   * newly added WorldVisualEnv DNA struct was zero-filled on load. */
  WorldVisualEnv &ve = wrld->visual_env;
  if (ve.override_flags == 0 && ve.pbs_air_density == 0.0f && ve.pbs_horizon_tint[0] == 0.0f &&
      ve.pbs_horizon_tint[1] == 0.0f && ve.pbs_horizon_tint[2] == 0.0f &&
      ve.pbs_zenith_tint[0] == 0.0f && ve.pbs_zenith_tint[1] == 0.0f &&
      ve.pbs_zenith_tint[2] == 0.0f && ve.vc_steps == 0)
  {
    const WorldVisualEnv def;
    memcpy(&ve, &def, sizeof(WorldVisualEnv));
  }
  /* Migrate pre-Unity-6000.5 PBS fields (zero-filled on load from older .blend files). */
  if (ve.pbs_aerosol_max_altitude <= 0.0f) {
    const WorldVisualEnv def;
    ve.pbs_model = def.pbs_model;
    ve.pbs_air_max_altitude = def.pbs_air_max_altitude;
    ve.pbs_air_tint[0] = def.pbs_air_tint[0];
    ve.pbs_air_tint[1] = def.pbs_air_tint[1];
    ve.pbs_air_tint[2] = def.pbs_air_tint[2];
    const float legacy_dust = std::max(ve.pbs_dust_density, 0.0f);
    ve.pbs_aerosol_density = 1.0f - std::exp(-10.0e-6f * 1200.0f * legacy_dust);
    ve.pbs_aerosol_tint[0] = def.pbs_aerosol_tint[0];
    ve.pbs_aerosol_tint[1] = def.pbs_aerosol_tint[1];
    ve.pbs_aerosol_tint[2] = def.pbs_aerosol_tint[2];
    ve.pbs_aerosol_anisotropy = def.pbs_aerosol_anisotropy;
    ve.pbs_aerosol_max_altitude = def.pbs_aerosol_max_altitude;
    ve.pbs_color_saturation = def.pbs_color_saturation;
    ve.pbs_alpha_saturation = def.pbs_alpha_saturation;
    ve.pbs_alpha_multiplier = def.pbs_alpha_multiplier;
    ve.pbs_horizon_zenith_shift = def.pbs_horizon_zenith_shift;
    ve.flags |= WO_VE_PBS_TINT_SUN_FROM_SKY;
    if (std::fabs(ve.pbs_ground_color[0] - 0.25f) < 1e-3f &&
        std::fabs(ve.pbs_ground_color[1] - 0.25f) < 1e-3f &&
        std::fabs(ve.pbs_ground_color[2] - 0.25f) < 1e-3f)
    {
      ve.pbs_ground_color[0] = def.pbs_ground_color[0];
      ve.pbs_ground_color[1] = def.pbs_ground_color[1];
      ve.pbs_ground_color[2] = def.pbs_ground_color[2];
    }
  }
  /* Migrate pre-Expanse Volumetric Clouds fields (zero-filled on older .blend files). */
  if (ve.vc_subresolution <= 0.0f) {
    const WorldVisualEnv def;
    ve.vc_preset = def.vc_preset;
    ve.vc_structure_intensity = def.vc_structure_intensity;
    ve.vc_structure_multiply = def.vc_structure_multiply;
    ve.vc_detail_intensity = def.vc_detail_intensity;
    ve.vc_detail_multiply = def.vc_detail_multiply;
    ve.vc_base_warp = def.vc_base_warp;
    ve.vc_detail_warp = def.vc_detail_warp;
    ve.vc_anisotropy = def.vc_anisotropy;
    ve.vc_silver_intensity = def.vc_silver_intensity;
    ve.vc_silver_spread = def.vc_silver_spread;
    ve.vc_ms_receptive_field = def.vc_ms_receptive_field;
    ve.vc_ms_multiplier = def.vc_ms_multiplier;
    ve.vc_shadow_persistence = def.vc_shadow_persistence;
    ve.vc_cloud_shadow_strength = def.vc_cloud_shadow_strength;
    ve.vc_anvil_amount = def.vc_anvil_amount;
    ve.vc_base_softness = def.vc_base_softness;
    ve.vc_wind_skew = def.vc_wind_skew;
    ve.vc_subresolution = def.vc_subresolution;
    ve.vc_cirrus_coverage = def.vc_cirrus_coverage;
    ve.vc_cirrus_altitude = def.vc_cirrus_altitude;
    ve.flags |= WO_VE_VC_REPROJECTION | WO_VE_VC_CLOUD_SHADOWS | WO_VE_VC_INTERACTIVE_DEPTH;
    if (ve.vc_steps <= 24) {
      ve.vc_steps = def.vc_steps;
    }
    if (std::fabs(ve.vc_bottom_altitude - 120.0f) < 1e-2f &&
        std::fabs(ve.vc_thickness - 180.0f) < 1e-2f)
    {
      ve.vc_bottom_altitude = def.vc_bottom_altitude;
      ve.vc_thickness = def.vc_thickness;
      ve.vc_shape_scale = def.vc_shape_scale;
      ve.vc_detail_scale = def.vc_detail_scale;
    }
  }
  /* Migrate pre-Anti-Tiling Volumetric Clouds fields (zero-filled on older .blend files). */
  if (ve.vc_stochastic_scale <= 0.0f) {
    const WorldVisualEnv def;
    ve.vc_stochastic_scale = def.vc_stochastic_scale;
    ve.vc_macro_warp_strength = def.vc_macro_warp_strength;
    ve.vc_macro_warp_scale = def.vc_macro_warp_scale;
    ve.vc_rotation_jitter = def.vc_rotation_jitter;
    ve.vc_detail_fade_min = def.vc_detail_fade_min;
    ve.vc_detail_fade_max = def.vc_detail_fade_max;
  }
  /* Visual Environment is always present in the stack; strip removed HDRI/Gradient Sky and
   * standalone Linear Fog overrides (migrating legacy Linear Fog into Fog -> Linear). */
  if ((ve.override_flags & WO_VE_OV_LINEAR_FOG) != 0 && (ve.override_flags & WO_VE_OV_FOG) == 0) {
    ve.override_flags |= WO_VE_OV_FOG;
    if ((ve.flags & WO_VE_EN_LINEAR_FOG) != 0) {
      ve.flags |= WO_VE_EN_FOG;
    }
    ve.fog_mode = WO_VE_FOG_LINEAR;
    ve.fog_color[0] = ve.lfog_color[0];
    ve.fog_color[1] = ve.lfog_color[1];
    ve.fog_color[2] = ve.lfog_color[2];
    ve.fog_start = ve.lfog_start;
    ve.fog_end = ve.lfog_end;
  }
  ve.override_flags |= WO_VE_OV_VISUAL_ENV;
  ve.override_flags &= ~(WO_VE_OV_HDRI_SKY | WO_VE_OV_GRADIENT_SKY | WO_VE_OV_LINEAR_FOG);
  ve.flags &= ~WO_VE_EN_LINEAR_FOG;
  if (ve.sky_type == WO_VE_SKY_HDRI || ve.sky_type == WO_VE_SKY_GRADIENT) {
    ve.sky_type = WO_VE_SKY_CUSTOM;
  }
}

IDTypeInfo IDType_ID_WO = {
    .id_code = World::id_type,
    .id_filter = FILTER_ID_WO,
    .dependencies_id_types = FILTER_ID_TE | FILTER_ID_OB | FILTER_ID_IM,
    .main_listbase_index = INDEX_ID_WO,
    .struct_size = sizeof(World),
    .name = "World",
    .name_plural = N_("worlds"),
    .translation_context = BLT_I18NCONTEXT_ID_WORLD,
    .flags = IDTYPE_FLAGS_APPEND_IS_REUSABLE,
    .asset_type_info = nullptr,

    .init_data = world_init_data,
    .copy_data = world_copy_data,
    .free_data = world_free_data,
    .make_local = nullptr,
    .foreach_id = world_foreach_id,
    .foreach_cache = nullptr,
    .foreach_path = nullptr,
    .foreach_working_space_color = world_foreach_working_space_color,
    .foreach_asset_weak_reference = nullptr,
    .owner_pointer_get = nullptr,

    .blend_write = world_blend_write,
    .blend_read_data = world_blend_read_data,
    .blend_read_after_liblink = nullptr,

    .blend_read_undo_preserve = nullptr,

    .lib_override_apply_post = nullptr,
};

World *BKE_world_add(Main *bmain, const char *name)
{
  World *wrld;

  wrld = BKE_id_new<World>(bmain, name);

  return wrld;
}

void BKE_world_eval(Depsgraph *depsgraph, World *world)
{
  DEG_debug_print_eval(depsgraph, __func__, world->id.name, world);
  GPU_material_free(&world->gpumaterial);
  world->last_update = DEG_get_update_count(depsgraph);
}

static std::atomic<uint64_t> g_cloud_layer_uid_gen{1000};

static CurveMapping *world_cloud_create_default_curve(bool is_coverage)
{
  CurveMapping *cm = BKE_curvemapping_add(1, 0.0f, 0.0f, 1.0f, 1.0f);
  cm->flag |= CUMA_DO_CLIP;
  cm->clipr.xmin = 0.0f;
  cm->clipr.xmax = 1.0f;
  cm->clipr.ymin = 0.0f;
  cm->clipr.ymax = 1.0f;
  CurveMap *cuma = &cm->cm[0];
  /* Default has 2 points at (0,0) and (1,1); reshape into Expanse cumulus height profile. */
  cuma->curve[0].x = 0.0f;
  cuma->curve[0].y = 0.0f;
  cuma->curve[1].x = 1.0f;
  cuma->curve[1].y = is_coverage ? 0.25f : 0.0f;
  if (is_coverage) {
    BKE_curvemap_insert(cuma, 0.14f, 1.0f);
    BKE_curvemap_insert(cuma, 0.72f, 0.74f);
  }
  else {
    BKE_curvemap_insert(cuma, 0.16f, 1.0f);
    BKE_curvemap_insert(cuma, 0.80f, 0.90f);
  }
  BKE_curvemapping_changed(cm, false);
  BKE_curvemapping_init(cm);
  return cm;
}

void BKE_world_cloud_layer_ensure_curves(WorldCloudLayer *layer)
{
  if (layer == nullptr) {
    return;
  }
  if (layer->density_curve == nullptr) {
    layer->density_curve = world_cloud_create_default_curve(false);
  }
  else {
    BKE_curvemapping_init(layer->density_curve);
  }
  if (layer->coverage_curve == nullptr) {
    layer->coverage_curve = world_cloud_create_default_curve(true);
  }
  else {
    BKE_curvemapping_init(layer->coverage_curve);
  }
}

void BKE_world_cloud_layer_sync_creative(WorldCloudLayer *layer)
{
  if (layer == nullptr || layer->type != WO_CLOUD_LAYER_CREATIVE_VOLUME) {
    return;
  }
  /* Faithful Expanse CreativeCloudVolume.cs parameter mapping. */
  constexpr float kCoverageCutoff = 0.1f;
  constexpr float kMSNorm = 2.0f;
  const float cov = std::clamp(layer->creative_coverage, 0.0f, 1.0f);
  layer->coverage_intensity = std::max(cov, kCoverageCutoff);
  float density_mul = 1.0f;
  if (cov < kCoverageCutoff) {
    density_mul = std::pow(std::clamp(cov / kCoverageCutoff, 0.0f, 1.0f), 5.0f);
  }
  layer->density = std::max(layer->creative_density, 0.0f) * density_mul;

  layer->ms_receptive_field = std::clamp(layer->creative_multi_scatter, 0.0f, 1.0f) * kMSNorm;
  layer->ms_multiplier = 0.72f;
  layer->ms_bias = 0.03f;

  layer->shadow_persistence = std::clamp(layer->creative_shadowing, 0.02f, 1.0f);
  const float rain = std::clamp(layer->creative_raininess, 0.0f, 1.0f);
  const float albedo = 1.0f - 0.9f * rain;
  for (int c = 0; c < 3; c++) {
    layer->scattering_color[c] = layer->extinction_color[c] * albedo;
  }

  const float amb = std::clamp(layer->creative_ambient, 0.0f, 2.0f);
  layer->ambient_strength_range[0] = amb;
  layer->ambient_strength_range[1] = std::min(1.5f * amb, 2.5f);
  layer->silver_intensity = std::clamp(layer->creative_silver_lining, 0.0f, 2.0f);
  layer->silver_spread = std::clamp(layer->creative_silver_spread, 0.05f, 0.95f);
  layer->base_warp_intensity = std::clamp(layer->creative_swirl, 0.0f, 1.0f);

  layer->flags &= ~WO_CLOUD_LF_USE_OFFSET;
  const float wx = layer->creative_wind[0];
  const float wy = layer->creative_wind[1];
  const float wz = layer->creative_wind[2];
  layer->noise_slots[WO_CLOUD_NOISE_COVERAGE].velocity[0] = wx * 0.25f;
  layer->noise_slots[WO_CLOUD_NOISE_COVERAGE].velocity[1] = wy * 0.25f;
  layer->noise_slots[WO_CLOUD_NOISE_COVERAGE].velocity[2] = 0.0f;
  layer->noise_slots[WO_CLOUD_NOISE_BASE].velocity[0] = wx;
  layer->noise_slots[WO_CLOUD_NOISE_BASE].velocity[1] = wy;
  layer->noise_slots[WO_CLOUD_NOISE_BASE].velocity[2] = wz;
  layer->noise_slots[WO_CLOUD_NOISE_STRUCTURE].velocity[0] = wx * 1.4f;
  layer->noise_slots[WO_CLOUD_NOISE_STRUCTURE].velocity[1] = wy * 1.4f;
  layer->noise_slots[WO_CLOUD_NOISE_STRUCTURE].velocity[2] = wz * 1.2f;
  layer->noise_slots[WO_CLOUD_NOISE_DETAIL].velocity[0] = wx * 1.8f;
  layer->noise_slots[WO_CLOUD_NOISE_DETAIL].velocity[1] = wy * 1.8f;
  layer->noise_slots[WO_CLOUD_NOISE_DETAIL].velocity[2] = wz * 1.5f;
}

void BKE_world_cloud_layer_convert_creative_to_procedural(WorldCloudLayer *layer)
{
  if (layer == nullptr || layer->type != WO_CLOUD_LAYER_CREATIVE_VOLUME) {
    return;
  }
  BKE_world_cloud_layer_sync_creative(layer);
  layer->type = WO_CLOUD_LAYER_PROC_VOLUME;
}

static void world_cloud_layer_init_slots_for_type(WorldCloudLayer *layer, int type)
{
  auto set_slot = [&](int idx, int ntype, float sx, float sy, int oct) {
    WorldCloudNoiseSlot &s = layer->noise_slots[idx];
    s.source = WO_CLOUD_NSRC_PROCEDURAL;
    s.noise_type = ntype;
    s.scale[0] = sx;
    s.scale[1] = sy;
    s.octaves = oct;
    s.octave_scale = 2.0f;
    s.octave_multiplier = 0.5f;
    s.tile = 1;
  };

  if (type == WO_CLOUD_LAYER_PROC_PLANE) {
    set_slot(WO_CLOUD_NOISE_COVERAGE, WO_CLOUD_NT_PERLIN, 6.0f, 6.0f, 4);
    set_slot(WO_CLOUD_NOISE_BASE, WO_CLOUD_NT_PERLIN_WORLEY, 10.0f, 10.0f, 4);
    set_slot(WO_CLOUD_NOISE_STRUCTURE, WO_CLOUD_NT_PERLIN, 14.0f, 14.0f, 3);
    set_slot(WO_CLOUD_NOISE_DETAIL, WO_CLOUD_NT_VALUE, 18.0f, 18.0f, 3);
    set_slot(WO_CLOUD_NOISE_BASE_WARP, WO_CLOUD_NT_CURL, 8.0f, 8.0f, 3);
    set_slot(WO_CLOUD_NOISE_DETAIL_WARP, WO_CLOUD_NT_CURL, 12.0f, 12.0f, 3);
    layer->altitude = 5200.0f;
    layer->thickness = 120.0f;
    layer->shape_scale = 0.00018f;
    layer->detail_scale = 0.0014f;
    layer->coverage_intensity = 0.58f;
    layer->structure_intensity = 0.22f;
    layer->detail_intensity = 0.14f;
    layer->base_warp_intensity = 0.35f;
    layer->detail_warp_intensity = 0.22f;
    layer->density = 0.85f;
    layer->flags &= ~WO_CLOUD_LF_CAST_SHADOWS;
  }
  else if (type == WO_CLOUD_LAYER_TEX_PLANE) {
    set_slot(WO_CLOUD_NOISE_COVERAGE, WO_CLOUD_NT_CONSTANT, 8.0f, 8.0f, 1);
    set_slot(WO_CLOUD_NOISE_BASE, WO_CLOUD_NT_PERLIN, 8.0f, 8.0f, 4);
    set_slot(WO_CLOUD_NOISE_STRUCTURE, WO_CLOUD_NT_CONSTANT, 8.0f, 8.0f, 1);
    set_slot(WO_CLOUD_NOISE_DETAIL, WO_CLOUD_NT_CONSTANT, 8.0f, 8.0f, 1);
    set_slot(WO_CLOUD_NOISE_BASE_WARP, WO_CLOUD_NT_CURL, 8.0f, 8.0f, 2);
    set_slot(WO_CLOUD_NOISE_DETAIL_WARP, WO_CLOUD_NT_CURL, 8.0f, 8.0f, 2);
    layer->altitude = 4500.0f;
    layer->thickness = 100.0f;
    layer->shape_scale = 0.00012f;
    layer->density = 1.0f;
    layer->plane_tile = 1;
    layer->flags &= ~WO_CLOUD_LF_CAST_SHADOWS;
  }
  else {
    set_slot(WO_CLOUD_NOISE_COVERAGE, WO_CLOUD_NT_INVERSE_WORLEY, 8.0f, 8.0f, 4);
    set_slot(WO_CLOUD_NOISE_BASE, WO_CLOUD_NT_PERLIN_WORLEY, 6.0f, 6.0f, 4);
    set_slot(WO_CLOUD_NOISE_STRUCTURE, WO_CLOUD_NT_WORLEY, 8.0f, 8.0f, 3);
    set_slot(WO_CLOUD_NOISE_DETAIL, WO_CLOUD_NT_INVERSE_WORLEY, 10.0f, 10.0f, 3);
    set_slot(WO_CLOUD_NOISE_BASE_WARP, WO_CLOUD_NT_CURL, 6.0f, 6.0f, 3);
    set_slot(WO_CLOUD_NOISE_DETAIL_WARP, WO_CLOUD_NT_CURL, 8.0f, 8.0f, 3);
    layer->altitude = 2400.0f;
    layer->thickness = 1400.0f;
  }
}

WorldCloudLayer *BKE_world_cloud_layer_add(World *world, int type, const char *name)
{
  if (world == nullptr) {
    return nullptr;
  }
  const int count = BLI_listbase_count(&world->cloud_layers);
  if (count >= MAX_WORLD_CLOUD_LAYERS) {
    return nullptr;
  }
  WorldCloudLayer *layer = MEM_new<WorldCloudLayer>(__func__);
  layer->type = std::clamp(type,
                           int(WO_CLOUD_LAYER_PROC_VOLUME),
                           int(WO_CLOUD_LAYER_CREATIVE_VOLUME));
  const char *default_name = "Procedural Volume";
  if (layer->type == WO_CLOUD_LAYER_PROC_PLANE) {
    default_name = "Procedural Plane";
  }
  else if (layer->type == WO_CLOUD_LAYER_TEX_PLANE) {
    default_name = "Texture Plane";
  }
  else if (layer->type == WO_CLOUD_LAYER_CREATIVE_VOLUME) {
    default_name = "Creative Volume";
  }
  STRNCPY_UTF8(layer->name, (name && name[0]) ? name : default_name);
  world_cloud_layer_init_slots_for_type(layer, layer->type);
  BKE_world_cloud_layer_ensure_curves(layer);
  if (layer->type == WO_CLOUD_LAYER_CREATIVE_VOLUME) {
    BKE_world_cloud_layer_sync_creative(layer);
  }
  layer->runtime_uid = g_cloud_layer_uid_gen.fetch_add(1, std::memory_order_relaxed);
  BLI_addtail(&world->cloud_layers, layer);
  world->active_cloud_layer = count;
  return layer;
}

WorldCloudLayer *BKE_world_cloud_layer_duplicate(World *world, const WorldCloudLayer *src)
{
  if (world == nullptr || src == nullptr) {
    return nullptr;
  }
  const int count = BLI_listbase_count(&world->cloud_layers);
  if (count >= MAX_WORLD_CLOUD_LAYERS) {
    return nullptr;
  }
  WorldCloudLayer *dst = MEM_dupalloc(src);
  dst->next = dst->prev = nullptr;
  dst->density_curve = src->density_curve ? BKE_curvemapping_copy(src->density_curve) : nullptr;
  dst->coverage_curve = src->coverage_curve ? BKE_curvemapping_copy(src->coverage_curve) : nullptr;
  BKE_world_cloud_layer_ensure_curves(dst);
  if (dst->plane_texture) {
    id_us_plus(&dst->plane_texture->id);
  }
  for (int i = 0; i < WO_CLOUD_NOISE_SLOT_COUNT; i++) {
    if (dst->noise_slots[i].image) {
      id_us_plus(&dst->noise_slots[i].image->id);
    }
  }
  dst->runtime_uid = g_cloud_layer_uid_gen.fetch_add(1, std::memory_order_relaxed);
  BLI_addtail(&world->cloud_layers, dst);
  world->active_cloud_layer = count;
  return dst;
}

void BKE_world_cloud_layer_free(WorldCloudLayer *layer)
{
  if (layer == nullptr) {
    return;
  }
  if (layer->density_curve) {
    BKE_curvemapping_free(layer->density_curve);
    layer->density_curve = nullptr;
  }
  if (layer->coverage_curve) {
    BKE_curvemapping_free(layer->coverage_curve);
    layer->coverage_curve = nullptr;
  }
  MEM_delete(layer);
}

bool BKE_world_cloud_layer_remove(World *world, WorldCloudLayer *layer)
{
  if (world == nullptr || layer == nullptr) {
    return false;
  }
  const int idx = BLI_findindex(&world->cloud_layers, layer);
  if (idx < 0) {
    return false;
  }
  if (layer->plane_texture) {
    id_us_min(&layer->plane_texture->id);
  }
  for (int i = 0; i < WO_CLOUD_NOISE_SLOT_COUNT; i++) {
    if (layer->noise_slots[i].image) {
      id_us_min(&layer->noise_slots[i].image->id);
    }
  }
  BLI_remlink(&world->cloud_layers, layer);
  BKE_world_cloud_layer_free(layer);
  const int new_count = BLI_listbase_count(&world->cloud_layers);
  if (world->active_cloud_layer >= new_count) {
    world->active_cloud_layer = std::max(0, new_count - 1);
  }
  return true;
}

bool BKE_world_cloud_layer_move(World *world, int from_index, int to_index)
{
  if (world == nullptr || from_index == to_index) {
    return false;
  }
  const int count = BLI_listbase_count(&world->cloud_layers);
  if (from_index < 0 || from_index >= count || to_index < 0 || to_index >= count) {
    return false;
  }
  WorldCloudLayer *layer = static_cast<WorldCloudLayer *>(
      BLI_findlink(&world->cloud_layers, from_index));
  if (layer == nullptr) {
    return false;
  }
  BLI_remlink(&world->cloud_layers, layer);
  if (to_index == 0) {
    BLI_addhead(&world->cloud_layers, layer);
  }
  else {
    WorldCloudLayer *prev_link = static_cast<WorldCloudLayer *>(
        BLI_findlink(&world->cloud_layers, to_index - 1));
    BLI_insertlinkafter(&world->cloud_layers, prev_link, layer);
  }
  world->active_cloud_layer = to_index;
  return true;
}

}  // namespace blender
