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
struct WorldCloudLayer;
struct WorldVisualEnv;

struct World *BKE_world_add(struct Main *bmain, const char *name);
void BKE_world_eval(struct Depsgraph *depsgraph, struct World *world);

/** Custom Expanse Cloud Layer management on #World. */
struct WorldCloudLayer *BKE_world_cloud_layer_add(struct World *world,
                                                  int type,
                                                  const char *name);
struct WorldCloudLayer *BKE_world_cloud_layer_duplicate(struct World *world,
                                                        const struct WorldCloudLayer *src);
bool BKE_world_cloud_layer_remove(struct World *world, struct WorldCloudLayer *layer);
bool BKE_world_cloud_layer_move(struct World *world, int from_index, int to_index);
void BKE_world_cloud_layer_ensure_curves(struct WorldCloudLayer *layer);
void BKE_world_cloud_layer_sync_creative(struct WorldCloudLayer *layer);
void BKE_world_cloud_layer_convert_creative_to_procedural(struct WorldCloudLayer *layer);
void BKE_world_cloud_layer_free(struct WorldCloudLayer *layer);

/** Synchronize non-destructive VE_Sky / VE_Clouds / VE_Fog node groups on \a world. */
void BKE_world_visual_env_sync(struct Main *bmain, struct Scene *scene, struct World *world);
/** Synchronize selected SUN object rotation/angle (and optionally energy/color) with VE_Sky. */
void BKE_world_visual_env_sync_sun(struct World *world);
/** Ensure a Directional Light (SUN) exists in \a scene and is bound to \a world's PBR Sky. */
void BKE_world_visual_env_ensure_sun(struct Main *bmain, struct Scene *scene, struct World *world);
/** Apply a built-in Expanse Volumetric Clouds preset (Cumulus/Stratus/Cirrus/Storm). */
void BKE_world_visual_env_apply_vc_preset(struct WorldVisualEnv &ve, int preset);
/** Reset a single Visual Environment override slot's parameters to defaults. */
void BKE_world_visual_env_reset_override(struct Main *bmain,
                                         struct Scene *scene,
                                         struct World *world,
                                         int override_flag);

}  // namespace blender
