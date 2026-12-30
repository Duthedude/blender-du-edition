/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "eevee_vg_shared.hh"

#ifdef CREATE_INFO_RES_PASS_eevee_vg_cull
CREATE_INFO_RES_PASS_eevee_vg_cull
#endif

/* 2-Phase HZB GPU Cluster Culling for Virtual Geometry (Nanite).
 * Pass phase 0 (Main): evaluates all resident clusters of active VG instances against frustum,
 * backface normal cone, screen-space DAG error cut, and previous-frame HZB. Occluded clusters
 * go into disoccluded_buf[] for re-testing in phase 1 (Post) against the current frame's HZB. */

float3 vg_oct_unpack(int bx, int by)
{
  float2 f = float2(float(bx), float(by)) / 127.0;
  float3 n = float3(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
  float t = max(-n.z, 0.0);
  n.x += (n.x >= 0.0) ? -t : t;
  n.y += (n.y >= 0.0) ? -t : t;
  return normalize(n);
}

float3 vg_transform_normal(float4x4 obmat, float3 ln)
{
  float3 c0 = obmat[0].xyz;
  float3 c1 = obmat[1].xyz;
  float3 c2 = obmat[2].xyz;
  float3 r0 = cross(c1, c2);
  float3 r1 = cross(c2, c0);
  float3 r2 = cross(c0, c1);
  float det = dot(c0, r0);
  float3 wn;
  if (abs(det) > 1e-12) {
    wn = (r0 * ln.x + r1 * ln.y + r2 * ln.z) * ((det < 0.0) ? -1.0 : 1.0);
  }
  else {
    wn = float3x3(obmat) * ln;
  }
  float len2 = dot(wn, wn);
  return (len2 > 1e-12) ? (wn * inversesqrt(len2)) : float3(0.0, 0.0, 1.0);
}

bool vg_test_frustum(float3 center, float radius)
{
  for (int i = 0; i < 6; i++) {
    float4 pl = vg_u.frustum_planes[i];
    if (dot(pl.xyz, center) + pl.w < -radius) {
      return false;
    }
  }
  return true;
}

float vg_project_diameter_px(float3 world_center, float world_radius, float4x4 persmat)
{
  float4 clip = persmat * float4(world_center, 1.0);
  if (vg_u.lod_params.z > 0.5) {
    return world_radius * 2.0 * vg_u.cam_pos_proj.w;
  }
  float dist = max(abs(clip.w) - world_radius, 1e-4);
  return (world_radius * 2.0 * vg_u.cam_pos_proj.w) / dist;
}

bool vg_test_hzb(float3 world_center, float world_radius, float4x4 persmat, out bool r_occluded)
{
  r_occluded = false;
  if (vg_u.lod_params.w < 0.5 || vg_u.hzb_params.x <= 0 || vg_u.hzb_params.y <= 0) {
    return true;
  }
  bool is_ortho = (vg_u.winmat[3][3] != 0.0);
  float4 clip = persmat * float4(world_center, 1.0);
  float2 uv_r;
  float sphere_near_std_z;

  if (is_ortho) {
    if (abs(clip.w) <= 1e-5) {
      return true;
    }
    float3 ndc = clip.xyz / clip.w;
    if (ndc.x < -1.2 || ndc.x > 1.2 || ndc.y < -1.2 || ndc.y > 1.2) {
      return true;
    }
    uv_r = float2(0.5 * abs(vg_u.winmat[0][0]), 0.5 * abs(vg_u.winmat[1][1])) * world_radius;
    /* In OpenGL clip space, moving toward camera decreases clip.z; row 2 points along +Z_clip. */
    float3 row2 = float3(persmat[0][2], persmat[1][2], persmat[2][2]);
    float row2_len = length(row2);
    float3 to_cam = (row2_len > 1e-8) ? (-row2 / row2_len) : float3(0.0, 0.0, 1.0);
    float4 near_clip = persmat * float4(world_center + to_cam * world_radius, 1.0);
    if (abs(near_clip.w) <= 1e-5) {
      return true;
    }
    float near_ndc_z = near_clip.z / near_clip.w;
    if (near_ndc_z <= -1.0) {
      /* Intersects near plane — keep visible conservatively. */
      return true;
    }
    sphere_near_std_z = clamp(0.5 + 0.5 * near_ndc_z, 0.0, 1.0);
  }
  else {
    if (clip.w <= world_radius * 1.15) {
      /* Intersects near plane — keep visible conservatively. */
      return true;
    }
    float3 ndc = clip.xyz / clip.w;
    if (ndc.x < -1.2 || ndc.x > 1.2 || ndc.y < -1.2 || ndc.y > 1.2) {
      return true;
    }
    float denom = max(clip.w - world_radius, 1e-4);
    uv_r = float2(0.5 * abs(vg_u.winmat[0][0]), 0.5 * abs(vg_u.winmat[1][1])) *
           (world_radius / denom);
    float3 to_cam = normalize(vg_u.cam_pos_proj.xyz - world_center);
    float4 near_clip = persmat * float4(world_center + to_cam * world_radius, 1.0);
    if (near_clip.w <= 1e-4) {
      return true;
    }
    sphere_near_std_z = clamp(0.5 + 0.5 * (near_clip.z / near_clip.w), 0.0, 1.0);
  }

  float2 uv = (clip.xy / clip.w) * 0.5 + 0.5;
  float2 uv_min = clamp(uv - uv_r, float2(0.0), float2(1.0));
  float2 uv_max = clamp(uv + uv_r, float2(0.0), float2(1.0));

  float box_px = max((uv_max.x - uv_min.x) * float(vg_u.hzb_params.x),
                     (uv_max.y - uv_min.y) * float(vg_u.hzb_params.y));
  /* EEVEE HiZ has HIZ_MIP_COUNT == 7 levels (mips 0..6). A 2x2 corner footprint at mip 6
   * conservatively covers up to 64px; keep larger clusters visible so we never false-occlude. */
  int max_mip = clamp(vg_u.hzb_params.z - 1, 0, 6);
  int raw_mip = int(ceil(log2(max(box_px, 1.0))));
  if (raw_mip > max_mip) {
    return true;
  }
  int mip = clamp(raw_mip, 0, max_mip);

  /* Apply HiZBuffer::data_.uv_scale to map viewport [0..1] UVs into padded HiZ texture space. */
  float2 hiz_uv_scale = vg_u.hzb_uv_scale.xy;
  float2 hiz_min = uv_min * hiz_uv_scale;
  float2 hiz_max = uv_max * hiz_uv_scale;

  /* EEVEE HiZ is reversed back to Standard-Z (0.0 near .. 1.0 far) before downsample.
   * Use max of 4 corners as conservative farthest occluder. */
  float d0 = textureLod(hiz_tx, float2(hiz_min.x, hiz_min.y), float(mip)).r;
  float d1 = textureLod(hiz_tx, float2(hiz_max.x, hiz_min.y), float(mip)).r;
  float d2 = textureLod(hiz_tx, float2(hiz_min.x, hiz_max.y), float(mip)).r;
  float d3 = textureLod(hiz_tx, float2(hiz_max.x, hiz_max.y), float(mip)).r;
  float hiz_max_std_z = max(max(d0, d1), max(d2, d3));

  if (sphere_near_std_z > hiz_max_std_z + 1e-3) {
    r_occluded = true;
    return false;
  }
  return true;
}

void vg_emit_visible(
    uint inst_idx, uint cluster_idx, uint vcount, uint tcount, float diam_px, bool is_post)
{
  uint vis_slot = atomicAdd(counters_buf[0], 1u);
  if (vis_slot >= uint(vg_u.counts_flags.y)) {
    return;
  }
  VGVisibleCluster vc;
  vc.instance_idx = inst_idx;
  vc.cluster_idx = cluster_idx;
  vis_clusters_buf[vis_slot] = vc;

  bool use_sw = (diam_px <= vg_u.lod_params.y);
  cluster_raster_mode_buf[vis_slot] = use_sw ? 0u : 1u;

  if (use_sw) {
    uint sw_slot = atomicAdd(counters_buf[is_post ? 4 : 1], 1u);
    if (sw_slot < VG_MAX_SW_CLUSTERS) {
      sw_queue_buf[sw_slot] = vis_slot;
      /* sw_dispatch_buf points to Main dispatch in phase 0 and Post dispatch in phase 1. */
      atomicMax(sw_dispatch_buf[0], sw_slot + 1u);
      atomicAdd(counters_buf[8], tcount);
      atomicAdd(counters_buf[9], vcount);
    }
  }
  else {
    uint hw_slot = atomicAdd(counters_buf[is_post ? 5 : 2], 1u);
    if (hw_slot < VG_MAX_HW_CLUSTERS) {
      VGDrawIndirectCmd cmd;
      cmd.vertex_count = tcount * 3u;
      cmd.instance_count = 1u;
      cmd.first_vertex = 0u;
      cmd.first_instance = vis_slot;
      hw_indirect_buf[hw_slot] = cmd;
      atomicAdd(counters_buf[8], tcount);
      atomicAdd(counters_buf[9], vcount);
    }
  }
}

void main()
{
  uint gid = gl_GlobalInvocationID.x;
  int pass_phase = vg_u.counts_flags.z;

  if (pass_phase == 1) {
    /* Post pass: re-test disoccluded candidates against current frame HZB. */
    uint dis_total = min(counters_buf[3], VG_MAX_DISOCCLUDED_CLUSTERS);
    if (gid >= dis_total) {
      return;
    }
    VGVisibleCluster vc = disoccluded_buf[gid];
    if (vc.instance_idx >= uint(vg_u.counts_flags.x) || vc.cluster_idx >= vg_u.pool_params.z) {
      return;
    }
    VGInstanceData inst = instances_buf[vc.instance_idx];
    VGClusterGPU ch = clusters_buf[vc.cluster_idx];
    float max_scale = max(uintBitsToFloat(inst.mat_info.w), 1e-4);
    float3 wcenter = (inst.obmat * float4(ch.cull_sphere.xyz, 1.0)).xyz;
    float wradius = ch.cull_sphere.w * max_scale;

    bool occ = false;
    if (!vg_test_hzb(wcenter, wradius, vg_u.persmat, occ)) {
      return;
    }
    uint counts = floatBitsToUint(ch.origin_counts.w);
    uint vcount = counts & 0xFFu;
    uint tcount = (counts >> 8) & 0xFFu;
    float diam_px = vg_project_diameter_px(wcenter, wradius, vg_u.persmat);
    vg_emit_visible(vc.instance_idx, vc.cluster_idx, vcount, tcount, diam_px, true);
    return;
  }

  /* Main pass: flat parallel evaluation over all (instance, cluster) pairs. */
  uint total_inst = uint(vg_u.counts_flags.x);
  uint total_clusters = uint(vg_u.hzb_params.w);
  if (gid >= total_clusters || total_inst == 0u) {
    return;
  }

  /* Find owning instance via O(log N) binary search on mat_info.z (scene cluster prefix). */
  uint lo = 0u;
  uint hi = total_inst - 1u;
  uint inst_idx = 0u;
  while (lo <= hi) {
    uint mid = (lo + hi) >> 1u;
    uint prefix = instances_buf[mid].mat_info.z;
    uint ccount = instances_buf[mid].cluster_info.y;
    if (gid < prefix) {
      if (mid == 0u) {
        return;
      }
      hi = mid - 1u;
    }
    else if (gid >= prefix + ccount) {
      lo = mid + 1u;
    }
    else {
      inst_idx = mid;
      break;
    }
  }
  uint prefix_final = instances_buf[inst_idx].mat_info.z;
  uint ccount_final = instances_buf[inst_idx].cluster_info.y;
  if (gid < prefix_final || gid >= prefix_final + ccount_final) {
    return;
  }
  uint cluster_idx = instances_buf[inst_idx].cluster_info.x + (gid - prefix_final);

  VGInstanceData inst = instances_buf[inst_idx];
  VGClusterGPU ch = clusters_buf[cluster_idx];
  float max_scale = max(uintBitsToFloat(inst.mat_info.w), 1e-4);

  uint counts = floatBitsToUint(ch.origin_counts.w);
  uint vcount = counts & 0xFFu;
  uint tcount = (counts >> 8) & 0xFFu;
  uint cflags = (counts >> 28) & 0xFu;
  if (tcount == 0u) {
    return;
  }

  /* 1. Exact clusterlod.h:139-143 watertight DAG cut (independent self & parent spheres!). */
  float3 parent_center = (inst.obmat * float4(ch.parent_lod_sphere.xyz, 1.0)).xyz;
  float parent_radius = ch.parent_lod_sphere.w * max_scale;
  float parent_dist = (vg_u.lod_params.z > 0.5) ?
                          1.0 :
                          max(distance(vg_u.cam_pos_proj.xyz, parent_center) - parent_radius, 1e-4);
  float parent_px = (ch.lod_and_cone.y * max_scale * vg_u.cam_pos_proj.w) / parent_dist;

  float self_px = 0.0;
  if ((cflags & VG_CLUSTER_FLAG_IS_LEAF) == 0u) {
    float3 self_center = (inst.obmat * float4(ch.self_lod_sphere.xyz, 1.0)).xyz;
    float self_radius = ch.self_lod_sphere.w * max_scale;
    float self_dist = (vg_u.lod_params.z > 0.5) ?
                          1.0 :
                          max(distance(vg_u.cam_pos_proj.xyz, self_center) - self_radius, 1e-4);
    self_px = (ch.lod_and_cone.x * max_scale * vg_u.cam_pos_proj.w) / self_dist;
  }

  float thresh = vg_u.lod_params.x;
  if (!(self_px <= thresh && parent_px > thresh)) {
    return;
  }

  /* 2. Frustum culling. */
  float3 wcenter = (inst.obmat * float4(ch.cull_sphere.xyz, 1.0)).xyz;
  float wradius = ch.cull_sphere.w * max_scale;
  if (!vg_test_frustum(wcenter, wradius)) {
    return;
  }

  /* 3. Backface normal cone culling ONLY when the cluster's material enables MA_BL_CULL_BACKFACE. */
  uint mat_slot = (counts >> 16u) & 0xFFFu;
  uint mat_idx = inst.mat_info.x + min(mat_slot, max(inst.mat_info.y, 1u) - 1u);
  bool cull_backface = (mat_idx < vg_u.pool_params.y) &&
                       ((mat_map_buf[mat_idx] & VG_MAT_MAP_CULL_BACKFACE) != 0u);
  if (cull_backface && vg_u.lod_params.z < 0.5) {
    uint cp = floatBitsToUint(ch.lod_and_cone.z);
    float3 local_axis = vg_oct_unpack(bitfieldExtract(int(cp), 0, 8),
                                      bitfieldExtract(int(cp), 8, 8));
    float cutoff = float(bitfieldExtract(int(cp), 16, 8)) / 127.0;
    float3 waxis = vg_transform_normal(inst.obmat, local_axis);
    float3 to_cluster = wcenter - vg_u.cam_pos_proj.xyz;
    /* Exact sphere-center conservative formula from meshoptimizer.h:810. */
    if (cutoff < 0.99 && dot(to_cluster, waxis) >= cutoff * length(to_cluster) + wradius) {
      return;
    }
  }

  /* 4. Sub-pixel diameter reject. */
  float diam_px = vg_project_diameter_px(wcenter, wradius, vg_u.persmat);
  if (diam_px < 0.5) {
    return;
  }

  /* 5. Previous-frame HZB occlusion check (deferred to Post pass on disocclusion). */
  bool occ = false;
  float3 prev_center = (inst.prev_obmat * float4(ch.cull_sphere.xyz, 1.0)).xyz;
  if (!vg_test_hzb(prev_center, wradius, vg_u.prev_persmat, occ)) {
    if (occ) {
      uint dis_slot = atomicAdd(counters_buf[3], 1u);
      if (dis_slot < uint(vg_u.counts_flags.y)) {
        VGVisibleCluster vc;
        vc.instance_idx = inst_idx;
        vc.cluster_idx = cluster_idx;
        disoccluded_buf[dis_slot] = vc;
      }
    }
    return;
  }

  vg_emit_visible(inst_idx, cluster_idx, vcount, tcount, diam_px, false);
}
