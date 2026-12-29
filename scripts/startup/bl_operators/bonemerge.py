# Built-in Bonemerge operator and UI (Blender Du's Edition core).

import json
import math
import re
import bpy
from bpy.props import BoolProperty, StringProperty
from bpy.types import Operator, Panel, PropertyGroup
from mathutils import Matrix, Vector


_CONSTRAINT_PREFIX = "DU_BM_"
_PROP_TARGET = "du_bm_target"
_PROP_ORIG_MW = "du_bm_orig_mw"
_PROP_ORIG_PARENT = "du_bm_orig_parent"
_PROP_ORIG_PARENT_TYPE = "du_bm_orig_parent_type"
_PROP_ORIG_PARENT_BONE = "du_bm_orig_parent_bone"
_PROP_ORIG_MPI = "du_bm_orig_mpi"
_PROP_ORIG_HIDE = "du_bm_orig_hide"
_PROP_ORIG_HIDE_SELECT = "du_bm_orig_hide_select"
_PROP_ORIG_BONE_PARENTS = "du_bm_orig_bone_parents"

_META_BG = "du_bodygroups_v1"
_META_SKINS = "du_skins_v1"
_META_SKIN_REFS = "du_skin_mat_refs"
_META_EYES = "du_eye_rig_v1"
_META_SUBCOL_CAT = "du_bg_category"
_PROP_BG_PREFIX = "du_bg_s_"
_PROP_OWNER_SIG = "_du_mv_sig"

_GENERIC_BG_TITLES = {"variant", "variants", "base", "fit", "sleeve fit", "position", "color", "shell", "custom", "group"}

_RIG_PREFIXES = (
    "valvebiped.bip01_",
    "valvebiped.bip01 ",
    "valvebiped.",
    "bip001_",
    "bip001 ",
    "bip01_",
    "bip01 ",
    "cc_base_",
    "mixamorig:",
    "mixamorig_",
    "chr_",
    "def-",
    "def_",
    "org-",
    "org_",
    "jnt_",
    "sk_",
    "rig_",
)

# Canonical token -> ordered fallback canonical tokens (side token is always preserved separately)
_ALIAS_GROUPS = {
    "pelvis": ("hips", "hip", "pelvis"),
    "hips": ("pelvis", "hips", "hip"),
    "hip": ("pelvis", "hips"),
    "spine": ("spine", "spine1", "spine01"),
    "spine1": ("spine1", "spine01", "spine"),
    "spine01": ("spine1", "spine"),
    "spine2": ("spine2", "spine02", "spine1", "chest"),
    "spine02": ("spine2", "spine1", "chest"),
    "spine3": ("spine3", "spine03", "spine4", "upperchest", "chest", "ribcage"),
    "spine03": ("spine3", "spine4", "upperchest", "chest"),
    "spine4": ("spine4", "spine3", "upperchest", "chest", "ribcage"),
    "ribcage": ("ribcage", "spine4", "spine3", "upperchest", "chest"),
    "chest": ("chest", "spine2", "spine3", "spine4", "ribcage"),
    "upperchest": ("upperchest", "ribcage", "spine4", "spine3", "chest"),
    "neck": ("neck", "neck1", "neck01"),
    "neck1": ("neck1", "neck01", "neck"),
    "neck01": ("neck1", "neck"),
    "head": ("head", "head1", "head01"),
    "head1": ("head1", "head", "head01"),
    "head01": ("head1", "head"),
    "shoulder": ("shoulder", "clavicle"),
    "clavicle": ("clavicle", "shoulder"),
    "upperarm": ("upperarm", "arm", "uparm"),
    "arm": ("upperarm", "arm"),
    "forearm": ("forearm", "lowerarm", "elbow"),
    "lowerarm": ("forearm", "lowerarm"),
    "hand": ("hand", "wrist"),
    "wrist": ("hand", "wrist"),
    "thigh": ("thigh", "upleg", "upperleg"),
    "upleg": ("thigh", "upleg", "upperleg"),
    "upperleg": ("thigh", "upleg"),
    "calf": ("calf", "lowerleg", "shin", "leg", "knee"),
    "lowerleg": ("calf", "lowerleg", "shin", "leg"),
    "shin": ("calf", "lowerleg", "shin", "leg"),
    "leg": ("calf", "lowerleg", "shin", "leg"),
    "foot": ("foot", "ankle"),
    "ankle": ("foot", "ankle"),
    "toe": ("toe", "toe0", "toebase"),
    "toe0": ("toe0", "toe", "toebase"),
    "toebase": ("toebase", "toe0", "toe"),
}

_PANEL_CACHE = {}


def _is_child_of(obj, parent):
    cur = obj.parent
    seen = set()
    while cur and cur not in seen:
        if cur == parent:
            return True
        seen.add(cur)
        cur = cur.parent
    return False


def _strip_prefix(name_low):
    changed = True
    while changed:
        changed = False
        for p in _RIG_PREFIXES:
            if name_low.startswith(p):
                name_low = name_low[len(p):]
                changed = True
                break
    return name_low


def _canonical_side_and_part(bone_name):
    raw = _strip_prefix(bone_name.strip().lower())
    raw = raw.replace(" ", "_").replace(".", "_").replace("-", "_")
    raw = re.sub(r"_+", "_", raw).strip("_")

    side = ""
    part = raw
    m = re.match(r"^(left|right|l|r)_(.+)$", raw)
    if m:
        side = "l" if m.group(1) in ("l", "left") else "r"
        part = m.group(2)
    else:
        m2 = re.match(r"^(.+?)_(left|right|l|r)$", raw)
        if m2:
            part = m2.group(1)
            side = "l" if m2.group(2) in ("l", "left") else "r"
        elif raw.startswith("l") and len(raw) > 2 and raw[1:] in (
            "thigh", "calf", "foot", "toe", "toe0", "hand", "forearm", "upperarm", "clavicle", "shoulder"
        ):
            side = "l"
            part = raw[1:]
        elif raw.startswith("r") and len(raw) > 2 and raw[1:] in (
            "thigh", "calf", "foot", "toe", "toe0", "hand", "forearm", "upperarm", "clavicle", "shoulder"
        ):
            side = "r"
            part = raw[1:]

    # Do not collapse twist/helper bones onto primary deform bones
    if "twist" in part or "roll" in part or "corrective" in part or "helper" in part:
        return side, part, True
    return side, part, False


