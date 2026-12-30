bl_info = {
    "name": "Borderless Fullscreen & GMod Camera",
    "author": "Du's Edition",
    "version": (1, 1, 0),
    "blender": (5, 0, 0),
    "location": "View3D > View > Borderless Fullscreen | F11",
    "description": "True 0px borderless fullscreen viewport with GMod-style RMB camera controls (FOV, Roll, Look, Move, WASD/QE fly) and Edit Mode gizmo bar",
    "category": "3D View",
}

import ctypes
from ctypes import wintypes
import math
import os
import sys
import time
from typing import Dict, List, Optional, Tuple

import blf
import bpy
import gpu
from bpy.app.handlers import persistent
from bpy.props import BoolProperty
from bpy.types import AddonPreferences, Operator
from gpu_extras.batch import batch_for_shader
from mathutils import Quaternion, Vector


# ---------------------------------------------------------------------------
# Camera Constants (matching GameViewBorderlessFullscreen.cs)
# ---------------------------------------------------------------------------

FOV_SENSITIVITY = 0.08       # deg per px
ROLL_SENSITIVITY = 0.14      # deg per px
LOOK_SENSITIVITY = 0.15      # deg per px
MOVE_SENSITIVITY = 0.008     # m per px
FLY_MOVE_SPEED = 4.0         # m/s
FAST_FLY_MULT = 3.0
WHEEL_DOLLY_STEP = 0.25      # m per notch
FINE_MULT = 0.25
DEFAULT_RESET_FOV = 60.0
MIN_FOV = 1.0
MAX_FOV = 170.0
MAX_PITCH_DEG = 89.0

_ORIENTATION_LABELS = {
    "GLOBAL": "Global",
    "LOCAL": "Local",
    "NORMAL": "Normal",
    "GIMBAL": "Gimbal",
    "VIEW": "View",
    "CURSOR": "Cursor",
    "PARENT": "Parent",
}


# ---------------------------------------------------------------------------
# Win32 Borderless & Mouse Button State Detection (64-bit HWND-safe)
# ---------------------------------------------------------------------------

_WS_CAPTION = 0x00C00000
_GWL_STYLE = -16
_SW_SHOWMAXIMIZED = 3
_SW_RESTORE = 9
_USER32_BOUND = None


class _Win32Rect(ctypes.Structure):
    _fields_ = [
        ("left", ctypes.c_long),
        ("top", ctypes.c_long),
        ("right", ctypes.c_long),
        ("bottom", ctypes.c_long),
    ]


def _get_user32():
    """Return a WinDLL('user32') bound with explicit 64-bit HWND argtypes/restypes."""
    global _USER32_BOUND
    if _USER32_BOUND is not None:
        return _USER32_BOUND
    if not hasattr(ctypes, "WinDLL"):
        return None
    try:
        u32 = ctypes.WinDLL("user32", use_last_error=True)
        u32.GetActiveWindow.argtypes = []
        u32.GetActiveWindow.restype = wintypes.HWND
        u32.GetForegroundWindow.argtypes = []
        u32.GetForegroundWindow.restype = wintypes.HWND
        u32.FindWindowExW.argtypes = [wintypes.HWND, wintypes.HWND, wintypes.LPCWSTR, wintypes.LPCWSTR]
        u32.FindWindowExW.restype = wintypes.HWND
        u32.IsWindowVisible.argtypes = [wintypes.HWND]
        u32.IsWindowVisible.restype = wintypes.BOOL
        u32.IsZoomed.argtypes = [wintypes.HWND]
        u32.IsZoomed.restype = wintypes.BOOL
        u32.IsIconic.argtypes = [wintypes.HWND]
        u32.IsIconic.restype = wintypes.BOOL
        u32.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
        u32.GetWindowThreadProcessId.restype = wintypes.DWORD
        u32.GetWindowRect.argtypes = [wintypes.HWND, ctypes.POINTER(_Win32Rect)]
        u32.GetWindowRect.restype = wintypes.BOOL
        if hasattr(u32, "GetWindowLongPtrW"):
            u32.GetWindowLongPtrW.argtypes = [wintypes.HWND, ctypes.c_int]
            u32.GetWindowLongPtrW.restype = ctypes.c_ssize_t
        else:
            u32.GetWindowLongW.argtypes = [wintypes.HWND, ctypes.c_int]
            u32.GetWindowLongW.restype = ctypes.c_long
        u32.ShowWindow.argtypes = [wintypes.HWND, ctypes.c_int]
        u32.ShowWindow.restype = wintypes.BOOL
        u32.GetSystemMetrics.argtypes = [ctypes.c_int]
        u32.GetSystemMetrics.restype = ctypes.c_int
        u32.GetAsyncKeyState.argtypes = [ctypes.c_int]
        u32.GetAsyncKeyState.restype = ctypes.c_short
        _USER32_BOUND = u32
        return u32
    except Exception:
        return None


def _get_hwnd_style(u32, hwnd: int) -> int:
    if hasattr(u32, "GetWindowLongPtrW"):
        return int(u32.GetWindowLongPtrW(hwnd, _GWL_STYLE)) & 0xFFFFFFFF
    return int(u32.GetWindowLongW(hwnd, _GWL_STYLE)) & 0xFFFFFFFF


def _find_process_hwnd(win: Optional[bpy.types.Window]) -> int:
    """Locate the 64-bit HWND corresponding to `win` in the current Blender process reliably."""
    u32 = _get_user32()
    if u32 is None:
        return 0
    try:
        pid = os.getpid()
        proc_id = wintypes.DWORD(0)

        for getter in (u32.GetActiveWindow, u32.GetForegroundWindow):
            hwnd = getter()
            if hwnd:
                proc_id.value = 0
                u32.GetWindowThreadProcessId(hwnd, ctypes.byref(proc_id))
                if proc_id.value == pid and u32.IsWindowVisible(hwnd):
                    return int(hwnd)

        target_w = int(win.width) if win is not None else 0
        target_h = int(win.height) if win is not None else 0
        best_hwnd = 0
        best_err = 1 << 30

        curr = u32.FindWindowExW(None, None, None, None)
        while curr:
            if u32.IsWindowVisible(curr):
                proc_id.value = 0
                u32.GetWindowThreadProcessId(curr, ctypes.byref(proc_id))
                if proc_id.value == pid:
                    rc = _Win32Rect()
                    if u32.GetWindowRect(curr, ctypes.byref(rc)):
                        w = rc.right - rc.left
                        h = rc.bottom - rc.top
                        if w >= 200 and h >= 150:
                            err = abs(w - target_w) + abs(h - target_h)
                            if err < best_err:
                                best_err = err
                                best_hwnd = int(curr)
            curr = u32.FindWindowExW(None, curr, None, None)
        return best_hwnd
    except Exception:
        return 0


def _get_os_window_state(win: Optional[bpy.types.Window] = None) -> Tuple[int, bool, bool]:
    """Return (hwnd, is_os_fullscreen, is_os_maximized) matching C++ GHOST_WindowWin32::getState()."""
    u32 = _get_user32()
    if u32 is None:
        return 0, False, False
    try:
        hwnd = _find_process_hwnd(win)
        if not hwnd:
            return 0, False, False
        if u32.IsIconic(hwnd):
            return hwnd, False, False
        zoomed = bool(u32.IsZoomed(hwnd))
        if not zoomed:
            return hwnd, False, False
        style = _get_hwnd_style(u32, hwnd)
        has_caption = bool(style & _WS_CAPTION)
        return hwnd, (not has_caption), has_caption
    except Exception:
        return 0, False, False


def _is_window_already_fullscreen(win: Optional[bpy.types.Window] = None) -> bool:
    """Return True iff the Blender OS window is in GHOST_kWindowStateFullScreen (zoomed & no caption)."""
    _hwnd, is_os_fs, _is_os_max = _get_os_window_state(win)
    return is_os_fs


def _restore_os_window_state(win: bpy.types.Window, was_os_maximized: bool) -> None:
    """Exit GHOST OS fullscreen and guarantee exact pre-fullscreen maximized vs normal window state."""
    if _is_window_already_fullscreen(win):
        try:
            with bpy.context.temp_override(window=win, screen=win.screen):
                bpy.ops.wm.window_fullscreen_toggle()
        except Exception:
            pass
    u32 = _get_user32()
    if u32 is None:
        return
    try:
        hwnd, is_os_fs, is_os_max = _get_os_window_state(win)
        if not hwnd or is_os_fs:
            return
        if not was_os_maximized and is_os_max:
            u32.ShowWindow(hwnd, _SW_RESTORE)
        elif was_os_maximized and not is_os_max:
            u32.ShowWindow(hwnd, _SW_SHOWMAXIMIZED)
    except Exception:
        pass


def _poll_hw_mouse_buttons(fallback_lmb: bool, fallback_mmb: bool) -> Tuple[bool, bool]:
    """Query OS physical LMB/MMB state so Alt+Tab or gizmo modal swallows never leave stuck buttons."""
    user32 = _get_user32()
    if user32 is None:
        return fallback_lmb, fallback_mmb
    try:
        swapped = bool(user32.GetSystemMetrics(23))  # SM_SWAPBUTTON
        vk_lmb = 0x02 if swapped else 0x01
        vk_mmb = 0x04
        lmb = bool(user32.GetAsyncKeyState(vk_lmb) & 0x8000)
        mmb = bool(user32.GetAsyncKeyState(vk_mmb) & 0x8000)
        return lmb, mmb
    except Exception:
        return fallback_lmb, fallback_mmb


