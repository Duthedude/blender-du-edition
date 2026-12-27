# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

from bpy.types import Menu, Panel
from bpy.app.translations import contexts as i18n_contexts
from rna_prop_ui import PropertyPanel
from bpy_extras.node_utils import find_node_input
from bl_ui.space_properties import PropertiesAnimationMixin


def _is_cycles_actually_active(context):
    """Return True only when Cycles is genuinely active (not Material Preview / EEVEE)."""
    if context.scene.render.engine != 'CYCLES':
        return False
    screen = getattr(context, "screen", None)
    if screen is not None:
        has_rendered = False
        has_material = False
        for area in screen.areas:
            if area.type == 'VIEW_3D':
                for space in area.spaces:
                    if space.type == 'VIEW_3D':
                        st = space.shading.type
                        if st == 'RENDERED':
                            has_rendered = True
                        elif st == 'MATERIAL':
                            has_material = True
        if has_material and not has_rendered:
            return False
    return True


def _draw_ve_header_actions(layout, override_enum, allow_remove=True):
    row = layout.row(align=True)
    op_reset = row.operator("world.visual_env_reset_override", text="", icon='LOOP_BACK', emboss=False)
    op_reset.override = override_enum
    if allow_remove:
        op_remove = row.operator("world.visual_env_remove_override", text="", icon='X', emboss=False)
        op_remove.override = override_enum


class WorldButtonsPanel:
    bl_space_type = 'PROPERTIES'
    bl_region_type = 'WINDOW'
    bl_context = "world"

    @classmethod
    def poll(cls, context):
        return context.world is not None


class WORLD_PT_context_world(WorldButtonsPanel, Panel):
    bl_label = ""
    bl_options = {'HIDE_HEADER'}

    @classmethod
    def poll(cls, context):
        return True

    def draw(self, context):
        layout = self.layout
        scene = context.scene
        world = context.world
        space = context.space_data

        if scene:
            layout.template_ID(scene, "world", new="world.new")
        elif world:
            layout.template_ID(space, "pin_id")

        if world is not None:
            row = layout.row(align=True)
            row.scale_y = 1.15
            row.menu("WORLD_MT_ve_add_override", text="Add Override", icon='ADD')


class WORLD_MT_ve_add_sky(Menu):
    bl_label = "Sky"

    def draw(self, context):
        layout = self.layout
        ve = context.world.visual_environment
        items = (
            ("PBS_SKY", "Physically Based Sky", 'LIGHT_SUN', ve.has_pbs_sky),
            ("CLOUD_LAYER", "Cloud Layer", 'MOD_NOISE', ve.has_cloud_layer),
            ("VOL_CLOUDS", "Volumetric Clouds", 'VOLUME_DATA', ve.has_volumetric_clouds),
        )
        for enum_id, label, icon, active in items:
            row = layout.row()
            row.enabled = not active
            op = row.operator(
                "world.visual_env_add_override",
                text=label,
                icon='CHECKMARK' if active else icon,
            )
            op.override = enum_id


class WORLD_MT_ve_add_fog(Menu):
    bl_label = "Fog"

    def draw(self, context):
        layout = self.layout
        ve = context.world.visual_environment
        items = (
            ("FOG", "Fog", 'FORCE_VORTEX', ve.has_fog),
            ("LINEAR_FOG", "Linear Fog", 'IPO_LINEAR', ve.has_linear_fog),
        )
        for enum_id, label, icon, active in items:
            row = layout.row()
            row.enabled = not active
            op = row.operator(
                "world.visual_env_add_override",
                text=label,
                icon='CHECKMARK' if active else icon,
            )
            op.override = enum_id


class WORLD_MT_ve_add_settings(Menu):
    bl_label = "Settings"

    def draw(self, context):
        layout = self.layout
        ve = context.world.visual_environment
        items = (
            ("SUN_SETTINGS", "Sun & Shadows", 'LIGHT_SUN', ve.has_sun_settings),
            ("PROBE_DISPLAY", "Light Probe & Display", 'LIGHTPROBE_SPHERE', ve.has_probe_display),
            ("CUSTOM_NODES", "Custom Nodes", 'NODE_COMPOSITING', ve.has_custom_nodes),
        )
        for enum_id, label, icon, active in items:
            row = layout.row()
            row.enabled = not active
            op = row.operator(
                "world.visual_env_add_override",
                text=label,
                icon='CHECKMARK' if active else icon,
            )
            op.override = enum_id


