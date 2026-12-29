/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup gpu
 *
 * Header-only dynamic loader for NVIDIA NGX Vulkan Core (_nvngx.dll).
 * Loads only the needed Vulkan entry points without linking any static NGX .lib.
 */

#pragma once

#if defined(WITH_DLSS) && defined(_WIN32)

#  include <vulkan/vulkan.h>

#  define NVSDK_NGX_HEADER_ONLY
#  include <nvsdk_ngx_defs.h>
#  include <nvsdk_ngx_defs_dlssd.h>
/* Prefix header-only C loader symbols to avoid LNK2005 with Cycles' denoiser_dlss.cpp. */
#  define NGXCloseLibrary du_vk_NGXCloseLibrary
#  define NGXLoadLibrary du_vk_NGXLoadLibrary
#  define NGXGetLibrarySymbol du_vk_NGXGetLibrarySymbol
#  define NGXLoadCoreLibrary du_vk_NGXLoadCoreLibrary
#  include <nvsdk_ngx_loader.h>
#  undef NGXCloseLibrary
#  undef NGXLoadLibrary
#  undef NGXGetLibrarySymbol
#  undef NGXLoadCoreLibrary
#  include <nvsdk_ngx_params.h>
#  include <nvsdk_ngx_vk.h>

namespace blender::gpu::ngx_vk {

using PFN_Init_Ext2 = NVSDK_NGX_Result(NVSDK_CONV *)(unsigned long long InApplicationId,
                                                     const wchar_t *InApplicationDataPath,
                                                     VkInstance InInstance,
                                                     VkPhysicalDevice InPD,
                                                     VkDevice InDevice,
                                                     PFN_vkGetInstanceProcAddr InGIPA,
                                                     PFN_vkGetDeviceProcAddr InGDPA,
                                                     NVSDK_NGX_Version InSDKVersion,
                                                     const NVSDK_NGX_FeatureCommonInfo *InFeatureInfo);
using PFN_Shutdown = NVSDK_NGX_Result(NVSDK_CONV *)(void);
using PFN_Shutdown1 = NVSDK_NGX_Result(NVSDK_CONV *)(VkDevice InDevice,
                                                     unsigned int *OutNDevicesLeft);
using PFN_AllocateParameters = NVSDK_NGX_Result(NVSDK_CONV *)(NVSDK_NGX_Parameter **OutParameters);
using PFN_GetCapabilityParameters =
    NVSDK_NGX_Result(NVSDK_CONV *)(NVSDK_NGX_Parameter **OutParameters);
using PFN_DestroyParameters = NVSDK_NGX_Result(NVSDK_CONV *)(NVSDK_NGX_Parameter *InParameters);
using PFN_CreateFeature1 = NVSDK_NGX_Result(NVSDK_CONV *)(VkDevice InDevice,
                                                          VkCommandBuffer InCmdList,
                                                          NVSDK_NGX_Feature InFeatureID,
                                                          NVSDK_NGX_Parameter *InParameters,
                                                          NVSDK_NGX_Handle **OutHandle);
using PFN_ReleaseFeature = NVSDK_NGX_Result(NVSDK_CONV *)(NVSDK_NGX_Handle *InHandle);
using PFN_EvaluateFeature =
    NVSDK_NGX_Result(NVSDK_CONV *)(VkCommandBuffer InCmdList,
                                   const NVSDK_NGX_Handle *InFeatureHandle,
                                   const NVSDK_NGX_Parameter *InParameters,
                                   PFN_NVSDK_NGX_ProgressCallback InCallback);
using PFN_GetFeatureRequirements =
    NVSDK_NGX_Result(NVSDK_CONV *)(VkInstance Instance,
                                   VkPhysicalDevice PhysicalDevice,
                                   const NVSDK_NGX_FeatureDiscoveryInfo *FeatureDiscoveryInfo,
                                   NVSDK_NGX_FeatureRequirement *OutSupported);

struct Api {
  NGXLibHandle lib = nullptr;
  PFN_Init_Ext2 Init_Ext2 = nullptr;
  PFN_Shutdown Shutdown = nullptr;
  PFN_Shutdown1 Shutdown1 = nullptr;
  PFN_AllocateParameters AllocateParameters = nullptr;
  PFN_GetCapabilityParameters GetCapabilityParameters = nullptr;
  PFN_DestroyParameters DestroyParameters = nullptr;
  PFN_CreateFeature1 CreateFeature1 = nullptr;
  PFN_ReleaseFeature ReleaseFeature = nullptr;
  PFN_EvaluateFeature EvaluateFeature = nullptr;
  PFN_GetFeatureRequirements GetFeatureRequirements = nullptr;

  bool load(const NVSDK_NGX_LUID &luid)
  {
    if (lib != nullptr) {
      return is_loaded();
    }
    lib = du_vk_NGXLoadCoreLibrary(luid);
    if (lib == nullptr) {
      return false;
    }
    Init_Ext2 = reinterpret_cast<PFN_Init_Ext2>(
        du_vk_NGXGetLibrarySymbol(lib, "NVSDK_NGX_VULKAN_Init_Ext2"));
    Shutdown = reinterpret_cast<PFN_Shutdown>(
        du_vk_NGXGetLibrarySymbol(lib, "NVSDK_NGX_VULKAN_Shutdown"));
    Shutdown1 = reinterpret_cast<PFN_Shutdown1>(
        du_vk_NGXGetLibrarySymbol(lib, "NVSDK_NGX_VULKAN_Shutdown1"));
    AllocateParameters = reinterpret_cast<PFN_AllocateParameters>(
        du_vk_NGXGetLibrarySymbol(lib, "NVSDK_NGX_VULKAN_AllocateParameters"));
    GetCapabilityParameters = reinterpret_cast<PFN_GetCapabilityParameters>(
        du_vk_NGXGetLibrarySymbol(lib, "NVSDK_NGX_VULKAN_GetCapabilityParameters"));
    DestroyParameters = reinterpret_cast<PFN_DestroyParameters>(
        du_vk_NGXGetLibrarySymbol(lib, "NVSDK_NGX_VULKAN_DestroyParameters"));
    CreateFeature1 = reinterpret_cast<PFN_CreateFeature1>(
        du_vk_NGXGetLibrarySymbol(lib, "NVSDK_NGX_VULKAN_CreateFeature1"));
    ReleaseFeature = reinterpret_cast<PFN_ReleaseFeature>(
        du_vk_NGXGetLibrarySymbol(lib, "NVSDK_NGX_VULKAN_ReleaseFeature"));
    EvaluateFeature = reinterpret_cast<PFN_EvaluateFeature>(
        du_vk_NGXGetLibrarySymbol(lib, "NVSDK_NGX_VULKAN_EvaluateFeature"));
    GetFeatureRequirements = reinterpret_cast<PFN_GetFeatureRequirements>(
        du_vk_NGXGetLibrarySymbol(lib, "NVSDK_NGX_VULKAN_GetFeatureRequirements"));
    return is_loaded();
  }

  bool is_loaded() const
  {
    return Init_Ext2 && (Shutdown1 || Shutdown) && AllocateParameters && DestroyParameters &&
           CreateFeature1 && ReleaseFeature && EvaluateFeature;
  }

  void unload()
  {
    /* Deliberately keep _nvngx.dll loaded for the lifetime of the process (matching NVIDIA's
     * standalone NGX loader headers): calling FreeLibrary(_nvngx.dll) while detached NGX OTA
     * worker threads or CRT atexit callbacks are still live causes access violations on exit. */
  }
};

}  // namespace blender::gpu::ngx_vk

#endif  // defined(WITH_DLSS) && defined(_WIN32)
