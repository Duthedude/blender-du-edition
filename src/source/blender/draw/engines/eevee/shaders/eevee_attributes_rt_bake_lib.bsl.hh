/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "eevee_geom_types_lib.bsl.hh"

/* -------------------------------------------------------------------- */
/** \name RT Material Bake Attributes
 *
 * Canonical [0, 1]^2 UV/ORCO/Tangent attributes for MAT_PIPE_RT_BAKE.
 * \{ */

float3 attr_load_orco(RTBakePoint point, float4 /*orco*/, int /*index*/)
{
  return point.orco;
}
float4 attr_load_tangent(RTBakePoint point, float4 /*tangent*/, int /*index*/)
{
  return point.tangent;
}
float4 attr_load_float4(RTBakePoint point, float4 /*attr*/, int /*index*/)
{
  /* GPUCodegen emits attr_load_float4 for CD_PROP_FLOAT2 UV layers. */
  return float4(point.uv.xy, 0.0f, 1.0f);
}
float3 attr_load_float3(RTBakePoint point, float3 /*attr*/, int /*index*/)
{
  return point.uv;
}
float2 attr_load_float2(RTBakePoint point, float2 /*attr*/, int /*index*/)
{
  return point.uv.xy;
}
float attr_load_float(RTBakePoint /*point*/, float /*attr*/, int /*index*/)
{
  return 0.0f;
}
float4 attr_load_color(RTBakePoint /*point*/, float4 /*attr*/, int /*index*/)
{
  return float4(1.0f);
}
float3 attr_load_uv(RTBakePoint point, float3 /*attr*/, int /*index*/)
{
  return point.uv;
}

/** \} */