# ---------------------------------------------------------------------------
# Camera Pose Helpers (Z-up Blender <-> GMod Yaw/Pitch/Roll/FOV)
# ---------------------------------------------------------------------------

def _compose_rot_ypr(yaw_deg: float, pitch_deg: float, roll_deg: float) -> Quaternion:
    """Compose Blender Z-up quaternion from (yaw_deg, pitch_deg, roll_deg)."""
    y = math.radians(yaw_deg)
    p = math.radians(max(-MAX_PITCH_DEG, min(MAX_PITCH_DEG, pitch_deg)))
    new_fwd = Vector((math.sin(y) * math.cos(p), math.cos(y) * math.cos(p), math.sin(p))).normalized()
    base_rot = new_fwd.to_track_quat('-Z', 'Y')
    if abs(roll_deg) > 1e-5:
        roll_q = Quaternion(new_fwd, math.radians(roll_deg))
        return (roll_q @ base_rot).normalized()
    return base_rot


def _decompose_rot_ypr(rot: Quaternion) -> Tuple[float, float, float]:
    """Return (yaw_deg, pitch_deg, roll_deg) for Blender Z-up camera rotation (local -Z fwd, +Y up)."""
    fwd = (rot @ Vector((0.0, 0.0, -1.0))).normalized()
    pitch_rad = math.asin(max(-0.9999, min(0.9999, fwd.z)))
    pitch_deg = max(-MAX_PITCH_DEG, min(MAX_PITCH_DEG, math.degrees(pitch_rad)))

    horiz_sq = fwd.x * fwd.x + fwd.y * fwd.y
    if horiz_sq > 1e-6:
        yaw_deg = math.degrees(math.atan2(fwd.x, fwd.y)) % 360.0
    else:
        euler = rot.to_euler('XYZ')
        yaw_deg = math.degrees(euler.z) % 360.0

    base_rot = _compose_rot_ypr(yaw_deg, pitch_deg, 0.0)
    base_fwd = (base_rot @ Vector((0.0, 0.0, -1.0))).normalized()
    level_up = (base_rot @ Vector((0.0, 1.0, 0.0))).normalized()
    cur_up = (rot @ Vector((0.0, 1.0, 0.0))).normalized()

    dot = max(-1.0, min(1.0, level_up.dot(cur_up)))
    ang = math.degrees(math.acos(dot))
    if level_up.cross(cur_up).dot(base_fwd) < 0.0:
        ang = -ang
    return yaw_deg, pitch_deg, ang


def _get_fov_deg(
    space: bpy.types.SpaceView3D,
    rv3d: bpy.types.RegionView3D,
    scene: Optional[bpy.types.Scene],
) -> Tuple[float, Optional[bpy.types.Object]]:
    if (
        rv3d.view_perspective == 'CAMERA'
        and scene is not None
        and scene.camera is not None
        and scene.camera.type == 'CAMERA'
    ):
        cam_obj = scene.camera
        return math.degrees(cam_obj.data.angle), cam_obj
    fov = math.degrees(2.0 * math.atan(18.0 / max(1.0, space.lens)))
    return fov, None


def _set_fov_deg(
    space: bpy.types.SpaceView3D,
    rv3d: bpy.types.RegionView3D,
    scene: Optional[bpy.types.Scene],
    fov_deg: float,
) -> Optional[float]:
    fov_deg = max(MIN_FOV, min(MAX_FOV, fov_deg))
    if (
        rv3d.view_perspective == 'CAMERA'
        and scene is not None
        and scene.camera is not None
        and scene.camera.type == 'CAMERA'
    ):
        cam = scene.camera.data
        cam.angle = math.radians(fov_deg)
        return cam.lens
    space.lens = max(1.0, min(500.0, 18.0 / math.tan(math.radians(fov_deg) * 0.5)))
    return space.lens


# ---------------------------------------------------------------------------
# UI Scale, HUD Geometry Cache & Pill Hit-Testing
# ---------------------------------------------------------------------------

def _get_ui_scale(context) -> float:
    try:
        prefs = context.preferences if context is not None else bpy.context.preferences
        return max(0.5, float(prefs.system.ui_scale))
    except Exception:
        return 1.0


def _get_orientation_type(context) -> str:
    try:
        scene = context.scene if context is not None else bpy.context.scene
        if scene and scene.transform_orientation_slots:
            return str(scene.transform_orientation_slots[0].type)
    except Exception:
        pass
    return "GLOBAL"


def _pill_rects(
    region: bpy.types.Region,
    edit_on: bool,
    ui_scale: float,
    orient_type: str,
) -> List[Tuple[str, str, float, float, float, float]]:
    """Return list of (id, label, x0, y0, x1, y1) in region pixel coords scaled by DPI."""
    h = float(region.height)
    pad_x = 12.0 * ui_scale
    pill_h = 24.0 * ui_scale
    y1 = h - 10.0 * ui_scale
    y0 = y1 - pill_h
    gap = 5.0 * ui_scale
    font_px = max(9.0, 12.0 * ui_scale)
    blf.size(0, font_px)

    pills: List[Tuple[str, str, float, float, float, float]] = []

    def add_pill(pid: str, label: str, x: float, min_w: float) -> float:
        tw, _th = blf.dimensions(0, label)
        w = max(min_w * ui_scale, tw + 20.0 * ui_scale)
        pills.append((pid, label, x, y0, x + w, y1))
        return x + w + gap

    x = pad_x
    x = add_pill("EDIT", "Edit: ON" if edit_on else "Edit", x, 72.0 if edit_on else 48.0)
    if edit_on:
        x = add_pill("MOVE", "Move", x, 54.0)
        x = add_pill("ROTATE", "Rotate", x, 60.0)
        x = add_pill("SCALE", "Scale", x, 54.0)
        orient_lbl = _ORIENTATION_LABELS.get(orient_type, orient_type.title() if orient_type else "Global")
        x = add_pill("SPACE", orient_lbl, x, 62.0)
    return pills


class _HudBatchCache:
    """Reusable GPU batch cache to eliminate per-frame VBO/IBO allocations in Vulkan."""

    def __init__(self) -> None:
        self.shader = None
        self.sig = None
        self.batches: List[Tuple[object, Tuple[float, float, float, float]]] = []

    def clear(self) -> None:
        self.sig = None
        self.batches.clear()

    def ensure_shader(self):
        if self.shader is None:
            self.shader = gpu.shader.from_builtin('UNIFORM_COLOR')
        return self.shader

    def draw_rects(
        self,
        sig: Tuple,
        rects_with_colors: List[Tuple[float, float, float, float, Tuple[float, float, float, float]]],
    ) -> None:
        shader = self.ensure_shader()
        if sig != self.sig:
            self.sig = sig
            self.batches.clear()
            # Group contiguous rects sharing the exact same RGBA into a single indexed batch
            grouped: Dict[Tuple[float, float, float, float], Tuple[List[Tuple[float, float]], List[Tuple[int, int, int]]]] = {}
            order: List[Tuple[float, float, float, float]] = []
            for x0, y0, x1, y1, col in rects_with_colors:
                if col not in grouped:
                    grouped[col] = ([], [])
                    order.append(col)
                verts, tris = grouped[col]
                base = len(verts)
                verts.extend(((x0, y0), (x1, y0), (x1, y1), (x0, y1)))
                tris.extend(((base, base + 1, base + 2), (base, base + 2, base + 3)))
            for col in order:
                verts, tris = grouped[col]
                batch = batch_for_shader(shader, 'TRIS', {"pos": verts}, indices=tris)
                self.batches.append((batch, col))

        shader.bind()
        for batch, col in self.batches:
            shader.uniform_float("color", col)
            batch.draw(shader)


_HUD_LETTERBOX_CACHE = _HudBatchCache()
_HUD_PILLS_CACHE = _HudBatchCache()


# ---------------------------------------------------------------------------
# Global Runtime State
# ---------------------------------------------------------------------------

_ACTIVE_STATE: Optional[Dict] = None


def _set_area_borderless_flag(area: Optional[bpy.types.Area], active: bool) -> None:
    if area is not None and hasattr(area, "du_borderless_fullscreen"):
        try:
            if bool(area.du_borderless_fullscreen) != bool(active):
                area.du_borderless_fullscreen = bool(active)
        except Exception:
            pass


def _find_v3d_in_window(win, target_space_ptr: Optional[int] = None, preferred_area: Optional[bpy.types.Area] = None):
    """Find the exact target SpaceView3D in `win`, falling back to preferred/largest VIEW_3D."""
    if win is None or win.screen is None:
        return None, None, None, None

    if preferred_area is not None:
        try:
            if preferred_area.type == 'VIEW_3D' and any(a == preferred_area for a in win.screen.areas):
                sp = preferred_area.spaces.active
                rg = next((r for r in preferred_area.regions if r.type == 'WINDOW'), None)
                rv = getattr(sp, "region_3d", None) if sp else None
                if sp and rg and rv:
                    return preferred_area, rg, sp, rv
        except Exception:
            pass

    if target_space_ptr:
        for a in win.screen.areas:
            if a.type == 'VIEW_3D':
                sp = a.spaces.active
                if sp is not None and sp.as_pointer() == target_space_ptr:
                    rg = next((r for r in a.regions if r.type == 'WINDOW'), None)
                    rv = getattr(sp, "region_3d", None)
                    if rg and rv:
                        return a, rg, sp, rv

    best = (None, None, None, None)
    best_px = -1
    for a in win.screen.areas:
        if a.type == 'VIEW_3D':
            sp = a.spaces.active
            rg = next((r for r in a.regions if r.type == 'WINDOW'), None)
            rv = getattr(sp, "region_3d", None) if sp else None
            if sp and rg and rv:
                px = int(a.width) * int(a.height)
                if px > best_px:
                    best_px = px
                    best = (a, rg, sp, rv)
    return best


