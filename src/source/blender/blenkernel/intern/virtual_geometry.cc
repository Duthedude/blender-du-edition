/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <vector>

#include "meshoptimizer.h"
#define CLUSTERLOD_IMPLEMENTATION
#include "clusterlod.h"

#include "xxhash.h"
#include "zstd.h"

#include "MEM_guardedalloc.h"

#include "BLI_array.hh"
#include "BLI_bounds.hh"
#include "BLI_cpp_type.hh"
#include "BLI_fileops.hh"
#include "BLI_listbase.hh"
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
#include "DNA_meshdata_types.h"
#include "DNA_object_types.h"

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
  uint32_t has_uv0;        /* v1: has_uv0; v2: has_corner_edges */
  uint32_t has_mat_index;  /* v1: has_mat_index; v2: attr_count */
  uint32_t has_sharp_face; /* v1: has_sharp_face; v2: vgroup_count */
  uint32_t vgroup_active_index;
  uint32_t has_dverts;
  uint32_t _pad;
};

struct BackupAttrHeader {
  uint32_t name_len;
  uint8_t domain;
  uint8_t data_type;
  uint16_t _pad;
  uint32_t elem_count;
  uint32_t byte_size;
};

static bool is_valid_backup_domain(uint8_t d)
{
  const bke::AttrDomain dom = bke::AttrDomain(d);
  return ELEM(
      dom, bke::AttrDomain::Point, bke::AttrDomain::Edge, bke::AttrDomain::Face, bke::AttrDomain::Corner);
}

static bool is_valid_trivial_backup_attr_type(uint8_t t)
{
  const bke::AttrType at = bke::AttrType(t);
  return ELEM(at,
              bke::AttrType::Bool,
              bke::AttrType::Int8,
              bke::AttrType::Int16_2D,
              bke::AttrType::Int32,
              bke::AttrType::Int32_2D,
              bke::AttrType::Float,
              bke::AttrType::Float2,
              bke::AttrType::Float3,
              bke::AttrType::Float4,
              bke::AttrType::Float4x4,
              bke::AttrType::ColorByte,
              bke::AttrType::ColorFloat,
              bke::AttrType::Quaternion);
}

