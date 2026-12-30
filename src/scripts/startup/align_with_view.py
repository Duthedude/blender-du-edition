# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Unity-style Align With View (Ctrl+Shift+F) for 3D Viewport."""

import bpy
from mathutils import Matrix


def _sync_camera_fov_from_viewport(context, cam_data, space, rv3d, src_cam):
    """Match target Camera's FOV / focal length (or ortho scale) to the current 3D Viewport."""
    if cam_data is None:
        return

    if rv3d.view_perspective == 'CAMERA':
        if src_cam is not None and src_cam.type == 'CAMERA' and src_cam.data is not None and src_cam.data != cam_data:
            src_data = src_cam.data
            cam_data.type = src_data.type
            cam_data.sensor_fit = src_data.sensor_fit
            cam_data.sensor_width = src_data.sensor_width
            cam_data.sensor_height = src_data.sensor_height
            cam_data.lens = src_data.lens
            cam_data.ortho_scale = src_data.ortho_scale
        return

    if rv3d.view_perspective == 'ORTHO':
        cam_data.type = 'ORTHO'
        v3d_lens = max(1.0, float(space.lens)) if space is not None else 50.0
        cam_data.ortho_scale = max(1e-4, float(rv3d.view_distance) * 36.0 / v3d_lens * 2.0)
        return

    # Perspective viewport: extract exact vertical half-FOV from rv3d.window_matrix[1][1]
    # (which already accounts for Blender's viewport zoom=2.0, sensor=36mm, and region aspect).
    cam_data.type = 'PERSP'
    m11 = abs(float(rv3d.window_matrix[1][1]))
    if m11 <= 1e-6:
        return
    tan_half_y = 1.0 / m11

    scene = context.scene
    render_aspect = 16.0 / 9.0
    if scene is not None:
        r = scene.render
        denom = max(1e-6, float(r.resolution_y) * float(r.pixel_aspect_y))
        render_aspect = max(1e-4, (float(r.resolution_x) * float(r.pixel_aspect_x)) / denom)

    fit = cam_data.sensor_fit
    if fit == 'AUTO':
        fit = 'HORIZONTAL' if render_aspect >= 1.0 else 'VERTICAL'

    if fit == 'VERTICAL':
        new_lens = (float(cam_data.sensor_height) * 0.5) / tan_half_y
    else:
        new_lens = (float(cam_data.sensor_width) * 0.5) / (tan_half_y * render_aspect)

    cam_data.lens = max(1.0, min(5000.0, new_lens))


class OBJECT_OT_align_with_view(bpy.types.Operator):
    """Move selected object(s) to the current 3D Viewport position, rotation, and (for cameras) FOV"""

    bl_idname = "object.align_with_view"
    bl_label = "Align With View"
    bl_options = {'REGISTER', 'UNDO'}

    @classmethod
    def poll(cls, context):
        return (
            context.space_data is not None
            and context.space_data.type == 'VIEW_3D'
            and context.region_data is not None
            and bool(context.selected_objects or context.active_object)
        )

    def execute(self, context):
        space = context.space_data
        rv3d = context.region_data
        src_cam = None
        if rv3d.view_perspective == 'CAMERA':
            src_cam = (
                space.camera
                if space is not None and space.use_local_camera and space.camera is not None
                else context.scene.camera
            )
            if src_cam is not None:
                view_mat = src_cam.matrix_world.copy()
            else:
                view_mat = rv3d.view_matrix.inverted()
        else:
            view_mat = rv3d.view_matrix.inverted()

        loc, rot, _ = view_mat.decompose()
        targets = list(context.selected_objects)
        if not targets and context.active_object is not None:
            targets = [context.active_object]

        for ob in targets:
            orig_scale = ob.matrix_world.to_scale()
            ob.matrix_world = Matrix.LocRotScale(loc, rot, orig_scale)
            if ob.type == 'CAMERA' and ob.data is not None:
                _sync_camera_fov_from_viewport(context, ob.data, space, rv3d, src_cam)

        return {'FINISHED'}


_addon_keymaps = []


def _ensure_keymap():
    wm = bpy.context.window_manager
    kc = wm.keyconfigs.addon if wm is not None else None
    if kc is None:
        return 0.1

    km = kc.keymaps.get('3D View')
    if km is None:
        km = kc.keymaps.new(name='3D View', space_type='VIEW_3D')

    for kmi in km.keymap_items:
        if kmi.idname == OBJECT_OT_align_with_view.bl_idname:
            return None

    kmi = km.keymap_items.new(
        OBJECT_OT_align_with_view.bl_idname,
        type='F',
        value='PRESS',
        ctrl=True,
        shift=True,
    )
    _addon_keymaps.append((km, kmi))
    return None


@bpy.app.handlers.persistent
def _on_load_post(_dummy):
    _ensure_keymap()


def register():
    bpy.utils.register_class(OBJECT_OT_align_with_view)
    if _on_load_post not in bpy.app.handlers.load_post:
        bpy.app.handlers.load_post.append(_on_load_post)
    if _ensure_keymap() is not None:
        if not bpy.app.timers.is_registered(_ensure_keymap):
            bpy.app.timers.register(_ensure_keymap, first_interval=0.1, persistent=True)


def unregister():
    if bpy.app.timers.is_registered(_ensure_keymap):
        bpy.app.timers.unregister(_ensure_keymap)
    if _on_load_post in bpy.app.handlers.load_post:
        bpy.app.handlers.load_post.remove(_on_load_post)

    for km, kmi in _addon_keymaps:
        try:
            km.keymap_items.remove(kmi)
        except Exception:
            pass
    _addon_keymaps.clear()

    bpy.utils.unregister_class(OBJECT_OT_align_with_view)
