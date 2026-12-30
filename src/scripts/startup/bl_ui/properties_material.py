# SPDX-FileCopyrightText: 2009-2023 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

import bpy
from bpy.types import Menu, Panel, UIList
from bpy.app.translations import contexts as i18n_contexts
from rna_prop_ui import PropertyPanel
from bpy_extras.node_utils import find_node_input

from bl_ui.space_properties import PropertiesAnimationMixin


class MATERIAL_MT_context_menu(Menu):
    bl_label = "Material Specials"

    def draw(self, _context):
        layout = self.layout

        layout.operator("material.copy", icon='COPYDOWN')
        layout.operator("object.material_slot_copy")
        layout.operator("material.paste", icon='PASTEDOWN')
        layout.operator("object.material_slot_remove_unused")
        layout.operator("object.material_slot_remove_all")


class MATERIAL_UL_matslots(UIList):

    def draw_item(self, _context, layout, _data, item, icon, _active_data, _active_propname, _index):
        # assert(isinstance(item, bpy.types.MaterialSlot)
        # ob = data
        slot = item
        ma = slot.material

        layout.context_pointer_set("id", ma)
        layout.context_pointer_set("material_slot", slot)

        if ma:
            layout.prop(ma, "name", text="", emboss=False, icon_value=icon)
        else:
            layout.label(text="", icon_value=icon)


class MaterialButtonsPanel:
    bl_space_type = 'PROPERTIES'
    bl_region_type = 'WINDOW'
    bl_context = "material"
    # COMPAT_ENGINES must be defined in each subclass, external engines can add themselves here

    @classmethod
    def poll(cls, context):
        mat = context.material
        return mat and (context.engine in cls.COMPAT_ENGINES) and not mat.grease_pencil


class MATERIAL_PT_preview(MaterialButtonsPanel, Panel):
    bl_label = "Preview"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        mat = context.material
        return mat and (context.engine in cls.COMPAT_ENGINES) and (not mat.grease_pencil) and (not mat.is_decal)

    def draw(self, context):
        self.layout.template_preview(context.material)


class MATERIAL_PT_custom_props(MaterialButtonsPanel, PropertyPanel, Panel):
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH',
    }
    _context_path = "material"
    _property_type = bpy.types.Material


class EEVEE_MATERIAL_PT_context_material(MaterialButtonsPanel, Panel):
    bl_label = ""
    bl_context = "material"
    bl_options = {'HIDE_HEADER'}
    COMPAT_ENGINES = {
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH',
    }

    @classmethod
    def poll(cls, context):
        ob = context.object
        mat = context.material

        if mat and mat.grease_pencil:
            return False
        if ob and ob.type == 'GREASEPENCIL':
            return False

        return (
            (ob or mat) and
            (context.engine in cls.COMPAT_ENGINES)
        )

    def draw(self, context):
        layout = self.layout

        mat = context.material
        ob = context.object
        slot = context.material_slot
        space = context.space_data

        if ob:
            is_sortable = len(ob.material_slots) > 1
            rows = 3
            if is_sortable:
                rows = 5

            row = layout.row()

            row.template_list("MATERIAL_UL_matslots", "", ob, "material_slots", ob, "active_material_index", rows=rows)

            col = row.column(align=True)
            col.operator("object.material_slot_add", icon='ADD', text="")
            col.operator("object.material_slot_remove", icon='REMOVE', text="")

            col.separator()

            col.menu("MATERIAL_MT_context_menu", icon='DOWNARROW_HLT', text="")

            if is_sortable:
                col.separator()

                col.operator("object.material_slot_move", icon='TRIA_UP', text="").direction = 'UP'
                col.operator("object.material_slot_move", icon='TRIA_DOWN', text="").direction = 'DOWN'

        row = layout.row()

        if ob:
            row.template_ID(ob, "active_material", new="material.new")

            if slot:
                row.prop(slot, "link", icon_only=True)

            if ob.mode == 'EDIT':
                row = layout.row(align=True)
                row.operator("object.material_slot_assign", text="Assign")
                if ob.type != 'FONT':
                    row.operator("object.material_slot_select", text="Select")
                    row.operator("object.material_slot_deselect", text="Deselect")

        elif mat:
            row.template_ID(space, "pin_id")

        if _ENABLE_HDRP_LIT_UI and mat and context.engine in {'BLENDER_EEVEE', 'CYCLES'} and (not mat.grease_pencil) and (not mat.is_decal):
            if hasattr(mat, "hdrp_ui_mode"):
                mode_row = layout.row(align=True)
                mode_row.prop(mat, "hdrp_ui_mode", expand=True)


def panel_node_draw(layout, ntree, _output_type, input_name):
    node = ntree.get_output_node('EEVEE')

    if node:
        input = find_node_input(node, input_name)
        if input:
            layout.template_node_view(ntree, node, input)
        else:
            layout.label(text="Incompatible output node")
    else:
        layout.label(text="No output node")


# HDRP Lit Material UI disabled & hidden in Du's Edition (RNA/operators kept intact for compatibility).
_ENABLE_HDRP_LIT_UI = False


def _is_hdrp_lit_mat(context):
    if not _ENABLE_HDRP_LIT_UI:
        return False
    mat = context.material
    return (
        mat is not None
        and context.engine in {'BLENDER_EEVEE', 'CYCLES'}
        and (not mat.grease_pencil)
        and (not mat.is_decal)
        and hasattr(mat, "hdrp_ui_mode")
        and mat.hdrp_ui_mode == 'HDRP'
    )


