# SPDX-FileCopyrightText: 2009-2023 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

from bpy.types import Panel
from bpy.app.translations import contexts as i18n_contexts
from bl_ui.properties_material import (
    draw_decal_advanced,
    draw_decal_base,
    draw_decal_mask_emission,
    draw_decal_normal_height,
    draw_decal_projection_settings,
)


class DataButtonsPanel:
    bl_space_type = 'PROPERTIES'
    bl_region_type = 'WINDOW'
    bl_context = "data"

    @classmethod
    def poll(cls, context):
        ob = context.object
        return (ob and ob.type == 'EMPTY')


class DATA_PT_empty(DataButtonsPanel, Panel):
    bl_label = "Empty"
    bl_translation_context = i18n_contexts.id_id

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True

        ob = context.object

        layout.prop(ob, "empty_display_type", text="Display As")
        if ob.empty_display_type not in {'DECAL', 'MOTION_BLUR', 'LOCAL_FOG', 'POST_PROCESS'}:
            layout.prop(ob, "empty_display_size", text="Size")

        if ob.empty_display_type == 'IMAGE':
            col = layout.column(align=True)
            col.prop(ob, "empty_image_offset", text="Offset X", index=0)
            col.prop(ob, "empty_image_offset", text="Y", index=1)

            col = layout.column()
            depth_row = col.row()
            depth_row.enabled = not ob.show_in_front
            depth_row.prop(ob, "empty_image_depth", text="Depth", expand=True)
            col.row().prop(ob, "empty_image_side", text="Side", expand=True)

            col = layout.column(heading="Show In", align=True)
            col.prop(ob, "show_empty_image_orthographic", text="Orthographic")
            col.prop(ob, "show_empty_image_perspective", text="Perspective")
            col.prop(ob, "show_empty_image_only_axis_aligned", text="Only Axis Aligned")

            col = layout.column(align=False, heading="Opacity")
            col.use_property_decorate = False
            row = col.row(align=True)
            sub = row.row(align=True)
            sub.prop(ob, "use_empty_image_alpha", text="")
            sub = sub.row(align=True)
            sub.active = ob.use_empty_image_alpha
            sub.prop(ob, "color", text="", index=3, slider=True)
            row.prop_decorator(ob, "color", index=3)


class DATA_PT_empty_image(DataButtonsPanel, Panel):
    bl_label = "Image"

    @classmethod
    def poll(cls, context):
        ob = context.object
        return (ob and ob.type == 'EMPTY' and ob.empty_display_type == 'IMAGE')

    def draw(self, context):
        layout = self.layout
        ob = context.object
        layout.template_ID(ob, "data", open="image.open", unlink="object.unlink_data")
        layout.separator()
        layout.template_image(ob, "data", ob.image_user, compact=True)


def _active_decal_mat(context):
    ob = context.object
    if not (ob and ob.type == 'EMPTY' and ob.empty_display_type == 'DECAL' and ob.decal_projector):
        return None
    mat = ob.decal_projector.material
    if mat and mat.is_decal and mat.decal_settings:
        return mat
    return None


class DATA_PT_decal_projector(DataButtonsPanel, Panel):
    bl_label = "Decal Projector"

    @classmethod
    def poll(cls, context):
        ob = context.object
        return (ob and ob.type == 'EMPTY' and ob.empty_display_type == 'DECAL' and ob.decal_projector)

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        dp = context.object.decal_projector
        wm = context.window_manager

        split = layout.split(factor=0.4, align=True)
        row_lbl = split.row()
        row_lbl.alignment = 'RIGHT'
        row_lbl.label(text="Material")
        split.template_ID(dp, "material", new="material.decal_new")

        row_se = layout.row(align=True)
        row_se.operator("object.decal_open_shader_editor", text="Edit in Shader Editor", icon='NODETREE')
        mat_check = dp.material
        if mat_check is not None and getattr(mat_check, "decal_uses_shader_nodes", False):
            row_sn = layout.row(align=True)
            row_sn.use_property_split = False
            row_sn.label(text="Driven by Shader Editor", icon='INFO')
            row_sn.operator("material.decal_reset_shader_nodes", text="Use Inspector", icon='LOOP_BACK')

        if hasattr(wm, "decal_gizmo_mode"):
            row = layout.row(align=True)
            row.prop(wm, "decal_gizmo_mode", text="Gizmo", expand=True)

        layout.separator(factor=0.4)
        col = layout.column(align=True)
        col.prop(dp, "size")
        layout.separator(factor=0.4)
        col = layout.column(align=True)
        col.prop(dp, "pivot_offset", text="Pivot")

        layout.separator(factor=0.4)
        col = layout.column(align=True)
        col.prop(dp, "opacity", slider=True)
        col.prop(dp, "draw_order", text="Order")

        mat = dp.material
        if mat is not None:
            layout.separator(factor=0.6)
            if mat.is_decal and mat.decal_settings:
                draw_decal_base(layout, mat.decal_settings)
            else:
                box = layout.box()
                box.use_property_split = False
                row = box.row(align=True)
                row.label(text="Material is not a Decal", icon='INFO')
                row.prop(mat, "is_decal", text="Mark as Decal", toggle=True)


