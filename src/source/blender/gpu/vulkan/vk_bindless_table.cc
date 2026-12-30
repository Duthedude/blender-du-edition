/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup gpu
 */

#include "vk_bindless_table.hh"

#include "GPU_context.hh"
#include "GPU_ray_tracing.hh"
#include "GPU_texture.hh"

#include "vk_backend.hh"
#include "vk_context.hh"
#include "vk_debug.hh"
#include "vk_device.hh"
#include "vk_texture.hh"

#include "CLG_log.h"

static CLG_LogRef LOG = {"gpu.vulkan"};

namespace blender::gpu {

void VKBindlessTextureTable::init(VKDevice &device)
{
  supported_ = false;
  if (!device.supports_extension(VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME)) {
    return;
  }

  VkPhysicalDeviceDescriptorIndexingFeaturesEXT di_features = {
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES_EXT};
  VkPhysicalDeviceFeatures2 features2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
  features2.pNext = &di_features;
  vkGetPhysicalDeviceFeatures2(device.physical_device_get(), &features2);

  if (!di_features.shaderSampledImageArrayNonUniformIndexing ||
      !di_features.descriptorBindingSampledImageUpdateAfterBind ||
      !di_features.descriptorBindingPartiallyBound ||
      !di_features.descriptorBindingUpdateUnusedWhilePending ||
      !di_features.runtimeDescriptorArray)
  {
    return;
  }

  VkDescriptorSetLayoutBinding binding = {};
  binding.binding = 0;
  binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  binding.descriptorCount = MAX_BINDLESS_TEXTURES;
  binding.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
  binding.pImmutableSamplers = nullptr;

  VkDescriptorBindingFlags binding_flags = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
                                           VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT |
                                           VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT;
  VkDescriptorSetLayoutBindingFlagsCreateInfo flags_info = {
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
  flags_info.bindingCount = 1;
  flags_info.pBindingFlags = &binding_flags;

  VkDescriptorSetLayoutCreateInfo layout_info = {
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  layout_info.pNext = &flags_info;
  layout_info.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
  layout_info.bindingCount = 1;
  layout_info.pBindings = &binding;

  if (device.functions.vkCreateDescriptorSetLayout(
          device.vk_handle(), &layout_info, nullptr, &vk_layout_) != VK_SUCCESS)
  {
    CLOG_WARN(&LOG, "Failed to create bindless descriptor set layout.");
    return;
  }
  debug::object_label(vk_layout_, "BindlessTextureLayout");

  VkDescriptorPoolSize pool_size = {};
  pool_size.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  pool_size.descriptorCount = MAX_BINDLESS_TEXTURES;

  VkDescriptorPoolCreateInfo pool_info = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  pool_info.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
  pool_info.maxSets = 1;
  pool_info.poolSizeCount = 1;
  pool_info.pPoolSizes = &pool_size;

  if (device.functions.vkCreateDescriptorPool(
          device.vk_handle(), &pool_info, nullptr, &vk_pool_) != VK_SUCCESS)
  {
    CLOG_WARN(&LOG, "Failed to create bindless descriptor pool.");
    device.functions.vkDestroyDescriptorSetLayout(device.vk_handle(), vk_layout_, nullptr);
    vk_layout_ = VK_NULL_HANDLE;
    return;
  }

  VkDescriptorSetAllocateInfo alloc_info = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  alloc_info.descriptorPool = vk_pool_;
  alloc_info.descriptorSetCount = 1;
  alloc_info.pSetLayouts = &vk_layout_;

  if (device.functions.vkAllocateDescriptorSets(device.vk_handle(), &alloc_info, &vk_set_) !=
      VK_SUCCESS)
  {
    CLOG_WARN(&LOG, "Failed to allocate bindless descriptor set.");
    device.functions.vkDestroyDescriptorPool(device.vk_handle(), vk_pool_, nullptr);
    device.functions.vkDestroyDescriptorSetLayout(device.vk_handle(), vk_layout_, nullptr);
    vk_pool_ = VK_NULL_HANDLE;
    vk_layout_ = VK_NULL_HANDLE;
    return;
  }
  debug::object_label(vk_set_, "BindlessTextureSet");
  supported_ = true;
}

void VKBindlessTextureTable::deinit(VKDevice &device)
{
  std::scoped_lock lock(mutex_);
  slot_map_.clear();
  reverse_view_map_.clear();
  free_slots_.clear();
  frame_textures_.clear();
  cutout_textures_.clear();
  next_slot_ = 0;
  supported_ = false;
  bindless_layout_count_.store(0, std::memory_order_release);
  for (uint32_t i = 0; i < MAX_BINDLESS_LAYOUTS; i++) {
    bindless_layouts_[i].store(VK_NULL_HANDLE, std::memory_order_relaxed);
  }
  if (vk_pool_ != VK_NULL_HANDLE) {
    device.functions.vkDestroyDescriptorPool(device.vk_handle(), vk_pool_, nullptr);
    vk_pool_ = VK_NULL_HANDLE;
    vk_set_ = VK_NULL_HANDLE;
  }
  if (vk_layout_ != VK_NULL_HANDLE) {
    device.functions.vkDestroyDescriptorSetLayout(device.vk_handle(), vk_layout_, nullptr);
    vk_layout_ = VK_NULL_HANDLE;
  }
}

void VKBindlessTextureTable::begin_frame()
{
  bool need_wrap = false;
  {
    std::scoped_lock lock(mutex_);
    frame_textures_.clear();
    cutout_textures_.clear();
    const uint32_t avail_slots = (MAX_BINDLESS_TEXTURES - next_slot_) +
                                 uint32_t(free_slots_.size());
    need_wrap = (avail_slots < 1024u);
  }
  if (need_wrap) {
    /* Flush any queued render-graph work and wait for completion before waiting idle so pending
     * graphs are submitted and finished before descriptors are reset. Wait outside mutex_ to
     * prevent deadlock with the submission thread. */
    if (VKContext *ctx = VKContext::get()) {
      ctx->flush_render_graph(RenderGraphFlushFlags::SUBMIT |
                              RenderGraphFlushFlags::RENEW_RENDER_GRAPH |
                              RenderGraphFlushFlags::WAIT_FOR_COMPLETION);
    }
    VKBackend::get().device.wait_queue_idle();
    std::scoped_lock lock(mutex_);
    slot_map_.clear();
    reverse_view_map_.clear();
    free_slots_.clear();
    next_slot_ = 0;
  }
}

int VKBindlessTextureTable::register_texture(VKDevice &device,
                                             gpu::Texture *tex,
                                             bool repeat_sampler,
                                             bool is_cutout)
{
  if (!supported_ || tex == nullptr) {
    return -1;
  }
  VKTexture *vk_tex = static_cast<VKTexture *>(tex);
  if ((vk_tex->type_ != GPU_TEXTURE_2D && vk_tex->type_ != GPU_TEXTURE_2D_ARRAY) ||
      vk_tex->device_format_get() == TextureFormat::Invalid)
  {
    return -1;
  }

  /* Bind tile 0 of GPU_TEXTURE_2D_ARRAY (UDIM images) as a non-arrayed 2D view so bindless
   * sampler2D hits never fail on UDIM textures. */
  const VKImageViewArrayed arrayed_mode = (vk_tex->type_ == GPU_TEXTURE_2D_ARRAY) ?
                                              VKImageViewArrayed::NOT_ARRAYED :
                                              VKImageViewArrayed::DONT_CARE;
  VkImageView view = vk_tex->image_view_get(arrayed_mode, VKImageViewFlags::DEFAULT).vk_handle();
  if (view == VK_NULL_HANDLE) {
    return -1;
  }

  GPUSamplerState samp_state = {
      GPU_SAMPLER_FILTERING_LINEAR | GPU_SAMPLER_FILTERING_MIPMAP |
          GPU_SAMPLER_FILTERING_ANISOTROPIC_4,
      repeat_sampler ? GPU_SAMPLER_EXTEND_MODE_REPEAT : GPU_SAMPLER_EXTEND_MODE_EXTEND,
      repeat_sampler ? GPU_SAMPLER_EXTEND_MODE_REPEAT : GPU_SAMPLER_EXTEND_MODE_EXTEND};
  VkSampler vk_samp = device.samplers().get(samp_state).vk_handle();

  std::scoped_lock lock(mutex_);
  frame_textures_.add(vk_tex);
  if (is_cutout) {
    cutout_textures_.add(vk_tex);
  }

  EntryKey key{view, vk_samp};
  auto it = slot_map_.find(key);
  if (it != slot_map_.end()) {
    return it->second;
  }

  int slot = -1;
  if (!free_slots_.is_empty()) {
    slot = free_slots_.pop_last();
  }
  else {
    if (next_slot_ >= MAX_BINDLESS_TEXTURES) {
      return -1;
    }
    slot = int(next_slot_++);
  }

  VkDescriptorImageInfo img_info = {};
  img_info.sampler = vk_samp;
  img_info.imageView = view;
  img_info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

  VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  write.dstSet = vk_set_;
  write.dstBinding = 0;
  write.dstArrayElement = uint32_t(slot);
  write.descriptorCount = 1;
  write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  write.pImageInfo = &img_info;

  device.functions.vkUpdateDescriptorSets(device.vk_handle(), 1, &write, 0, nullptr);
  slot_map_.emplace(key, slot);
  reverse_view_map_[view].append(key);
  return slot;
}

void VKBindlessTextureTable::unregister_texture(VKTexture *tex)
{
  if (tex == nullptr) {
    return;
  }
  std::scoped_lock lock(mutex_);
  frame_textures_.remove(tex);
  cutout_textures_.remove(tex);
}

void VKBindlessTextureTable::unregister_image_view(VkImageView view)
{
  if (view == VK_NULL_HANDLE) {
    return;
  }
  std::scoped_lock lock(mutex_);
  auto rev_it = reverse_view_map_.find(view);
  if (rev_it == reverse_view_map_.end()) {
    return;
  }
  for (const EntryKey &key : rev_it->second) {
    auto it = slot_map_.find(key);
    if (it != slot_map_.end()) {
      free_slots_.append(it->second);
      slot_map_.erase(it);
    }
  }
  reverse_view_map_.erase(rev_it);
}

void VKBindlessTextureTable::append_access_info(render_graph::VKResourceAccessInfo &access_info,
                                                const bool all_ray_query_textures)
{
  std::scoped_lock lock(mutex_);
  const VectorSet<VKTexture *> &src = all_ray_query_textures ? frame_textures_ : cutout_textures_;
  access_info.images.reserve(access_info.images.size() + src.size());
  for (VKTexture *t : src) {
    access_info.images.append({t->vk_image_handle(),
                               VK_ACCESS_SHADER_READ_BIT,
                               to_vk_image_aspect_flag_bits(t->device_format_get()),
                               {}});
  }
}

void VKBindlessTextureTable::register_pipeline_layout(VkPipelineLayout layout)
{
  if (layout == VK_NULL_HANDLE) {
    return;
  }
  std::scoped_lock lock(mutex_);
  const uint32_t count = bindless_layout_count_.load(std::memory_order_relaxed);
  for (uint32_t i = 0; i < count; i++) {
    if (bindless_layouts_[i].load(std::memory_order_relaxed) == layout) {
      return;
    }
  }
  for (uint32_t i = 0; i < count; i++) {
    if (bindless_layouts_[i].load(std::memory_order_relaxed) == VK_NULL_HANDLE) {
      bindless_layouts_[i].store(layout, std::memory_order_release);
      return;
    }
  }
  if (count < MAX_BINDLESS_LAYOUTS) {
    bindless_layouts_[count].store(layout, std::memory_order_release);
    bindless_layout_count_.store(count + 1, std::memory_order_release);
  }
}

void VKBindlessTextureTable::unregister_pipeline_layout(VkPipelineLayout layout)
{
  if (layout == VK_NULL_HANDLE) {
    return;
  }
  std::scoped_lock lock(mutex_);
  const uint32_t count = bindless_layout_count_.load(std::memory_order_relaxed);
  for (uint32_t i = 0; i < count; i++) {
    if (bindless_layouts_[i].load(std::memory_order_relaxed) == layout) {
      bindless_layouts_[i].store(VK_NULL_HANDLE, std::memory_order_release);
      return;
    }
  }
}

bool VKBindlessTextureTable::is_bindless_pipeline_layout(VkPipelineLayout layout) const
{
  if (!supported_ || layout == VK_NULL_HANDLE) {
    return false;
  }
  const uint32_t count = bindless_layout_count_.load(std::memory_order_acquire);
  for (uint32_t i = 0; i < count; i++) {
    if (bindless_layouts_[i].load(std::memory_order_relaxed) == layout) {
      return true;
    }
  }
  return false;
}

}  // namespace blender::gpu

bool GPU_bindless_textures_support()
{
  if (blender::GPU_backend_get_type() != blender::GPU_BACKEND_VULKAN) {
    return false;
  }
  return blender::gpu::VKBackend::get().device.bindless_table().is_supported();
}

void GPU_bindless_textures_begin_frame()
{
  if (blender::GPU_backend_get_type() != blender::GPU_BACKEND_VULKAN) {
    return;
  }
  blender::gpu::VKBackend::get().device.bindless_table().begin_frame();
}

int GPU_bindless_texture_register(blender::gpu::Texture *tex,
                                  bool repeat_sampler,
                                  bool is_cutout)
{
  if (blender::GPU_backend_get_type() != blender::GPU_BACKEND_VULKAN) {
    return -1;
  }
  blender::gpu::VKDevice &device = blender::gpu::VKBackend::get().device;
  return device.bindless_table().register_texture(device, tex, repeat_sampler, is_cutout);
}