def _is_window_valid(win) -> bool:
    if win is None:
        return False
    try:
        wm = bpy.context.window_manager
        return wm is not None and any(w == win for w in wm.windows)
    except Exception:
        return False


# Exact Blender C++ CAMERA_PARAM_ZOOM_INIT_CAMOB = 1.0f -> camzoom = (2 - sqrt(2)) * 50.
# Fits the camera render frame to exact 0.000px edge-to-edge for ANY monitor/render resolution
# inside BKE_camera_params_from_view3d without relying on rv3d.perspective_matrix redraws!
EXACT_0PX_CAMZOOM = (2.0 - math.sqrt(2.0)) * 50.0


def _zoom_to_fac(camzoom: float) -> float:
    return ((math.sqrt(2.0) + camzoom / 50.0) ** 2) / 4.0


def _zoom_from_fac(zoomfac: float) -> float:
    return (math.sqrt(4.0 * max(1e-6, zoomfac)) - math.sqrt(2.0)) * 50.0


def _enforce_exact_0px_cam_view(rv3d: Optional[bpy.types.RegionView3D]) -> bool:
    """Keep 2D camera frame locked at exact 0px edge-to-edge zoom & zero offset."""
    if rv3d is None or rv3d.view_perspective != 'CAMERA':
        return False
    changed = False
    ox, oy = float(rv3d.view_camera_offset[0]), float(rv3d.view_camera_offset[1])
    if abs(ox) > 1e-6 or abs(oy) > 1e-6:
        rv3d.view_camera_offset = (0.0, 0.0)
        changed = True
    if abs(float(rv3d.view_camera_zoom) - EXACT_0PX_CAMZOOM) > 1e-4:
        rv3d.view_camera_zoom = EXACT_0PX_CAMZOOM
        changed = True
    return changed


def _get_camera_frame_rect_px(
    region: Optional[bpy.types.Region],
    rv3d: Optional[bpy.types.RegionView3D],
    scene: Optional[bpy.types.Scene],
    cam_obj: Optional[bpy.types.Object],
) -> Optional[Tuple[float, float, float, float]]:
    """Exact closed-form C++ BKE_camera_view_border bounds (x0, y0, x1, y1) in region pixels.
    Never queries location_3d_to_region_2d, so stale pre-redraw perspective_matrix can never
    produce false black borders!"""
    if region is None or rv3d is None or scene is None or cam_obj is None or cam_obj.type != 'CAMERA':
        return None
    if rv3d.view_perspective != 'CAMERA' or cam_obj.data is None:
        return None
    if region.width <= 0 or region.height <= 0:
        return None
    rw = float(region.width)
    rh = float(region.height)
    r = scene.render
    rx = max(1.0, float(r.resolution_x) * float(r.pixel_aspect_x))
    ry = max(1.0, float(r.resolution_y) * float(r.pixel_aspect_y))
    frame_aspect = ry / rx
    zoomfac = _zoom_to_fac(float(rv3d.view_camera_zoom))
    fw = min(rw, rh / frame_aspect) * zoomfac
    fh = fw * frame_aspect
    ox, oy = float(rv3d.view_camera_offset[0]), float(rv3d.view_camera_offset[1])
    cx = rw * (0.5 - 2.0 * ox * zoomfac)
    cy = rh * (0.5 - 2.0 * oy * zoomfac)
    return (cx - fw * 0.5, cy - fh * 0.5, cx + fw * 0.5, cy + fh * 0.5)


def _fit_camera_0px(
    win: bpy.types.Window,
    area: bpy.types.Area,
    region: bpy.types.Region,
    rv3d: bpy.types.RegionView3D,
    scene: Optional[bpy.types.Scene],
) -> None:
    """Fit the camera render frame to exact 0px edge-to-edge (16:9, 9:16, 21:9, 4:3, etc.)."""
    if scene is None or scene.camera is None or scene.camera.type != 'CAMERA':
        return
    if rv3d.view_perspective != 'CAMERA':
        return
    space = area.spaces.active if area else None
    prev_lock = bool(space.lock_camera) if (space is not None and hasattr(space, "lock_camera")) else False
    try:
        if space is not None and prev_lock:
            space.lock_camera = False
        if region is not None and region.width > 0 and region.height > 0:
            try:
                with bpy.context.temp_override(window=win, screen=win.screen, area=area, region=region):
                    # Clears internal C++ camroll and RV3D_FLIP_X flags if any were active.
                    bpy.ops.view3d.view_center_camera()
            except Exception:
                pass
        # Always set exact closed-form zoomfac=1.0 (overrides view_center_camera's 4px margin
        # without ever projecting through a stale pre-redraw perspective_matrix!).
        rv3d.view_camera_offset = (0.0, 0.0)
        rv3d.view_camera_zoom = EXACT_0PX_CAMZOOM
    except Exception:
        pass
    finally:
        if space is not None and prev_lock:
            try:
                space.lock_camera = True
            except Exception:
                pass


def _restore_single_camera_passepartout(saved: Dict, cam_name: str) -> None:
    pp_map = saved.get("cam_passepartout")
    if not pp_map or cam_name not in pp_map:
        return
    orig_vals = pp_map.pop(cam_name, None)
    cam_data = bpy.data.cameras.get(cam_name)
    if cam_data is not None and orig_vals is not None:
        try:
            orig_show, orig_alpha = orig_vals
            cam_data.show_passepartout = orig_show
            cam_data.passepartout_alpha = orig_alpha
        except Exception:
            pass


def _apply_camera_letterbox_mask(saved: Dict, scene: Optional[bpy.types.Scene]) -> None:
    """Set solid opaque black passepartout (alpha=1.0) and restore any previous active camera if switched."""
    if scene is None:
        return
    cam_obj = scene.camera
    if cam_obj is None or cam_obj.type != 'CAMERA' or cam_obj.data is None:
        return
    cam_data = cam_obj.data
    prev_cam_name = saved.get("last_active_cam_data")
    if prev_cam_name and prev_cam_name != cam_data.name:
        _restore_single_camera_passepartout(saved, prev_cam_name)
    saved["last_active_cam_data"] = cam_data.name

    pp_map = saved.setdefault("cam_passepartout", {})
    if cam_data.name not in pp_map:
        pp_map[cam_data.name] = (bool(cam_data.show_passepartout), float(cam_data.passepartout_alpha))
    cam_data.show_passepartout = True
    cam_data.passepartout_alpha = 1.0


def _restore_camera_passepartout(saved: Dict) -> None:
    pp_map = saved.get("cam_passepartout")
    if not pp_map:
        return
    for cam_name, orig_vals in list(pp_map.items()):
        cam_data = bpy.data.cameras.get(cam_name)
        if cam_data is not None:
            try:
                orig_show, orig_alpha = orig_vals
                cam_data.show_passepartout = orig_show
                cam_data.passepartout_alpha = orig_alpha
            except Exception:
                pass
    pp_map.clear()


def _hide_viewport_chrome(space: bpy.types.SpaceView3D, include_hud: bool = False) -> None:
    if space.show_region_header:
        space.show_region_header = False
    if space.show_region_tool_header:
        space.show_region_tool_header = False
    if space.show_region_toolbar:
        space.show_region_toolbar = False
    if space.show_region_ui:
        space.show_region_ui = False
    if include_hud and hasattr(space, "show_region_hud") and space.show_region_hud:
        space.show_region_hud = False
    if space.overlay.show_overlays:
        space.overlay.show_overlays = False
    if space.show_gizmo:
        space.show_gizmo = False


_SAVED_NS_KEY = "_du_borderless_fs_saved"


def _exit_screen_fullscreen(win: bpy.types.Window, a: Optional[bpy.types.Area], rg: Optional[bpy.types.Region]) -> None:
    """Reliably exit Blender SCREENFULL (restoring Topbar/Statusbar) with explicit screen=win.screen override."""
    if win is None or win.screen is None or not win.screen.show_fullscreen:
        return
    if a is None and len(win.screen.areas) > 0:
        a = win.screen.areas[0]
        rg = next((r for r in a.regions if r.type == 'WINDOW'), None)
    # Call screen_full_area(use_hide_panels=True) FIRST so C++ ED_screen_state_toggle(..., SCREENFULL)
    # unhides GLOBAL_AREA_IS_HIDDEN on Topbar and Statusbar (unlike back_to_previous which passes SCREENMAXIMIZED!).
    try:
        if a and rg:
            with bpy.context.temp_override(window=win, screen=win.screen, area=a, region=rg):
                bpy.ops.screen.screen_full_area(use_hide_panels=True)
        elif a:
            with bpy.context.temp_override(window=win, screen=win.screen, area=a):
                bpy.ops.screen.screen_full_area(use_hide_panels=True)
    except Exception:
        pass
    if win.screen and win.screen.show_fullscreen:
        try:
            if a and rg:
                with bpy.context.temp_override(window=win, screen=win.screen, area=a, region=rg):
                    bpy.ops.screen.screen_full_area()
            elif a:
                with bpy.context.temp_override(window=win, screen=win.screen, area=a):
                    bpy.ops.screen.screen_full_area()
        except Exception:
            pass
    if win.screen and win.screen.show_fullscreen:
        try:
            with bpy.context.temp_override(window=win, screen=win.screen):
                bpy.ops.screen.back_to_previous()
        except Exception:
            pass