static bool serialize_backup_zstd(const Mesh &mesh,
                                  std::vector<uint8_t> &r_compressed,
                                  uint32_t &r_uncompressed_size)
{
  const Span<float3> positions = mesh.vert_positions();
  const Span<int2> edges = mesh.edges();
  const Span<int> face_offsets = mesh.face_offsets();
  const Span<int> corner_verts = mesh.corner_verts();
  const Span<int> corner_edges = mesh.corner_edges();
  const bool has_corner_edges = !corner_verts.is_empty() &&
                                (corner_edges.size() == corner_verts.size());

  std::set<std::string> vgroup_name_set;
  std::vector<const bDeformGroup *> vgroups;
  for (const bDeformGroup &dg : mesh.vertex_group_names) {
    vgroups.push_back(&dg);
    vgroup_name_set.insert(dg.name);
  }
  const Span<MDeformVert> dverts = mesh.deform_verts();
  const bool has_dverts = !dverts.is_empty() && (dverts.size() == positions.size());

  struct SerializedAttr {
    std::string name;
    bke::AttrDomain domain;
    bke::AttrType data_type;
    uint32_t elem_count;
    std::vector<uint8_t> bytes;
  };
  std::vector<SerializedAttr> serialized_attrs;

  const bke::AttributeAccessor attrs = mesh.attributes();
  attrs.foreach_attribute([&](const bke::AttributeIter &iter) {
    if (iter.name == "position" || iter.name == ".edge_verts" || iter.name == ".corner_vert" ||
        iter.name == ".corner_edge")
    {
      return;
    }
    if (!iter.storage_type.has_value() || vgroup_name_set.count(std::string(iter.name)) != 0) {
      /* Vertex groups are serialized natively via vertex_group_names + deform_verts. */
      return;
    }
    if (!is_valid_backup_domain(uint8_t(iter.domain)) ||
        !is_valid_trivial_backup_attr_type(uint8_t(iter.data_type)))
    {
      return;
    }
    const bke::GAttributeReader reader = iter.get();
    if (!reader) {
      return;
    }
    const CPPType &cpp_type = reader.varray.type();
    if (!cpp_type.is_trivial || cpp_type.size <= 0) {
      return;
    }
    const int64_t count = reader.varray.size();
    const size_t byte_size = size_t(count) * size_t(cpp_type.size);
    SerializedAttr sa;
    sa.name = std::string(iter.name);
    sa.domain = iter.domain;
    sa.data_type = iter.data_type;
    sa.elem_count = uint32_t(count);
    sa.bytes.resize(byte_size);
    if (count > 0) {
      reader.varray.materialize_to_uninitialized(sa.bytes.data());
    }
    serialized_attrs.push_back(std::move(sa));
  });

  BackupHeader bh = {};
  bh.magic = 0x4B424756u;
  bh.version = 2u;
  bh.vert_count = uint32_t(positions.size());
  bh.edge_count = uint32_t(edges.size());
  bh.face_count = uint32_t(mesh.faces_num);
  bh.corner_count = uint32_t(corner_verts.size());
  bh.has_uv0 = has_corner_edges ? 1u : 0u;
  bh.has_mat_index = uint32_t(serialized_attrs.size());
  bh.has_sharp_face = uint32_t(vgroups.size());
  bh.vgroup_active_index = uint32_t(mesh.vertex_group_active_index);
  bh.has_dverts = has_dverts ? 1u : 0u;

  std::vector<uint8_t> raw;
  size_t est = sizeof(bh) + positions.size() * sizeof(float3) + edges.size() * sizeof(int2) +
               face_offsets.size() * sizeof(int) + corner_verts.size() * sizeof(int) +
               (has_corner_edges ? corner_edges.size() * sizeof(int) : 0);
  for (const SerializedAttr &sa : serialized_attrs) {
    est += sizeof(BackupAttrHeader) + sa.name.size() + sa.bytes.size();
  }
  raw.reserve(est);

  auto append_bytes = [&](const void *ptr, size_t n) {
    const uint8_t *b = static_cast<const uint8_t *>(ptr);
    raw.insert(raw.end(), b, b + n);
  };
  auto append_opt_str = [&](const char *s) {
    const uint32_t len = (s != nullptr) ? uint32_t(std::strlen(s)) : 0u;
    append_bytes(&len, sizeof(len));
    if (len > 0) {
      append_bytes(s, len);
    }
  };

  append_bytes(&bh, sizeof(bh));
  if (!positions.is_empty()) {
    append_bytes(positions.data(), positions.size() * sizeof(float3));
  }
  if (!edges.is_empty()) {
    append_bytes(edges.data(), edges.size() * sizeof(int2));
  }
  if (mesh.faces_num > 0 && !face_offsets.is_empty()) {
    append_bytes(face_offsets.data(), (size_t(mesh.faces_num) + 1) * sizeof(int));
  }
  if (!corner_verts.is_empty()) {
    append_bytes(corner_verts.data(), corner_verts.size() * sizeof(int));
  }
  if (has_corner_edges) {
    append_bytes(corner_edges.data(), corner_edges.size() * sizeof(int));
  }

  for (const SerializedAttr &sa : serialized_attrs) {
    BackupAttrHeader ah = {};
    ah.name_len = uint32_t(sa.name.size());
    ah.domain = uint8_t(sa.domain);
    ah.data_type = uint8_t(sa.data_type);
    ah.elem_count = sa.elem_count;
    ah.byte_size = uint32_t(sa.bytes.size());
    append_bytes(&ah, sizeof(ah));
    if (ah.name_len > 0) {
      append_bytes(sa.name.data(), ah.name_len);
    }
    if (!sa.bytes.empty()) {
      append_bytes(sa.bytes.data(), sa.bytes.size());
    }
  }

  /* Active/default UV & color attribute metadata strings. */
  append_opt_str(mesh.active_uv_map_attribute);
  append_opt_str(mesh.default_uv_map_attribute);
  append_opt_str(mesh.stencil_uv_map_attribute);
  append_opt_str(mesh.clone_uv_map_attribute);
  append_opt_str(mesh.active_color_attribute);
  append_opt_str(mesh.default_color_attribute);

  /* Vertex groups + per-vertex weights. */
  for (const bDeformGroup *dg : vgroups) {
    append_bytes(dg->name, sizeof(dg->name));
    const uint8_t flag_b = uint8_t(dg->flag);
    append_bytes(&flag_b, sizeof(flag_b));
  }
  if (has_dverts) {
    for (int64_t v = 0; v < dverts.size(); v++) {
      const uint32_t tw = uint32_t(std::max(0, dverts[v].totweight));
      append_bytes(&tw, sizeof(tw));
      if (tw > 0 && dverts[v].dw != nullptr) {
        append_bytes(dverts[v].dw, size_t(tw) * sizeof(MDeformWeight));
      }
    }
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
  if (bh.magic != 0x4B424756u || (bh.version != 1u && bh.version != 2u)) {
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
  auto read_opt_str = [&](char *&dst_ptr) -> bool {
    uint32_t len = 0;
    if (!read_bytes(&len, sizeof(len))) {
      return false;
    }
    MEM_SAFE_DELETE(dst_ptr);
    if (len > 0) {
      std::string s(len, '\0');
      if (!read_bytes(s.data(), len)) {
        return false;
      }
      dst_ptr = BLI_strdup(s.c_str());
    }
    return true;
  };

  Mesh *tmp = BKE_mesh_new_nomain(
      int(bh.vert_count), int(bh.edge_count), int(bh.face_count), int(bh.corner_count));

  const bool ok_verts = (bh.vert_count == 0) ||
                        read_bytes(tmp->vert_positions_for_write().data(),
                                   size_t(bh.vert_count) * sizeof(float3));
  const bool ok_edges = (bh.edge_count == 0) ||
                        read_bytes(tmp->edges_for_write().data(),
                                   size_t(bh.edge_count) * sizeof(int2));
  const bool ok_foff = (bh.face_count == 0) ||
                       read_bytes(tmp->face_offsets_for_write().data(),
                                  (size_t(bh.face_count) + 1) * sizeof(int));
  const bool ok_cverts = (bh.corner_count == 0) ||
                         read_bytes(tmp->corner_verts_for_write().data(),
                                    size_t(bh.corner_count) * sizeof(int));
  if (!ok_verts || !ok_edges || !ok_foff || !ok_cverts) {
    BKE_id_free(nullptr, tmp);
    if (r_error) {
      *r_error = "Truncated Virtual Geometry backup geometry";
    }
    return false;
  }

  bke::MutableAttributeAccessor attrs = tmp->attributes_for_write();

  if (bh.version == 1u) {
    if (bh.has_uv0 && bh.corner_count > 0) {
      const StringRefNull uv_name_ref = dst_mesh->active_uv_map_name();
      const char *uv_name = !uv_name_ref.is_empty() ? uv_name_ref.c_str() : "UVMap";
      bke::SpanAttributeWriter<float2> uv_writer = attrs.lookup_or_add_for_write_span<float2>(
          uv_name, bke::AttrDomain::Corner);
      if (uv_writer) {
        read_bytes(uv_writer.span.data(), size_t(bh.corner_count) * sizeof(float2));
        uv_writer.finish();
        tmp->uv_maps_active_set(uv_name);
        tmp->uv_maps_default_set(uv_name);
      }
    }
    if (bh.has_mat_index && bh.face_count > 0) {
      bke::SpanAttributeWriter<int> mat_writer = attrs.lookup_or_add_for_write_span<int>(
          "material_index", bke::AttrDomain::Face);
      if (mat_writer) {
        read_bytes(mat_writer.span.data(), size_t(bh.face_count) * sizeof(int));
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
    /* Preserve loose edges even when restoring legacy v1 backups. */
    bke::mesh_calc_edges(*tmp, true, false);
    tmp->tag_topology_changed();
    BKE_mesh_nomain_to_mesh(tmp, dst_mesh, nullptr, true);
    return true;
  }

  /* Version 2 lossless restore: exact corner_edges (preserves loose edges & edge indices),
   * all generic/builtin attributes (UVs, colors, seams, sharp, creases), and vertex groups. */
  const bool has_corner_edges = (bh.has_uv0 != 0u) && (bh.corner_count > 0);
  if (has_corner_edges) {
    if (!read_bytes(tmp->corner_edges_for_write().data(),
                    size_t(bh.corner_count) * sizeof(int)))
    {
      BKE_id_free(nullptr, tmp);
      if (r_error) {
        *r_error = "Truncated Virtual Geometry backup corner edges";
      }
      return false;
    }
  }
  else {
    bke::mesh_calc_edges(*tmp, true, false);
  }

  const uint32_t attr_count = bh.has_mat_index;
  for (uint32_t ai = 0; ai < attr_count; ai++) {
    BackupAttrHeader ah = {};
    if (!read_bytes(&ah, sizeof(ah))) {
      BKE_id_free(nullptr, tmp);
      if (r_error) {
        *r_error = "Truncated Virtual Geometry backup attribute header";
      }
      return false;
    }
    std::string attr_name(ah.name_len, '\0');
    if (ah.name_len > 0 && !read_bytes(attr_name.data(), ah.name_len)) {
      BKE_id_free(nullptr, tmp);
      if (r_error) {
        *r_error = "Truncated Virtual Geometry backup attribute name";
      }
      return false;
    }
    std::vector<uint8_t> attr_bytes(ah.byte_size);
    if (ah.byte_size > 0 && !read_bytes(attr_bytes.data(), ah.byte_size)) {
      BKE_id_free(nullptr, tmp);
      if (r_error) {
        *r_error = "Truncated Virtual Geometry backup attribute data";
      }
      return false;
    }
    if (!is_valid_backup_domain(ah.domain) || !is_valid_trivial_backup_attr_type(ah.data_type)) {
      continue;
    }
    const bke::AttrDomain dom = bke::AttrDomain(ah.domain);
    const bke::AttrType dtype = bke::AttrType(ah.data_type);
    const CPPType &cpp_type = bke::attribute_type_to_cpp_type(dtype);
    if (int64_t(ah.elem_count) != attrs.domain_size(dom) ||
        size_t(ah.elem_count) * size_t(cpp_type.size) != size_t(ah.byte_size))
    {
      continue;
    }
    bke::GSpanAttributeWriter writer = attrs.lookup_or_add_for_write_only_span(
        attr_name, dom, dtype);
    if (writer && writer.span.size_in_bytes() == int64_t(ah.byte_size)) {
      if (ah.byte_size > 0) {
        std::memcpy(writer.span.data(), attr_bytes.data(), ah.byte_size);
      }
      writer.finish();
    }
  }

  if (!read_opt_str(tmp->active_uv_map_attribute) ||
      !read_opt_str(tmp->default_uv_map_attribute) ||
      !read_opt_str(tmp->stencil_uv_map_attribute) ||
      !read_opt_str(tmp->clone_uv_map_attribute) ||
      !read_opt_str(tmp->active_color_attribute) ||
      !read_opt_str(tmp->default_color_attribute))
  {
    BKE_id_free(nullptr, tmp);
    if (r_error) {
      *r_error = "Truncated Virtual Geometry backup metadata";
    }
    return false;
  }

  const uint32_t vgroup_count = bh.has_sharp_face;
  const int saved_vg_active = int(bh.vgroup_active_index);
  for (uint32_t gi = 0; gi < vgroup_count; gi++) {
    bDeformGroup *dg = MEM_new<bDeformGroup>(__func__);
    uint8_t flag_b = 0;
    if (!read_bytes(dg->name, sizeof(dg->name)) || !read_bytes(&flag_b, sizeof(flag_b))) {
      MEM_delete(dg);
      BKE_id_free(nullptr, tmp);
      if (r_error) {
        *r_error = "Truncated Virtual Geometry backup vertex groups";
      }
      return false;
    }
    dg->name[sizeof(dg->name) - 1] = '\0';
    dg->flag = ebDeformGroup_Flag(flag_b);
    BLI_addtail(&tmp->vertex_group_names, dg);
  }
  tmp->vertex_group_active_index = saved_vg_active;

  if (bh.has_dverts != 0u && bh.vert_count > 0) {
    MutableSpan<MDeformVert> dverts = tmp->deform_verts_for_write();
    for (uint32_t v = 0; v < bh.vert_count; v++) {
      uint32_t tw = 0;
      if (!read_bytes(&tw, sizeof(tw))) {
        BKE_id_free(nullptr, tmp);
        if (r_error) {
          *r_error = "Truncated Virtual Geometry backup vertex weights";
        }
        return false;
      }
      dverts[v].totweight = int(tw);
      dverts[v].flag = 0;
      if (tw > 0) {
        dverts[v].dw = MEM_new_array_uninitialized<MDeformWeight>(tw, __func__);
        if (!read_bytes(dverts[v].dw, size_t(tw) * sizeof(MDeformWeight))) {
          BKE_id_free(nullptr, tmp);
          if (r_error) {
            *r_error = "Truncated Virtual Geometry backup vertex weight data";
          }
          return false;
        }
      }
      else {
        dverts[v].dw = nullptr;
      }
    }
  }

  tmp->tag_topology_changed();
  BKE_mesh_nomain_to_mesh(tmp, dst_mesh, nullptr, true);
  dst_mesh->vertex_group_active_index = saved_vg_active;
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
    BLI_dir_create_recursive(cache_dir);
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

static void simplify_preserve_materials(const std::vector<float3> &verts,
                                        const std::vector<uint32_t> &indices,
                                        const std::vector<int> &tri_mats,
                                        uint32_t target_tris,
                                        float target_error,
                                        std::vector<unsigned int> &r_out_idx,
                                        std::vector<int> &r_out_mats)
{
  r_out_idx.clear();
  r_out_mats.clear();
  const uint32_t src_tris = uint32_t(indices.size() / 3);
  if (src_tris == 0) {
    return;
  }
  const uint32_t eff_target_tris = std::min(src_tris, std::max(target_tris, 64u));

  std::map<int, std::vector<unsigned int>> groups;
  for (uint32_t t = 0; t < src_tris; t++) {
    const int mat_id = (t < tri_mats.size()) ? std::max(0, tri_mats[t]) : 0;
    std::vector<unsigned int> &vec = groups[mat_id];
    vec.push_back(indices[t * 3 + 0]);
    vec.push_back(indices[t * 3 + 1]);
    vec.push_back(indices[t * 3 + 2]);
  }

  const bool multi_mat = (groups.size() > 1);
  r_out_idx.reserve(size_t(eff_target_tris) * 3u);
  r_out_mats.reserve(eff_target_tris);

  for (const auto &kv : groups) {
    const int mat_id = kv.first;
    const std::vector<unsigned int> &mat_idx = kv.second;
    const size_t mat_tris = mat_idx.size() / 3u;
    if (mat_tris == 0) {
      continue;
    }
    const size_t mat_target_tris = std::max<size_t>(
        1u, size_t(std::llround(double(eff_target_tris) * double(mat_tris) / double(src_tris))));
    const size_t mat_target_idx = std::min(mat_idx.size(), mat_target_tris * 3u);

    std::vector<unsigned int> sub_out(mat_idx.size());
    float out_err = 0.0f;
    size_t count = 0;
    if (multi_mat) {
      count = meshopt_simplify(sub_out.data(),
                               mat_idx.data(),
                               mat_idx.size(),
                               &verts[0].x,
                               verts.size(),
                               sizeof(float3),
                               mat_target_idx,
                               target_error,
                               meshopt_SimplifySparse | meshopt_SimplifyLockBorder |
                                   meshopt_SimplifyPermissive,
                               &out_err);
    }
    if (!multi_mat || count > mat_target_idx + mat_target_idx / 2u || count < 3) {
      const unsigned int opts = multi_mat ? (meshopt_SimplifySparse | meshopt_SimplifyPermissive) :
                                            meshopt_SimplifyPermissive;
      count = meshopt_simplify(sub_out.data(),
                               mat_idx.data(),
                               mat_idx.size(),
                               &verts[0].x,
                               verts.size(),
                               sizeof(float3),
                               mat_target_idx,
                               target_error,
                               opts,
                               &out_err);
    }
    if (count > mat_target_idx + mat_target_idx / 2u || count < 3) {
      count = meshopt_simplifySloppy(sub_out.data(),
                                     mat_idx.data(),
                                     mat_idx.size(),
                                     &verts[0].x,
                                     verts.size(),
                                     sizeof(float3),
                                     mat_target_idx,
                                     1.0f,
                                     &out_err);
    }
    if (count < 3) {
      sub_out = mat_idx;
      count = mat_idx.size();
    }
    const size_t emitted_tris = count / 3u;
    r_out_idx.insert(r_out_idx.end(), sub_out.begin(), sub_out.begin() + emitted_tris * 3u);
    r_out_mats.insert(r_out_mats.end(), emitted_tris, mat_id);
  }
}

static Mesh *build_simplified_proxy_mesh(const std::vector<float3> &verts,
                                         const std::vector<float2> &uvs,
                                         const std::vector<uint32_t> &indices,
                                         const std::vector<int> &tri_mats,
                                         uint32_t target_tris,
                                         const char *uv_name)
{
  std::vector<unsigned int> out_idx;
  std::vector<int> out_tri_mats;
  simplify_preserve_materials(verts, indices, tri_mats, target_tris, 0.5f, out_idx, out_tri_mats);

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
      proxy->uv_maps_active_set(uv_name);
      proxy->uv_maps_default_set(uv_name);
    }
  }

  /* Preserve per-triangle material indices across multi-material simplified proxy meshes. */
  bool any_nonzero_mat = false;
  for (int m : out_tri_mats) {
    if (m != 0) {
      any_nonzero_mat = true;
      break;
    }
  }
  if (any_nonzero_mat && p_tris > 0) {
    bke::SpanAttributeWriter<int> mat_w = attrs.lookup_or_add_for_write_span<int>(
        "material_index", bke::AttrDomain::Face);
    if (mat_w) {
      for (uint32_t t = 0; t < p_tris; t++) {
        mat_w.span[t] = (t < out_tri_mats.size()) ? out_tri_mats[t] : 0;
      }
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
  std::vector<unsigned int> out_idx;
  std::vector<int> out_tri_mats;
  simplify_preserve_materials(verts, indices, tri_mats, target_tris, 0.25f, out_idx, out_tri_mats);
  const uint32_t out_tris = uint32_t(out_idx.size() / 3);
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
    rt.material_index = uint32_t(std::max(0, (t < out_tri_mats.size()) ? out_tri_mats[t] : 0));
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
  if (BKE_mesh_vg_is_enabled(mesh)) {
    if (r_error) {
      *r_error = "Mesh is already converted to Virtual Geometry; use Rebuild or Restore instead";
    }
    return false;
  }
  if (mesh->key != nullptr) {
    if (r_error) {
      *r_error = "Meshes with Shape Keys cannot be converted to Virtual Geometry";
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

  /* Compute mesh bounds and content hash (XXH3_64bits).
   * Fold welded geometry/normals/UVs plus original topology, all mesh attributes (UV layers,
   * sharp_face, sharp_edge, custom normals, color attributes, etc.), active attribute names,
   * and vertex groups/weights so meshes sharing topology never collide on the same .vgbin file. */
  float3 aabb_min(FLT_MAX);
  float3 aabb_max(-FLT_MAX);
  for (const float3 &p : verts) {
    aabb_min = math::min(aabb_min, p);
    aabb_max = math::max(aabb_max, p);
  }
  XXH3_state_t *hstate = XXH3_createState();
  XXH3_64bits_reset(hstate);
  XXH3_64bits_update(hstate, verts.data(), verts.size() * sizeof(float3));
  XXH3_64bits_update(hstate, norms.data(), norms.size() * sizeof(float3));
  XXH3_64bits_update(hstate, uvs.data(), uvs.size() * sizeof(float2));
  XXH3_64bits_update(hstate, all_indices.data(), all_indices.size() * sizeof(unsigned int));
  XXH3_64bits_update(hstate, tri_mats.data(), tri_mats.size() * sizeof(int));

  const int orig_meta[5] = {
      mesh->verts_num, mesh->edges_num, mesh->faces_num, mesh->corners_num, mesh->totcol};
  XXH3_64bits_update(hstate, orig_meta, sizeof(orig_meta));
  const Span<int2> orig_edges = mesh->edges();
  if (!orig_edges.is_empty()) {
    XXH3_64bits_update(hstate, orig_edges.data(), orig_edges.size() * sizeof(int2));
  }
  const Span<int> orig_face_offsets = mesh->face_offsets();
  if (mesh->faces_num > 0 && !orig_face_offsets.is_empty()) {
    XXH3_64bits_update(
        hstate, orig_face_offsets.data(), (size_t(mesh->faces_num) + 1) * sizeof(int));
  }
  if (!corner_verts.is_empty()) {
    XXH3_64bits_update(hstate, corner_verts.data(), corner_verts.size() * sizeof(int));
  }
  if (!corner_normals.is_empty()) {
    XXH3_64bits_update(hstate, corner_normals.data(), corner_normals.size() * sizeof(float3));
  }

  auto hash_opt_str = [&](const char *s) {
    const uint32_t len = (s != nullptr) ? uint32_t(std::strlen(s)) : 0u;
    XXH3_64bits_update(hstate, &len, sizeof(len));
    if (len > 0) {
      XXH3_64bits_update(hstate, s, len);
    }
  };
  hash_opt_str(mesh->active_uv_map_attribute);
  hash_opt_str(mesh->default_uv_map_attribute);
  hash_opt_str(mesh->stencil_uv_map_attribute);
  hash_opt_str(mesh->clone_uv_map_attribute);
  hash_opt_str(mesh->active_color_attribute);
  hash_opt_str(mesh->default_color_attribute);

  std::set<std::string> vgroup_name_set;
  const int32_t vg_active_idx = mesh->vertex_group_active_index;
  XXH3_64bits_update(hstate, &vg_active_idx, sizeof(vg_active_idx));
  uint32_t vg_count = 0;
  for (const bDeformGroup &dg : mesh->vertex_group_names) {
    vg_count++;
    const size_t nlen = size_t(std::find(dg.name, dg.name + sizeof(dg.name), '\0') - dg.name);
    const uint32_t nlen32 = uint32_t(nlen);
    const uint8_t flag_b = uint8_t(dg.flag);
    XXH3_64bits_update(hstate, &nlen32, sizeof(nlen32));
    if (nlen > 0) {
      XXH3_64bits_update(hstate, dg.name, nlen);
    }
    XXH3_64bits_update(hstate, &flag_b, sizeof(flag_b));
    vgroup_name_set.emplace(dg.name, nlen);
  }
  XXH3_64bits_update(hstate, &vg_count, sizeof(vg_count));

  const Span<MDeformVert> dverts = mesh->deform_verts();
  const uint8_t has_dverts = (!dverts.is_empty() && dverts.size() == positions.size()) ? 1u : 0u;
  XXH3_64bits_update(hstate, &has_dverts, sizeof(has_dverts));
  if (has_dverts != 0u) {
    for (int64_t v = 0; v < dverts.size(); v++) {
      const uint32_t tw = uint32_t(std::max(0, dverts[v].totweight));
      XXH3_64bits_update(hstate, &tw, sizeof(tw));
      if (tw > 0 && dverts[v].dw != nullptr) {
        for (uint32_t wi = 0; wi < tw; wi++) {
          const uint32_t def_nr = dverts[v].dw[wi].def_nr;
          const float weight = dverts[v].dw[wi].weight;
          XXH3_64bits_update(hstate, &def_nr, sizeof(def_nr));
          XXH3_64bits_update(hstate, &weight, sizeof(weight));
        }
      }
    }
  }

  struct HashAttrDesc {
    std::string name;
    bke::AttrDomain domain;
    bke::AttrType data_type;
  };
  std::vector<HashAttrDesc> hash_attrs;
  attrs.foreach_attribute([&](const bke::AttributeIter &iter) {
    if (iter.name == "position" || iter.name == ".edge_verts" || iter.name == ".corner_vert" ||
        iter.name == ".corner_edge")
    {
      return;
    }
    if (!iter.storage_type.has_value() || vgroup_name_set.count(std::string(iter.name)) != 0) {
      return;
    }
    if (!is_valid_backup_domain(uint8_t(iter.domain)) ||
        !is_valid_trivial_backup_attr_type(uint8_t(iter.data_type)))
    {
      return;
    }
    hash_attrs.push_back({std::string(iter.name), iter.domain, iter.data_type});
  });
  std::sort(hash_attrs.begin(),
            hash_attrs.end(),
            [](const HashAttrDesc &a, const HashAttrDesc &b) {
              if (a.name != b.name) {
                return a.name < b.name;
              }
              if (a.domain != b.domain) {
                return uint8_t(a.domain) < uint8_t(b.domain);
              }
              return uint8_t(a.data_type) < uint8_t(b.data_type);
            });
  const uint32_t attr_count = uint32_t(hash_attrs.size());
  XXH3_64bits_update(hstate, &attr_count, sizeof(attr_count));
  std::vector<uint8_t> attr_scratch;
  for (const HashAttrDesc &ad : hash_attrs) {
    const bke::GAttributeReader reader = attrs.lookup(ad.name);
    if (!reader) {
      continue;
    }
    const CPPType &cpp_type = reader.varray.type();
    if (!cpp_type.is_trivial || cpp_type.size <= 0) {
      continue;
    }
    const uint32_t name_len = uint32_t(ad.name.size());
    const uint8_t dom_b = uint8_t(ad.domain);
    const uint8_t type_b = uint8_t(ad.data_type);
    const int64_t count = reader.varray.size();
    const uint64_t count64 = uint64_t(count);
    XXH3_64bits_update(hstate, &name_len, sizeof(name_len));
    if (name_len > 0) {
      XXH3_64bits_update(hstate, ad.name.data(), name_len);
    }
    XXH3_64bits_update(hstate, &dom_b, sizeof(dom_b));
    XXH3_64bits_update(hstate, &type_b, sizeof(type_b));
    XXH3_64bits_update(hstate, &count64, sizeof(count64));
    const size_t byte_size = size_t(count) * size_t(cpp_type.size);
    if (byte_size > 0) {
      attr_scratch.resize(byte_size);
      reader.varray.materialize_to_uninitialized(attr_scratch.data());
      XXH3_64bits_update(hstate, attr_scratch.data(), byte_size);
    }
  }

  uint64_t content_hash = XXH3_64bits_digest(hstate);
  XXH3_freeState(hstate);
  /* Clear bit 63 to keep explicit .vgbin hashes strictly disjoint from Auto-VG runtime hashes. */
  content_hash &= ~(1ULL << 63);
  if (content_hash == 0) {
    content_hash = 1ULL;
  }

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

        /* Leave VG_CLUSTER_SINGLE_SIDED unset; EEVEE drives backface culling dynamically from
         * each slot's MA_BL_CULL_BACKFACE so double-sided materials render both sides properly. */
        uint32_t cflags = 0u;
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

  blender::fstream out(abs_path, std::ios::out | std::ios::binary | std::ios::trunc);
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
  out.flush();
  const bool write_ok = out.good();
  out.close();
  if (!write_ok) {
    if (r_error) {
      *r_error = "Failed writing .vgbin cache file: " + abs_path;
    }
    return false;
  }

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
  blender::fstream in(*path, std::ios::in | std::ios::binary);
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
  if (!BKE_mesh_vg_is_enabled(mesh)) {
    if (r_error) {
      *r_error = "Mesh is not converted to Virtual Geometry";
    }
    return false;
  }
  if (!BKE_mesh_vg_restore(bmain, mesh, r_error)) {
    return false;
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
  blender::fstream in(*path, std::ios::in | std::ios::binary);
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

  /* Fold shading normal state (normals domain, sampled corner normals, sharp_face, sharp_edge,
   * and custom_normal attribute) so toggling Shade Smooth/Flat or editing normals immediately
   * invalidates the Auto-VG cache. */
  const int32_t nrm_dom = int32_t(mesh->normals_domain());
  XXH3_64bits_update(hs, &nrm_dom, sizeof(nrm_dom));

  const Span<float3> corner_normals = mesh->corner_normals();
  if (corner_normals.size() == cnum) {
    for (int i = 0; i < cnum; i += c_stride) {
      XXH3_64bits_update(hs, &corner_normals[i], sizeof(float3));
    }
    XXH3_64bits_update(hs, &corner_normals[cnum - 1], sizeof(float3));
  }

  const VArray<bool> sharp_face_va = *attrs.lookup<bool>("sharp_face", bke::AttrDomain::Face);
  const uint8_t has_sharp_face = sharp_face_va ? 1u : 0u;
  XXH3_64bits_update(hs, &has_sharp_face, sizeof(has_sharp_face));
  if (sharp_face_va) {
    if (const std::optional<bool> single = sharp_face_va.get_if_single()) {
      const uint8_t v = *single ? 1u : 0u;
      XXH3_64bits_update(hs, &v, sizeof(v));
    }
    else {
      const int sf_stride = std::max(1, fnum / 64);
      for (int i = 0; i < fnum; i += sf_stride) {
        const uint8_t v = sharp_face_va[i] ? 1u : 0u;
        XXH3_64bits_update(hs, &v, sizeof(v));
      }
      const uint8_t v_last = sharp_face_va[fnum - 1] ? 1u : 0u;
      XXH3_64bits_update(hs, &v_last, sizeof(v_last));
    }
  }

  const int enum_edges = mesh->edges_num;
  const VArray<bool> sharp_edge_va = *attrs.lookup<bool>("sharp_edge", bke::AttrDomain::Edge);
  const uint8_t has_sharp_edge = (sharp_edge_va && enum_edges > 0) ? 1u : 0u;
  XXH3_64bits_update(hs, &has_sharp_edge, sizeof(has_sharp_edge));
  if (sharp_edge_va && enum_edges > 0) {
    if (const std::optional<bool> single = sharp_edge_va.get_if_single()) {
      const uint8_t v = *single ? 1u : 0u;
      XXH3_64bits_update(hs, &v, sizeof(v));
    }
    else {
      const int se_stride = std::max(1, enum_edges / 64);
      for (int i = 0; i < enum_edges; i += se_stride) {
        const uint8_t v = sharp_edge_va[i] ? 1u : 0u;
        XXH3_64bits_update(hs, &v, sizeof(v));
      }
      const uint8_t v_last = sharp_edge_va[enum_edges - 1] ? 1u : 0u;
      XXH3_64bits_update(hs, &v_last, sizeof(v_last));
    }
  }

  const bke::GAttributeReader custom_nrm = attrs.lookup("custom_normal");
  const uint8_t has_custom_nrm = custom_nrm ? 1u : 0u;
  XXH3_64bits_update(hs, &has_custom_nrm, sizeof(has_custom_nrm));
  if (custom_nrm) {
    const uint8_t dom_b = uint8_t(custom_nrm.domain);
    const CPPType &cpp_type = custom_nrm.varray.type();
    const int64_t count = custom_nrm.varray.size();
    XXH3_64bits_update(hs, &dom_b, sizeof(dom_b));
    XXH3_64bits_update(hs, &count, sizeof(count));
    if (cpp_type.is_trivial && cpp_type.size > 0 && cpp_type.size <= 64 && count > 0) {
      alignas(16) uint8_t elem_buf[64];
      const int64_t cn_stride = std::max<int64_t>(1, count / 64);
      for (int64_t i = 0; i < count; i += cn_stride) {
        custom_nrm.varray.get_to_uninitialized(i, elem_buf);
        XXH3_64bits_update(hs, elem_buf, size_t(cpp_type.size));
      }
      custom_nrm.varray.get_to_uninitialized(count - 1, elem_buf);
      XXH3_64bits_update(hs, elem_buf, size_t(cpp_type.size));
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

        /* Leave VG_CLUSTER_SINGLE_SIDED unset; EEVEE drives backface culling dynamically from
         * each slot's MA_BL_CULL_BACKFACE so double-sided materials render both sides properly. */
        uint32_t cflags = 0u;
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

/* -------------------------------------------------------------------- */
/** \name Live Viewport VG Statistics Bridge
 * \{ */

namespace {

struct VGViewportStatsStore {
  std::mutex mutex;
  std::map<std::pair<uint32_t, const void *>, bke::vg::VGViewportStats> entries;
};

static VGViewportStatsStore &vg_viewport_stats_store()
{
  static VGViewportStatsStore store;
  return store;
}

}  // namespace

void BKE_vg_viewport_stats_update(const uint32_t scene_uid,
                                  const void *v3d_key,
                                  const bke::vg::VGViewportStats &stats)
{
  if (scene_uid == 0u) {
    return;
  }
  VGViewportStatsStore &store = vg_viewport_stats_store();
  std::lock_guard<std::mutex> lock(store.mutex);
  if (store.entries.size() > 64) {
    store.entries.clear();
  }
  store.entries[{scene_uid, v3d_key}] = stats;
}

bool BKE_vg_viewport_stats_get(const uint32_t scene_uid,
                               const void *v3d_key,
                               bke::vg::VGViewportStats &r_stats)
{
  if (scene_uid == 0u) {
    return false;
  }
  VGViewportStatsStore &store = vg_viewport_stats_store();
  std::lock_guard<std::mutex> lock(store.mutex);
  auto it = store.entries.find({scene_uid, v3d_key});
  if (it != store.entries.end() && it->second.active) {
    r_stats = it->second;
    return true;
  }
  if (v3d_key == nullptr) {
    for (const auto &kv : store.entries) {
      if (kv.first.first == scene_uid && kv.second.active) {
        r_stats = kv.second;
        return true;
      }
    }
  }
  return false;
}

void BKE_vg_viewport_stats_clear(const uint32_t scene_uid, const void *v3d_key)
{
  if (scene_uid == 0u) {
    return;
  }
  VGViewportStatsStore &store = vg_viewport_stats_store();
  std::lock_guard<std::mutex> lock(store.mutex);
  if (v3d_key != nullptr) {
    store.entries.erase({scene_uid, v3d_key});
    return;
  }
  for (auto it = store.entries.begin(); it != store.entries.end();) {
    if (it->first.first == scene_uid) {
      it = store.entries.erase(it);
    }
    else {
      ++it;
    }
  }
}

/** \} */

}  // namespace blender
