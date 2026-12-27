/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "scene/decal.h"

#include <cfloat>
#include <cstring>

#include "device/device.h"

#include "kernel/svm/types.h"

#include "scene/devicescene.h"
#include "scene/scene.h"

#include "util/log.h"
#include "util/math.h"
#include "util/progress.h"

CCL_NAMESPACE_BEGIN

namespace {

bool float4_equal(const float4 &a, const float4 &b)
{
  return a.x == b.x && a.y == b.y && a.z == b.z && a.w == b.w;
}

}  // namespace

bool DecalEntry::operator==(const DecalEntry &other) const
{
  if (!(world_to_decal == other.world_to_decal) || !(normal_to_world == other.normal_to_world) ||
      !(decal_to_world == other.decal_to_world))
  {
    return false;
  }
  if (!float4_equal(size_opacity, other.size_opacity) ||
      !float4_equal(pivot_edge_fade, other.pivot_edge_fade) ||
      !float4_equal(uv_scale_bias, other.uv_scale_bias) ||
      !float4_equal(fade_params, other.fade_params) ||
      !float4_equal(base_color, other.base_color) ||
      !float4_equal(alpha_params, other.alpha_params) ||
      !float4_equal(color_params, other.color_params) ||
      !float4_equal(proj_params0, other.proj_params0) ||
      !float4_equal(proj_params1, other.proj_params1) ||
      !float4_equal(height_params, other.height_params) ||
      !float4_equal(pbr_scalar, other.pbr_scalar) || !float4_equal(remap0, other.remap0) ||
      !float4_equal(remap1, other.remap1) || !float4_equal(emission_color, other.emission_color))
  {
    return false;
  }
  if (affects_flags != other.affects_flags || tex_flags != other.tex_flags ||
      object_layer_mask != other.object_layer_mask || collection_bit != other.collection_bit ||
      use_layer_mask != other.use_layer_mask || linking_mode != other.linking_mode ||
      color_blend_mode != other.color_blend_mode ||
      custom_alpha_channel != other.custom_alpha_channel ||
      height_source != other.height_source || height_channel != other.height_channel ||
      height_parallax_mode != other.height_parallax_mode || flags0 != other.flags0 ||
      normal_blend_src != other.normal_blend_src || proc_blend_mode != other.proc_blend_mode ||
      bump_blend_mode != other.bump_blend_mode)
  {
    return false;
  }
  for (int i = 0; i < 6; i++) {
    if (!(image_handles[i] == other.image_handles[i]) ||
        image_compress_srgb[i] != other.image_compress_srgb[i] ||
        image_unassociate_alpha[i] != other.image_unassociate_alpha[i])
    {
      return false;
    }
  }
  return true;
}

DecalManager::DecalManager() = default;
DecalManager::~DecalManager() = default;

void DecalManager::set_decals(vector<DecalEntry> &&decals)
{
  if (decals_ == decals) {
    return;
  }
  decals_ = std::move(decals);
  need_update_ = true;
}

