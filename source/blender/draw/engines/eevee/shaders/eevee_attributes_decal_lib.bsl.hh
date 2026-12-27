/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "eevee_geom_types_lib.bsl.hh"

/* -------------------------------------------------------------------- */
/** \name Decal
 *
 * Projected decal surface attributes supplied directly from the deferred decal pass.
 * \{ */

float3 attr_load_orco(DecalPoint point, float4 /*orco*/, int /*index*/)
{
  return point.orco;
}
float4 attr_load_tangent(DecalPoint point, float4 /*tangent*/, int /*index*/)
{
  return point.tangent;
}
float4 attr_load_float4(DecalPoint point, float4 /*attr*/, int /*index*/)
{
  /* GPUCodegen emits attr_load_float4 for CD_PROP_FLOAT2 UV layers. */
  return float4(point.uv.xy, 0.0f, 1.0f);
}
float3 attr_load_float3(DecalPoint point, float3 /*attr*/, int /*index*/)
{
  return point.uv;
}
float2 attr_load_float2(DecalPoint point, float2 /*attr*/, int /*index*/)
{
  return point.uv.xy;
}
float attr_load_float(DecalPoint /*point*/, float /*attr*/, int /*index*/)
{
  return 0.0f;
}
float4 attr_load_color(DecalPoint /*point*/, float4 /*attr*/, int /*index*/)
{
  return float4(0);
}
float3 attr_load_uv(DecalPoint point, float3 /*attr*/, int /*index*/)
{
  return point.uv;
}

/** \} */
