/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup gpu
 *
 * Asynchronous VKRenderGraph node for NVIDIA DLSS Ray Reconstruction (DLSS-D).
 * Payload is stored inside VKRenderGraphStorage so sizeof(VKRenderGraphNode) stays <= 104 bytes.
 */

#pragma once

#include "render_graph/vk_resource_access_info.hh"
#include "vk_node_info.hh"

namespace blender::gpu::render_graph {

struct VKDLSSRRNodeData {
  void (*eval_fn)(VkCommandBuffer, void *) = nullptr;
  void *eval_ctx = nullptr;
  void (*free_ctx_fn)(void *) = nullptr;
};

struct VKDLSSRRCreateInfo {
  VKDLSSRRNodeData node_data;
  Vector<VKResourceWithHandle<VkImage>> src_images;
  VKResourceWithHandle<VkImage> dst_image;
};

class VKDLSSRRNode : public VKNodeInfo<VKNodeType::DLSS_RR,
                                       VKDLSSRRCreateInfo,
                                       VKDLSSRRNodeData,
                                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                       VKResourceType::IMAGE> {
 public:
  template<typename Node, typename Storage>
  static void set_node_data(Node &node, Storage &storage, const CreateInfo &create_info)
  {
    node.storage_index = storage.dlss_rr.append_and_get_index(create_info.node_data);
  }

  void build_links(VKResourceStateTracker &resources,
                   VKRenderGraphLinks &links,
                   const CreateInfo &create_info) override
  {
    VKSubImageRange full_subimage = {};
    for (const VKResourceWithHandle<VkImage> &img : create_info.src_images) {
      if (img.vk_handle == VK_NULL_HANDLE) {
        continue;
      }
      ResourceWithStamp src_img = resources.get_image(img);
      links.images.append({{src_img, VK_ACCESS_SHADER_READ_BIT},
                           VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_IMAGE_ASPECT_COLOR_BIT,
                           full_subimage});
    }

    ResourceWithStamp dst_img = resources.get_image_and_increase_stamp(create_info.dst_image);
    links.images.append({{dst_img, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT},
                         VK_IMAGE_LAYOUT_GENERAL,
                         VK_IMAGE_ASPECT_COLOR_BIT,
                         full_subimage});
  }

  void build_commands(VKCommandBufferInterface &command_buffer,
                      Data &data,
                      Span<uint8_t> /*storage_push_constants*/,
                      VKBoundPipelines &r_bound_pipelines) override
  {
    if (data.eval_fn != nullptr) {
      command_buffer.execute_custom_callback(data.eval_fn, data.eval_ctx);
      /* NGX mutates command-buffer pipeline, descriptor set, and dynamic state internally. */
      r_bound_pipelines.reset();
      VkMemoryBarrier mem_barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      mem_barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      mem_barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
      command_buffer.pipeline_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                      VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                      0,
                                      1,
                                      &mem_barrier,
                                      0,
                                      nullptr,
                                      0,
                                      nullptr);
    }
  }

  void free_data(Data &data)
  {
    if (data.eval_ctx != nullptr && data.free_ctx_fn != nullptr) {
      data.free_ctx_fn(data.eval_ctx);
    }
    data.eval_ctx = nullptr;
    data.free_ctx_fn = nullptr;
  }
};

}  // namespace blender::gpu::render_graph
