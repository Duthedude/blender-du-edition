/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "vk_dlss_rr.hh"

#if defined(WITH_DLSS) && defined(_WIN32)

#  include <cstring>
#  include <memory>
#  include <mutex>
#  include <string>

#  include "BKE_appdir.hh"
#  include "BLI_path_utils.hh"
#  include "BLI_string_utf8.hh"

#  include "vk_backend.hh"
#  include "vk_context.hh"
#  include "vk_device.hh"
#  include "vk_ngx_loader.hh"
#  include "vk_texture.hh"

#  include "render_graph/nodes/vk_dlss_rr_node.hh"

namespace blender::gpu {

namespace {

/* Official Blender NGX Application ID (matches Cycles denoiser_dlss.cpp). */
constexpr unsigned long long kBlenderNgxAppId = 100334311ULL;

struct NgxEvalPayload {
  NVSDK_NGX_Resource_VK color_in{};
  NVSDK_NGX_Resource_VK color_out{};
  NVSDK_NGX_Resource_VK diff_albedo{};
  NVSDK_NGX_Resource_VK spec_albedo{};
  NVSDK_NGX_Resource_VK normal_rough{};
  NVSDK_NGX_Resource_VK lin_depth{};
  NVSDK_NGX_Resource_VK motion_vec{};
  NVSDK_NGX_Resource_VK spec_hit_dist{};
  bool has_spec_hit_dist = false;
  uint32_t render_width = 0;
  uint32_t render_height = 0;
  uint32_t out_width = 0;
  uint32_t out_height = 0;
  float jitter_x = 0.0f;
  float jitter_y = 0.0f;
  float mv_scale_x = 1.0f;
  float mv_scale_y = 1.0f;
  float frame_delta_ms = 16.67f;
  int preset = int(GPUDLSSRRPreset::AUTO);
  int quality = int(GPUDLSSRRQuality::DLAA);
  bool reset_history = false;
  bool invert_y = true;
};

static std::wstring utf8_to_wide(const char *str)
{
  if (str == nullptr || str[0] == '\0') {
    return L".";
  }
  const int len = MultiByteToWideChar(CP_UTF8, 0, str, -1, nullptr, 0);
  if (len <= 1) {
    return L".";
  }
  std::wstring out(size_t(len - 1), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, str, -1, out.data(), len);
  return out;
}

static void fill_ngx_resource(VKTexture *tex,
                              bool read_write,
                              NVSDK_NGX_Resource_VK &out)
{
  std::memset(&out, 0, sizeof(out));
  const VKImageViewFlags flags = read_write ? VKImageViewFlags::FOR_STORAGE_IMAGE :
                                              VKImageViewFlags::DEFAULT;
  const VKImageView &view = tex->image_view_get(VKImageViewArrayed::DONT_CARE, flags);
  out.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW;
  out.ReadWrite = read_write;
  out.Resource.ImageViewInfo.Image = tex->vk_image_handle();
  out.Resource.ImageViewInfo.ImageView = view.vk_handle();
  out.Resource.ImageViewInfo.SubresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  out.Resource.ImageViewInfo.Format = to_vk_format(tex->device_format_get());
  out.Resource.ImageViewInfo.Width = uint32_t(tex->width_get());
  out.Resource.ImageViewInfo.Height = uint32_t(tex->height_get());
}

class VKDLSSRayReconstructionState {
 public:
  std::mutex mutex;
  ngx_vk::Api api;
  VkDevice vk_device = VK_NULL_HANDLE;
  bool init_attempted = false;
  bool initialized = false;
  bool supported = false;
  std::string status = "Not initialized";

  NVSDK_NGX_Handle *handle = nullptr;
  NVSDK_NGX_Parameter *params = nullptr;
  uint32_t feat_render_width = 0;
  uint32_t feat_render_height = 0;
  uint32_t feat_out_width = 0;
  uint32_t feat_out_height = 0;
  int feat_preset = -1;
  int feat_quality = -1;

  bool ensure_init(VKDevice &device)
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (init_attempted) {
      return initialized && supported && (vk_device == device.vk_handle());
    }
    init_attempted = true;
    vk_device = device.vk_handle();

