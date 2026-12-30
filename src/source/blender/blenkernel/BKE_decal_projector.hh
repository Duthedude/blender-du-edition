/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/** \file
 * \ingroup bke
 *
 * Native Decal Projector data structures, collection/layer filtering, and shader-tree helpers.
 */

#include <cstdint>

#include "BLI_math_matrix_types.hh"
#include "BLI_math_vector_types.hh"
#include "BLI_span.hh"
#include "BLI_vector.hh"

namespace blender {

namespace gpu {
class Texture;
}

struct Collection;
struct Depsgraph;
struct Image;
struct Material;
struct Object;
struct bNodeTree;

/** Maximum number of active decal projectors supported in a single EEVEE scene SSBO. */
static constexpr int DECAL_MAX_PROJECTORS = 128;
/** Maximum number of distinct receiver collections mapped to per-object bitflags. */
static constexpr int DECAL_MAX_COLLECTIONS = 32;

/** Texture presence bitflags for DecalProjectorEntry / DecalGPUData. */
enum eDecalTexFlag : uint32_t {
  DECAL_TEX_BASE = (1u << 0),
  DECAL_TEX_CUSTOM_ALPHA = (1u << 1),
  DECAL_TEX_NORMAL = (1u << 2),
  DECAL_TEX_HEIGHT = (1u << 3),
  DECAL_TEX_MASK = (1u << 4),
  DECAL_TEX_EMISSIVE = (1u << 5),
};

/**
 * Packed 16-byte-aligned GPU/SVM parameter block for one decal projector.
 * Must match `DecalGPUData` in `gpu_shader_material_decal_shared.hh` and Cycles SVM `decal.h`.
 */
struct alignas(16) DecalPackedParams {
  float world_to_decal[4][4];
  float normal_to_world[4][4];
  float decal_to_world[4][4];

  /* [0]: size.xyz, opacity */
  float size_opacity[4];
  /* [1]: pivot.xyz, edge_fade */
  float pivot_edge_fade[4];
  /* [2]: uv_scale.xy, uv_bias.xy */
  float uv_scale_bias[4];
  /* [3]: cos_start_angle, cos_end_angle, draw_distance, fade_scale */
  float fade_params[4];

  /* [4]: base_color.rgba */
  float base_color[4];
  /* [5]: alpha_multiply, alpha_sharpness, alpha_blur, color_blend_factor */
  float alpha_params[4];
  /* [6]: albedo_gamma, albedo_saturation, color_alpha, normal_alpha */
  float color_params[4];
  /* [7]: wrap_strength, wrap_depth, triplanar_sharpness, triplanar_tiling.x */
  float proj_params0[4];
  /* [8]: triplanar_tiling.y, proc_strength, proc_distance, bump_strength */
  float proj_params1[4];
  /* [9]: bump_distance, height_amplitude, height_center, mask_alpha */
  float height_params[4];
  /* [10]: roughness, metallic, ao, emission_strength */
  float pbr_scalar[4];
  /* [11]: roughness_remap.xy, metallic_remap.xy */
  float remap0[4];
  /* [12]: ao_remap.xy, pom_min_steps, pom_max_steps */
  float remap1[4];
  /* [13]: emission_color.rgb, 0 */
  float emission_color[4];

  /* Integer / bitmask words (each 16 bytes aligned). */
  uint32_t affects_flags;
  uint32_t tex_flags;
  uint32_t object_layer_mask;
  uint32_t collection_bit;

  /* [15]: mode flags packed into ints. */
  int32_t use_layer_mask;
  int32_t linking_mode; /* 0 = include, 1 = exclude */
  int32_t color_blend_mode;
  int32_t custom_alpha_channel;

  /* [16]: */
  int32_t height_source;
  int32_t height_channel;
  int32_t height_parallax_mode;
  int32_t flags0; /* Bitfield: see DECAL_FLAG0_* below. */

  /* [17]: */
  int32_t normal_blend_src;
  int32_t proc_blend_mode;
  int32_t bump_blend_mode;
  int32_t _pad_end;
};

/* DecalPackedParams::flags0 bits */
static constexpr int32_t DECAL_FLAG0_WRAP_AROUND = (1 << 0);
static constexpr int32_t DECAL_FLAG0_TRIPLANAR = (1 << 1);
static constexpr int32_t DECAL_FLAG0_TRIPLANAR_WORLD = (1 << 2);
static constexpr int32_t DECAL_FLAG0_CUSTOM_ALPHA = (1 << 3);
static constexpr int32_t DECAL_FLAG0_UNPACK_NORMAL = (1 << 4);
static constexpr int32_t DECAL_FLAG0_INVERT_NORMAL_Y = (1 << 5);
static constexpr int32_t DECAL_FLAG0_NORMAL_ADDITIVE = (1 << 6);
static constexpr int32_t DECAL_FLAG0_PROC_NORMAL = (1 << 7);
static constexpr int32_t DECAL_FLAG0_PROC_INVERT = (1 << 8);
static constexpr int32_t DECAL_FLAG0_HEIGHT_INVERT = (1 << 9);
static constexpr int32_t DECAL_FLAG0_HEIGHT_BUMP = (1 << 10);
static constexpr int32_t DECAL_FLAG0_HEIGHT_BUMP_INVERT = (1 << 11);
static constexpr int32_t DECAL_FLAG0_HEIGHT_CLIP_EDGES = (1 << 12);
static constexpr int32_t DECAL_FLAG0_NORMAL_ALPHA_ROUGHNESS = (1 << 13);
static constexpr int32_t DECAL_FLAG0_INVERT_ROUGHNESS = (1 << 14);
static constexpr int32_t DECAL_FLAG0_ANGLE_FADE = (1 << 15);
static constexpr int32_t DECAL_FLAG0_SCALE_INVARIANT = (1 << 16);
static constexpr int32_t DECAL_FLAG0_ALPHA_CLIP = (1 << 17);

struct DecalProjectorEntry {
  const Object *ob = nullptr;
  const Material *decal_mat = nullptr;
  uint32_t session_uid = 0;
  int slot_index = 0;
  int draw_order = 0;
  bool uses_nodetree = false;
  bool alpha_needs_gpu_bake = false;

