# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

import bpy
from bpy.app.handlers import persistent
from bpy.props import (
    BoolProperty,
    EnumProperty,
    PointerProperty,
)
from bpy.types import Operator, PropertyGroup
from mathutils import Quaternion, Vector


_CONSTRAINT_NAME = "Billboard_CameraTrack"
_TIMER_INTERVAL = 0.03
_LAST_VIEW_STATE = {}
_CACHED_SPRITES = []
_CACHE_DIRTY = True
_IN_RENDER = False


def _ensure_timer_running():
    if not bpy.app.background and not bpy.app.timers.is_registered(_billboard_timer_cb):
        bpy.app.timers.register(_billboard_timer_cb, first_interval=_TIMER_INTERVAL, persistent=True)


def _refresh_sprite_cache(scene):
    global _CACHED_SPRITES, _CACHE_DIRTY
    if scene is None:
        _CACHED_SPRITES = []
    else:
        _CACHED_SPRITES = [ob for ob in scene.objects if _is_sprite_object(ob)]
    _CACHE_DIRTY = False
    if _CACHED_SPRITES:
        _ensure_timer_running()


def _is_sprite_object(ob):
    return ob is not None and bool(ob.get("du_billboard_sprite")) and hasattr(ob, "billboard_sprite")


def _get_active_view3d_eye(wm):
    """Return (mode, eye_pos, eye_dir) for the most relevant 3D Viewport, or None."""
    if wm is None:
        return None
    best_area = None
    best_rv3d = None
    best_score = -1.0
    for win in wm.windows:
        screen = win.screen
        if screen is None:
            continue
        for area in screen.areas:
            if area.type != 'VIEW_3D':
                continue
            space = area.spaces.active
            rv3d = space.region_3d if space else None
            if rv3d is None:
                continue
            score = float(area.width * area.height)
            if rv3d.view_perspective == 'PERSP':
                score *= 1.15
            if score > best_score:
                best_score = score
                best_area = area
                best_rv3d = rv3d
    if best_area is None or best_rv3d is None:
        return None

    persp = best_rv3d.view_perspective
    if persp == 'CAMERA':
        return ('CAMERA', None, None)

    view_inv = best_rv3d.view_matrix.inverted_safe()
    eye_pos = view_inv.translation.copy()
    # Blender view space looks along -Z, so +Z points back toward the eye.
    eye_dir = (view_inv.to_3x3() @ Vector((0.0, 0.0, 1.0))).normalized()
    return (persp, eye_pos, eye_dir)


def _apply_quat_to_object(ob, world_quat):
    if ob.parent is not None:
        if (
            ob.parent_type == 'BONE'
            and ob.parent.type == 'ARMATURE'
            and ob.parent_bone
            and ob.parent.pose is not None
            and ob.parent_bone in ob.parent.pose.bones
        ):
            pbone = ob.parent.pose.bones[ob.parent_bone]
            parent_mat = ob.parent.matrix_world @ pbone.matrix @ ob.matrix_parent_inverse
        elif ob.parent_type == 'VERTEX':
            parent_mat = ob.matrix_parent_inverse
        else:
            parent_mat = ob.parent.matrix_world @ ob.matrix_parent_inverse
        parent_q = parent_mat.to_quaternion()
        local_q = (parent_q.inverted() @ world_quat).normalized()
    else:
        local_q = world_quat

    mode = ob.rotation_mode
    if mode == 'QUATERNION':
        if abs(ob.rotation_quaternion.dot(local_q)) < 0.999999:
            ob.rotation_quaternion = local_q
            return True
    elif mode == 'AXIS_ANGLE':
        axis, angle = local_q.to_axis_angle()
        cur = ob.rotation_axis_angle
        if abs(cur[0] - angle) > 1e-4 or (Vector(cur[1:]) - axis).length > 1e-4:
            ob.rotation_axis_angle = (angle, axis.x, axis.y, axis.z)
            return True
    else:
        eul = local_q.to_euler(mode)
        cur = ob.rotation_euler
        if abs(cur.x - eul.x) > 1e-4 or abs(cur.y - eul.y) > 1e-4 or abs(cur.z - eul.z) > 1e-4:
            ob.rotation_euler = eul
            return True
    return False


