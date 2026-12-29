/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Lightweight displaced auxiliary prepass fragment stage for Cycles viewport Post-FX
 * (Reverse-Z depth from eevee_geom_mesh + displaced geometric world normal + object ID).
 */

#pragma once

#include "eevee_surf_common.bsl.hh"

namespace eevee {

struct ExternalAuxFragOut {
  [[frag_color(0)]] float4 out_normal;
  [[frag_color(1)]] uint out_id;
};

[[fragment]] void surf_external_aux([[in]] const VertOutCommon &interp,
                                    [[front_facing]] const bool front_face,
                                    [[out]] ExternalAuxFragOut &frag_out)
{
  float3 n = safe_normalize(interp.N);
  if (!front_face) {
    n = -n;
  }
#ifdef MAT_DISPLACEMENT_VERTEX
  float3 disp_ng = safe_normalize(cross(gpu_dfdx(interp.P), gpu_dfdy(interp.P)));
  if (dot(disp_ng, disp_ng) > 0.25f) {
    n = (dot(disp_ng, n) < 0.0f) ? -disp_ng : disp_ng;
  }
#endif
  draw::ID id{interp.resource_id_raw};
  uint res_id = id.resource_id<1>();
  frag_out.out_normal = float4(n * 0.5f + 0.5f, 1.0f);
  frag_out.out_id = (res_id & 0xFFFFu) + 1u;
}

}  // namespace eevee
