/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "GPU_dlss_rr.hh"

namespace blender::gpu {

class VKDevice;

bool vk_dlss_rr_is_supported();
const char *vk_dlss_rr_status_string();
bool vk_dlss_rr_evaluate(const GPUDLSSRREvalDesc &desc);
void vk_dlss_rr_release_feature();
void vk_dlss_rr_shutdown(VKDevice *device);

}  // namespace blender::gpu