    if (device.device_type() != GPU_DEVICE_NVIDIA) {
      status = "Unavailable (requires NVIDIA RTX GPU)";
      return false;
    }

    const VkPhysicalDeviceIDProperties &id_props = device.physical_device_id_properties_get();
    NVSDK_NGX_LUID luid = {};
    if (id_props.deviceLUIDValid) {
      std::memcpy(&luid, id_props.deviceLUID, sizeof(luid));
    }
    if (!api.load(luid)) {
      status = "Unavailable (_nvngx.dll not found)";
      return false;
    }

    BKE_appdir_folder_id_create(BLENDER_USER_DATAFILES, "ngx");
    const std::optional<std::string> ngx_dir = BKE_appdir_folder_id(BLENDER_USER_DATAFILES, "ngx");
    const std::wstring app_data_w = ngx_dir.has_value() ? utf8_to_wide(ngx_dir->c_str()) : L".";

    char exe_dir[FILE_MAX] = {};
    BLI_path_split_dir_part(BKE_appdir_program_path(), exe_dir, sizeof(exe_dir));
    const std::wstring exe_dir_w = utf8_to_wide(exe_dir);
    const wchar_t *search_paths[] = {exe_dir_w.c_str()};

    NVSDK_NGX_FeatureCommonInfo common_info = {};
    common_info.PathListInfo.Path = search_paths;
    common_info.PathListInfo.Length = 1;
    common_info.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_OFF;

    if (api.GetFeatureRequirements != nullptr) {
      NVSDK_NGX_FeatureDiscoveryInfo disc = {};
      disc.SDKVersion = NVSDK_NGX_Version_API;
      disc.FeatureID = NVSDK_NGX_Feature_RayReconstruction;
      disc.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Application_Id;
      disc.Identifier.v.ApplicationId = kBlenderNgxAppId;
      disc.ApplicationDataPath = app_data_w.c_str();
      disc.FeatureInfo = &common_info;
      NVSDK_NGX_FeatureRequirement req = {};
      const NVSDK_NGX_Result req_res = api.GetFeatureRequirements(
          device.instance_get(), device.physical_device_get(), &disc, &req);
      if (NVSDK_NGX_FAILED(req_res) ||
          req.FeatureSupported != NVSDK_NGX_FeatureSupportResult_Supported)
      {
        status = "Unavailable (DLSS-RR unsupported by driver/GPU)";
        return false;
      }
    }

    const NVSDK_NGX_Result init_res = api.Init_Ext2(kBlenderNgxAppId,
                                                    app_data_w.c_str(),
                                                    device.instance_get(),
                                                    device.physical_device_get(),
                                                    device.vk_handle(),
                                                    volk::vkGetInstanceProcAddr,
                                                    volk::vkGetDeviceProcAddr,
                                                    NVSDK_NGX_Version_API,
                                                    &common_info);
    if (NVSDK_NGX_FAILED(init_res)) {
      status = "Unavailable (NGX Vulkan Init failed)";
      return false;
    }

    if (NVSDK_NGX_FAILED(api.AllocateParameters(&params)) || params == nullptr) {
      unsigned int n_devices_left = 0;
      if (api.Shutdown1 != nullptr) {
        api.Shutdown1(device.vk_handle(), &n_devices_left);
      }
      else if (api.Shutdown != nullptr) {
        api.Shutdown();
      }
      status = "Unavailable (NGX AllocateParameters failed)";
      return false;
    }

    initialized = true;
    supported = true;
    status = "NVIDIA DLSS-RR Ready";
    return true;
  }

