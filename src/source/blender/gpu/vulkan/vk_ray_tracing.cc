/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup gpu
 */

#include "vk_ray_tracing.hh"

#include "BLI_math_matrix.hh"

#include "vk_backend.hh"
#include "vk_context.hh"
#include "vk_index_buffer.hh"
#include "vk_state_manager.hh"
#include "vk_vertex_buffer.hh"

#include "CLG_log.h"

static CLG_LogRef LOG = {"blender.gpu"};

namespace blender::gpu {

/* -------------------------------------------------------------------- */
/** \name Top level acceleration structure
 * \{ */

VKTopLevelAS::VKTopLevelAS(const char *name) : TopLevelAS(name), max_primitive_count_(0)
{
  render_graph::VKBuildAccelerationStructureNode::Data &node_data =
      build_acceleration_structure_info_.node_data;

  node_data.vk_acceleration_structure_build_geometry_info = {
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
      nullptr,
      VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
      VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR |
          VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR,
      VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
      VK_NULL_HANDLE,
      VK_NULL_HANDLE,
      0,
      nullptr,
      nullptr,
      {0}};
}

VKTopLevelAS::~VKTopLevelAS()
{
  VKDiscardPool &discard_pool = VKDiscardPool::discard_pool_get();
  if (vk_acceleration_structure_) {
    discard_pool.discard_acceleration_structure(vk_acceleration_structure_);
    vk_acceleration_structure_ = VK_NULL_HANDLE;
  }
  for (int i = 0; i < TLAS_RING_LEN; i++) {
    if (buffer_ring_[i].is_allocated()) {
      buffer_ring_[i].free();
    }
  }
  if (scratch_buffer_.is_allocated()) {
    scratch_buffer_.free();
  }
  if (instances_buffer_.is_allocated()) {
    instances_buffer_.free();
  }
}

InstanceID VKTopLevelAS::add_instance(const BottomLevelAS &blas_,
                                      const float4x4 &mat,
                                      const uint8_t mask,
                                      const bool force_opaque)
{
  BLI_assert_msg(vk_acceleration_structure_ == VK_NULL_HANDLE,
                 "Adding instances to an existing acceleration structure isn't supported. "
                 "Updating an existing instance of an acceleration structure is supported via the "
                 "update_instance methods.");

  VKDevice &device = VKBackend::get().device;
  const VkPhysicalDeviceAccelerationStructurePropertiesKHR &acceleration_structure_properties =
      device.physical_device_acceleration_structure_properties_get();
  if (max_primitive_count_ == acceleration_structure_properties.maxInstanceCount) {
    CLOG_ERROR(&LOG,
               "Cannot add instance to top level acceleration structure as the number of "
               "instances is larger than the GPU can handle.");
    return {-1};
  }

  InstanceID instance_id = {max_primitive_count_};
  const bool neg_det = math::determinant(float3x3(mat)) < 0.0f;
  const uint32_t inst_flags = (force_opaque ? VK_GEOMETRY_INSTANCE_FORCE_OPAQUE_BIT_KHR : 0u) |
                              (neg_det ? VK_GEOMETRY_INSTANCE_TRIANGLE_FLIP_FACING_BIT_KHR : 0u);
  /* The API order is row major. Transpose the matrix. */
  instances_.append({
      {{{mat.x.x, mat.y.x, mat.z.x, mat.w.x},
        {mat.x.y, mat.y.y, mat.z.y, mat.w.y},
        {mat.x.z, mat.y.z, mat.z.z, mat.w.z}}},
      0,          /* instanceCustomIndex */
      mask,       /* mask */
      0,          /* instanceShaderBindingTableRecordOffset */
      inst_flags, /* flags */
      0,          /* device address */
  });
  blas_per_instance_.append(&blas_);
  instance_masks_.append(mask);
  max_primitive_count_ += 1;
  is_dirty_ = true;

  return instance_id;
}

void VKTopLevelAS::clear_instances()
{
  if (vk_acceleration_structure_ != VK_NULL_HANDLE) {
    VKDiscardPool::discard_pool_get().discard_acceleration_structure(vk_acceleration_structure_);
    vk_acceleration_structure_ = VK_NULL_HANDLE;
    /* Advance to the next ring slot instead of freeing VMA device memory every frame, keeping
     * any in-flight GPU work on previous slots completely unaliased. */
    ring_idx_ = (ring_idx_ + 1) % TLAS_RING_LEN;
  }
  vk_device_address_ = 0;
  max_primitive_count_ = 0;
  instances_.clear();
  blas_per_instance_.clear();
  instance_masks_.clear();
  instance_active_.clear();
  active_blas_buffers_.clear();
  last_reffed_graph_ = nullptr;
  last_reffed_epoch_ = 0;
  build_acceleration_structure_info_.src_buffers.clear_and_keep_capacity();
  build_acceleration_structure_info_.src_acceleration_structures.clear_and_keep_capacity();
  render_graph::VKBuildAccelerationStructureNode::Data &node_data =
      build_acceleration_structure_info_.node_data;
  node_data.vk_acceleration_structure_geometries.clear();
  node_data.vk_acceleration_structure_build_range_infos.clear();
  node_data.vk_acceleration_structure_build_geometry_info.mode =
      VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
  node_data.vk_acceleration_structure_build_geometry_info.srcAccelerationStructure =
      VK_NULL_HANDLE;
  node_data.vk_acceleration_structure_build_geometry_info.dstAccelerationStructure =
      VK_NULL_HANDLE;
  is_dirty_ = true;
}

void VKTopLevelAS::update_instance(InstanceID instance_id, const float4x4 &mat, uint8_t mask)
{
  BLI_assert(instance_id.id < max_primitive_count_);
  if (instance_id.id < 0 || instance_id.id >= max_primitive_count_) {
    return;
  }

  VkAccelerationStructureInstanceKHR &instance = instances_[instance_id.id];
  /* The API order is row major. Transpose the matrix. */
  instance.transform.matrix[0][0] = mat.x.x;
  instance.transform.matrix[0][1] = mat.y.x;
  instance.transform.matrix[0][2] = mat.z.x;
  instance.transform.matrix[0][3] = mat.w.x;
  instance.transform.matrix[1][0] = mat.x.y;
  instance.transform.matrix[1][1] = mat.y.y;
  instance.transform.matrix[1][2] = mat.z.y;
  instance.transform.matrix[1][3] = mat.w.y;
  instance.transform.matrix[2][0] = mat.x.z;
  instance.transform.matrix[2][1] = mat.y.z;
  instance.transform.matrix[2][2] = mat.z.z;
  instance.transform.matrix[2][3] = mat.w.z;
  instance.mask = mask;
  instance_masks_[instance_id.id] = mask;
  const bool neg_det = math::determinant(float3x3(mat)) < 0.0f;
  if (neg_det) {
    instance.flags |= VK_GEOMETRY_INSTANCE_TRIANGLE_FLIP_FACING_BIT_KHR;
  }
  else {
    instance.flags &= ~VK_GEOMETRY_INSTANCE_TRIANGLE_FLIP_FACING_BIT_KHR;
  }

  is_dirty_ = true;
}

void VKTopLevelAS::build()
{
  VKDevice &device = VKBackend::get().device;
  const VkPhysicalDeviceAccelerationStructurePropertiesKHR &acceleration_structure_properties =
      device.physical_device_acceleration_structure_properties_get();

  VkAccelerationStructureKHR old_acceleration_structure = vk_acceleration_structure_;
  bool do_update = old_acceleration_structure != VK_NULL_HANDLE;
  if (do_update && !is_dirty_) {
    return;
  }

  render_graph::VKBuildAccelerationStructureNode::Data &node_data =
      build_acceleration_structure_info_.node_data;

  if (do_update && (instance_active_.size() != instances_.size() ||
                    node_data.vk_acceleration_structure_geometries.is_empty() ||
                    node_data.vk_acceleration_structure_build_range_infos.is_empty()))
  {
    do_update = false;
  }

  Vector<bool> next_instance_active;
  next_instance_active.reserve(instances_.size());

  build_acceleration_structure_info_.src_buffers.clear_and_keep_capacity();
  build_acceleration_structure_info_.src_acceleration_structures.clear_and_keep_capacity();
  active_blas_buffers_.clear_and_keep_capacity();

  for (int64_t blas_index : instances_.index_range()) {
    VkAccelerationStructureInstanceKHR &instance = instances_[blas_index];
    const VKBottomLevelAS &blas = unwrap(*blas_per_instance_[blas_index]);
    const VkDeviceAddress blas_address = blas.vk_device_address_or_zero();
    const bool is_active = (blas_address != 0);
    next_instance_active.append(is_active);
    if (do_update && instance_active_[blas_index] != is_active) {
      /* VUID-vkCmdBuildAccelerationStructuresKHR-pInfos-03663 & 03664:
       * UPDATE_KHR forbids transitioning any instance between inactive (addr == 0) and active
       * (addr != 0). Force a full BUILD_KHR and discard the prior TLAS cleanly. */
      do_update = false;
    }
    if (!is_active) {
      /* Per Vulkan spec, accelerationStructureReference == 0 marks an inactive instance instead
       * of aborting the entire TLAS build (prevents VK_NULL_HANDLE crashes on empty Edit meshes). */
      instance.accelerationStructureReference = 0;
      instance.mask = 0;
      continue;
    }
    instance.accelerationStructureReference = blas_address;
    instance.mask = instance_masks_[blas_index];
    const VKResourceWithHandle<VkBuffer> &blas_buffer = blas.vk_buffer();
    build_acceleration_structure_info_.src_acceleration_structures.add(blas_buffer);
    active_blas_buffers_.add(blas_buffer);
  }

  /* Create the instances buffer and upload the instance data. */
  VKContext &context = *VKContext::get();
  size_t instances_buffer_size = instances_.size() * sizeof(VkAccelerationStructureInstanceKHR);
  const size_t required_inst_alloc = std::max<size_t>(instances_buffer_size, 64);
  if (!instances_buffer_.is_allocated() || instances_buffer_.size_in_bytes() < required_inst_alloc)
  {
    if (instances_buffer_.is_allocated()) {
      instances_buffer_.free();
    }
    instances_buffer_.create(
        required_inst_alloc,
        VK_BUFFER_USAGE_TRANSFER_DST_BIT |
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
            VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        0,
        0.8f,
        false,
        name_get());
  }

  /* Update the instances buffer using exact instances_buffer_size to avoid over-reads when
   * instance count shrinks below previous buffer capacity. */
  bool staging_failed = false;
  if (instances_buffer_size != 0) {
    if (instances_buffer_size <= 65536) {
      /* Only use update_render_graph for buffers <= 64Kb. */
      /* Make a copy of the instances data as the update render graph takes ownership and needs to
       * be a guarded allocation. */
      void *copy_of_data = MEM_new_uninitialized(instances_buffer_size, __func__);
      memcpy(copy_of_data, instances_.data(), instances_buffer_size);
      instances_buffer_.update_render_graph(context, copy_of_data, instances_buffer_size);
    }
    else {
      /* Create a staging buffer otherwise. */
      VKStagingBuffer staging_buffer(
          instances_buffer_, VKStagingBuffer::Direction::HostToDevice, 0, instances_buffer_size);
      VKBuffer &buffer = staging_buffer.host_buffer_get();
      if (buffer.is_allocated()) {
        buffer.update_sub_immediately(0, instances_buffer_size, instances_.data());
        staging_buffer.copy_to_device(context);
      }
      else {
        /* Never clear buffer_ring_[ring_idx_]: the AS backing buffer lacks
         * VK_BUFFER_USAGE_TRANSFER_DST_BIT and holds the live srcAccelerationStructure.
         * Zero instances_buffer_ (which has TRANSFER_DST_BIT) so all instances become safely
         * inactive per Vulkan spec, and force a full BUILD_KHR instead of an invalid UPDATE_KHR. */
        if (instances_buffer_.is_allocated()) {
          instances_buffer_.clear(context, 0u);
        }
        do_update = false;
        staging_failed = true;
        next_instance_active.fill(false);
        build_acceleration_structure_info_.src_acceleration_structures.clear_and_keep_capacity();
        active_blas_buffers_.clear_and_keep_capacity();
        CLOG_ERROR(
            &LOG,
            "Unable to upload data to TLAS buffer via a staging buffer as the staging buffer "
            "could not be allocated.");
      }
    }
  }

  if (do_update) {
    build_acceleration_structure_info_.src_acceleration_structures.add(
        buffer_ring_[ring_idx_].resource());
  }

  build_acceleration_structure_info_.src_buffers.add(instances_buffer_.resource());

  if (!do_update) {
    /* Initialize (or reset when forcing full rebuild) the geometry data with the instances. */
    node_data.vk_acceleration_structure_build_range_infos.clear();
    node_data.vk_acceleration_structure_geometries.clear();
    node_data.vk_acceleration_structure_build_range_infos.append({max_primitive_count_, 0, 0, 0});
    VkAccelerationStructureGeometryKHR vk_acceleration_structure_geometry = {
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
        nullptr,
        VK_GEOMETRY_TYPE_INSTANCES_KHR};
    vk_acceleration_structure_geometry.geometry.instances = {
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR,
        nullptr,
        VK_FALSE,
        {instances_buffer_.device_address_get()}};
    vk_acceleration_structure_geometry.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    node_data.vk_acceleration_structure_geometries.append(vk_acceleration_structure_geometry);
    node_data.vk_acceleration_structure_build_geometry_info.mode =
        VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    node_data.vk_acceleration_structure_build_geometry_info.srcAccelerationStructure =
        VK_NULL_HANDLE;
  }
  else {
    node_data.vk_acceleration_structure_geometries[0].geometry.instances.data.deviceAddress =
        instances_buffer_.device_address_get();
    node_data.vk_acceleration_structure_build_range_infos[0].primitiveCount = max_primitive_count_;
    node_data.vk_acceleration_structure_build_geometry_info.mode =
        VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
    node_data.vk_acceleration_structure_build_geometry_info.srcAccelerationStructure =
        old_acceleration_structure;
  }

  VkAccelerationStructureBuildGeometryInfoKHR build_geometry_infos = {
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
      nullptr,
      VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
      VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR |
          VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR,
      do_update ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR :
                  VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
      do_update ? old_acceleration_structure : VK_NULL_HANDLE,
      VK_NULL_HANDLE,
      uint32_t(node_data.vk_acceleration_structure_geometries.size()),
      node_data.vk_acceleration_structure_geometries.data(),
      nullptr,
      {0}};

  /* Determine acceleration structure + scratch space */
  VkAccelerationStructureBuildSizesInfoKHR vk_acceleration_structure_build_sizes_info = {
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
  device.functions.vkGetAccelerationStructureBuildSizesKHR(
      device.vk_handle(),
      VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
      &build_geometry_infos,
      &max_primitive_count_,
      &vk_acceleration_structure_build_sizes_info);

  /* Allocate or reuse acceleration structure backing buffer from the ring only when GPU idle. */
  if (old_acceleration_structure != VK_NULL_HANDLE) {
    ring_idx_ = (ring_idx_ + 1) % TLAS_RING_LEN;
  }
  VKBuffer &cur_buffer = buffer_ring_[ring_idx_];
  const size_t required_as_size = std::max<size_t>(
      vk_acceleration_structure_build_sizes_info.accelerationStructureSize, 256);
  const bool can_reuse = cur_buffer.is_allocated() &&
                         cur_buffer.size_in_bytes() >= required_as_size &&
                         device.resources.is_buffer_idle(
                             cur_buffer.resource(), device.submission_finished_timeline_get());
  if (!can_reuse) {
    if (cur_buffer.is_allocated()) {
      cur_buffer.free();
    }
    const size_t alloc_as_size = std::max<size_t>(required_as_size + (required_as_size >> 2),
                                                  4096);
    cur_buffer.create(alloc_as_size,
                      VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                          VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                      VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
                      0,
                      1.0f,
                      false,
                      name_get());
  }
  BLI_assert(cur_buffer.is_allocated());

  VkAccelerationStructureCreateInfoKHR vk_acceleration_structure_create_info = {
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
      nullptr,
      0,
      cur_buffer.vk_handle(),
      0,
      vk_acceleration_structure_build_sizes_info.accelerationStructureSize,
      VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
      0};
  device.functions.vkCreateAccelerationStructureKHR(device.vk_handle(),
                                                    &vk_acceleration_structure_create_info,
                                                    nullptr,
                                                    &vk_acceleration_structure_);
  BLI_assert(vk_acceleration_structure_ != VK_NULL_HANDLE);
  debug::object_label(vk_acceleration_structure_, name_get());

  BLI_assert((old_acceleration_structure != VK_NULL_HANDLE && vk_device_address_ != 0) ||
             (old_acceleration_structure == VK_NULL_HANDLE && vk_device_address_ == 0));
  vk_device_address_ = 0;
  VkAccelerationStructureDeviceAddressInfoKHR vk_acceleration_structure_device_address_info = {
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
      nullptr,
      vk_acceleration_structure_,
  };
  vk_device_address_ = device.functions.vkGetAccelerationStructureDeviceAddressKHR(
      device.vk_handle(), &vk_acceleration_structure_device_address_info);
  BLI_assert(vk_device_address_ != 0);

  /* Reuse scratch space buffer when large enough (minimum 256 bytes for empty TLAS builds). */
  const size_t required_scratch_size = std::max<size_t>(
      do_update ? vk_acceleration_structure_build_sizes_info.updateScratchSize :
                  vk_acceleration_structure_build_sizes_info.buildScratchSize,
      256);
  if (!scratch_buffer_.is_allocated() || scratch_buffer_.size_in_bytes() < required_scratch_size) {
    if (scratch_buffer_.is_allocated()) {
      scratch_buffer_.free();
    }
    scratch_buffer_.create(
        required_scratch_size,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        VmaAllocationCreateFlags(0),
        1.0,
        false,
        name_get(),
        acceleration_structure_properties.minAccelerationStructureScratchOffsetAlignment);
  }
  BLI_assert(scratch_buffer_.is_allocated());
  BLI_assert(scratch_buffer_.device_address_get());

  build_geometry_infos.scratchData.deviceAddress = scratch_buffer_.device_address_get();
  node_data.vk_acceleration_structure_build_geometry_info.scratchData.deviceAddress =
      scratch_buffer_.device_address_get();
  node_data.vk_acceleration_structure_build_geometry_info.dstAccelerationStructure =
      vk_acceleration_structure_;
  build_acceleration_structure_info_.dst_acceleration_structure = cur_buffer.resource();
  build_acceleration_structure_info_.scratch_buffer = scratch_buffer_.resource();

  render_graph::VKRenderGraph &render_graph = context.render_graph();
  render_graph.add_node(build_acceleration_structure_info_);
  if (old_acceleration_structure) {
    context.discard_pool.discard_acceleration_structure(old_acceleration_structure);
  }
  instance_active_ = std::move(next_instance_active);
  last_reffed_graph_ = nullptr;
  last_reffed_epoch_ = 0;
  is_dirty_ = staging_failed;
}

void VKTopLevelAS::bind(int slot)
{
  VKContext &context = *VKContext::get();
  context.state_manager_get().toplevelas_bind(*this, slot);
}

void VKTopLevelAS::append_access_info(VKContext &context,
                                      render_graph::VKResourceAccessInfo &access_info,
                                      const VkAccessFlags access_mask) const
{
  const VKResourceWithHandle<VkBuffer> &tlas_buffer = vk_buffer();
  if (tlas_buffer.vk_handle != VK_NULL_HANDLE) {
    access_info.buffers.append({tlas_buffer.resource_handle, access_mask});
  }
  /* Keep every active BLAS buffer ref-counted in the current render graph once per submission
   * (protecting against concurrent BLAS destruction while an unsubmitted graph traces this TLAS)
   * without adding O(N) per-dispatch barrier/scheduler links. Barrier visibility for newly built
   * or refitted BLASes is established transitively in TLAS::build() via VKCommandBuilder. */
  render_graph::VKRenderGraph &render_graph = context.render_graph();
  const uint64_t epoch = render_graph.reset_epoch();
  if (last_reffed_graph_ != &render_graph || last_reffed_epoch_ != epoch) {
    render_graph.ref_buffer_resources(active_blas_buffers_.as_span());
    last_reffed_graph_ = &render_graph;
    last_reffed_epoch_ = epoch;
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Bottom level acceleration structure
 * \{ */

VKBottomLevelAS::VKBottomLevelAS(const char *name) : BottomLevelAS(name)
{
  render_graph::VKBuildAccelerationStructureNode::Data &node_data =
      build_acceleration_structure_info_.node_data;
  node_data.vk_acceleration_structure_build_geometry_info = {
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
      nullptr,
      VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
      VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR |
          VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR,
      VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
      VK_NULL_HANDLE,
      VK_NULL_HANDLE,
      0,
      nullptr,
      nullptr,
      {0}};
}

VKBottomLevelAS::~VKBottomLevelAS()
{
  VKDiscardPool &discard_pool = VKDiscardPool::discard_pool_get();
  if (vk_acceleration_structure_) {
    discard_pool.discard_acceleration_structure(vk_acceleration_structure_);
    vk_acceleration_structure_ = VK_NULL_HANDLE;
  }
  for (int i = 0; i < BLAS_RING_LEN; i++) {
    if (buffer_ring_[i].is_allocated()) {
      buffer_ring_[i].free();
    }
  }
  if (scratch_buffer_.is_allocated()) {
    scratch_buffer_.free();
  }
}

void VKBottomLevelAS::add_geometry(IndexBuf &index_buffer_, VertBuf &vertex_buffer_)
{
  BLI_assert_msg(vk_acceleration_structure_ == VK_NULL_HANDLE,
                 "Updating an existing acceleration structure isn't implemented.");

  VKDevice &device = VKBackend::get().device;
  const VkPhysicalDeviceAccelerationStructurePropertiesKHR &acceleration_structure_properties =
      device.physical_device_acceleration_structure_properties_get();
  if (build_acceleration_structure_info_.node_data.vk_acceleration_structure_geometries.size() >=
      acceleration_structure_properties.maxGeometryCount)
  {
    CLOG_ERROR(&LOG,
               "Cannot add geometry to bottom level acceleration structure as the number of "
               "geometries is larger than the GPU can handle.");
    return;
  }

  VKVertexBuffer &vertex_buffer = unwrap(vertex_buffer_);
  VKIndexBuffer &index_buffer = unwrap(index_buffer_);
  index_buffer.ensure_updated();
  vertex_buffer.ensure_updated();

  if (!vertex_buffer.has_device_address()) {
    CLOG_ERROR(&LOG,
               "Cannot add geometry to bottom level acceleration structure as the vertex buffer "
               "doesn't have a device address. This could be an out of memory issue.");
    return;
  }
  if (!index_buffer.has_device_address()) {
    CLOG_ERROR(&LOG,
               "Cannot add geometry to bottom level acceleration structure as the index buffer "
               "doesn't have a device address. This could be an out of memory issue.");
    return;
  }
  const VkFormat vertex_format = vertex_buffer.to_vk_format();
  if (vertex_format == VK_FORMAT_UNDEFINED) {
    CLOG_ERROR(&LOG,
               "Cannot add geometry to bottom level acceleration structure as the format of the "
               "vertex buffer cannot be determined.");
    return;
  }

  build_acceleration_structure_info_.node_data.vk_acceleration_structure_geometries.append(
      {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
       nullptr,
       VK_GEOMETRY_TYPE_TRIANGLES_KHR,
       {
           {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
            nullptr,
            vertex_format,
            {vertex_buffer.device_address_get()},
            vertex_buffer.format.stride,
            vertex_buffer.vertex_len - 1,
            index_buffer.vk_index_type(),
            {index_buffer.device_address_get()},
            {0}},
       },
       /* Allow non-opaque candidate alpha-cutout traversal in RTR/RTGI; opaque rays still pass
        * gpu_RayFlagsOpaque for hardware fast-path. */
       0});
  const uint32_t num_primitives = uint32_t(index_buffer.index_len_get() / 3);
  build_acceleration_structure_info_.node_data.vk_acceleration_structure_build_range_infos.append(
      {num_primitives,
       index_buffer.index_start_get() * (index_buffer.is_32bit() ? 4u : 2u),
       index_buffer.index_base_get(),
       0});
  max_primitive_count_per_geometry_.append(num_primitives);
  if (max_primitive_count_per_geometry_.size() == 1) {
    saved_meta_.num_primitives = num_primitives;
    saved_meta_.vertex_len = vertex_buffer.vertex_len;
    saved_meta_.vertex_format = vertex_format;
    saved_meta_.stride = vertex_buffer.format.stride;
    saved_meta_.index_type = index_buffer.vk_index_type();
    has_saved_meta_ = true;
  }
  else {
    has_saved_meta_ = false;
  }

  build_acceleration_structure_info_.src_buffers.add(index_buffer.resource());
  build_acceleration_structure_info_.src_buffers.add(vertex_buffer.resource());
}

void VKBottomLevelAS::build()
{
  BLI_assert(vk_acceleration_structure_ == VK_NULL_HANDLE);
  VKDevice &device = VKBackend::get().device;
  const VkPhysicalDeviceAccelerationStructurePropertiesKHR &acceleration_structure_properties =
      device.physical_device_acceleration_structure_properties_get();

  render_graph::VKBuildAccelerationStructureNode::Data &node_data =
      build_acceleration_structure_info_.node_data;

  VkAccelerationStructureBuildGeometryInfoKHR build_geometry_infos = {
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
      nullptr,
      VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
      VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR |
          VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR,
      VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
      VK_NULL_HANDLE,
      VK_NULL_HANDLE,
      uint32_t(node_data.vk_acceleration_structure_geometries.size()),
      node_data.vk_acceleration_structure_geometries.data(),
      nullptr,
      {0}};

  /* Determine acceleration structure + scratch space */
  VkAccelerationStructureBuildSizesInfoKHR vk_acceleration_structure_build_sizes_info = {
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
  device.functions.vkGetAccelerationStructureBuildSizesKHR(
      device.vk_handle(),
      VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
      &build_geometry_infos,
      max_primitive_count_per_geometry_.data(),
      &vk_acceleration_structure_build_sizes_info);

  /* Allocate acceleration structure + backing buffer (reuse only when GPU idle). */
  VKBuffer &cur_buffer = buffer_ring_[ring_idx_];
  const size_t required_as_size = std::max<size_t>(
      vk_acceleration_structure_build_sizes_info.accelerationStructureSize, 256);
  const bool can_reuse = cur_buffer.is_allocated() &&
                         cur_buffer.size_in_bytes() >= required_as_size &&
                         device.resources.is_buffer_idle(
                             cur_buffer.resource(), device.submission_finished_timeline_get());
  if (!can_reuse) {
    if (cur_buffer.is_allocated()) {
      cur_buffer.free();
    }
    cur_buffer.create(required_as_size,
                      VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                          VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                      VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
                      0,
                      1.0f,
                      false,
                      name_get());
  }
  BLI_assert(cur_buffer.is_allocated());

  VkAccelerationStructureCreateInfoKHR vk_acceleration_structure_create_info = {
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
      nullptr,
      0,
      cur_buffer.vk_handle(),
      0,
      vk_acceleration_structure_build_sizes_info.accelerationStructureSize,
      VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
      0};
  device.functions.vkCreateAccelerationStructureKHR(device.vk_handle(),
                                                    &vk_acceleration_structure_create_info,
                                                    nullptr,
                                                    &vk_acceleration_structure_);
  BLI_assert(vk_acceleration_structure_ != VK_NULL_HANDLE);
  debug::object_label(vk_acceleration_structure_, name_get());

  BLI_assert(vk_device_address_ == 0);
  VkAccelerationStructureDeviceAddressInfoKHR vk_acceleration_structure_device_address_info = {
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
      nullptr,
      vk_acceleration_structure_,
  };
  vk_device_address_ = device.functions.vkGetAccelerationStructureDeviceAddressKHR(
      device.vk_handle(), &vk_acceleration_structure_device_address_info);
  BLI_assert(vk_device_address_ != 0);

  /* Allocate build scratch space and immediately release it to the render graph / discard pool
   * once queued so static BLASes do not hold idle scratch VRAM permanently. Dynamic meshes lazily
   * allocate a smaller updateScratchSize buffer in try_refit(). */
  const size_t required_scratch_size = std::max<size_t>(
      vk_acceleration_structure_build_sizes_info.buildScratchSize, 256);
  if (!scratch_buffer_.is_allocated() || scratch_buffer_.size_in_bytes() < required_scratch_size) {
    if (scratch_buffer_.is_allocated()) {
      scratch_buffer_.free();
    }
    scratch_buffer_.create(
        required_scratch_size,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        0,
        1.0,
        false,
        name_get(),
        acceleration_structure_properties.minAccelerationStructureScratchOffsetAlignment);
  }
  BLI_assert(scratch_buffer_.is_allocated());
  BLI_assert(scratch_buffer_.device_address_get());

  build_geometry_infos.scratchData.deviceAddress = scratch_buffer_.device_address_get();
  node_data.vk_acceleration_structure_build_geometry_info.scratchData.deviceAddress =
      scratch_buffer_.device_address_get();
  node_data.vk_acceleration_structure_build_geometry_info.dstAccelerationStructure =
      vk_acceleration_structure_;
  build_acceleration_structure_info_.dst_acceleration_structure = cur_buffer.resource();
  build_acceleration_structure_info_.scratch_buffer = scratch_buffer_.resource();

  VKContext &context = *VKContext::get();
  render_graph::VKRenderGraph &render_graph = context.render_graph();
  render_graph.add_node(build_acceleration_structure_info_);
  build_acceleration_structure_info_.scratch_buffer = {};
  scratch_buffer_.free();
}

bool VKBottomLevelAS::try_refit(IndexBuf &index_buffer_, VertBuf &vertex_buffer_)
{
  if (vk_acceleration_structure_ == VK_NULL_HANDLE) {
    return false;
  }

  render_graph::VKBuildAccelerationStructureNode::Data &node_data =
      build_acceleration_structure_info_.node_data;

  auto reset_for_full_rebuild = [&]() {
    if (vk_acceleration_structure_ != VK_NULL_HANDLE) {
      VKDiscardPool::discard_pool_get().discard_acceleration_structure(vk_acceleration_structure_);
      vk_acceleration_structure_ = VK_NULL_HANDLE;
    }
    vk_device_address_ = 0;
    has_saved_meta_ = false;
    ring_idx_ = (ring_idx_ + 1) % BLAS_RING_LEN;
    max_primitive_count_per_geometry_.clear();
    node_data.vk_acceleration_structure_geometries.clear();
    node_data.vk_acceleration_structure_build_range_infos.clear();
    build_acceleration_structure_info_.src_buffers.clear_and_keep_capacity();
    build_acceleration_structure_info_.src_acceleration_structures.clear_and_keep_capacity();
    node_data.vk_acceleration_structure_build_geometry_info.mode =
        VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    node_data.vk_acceleration_structure_build_geometry_info.srcAccelerationStructure =
        VK_NULL_HANDLE;
    node_data.vk_acceleration_structure_build_geometry_info.dstAccelerationStructure =
        VK_NULL_HANDLE;
  };

  if (!has_saved_meta_) {
    reset_for_full_rebuild();
    return false;
  }

  VKVertexBuffer &vertex_buffer = unwrap(vertex_buffer_);
  VKIndexBuffer &index_buffer = unwrap(index_buffer_);
  index_buffer.ensure_updated();
  vertex_buffer.ensure_updated();

  if (!vertex_buffer.has_device_address() || !index_buffer.has_device_address() ||
      vertex_buffer.vertex_len == 0)
  {
    reset_for_full_rebuild();
    return false;
  }
  const VkFormat vertex_format = vertex_buffer.to_vk_format();
  const uint32_t num_primitives = uint32_t(index_buffer.index_len_get() / 3);
  const VkIndexType index_type = index_buffer.vk_index_type();
  if (num_primitives != saved_meta_.num_primitives ||
      vertex_buffer.vertex_len != saved_meta_.vertex_len ||
      vertex_format != saved_meta_.vertex_format ||
      vertex_buffer.format.stride != saved_meta_.stride || index_type != saved_meta_.index_type)
  {
    reset_for_full_rebuild();
    return false;
  }

  VKDevice &device = VKBackend::get().device;
  const VkPhysicalDeviceAccelerationStructurePropertiesKHR &acceleration_structure_properties =
      device.physical_device_acceleration_structure_properties_get();

  VkAccelerationStructureGeometryKHR &geom = node_data.vk_acceleration_structure_geometries[0];
  geom.geometry.triangles.vertexData.deviceAddress = vertex_buffer.device_address_get();
  geom.geometry.triangles.indexData.deviceAddress = index_buffer.device_address_get();
  geom.geometry.triangles.maxVertex = vertex_buffer.vertex_len - 1;
  node_data.vk_acceleration_structure_build_range_infos[0] = {
      num_primitives,
      index_buffer.index_start_get() * (index_buffer.is_32bit() ? 4u : 2u),
      index_buffer.index_base_get(),
      0};

  VkAccelerationStructureKHR old_as = vk_acceleration_structure_;
  node_data.vk_acceleration_structure_build_geometry_info.mode =
      VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
  node_data.vk_acceleration_structure_build_geometry_info.srcAccelerationStructure = old_as;

  VkAccelerationStructureBuildSizesInfoKHR sizes_info = {
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
  VkAccelerationStructureBuildGeometryInfoKHR query_info =
      node_data.vk_acceleration_structure_build_geometry_info;
  query_info.geometryCount = 1;
  query_info.pGeometries = node_data.vk_acceleration_structure_geometries.data();
  device.functions.vkGetAccelerationStructureBuildSizesKHR(
      device.vk_handle(),
      VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
      &query_info,
      max_primitive_count_per_geometry_.data(),
      &sizes_info);

  const int prev_ring_idx = ring_idx_;
  ring_idx_ = (ring_idx_ + 1) % BLAS_RING_LEN;
  VKBuffer &cur_buffer = buffer_ring_[ring_idx_];
  const size_t required_as_size = std::max<size_t>(sizes_info.accelerationStructureSize, 256);
  const bool can_reuse = cur_buffer.is_allocated() &&
                         cur_buffer.size_in_bytes() >= required_as_size &&
                         device.resources.is_buffer_idle(
                             cur_buffer.resource(), device.submission_finished_timeline_get());
  if (!can_reuse) {
    if (cur_buffer.is_allocated()) {
      cur_buffer.free();
    }
    cur_buffer.create(required_as_size,
                      VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                          VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                      VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
                      0,
                      1.0f,
                      false,
                      name_get());
  }
  BLI_assert(cur_buffer.is_allocated());

  VkAccelerationStructureCreateInfoKHR create_info = {
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
      nullptr,
      0,
      cur_buffer.vk_handle(),
      0,
      sizes_info.accelerationStructureSize,
      VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
      0};
  device.functions.vkCreateAccelerationStructureKHR(
      device.vk_handle(), &create_info, nullptr, &vk_acceleration_structure_);
  BLI_assert(vk_acceleration_structure_ != VK_NULL_HANDLE);
  debug::object_label(vk_acceleration_structure_, name_get());

  VkAccelerationStructureDeviceAddressInfoKHR addr_info = {
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
      nullptr,
      vk_acceleration_structure_};
  vk_device_address_ = device.functions.vkGetAccelerationStructureDeviceAddressKHR(
      device.vk_handle(), &addr_info);
  BLI_assert(vk_device_address_ != 0);

  const size_t required_scratch = std::max<size_t>(sizes_info.updateScratchSize, 256);
  if (!scratch_buffer_.is_allocated() || scratch_buffer_.size_in_bytes() < required_scratch) {
    if (scratch_buffer_.is_allocated()) {
      scratch_buffer_.free();
    }
    scratch_buffer_.create(
        required_scratch,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        0,
        1.0,
        false,
        name_get(),
        acceleration_structure_properties.minAccelerationStructureScratchOffsetAlignment);
  }

  node_data.vk_acceleration_structure_build_geometry_info.dstAccelerationStructure =
      vk_acceleration_structure_;
  node_data.vk_acceleration_structure_build_geometry_info.scratchData.deviceAddress =
      scratch_buffer_.device_address_get();
  build_acceleration_structure_info_.src_buffers.clear_and_keep_capacity();
  build_acceleration_structure_info_.src_buffers.add(index_buffer.resource());
  build_acceleration_structure_info_.src_buffers.add(vertex_buffer.resource());
  build_acceleration_structure_info_.src_acceleration_structures.clear_and_keep_capacity();
  build_acceleration_structure_info_.src_acceleration_structures.add(
      buffer_ring_[prev_ring_idx].resource());
  build_acceleration_structure_info_.dst_acceleration_structure = cur_buffer.resource();
  build_acceleration_structure_info_.scratch_buffer = scratch_buffer_.resource();

  VKContext &context = *VKContext::get();
  context.render_graph().add_node(build_acceleration_structure_info_);
  context.discard_pool.discard_acceleration_structure(old_as);
  return true;
}

/** \} */

}  // namespace blender::gpu
