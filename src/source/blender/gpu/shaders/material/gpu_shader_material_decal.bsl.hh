/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "gpu_shader_material_interface.bsl.hh"

/* Pass-through stubs kept for GPU node codegen symbol compatibility; EEVEE now evaluates decals in
 * a dedicated deferred screen-space pass (eevee_deferred_decal.bsl.hh). */

[[node]]
void node_decal_evaluate(float4 base_color_in,
                         float metallic_in,
                         float roughness_in,
                         float alpha_in,
                         float3 normal_in,
                         float4 emission_color_in,
                         float emission_strength_in,
                         float /*slot_index_f*/,
                         sampler2D /*base_map*/,
                         sampler2D /*alpha_map*/,
                         sampler2D /*normal_map*/,
                         sampler2D /*height_map*/,
                         sampler2D /*mask_map*/,
                         sampler2D /*emissive_map*/,
                         [[resource_table]] KernelGlobals & /*kg*/,
                         const ShadingData & /*sd*/,
                         float4 &base_color_out,
                         float &metallic_out,
                         float &roughness_out,
                         float &alpha_out,
                         float3 &normal_out,
                         float4 &emission_color_out,
                         float &emission_strength_out)
{
  base_color_out = base_color_in;
  metallic_out = metallic_in;
  roughness_out = roughness_in;
  alpha_out = alpha_in;
  normal_out = normal_in;
  emission_color_out = emission_color_in;
  emission_strength_out = emission_strength_in;
}

[[node]]
void node_decal_evaluate_notex(float4 base_color_in,
                               float metallic_in,
                               float roughness_in,
                               float alpha_in,
                               float3 normal_in,
                               float4 emission_color_in,
                               float emission_strength_in,
                               float /*slot_index_f*/,
                               [[resource_table]] KernelGlobals & /*kg*/,
                               const ShadingData & /*sd*/,
                               float4 &base_color_out,
                               float &metallic_out,
                               float &roughness_out,
                               float &alpha_out,
                               float3 &normal_out,
                               float4 &emission_color_out,
                               float &emission_strength_out)
{
  base_color_out = base_color_in;
  metallic_out = metallic_in;
  roughness_out = roughness_in;
  alpha_out = alpha_in;
  normal_out = normal_in;
  emission_color_out = emission_color_in;
  emission_strength_out = emission_strength_in;
}

[[node]]
void node_decal_cutout_eval(float4 base_color_in,
                            float metallic_in,
                            float roughness_in,
                            float alpha_in,
                            float3 normal_in,
                            float4 emission_color_in,
                            float emission_strength_in,
                            float slot_index_f,
                            sampler2D alpha_map,
                            [[resource_table]] KernelGlobals &kg,
                            const ShadingData &sd,
                            float4 &base_color_out,
                            float &metallic_out,
                            float &roughness_out,
                            float &alpha_out,
                            float3 &normal_out,
                            float4 &emission_color_out,
                            float &emission_strength_out)
{
  base_color_out = base_color_in;
  metallic_out = metallic_in;
  roughness_out = roughness_in;
  alpha_out = decal_cutout_test(kg, sd, slot_index_f, alpha_map, alpha_in);
  normal_out = normal_in;
  emission_color_out = emission_color_in;
  emission_strength_out = emission_strength_in;
}

[[node]]
void node_decal_cutout_eval_notex(float4 base_color_in,
                                  float metallic_in,
                                  float roughness_in,
                                  float alpha_in,
                                  float3 normal_in,
                                  float4 emission_color_in,
                                  float emission_strength_in,
                                  float slot_index_f,
                                  [[resource_table]] KernelGlobals &kg,
                                  const ShadingData &sd,
                                  float4 &base_color_out,
                                  float &metallic_out,
                                  float &roughness_out,
                                  float &alpha_out,
                                  float3 &normal_out,
                                  float4 &emission_color_out,
                                  float &emission_strength_out)
{
  base_color_out = base_color_in;
  metallic_out = metallic_in;
  roughness_out = roughness_in;
  alpha_out = decal_cutout_test_notex(kg, sd, slot_index_f, alpha_in);
  normal_out = normal_in;
  emission_color_out = emission_color_in;
  emission_strength_out = emission_strength_in;
}
