"""Du's Core Engine dev helpers: topbar Hot-Reload (Ctrl+Alt+R) & Hot-Swap Restart."""

from __future__ import annotations

import hashlib
import importlib
import json
import subprocess
import sys
import threading
import time
from pathlib import Path

import bpy
from bpy.app.handlers import persistent
from bpy.types import Operator

_EXE_PATH = Path(sys.executable)
_BLENDER_DIR = _EXE_PATH.parent
_UPDATE_MARKER = _BLENDER_DIR / ".du_update_ready.json"

_update_cache = {
    "checked_at": 0.0,
    "marker_mtime": -1.0,
    "exe_sha256": "",
    "hashing": False,
    "pending": False,
}

_addon_keymaps: list[tuple[bpy.types.KeyMap, bpy.types.KeyMapItem]] = []


def _start_async_exe_sha256() -> None:
    if _update_cache["exe_sha256"] or _update_cache["hashing"]:
        return
    _update_cache["hashing"] = True

    def _worker() -> None:
        digest = ""
        try:
            h = hashlib.sha256()
            with _EXE_PATH.open("rb") as f:
                for chunk in iter(lambda: f.read(1024 * 1024), b""):
                    h.update(chunk)
            digest = h.hexdigest().upper()
        except OSError:
            digest = "ERR"
        _update_cache["exe_sha256"] = digest
        _update_cache["marker_mtime"] = -1.0
        _update_cache["checked_at"] = 0.0
        _update_cache["hashing"] = False
        try:
            bpy.app.timers.register(lambda: (_tag_all_redraws(), None)[1], first_interval=0.05)
        except Exception:
            pass

    threading.Thread(target=_worker, name="DuExeSha256", daemon=True).start()


def _is_core_update_pending() -> bool:
    now = time.monotonic()
    if now - _update_cache["checked_at"] < 2.0:
        return bool(_update_cache["pending"])
    _update_cache["checked_at"] = now

    if not _UPDATE_MARKER.is_file():
        _update_cache["marker_mtime"] = -1.0
        _update_cache["pending"] = False
        return False

    try:
        st = _UPDATE_MARKER.stat()
    except OSError:
        _update_cache["pending"] = False
        return False

    if st.st_mtime == _update_cache["marker_mtime"]:
        return bool(_update_cache["pending"])

    try:
        data = json.loads(_UPDATE_MARKER.read_text(encoding="utf-8"))
        target_sha = str(data.get("sha256", "")).upper()
    except (OSError, json.JSONDecodeError, ValueError):
        _update_cache["marker_mtime"] = st.st_mtime
        _update_cache["pending"] = False
        return False

    if not target_sha:
        _update_cache["marker_mtime"] = st.st_mtime
        _update_cache["pending"] = False
        return False

    # Note: if this process was hot-swapped (renamed to blender.old_*.exe), update is pending.
    if _EXE_PATH.name.lower().startswith("blender.old_"):
        _update_cache["marker_mtime"] = st.st_mtime
        _update_cache["pending"] = True
        return True

    if not _update_cache["exe_sha256"]:
        _start_async_exe_sha256()
        return bool(_update_cache["pending"])

    _update_cache["marker_mtime"] = st.st_mtime
    if _update_cache["exe_sha256"] == target_sha:
        try:
            _UPDATE_MARKER.unlink(missing_ok=True)
        except OSError:
            pass
        _update_cache["pending"] = False
        return False

    _update_cache["pending"] = True
    return True


def _tag_all_redraws() -> None:
    wm = bpy.context.window_manager
    if wm is None:
        return
    for window in wm.windows:
        if window.screen is None:
            continue
        for area in window.screen.areas:
            area.tag_redraw()


def _reload_ui_module_safely(mod) -> None:
    """Cleanly unregister old classes/props before importlib.reload and re-register afterwards."""
    old_classes = tuple(getattr(mod, "classes", ()))
    old_unregister = getattr(mod, "unregister", None)
    old_register = getattr(mod, "register", None)
    old_unregister_props = getattr(mod, "unregister_props", None)
    old_register_props = getattr(mod, "register_props", None)

    if callable(old_unregister):
        old_unregister()
    else:
        if callable(old_unregister_props):
            old_unregister_props()
        for cls in reversed(old_classes):
            if getattr(cls, "is_registered", False):
                bpy.utils.unregister_class(cls)

    try:
        mod = importlib.reload(mod)
        new_register = getattr(mod, "register", None)
        if callable(new_register):
            new_register()
        else:
            for cls in getattr(mod, "classes", ()):
                bpy.utils.register_class(cls)
            new_register_props = getattr(mod, "register_props", None)
            if callable(new_register_props):
                new_register_props()
    except Exception:
        # Attempt to restore previous registrations if reloading the edited script failed.
        try:
            if callable(old_register):
                old_register()
            else:
                for cls in old_classes:
                    if not getattr(cls, "is_registered", False):
                        bpy.utils.register_class(cls)
                if callable(old_register_props):
                    old_register_props()
        except Exception:
            pass
        raise