def _ensure_sprite_constraint(ob, scene, mute=False):
    bs = ob.billboard_sprite
    target = bs.target_camera if bs.target_camera is not None else (scene.camera if scene else None)

    con = next((c for c in ob.constraints if c.name == _CONSTRAINT_NAME), None)
    want_type = 'LOCKED_TRACK' if bs.mode == 'CYLINDRICAL' else 'TRACK_TO'
    if con is not None and con.type != want_type:
        ob.constraints.remove(con)
        con = None

    if con is None:
        con = ob.constraints.new(want_type)
        con.name = _CONSTRAINT_NAME

    con.target = target
    con.track_axis = 'TRACK_Y'
    if want_type == 'LOCKED_TRACK':
        con.lock_axis = 'LOCK_Z'
    else:
        con.up_axis = 'UP_Z'
    con.mute = mute


def _update_sprite_orientation(ob, scene, eye_state):
    bs = ob.billboard_sprite
    # Explicit Target Camera or rendering always uses native constraint.
    if _IN_RENDER or bs.target_camera is not None or not bs.follow_viewport or eye_state is None:
        _ensure_sprite_constraint(ob, scene, mute=False)
        return False

    mode, eye_pos, eye_dir = eye_state
    if mode == 'CAMERA':
        _ensure_sprite_constraint(ob, scene, mute=False)
        return False

    # Free 3D Viewport (PERSP or ORTHO): mute constraint and orient directly to viewport eye.
    _ensure_sprite_constraint(ob, scene, mute=True)
    if mode == 'ORTHO':
        to_eye = eye_dir
    else:
        delta = eye_pos - ob.matrix_world.translation
        if delta.length_squared < 1e-8:
            return False
        to_eye = delta.normalized()

    if bs.mode == 'CYLINDRICAL':
        flat = Vector((to_eye.x, to_eye.y, 0.0))
        if flat.length_squared < 1e-8:
            return False
        world_q = flat.normalized().to_track_quat('Y', 'Z')
    else:
        world_q = to_eye.to_track_quat('Y', 'Z')

    return _apply_quat_to_object(ob, world_q)


def _sprite_update(self, context):
    ob = getattr(self, "id_data", None)
    scene = getattr(context, "scene", None) if context else None
    wm = getattr(context, "window_manager", None) if context else None
    if ob is not None and _is_sprite_object(ob):
        _LAST_VIEW_STATE.clear()
        eye_state = _get_active_view3d_eye(wm)
        _update_sprite_orientation(ob, scene, eye_state)
        ob.update_tag()


def _billboard_timer_cb():
    if bpy.app.background:
        return None
    ctx = bpy.context
    scene = getattr(ctx, "scene", None)
    wm = getattr(ctx, "window_manager", None)
    if scene is None or wm is None:
        return _TIMER_INTERVAL

    if _CACHE_DIRTY:
        _refresh_sprite_cache(scene)

    sprites = []
    for ob in _CACHED_SPRITES:
        try:
            if ob.name in scene.objects and _is_sprite_object(ob):
                sprites.append(ob)
        except ReferenceError:
            pass
    if len(sprites) != len(_CACHED_SPRITES):
        _CACHED_SPRITES[:] = sprites
    if not sprites:
        return None

    eye_state = _get_active_view3d_eye(wm)
    if eye_state is None:
        return _TIMER_INTERVAL

    mode, eye_pos, eye_dir = eye_state
    cam_ptr = scene.camera.as_pointer() if scene.camera else 0
    key = (
        mode,
        cam_ptr,
        tuple(round(v, 4) for v in eye_pos) if eye_pos is not None else None,
        tuple(round(v, 4) for v in eye_dir) if eye_dir is not None else None,
        tuple((ob.as_pointer(), tuple(round(v, 4) for v in ob.matrix_world.translation)) for ob in sprites),
        _IN_RENDER,
    )
    if _LAST_VIEW_STATE.get("key") == key:
        return _TIMER_INTERVAL
    _LAST_VIEW_STATE["key"] = key

    changed = False
    for ob in sprites:
        if _update_sprite_orientation(ob, scene, eye_state):
            changed = True
    if changed:
        for win in wm.windows:
            if win.screen is None:
                continue
            for area in win.screen.areas:
                if area.type == 'VIEW_3D':
                    area.tag_redraw()
    return _TIMER_INTERVAL