def _is_classic_eevee_mat(context):
    mat = context.material
    return (
        mat is not None
        and context.engine == 'BLENDER_EEVEE'
        and (not mat.grease_pencil)
        and (not mat.is_decal)
        and ((not _ENABLE_HDRP_LIT_UI) or (not hasattr(mat, "hdrp_ui_mode")) or mat.hdrp_ui_mode != 'HDRP')
    )


_HDRP_CUSTOM_BITS = {
    "hdrp_base_map": 1 << 0,
    "hdrp_metallic_map": 1 << 1,
    "hdrp_roughness_map": 1 << 2,
    "hdrp_normal_map": 1 << 3,
    "hdrp_ao_map": 1 << 4,
    "hdrp_height_map": 1 << 5,
    "hdrp_coat_map": 1 << 6,
    "hdrp_subsurface_map": 1 << 7,
    "hdrp_emission_map": 1 << 8,
    "hdrp_alpha_clip": 1 << 9,
    "hdrp_mask_map": 1 << 10,
    "hdrp_detail_albedo_map": 1 << 11,
    "hdrp_detail_normal_map": 1 << 12,
}


_HDRP_SPLIT = 0.44


def _draw_hdrp_prop_row(layout, mat, prop_name, label, slider=False):
    split = layout.split(factor=_HDRP_SPLIT, align=False)
    split.label(text=label)
    split.prop(mat, prop_name, text="", slider=slider)


def _draw_hdrp_vec2_row(layout, mat, prop_name, label):
    split = layout.split(factor=_HDRP_SPLIT, align=False)
    split.label(text=label)
    r = split.row(align=True)
    r.prop(mat, prop_name, index=0, text="X")
    r.prop(mat, prop_name, index=1, text="Y")


def _draw_hdrp_pair_row(layout, mat, label, p1, t1, p2, t2, slider1=True, slider2=False):
    split = layout.split(factor=_HDRP_SPLIT, align=False)
    split.label(text=label)
    r = split.row(align=True)
    r.prop(mat, p1, text=t1, slider=slider1)
    r.prop(mat, p2, text=t2, slider=slider2)


def _draw_hdrp_slot_row(layout, mat, img_prop, label, val_prop=None, is_color=False, slider=True, extra_prop=None, extra_text="", custom_mask=None):
    if custom_mask is None:
        custom_mask = getattr(mat, "hdrp_slot_is_custom", 0)
    bit = _HDRP_CUSTOM_BITS.get(img_prop, 0)
    is_custom = (custom_mask & bit) != 0
    has_img = getattr(mat, img_prop, None) is not None

    split = layout.split(factor=_HDRP_SPLIT, align=False)

    left = split.row(align=True)
    left.template_texture_slot(mat, img_prop, scale=0.92)
    left.separator(factor=0.5)
    left.label(text=label)

    right = split.row(align=True)
    if is_custom:
        sub = right.row(align=True)
        op_f = sub.operator("material.hdrp_focus_slot_node", text="Custom Node", icon='NODETREE')
        op_f.prop_name = img_prop
        op_c = sub.operator("material.hdrp_clear_slot", text="", icon='X')
        op_c.prop_name = img_prop
        return

    if is_color and val_prop:
        swatch = right.row(align=True)
        if extra_prop:
            swatch.ui_units_x = 2.8
            swatch.prop(mat, val_prop, text="")
            right.separator(factor=0.3)
            right.prop(mat, extra_prop, text=extra_text)
        else:
            swatch.ui_units_x = 3.6
            swatch.prop(mat, val_prop, text="")
            right.separator_spacer()
    elif val_prop:
        right.prop(mat, val_prop, text="", slider=slider)
    else:
        right.separator_spacer()

    if has_img:
        tools = right.row(align=True)
        op_f = tools.operator("material.hdrp_focus_slot_node", text="", icon='NODETREE', emboss=False)
        op_f.prop_name = img_prop
        op_c = tools.operator("material.hdrp_clear_slot", text="", icon='X', emboss=False)
        op_c.prop_name = img_prop


class MATERIAL_PT_hdrp_surface_options(MaterialButtonsPanel, Panel):
    bl_label = "Surface Options"
    bl_context = "material"
    COMPAT_ENGINES = {'BLENDER_EEVEE', 'CYCLES'}

    @classmethod
    def poll(cls, context):
        return _is_hdrp_lit_mat(context)

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = False
        layout.use_property_decorate = False
        mat = context.material

        col = layout.column(align=False)
        _draw_hdrp_prop_row(col, mat, "hdrp_surface_type", "Surface Type")
        if mat.hdrp_surface_type == 'TRANSPARENT':
            _draw_hdrp_prop_row(col, mat, "hdrp_blend_mode", "Blending Mode")
        _draw_hdrp_prop_row(col, mat, "hdrp_material_type", "Material Type")

        layout.separator(factor=0.3)
        col = layout.column(align=False)
        split = col.split(factor=_HDRP_SPLIT, align=False)
        split.label(text="Alpha Clipping")
        r = split.row(align=True)
        r.prop(mat, "hdrp_alpha_clip", text="")
        if mat.hdrp_alpha_clip:
            r.prop(mat, "hdrp_alpha_threshold", text="", slider=True)

        split = col.split(factor=_HDRP_SPLIT, align=False)
        split.label(text="Double-Sided")
        split.prop(mat, "hdrp_double_sided", text="")

        split = col.split(factor=_HDRP_SPLIT, align=False)
        split.label(text="Receive Decals")
        split.prop(mat, "receive_decals", text="")


