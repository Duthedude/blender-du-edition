/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * Virtual Geometry (Nanite-style clustered DAG + .vgbin paged cache) core API.
 */

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include "BLI_math_vector_types.hh"
#include "BLI_vector.hh"

namespace blender {

struct Main;
struct Mesh;

namespace bke::vg {

constexpr uint32_t VG_FILE_MAGIC = 0x31303335u; /* "5301" (paired with "DUVG" in magic[0]) */
constexpr uint32_t VG_FILE_MAGIC0 = 0x47565544u; /* "DUVG" */
constexpr uint32_t VG_FILE_VERSION = 2u;

constexpr uint32_t VG_MAX_CLUSTER_VERTS = 64u;
constexpr uint32_t VG_MAX_CLUSTER_TRIS = 128u;
constexpr uint32_t VG_PAGE_TARGET_BYTES = 128u * 1024u;

enum eMeshVGFlag : uint32_t {
  VG_FLAG_ENABLED = (1u << 0),
  VG_FLAG_HAS_BACKUP = (1u << 1),
  VG_FLAG_AUTO = (1u << 2),
};

enum eVGClusterFlag : uint32_t {
  VG_CLUSTER_SINGLE_SIDED = (1u << 0),
  VG_CLUSTER_ALPHA_CLIP = (1u << 1),
  VG_CLUSTER_FALLBACK_MAT = (1u << 2),
  VG_CLUSTER_IS_LEAF = (1u << 3),
};

/* 128 bytes — header at offset 0 of every .vgbin file. */
struct VGFileHeader {
  uint32_t magic0;
  uint32_t magic1;
  uint32_t version;
  uint32_t flags;
  uint64_t content_hash;
  float aabb_min[3];
  float aabb_max[3];
  uint32_t orig_vert_count;
  uint32_t orig_tri_count;
  uint32_t total_clusters;
  uint32_t total_pages;
  uint32_t root_cluster_start;
  uint32_t root_cluster_count;
  uint32_t lod_levels;
  uint32_t rt_lod_tri_count;
  uint32_t page_table_offset;
  uint32_t clusters_offset;
  uint32_t clusters_size;
  uint32_t pages_blob_offset;
  uint32_t pages_blob_size;
  uint32_t rt_lod_offset;
  uint32_t rt_lod_size;
  uint32_t backup_offset;
  uint32_t backup_compressed_size;
  uint32_t backup_uncompressed_size;
  uint32_t material_slot_count;
  uint32_t _pad[1];
};
static_assert(sizeof(VGFileHeader) == 128);

/* 32 bytes — page descriptor for LRU GPU streaming. */
struct VGPageDesc {
  uint32_t blob_word_offset; /* offset in uint32_t words relative to pages_blob */
  uint32_t byte_size;
  uint32_t cluster_start;
  uint32_t cluster_count;
  float max_parent_error;
  uint32_t dag_level;
  uint32_t _pad[2];
};
static_assert(sizeof(VGPageDesc) == 32);

/* 96 bytes — matches GPU std430 VGClusterGPU verbatim (6 * float4). */
struct VGClusterHeader {
  /* xyz: local culling sphere center, w: radius */
  float cull_sphere[4];
  /* xyz: refined child group simplified sphere (groups[cl.refined].simplified), w: radius */
  float self_lod_sphere[4];
  /* xyz: owning parent group simplified sphere (group.simplified), w: radius */
  float parent_lod_sphere[4];
  /* x: self_error (0.0 at leaves), y: parent_error (FLT_MAX at roots),
   * z: packed oct cone axis + cutoff, w: local AABB max extent (quantization scale) */
  float lod_and_cone[4];
  /* xyz: cluster local AABB min */
  float quant_origin[3];
  /* bit 0..7: vert_count (1..64), bit 8..15: tri_count (1..128),
   * bit 16..27: material_slot (0..4095), bit 28..31: eVGClusterFlag */
  uint32_t counts_mat_flags;
  /* Offsets in uint32_t words relative to pages_blob (patched by VGPagedPool on upload). */
  uint32_t pos_word_offset;
  uint32_t attr_word_offset;
  uint32_t index_word_offset;
  uint32_t page_id;
};
static_assert(sizeof(VGClusterHeader) == 96);

/* 8 bytes per vertex: 16-bit quantized XYZ in cluster local AABB + snorm8x2 oct normal. */
struct VGVertPosPacked {
  uint16_t px;
  uint16_t py;
  uint16_t pz;
  int8_t nx;
  int8_t ny;
};
static_assert(sizeof(VGVertPosPacked) == 8);

/* 8 bytes per vertex: IEEE half2 UV0 + snorm8x2 oct tangent + tangent sign + pad. */
struct VGVertAttrPacked {
  uint16_t u;
  uint16_t v;
  int8_t tx;
  int8_t ty;
  int8_t tsign;
  int8_t _pad;
};
static_assert(sizeof(VGVertAttrPacked) == 8);

/* 48 bytes per RT-LOD triangle (direct fast-path feed into RTSceneManager). */
struct VGRtLodTri {
  float v0[3];
  float v1[3];
  float v2[3];
  float uv0[2];
  uint32_t material_index;
};
static_assert(sizeof(VGRtLodTri) == 48);

/* Cached CPU view of a loaded .vgbin file (shared across EEVEE, Workbench, Cycles, Select). */
struct VGFileView {
  std::string abs_path;
  VGFileHeader header = {};
  Vector<VGPageDesc> pages;
  Vector<VGClusterHeader> clusters;
  Vector<uint32_t> pages_blob; /* raw 32-bit packed vertex/index words */
  Vector<VGRtLodTri> rt_lod;
};

/* Self-contained thread-safe raw triangle snapshot for non-destructive async Auto-VG builds. */
struct VGRawMeshSnapshot {
  uint64_t content_hash = 0;
  uint32_t material_slot_count = 1;
  Vector<float3> flat_pos;
  Vector<float3> flat_norm;
  Vector<float2> flat_uv;
  Vector<int> tri_mats;
};

struct VGViewportStats {
  bool active = false;
  uint64_t source_verts = 0;
  uint64_t source_edges = 0;
  uint64_t source_faces = 0;
  uint64_t source_tris = 0;
  uint64_t rendered_verts = 0;
  uint64_t rendered_tris = 0;
  uint64_t vis_clusters = 0;
  uint64_t sw_clusters = 0;
  uint64_t hw_clusters = 0;
  uint64_t total_clusters = 0;
  uint64_t vg_instances = 0;
};

}  // namespace bke::vg

bool BKE_mesh_vg_is_enabled(const Mesh *mesh);
std::optional<std::string> BKE_mesh_vg_resolve_path(const Main *bmain, const Mesh *mesh);

/**
 * Build a seamless clustered LOD DAG (.vgbin) from `mesh` using meshoptimizer's clusterlod,
 * replace `mesh` geometry in-place with a lightweight proxy LOD while keeping material slots,
 * store an RT-LOD slice and a zstd-compressed backup of the original mesh inside `.vgbin`.
 */
bool BKE_mesh_vg_build(Main *bmain,
                       Mesh *mesh,
                       uint32_t proxy_target_tris,
                       uint32_t rt_lod_target_tris,
                       std::string *r_error = nullptr);

/**
 * Rebuild `.vgbin` for an already-virtualized mesh (restores backup, rebuilds DAG & proxy).
 */
bool BKE_mesh_vg_rebuild(Main *bmain,
                         Mesh *mesh,
                         uint32_t proxy_target_tris,
                         uint32_t rt_lod_target_tris,
                         std::string *r_error = nullptr);

/**
 * Restore full original mesh geometry from `.vgbin` Source Backup and clear VG flags.
 */
bool BKE_mesh_vg_restore(const Main *bmain, Mesh *mesh, std::string *r_error = nullptr);

/**
 * Load (with content-hash cache) the read-only CPU view of a mesh's `.vgbin`.
 */
std::shared_ptr<bke::vg::VGFileView> BKE_mesh_vg_load_view(const Main *bmain, const Mesh *mesh);

/**
 * Invalidate cached CPU view (e.g. after rebuild/restore).
 */
void BKE_mesh_vg_cache_invalidate(uint64_t content_hash);

/**
 * Fast O(1) geometric fingerprint hash for automatic non-destructive Virtual Geometry caching
 * and cross-instance deduplication.
 */
uint64_t BKE_mesh_vg_compute_runtime_hash(const Mesh *mesh);

/**
 * Fast main-thread extraction of flat triangle corners into a self-contained snapshot suitable
 * for background worker DAG construction (does not modify `mesh`).
 */
bool BKE_mesh_vg_extract_snapshot(const Mesh *mesh,
                                  uint64_t content_hash,
                                  bke::vg::VGRawMeshSnapshot &r_snap);

/**
 * Thread-safe pure CPU DAG builder from a `VGRawMeshSnapshot` (safe to invoke on worker threads).
 * Returns a ready-to-upload `VGFileView` without mutating any Blender `Mesh` or writing to disk.
 */
std::shared_ptr<bke::vg::VGFileView> BKE_mesh_vg_build_runtime_from_snapshot(
    const bke::vg::VGRawMeshSnapshot &snap);

/**
 * Thread-safe live viewport VG statistics bridge between EEVEE VirtualGeometryModule and
 * 3D Viewport Statistics overlay (keyed by original Scene session_uid + View3D pointer).
 */
void BKE_vg_viewport_stats_update(uint32_t scene_uid,
                                  const void *v3d_key,
                                  const bke::vg::VGViewportStats &stats);
bool BKE_vg_viewport_stats_get(uint32_t scene_uid,
                               const void *v3d_key,
                               bke::vg::VGViewportStats &r_stats);
void BKE_vg_viewport_stats_clear(uint32_t scene_uid, const void *v3d_key);

}  // namespace blender
