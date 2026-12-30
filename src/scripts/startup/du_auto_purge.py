"""Global Auto Purge on Object Delete for Blender Du's Edition.

Adds a persistent global toggle under File -> Clean Up -> Auto Purge on Delete
(enabled by default). Whenever any object is deleted, schedules a coalesced
recursive local orphans purge (preserving Fake Users and linked libraries).
"""

from __future__ import annotations

import json
from pathlib import Path

import bpy
from bpy.app.handlers import persistent
from bpy.props import BoolProperty
from bpy.types import Operator

_CONFIG_FILENAME = "du_auto_purge.json"
_DEFAULT_ENABLED = True

_enabled: bool = _DEFAULT_ENABLED
_is_loading: bool = False
_is_undoing: bool = False
_is_rendering: bool = False
_is_purging: bool = False
_purge_scheduled: bool = False

_data_obj_count: int = -1

# Strictly object and object-data collections purged on object delete so unrelated
# 0-user local Images, Materials, Actions, Worlds, and NodeTrees are never wiped.
_ORPHAN_OBDATA_COLLECTIONS = (
    "objects",
    "meshes",
    "curves",
    "hair_curves",
    "armatures",
    "lights",
    "cameras",
    "metaballs",
    "lattices",
    "volumes",
    "grease_pencils",
    "grease_pencils_v3",
    "pointclouds",
    "speakers",
    "lightprobes",
)


def _get_config_path() -> Path | None:
    try:
        cfg_dir = bpy.utils.user_resource("CONFIG", create=True)
    except Exception:
        cfg_dir = ""
    if not cfg_dir:
        return None
    return Path(cfg_dir) / _CONFIG_FILENAME


def _load_config() -> bool:
    path = _get_config_path()
    if path is None or not path.is_file():
        return _DEFAULT_ENABLED
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
        if isinstance(data, dict) and "enabled" in data:
            return bool(data["enabled"])
    except (OSError, json.JSONDecodeError, ValueError, TypeError):
        pass
    return _DEFAULT_ENABLED


def _save_config(value: bool) -> None:
    path = _get_config_path()
    if path is None:
        return
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        tmp_path = path.with_suffix(".json.tmp")
        tmp_path.write_text(
            json.dumps({"enabled": bool(value)}, indent=2) + "\n",
            encoding="utf-8",
        )
        tmp_path.replace(path)
    except OSError:
        pass


def is_enabled() -> bool:
    return _enabled


def set_enabled(value: bool) -> None:
    global _enabled
    new_val = bool(value)
    if new_val == _enabled:
        return
    _enabled = new_val
    _save_config(_enabled)
    if _enabled:
        _sync_counts()


def _sync_counts() -> None:
    global _data_obj_count
    if not hasattr(bpy.data, "objects"):
        _data_obj_count = -1
        return
    try:
        _data_obj_count = len(bpy.data.objects)
    except Exception:
        _data_obj_count = -1


def _cancel_scheduled_purge() -> None:
    global _purge_scheduled
    _purge_scheduled = False
    try:
        if bpy.app.timers.is_registered(_run_deferred_purge):
            bpy.app.timers.unregister(_run_deferred_purge)
    except Exception:
        pass


def _purge_orphan_object_data() -> None:
    for _ in range(8):
        removed_any = False
        for coll_name in _ORPHAN_OBDATA_COLLECTIONS:
            coll = getattr(bpy.data, coll_name, None)
            if coll is None:
                continue
            orphans = [
                id_block
                for id_block in list(coll)
                if id_block.users == 0
                and not id_block.use_fake_user
                and id_block.library is None
                and getattr(id_block, "asset_data", None) is None
            ]
            for id_block in orphans:
                try:
                    coll.remove(id_block)
                    removed_any = True
                except Exception:
                    pass
        if not removed_any:
            break


def _run_deferred_purge() -> None:
    global _is_purging, _purge_scheduled
    _purge_scheduled = False

    if not _enabled or _is_loading or _is_undoing or _is_rendering or _is_purging:
        _sync_counts()
        return None

    _is_purging = True
    try:
        _purge_orphan_object_data()
    except Exception:
        pass
    finally:
        _is_purging = False
        _sync_counts()
    return None


def _schedule_purge() -> None:
    global _purge_scheduled
    if _purge_scheduled:
        return
    _purge_scheduled = True
    try:
        bpy.app.timers.register(_run_deferred_purge, first_interval=0.0)
    except Exception:
        _purge_scheduled = False


def _init_counts_timer() -> None:
    _sync_counts()
    return None


@persistent
def _on_depsgraph_update(scene, depsgraph) -> None:
    global _data_obj_count
    if not _enabled or _is_loading or _is_undoing or _is_rendering or _is_purging:
        return

    if not hasattr(bpy.data, "objects"):
        return

    if depsgraph is not None and _data_obj_count >= 0:
        try:
            if not (
                depsgraph.id_type_updated('OBJECT')
                or depsgraph.id_type_updated('COLLECTION')
                or depsgraph.id_type_updated('SCENE')
            ):
                return
        except Exception:
            pass

    cur_data = len(bpy.data.objects)

    if _data_obj_count < 0:
        _sync_counts()
        return

    prev_data = _data_obj_count
    _data_obj_count = cur_data

    # Trigger only when objects are actually deleted from bpy.data.objects, not merely unlinked
    # from a scene or collection.
    if cur_data < prev_data:
        _schedule_purge()


