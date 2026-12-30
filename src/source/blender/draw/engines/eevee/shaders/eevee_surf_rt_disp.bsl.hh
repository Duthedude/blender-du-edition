/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Minimal fragment stage paired with eevee_geom_rt_disp.bsl.hh (all primitives clip off-screen).
 */

#pragma once

#include "eevee_surf_common.bsl.hh"

namespace eevee {

[[fragment]] void surf_rt_disp([[in]] const VertOutCommon &interp)
{
  /* No-op: vertex stage writes displaced local-space positions directly to SSBO and clips. */
  if (interp.resource_id_raw == 0xFFFFFFFFu) {
    gpu_discard_fragment();
  }
}

}  // namespace eevee
