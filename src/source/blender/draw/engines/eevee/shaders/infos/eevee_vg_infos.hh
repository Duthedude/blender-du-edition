/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#ifdef GPU_SHADER
#  pragma once
#  include "gpu_shader_compat.hh"
#endif

#include "gpu_shader_create_info.hh"

#include "eevee_vg_shared.hh"

/* -------------------------------------------------------------------- */
/** \name Virtual Geometry (Nanite) Clear Pass
 * \{ */

GPU_SHADER_CREATE_INFO(eevee_vg_clear)
LOCAL_GROUP_SIZE(64, 1, 1)
TYPEDEF_SOURCE("eevee_vg_shared.hh")
PUSH_CONSTANT(int4, vg_clear_params)
DEFINE("GPU_VG_INT64_ATOMICS")
STORAGE_BUF(0, write, uint64_t, vis_buf[])
STORAGE_BUF(1, write, uint, counters_buf[])
STORAGE_BUF(2, write, uint, overdraw_buf[])
STORAGE_BUF(3, write, uint, sw_dispatch_buf[])
STORAGE_BUF(4, write, uint, sw_dispatch_post_buf[])
STORAGE_BUF(5, write, uint, mat_tile_head_buf[])
STORAGE_BUF(6, write, VGDrawIndirectCmd, mat_draw_indirect_buf[])
STORAGE_BUF(7, write, uint, mat_draw_count_buf[])
COMPUTE_SOURCE("eevee_vg_clear_comp.glsl")
DO_STATIC_COMPILATION()
GPU_SHADER_CREATE_END()

/* -------------------------------------------------------------------- */
/** \name Virtual Geometry GPU DAG Culling (Main & Post HZB)
 * \{ */

GPU_SHADER_CREATE_INFO(eevee_vg_cull)
LOCAL_GROUP_SIZE(64, 1, 1)
TYPEDEF_SOURCE("eevee_vg_shared.hh")
UNIFORM_BUF(0, VGCullUniforms, vg_u)
STORAGE_BUF(0, read, VGClusterGPU, clusters_buf[])
STORAGE_BUF(1, read, VGInstanceData, instances_buf[])
STORAGE_BUF(2, read_write, uint, counters_buf[])
STORAGE_BUF(3, read_write, VGVisibleCluster, vis_clusters_buf[])
STORAGE_BUF(4, read_write, uint, sw_queue_buf[])
STORAGE_BUF(5, read_write, VGDrawIndirectCmd, hw_indirect_buf[])
STORAGE_BUF(6, read_write, VGVisibleCluster, disoccluded_buf[])
STORAGE_BUF(7, read_write, uint, cluster_raster_mode_buf[])
STORAGE_BUF(8, read_write, uint, sw_dispatch_buf[])
STORAGE_BUF(9, read, uint, mat_map_buf[])
SAMPLER(0, sampler2D, hiz_tx)
COMPUTE_SOURCE("eevee_vg_cull_comp.glsl")
DO_STATIC_COMPILATION()
GPU_SHADER_CREATE_END()

/* -------------------------------------------------------------------- */
/** \name Virtual Geometry Software Micro-Triangle Rasterizer (Compute)
 * \{ */

GPU_SHADER_CREATE_INFO(eevee_vg_raster_sw)
LOCAL_GROUP_SIZE(128, 1, 1)
TYPEDEF_SOURCE("eevee_vg_shared.hh")
DEFINE("GPU_VG_INT64_ATOMICS")
DEFINE("GPU_VG_BINDLESS")
UNIFORM_BUF(0, VGCullUniforms, vg_u)
STORAGE_BUF(0, read, VGClusterGPU, clusters_buf[])
STORAGE_BUF(1, read, uint, data_buf[])
STORAGE_BUF(2, read, VGInstanceData, instances_buf[])
STORAGE_BUF(3, read, VGVisibleCluster, vis_clusters_buf[])
STORAGE_BUF(4, read, uint, sw_queue_buf[])
STORAGE_BUF(5, read_write, uint64_t, vis_buf[])
STORAGE_BUF(6, read_write, uint, overdraw_buf[])
STORAGE_BUF(7, read, uint, mat_map_buf[])
COMPUTE_SOURCE("eevee_vg_raster_sw_comp.glsl")
DO_STATIC_COMPILATION()
GPU_SHADER_CREATE_END()