  void ensure_feature_on_cmd(VkCommandBuffer cmd_buf,
                             uint32_t render_w,
                             uint32_t render_h,
                             uint32_t out_w,
                             uint32_t out_h,
                             int quality,
                             int preset)
  {
    if (handle != nullptr && feat_render_width == render_w && feat_render_height == render_h &&
        feat_out_width == out_w && feat_out_height == out_h && feat_quality == quality &&
        feat_preset == preset)
    {
      return;
    }
    if (handle != nullptr) {
      api.ReleaseFeature(handle);
      handle = nullptr;
    }
    if (render_w < 32 || render_h < 32 || out_w < 32 || out_h < 32) {
      return;
    }

    NVSDK_NGX_PerfQuality_Value perf_quality = NVSDK_NGX_PerfQuality_Value_DLAA;
    const char *preset_hint_key = NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_DLAA;
    switch (GPUDLSSRRQuality(quality)) {
      case GPUDLSSRRQuality::QUALITY:
        perf_quality = NVSDK_NGX_PerfQuality_Value_MaxQuality;
        preset_hint_key = NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_Quality;
        break;
      case GPUDLSSRRQuality::BALANCED:
        perf_quality = NVSDK_NGX_PerfQuality_Value_Balanced;
        preset_hint_key = NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_Balanced;
        break;
      case GPUDLSSRRQuality::PERFORMANCE:
        perf_quality = NVSDK_NGX_PerfQuality_Value_MaxPerf;
        preset_hint_key = NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_Performance;
        break;
      case GPUDLSSRRQuality::ULTRA_PERFORMANCE:
        perf_quality = NVSDK_NGX_PerfQuality_Value_UltraPerformance;
        preset_hint_key =
            NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_UltraPerformance;
        break;
      case GPUDLSSRRQuality::DLAA:
      default:
        perf_quality = NVSDK_NGX_PerfQuality_Value_DLAA;
        preset_hint_key = NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_DLAA;
        break;
    }

    params->Set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
    params->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
    params->Set(NVSDK_NGX_Parameter_Width, static_cast<unsigned int>(render_w));
    params->Set(NVSDK_NGX_Parameter_Height, static_cast<unsigned int>(render_h));
    params->Set(NVSDK_NGX_Parameter_OutWidth, static_cast<unsigned int>(out_w));
    params->Set(NVSDK_NGX_Parameter_OutHeight, static_cast<unsigned int>(out_h));
    params->Set(NVSDK_NGX_Parameter_PerfQualityValue, static_cast<int>(perf_quality));
    params->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags,
                static_cast<int>(NVSDK_NGX_DLSS_Feature_Flags_IsHDR |
                                 NVSDK_NGX_DLSS_Feature_Flags_MVLowRes));
    params->Set(NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects, 0);
    params->Set(NVSDK_NGX_Parameter_DLSS_Denoise_Mode,
                static_cast<int>(NVSDK_NGX_DLSS_Denoise_Mode_DLUnified));
    params->Set(NVSDK_NGX_Parameter_DLSS_Roughness_Mode,
                static_cast<unsigned int>(NVSDK_NGX_DLSS_Roughness_Mode_Packed));
    params->Set(NVSDK_NGX_Parameter_Use_HW_Depth,
                static_cast<unsigned int>(NVSDK_NGX_DLSS_Depth_Type_Linear));
    params->Set(NVSDK_NGX_Parameter_FreeMemOnReleaseFeature, 1);

    uint32_t ngx_preset = NVSDK_NGX_RayReconstruction_Hint_Render_Preset_Default;
    if (preset == int(GPUDLSSRRPreset::TRANSFORMER_E)) {
      ngx_preset = NVSDK_NGX_RayReconstruction_Hint_Render_Preset_E;
    }
    else if (preset == int(GPUDLSSRRPreset::CNN_D)) {
      ngx_preset = NVSDK_NGX_RayReconstruction_Hint_Render_Preset_D;
    }
    else if (preset == int(GPUDLSSRRPreset::RR2_F)) {
      ngx_preset = NVSDK_NGX_RayReconstruction_Hint_Render_Preset_F;
    }
    params->Set(preset_hint_key, static_cast<unsigned int>(ngx_preset));

    const NVSDK_NGX_Result res = api.CreateFeature1(
        vk_device, cmd_buf, NVSDK_NGX_Feature_RayReconstruction, params, &handle);
    if (NVSDK_NGX_FAILED(res)) {
      handle = nullptr;
      status = "Error: DLSS-RR CreateFeature failed";
      return;
    }
    feat_render_width = render_w;
    feat_render_height = render_h;
    feat_out_width = out_w;
    feat_out_height = out_h;
    feat_quality = quality;
    feat_preset = preset;
    status = "NVIDIA DLSS-RR Active";
  }