class MATERIAL_PT_hdrp_surface_inputs(MaterialButtonsPanel, Panel):
    bl_label = "Surface Inputs"
    bl_context = "material"
    COMPAT_ENGINES = {'BLENDER_EEVEE', 'CYCLES'}

    @classmethod
    def poll(cls, context):
        return _is_hdrp_lit_mat(context)

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = False
        layout.use_property_decorate = False
        mat = context.material
        mat_type = mat.hdrp_material_type
        custom_mask = getattr(mat, "hdrp_slot_is_custom", 0)

        if not mat.node_tree or not mat.node_tree.get_output_node('EEVEE'):
            layout.operator("material.hdrp_init_principled", icon='NODE_MATERIAL')
            return

        if mat_type != 'UNLIT':
            _draw_hdrp_prop_row(layout, mat, "hdrp_workflow_mode", "Workflow")
            layout.separator(factor=0.35)

        col = layout.column(align=False)
        if mat.hdrp_surface_type == 'TRANSPARENT' and not mat.hdrp_alpha_clip:
            _draw_hdrp_slot_row(
                col, mat, "hdrp_base_map", "Base Map",
                val_prop="hdrp_base_color", is_color=True,
                extra_prop="hdrp_base_alpha", extra_text="α",
                custom_mask=custom_mask,
            )
        else:
            _draw_hdrp_slot_row(col, mat, "hdrp_base_map", "Base Map", val_prop="hdrp_base_color", is_color=True, custom_mask=custom_mask)

        if mat_type != 'UNLIT':
            layout.separator(factor=0.35)
            col = layout.column(align=False)
            if mat.hdrp_workflow_mode == 'MASK_MAP':
                _draw_hdrp_slot_row(col, mat, "hdrp_mask_map", "Mask Map", custom_mask=custom_mask)
                if mat.hdrp_mask_map:
                    mm_col = col.column(align=True)
                    mm_col.use_property_split = True
                    mm_col.template_minmax_slider(mat, "hdrp_metallic_remap", text="Metallic Remap")
                    mm_col.template_minmax_slider(mat, "hdrp_smoothness_remap", text="Smoothness")
                    mm_col.template_minmax_slider(mat, "hdrp_ao_remap", text="AO Remap")
            else:
                _draw_hdrp_slot_row(col, mat, "hdrp_metallic_map", "Metallic", val_prop="hdrp_metallic", slider=True, custom_mask=custom_mask)
                r_label = "Smoothness" if mat.hdrp_use_smoothness else "Roughness"
                _draw_hdrp_slot_row(col, mat, "hdrp_roughness_map", r_label, val_prop="hdrp_smoothness", slider=True, custom_mask=custom_mask)
                r_split = col.split(factor=_HDRP_SPLIT, align=False)
                r_split.label(text="")
                r_opts = r_split.row(align=True)
                r_opts.scale_y = 0.85
                r_opts.prop(mat, "hdrp_use_smoothness", text="Smooth", toggle=True)
                n_alpha_sub = r_opts.row(align=True)
                n_alpha_sub.enabled = (mat.hdrp_normal_map is not None) or mat.hdrp_roughness_from_normal_alpha
                n_alpha_sub.prop(mat, "hdrp_roughness_from_normal_alpha", text="Normal α", toggle=True)
                _draw_hdrp_slot_row(col, mat, "hdrp_ao_map", "Occlusion", val_prop="hdrp_ao_strength", slider=True, custom_mask=custom_mask)

            layout.separator(factor=0.35)
            col = layout.column(align=False)
            _draw_hdrp_slot_row(col, mat, "hdrp_normal_map", "Normal Map", val_prop="hdrp_normal_strength", slider=False, custom_mask=custom_mask)
            _draw_hdrp_slot_row(col, mat, "hdrp_height_map", "Height Map", val_prop="hdrp_height_amplitude", slider=False, custom_mask=custom_mask)
            if mat.hdrp_height_map:
                h_split = col.split(factor=_HDRP_SPLIT, align=False)
                h_split.label(text="")
                h_row = h_split.row(align=True)
                h_row.scale_y = 0.85
                h_row.prop(mat, "hdrp_height_mode", expand=True)
            _draw_hdrp_slot_row(col, mat, "hdrp_coat_map", "Coat Mask", val_prop="hdrp_coat_weight", slider=True, custom_mask=custom_mask)
            if mat.hdrp_coat_weight > 0.001 or mat.hdrp_coat_map:
                _draw_hdrp_prop_row(col, mat, "hdrp_coat_roughness", "Coat Roughness", slider=True)

            if mat_type in {'SSS', 'TRANSLUCENT'}:
                layout.separator(factor=0.35)
                col = layout.column(align=False)
                _draw_hdrp_slot_row(col, mat, "hdrp_subsurface_map", "Subsurface", val_prop="hdrp_sss_weight", slider=True, custom_mask=custom_mask)
                _draw_hdrp_prop_row(col, mat, "hdrp_sss_radius", "Radius")
                if mat_type == 'SSS':
                    _draw_hdrp_prop_row(col, mat, "hdrp_sss_scale", "Scale")

            elif mat_type == 'GLASS':
                layout.separator(factor=0.35)
                col = layout.column(align=False)
                _draw_hdrp_prop_row(col, mat, "hdrp_transmission_weight", "Transmission", slider=True)
                _draw_hdrp_prop_row(col, mat, "hdrp_ior", "IOR")

        layout.separator(factor=0.45)
        uv_col = layout.column(align=False)
        _draw_hdrp_prop_row(uv_col, mat, "hdrp_mapping_mode", "Mapping")
        if mat.hdrp_mapping_mode != 'UV':
            sp = uv_col.split(factor=_HDRP_SPLIT, align=False)
            sp.label(text="Space")
            sp_row = sp.row(align=True)
            sp_row.scale_y = 0.85
            sp_row.prop(mat, "hdrp_triplanar_space", expand=True)

            if mat.hdrp_mapping_mode == 'PLANAR':
                ax = uv_col.split(factor=_HDRP_SPLIT, align=False)
                ax.label(text="Axis")
                ax_row = ax.row(align=True)
                ax_row.scale_y = 0.85
                ax_row.prop(mat, "hdrp_triplanar_axis", expand=True)
            else:
                _draw_hdrp_pair_row(
                    uv_col, mat, "Blend",
                    "hdrp_triplanar_blend", "Sharp",
                    "hdrp_triplanar_height_contrast", "Height",
                    slider1=False, slider2=False,
                )
                md = uv_col.split(factor=_HDRP_SPLIT, align=False)
                md.label(text="Quality")
                md_row = md.row(align=True)
                md_row.scale_y = 0.85
                md_row.prop(mat, "hdrp_triplanar_sample_mode", text="")
                md_row.prop(mat, "hdrp_triplanar_normal_blend", text="")

            _draw_hdrp_prop_row(uv_col, mat, "hdrp_triplanar_rotation", "Rotation")
            at = uv_col.split(factor=_HDRP_SPLIT, align=False)
            at.label(text="Anti-Tiling")
            at_row = at.row(align=True)
            at_row.prop(mat, "hdrp_triplanar_anti_tile", text="")
            if mat.hdrp_triplanar_anti_tile:
                at_row.prop(mat, "hdrp_triplanar_anti_tile_scale", text="Scale")
                at_row.prop(mat, "hdrp_triplanar_anti_tile_jitter", text="Jitter", slider=True)

        _draw_hdrp_vec2_row(uv_col, mat, "hdrp_tiling", "Tiling")
        _draw_hdrp_vec2_row(uv_col, mat, "hdrp_offset", "Offset")