def _schedule_force_exit_orphan(win: bpy.types.Window) -> None:
    """Recover a window/screen stuck in fullscreen after script reload or interrupted session."""
    persisted = bpy.app.driver_namespace.pop(_SAVED_NS_KEY, None)
    if isinstance(persisted, dict) and persisted:
        forced = dict(persisted)
        forced["was_screen_full"] = False
        forced["toggled_os_fs"] = True
        _schedule_restore(win, forced)
        return

    def _recover_step2():
        global _ACTIVE_STATE
        _HUD_LETTERBOX_CACHE.clear()
        _HUD_PILLS_CACHE.clear()
        if not _is_window_valid(win):
            _cleanup_aborted_state(None)
            return None
        if win.screen:
            for ar in win.screen.areas:
                _set_area_borderless_flag(ar, False)
        a, rg, sp, _rv = _find_v3d_in_window(win)
        if a and rg and sp:
            try:
                with bpy.context.temp_override(window=win, screen=win.screen, area=a, region=rg):
                    sp.show_region_header = True
                    sp.show_region_tool_header = True
                    sp.overlay.show_overlays = True
                    sp.show_gizmo = True
                    if hasattr(sp, "show_gizmo_context"):
                        sp.show_gizmo_context = True
                    if hasattr(sp, "show_gizmo_tool"):
                        sp.show_gizmo_tool = True
                a.tag_redraw()
            except Exception:
                pass
        for cam_data in bpy.data.cameras:
            try:
                if cam_data.show_passepartout and cam_data.passepartout_alpha >= 0.999:
                    cam_data.passepartout_alpha = 0.5
            except Exception:
                pass
        _restore_os_window_state(win, was_os_maximized=False)
        _ACTIVE_STATE = None
        return None

    def _recover_step1():
        if not _is_window_valid(win):
            _cleanup_aborted_state(None)
            return None
        if win.screen:
            for ar in win.screen.areas:
                _set_area_borderless_flag(ar, False)
        a, rg, _, _ = _find_v3d_in_window(win)
        _exit_screen_fullscreen(win, a, rg)
        bpy.app.timers.register(_recover_step2, first_interval=0.02)
        return None

    bpy.app.timers.register(_recover_step1, first_interval=0.0)


def _cleanup_aborted_state(saved: Optional[Dict] = None) -> None:
    """Release fullscreen state, saved marker, HUD caches, draw/timer handles, and camera passepartout."""
    global _ACTIVE_STATE
    _HUD_LETTERBOX_CACHE.clear()
    _HUD_PILLS_CACHE.clear()
    bpy.app.driver_namespace.pop(_SAVED_NS_KEY, None)
    st = _ACTIVE_STATE
    _ACTIVE_STATE = None
    if st is not None:
        inst = st.get("instance")
        if inst is not None:
            inst._restored = True
            if getattr(inst, "_draw_handle", None) is not None:
                try:
                    bpy.types.SpaceView3D.draw_handler_remove(inst._draw_handle, 'WINDOW')
                except Exception:
                    pass
                inst._draw_handle = None
            if getattr(inst, "_timer", None) is not None:
                try:
                    wm = bpy.context.window_manager
                    if wm is not None:
                        wm.event_timer_remove(inst._timer)
                except Exception:
                    pass
                inst._timer = None
        if saved is None:
            saved = st.get("saved")
    if saved:
        _restore_camera_passepartout(saved)


def _force_abort_active_state(restore_window: bool = False) -> None:
    """Immediate synchronous cleanup used on file load (`load_pre`) or script `unregister()`."""
    global _ACTIVE_STATE
    _HUD_LETTERBOX_CACHE.clear()
    _HUD_PILLS_CACHE.clear()
    st = _ACTIVE_STATE
    _ACTIVE_STATE = None
    if not st:
        if not restore_window:
            bpy.app.driver_namespace.pop(_SAVED_NS_KEY, None)
        return
    inst = st.get("instance")
    if inst is not None:
        inst._restored = True
        if getattr(inst, "_draw_handle", None) is not None:
            try:
                bpy.types.SpaceView3D.draw_handler_remove(inst._draw_handle, 'WINDOW')
            except Exception:
                pass
            inst._draw_handle = None
        if getattr(inst, "_timer", None) is not None:
            try:
                wm = bpy.context.window_manager
                if wm is not None:
                    wm.event_timer_remove(inst._timer)
            except Exception:
                pass
            inst._timer = None
    if restore_window:
        win = st.get("win")
        saved = st.get("saved")
        if _is_window_valid(win) and saved:
            _schedule_restore(win, saved)
    else:
        bpy.app.driver_namespace.pop(_SAVED_NS_KEY, None)


def _schedule_restore(win, saved: Dict):
    """Restore UI chrome, camera frame fit, Unity tab strip, and OS window strictly outside event handlers."""
    if not saved:
        _cleanup_aborted_state(None)
        return
    target_space_ptr = saved.get("target_space_ptr")

    def _step2():
        global _ACTIVE_STATE
        _HUD_LETTERBOX_CACHE.clear()
        _HUD_PILLS_CACHE.clear()
        bpy.app.driver_namespace.pop(_SAVED_NS_KEY, None)
        if not _is_window_valid(win):
            _cleanup_aborted_state(saved)
            return None
        if win.screen:
            for ar in win.screen.areas:
                _set_area_borderless_flag(ar, False)
        # Fallback if step1 screen exit needed one more tick
        if not saved.get("was_screen_full") and win.screen and win.screen.show_fullscreen:
            a0, rg0, _, _ = _find_v3d_in_window(win, target_space_ptr=target_space_ptr)
            _exit_screen_fullscreen(win, a0, rg0)
        a, rg, sp, rv = _find_v3d_in_window(win, target_space_ptr=target_space_ptr)
        _restore_camera_passepartout(saved)
        if a and rg and sp:
            try:
                _set_area_borderless_flag(a, False)
                with bpy.context.temp_override(window=win, screen=win.screen, area=a, region=rg):
                    sp.show_region_header = saved["show_region_header"]
                    sp.show_region_tool_header = saved["show_region_tool_header"]
                    sp.show_region_toolbar = saved["show_region_toolbar"]
                    sp.show_region_ui = saved["show_region_ui"]
                    if "show_region_hud" in saved and hasattr(sp, "show_region_hud"):
                        sp.show_region_hud = saved["show_region_hud"]
                    sp.overlay.show_overlays = saved["show_overlays"]
                    sp.show_gizmo = saved["show_gizmo"]
                    if hasattr(sp, "show_gizmo_context") and "show_gizmo_context" in saved:
                        sp.show_gizmo_context = saved["show_gizmo_context"]
                    if hasattr(sp, "show_gizmo_tool") and "show_gizmo_tool" in saved:
                        sp.show_gizmo_tool = saved["show_gizmo_tool"]
                    sp.show_gizmo_object_translate = saved["show_gizmo_translate"]
                    sp.show_gizmo_object_rotate = saved["show_gizmo_rotate"]
                    sp.show_gizmo_object_scale = saved["show_gizmo_scale"]
                    if "lock_camera" in saved and hasattr(sp, "lock_camera"):
                        sp.lock_camera = saved["lock_camera"]
                    # Preserve user perspective camera flight & lens changes made during Fullscreen;
                    # only restore 2D camera frame zoom/offset.
                    if rv is not None:
                        if "view_camera_zoom" in saved:
                            rv.view_camera_zoom = saved["view_camera_zoom"]
                        if "view_camera_offset" in saved:
                            rv.view_camera_offset = saved["view_camera_offset"]
                    if saved.get("active_tool"):
                        try:
                            bpy.ops.wm.tool_set_by_id(name=saved["active_tool"])
                        except Exception:
                            pass
                a.tag_redraw()
            except Exception:
                pass
        if saved.get("toggled_os_fs") or (not saved.get("was_os_fs", False) and _is_window_already_fullscreen(win)):
            _restore_os_window_state(win, was_os_maximized=bool(saved.get("was_os_maximized", False)))
        _ACTIVE_STATE = None
        return None

    def _step1():
        if not _is_window_valid(win):
            _cleanup_aborted_state(saved)
            return None
        if win.screen:
            for ar in win.screen.areas:
                _set_area_borderless_flag(ar, False)
        a, rg, _, _ = _find_v3d_in_window(win, target_space_ptr=target_space_ptr)
        if not saved.get("was_screen_full") and win.screen and win.screen.show_fullscreen:
            _exit_screen_fullscreen(win, a, rg)
        bpy.app.timers.register(_step2, first_interval=0.02)
        return None

    bpy.app.timers.register(_step1, first_interval=0.0)