@persistent
def _on_render_pre(scene, _depsgraph=None):
    global _IN_RENDER
    _IN_RENDER = True
    _LAST_VIEW_STATE.clear()
    for ob in scene.objects:
        if _is_sprite_object(ob):
            _ensure_sprite_constraint(ob, scene, mute=False)


@persistent
def _on_render_done(_scene, _depsgraph=None):
    global _IN_RENDER
    _IN_RENDER = False
    _LAST_VIEW_STATE.clear()


@persistent
def _on_depsgraph_update(scene, depsgraph=None):
    global _CACHE_DIRTY
    if depsgraph is not None:
        try:
            if not (depsgraph.id_type_updated('OBJECT') or depsgraph.id_type_updated('SCENE')):
                return
        except Exception:
            pass
    _CACHE_DIRTY = True
    _refresh_sprite_cache(scene)


@persistent
def _on_load_post(_dummy):
    global _CACHE_DIRTY
    _LAST_VIEW_STATE.clear()
    _CACHE_DIRTY = True
    _refresh_sprite_cache(getattr(bpy.context, "scene", None))


class BillboardSpriteSettings(PropertyGroup):
    mode: EnumProperty(
        name="Mode",
        description="How the billboard sprite rotates to face the camera",
        items=(
            ('SPHERICAL', "Spherical", "Always face the camera on all axes while staying upright", 0),
            ('CYLINDRICAL', "Cylindrical", "Rotate only around world Z axis (ideal for fire, smoke, trees)", 1),
        ),
        default='SPHERICAL',
        update=_sprite_update,
    )
    follow_viewport: BoolProperty(
        name="Follow Viewport",
        description="Auto-rotate toward the 3D Viewport eye when orbiting (uses Scene Camera in Camera View and Renders)",
        default=True,
        update=_sprite_update,
    )
    target_camera: PointerProperty(
        name="Camera",
        description="Lock to a specific camera (leave empty to follow active Scene Camera / Viewport)",
        type=bpy.types.Object,
        poll=lambda _self, ob: ob.type == 'CAMERA',
        update=_sprite_update,
    )


def _create_sprite_mesh(name="BillboardSprite"):
    # Quad in local XZ facing +Y so TRACK_TO/LOCKED_TRACK (TRACK_Y, UP_Z) aims normal at camera.
    verts = [
        (0.5, 0.0, -0.5),
        (-0.5, 0.0, -0.5),
        (-0.5, 0.0, 0.5),
        (0.5, 0.0, 0.5),
    ]
    faces = [(0, 1, 2, 3)]
    mesh = bpy.data.meshes.new(name)
    mesh.from_pydata(verts, [], faces)
    mesh.update()

    uv_layer = mesh.uv_layers.new(name="UVMap")
    uvs = [
        (0.0, 0.0),
        (1.0, 0.0),
        (1.0, 1.0),
        (0.0, 1.0),
    ]
    for loop_idx, uv in enumerate(uvs):
        uv_layer.data[loop_idx].uv = uv
    return mesh