def build_bone_map(root_arm, child_arm):
    """Return (bone_map, unique_bones) where bone_map[child_name] = (root_name, 'EXACT'|'ALIAS')."""
    root_bones = root_arm.data.bones
    child_bones = child_arm.data.bones
    root_names = set(root_bones.keys())

    bone_map = {}
    used_root = set()

    # Pass 1: exact name match
    for b in child_bones:
        if b.name in root_names:
            bone_map[b.name] = (b.name, "EXACT")
            used_root.add(b.name)

    # Index root bones by (side, part)
    root_index = {}
    for b in root_bones:
        side, part, is_helper = _canonical_side_and_part(b.name)
        key = (side, part)
        lst = root_index.setdefault(key, [])
        lst.append((is_helper, len(b.name), b.name))
    for k in root_index:
        root_index[k].sort()

    # Pass 2: prefix-stripped + alias match for unmatched child bones
    unique_bones = []
    for b in child_bones:
        if b.name in bone_map:
            continue
        side, part, is_helper = _canonical_side_and_part(b.name)
        if is_helper:
            unique_bones.append(b.name)
            continue

        candidates = (part,) + tuple(p for p in _ALIAS_GROUPS.get(part, ()) if p != part)
        matched = None
        for allow_shared in (False, True):
            for cand in candidates:
                hits = root_index.get((side, cand))
                if not hits:
                    continue
                for h_helper, _, rname in hits:
                    if h_helper:
                        continue
                    if not allow_shared and rname in used_root:
                        continue
                    matched = rname
                    break
                if matched:
                    break
            if matched:
                break

        if matched:
            bone_map[b.name] = (matched, "ALIAS")
            used_root.add(matched)
        else:
            unique_bones.append(b.name)

    return bone_map, unique_bones


def resolve_single_bone_anchor(root_arm, child_arm, bone_map, manual_anchor=""):
    """Return (child_bone_name, root_bone_name) if child_arm is a 1-bone bonemerge rig, else None."""
    if len(child_arm.data.bones) != 1:
        return None
    cname = child_arm.data.bones[0].name
    if manual_anchor and manual_anchor in root_arm.data.bones:
        return (cname, manual_anchor)
    if cname in bone_map:
        return (cname, bone_map[cname][0])
    low = cname.lower()
    if "head" in low:
        for rb in root_arm.data.bones:
            s, p, h = _canonical_side_and_part(rb.name)
            if not h and s == "" and p in ("head1", "head", "head01"):
                return (cname, rb.name)
    return None


def _armature_z_span(arm):
    if not arm.data.bones:
        return 0.0
    zs = [b.head_local.z for b in arm.data.bones]
    return max(zs) - min(zs)


def _is_armature_posed(arm):
    for pb in arm.pose.bones:
        mb = pb.matrix_basis
        for r in range(4):
            for c in range(4):
                expected = 1.0 if r == c else 0.0
                if abs(mb[r][c] - expected) > 1e-3:
                    return True
    return False


def get_rig_owned_objects(scene, arm):
    """Collect objects belonging to arm inside the current scene (preserving Empty hierarchies)."""
    owned = []
    seen = set()
    for obj in scene.objects:
        if obj == arm or obj in seen:
            continue
        if _is_child_of(obj, arm):
            owned.append(obj)
            seen.add(obj)
        elif any(m.type == "ARMATURE" and m.object == arm for m in obj.modifiers):
            owned.append(obj)
            seen.add(obj)
            # Also include ancestors (e.g. wrapper Empty) if they only wrap this clothing item
    return owned


def set_parent_keep_transform(obj, parent, parent_type="OBJECT", parent_bone="", use_rest_bone=False):
    """Direct parent assignment without bpy.ops (safe on hidden/excluded collections and posed armatures)."""
    saved_mw = obj.matrix_world.copy()
    obj.parent = parent
    if parent is None:
        obj.parent_type = "OBJECT"
        obj.parent_bone = ""
        obj.matrix_parent_inverse = Matrix.Identity(4)
        obj.matrix_world = saved_mw
        return

    obj.parent_type = parent_type
    if parent_type == "BONE" and parent.type == "ARMATURE" and parent_bone in parent.data.bones:
        obj.parent_bone = parent_bone
        rest_bone = parent.data.bones[parent_bone]
        tail_offset = Matrix.Translation((0.0, rest_bone.length, 0.0))
        if use_rest_bone:
            # Object is currently aligned in parent's REST space: bind against rest bone so posed parent
            # immediately moves the object into the active pose (matching skinned vertices).
            rest_parent_world = parent.matrix_world @ rest_bone.matrix_local @ tail_offset
            try:
                obj.matrix_parent_inverse = rest_parent_world.inverted()
            except ValueError:
                obj.matrix_parent_inverse = Matrix.Identity(4)
            obj.matrix_basis = saved_mw
            return
        pb = parent.pose.bones.get(parent_bone)
        bone_mat = pb.matrix if pb is not None else rest_bone.matrix_local
        parent_world = parent.matrix_world @ bone_mat @ tail_offset
    else:
        obj.parent_type = "OBJECT"
        obj.parent_bone = ""
        parent_world = parent.matrix_world

    try:
        obj.matrix_parent_inverse = parent_world.inverted()
    except ValueError:
        obj.matrix_parent_inverse = Matrix.Identity(4)
    obj.matrix_world = saved_mw


def _enter_edit_mode(context, arm):
    """Safely switch arm into EDIT mode even when invoked from Outliner."""
    prev_active = context.view_layer.objects.active
    prev_mode = context.mode
    saved_hide_vp = arm.hide_viewport
    saved_hide_get = arm.hide_get()
    saved_hide_sel = arm.hide_select
    if saved_hide_vp:
        arm.hide_viewport = False
    if saved_hide_get:
        arm.hide_set(False)
    if saved_hide_sel:
        arm.hide_select = False

    if context.mode != "OBJECT":
        try:
            bpy.ops.object.mode_set(mode="OBJECT")
        except Exception:
            pass
    context.view_layer.objects.active = arm
    with context.temp_override(object=arm, active_object=arm, selected_objects=[arm], selected_editable_objects=[arm]):
        bpy.ops.object.mode_set(mode="EDIT")
    return (prev_active, prev_mode, saved_hide_vp, saved_hide_get, saved_hide_sel)


def _exit_edit_mode(context, arm, state):
    prev_active, _, saved_hide_vp, saved_hide_get, saved_hide_sel = state
    with context.temp_override(object=arm, active_object=arm, selected_objects=[arm], selected_editable_objects=[arm]):
        bpy.ops.object.mode_set(mode="OBJECT")
    arm.hide_viewport = saved_hide_vp
    arm.hide_set(saved_hide_get)
    arm.hide_select = saved_hide_sel
    if prev_active and prev_active.name in context.view_layer.objects:
        context.view_layer.objects.active = prev_active


def _remove_bm_constraints(arm):
    for pb in arm.pose.bones:
        for con in [c for c in pb.constraints if c.name.startswith(_CONSTRAINT_PREFIX)]:
            pb.constraints.remove(con)


def _restore_bone_parents(context, arm):
    raw = arm.get(_PROP_ORIG_BONE_PARENTS)
    if not raw:
        return
    try:
        saved = json.loads(raw)
    except Exception:
        return
    if not saved:
        return
    if not arm.visible_get() and arm.name not in context.view_layer.objects:
        return
    state = _enter_edit_mode(context, arm)
    try:
        ebones = arm.data.edit_bones
        for bname, info in saved.items():
            if bname not in ebones:
                continue
            pname, use_conn = info
            eb = ebones[bname]
            eb.parent = ebones[pname] if (pname and pname in ebones) else None
            eb.use_connect = bool(use_conn)
    finally:
        _exit_edit_mode(context, arm, state)