void DecalManager::device_update(Device * /*device*/,
                                 DeviceScene *dscene,
                                 Scene * /*scene*/,
                                 Progress &progress)
{
  const int num_decals = int(decals_.size());
  bool image_ids_changed = (dscene->data.integrator.num_decals != num_decals) ||
                           (dscene->decals.size() < size_t(max(num_decals, 1)));
  if (!need_update_ && !image_ids_changed && num_decals > 0) {
    const KernelDecal *existing = dscene->decals.data();
    for (int i = 0; i < num_decals; i++) {
      for (int m = 0; m < 6; m++) {
        const int expected_id = decals_[i].image_handles[m].empty() ?
                                    -1 :
                                    decals_[i].image_handles[m].kernel_id();
        if (existing[i].image_ids[m] != expected_id) {
          image_ids_changed = true;
          break;
        }
      }
      if (image_ids_changed) {
        break;
      }
    }
  }

  if (!need_update_ && !image_ids_changed) {
    return;
  }

  LOG_INFO << "Total " << num_decals << " decal projectors.";

  dscene->decals.free();
  dscene->data.integrator.num_decals = num_decals;

  KernelDecal *kdecals = dscene->decals.alloc(max(num_decals, 1));
  if (num_decals == 0) {
    memset(kdecals, 0, sizeof(KernelDecal));
    for (int m = 0; m < 6; m++) {
      kdecals[0].image_ids[m] = -1;
    }
  }

  for (int i = 0; i < num_decals; i++) {
    if (progress.get_cancel()) {
      return;
    }
    DecalEntry &src = decals_[i];
    KernelDecal &dst = kdecals[i];
    memset(&dst, 0, sizeof(KernelDecal));

    dst.world_to_decal = src.world_to_decal;
    dst.normal_to_world = src.normal_to_world;
    dst.decal_to_world = src.decal_to_world;

    const float hx = max(src.size_opacity.x, 1e-4f) * 0.5f;
    const float hy = max(src.size_opacity.y, 1e-4f) * 0.5f;
    const float hz = max(src.size_opacity.z, 1e-4f) * 0.5f;
    float3 bmin = make_float3(FLT_MAX, FLT_MAX, FLT_MAX);
    float3 bmax = make_float3(-FLT_MAX, -FLT_MAX, -FLT_MAX);
    for (int corner = 0; corner < 8; corner++) {
      const float3 p_local = make_float3(
          (corner & 1) ? hx : -hx, (corner & 2) ? hy : -hy, (corner & 4) ? hz : -hz);
      const float3 p_world = transform_point(&src.decal_to_world, p_local);
      bmin = min(bmin, p_world);
      bmax = max(bmax, p_world);
    }
    dst.bbox_min = make_float4(bmin.x - 1e-4f, bmin.y - 1e-4f, bmin.z - 1e-4f, 0.0f);
    dst.bbox_max = make_float4(bmax.x + 1e-4f, bmax.y + 1e-4f, bmax.z + 1e-4f, 0.0f);

    dst.size_opacity = src.size_opacity;
    dst.pivot_edge_fade = src.pivot_edge_fade;
    dst.uv_scale_bias = src.uv_scale_bias;
    dst.fade_params = src.fade_params;

    dst.base_color = src.base_color;
    dst.alpha_params = src.alpha_params;
    dst.color_params = src.color_params;
    dst.proj_params0 = src.proj_params0;
    dst.proj_params1 = src.proj_params1;
    dst.height_params = src.height_params;
    dst.pbr_scalar = src.pbr_scalar;
    dst.remap0 = src.remap0;
    dst.remap1 = src.remap1;
    dst.emission_color = src.emission_color;

    dst.affects_flags = src.affects_flags;
    dst.tex_flags = src.tex_flags;
    dst.object_layer_mask = src.object_layer_mask;
    dst.collection_bit = src.collection_bit;

    dst.use_layer_mask = src.use_layer_mask;
    dst.linking_mode = src.linking_mode;
    dst.color_blend_mode = src.color_blend_mode;
    dst.custom_alpha_channel = src.custom_alpha_channel;

    dst.height_source = src.height_source;
    dst.height_channel = src.height_channel;
    dst.height_parallax_mode = src.height_parallax_mode;
    dst.flags0 = src.flags0;

    dst.normal_blend_src = src.normal_blend_src;
    dst.proc_blend_mode = src.proc_blend_mode;
    dst.bump_blend_mode = src.bump_blend_mode;
    dst._pad_end = 0;

    for (int m = 0; m < 6; m++) {
      dst.image_ids[m] = -1;
      dst.image_flags[m] = 0;
      dst.texel_size[m * 2] = 1.0f / 1024.0f;
      dst.texel_size[m * 2 + 1] = 1.0f / 1024.0f;

      if (!src.image_handles[m].empty()) {
        const ImageMetaData metadata = src.image_handles[m].metadata(progress);
        dst.image_ids[m] = src.image_handles[m].kernel_id();
        uint flags = 0;
        if (metadata.is_compressible_as_srgb && src.image_compress_srgb[m]) {
          flags |= NODE_IMAGE_COMPRESS_AS_SRGB;
        }
        if (src.image_unassociate_alpha[m]) {
          flags |= NODE_IMAGE_ALPHA_UNASSOCIATE;
        }
        dst.image_flags[m] = flags;
        if (metadata.width > 0 && metadata.height > 0) {
          dst.texel_size[m * 2] = 1.0f / float(metadata.width);
          dst.texel_size[m * 2 + 1] = 1.0f / float(metadata.height);
        }
      }
    }
  }

  dscene->decals.copy_to_device();
  need_update_ = false;
}

void DecalManager::device_free(Device * /*device*/, DeviceScene *dscene)
{
  dscene->decals.free();
  need_update_ = true;
}

CCL_NAMESPACE_END