class WORLD_MT_ve_add_override(Menu):
    bl_label = "Add Override"

    def draw(self, _context):
        layout = self.layout
        layout.menu("WORLD_MT_ve_add_sky", text="Sky", icon='WORLD')
        layout.menu("WORLD_MT_ve_add_fog", text="Fog", icon='MOD_FLUIDSIM')
        layout.menu("WORLD_MT_ve_add_settings", text="Settings", icon='PREFERENCES')


class WORLD_PT_ve_visual_env(WorldButtonsPanel, Panel):
    bl_label = "Visual Environment"

    @classmethod
    def poll(cls, context):
        return context.world is not None

    def draw_header(self, context):
        self.layout.prop(context.world.visual_environment, "use_visual_env", text="")

    def draw_header_preset(self, _context):
        _draw_ve_header_actions(self.layout, "VISUAL_ENV", allow_remove=False)

    def draw(self, context):
        ve = context.world.visual_environment
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = ve.use_visual_env

        col = layout.column(align=True)
        col.prop(ve, "sky_type")


class WORLD_PT_ve_pbs_sky(WorldButtonsPanel, Panel):
    bl_label = "Physically Based Sky"

    @classmethod
    def poll(cls, context):
        return context.world and context.world.visual_environment.has_pbs_sky

    def draw_header_preset(self, _context):
        _draw_ve_header_actions(self.layout, "PBS_SKY")

    def draw(self, context):
        ve = context.world.visual_environment
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = ve.use_visual_env and ve.sky_type == 'PHYSICALLY_BASED'

        col = layout.column(align=True)
        col.prop(ve, "pbs_model")
        col.prop(ve, "pbs_exposure")
        col.prop(ve, "pbs_tint_sun_from_sky")

        if ve.pbs_model == 'CUSTOM':
            col = layout.column(align=True)
            col.prop(ve, "pbs_air_density")
            col.prop(ve, "pbs_air_max_altitude")
            col.prop(ve, "pbs_air_tint")

        col = layout.column(align=True)
        col.prop(ve, "pbs_aerosol_density")
        col.prop(ve, "pbs_aerosol_tint")
        col.prop(ve, "pbs_aerosol_anisotropy")
        if ve.pbs_model != 'EARTH_SIMPLE':
            col.prop(ve, "pbs_aerosol_max_altitude")
            col.prop(ve, "pbs_ozone_density")

        col = layout.column(align=True)
        col.prop(ve, "pbs_horizon_tint")
        col.prop(ve, "pbs_zenith_tint")
        col.prop(ve, "pbs_horizon_zenith_shift")


class WORLD_PT_ve_pbs_sky_advanced(WorldButtonsPanel, Panel):
    bl_label = "Advanced"
    bl_options = {'DEFAULT_CLOSED'}
    bl_parent_id = "WORLD_PT_ve_pbs_sky"

    @classmethod
    def poll(cls, context):
        return context.world and context.world.visual_environment.has_pbs_sky

    def draw(self, context):
        ve = context.world.visual_environment
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = ve.use_visual_env and ve.sky_type == 'PHYSICALLY_BASED'

        col = layout.column(align=True)
        col.prop(ve, "pbs_color_saturation")
        col.prop(ve, "pbs_alpha_saturation")
        col.prop(ve, "pbs_alpha_multiplier")

        col = layout.column(align=True)
        col.prop(ve, "pbs_use_sun_disc")
        sub = col.column(align=True)
        sub.active = ve.pbs_use_sun_disc
        sub.prop(ve, "pbs_sun_intensity")
        col.prop(ve, "pbs_altitude")
        col.prop(ve, "pbs_ground_color")