def detach_armature(context, child_arm):
    """Undo legacy Live Bonemerge cleanly, restoring original constraints, hierarchy, transform, and visibility."""
    if not child_arm or child_arm.type != "ARMATURE":
        return False
    was_merged = _PROP_TARGET in child_arm or any(
        c.name.startswith(_CONSTRAINT_PREFIX)
        for pb in child_arm.pose.bones
        for c in pb.constraints
    )
    if not was_merged:
        return False

    _remove_bm_constraints(child_arm)
    _restore_bone_parents(context, child_arm)

    orig_parent_name = child_arm.get(_PROP_ORIG_PARENT, "")
    orig_parent = bpy.data.objects.get(orig_parent_name) if orig_parent_name else None
    orig_ptype = child_arm.get(_PROP_ORIG_PARENT_TYPE, "OBJECT")
    orig_pbone = child_arm.get(_PROP_ORIG_PARENT_BONE, "")
    orig_mpi = child_arm.get(_PROP_ORIG_MPI)
    orig_mw = child_arm.get(_PROP_ORIG_MW)

    child_arm.parent = orig_parent
    if orig_parent is not None:
        child_arm.parent_type = orig_ptype
        child_arm.parent_bone = orig_pbone if orig_ptype == "BONE" else ""
        if orig_mpi and len(orig_mpi) == 16:
            child_arm.matrix_parent_inverse = Matrix([orig_mpi[i:i + 4] for i in range(0, 16, 4)])
    else:
        child_arm.parent_type = "OBJECT"
        child_arm.parent_bone = ""
        child_arm.matrix_parent_inverse = Matrix.Identity(4)

    if orig_mw and len(orig_mw) == 16:
        child_arm.matrix_world = Matrix([orig_mw[i:i + 4] for i in range(0, 16, 4)])

    if _PROP_ORIG_HIDE in child_arm:
        child_arm.hide_set(bool(child_arm[_PROP_ORIG_HIDE]))
    if _PROP_ORIG_HIDE_SELECT in child_arm:
        child_arm.hide_select = bool(child_arm[_PROP_ORIG_HIDE_SELECT])

    for k in (
        _PROP_TARGET,
        _PROP_ORIG_MW,
        _PROP_ORIG_PARENT,
        _PROP_ORIG_PARENT_TYPE,
        _PROP_ORIG_PARENT_BONE,
        _PROP_ORIG_MPI,
        _PROP_ORIG_HIDE,
        _PROP_ORIG_HIDE_SELECT,
        _PROP_ORIG_BONE_PARENTS,
    ):
        if k in child_arm:
            del child_arm[k]

    context.view_layer.update()
    return True


def _align_child_to_root(root_arm, child_arm, anchor_pair, auto_fit_scale):
    """Align child_arm to root_arm rest space (handles 1-bone origin-anchored items, unit scales, and height scaling)."""
    _, _, child_sc = child_arm.matrix_world.decompose()
    r_loc, r_rot, root_sc = root_arm.matrix_world.decompose()
    r_span = _armature_z_span(root_arm)
    c_span = _armature_z_span(child_arm)

    # Preserve intentional unit-conversion scale on child_arm (e.g. 0.01 cm FBX rigs)
    target_sc = root_sc.copy()
    if auto_fit_scale:
        if c_span > 1e-4 and r_span > 1e-4:
            ratio = r_span / c_span
            if abs(ratio - 1.0) > 0.01:
                target_sc = root_sc * ratio
    elif c_span > 1e-4 and r_span > 1e-4:
        child_sc_avg = (abs(child_sc.x) + abs(child_sc.y) + abs(child_sc.z)) / 3.0
        if abs(child_sc_avg - 1.0) > 0.05:
            raw_err = abs(c_span - r_span)
            scaled_err = abs(c_span * child_sc_avg - r_span)
            if scaled_err * 4.0 < raw_err:
                target_sc = Vector((root_sc.x * child_sc.x, root_sc.y * child_sc.y, root_sc.z * child_sc.z))

    if anchor_pair is not None:
        cname, rname = anchor_pair
        r_rest = root_arm.data.bones[rname].matrix_local.translation
        c_rest = child_arm.data.bones[cname].matrix_local.translation
        base_mw = Matrix.LocRotScale(r_loc, r_rot, target_sc)
        r_world_head = root_arm.matrix_world @ r_rest
        c_world_head = base_mw @ c_rest
        base_mw.translation += (r_world_head - c_world_head)
        child_arm.matrix_world = base_mw
        return

    child_arm.matrix_world = Matrix.LocRotScale(r_loc, r_rot, target_sc)


def _ensure_unique_mesh_for_vg_rename(mesh_obj, owned_set, bone_map):
    """Avoid mutating vertex group names on a Mesh datablock shared with an unrelated character."""
    if not mesh_obj.data or mesh_obj.data.users <= 1:
        return
    needs_rename = any(
        tag == "ALIAS" and cname != rname and cname in mesh_obj.vertex_groups
        for cname, (rname, tag) in bone_map.items()
    )
    if not needs_rename:
        return
    for other in bpy.data.objects:
        if other != mesh_obj and other.data == mesh_obj.data and other not in owned_set:
            mesh_obj.data = mesh_obj.data.copy()
            return


def _merge_vertex_groups(mesh_obj, bone_map):
    """Rename aliased vertex groups on mesh_obj, merging weights if target group already exists."""
    vgs = mesh_obj.vertex_groups
    for cname, (rname, tag) in bone_map.items():
        if tag != "ALIAS" or cname == rname or cname not in vgs:
            continue
        src_vg = vgs[cname]
        if rname not in vgs:
            src_vg.name = rname
            continue
        dst_vg = vgs[rname]
        src_idx = src_vg.index
        for v in mesh_obj.data.vertices:
            for g in v.groups:
                if g.group == src_idx and g.weight > 0.0:
                    dst_vg.add([v.index], g.weight, "ADD")
                    break
        vgs.remove(src_vg)


def _copy_unique_bone_constraints(root_arm, child_arm, bone_names, bone_map):
    """Preserve procedural pose constraints (twist bones, eye rigs, jiggle limits) on transferred unique bones."""
    if not root_arm.pose or not child_arm.pose:
        return
    for bname in bone_names:
        src_pb = child_arm.pose.bones.get(bname)
        dst_pb = root_arm.pose.bones.get(bname)
        if src_pb is None or dst_pb is None:
            continue
        dst_pb.rotation_mode = src_pb.rotation_mode
        dst_pb.lock_location = src_pb.lock_location
        dst_pb.lock_rotation = src_pb.lock_rotation
        dst_pb.lock_rotation_w = src_pb.lock_rotation_w
        dst_pb.lock_scale = src_pb.lock_scale
        for src_con in src_pb.constraints:
            if src_con.name.startswith(_CONSTRAINT_PREFIX):
                continue
            dst_con = dst_pb.constraints.new(src_con.type)
            for prop in src_con.bl_rna.properties:
                pid = prop.identifier
                if pid in ("rna_type", "type", "is_valid", "error_location", "error_rotation") or prop.is_readonly:
                    continue
                try:
                    setattr(dst_con, pid, getattr(src_con, pid))
                except Exception:
                    pass
            if hasattr(dst_con, "target") and getattr(src_con, "target", None) == child_arm:
                dst_con.target = root_arm
                if hasattr(dst_con, "subtarget"):
                    st = getattr(src_con, "subtarget", "")
                    if st in bone_map:
                        dst_con.subtarget = bone_map[st][0]


