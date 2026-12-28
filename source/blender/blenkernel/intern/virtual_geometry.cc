/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <vector>

#include "meshoptimizer.h"
#define CLUSTERLOD_IMPLEMENTATION
#include "clusterlod.h"

#include "xxhash.h"
#include "zstd.h"

#include "MEM_guardedalloc.h"

#include "BLI_array.hh"
#include "BLI_bounds.hh"
#include "BLI_math_half.hh"
#include "BLI_math_vector.hh"
#include "BLI_path_utils.hh"
#include "BLI_string.hh"

#include "BKE_appdir.hh"
#include "BKE_attribute.hh"
#include "BKE_customdata.hh"
#include "BKE_lib_id.hh"
#include "BKE_main.hh"
#include "BKE_mesh.h"
#include "BKE_mesh.hh"
#include "BKE_mesh_runtime.hh"
#include "BKE_virtual_geometry.hh"

#include "DNA_mesh_types.h"

namespace blender {

namespace {

using namespace bke::vg;

/* -------------------------------------------------------------------- */
/** \name Octahedral Packing & Quantization Helpers
 * \{ */

static float2 oct_encode_unit(const float3 &n_in)
{
  const float len = math::length(n_in);
  float3 n = (len > 1e-8f) ? (n_in / len) : float3(0.0f, 0.0f, 1.0f);
  const float denom = std::abs(n.x) + std::abs(n.y) + std::abs(n.z);
  n /= std::max(denom, 1e-8f);
  if (n.z < 0.0f) {
    const float ox = (1.0f - std::abs(n.y)) * (n.x >= 0.0f ? 1.0f : -1.0f);
    const float oy = (1.0f - std::abs(n.x)) * (n.y >= 0.0f ? 1.0f : -1.0f);
    n.x = ox;
    n.y = oy;
  }
  return float2(n.x, n.y);
}

static int8_t pack_snorm8(float v)
{
  v = std::clamp(v, -1.0f, 1.0f);
  return int8_t(std::lround(v * 127.0f));
}

static uint16_t pack_unorm16(float v)
{
  v = std::clamp(v, 0.0f, 1.0f);
  return uint16_t(std::lround(v * 65535.0f));
}

static uint32_t pack_cluster_counts(uint32_t vcount,
                                    uint32_t tcount,
                                    uint32_t mat_slot,
                                    uint32_t flags)
{
  return (vcount & 0xFFu) | ((tcount & 0xFFu) << 8u) | ((mat_slot & 0xFFFu) << 16u) |
         ((flags & 0xFu) << 28u);
}

static float pack_cone_axis_cutoff(const float3 &axis, float cutoff)
{
  const float2 o = oct_encode_unit(axis);
  const uint32_t bx = uint32_t(uint8_t(pack_snorm8(o.x)));
  const uint32_t by = uint32_t(uint8_t(pack_snorm8(o.y)));
  const uint32_t bc = uint32_t(uint8_t(pack_snorm8(cutoff)));
  const uint32_t packed = bx | (by << 8u) | (bc << 16u);
  float out = 0.0f;
  std::memcpy(&out, &packed, sizeof(uint32_t));
  return out;
}

/* -------------------------------------------------------------------- */
/** \name Source Backup Serialization (zstd)
 * \{ */

struct BackupHeader {
  uint32_t magic; /* 0x4B424756 "VGKB" */
  uint32_t version;
  uint32_t vert_count;
  uint32_t edge_count;
  uint32_t face_count;
  uint32_t corner_count;
  uint32_t has_uv0;
  uint32_t has_mat_index;
  uint32_t has_sharp_face;
  uint32_t _pad[3];
};

static bool serialize_backup_zstd(const Mesh &mesh,
                                  std::vector<uint8_t> &r_compressed,
                                  uint32_t &r_uncompressed_size)
{
  const Span<float3> positions = mesh.vert_positions();
  const Span<int2> edges = mesh.edges();
  const Span<int> face_offsets = mesh.face_offsets();
  const Span<int> corner_verts = mesh.corner_verts();
  const bke::AttributeAccessor attrs = mesh.attributes();

  const VArray<float2> uv_varray = *attrs.lookup<float2>(mesh.active_uv_map_name(),
                                                         bke::AttrDomain::Corner);
  const bool has_uv0 = bool(uv_varray);
  const VArray<int> mat_varray = *attrs.lookup<int>("material_index", bke::AttrDomain::Face);
  const bool has_mat = bool(mat_varray);
  const VArray<bool> sharp_varray = *attrs.lookup<bool>("sharp_face", bke::AttrDomain::Face);
  const bool has_sharp = bool(sharp_varray);

  BackupHeader bh = {};
  bh.magic = 0x4B424756u;
  bh.version = 1u;
  bh.vert_count = uint32_t(positions.size());
  bh.edge_count = uint32_t(edges.size());
  bh.face_count = uint32_t(mesh.faces_num);
  bh.corner_count = uint32_t(corner_verts.size());
  bh.has_uv0 = has_uv0 ? 1u : 0u;
  bh.has_mat_index = has_mat ? 1u : 0u;
  bh.has_sharp_face = has_sharp ? 1u : 0u;

  std::vector<uint8_t> raw;
  const size_t est = sizeof(bh) + positions.size() * sizeof(float3) + edges.size() * sizeof(int2) +
                     face_offsets.size() * sizeof(int) + corner_verts.size() * sizeof(int) +
                     (has_uv0 ? corner_verts.size() * sizeof(float2) : 0) +
                     (has_mat ? size_t(mesh.faces_num) * sizeof(int) : 0) +
                     (has_sharp ? size_t(mesh.faces_num) * sizeof(uint8_t) : 0);
  raw.reserve(est);

  auto append_bytes = [&](const void *ptr, size_t n) {
    const uint8_t *b = static_cast<const uint8_t *>(ptr);
    raw.insert(raw.end(), b, b + n);
  };

  append_bytes(&bh, sizeof(bh));
  if (!positions.is_empty()) {
    append_bytes(positions.data(), positions.size() * sizeof(float3));
  }
  if (!edges.is_empty()) {
    append_bytes(edges.data(), edges.size() * sizeof(int2));
  }
  if (!face_offsets.is_empty()) {
    append_bytes(face_offsets.data(), face_offsets.size() * sizeof(int));
  }
  if (!corner_verts.is_empty()) {
    append_bytes(corner_verts.data(), corner_verts.size() * sizeof(int));
  }
  if (has_uv0) {
    Array<float2> uvs(corner_verts.size());
    uv_varray.materialize(uvs);
    append_bytes(uvs.data(), uvs.size() * sizeof(float2));
  }
  if (has_mat) {
    Array<int> mats(mesh.faces_num);
    mat_varray.materialize(mats);
    append_bytes(mats.data(), mats.size() * sizeof(int));
  }
  if (has_sharp) {
    Array<bool> sharps(mesh.faces_num);
    sharp_varray.materialize(sharps);
    std::vector<uint8_t> sb(mesh.faces_num);
    for (int i = 0; i < mesh.faces_num; i++) {
      sb[i] = sharps[i] ? 1u : 0u;
    }
    append_bytes(sb.data(), sb.size());
  }

  r_uncompressed_size = uint32_t(raw.size());
  const size_t bound = ZSTD_compressBound(raw.size());
  r_compressed.resize(bound);
  const size_t csize = ZSTD_compress(r_compressed.data(), bound, raw.data(), raw.size(), 3);
  if (ZSTD_isError(csize)) {
    return false;
  }
  r_compressed.resize(csize);
  return true;
}

static bool deserialize_backup_zstd(const uint8_t *compressed,
                                    size_t compressed_size,
                                    uint32_t uncompressed_size,
                                    Mesh *dst_mesh,
                                    std::string *r_error)
{
  std::vector<uint8_t> raw(uncompressed_size);
  const size_t dsize = ZSTD_decompress(raw.data(), raw.size(), compressed, compressed_size);
  if (ZSTD_isError(dsize) || dsize < sizeof(BackupHeader)) {
    if (r_error) {
      *r_error = "Failed to decompress Virtual Geometry backup";
    }
    return false;
  }

  BackupHeader bh = {};
  std::memcpy(&bh, raw.data(), sizeof(bh));
  if (bh.magic != 0x4B424756u || bh.version != 1u) {
    if (r_error) {
      *r_error = "Invalid Virtual Geometry backup header";
    }
    return false;
  }

  size_t ofs = sizeof(bh);
  auto read_bytes = [&](void *dst, size_t n) -> bool {
    if (ofs + n > dsize) {
      return false;
    }
    if (n > 0) {
      std::memcpy(dst, raw.data() + ofs, n);
    }
    ofs += n;
    return true;
  };

  Mesh *tmp = BKE_mesh_new_nomain(
      int(bh.vert_count), int(bh.edge_count), int(bh.face_count), int(bh.corner_count));

  if (!read_bytes(tmp->vert_positions_for_write().data(), bh.vert_count * sizeof(float3)) ||
      !read_bytes(tmp->edges_for_write().data(), bh.edge_count * sizeof(int2)) ||
      !read_bytes(tmp->face_offsets_for_write().data(),
                  (size_t(bh.face_count) + 1) * sizeof(int)) ||
      !read_bytes(tmp->corner_verts_for_write().data(), bh.corner_count * sizeof(int)))
  {
    BKE_id_free(nullptr, tmp);
    if (r_error) {
      *r_error = "Truncated Virtual Geometry backup geometry";
    }
    return false;
  }

  bke::MutableAttributeAccessor attrs = tmp->attributes_for_write();
  if (bh.has_uv0 && bh.corner_count > 0) {
    const StringRefNull uv_name_ref = dst_mesh->active_uv_map_name();
    const char *uv_name = !uv_name_ref.is_empty() ? uv_name_ref.c_str() : "UVMap";
    bke::SpanAttributeWriter<float2> uv_writer = attrs.lookup_or_add_for_write_span<float2>(
        uv_name, bke::AttrDomain::Corner);
    if (uv_writer) {
      read_bytes(uv_writer.span.data(), bh.corner_count * sizeof(float2));
      uv_writer.finish();
    }
  }
  if (bh.has_mat_index && bh.face_count > 0) {
    bke::SpanAttributeWriter<int> mat_writer = attrs.lookup_or_add_for_write_span<int>(
        "material_index", bke::AttrDomain::Face);
    if (mat_writer) {
      read_bytes(mat_writer.span.data(), bh.face_count * sizeof(int));
      mat_writer.finish();
    }
  }
  if (bh.has_sharp_face && bh.face_count > 0) {
    std::vector<uint8_t> sb(bh.face_count);
    read_bytes(sb.data(), bh.face_count);
    bke::SpanAttributeWriter<bool> sharp_writer = attrs.lookup_or_add_for_write_span<bool>(
        "sharp_face", bke::AttrDomain::Face);
    if (sharp_writer) {
      for (uint32_t i = 0; i < bh.face_count; i++) {
        sharp_writer.span[i] = (sb[i] != 0);
      }
      sharp_writer.finish();
    }
  }

  bke::mesh_calc_edges(*tmp, false, false);
  tmp->tag_topology_changed();
  BKE_mesh_nomain_to_mesh(tmp, dst_mesh, nullptr, true);
  return true;
}

/* -------------------------------------------------------------------- */
/** \name File Cache & Path Resolution
 * \{ */

static std::mutex g_view_cache_mutex;
static std::map<uint64_t, std::shared_ptr<VGFileView>> g_view_cache;

static std::string make_vg_cache_paths(const Main *bmain,
                                       const Mesh *mesh,
                                       uint64_t hash,
                                       std::string &r_rel_or_abs_dna_path)
{
  char filename[96];
  SNPRINTF(filename, "vg_%016llx.vgbin", static_cast<unsigned long long>(hash));

  if (bmain != nullptr && bmain->filepath[0] != '\0') {
    char dir[FILE_MAX];
    BLI_path_split_dir_part(bmain->filepath, dir, sizeof(dir));
    char cache_dir[FILE_MAX];
    BLI_path_join(cache_dir, sizeof(cache_dir), dir, "vg_cache");
    std::error_code ec;
    std::filesystem::create_directories(cache_dir, ec);
    char abs_path[FILE_MAX];
    BLI_path_join(abs_path, sizeof(abs_path), cache_dir, filename);
    r_rel_or_abs_dna_path = std::string("//vg_cache/") + filename;
    return std::string(abs_path);
  }

  /* Unsaved .blend: store in Blender user cache folder until first save. */
  const std::optional<std::string> cache_root = BKE_appdir_folder_id_create(BLENDER_USER_CONFIG,
                                                                            "vg_unsaved");
  if (cache_root.has_value() && !cache_root->empty()) {
    char abs_path[FILE_MAX];
    BLI_path_join(abs_path, sizeof(abs_path), cache_root->c_str(), filename);
    r_rel_or_abs_dna_path = std::string(abs_path);
    return std::string(abs_path);
  }
  UNUSED_VARS(mesh);
  return {};
}

static Mesh *build_simplified_proxy_mesh(const std::vector<float3> &verts,
                                         const std::vector<float2> &uvs,
                                         const std::vector<uint32_t> &indices,
                                         const std::vector<int> &tri_mats,
                                         uint32_t target_tris,
                                         const char *uv_name)
{
  const uint32_t src_tris = uint32_t(indices.size() / 3);
  const size_t target_indices = size_t(std::min(src_tris, std::max(target_tris, 64u))) * 3u;

  std::vector<unsigned int> out_idx(indices.size());
  float out_err = 0.0f;
  size_t simplified_count = meshopt_simplify(out_idx.data(),
                                             indices.data(),
                                             indices.size(),
                                             &verts[0].x,
                                             verts.size(),
                                             sizeof(float3),
                                             target_indices,
                                             0.5f,
                                             meshopt_SimplifyPermissive,
                                             &out_err);
  if (simplified_count > target_indices + target_indices / 2u || simplified_count < 3) {
    simplified_count = meshopt_simplifySloppy(out_idx.data(),
                                              indices.data(),
                                              indices.size(),
                                              &verts[0].x,
                                              verts.size(),
                                              sizeof(float3),
                                              target_indices,
                                              1.0f,
                                              &out_err);
  }
  if (simplified_count < 3) {
    out_idx = indices;
    simplified_count = indices.size();
  }
  out_idx.resize(simplified_count);

  /* Compact vertices used by the simplified proxy. */
  std::vector<int> remap(verts.size(), -1);
  std::vector<float3> p_verts;
  std::vector<float2> p_uvs;
  std::vector<int> p_cverts;
  std::vector<int> p_foff;
  const uint32_t p_tris = uint32_t(out_idx.size() / 3);
  p_foff.reserve(p_tris + 1);
  p_cverts.reserve(out_idx.size());

  for (uint32_t t = 0; t < p_tris; t++) {
    p_foff.push_back(int(p_cverts.size()));
    for (int k = 0; k < 3; k++) {
      const uint32_t vi = out_idx[t * 3 + k];
      int nv = remap[vi];
      if (nv < 0) {
        nv = int(p_verts.size());
        remap[vi] = nv;
        p_verts.push_back(verts[vi]);
        p_uvs.push_back(vi < uvs.size() ? uvs[vi] : float2(0.0f));
      }
      p_cverts.push_back(nv);
    }
  }
  p_foff.push_back(int(p_cverts.size()));

  Mesh *proxy = BKE_mesh_new_nomain(int(p_verts.size()), 0, int(p_tris), int(p_cverts.size()));
  proxy->vert_positions_for_write().copy_from(Span<float3>(p_verts.data(), p_verts.size()));
  proxy->face_offsets_for_write().copy_from(Span<int>(p_foff.data(), p_foff.size()));
  proxy->corner_verts_for_write().copy_from(Span<int>(p_cverts.data(), p_cverts.size()));

  bke::MutableAttributeAccessor attrs = proxy->attributes_for_write();
  if (uv_name && uv_name[0] != '\0') {
    bke::SpanAttributeWriter<float2> uv_w = attrs.lookup_or_add_for_write_span<float2>(
        uv_name, bke::AttrDomain::Corner);
    if (uv_w) {
      for (uint32_t c = 0; c < p_cverts.size(); c++) {
        uv_w.span[c] = p_uvs[p_cverts[c]];
      }
      uv_w.finish();
    }
  }
  /* Assign dominant material slot to proxy mesh (single-slot proxy keeps it ultra-fast). */
  int dom_mat = tri_mats.empty() ? 0 : tri_mats[0];
  if (dom_mat != 0 && p_tris > 0) {
    bke::SpanAttributeWriter<int> mat_w = attrs.lookup_or_add_for_write_span<int>(
        "material_index", bke::AttrDomain::Face);
    if (mat_w) {
      mat_w.span.fill(dom_mat);
      mat_w.finish();
    }
  }

  bke::mesh_calc_edges(*proxy, false, false);
  proxy->tag_topology_changed();
  return proxy;
}

static void build_rt_lod_tris(const std::vector<float3> &verts,
                              const std::vector<float2> &uvs,
                              const std::vector<uint32_t> &indices,
                              const std::vector<int> &tri_mats,
                              uint32_t target_tris,
                              Vector<VGRtLodTri> &r_out)
{
  r_out.clear();
  const uint32_t src_tris = uint32_t(indices.size() / 3);
  const size_t target_idx = size_t(std::min(src_tris, std::max(target_tris, 64u))) * 3u;
  std::vector<unsigned int> out_idx(indices.size());
  float out_err = 0.0f;
  size_t count = meshopt_simplify(out_idx.data(),
                                  indices.data(),
                                  indices.size(),
                                  &verts[0].x,
                                  verts.size(),
                                  sizeof(float3),
                                  target_idx,
                                  0.25f,
                                  meshopt_SimplifyPermissive,
                                  &out_err);
  if (count > target_idx + target_idx / 2u || count < 3) {
    count = meshopt_simplifySloppy(out_idx.data(),
                                   indices.data(),
                                   indices.size(),
                                   &verts[0].x,
                                   verts.size(),
                                   sizeof(float3),
                                   target_idx,
                                   1.0f,
                                   &out_err);
  }
  if (count < 3) {
    out_idx = indices;
    count = indices.size();
  }
  const uint32_t out_tris = uint32_t(count / 3);
  const int dom_mat = tri_mats.empty() ? 0 : tri_mats[0];
  r_out.reserve(out_tris);
  for (uint32_t t = 0; t < out_tris; t++) {
    const uint32_t i0 = out_idx[t * 3 + 0];
    const uint32_t i1 = out_idx[t * 3 + 1];
    const uint32_t i2 = out_idx[t * 3 + 2];
    VGRtLodTri rt = {};
    std::memcpy(rt.v0, &verts[i0], sizeof(float) * 3);
    std::memcpy(rt.v1, &verts[i1], sizeof(float) * 3);
    std::memcpy(rt.v2, &verts[i2], sizeof(float) * 3);
    rt.uv0[0] = (i0 < uvs.size()) ? uvs[i0].x : 0.0f;
    rt.uv0[1] = (i0 < uvs.size()) ? uvs[i0].y : 0.0f;
    rt.material_index = uint32_t(std::max(0, dom_mat));
    r_out.append(rt);
  }
}

}  // namespace

/* -------------------------------------------------------------------- */
/** \name Public API
 * \{ */

bool BKE_mesh_vg_is_enabled(const Mesh *mesh)
{
  return mesh != nullptr && (mesh->vg_flag & VG_FLAG_ENABLED) != 0 &&
         mesh->vg_cache_relpath[0] != '\0' && mesh->vg_cluster_count > 0;
}

std::optional<std::string> BKE_mesh_vg_resolve_path(const Main *bmain, const Mesh *mesh)
{
  if (mesh == nullptr || mesh->vg_cache_relpath[0] == '\0') {
    return std::nullopt;
  }
  char resolved[FILE_MAX];
  STRNCPY(resolved, mesh->vg_cache_relpath);
  if (BLI_path_is_rel(resolved) && bmain != nullptr && bmain->filepath[0] != '\0') {
    BLI_path_abs(resolved, bmain->filepath);
  }
  return std::string(resolved);
}

void BKE_mesh_vg_cache_invalidate(uint64_t content_hash)
{
  std::lock_guard<std::mutex> lock(g_view_cache_mutex);
  g_view_cache.erase(content_hash);
}

bool BKE_mesh_vg_build(Main *bmain,
                       Mesh *mesh,
                       uint32_t proxy_target_tris,
                       uint32_t rt_lod_target_tris,
                       std::string *r_error)
{
  if (mesh == nullptr) {
    if (r_error) {
      *r_error = "Null mesh";
    }
    return false;
  }

  const Span<int3> corner_tris = mesh->corner_tris();
  if (corner_tris.is_empty()) {
    if (r_error) {
      *r_error = "Mesh has no triangles";
    }
    return false;
  }

  const Span<float3> positions = mesh->vert_positions();
  const Span<int> corner_verts = mesh->corner_verts();
  const Span<float3> corner_normals = mesh->corner_normals();
  const Span<int> tri_faces = mesh->corner_tri_faces();
  const bke::AttributeAccessor attrs = mesh->attributes();
  const StringRefNull uv_name_ref = mesh->active_uv_map_name();
  const char *uv_name = uv_name_ref.c_str();
  const VArray<float2> uv_varray = !uv_name_ref.is_empty() ?
                                       *attrs.lookup<float2>(uv_name_ref, bke::AttrDomain::Corner) :
                                       VArray<float2>();
  const VArray<int> mat_varray = *attrs.lookup<int>("material_index", bke::AttrDomain::Face);

  /* Extract flat corner-expanded vertices and weld exact (pos, normal, uv) tuples. */
  const size_t total_tris = size_t(corner_tris.size());
  struct RawVert {
    float3 pos;
    float3 norm;
    float2 uv;
  };
  std::vector<RawVert> flat_verts(total_tris * 3);
  std::vector<int> tri_mats(total_tris);

  for (size_t t = 0; t < total_tris; t++) {
    const int3 tri = corner_tris[t];
    tri_mats[t] = mat_varray ? std::max(0, mat_varray[tri_faces[t]]) : 0;
    for (int k = 0; k < 3; k++) {
      const int ci = tri[k];
      const int vi = corner_verts[ci];
      flat_verts[t * 3 + k] = {
          positions[vi],
          corner_normals[ci],
          uv_varray ? uv_varray[ci] : float2(0.0f),
      };
    }
  }

  std::vector<unsigned int> remap_table(flat_verts.size());
  const size_t unique_vcount = meshopt_generateVertexRemap(remap_table.data(),
                                                           nullptr,
                                                           flat_verts.size(),
                                                           flat_verts.data(),
                                                           flat_verts.size(),
                                                           sizeof(RawVert));

  std::vector<float3> verts(unique_vcount);
  std::vector<float3> norms(unique_vcount);
  std::vector<float2> uvs(unique_vcount);
  std::vector<unsigned int> all_indices(flat_verts.size());
  for (size_t i = 0; i < flat_verts.size(); i++) {
    const unsigned int rv = remap_table[i];
    all_indices[i] = rv;
    verts[rv] = flat_verts[i].pos;
    norms[rv] = flat_verts[i].norm;
    uvs[rv] = flat_verts[i].uv;
  }

  /* Compute mesh bounds and content hash (XXH3_64bits). */
  float3 aabb_min(FLT_MAX);
  float3 aabb_max(-FLT_MAX);
  for (const float3 &p : verts) {
    aabb_min = math::min(aabb_min, p);
    aabb_max = math::max(aabb_max, p);
  }
  XXH3_state_t *hstate = XXH3_createState();
  XXH3_64bits_reset(hstate);
  XXH3_64bits_update(hstate, verts.data(), verts.size() * sizeof(float3));
  XXH3_64bits_update(hstate, all_indices.data(), all_indices.size() * sizeof(unsigned int));
  XXH3_64bits_update(hstate, tri_mats.data(), tri_mats.size() * sizeof(int));
  const uint64_t content_hash = XXH3_64bits_digest(hstate);
  XXH3_freeState(hstate);

  /* Serialize zstd backup BEFORE replacing mesh geometry. */
  std::vector<uint8_t> backup_zstd;
  uint32_t backup_uncompressed = 0;
  if (!serialize_backup_zstd(*mesh, backup_zstd, backup_uncompressed)) {
    if (r_error) {
      *r_error = "Failed to compress original mesh backup";
    }
    return false;
  }

  /* Group triangle indices by material slot so every DAG cluster has 1 clean material slot. */
  std::map<int, std::vector<unsigned int>> indices_by_mat;
  for (size_t t = 0; t < total_tris; t++) {
    std::vector<unsigned int> &vec = indices_by_mat[tri_mats[t]];
    vec.push_back(all_indices[t * 3 + 0]);
    vec.push_back(all_indices[t * 3 + 1]);
    vec.push_back(all_indices[t * 3 + 2]);
  }

  /* Build seamless Nanite-style DAG via meshoptimizer clusterlod. */
  clodConfig cfg = clodDefaultConfig(VG_MAX_CLUSTER_TRIS);
  cfg.max_vertices = VG_MAX_CLUSTER_VERTS;
  cfg.max_triangles = VG_MAX_CLUSTER_TRIS;
  cfg.min_triangles = 32;
  cfg.partition_size = 4; /* classic 4-cluster Nanite groups */
  cfg.optimize_bounds = true;
  cfg.optimize_clusters = true;

  Vector<VGClusterHeader> out_clusters;
  Vector<uint32_t> out_blob;
  Vector<VGPageDesc> out_pages;
  uint32_t max_depth = 0;
  uint32_t current_page_id = 0;
  uint32_t current_page_start_word = 0;
  uint32_t current_page_cluster_start = 0;
  float current_page_max_err = 0.0f;
  uint32_t current_page_level = 0;

  auto flush_page = [&]() {
    const uint32_t words = uint32_t(out_blob.size()) - current_page_start_word;
    const uint32_t ccount = uint32_t(out_clusters.size()) - current_page_cluster_start;
    if (ccount == 0) {
      return;
    }
    VGPageDesc pd = {};
    pd.blob_word_offset = current_page_start_word;
    pd.byte_size = words * sizeof(uint32_t);
    pd.cluster_start = current_page_cluster_start;
    pd.cluster_count = ccount;
    pd.max_parent_error = current_page_max_err;
    pd.dag_level = current_page_level;
    out_pages.append(pd);

    current_page_id++;
    current_page_start_word = uint32_t(out_blob.size());
    current_page_cluster_start = uint32_t(out_clusters.size());
    current_page_max_err = 0.0f;
  };

  struct StoredGroup {
    int depth = 0;
    clodBounds simplified = {};
  };

  for (const auto &kv : indices_by_mat) {
    const uint32_t mat_slot = uint32_t(std::clamp(kv.first, 0, 4095));
    const std::vector<unsigned int> &mat_indices = kv.second;
    if (mat_indices.size() < 3) {
      continue;
    }

    clodMesh cmesh = {};
    cmesh.indices = mat_indices.data();
    cmesh.index_count = mat_indices.size();
    cmesh.vertex_count = verts.size();
    cmesh.vertex_positions = &verts[0].x;
    cmesh.vertex_positions_stride = sizeof(float3);

    std::vector<StoredGroup> groups;
    std::vector<unsigned int> local_verts(VG_MAX_CLUSTER_VERTS);
    std::vector<unsigned char> local_tris(VG_MAX_CLUSTER_TRIS * 3);

    clodBuild(cfg, cmesh, [&](clodGroup group, const clodCluster *clusters, size_t count) -> int {
      const int gid = int(groups.size());
      groups.push_back({group.depth, group.simplified});
      max_depth = std::max(max_depth, uint32_t(group.depth + 1));

      for (size_t ci = 0; ci < count; ci++) {
        const clodCluster &cl = clusters[ci];
        const uint32_t tcount = uint32_t(cl.index_count / 3);
        if (tcount == 0) {
          continue;
        }
        const size_t vcount_sz = clodLocalIndices(
            local_verts.data(), local_tris.data(), cl.indices, cl.index_count);
        const uint32_t vcount = uint32_t(std::min<size_t>(vcount_sz, VG_MAX_CLUSTER_VERTS));

        /* Flush current page when exceeding target page size. */
        if (uint32_t(out_blob.size() - current_page_start_word) * sizeof(uint32_t) >=
            VG_PAGE_TARGET_BYTES)
        {
          flush_page();
        }

        /* Compute cluster local AABB for 16-bit position quantization. */
        float3 cmin(FLT_MAX);
        float3 cmax(-FLT_MAX);
        for (uint32_t v = 0; v < vcount; v++) {
          const float3 &p = verts[local_verts[v]];
          cmin = math::min(cmin, p);
          cmax = math::max(cmax, p);
        }
        const float3 cext = cmax - cmin;
        const float qscale = std::max({cext.x, cext.y, cext.z, 1e-5f});
        const float inv_qscale = 1.0f / qscale;

        /* Compute normal cone bounds for GPU backface cone culling. */
        const meshopt_Bounds mb = meshopt_computeClusterBounds(
            cl.indices, cl.index_count, &verts[0].x, verts.size(), sizeof(float3));

        const uint32_t pos_word_ofs = uint32_t(out_blob.size());
        for (uint32_t v = 0; v < vcount; v++) {
          const uint32_t gi = local_verts[v];
          const float3 &p = verts[gi];
          const float2 oct_n = oct_encode_unit(norms[gi]);
          VGVertPosPacked vp = {};
          vp.px = pack_unorm16((p.x - cmin.x) * inv_qscale);
          vp.py = pack_unorm16((p.y - cmin.y) * inv_qscale);
          vp.pz = pack_unorm16((p.z - cmin.z) * inv_qscale);
          vp.nx = pack_snorm8(oct_n.x);
          vp.ny = pack_snorm8(oct_n.y);
          uint32_t w0 = 0, w1 = 0;
          std::memcpy(&w0, &vp, 4);
          std::memcpy(&w1, reinterpret_cast<const uint8_t *>(&vp) + 4, 4);
          out_blob.append(w0);
          out_blob.append(w1);
        }

        const uint32_t attr_word_ofs = uint32_t(out_blob.size());
        for (uint32_t v = 0; v < vcount; v++) {
          const uint32_t gi = local_verts[v];
          const float2 uv = uvs[gi];
          const float3 n = math::normalize(norms[gi]);
          const float3 t_ref = (std::abs(n.z) < 0.99f) ? float3(0, 0, 1) : float3(1, 0, 0);
          const float3 tan = math::normalize(math::cross(t_ref, n));
          const float2 oct_t = oct_encode_unit(tan);
          VGVertAttrPacked va = {};
          va.u = meshopt_quantizeHalf(uv.x);
          va.v = meshopt_quantizeHalf(uv.y);
          va.tx = pack_snorm8(oct_t.x);
          va.ty = pack_snorm8(oct_t.y);
          va.tsign = 1;
          va._pad = 0;
          uint32_t w0 = 0, w1 = 0;
          std::memcpy(&w0, &va, 4);
          std::memcpy(&w1, reinterpret_cast<const uint8_t *>(&va) + 4, 4);
          out_blob.append(w0);
          out_blob.append(w1);
        }

        const uint32_t idx_word_ofs = uint32_t(out_blob.size());
        for (uint32_t t = 0; t < tcount; t++) {
          const uint32_t i0 = local_tris[t * 3 + 0];
          const uint32_t i1 = local_tris[t * 3 + 1];
          const uint32_t i2 = local_tris[t * 3 + 2];
          out_blob.append((i0 & 0xFFu) | ((i1 & 0xFFu) << 8u) | ((i2 & 0xFFu) << 16u));
        }

        const bool has_refined = (cl.refined >= 0 && size_t(cl.refined) < groups.size());
        const clodBounds self_bounds = has_refined ? groups[cl.refined].simplified : cl.bounds;
        const float self_err = has_refined ? self_bounds.error : 0.0f;
        /* Keep parent_err bit-exact with group.simplified.error so parent.self_px == child.parent_px. */
        const float parent_err = group.simplified.error;

        uint32_t cflags = VG_CLUSTER_SINGLE_SIDED;
        if (!has_refined) {
          cflags |= VG_CLUSTER_IS_LEAF;
        }

        VGClusterHeader ch = {};
        ch.cull_sphere[0] = cl.bounds.center[0];
        ch.cull_sphere[1] = cl.bounds.center[1];
        ch.cull_sphere[2] = cl.bounds.center[2];
        ch.cull_sphere[3] = cl.bounds.radius;
        ch.self_lod_sphere[0] = self_bounds.center[0];
        ch.self_lod_sphere[1] = self_bounds.center[1];
        ch.self_lod_sphere[2] = self_bounds.center[2];
        ch.self_lod_sphere[3] = self_bounds.radius;
        ch.parent_lod_sphere[0] = group.simplified.center[0];
        ch.parent_lod_sphere[1] = group.simplified.center[1];
        ch.parent_lod_sphere[2] = group.simplified.center[2];
        ch.parent_lod_sphere[3] = group.simplified.radius;
        ch.lod_and_cone[0] = self_err;
        ch.lod_and_cone[1] = parent_err;
        ch.lod_and_cone[2] = pack_cone_axis_cutoff(
            float3(mb.cone_axis[0], mb.cone_axis[1], mb.cone_axis[2]), mb.cone_cutoff);
        ch.lod_and_cone[3] = qscale;
        ch.quant_origin[0] = cmin.x;
        ch.quant_origin[1] = cmin.y;
        ch.quant_origin[2] = cmin.z;
        ch.counts_mat_flags = pack_cluster_counts(vcount, tcount, mat_slot, cflags);
        ch.pos_word_offset = pos_word_ofs;
        ch.attr_word_offset = attr_word_ofs;
        ch.index_word_offset = idx_word_ofs;
        ch.page_id = (uint32_t(std::min(group.depth, 255)) << 24u) |
                     (current_page_id & 0x00FFFFFFu);
        out_clusters.append(ch);

        current_page_max_err = std::max(current_page_max_err, parent_err);
        current_page_level = uint32_t(group.depth);
      }
      return gid;
    });
  }
  flush_page();

  if (out_clusters.is_empty()) {
    if (r_error) {
      *r_error = "clodBuild produced zero clusters";
    }
    return false;
  }

  /* Build RT-LOD slice for EEVEE RTSceneManager (respects 1.5M TLAS cap). */
  Vector<VGRtLodTri> rt_lod;
  build_rt_lod_tris(verts, uvs, all_indices, tri_mats, rt_lod_target_tris, rt_lod);

  /* Resolve cache path and write .vgbin atomically. */
  std::string dna_path;
  const std::string abs_path = make_vg_cache_paths(bmain, mesh, content_hash, dna_path);
  if (abs_path.empty()) {
    if (r_error) {
      *r_error = "Unable to resolve Virtual Geometry cache directory";
    }
    return false;
  }

  auto align64 = [](size_t v) -> size_t { return (v + 63u) & ~size_t(63u); };

  VGFileHeader hdr = {};
  hdr.magic0 = VG_FILE_MAGIC0;
  hdr.magic1 = VG_FILE_MAGIC;
  hdr.version = VG_FILE_VERSION;
  hdr.flags = VG_FLAG_ENABLED | VG_FLAG_HAS_BACKUP;
  hdr.content_hash = content_hash;
  std::memcpy(hdr.aabb_min, &aabb_min, sizeof(float) * 3);
  std::memcpy(hdr.aabb_max, &aabb_max, sizeof(float) * 3);
  hdr.orig_vert_count = uint32_t(verts.size());
  hdr.orig_tri_count = uint32_t(total_tris);
  hdr.total_clusters = uint32_t(out_clusters.size());
  hdr.total_pages = uint32_t(out_pages.size());
  hdr.root_cluster_start = 0;
  hdr.root_cluster_count = uint32_t(out_clusters.size());
  hdr.lod_levels = std::max(1u, max_depth);
  hdr.rt_lod_tri_count = uint32_t(rt_lod.size());
  hdr.material_slot_count = uint32_t(std::max<int>(1, mesh->totcol));

  size_t cursor = sizeof(VGFileHeader);
  hdr.page_table_offset = uint32_t(cursor);
  cursor = align64(cursor + size_t(out_pages.size()) * sizeof(VGPageDesc));
  hdr.clusters_offset = uint32_t(cursor);
  hdr.clusters_size = uint32_t(size_t(out_clusters.size()) * sizeof(VGClusterHeader));
  cursor = align64(cursor + hdr.clusters_size);
  hdr.pages_blob_offset = uint32_t(cursor);
  hdr.pages_blob_size = uint32_t(size_t(out_blob.size()) * sizeof(uint32_t));
  cursor = align64(cursor + hdr.pages_blob_size);
  hdr.rt_lod_offset = uint32_t(cursor);
  hdr.rt_lod_size = uint32_t(size_t(rt_lod.size()) * sizeof(VGRtLodTri));
  cursor = align64(cursor + hdr.rt_lod_size);
  hdr.backup_offset = uint32_t(cursor);
  hdr.backup_compressed_size = uint32_t(backup_zstd.size());
  hdr.backup_uncompressed_size = backup_uncompressed;

  std::ofstream out(abs_path, std::ios::binary | std::ios::trunc);
  if (!out.is_open()) {
    if (r_error) {
      *r_error = "Failed to open .vgbin for writing: " + abs_path;
    }
    return false;
  }

  auto write_pad = [&](size_t target_ofs) {
    const size_t cur = size_t(out.tellp());
    if (target_ofs > cur) {
      static const char kZeros[64] = {};
      out.write(kZeros, std::streamsize(target_ofs - cur));
    }
  };

  out.write(reinterpret_cast<const char *>(&hdr), sizeof(hdr));
  out.write(reinterpret_cast<const char *>(out_pages.data()),
            std::streamsize(size_t(out_pages.size()) * sizeof(VGPageDesc)));
  write_pad(hdr.clusters_offset);
  out.write(reinterpret_cast<const char *>(out_clusters.data()), hdr.clusters_size);
  write_pad(hdr.pages_blob_offset);
  out.write(reinterpret_cast<const char *>(out_blob.data()), hdr.pages_blob_size);
  write_pad(hdr.rt_lod_offset);
  if (!rt_lod.is_empty()) {
    out.write(reinterpret_cast<const char *>(rt_lod.data()), hdr.rt_lod_size);
  }
  write_pad(hdr.backup_offset);
  out.write(reinterpret_cast<const char *>(backup_zstd.data()),
            std::streamsize(backup_zstd.size()));
  out.close();

  /* Replace mesh geometry in-place with lightweight Proxy LOD while preserving material slots. */
  Mesh *proxy = build_simplified_proxy_mesh(
      verts, uvs, all_indices, tri_mats, proxy_target_tris, uv_name);
  BKE_mesh_nomain_to_mesh(proxy, mesh, nullptr, true);

  mesh->vg_flag = VG_FLAG_ENABLED | VG_FLAG_HAS_BACKUP;
  mesh->vg_orig_tri_count = uint32_t(total_tris);
  mesh->vg_cluster_count = uint32_t(out_clusters.size());
  mesh->vg_lod_levels = hdr.lod_levels;
  mesh->vg_content_hash = content_hash;
  STRNCPY(mesh->vg_cache_relpath, dna_path.c_str());

  BKE_mesh_vg_cache_invalidate(content_hash);
  return true;
}

bool BKE_mesh_vg_restore(const Main *bmain, Mesh *mesh, std::string *r_error)
{
  if (!BKE_mesh_vg_is_enabled(mesh)) {
    if (r_error) {
      *r_error = "Mesh is not converted to Virtual Geometry";
    }
    return false;
  }
  const std::optional<std::string> path = BKE_mesh_vg_resolve_path(bmain, mesh);
  if (!path.has_value()) {
    if (r_error) {
      *r_error = "Missing .vgbin path";
    }
    return false;
  }
  std::ifstream in(*path, std::ios::binary);
  if (!in.is_open()) {
    if (r_error) {
      *r_error = "Unable to open .vgbin: " + *path;
    }
    return false;
  }
  VGFileHeader hdr = {};
  in.read(reinterpret_cast<char *>(&hdr), sizeof(hdr));
  if (!in || hdr.magic0 != VG_FILE_MAGIC0 || hdr.magic1 != VG_FILE_MAGIC ||
      hdr.version != VG_FILE_VERSION || hdr.backup_compressed_size == 0)
  {
    if (r_error) {
      *r_error = "Invalid or missing backup section in .vgbin";
    }
    return false;
  }
  std::vector<uint8_t> comp(hdr.backup_compressed_size);
  in.seekg(hdr.backup_offset, std::ios::beg);
  in.read(reinterpret_cast<char *>(comp.data()), std::streamsize(comp.size()));
  if (!in) {
    if (r_error) {
      *r_error = "Failed reading backup section from .vgbin";
    }
    return false;
  }

  if (!deserialize_backup_zstd(
          comp.data(), comp.size(), hdr.backup_uncompressed_size, mesh, r_error))
  {
    return false;
  }

  const uint64_t old_hash = mesh->vg_content_hash;
  mesh->vg_flag = 0;
  mesh->vg_orig_tri_count = 0;
  mesh->vg_cluster_count = 0;
  mesh->vg_lod_levels = 0;
  mesh->vg_content_hash = 0;
  mesh->vg_cache_relpath[0] = '\0';
  BKE_mesh_vg_cache_invalidate(old_hash);
  return true;
}

bool BKE_mesh_vg_rebuild(Main *bmain,
                         Mesh *mesh,
                         uint32_t proxy_target_tris,
                         uint32_t rt_lod_target_tris,
                         std::string *r_error)
{
  if (BKE_mesh_vg_is_enabled(mesh)) {
    if (!BKE_mesh_vg_restore(bmain, mesh, r_error)) {
      return false;
    }
  }
  return BKE_mesh_vg_build(bmain, mesh, proxy_target_tris, rt_lod_target_tris, r_error);
}

std::shared_ptr<VGFileView> BKE_mesh_vg_load_view(const Main *bmain, const Mesh *mesh)
{
  if (!BKE_mesh_vg_is_enabled(mesh)) {
    return nullptr;
  }
  {
    std::lock_guard<std::mutex> lock(g_view_cache_mutex);
    auto it = g_view_cache.find(mesh->vg_content_hash);
    if (it != g_view_cache.end()) {
      return it->second;
    }
  }
  const std::optional<std::string> path = BKE_mesh_vg_resolve_path(bmain, mesh);
  if (!path.has_value()) {
    return nullptr;
  }
  std::ifstream in(*path, std::ios::binary);
  if (!in.is_open()) {
    return nullptr;
  }
  auto view = std::make_shared<VGFileView>();
  view->abs_path = *path;
  in.read(reinterpret_cast<char *>(&view->header), sizeof(VGFileHeader));
  if (!in || view->header.magic0 != VG_FILE_MAGIC0 || view->header.magic1 != VG_FILE_MAGIC ||
      view->header.version != VG_FILE_VERSION)
  {
    return nullptr;
  }

  view->pages.resize(view->header.total_pages);
  in.seekg(view->header.page_table_offset, std::ios::beg);
  in.read(reinterpret_cast<char *>(view->pages.data()),
          std::streamsize(size_t(view->header.total_pages) * sizeof(VGPageDesc)));

  view->clusters.resize(view->header.total_clusters);
  in.seekg(view->header.clusters_offset, std::ios::beg);
  in.read(reinterpret_cast<char *>(view->clusters.data()), view->header.clusters_size);

  const size_t blob_words = size_t(view->header.pages_blob_size) / sizeof(uint32_t);
  view->pages_blob.resize(blob_words);
  in.seekg(view->header.pages_blob_offset, std::ios::beg);
  in.read(reinterpret_cast<char *>(view->pages_blob.data()), view->header.pages_blob_size);

  if (view->header.rt_lod_tri_count > 0 && view->header.rt_lod_size > 0) {
    view->rt_lod.resize(view->header.rt_lod_tri_count);
    in.seekg(view->header.rt_lod_offset, std::ios::beg);
    in.read(reinterpret_cast<char *>(view->rt_lod.data()), view->header.rt_lod_size);
  }

  if (!in) {
    return nullptr;
  }

  std::lock_guard<std::mutex> lock(g_view_cache_mutex);
  g_view_cache[mesh->vg_content_hash] = view;
  return view;
}

uint64_t BKE_mesh_vg_compute_runtime_hash(const Mesh *mesh)
{
  if (mesh == nullptr) {
    return 0;
  }
  const int vnum = mesh->verts_num;
  const int fnum = mesh->faces_num;
  const int cnum = mesh->corners_num;
  if (vnum <= 0 || fnum <= 0 || cnum <= 0) {
    return 0;
  }

  XXH3_state_t *hs = XXH3_createState();
  XXH3_64bits_reset(hs);
  const int meta[4] = {vnum, fnum, cnum, mesh->totcol};
  XXH3_64bits_update(hs, meta, sizeof(meta));

  const Span<float3> positions = mesh->vert_positions();
  const int v_stride = std::max(1, vnum / 64);
  for (int i = 0; i < vnum; i += v_stride) {
    XXH3_64bits_update(hs, &positions[i], sizeof(float3));
  }
  XXH3_64bits_update(hs, &positions[vnum - 1], sizeof(float3));

  const Span<int> corner_verts = mesh->corner_verts();
  const int c_stride = std::max(1, cnum / 64);
  for (int i = 0; i < cnum; i += c_stride) {
    XXH3_64bits_update(hs, &corner_verts[i], sizeof(int));
  }

  const bke::AttributeAccessor attrs = mesh->attributes();
  const StringRefNull uv_name_ref = mesh->active_uv_map_name();
  if (!uv_name_ref.is_empty()) {
    const VArray<float2> uv_va = *attrs.lookup<float2>(uv_name_ref, bke::AttrDomain::Corner);
    if (uv_va) {
      const int u_stride = std::max(1, cnum / 32);
      for (int i = 0; i < cnum; i += u_stride) {
        const float2 uv = uv_va[i];
        XXH3_64bits_update(hs, &uv, sizeof(float2));
      }
    }
  }
  const VArray<int> mat_va = *attrs.lookup<int>("material_index", bke::AttrDomain::Face);
  if (mat_va) {
    const int m_stride = std::max(1, fnum / 32);
    for (int i = 0; i < fnum; i += m_stride) {
      const int m = mat_va[i];
      XXH3_64bits_update(hs, &m, sizeof(int));
    }
  }

  uint64_t h = XXH3_64bits_digest(hs);
  XXH3_freeState(hs);
  /* Set bit 63 to keep auto-runtime hash namespace distinct from explicit .vgbin hashes. */
  h |= (1ULL << 63);
  return (h == 0) ? (1ULL << 63) : h;
}

bool BKE_mesh_vg_extract_snapshot(const Mesh *mesh,
                                  uint64_t content_hash,
                                  VGRawMeshSnapshot &r_snap)
{
  if (mesh == nullptr) {
    return false;
  }
  const Span<int3> corner_tris = mesh->corner_tris();
  if (corner_tris.is_empty()) {
    return false;
  }
  const Span<float3> positions = mesh->vert_positions();
  const Span<int> corner_verts = mesh->corner_verts();
  const Span<float3> corner_normals = mesh->corner_normals();
  const Span<int> tri_faces = mesh->corner_tri_faces();
  const bke::AttributeAccessor attrs = mesh->attributes();
  const StringRefNull uv_name_ref = mesh->active_uv_map_name();
  const VArray<float2> uv_varray = !uv_name_ref.is_empty() ?
                                       *attrs.lookup<float2>(uv_name_ref, bke::AttrDomain::Corner) :
                                       VArray<float2>();
  const VArray<int> mat_varray = *attrs.lookup<int>("material_index", bke::AttrDomain::Face);

  const int64_t total_tris = corner_tris.size();
  r_snap.content_hash = content_hash;
  r_snap.material_slot_count = uint32_t(std::max<int>(1, mesh->totcol));
  r_snap.flat_pos.resize(total_tris * 3);
  r_snap.flat_norm.resize(total_tris * 3);
  r_snap.flat_uv.resize(total_tris * 3);
  r_snap.tri_mats.resize(total_tris);

  for (int64_t t = 0; t < total_tris; t++) {
    const int3 tri = corner_tris[t];
    r_snap.tri_mats[t] = mat_varray ? std::max(0, mat_varray[tri_faces[t]]) : 0;
    for (int k = 0; k < 3; k++) {
      const int ci = tri[k];
      const int vi = corner_verts[ci];
      r_snap.flat_pos[t * 3 + k] = positions[vi];
      r_snap.flat_norm[t * 3 + k] = corner_normals[ci];
      r_snap.flat_uv[t * 3 + k] = uv_varray ? uv_varray[ci] : float2(0.0f);
    }
  }
  return true;
}

std::shared_ptr<VGFileView> BKE_mesh_vg_build_runtime_from_snapshot(const VGRawMeshSnapshot &snap)
{
  const size_t total_tris = size_t(snap.tri_mats.size());
  if (total_tris == 0 || snap.flat_pos.size() != int64_t(total_tris * 3)) {
    return nullptr;
  }

  struct RawVert {
    float3 pos;
    float3 norm;
    float2 uv;
  };
  std::vector<RawVert> flat_verts(total_tris * 3);
  for (size_t i = 0; i < total_tris * 3; i++) {
    flat_verts[i] = {snap.flat_pos[i], snap.flat_norm[i], snap.flat_uv[i]};
  }

  std::vector<unsigned int> remap_table(flat_verts.size());
  const size_t unique_vcount = meshopt_generateVertexRemap(remap_table.data(),
                                                           nullptr,
                                                           flat_verts.size(),
                                                           flat_verts.data(),
                                                           flat_verts.size(),
                                                           sizeof(RawVert));
  if (unique_vcount == 0) {
    return nullptr;
  }

  std::vector<float3> verts(unique_vcount);
  std::vector<float3> norms(unique_vcount);
  std::vector<float2> uvs(unique_vcount);
  std::vector<unsigned int> all_indices(flat_verts.size());
  for (size_t i = 0; i < flat_verts.size(); i++) {
    const unsigned int rv = remap_table[i];
    all_indices[i] = rv;
    verts[rv] = flat_verts[i].pos;
    norms[rv] = flat_verts[i].norm;
    uvs[rv] = flat_verts[i].uv;
  }

  float3 aabb_min(FLT_MAX);
  float3 aabb_max(-FLT_MAX);
  for (const float3 &p : verts) {
    aabb_min = math::min(aabb_min, p);
    aabb_max = math::max(aabb_max, p);
  }

  std::map<int, std::vector<unsigned int>> indices_by_mat;
  for (size_t t = 0; t < total_tris; t++) {
    std::vector<unsigned int> &vec = indices_by_mat[snap.tri_mats[t]];
    vec.push_back(all_indices[t * 3 + 0]);
    vec.push_back(all_indices[t * 3 + 1]);
    vec.push_back(all_indices[t * 3 + 2]);
  }

  clodConfig cfg = clodDefaultConfig(VG_MAX_CLUSTER_TRIS);
  cfg.max_vertices = VG_MAX_CLUSTER_VERTS;
  cfg.max_triangles = VG_MAX_CLUSTER_TRIS;
  cfg.min_triangles = 32;
  cfg.partition_size = 4;
  cfg.optimize_bounds = true;
  cfg.optimize_clusters = true;

  auto view = std::make_shared<VGFileView>();
  Vector<VGClusterHeader> &out_clusters = view->clusters;
  Vector<uint32_t> &out_blob = view->pages_blob;
  Vector<VGPageDesc> &out_pages = view->pages;
  uint32_t max_depth = 0;
  uint32_t current_page_id = 0;
  uint32_t current_page_start_word = 0;
  uint32_t current_page_cluster_start = 0;
  float current_page_max_err = 0.0f;
  uint32_t current_page_level = 0;

  auto flush_page = [&]() {
    const uint32_t words = uint32_t(out_blob.size()) - current_page_start_word;
    const uint32_t ccount = uint32_t(out_clusters.size()) - current_page_cluster_start;
    if (ccount == 0) {
      return;
    }
    VGPageDesc pd = {};
    pd.blob_word_offset = current_page_start_word;
    pd.byte_size = words * sizeof(uint32_t);
    pd.cluster_start = current_page_cluster_start;
    pd.cluster_count = ccount;
    pd.max_parent_error = current_page_max_err;
    pd.dag_level = current_page_level;
    out_pages.append(pd);

    current_page_id++;
    current_page_start_word = uint32_t(out_blob.size());
    current_page_cluster_start = uint32_t(out_clusters.size());
    current_page_max_err = 0.0f;
  };

  struct StoredGroup {
    int depth = 0;
    clodBounds simplified = {};
  };

  for (const auto &kv : indices_by_mat) {
    const uint32_t mat_slot = uint32_t(std::clamp(kv.first, 0, 4095));
    const std::vector<unsigned int> &mat_indices = kv.second;
    if (mat_indices.size() < 3) {
      continue;
    }

    clodMesh cmesh = {};
    cmesh.indices = mat_indices.data();
    cmesh.index_count = mat_indices.size();
    cmesh.vertex_count = verts.size();
    cmesh.vertex_positions = &verts[0].x;
    cmesh.vertex_positions_stride = sizeof(float3);

    std::vector<StoredGroup> groups;
    std::vector<unsigned int> local_verts(VG_MAX_CLUSTER_VERTS);
    std::vector<unsigned char> local_tris(VG_MAX_CLUSTER_TRIS * 3);

    clodBuild(cfg, cmesh, [&](clodGroup group, const clodCluster *clusters, size_t count) -> int {
      const int gid = int(groups.size());
      groups.push_back({group.depth, group.simplified});
      max_depth = std::max(max_depth, uint32_t(group.depth + 1));

      for (size_t ci = 0; ci < count; ci++) {
        const clodCluster &cl = clusters[ci];
        const uint32_t tcount = uint32_t(cl.index_count / 3);
        if (tcount == 0) {
          continue;
        }
        const size_t vcount_sz = clodLocalIndices(
            local_verts.data(), local_tris.data(), cl.indices, cl.index_count);
        const uint32_t vcount = uint32_t(std::min<size_t>(vcount_sz, VG_MAX_CLUSTER_VERTS));

        if (uint32_t(out_blob.size() - current_page_start_word) * sizeof(uint32_t) >=
            VG_PAGE_TARGET_BYTES)
        {
          flush_page();
        }

        float3 cmin(FLT_MAX);
        float3 cmax(-FLT_MAX);
        for (uint32_t v = 0; v < vcount; v++) {
          const float3 &p = verts[local_verts[v]];
          cmin = math::min(cmin, p);
          cmax = math::max(cmax, p);
        }
        const float3 cext = cmax - cmin;
        const float qscale = std::max({cext.x, cext.y, cext.z, 1e-5f});
        const float inv_qscale = 1.0f / qscale;

        const meshopt_Bounds mb = meshopt_computeClusterBounds(
            cl.indices, cl.index_count, &verts[0].x, verts.size(), sizeof(float3));

        const uint32_t pos_word_ofs = uint32_t(out_blob.size());
        for (uint32_t v = 0; v < vcount; v++) {
          const uint32_t gi = local_verts[v];
          const float3 &p = verts[gi];
          const float2 oct_n = oct_encode_unit(norms[gi]);
          VGVertPosPacked vp = {};
          vp.px = pack_unorm16((p.x - cmin.x) * inv_qscale);
          vp.py = pack_unorm16((p.y - cmin.y) * inv_qscale);
          vp.pz = pack_unorm16((p.z - cmin.z) * inv_qscale);
          vp.nx = pack_snorm8(oct_n.x);
          vp.ny = pack_snorm8(oct_n.y);
          uint32_t w0 = 0, w1 = 0;
          std::memcpy(&w0, &vp, 4);
          std::memcpy(&w1, reinterpret_cast<const uint8_t *>(&vp) + 4, 4);
          out_blob.append(w0);
          out_blob.append(w1);
        }

        const uint32_t attr_word_ofs = uint32_t(out_blob.size());
        for (uint32_t v = 0; v < vcount; v++) {
          const uint32_t gi = local_verts[v];
          const float2 uv = uvs[gi];
          const float3 n = math::normalize(norms[gi]);
          const float3 t_ref = (std::abs(n.z) < 0.99f) ? float3(0, 0, 1) : float3(1, 0, 0);
          const float3 tan = math::normalize(math::cross(t_ref, n));
          const float2 oct_t = oct_encode_unit(tan);
          VGVertAttrPacked va = {};
          va.u = meshopt_quantizeHalf(uv.x);
          va.v = meshopt_quantizeHalf(uv.y);
          va.tx = pack_snorm8(oct_t.x);
          va.ty = pack_snorm8(oct_t.y);
          va.tsign = 1;
          va._pad = 0;
          uint32_t w0 = 0, w1 = 0;
          std::memcpy(&w0, &va, 4);
          std::memcpy(&w1, reinterpret_cast<const uint8_t *>(&va) + 4, 4);
          out_blob.append(w0);
          out_blob.append(w1);
        }

        const uint32_t idx_word_ofs = uint32_t(out_blob.size());
        for (uint32_t t = 0; t < tcount; t++) {
          const uint32_t i0 = local_tris[t * 3 + 0];
          const uint32_t i1 = local_tris[t * 3 + 1];
          const uint32_t i2 = local_tris[t * 3 + 2];
          out_blob.append((i0 & 0xFFu) | ((i1 & 0xFFu) << 8u) | ((i2 & 0xFFu) << 16u));
        }

        const bool has_refined = (cl.refined >= 0 && size_t(cl.refined) < groups.size());
        const clodBounds self_bounds = has_refined ? groups[cl.refined].simplified : cl.bounds;
        const float self_err = has_refined ? self_bounds.error : 0.0f;
        const float parent_err = group.simplified.error;

        uint32_t cflags = VG_CLUSTER_SINGLE_SIDED;
        if (!has_refined) {
          cflags |= VG_CLUSTER_IS_LEAF;
        }

        VGClusterHeader ch = {};
        ch.cull_sphere[0] = cl.bounds.center[0];
        ch.cull_sphere[1] = cl.bounds.center[1];
        ch.cull_sphere[2] = cl.bounds.center[2];
        ch.cull_sphere[3] = cl.bounds.radius;
        ch.self_lod_sphere[0] = self_bounds.center[0];
        ch.self_lod_sphere[1] = self_bounds.center[1];
        ch.self_lod_sphere[2] = self_bounds.center[2];
        ch.self_lod_sphere[3] = self_bounds.radius;
        ch.parent_lod_sphere[0] = group.simplified.center[0];
        ch.parent_lod_sphere[1] = group.simplified.center[1];
        ch.parent_lod_sphere[2] = group.simplified.center[2];
        ch.parent_lod_sphere[3] = group.simplified.radius;
        ch.lod_and_cone[0] = self_err;
        ch.lod_and_cone[1] = parent_err;
        ch.lod_and_cone[2] = pack_cone_axis_cutoff(
            float3(mb.cone_axis[0], mb.cone_axis[1], mb.cone_axis[2]), mb.cone_cutoff);
        ch.lod_and_cone[3] = qscale;
        ch.quant_origin[0] = cmin.x;
        ch.quant_origin[1] = cmin.y;
        ch.quant_origin[2] = cmin.z;
        ch.counts_mat_flags = pack_cluster_counts(vcount, tcount, mat_slot, cflags);
        ch.pos_word_offset = pos_word_ofs;
        ch.attr_word_offset = attr_word_ofs;
        ch.index_word_offset = idx_word_ofs;
        ch.page_id = (uint32_t(std::min(group.depth, 255)) << 24u) |
                     (current_page_id & 0x00FFFFFFu);
        out_clusters.append(ch);

        current_page_max_err = std::max(current_page_max_err, parent_err);
        current_page_level = uint32_t(group.depth);
      }
      return gid;
    });
  }
  flush_page();

  if (out_clusters.is_empty() || out_blob.is_empty()) {
    return nullptr;
  }

  VGFileHeader &hdr = view->header;
  hdr.magic0 = VG_FILE_MAGIC0;
  hdr.magic1 = VG_FILE_MAGIC;
  hdr.version = VG_FILE_VERSION;
  hdr.flags = VG_FLAG_ENABLED | VG_FLAG_AUTO;
  hdr.content_hash = snap.content_hash;
  std::memcpy(hdr.aabb_min, &aabb_min, sizeof(float) * 3);
  std::memcpy(hdr.aabb_max, &aabb_max, sizeof(float) * 3);
  hdr.orig_vert_count = uint32_t(verts.size());
  hdr.orig_tri_count = uint32_t(total_tris);
  hdr.total_clusters = uint32_t(out_clusters.size());
  hdr.total_pages = uint32_t(out_pages.size());
  hdr.root_cluster_start = 0;
  hdr.root_cluster_count = uint32_t(out_clusters.size());
  hdr.lod_levels = std::max(1u, max_depth);
  hdr.material_slot_count = snap.material_slot_count;
  return view;
}

/** \} */

}  // namespace blender