class MATERIAL_PT_hdrp_detail_inputs(MaterialButtonsPanel, Panel):
    bl_label = "Detail Inputs"
    bl_context = "material"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {'BLENDER_EEVEE', 'CYCLES'}

    @classmethod
    def poll(cls, context):
        return _is_hdrp_lit_mat(context) and context.material.hdrp_material_type != 'UNLIT'

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = False
        layout.use_property_decorate = False
        mat = context.material
        custom_mask = getattr(mat, "hdrp_slot_is_custom", 0)

        col = layout.column(align=False)
        _draw_hdrp_slot_row(col, mat, "hdrp_detail_albedo_map", "Detail Albedo", val_prop="hdrp_detail_albedo_scale", slider=True, custom_mask=custom_mask)
        _draw_hdrp_slot_row(col, mat, "hdrp_detail_normal_map", "Detail Normal", val_prop="hdrp_detail_normal_scale", slider=False, custom_mask=custom_mask)

        layout.separator(factor=0.35)
        uv_col = layout.column(align=False)
        _draw_hdrp_vec2_row(uv_col, mat, "hdrp_detail_tiling", "Tiling")
        _draw_hdrp_vec2_row(uv_col, mat, "hdrp_detail_offset", "Offset")


class MATERIAL_PT_hdrp_emission_inputs(MaterialButtonsPanel, Panel):
    bl_label = "Emission Inputs"
    bl_context = "material"
    COMPAT_ENGINES = {'BLENDER_EEVEE', 'CYCLES'}

    @classmethod
    def poll(cls, context):
        return _is_hdrp_lit_mat(context)

    def draw_header(self, context):
        self.layout.prop(context.material, "hdrp_use_emission", text="")

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = False
        layout.use_property_decorate = False
        mat = context.material
        custom_mask = getattr(mat, "hdrp_slot_is_custom", 0)
        layout.active = mat.hdrp_use_emission

        col = layout.column(align=False)
        _draw_hdrp_slot_row(
            col, mat, "hdrp_emission_map", "Emissive Map",
            val_prop="hdrp_emission_color", is_color=True,
            extra_prop="hdrp_emission_intensity", extra_text="",
            custom_mask=custom_mask,
        )
        if mat.hdrp_material_type != 'UNLIT':
            split = col.split(factor=_HDRP_SPLIT, align=False)
            split.label(text="")
            split.prop(mat, "hdrp_emission_multiply_base", text="Multiply with Base")


