# SPDX-FileCopyrightText: 2009-2023 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

from __future__ import annotations

# support reloading sub-modules
if "bpy" in locals():
    from importlib import reload
    _modules_loaded[:] = [reload(val) for val in _modules_loaded]
    del reload

_modules = [
    "add_mesh_torus",
    "anim",
    "assets",
    "billboard_sprite",
    "bone_selection_sets",
    "bonemerge",
    "clip",
    "connect_to_output",
    "console",
    "constraint",
    "copy_global_transform",
    "decal_projector",
    "file",
    "geometry_nodes",
    "grease_pencil",
    "hdrp_material_ops",
    "image",
    "image_as_planes",
    "mesh",
    "motion_blur_volume",
    "node",
    "object",
    "object_align",
    "object_quick_effects",
    "object_randomize_transform",
    "post_process_volume",
    "presets",
    "render",
    "rigidbody",
    "screen_play_rendered_anim",
    "sequencer",
    "spreadsheet",
    "userpref",
    "uvcalc_follow_active",
    "uvcalc_lightmap",
    "uvcalc_transform",
    "vertexpaint_dirt",
    "view3d",
    "volumetric_lighting",
    "world",
    "wm",
]

import bpy

if bpy.app.build_options.freestyle:
    _modules.append("freestyle")

__import__(name=__name__, fromlist=_modules)
_namespace = globals()
_modules_loaded = [_namespace[name] for name in _modules]
del _namespace


def register():
    from bpy.utils import register_class
    from . import (
        billboard_sprite,
        bone_selection_sets,
        bonemerge,
        copy_global_transform,
        decal_projector,
        motion_blur_volume,
        post_process_volume,
        volumetric_lighting,
    )

    for mod in _modules_loaded:
        for cls in mod.classes:
            register_class(cls)

    billboard_sprite.register()
    bone_selection_sets.register()
    bonemerge.register()
    copy_global_transform.register()
    decal_projector.register()
    motion_blur_volume.register()
    post_process_volume.register()
    volumetric_lighting.register()


def unregister():
    from bpy.utils import unregister_class
    from . import (
        billboard_sprite,
        bone_selection_sets,
        bonemerge,
        copy_global_transform,
        decal_projector,
        motion_blur_volume,
        post_process_volume,
        volumetric_lighting,
    )

    volumetric_lighting.unregister()
    post_process_volume.unregister()
    motion_blur_volume.unregister()
    decal_projector.unregister()
    bonemerge.unregister()
    bone_selection_sets.unregister()
    billboard_sprite.unregister()
    copy_global_transform.unregister()

    for mod in reversed(_modules_loaded):
        for cls in reversed(mod.classes):
            if cls.is_registered:
                unregister_class(cls)