  DecalPackedParams params = {};

  Image *base_color_map = nullptr;
  Image *custom_alpha_map = nullptr;
  Image *normal_map = nullptr;
  Image *height_map = nullptr;
  Image *mask_map = nullptr;
  Image *emissive_map = nullptr;
  gpu::Texture *baked_alpha_gpu_tx = nullptr;
};

/** Non-persistent storage attached to transient ShaderNodeDecalEvaluate nodes during GPU compile. */
struct ShaderDecalNodeStorage {
  int slot_index = 0;
  float slot_index_f = 0.0f;
  uint32_t tex_flags = 0;
  int32_t flags0 = 0;
  bool is_cutout_only = false;
  Image *base_color_map = nullptr;
  Image *custom_alpha_map = nullptr;
  Image *normal_map = nullptr;
  Image *height_map = nullptr;
  Image *mask_map = nullptr;
  Image *emissive_map = nullptr;
};

/** Object-level DecalProjectorData lifecycle. */
void BKE_decal_projector_ensure(Object *ob);
void BKE_decal_projector_copy(Object *ob_dst, const Object *ob_src, int copy_flags);
void BKE_decal_projector_free(Object *ob);

/** Material-level DecalMaterialSettings lifecycle. */
void BKE_decal_material_settings_ensure(Material *ma);
void BKE_decal_material_settings_copy(Material *ma_dst, const Material *ma_src);
void BKE_decal_material_settings_free(Material *ma);

/**
 * Ensure `ma->nodetree` exists with an untouched default `Principled BSDF -> Material Output`
 * graph so the Shader Editor is ready to open without hijacking Inspector `decal_settings`.
 */
void BKE_decal_material_ensure_nodetree(Material *ma);

/**
 * Return true if `ma` has a user-edited Shader Editor node tree that should be
 * live-compiled in EEVEE's deferred decal pass (`MAT_PIPE_DECAL`) instead of Inspector settings.
 */
bool BKE_decal_material_uses_nodetree(const Material *ma);

/**
 * Collect all visible, active OB_EMPTY_DECAL projectors from `depsgraph`, sorted by `draw_order`.
 * Populates `r_collections` (unique receiver collections up to DECAL_MAX_COLLECTIONS) and computes
 * `r_topology_hash` (changes when projector list or bound image textures change, NOT on transform
 * or scalar edits so EEVEE updates smoothly via SSBO without shader recompilation).
 */
void BKE_decal_collect_scene_projectors(Depsgraph *depsgraph,
                                        Vector<DecalProjectorEntry> &r_projectors,
                                        Vector<const Collection *> &r_collections,
                                        uint64_t &r_topology_hash);

/** Compute the 32-bit receiver collection membership mask for `ob`. */
uint32_t BKE_decal_object_collection_bits(const Object *ob,
                                          Span<const Collection *> collections);

/** Compute world-space projection matrix & normal_to_world for a projector object. */
void BKE_decal_compute_matrices(const Object *ob,
                                float4x4 &r_world_to_decal,
                                float4x4 &r_normal_to_world,
                                float4x4 *r_decal_to_world = nullptr);

/**
 * Active decal projector context for EEVEE material compilation (`GPU_material_from_nodetree`).
 * Set by EEVEE `MaterialModule::begin_sync` / cleared after sync.
 */
void BKE_decal_refresh_collection_lookup(Span<const Collection *> collections);

void BKE_decal_set_active_compile_context(Span<DecalProjectorEntry> projectors);
Span<DecalProjectorEntry> BKE_decal_get_active_compile_context();

void BKE_decal_set_active_collections(Span<const Collection *> collections);
Span<const Collection *> BKE_decal_get_active_collections();

void BKE_decal_set_active_topology_hash(uint64_t hash);
uint64_t BKE_decal_get_active_topology_hash();

void BKE_decal_clear_active_context();

/**
 * Inject transient `ShaderNodeDecalEvaluate` nodes ahead of reachable `Principled BSDF` nodes
 * in an already-inlined internal `localtree`.
 */
void BKE_decal_inject_nodetree(bNodeTree *localtree, Span<DecalProjectorEntry> projectors);

/**
 * Inject transient cutout-only `ShaderNodeDecalEvaluate` nodes onto `Principled BSDF.Alpha`
 * in an EEVEE inlined `localtree` for decals with `DECAL_FLAG0_ALPHA_CLIP` set.
 */
void BKE_decal_inject_eevee_cutout(bNodeTree *localtree, Span<DecalProjectorEntry> projectors);

}  // namespace blender