class DATA_PT_decal_projection(DataButtonsPanel, Panel):
    bl_label = "Projection & Fading"
    bl_parent_id = "DATA_PT_decal_projector"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        ob = context.object
        return (ob and ob.type == 'EMPTY' and ob.empty_display_type == 'DECAL' and ob.decal_projector)

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        dp = context.object.decal_projector
        mat = _active_decal_mat(context)
        if mat is not None:
            draw_decal_projection_settings(layout, mat.decal_settings)
            layout.separator(factor=0.6)

        col = layout.column(align=True)
        col.prop(dp, "uv_scale")
        layout.separator(factor=0.4)
        col = layout.column(align=True)
        col.prop(dp, "uv_bias")
        layout.separator(factor=0.4)
        layout.prop(dp, "scale_mode")

        layout.separator(factor=0.6)
        col = layout.column(align=True)
        col.prop(dp, "edge_fade", slider=True)
        col.prop(dp, "start_angle_fade", text="Angle Start")
        col.prop(dp, "end_angle_fade", text="Angle End")

        layout.separator(factor=0.4)
        col = layout.column(align=True)
        col.prop(dp, "draw_distance", text="Draw Distance")
        sub = col.column(align=True)
        sub.active = dp.draw_distance > 0.0
        sub.prop(dp, "fade_scale", text="Fade Scale", slider=True)


class DATA_PT_decal_normal_height(DataButtonsPanel, Panel):
    bl_label = "Normal & Height"
    bl_parent_id = "DATA_PT_decal_projector"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        return _active_decal_mat(context) is not None

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        draw_decal_normal_height(layout, _active_decal_mat(context).decal_settings)


class DATA_PT_decal_mask_emission(DataButtonsPanel, Panel):
    bl_label = "Mask & Emission"
    bl_parent_id = "DATA_PT_decal_projector"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        mat = _active_decal_mat(context)
        if mat is None:
            return False
        ds = mat.decal_settings
        return ds.affect_mask or ds.affect_emission

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        draw_decal_mask_emission(layout, _active_decal_mat(context).decal_settings)


class DATA_PT_decal_linking(DataButtonsPanel, Panel):
    bl_label = "Linking & Layers"
    bl_parent_id = "DATA_PT_decal_projector"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        ob = context.object
        return (ob and ob.type == 'EMPTY' and ob.empty_display_type == 'DECAL' and ob.decal_projector)

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        dp = context.object.decal_projector
        layout.prop(dp, "receiver_collection", text="Collection")
        sub = layout.column()
        sub.active = dp.receiver_collection is not None
        sub.prop(dp, "linking_mode", text="Mode", expand=True)

        layout.separator(factor=0.6)
        layout.prop(dp, "use_object_layer_mask")
        if dp.use_object_layer_mask:
            box = layout.box()
            box.use_property_split = False
            col = box.column(align=True)
            col.label(text="Layers")
            grid = col.grid_flow(columns=8, even_columns=True, align=True)
            for i in range(16):
                grid.prop(dp, "object_layers", index=i, text=str(i), toggle=True)
            layout.prop(dp, "object_layer_mask", text="Mask")


class DATA_PT_decal_advanced(DataButtonsPanel, Panel):
    bl_label = "Advanced"
    bl_parent_id = "DATA_PT_decal_projector"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        return _active_decal_mat(context) is not None

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        draw_decal_advanced(layout, _active_decal_mat(context).decal_settings)


class DATA_PT_motion_blur_volume(DataButtonsPanel, Panel):
    bl_label = "Motion Blur Volume"

    @classmethod
    def poll(cls, context):
        ob = context.object
        return (ob and ob.type == 'EMPTY' and ob.empty_display_type == 'MOTION_BLUR' and hasattr(ob, "motion_blur_volume"))

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        scene = context.scene
        if scene and not scene.render.use_motion_blur:
            box = layout.box()
            box.use_property_split = False
            row = box.row(align=True)
            row.label(text="Enable Motion Blur override to activate.", icon='INFO')
            row.prop(scene.render, "use_motion_blur", text="Enable", toggle=True)

        mbv = context.object.motion_blur_volume
        col = layout.column(align=True)
        col.prop(mbv, "shape", expand=True)
        col.prop(mbv, "direction_mode", text="Direction")
        col.prop(mbv, "blend_mode", text="Blend Mode")

        layout.separator(factor=0.4)
        col = layout.column(align=True)
        col.prop(mbv, "strength")
        col.prop(mbv, "inner_radius", slider=True)
        col.prop(mbv, "falloff")
        col.prop(mbv, "priority")
        col.prop(mbv, "invert_direction")

        layout.separator(factor=0.6)
        col = layout.column(align=True)
        col.prop(mbv, "receiver_collection", text="Collection")
        sub = col.column(align=True)
        sub.active = mbv.receiver_collection is not None
        sub.prop(mbv, "linking_mode", text="Mode", expand=True)