class MATERIAL_PT_hdrp_advanced(MaterialButtonsPanel, Panel):
    bl_label = "Advanced Options"
    bl_context = "material"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {'BLENDER_EEVEE', 'CYCLES'}

    @classmethod
    def poll(cls, context):
        return _is_hdrp_lit_mat(context)

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = False
        layout.use_property_decorate = False
        mat = context.material
        is_eevee = (context.engine == 'BLENDER_EEVEE')

        col = layout.column(align=False)
        _draw_hdrp_pair_row(col, mat, "Specular", "hdrp_specular_ior_level", "Lvl", "hdrp_ior", "IOR", slider1=True, slider2=False)
        _draw_hdrp_pair_row(col, mat, "Sheen", "hdrp_sheen_weight", "W", "hdrp_sheen_roughness", "R", slider1=True, slider2=True)
        _draw_hdrp_pair_row(col, mat, "Anisotropy", "hdrp_anisotropic", "A", "hdrp_anisotropic_rotation", "Rot", slider1=True, slider2=True)
        _draw_hdrp_pair_row(col, mat, "Thin Film", "hdrp_thin_film_thickness", "nm", "hdrp_thin_film_ior", "IOR", slider1=False, slider2=False)

        layout.separator(factor=0.45)
        box = layout.box()
        box.use_property_split = True
        box.use_property_decorate = False
        draw_material_surface_settings(box, mat, is_eevee)
        if not is_eevee and hasattr(mat, "cycles"):
            cmat = mat.cycles
            ccol = box.column(align=False)
            ccol.prop(cmat, "emission_sampling")
            ccol.prop(cmat, "use_bump_map_correction")
            ccol.prop(cmat, "volume_sampling", text="Volume Sampling")
        box.prop(mat, "pass_index")


class EEVEE_MATERIAL_PT_surface(MaterialButtonsPanel, Panel):
    bl_label = "Surface"
    bl_context = "material"
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        return _is_classic_eevee_mat(context)

    def draw(self, context):
        layout = self.layout

        mat = context.material

        layout.use_property_split = True
        panel_node_draw(layout, mat.node_tree, 'OUTPUT_MATERIAL', "Surface")


class EEVEE_MATERIAL_PT_volume(MaterialButtonsPanel, Panel):
    bl_label = "Volume"
    bl_translation_context = i18n_contexts.id_id
    bl_context = "material"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        engine = context.engine
        mat = context.material
        return mat and (engine in cls.COMPAT_ENGINES) and (not mat.grease_pencil) and (not mat.is_decal)

    def draw(self, context):
        layout = self.layout

        layout.use_property_split = True

        mat = context.material

        panel_node_draw(layout, mat.node_tree, 'OUTPUT_MATERIAL', "Volume")


class EEVEE_MATERIAL_PT_displacement(MaterialButtonsPanel, Panel):
    bl_label = "Displacement"
    bl_context = "material"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        return _is_classic_eevee_mat(context)

    def draw(self, context):
        layout = self.layout

        layout.use_property_split = True

        mat = context.material

        panel_node_draw(layout, mat.node_tree, 'OUTPUT_MATERIAL', "Displacement")


class EEVEE_MATERIAL_PT_thickness(MaterialButtonsPanel, Panel):
    bl_label = "Thickness"
    bl_translation_context = i18n_contexts.id_material
    bl_context = "material"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        return _is_classic_eevee_mat(context)

    def draw(self, context):
        layout = self.layout

        layout.use_property_split = True

        mat = context.material

        panel_node_draw(layout, mat.node_tree, 'OUTPUT_MATERIAL', "Thickness")


def draw_material_surface_settings(layout, mat, is_eevee=True):
    col = layout.column(heading="Backface Culling")
    col.prop(mat, "use_backface_culling", text="Camera")
    col.prop(mat, "use_backface_culling_shadow", text="Shadow")
    col.prop(mat, "use_backface_culling_lightprobe_volume", text="Light Probe Volume")

    col = layout.column(align=True)

    if is_eevee:
        col.prop(mat, "displacement_method", text="Displacement")
        col = col.column(align=True)

    # NOTE: "max_vertex_displacement" also drives the max offset when using Shadow Ray-cast with a custom Position.
    col.enabled = mat.displacement_method != 'BUMP' or is_eevee

    # Clarify that this is for displacement if the displacement method setting is not above.
    max_diplacement_text = "Max Distance" if is_eevee else "Max Displacement"
    col.prop(mat, "max_vertex_displacement", text=max_diplacement_text)

    if mat.displacement_method == 'DISPLACEMENT':
        layout.label(text="Unsupported displacement method", icon='STATUS_ERROR')

    if is_eevee:
        layout.prop(mat, "use_transparent_shadow")

    col = layout.column()
    col.prop(mat, "surface_render_method", text="Render Method")
    if mat.surface_render_method == 'BLENDED':
        col.prop(mat, "use_transparency_overlap", text="Transparency Overlap")
    elif mat.surface_render_method == 'DITHERED':
        col.prop(mat, "use_raytrace_refraction", text="Raytraced Transmission")

    col = layout.column()
    col.prop(mat, "thickness_mode", text="Thickness")
    if mat.surface_render_method == 'DITHERED':
        col.prop(mat, "use_thickness_from_shadow", text="From Shadow")