def _transfer_unique_bones(context, root_arm, child_arm, bone_map, unique_bones):
    """Copy unique bones from child_arm into root_arm preserving world rest matrices, hierarchy, and constraints."""
    if not unique_bones:
        return 0

    root_inv = root_arm.matrix_world.inverted()
    child_mw = child_arm.matrix_world
    unique_set = set(unique_bones)

    bone_specs = []
    for bname in unique_bones:
        b = child_arm.data.bones.get(bname)
        if b is None:
            continue
        w_mat = child_mw @ b.matrix_local
        local_mat = root_inv @ w_mat
        head = local_mat.translation
        tail = root_inv @ (child_mw @ b.tail_local)
        if (tail - head).length < 1e-5:
            tail = head + (local_mat.to_3x3() @ Vector((0.0, max(0.01, b.length), 0.0)))
        parent_name = ""
        if b.parent:
            if b.parent.name in bone_map:
                parent_name = bone_map[b.parent.name][0]
            elif b.parent.name in unique_set:
                parent_name = b.parent.name
        bone_specs.append((
            bname,
            local_mat,
            head,
            tail,
            parent_name,
            b.use_deform,
            b.use_connect,
            b.use_inherit_rotation,
            b.inherit_scale,
            b.use_local_location,
        ))

    state = _enter_edit_mode(context, root_arm)
    created_names = []
    try:
        ebones = root_arm.data.edit_bones
        for bname, local_mat, head, tail, _, use_def, _, inh_rot, inh_sc, loc_loc in bone_specs:
            if bname in ebones:
                continue
            eb = ebones.new(bname)
            eb.head = head
            eb.tail = tail
            eb.matrix = local_mat
            eb.use_deform = use_def
            eb.use_inherit_rotation = inh_rot
            eb.inherit_scale = inh_sc
            eb.use_local_location = loc_loc
            created_names.append(bname)
        for bname, _, _, _, parent_name, _, use_conn, _, _, _ in bone_specs:
            if bname not in ebones or not parent_name or parent_name not in ebones:
                continue
            eb = ebones[bname]
            eb.parent = ebones[parent_name]
            eb.use_connect = bool(use_conn)
    finally:
        _exit_edit_mode(context, root_arm, state)

    if created_names:
        _copy_unique_bone_constraints(root_arm, child_arm, created_names, bone_map)
    return len(created_names)


def merge_destructive(context, root_arm, child_arm, auto_fit_scale=False, manual_anchor=""):
    """Merge child_arm into root_arm and remove child_arm completely (leaving only 1 skeleton)."""
    if child_arm == root_arm:
        return (0, 0, 0, 0, "skipped", [])

    if _PROP_TARGET in child_arm:
        detach_armature(context, child_arm)

    bone_map, unique_bones = build_bone_map(root_arm, child_arm)
    anchor_pair = resolve_single_bone_anchor(root_arm, child_arm, bone_map, manual_anchor)
    if anchor_pair is not None:
        cname, rname = anchor_pair
        bone_map = {cname: (rname, "ALIAS" if cname != rname else "EXACT")}
        unique_bones = []

    if not bone_map:
        return (0, 0, len(unique_bones), 0, "no_match", [])

    owned_objs = get_rig_owned_objects(context.scene, child_arm)
    owned_set = set(owned_objs)

    # Record pre-alignment world matrices for any unparented owned objects (bound only via Armature modifier)
    old_child_mw = child_arm.matrix_world.copy()
    unparented_roots = {}
    for obj in owned_objs:
        if not _is_child_of(obj, child_arm):
            # Only transform top-level roots not already parented under another owned object
            if obj.parent is None or obj.parent not in owned_set:
                unparented_roots[obj] = obj.matrix_world.copy()

    _align_child_to_root(root_arm, child_arm, anchor_pair, auto_fit_scale if anchor_pair is None else False)
    context.view_layer.update()

    if unparented_roots:
        try:
            delta_mw = child_arm.matrix_world @ old_child_mw.inverted()
        except ValueError:
            delta_mw = Matrix.Identity(4)
        for obj, orig_mw in unparented_roots.items():
            obj.matrix_world = delta_mw @ orig_mw
        context.view_layer.update()

    transferred = _transfer_unique_bones(context, root_arm, child_arm, bone_map, unique_bones)

    rebound = 0
    for obj in owned_objs:
        if obj.type == "MESH":
            _ensure_unique_mesh_for_vg_rename(obj, owned_set, bone_map)
            _merge_vertex_groups(obj, bone_map)
            root_mod = next((m for m in obj.modifiers if m.type == "ARMATURE" and m.object == root_arm), None)
            child_mods = [m for m in obj.modifiers if m.type == "ARMATURE" and m.object == child_arm]
            if child_mods:
                if root_mod is None:
                    child_mods[0].object = root_arm
                    for dup in child_mods[1:]:
                        obj.modifiers.remove(dup)
                else:
                    for dup in child_mods:
                        obj.modifiers.remove(dup)
            rebound += 1

        # Reparent direct children of child_arm AND top-level unparented clothing meshes onto root_arm
        if obj.parent == child_arm:
            p_type = obj.parent_type
            p_bone = obj.parent_bone
            if p_type == "BONE":
                mapped_bone = bone_map.get(p_bone, (p_bone, ""))[0] if p_bone in bone_map else p_bone
                if mapped_bone in root_arm.data.bones:
                    set_parent_keep_transform(obj, root_arm, "BONE", mapped_bone, use_rest_bone=True)
                else:
                    set_parent_keep_transform(obj, root_arm, "OBJECT", "")
            else:
                set_parent_keep_transform(obj, root_arm, "OBJECT", "")
            if obj.type != "MESH":
                rebound += 1
        elif obj in unparented_roots and obj.parent is None:
            set_parent_keep_transform(obj, root_arm, "OBJECT", "")

    arm_data = child_arm.data
    bpy.data.objects.remove(child_arm, do_unlink=True)
    if arm_data and arm_data.users == 0:
        bpy.data.armatures.remove(arm_data)

    context.view_layer.update()
    exact_n = sum(1 for _, tag in bone_map.values() if tag == "EXACT")
    alias_n = len(bone_map) - exact_n
    return (exact_n, alias_n, transferred, rebound, "merged", owned_objs)


# ---------------------------------------------------------------------------
# Collection Hierarchy Resolution, Relocation & Model Variants Merging
# ---------------------------------------------------------------------------

def _has_variant_meta(col):
    if col is None:
        return False
    return (_META_BG in col) or (_META_SKINS in col) or (_META_EYES in col)


def _build_scene_parent_MultiMap(scene_col):
    """Map every Collection in the scene tree to all of its parent Collections (including scene_col)."""
    parents = {}
    stack = [scene_col]
    visited = set()
    while stack:
        cur = stack.pop()
        if cur in visited:
            continue
        visited.add(cur)
        for ch in cur.children:
            parents.setdefault(ch, []).append(cur)
            stack.append(ch)
    return parents