def _schedule_enter(win, saved: Dict, enter_cam: bool):
    """Enter fullscreen strictly outside event handlers so screen_full_area never invalidates live ScrArea iterators."""
    target_space_ptr = saved.get("target_space_ptr")

    def _step2():
        global _ACTIVE_STATE
        if _ACTIVE_STATE is None or _ACTIVE_STATE.get("exit_requested") or not _is_window_valid(win):
            _schedule_restore(win, saved)
            return None

        if not _is_window_already_fullscreen(win):
            try:
                with bpy.context.temp_override(window=win, screen=win.screen):
                    bpy.ops.wm.window_fullscreen_toggle()
                saved["toggled_os_fs"] = True
            except Exception:
                pass

        a, rg, sp, rv = _find_v3d_in_window(win, target_space_ptr=target_space_ptr)
        if a is None:
            _schedule_restore(win, saved)
            return None

        try:
            _set_area_borderless_flag(a, True)
            with bpy.context.temp_override(window=win, screen=win.screen):
                _hide_viewport_chrome(sp, include_hud=False)
            with bpy.context.temp_override(window=win, screen=win.screen, area=a, region=rg):
                if hasattr(sp, "show_region_hud") and sp.show_region_hud:
                    sp.show_region_hud = False
                _apply_camera_letterbox_mask(saved, bpy.context.scene)
                _fit_camera_0px(win, a, rg, rv, bpy.context.scene)
            a.tag_redraw()
        except Exception:
            pass

        def _post_settle():
            if _ACTIVE_STATE is None or _ACTIVE_STATE.get("exit_requested") or not _is_window_valid(win):
                return None
            a2, rg2, sp2, rv2 = _find_v3d_in_window(win, target_space_ptr=target_space_ptr)
            if a2 and rg2 and sp2 and rv2:
                try:
                    _set_area_borderless_flag(a2, True)
                    with bpy.context.temp_override(window=win, screen=win.screen, area=a2, region=rg2):
                        _apply_camera_letterbox_mask(saved, bpy.context.scene)
                        _fit_camera_0px(win, a2, rg2, rv2, bpy.context.scene)
                    a2.tag_redraw()
                except Exception:
                    pass
            return None

        bpy.app.timers.register(_post_settle, first_interval=0.12)

        _ACTIVE_STATE["transitioning"] = False
        try:
            with bpy.context.temp_override(window=win, screen=win.screen, area=a, region=rg):
                bpy.ops.view3d.du_borderless_fullscreen_modal('INVOKE_DEFAULT')
        except Exception:
            _schedule_restore(win, saved)
        return None

    def _step1():
        if _ACTIVE_STATE is None or _ACTIVE_STATE.get("exit_requested") or not _is_window_valid(win):
            _cleanup_aborted_state(saved)
            return None

        a, rg, sp, rv = _find_v3d_in_window(win, target_space_ptr=target_space_ptr)
        if a is None:
            _cleanup_aborted_state(saved)
            return None

        try:
            _set_area_borderless_flag(a, True)
            with bpy.context.temp_override(window=win, screen=win.screen, area=a, region=rg):
                if (
                    enter_cam
                    and bpy.context.scene
                    and bpy.context.scene.camera is not None
                ):
                    # Switch directly without 200ms smooth_view animation so camera framing is instant!
                    if not getattr(sp, "use_local_camera", False) or getattr(sp, "camera", None) is None:
                        try:
                            sp.camera = bpy.context.scene.camera
                        except Exception:
                            pass
                    if rv.view_perspective != 'CAMERA':
                        rv.view_perspective = 'CAMERA'
                    rv.view_camera_offset = (0.0, 0.0)
                    rv.view_camera_zoom = EXACT_0PX_CAMZOOM
                if not saved["was_screen_full"] and len(win.screen.areas) > 1:
                    bpy.ops.screen.screen_full_area(use_hide_panels=True)
        except Exception:
            _set_area_borderless_flag(a, False)
            _cleanup_aborted_state(saved)
            return None

        bpy.app.timers.register(_step2, first_interval=0.02)
        return None

    bpy.app.timers.register(_step1, first_interval=0.0)


class VIEW3D_OT_du_borderless_fullscreen(Operator):
    bl_idname = "view3d.du_borderless_fullscreen"
    bl_label = "Borderless Fullscreen"
    bl_description = "Toggle 0px borderless fullscreen with GMod RMB camera controls and Edit gizmos"

    @classmethod
    def poll(cls, context):
        return (
            context.window is not None
            and context.screen is not None
            and any(a.type == 'VIEW_3D' for a in context.screen.areas)
        )

    def invoke(self, context, event):
        global _ACTIVE_STATE

        if event is not None and getattr(event, "is_repeat", False):
            return {'CANCELLED'}

        if _ACTIVE_STATE is not None and _ACTIVE_STATE.get("active"):
            if _ACTIVE_STATE.get("transitioning"):
                return {'CANCELLED'}
            _ACTIVE_STATE["exit_requested"] = True
            inst = _ACTIVE_STATE.get("instance")
            if inst is not None:
                try:
                    inst._restore(context)
                except Exception:
                    win_ref = _ACTIVE_STATE.get("win") or context.window
                    saved = _ACTIVE_STATE.get("saved")
                    _ACTIVE_STATE["transitioning"] = True
                    _schedule_restore(win_ref, saved)
            else:
                win_ref = _ACTIVE_STATE.get("win") or context.window
                saved = _ACTIVE_STATE.get("saved")
                _ACTIVE_STATE["transitioning"] = True
                _schedule_restore(win_ref, saved)
            return {'FINISHED'}

        pref_area = context.area if (context.area is not None and context.area.type == 'VIEW_3D') else None
        area, region, space, rv3d = _find_v3d_in_window(context.window, preferred_area=pref_area)
        if area is None or space is None or rv3d is None:
            self.report({'WARNING'}, "No 3D Viewport found")
            return {'CANCELLED'}

        # Detect orphaned / stuck fullscreen (e.g. after Reload Scripts or missing-screen poll failure)
        # and immediately exit back to normal multi-panel workspace!
        cam_stuck_pp = bool(
            context.scene
            and context.scene.camera
            and context.scene.camera.type == 'CAMERA'
            and context.scene.camera.data
            and context.scene.camera.data.show_passepartout
            and context.scene.camera.data.passepartout_alpha >= 0.999
        )
        is_orphan_fs = (
            (_SAVED_NS_KEY in bpy.app.driver_namespace)
            or bool(getattr(area, "du_borderless_fullscreen", False))
            or (bool(context.screen.show_fullscreen) and (not space.show_region_header or cam_stuck_pp))
        )
        if is_orphan_fs:
            _schedule_force_exit_orphan(context.window)
            return {'FINISHED'}

        addon_entry = bpy.context.preferences.addons.get("du_borderless_fullscreen") or bpy.context.preferences.addons.get(__name__)
        enter_cam = addon_entry.preferences.auto_camera_view if (addon_entry and addon_entry.preferences) else True
        _hwnd, was_os_fs, was_os_maximized = _get_os_window_state(context.window)

        saved = {
            "target_space_ptr": int(space.as_pointer()),
            "was_screen_full": bool(context.screen.show_fullscreen),
            "was_os_fs": bool(was_os_fs),
            "was_os_maximized": bool(was_os_maximized),
            "toggled_os_fs": False,
            "show_region_header": bool(space.show_region_header),
            "show_region_tool_header": bool(space.show_region_tool_header),
            "show_region_toolbar": bool(space.show_region_toolbar),
            "show_region_ui": bool(space.show_region_ui),
            "show_region_hud": bool(getattr(space, "show_region_hud", True)),
            "show_overlays": bool(space.overlay.show_overlays),
            "cam_passepartout": {},
            "last_active_cam_data": None,
            "show_gizmo": bool(space.show_gizmo),
            "show_gizmo_context": bool(getattr(space, "show_gizmo_context", True)),
            "show_gizmo_tool": bool(getattr(space, "show_gizmo_tool", True)),
            "show_gizmo_translate": bool(space.show_gizmo_object_translate),
            "show_gizmo_rotate": bool(space.show_gizmo_object_rotate),
            "show_gizmo_scale": bool(space.show_gizmo_object_scale),
            "lock_camera": bool(getattr(space, "lock_camera", False)),
            "view_camera_zoom": float(rv3d.view_camera_zoom),
            "view_camera_offset": (float(rv3d.view_camera_offset[0]), float(rv3d.view_camera_offset[1])),
            "active_tool": None,
        }
        try:
            saved["active_tool"] = context.workspace.tools.from_space_view3d_mode(context.mode).idname
        except Exception:
            pass

        bpy.app.driver_namespace[_SAVED_NS_KEY] = saved
        _ACTIVE_STATE = {
            "active": True,
            "transitioning": True,
            "exit_requested": False,
            "instance": None,
            "saved": saved,
            "win": context.window,
            "enter_time": time.perf_counter(),
        }
        _schedule_enter(context.window, saved, enter_cam)
        return {'FINISHED'}


