# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

import bpy
from bpy.props import StringProperty
from bpy.types import Operator


_SLOT_SOCKET_MAP = {
    "hdrp_base_map": ("Base Color", "Color"),
    "hdrp_mask_map": ("Metallic", None),
    "hdrp_metallic_map": ("Metallic", None),
    "hdrp_roughness_map": ("Roughness", None),
    "hdrp_ao_map": ("Base Color", None),
    "hdrp_normal_map": ("Normal", None),
    "hdrp_height_map": ("Normal", "Displacement"),
    "hdrp_coat_map": ("Coat Weight", None),
    "hdrp_subsurface_map": ("Subsurface Weight", None),
    "hdrp_emission_map": ("Emission Color", None),
    "hdrp_detail_albedo_map": ("Base Color", None),
    "hdrp_detail_normal_map": ("Normal", None),
    "hdrp_alpha_clip": ("Alpha", None),
}


def _find_target_node(ntree, prop_name):
    if not ntree:
        return None
    out_node = ntree.get_output_node('EEVEE') or ntree.get_output_node('ALL')
    if not out_node:
        return None
    surf = out_node.inputs.get("Surface")
    root = surf.links[0].from_node if (surf and surf.is_linked) else None
    if prop_name == "hdrp_height_map":
        disp = out_node.inputs.get("Displacement")
        if disp and disp.is_linked:
            return disp.links[0].from_node
    if root and root.type == 'BSDF_PRINCIPLED':
        sock_name = _SLOT_SOCKET_MAP.get(prop_name, (None, None))[0]
        if sock_name and sock_name in root.inputs and root.inputs[sock_name].is_linked:
            return root.inputs[sock_name].links[0].from_node
        return root
    if root and root.type == 'EMISSION':
        sock_name = _SLOT_SOCKET_MAP.get(prop_name, (None, None))[1]
        if sock_name and sock_name in root.inputs and root.inputs[sock_name].is_linked:
            return root.inputs[sock_name].links[0].from_node
        return root
    return root or out_node


class MATERIAL_OT_hdrp_clear_slot(Operator):
    """Clear a texture slot or disconnect a custom shader input link"""
    bl_idname = "material.hdrp_clear_slot"
    bl_label = "Clear Texture Slot"
    bl_options = {'REGISTER', 'UNDO'}

    prop_name: StringProperty(name="Property", default="")

    @classmethod
    def poll(cls, context):
        return context.material is not None

    def execute(self, context):
        mat = context.material
        if not self.prop_name or not hasattr(mat, self.prop_name):
            return {'CANCELLED'}
        if self.prop_name == "hdrp_alpha_clip":
            setattr(mat, self.prop_name, False)
            return {'FINISHED'}

        ntree = mat.node_tree
        prop = mat.bl_rna.properties.get(self.prop_name)
        if prop and prop.type == 'POINTER' and getattr(mat, self.prop_name) is not None:
            setattr(mat, self.prop_name, None)
            return {'FINISHED'}

        # Custom procedural link: disconnect directly from the Principled BSDF / Output socket.
        if ntree:
            out_node = ntree.get_output_node('EEVEE') or ntree.get_output_node('ALL')
            if out_node:
                if self.prop_name == "hdrp_height_map":
                    disp = out_node.inputs.get("Displacement")
                    if disp and disp.is_linked:
                        for lk in list(disp.links):
                            ntree.links.remove(lk)
                surf = out_node.inputs.get("Surface")
                root = surf.links[0].from_node if (surf and surf.is_linked) else None
                sock_name = _SLOT_SOCKET_MAP.get(self.prop_name, (None, None))[0]
                if root and sock_name and sock_name in root.inputs:
                    sock = root.inputs[sock_name]
                    for lk in list(sock.links):
                        ntree.links.remove(lk)
                mat.update_tag()
        return {'FINISHED'}


class MATERIAL_OT_hdrp_focus_slot_node(Operator):
    """Select and focus the upstream node for this slot in an open Shader Editor"""
    bl_idname = "material.hdrp_focus_slot_node"
    bl_label = "Focus Slot Node"
    bl_options = {'REGISTER'}

    prop_name: StringProperty(name="Property", default="")

    @classmethod
    def poll(cls, context):
        mat = context.material
        return mat is not None and mat.node_tree is not None

    def execute(self, context):
        mat = context.material
        ntree = mat.node_tree
        target = _find_target_node(ntree, self.prop_name)
        if not target:
            return {'CANCELLED'}

        for n in ntree.nodes:
            n.select = False
        target.select = True
        ntree.nodes.active = target

        wm = context.window_manager
        if wm:
            for win in wm.windows:
                if not win.screen:
                    continue
                for area in win.screen.areas:
                    if area.type == 'NODE_EDITOR' and getattr(area.spaces.active, "tree_type", "") == 'ShaderNodeTree':
                        region = next((r for r in area.regions if r.type == 'WINDOW'), None)
                        if region:
                            with context.temp_override(window=win, screen=win.screen, area=area, region=region):
                                try:
                                    bpy.ops.node.view_selected()
                                except RuntimeError:
                                    pass
                        area.tag_redraw()
        return {'FINISHED'}


class MATERIAL_OT_hdrp_init_principled(Operator):
    """Initialize a clean Principled BSDF shader graph for this material"""
    bl_idname = "material.hdrp_init_principled"
    bl_label = "Initialize HDRP Lit"
    bl_options = {'REGISTER', 'UNDO'}

    @classmethod
    def poll(cls, context):
        return context.material is not None

    def execute(self, context):
        mat = context.material
        ntree = mat.node_tree
        if ntree is None:
            return {'CANCELLED'}
        out_node = ntree.get_output_node('EEVEE') or ntree.get_output_node('ALL')
        if out_node is None:
            out_node = ntree.nodes.new('ShaderNodeOutputMaterial')
            out_node.location = (320.0, 200.0)
        bsdf = next((n for n in ntree.nodes if n.type == 'BSDF_PRINCIPLED'), None)
        if bsdf is None:
            bsdf = ntree.nodes.new('ShaderNodeBsdfPrincipled')
            bsdf.name = "du_hdrp_principled"
            bsdf.location = (0.0, 200.0)
        ntree.links.new(bsdf.outputs["BSDF"], out_node.inputs["Surface"])
        mat.update_tag()
        return {'FINISHED'}


classes = (
    MATERIAL_OT_hdrp_clear_slot,
    MATERIAL_OT_hdrp_focus_slot_node,
    MATERIAL_OT_hdrp_init_principled,
)