class WM_OT_du_hot_reload(Operator):
    """Reload core EEVEE shader overrides, custom passes, and Du's Edition UI scripts"""

    bl_idname = "wm.du_hot_reload"
    bl_label = "Reload Core Shaders & UI"

    def execute(self, context):
        reloaded_ui = []
        for mod_name in (
            "bl_ui.properties_post_processing",
            "bl_ui.properties_world",
            "du_borderless_fullscreen_core",
        ):
            mod = sys.modules.get(mod_name)
            if mod is not None:
                try:
                    _reload_ui_module_safely(mod)
                    reloaded_ui.append(mod_name.split(".")[-1])
                except Exception as exc:
                    self.report({"WARNING"}, f"UI reload failed ({mod_name}): {exc}")

        pp_mod = sys.modules.get("bl_ui.properties_post_processing")
        if pp_mod is not None and hasattr(pp_mod, "reload_custom_pass_ui"):
            try:
                pp_mod.reload_custom_pass_ui()
            except Exception as exc:
                self.report({"WARNING"}, f"Custom pass UI reload failed: {exc}")

        shader_count = 0
        wm = context.window_manager
        if wm is not None and hasattr(wm, "du_reload_core_shaders"):
            shader_count = int(wm.du_reload_core_shaders())
            if shader_count < 0:
                self.report({"ERROR"}, "Shader reload failed; previous working shaders kept")
                return {"CANCELLED"}

        _tag_all_redraws()
        ui_note = ", ".join(reloaded_ui) if reloaded_ui else "none"
        self.report({"INFO"}, f"Reloaded {shader_count} shader(s) & UI ({ui_note})")
        return {"FINISHED"}


class WM_OT_du_apply_update_restart(Operator):
    """Restart into the hot-swapped blender.exe and restore the current session"""

    bl_idname = "wm.du_apply_update_restart"
    bl_label = "Apply Core Update & Restart"

    def execute(self, _context):
        target_exe = _BLENDER_DIR / "blender.exe"
        if not target_exe.is_file():
            self.report({"ERROR"}, f"Missing executable: {target_exe}")
            return {"CANCELLED"}

        cmd = [str(target_exe)]
        if bpy.data.filepath and not bpy.data.is_dirty:
            cmd.append(bpy.data.filepath)
        else:
            session_path = Path(bpy.app.tempdir).parent / "du_restart_session.blend"
            bpy.ops.wm.save_as_mainfile(filepath=str(session_path), copy=True)
            cmd.append(str(session_path))

        flags = 0
        if sys.platform == "win32":
            flags = subprocess.DETACHED_PROCESS | subprocess.CREATE_NEW_PROCESS_GROUP
        subprocess.Popen(cmd, creationflags=flags)
        bpy.ops.wm.quit_blender()
        return {"FINISHED"}


def _draw_topbar_dev_controls(self, context) -> None:
    if context.region is None or context.region.alignment != "RIGHT":
        return
    layout = self.layout
    row = layout.row(align=True)
    if _is_core_update_pending():
        alert_row = row.row(align=True)
        alert_row.alert = True
        alert_row.operator(
            "wm.du_apply_update_restart",
            text="Update Ready: Restart",
            icon="RECOVER_LAST",
        )
    row.operator("wm.du_hot_reload", text="", icon="FILE_REFRESH")


def _ensure_keymap() -> None:
    wm = getattr(bpy.context, "window_manager", None)
    if wm is None:
        return
    kc = wm.keyconfigs.addon
    if kc is None:
        return
    km = kc.keymaps.get("Window")
    if km is None:
        km = kc.keymaps.new(name="Window", space_type="EMPTY")
    for kmi in km.keymap_items:
        if kmi.idname == "wm.du_hot_reload":
            return
    kmi = km.keymap_items.new("wm.du_hot_reload", type="R", value="PRESS", ctrl=True, alt=True)
    _addon_keymaps.append((km, kmi))


def _ensure_keymap_timer():
    _ensure_keymap()
    return None


@persistent
def _on_load_post(_dummy) -> None:
    _ensure_keymap()


_classes = (
    WM_OT_du_hot_reload,
    WM_OT_du_apply_update_restart,
)


def register() -> None:
    for cls in _classes:
        bpy.utils.register_class(cls)
    topbar_cls = getattr(bpy.types, "TOPBAR_HT_upper_bar", None)
    if topbar_cls is not None:
        topbar_cls.append(_draw_topbar_dev_controls)
    if _on_load_post not in bpy.app.handlers.load_post:
        bpy.app.handlers.load_post.append(_on_load_post)
    bpy.app.timers.register(_ensure_keymap_timer, first_interval=0.2)


def unregister() -> None:
    topbar_cls = getattr(bpy.types, "TOPBAR_HT_upper_bar", None)
    if topbar_cls is not None:
        try:
            topbar_cls.remove(_draw_topbar_dev_controls)
        except ValueError:
            pass
    if _on_load_post in bpy.app.handlers.load_post:
        bpy.app.handlers.load_post.remove(_on_load_post)
    for km, kmi in _addon_keymaps:
        try:
            km.keymap_items.remove(kmi)
        except Exception:
            pass
    _addon_keymaps.clear()
    for cls in reversed(_classes):
        bpy.utils.unregister_class(cls)