class VIEW3D_OT_du_borderless_fullscreen_modal(Operator):
    bl_idname = "view3d.du_borderless_fullscreen_modal"
    bl_label = "Borderless Fullscreen Controller"
    bl_options = {'INTERNAL'}

    _timer = None
    _draw_handle = None

    def _find_view3d(self, context):
        win = getattr(self, "_win", None) or context.window
        target_ptr = self._saved.get("target_space_ptr") if hasattr(self, "_saved") and self._saved else None
        return _find_v3d_in_window(win, target_space_ptr=target_ptr)

    def invoke(self, context, event):
        global _ACTIVE_STATE
        if _ACTIVE_STATE is None or not _ACTIVE_STATE.get("active") or _ACTIVE_STATE.get("exit_requested"):
            return {'CANCELLED'}

        win = _ACTIVE_STATE.get("win") or context.window
        self._saved = _ACTIVE_STATE["saved"]
        area, region, space, rv3d = _find_v3d_in_window(
            win, target_space_ptr=self._saved.get("target_space_ptr")
        )
        if area is None:
            return {'CANCELLED'}

        self._win = win
        self._area = area
        self._region = region
        self._space = space
        self._rv3d = rv3d
        self._edit_mode = False
        self._edit_tool = 'MOVE'
        self._hover_corner = False
        self._enter_time = _ACTIVE_STATE.get("enter_time", time.perf_counter())
        self._restored = False

        self._dragging = False
        self._drag_mode = 'FOV_ROLL'
        self._lmb_down = False
        self._mmb_down = False
        self._ctrl_down = False
        self._shift_down = False
        self._keys_held = set()
        self._restore_cursor_win = (0, 0)
        self._warp_center_win = (0, 0)
        self._ignore_warp_event = False
        self._start_pos = Vector()
        self._cur_pos = Vector()
        self._yaw_deg = 0.0
        self._pitch_deg = 0.0
        self._roll_deg = 0.0
        self._fov_deg = DEFAULT_RESET_FOV
        self._lens_mm = 35.0
        self._cam_obj = None
        self._last_tick = time.perf_counter()
        self._hud_text = ""
        self._last_fit_sig = None

        _HUD_LETTERBOX_CACHE.clear()
        _HUD_PILLS_CACHE.clear()
        _ACTIVE_STATE["instance"] = self

        _set_area_borderless_flag(area, True)
        with context.temp_override(window=win, screen=win.screen, area=area, region=region):
            _apply_camera_letterbox_mask(self._saved, context.scene)
            _fit_camera_0px(win, area, region, rv3d, context.scene)
            self._draw_handle = bpy.types.SpaceView3D.draw_handler_add(
                self._draw_hud, (context,), 'WINDOW', 'POST_PIXEL'
            )
            context.window_manager.modal_handler_add(self)
        area.tag_redraw()
        return {'RUNNING_MODAL'}

    def _apply_edit_visuals(self, context):
        with context.temp_override(window=self._win, screen=self._win.screen, area=self._area, region=self._region):
            self._space.overlay.show_overlays = self._edit_mode
            self._space.show_gizmo = self._edit_mode
            if self._edit_mode:
                if hasattr(self._space, "show_gizmo_context"):
                    self._space.show_gizmo_context = True
                if hasattr(self._space, "show_gizmo_tool"):
                    self._space.show_gizmo_tool = True
                tool_map = {
                    'MOVE': 'builtin.move',
                    'ROTATE': 'builtin.rotate',
                    'SCALE': 'builtin.scale',
                }
                target_tool = tool_map.get(self._edit_tool, 'builtin.move')
                tool_ok = False
                try:
                    res = bpy.ops.wm.tool_set_by_id(name=target_tool)
                    tool_ok = ('FINISHED' in res)
                except Exception:
                    tool_ok = False
                if tool_ok:
                    self._space.show_gizmo_object_translate = False
                    self._space.show_gizmo_object_rotate = False
                    self._space.show_gizmo_object_scale = False
                else:
                    self._space.show_gizmo_object_translate = (self._edit_tool == 'MOVE')
                    self._space.show_gizmo_object_rotate = (self._edit_tool == 'ROTATE')
                    self._space.show_gizmo_object_scale = (self._edit_tool == 'SCALE')
            else:
                self._space.show_gizmo_object_translate = False
                self._space.show_gizmo_object_rotate = False
                self._space.show_gizmo_object_scale = False
        self._area.tag_redraw()

    def _compute_region_center_win(self) -> Tuple[int, int]:
        cx = int(self._region.x) + max(1, int(self._region.width)) // 2
        cy = int(self._region.y) + max(1, int(self._region.height)) // 2
        return (cx, cy)

    def _begin_drag(self, context, event):
        fov, cam_obj = _get_fov_deg(self._space, self._rv3d, context.scene)
        self._cam_obj = cam_obj
        self._fov_deg = fov
        if cam_obj is not None:
            self._start_pos = cam_obj.matrix_world.translation.copy()
            rot = cam_obj.matrix_world.to_quaternion().normalized()
            self._lens_mm = cam_obj.data.lens
        else:
            rot = self._rv3d.view_rotation.normalized()
            self._start_pos = self._rv3d.view_location + (rot @ Vector((0.0, 0.0, self._rv3d.view_distance)))
            self._lens_mm = self._space.lens

        self._cur_pos = self._start_pos.copy()
        self._yaw_deg, self._pitch_deg, self._roll_deg = _decompose_rot_ypr(rot)
        self._restore_cursor_win = (int(event.mouse_x), int(event.mouse_y))
        self._warp_center_win = self._compute_region_center_win()
        self._dragging = True
        self._last_tick = time.perf_counter()
        if self._timer is None:
            self._timer = context.window_manager.event_timer_add(1.0 / 60.0, window=self._win)
        try:
            context.window.cursor_set('NONE')
            if self._restore_cursor_win != self._warp_center_win:
                self._ignore_warp_event = True
                context.window.cursor_warp(self._warp_center_win[0], self._warp_center_win[1])
            else:
                self._ignore_warp_event = False
        except Exception:
            self._ignore_warp_event = False
        self._update_hud_text()

    def _end_drag(self, context):
        if not self._dragging:
            return
        self._dragging = False
        self._ignore_warp_event = False
        self._keys_held.clear()
        self._lmb_down = False
        self._mmb_down = False
        self._hud_text = ""
        if self._timer is not None:
            try:
                context.window_manager.event_timer_remove(self._timer)
            except Exception:
                pass
            self._timer = None
        try:
            context.window.cursor_warp(self._restore_cursor_win[0], self._restore_cursor_win[1])
            context.window.cursor_set('DEFAULT')
        except Exception:
            pass
        if self._cam_obj is not None:
            try:
                bpy.ops.ed.undo_push(message="Fullscreen Camera Control")
            except Exception:
                pass
        if self._area:
            self._area.tag_redraw()

    def _apply_camera(self, context):
        self._fov_deg = max(MIN_FOV, min(MAX_FOV, self._fov_deg))
        self._pitch_deg = max(-MAX_PITCH_DEG, min(MAX_PITCH_DEG, self._pitch_deg))
        self._yaw_deg = self._yaw_deg % 360.0
        self._roll_deg = ((self._roll_deg + 180.0) % 360.0) - 180.0

        rot = _compose_rot_ypr(self._yaw_deg, self._pitch_deg, self._roll_deg)
        lens = _set_fov_deg(self._space, self._rv3d, context.scene, self._fov_deg)
        if lens is not None:
            self._lens_mm = lens

        if self._cam_obj is not None:
            _apply_camera_letterbox_mask(self._saved, context.scene)
            mat = rot.to_matrix().to_4x4()
            mat.translation = self._cur_pos
            self._cam_obj.matrix_world = mat
        else:
            self._rv3d.view_rotation = rot
            self._rv3d.view_location = self._cur_pos - (rot @ Vector((0.0, 0.0, self._rv3d.view_distance)))

        self._update_hud_text()
        self._area.tag_redraw()

    def _update_hud_text(self):
        if not self._dragging:
            self._hud_text = ""
            return
        if self._drag_mode == 'LOOK':
            self._hud_text = (
                f"Look  Yaw {self._yaw_deg:.1f}°  |  Pitch {self._pitch_deg:+.1f}°"
                "    •    WASD/QE: fly   Shift: fine   Ctrl: fast   R: level"
            )
        elif self._drag_mode == 'MOVE':
            p = self._cur_pos
            self._hud_text = (
                f"Move  ({p.x:.2f}, {p.y:.2f}, {p.z:.2f})"
                "    •    WASD/QE: fly   Ctrl: fwd/back   Shift: fine   R: reset pos"
            )
        else:
            sign = "+" if self._roll_deg >= 0.0 else ""
            self._hud_text = (
                f"FOV {self._fov_deg:.1f}° ({self._lens_mm:.1f} mm)  |  Roll {sign}{self._roll_deg:.1f}°"
                "    •    LMB+RMB: look   MMB+RMB: move   Wheel: dolly   R: reset"
            )

    def _is_hotkey_event(self, context, event) -> bool:
        if event.value != 'PRESS' or getattr(event, "is_repeat", False):
            return False
        now = time.monotonic()
        cached = getattr(self, "_hotkey_cache", None)
        if cached is None or (now - cached[0]) > 1.0:
            hotkey = ('F11', False, False, False)
            wm = context.window_manager
            kc = wm.keyconfigs.user or wm.keyconfigs.addon
            if kc:
                found = False
                for km_name in ("Screen", "3D View", "Window"):
                    km = kc.keymaps.get(km_name)
                    if not km:
                        continue
                    for kmi in km.keymap_items:
                        if kmi.idname == "view3d.du_borderless_fullscreen" and kmi.active:
                            hotkey = (kmi.type, kmi.ctrl, kmi.shift, kmi.alt)
                            found = True
                            break
                    if found:
                        break
            cached = (now, hotkey)
            self._hotkey_cache = cached
        k_type, k_ctrl, k_shift, k_alt = cached[1]
        return (
            event.type == k_type
            and event.ctrl == k_ctrl
            and event.shift == k_shift
            and event.alt == k_alt
        )

    def modal(self, context, event):
        global _ACTIVE_STATE

        if _ACTIVE_STATE is None or _ACTIVE_STATE.get("exit_requested") or not _is_window_valid(self._win):
            return self._exit(context)

        if event.type == 'WINDOW_DEACTIVATE':
            if self._dragging:
                self._end_drag(context)
            self._lmb_down = False
            self._mmb_down = False
            self._ctrl_down = False
            self._shift_down = False
            self._keys_held.clear()
            return {'PASS_THROUGH'}

        area, region, space, rv3d = self._find_view3d(context)
        if area is None:
            return self._exit(context)
        self._area, self._region, self._space, self._rv3d = area, region, space, rv3d

        if rv3d.view_perspective == 'CAMERA' and context.scene is not None and context.scene.camera is not None:
            r = context.scene.render
            fit_sig = (
                region.width,
                region.height,
                r.resolution_x,
                r.resolution_y,
                r.pixel_aspect_x,
                r.pixel_aspect_y,
                context.scene.camera.name,
            )
            if fit_sig != self._last_fit_sig:
                self._last_fit_sig = fit_sig
                _apply_camera_letterbox_mask(self._saved, context.scene)
                _fit_camera_0px(self._win, area, region, rv3d, context.scene)
            elif _enforce_exact_0px_cam_view(rv3d):
                area.tag_redraw()

        self._ctrl_down = event.ctrl
        self._shift_down = event.shift
        if event.type == 'LEFTMOUSE':
            self._lmb_down = (event.value == 'PRESS')
        elif event.type == 'MIDDLEMOUSE':
            self._mmb_down = (event.value == 'PRESS')

        if self._is_hotkey_event(context, event):
            if (time.perf_counter() - self._enter_time) > 0.15:
                return self._exit(context)
            return {'RUNNING_MODAL'}

        if (
            event.type == 'ESC'
            and event.value == 'PRESS'
            and not getattr(event, "is_repeat", False)
            and not self._dragging
        ):
            return self._exit(context)

        if self._dragging:
            self._lmb_down, self._mmb_down = _poll_hw_mouse_buttons(self._lmb_down, self._mmb_down)
            new_mode = 'MOVE' if self._mmb_down else ('LOOK' if self._lmb_down else 'FOV_ROLL')
            if new_mode != self._drag_mode:
                self._drag_mode = new_mode
                self._update_hud_text()
                self._area.tag_redraw()

        if event.type == 'RIGHTMOUSE':
            if event.value == 'PRESS':
                self._lmb_down, self._mmb_down = _poll_hw_mouse_buttons(self._lmb_down, self._mmb_down)
                self._drag_mode = 'MOVE' if self._mmb_down else ('LOOK' if self._lmb_down else 'FOV_ROLL')
                self._begin_drag(context, event)
                return {'RUNNING_MODAL'}
            elif event.value == 'RELEASE' and self._dragging:
                self._end_drag(context)
                return {'RUNNING_MODAL'}

        if self._dragging:
            if event.type in {'W', 'A', 'S', 'D', 'Q', 'E'}:
                if event.value == 'PRESS':
                    self._keys_held.add(event.type)
                elif event.value == 'RELEASE':
                    self._keys_held.discard(event.type)
                return {'RUNNING_MODAL'}

            if event.type == 'R' and event.value == 'PRESS' and not getattr(event, "is_repeat", False):
                if self._drag_mode == 'LOOK':
                    self._pitch_deg = 0.0
                    self._roll_deg = 0.0
                elif self._drag_mode == 'MOVE':
                    self._cur_pos = self._start_pos.copy()
                else:
                    self._roll_deg = 0.0
                    self._fov_deg = DEFAULT_RESET_FOV
                self._apply_camera(context)
                return {'RUNNING_MODAL'}

            if event.type in {'WHEELUPMOUSE', 'WHEELDOWNMOUSE'}:
                sign = 1.0 if event.type == 'WHEELUPMOUSE' else -1.0
                rot = _compose_rot_ypr(self._yaw_deg, self._pitch_deg, self._roll_deg)
                fwd = (rot @ Vector((0.0, 0.0, -1.0))).normalized()
                step = WHEEL_DOLLY_STEP * (FINE_MULT if self._shift_down else 1.0) * sign
                self._cur_pos += fwd * step
                self._apply_camera(context)
                return {'RUNNING_MODAL'}

            if event.type == 'MOUSEMOVE':
                self._warp_center_win = self._compute_region_center_win()
                cx, cy = self._warp_center_win
                dx = int(event.mouse_x) - cx
                dy_down = cy - int(event.mouse_y)
                if self._ignore_warp_event:
                    self._ignore_warp_event = False
                    if dx == 0 and dy_down == 0:
                        return {'RUNNING_MODAL'}
                    # Skip the synthetic jump from initial cursor position to region center
                    try:
                        context.window.cursor_warp(cx, cy)
                    except Exception:
                        pass
                    return {'RUNNING_MODAL'}

                if dx != 0 or dy_down != 0:
                    try:
                        context.window.cursor_warp(cx, cy)
                    except Exception:
                        pass
                    scale = FINE_MULT if self._shift_down else 1.0
                    rot = _compose_rot_ypr(self._yaw_deg, self._pitch_deg, self._roll_deg)
                    cam_right = (rot @ Vector((1.0, 0.0, 0.0))).normalized()
                    cam_up = (rot @ Vector((0.0, 1.0, 0.0))).normalized()
                    cam_fwd = (rot @ Vector((0.0, 0.0, -1.0))).normalized()

                    if self._drag_mode == 'LOOK':
                        self._yaw_deg += dx * LOOK_SENSITIVITY * scale
                        self._pitch_deg -= dy_down * LOOK_SENSITIVITY * scale
                    elif self._drag_mode == 'MOVE':
                        move_step = MOVE_SENSITIVITY * scale
                        if self._ctrl_down:
                            self._cur_pos += cam_right * (dx * move_step) + cam_fwd * (-dy_down * move_step)
                        else:
                            self._cur_pos += cam_right * (dx * move_step) + cam_up * (-dy_down * move_step)
                    else:
                        self._fov_deg += dy_down * FOV_SENSITIVITY * scale
                        self._roll_deg += dx * ROLL_SENSITIVITY * scale
                    self._apply_camera(context)
                return {'RUNNING_MODAL'}

            if event.type == 'TIMER':
                now = time.perf_counter()
                dt = max(0.0, min(0.05, now - self._last_tick))
                self._last_tick = now
                if self._keys_held and dt > 0.0:
                    fwd_in = (1.0 if 'W' in self._keys_held else 0.0) - (1.0 if 'S' in self._keys_held else 0.0)
                    right_in = (1.0 if 'D' in self._keys_held else 0.0) - (1.0 if 'A' in self._keys_held else 0.0)
                    up_in = (1.0 if 'E' in self._keys_held else 0.0) - (1.0 if 'Q' in self._keys_held else 0.0)
                    if fwd_in or right_in or up_in:
                        rot = _compose_rot_ypr(self._yaw_deg, self._pitch_deg, self._roll_deg)
                        cam_fwd = (rot @ Vector((0.0, 0.0, -1.0))).normalized()
                        cam_right = (rot @ Vector((1.0, 0.0, 0.0))).normalized()
                        move_vec = cam_fwd * fwd_in + cam_right * right_in + Vector((0.0, 0.0, 1.0)) * up_in
                        if move_vec.length_squared > 1.0:
                            move_vec.normalize()
                        spd = FLY_MOVE_SPEED * (
                            FINE_MULT if self._shift_down else (FAST_FLY_MULT if self._ctrl_down else 1.0)
                        )
                        self._cur_pos += move_vec * (spd * dt)
                        self._apply_camera(context)
                return {'RUNNING_MODAL'}

            return {'RUNNING_MODAL'}

        ui_scale = _get_ui_scale(context)
        mx = event.mouse_x - self._region.x
        my = event.mouse_y - self._region.y
        if event.type == 'MOUSEMOVE':
            hover_w = 420.0 * ui_scale
            hover_h = 54.0 * ui_scale
            in_top_left = (0 <= mx <= hover_w and (self._region.height - hover_h) <= my <= self._region.height)
            if in_top_left != self._hover_corner:
                self._hover_corner = in_top_left
                self._area.tag_redraw()

        # Only toggle HUD Edit gizmo mode on 'E' in Object/Pose mode so Mesh Edit 'E' (Extrude) works cleanly!
        if (
            event.type == 'E'
            and event.value == 'PRESS'
            and not getattr(event, "is_repeat", False)
            and not event.ctrl
            and not event.alt
            and not event.shift
            and context.mode in {'OBJECT', 'POSE'}
        ):
            self._edit_mode = not self._edit_mode
            self._apply_edit_visuals(context)
            return {'RUNNING_MODAL'}

        if event.type == 'LEFTMOUSE' and event.value == 'PRESS':
            if self._edit_mode or self._hover_corner:
                orient = _get_orientation_type(context)
                for pid, _lbl, x0, y0, x1, y1 in _pill_rects(self._region, self._edit_mode, ui_scale, orient):
                    if x0 <= mx <= x1 and y0 <= my <= y1:
                        if pid == "EDIT":
                            self._edit_mode = not self._edit_mode
                        elif pid in ("MOVE", "ROTATE", "SCALE"):
                            self._edit_tool = pid
                        elif pid == "SPACE":
                            slot = context.scene.transform_orientation_slots[0]
                            slot.type = 'GLOBAL' if slot.type == 'LOCAL' else 'LOCAL'
                        self._apply_edit_visuals(context)
                        return {'RUNNING_MODAL'}

            if not self._edit_mode:
                return {'RUNNING_MODAL'}

        return {'PASS_THROUGH'}

    def _draw_hud(self, context):
        prev_blend = 'NONE'
        try:
            prev_blend = gpu.state.blend_get()
        except Exception:
            pass
        try:
            if getattr(self, "_restored", False):
                return
            region = context.region
            if region is None or self._region is None or region != self._region:
                return
            if region.width <= 0 or region.height <= 0:
                return

            has_hud = bool(self._edit_mode or self._hover_corner or (self._dragging and self._hud_text))
            frame_rect = None
            scene = context.scene
            if (
                self._rv3d is not None
                and self._rv3d.view_perspective == 'CAMERA'
                and scene is not None
                and scene.camera is not None
            ):
                frame_rect = _get_camera_frame_rect_px(region, self._rv3d, scene, scene.camera)

            if not has_hud and frame_rect is None:
                return

            rw = float(region.width)
            rh = float(region.height)

            if frame_rect is not None:
                x0, y0, x1, y1 = frame_rect
                black = (0.0, 0.0, 0.0, 1.0)
                lb_rects = []
                if x0 > 0.5:
                    lb_rects.append((0.0, 0.0, x0, rh, black))
                if x1 < rw - 0.5:
                    lb_rects.append((x1, 0.0, rw, rh, black))
                if y0 > 0.5:
                    lb_rects.append((0.0, 0.0, rw, y0, black))
                if y1 < rh - 0.5:
                    lb_rects.append((0.0, y1, rw, rh, black))
                if lb_rects:
                    gpu.state.blend_set('NONE')
                    lb_sig = (
                        round(x0, 2),
                        round(y0, 2),
                        round(x1, 2),
                        round(y1, 2),
                        int(region.width),
                        int(region.height),
                    )
                    _HUD_LETTERBOX_CACHE.draw_rects(lb_sig, lb_rects)

            if not has_hud:
                return

            ui_scale = _get_ui_scale(context)
            gpu.state.blend_set('ALPHA')

            pill_draw_rects = []
            pills_text = []
            show_pills = bool(self._edit_mode or self._hover_corner)
            orient = _get_orientation_type(context) if show_pills else "GLOBAL"

            if show_pills:
                pill_font_px = max(9.0, 12.0 * ui_scale)
                blf.size(0, pill_font_px)
                for pid, lbl, px0, py0, px1, py1 in _pill_rects(region, self._edit_mode, ui_scale, orient):
                    is_active = (
                        (pid == "EDIT" and self._edit_mode)
                        or (pid == self._edit_tool)
                        or (pid == "SPACE" and orient != 'LOCAL')
                    )
                    bg = (0.18, 0.45, 0.78, 0.88) if is_active else (0.10, 0.11, 0.13, 0.78)
                    pill_draw_rects.append((px0, py0, px1, py1, bg))
                    tw, th = blf.dimensions(0, lbl)
                    tx = px0 + (px1 - px0 - tw) * 0.5
                    ty = py0 + (py1 - py0 - th) * 0.5 + 1.0 * ui_scale
                    pills_text.append((lbl, tx, ty, pill_font_px, (1.0, 1.0, 1.0, 0.96)))

            hud_box_sig = None
            if self._dragging and self._hud_text:
                hud_font_px = max(10.0, 13.0 * ui_scale)
                blf.size(0, hud_font_px)
                tw, th = blf.dimensions(0, self._hud_text)
                cx = rw * 0.5
                pad_h = 14.0 * ui_scale
                pad_v = 7.0 * ui_scale
                bx0 = cx - tw * 0.5 - pad_h
                bx1 = cx + tw * 0.5 + pad_h
                by0 = 18.0 * ui_scale
                by1 = by0 + th + pad_v * 2.0
                pill_draw_rects.append((bx0, by0, bx1, by1, (0.07, 0.08, 0.10, 0.84)))
                pills_text.append((self._hud_text, cx - tw * 0.5, by0 + pad_v, hud_font_px, (0.95, 0.96, 0.98, 0.98)))
                hud_box_sig = (round(bx0, 1), round(by0, 1), round(bx1, 1), round(by1, 1))

            if pill_draw_rects:
                hud_sig = (
                    int(region.width),
                    int(region.height),
                    round(ui_scale, 3),
                    show_pills,
                    bool(self._edit_mode),
                    self._edit_tool,
                    orient,
                    hud_box_sig,
                )
                _HUD_PILLS_CACHE.draw_rects(hud_sig, pill_draw_rects)

                for txt, tx, ty, fpx, col in pills_text:
                    blf.size(0, fpx)
                    blf.color(0, col[0], col[1], col[2], col[3])
                    blf.position(0, tx, ty, 0)
                    blf.draw(0, txt)
        except Exception:
            pass
        finally:
            try:
                gpu.state.blend_set(prev_blend)
            except Exception:
                pass

    def _restore(self, context):
        global _ACTIVE_STATE
        if getattr(self, "_restored", False):
            return
        self._restored = True
        if self._dragging:
            self._end_drag(context)

        if getattr(self, "_timer", None) is not None:
            try:
                context.window_manager.event_timer_remove(self._timer)
            except Exception:
                pass
            self._timer = None

        if getattr(self, "_draw_handle", None) is not None:
            try:
                bpy.types.SpaceView3D.draw_handler_remove(self._draw_handle, 'WINDOW')
            except Exception:
                pass
            self._draw_handle = None

        win = getattr(self, "_win", None) or context.window
        if _ACTIVE_STATE is not None:
            _ACTIVE_STATE["transitioning"] = True
            _ACTIVE_STATE["instance"] = None
        _schedule_restore(win, self._saved)

    def _exit(self, context):
        self._restore(context)
        return {'FINISHED'}


