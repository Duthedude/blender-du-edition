# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

from bpy.types import Menu, Panel, UIList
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

        col = layout.column(align=True)
        col.active = ve.use_volumetric_clouds
        col.prop(ve, "vc_preset", text="Preset")
        col.separator(factor=0.3)
        col.prop(ve, "vc_coverage", slider=True)
        col.prop(ve, "vc_density")
        col.prop(ve, "vc_bottom_altitude")
        col.prop(ve, "vc_thickness")

        col.separator(factor=0.4)
        col.prop(ve, "vc_anisotropy", slider=True)
        col.prop(ve, "vc_silver_intensity", slider=True)
        col.prop(ve, "vc_ms_multiplier", text="Multi-Scattering", slider=True)
        col.prop(ve, "vc_cloud_shadow_strength", text="Ground Shadows", slider=True)

        col.separator(factor=0.4)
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
        layout.active = ve.use_volumetric_clouds

        col = layout.column(align=True)
        col.prop(ve, "vc_shape_scale")
        col.prop(ve, "vc_structure_intensity", slider=True)
        col.prop(ve, "vc_structure_multiply", slider=True)
        col.prop(ve, "vc_detail_scale")
        col.prop(ve, "vc_detail_intensity", slider=True)
        col.prop(ve, "vc_detail_multiply", slider=True)
        col.prop(ve, "vc_base_warp", slider=True)
        col.prop(ve, "vc_detail_warp", slider=True)

        layout.separator(factor=0.4)
        col = layout.column(align=True)
        col.prop(ve, "vc_anvil_amount", slider=True)
        col.prop(ve, "vc_base_softness", slider=True)
        col.prop(ve, "vc_silver_spread", slider=True)
        col.prop(ve, "vc_ms_receptive_field")
        col.prop(ve, "vc_shadow_persistence", slider=True)

        layout.separator(factor=0.4)
        col = layout.column(align=True)
        col.prop(ve, "vc_wind_speed")
        col.prop(ve, "vc_wind_dir")
        col.prop(ve, "vc_wind_skew")

        layout.separator(factor=0.4)
        col = layout.column(align=True)
        col.prop(ve, "vc_use_cirrus_layer", text="High Cirrus Layer")
        if ve.vc_use_cirrus_layer:
            col.prop(ve, "vc_cirrus_coverage", slider=True)
            col.prop(ve, "vc_cirrus_altitude")

        layout.separator(factor=0.4)
        col = layout.column(align=True)
        col.label(text="Anti-Tiling")
        col.prop(ve, "vc_stochastic_coverage")
        col.prop(ve, "vc_stochastic_base")
        sub = col.column(align=True)
        sub.active = ve.vc_stochastic_coverage or ve.vc_stochastic_base
        sub.prop(ve, "vc_stochastic_scale")
        col.prop(ve, "vc_macro_warp_strength", slider=True)
        col.prop(ve, "vc_macro_warp_scale")
        col.prop(ve, "vc_rotation_jitter", slider=True)
        col.prop(ve, "vc_detail_fade_min")
        col.prop(ve, "vc_detail_fade_max")

        layout.separator(factor=0.4)
        col = layout.column(align=True)
        col.prop(ve, "vc_steps")
        col.prop(ve, "vc_subresolution", slider=True)
        col.prop(ve, "vc_use_reprojection")
        col.prop(ve, "vc_use_cloud_shadows")
        col.prop(ve, "vc_interactive_depth")


_CLOUD_LAYER_TYPE_ICONS = {
    'PROCEDURAL_VOLUME': 'VOLUME_DATA',
    'PROCEDURAL_PLANE': 'MESH_GRID',
    'TEXTURE_PLANE': 'IMAGE_DATA',
    'CREATIVE_VOLUME': 'SHADERFX',
}


class WORLD_MT_cloud_layer_add(Menu):
    bl_label = "Add Cloud Layer"

    def draw(self, _context):
        layout = self.layout
        for ltype, label, icon in (
            ('PROCEDURAL_VOLUME', "Procedural Volume (3D)", 'VOLUME_DATA'),
            ('PROCEDURAL_PLANE', "Procedural Plane (2D)", 'MESH_GRID'),
            ('TEXTURE_PLANE', "Texture Plane (Image)", 'IMAGE_DATA'),
            ('CREATIVE_VOLUME', "Creative Volume (10 Sliders)", 'SHADERFX'),
        ):
            op = layout.operator("world.cloud_layer_add", text=label, icon=icon)
            op.layer_type = ltype