class DATA_PT_local_volumetric_fog(DataButtonsPanel, Panel):
    bl_label = "Local Volumetric Fog"

    @classmethod
    def poll(cls, context):
        ob = context.object
        return (ob and ob.type == 'EMPTY' and ob.empty_display_type == 'LOCAL_FOG' and hasattr(ob, "local_volumetric_fog"))

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        lvf = context.object.local_volumetric_fog

        col = layout.column(align=True)
        col.prop(lvf, "shape", expand=True)
        layout.separator(factor=0.3)
        col = layout.column(align=True)
        col.prop(lvf, "size")
        col.prop(lvf, "blend_distance")
        col.prop(lvf, "height_falloff", slider=True)

        layout.separator(factor=0.5)
        col = layout.column(align=True)
        col.prop(lvf, "albedo", text="Albedo")
        col.prop(lvf, "density")
        col.prop(lvf, "ambient_intensity", text="Ambient")
        col.prop(lvf, "anisotropy", slider=True)

        layout.separator(factor=0.5)
        col = layout.column(align=False, heading="Lighting")
        row = col.row(align=True)
        row.prop(lvf, "receive_sun_light", text="")
        sub = row.row(align=True)
        sub.active = lvf.receive_sun_light
        sub.prop(lvf, "sun_intensity", text="Sun")

        row = col.row(align=True)
        row.prop(lvf, "receive_local_lights", text="")
        sub = row.row(align=True)
        sub.active = lvf.receive_local_lights
        sub.prop(lvf, "local_light_intensity", text="Local Lights")

        row = col.row(align=True)
        row.prop(lvf, "receive_shadows", text="")
        sub = row.row(align=True)
        sub.active = lvf.receive_shadows
        sub.prop(lvf, "shadow_dimmer", text="Shadows", slider=True)


class DATA_PT_local_volumetric_fog_advanced(DataButtonsPanel, Panel):
    bl_label = "Advanced"
    bl_parent_id = "DATA_PT_local_volumetric_fog"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        ob = context.object
        return (ob and ob.type == 'EMPTY' and ob.empty_display_type == 'LOCAL_FOG' and hasattr(ob, "local_volumetric_fog"))

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        lvf = context.object.local_volumetric_fog
        col = layout.column(align=True)
        col.prop(lvf, "sample_count", text="Samples")

        layout.separator(factor=0.4)
        col = layout.column(align=True)
        col.prop(lvf, "noise_strength", slider=True)
        sub = col.column(align=True)
        sub.active = lvf.noise_strength > 0.001
        sub.prop(lvf, "noise_scale")
        sub.prop(lvf, "noise_speed")


class DATA_PT_post_process_volume(DataButtonsPanel, Panel):
    bl_label = "Post-Processing Volume"

    @classmethod
    def poll(cls, context):
        ob = context.object
        return (
            ob
            and ob.type == 'EMPTY'
            and ob.empty_display_type == 'POST_PROCESS'
            and hasattr(ob, "post_process_volume")
        )

    def draw(self, context):
        from bl_ui.properties_post_processing import draw_local_volume_overrides

        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        ob = context.object
        ppv = ob.post_process_volume

        col = layout.column(align=True)
        col.prop(ppv, "is_global", text="Is Global")
        if not ppv.is_global:
            col.prop(ppv, "shape", expand=True)
            layout.separator(factor=0.3)
            col = layout.column(align=True)
            col.prop(ppv, "size")
            col.prop(ppv, "blend_distance")

        layout.separator(factor=0.3)
        col = layout.column(align=True)
        col.prop(ppv, "weight", slider=True)
        col.prop(ppv, "priority")

        layout.separator(factor=0.5)
        row = layout.row(align=True)
        row.scale_y = 1.15
        row.menu("POST_PROCESS_VOLUME_MT_add_override", text="Add Override", icon='ADD')

        draw_local_volume_overrides(layout, context, ob)


classes = (
    DATA_PT_empty,
    DATA_PT_empty_image,
    DATA_PT_decal_projector,
    DATA_PT_decal_projection,
    DATA_PT_decal_normal_height,
    DATA_PT_decal_mask_emission,
    DATA_PT_decal_linking,
    DATA_PT_decal_advanced,
    DATA_PT_motion_blur_volume,
    DATA_PT_local_volumetric_fog,
    DATA_PT_local_volumetric_fog_advanced,
    DATA_PT_post_process_volume,
)

if __name__ == "__main__":  # only for live edit.
    from bpy.utils import register_class
    for cls in classes:
        register_class(cls)
