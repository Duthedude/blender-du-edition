/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Declarative EEVEE Custom Pass Host.
 * Loads `<effect>.json` + `<effect>.comp.glsl` manifests from
 * `<program_dir>/5.3/custom_passes/` without requiring a C++ rebuild.
 */

#pragma once

#include <memory>
#include <string>
#include <vector>

#include "DRW_gpu_wrapper.hh"
#include "draw_pass.hh"

namespace blender::eevee {

using namespace draw;

class Instance;

enum class CustomPassStage : uint8_t {
  AFTER_OPAQUE = 0,
  AFTER_FOG = 1,
  POST_FX = 2,
};

struct DuCustomPassData {
  float4x4 winmat;
  float4x4 wininv;
  float4x4 viewmat;
  float4x4 viewinv;
  float4 camera_pos;
  int4 screen;
  float4 params[16];
};
BLI_STATIC_ASSERT(sizeof(DuCustomPassData) % 16 == 0, "DuCustomPassData must be 16-byte aligned");

struct CustomPassParamManifest {
  enum class Type : uint8_t {
    FLOAT = 0,
    INT,
    BOOL,
    ENUM,
    MINMAX,
    COLOR,
    VEC2,
    VEC3,
    VEC4,
  };

  std::string prop_name;
  Type type = Type::FLOAT;
  int slot = 0;
  float4 default_val = float4(0.0f);
  int default_int = 0;
  bool default_bool = false;
};

struct CustomPassManifest {
  std::string id;
  std::string toggle_prop;
  std::string json_path;
  std::string shader_path;
  CustomPassStage stage = CustomPassStage::POST_FX;
  int order = 100;
  bool needs_gbuffer = false;
  std::vector<CustomPassParamManifest> params;
};

struct ActiveCustomPass {
  CustomPassManifest manifest;
  draw::UniformBuffer<DuCustomPassData> data;
  PassSimple pass = {"CustomPass"};
  int3 dispatch_size = int3(1);
  gpu::Shader *shader = nullptr;
};

class CustomPassManager {
 private:
  Instance &inst_;

  std::vector<std::unique_ptr<ActiveCustomPass>> active_passes_;
  bool needs_gbuffer_ = false;
  bool has_opaque_snapshot_ = false;
  bool has_after_opaque_ = false;
  bool has_after_fog_ = false;
  bool has_post_fx_ = false;

  TextureFromPool output_tx_ = {"du_custom_pass_out_tx"};
  TextureFromPool opaque_header_tx_ = {"du_custom_pass_opq_hdr_tx"};
  TextureFromPool opaque_normal_tx_ = {"du_custom_pass_opq_nrm_tx"};
  TextureFromPool dummy_hdr_tx_ = {"du_custom_pass_dummy_hdr_tx"};
  TextureFromPool dummy_nrm_tx_ = {"du_custom_pass_dummy_nrm_tx"};

 public:
  CustomPassManager(Instance &inst) : inst_(inst) {}
  ~CustomPassManager() = default;

  void init();
  void end_sync();
  void capture_opaque_gbuffer(int2 extent);
  void release_opaque_gbuffer();
  void render(CustomPassStage stage, View &view, int2 extent, gpu::Texture *target_override = nullptr);

  bool needs_gbuffer() const
  {
    return needs_gbuffer_;
  }
  bool has_stage(CustomPassStage stage) const;
  TextureFromPool &opaque_header_pool_tx()
  {
    return opaque_header_tx_;
  }
  TextureFromPool &opaque_normal_pool_tx()
  {
    return opaque_normal_tx_;
  }
  gpu::Texture *opaque_header_ptr() const
  {
    return has_opaque_snapshot_ ? static_cast<gpu::Texture *>(opaque_header_tx_) : nullptr;
  }
  gpu::Texture *opaque_normal_ptr() const
  {
    return has_opaque_snapshot_ ? static_cast<gpu::Texture *>(opaque_normal_tx_) : nullptr;
  }

  static void reload_all();
  static void free_static();
};

}  // namespace blender::eevee