class WORLD_UL_cloud_layers(UIList):
    def draw_item(self, _context, layout, _data, item, _icon, _active_data, _active_propname, _index):
        icon = _CLOUD_LAYER_TYPE_ICONS.get(item.type, 'VOLUME_DATA')
        if self.layout_type in {'DEFAULT', 'COMPACT'}:
            row = layout.row(align=True)
            row.prop(item, "name", text="", emboss=False, icon=icon)
            row.prop(item, "enabled", text="")
        elif self.layout_type == 'GRID':
            layout.alignment = 'CENTER'
            layout.label(text="", icon=icon)


class WORLD_PT_ve_cloud_layers(WorldButtonsPanel, Panel):
    bl_label = "Cloud Layers"
    bl_parent_id = "WORLD_PT_ve_vol_clouds"

    @classmethod
    def poll(cls, context):
        return context.world and (
            context.world.visual_environment.has_volumetric_clouds or
            len(context.world.cloud_layers) > 0
        )

    def draw(self, context):
        world = context.world
        layers = world.cloud_layers
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        row = layout.row()
        row.template_list(
            "WORLD_UL_cloud_layers",
            "",
            world,
            "cloud_layers",
            layers,
            "active_index",
            rows=3,
            maxrows=6,
        )
        col = row.column(align=True)
        col.menu("WORLD_MT_cloud_layer_add", icon='ADD', text="")
        col.operator("world.cloud_layer_remove", icon='REMOVE', text="")
        col.separator()
        col.operator("world.cloud_layer_duplicate", icon='DUPLICATE', text="")
        col.separator()
        op_up = col.operator("world.cloud_layer_move", icon='TRIA_UP', text="")
        op_up.direction = 'UP'
        op_dn = col.operator("world.cloud_layer_move", icon='TRIA_DOWN', text="")
        op_dn.direction = 'DOWN'

        idx = layers.active_index
        if not (0 <= idx < len(layers)):
            return
        layer = layers[idx]

        body = layout.column()
        body.active = layer.enabled

        # Creative Cloud Volume: Expanse's 10 artistic sliders + Convert to Procedural
        if layer.type == 'CREATIVE_VOLUME':
            col = body.column(align=True)
            col.prop(layer, "quality")
            col.prop(layer, "altitude")
            col.prop(layer, "thickness")
            col.separator(factor=0.4)
            col.prop(layer, "creative_coverage", slider=True)
            col.prop(layer, "creative_density")
            col.prop(layer, "creative_shadowing", slider=True)
            col.prop(layer, "creative_ambient")
            col.prop(layer, "creative_multi_scatter", slider=True)
            col.prop(layer, "creative_silver_lining", slider=True)
            col.prop(layer, "creative_silver_spread", slider=True)
            col.prop(layer, "creative_raininess", slider=True)
            col.prop(layer, "creative_swirl", slider=True)
            col.prop(layer, "creative_wind")
            col.separator(factor=0.4)
            col.prop(layer, "cast_shadows")
            if layer.cast_shadows:
                col.prop(layer, "max_shadow_intensity", slider=True)

            hdr, pnl = body.panel("ve_cl_creative_antitile", default_closed=True)
            hdr.label(text="Anti-Tiling")
            if pnl:
                self._draw_antitile(pnl, layer)

            body.separator(factor=0.4)
            body.operator("world.cloud_layer_convert_procedural", icon='MODIFIER')
            return

        # Texture Cloud Plane
        if layer.type == 'TEXTURE_PLANE':
            col = body.column(align=True)
            col.template_ID(layer, "plane_texture", open="image.open")
            col.prop(layer, "plane_tile")
            col.prop(layer, "curved")
            col.prop(layer, "altitude")
            col.prop(layer, "shape_scale")
            col.prop(layer, "density")

            hdr, pnl = body.panel("ve_cl_tex_lighting", default_closed=True)
            hdr.label(text="Lighting & Shadows")
            if pnl:
                c = pnl.column(align=True)
                c.prop(layer, "extinction_color")
                c.prop(layer, "scattering_color")
                c.prop(layer, "anisotropy", slider=True)
                c.prop(layer, "silver_intensity", slider=True)
                c.prop(layer, "silver_spread", slider=True)
                c.prop(layer, "self_shadowing")
                c.prop(layer, "shadow_persistence", slider=True)
                c.prop(layer, "cast_shadows")
                if layer.cast_shadows:
                    c.prop(layer, "max_shadow_intensity", slider=True)

            hdr, pnl = body.panel("ve_cl_tex_move", default_closed=True)
            hdr.label(text="Movement")
            if pnl:
                c = pnl.column(align=True)
                c.prop(layer, "use_offset")
                base_slot = layer.noise_slots[1]
                c.prop(base_slot, "offset" if layer.use_offset else "velocity")

            hdr, pnl = body.panel("ve_cl_tex_antitile", default_closed=True)
            hdr.label(text="Anti-Tiling")
            if pnl:
                self._draw_antitile(pnl, layer)
            return

        # Procedural Cloud Volume / Procedural Cloud Plane (full Expanse sections)
        is_vol = (layer.type == 'PROCEDURAL_VOLUME')

        hdr, pnl = body.panel("ve_cl_geometry", default_closed=False)
        hdr.label(text="Geometry")
        if pnl:
            c = pnl.column(align=True)
            c.prop(layer, "type")
            c.prop(layer, "curved")
            c.prop(layer, "altitude")
            if is_vol:
                c.prop(layer, "thickness")
            c.prop(layer, "infinite_extent")
            if not layer.infinite_extent:
                c.prop(layer, "extent")
            c.prop(layer, "attenuation_distance")
            c.prop(layer, "attenuation_bias")
            c.prop(layer, "ramp_up")
            c.prop(layer, "shape_scale")
            c.prop(layer, "detail_scale")

        hdr, pnl = body.panel("ve_cl_noise", default_closed=True)
        hdr.label(text="Noise (6 Slots)")
        if pnl:
            c = pnl.column(align=True)
            c.prop(layer, "quality")
            c.separator(factor=0.3)
            r_slots = c.row(align=True)
            r_slots.use_property_split = False
            r_slots.prop(layer, "active_noise_slot", expand=True)
            slot = layer.active_noise_slot_data
            c.separator(factor=0.3)
            c.prop(slot, "source")
            if slot.source == 'IMAGE':
                c.template_ID(slot, "image", open="image.open")
            else:
                c.prop(slot, "noise_type")
                c.prop(slot, "scale")
                c.prop(slot, "octaves")
                c.prop(slot, "octave_scale")
                c.prop(slot, "octave_multiplier", slider=True)
            c.prop(slot, "tile")

        hdr, pnl = body.panel("ve_cl_shape", default_closed=True)
        hdr.label(text="Shape")
        if pnl:
            c = pnl.column(align=True)
            c.prop(layer, "coverage_intensity", slider=True)
            c.prop(layer, "structure_intensity", slider=True)
            c.prop(layer, "structure_multiply", slider=True)
            c.prop(layer, "detail_intensity", slider=True)
            c.prop(layer, "detail_multiply", slider=True)
            c.prop(layer, "base_warp_intensity", slider=True)
            c.prop(layer, "detail_warp_intensity", slider=True)
            if is_vol:
                c.prop(layer, "wind_skew")
                c.separator(factor=0.4)
                c.label(text="Density Over Height")
                c.template_curve_mapping(layer, "density_curve", type='NONE')
                c.separator(factor=0.3)
                c.label(text="Coverage Over Height")
                c.template_curve_mapping(layer, "coverage_curve", type='NONE')

        hdr, pnl = body.panel("ve_cl_lighting", default_closed=True)
        hdr.label(text="Lighting")
        if pnl:
            c = pnl.column(align=True)
            c.prop(layer, "density")
            c.prop(layer, "extinction_color")
            c.prop(layer, "scattering_color")
            c.prop(layer, "anisotropy", slider=True)
            c.prop(layer, "silver_intensity", slider=True)
            c.prop(layer, "silver_spread", slider=True)
            c.prop(layer, "ambient_height_range")
            c.prop(layer, "ambient_strength_range")
            c.prop(layer, "light_pollution_dimmer", slider=True)

        hdr, pnl = body.panel("ve_cl_shadows", default_closed=True)
        hdr.label(text="Shadows")
        if pnl:
            c = pnl.column(align=True)
            c.prop(layer, "self_shadowing")
            if layer.self_shadowing:
                c.prop(layer, "max_self_shadow_distance")
                c.prop(layer, "shadow_persistence", slider=True)
                if is_vol:
                    c.prop(layer, "height_shadow_range")
                    c.prop(layer, "height_shadow_intensity")
            if is_vol:
                c.prop(layer, "ambient_shadowing")
                c.prop(layer, "ms_bias", slider=True)
                c.prop(layer, "ms_receptive_field")
                c.prop(layer, "ms_multiplier", slider=True)
            c.prop(layer, "cast_shadows")
            if layer.cast_shadows:
                c.prop(layer, "max_shadow_intensity", slider=True)

        hdr, pnl = body.panel("ve_cl_movement", default_closed=True)
        hdr.label(text="Movement")
        if pnl:
            c = pnl.column(align=True)
            c.prop(layer, "use_offset")
            prop_id = "offset" if layer.use_offset else "velocity"
            slot_names = ("Coverage", "Base", "Structure", "Detail", "Base Warp", "Detail Warp")
            for si, sname in enumerate(slot_names):
                c.prop(layer.noise_slots[si], prop_id, text=sname)

        hdr, pnl = body.panel("ve_cl_antitile", default_closed=True)
        hdr.label(text="Anti-Tiling")
        if pnl:
            self._draw_antitile(pnl, layer)

        hdr, pnl = body.panel("ve_cl_quality", default_closed=True)
        hdr.label(text="Advanced (Quality)")
        if pnl:
            c = pnl.column(align=True)
            if is_vol:
                c.prop(layer, "coarse_step_range")
                c.prop(layer, "detail_step_range")
                c.prop(layer, "step_distance_range")
                c.prop(layer, "max_flythrough_distance")
                c.prop(layer, "lod_distances")
                c.prop(layer, "media_zero_threshold")
                c.prop(layer, "transmittance_zero_threshold")
                c.prop(layer, "max_consecutive_zero_samples")
            c.prop(layer, "sample_jitter", slider=True)
            c.prop(layer, "pixel_jitter", slider=True)
            c.prop(layer, "shadow_sample_jitter", slider=True)
            c.prop(layer, "use_reprojection")
            if layer.use_reprojection:
                c.prop(layer, "reprojection_frames")

    @staticmethod
    def _draw_antitile(layout, layer):
        c = layout.column(align=True)
        c.prop(layer, "stochastic_coverage")
        c.prop(layer, "stochastic_base")
        sub = c.column(align=True)
        sub.active = layer.stochastic_coverage or layer.stochastic_base
        sub.prop(layer, "stochastic_scale")
        c.prop(layer, "macro_warp_strength", slider=True)
        c.prop(layer, "macro_warp_scale")
        c.prop(layer, "rotation_jitter", slider=True)
        c.prop(layer, "detail_fade_min")
        c.prop(layer, "detail_fade_max")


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
            col.prop(ve, "fog_opacity")
            col.prop(ve, "fog_affect_sky")
        elif ve.fog_mode == 'LINEAR':
            col.prop(ve, "fog_start")
            col.prop(ve, "fog_end")
            col.prop(ve, "fog_opacity")
            col.prop(ve, "fog_affect_sky")
        else:
            col.prop(ve, "fog_density")
            col.prop(ve, "fog_start")
            col.prop(ve, "fog_max_distance")
            col.prop(ve, "fog_anisotropy")
            col.prop(ve, "fog_affect_sky")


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
        col.prop(ve, "fog_sun_inscatter")
        if ve.fog_mode == 'VOLUMETRIC':
            col.prop(ve, "fog_opacity", text="Max Opacity")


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
    WORLD_MT_cloud_layer_add,
    WORLD_UL_cloud_layers,
    WORLD_PT_ve_cloud_layers,
    WORLD_PT_ve_fog,
    WORLD_PT_ve_fog_advanced,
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