def draw_material_volume_settings(layout, mat, is_eevee=True):
    layout.prop(mat, "volume_intersection_method", text="Intersection" if is_eevee else "Volume Intersection")


def draw_material_settings(self, context):
    layout = self.layout
    layout.use_property_split = True
    layout.use_property_decorate = False

    mat = context.material

    draw_material_surface_settings(layout, mat, False)
    draw_material_volume_settings(layout, mat, False)


class EEVEE_MATERIAL_PT_viewport_settings(MaterialButtonsPanel, Panel):
    bl_label = "Settings"
    bl_context = "material"
    bl_parent_id = "MATERIAL_PT_viewport"
    COMPAT_ENGINES = {'BLENDER_RENDER'}

    def draw(self, context):
        draw_material_settings(self, context)


class EEVEE_MATERIAL_PT_settings(MaterialButtonsPanel, Panel):
    bl_label = "Settings"
    bl_context = "material"
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        return _is_classic_eevee_mat(context)

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        mat = context.material

        layout.prop(mat, "pass_index")


class EEVEE_MATERIAL_PT_settings_surface(MaterialButtonsPanel, Panel):
    bl_label = "Surface"
    bl_context = "material"
    bl_parent_id = "EEVEE_MATERIAL_PT_settings"
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        mat = context.material

        draw_material_surface_settings(layout, mat)


class EEVEE_MATERIAL_PT_settings_volume(MaterialButtonsPanel, Panel):
    bl_label = "Volume"
    bl_context = "material"
    bl_parent_id = "EEVEE_MATERIAL_PT_settings"
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        mat = context.material

        draw_material_volume_settings(layout, mat)


class MATERIAL_PT_viewport(MaterialButtonsPanel, Panel):
    bl_label = "Viewport Display"
    bl_context = "material"
    bl_options = {'DEFAULT_CLOSED'}
    bl_order = 10

    @classmethod
    def poll(cls, context):
        mat = context.material
        return mat and not mat.grease_pencil

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True

        mat = context.material

        col = layout.column()
        col.prop(mat, "diffuse_color", text="Color")
        col.prop(mat, "metallic")
        col.prop(mat, "roughness")


class MATERIAL_PT_lineart(MaterialButtonsPanel, Panel):
    bl_label = "Line Art"
    bl_options = {'DEFAULT_CLOSED'}
    bl_order = 10

    @classmethod
    def poll(cls, context):
        mat = context.material
        return mat and not mat.grease_pencil

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True

        mat = context.material
        lineart = mat.lineart

        layout.prop(lineart, "use_material_mask", text="Material Mask")

        col = layout.column(align=True)
        col.active = lineart.use_material_mask
        row = col.row(align=True, heading="Masks")
        for i in range(8):
            row.prop(lineart, "use_material_mask_bits", text=" ", index=i, toggle=True)
            if i == 3:
                row = col.row(align=True)

        row = layout.row(align=True, heading="Custom Occlusion")
        row.prop(lineart, "mat_occlusion", text="Levels")

        row = layout.row(heading="Intersection Priority")
        row.prop(lineart, "use_intersection_priority_override", text="")
        subrow = row.row()
        subrow.active = lineart.use_intersection_priority_override
        subrow.prop(lineart, "intersection_priority", text="")


class MATERIAL_PT_animation(MaterialButtonsPanel, Panel, PropertiesAnimationMixin):
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH',
    }

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        # MaterialButtonsPanel.poll ensures this is not None.
        material = context.material

        col = layout.column(align=True)
        col.label(text="Material")
        self.draw_action_and_slot_selector(context, col, material)

        if node_tree := material.node_tree:
            col = layout.column(align=True)
            col.label(text="Shader Node Tree")
            self.draw_action_and_slot_selector(context, col, node_tree)


class MATERIAL_PT_decal(MaterialButtonsPanel, Panel):
    bl_label = "Decal"
    COMPAT_ENGINES = {
        'BLENDER_EEVEE',
        'CYCLES',
    }

    @classmethod
    def poll(cls, context):
        mat = context.material
        return mat and (context.engine in cls.COMPAT_ENGINES) and not mat.grease_pencil

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        mat = context.material
        col = layout.column(heading="Decal", align=True)
        col.prop(mat, "is_decal", text="Is Decal")
        col.prop(mat, "receive_decals", text="Receive Decals")

        if not mat.is_decal or not mat.decal_settings:
            return

        row_se = layout.row(align=True)
        row_se.operator("object.decal_open_shader_editor", text="Edit in Shader Editor", icon='NODETREE')
        if getattr(mat, "decal_uses_shader_nodes", False):
            row_sn = layout.row(align=True)
            row_sn.use_property_split = False
            row_sn.label(text="Driven by Shader Editor", icon='INFO')
            row_sn.operator("material.decal_reset_shader_nodes", text="Use Inspector", icon='LOOP_BACK')

        layout.separator(factor=0.5)
        draw_decal_base(layout, mat.decal_settings)


class MATERIAL_PT_decal_projection(MaterialButtonsPanel, Panel):
    bl_label = "Projection"
    bl_parent_id = "MATERIAL_PT_decal"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {
        'BLENDER_EEVEE',
        'CYCLES',
    }

    @classmethod
    def poll(cls, context):
        mat = context.material
        return mat and (context.engine in cls.COMPAT_ENGINES) and mat.is_decal and mat.decal_settings

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        draw_decal_projection_settings(layout, context.material.decal_settings)


