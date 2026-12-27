# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Asset Browser context menu: right-click a Shader Node Group asset -> Add to Material Automatically."""

import bpy


# (BSDF input name, candidate group input/output names)
_SOCKET_CANDIDATES = (
    ("Base Color", ("Base Color", "Color")),
    ("Roughness", ("Roughness",)),
    ("Metallic", ("Metallic",)),
    ("Normal", ("Normal",)),
    ("Specular IOR Level", ("Specular IOR Level", "Specular")),
    ("Coat Weight", ("Coat Weight",)),
    ("Emission Color", ("Emission Color",)),
    ("Alpha", ("Alpha",)),
)


def _find_socket(sockets, names, prefer_type=None):
    for nm in names:
        if prefer_type is not None:
            for s in sockets:
                if s.name == nm and s.type == prefer_type:
                    return s
        for s in sockets:
            if s.name == nm:
                return s
    return None


def _find_principled_bsdf(ntree):
    if ntree is None:
        return None
    # Prefer the Principled BSDF connected to the active Material Output
    out = next(
        (n for n in ntree.nodes if n.type == 'OUTPUT_MATERIAL' and n.is_active_output),
        None,
    )
    if out is None:
        out = next((n for n in ntree.nodes if n.type == 'OUTPUT_MATERIAL'), None)

    if out is not None:
        surf = out.inputs.get("Surface")
        if surf is not None and surf.is_linked:
            stack = [surf.links[0].from_node]
            visited = set()
            while stack:
                node = stack.pop()
                if node in visited:
                    continue
                visited.add(node)
                if node.type == 'BSDF_PRINCIPLED':
                    return node
                for inp in node.inputs:
                    if inp.is_linked:
                        stack.append(inp.links[0].from_node)

    return next((n for n in ntree.nodes if n.type == 'BSDF_PRINCIPLED'), None)


def _load_shader_node_group(asset):
    if asset is None:
        return None, "No asset selected"

    # Current-file local asset
    local_id = getattr(asset, "local_id", None)
    if local_id is not None:
        if isinstance(local_id, bpy.types.ShaderNodeTree):
            return local_id, ""
        return None, f"Asset '{asset.name}' is not a Shader Node Group"

    lib_path = getattr(asset, "full_library_path", "")
    if not lib_path:
        return None, f"Cannot resolve library path for '{asset.name}'"

    # Reuse already-loaded node group with the same name & SHADER type if present
    existing = bpy.data.node_groups.get(asset.name)
    if existing is not None and existing.type == 'SHADER':
        return existing, ""

    with bpy.data.libraries.load(lib_path, link=False) as (data_from, data_to):
        if asset.name not in data_from.node_groups:
            return None, f"Node group '{asset.name}' not found in {lib_path}"
        data_to.node_groups = [asset.name]

    ng = data_to.node_groups[0] if data_to.node_groups else None
    if ng is None:
        return None, f"Failed to load '{asset.name}'"
    if ng.type != 'SHADER':
        bpy.data.node_groups.remove(ng)
        return None, f"Asset '{asset.name}' is not a Shader Node Group"

    return ng, ""


def _wire_node_into_bsdf(nt, grp, bsdf):
    """Splice an existing node `grp` directly before `bsdf`. Returns number of wired sockets."""
    wired = 0
    for bsdf_name, candidates in _SOCKET_CANDIDATES:
        bsdf_in = bsdf.inputs.get(bsdf_name)
        if bsdf_in is None:
            continue

        prefer_out = 'VECTOR' if bsdf_name == "Normal" else None
        grp_out = _find_socket(grp.outputs, candidates, prefer_type=prefer_out)
        if grp_out is None:
            continue

        grp_in = _find_socket(grp.inputs, candidates)
        existing_link = bsdf_in.links[0] if bsdf_in.is_linked else None

        if existing_link is not None:
            src_sock = existing_link.from_socket
            if src_sock.node == grp:
                wired += 1
                continue
            if grp_in is not None:
                # Special handling for RGBA normal-map inputs (e.g. Skin_MicroDetail):
                # unwrap upstream Normal Map node so raw color texture feeds grp.Normal.
                if (
                    bsdf_name == "Normal"
                    and grp_in.type == 'RGBA'
                    and src_sock.node.type == 'NORMAL_MAP'
                    and src_sock.node.inputs["Color"].is_linked
                ):
                    raw_col_sock = src_sock.node.inputs["Color"].links[0].from_socket
                    nt.links.new(raw_col_sock, grp_in)
                else:
                    nt.links.new(src_sock, grp_in)
            nt.links.remove(existing_link)
            nt.links.new(grp_out, bsdf_in)
            wired += 1
        else:
            if grp_in is not None and bsdf_name != "Normal":
                if grp_in.type == bsdf_in.type:
                    try:
                        grp_in.default_value = bsdf_in.default_value
                    except Exception:
                        pass
            nt.links.new(grp_out, bsdf_in)
            wired += 1

    return wired


