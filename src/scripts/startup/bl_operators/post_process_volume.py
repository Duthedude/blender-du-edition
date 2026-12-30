# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

import bpy
from bpy.props import (
    BoolProperty,
    EnumProperty,
    FloatProperty,
    FloatVectorProperty,
    IntProperty,
    PointerProperty,
    StringProperty,
)
from bpy.types import Menu, Operator, PropertyGroup


def _ppv_update(self, context):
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


class PostProcessVolumeSettings(PropertyGroup):
    is_global: BoolProperty(
        name="Is Global",
        description="Apply this volume everywhere in the scene regardless of camera position",
        default=False,
        update=_ppv_update,
    )
    shape: EnumProperty(
        name="Shape",
        description="Bounding volume shape used for camera proximity blending",
        items=(
            ('BOX', "Box", "Box collider aligned to object axes", 0),
            ('SPHERE', "Sphere", "Spherical collider centered on the object", 1),
        ),
        default='BOX',
        update=_ppv_update,
    )
    size: FloatVectorProperty(
        name="Size",
        description="Inner full-weight bounding box dimensions (or sphere diameter)",
        size=3,
        default=(6.0, 6.0, 4.0),
        min=0.1,
        soft_max=200.0,
        subtype='XYZ_LENGTH',
        update=_ppv_update,
    )
    blend_distance: FloatProperty(
        name="Blend Distance",
        description="Outer fade distance outside the collider where overrides smoothly blend from global settings",
        default=1.5,
        min=0.0,
        soft_max=50.0,
        subtype='DISTANCE',
        update=_ppv_update,
    )
    weight: FloatProperty(
        name="Weight",
        description="Maximum blend weight of this volume when the camera is inside it",
        default=1.0,
        min=0.0,
        max=1.0,
        subtype='FACTOR',
        update=_ppv_update,
    )
    priority: IntProperty(
        name="Priority",
        description="Evaluation order when multiple volumes overlap (higher priority overrides lower)",
        default=0,
        min=-1000,
        max=1000,
        update=_ppv_update,
    )


def _get_vol_overrides(ob):
    from bl_ui.properties_post_processing import VOLUME_OVERRIDE_SPECS, _OVERRIDES_PROP
    if ob is None:
        return []
    raw = ob.get(_OVERRIDES_PROP, "")
    return [tok for tok in str(raw).split(",") if tok in VOLUME_OVERRIDE_SPECS and VOLUME_OVERRIDE_SPECS[tok].get("toggle")]


def _set_vol_overrides(ob, items):
    from bl_ui.properties_post_processing import _OVERRIDES_PROP
    ob[_OVERRIDES_PROP] = ",".join(items)


class OBJECT_OT_post_process_volume_add(Operator):
    """Add a Local Post-Processing Volume (Unity-style Box/Sphere override zone)"""
    bl_idname = "object.post_process_volume_add"
    bl_label = "Post-Processing Volume"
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

        ob = bpy.data.objects.new("PostProcessVolume", None)
        ob.empty_display_type = 'POST_PROCESS'
        ob.empty_display_size = 1.0
        ob.location = scene.cursor.location.copy()

        scene.collection.objects.link(ob)

        # Materialize IDProperty defaults so C++ overlay & volume blender always see exact values.
        ppv = ob.post_process_volume
        ppv.is_global = False
        ppv.shape = 'BOX'
        ppv.size = (6.0, 6.0, 4.0)
        ppv.blend_distance = 1.5
        ppv.weight = 1.0
        ppv.priority = 0
        ob["_post_processing_overrides"] = ""

        space_data = context.space_data
        if space_data and space_data.type == 'VIEW_3D' and space_data.local_view:
            ob.local_view_set(space_data, True)

        ob.select_set(True)
        view_layer.objects.active = ob
        ob.update_tag()
        return {'FINISHED'}


class OBJECT_OT_pp_volume_add_override(Operator):
    """Add a Post-Processing Override to the active Local Volume"""
    bl_idname = "object.pp_volume_add_override"
    bl_label = "Add Volume Override"
    bl_options = {'REGISTER', 'UNDO'}

    override_id: StringProperty(name="Override ID")

    @classmethod
    def poll(cls, context):
        ob = context.object
        return ob is not None and ob.type == 'EMPTY' and ob.empty_display_type == 'POST_PROCESS'

    def execute(self, context):
        from bl_ui.properties_post_processing import (
            VOLUME_OVERRIDE_SPECS,
            _pp_materialize_override,
            _tag_redraw_context,
        )
        ob = context.object
        spec = VOLUME_OVERRIDE_SPECS.get(self.override_id)
        if spec is None or not spec.get("toggle"):
            return {'CANCELLED'}

        items = _get_vol_overrides(ob)
        if self.override_id not in items:
            items.append(self.override_id)
            _set_vol_overrides(ob, items)

        pp = ob.post_processing
        _pp_materialize_override(pp, self.override_id)
        setattr(pp, spec["toggle"], True)
        ob.update_tag()
        _tag_redraw_context(context)
        return {'FINISHED'}


