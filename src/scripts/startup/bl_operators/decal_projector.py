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


class OBJECT_OT_decal_open_shader_editor(Operator):
    bl_idname = "object.decal_open_shader_editor"
    bl_label = "Edit in Shader Editor"
    bl_description = "Open the Shader Editor focused on this decal's shader node graph"
    bl_options = {'REGISTER', 'UNDO'}

    @classmethod
    def poll(cls, context):
        ob = context.object
        if ob is not None and ob.type == 'EMPTY' and ob.empty_display_type == 'DECAL' and ob.decal_projector:
            return True
        mat = getattr(context, "material", None)
        return mat is not None and getattr(mat, "is_decal", False)

    def execute(self, context):
        ob = context.object
        mat = None
        if ob is not None and ob.type == 'EMPTY' and ob.empty_display_type == 'DECAL' and ob.decal_projector:
            mat = ob.decal_projector.material
            if mat is None:
                mat = _create_decal_material()
                ob.decal_projector.material = mat
            else:
                mat.is_decal = True
        else:
            mat = getattr(context, "material", None)
            if mat is not None:
                mat.is_decal = True

        if mat is None:
            return {'CANCELLED'}

        # Ensure node tree exists and is populated before focusing.
        if mat.node_tree is None or len(mat.node_tree.nodes) == 0:
            mat.is_decal = True

        wm = context.window_manager
        target_win = context.window
        target_area = None

        # 1. Reuse an already visible Shader Editor in any open window.
        if wm:
            for win in wm.windows:
                if not win.screen:
                    continue
                for area in win.screen.areas:
                    if area.type == 'NODE_EDITOR' and getattr(area.spaces.active, "tree_type", "") == 'ShaderNodeTree':
                        target_win = win
                        target_area = area
                        break
                if target_area is not None:
                    break

        # 2. Otherwise open a new Shader Editor (Unity tab when in Unity mode, or split in Classic mode).
        if target_area is None and target_win and target_win.screen:
            screen = target_win.screen
            view_areas = [a for a in screen.areas if a.type == 'VIEW_3D']
            other_areas = [a for a in screen.areas if a.type not in {'PROPERTIES', 'OUTLINER', 'TOPBAR', 'STATUSBAR'}]
            candidates = view_areas or other_areas or list(screen.areas)
            host_area = max(candidates, key=lambda a: a.width * a.height) if candidates else None

            if host_area is not None:
                use_unity_tabs = getattr(context.preferences.view, "window_management", 'CLASSIC') == 'UNITY'
                if use_unity_tabs and hasattr(bpy.ops.screen, "unity_tab_add"):
                    ax = host_area.x + host_area.width // 2
                    ay = host_area.y + host_area.height // 2
                    with context.temp_override(window=target_win, screen=screen, area=host_area):
                        try:
                            # SPACE_NODE = 16
                            bpy.ops.screen.unity_tab_add(
                                space_type=16,
                                space_subtype=-1,
                                tab_preset=0,
                                area_x=ax,
                                area_y=ay,
                            )
                            host_area.ui_type = 'ShaderNodeTree'
                            target_area = host_area
                        except RuntimeError:
                            target_area = None

                if target_area is None:
                    before_areas = set(screen.areas)
                    with context.temp_override(window=target_win, screen=screen, area=host_area):
                        try:
                            bpy.ops.screen.area_split(direction='HORIZONTAL', factor=0.45)
                        except RuntimeError:
                            pass
                    new_areas = [a for a in screen.areas if a not in before_areas]
                    target_area = new_areas[0] if new_areas else host_area
                    target_area.ui_type = 'ShaderNodeTree'

        if target_area is not None and target_area.spaces.active is not None:
            snode = target_area.spaces.active
            if hasattr(snode, "tree_type") and snode.tree_type != 'ShaderNodeTree':
                target_area.ui_type = 'ShaderNodeTree'
                snode = target_area.spaces.active
            if hasattr(snode, "shader_type"):
                snode.shader_type = 'OBJECT'
            if hasattr(snode, "pin"):
                snode.pin = False
            region = next((r for r in target_area.regions if r.type == 'WINDOW'), None)
            if region is not None and target_win and target_win.screen:
                with context.temp_override(
                    window=target_win,
                    screen=target_win.screen,
                    area=target_area,
                    region=region,
                ):
                    try:
                        bpy.ops.node.view_all()
                    except RuntimeError:
                        pass
            target_area.tag_redraw()

        return {'FINISHED'}


class MATERIAL_OT_decal_reset_shader_nodes(Operator):
    bl_idname = "material.decal_reset_shader_nodes"
    bl_label = "Use Inspector Settings"
    bl_description = "Reset custom Shader Editor nodes back to default so Decal Projector Inspector maps and parameters drive the decal"
    bl_options = {'REGISTER', 'UNDO'}

    @classmethod
    def poll(cls, context):
        ob = context.object
        mat = None
        if ob is not None and ob.type == 'EMPTY' and ob.empty_display_type == 'DECAL' and ob.decal_projector:
            mat = ob.decal_projector.material
        else:
            mat = getattr(context, "material", None)
        return mat is not None and getattr(mat, "is_decal", False)

    def execute(self, context):
        ob = context.object
        mat = None
        if ob is not None and ob.type == 'EMPTY' and ob.empty_display_type == 'DECAL' and ob.decal_projector:
            mat = ob.decal_projector.material
        else:
            mat = getattr(context, "material", None)
        if mat is None or mat.node_tree is None:
            return {'CANCELLED'}
        nt = mat.node_tree
        nt.nodes.clear()
        out = nt.nodes.new("ShaderNodeOutputMaterial")
        out.location = (300.0, 300.0)
        bsdf = nt.nodes.new("ShaderNodeBsdfPrincipled")
        bsdf.location = (0.0, 300.0)
        nt.links.new(bsdf.outputs["BSDF"], out.inputs["Surface"])
        nt.nodes.active = out
        mat.update_tag()
        return {'FINISHED'}


classes = (
    OBJECT_OT_decal_projector_add,
    MATERIAL_OT_decal_new,
    OBJECT_OT_decal_open_shader_editor,
    MATERIAL_OT_decal_reset_shader_nodes,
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