def _splice_node_group_into_material(mat, ng):
    """Insert ShaderNodeGroup directly before Principled BSDF. Returns (status_str, ok_bool)."""
    if mat is None:
        return "none", False
    if not mat.use_nodes:
        mat.use_nodes = True
    nt = mat.node_tree
    bsdf = _find_principled_bsdf(nt)
    if bsdf is None:
        return "no_bsdf", False

    # Avoid double-inserting the exact same node group if already wired straight into this BSDF
    for inp in bsdf.inputs:
        if inp.is_linked:
            src_node = inp.links[0].from_node
            if src_node.type == 'GROUP' and src_node.node_tree == ng:
                return "already", False

    grp = nt.nodes.new("ShaderNodeGroup")
    grp.node_tree = ng
    grp.name = ng.name
    grp.label = ng.name
    grp.location = (bsdf.location.x - 320.0, bsdf.location.y)

    wired = _wire_node_into_bsdf(nt, grp, bsdf)
    if wired == 0:
        nt.nodes.remove(grp)
        return "no_match", False

    # Select newly added node for immediate tweaking
    for n in nt.nodes:
        n.select = False
    grp.select = True
    nt.nodes.active = grp
    return "added", True


def _node_has_bsdf_outputs(node):
    if node is None or node.type in {'BSDF_PRINCIPLED', 'OUTPUT_MATERIAL'}:
        return False
    for _, candidates in _SOCKET_CANDIDATES:
        if _find_socket(node.outputs, candidates) is not None:
            return True
    return False


def _collect_target_materials(context):
    mats = []
    seen = set()
    selected = list(getattr(context, "selected_objects", None) or [])
    active = getattr(context, "active_object", None)
    if active is not None and active not in selected:
        selected.append(active)

    if not selected:
        return mats

    # For active object, use its active material slot; for extra selected objects, use their active material too
    for ob in selected:
        if ob is None or ob.type not in {'MESH', 'CURVE', 'SURFACE', 'FONT', 'META'}:
            continue
        mat = ob.active_material
        if mat is not None and mat.as_pointer() not in seen:
            seen.add(mat.as_pointer())
            mats.append(mat)
    return mats


class MATERIAL_OT_add_asset_node_auto(bpy.types.Operator):
    """Append this Shader Node Group asset and splice it automatically before Principled BSDF"""
    bl_idname = "material.add_asset_node_auto"
    bl_label = "Add to Material Automatically"
    bl_options = {'REGISTER', 'UNDO'}

    @classmethod
    def poll(cls, context):
        asset = getattr(context, "asset", None)
        if asset is None or getattr(asset, "id_type", "") != 'NODETREE':
            return False
        return bool(_collect_target_materials(context))

    def execute(self, context):
        asset = getattr(context, "asset", None)
        ng, err = _load_shader_node_group(asset)
        if ng is None:
            self.report({'WARNING'}, err)
            return {'CANCELLED'}

        mats = _collect_target_materials(context)
        if not mats:
            self.report({'WARNING'}, "No active material found on selected object(s)")
            return {'CANCELLED'}

        added = 0
        skipped_already = 0
        skipped_no_bsdf = 0
        for mat in mats:
            status, ok = _splice_node_group_into_material(mat, ng)
            if ok:
                added += 1
            elif status == "already":
                skipped_already += 1
            elif status == "no_bsdf":
                skipped_no_bsdf += 1

        if added > 0:
            self.report({'INFO'}, f"Added '{ng.name}' to {added} material(s)")
            return {'FINISHED'}
        if skipped_already > 0:
            self.report({'INFO'}, f"'{ng.name}' is already connected in target material(s)")
            return {'CANCELLED'}
        if skipped_no_bsdf > 0:
            self.report({'WARNING'}, "No Principled BSDF node found in target material(s)")
            return {'CANCELLED'}

        self.report({'WARNING'}, f"'{ng.name}' has no matching Principled BSDF sockets")
        return {'CANCELLED'}