class MATERIAL_PT_decal_normal_height(MaterialButtonsPanel, Panel):
    bl_label = "Normal & Height"
    bl_parent_id = "MATERIAL_PT_decal"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {
        'BLENDER_EEVEE',
        'CYCLES',
    }

    @classmethod
    def poll(cls, context):
        mat = context.material
        return mat and (context.engine in cls.COMPAT_ENGINES) and mat.is_decal and mat.decal_settings

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        draw_decal_normal_height(layout, context.material.decal_settings)


class MATERIAL_PT_decal_mask_emission(MaterialButtonsPanel, Panel):
    bl_label = "Mask & Emission"
    bl_parent_id = "MATERIAL_PT_decal"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {
        'BLENDER_EEVEE',
        'CYCLES',
    }

    @classmethod
    def poll(cls, context):
        mat = context.material
        if not (mat and (context.engine in cls.COMPAT_ENGINES) and mat.is_decal and mat.decal_settings):
            return False
        ds = mat.decal_settings
        return ds.affect_mask or ds.affect_emission

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        draw_decal_mask_emission(layout, context.material.decal_settings)


class MATERIAL_PT_decal_advanced(MaterialButtonsPanel, Panel):
    bl_label = "Advanced"
    bl_parent_id = "MATERIAL_PT_decal"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {
        'BLENDER_EEVEE',
        'CYCLES',
    }

    @classmethod
    def poll(cls, context):
        mat = context.material
        return mat and (context.engine in cls.COMPAT_ENGINES) and mat.is_decal and mat.decal_settings

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        draw_decal_advanced(layout, context.material.decal_settings)


def _draw_decal_image_slot(layout, ds, prop_name, label):
    split = layout.split(factor=0.4, align=True)
    row_lbl = split.row()
    row_lbl.alignment = 'RIGHT'
    row_lbl.label(text=label)
    split.template_ID(ds, prop_name, open="image.open")


def draw_decal_base(layout, ds):
    row = layout.row(align=True, heading="Channels")
    row.prop(ds, "affect_albedo", text="Albedo", toggle=True)
    row.prop(ds, "affect_normal", text="Normal", toggle=True)
    row.prop(ds, "affect_mask", text="Mask", toggle=True)
    row.prop(ds, "affect_emission", text="Emit", toggle=True)

    if ds.affect_albedo:
        layout.separator(factor=0.4)
        col = layout.column(align=True)
        _draw_decal_image_slot(col, ds, "base_color_map", "Base Map")

        layout.separator(factor=0.4)
        col = layout.column(align=True)
        col.prop(ds, "base_color", text="Tint")
        col.prop(ds, "color_alpha", text="Alpha", slider=True)
        col.prop(ds, "color_blend_mode", text="Blend")
        if ds.color_blend_mode != 'NORMAL':
            col.prop(ds, "color_blend_factor", text="Factor", slider=True)

        layout.separator(factor=0.4)
        col = layout.column(align=True)
        col.prop(ds, "use_custom_alpha", text="Custom Alpha")
        if ds.use_custom_alpha:
            sub = col.column(align=True)
            _draw_decal_image_slot(sub, ds, "custom_alpha_map", "Alpha Map")
            sub.prop(ds, "custom_alpha_channel", text="Channel")

    layout.separator(factor=0.4)
    col = layout.column(align=True)
    col.prop(ds, "alpha_clip", text="Alpha Clip")
    if ds.alpha_clip:
        sub = col.column(align=True)
        sub.prop(ds, "alpha_clip_threshold", text="Threshold", slider=True)
        if not ds.affect_albedo:
            sub.prop(ds, "use_custom_alpha", text="Custom Alpha")
            if ds.use_custom_alpha:
                _draw_decal_image_slot(sub, ds, "custom_alpha_map", "Alpha Map")
                sub.prop(ds, "custom_alpha_channel", text="Channel")
            else:
                _draw_decal_image_slot(sub, ds, "base_color_map", "Alpha Map")


def draw_decal_projection_settings(layout, ds):
    row = layout.row(align=True, heading="Mapping")
    row.prop(ds, "wrap_around", text="Wrap Around", toggle=True)
    row.prop(ds, "enable_triplanar", text="Triplanar", toggle=True)

    if ds.wrap_around and not ds.enable_triplanar:
        col = layout.column(align=True)
        col.prop(ds, "wrap_strength", text="Strength")
        col.prop(ds, "wrap_depth", text="Depth", slider=True)
    if ds.enable_triplanar:
        col = layout.column(align=True)
        col.prop(ds, "triplanar_world_space", text="World Space")
        col.prop(ds, "triplanar_sharpness", text="Sharpness")
        col.prop(ds, "triplanar_tiling", text="Tiling")


