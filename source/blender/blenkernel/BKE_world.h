/* SPDX-FileCopyrightText: 2001-2002 NaN Holding BV. All rights reserved.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

/** \file
 * \ingroup bke
 */

namespace blender {

struct Depsgraph;
struct Main;
struct Scene;
struct World;

struct World *BKE_world_add(struct Main *bmain, const char *name);
void BKE_world_eval(struct Depsgraph *depsgraph, struct World *world);

/** Synchronize non-destructive VE_Sky / VE_Clouds / VE_Fog node groups on \a world. */
void BKE_world_visual_env_sync(struct Main *bmain, struct Scene *scene, struct World *world);
/** Synchronize selected SUN object rotation/angle (and optionally energy/color) with VE_Sky. */
void BKE_world_visual_env_sync_sun(struct World *world);
/** Ensure a Directional Light (SUN) exists in \a scene and is bound to \a world's PBR Sky. */
void BKE_world_visual_env_ensure_sun(struct Main *bmain, struct Scene *scene, struct World *world);
/** Reset a single Visual Environment override slot's parameters to defaults. */
void BKE_world_visual_env_reset_override(struct Main *bmain,
                                         struct Scene *scene,
                                         struct World *world,
                                         int override_flag);

}  // namespace blender