class WORLD_PT_ve_cloud_layer(WorldButtonsPanel, Panel):
    bl_label = "Cloud Layer"

    @classmethod
    def poll(cls, context):
        return context.world and context.world.visual_environment.has_cloud_layer

    def draw_header(self, context):
        self.layout.prop(context.world.visual_environment, "use_cloud_layer", text="")

    def draw_header_preset(self, _context):
        _draw_ve_header_actions(self.layout, "CLOUD_LAYER")

    def draw(self, context):
        ve = context.world.visual_environment
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = ve.use_visual_env and ve.use_cloud_layer

        col = layout.column(align=True)
        col.prop(ve, "cl_coverage")
        col.prop(ve, "cl_opacity")
        col.prop(ve, "cl_scale")
        col.prop(ve, "cl_softness")
        col.prop(ve, "cl_tint")
        col.prop(ve, "cl_shadow_tint")


class WORLD_PT_ve_cloud_layer_advanced(WorldButtonsPanel, Panel):
    bl_label = "Advanced"
    bl_options = {'DEFAULT_CLOSED'}
    bl_parent_id = "WORLD_PT_ve_cloud_layer"

    @classmethod
    def poll(cls, context):
        return context.world and context.world.visual_environment.has_cloud_layer

    def draw(self, context):
        ve = context.world.visual_environment
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = ve.use_visual_env and ve.use_cloud_layer

        col = layout.column(align=True)
        col.prop(ve, "cl_altitude")
        col.prop(ve, "cl_wind_speed")
        col.prop(ve, "cl_wind_dir")


class WORLD_PT_ve_vol_clouds(WorldButtonsPanel, Panel):
    bl_label = "Volumetric Clouds"

    @classmethod
    def poll(cls, context):
        return context.world and context.world.visual_environment.has_volumetric_clouds

    def draw_header(self, context):
        self.layout.prop(context.world.visual_environment, "use_volumetric_clouds", text="")

    def draw_header_preset(self, _context):
        _draw_ve_header_actions(self.layout, "VOL_CLOUDS")

    def draw(self, context):
        ve = context.world.visual_environment
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        cycles_active = _is_cycles_actually_active(context)
        if cycles_active:
            layout.label(text="Cycles is on, EEVEE required.", icon='INFO')

        col = layout.column(align=True)
        col.active = ve.use_volumetric_clouds and not cycles_active
        col.prop(ve, "vc_coverage")
        col.prop(ve, "vc_density")
        col.prop(ve, "vc_bottom_altitude")
        col.prop(ve, "vc_thickness")
        col.prop(ve, "vc_sun_light")
        col.prop(ve, "vc_ambient_light")


class WORLD_PT_ve_vol_clouds_advanced(WorldButtonsPanel, Panel):
    bl_label = "Advanced"
    bl_options = {'DEFAULT_CLOSED'}
    bl_parent_id = "WORLD_PT_ve_vol_clouds"

    @classmethod
    def poll(cls, context):
        return context.world and context.world.visual_environment.has_volumetric_clouds

    def draw(self, context):
        ve = context.world.visual_environment
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = ve.use_volumetric_clouds and not _is_cycles_actually_active(context)

        col = layout.column(align=True)
        col.prop(ve, "vc_wind_speed")
        col.prop(ve, "vc_wind_dir")
        col.prop(ve, "vc_shape_scale")
        col.prop(ve, "vc_detail_scale")
        col.prop(ve, "vc_steps")


class WORLD_PT_ve_fog(WorldButtonsPanel, Panel):
    bl_label = "Fog"

    @classmethod
    def poll(cls, context):
        return context.world and context.world.visual_environment.has_fog

    def draw_header(self, context):
        self.layout.prop(context.world.visual_environment, "use_fog", text="")

    def draw_header_preset(self, _context):
        _draw_ve_header_actions(self.layout, "FOG")

    def draw(self, context):
        world = context.world
        ve = world.visual_environment
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = ve.use_fog

        col = layout.column(align=True)
        col.prop(ve, "fog_mode")
        col.prop(ve, "fog_color")

        if ve.fog_mode == 'MIST':
            col.prop(world.mist_settings, "start")
            col.prop(world.mist_settings, "depth")
            col.prop(world.mist_settings, "falloff")
        else:
            col.prop(ve, "fog_density")
            col.prop(ve, "fog_start")
            col.prop(ve, "fog_end")
            if ve.fog_mode == 'VOLUMETRIC':
                col.prop(ve, "fog_anisotropy")