def draw_decal_normal_height(layout, ds):
    if ds.affect_normal:
        col = layout.column(align=True)
        _draw_decal_image_slot(col, ds, "normal_map", "Normal Map")
        col.prop(ds, "normal_alpha", text="Strength", slider=True)

        col = layout.column(heading="Options", align=True)
        col.prop(ds, "normal_blend_additive", text="Additive")
        col.prop(ds, "unpack_normal", text="Unpack Normal")
        col.prop(ds, "invert_normal_y", text="Invert Y")

        col = layout.column(align=True)
        col.prop(ds, "procedural_normal", text="Procedural Normal")
        if ds.procedural_normal:
            sub = col.column(align=True)
            sub.prop(ds, "procedural_blend_mode", text="Blend")
            sub.prop(ds, "procedural_strength", text="Strength")
            sub.prop(ds, "procedural_distance", text="Distance")
            sub.prop(ds, "procedural_invert", text="Invert")

        layout.separator(factor=0.6)

    col = layout.column(align=True)
    col.prop(ds, "height_source", text="Height Source")
    if ds.height_source == 'HEIGHT_MAP':
        _draw_decal_image_slot(col, ds, "height_map", "Height Map")
        col.prop(ds, "height_channel", text="Channel")
    col.prop(ds, "height_invert", text="Invert Height")

    col = layout.column(align=True)
    col.prop(ds, "height_bump_enable", text="Height Bump")
    if ds.height_bump_enable:
        sub = col.column(align=True)
        sub.prop(ds, "height_bump_blend_mode", text="Blend")
        sub.prop(ds, "height_bump_strength", text="Strength")
        sub.prop(ds, "height_bump_distance", text="Distance")
        sub.prop(ds, "height_bump_invert", text="Invert")

    layout.separator(factor=0.4)
    col = layout.column(align=True)
    col.prop(ds, "height_parallax_mode", text="Parallax")
    if ds.height_parallax_mode != 'OFF':
        sub = col.column(align=True)
        sub.prop(ds, "height_amplitude", text="Amplitude")
        sub.prop(ds, "height_center", text="Center", slider=True)
        if ds.height_parallax_mode == 'POM':
            steps_col = sub.column(heading="Steps", align=True)
            steps_col.prop(ds, "pom_min_steps", text="Min")
            steps_col.prop(ds, "pom_max_steps", text="Max")


def draw_decal_mask_emission(layout, ds):
    if ds.affect_mask:
        col = layout.column(align=True)
        _draw_decal_image_slot(col, ds, "mask_map", "Mask Map")
        col.prop(ds, "mask_alpha", text="Strength", slider=True)

        col = layout.column(heading="Roughness", align=True)
        col.prop(ds, "normal_alpha_roughness", text="From Normal Alpha")
        col.prop(ds, "invert_roughness", text="Invert")

        col = layout.column(align=True)
        if ds.mask_map or ds.normal_alpha_roughness:
            col.prop(ds, "roughness_remap", text="Rough Remap")
        if ds.mask_map:
            col.prop(ds, "metallic_remap", text="Metal Remap")
            col.prop(ds, "ao_remap", text="AO Remap")
        else:
            if not ds.normal_alpha_roughness:
                col.prop(ds, "roughness", slider=True)
            col.prop(ds, "metallic", slider=True)
            col.prop(ds, "ao", slider=True)

    if ds.affect_emission:
        if ds.affect_mask:
            layout.separator(factor=0.6)
        col = layout.column(align=True)
        _draw_decal_image_slot(col, ds, "emissive_map", "Emissive Map")
        col.prop(ds, "emission_color", text="Color")
        col.prop(ds, "emission_strength", text="Strength")


def draw_decal_advanced(layout, ds):
    col = layout.column(align=True)
    col.prop(ds, "alpha_multiply", text="Alpha Multiply")
    col.prop(ds, "alpha_sharpness", text="Sharpness")
    col.prop(ds, "alpha_blur", text="Blur")

    layout.separator(factor=0.4)
    col = layout.column(align=True)
    col.prop(ds, "albedo_gamma", text="Gamma")
    col.prop(ds, "albedo_saturation", text="Saturation")

    layout.separator(factor=0.4)
    col = layout.column(align=True)
    col.prop(ds, "normal_blend_src", text="Normal Source")
    col.prop(ds, "height_clip_edges", text="Clip UV Edges")


classes = (
    MATERIAL_MT_context_menu,
    MATERIAL_UL_matslots,
    MATERIAL_PT_preview,
    EEVEE_MATERIAL_PT_context_material,
    MATERIAL_PT_hdrp_surface_options,
    MATERIAL_PT_hdrp_surface_inputs,
    MATERIAL_PT_hdrp_detail_inputs,
    MATERIAL_PT_hdrp_emission_inputs,
    MATERIAL_PT_hdrp_advanced,
    EEVEE_MATERIAL_PT_surface,
    EEVEE_MATERIAL_PT_volume,
    EEVEE_MATERIAL_PT_displacement,
    EEVEE_MATERIAL_PT_thickness,
    EEVEE_MATERIAL_PT_settings,
    EEVEE_MATERIAL_PT_settings_surface,
    EEVEE_MATERIAL_PT_settings_volume,
    MATERIAL_PT_decal,
    MATERIAL_PT_decal_projection,
    MATERIAL_PT_decal_normal_height,
    MATERIAL_PT_decal_mask_emission,
    MATERIAL_PT_decal_advanced,
    MATERIAL_PT_lineart,
    MATERIAL_PT_viewport,
    EEVEE_MATERIAL_PT_viewport_settings,
    MATERIAL_PT_animation,
    MATERIAL_PT_custom_props,
)


if __name__ == "__main__":  # only for live edit.
    from bpy.utils import register_class
    for cls in classes:
        register_class(cls)
