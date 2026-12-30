/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup gpu
 */

#pragma once

#include "BLI_vector.hh"
#include "BLI_vector_set.hh"

#include "GPU_ray_tracing.hh"

#include "vk_buffer.hh"
#include "vk_common.hh"

#include "render_graph/nodes/vk_build_acceleration_structure_node.hh"
#include "render_graph/vk_resource_access_info.hh"

namespace blender::gpu {

class VKContext;
namespace render_graph {
class VKRenderGraph;
}

class VKTopLevelAS : public TopLevelAS {
  /** Handle of the acceleration structure. */
  VkAccelerationStructureKHR vk_acceleration_structure_ = VK_NULL_HANDLE;
  VkDeviceAddress vk_device_address_ = 0;
  uint32_t max_primitive_count_;

  static constexpr int TLAS_RING_LEN = 4;

  /** Backing buffer ring for VkAccelerationStructure handles (reused across frames without VMA
   * alloc/free churn while keeping in-flight frames unaliased). */
  VKBuffer buffer_ring_[TLAS_RING_LEN];
  int ring_idx_ = 0;
  /** Create info for building the acceleration structure using the render graph.  */
  render_graph::VKBuildAccelerationStructureNode::CreateInfo build_acceleration_structure_info_ =
      {};

  Vector<VkAccelerationStructureInstanceKHR> instances_;
  Vector<const BottomLevelAS *> blas_per_instance_;
  Vector<uint8_t> instance_masks_;
  /** Per-instance active state (blas_address != 0) from the previous TLAS build, used to force a
   * full BUILD_KHR whenever any instance transitions between active and inactive
   * (VUID-vkCmdBuildAccelerationStructuresKHR-pInfos-03663 & 03664). */
  Vector<bool> instance_active_;
  /** Deduplicated active BLAS backing buffers referenced by the currently built TLAS, used to
   * keep them ref-counted once per render graph submission while ray-query shaders trace this
   * TLAS. */
  VectorSet<VKResourceWithHandle<VkBuffer>> active_blas_buffers_;
  mutable const render_graph::VKRenderGraph *last_reffed_graph_ = nullptr;
  mutable uint64_t last_reffed_epoch_ = 0;
  VKBuffer instances_buffer_;
  VKBuffer scratch_buffer_;
  bool is_dirty_ = true;

 public:
  VKTopLevelAS(const char *name);
  ~VKTopLevelAS();
  InstanceID add_instance(const BottomLevelAS &blas,
                          const float4x4 &mat,
                          uint8_t mask,
                          bool force_opaque = false) override;
  void update_instance(InstanceID instance_id, const float4x4 &mat, uint8_t mask) override;
  void clear_instances() override;
  void mark_dirty() override
  {
    is_dirty_ = true;
  }
  bool has_instances() const override
  {
    return !instances_.is_empty();
  }
  void build() override;
  void bind(int slot) override;

  /** Append render-graph READ access for this TLAS and keep active BLAS backing buffers
   * ref-counted once per render graph submission. */
  void append_access_info(VKContext &context,
                          render_graph::VKResourceAccessInfo &access_info,
                          VkAccessFlags access_mask) const;

  VkAccelerationStructureKHR vk_acceleration_structure() const
  {
    BLI_assert(vk_acceleration_structure_ != VK_NULL_HANDLE);
    return vk_acceleration_structure_;
  }

  const VKResourceWithHandle<VkBuffer> &vk_buffer() const  // TODO: Rename?
  {
    return buffer_ring_[ring_idx_].resource();
  }

  VkDeviceAddress vk_device_address() const
  {
    BLI_assert(vk_device_address_ != 0);
    return vk_device_address_;
  }

  VkDeviceAddress vk_device_address_or_zero() const
  {
    return vk_device_address_;
  }
};

class VKBottomLevelAS : public BottomLevelAS {
  /** Handle of the acceleration structure. */
  VkAccelerationStructureKHR vk_acceleration_structure_ = VK_NULL_HANDLE;
  VkDeviceAddress vk_device_address_ = 0;
  Vector<uint32_t> max_primitive_count_per_geometry_;

  struct SavedGeomMeta {
    uint32_t num_primitives = 0;
    uint32_t vertex_len = 0;
    VkFormat vertex_format = VK_FORMAT_UNDEFINED;
    uint32_t stride = 0;
    VkIndexType index_type = VK_INDEX_TYPE_UINT32;
  };
  SavedGeomMeta saved_meta_ = {};
  bool has_saved_meta_ = false;

  static constexpr int BLAS_RING_LEN = 2;
  /** Backing buffer ring for VkAccelerationStructure handle (2-slot ring guarded by
   * VKResourceStateTracker::is_buffer_idle() so in-flight GPU work never aliases while cutting
   * dynamic BLAS VRAM in half). */
  VKBuffer buffer_ring_[BLAS_RING_LEN];
  int ring_idx_ = 0;
  VKBuffer scratch_buffer_;
  /** Create info for building the acceleration structure using the render graph.  */
  render_graph::VKBuildAccelerationStructureNode::CreateInfo build_acceleration_structure_info_ =
      {};

 public:
  VKBottomLevelAS(const char *name);
  ~VKBottomLevelAS();

  void add_geometry(IndexBuf &index_buffer, VertBuf &vertex_buffer) override;
  void build() override;
  bool try_refit(IndexBuf &index_buffer, VertBuf &vertex_buffer) override;

  VkAccelerationStructureKHR vk_acceleration_structure() const
  {
    BLI_assert(vk_acceleration_structure_ != VK_NULL_HANDLE);
    return vk_acceleration_structure_;
  }

  const VKResourceWithHandle<VkBuffer> &vk_buffer() const  // TODO: Rename?
  {
    return buffer_ring_[ring_idx_].resource();
  }

  VkDeviceAddress vk_device_address() const
  {
    BLI_assert(vk_device_address_ != 0);
    return vk_device_address_;
  }

  VkDeviceAddress vk_device_address_or_zero() const
  {
    return vk_device_address_;
  }
};

static inline const VKTopLevelAS &unwrap(const TopLevelAS &blas)
{
  return static_cast<const VKTopLevelAS &>(blas);
}
static inline const VKBottomLevelAS &unwrap(const BottomLevelAS &blas)
{
  return static_cast<const VKBottomLevelAS &>(blas);
}
}  // namespace blender::gpu