def _find_armature_root_col(arm, scene_col, parents_map, other_arms=()):
    """Resolve the asset root collection owning `arm` without climbing into multi-character scene folders."""
    other_set = set(other_arms)
    user_cols = [c for c in arm.users_collection if c != scene_col and c in parents_map]
    if not user_cols:
        user_cols = [c for c in arm.users_collection if c != scene_col]
    if not user_cols:
        return None

    col = user_cols[0]
    visited = {col}
    while True:
        p_list = [p for p in parents_map.get(col, ()) if p != scene_col and p not in visited]
        if not p_list:
            break
        parent = p_list[0]
        visited.add(parent)
        # Climb up if current col is a bodygroup sub-collection, or parent holds asset/variant metadata,
        # or parent still belongs exclusively to this single armature.
        other_rigs_in_parent = [
            o for o in parent.all_objects
            if o.type == "ARMATURE" and o != arm and o not in other_set
        ]
        if col.get(_META_SUBCOL_CAT) or _has_variant_meta(parent) or parent.asset_data is not None:
            col = parent
            continue
        if arm not in col.objects and not other_rigs_in_parent:
            col = parent
            continue
        break
    return col


def _clean_col_label(name):
    s = re.sub(r"\.\d{3}$", "", name)
    s = re.sub(r"_inst(?:\.\d+)?$", "", s)
    s = s.replace("_", " ").strip()
    return s[:1].upper() + s[1:] if s else name


def _capture_pre_merge_variants(target_col, source_cols):
    """Snapshot Model Variants plans for target_col and source_cols BEFORE moving collections."""
    if target_col is None or not source_cols:
        return None
    try:
        import du_model_variants as du_mv
    except Exception:
        return None

    try:
        t_vt = du_mv.VariantTarget(collection=target_col, active_obj=None)
        t_had_bg = _META_BG in target_col
        t_plan = du_mv.analyze_target(t_vt)
        # If base character had no bodygroup sliders yet, keep its visible base meshes in primary_names
        if not t_had_bg and not t_plan.groups:
            t_meshes = t_vt.mesh_objects
            if t_meshes and all(not o.hide_viewport for o in t_meshes):
                t_plan.primary_names = [o.name for o in t_meshes]
                t_plan.toggles = []

        src_plans = []
        for sc in source_cols:
            if sc is None or sc == target_col:
                continue
            s_vt = du_mv.VariantTarget(collection=sc, active_obj=None)
            s_plan = du_mv.analyze_target(s_vt)
            src_plans.append((sc, s_vt, s_plan))
        return (du_mv, t_plan, src_plans)
    except Exception:
        return None


def _apply_merged_variants(target_col, root_arm, snapshot):
    """Write unified du_bodygroups_v1 / skins / eyes onto target_col after clothing collections move inside it."""
    if snapshot is None or target_col is None:
        return
    du_mv, t_plan, src_plans = snapshot
    try:
        merged_groups = list(t_plan.groups)
        merged_toggles = list(t_plan.toggles)
        merged_primary = list(t_plan.primary_names)

        used_objs = (
            {opt.obj_name for g in merged_groups for opt in g.options}
            | {t.obj_name for t in merged_toggles}
            | set(merged_primary)
        )
        existing_titles = {g.title.lower() for g in merged_groups}
        existing_keys = {g.key for g in merged_groups}

        # Sync live visibility defaults on base character groups so current state is preserved
        base_obj_map = {o.name: o for o in target_col.all_objects}
        for g in merged_groups:
            vis_i = next(
                (i for i, opt in enumerate(g.options) if opt.obj_name in base_obj_map and not base_obj_map[opt.obj_name].hide_viewport),
                -1 if g.allow_off else 0,
            )
            g.default_idx = vis_i if g.allow_off else max(0, vis_i)

        for sc, s_vt, s_plan in src_plans:
            sc_label = _clean_col_label(sc.name)
            sc_meshes = [o for o in sc.all_objects if o.type in {"MESH", "CURVE", "SURFACE", "FONT", "META"}]
            sc_map = {o.name: o for o in sc_meshes}

            for g in s_plan.groups:
                opts = [opt for opt in g.options if opt.obj_name in sc_map and opt.obj_name not in used_objs]
                if not opts:
                    continue
                for opt in opts:
                    used_objs.add(opt.obj_name)
                title = g.title
                if title.lower() in existing_titles or title.lower() in _GENERIC_BG_TITLES:
                    title = f"{sc_label}: {title}"
                base_key = re.sub(r"[^a-z0-9_]+", "_", title.lower()).strip("_") or "clothing"
                key = base_key
                k_idx = 2
                while key in existing_keys:
                    key = f"{base_key}_{k_idx}"
                    k_idx += 1
                existing_titles.add(title.lower())
                existing_keys.add(key)
                vis_i = next(
                    (i for i, opt in enumerate(opts) if not sc_map[opt.obj_name].hide_viewport),
                    -1 if g.allow_off else 0,
                )
                merged_groups.append(
                    du_mv.BodygroupGroup(
                        key=key,
                        title=title,
                        options=opts,
                        allow_off=g.allow_off,
                        default_idx=vis_i if g.allow_off else max(0, vis_i),
                    )
                )

            # Single-mesh clothing item without groups -> add clean toggle named after the clothing item
            rem_toggles = [t for t in s_plan.toggles if t.obj_name in sc_map and t.obj_name not in used_objs]
            rem_prim = [p for p in s_plan.primary_names if p in sc_map and p not in used_objs]
            if not s_plan.groups and len(sc_meshes) == 1 and sc_meshes[0].name not in used_objs:
                m_only = sc_meshes[0]
                used_objs.add(m_only.name)
                merged_toggles.append(
                    du_mv.BodygroupToggle(label=sc_label, obj_name=m_only.name, default_on=not m_only.hide_viewport)
                )
            else:
                for p in rem_prim:
                    used_objs.add(p)
                    prim_lbl = du_mv._pretty_label(sc_map[p].name, sc.name)
                    if sc_label.lower() not in prim_lbl.lower():
                        prim_lbl = f"{sc_label}: {prim_lbl}"
                    merged_toggles.append(
                        du_mv.BodygroupToggle(
                            label=prim_lbl,
                            obj_name=p,
                            default_on=not sc_map[p].hide_viewport,
                        )
                    )
                for t in rem_toggles:
                    used_objs.add(t.obj_name)
                    lbl = t.label if sc_label.lower() in t.label.lower() else f"{sc_label}: {t.label}"
                    merged_toggles.append(
                        du_mv.BodygroupToggle(
                            label=lbl,
                            obj_name=t.obj_name,
                            default_on=not sc_map[t.obj_name].hide_viewport,
                        )
                    )

            # Promote skin/eye metadata if base character didn't have one, and preserve material refs
            if _META_SKIN_REFS in sc:
                try:
                    existing_refs = dict(target_col[_META_SKIN_REFS].items()) if _META_SKIN_REFS in target_col else {}
                    for rk, rv in sc[_META_SKIN_REFS].items():
                        existing_refs[rk] = rv
                    if existing_refs:
                        target_col[_META_SKIN_REFS] = existing_refs
                except Exception:
                    pass
            if _META_SKINS not in target_col and _META_SKINS in sc:
                target_col[_META_SKINS] = sc[_META_SKINS]
            if _META_EYES not in target_col and _META_EYES in sc:
                target_col[_META_EYES] = sc[_META_EYES]

            # Clean stale standalone bodygroup properties off nested clothing collection
            for k in list(sc.keys()):
                if k == _META_BG or k == _PROP_OWNER_SIG or k.startswith(_PROP_BG_PREFIX):
                    del sc[k]

        if merged_groups or merged_toggles or (_META_BG in target_col):
            final_vt = du_mv.VariantTarget(collection=target_col, active_obj=root_arm)
            final_plan = du_mv.VariantPlan(
                target=final_vt,
                groups=merged_groups,
                toggles=merged_toggles,
                primary_names=merged_primary,
                skins=du_mv._parse_skins_meta(target_col),
                eyes=du_mv._parse_eye_meta(target_col),
                is_custom=True,
            )
            du_mv.save_plan_to_meta(target_col, final_plan)
            du_mv.ensure_skin_mat_refs(target_col, final_plan.skins)
            du_mv._PARENT_COL_CACHE["sig"] = None
            du_mv._DEPS_PLAN_CACHE["base_key"] = None
            du_mv.sync_owner_sliders(final_vt, du_mv.analyze_target(final_vt), force=True)
    except Exception:
        pass