  void shutdown(VKDevice *device)
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (initialized && (device == nullptr || vk_device == device->vk_handle())) {
      if (device != nullptr && device->vk_handle() != VK_NULL_HANDLE) {
        device->wait_queue_idle();
      }
      if (handle != nullptr) {
        api.ReleaseFeature(handle);
        handle = nullptr;
      }
      if (params != nullptr) {
        api.DestroyParameters(params);
        params = nullptr;
      }
      unsigned int n_devices_left = 0;
      if (api.Shutdown1 != nullptr) {
        const NVSDK_NGX_Result res = api.Shutdown1(vk_device, &n_devices_left);
        if (NVSDK_NGX_SUCCEED(res) && n_devices_left == 0) {
          api.Shutdown1(VK_NULL_HANDLE, &n_devices_left);
        }
      }
      else if (api.Shutdown != nullptr) {
        api.Shutdown();
      }
    }
    api.unload();
    vk_device = VK_NULL_HANDLE;
    initialized = false;
    supported = false;
    init_attempted = false;
    feat_render_width = 0;
    feat_render_height = 0;
    feat_out_width = 0;
    feat_out_height = 0;
    feat_quality = -1;
    feat_preset = -1;
    status = "Not initialized";
  }
};

/* Intentional leak-on-exit singleton so CRT atexit destructors never race with _nvngx.dll. */
static VKDLSSRayReconstructionState &dlss_rr_state()
{
  static VKDLSSRayReconstructionState *s = new VKDLSSRayReconstructionState();
  return *s;
}

static void dlss_rr_eval_callback(VkCommandBuffer cmd_buf, void *user_data)
{
  std::unique_ptr<NgxEvalPayload> payload(static_cast<NgxEvalPayload *>(user_data));
  VKDLSSRayReconstructionState &st = dlss_rr_state();
  if (!payload || !st.initialized || !st.params) {
    return;
  }

  std::lock_guard<std::mutex> lock(st.mutex);
  st.ensure_feature_on_cmd(cmd_buf,
                           payload->render_width,
                           payload->render_height,
                           payload->out_width,
                           payload->out_height,
                           payload->quality,
                           payload->preset);
  if (st.handle == nullptr) {
    return;
  }

  NVSDK_NGX_Parameter *p = st.params;
  p->Set(NVSDK_NGX_Parameter_Color, static_cast<void *>(&payload->color_in));
  p->Set(NVSDK_NGX_Parameter_Output, static_cast<void *>(&payload->color_out));
  p->Set(NVSDK_NGX_Parameter_DiffuseAlbedo, static_cast<void *>(&payload->diff_albedo));
  p->Set(NVSDK_NGX_Parameter_SpecularAlbedo, static_cast<void *>(&payload->spec_albedo));
  p->Set(NVSDK_NGX_Parameter_GBuffer_Normals, static_cast<void *>(&payload->normal_rough));
  p->Set(NVSDK_NGX_Parameter_GBuffer_Roughness, static_cast<void *>(&payload->normal_rough));
  p->Set(NVSDK_NGX_Parameter_Depth, static_cast<void *>(&payload->lin_depth));
  p->Set(NVSDK_NGX_Parameter_MotionVectors, static_cast<void *>(&payload->motion_vec));
  p->Set(NVSDK_NGX_Parameter_DLSSD_SpecularHitDistance,
         payload->has_spec_hit_dist ? static_cast<void *>(&payload->spec_hit_dist) : nullptr);

  p->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, payload->jitter_x);
  p->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, payload->jitter_y);
  p->Set(NVSDK_NGX_Parameter_MV_Scale_X, payload->mv_scale_x);
  p->Set(NVSDK_NGX_Parameter_MV_Scale_Y, payload->mv_scale_y);
  p->Set(NVSDK_NGX_Parameter_Reset, payload->reset_history ? 1 : 0);
  p->Set(NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, payload->frame_delta_ms);
  p->Set(NVSDK_NGX_Parameter_DLSS_Indicator_Invert_X_Axis, 0);
  p->Set(NVSDK_NGX_Parameter_DLSS_Indicator_Invert_Y_Axis, payload->invert_y ? 1 : 0);
  p->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, 1.0f);
  p->Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, 1.0f);

  p->Set(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, 0u);
  p->Set(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y, 0u);
  p->Set(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X, 0u);
  p->Set(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y, 0u);
  p->Set(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X, 0u);
  p->Set(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y, 0u);
  p->Set(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X, 0u);
  p->Set(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_Y, 0u);
  p->Set(NVSDK_NGX_Parameter_DLSS_Input_DiffuseAlbedo_Subrect_Base_X, 0u);
  p->Set(NVSDK_NGX_Parameter_DLSS_Input_DiffuseAlbedo_Subrect_Base_Y, 0u);
  p->Set(NVSDK_NGX_Parameter_DLSS_Input_SpecularAlbedo_Subrect_Base_X, 0u);
  p->Set(NVSDK_NGX_Parameter_DLSS_Input_SpecularAlbedo_Subrect_Base_Y, 0u);
  p->Set(NVSDK_NGX_Parameter_DLSS_Input_Normals_Subrect_Base_X, 0u);
  p->Set(NVSDK_NGX_Parameter_DLSS_Input_Normals_Subrect_Base_Y, 0u);
  p->Set(NVSDK_NGX_Parameter_DLSS_Input_Roughness_Subrect_Base_X, 0u);
  p->Set(NVSDK_NGX_Parameter_DLSS_Input_Roughness_Subrect_Base_Y, 0u);
  p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width,
         static_cast<unsigned int>(payload->render_width));
  p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height,
         static_cast<unsigned int>(payload->render_height));

  const NVSDK_NGX_Result res = st.api.EvaluateFeature(cmd_buf, st.handle, p, nullptr);
  if (NVSDK_NGX_FAILED(res)) {
    st.status = "Error: DLSS-RR EvaluateFeature failed";
  }
}

}  // namespace

