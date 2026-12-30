/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Converts the different renderable object types to draw-calls.
 */

#include "BKE_anim_data.hh"
#include "BKE_decal_projector.hh"
#include "BKE_mesh_wrapper.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "BKE_paint.hh"
#include "BKE_paint_bvh.hh"
#include "BKE_virtual_geometry.hh"
#include "DNA_curves_types.h"
#include "DNA_customdata_types.h"
#include "DNA_key_types.h"
#include "DNA_modifier_types.h"
#include "DNA_node_types.h"
#include "DNA_particle_types.h"
#include "DNA_pointcloud_types.h"
#include "DNA_volume_types.h"

#include "draw_cache.hh"
#include "draw_common.hh"
#include "draw_sculpt.hh"

#include "eevee_instance.hh"

namespace blender::eevee {

/* -------------------------------------------------------------------- */
/** \name Recalc
 *
 * \{ */

ObjectHandle SyncModule::sync_object(const ObjectRef &ob_ref,
                                     const ResourceHandleRange &res_handle,
                                     uint sub_key)
{
  return ObjectHandle(ob_ref, res_handle, inst_.get_recalc_flags(ob_ref), sub_key);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Common
 * \{ */

static inline void geometry_call(PassMain::Sub *sub_pass,
                                 gpu::Batch *geom,
                                 ResourceHandleRange resource_handle)
{
  if (sub_pass != nullptr) {
    sub_pass->draw(geom, resource_handle);
  }
}

static inline void geometry_volume_call(PassMain::Sub *pass,
                                        GPUMaterial *gpumat,
                                        Scene *scene,
                                        Object *ob,
                                        gpu::Batch *geom,
                                        ResourceHandle res_handle)
{
  BLI_assert(ob->type != OB_VOLUME);
  if (pass != nullptr) {
    PassMain::Sub *object_pass = volume_sub_pass(*pass, scene, ob, gpumat);
    if (object_pass != nullptr) {
      object_pass->draw(geom, {ResourceID(res_handle)});
    }
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Common Helpers
 * \{ */

void SyncModule::sync_common_passes(const Material &material,
                                    FunctionRef<void(const MaterialPass &)> sync_cb)
{
  sync_cb(material.shadow);
  sync_cb(material.shading);
  sync_cb(material.prepass);

  sync_cb(material.capture);
  sync_cb(material.lightprobe_sphere_prepass);
  sync_cb(material.lightprobe_sphere_shading);
  sync_cb(material.planar_probe_prepass);
  sync_cb(material.planar_probe_shading);
}

void SyncModule::sync_volume_passes(const ObjectHandle &ob_handle,
                                    const Material &material,
                                    FunctionRef<void(const MaterialPass &, int)> sync_cb)
{
  if (material.volume_occupancy.gpumat == nullptr || material.volume_material.gpumat == nullptr) {
    return;
  }

  blender::Material *blender_mat = GPU_material_get_material(material.volume_material.gpumat);

  for (int instance : IndexRange(ob_handle.instances_count())) {
    /* TODO(fclem): This is against design. Sync shouldn't depend on view properties (camera). */
    VolumeLayer *layer = inst_.pipelines.volume.register_and_get_layer(
        VolumeObjectBounds(inst_.camera, ob_handle, instance));

    if (!layer) {
      continue;
    }

    sync_cb(MaterialPass{material.volume_occupancy.gpumat,
                         layer->occupancy_add(
                             ob_handle.object, blender_mat, material.volume_occupancy.gpumat)},
            instance);

    sync_cb(MaterialPass{material.volume_material.gpumat,
                         layer->material_add(
                             ob_handle.object, blender_mat, material.volume_material.gpumat)},
            instance);
  }
}

void SyncModule::sync_alpha_blended_passes(const ObjectHandle &ob_handle,
                                           const Material &material,
                                           FunctionRef<void(const MaterialPass &, int)> sync_cb)
{
  const bool hide_on_camera = ob_handle.object->visibility_flag & OB_HIDE_CAMERA;
  if (hide_on_camera || !material.is_alpha_blend_transparent) {
    return;
  }

  blender::Material *blender_mat = GPU_material_get_material(material.shading.gpumat);

  for (int instance : IndexRange(ob_handle.instances_count())) {
    PassMain::Sub *prepass = nullptr;
    PassMain::Sub *matpass = nullptr;

    inst_.pipelines.forward.transparent_add(ob_handle.object,
                                            ob_handle.object_to_world(instance).location(),
                                            blender_mat,
                                            material.shading.gpumat,
                                            prepass,
                                            matpass);

    sync_cb(MaterialPass{material.overlap_masking.gpumat, prepass}, instance);
    sync_cb(MaterialPass{material.shading.gpumat, matpass}, instance);
  }
}

void SyncModule::sync_common(const ObjectHandle &ob_handle,
                             Span<Material *> materials,
                             Span<GPUMaterial *> gpu_materials)
{
  bool has_volume = false;
  bool is_alpha_blend = false;
  bool has_transparent_shadows = false;
  bool has_time_dependent_shadows = false;
  bool has_shadow_offset = false;
  float inflate_bounds = 0.0f;

  for (const Material *material : materials) {
    has_volume |= material->has_volume;
    if (material->has_volume && !material->has_surface) {
      continue;
    }

    GPUMaterial *gpu_material = material->shading.gpumat;
    blender::Material *bl_material = GPU_material_get_material(gpu_material);

    const bool has_displacement = GPU_material_has_displacement_output(gpu_material) &&
                                  (bl_material->displacement_method != MA_DISPLACEMENT_BUMP);
    const bool has_time_node = GPU_material_flag_get(gpu_material, GPU_MATFLAG_SCENE_TIME);
    const bool mat_has_shadow_offset = GPU_material_flag_get(gpu_material,
                                                             GPU_MATFLAG_SHADOW_OFFSET);

    is_alpha_blend |= material->is_alpha_blend_transparent;
    has_transparent_shadows |= material->has_transparent_shadows;
    has_shadow_offset |= mat_has_shadow_offset;
    has_time_dependent_shadows |= has_time_node && (material->has_transparent_shadows ||
                                                    has_displacement || mat_has_shadow_offset);

    if (has_displacement || mat_has_shadow_offset) {
      float mat_inflate = bl_material->inflate_bounds;
      /* Auto-estimate conservative bounds inflation when material uses vertex displacement
       * without an explicit Max Displacement override so VSM/frustum culling never clips it. */
      if (has_displacement && mat_inflate <= 0.0f && bl_material->nodetree != nullptr) {
        float est_scale = 0.25f;
        const bNodeTree &ntree = *bl_material->nodetree;
        ntree.ensure_topology_cache();
        for (const bNode *node : ntree.all_nodes()) {
          if (node->type_legacy == SH_NODE_OUTPUT_MATERIAL && (node->flag & NODE_DO_OUTPUT)) {
            const bNodeSocket *disp_sock = bke::node_find_socket(
                *const_cast<bNode *>(node), SOCK_IN, "Displacement"_ustr);
            if (disp_sock && disp_sock->link && disp_sock->link->fromnode) {
              const bNode *dn = disp_sock->link->fromnode;
              if (ELEM(dn->type_legacy, SH_NODE_DISPLACEMENT, SH_NODE_VECTOR_DISPLACEMENT)) {
                const bNodeSocket *scale_sock = bke::node_find_socket(
                    *const_cast<bNode *>(dn), SOCK_IN, "Scale"_ustr);
                if (scale_sock && !scale_sock->link && scale_sock->type == SOCK_FLOAT &&
                    scale_sock->default_value)
                {
                  est_scale = std::abs(
                      static_cast<const bNodeSocketValueFloat *>(scale_sock->default_value)
                          ->value);
                }
              }
            }
            break;
          }
        }
        mat_inflate = math::clamp(est_scale, 0.05f, 5.0f);
      }
      inflate_bounds = math::max(inflate_bounds, mat_inflate);
    }

    inst_.cryptomatte.sync_material(bl_material);
  }

  inst_.cryptomatte.sync_object(ob_handle);

  inst_.shadows.sync_object(ob_handle,
                            is_alpha_blend,
                            has_transparent_shadows,
                            has_time_dependent_shadows,
                            has_shadow_offset);

  if (has_volume) {
    inst_.volume.object_sync(ob_handle);
  }

  if (inflate_bounds != 0.0f) {
    inst_.manager->update_handle_bounds(ob_handle.res_handle, ob_handle, inflate_bounds);
  }

  inst_.manager->extract_object_attributes(ob_handle.res_handle, ob_handle, gpu_materials);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Mesh
 * \{ */

void SyncModule::sync_mesh(const ObjectRef &ob_ref)
{
  if (!inst_.use_surfaces) {
    return;
  }

  if ((ob_ref.object->dt < OB_SOLID) &&
      (inst_.is_viewport() && inst_.v3d->shading.type != OB_RENDER))
  {
    /** Do not render objects with display type lower than solid when in material preview mode. */
    return;
  }

  ObjectHandle ob_handle = sync_object(ob_ref, inst_.manager->unique_handle(ob_ref));

  bool has_motion = inst_.velocity.step_object_sync(ob_handle);

  MaterialArray &material_array = inst_.materials.material_array_get(ob_handle, has_motion);

  Span<gpu::Batch *> mat_geom = DRW_cache_object_surface_material_get(
      ob_handle.object, material_array.gpu_materials);
  if (mat_geom.is_empty()) {
    return;
  }

  inst_.rt_scene.sync_mesh(ob_ref, material_array, ob_handle.res_handle);

  bool is_vg_handled = false;
  const bool vg_force_off = (ob_handle.object->visibility_flag & OB_VG_STATIC_OFF) != 0;
  const bool vg_force_on = (ob_handle.object->visibility_flag & OB_VG_STATIC_ON) != 0;
  if (!vg_force_off && inst_.vg.enabled() && ob_handle.object->type == OB_MESH &&
      ob_handle.object->data != nullptr &&
      (ob_handle.object->visibility_flag & OB_HIDE_CAMERA) == 0)
  {
    Mesh *mesh = id_cast<Mesh *>(ob_handle.object->data);
    const bool has_gpu_subdiv = (mesh->runtime->wrapper_type == ME_WRAPPER_TYPE_SUBD);
    const bool is_explicit_vg = BKE_mesh_vg_is_enabled(mesh);

    bool has_dynamic_deform = false;
    bool has_active_mods = false;
    const bool obj_animated = (BKE_animdata_from_id(&ob_handle.object->id) != nullptr);
    const int mod_mode = inst_.is_viewport() ? eModifierMode_Realtime : eModifierMode_Render;
    for (const ModifierData &md : ob_handle.object->modifiers) {
      if ((md.mode & mod_mode) == 0) {
        continue;
      }
      has_active_mods = true;
      if (ELEM(md.type,
               eModifierType_Armature,
               eModifierType_Cloth,
               eModifierType_Softbody,
               eModifierType_Fluid,
               eModifierType_DynamicPaint,
               eModifierType_Ocean,
               eModifierType_Wave,
               eModifierType_MeshCache,
               eModifierType_MeshSequenceCache,
               eModifierType_Lattice,
               eModifierType_Curve,
               eModifierType_Hook,
               eModifierType_LaplacianDeform,
               eModifierType_MeshDeform,
               eModifierType_SurfaceDeform) ||
          (obj_animated && ELEM(md.type, eModifierType_Displace, eModifierType_Nodes)))
      {
        has_dynamic_deform = true;
        break;
      }
    }

    bool mats_has_vertex_disp = false;
    for (auto i : material_array.gpu_materials.index_range()) {
      GPUMaterial *gpumat = material_array.gpu_materials[i];
      if (gpumat == nullptr) {
        continue;
      }
      blender::Material *bl_mat = GPU_material_get_material(gpumat);
      if (bl_mat != nullptr && GPU_material_has_displacement_output(gpumat) &&
          bl_mat->displacement_method != MA_DISPLACEMENT_BUMP)
      {
        mats_has_vertex_disp = true;
        break;
      }
    }

    const bool in_object_mode = (ob_handle.object->mode == OB_MODE_OBJECT) &&
                                (ob_handle.object != inst_.draw_ctx->object_edit);
    const bool explicit_candidate = is_explicit_vg && in_object_mode && !mats_has_vertex_disp &&
                                    !has_active_mods;
    const bool auto_or_force_candidate = !explicit_candidate &&
                                         (vg_force_on || inst_.vg.auto_static_enabled()) &&
                                         in_object_mode && mesh->key == nullptr &&
                                         !has_dynamic_deform && !mats_has_vertex_disp &&
                                         !(has_gpu_subdiv && !vg_force_on);

    bool valid_explicit_vg = false;
    bool allow_auto = false;
    bool force_vg = false;
    if (explicit_candidate || auto_or_force_candidate) {
      if (auto_or_force_candidate && has_gpu_subdiv && vg_force_on) {
        mesh = BKE_mesh_wrapper_ensure_subdivision(mesh);
      }
      const StringRefNull active_uv = mesh->active_uv_map_name();
      bool mats_opaque_compatible = !material_array.materials.is_empty();
      for (auto i : material_array.gpu_materials.index_range()) {
        const Material &mat = material_array.materials[i];
        GPUMaterial *gpumat = material_array.gpu_materials[i];
        if (mat.has_volume || mat.is_alpha_blend_transparent || !mat.has_surface ||
            gpumat == nullptr)
        {
          mats_opaque_compatible = false;
          break;
        }
        const eClosureBits cbits = shader_closure_bits_from_flag(gpumat);
        if ((cbits & (CLOSURE_TRANSPARENCY | CLOSURE_REFRACTION | CLOSURE_TRANSLUCENT)) != 0) {
          mats_opaque_compatible = false;
          break;
        }
        if (GPU_material_flag_get(gpumat,
                                  GPU_MATFLAG_TRANSPARENT | GPU_MATFLAG_SHADER_TO_RGBA |
                                      GPU_MATFLAG_LIGHTING | GPU_MATFLAG_RAYCAST))
        {
          mats_opaque_compatible = false;
          break;
        }
        /* Keep vertex-painted or secondary-UV meshes on native raster so attributes stay exact. */
        ListBaseT<GPUMaterialAttribute> attrs = GPU_material_attributes(gpumat);
        for (GPUMaterialAttribute &attr : attrs) {
          if (ELEM(attr.type, CD_PROP_COLOR, CD_PROP_BYTE_COLOR)) {
            mats_opaque_compatible = false;
            break;
          }
          if (attr.type == CD_AUTO_FROM_NAME && attr.name[0] != '\0' &&
              StringRef(attr.name) != active_uv)
          {
            mats_opaque_compatible = false;
            break;
          }
          if (attr.type == CD_PROP_FLOAT2 && attr.name[0] != '\0' && !active_uv.is_empty() &&
              StringRef(attr.name) != active_uv)
          {
            mats_opaque_compatible = false;
            break;
          }
        }
        if (!mats_opaque_compatible) {
          break;
        }
      }
      valid_explicit_vg = explicit_candidate && mats_opaque_compatible;
      allow_auto = auto_or_force_candidate && mats_opaque_compatible &&
                   inst_.vg.auto_static_enabled() && !has_gpu_subdiv;
      force_vg = auto_or_force_candidate && mats_opaque_compatible && vg_force_on;
    }

    if (valid_explicit_vg || allow_auto || force_vg) {
      /* If any active alpha-clip (cutout) decal projector overlaps this mesh's world bounds,
       * keep it on native EEVEE prepass+GBuffer so cutout holes punch cleanly through depth,
       * shadows, and GBuffer. All standard decals (albedo/normal/mask/emission/Shader Editor)
       * project natively onto Virtual Geometry meshes at full speed. */
      bool overlapped_by_cutout_decal = false;
      const Span<DecalProjectorEntry> decals = inst_.uniform_data.decal_projectors;
      if (!decals.is_empty()) {
        const std::optional<Bounds<float3>> local_bounds = mesh->bounds_min_max();
        if (local_bounds.has_value()) {
          const float3 bmin = local_bounds->min;
          const float3 bmax = local_bounds->max;
          for (int inst_i : IndexRange(ob_handle.instances_count())) {
            const float4x4 &obmat = ob_handle.object_to_world(inst_i);
            float3 wmin(1e30f), wmax(-1e30f);
            for (int c = 0; c < 8; c++) {
              const float3 corner((c & 1) ? bmax.x : bmin.x,
                                  (c & 2) ? bmax.y : bmin.y,
                                  (c & 4) ? bmax.z : bmin.z);
              const float3 wp = math::transform_point(obmat, corner);
              wmin = math::min(wmin, wp);
              wmax = math::max(wmax, wp);
            }
            for (const DecalProjectorEntry &de : decals) {
              if ((de.params.flags0 & DECAL_FLAG0_ALPHA_CLIP) == 0 ||
                  de.params.size_opacity[3] <= 1e-4f)
              {
                continue;
              }
              const float4x4 dmat(de.params.decal_to_world);
              const float3 hsz = float3(de.params.size_opacity[0],
                                        de.params.size_opacity[1],
                                        de.params.size_opacity[2]) *
                                 0.5f;
              const float3 dc = dmat.location();
              const float3 ext(std::abs(dmat[0][0]) * hsz.x + std::abs(dmat[1][0]) * hsz.y +
                                   std::abs(dmat[2][0]) * hsz.z,
                               std::abs(dmat[0][1]) * hsz.x + std::abs(dmat[1][1]) * hsz.y +
                                   std::abs(dmat[2][1]) * hsz.z,
                               std::abs(dmat[0][2]) * hsz.x + std::abs(dmat[1][2]) * hsz.y +
                                   std::abs(dmat[2][2]) * hsz.z);
              const float3 dmin = dc - ext;
              const float3 dmax = dc + ext;
              if (wmin.x <= dmax.x && wmax.x >= dmin.x && wmin.y <= dmax.y && wmax.y >= dmin.y &&
                  wmin.z <= dmax.z && wmax.z >= dmin.z)
              {
                overlapped_by_cutout_decal = true;
                break;
              }
            }
            if (overlapped_by_cutout_decal) {
              break;
            }
          }
        }
      }

      if (!overlapped_by_cutout_decal) {
        bool all_synced = true;
        for (int inst_i : IndexRange(ob_handle.instances_count())) {
          if (!inst_.vg.sync_object(ob_handle, inst_i, mesh, allow_auto, force_vg)) {
            all_synced = false;
            break;
          }
        }
        is_vg_handled = all_synced;
      }
    }
  }

  Vector<Material *, 8> synced_materials;

  for (auto i : material_array.gpu_materials.index_range()) {
    gpu::Batch *geom = mat_geom[i];
    if (geom == nullptr) {
      continue;
    }

    Material &material = material_array.materials[i];
    synced_materials.append(&material);

    if (material.has_volume) {
      sync_volume_passes(ob_handle, material, [&](const MaterialPass &pass, int instance) {
        geometry_volume_call(pass.sub_pass,
                             pass.gpumat,
                             inst_.scene,
                             ob_handle.object,
                             geom,
                             ob_handle.res_handle.sub_handle(instance));
      });

      /* Do not render surface if we are rendering a volume object
       * and do not have a surface closure. */
      if (!material.has_surface) {
        continue;
      }
    }

    if (is_vg_handled) {
      /* Virtual Geometry handles main camera prepass & GBuffer; keep VSM shadows and lightprobes! */
      geometry_call(material.shadow.sub_pass, geom, ob_handle.res_handle);
      geometry_call(material.capture.sub_pass, geom, ob_handle.res_handle);
      geometry_call(material.lightprobe_sphere_prepass.sub_pass, geom, ob_handle.res_handle);
      geometry_call(material.lightprobe_sphere_shading.sub_pass, geom, ob_handle.res_handle);
      geometry_call(material.planar_probe_prepass.sub_pass, geom, ob_handle.res_handle);
      geometry_call(material.planar_probe_shading.sub_pass, geom, ob_handle.res_handle);
    }
    else {
      sync_common_passes(material, [&](const MaterialPass &pass) {
        geometry_call(pass.sub_pass, geom, ob_handle.res_handle);
      });

      sync_alpha_blended_passes(ob_handle, material, [&](const MaterialPass &pass, int instance) {
        geometry_call(pass.sub_pass, geom, ob_handle.res_handle.sub_handle(instance));
      });
    }
  }

  sync_common(ob_handle, synced_materials.as_span(), material_array.gpu_materials);
}

bool SyncModule::sync_sculpt(const ObjectRef &ob_ref)
{
  if (!inst_.use_surfaces) {
    return false;
  }

  bool pbvh_draw = BKE_sculptsession_use_pbvh_draw(ob_ref.object, inst_.rv3d) &&
                   !inst_.is_image_render;
  if (!pbvh_draw) {
    return false;
  }

  ObjectHandle ob_handle = sync_object(ob_ref, inst_.manager->unique_handle_for_sculpt(ob_ref));

  bool has_motion = false;
  MaterialArray &material_array = inst_.materials.material_array_get(ob_handle, has_motion);

  Vector<Material *, 8> synced_materials;

  for (SculptBatch &batch :
       sculpt_batches_per_material_get(ob_ref.object, material_array.gpu_materials))
  {
    gpu::Batch *geom = batch.batch;
    if (geom == nullptr) {
      continue;
    }

    Material &material = material_array.materials[batch.material_slot];
    synced_materials.append(&material);

    if (material.has_volume) {
      sync_volume_passes(ob_handle, material, [&](const MaterialPass &pass, int instance) {
        geometry_volume_call(pass.sub_pass,
                             pass.gpumat,
                             inst_.scene,
                             ob_handle.object,
                             geom,
                             ob_handle.res_handle.sub_handle(instance));
      });

      /* Do not render surface if we are rendering a volume object
       * and do not have a surface closure. */
      if (!material.has_surface) {
        continue;
      }
    }

    sync_common_passes(material, [&](const MaterialPass &pass) {
      geometry_call(pass.sub_pass, geom, ob_handle.res_handle);
    });

    sync_alpha_blended_passes(ob_handle, material, [&](const MaterialPass &pass, int instance) {
      geometry_call(pass.sub_pass, geom, ob_handle.res_handle.sub_handle(instance));
    });
  }

  sync_common(ob_handle, synced_materials.as_span(), material_array.gpu_materials);

  return true;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Point Cloud
 * \{ */

void SyncModule::sync_pointcloud(const ObjectRef &ob_ref)
{
  const int material_slot = POINTCLOUD_MATERIAL_NR;

  ObjectHandle ob_handle = sync_object(ob_ref, inst_.manager->unique_handle(ob_ref));

  bool has_motion = inst_.velocity.step_object_sync(ob_handle);
  eMaterialGeometry mat_geom_type = to_pointcloud_material_geometry(ob_ref.object);

  Material material = inst_.materials.material_get(
      ob_handle, has_motion, material_slot - 1, mat_geom_type);

  auto drawcall_add = [&](const MaterialPass &matpass, bool dual_sided = false) {
    if (matpass.sub_pass == nullptr) {
      return;
    }

    PassMain::Sub &object_pass = matpass.sub_pass->sub("Point Cloud Sub Pass");
    gpu::Batch *geometry = pointcloud_sub_pass_setup(
        object_pass, ob_ref, ob_handle.res_handle, matpass.gpumat);

    if (dual_sided) {
      /* WORKAROUND: Hack to generate backfaces. Should also be baked into the Index Buf too at
       * some point in the future. */
      object_pass.push_constant("ptcloud_backface", false);
      object_pass.draw(geometry, ob_handle.res_handle);
      object_pass.push_constant("ptcloud_backface", true);
      object_pass.draw(geometry, ob_handle.res_handle);
    }
    else {
      object_pass.push_constant("ptcloud_backface", false);
      object_pass.draw(geometry, ob_handle.res_handle);
    }
  };

  if (material.has_volume) {
    /* Volumes not supported for now. */
    /* NOTE: Point Cloud volumes used to work at some point,
     * but we didn't catch the regression due to the test being disabled. :( */
    if (!material.has_surface) {
      /* Do not render surface if we are rendering a volume object
       * and do not have a surface closure. */
      return;
    }
  }

  sync_common_passes(material, [&](const MaterialPass &pass) { drawcall_add(pass); });

  sync_alpha_blended_passes(ob_handle, material, [&](const MaterialPass &pass, int /*instance*/) {
    drawcall_add(pass);
  });

  sync_common(ob_handle, {&material}, {material.shading.gpumat});
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Volume Objects
 * \{ */

void SyncModule::sync_volume(const ObjectRef &ob_ref)
{
  if (!inst_.use_volumes) {
    return;
  }

  ObjectHandle ob_handle = sync_object(ob_ref, inst_.manager->unique_handle(ob_ref));

  const int material_slot = VOLUME_MATERIAL_NR;

  /* Motion is not supported on volumes yet. */
  const bool has_motion = false;

  Material material = inst_.materials.material_get(
      ob_handle, has_motion, material_slot - 1, MAT_GEOM_VOLUME);

  if (!material.has_volume) {
    return;
  }

  /* Do not render the object if there is no attribute used in the volume.
   * This mimic Cycles behavior (see #124061). */
  ListBaseT<GPUMaterialAttribute> attr_list = GPU_material_attributes(
      material.volume_material.gpumat);
  if (attr_list.is_empty()) {
    return;
  }

  /* Use bounding box tag empty spaces. */
  gpu::Batch *geom = inst_.volume.unit_cube_batch_get();
  bool is_rendered = false;

  sync_volume_passes(ob_handle, material, [&](const MaterialPass &pass, int /*instance*/) {
    if (pass.sub_pass == nullptr) {
      return;
    }
    BLI_assert_msg(!ob_handle.is_range(),
                   "volume_object_grids_init pass setup is object/instance specific.");
    PassMain::Sub *object_pass = volume_sub_pass(
        *pass.sub_pass, inst_.scene, ob_handle.object, pass.gpumat);
    if (object_pass != nullptr) {
      object_pass->draw(geom, ob_handle.res_handle);
      is_rendered = true;
    }
  });

  if (!is_rendered) {
    return;
  }

  inst_.volume.object_sync(ob_handle);

  inst_.manager->extract_object_attributes(
      ob_handle.res_handle, ob_handle, material.volume_material.gpumat);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Hair
 * \{ */

void SyncModule::sync_curves(const ObjectRef &ob_ref, HairParticleInfo const *hair_particle)
{
  if (!inst_.use_curves) {
    return;
  }

  int mat_nr = CURVES_MATERIAL_NR;
  if (hair_particle != nullptr) {
    mat_nr = hair_particle->psys.part->omat;
  }

  ObjectHandle ob_handle = hair_particle ?
                               ObjectHandle(ob_ref,
                                            inst_.manager->resource_handle_for_psys(
                                                ob_ref, ob_ref.object_to_world()),
                                            hair_particle->recalc_flags,
                                            hair_particle->sub_key) :
                               sync_object(ob_ref, inst_.manager->unique_handle(ob_ref));

  bool has_motion = inst_.velocity.step_object_sync(ob_handle, hair_particle);
  Material material = inst_.materials.material_get(
      ob_handle, has_motion, mat_nr - 1, MAT_GEOM_CURVES);

  auto drawcall_add = [&](const MaterialPass &matpass) {
    if (matpass.sub_pass == nullptr) {
      return;
    }
    if (hair_particle != nullptr) {
      PassMain::Sub &sub_pass = matpass.sub_pass->sub("Hair SubPass");
      gpu::Batch *geometry = hair_sub_pass_setup(
          sub_pass, inst_.scene, ob_ref, &hair_particle->psys, &hair_particle->md, matpass.gpumat);
      sub_pass.draw(geometry, ob_handle.res_handle);
    }
    else {
      PassMain::Sub &sub_pass = matpass.sub_pass->sub("Curves SubPass");
      const char *error = nullptr;
      gpu::Batch *geometry = curves_sub_pass_setup(
          sub_pass, inst_.scene, ob_ref.object, error, matpass.gpumat);
      if (error) {
        inst_.info_append(error);
      }
      sub_pass.draw(geometry, ob_handle.res_handle);
    }
  };

  if (material.has_volume) {
    /* Volumes not supported for now. */
    if (!material.has_surface) {
      /* Do not render surface if we are rendering a volume object
       * and do not have a surface closure. */
      return;
    }
  }

  sync_common_passes(material, [&](const MaterialPass &pass) { drawcall_add(pass); });

  sync_alpha_blended_passes(ob_handle, material, [&](const MaterialPass &pass, int /*instance*/) {
    drawcall_add(pass);
  });

  sync_common(ob_handle, {&material}, {material.shading.gpumat});
}

/** \} */

void foreach_hair_particle(Instance &inst, ObjectRef &ob_ref, HairHandleCallback callback)
{
  uint sub_key = 1;

  for (ModifierData &md : ob_ref.object->modifiers) {
    if (md.type == eModifierType_ParticleSystem) {
      ParticleSystem *particle_sys = reinterpret_cast<ParticleSystemModifierData *>(&md)->psys;
      ParticleSettings *part_settings = particle_sys->part;
      /* Only use the viewport drawing mode for material preview. */
      const int draw_as = (part_settings->draw_as == PART_DRAW_REND || !inst.is_viewport()) ?
                              part_settings->ren_as :
                              part_settings->draw_as;
      if (draw_as != PART_DRAW_PATH ||
          !DRW_object_is_visible_psys_in_active_context(ob_ref.object, particle_sys))
      {
        continue;
      }
      callback({md, *particle_sys, uint(particle_sys->recalc), sub_key++});
    }
  }
}

}  // namespace blender::eevee