@persistent
def _on_load_pre(_dummy):
    _force_abort_active_state()


def _draw_view_menu(self, context):
    self.layout.separator()
    self.layout.operator(
        "view3d.du_borderless_fullscreen",
        text="Borderless Fullscreen",
        icon="FULLSCREEN_ENTER",
    )


# ---------------------------------------------------------------------------
# Preferences (Configurable Hotkey + Camera Option)
# ---------------------------------------------------------------------------

class BorderlessFullscreenPreferences(AddonPreferences):
    bl_idname = "du_borderless_fullscreen"

    auto_camera_view: BoolProperty(
        name="Auto-Switch to Camera View on Enter",
        description="Switch to Scene Camera when entering Borderless Fullscreen (matches Unity Game View)",
        default=True,
    )

    def draw(self, context):
        layout = self.layout
        layout.prop(self, "auto_camera_view")
        box = layout.box()
        box.label(text="Hotkey (Screen):", icon="KEYINGSET")
        import rna_keymap_ui
        wm = context.window_manager
        kc = wm.keyconfigs.user
        if kc:
            found = False
            for km_name in ("Screen", "3D View", "Window"):
                km = kc.keymaps.get(km_name)
                if not km:
                    continue
                for kmi in km.keymap_items:
                    if kmi.idname == "view3d.du_borderless_fullscreen":
                        rna_keymap_ui.draw_kmi([], kc, km, kmi, box, 0)
                        found = True
                        break
                if found:
                    break