bool vk_dlss_rr_is_supported()
{
  VKDevice &device = VKBackend::get().device;
  if (!device.is_initialized()) {
    return false;
  }
  return dlss_rr_state().ensure_init(device);
}

const char *vk_dlss_rr_status_string()
{
  return dlss_rr_state().status.c_str();
}

bool vk_dlss_rr_evaluate(const GPUDLSSRREvalDesc &desc)
{
  if (!desc.color_in || !desc.color_out || !desc.diffuse_albedo || !desc.specular_albedo ||
      !desc.normal_roughness || !desc.linear_depth || !desc.motion_vectors)
  {
    return false;
  }
  if (desc.render_extent.x < 32 || desc.render_extent.y < 32 || desc.output_extent.x < 32 ||
      desc.output_extent.y < 32)
  {
    return false;
  }

  VKDevice &device = VKBackend::get().device;
  VKDLSSRayReconstructionState &st = dlss_rr_state();
  if (!device.is_initialized() || !st.ensure_init(device)) {
    return false;
  }

  VKContext *context = VKContext::get();
  if (context == nullptr) {
    return false;
  }

  VKTexture *t_color_in = unwrap(desc.color_in);
  VKTexture *t_color_out = unwrap(desc.color_out);
  VKTexture *t_diff = unwrap(desc.diffuse_albedo);
  VKTexture *t_spec = unwrap(desc.specular_albedo);
  VKTexture *t_nr = unwrap(desc.normal_roughness);
  VKTexture *t_depth = unwrap(desc.linear_depth);
  VKTexture *t_mv = unwrap(desc.motion_vectors);
  VKTexture *t_hd = desc.spec_hit_dist ? unwrap(desc.spec_hit_dist) : nullptr;

  auto payload = std::make_unique<NgxEvalPayload>();
  fill_ngx_resource(t_color_in, false, payload->color_in);
  fill_ngx_resource(t_color_out, true, payload->color_out);
  fill_ngx_resource(t_diff, false, payload->diff_albedo);
  fill_ngx_resource(t_spec, false, payload->spec_albedo);
  fill_ngx_resource(t_nr, false, payload->normal_rough);
  fill_ngx_resource(t_depth, false, payload->lin_depth);
  fill_ngx_resource(t_mv, false, payload->motion_vec);
  if (t_hd != nullptr) {
    fill_ngx_resource(t_hd, false, payload->spec_hit_dist);
    payload->has_spec_hit_dist = true;
  }

  payload->render_width = uint32_t(desc.render_extent.x);
  payload->render_height = uint32_t(desc.render_extent.y);
  payload->out_width = uint32_t(desc.output_extent.x);
  payload->out_height = uint32_t(desc.output_extent.y);
  payload->jitter_x = desc.jitter_px.x;
  payload->jitter_y = desc.jitter_px.y;
  payload->mv_scale_x = (desc.mv_scale.x == 0.0f) ? 1.0f : desc.mv_scale.x;
  payload->mv_scale_y = (desc.mv_scale.y == 0.0f) ? 1.0f : desc.mv_scale.y;
  payload->frame_delta_ms = (desc.frame_delta_ms > 0.0f) ? desc.frame_delta_ms : 16.67f;
  payload->preset = int(desc.preset);
  payload->quality = int(desc.quality);
  payload->reset_history = desc.reset_history;
  payload->invert_y = desc.invert_y;

  render_graph::VKDLSSRRCreateInfo ci = {};
  ci.node_data.eval_fn = dlss_rr_eval_callback;
  ci.node_data.eval_ctx = payload.release();
  ci.src_images.append({t_color_in->resource_handle(), t_color_in->vk_image_handle()});
  ci.src_images.append({t_diff->resource_handle(), t_diff->vk_image_handle()});
  ci.src_images.append({t_spec->resource_handle(), t_spec->vk_image_handle()});
  ci.src_images.append({t_nr->resource_handle(), t_nr->vk_image_handle()});
  ci.src_images.append({t_depth->resource_handle(), t_depth->vk_image_handle()});
  ci.src_images.append({t_mv->resource_handle(), t_mv->vk_image_handle()});
  if (t_hd != nullptr) {
    ci.src_images.append({t_hd->resource_handle(), t_hd->vk_image_handle()});
  }
  ci.dst_image = {t_color_out->resource_handle(), t_color_out->vk_image_handle()};

  /* Wait for idle before recreating feature on resize/quality/preset change. */
  {
    std::lock_guard<std::mutex> lock(st.mutex);
    if (st.handle != nullptr &&
        (st.feat_render_width != uint32_t(desc.render_extent.x) ||
         st.feat_render_height != uint32_t(desc.render_extent.y) ||
         st.feat_out_width != uint32_t(desc.output_extent.x) ||
         st.feat_out_height != uint32_t(desc.output_extent.y) ||
         st.feat_quality != int(desc.quality) || st.feat_preset != int(desc.preset)))
    {
      context->flush_render_graph(RenderGraphFlushFlags::SUBMIT |
                                  RenderGraphFlushFlags::RENEW_RENDER_GRAPH);
      device.wait_queue_idle();
    }
  }

  context->render_graph().add_node(ci);
  return true;
}