/* -------------------------------------------------------------------- */
/** \name Virtual Geometry Hardware Large-Cluster Rasterizer (DrawIndirectCount)
 * \{ */

GPU_SHADER_INTERFACE_INFO(eevee_vg_hw_iface)
FLAT(uint, v_vis_cluster_idx)
FLAT(uint, v_tri_idx)
FLAT(uint, v_flags)
FLAT(uint, v_mat_slot)
SMOOTH(float2, v_uv)
GPU_SHADER_INTERFACE_END()

GPU_SHADER_CREATE_INFO(eevee_vg_raster_hw)
BUILTINS(BuiltinBits::CLIP_CONTROL)
BUILTINS(BuiltinBits::FRONT_FACING)
TYPEDEF_SOURCE("eevee_vg_shared.hh")
DEFINE("GPU_VG_INT64_ATOMICS")
DEFINE("GPU_VG_BINDLESS")
UNIFORM_BUF(0, VGCullUniforms, vg_u)
STORAGE_BUF(0, read, VGClusterGPU, clusters_buf[])
STORAGE_BUF(1, read, uint, data_buf[])
STORAGE_BUF(2, read, VGInstanceData, instances_buf[])
STORAGE_BUF(3, read, VGVisibleCluster, vis_clusters_buf[])
STORAGE_BUF(4, read_write, uint64_t, vis_buf[])
STORAGE_BUF(5, read_write, uint, overdraw_buf[])
STORAGE_BUF(6, read, uint, mat_map_buf[])
VERTEX_OUT(eevee_vg_hw_iface)
VERTEX_SOURCE("eevee_vg_raster_hw_vert.glsl")
FRAGMENT_SOURCE("eevee_vg_raster_hw_frag.glsl")
DO_STATIC_COMPILATION()
GPU_SHADER_CREATE_END()

/* -------------------------------------------------------------------- */
/** \name Virtual Geometry 16x16 Material Tile Binning & Compaction
 * \{ */

GPU_SHADER_CREATE_INFO(eevee_vg_mat_bin)
LOCAL_GROUP_SIZE(16, 16, 1)
TYPEDEF_SOURCE("eevee_vg_shared.hh")
UNIFORM_BUF(0, VGCullUniforms, vg_u)
STORAGE_BUF(0, read, VGClusterGPU, clusters_buf[])
STORAGE_BUF(1, read, VGInstanceData, instances_buf[])
STORAGE_BUF(2, read, VGVisibleCluster, vis_clusters_buf[])
STORAGE_BUF(3, read, uint2, vis_buf_u32[])
STORAGE_BUF(4, read, uint, mat_map_buf[])
STORAGE_BUF(5, read_write, uint, counters_buf[])
STORAGE_BUF(6, read_write, uint, mat_tile_head_buf[])
STORAGE_BUF(7, write, uint2, mat_tile_nodes_buf[])
STORAGE_BUF(8, read_write, VGDrawIndirectCmd, mat_draw_indirect_buf[])
SAMPLER(0, sampler2D, hiz_tx)
IMAGE(0, SFLOAT_16, write, image2D, vg_lod_err_img)
COMPUTE_SOURCE("eevee_vg_mat_bin_comp.glsl")
DO_STATIC_COMPILATION()
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_vg_mat_compact)
LOCAL_GROUP_SIZE(64, 1, 1)
TYPEDEF_SOURCE("eevee_vg_shared.hh")
STORAGE_BUF(0, read_write, uint, counters_buf[])
STORAGE_BUF(1, read, uint, mat_tile_head_buf[])
STORAGE_BUF(2, read, uint2, mat_tile_nodes_buf[])
STORAGE_BUF(3, write, uint, mat_tiles_flat_buf[])
STORAGE_BUF(4, read_write, VGDrawIndirectCmd, mat_draw_indirect_buf[])
STORAGE_BUF(5, write, uint, mat_draw_count_buf[])
COMPUTE_SOURCE("eevee_vg_mat_compact_comp.glsl")
DO_STATIC_COMPILATION()
GPU_SHADER_CREATE_END()

