# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

import bpy
from bpy.props import (
    BoolProperty,
    EnumProperty,
    FloatProperty,
    IntProperty,
    PointerProperty,
)
from bpy.types import Operator, PropertyGroup


def _mbv_update(self, context):
    ob = getattr(self, "id_data", None)
    if ob is not None:
        ob.update_tag()
    wm = getattr(context, "window_manager", None) if context else None
    if wm is not None:
        for win in wm.windows:
            screen = win.screen
            if screen is None:
                continue
            for area in screen.areas:
                if area.type in {'VIEW_3D', 'PROPERTIES'}:
                    area.tag_redraw()


class MotionBlurVolumeSettings(PropertyGroup):
    shape: EnumProperty(
        name="Shape",
        description="Bounding volume shape for static motion blur",
        items=(
            ('SPHERE', "Sphere", "Spherical volume (ellipsoid when scaled non-uniformly)", 0),
            ('BOX', "Box", "Box volume aligned to object axes", 1),
        ),
        default='SPHERE',
        update=_mbv_update,
    )
    direction_mode: EnumProperty(
        name="Direction",
        description="How velocity vectors are oriented inside the volume",
        items=(
            ('DIRECTIONAL', "Directional", "Uniform blur along the volume's arrow direction (+Z)", 0),
            ('RADIAL', "Radial", "Outward (or inward) blur radiating from the volume center", 1),
            ('SPIN', "Spin", "Rotational blur swirling around the volume's arrow axis (+Z)", 2),
        ),
        default='DIRECTIONAL',
        update=_mbv_update,
    )
    blend_mode: EnumProperty(
        name="Blend Mode",
        description="How this volume combines with lower-priority volumes",
        items=(
            ('ADDITIVE', "Additive", "Add this volume's velocity to existing volumes", 0),
            ('REPLACE', "Replace", "Override existing velocity inside this volume", 1),
            ('SUBTRACT', "Subtract", "Reduce / mask out existing motion blur inside this volume", 2),
        ),
        default='ADDITIVE',
        update=_mbv_update,
    )
    strength: FloatProperty(
        name="Strength",
        description="World-space blur travel distance (or angular speed for Spin)",
        default=0.20,
        min=0.0,
        step=1,
        precision=3,
        subtype='DISTANCE',
        update=_mbv_update,
    )
    inner_radius: FloatProperty(
        name="Inner Radius",
        description="Normalized inner core radius where blur stays at full strength (0 = center, 1 = outer edge)",
        default=0.50,
        min=0.0,
        max=0.999,
        subtype='FACTOR',
        update=_mbv_update,
    )
    falloff: FloatProperty(
        name="Falloff",
        description="Falloff curve exponent between Inner Radius and outer boundary (0 = hard edge, 1 = smooth, >1 = steeper)",
        default=1.0,
        min=0.0,
        soft_min=0.0,
        soft_max=5.0,
        max=100.0,
        precision=2,
        subtype='NONE',
        update=_mbv_update,
    )
    invert_direction: BoolProperty(
        name="Invert Direction",
        description="Reverse the blur direction (flips the viewport arrow)",
        default=False,
        update=_mbv_update,
    )
    priority: IntProperty(
        name="Priority",
        description="Evaluation order (higher priority volumes are applied after lower ones)",
        default=0,
        min=-1000,
        max=1000,
        update=_mbv_update,
    )
    receiver_collection: PointerProperty(
        name="Collection",
        description="Restrict which objects are affected by this motion blur volume",
        type=bpy.types.Collection,
        update=_mbv_update,
    )
    linking_mode: EnumProperty(
        name="Linking Mode",
        description="Include or exclude objects in the specified collection",
        items=(
            ('INCLUDE', "Include", "Only affect objects inside the collection", 0),
            ('EXCLUDE', "Exclude", "Affect all objects except those inside the collection", 1),
        ),
        default='INCLUDE',
        update=_mbv_update,
    )


class OBJECT_OT_motion_blur_volume_add(Operator):
    """Add a Static Motion Blur Volume (sphere with direction arrow)"""
    bl_idname = "object.motion_blur_volume_add"
    bl_label = "Motion Blur Volume"
    bl_options = {'REGISTER', 'UNDO'}

    @classmethod
    def poll(cls, context):
        return context.scene is not None

    def execute(self, context):
        scene = context.scene
        view_layer = context.view_layer

        if context.active_object and context.active_object.mode != 'OBJECT':
            bpy.ops.object.mode_set(mode='OBJECT')

        for ob in view_layer.objects:
            ob.select_set(False)

        ob = bpy.data.objects.new("MotionBlurVolume", None)
        ob.empty_display_type = 'MOTION_BLUR'
        ob.empty_display_size = 1.0
        ob.location = scene.cursor.location.copy()
        ob.rotation_euler = (1.5707963, 0.0, 0.0)  # Horizontal arrow (+Z -> -Y forward) by default

        # Always place directly in root Scene Collection.
        scene.collection.objects.link(ob)

        # Materialize IDProperty group so C++ overlay/renderer immediately sees defaults.
        mbv = ob.motion_blur_volume
        mbv.shape = 'SPHERE'
        mbv.direction_mode = 'DIRECTIONAL'
        mbv.blend_mode = 'ADDITIVE'
        mbv.strength = 0.20
        mbv.inner_radius = 0.50
        mbv.falloff = 1.0
        mbv.invert_direction = False
        mbv.priority = 0
        mbv.linking_mode = 'INCLUDE'

        space_data = context.space_data
        if space_data and space_data.type == 'VIEW_3D' and space_data.local_view:
            ob.local_view_set(space_data, True)

        ob.select_set(True)
        view_layer.objects.active = ob
        ob.update_tag()
        return {'FINISHED'}


classes = (
    MotionBlurVolumeSettings,
    OBJECT_OT_motion_blur_volume_add,
)


def register():
    bpy.types.Object.motion_blur_volume = PointerProperty(
        name="Motion Blur Volume",
        description="Static Motion Blur Volume settings",
        type=MotionBlurVolumeSettings,
    )


def unregister():
    if hasattr(bpy.types.Object, "motion_blur_volume"):
        del bpy.types.Object.motion_blur_volume
