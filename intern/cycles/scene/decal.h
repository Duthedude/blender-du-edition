/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/types.h"

#include "scene/image.h"

#include "util/transform.h"
#include "util/types.h"
#include "util/vector.h"

CCL_NAMESPACE_BEGIN

class Device;
class DeviceScene;
class Progress;
class Scene;

struct DecalEntry {
  Transform world_to_decal = transform_identity();
  Transform normal_to_world = transform_identity();
  Transform decal_to_world = transform_identity();

  float4 size_opacity = zero_float4();
  float4 pivot_edge_fade = zero_float4();
  float4 uv_scale_bias = make_float4(1.0f, 1.0f, 0.0f, 0.0f);
  float4 fade_params = zero_float4();

  float4 base_color = make_float4(1.0f, 1.0f, 1.0f, 1.0f);
  float4 alpha_params = zero_float4();
  float4 color_params = zero_float4();
  float4 proj_params0 = zero_float4();
  float4 proj_params1 = zero_float4();
  float4 height_params = zero_float4();
  float4 pbr_scalar = zero_float4();
  float4 remap0 = zero_float4();
  float4 remap1 = zero_float4();
  float4 emission_color = zero_float4();

  uint affects_flags = 0;
  uint tex_flags = 0;
  uint object_layer_mask = 0;
  uint collection_bit = 0;

  int use_layer_mask = 0;
  int linking_mode = 0;
  int color_blend_mode = 0;
  int custom_alpha_channel = 0;

  int height_source = 0;
  int height_channel = 0;
  int height_parallax_mode = 0;
  int flags0 = 0;

  int normal_blend_src = 0;
  int proc_blend_mode = 0;
  int bump_blend_mode = 0;

  ImageHandle image_handles[6];
  bool image_compress_srgb[6] = {};
  bool image_unassociate_alpha[6] = {};

  bool operator==(const DecalEntry &other) const;
  bool operator!=(const DecalEntry &other) const
  {
    return !(*this == other);
  }
};

class DecalManager {
  vector<DecalEntry> decals_;
  bool need_update_ = true;

 public:
  DecalManager();
  ~DecalManager();

  void set_decals(vector<DecalEntry> &&decals);
  void clear()
  {
    decals_.clear();
    need_update_ = true;
  }
  const vector<DecalEntry> &decals() const
  {
    return decals_;
  }

  void device_update(Device *device, DeviceScene *dscene, Scene *scene, Progress &progress);
  void device_free(Device *device, DeviceScene *dscene);

  void tag_modified()
  {
    need_update_ = true;
  }

  bool need_update() const
  {
    return need_update_;
  }
};

CCL_NAMESPACE_END