/* -------------------------------------------------------------------- */
/** \name Virtual Geometry Debug Visualizer
 * \{ */

GPU_SHADER_CREATE_INFO(eevee_vg_debug)
LOCAL_GROUP_SIZE(8, 8, 1)
TYPEDEF_SOURCE("eevee_vg_shared.hh")
DEFINE("GPU_VG_INT64_ATOMICS")
UNIFORM_BUF(0, VGCullUniforms, vg_u)
STORAGE_BUF(0, read, VGClusterGPU, clusters_buf[])
STORAGE_BUF(1, read, VGVisibleCluster, vis_clusters_buf[])
STORAGE_BUF(2, read, uint64_t, vis_buf[])
STORAGE_BUF(3, read, uint, overdraw_buf[])
STORAGE_BUF(4, read, uint, cluster_raster_mode_buf[])
STORAGE_BUF(5, read, VGInstanceData, instances_buf[])
STORAGE_BUF(6, read, uint, mat_map_buf[])
STORAGE_BUF(7, read, uint, data_buf[])
SAMPLER(0, sampler2D, hiz_tx)
IMAGE(0, SFLOAT_16_16_16_16, read_write, image2D, out_combined_img)
COMPUTE_SOURCE("eevee_vg_debug_comp.glsl")
DO_STATIC_COMPILATION()
GPU_SHADER_CREATE_END()

/* -------------------------------------------------------------------- */
/** \name Virtual Geometry -> EEVEE Prepass Write
 * \{ */

GPU_SHADER_CREATE_INFO(eevee_vg_prepass_write)
TYPEDEF_SOURCE("eevee_vg_shared.hh")
DEFINE("GPU_VG_INT64_ATOMICS")
UNIFORM_BUF(0, VGCullUniforms, vg_u)
STORAGE_BUF(0, read, VGClusterGPU, clusters_buf[])
STORAGE_BUF(1, read, uint, data_buf[])
STORAGE_BUF(2, read, VGInstanceData, instances_buf[])
STORAGE_BUF(3, read, VGVisibleCluster, vis_clusters_buf[])
STORAGE_BUF(4, read, uint64_t, vis_buf[])
FRAGMENT_OUT(0, float4, out_normal)
FRAGMENT_OUT(1, uint, out_object_id)
FRAGMENT_OUT(2, float4, out_velocity)
VERTEX_SOURCE("eevee_vg_fullscreen_vert.glsl")
FRAGMENT_SOURCE("eevee_vg_prepass_write_frag.glsl")
DO_STATIC_COMPILATION()
GPU_SHADER_CREATE_END()

/* -------------------------------------------------------------------- */
/** \name Virtual Geometry -> EEVEE GBuffer Write (Bindless Fallback while GPUMaterial compiles)
 * \{ */

GPU_SHADER_CREATE_INFO(eevee_vg_gbuffer_write)
TYPEDEF_SOURCE("eevee_vg_shared.hh")
DEFINE("GPU_VG_INT64_ATOMICS")
DEFINE("GPU_VG_BINDLESS")
UNIFORM_BUF(0, VGCullUniforms, vg_u)
STORAGE_BUF(0, read, VGClusterGPU, clusters_buf[])
STORAGE_BUF(1, read, uint, data_buf[])
STORAGE_BUF(2, read, VGInstanceData, instances_buf[])
STORAGE_BUF(3, read, VGVisibleCluster, vis_clusters_buf[])
STORAGE_BUF(4, read, uint64_t, vis_buf[])
STORAGE_BUF(5, read, VGRTMat, materials_buf[])
STORAGE_BUF(6, read, uint, mat_map_buf[])
FRAGMENT_OUT(0, float4, out_combined)
FRAGMENT_OUT(1, uint, out_header)
FRAGMENT_OUT(2, float2, out_normal)
FRAGMENT_OUT(3, float4, out_closure0)
FRAGMENT_OUT(4, float4, out_closure1)
VERTEX_SOURCE("eevee_vg_fullscreen_vert.glsl")
FRAGMENT_SOURCE("eevee_vg_gbuffer_write_frag.glsl")
DO_STATIC_COMPILATION()
GPU_SHADER_CREATE_END()
