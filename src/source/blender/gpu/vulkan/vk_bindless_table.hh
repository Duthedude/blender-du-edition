/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup gpu
 */

#pragma once

#include <atomic>
#include <mutex>
#include <unordered_map>

#include "BLI_vector_set.hh"
#include "render_graph/vk_resource_access_info.hh"
#include "vk_common.hh"

namespace blender::gpu {

class Texture;
class VKDevice;
class VKTexture;

class VKBindlessTextureTable {
 public:
  static constexpr uint32_t MAX_BINDLESS_TEXTURES = 8192;
  static constexpr uint32_t MAX_BINDLESS_LAYOUTS = 16384;

 private:
  bool supported_ = false;
  VkDescriptorSetLayout vk_layout_ = VK_NULL_HANDLE;
  VkDescriptorPool vk_pool_ = VK_NULL_HANDLE;
  VkDescriptorSet vk_set_ = VK_NULL_HANDLE;

  /* Lock-free registry of VkPipelineLayout handles that include set=1 bindless table. */
  std::atomic<uint32_t> bindless_layout_count_{0};
  std::atomic<VkPipelineLayout> bindless_layouts_[MAX_BINDLESS_LAYOUTS] = {};

  struct EntryKey {
    VkImageView view = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    bool operator==(const EntryKey &o) const
    {
      return view == o.view && sampler == o.sampler;
    }
  };
  struct EntryKeyHash {
    size_t operator()(const EntryKey &k) const
    {
      return std::hash<uint64_t>()(uint64_t(k.view)) ^
             (std::hash<uint64_t>()(uint64_t(k.sampler)) << 1);
    }
  };

  std::mutex mutex_;
  std::unordered_map<EntryKey, int, EntryKeyHash> slot_map_;
  std::unordered_map<VkImageView, Vector<EntryKey>> reverse_view_map_;
  Vector<int> free_slots_;
  VectorSet<VKTexture *> frame_textures_;
  VectorSet<VKTexture *> cutout_textures_;
  uint32_t next_slot_ = 0;

 public:
  void init(VKDevice &device);
  void deinit(VKDevice &device);

  void begin_frame();
  int register_texture(VKDevice &device,
                       gpu::Texture *tex,
                       bool repeat_sampler,
                       bool is_cutout = false);
  void unregister_texture(VKTexture *tex);
  void unregister_image_view(VkImageView view);
  void append_access_info(render_graph::VKResourceAccessInfo &access_info,
                          bool all_ray_query_textures);

  void register_pipeline_layout(VkPipelineLayout layout);
  void unregister_pipeline_layout(VkPipelineLayout layout);
  bool is_bindless_pipeline_layout(VkPipelineLayout layout) const;

  bool is_supported() const
  {
    return supported_;
  }
  VkDescriptorSetLayout vk_descriptor_set_layout_get() const
  {
    return vk_layout_;
  }
  VkDescriptorSet vk_descriptor_set_get() const
  {
    return vk_set_;
  }
};

}  // namespace blender::gpu
