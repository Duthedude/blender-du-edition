/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "GPU_context.hh"
#include "GPU_dlss_rr.hh"

#ifdef WITH_VULKAN_BACKEND
#  include "vulkan/vk_dlss_rr.hh"
#endif

namespace blender::gpu {

bool GPU_dlss_rr_is_supported()
{
#if defined(WITH_VULKAN_BACKEND) && defined(WITH_DLSS)
  if (GPU_backend_get_type() == GPU_BACKEND_VULKAN) {
    return vk_dlss_rr_is_supported();
  }
#endif
  return false;
}

const char *GPU_dlss_rr_status_string()
{
#if defined(WITH_VULKAN_BACKEND) && defined(WITH_DLSS)
  if (GPU_backend_get_type() == GPU_BACKEND_VULKAN) {
    return vk_dlss_rr_status_string();
  }
#endif
  return "Unavailable (requires Vulkan + DLSS SDK)";
}

bool GPU_dlss_rr_evaluate(const GPUDLSSRREvalDesc &desc)
{
#if defined(WITH_VULKAN_BACKEND) && defined(WITH_DLSS)
  if (GPU_backend_get_type() == GPU_BACKEND_VULKAN) {
    return vk_dlss_rr_evaluate(desc);
  }
#else
  UNUSED_VARS(desc);
#endif
  return false;
}

void GPU_dlss_rr_release_feature()
{
#if defined(WITH_VULKAN_BACKEND) && defined(WITH_DLSS)
  if (GPU_backend_get_type() == GPU_BACKEND_VULKAN) {
    vk_dlss_rr_release_feature();
  }
#endif
}

}  // namespace blender::gpu