class OBJECT_OT_pp_volume_remove_override(Operator):
    """Remove a Post-Processing Override from the active Local Volume"""
    bl_idname = "object.pp_volume_remove_override"
    bl_label = "Remove Volume Override"
    bl_options = {'REGISTER', 'UNDO'}

    override_id: StringProperty(name="Override ID")

    @classmethod
    def poll(cls, context):
        ob = context.object
        return ob is not None and ob.type == 'EMPTY' and ob.empty_display_type == 'POST_PROCESS'

    def execute(self, context):
        from bl_ui.properties_post_processing import (
            VOLUME_OVERRIDE_SPECS,
            _tag_redraw_context,
        )
        ob = context.object
        spec = VOLUME_OVERRIDE_SPECS.get(self.override_id)
        if spec is not None and spec.get("toggle") and hasattr(ob, "post_processing"):
            setattr(ob.post_processing, spec["toggle"], False)
        items = [tok for tok in _get_vol_overrides(ob) if tok != self.override_id]
        _set_vol_overrides(ob, items)
        ob.update_tag()
        _tag_redraw_context(context)
        return {'FINISHED'}


class OBJECT_OT_pp_volume_reset_override(Operator):
    """Reset a Post-Processing Override on the active Local Volume to defaults"""
    bl_idname = "object.pp_volume_reset_override"
    bl_label = "Reset Volume Override"
    bl_options = {'REGISTER', 'UNDO'}

    override_id: StringProperty(name="Override ID")

    @classmethod
    def poll(cls, context):
        ob = context.object
        return ob is not None and ob.type == 'EMPTY' and ob.empty_display_type == 'POST_PROCESS'

    def execute(self, context):
        from bl_ui.properties_post_processing import (
            _reset_override_props_on_pp,
            _tag_redraw_context,
        )
        ob = context.object
        _reset_override_props_on_pp(ob.post_processing, self.override_id)
        ob.update_tag()
        _tag_redraw_context(context)
        return {'FINISHED'}


def _draw_vol_cat_menu(layout, ob, category, sort_by_label=False):
    from bl_ui.properties_post_processing import VOLUME_OVERRIDE_SPECS
    active = set(_get_vol_overrides(ob))
    entries = [
        (oid, spec)
        for oid, spec in VOLUME_OVERRIDE_SPECS.items()
        if spec.get("category") == category and spec.get("toggle")
    ]
    if sort_by_label:
        entries.sort(key=lambda pair: pair[1]["label"])
    for oid, spec in entries:
        already = oid in active
        row = layout.row()
        row.enabled = not already
        icon = 'CHECKMARK' if already else spec["icon"]
        op = row.operator("object.pp_volume_add_override", text=spec["label"], icon=icon)
        op.override_id = oid


class POST_PROCESS_VOLUME_MT_add_lighting(Menu):
    bl_label = "Lighting"

    def draw(self, context):
        _draw_vol_cat_menu(self.layout, context.object, "LIGHTING")


class POST_PROCESS_VOLUME_MT_add_ray_tracing(Menu):
    bl_label = "Ray Tracing"

    def draw(self, context):
        _draw_vol_cat_menu(self.layout, context.object, "RAY_TRACING")


class POST_PROCESS_VOLUME_MT_add_post_processing(Menu):
    bl_label = "Post-processing"

    def draw(self, context):
        _draw_vol_cat_menu(self.layout, context.object, "POST_PROCESSING", sort_by_label=True)


class POST_PROCESS_VOLUME_MT_add_rendering(Menu):
    bl_label = "Rendering"

    def draw(self, context):
        _draw_vol_cat_menu(self.layout, context.object, "RENDERING")


class POST_PROCESS_VOLUME_MT_add_override(Menu):
    bl_label = "Add Override"

    def draw(self, _context):
        layout = self.layout
        layout.menu("POST_PROCESS_VOLUME_MT_add_lighting", text="Lighting", icon='LIGHT')
        layout.menu("POST_PROCESS_VOLUME_MT_add_ray_tracing", text="Ray Tracing", icon='OUTLINER_OB_LIGHTPROBE')
        layout.menu("POST_PROCESS_VOLUME_MT_add_post_processing", text="Post-processing", icon='SHADERFX')
        layout.menu("POST_PROCESS_VOLUME_MT_add_rendering", text="Rendering", icon='SHADING_RENDERED')


classes = (
    PostProcessVolumeSettings,
    OBJECT_OT_post_process_volume_add,
    OBJECT_OT_pp_volume_add_override,
    OBJECT_OT_pp_volume_remove_override,
    OBJECT_OT_pp_volume_reset_override,
    POST_PROCESS_VOLUME_MT_add_lighting,
    POST_PROCESS_VOLUME_MT_add_ray_tracing,
    POST_PROCESS_VOLUME_MT_add_post_processing,
    POST_PROCESS_VOLUME_MT_add_rendering,
    POST_PROCESS_VOLUME_MT_add_override,
)


def register():
    bpy.types.Object.post_process_volume = PointerProperty(
        name="Post-Processing Volume",
        description="Local/Global Post-Processing Volume settings",
        type=PostProcessVolumeSettings,
    )


def unregister():
    if hasattr(bpy.types.Object, "post_process_volume"):
        del bpy.types.Object.post_process_volume