def _relocate_clothing_collections(scene, target_col, source_cols, loose_objs):
    """Move all clothing collections inside target_col (or scene.collection if root character is loose)."""
    scene_col = scene.collection
    dest_col = target_col if target_col is not None else scene_col
    parents_map = _build_scene_parent_MultiMap(scene_col)

    moved_cols = 0
    seen_cols = set()
    for sc in source_cols:
        if sc is None or sc == dest_col or sc == scene_col or sc in seen_cols:
            continue
        seen_cols.add(sc)
        # Prevent collection cycle if dest_col is somehow nested inside sc
        if dest_col != scene_col and dest_col in set(sc.children_recursive):
            continue

        old_parents = list(parents_map.get(sc, ()))
        if sc.name in scene_col.children and scene_col not in old_parents:
            old_parents.append(scene_col)

        already_in_dest = sc.name in dest_col.children
        if not already_in_dest:
            dest_col.children.link(sc)

        unlinked_any = False
        for p in old_parents:
            if p != dest_col and sc.name in p.children:
                p.children.unlink(sc)
                unlinked_any = True

        if not already_in_dest or unlinked_any:
            moved_cols += 1

    # Ensure any loose clothing objects (not inside dest_col or its sub-collections) move into dest_col
    if dest_col != scene_col and loose_objs:
        dest_tree_cols = {dest_col} | set(dest_col.children_recursive)
        for obj in loose_objs:
            if obj is None or obj.name not in bpy.data.objects:
                continue
            in_dest = any(uc in dest_tree_cols for uc in obj.users_collection)
            if not in_dest:
                if obj.name not in dest_col.objects:
                    dest_col.objects.link(obj)
            for uc in list(obj.users_collection):
                if uc not in dest_tree_cols:
                    uc.objects.unlink(obj)

    return moved_cols


# ---------------------------------------------------------------------------
# Selection & Execution Helpers
# ---------------------------------------------------------------------------

def _resolve_object_armature(obj):
    if obj is None:
        return None
    if obj.type == "ARMATURE":
        return obj
    arm = obj.find_armature()
    if arm is not None:
        return arm
    cur = obj.parent
    seen = set()
    while cur and cur not in seen:
        if cur.type == "ARMATURE":
            return cur
        seen.add(cur)
        cur = cur.parent
    return None


def get_selected_armatures(context):
    """Return (root_arm, [child_arms]) supporting armature OR mesh selection."""
    root_arm = _resolve_object_armature(context.active_object)
    child_arms = []
    seen = {root_arm} if root_arm is not None else set()
    for o in context.selected_objects:
        arm = _resolve_object_armature(o)
        if arm is not None and arm not in seen:
            child_arms.append(arm)
            seen.add(arm)
    return root_arm, child_arms


def _find_collection_armatures(col, scene_obj_set):
    """Return all armatures in `col` ordered with primary (largest bone count) first."""
    arms = [o for o in col.all_objects if o.type == "ARMATURE" and o in scene_obj_set]
    arms.sort(key=lambda o: (o in set(col.objects), len(o.data.bones)), reverse=True)
    return arms


def _find_collection_armature(col, scene_obj_set):
    arms = _find_collection_armatures(col, scene_obj_set)
    return arms[0] if arms else None


def resolve_outliner_collections(context):
    """Return (target_col, source_cols) from Outliner selection."""
    selected = []
    seen = set()
    for item in getattr(context, "selected_ids", ()) or ():
        if isinstance(item, bpy.types.Collection) and item not in seen:
            selected.append(item)
            seen.add(item)
    if not selected:
        return None, []

    target = None
    cid = getattr(context, "id", None)
    if isinstance(cid, bpy.types.Collection) and cid in seen:
        target = cid
    if target is None:
        alc = getattr(context.view_layer, "active_layer_collection", None)
        if alc and alc.collection in seen:
            target = alc.collection
    if target is None:
        cc = getattr(context, "collection", None)
        if isinstance(cc, bpy.types.Collection) and cc in seen:
            target = cc
    if target is None:
        target = selected[-1]

    sources = [c for c in selected if c != target]
    return target, sources


def _get_cached_stats(root_arm, child_arm):
    key = (
        root_arm.name,
        len(root_arm.data.bones),
        child_arm.name,
        len(child_arm.data.bones),
        tuple(round(x, 3) for x in root_arm.scale),
        tuple(round(x, 3) for x in child_arm.scale),
    )
    cached = _PANEL_CACHE.get(key)
    if cached is not None:
        return cached
    if len(_PANEL_CACHE) > 64:
        _PANEL_CACHE.clear()
    bone_map, unique_bones = build_bone_map(root_arm, child_arm)
    exact_n = sum(1 for _, tag in bone_map.values() if tag == "EXACT")
    alias_n = len(bone_map) - exact_n
    anchor = resolve_single_bone_anchor(root_arm, child_arm, bone_map)
    r_span = _armature_z_span(root_arm)
    c_span = _armature_z_span(child_arm)
    delta_pct = (
        abs(r_span - c_span) / max(r_span, 1e-4) * 100.0
        if (anchor is None and r_span > 1e-4 and c_span > 1e-4)
        else 0.0
    )
    stats = (exact_n, alias_n, len(unique_bones), anchor is not None, delta_pct)
    _PANEL_CACHE[key] = stats
    return stats


