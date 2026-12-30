/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/* Fullscreen triangle for VG Visibility Buffer -> EEVEE Prepass / GBuffer resolve passes. */

void main()
{
  float2 pos = float2((gl_VertexIndex == 1) ? 3.0 : -1.0, (gl_VertexIndex == 2) ? 3.0 : -1.0);
  gl_Position = float4(pos, 0.0, 1.0);
}