void vk_dlss_rr_release_feature()
{
  VKDLSSRayReconstructionState &st = dlss_rr_state();
  std::lock_guard<std::mutex> lock(st.mutex);
  if (st.initialized && st.handle != nullptr) {
    if (VKContext *context = VKContext::get()) {
      context->flush_render_graph(RenderGraphFlushFlags::SUBMIT |
                                  RenderGraphFlushFlags::RENEW_RENDER_GRAPH);
    }
    VKDevice &device = VKBackend::get().device;
    device.wait_queue_idle();
    st.api.ReleaseFeature(st.handle);
    st.handle = nullptr;
    st.feat_render_width = 0;
    st.feat_render_height = 0;
    st.feat_out_width = 0;
    st.feat_out_height = 0;
    st.feat_quality = -1;
    st.feat_preset = -1;
    st.status = "NVIDIA DLSS-RR Ready";
  }
}

void vk_dlss_rr_shutdown(VKDevice *device)
{
  dlss_rr_state().shutdown(device);
}

}  // namespace blender::gpu

#else

namespace blender::gpu {

bool vk_dlss_rr_is_supported()
{
  return false;
}

const char *vk_dlss_rr_status_string()
{
  return "Unavailable (built without WITH_DLSS)";
}

bool vk_dlss_rr_evaluate(const GPUDLSSRREvalDesc & /*desc*/)
{
  return false;
}

void vk_dlss_rr_release_feature() {}

void vk_dlss_rr_shutdown(VKDevice * /*device*/) {}

}  // namespace blender::gpu

#endif  // defined(WITH_DLSS) && defined(_WIN32)