def _execute_batch(
    context,
    operator,
    root_arm,
    child_arms,
    auto_fit,
    manual_anchor,
    explicit_target_col=None,
    explicit_source_cols=None,
):
    scene = context.scene
    scene_col = scene.collection
    parents_map = _build_scene_parent_MultiMap(scene_col)

    target_col = explicit_target_col
    if target_col is not None and target_col != scene_col:
        # Walk up if user right-clicked a category sub-collection of the base character
        resolved_root = _find_armature_root_col(root_arm, scene_col, parents_map, other_arms=child_arms)
        if resolved_root is not None and target_col in set(resolved_root.children_recursive):
            target_col = resolved_root
    elif target_col is None:
        target_col = _find_armature_root_col(root_arm, scene_col, parents_map, other_arms=child_arms)

    # Map each child_arm to its owning clothing collection BEFORE deleting child_arm
    arm_to_col = {}
    ordered_candidate_cols = []
    if explicit_source_cols:
        for sc in explicit_source_cols:
            if sc is not None and sc != target_col and sc not in ordered_candidate_cols:
                ordered_candidate_cols.append(sc)
    for child in child_arms:
        if child == root_arm:
            continue
        c_col = None
        if explicit_source_cols:
            c_col = next((sc for sc in explicit_source_cols if child in set(sc.all_objects)), None)
        if c_col is None:
            c_col = _find_armature_root_col(child, scene_col, parents_map, other_arms=[root_arm])
        if c_col is not None and c_col != target_col and c_col != scene_col:
            arm_to_col[child] = c_col
            if c_col not in ordered_candidate_cols:
                ordered_candidate_cols.append(c_col)

    variant_snapshot = (
        _capture_pre_merge_variants(target_col, ordered_candidate_cols)
        if (target_col is not None and target_col != scene_col and ordered_candidate_cols)
        else None
    )

    total_exact = 0
    total_alias = 0
    total_unique = 0
    done = 0
    skipped = []
    merged_cols = []
    all_owned_objs = []

    for child in child_arms:
        if child == root_arm or child.name not in bpy.data.objects:
            continue
        c_col = arm_to_col.get(child)
        child_name = child.name
        ex, al, tr, _, status, owned = merge_destructive(context, root_arm, child, auto_fit, manual_anchor)
        if status == "no_match":
            skipped.append(child_name)
            continue
        total_exact += ex
        total_alias += al
        total_unique += tr
        done += 1
        all_owned_objs.extend(owned)
        if c_col is not None and c_col not in merged_cols:
            merged_cols.append(c_col)

    # Also include any explicit Outliner source collections whose rigs were all merged
    if done > 0 and explicit_source_cols:
        for sc in explicit_source_cols:
            if sc is not None and sc != target_col and sc != scene_col and sc not in merged_cols:
                rem_arms = [o for o in sc.all_objects if o.type == "ARMATURE" and o != root_arm]
                if not rem_arms:
                    merged_cols.append(sc)

    if done == 0:
        operator.report({"WARNING"}, f"Не найдено общих костей: {', '.join(skipped) if skipped else 'нет целей'}")
        return {"CANCELLED"}

    moved_cols = _relocate_clothing_collections(scene, target_col, merged_cols, all_owned_objs)

    if variant_snapshot is not None and merged_cols:
        du_mv, t_plan, src_plans = variant_snapshot
        merged_set = set(merged_cols)
        filtered_src = [(sc, svt, splan) for (sc, svt, splan) in src_plans if sc in merged_set]
        if filtered_src:
            _apply_merged_variants(target_col, root_arm, (du_mv, t_plan, filtered_src))

    _PANEL_CACHE.clear()
    context.view_layer.update()

    if root_arm.name in context.view_layer.objects and not root_arm.hide_viewport and not root_arm.hide_get():
        for o in list(context.selected_objects):
            o.select_set(False)
        root_arm.select_set(True)
        context.view_layer.objects.active = root_arm

    msg = (
        f"Bonemerge: {done} скел. -> {root_arm.name} "
        f"(совпало {total_exact}, алиасов {total_alias}, уник. {total_unique}, колл. перенесено {moved_cols})"
    )
    if skipped:
        msg += f" | пропущено: {', '.join(skipped)}"
    operator.report({"INFO"}, msg)
    return {"FINISHED"}


# ---------------------------------------------------------------------------
# Properties, Operators & UI
# ---------------------------------------------------------------------------

class BONEMERGE_PG_settings(PropertyGroup):
    auto_fit_scale: BoolProperty(
        name="Auto-Fit Scale",
        description="Автоматически масштабировать дочерний скелет под высоту корневого (не для однокостных предметов)",
        default=False,
    )
    manual_anchor: StringProperty(
        name="Anchor Bone",
        description="Опциональная кость на корневом скелете для однокостных предметов (пусто = авто)",
        default="",
    )
    show_advanced: BoolProperty(
        name="Advanced",
        default=False,
    )


class BONEMERGE_OT_merge(Operator):
    bl_idname = "bonemerge.merge_skeletons"
    bl_label = "Привязать (Bonemerge)"
    bl_description = "Слить скелеты одежды в единый корневой скелет и перенести коллекции одежды в корневую коллекцию персонажа"
    bl_options = {"REGISTER", "UNDO"}

    @classmethod
    def poll(cls, context):
        root_arm, child_arms = get_selected_armatures(context)
        return root_arm is not None and len(child_arms) > 0

    def execute(self, context):
        root_arm, child_arms = get_selected_armatures(context)
        props = context.scene.bonemerge_settings
        return _execute_batch(
            context,
            self,
            root_arm,
            child_arms,
            props.auto_fit_scale,
            props.manual_anchor.strip(),
        )


class BONEMERGE_OT_merge_collections(Operator):
    bl_idname = "bonemerge.merge_collections"
    bl_label = "Привязать к этой коллекции (Bonemerge)"
    bl_description = "Слить скелеты одежды в скелет этой коллекции и перенести коллекции одежды внутрь неё"
    bl_options = {"REGISTER", "UNDO"}

    target_collection_name: StringProperty(default="", options={"HIDDEN"})

    @classmethod
    def poll(cls, context):
        target_col, source_cols = resolve_outliner_collections(context)
        return target_col is not None and len(source_cols) > 0

    def execute(self, context):
        target_col, source_cols = resolve_outliner_collections(context)
        if self.target_collection_name:
            override = bpy.data.collections.get(self.target_collection_name)
            if override is not None:
                all_cols = [target_col] + source_cols if target_col else source_cols
                if override in all_cols:
                    target_col = override
                    source_cols = [c for c in all_cols if c != target_col]

        if not target_col or not source_cols:
            self.report({"ERROR"}, "Выделите минимум 2 коллекции в Outliner")
            return {"CANCELLED"}

        scene_obj_set = set(context.scene.objects)
        root_arm = _find_collection_armature(target_col, scene_obj_set)
        if root_arm is None:
            self.report({"ERROR"}, f"В целевой коллекции «{target_col.name}» нет Armature")
            return {"CANCELLED"}

        child_arms = []
        missing_cols = []
        seen = {root_arm}
        for col in source_cols:
            arms = _find_collection_armatures(col, scene_obj_set)
            if not arms:
                missing_cols.append(col.name)
                continue
            for arm in arms:
                if arm not in seen:
                    child_arms.append(arm)
                    seen.add(arm)

        if not child_arms:
            self.report({"ERROR"}, "В выбранных коллекциях одежды нет Armature")
            return {"CANCELLED"}

        props = context.scene.bonemerge_settings
        res = _execute_batch(
            context,
            self,
            root_arm,
            child_arms,
            props.auto_fit_scale,
            props.manual_anchor.strip(),
            explicit_target_col=target_col,
            explicit_source_cols=source_cols,
        )
        if missing_cols and res == {"FINISHED"}:
            self.report({"WARNING"}, f"Без Armature (пропущены): {', '.join(missing_cols)}")
        return res