@persistent
def _on_load_pre(_dummy) -> None:
    global _is_loading
    _is_loading = True
    _cancel_scheduled_purge()


@persistent
def _on_load_post(_dummy) -> None:
    global _is_loading
    _is_loading = False
    _cancel_scheduled_purge()
    _sync_counts()


@persistent
def _on_undo_pre(_dummy) -> None:
    global _is_undoing
    _is_undoing = True
    _cancel_scheduled_purge()


@persistent
def _on_undo_post(_dummy) -> None:
    global _is_undoing
    _is_undoing = False
    _cancel_scheduled_purge()
    _sync_counts()


@persistent
def _on_redo_pre(_dummy) -> None:
    global _is_undoing
    _is_undoing = True
    _cancel_scheduled_purge()


@persistent
def _on_redo_post(_dummy) -> None:
    global _is_undoing
    _is_undoing = False
    _cancel_scheduled_purge()
    _sync_counts()


@persistent
def _on_render_pre(_dummy) -> None:
    global _is_rendering
    _is_rendering = True


@persistent
def _on_render_end(_dummy) -> None:
    global _is_rendering
    _is_rendering = False
    _sync_counts()


def _get_wm_enabled(_self) -> bool:
    return is_enabled()


def _set_wm_enabled(_self, value: bool) -> None:
    set_enabled(value)


class FILE_OT_du_auto_purge_toggle(Operator):
    """Automatically purge unused local data-blocks recursively whenever an object is deleted (preserves Fake Users and linked libraries)"""

    bl_idname = "file.du_auto_purge_toggle"
    bl_label = "Auto Purge on Delete"
    bl_options = set()

    def execute(self, _context):
        new_state = not is_enabled()
        set_enabled(new_state)
        state_str = "Enabled" if new_state else "Disabled"
        self.report({"INFO"}, f"Auto Purge on Delete: {state_str}")
        return {"FINISHED"}


def _draw_file_cleanup_menu(self, _context) -> None:
    layout = self.layout
    layout.separator()
    icon = "CHECKBOX_HLT" if is_enabled() else "CHECKBOX_DEHLT"
    layout.operator(
        "file.du_auto_purge_toggle",
        text="Auto Purge on Delete",
        icon=icon,
    )


_HANDLERS = (
    ("depsgraph_update_post", _on_depsgraph_update),
    ("load_pre", _on_load_pre),
    ("load_post", _on_load_post),
    ("undo_pre", _on_undo_pre),
    ("undo_post", _on_undo_post),
    ("redo_pre", _on_redo_pre),
    ("redo_post", _on_redo_post),
    ("render_pre", _on_render_pre),
    ("render_post", _on_render_end),
    ("render_cancel", _on_render_end),
)

_classes = (FILE_OT_du_auto_purge_toggle,)


def register() -> None:
    global _enabled
    _enabled = _load_config()

    for cls in _classes:
        bpy.utils.register_class(cls)

    bpy.types.WindowManager.du_auto_purge_on_delete = BoolProperty(
        name="Auto Purge on Delete",
        description=(
            "Automatically purge unused local data-blocks recursively whenever an "
            "object is deleted (preserves Fake Users and linked libraries)"
        ),
        default=_DEFAULT_ENABLED,
        get=_get_wm_enabled,
        set=_set_wm_enabled,
    )

    menu_cls = getattr(bpy.types, "TOPBAR_MT_file_cleanup", None)
    if menu_cls is not None:
        menu_cls.append(_draw_file_cleanup_menu)

    for attr, fn in _HANDLERS:
        handler_list = getattr(bpy.app.handlers, attr, None)
        if handler_list is not None and fn not in handler_list:
            handler_list.append(fn)

    _sync_counts()
    try:
        bpy.app.timers.register(_init_counts_timer, first_interval=0.0)
    except Exception:
        pass


def unregister() -> None:
    global _purge_scheduled
    _purge_scheduled = False

    if bpy.app.timers.is_registered(_run_deferred_purge):
        bpy.app.timers.unregister(_run_deferred_purge)
    if bpy.app.timers.is_registered(_init_counts_timer):
        bpy.app.timers.unregister(_init_counts_timer)

    menu_cls = getattr(bpy.types, "TOPBAR_MT_file_cleanup", None)
    if menu_cls is not None:
        try:
            menu_cls.remove(_draw_file_cleanup_menu)
        except ValueError:
            pass

    for attr, fn in _HANDLERS:
        handler_list = getattr(bpy.app.handlers, attr, None)
        if handler_list is not None and fn in handler_list:
            handler_list.remove(fn)

    if hasattr(bpy.types.WindowManager, "du_auto_purge_on_delete"):
        del bpy.types.WindowManager.du_auto_purge_on_delete

    for cls in reversed(_classes):
        bpy.utils.unregister_class(cls)