class WORLD_PT_ve_fog_advanced(WorldButtonsPanel, Panel):
    bl_label = "Advanced"
    bl_options = {'DEFAULT_CLOSED'}
    bl_parent_id = "WORLD_PT_ve_fog"

    @classmethod
    def poll(cls, context):
        return context.world and context.world.visual_environment.has_fog

    def draw(self, context):
        ve = context.world.visual_environment
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = ve.use_fog

        col = layout.column(align=True)
        col.prop(ve, "fog_base_height")
        col.prop(ve, "fog_max_height")
        col.prop(ve, "fog_clamp_sun_safe")
        sub = col.column(align=True)
        sub.active = ve.fog_clamp_sun_safe
        sub.prop(ve, "fog_max_distance")
        col.prop(ve, "fog_sun_inscatter")


class WORLD_PT_ve_linear_fog(WorldButtonsPanel, Panel):
    bl_label = "Linear Fog"

    @classmethod
    def poll(cls, context):
        return context.world and context.world.visual_environment.has_linear_fog

    def draw_header(self, context):
        self.layout.prop(context.world.visual_environment, "use_linear_fog", text="")

    def draw_header_preset(self, _context):
        _draw_ve_header_actions(self.layout, "LINEAR_FOG")

    def draw(self, context):
        ve = context.world.visual_environment
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = ve.use_linear_fog

        col = layout.column(align=True)
        col.prop(ve, "lfog_color")
        col.prop(ve, "lfog_start")
        col.prop(ve, "lfog_end")
        col.prop(ve, "lfog_opacity")
        col.prop(ve, "lfog_affect_sky")


class WORLD_PT_ve_sun_settings(WorldButtonsPanel, Panel):
    bl_label = "Sun & Shadows"

    @classmethod
    def poll(cls, context):
        return context.world and context.world.visual_environment.has_sun_settings

    def draw_header_preset(self, _context):
        _draw_ve_header_actions(self.layout, "SUN_SETTINGS")

    def draw(self, context):
        world = context.world
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        cycles_active = _is_cycles_actually_active(context)
        if cycles_active:
            layout.label(text="Cycles is on, EEVEE required.", icon='INFO')

        col = layout.column(align=True)
        col.active = not cycles_active
        col.prop(world, "sun_threshold", text="Threshold")
        col.prop(world, "sun_angle", text="Angle")
        col.prop(world, "use_sun_shadow", text="Cast Shadow")
        sub = col.column(align=True)
        sub.active = world.use_sun_shadow
        sub.prop(world, "use_sun_shadow_jitter", text="Jitter")
        if world.use_sun_shadow_jitter:
            sub.prop(world, "sun_shadow_jitter_overblur", text="Overblur")
        sub.prop(world, "sun_shadow_filter_radius", text="Filter")
        sub.prop(world, "sun_shadow_maximum_resolution", text="Resolution Limit")


class WORLD_PT_ve_probe_display(WorldButtonsPanel, Panel):
    bl_label = "Light Probe & Display"

    @classmethod
    def poll(cls, context):
        return context.world and context.world.visual_environment.has_probe_display

    def draw_header_preset(self, _context):
        _draw_ve_header_actions(self.layout, "PROBE_DISPLAY")

    def draw(self, context):
        world = context.world
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        col = layout.column(align=True)
        col.prop(world, "probe_resolution", text="Probe Resolution")
        col.prop(world, "color", text="Viewport Color")

        if hasattr(world, "cycles_visibility"):
            vis = world.cycles_visibility
            col = layout.column(align=True)
            col.label(text="Ray Visibility (Cycles)")
            col.prop(vis, "camera")
            col.prop(vis, "diffuse")
            col.prop(vis, "glossy")
            col.prop(vis, "transmission")
            col.prop(vis, "scatter")

        if hasattr(world, "cycles"):
            cw = world.cycles
            col = layout.column(align=True)
            col.label(text="Sampling (Cycles)")
            col.prop(cw, "sampling_method", text="Surface")
            col.prop(cw, "volume_sampling", text="Volume")
            col.prop(cw, "volume_interpolation", text="Interpolation")
            col.prop_search(world, "lightgroup", context.view_layer, "lightgroups", text="Light Group")