class BONEMERGE_OT_detach(Operator):
    bl_idname = "bonemerge.detach"
    bl_label = "Отвязать устаревший Live-скелет"
    bl_description = "Снять старую Live-привязку в ранее сохранённых сценах"
    bl_options = {"REGISTER", "UNDO"}

    from_outliner: BoolProperty(default=False, options={"HIDDEN"})

    def execute(self, context):
        targets = []
        if self.from_outliner:
            scene_obj_set = set(context.scene.objects)
            selected_cols = [
                item for item in (getattr(context, "selected_ids", ()) or ())
                if isinstance(item, bpy.types.Collection)
            ]
            for col in selected_cols:
                for o in col.all_objects:
                    if o.type == "ARMATURE" and o in scene_obj_set and _PROP_TARGET in o and o not in targets:
                        targets.append(o)
        else:
            for o in context.selected_objects:
                if o.type == "ARMATURE" and _PROP_TARGET in o and o not in targets:
                    targets.append(o)
            active = context.active_object
            if not targets and active and active.type == "ARMATURE":
                for o in context.scene.objects:
                    if o.type == "ARMATURE" and o.get(_PROP_TARGET) == active.name:
                        targets.append(o)

        count = sum(1 for arm in targets if detach_armature(context, arm))
        if count == 0:
            self.report({"WARNING"}, "Не найдено привязанных Live-скелетов")
            return {"CANCELLED"}
        self.report({"INFO"}, f"Отвязано скелетов: {count}")
        return {"FINISHED"}


def draw_outliner_collection_menu(layout, context):
    target_col, source_cols = resolve_outliner_collections(context)
    scene_obj_set = set(context.scene.objects)

    drew_sep = False

    if target_col is not None and source_cols:
        has_root = _find_collection_armature(target_col, scene_obj_set) is not None
        has_src = any(_find_collection_armature(c, scene_obj_set) is not None for c in source_cols)
        if has_root or has_src:
            layout.separator()
            drew_sep = True
            row = layout.row()
            row.enabled = has_root and has_src
            if len(source_cols) == 1:
                text = f"Привязать к «{target_col.name}» (Bonemerge)"
            else:
                text = f"Привязать {len(source_cols)} колл. к «{target_col.name}» (Bonemerge)"
            op = row.operator(BONEMERGE_OT_merge_collections.bl_idname, text=text, icon="CONSTRAINT_BONE")
            op.target_collection_name = target_col.name

    selected_cols = [
        item for item in (getattr(context, "selected_ids", ()) or ())
        if isinstance(item, bpy.types.Collection)
    ]
    has_merged = any(
        o.type == "ARMATURE" and o in scene_obj_set and _PROP_TARGET in o
        for c in selected_cols
        for o in c.all_objects
    )
    if has_merged:
        if not drew_sep:
            layout.separator()
        op = layout.operator(BONEMERGE_OT_detach.bl_idname, text="Отвязать (Bonemerge)", icon="UNLINKED")
        op.from_outliner = True


class BONEMERGE_PT_panel(Panel):
    bl_label = "Bonemerge"
    bl_idname = "BONEMERGE_PT_panel"
    bl_space_type = "VIEW_3D"
    bl_region_type = "UI"
    bl_category = "Tool"
    bl_options = {"DEFAULT_CLOSED"}

    @classmethod
    def poll(cls, context):
        if context.mode not in {"OBJECT", "POSE"}:
            return False
        active = context.active_object
        if active is not None and active.type == "ARMATURE":
            return True
        return any(o.type == "ARMATURE" for o in context.selected_objects)

    def draw(self, context):
        layout = self.layout
        props = context.scene.bonemerge_settings
        root_arm, child_arms = get_selected_armatures(context)

        box = layout.box()
        col = box.column(align=True)
        if root_arm:
            col.label(text=f"База: {root_arm.name}", icon="CHECKMARK")
        else:
            col.label(text="База (активный): не выбран", icon="ERROR")

        if child_arms:
            if len(child_arms) == 1:
                col.label(text=f"Одежда: {child_arms[0].name}", icon="CHECKMARK")
            else:
                col.label(text=f"Одежда: {len(child_arms)} скел.", icon="CHECKMARK")
        else:
            col.label(text="Одежда (выдел.): не выбрана", icon="ERROR")

        if root_arm and child_arms:
            exact_tot = 0
            alias_tot = 0
            uniq_tot = 0
            max_delta = 0.0
            any_anchor = False
            for c in child_arms:
                ex, al, uq, is_anc, dp = _get_cached_stats(root_arm, c)
                exact_tot += ex
                alias_tot += al
                uniq_tot += uq
                any_anchor = any_anchor or is_anc
                max_delta = max(max_delta, dp)
            layout.label(text=f"Совпало: {exact_tot} | Алиасы: {alias_tot} | Уник.: {uniq_tot}", icon="BONE_DATA")
            if any_anchor:
                layout.label(text="Однокостный предмет: авто-якорь", icon="SNAP_ON")
            if max_delta > 3.0:
                layout.label(text=f"Разница роста: {max_delta:.0f}%", icon="ERROR")
            if _is_armature_posed(root_arm):
                layout.label(text="База в позе (привязка от rest-pose)", icon="INFO")

        col = layout.column(align=True)
        row = col.row()
        row.scale_y = 1.6
        row.operator(BONEMERGE_OT_merge.bl_idname, text="Привязать (Bonemerge)", icon="CONSTRAINT_BONE")

        has_legacy_live = any(_PROP_TARGET in o for o in context.selected_objects if o.type == "ARMATURE") or (
            root_arm is not None and any(
                o.type == "ARMATURE" and o.get(_PROP_TARGET) == root_arm.name
                for o in context.scene.objects
            )
        )
        if has_legacy_live:
            op = col.operator(BONEMERGE_OT_detach.bl_idname, text="Отвязать старый Live-скелет", icon="UNLINKED")
            op.from_outliner = False

        box = layout.box()
        row = box.row()
        row.prop(
            props,
            "show_advanced",
            icon="TRIA_DOWN" if props.show_advanced else "TRIA_RIGHT",
            text="Advanced",
            emboss=False,
        )
        if props.show_advanced:
            sub = box.column(align=True)
            sub.prop(props, "auto_fit_scale")
            if root_arm:
                sub.prop_search(props, "manual_anchor", root_arm.data, "bones", text="Anchor")
            else:
                sub.prop(props, "manual_anchor", text="Anchor")


classes = (
    BONEMERGE_PG_settings,
    BONEMERGE_OT_merge,
    BONEMERGE_OT_merge_collections,
    BONEMERGE_OT_detach,
    BONEMERGE_PT_panel,
)


def register():
    bpy.types.Scene.bonemerge_settings = bpy.props.PointerProperty(type=BONEMERGE_PG_settings)


def unregister():
    if hasattr(bpy.types.Scene, "bonemerge_settings"):
        del bpy.types.Scene.bonemerge_settings
