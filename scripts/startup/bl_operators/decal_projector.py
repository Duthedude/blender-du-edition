# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

import bpy
from bpy.props import EnumProperty
from bpy.types import Operator


_DECAL_GIZMO_MODE_ITEMS = (
    ('STRETCH', "Stretch", "Stretch decal UVs when resizing the projection box", 0),
    ('CROP', "Crop", "Crop decal artwork without stretching when resizing", 1),
    ('PIVOT', "Pivot", "Move projection pivot while preserving world UV alignment", 2),
)


def _on_decal_gizmo_mode_update(self, _context):
    try:
        bpy.ops.view3d.decal_gizmo_mode_set(mode=self.decal_gizmo_mode)
    except RuntimeError:
        pass


def _create_decal_material(name="Decal Material"):
    mat = bpy.data.materials.new(name=name)
    mat.is_decal = True
    return mat


class OBJECT_OT_decal_projector_add(Operator):
    bl_idname = "object.decal_projector_add"
    bl_label = "Decal Projector"
    bl_description = "Add a native Decal Projector volume at the 3D cursor"
    bl_options = {'REGISTER', 'UNDO'}

    @classmethod
    def poll(cls, context):
        return context.mode == 'OBJECT'

    def execute(self, context):
        bpy.ops.object.empty_add(type='DECAL', align='WORLD', location=context.scene.cursor.location)
        ob = context.active_object
        if ob is not None:
            ob.name = "Decal Projector"
            if ob.decal_projector is not None and ob.decal_projector.material is None:
                ob.decal_projector.material = _create_decal_material()
        return {'FINISHED'}


class MATERIAL_OT_decal_new(Operator):
    bl_idname = "material.decal_new"
    bl_label = "New Decal Material"
    bl_description = "Create and assign a new native Decal material to the active projector"
    bl_options = {'REGISTER', 'UNDO'}

    @classmethod
    def poll(cls, context):
        ob = context.object
        return ob is not None and ob.type == 'EMPTY' and ob.empty_display_type == 'DECAL'

    def execute(self, context):
        ob = context.object
        mat = _create_decal_material()
        ob.decal_projector.material = mat
        return {'FINISHED'}


classes = (
    OBJECT_OT_decal_projector_add,
    MATERIAL_OT_decal_new,
)


def register():
    if not hasattr(bpy.types.WindowManager, "decal_gizmo_mode"):
        bpy.types.WindowManager.decal_gizmo_mode = EnumProperty(
            name="Gizmo Mode",
            description="Active 3D gizmo edit mode for Decal Projectors",
            items=_DECAL_GIZMO_MODE_ITEMS,
            default='STRETCH',
            update=_on_decal_gizmo_mode_update,
        )


def unregister():
    if hasattr(bpy.types.WindowManager, "decal_gizmo_mode"):
        del bpy.types.WindowManager.decal_gizmo_mode