class WORLD_PT_ve_custom_nodes(WorldButtonsPanel, Panel):
    bl_label = "Custom Nodes"

    @classmethod
    def poll(cls, context):
        if not context.world:
            return False
        ve = context.world.visual_environment
        return ve.has_custom_nodes or ve.sky_type == 'CUSTOM'

    def draw_header_preset(self, context):
        ve = context.world.visual_environment
        _draw_ve_header_actions(self.layout, "CUSTOM_NODES", allow_remove=(ve.sky_type != 'CUSTOM'))

    def draw(self, context):
        world = context.world
        layout = self.layout
        layout.use_property_split = True

        ntree = world.node_tree
        target = 'CYCLES' if context.scene.render.engine == 'CYCLES' else 'EEVEE'
        node = ntree.get_output_node(target) if ntree else None

        if node:
            surf = find_node_input(node, "Surface")
            if surf:
                layout.label(text="Surface", icon='SHADING_RENDERED')
                layout.template_node_view(ntree, node, surf)
            if world.use_eevee_finite_volume and target == 'EEVEE':
                layout.operator("world.convert_volume_to_mesh", icon='WORLD', text="Convert Volume")
            vol = find_node_input(node, "Volume")
            if vol:
                layout.label(text="Volume", icon='VOLUME_DATA')
                layout.template_node_view(ntree, node, vol)
        else:
            layout.label(text="No output node")


class WORLD_PT_viewport_display(WorldButtonsPanel, Panel):
    """Kept unregistered in Properties; reused as a Shader Editor node panel by space_node.py."""
    bl_label = "Viewport Display"
    bl_options = {'DEFAULT_CLOSED'}
    bl_order = 10

    @classmethod
    def poll(cls, context):
        return context.world

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.prop(context.world, "color")


class WORLD_PT_animation(WorldButtonsPanel, PropertiesAnimationMixin, PropertyPanel, Panel):
    bl_options = {'DEFAULT_CLOSED'}
    bl_order = 90

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        world = context.world
        col = layout.column(align=True)
        col.label(text="World")
        self.draw_action_and_slot_selector(context, col, world)
        if node_tree := world.node_tree:
            col = layout.column(align=True)
            col.label(text="Shader Node Tree")
            self.draw_action_and_slot_selector(context, col, node_tree)


class WORLD_PT_custom_props(WorldButtonsPanel, PropertyPanel, Panel):
    bl_options = {'DEFAULT_CLOSED'}
    bl_order = 91
    _context_path = "world"
    _property_type = __import__("bpy").types.World


classes = (
    WORLD_PT_context_world,
    WORLD_MT_ve_add_sky,
    WORLD_MT_ve_add_fog,
    WORLD_MT_ve_add_settings,
    WORLD_MT_ve_add_override,
    WORLD_PT_ve_visual_env,
    WORLD_PT_ve_pbs_sky,
    WORLD_PT_ve_pbs_sky_advanced,
    WORLD_PT_ve_cloud_layer,
    WORLD_PT_ve_cloud_layer_advanced,
    WORLD_PT_ve_vol_clouds,
    WORLD_PT_ve_vol_clouds_advanced,
    WORLD_PT_ve_fog,
    WORLD_PT_ve_fog_advanced,
    WORLD_PT_ve_linear_fog,
    WORLD_PT_ve_sun_settings,
    WORLD_PT_ve_probe_display,
    WORLD_PT_ve_custom_nodes,
    WORLD_PT_animation,
    WORLD_PT_custom_props,
)

if __name__ == "__main__":  # only for live edit.
    from bpy.utils import register_class
    for cls in classes:
        register_class(cls)