def _create_sprite_material(name="BillboardSprite_Mat"):
    mat = bpy.data.materials.new(name)
    mat.surface_render_method = 'BLENDED'
    mat.use_backface_culling = False
    mat.use_transparent_shadow = False

    nt = mat.node_tree
    bsdf = next((n for n in nt.nodes if n.type == 'BSDF_PRINCIPLED'), None)
    if bsdf is not None:
        bsdf.inputs["Base Color"].default_value = (1.0, 1.0, 1.0, 1.0)
        bsdf.inputs["Roughness"].default_value = 1.0
        bsdf.inputs["Specular IOR Level"].default_value = 0.5
        bsdf.inputs["Emission Color"].default_value = (1.0, 1.0, 1.0, 1.0)
        bsdf.inputs["Emission Strength"].default_value = 1.0
    if hasattr(mat, "hdrp_emission_multiply_base"):
        mat.hdrp_emission_multiply_base = True
    return mat


class OBJECT_OT_billboard_sprite_add(Operator):
    """Add a standalone camera-facing Billboard Sprite"""
    bl_idname = "object.billboard_sprite_add"
    bl_label = "Sprite (Billboard)"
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

        mesh = _create_sprite_mesh("BillboardSprite")
        ob = bpy.data.objects.new("BillboardSprite", mesh)
        ob.location = scene.cursor.location.copy()
        ob.visible_shadow = False
        ob["du_billboard_sprite"] = True

        mat = _create_sprite_material("BillboardSprite_Mat")
        ob.data.materials.append(mat)

        # Always place directly in root Scene Collection.
        scene.collection.objects.link(ob)

        ob.billboard_sprite.mode = 'SPHERICAL'
        ob.billboard_sprite.follow_viewport = True
        ob.billboard_sprite.target_camera = None
        eye_state = _get_active_view3d_eye(context.window_manager)
        _update_sprite_orientation(ob, scene, eye_state)
        _LAST_VIEW_STATE.clear()

        space_data = context.space_data
        if space_data and space_data.type == 'VIEW_3D' and space_data.local_view:
            ob.local_view_set(space_data, True)

        ob.select_set(True)
        view_layer.objects.active = ob
        ob.update_tag()
        _refresh_sprite_cache(scene)
        return {'FINISHED'}


classes = (
    BillboardSpriteSettings,
    OBJECT_OT_billboard_sprite_add,
)


def register():
    bpy.types.Object.billboard_sprite = PointerProperty(
        name="Billboard Sprite",
        description="Camera-facing billboard sprite settings",
        type=BillboardSpriteSettings,
    )
    if _on_render_pre not in bpy.app.handlers.render_pre:
        bpy.app.handlers.render_pre.append(_on_render_pre)
    if _on_render_done not in bpy.app.handlers.render_post:
        bpy.app.handlers.render_post.append(_on_render_done)
    if _on_render_done not in bpy.app.handlers.render_cancel:
        bpy.app.handlers.render_cancel.append(_on_render_done)
    if _on_load_post not in bpy.app.handlers.load_post:
        bpy.app.handlers.load_post.append(_on_load_post)
    if _on_depsgraph_update not in bpy.app.handlers.depsgraph_update_post:
        bpy.app.handlers.depsgraph_update_post.append(_on_depsgraph_update)
    if not bpy.app.background:
        _refresh_sprite_cache(getattr(bpy.context, "scene", None))


def unregister():
    if bpy.app.timers.is_registered(_billboard_timer_cb):
        bpy.app.timers.unregister(_billboard_timer_cb)
    for h_list, fn in (
        (bpy.app.handlers.render_pre, _on_render_pre),
        (bpy.app.handlers.render_post, _on_render_done),
        (bpy.app.handlers.render_cancel, _on_render_done),
        (bpy.app.handlers.load_post, _on_load_post),
        (bpy.app.handlers.depsgraph_update_post, _on_depsgraph_update),
    ):
        if fn in h_list:
            h_list.remove(fn)
    if hasattr(bpy.types.Object, "billboard_sprite"):
        del bpy.types.Object.billboard_sprite
