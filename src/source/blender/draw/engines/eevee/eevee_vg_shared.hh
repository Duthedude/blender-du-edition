/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Shared CPU/GPU structures and constants for Virtual Geometry (Nanite) in EEVEE.
 */

#pragma once

#include "GPU_shader_shared_utils.hh"

#ifndef GPU_SHADER
namespace blender::eevee {
#endif

#define VG_CLUSTER_FLAG_SINGLE_SIDED (1u << 0)
#define VG_CLUSTER_FLAG_ALPHA_CLIP (1u << 1)
#define VG_CLUSTER_FLAG_FALLBACK_MAT (1u << 2)
#define VG_CLUSTER_FLAG_IS_LEAF (1u << 3)

#define VG_INST_FLAG_NEG_SCALE (1u << 0)
#define VG_INST_FLAG_VISIBLE (1u << 1)
#define VG_INST_FLAG_HAS_MOTION (1u << 2)

#define VG_UNIFORM_FLAG_CAM_MOTION (1u << 0)

#define VG_MAT_MAP_ID_MASK 0x7FFFFFFFu
#define VG_MAT_MAP_CULL_BACKFACE (1u << 31u)

#define VG_DEBUG_OFF 0
#define VG_DEBUG_CLUSTERS 1
#define VG_DEBUG_LOD_LEVEL 2
#define VG_DEBUG_TRIANGLES 3
#define VG_DEBUG_RASTER_SW_HW 4
#define VG_DEBUG_OVERDRAW 5
#define VG_DEBUG_MATERIAL_PATH 6
#define VG_DEBUG_WIREFRAME 7

#define VG_MAX_VISIBLE_CLUSTERS 131072u
#define VG_MAX_SW_CLUSTERS 131072u
#define VG_MAX_HW_CLUSTERS 65536u
#define VG_MAX_DISOCCLUDED_CLUSTERS 131072u
#define VG_MAX_MAT_BINS 1024u
#define VG_MAX_MAT_TILE_NODES 262144u

/* Matches bke::vg::VGClusterHeader (96 bytes = 24 uints = 6 vec4s). */
struct [[host_shared]] VGClusterGPU {
  float4 cull_sphere;
  float4 self_lod_sphere;
  float4 parent_lod_sphere;
  /* x = self_error, y = parent_error, z = packed oct cone + cutoff, w = quant_scale */
  float4 lod_and_cone;
  /* xyz = quant_origin, w = counts_mat_flags (via floatBitsToUint) */
  float4 origin_counts;
  /* x = pos_word_offset, y = attr_word_offset, z = index_word_offset, w = page_id */
  uint4 offsets;
};

struct [[host_shared]] VGInstanceData {
  float4x4 obmat;
  float4x4 prev_obmat;
  float4x4 next_obmat;
  /* x = cluster_base, y = cluster_count, z = object_id, w = flags */
  uint4 cluster_info;
  /* x = rt_mat_base, y = rt_mat_count, z = select_id, w = floatBitsToUint(max_scale) */
  uint4 mat_info;
};

struct [[host_shared]] VGVisibleCluster {
  uint instance_idx;
  uint cluster_idx;
};

struct [[host_shared]] VGDrawIndirectCmd {
  uint vertex_count;
  uint instance_count;
  uint first_vertex;
  uint first_instance;
};

/* Matches RTSceneManager::RTMaterialData (160 bytes) for zero-copy VG GBuffer shading. */
struct [[host_shared]] VGRTMat {
  float4 albedo_roughness;
  float4 emission_metallic;
  int4 tex_ids;
  float4 uv_transform;
  float4 uv_transform_nrm;
  float4 uv_transform_alpha;
  float4 normal_params;
  float4 alpha_params;
  float4 uv_rot_base_nrm;
  float4 uv_rot_alpha;
  float4 triplanar_params0;
  float4 triplanar_params1;
  float4 triplanar_params2;
  uint4 color_ops;
};

struct [[host_shared]] VGCullUniforms {
  float4x4 persmat;
  float4x4 viewmat;
  float4x4 winmat;
  float4x4 prev_persmat;
  float4x4 next_persmat;
  /* Unjittered camera step matrices from VelocityModule for exact jitter-free motion vectors. */
  float4x4 vel_cam_prev_persmat;
  float4x4 vel_cam_curr_persmat;
  float4x4 vel_cam_next_persmat;
  /* xyz = cam_pos (world), w = proj_scale (0.5 * H * P11) */
  float4 cam_pos_proj;
  /* xy = extent, zw = inv_extent */
  float4 screen_params;
  /* 6 world-space frustum planes (xyz = inward normal, w = distance). */
  float4 frustum_planes[6];
  /* x = pixel_error, y = sw_threshold_px, z = is_ortho, w = use_hzb */
  float4 lod_params;
  /* x = instance_count, y = max_vis_clusters, z = pass_phase (0=Main,1=Post), w = debug_mode */
  int4 counts_flags;
  /* x = hzb_width, y = hzb_height, z = hzb_mip_count, w = total_clusters_in_scene */
  int4 hzb_params;
  /* x = data_word_count, y = material_count, z = cluster_pool_count, w = debug_flags */
  uint4 pool_params;
  /* xy = HiZ UV scale (render_extent / padded_hiz_extent), zw = reserved */
  float4 hzb_uv_scale;
};

#ifndef GPU_SHADER
static_assert(sizeof(VGClusterGPU) == 96);
static_assert(sizeof(VGInstanceData) == 224);
static_assert(sizeof(VGVisibleCluster) == 8);
static_assert(sizeof(VGDrawIndirectCmd) == 16);
}  // namespace blender::eevee
#endif