# ---------------------------------------------------------------------------
# Idempotent Registration (Safe across both startup/ and addons/)
# ---------------------------------------------------------------------------

_CLASSES = (
    VIEW3D_OT_du_borderless_fullscreen,
    VIEW3D_OT_du_borderless_fullscreen_modal,
    BorderlessFullscreenPreferences,
)
_addon_keymaps: List[Tuple[bpy.types.KeyMap, bpy.types.KeyMapItem]] = []


def unregister():
    if __name__ != "du_borderless_fullscreen_core" and "du_borderless_fullscreen_core" in sys.modules:
        return
    _force_abort_active_state(restore_window=True)

    for h in list(bpy.app.handlers.load_pre):
        if getattr(h, "__name__", "") == "_on_load_pre" and getattr(h, "_du_borderless_fs", False):
            try:
                bpy.app.handlers.load_pre.remove(h)
            except ValueError:
                pass

    for km, kmi in list(_addon_keymaps):
        try:
            km.keymap_items.remove(kmi)
        except Exception:
            pass
    _addon_keymaps.clear()

    wm = getattr(bpy.context, "window_manager", None)
    kc = wm.keyconfigs.addon if (wm and wm.keyconfigs) else None
    if kc:
        km = kc.keymaps.get("Screen")
        if km:
            for kmi in list(km.keymap_items):
                if kmi.idname == "view3d.du_borderless_fullscreen":
                    try:
                        km.keymap_items.remove(kmi)
                    except Exception:
                        pass

    try:
        for fn in list(getattr(bpy.types.VIEW3D_MT_view, "_dyn_ui_initialize", lambda: [])() or []):
            if getattr(fn, "_du_borderless_fs", False):
                bpy.types.VIEW3D_MT_view.remove(fn)
    except Exception:
        pass
    try:
        bpy.types.VIEW3D_MT_view.remove(_draw_view_menu)
    except Exception:
        pass

    for cls in reversed(_CLASSES):
        existing = getattr(bpy.types, cls.__name__, None)
        if existing is not None:
            try:
                bpy.utils.unregister_class(existing)
            except Exception:
                pass


_on_load_pre._du_borderless_fs = True
_draw_view_menu._du_borderless_fs = True


def register():
    if __name__ != "du_borderless_fullscreen_core" and "du_borderless_fullscreen_core" in sys.modules:
        return
    unregister()

    for cls in _CLASSES:
        bpy.utils.register_class(cls)

    bpy.types.VIEW3D_MT_view.append(_draw_view_menu)
    bpy.app.handlers.load_pre.append(_on_load_pre)

    wm = getattr(bpy.context, "window_manager", None)
    kc = wm.keyconfigs.addon if (wm and wm.keyconfigs) else None
    if kc:
        km = kc.keymaps.new(name="Screen", space_type="EMPTY")
        kmi = km.keymap_items.new("view3d.du_borderless_fullscreen", type="F11", value="PRESS")
        _addon_keymaps.append((km, kmi))


if __name__ == "__main__":
    register()