class NODE_OT_connect_to_material_auto(bpy.types.Operator):
    """Automatically splice the selected Shader node directly before Principled BSDF"""
    bl_idname = "node.connect_to_material_auto"
    bl_label = "Add to Material Automatically"
    bl_options = {'REGISTER', 'UNDO'}

    @classmethod
    def poll(cls, context):
        space = getattr(context, "space_data", None)
        if space is None or space.type != 'NODE_EDITOR' or space.tree_type != 'ShaderNodeTree':
            return False
        nt = getattr(space, "edit_tree", None)
        node = getattr(context, "active_node", None) or (nt.nodes.active if nt else None)
        return nt is not None and _node_has_bsdf_outputs(node) and _find_principled_bsdf(nt) is not None

    def execute(self, context):
        space = context.space_data
        nt = space.edit_tree
        node = getattr(context, "active_node", None) or nt.nodes.active
        bsdf = _find_principled_bsdf(nt)
        if node is None or bsdf is None:
            self.report({'WARNING'}, "No Principled BSDF found in this shader tree")
            return {'CANCELLED'}

        wired = _wire_node_into_bsdf(nt, node, bsdf)
        if wired == 0:
            self.report({'WARNING'}, f"'{node.name}' has no matching Principled BSDF sockets")
            return {'CANCELLED'}

        self.report({'INFO'}, f"Connected '{node.name}' ({wired} sockets) to '{bsdf.name}'")
        return {'FINISHED'}


def _draw_asset_browser_context_menu(self, context):
    asset = getattr(context, "asset", None)
    if asset is None or getattr(asset, "id_type", "") != 'NODETREE':
        return
    self.layout.separator()
    self.layout.operator("material.add_asset_node_auto", icon='NODETREE')


def _draw_node_context_menu(self, context):
    space = getattr(context, "space_data", None)
    if space is None or space.type != 'NODE_EDITOR' or space.tree_type != 'ShaderNodeTree':
        return
    nt = getattr(space, "edit_tree", None)
    node = getattr(context, "active_node", None) or (nt.nodes.active if nt else None)
    if not _node_has_bsdf_outputs(node):
        return
    self.layout.separator()
    self.layout.operator("node.connect_to_material_auto", icon='NODETREE')


def _menu_has_func(menu_cls, func):
    try:
        return func in menu_cls._dyn_ui_initialize()
    except Exception:
        return False


def _ensure_menus():
    ab_cls = getattr(bpy.types, "ASSETBROWSER_MT_context_menu", None)
    nd_cls = getattr(bpy.types, "NODE_MT_context_menu", None)
    if ab_cls is not None and not _menu_has_func(ab_cls, _draw_asset_browser_context_menu):
        ab_cls.append(_draw_asset_browser_context_menu)
    if nd_cls is not None and not _menu_has_func(nd_cls, _draw_node_context_menu):
        nd_cls.append(_draw_node_context_menu)
    # Keep retrying briefly until bl_ui has registered both menus
    if ab_cls is None or nd_cls is None:
        return 0.1
    return None


@bpy.app.handlers.persistent
def _on_load_post(_dummy):
    _ensure_menus()


def register():
    bpy.utils.register_class(MATERIAL_OT_add_asset_node_auto)
    bpy.utils.register_class(NODE_OT_connect_to_material_auto)
    if _on_load_post not in bpy.app.handlers.load_post:
        bpy.app.handlers.load_post.append(_on_load_post)
    if _ensure_menus() is not None:
        if not bpy.app.timers.is_registered(_ensure_menus):
            bpy.app.timers.register(_ensure_menus, first_interval=0.1, persistent=True)


def unregister():
    if bpy.app.timers.is_registered(_ensure_menus):
        bpy.app.timers.unregister(_ensure_menus)
    if _on_load_post in bpy.app.handlers.load_post:
        bpy.app.handlers.load_post.remove(_on_load_post)
    for menu_name, func in (
        ("NODE_MT_context_menu", _draw_node_context_menu),
        ("ASSETBROWSER_MT_context_menu", _draw_asset_browser_context_menu),
    ):
        menu_cls = getattr(bpy.types, menu_name, None)
        if menu_cls is not None:
            try:
                menu_cls.remove(func)
            except Exception:
                pass
    bpy.utils.unregister_class(NODE_OT_connect_to_material_auto)
    bpy.utils.unregister_class(MATERIAL_OT_add_asset_node_auto)
