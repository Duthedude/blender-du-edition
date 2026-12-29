# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

import bpy
from bpy.props import (
    BoolProperty,
    EnumProperty,
    FloatProperty,
    FloatVectorProperty,
    IntProperty,
    PointerProperty,
    StringProperty,
)
from bpy.types import Menu, Operator, Panel, PropertyGroup
from bl_ui.utils import PresetPanel


_OVERRIDES_PROP = "_post_processing_overrides"
_TM_UPDATING = False

VOLUME_OVERRIDE_SPECS = {
    "EDGE_FUSION": {
        "category": "RENDERING",
        "label": "Edge Fusion",
        "description": "Screen-space seam blending between intersecting meshes (EEVEE)",
        "icon": 'MOD_SMOOTH',
        "toggle": None,
    },
    "RT_SETTINGS": {
        "category": "RAY_TRACING",
        "label": "Ray Tracing Settings",
        "description": "Global Vulkan hardware ray tracing settings (EEVEE)",
        "icon": 'OUTLINER_OB_LIGHTPROBE',
        "toggle": "use_rt_settings",
    },
    "RT_AMBIENT_OCCLUSION": {
        "category": "RAY_TRACING",
        "label": "Ray Traced Ambient Occlusion",
        "description": "Unity HDRP hardware ray-traced ambient & specular occlusion (EEVEE Vulkan RT)",
        "icon": 'SHADING_SOLID',
        "toggle": "use_rtao",
    },
    "RT_SHADOWS": {
        "category": "RAY_TRACING",
        "label": "Ray Traced Shadows",
        "description": "Unity HDRP hardware ray-traced contact-hardening soft shadows (EEVEE Vulkan RT)",
        "icon": 'LIGHT_SUN',
        "toggle": "use_rt_shadows",
    },
    "RT_DIRECT_ILLUMINATION": {
        "category": "RAY_TRACING",
        "label": "Direct Illumination",
        "description": "Hardware ray-traced direct light for ALL lamps and emissive meshes (EEVEE Vulkan RT)",
        "icon": 'LIGHT_SUN',
        "toggle": "use_rtdi",
    },
    "RT_REFLECTIONS": {
        "category": "RAY_TRACING",
        "label": "Ray Traced Reflections",
        "description": "Unity HDRP hardware ray-traced reflections with ReBLUR denoising (EEVEE Vulkan RT)",
        "icon": 'SHADING_RENDERED',
        "toggle": "use_rtr",
    },
    "RT_GLOBAL_ILLUMINATION": {
        "category": "RAY_TRACING",
        "label": "Ray Traced Global Illumination",
        "description": "Unity HDRP hardware ray-traced diffuse GI with YCoCg denoising (EEVEE Vulkan RT)",
        "icon": 'LIGHT_AREA',
        "toggle": "use_rtgi",
    },
    "RT_RAY_RECONSTRUCTION": {
        "category": "RAY_TRACING",
        "label": "Ray Reconstruction",
        "description": "Unified neural denoiser and upscaler for hardware ray tracing effects",
        "icon": 'SHADERFX',
        "toggle": "use_dlss_rr",
    },
    "EDGE_DETECTION_OUTLINE": {
        "category": "RENDERING",
        "label": "Edge Detection Outline",
        "description": "Roberts Cross / Sobel / Scharr depth & normal outline (EEVEE & Cycles)",
        "icon": 'MOD_EDGESPLIT',
        "toggle": "use_edge_detection",
    },
    "PASS_DEBUG": {
        "category": "RENDERING",
        "label": "Pass Debug",
        "description": "Buffer inspector & post-processing delta viewer with Split Wipe (EEVEE & Cycles)",
        "icon": 'VIEWZOOM',
        "toggle": "use_pass_debug",
    },
    "VIRTUAL_GEOMETRY": {
        "category": "RENDERING",
        "label": "Virtual Geometry",
        "description": "Clustered micro-polygon LOD with 2-phase HZB culling & hybrid SW/HW Visibility Buffer (EEVEE Vulkan)",
        "icon": 'MESH_ICOSPHERE',
        "toggle": "use_virtual_geometry",
    },
    "BLOOM": {
        "category": "POST_PROCESSING",
        "label": "Bloom",
        "description": "Unity HDRP physically-based bloom with custom blend modes",
        "icon": 'LIGHT_SUN',
        "toggle": "use_bloom",
    },
    "CHROMATIC_ABERRATION": {
        "category": "POST_PROCESSING",
        "label": "Chromatic Aberration",
        "description": "Unity HDRP spectral multi-sample chromatic aberration",
        "icon": 'COLOR',
        "toggle": "use_chromatic_aberration",
    },
    "COLOR_ADJUSTMENTS": {
        "category": "POST_PROCESSING",
        "label": "Color Adjustments",
        "description": "Post Exposure, Contrast, Color Filter, Hue Shift and Saturation",
        "icon": 'IMAGE_RGB',
        "toggle": "use_color_adjustments",
    },
    "COLOR_CURVES": {
        "category": "POST_PROCESSING",
        "label": "Curves",
        "description": "Color Management RGB curves",
        "icon": 'NORMALIZE_FCURVES',
        "toggle": None,
    },
    "DEPTH_OF_FIELD": {
        "category": "POST_PROCESSING",
        "label": "Depth of Field",
        "description": "Camera and free-viewport Depth of Field (EEVEE)",
        "icon": 'CAMERA_DATA',
        "toggle": "use_dof",
    },
    "FILM_GRAIN": {
        "category": "POST_PROCESSING",
        "label": "Film Grain",
        "description": "Unity HDRP lookup-based film grain with sampling-compatible frame animation",
        "icon": 'TEXTURE',
        "toggle": "use_film_grain",
    },
    "EEVEE_SSRT": {
        "category": "LIGHTING",
        "label": "Screen Space Ray Tracing",
        "description": "Screen-space ray tracing, Fast GI approximation and SVGF denoising",
        "icon": 'LIGHTPROBE_SPHERE',
        "toggle": None,
    },
    "SCREEN_SPACE_AMBIENT_OCCLUSION": {
        "category": "LIGHTING",
        "label": "Screen Space Ambient Occlusion",
        "description": "Multi-mode Screen Space Ambient Occlusion (Ground Truth, HBAO+, Hemicube) with progressive accumulation and SVGF denoising (EEVEE)",
        "icon": 'SHADING_SOLID',
        "toggle": "use_ssao",
    },
    "SCREEN_SPACE_BENT_NORMALS": {
        "category": "LIGHTING",
        "label": "Screen Space Bent Normals",
        "description": "Unbiased cosine-weighted screen-space bent normals steering indirect diffuse, specular probes, cone specular occlusion and directional micro-shadows (EEVEE)",
        "icon": 'NORMALS_FACE',
        "toggle": "use_ssbn",
    },
    "SCREEN_SPACE_REFLECTIONS": {
        "category": "LIGHTING",
        "label": "Screen Space Reflections",
        "description": "AAA Screen Space Reflections (ReSTIR Stochastic, Frostbite Cone-Reuse, Performance) with Min-Z Hi-Z DDA, Multi-Bounce and SVGF denoising (EEVEE)",
        "icon": 'SHADING_RENDERED',
        "toggle": "use_ssr",
    },
    "INDIRECT_LIGHTING_CONTROLLER": {
        "category": "LIGHTING",
        "label": "Indirect Lighting Controller",
        "description": "Controls indirect diffuse, reflection and reflection probe intensity multipliers (EEVEE)",
        "icon": 'LIGHT_HEMI',
        "toggle": "use_indirect_lighting_controller",
    },
    "MOTION_BLUR": {
        "category": "POST_PROCESSING",
        "label": "Motion Blur",
        "description": "Viewport and render Motion Blur (EEVEE)",
        "icon": 'TIME',
        "toggle": None,
    },
    "LIFT_GAMMA_GAIN": {
        "category": "POST_PROCESSING",
        "label": "Lift, Gamma, Gain",
        "description": "Three-way color grading trackballs (Lift, Gamma, Gain)",
        "icon": 'COLOR_GREEN',
        "toggle": "use_lift_gamma_gain",
    },
    "SCREEN_SPACE_LENS_FLARE": {
        "category": "POST_PROCESSING",
        "label": "Screen Space Lens Flare",
        "description": "Unity HDRP screen-space lens flare ghosts, halo and directional streaks",
        "icon": 'OUTLINER_OB_LIGHT',
        "toggle": "use_lens_flare",
    },
    "SHADOWS_MIDTONES_HIGHLIGHTS": {
        "category": "POST_PROCESSING",
        "label": "Shadows, Midtones, Highlights",
        "description": "Luminance-range color grading trackballs",
        "icon": 'IPO_EASE_IN_OUT',
        "toggle": "use_smh",
    },
    "SHARPENING_TOOLS": {
        "category": "POST_PROCESSING",
        "label": "Sharpening Tools",
        "description": "Local Contrast Enhancement and AMD FidelityFX CAS sharpening",
        "icon": 'SHADING_WIRE',
        "toggle": "use_sharpening_tools",
    },
    "SPLIT_TONING": {
        "category": "POST_PROCESSING",
        "label": "Split Toning",
        "description": "Soft-light tinting for shadows and highlights in gamma space",
        "icon": 'NODE_COMPOSITING',
        "toggle": "use_split_toning",
    },
    "TONEMAPPING": {
        "category": "POST_PROCESSING",
        "label": "Tonemapping",
        "description": "Unity HDRP tonemapping curves and UE5 Adaptive Local Tonemapping",
        "icon": 'SEQ_HISTOGRAM',
        "toggle": "use_tonemapping",
    },
    "VIGNETTE": {
        "category": "POST_PROCESSING",
        "label": "Vignette",
        "description": "Unity HDRP procedural vignette",
        "icon": 'MESH_CIRCLE',
        "toggle": "use_vignette",
    },
    "WHITE_BALANCE": {
        "category": "POST_PROCESSING",
        "label": "White Balance",
        "description": "CAT02 LMS Temperature and Tint white balance",
        "icon": 'TEMP',
        "toggle": "use_white_balance",
    },
}

# Unity Tonemapping.cs profile defaults:
# (toe_strength, toe_length, shoulder_strength, shoulder_length, shoulder_angle, gamma)
_TM_PROFILE_DEFAULTS = {
    'NEUTRAL': (0.05, 0.10, 0.25, 5.30, 0.05, 1.00),
    'ACES': (0.55, 0.50, 0.60, 4.00, 0.18, 1.00),
    'CUSTOM': (0.00, 0.50, 0.00, 0.50, 0.00, 1.00),
    'UNITY_BUILTIN': (0.05, 0.10, 0.25, 5.30, 0.05, 1.00),
    'SOURCE_ENGINE': (0.12, 0.20, 0.42, 2.80, 0.12, 1.08),
    'DOOM_2016': (0.78, 0.45, 0.62, 4.50, 0.22, 1.00),
}

_BLOOM_BLEND_ITEMS = (
    ('ADDITIVE', "Additive", "Standard HDR additive accumulation", 0),
    ('SCREEN', "Screen", "Cinematic screen blend preventing blowout", 1),
    ('SOFT_LIGHT', "Soft Light", "Brightening-only soft light preserving contrast", 2),
    ('LIGHTEN', "Lighten", "Maximum of scene color and bloom", 3),
    ('COLOR_DODGE', "Color Dodge", "High-energy vibrant glow", 4),
)

_TM_MODE_ITEMS = (
    ('NONE', "None", "No tonemapping", 0),
    ('NEUTRAL', "Neutral", "Minimal hue/saturation shift filmic curve", 1),
    ('ACES', "ACES", "Filmic ACES RRT+ODT tonemapper", 2),
    ('CUSTOM', "Custom", "Tweakable Hable piecewise power curve", 3),
    ('UNITY_BUILTIN', "Unity Built-IN", "Unity BIRP / PPv2 Neutral response", 4),
    ('SOURCE_ENGINE', "Source Engine", "Valve Source Engine HDR response curve", 5),
    ('DOOM_2016', "DOOM 2016", "idTech 6 / Uncharted 2 filmic response", 6),
)

_TM_SHADER_ID_TO_INT = {ident: num for ident, _label, _desc, num in _TM_MODE_ITEMS}
_TM_SHADER_INT_TO_ID = {num: ident for ident, _label, _desc, num in _TM_MODE_ITEMS}

_TM_OCIO_SPECS = (
    ('OCIO_AGX', "AgX", "Blender OCIO AgX filmic view transform", "AgX", 10),
    ('OCIO_ACES_1_3', "ACES 1.3", "OCIO ACES 1.3 filmic view transform", "ACES 1.3", 11),
    ('OCIO_ACES_2_0', "ACES 2.0", "OCIO ACES 2.0 filmic view transform", "ACES 2.0", 12),
    ('OCIO_KHRONOS_PBR_NEUTRAL', "Khronos PBR Neutral", "Khronos PBR Neutral tone mapper", "Khronos PBR Neutral", 13),
    ('OCIO_FILMIC', "Filmic", "Blender OCIO Filmic view transform", "Filmic", 14),
    ('OCIO_FILMIC_LOG', "Filmic Log", "Blender OCIO Filmic Log encoding", "Filmic Log", 15),
    ('OCIO_FALSE_COLOR', "False Color", "Exposure heat-map view transform", "False Color", 16),
    ('OCIO_RAW', "Raw", "Unprocessed linear data without color transform", "Raw", 17),
)
_TM_OCIO_NAME_TO_INT = {ocio_name: num for _ident, _label, _desc, ocio_name, num in _TM_OCIO_SPECS}
_TM_OCIO_INT_TO_NAME = {num: ocio_name for _ident, _label, _desc, ocio_name, num in _TM_OCIO_SPECS}

_TM_UNIFIED_MODE_ITEMS = (
    ('NONE', "None", "No tonemapping (Standard sRGB)", 0),
    ("", "OCIO", ""),
    *((ident, label, desc, num) for ident, label, desc, _ocio, num in _TM_OCIO_SPECS),
    ("", "Custom Curves", ""),
    ('NEUTRAL', "Neutral", "Minimal hue/saturation shift filmic curve", 1),
    ('ACES', "ACES (Unity)", "Unity HDRP ACES RRT+ODT tonemapper", 2),
    ('CUSTOM', "Custom", "Tweakable Hable piecewise power curve", 3),
    ('UNITY_BUILTIN', "Unity Built-IN", "Unity BIRP / PPv2 Neutral response", 4),
    ('SOURCE_ENGINE', "Source Engine", "Valve Source Engine HDR response curve", 5),
    ('DOOM_2016', "DOOM 2016", "idTech 6 / Uncharted 2 filmic response", 6),
)


def _tag_redraw_context(context):
    if context is None:
        return
    wm = getattr(context, "window_manager", None)
    if wm is not None:
        for win in wm.windows:
            screen = win.screen
            if screen is not None:
                for area in screen.areas:
                    if area.type in {'PROPERTIES', 'VIEW_3D'}:
                        area.tag_redraw()
    else:
        area = getattr(context, "area", None)
        if area is not None:
            area.tag_redraw()


_FG_TIMER_REGISTERED = False


def _fg_realtime_timer():
    global _FG_TIMER_REGISTERED
    if bpy.app.background:
        _FG_TIMER_REGISTERED = False
        return None
    wm = getattr(bpy.context, "window_manager", None)
    if wm is None:
        _FG_TIMER_REGISTERED = False
        return None
    any_active = False
    min_fps = 24.0
    for win in wm.windows:
        scene = win.scene
        pp = getattr(scene, "post_processing", None) if scene is not None else None
        if (
            pp is not None
            and getattr(pp, "use_film_grain", False)
            and getattr(pp, "fg_intensity", 0.0) > 1e-4
            and getattr(pp, "fg_animate", True)
            and getattr(pp, "fg_ignore_timeline", True)
        ):
            screen = win.screen
            if screen is None:
                continue
            for area in screen.areas:
                if area.type == 'VIEW_3D':
                    for space in area.spaces:
                        if space.type == 'VIEW_3D' and space.shading.type in {'MATERIAL', 'RENDERED'}:
                            area.tag_redraw()
                            any_active = True
                            break
            fps = float(scene.render.fps) / max(float(scene.render.fps_base), 1e-3)
            min_fps = max(1.0, min(120.0, fps))
    if not any_active:
        _FG_TIMER_REGISTERED = False
        return None
    return 1.0 / min_fps


def _ensure_fg_timer(context):
    global _FG_TIMER_REGISTERED
    if bpy.app.background or _FG_TIMER_REGISTERED:
        return
    scene = getattr(context, "scene", None) if context is not None else None
    pp = getattr(scene, "post_processing", None) if scene is not None else None
    if (
        pp is not None
        and getattr(pp, "use_film_grain", False)
        and getattr(pp, "fg_intensity", 0.0) > 1e-4
        and getattr(pp, "fg_animate", True)
        and getattr(pp, "fg_ignore_timeline", True)
    ):
        _FG_TIMER_REGISTERED = True
        bpy.app.timers.register(_fg_realtime_timer, first_interval=1.0 / 24.0, persistent=True)


_PROFILE_SYNCING = False


def _pp_prop_names(pp_group):
    names = []
    for prop in pp_group.bl_rna.properties:
        ident = prop.identifier
        if ident in ("rna_type", "name"):
            continue
        names.append(ident)
    return names


_RT_DEBUG_PROPS = (
    "rtao_debug",
    "ssao_debug",
    "ssbn_debug",
    "rtgi_debug",
    "rtr_debug",
    "ssr_debug",
    "rtdi_debug",
)
_RT_DEBUG_UPDATING = False


def _copy_pp_group(src, dst):
    for ident in _pp_prop_names(src):
        if ident in _RT_DEBUG_PROPS or ident == "tm_unified_mode" or not hasattr(dst, ident):
            continue
        try:
            prop = src.bl_rna.properties[ident]
            val = getattr(src, ident)
            if prop.type == 'FLOAT' and prop.is_array:
                setattr(dst, ident, tuple(float(x) for x in val))
            elif prop.type == 'INT' and prop.is_array:
                setattr(dst, ident, tuple(int(x) for x in val))
            else:
                setattr(dst, ident, val)
        except Exception:
            pass


def _serialize_ext_state(scene):
    import json
    ext = {}
    # EDGE_FUSION
    e = scene.eevee
    ef = {}
    for attr in dir(e):
        if attr == "use_edge_fusion" or attr.startswith("edge_fusion_"):
            try:
                v = getattr(e, attr)
                if isinstance(v, (bool, int, float, str)):
                    ef[attr] = v
                elif hasattr(v, "__len__"):
                    ef[attr] = [float(x) for x in v]
            except Exception:
                pass
    ext["edge_fusion"] = ef

    # EEVEE_SSRT
    ssrt = {}
    for attr in ("use_raytracing", "use_fast_gi"):
        if hasattr(e, attr):
            ssrt[attr] = bool(getattr(e, attr))
    for attr in (
        "ray_tracing_method",
        "fast_gi_method",
        "fast_gi_resolution",
        "fast_gi_ray_count",
        "fast_gi_step_count",
        "fast_gi_quality",
        "fast_gi_distance",
        "fast_gi_thickness_near",
        "fast_gi_bias",
    ):
        if hasattr(e, attr):
            try:
                v = getattr(e, attr)
                if isinstance(v, (bool, int, float, str)):
                    ssrt[attr] = v
            except Exception:
                pass
    if hasattr(e, "ray_tracing_options"):
        rto = e.ray_tracing_options
        rto_d = {}
        for prop in rto.bl_rna.properties:
            if prop.identifier in ("rna_type", "name") or prop.is_readonly:
                continue
            try:
                v = getattr(rto, prop.identifier)
                if isinstance(v, (bool, int, float, str)):
                    rto_d[prop.identifier] = v
            except Exception:
                pass
        ssrt["ray_tracing_options"] = rto_d
    ext["eevee_ssrt"] = ssrt

    # MOTION_BLUR
    mb = {}
    r = scene.render
    for attr in dir(r):
        if attr == "use_motion_blur" or attr.startswith("motion_blur_"):
            try:
                v = getattr(r, attr)
                if isinstance(v, (bool, int, float, str)):
                    mb[f"r.{attr}"] = v
            except Exception:
                pass
    for attr in dir(e):
        if attr.startswith("motion_blur_"):
            try:
                v = getattr(e, attr)
                if isinstance(v, (bool, int, float, str)):
                    mb[f"e.{attr}"] = v
            except Exception:
                pass
    ext["motion_blur"] = mb

    # COLOR_CURVES & TONEMAPPING Display
    vs = scene.view_settings
    curves_data = {"use_curve_mapping": bool(vs.use_curve_mapping), "curves": []}
    if vs.curve_mapping is not None:
        cm = vs.curve_mapping
        for ci in range(min(4, len(cm.curves))):
            pts = [[float(p.location[0]), float(p.location[1]), str(p.handle_type)]
                   for p in cm.curves[ci].points]
            curves_data["curves"].append(pts)
    ext["color_curves"] = curves_data
    ext["display"] = {
        "view_transform": str(vs.view_transform),
        "look": str(vs.look),
    }
    return json.dumps(ext)


def _apply_ext_state(scene, raw_json):
    import json
    if not raw_json:
        return
    try:
        ext = json.loads(raw_json)
    except Exception:
        return

    e = scene.eevee
    for attr, val in ext.get("edge_fusion", {}).items():
        if hasattr(e, attr):
            try:
                setattr(e, attr, tuple(val) if isinstance(val, list) else val)
            except Exception:
                pass

    ssrt = ext.get("eevee_ssrt", {})
    for attr in ("use_raytracing", "use_fast_gi"):
        if attr in ssrt and hasattr(e, attr):
            try:
                setattr(e, attr, bool(ssrt[attr]))
            except Exception:
                pass
    for attr in (
        "ray_tracing_method",
        "fast_gi_method",
        "fast_gi_resolution",
        "fast_gi_ray_count",
        "fast_gi_step_count",
        "fast_gi_quality",
        "fast_gi_distance",
        "fast_gi_thickness_near",
        "fast_gi_bias",
    ):
        if attr in ssrt and hasattr(e, attr):
            try:
                setattr(e, attr, ssrt[attr])
            except Exception:
                pass
    if "ray_tracing_options" in ssrt and hasattr(e, "ray_tracing_options"):
        rto = e.ray_tracing_options
        for attr, val in ssrt["ray_tracing_options"].items():
            if hasattr(rto, attr):
                try:
                    setattr(rto, attr, val)
                except Exception:
                    pass

    r = scene.render
    for key, val in ext.get("motion_blur", {}).items():
        if key.startswith("r."):
            attr = key[2:]
            if hasattr(r, attr):
                try:
                    setattr(r, attr, val)
                except Exception:
                    pass
        elif key.startswith("e."):
            attr = key[2:]
            if hasattr(e, attr):
                try:
                    setattr(e, attr, val)
                except Exception:
                    pass

    vs = scene.view_settings
    cc = ext.get("color_curves", {})
    if "use_curve_mapping" in cc:
        vs.use_curve_mapping = bool(cc["use_curve_mapping"])
    saved_curves = cc.get("curves", [])
    if saved_curves and vs.curve_mapping is not None:
        cm = vs.curve_mapping
        for ci, pts in enumerate(saved_curves):
            if ci >= len(cm.curves) or len(pts) < 2:
                continue
            curve = cm.curves[ci]
            while len(curve.points) > 2:
                curve.points.remove(curve.points[-1])
            while len(curve.points) < len(pts):
                curve.points.new(0.5, 0.5)
            for pi, pdata in enumerate(pts):
                curve.points[pi].location = (float(pdata[0]), float(pdata[1]))
                if len(pdata) >= 3:
                    try:
                        curve.points[pi].handle_type = str(pdata[2])
                    except Exception:
                        pass
        cm.update()

    disp = ext.get("display", {})
    if "view_transform" in disp:
        try:
            vs.view_transform = disp["view_transform"]
        except Exception:
            pass
    if "look" in disp:
        try:
            vs.look = disp["look"]
        except Exception:
            pass
    # Anti-double-tonemapping guard: shader curve always pairs with OCIO Standard.
    pp = getattr(scene, "post_processing", None)
    if pp is not None and pp.use_tonemapping and pp.tm_mode != 'NONE':
        try:
            if vs.view_transform != 'Standard':
                vs.view_transform = 'Standard'
            if vs.look != 'None':
                vs.look = 'None'
        except Exception:
            pass


def sync_scene_to_profile(scene, profile):
    """Copy scene's Post-Processing stack into profile (never touches scene.world)."""
    global _PROFILE_SYNCING
    if _PROFILE_SYNCING or scene is None or profile is None:
        return
    _PROFILE_SYNCING = True
    try:
        _copy_pp_group(scene.post_processing, profile.post_processing)
        profile["_post_processing_overrides"] = str(scene.get("_post_processing_overrides", ""))
        profile["_du_ext_state"] = _serialize_ext_state(scene)
    finally:
        _PROFILE_SYNCING = False


def apply_profile_to_scene(profile, scene):
    """Apply Post-Processing profile onto scene (never touches scene.world!)."""
    global _PROFILE_SYNCING
    if _PROFILE_SYNCING or scene is None or profile is None:
        return
    _PROFILE_SYNCING = True
    try:
        _copy_pp_group(profile.post_processing, scene.post_processing)
        if "_post_processing_overrides" in profile:
            scene["_post_processing_overrides"] = str(profile["_post_processing_overrides"])
        if "_du_ext_state" in profile:
            _apply_ext_state(scene, str(profile["_du_ext_state"]))
    finally:
        _PROFILE_SYNCING = False


def _on_scene_profile_changed(scene, context):
    global _PROFILE_SYNCING
    if _PROFILE_SYNCING:
        return
    prof = getattr(scene, "post_processing_profile", None)
    if prof is not None:
        apply_profile_to_scene(prof, scene)
        _PROFILE_SYNCING = True
        try:
            scene.post_processing_profile = None
        finally:
            _PROFILE_SYNCING = False
    _tag_redraw_context(context)
    _ensure_fg_timer(context)


def _generate_profile_preview(profile):
    """Generate a 128x128 stylized color-graded card preview for Asset Browser."""
    import numpy as np
    prev = profile.preview_ensure()
    if prev is None:
        return
    w = h = 128
    prev.image_size = (w, h)
    pp = profile.post_processing
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
    u = xx / float(w - 1)
    v = yy / float(h - 1)

    # Dark card base with sleek horizontal color strip graded by profile settings
    rgb = np.full((h, w, 3), 0.11, dtype=np.float32)
    in_strip = (v > 0.22) & (v < 0.78) & (u > 0.08) & (u < 0.92)
    grad = np.clip((u - 0.08) / 0.84, 0.0, 1.0)
    # Warm-to-cool stylized spectrum
    bar = np.stack([
        0.15 + 0.85 * grad,
        0.20 + 0.65 * (1.0 - np.abs(grad - 0.5) * 2.0),
        0.90 - 0.75 * grad,
    ], axis=-1)

    if getattr(pp, "use_color_adjustments", False):
        exp_mul = 2.0 ** float(getattr(pp, "ca_post_exposure", 0.0))
        bar *= exp_mul
        con = 1.0 + float(getattr(pp, "ca_contrast", 0.0)) / 100.0
        bar = np.clip((bar - 0.5) * con + 0.5, 0.0, 1.0)
    if getattr(pp, "use_split_toning", False):
        sh = np.array(getattr(pp, "st_shadows", (0.5, 0.5, 0.5)), dtype=np.float32)
        hi = np.array(getattr(pp, "st_highlights", (0.5, 0.5, 0.5)), dtype=np.float32)
        t = np.clip(grad[..., None], 0.0, 1.0)
        bar = np.clip(bar * (0.5 + (sh * (1.0 - t) + hi * t)), 0.0, 1.0)
    if getattr(pp, "use_bloom", False):
        bloom_glow = float(getattr(pp, "bloom_intensity", 0.0)) * 0.25
        bar = np.clip(bar + bloom_glow * np.exp(-((v - 0.5) / 0.18) ** 2)[..., None], 0.0, 1.0)
    if getattr(pp, "use_vignette", False):
        d = np.sqrt((u - 0.5) ** 2 + (v - 0.5) ** 2) * 1.414
        vi = float(getattr(pp, "vig_intensity", 0.0))
        bar *= np.clip(1.0 - vi * (d ** 2), 0.1, 1.0)[..., None]

    rgb[in_strip] = np.clip(bar[in_strip], 0.0, 1.0)
    # Subtle border
    border = (u < 0.02) | (u > 0.98) | (v < 0.02) | (v > 0.98)
    rgb[border] = 0.24
    rgba = np.ones((h, w, 4), dtype=np.float32)
    rgba[:, :, :3] = rgb
    prev.image_pixels_float.foreach_set(rgba.ravel())


class DuPostProcessProfile(bpy.types.NodeTree):
    bl_idname = "DuPostProcessProfile"
    bl_label = "Post-Processing Profile"
    bl_icon = 'SHADERFX'

    @classmethod
    def poll(cls, _context):
        return False


def _on_pp_prop_update(_self, context):
    owner = getattr(_self, "id_data", None)
    if isinstance(owner, bpy.types.Object):
        owner.update_tag()
    if not _PROFILE_SYNCING and context is not None and getattr(context, "scene", None) is not None:
        prof = getattr(context.scene, "post_processing_profile", None)
        if prof is not None and _self == context.scene.post_processing:
            sync_scene_to_profile(context.scene, prof)
    _tag_redraw_context(context)
    _ensure_fg_timer(context)


def _restore_all_vg_meshes_and_refresh(context):
    scene = getattr(context, "scene", None) if context is not None else None
    try:
        if hasattr(bpy.ops.mesh, "vg_restore_all"):
            bpy.ops.mesh.vg_restore_all()
    except Exception:
        pass
    if scene is not None:
        scene.update_tag()
        for ob in scene.objects:
            if ob.type == 'MESH':
                ob.update_tag(refresh={'DATA'})
    wm = getattr(context, "window_manager", None) if context is not None else None
    if wm is not None:
        for win in wm.windows:
            scr = getattr(win, "screen", None)
            if scr is None:
                continue
            for area in scr.areas:
                if area.type in {'VIEW_3D', 'OUTLINER', 'PROPERTIES'}:
                    area.tag_redraw()


def _on_vg_toggle_update(self, context):
    if not getattr(self, "use_virtual_geometry", False):
        _restore_all_vg_meshes_and_refresh(context)
    else:
        scene = getattr(context, "scene", None) if context is not None else None
        if scene is not None:
            scene.update_tag()
        wm = getattr(context, "window_manager", None) if context is not None else None
        if wm is not None:
            for win in wm.windows:
                scr = getattr(win, "screen", None)
                if scr is not None:
                    for area in scr.areas:
                        if area.type in {'VIEW_3D', 'OUTLINER', 'PROPERTIES'}:
                            area.tag_redraw()
    _on_pp_prop_update(self, context)


def _on_lighting_pp_prop_update(_self, context):
    owner = getattr(_self, "id_data", None)
    if isinstance(owner, bpy.types.Object):
        owner.update_tag()
    if context is not None and getattr(context, "scene", None) is not None:
        context.scene.update_tag()
    _on_pp_prop_update(_self, context)


def _make_rt_debug_update(active_attr):
    def _cb(self, context):
        global _RT_DEBUG_UPDATING
        if not _RT_DEBUG_UPDATING and getattr(self, active_attr, 'OFF') != 'OFF':
            _RT_DEBUG_UPDATING = True
            try:
                for other in _RT_DEBUG_PROPS:
                    if other != active_attr and getattr(self, other, 'OFF') != 'OFF':
                        setattr(self, other, 'OFF')
            finally:
                _RT_DEBUG_UPDATING = False
        if context is not None and getattr(context, "scene", None) is not None:
            context.scene.update_tag()
        _tag_redraw_context(context)
    return _cb


_on_rtao_debug_update = _make_rt_debug_update("rtao_debug")
_on_ssao_debug_update = _make_rt_debug_update("ssao_debug")
_on_ssbn_debug_update = _make_rt_debug_update("ssbn_debug")
_on_ssr_debug_update = _make_rt_debug_update("ssr_debug")
_on_rtgi_debug_update = _make_rt_debug_update("rtgi_debug")
_on_rtr_debug_update = _make_rt_debug_update("rtr_debug")
_on_rtdi_debug_update = _make_rt_debug_update("rtdi_debug")


def _tm_owner_scene(pp):
    owner = getattr(pp, "id_data", None)
    return owner if isinstance(owner, bpy.types.Scene) else None


def _tm_set_ocio_view(scene, view_name, look_name='None'):
    if scene is None:
        return
    vs = scene.view_settings
    if view_name and vs.view_transform != view_name:
        try:
            vs.view_transform = view_name
        except (TypeError, ValueError):
            if view_name != 'Standard' and vs.view_transform != 'Standard':
                try:
                    vs.view_transform = 'Standard'
                except Exception:
                    pass
    if look_name is not None and vs.look != look_name:
        try:
            vs.look = look_name
        except (TypeError, ValueError):
            if look_name != 'None' and vs.look != 'None':
                try:
                    vs.look = 'None'
                except Exception:
                    pass


def _on_tm_mode_update(self, context):
    global _TM_UPDATING
    if not _TM_UPDATING:
        _TM_UPDATING = True
        try:
            if self.tm_mode in _TM_PROFILE_DEFAULTS:
                toe_s, toe_l, sho_s, sho_l, sho_a, gam = _TM_PROFILE_DEFAULTS[self.tm_mode]
                self.tm_toe_strength = toe_s
                self.tm_toe_length = toe_l
                self.tm_shoulder_strength = sho_s
                self.tm_shoulder_length = sho_l
                self.tm_shoulder_angle = sho_a
                self.tm_gamma = gam
            if self.tm_mode != 'NONE':
                scene = _tm_owner_scene(self)
                if scene is not None:
                    _tm_set_ocio_view(scene, 'Standard', 'None')
        finally:
            _TM_UPDATING = False
    _on_pp_prop_update(self, context)


def _on_use_tonemapping_update(self, context):
    global _TM_UPDATING
    scene = _tm_owner_scene(self)
    if not _TM_UPDATING and scene is not None:
        _TM_UPDATING = True
        try:
            vs = scene.view_settings
            if not self.use_tonemapping:
                cur_vt = str(vs.view_transform)
                if cur_vt != 'Standard':
                    self.tm_saved_view_transform = cur_vt
                    self.tm_saved_look = str(vs.look)
                    _tm_set_ocio_view(scene, 'Standard', 'None')
            else:
                if self.tm_mode != 'NONE':
                    _tm_set_ocio_view(scene, 'Standard', 'None')
                elif self.tm_saved_view_transform and str(vs.view_transform) == 'Standard':
                    _tm_set_ocio_view(scene, self.tm_saved_view_transform, self.tm_saved_look or 'None')
        finally:
            _TM_UPDATING = False
    _on_pp_prop_update(self, context)


def _tm_unified_mode_get(self):
    if self.tm_mode != 'NONE':
        return _TM_SHADER_ID_TO_INT.get(self.tm_mode, 0)
    scene = _tm_owner_scene(self)
    if scene is not None:
        vt = str(scene.view_settings.view_transform)
        if not self.use_tonemapping and vt == 'Standard' and self.tm_saved_view_transform:
            vt = self.tm_saved_view_transform
        if vt in _TM_OCIO_NAME_TO_INT:
            return _TM_OCIO_NAME_TO_INT[vt]
    elif self.tm_saved_view_transform in _TM_OCIO_NAME_TO_INT:
        return _TM_OCIO_NAME_TO_INT[self.tm_saved_view_transform]
    return 0


def _tm_unified_mode_set(self, value):
    global _TM_UPDATING
    scene = _tm_owner_scene(self)
    _TM_UPDATING = True
    try:
        if value in _TM_OCIO_INT_TO_NAME:
            ocio_name = _TM_OCIO_INT_TO_NAME[value]
            self.tm_mode = 'NONE'
            self.tm_saved_view_transform = ocio_name
            if scene is not None and self.use_tonemapping:
                _tm_set_ocio_view(scene, ocio_name, None)
        elif value in _TM_SHADER_INT_TO_ID and value != 0:
            shader_id = _TM_SHADER_INT_TO_ID[value]
            self.tm_mode = shader_id
            self.tm_saved_view_transform = ""
            self.tm_saved_look = ""
            if shader_id in _TM_PROFILE_DEFAULTS:
                toe_s, toe_l, sho_s, sho_l, sho_a, gam = _TM_PROFILE_DEFAULTS[shader_id]
                self.tm_toe_strength = toe_s
                self.tm_toe_length = toe_l
                self.tm_shoulder_strength = sho_s
                self.tm_shoulder_length = sho_l
                self.tm_shoulder_angle = sho_a
                self.tm_gamma = gam
            if scene is not None:
                _tm_set_ocio_view(scene, 'Standard', 'None')
        else:
            self.tm_mode = 'NONE'
            self.tm_saved_view_transform = ""
            self.tm_saved_look = ""
            if scene is not None:
                _tm_set_ocio_view(scene, 'Standard', 'None')
    finally:
        _TM_UPDATING = False
    if scene is not None:
        if not _PROFILE_SYNCING:
            prof = getattr(scene, "post_processing_profile", None)
            if prof is not None and self == scene.post_processing:
                sync_scene_to_profile(scene, prof)
        scene.update_tag()
    _tag_redraw_context(bpy.context)


def _is_cycles_actually_active(context):
    """Return True only when Cycles is genuinely active (not Material Preview / EEVEE)."""
    if context.scene.render.engine != 'CYCLES':
        return False
    screen = getattr(context, "screen", None)
    if screen is not None:
        has_rendered = False
        has_material = False
        for area in screen.areas:
            if area.type == 'VIEW_3D':
                for space in area.spaces:
                    if space.type == 'VIEW_3D':
                        st = space.shading.type
                        if st == 'RENDERED':
                            has_rendered = True
                        elif st == 'MATERIAL':
                            has_material = True
        if has_material and not has_rendered:
            return False
    return True


def _is_override_active(scene, override_id):
    if scene is None:
        return False
    raw = scene.get(_OVERRIDES_PROP, "")
    if raw and override_id in str(raw).split(","):
        return True
    if override_id == "EDGE_FUSION":
        return bool(scene.eevee.use_edge_fusion)
    if override_id == "EEVEE_SSRT":
        return bool(scene.eevee.use_raytracing)
    if override_id == "MOTION_BLUR":
        return bool(scene.render.use_motion_blur)
    if override_id == "COLOR_CURVES":
        return bool(scene.view_settings.use_curve_mapping)
    spec = VOLUME_OVERRIDE_SPECS.get(override_id)
    if spec is not None:
        toggle = spec.get("toggle")
        if toggle:
            pp = getattr(scene, "post_processing", None)
            if pp is not None:
                return bool(getattr(pp, toggle, False))
    return False


def _get_active_overrides(scene):
    raw = scene.get(_OVERRIDES_PROP, "")
    items = [tok for tok in str(raw).split(",") if tok in VOLUME_OVERRIDE_SPECS]
    if scene.eevee.use_edge_fusion and "EDGE_FUSION" not in items:
        items.append("EDGE_FUSION")
    if scene.eevee.use_raytracing and "EEVEE_SSRT" not in items:
        items.append("EEVEE_SSRT")
    if scene.render.use_motion_blur and "MOTION_BLUR" not in items:
        items.append("MOTION_BLUR")
    if scene.view_settings.use_curve_mapping and "COLOR_CURVES" not in items:
        items.append("COLOR_CURVES")
    pp = getattr(scene, "post_processing", None)
    if pp is not None:
        for oid, spec in VOLUME_OVERRIDE_SPECS.items():
            toggle = spec.get("toggle")
            if toggle and getattr(pp, toggle, False) and oid not in items:
                items.append(oid)
    return items


def _set_active_overrides(scene, items):
    unique = []
    for tok in items:
        if tok in VOLUME_OVERRIDE_SPECS and tok not in unique:
            unique.append(tok)
    if unique:
        scene[_OVERRIDES_PROP] = ",".join(unique)
    elif _OVERRIDES_PROP in scene:
        del scene[_OVERRIDES_PROP]


def _reset_override_props(scene, override_id):
    spec = VOLUME_OVERRIDE_SPECS.get(override_id)
    if spec is not None and spec.get("_is_custom_pass"):
        pp = scene.post_processing
        for prop_name, default_val in spec.get("_cp_defaults", {}).items():
            if hasattr(pp, prop_name):
                setattr(pp, prop_name, default_val)
        return

    if override_id == "EDGE_FUSION":
        e = scene.eevee
        e.edge_fusion_intensity = 0.85
        e.edge_fusion_world_radius = 0.25
        e.edge_fusion_max_distance = 60.0
        e.edge_fusion_max_screen_radius = 24
        e.edge_fusion_samples = 8
        e.edge_fusion_binary_steps = 3
        e.use_edge_fusion_jitter = True
        e.edge_fusion_noise_intensity = 0.35
        e.edge_fusion_noise_scale = 2.5
        e.edge_fusion_shadow_protection = 0.85
        e.edge_fusion_contact_crevice = 0.0
        e.use_edge_fusion_intra_object = False
        e.edge_fusion_intra_normal_threshold = 0.80
        e.edge_fusion_intra_depth_threshold = 0.12
        e.edge_fusion_debug_mode = 'NONE'
        e.use_edge_fusion_compare = False
        e.edge_fusion_compare_split = 0.5
        return

    if override_id == "COLOR_CURVES":
        view = scene.view_settings
        view.use_curve_mapping = False
        cm = view.curve_mapping
        for curve in cm.curves:
            while len(curve.points) > 2:
                curve.points.remove(curve.points[1])
            curve.points[0].location = (0.0, 0.0)
            curve.points[1].location = (1.0, 1.0)
        cm.update()
        return

    if override_id == "EEVEE_SSRT":
        e = scene.eevee
        opts = e.ray_tracing_options
        e.ray_tracing_method = 'SCREEN'
        opts.resolution_scale = '2'
        opts.screen_trace_quality = 0.25
        opts.screen_trace_thickness = 0.2
        opts.use_backface_hit = False
        opts.backface_radiance_scale = 0.5
        e.use_fast_gi = True
        opts.trace_max_roughness = 0.5
        e.fast_gi_method = 'GLOBAL_ILLUMINATION'
        e.fast_gi_resolution = '2'
        e.fast_gi_ray_count = 2
        e.fast_gi_step_count = 8
        e.fast_gi_quality = 0.25
        e.fast_gi_distance = 0.0
        e.fast_gi_thickness_near = 0.25
        e.fast_gi_bias = 0.05
        opts.use_denoise = True
        opts.denoise_spatial = True
        opts.denoise_temporal = True
        opts.denoise_bilateral = True
        pp = scene.post_processing
        pp.ssrt_denoiser = 'SVGF'
        pp.ssrt_denoiser_radius = 1.0
        pp.ssrt_svgf_iterations = 4
        return

    if override_id == "SCREEN_SPACE_AMBIENT_OCCLUSION":
        pp = scene.post_processing
        pp.use_ssao = True
        pp.ssao_mode = 'GROUND_TRUTH'
        pp.ssao_intensity = 1.0
        pp.ssao_radius = 1.5
        pp.ssao_thickness = 0.35
        pp.ssao_direct_lighting_strength = 0.0
        pp.ssao_specular_occlusion = 0.5
        pp.ssao_direction_count = 4
        pp.ssao_step_count = 6
        pp.ssao_full_resolution = True
        pp.ssao_denoise = True
        pp.ssao_denoiser_radius = 0.6
        pp.ssao_svgf_iterations = 4
        pp.ssao_temporal_accumulation = True
        pp.ssao_progressive = False
        pp.ssao_max_accum_samples = 64
        pp.ssao_angle_bias = 0.10
        pp.ssao_power = 1.0
        pp.ssao_normal_bias = 0.004
        pp.ssao_debug = 'OFF'
        return

    if override_id == "SCREEN_SPACE_BENT_NORMALS":
        pp = scene.post_processing
        pp.use_ssbn = True
        pp.ssbn_mode = 'GROUND_TRUTH'
        pp.ssbn_indirect_diffuse = 1.0
        pp.ssbn_specular_probe = 0.8
        pp.ssbn_specular_occlusion = 0.75
        pp.ssbn_direct_micro_shadows = 0.25
        pp.ssbn_radius = 1.5
        pp.ssbn_thickness = 0.35
        pp.ssbn_direction_count = 4
        pp.ssbn_step_count = 6
        pp.ssbn_full_resolution = True
        pp.ssbn_denoise = True
        pp.ssbn_denoiser_radius = 0.6
        pp.ssbn_svgf_iterations = 4
        pp.ssbn_temporal_accumulation = True
        pp.ssbn_progressive = True
        pp.ssbn_max_accum_samples = 64
        pp.ssbn_angle_bias = 0.08
        pp.ssbn_power = 1.0
        pp.ssbn_normal_bias = 0.004
        pp.ssbn_debug = 'OFF'
        return

    if override_id == "SCREEN_SPACE_REFLECTIONS":
        pp = scene.post_processing
        pp.use_ssr = True
        pp.ssr_mode = 'RESTIR'
        pp.ssr_intensity = 1.0
        pp.ssr_max_roughness = 0.65
        pp.ssr_max_distance = 100.0
        pp.ssr_sample_count = 1
        pp.ssr_max_steps = 64
        pp.ssr_multi_bounce = True
        pp.ssr_reflect_sky = True
        pp.ssr_full_resolution = True
        pp.ssr_denoise = True
        pp.ssr_denoiser_radius = 0.6
        pp.ssr_svgf_iterations = 4
        pp.ssr_temporal_accumulation = True
        pp.ssr_progressive = False
        pp.ssr_max_accum_samples = 64
        pp.ssr_thickness = 0.25
        pp.ssr_edge_fade = 0.08
        pp.ssr_clamp_value = 25.0
        pp.ssr_ambient_probe_dimmer = 1.0
        pp.ssr_normal_bias = 0.005
        pp.ssr_debug = 'OFF'
        return

    if override_id == "MOTION_BLUR":
        rd = scene.render
        e = scene.eevee
        rd.motion_blur_position = 'CENTER'
        rd.motion_blur_shutter = 0.5
        e.motion_blur_depth_scale = 100.0
        e.motion_blur_max = 32
        e.motion_blur_steps = 1
        return

    if override_id == "DEPTH_OF_FIELD":
        pp = scene.post_processing
        e = scene.eevee
        pp.dof_focus_distance = 10.0
        pp.dof_fstop = 2.8
        return

    if override_id == "FILM_GRAIN":
        pp = scene.post_processing
        pp.fg_type = 'THIN1'
        pp.fg_texture = None
        pp.fg_intensity = 0.0
        pp.fg_response = 0.8
        pp.fg_scale = 1.0
        pp.fg_resolution_independent = True
        pp.fg_animate = True
        pp.fg_ignore_timeline = True
        return
        pp.dof_blades = 0
        e.bokeh_max_size = 100.0
        e.bokeh_threshold = 1.0
        e.bokeh_neighbor_max = 10.0
        e.use_bokeh_jittered = False
        e.bokeh_overblur = 5.0
        cam_obj = scene.camera
        if cam_obj and cam_obj.type == 'CAMERA':
            dof = cam_obj.data.dof
            dof.focus_object = None
            dof.focus_subtarget = ""
            dof.focus_distance = 10.0
            dof.aperture_fstop = 2.8
            dof.aperture_blades = 0
            dof.aperture_rotation = 0.0
            dof.aperture_ratio = 1.0
        return

    if override_id == "INDIRECT_LIGHTING_CONTROLLER":
        pp = scene.post_processing
        pp.ilc_indirect_diffuse_multiplier = 1.0
        pp.ilc_reflection_lighting_multiplier = 1.0
        pp.ilc_reflection_probe_intensity_multiplier = 1.0
        return

    if override_id == "PASS_DEBUG":
        pp = scene.post_processing
        pp.use_pass_debug = True
        pp.pd_mode = 'SHADING_NORMAL'
        pp.pd_exposure = 1.0
        pp.pd_depth_far = 50.0
        pp.pd_split = 0.0
        pp.pd_bypass_tonemap = True
        pp.pd_show_sky_checker = True
        return

    if override_id == "VIRTUAL_GEOMETRY":
        pp = scene.post_processing
        pp.use_virtual_geometry = True
        pp.vg_pixel_error = 1.0
        pp.vg_scope = 'AUTO_STATIC'
        pp.vg_auto_min_tris = 4000
        pp.vg_debug_view = 'OFF'
        pp.vg_hzb_occlusion = True
        pp.vg_sw_threshold_px = 32.0
        pp.vg_vram_budget_mb = 768
        pp.vg_rt_lod_tris = 8000
        pp.vg_shadow_mode = 'RT_OR_PROXY'
        pp.vg_use_workbench = True
        return

    if override_id == "RT_SETTINGS":
        pp = scene.post_processing
        pp.use_rt_settings = True
        pp.rt_ray_bias = 0.002
        pp.rt_max_distance = 200.0
        pp.rt_gi_clamp = 25.0
        pp.rt_cull_backfaces = False
        return

    if override_id == "RT_AMBIENT_OCCLUSION":
        pp = scene.post_processing
        pp.use_rtao = True
        pp.rtao_intensity = 1.0
        pp.rtao_max_length = 2.5
        pp.rtao_sample_count = 2
        pp.rtao_direct_lighting_strength = 0.0
        pp.rtao_specular_occlusion = 0.65
        pp.rtao_full_resolution = True
        pp.rtao_denoise = True
        pp.rtao_denoiser_radius = 0.6
        pp.rtao_svgf_iterations = 4
        pp.rtao_temporal_accumulation = True
        pp.rtao_progressive = True
        pp.rtao_normal_bias = 0.005
        pp.rtao_power = 1.0
        pp.rtao_debug = 'OFF'
        return

    if override_id == "RT_SHADOWS":
        pp = scene.post_processing
        pp.use_rt_shadows = True
        pp.rts_sample_count = 2
        pp.rts_source_radius_scale = 1.0
        pp.rts_affect_sun = True
        pp.rts_affect_punctual = True
        pp.rts_affect_area = True
        pp.rts_denoise = True
        pp.rts_denoiser_radius = 0.6
        pp.rts_temporal_accumulation = True
        pp.rts_progressive = True
        pp.rts_normal_bias = 0.006
        pp.rts_max_distance = 200.0
        return

    if override_id == "RT_REFLECTIONS":
        pp = scene.post_processing
        pp.use_rtr = True
        pp.rtr_mode = 'MIXED'
        pp.rtr_intensity = 1.0
        pp.rtr_max_roughness = 0.65
        pp.rtr_max_length = 100.0
        pp.rtr_sample_count = 1
        pp.rtr_bounce_count = 1
        pp.rtr_full_resolution = True
        pp.rtr_denoise = True
        pp.rtr_denoiser_radius = 0.6
        pp.rtr_svgf_iterations = 4
        pp.rtr_temporal_accumulation = True
        pp.rtr_progressive = True
        pp.rtr_shader_displacement = False
        pp.rtr_restir = True
        pp.rtr_clamp_value = 25.0
        pp.rtr_normal_bias = 0.005
        pp.rtr_ambient_probe_dimmer = 1.0
        pp.rtr_debug = 'OFF'
        return

    if override_id == "RT_DIRECT_ILLUMINATION":
        pp = scene.post_processing
        pp.use_rtdi = True
        pp.rtdi_intensity = 1.0
        pp.rtdi_sample_count = 2
        pp.rtdi_emissive_lights = True
        pp.rtdi_emissive_samples = 2
        pp.rtdi_restir = True
        pp.rtdi_source_radius_scale = 1.0
        pp.rtdi_full_resolution = True
        pp.rtdi_denoise = True
        pp.rtdi_denoiser_radius = 0.6
        pp.rtdi_svgf_iterations = 4
        pp.rtdi_temporal_accumulation = True
        pp.rtdi_progressive = True
        pp.rtdi_normal_bias = 0.004
        pp.rtdi_max_distance = 200.0
        pp.rtdi_clamp_value = 50.0
        pp.rtdi_debug = 'OFF'
        return

    if override_id == "RT_RAY_RECONSTRUCTION":
        pp = scene.post_processing
        pp.use_dlss_rr = True
        pp.dlss_rr_quality = 'DLAA'
        pp.dlss_rr_preset = 'RR2_F'
        pp.dlss_rr_bypass_denoisers = True
        pp.dlss_rr_use_hit_dist = True
        return

    if override_id == "RT_GLOBAL_ILLUMINATION":
        pp = scene.post_processing
        pp.use_rtgi = True
        pp.rtgi_mode = 'PERFORMANCE'
        pp.rtgi_intensity = 1.0
        pp.rtgi_max_length = 30.0
        pp.rtgi_sample_count = 2
        pp.rtgi_bounce_count = 1
        pp.rtgi_full_resolution = True
        pp.rtgi_denoise = True
        pp.rtgi_denoiser_radius = 0.7
        pp.rtgi_svgf_iterations = 4
        pp.rtgi_second_pass = False
        pp.rtgi_temporal_accumulation = True
        pp.rtgi_progressive = True
        pp.rtgi_restir = True
        pp.rtgi_clamp_value = 25.0
        pp.rtgi_normal_bias = 0.008
        pp.rtgi_ambient_probe_dimmer = 0.3
        pp.rtgi_debug = 'OFF'
        return

    if override_id == "EDGE_DETECTION_OUTLINE":
        pp = scene.post_processing
        pp.use_edge_detection = True
        pp.ed_intensity = 1.0
        pp.ed_blend_mode = 'OVERLAY'
        pp.ed_kernel = 'ROBERTS'
        pp.ed_exclude_skybox = False
        pp.ed_contour_thickness = 2.5
        pp.ed_depth_threshold = 0.05
        pp.ed_depth_view_angle_comp = 1.0
        pp.ed_depth_edge_strength = 1.0
        pp.ed_depth_remap = (0.0, 1.0)
        pp.ed_edge_color = (0.0, 0.0, 0.0)
        pp.ed_sky_edge_thickness = 1.0
        pp.ed_detail_thickness = 1.0
        pp.ed_normal_threshold = 0.4
        pp.ed_normal_edge_strength = 1.0
        pp.ed_normal_remap = (0.0, 1.0)
        pp.ed_detail_intensity = 1.0
        pp.ed_detail_color = (0.0, 0.0, 0.0)
        pp.ed_edge_softness = 0.0
        pp.ed_background_color = (1.0, 1.0, 1.0)
        pp.ed_background_opacity = 1.0
        pp.ed_show_decal_albedo = False
        pp.ed_decal_albedo_opacity = 1.0
        pp.ed_use_ao = False
        pp.ed_ao_opacity = 0.65
        pp.ed_ao_power = 1.2
        pp.ed_ao_radius = 0.75
        pp.ed_ao_color = (0.15, 0.15, 0.18)
        pp.ed_use_shadows = False
        pp.ed_shadow_mode = 'SOFT'
        pp.ed_shadow_opacity = 0.55
        pp.ed_shadow_threshold = 0.45
        pp.ed_shadow_softness = 0.15
        pp.ed_shadow_color = (0.22, 0.22, 0.26)
        pp.ed_use_shadow_edges = False
        pp.ed_shadow_edge_thickness = 1.5
        pp.ed_shadow_edge_threshold = 0.20
        pp.ed_shadow_edge_strength = 1.0
        pp.ed_shadow_edge_color = (0.0, 0.0, 0.0)
        pp.ed_fade_start_distance = 50.0
        pp.ed_fade_end_distance = 150.0
        pp.ed_edge_jitter = 0.0
        pp.ed_edge_noise_scale = 50.0
        pp.ed_edge_noise_cutout = 0.0
        pp.ed_scale_with_resolution = True
        pp.ed_reference_resolution = 1080.0
        return

    pp = scene.post_processing
    if override_id == "BLOOM":
        pp.bloom_threshold = 0.9
        pp.bloom_intensity = 0.0
        pp.bloom_blend_mode = 'ADDITIVE'
        pp.bloom_scatter = 0.7
        pp.bloom_tint = (1.0, 1.0, 1.0)
        pp.bloom_clamp = 65472.0
        pp.bloom_resolution_independent = True
        pp.bloom_anamorphic = 0.0
    elif override_id == "CHROMATIC_ABERRATION":
        pp.ca_mode = 'RADIAL'
        pp.ca_intensity = 0.0
        pp.ca_max_samples = 6
    elif override_id == "COLOR_ADJUSTMENTS":
        pp.ca_post_exposure = 0.0
        pp.ca_contrast = 0.0
        pp.ca_color_filter = (1.0, 1.0, 1.0)
        pp.ca_hue_shift = 0.0
        pp.ca_saturation = 0.0
    elif override_id == "LIFT_GAMMA_GAIN":
        pp.lgg_lift = (1.0, 1.0, 1.0)
        pp.lgg_lift_w = 0.0
        pp.lgg_gamma = (1.0, 1.0, 1.0)
        pp.lgg_gamma_w = 0.0
        pp.lgg_gain = (1.0, 1.0, 1.0)
        pp.lgg_gain_w = 0.0
    elif override_id == "SCREEN_SPACE_LENS_FLARE":
        pp.lf_intensity = 0.0
        pp.lf_tint = (1.0, 1.0, 1.0)
        pp.lf_bloom_mip = 1
        pp.lf_first_flare_intensity = 1.0
        pp.lf_secondary_flare_intensity = 1.0
        pp.lf_warped_flare_intensity = 1.0
        pp.lf_warped_flare_scale = (1.0, 1.0)
        pp.lf_samples = 1
        pp.lf_sample_dimmer = 0.5
        pp.lf_vignette_effect = 1.0
        pp.lf_starting_position = 1.25
        pp.lf_scale = 1.5
        pp.lf_streaks_intensity = 1.0
        pp.lf_streaks_length = 0.5
        pp.lf_streaks_orientation = 0.0
        pp.lf_streaks_threshold = 0.25
        pp.lf_chromatic_aberration = 0.5
        pp.lf_chromatic_aberration_samples = 3
    elif override_id == "SHADOWS_MIDTONES_HIGHLIGHTS":
        pp.smh_shadows = (1.0, 1.0, 1.0)
        pp.smh_shadows_w = 0.0
        pp.smh_midtones = (1.0, 1.0, 1.0)
        pp.smh_midtones_w = 0.0
        pp.smh_highlights = (1.0, 1.0, 1.0)
        pp.smh_highlights_w = 0.0
        pp.smh_shadows_start = 0.0
        pp.smh_shadows_end = 0.3
        pp.smh_highlights_start = 0.55
        pp.smh_highlights_end = 1.0
    elif override_id == "SHARPENING_TOOLS":
        pp.st_cas_intensity = 0.35
        pp.st_cas_radius = 1.0
        pp.st_resolution_independent = True
        pp.st_enable_lce = False
        pp.st_lce_strength = 0.25
        pp.st_lce_radius = 2.5
    elif override_id == "SPLIT_TONING":
        pp.st_shadows = (0.5, 0.5, 0.5)
        pp.st_highlights = (0.5, 0.5, 0.5)
        pp.st_balance = 0.0
    elif override_id == "TONEMAPPING":
        pp.tm_mode = 'NONE'
        pp.tm_saved_view_transform = ""
        pp.tm_saved_look = ""
        _tm_set_ocio_view(scene, 'Standard', 'None')
        pp.tm_use_full_aces = False
        pp.tm_toe_strength = 0.0
        pp.tm_toe_length = 0.5
        pp.tm_shoulder_strength = 0.0
        pp.tm_shoulder_length = 0.5
        pp.tm_shoulder_angle = 0.0
        pp.tm_gamma = 1.0
        pp.tm_use_adaptive_local = False
        pp.tm_local_highlight_contrast = 0.75
        pp.tm_local_shadow_contrast = 0.75
        pp.tm_local_detail_strength = 1.0
        pp.tm_local_blurred_lum_blend = 0.6
        pp.tm_local_middle_grey_bias = 0.0
        pp.tm_local_max_ev = 4.0
    elif override_id == "VIGNETTE":
        pp.vig_color = (0.0, 0.0, 0.0)
        pp.vig_center = (0.5, 0.5)
        pp.vig_intensity = 0.0
        pp.vig_smoothness = 0.2
        pp.vig_roundness = 1.0
        pp.vig_rounded = False
    elif override_id == "WHITE_BALANCE":
        pp.wb_temperature = 0.0
        pp.wb_tint = 0.0


class ScenePostProcessingSettings(PropertyGroup):
    # 1. Bloom
    use_bloom: BoolProperty(name="Bloom", default=False, update=_on_pp_prop_update)
    bloom_threshold: FloatProperty(name="Threshold", default=0.9, min=0.0, soft_max=10.0, update=_on_pp_prop_update)
    bloom_intensity: FloatProperty(name="Intensity", default=0.0, min=0.0, max=4.0, soft_max=1.0, subtype='FACTOR', update=_on_pp_prop_update)
    bloom_blend_mode: EnumProperty(name="Blend Mode", items=_BLOOM_BLEND_ITEMS, default='ADDITIVE', update=_on_pp_prop_update)
    bloom_scatter: FloatProperty(name="Scatter", default=0.7, min=0.0, max=1.0, subtype='FACTOR', update=_on_pp_prop_update)
    bloom_tint: FloatVectorProperty(name="Tint", subtype='COLOR', size=3, default=(1.0, 1.0, 1.0), min=0.0, soft_max=1.0, update=_on_pp_prop_update)
    bloom_clamp: FloatProperty(name="Clamp", default=65472.0, min=1.0, soft_max=1000.0, update=_on_pp_prop_update)
    bloom_resolution_independent: BoolProperty(name="Resolution Independent", default=True, update=_on_pp_prop_update)
    bloom_anamorphic: FloatProperty(name="Anamorphic", default=0.0, min=-1.0, max=1.0, subtype='FACTOR', update=_on_pp_prop_update)

    # 2. Chromatic Aberration
    use_chromatic_aberration: BoolProperty(name="Chromatic Aberration", default=False, update=_on_pp_prop_update)
    ca_mode: EnumProperty(
        name="Mode",
        items=[
            ('RADIAL', "Radial", "Radial lens edge dispersion"),
            ('HORIZONTAL', "Horizontal", "Horizontal-only lateral dispersion (anamorphic / edge)"),
        ],
        default='RADIAL',
        update=_on_pp_prop_update,
    )
    ca_intensity: FloatProperty(name="Intensity", default=0.0, min=0.0, max=1.0, subtype='FACTOR', update=_on_pp_prop_update)
    ca_max_samples: IntProperty(name="Max Samples", default=6, min=3, max=24, update=_on_pp_prop_update)

    # 3. Color Adjustments
    use_color_adjustments: BoolProperty(name="Color Adjustments", default=False, update=_on_pp_prop_update)
    ca_post_exposure: FloatProperty(name="Post Exposure", default=0.0, soft_min=-5.0, soft_max=5.0, update=_on_pp_prop_update)
    ca_contrast: FloatProperty(name="Contrast", default=0.0, min=-100.0, max=100.0, subtype='FACTOR', update=_on_pp_prop_update)
    ca_color_filter: FloatVectorProperty(name="Color Filter", subtype='COLOR', size=3, default=(1.0, 1.0, 1.0), min=0.0, soft_max=2.0, update=_on_pp_prop_update)
    ca_hue_shift: FloatProperty(name="Hue Shift", default=0.0, min=-180.0, max=180.0, subtype='FACTOR', update=_on_pp_prop_update)
    ca_saturation: FloatProperty(name="Saturation", default=0.0, min=-100.0, max=100.0, subtype='FACTOR', update=_on_pp_prop_update)

    # 4. Lift, Gamma, Gain
    use_lift_gamma_gain: BoolProperty(name="Lift, Gamma, Gain", default=False, update=_on_pp_prop_update)
    lgg_lift: FloatVectorProperty(name="Lift", subtype='COLOR_GAMMA', size=3, default=(1.0, 1.0, 1.0), min=0.0, max=2.0, update=_on_pp_prop_update)
    lgg_lift_w: FloatProperty(name="Lift Offset", default=0.0, min=-1.0, max=1.0, update=_on_pp_prop_update)
    lgg_gamma: FloatVectorProperty(name="Gamma", subtype='COLOR_GAMMA', size=3, default=(1.0, 1.0, 1.0), min=0.0, max=2.0, update=_on_pp_prop_update)
    lgg_gamma_w: FloatProperty(name="Gamma Offset", default=0.0, min=-1.0, max=1.0, update=_on_pp_prop_update)
    lgg_gain: FloatVectorProperty(name="Gain", subtype='COLOR_GAMMA', size=3, default=(1.0, 1.0, 1.0), min=0.0, max=2.0, update=_on_pp_prop_update)
    lgg_gain_w: FloatProperty(name="Gain Offset", default=0.0, min=-1.0, max=1.0, update=_on_pp_prop_update)

    # 5. Screen Space Lens Flare
    use_lens_flare: BoolProperty(name="Screen Space Lens Flare", default=False, update=_on_pp_prop_update)
    lf_intensity: FloatProperty(name="Intensity", default=0.0, min=0.0, soft_max=2.0, update=_on_pp_prop_update)
    lf_tint: FloatVectorProperty(name="Tint", subtype='COLOR', size=3, default=(1.0, 1.0, 1.0), min=0.0, max=1.0, update=_on_pp_prop_update)
    lf_bloom_mip: IntProperty(name="Bloom Mip", default=1, min=0, max=5, update=_on_pp_prop_update)
    lf_first_flare_intensity: FloatProperty(name="First Flare Intensity", default=1.0, min=0.0, soft_max=2.0, update=_on_pp_prop_update)
    lf_secondary_flare_intensity: FloatProperty(name="Secondary Flare Intensity", default=1.0, min=0.0, soft_max=2.0, update=_on_pp_prop_update)
    lf_warped_flare_intensity: FloatProperty(name="Warped Flare Intensity", default=1.0, min=0.0, soft_max=2.0, update=_on_pp_prop_update)
    lf_warped_flare_scale: FloatVectorProperty(name="Warped Flare Scale", size=2, default=(1.0, 1.0), min=0.1, soft_max=4.0, update=_on_pp_prop_update)
    lf_samples: IntProperty(name="Samples", default=1, min=1, max=3, update=_on_pp_prop_update)
    lf_sample_dimmer: FloatProperty(name="Sample Dimmer", default=0.5, min=0.1, max=1.0, subtype='FACTOR', update=_on_pp_prop_update)
    lf_vignette_effect: FloatProperty(name="Vignette Effect", default=1.0, min=0.0, max=1.0, subtype='FACTOR', update=_on_pp_prop_update)
    lf_starting_position: FloatProperty(name="Starting Position", default=1.25, min=1.0, max=3.0, update=_on_pp_prop_update)
    lf_scale: FloatProperty(name="Scale", default=1.5, min=1.0, max=4.0, update=_on_pp_prop_update)
    lf_streaks_intensity: FloatProperty(name="Intensity", default=1.0, min=0.0, soft_max=2.0, update=_on_pp_prop_update)
    lf_streaks_length: FloatProperty(name="Length", default=0.5, min=0.0, max=1.0, subtype='FACTOR', update=_on_pp_prop_update)
    lf_streaks_orientation: FloatProperty(name="Orientation", default=0.0, soft_min=-180.0, soft_max=180.0, update=_on_pp_prop_update)
    lf_streaks_threshold: FloatProperty(name="Threshold", default=0.25, min=0.0, max=1.0, subtype='FACTOR', update=_on_pp_prop_update)
    lf_chromatic_aberration: FloatProperty(name="Intensity", default=0.5, min=0.0, max=1.0, subtype='FACTOR', update=_on_pp_prop_update)
    lf_chromatic_aberration_samples: IntProperty(name="Sample Count", default=3, min=3, max=8, update=_on_pp_prop_update)

    # 6. Shadows, Midtones, Highlights
    use_smh: BoolProperty(name="Shadows, Midtones, Highlights", default=False, update=_on_pp_prop_update)
    smh_shadows: FloatVectorProperty(name="Shadows", subtype='COLOR_GAMMA', size=3, default=(1.0, 1.0, 1.0), min=0.0, max=2.0, update=_on_pp_prop_update)
    smh_shadows_w: FloatProperty(name="Shadows Offset", default=0.0, min=-1.0, max=1.0, update=_on_pp_prop_update)
    smh_midtones: FloatVectorProperty(name="Midtones", subtype='COLOR_GAMMA', size=3, default=(1.0, 1.0, 1.0), min=0.0, max=2.0, update=_on_pp_prop_update)
    smh_midtones_w: FloatProperty(name="Midtones Offset", default=0.0, min=-1.0, max=1.0, update=_on_pp_prop_update)
    smh_highlights: FloatVectorProperty(name="Highlights", subtype='COLOR_GAMMA', size=3, default=(1.0, 1.0, 1.0), min=0.0, max=2.0, update=_on_pp_prop_update)
    smh_highlights_w: FloatProperty(name="Highlights Offset", default=0.0, min=-1.0, max=1.0, update=_on_pp_prop_update)
    smh_shadows_start: FloatProperty(name="Start", default=0.0, min=0.0, soft_max=1.0, update=_on_pp_prop_update)
    smh_shadows_end: FloatProperty(name="End", default=0.3, min=0.0, soft_max=1.0, update=_on_pp_prop_update)
    smh_highlights_start: FloatProperty(name="Start", default=0.55, min=0.0, soft_max=2.0, update=_on_pp_prop_update)
    smh_highlights_end: FloatProperty(name="End", default=1.0, min=0.0, soft_max=2.0, update=_on_pp_prop_update)

    # 7. Sharpening Tools
    use_sharpening_tools: BoolProperty(name="Sharpening Tools", default=False, update=_on_pp_prop_update)
    st_cas_intensity: FloatProperty(name="Intensity", default=0.35, min=0.0, max=1.0, subtype='FACTOR', update=_on_pp_prop_update)
    st_cas_radius: FloatProperty(name="Radius", default=1.0, min=0.1, max=4.0, update=_on_pp_prop_update)
    st_resolution_independent: BoolProperty(name="Resolution Independent", default=True, update=_on_pp_prop_update)
    st_enable_lce: BoolProperty(name="Enable LCE", default=False, update=_on_pp_prop_update)
    st_lce_strength: FloatProperty(name="Intensity", default=0.25, min=0.0, max=2.0, subtype='FACTOR', update=_on_pp_prop_update)
    st_lce_radius: FloatProperty(name="Radius", default=2.5, min=0.5, max=8.0, update=_on_pp_prop_update)

    # 8. Split Toning
    use_split_toning: BoolProperty(name="Split Toning", default=False, update=_on_pp_prop_update)
    st_shadows: FloatVectorProperty(name="Shadows", subtype='COLOR', size=3, default=(0.5, 0.5, 0.5), min=0.0, max=1.0, update=_on_pp_prop_update)
    st_highlights: FloatVectorProperty(name="Highlights", subtype='COLOR', size=3, default=(0.5, 0.5, 0.5), min=0.0, max=1.0, update=_on_pp_prop_update)
    st_balance: FloatProperty(name="Balance", default=0.0, min=-100.0, max=100.0, subtype='FACTOR', update=_on_pp_prop_update)

    # 9. Tonemapping (+ Adaptive Local Tonemapping)
    use_tonemapping: BoolProperty(name="Tonemapping", default=False, update=_on_use_tonemapping_update)
    tm_mode: EnumProperty(name="Mode", items=_TM_MODE_ITEMS, default='NONE', update=_on_tm_mode_update)
    tm_unified_mode: EnumProperty(
        name="Mode",
        description="Unified tonemapping mode (automatically prevents double tonemapping with OCIO)",
        items=_TM_UNIFIED_MODE_ITEMS,
        get=_tm_unified_mode_get,
        set=_tm_unified_mode_set,
    )
    tm_saved_view_transform: StringProperty(name="Saved OCIO View", default="")
    tm_saved_look: StringProperty(name="Saved OCIO Look", default="")
    tm_use_full_aces: BoolProperty(name="Use Full ACES", default=False, update=_on_pp_prop_update)
    tm_toe_strength: FloatProperty(name="Toe Strength", default=0.0, min=0.0, max=1.0, subtype='FACTOR', update=_on_pp_prop_update)
    tm_toe_length: FloatProperty(name="Toe Length", default=0.5, min=0.0, max=1.0, subtype='FACTOR', update=_on_pp_prop_update)
    tm_shoulder_strength: FloatProperty(name="Shoulder Strength", default=0.0, min=0.0, max=1.0, subtype='FACTOR', update=_on_pp_prop_update)
    tm_shoulder_length: FloatProperty(name="Shoulder Length", default=0.5, min=0.0, soft_max=8.0, update=_on_pp_prop_update)
    tm_shoulder_angle: FloatProperty(name="Shoulder Angle", default=0.0, min=0.0, max=1.0, subtype='FACTOR', update=_on_pp_prop_update)
    tm_gamma: FloatProperty(name="Gamma", default=1.0, min=0.001, soft_max=3.0, update=_on_pp_prop_update)
    tm_use_adaptive_local: BoolProperty(name="Adaptive Local Tonemapping", default=False, update=_on_pp_prop_update)
    tm_local_highlight_contrast: FloatProperty(name="Highlight Contrast", default=0.75, min=0.0, max=1.0, subtype='FACTOR', update=_on_pp_prop_update)
    tm_local_shadow_contrast: FloatProperty(name="Shadow Contrast", default=0.75, min=0.0, max=1.0, subtype='FACTOR', update=_on_pp_prop_update)
    tm_local_detail_strength: FloatProperty(name="Detail Strength", default=1.0, min=0.0, max=2.0, subtype='FACTOR', update=_on_pp_prop_update)
    tm_local_blurred_lum_blend: FloatProperty(name="Blurred Lum Blend", default=0.6, min=0.0, max=1.0, subtype='FACTOR', update=_on_pp_prop_update)
    tm_local_middle_grey_bias: FloatProperty(name="Middle Grey Bias (EV)", default=0.0, min=-2.0, max=2.0, update=_on_pp_prop_update)
    tm_local_max_ev: FloatProperty(name="Max EV", default=4.0, min=0.5, max=8.0, update=_on_pp_prop_update)

    # 10. Vignette
    use_vignette: BoolProperty(name="Vignette", default=False, update=_on_pp_prop_update)
    vig_color: FloatVectorProperty(name="Color", subtype='COLOR', size=3, default=(0.0, 0.0, 0.0), min=0.0, max=1.0, update=_on_pp_prop_update)
    vig_center: FloatVectorProperty(name="Center", size=2, default=(0.5, 0.5), min=0.0, max=1.0, update=_on_pp_prop_update)
    vig_intensity: FloatProperty(name="Intensity", default=0.0, min=0.0, max=1.0, subtype='FACTOR', update=_on_pp_prop_update)
    vig_smoothness: FloatProperty(name="Smoothness", default=0.2, min=0.01, max=1.0, subtype='FACTOR', update=_on_pp_prop_update)
    vig_roundness: FloatProperty(name="Roundness", default=1.0, min=0.0, max=1.0, subtype='FACTOR', update=_on_pp_prop_update)
    vig_rounded: BoolProperty(name="Rounded", default=False, update=_on_pp_prop_update)

    # 11. White Balance
    use_white_balance: BoolProperty(name="White Balance", default=False, update=_on_pp_prop_update)
    wb_temperature: FloatProperty(name="Temperature", default=0.0, min=-100.0, max=100.0, subtype='FACTOR', update=_on_pp_prop_update)
    wb_tint: FloatProperty(name="Tint", default=0.0, min=-100.0, max=100.0, subtype='FACTOR', update=_on_pp_prop_update)

    # 12. Depth of Field (global override + free-viewport fallback when scene.camera is None)
    use_dof: BoolProperty(name="Depth of Field", default=False, update=_on_pp_prop_update)
    dof_focus_distance: FloatProperty(
        name="Focus Distance",
        default=10.0,
        min=0.01,
        soft_max=100.0,
        subtype='DISTANCE',
        unit='LENGTH',
        update=_on_pp_prop_update,
    )
    dof_fstop: FloatProperty(
        name="F-Stop",
        default=2.8,
        min=0.1,
        soft_max=32.0,
        update=_on_pp_prop_update,
    )
    dof_blades: IntProperty(
        name="Blades",
        default=0,
        min=0,
        max=16,
        update=_on_pp_prop_update,
    )

    # 13. Indirect Lighting Controller (Unity HDRP parity, EEVEE)
    use_indirect_lighting_controller: BoolProperty(
        name="Indirect Lighting Controller",
        default=False,
        update=_on_pp_prop_update,
    )
    ilc_indirect_diffuse_multiplier: FloatProperty(
        name="Indirect Diffuse Lighting Multiplier",
        description="Multiplier for indirect diffuse lighting (light probes and Fast GI)",
        default=1.0,
        min=0.0,
        soft_max=4.0,
        subtype='FACTOR',
        update=_on_pp_prop_update,
    )
    ilc_reflection_lighting_multiplier: FloatProperty(
        name="Reflection Lighting Multiplier",
        description="Multiplier for all indirect specular reflections (SSRT and probes)",
        default=1.0,
        min=0.0,
        soft_max=4.0,
        subtype='FACTOR',
        update=_on_pp_prop_update,
    )
    ilc_reflection_probe_intensity_multiplier: FloatProperty(
        name="Reflection Probe Intensity Multiplier",
        description="Multiplier for reflection probe and planar reflection intensity",
        default=1.0,
        min=0.0,
        soft_max=4.0,
        subtype='FACTOR',
        update=_on_pp_prop_update,
    )

    # Virtual Geometry (clustered DAG + VisBuffer)
    use_virtual_geometry: BoolProperty(
        name="Enable Virtual Geometry",
        description="Enable GPU-driven clustered LOD & hybrid SW/HW Visibility Buffer rendering (EEVEE Vulkan)",
        default=False,
        update=_on_vg_toggle_update,
    )
    vg_pixel_error: FloatProperty(
        name="Pixel Error",
        description="Maximum allowed geometric error in screen pixels when selecting DAG LOD clusters",
        default=1.0,
        min=0.25,
        max=8.0,
        soft_max=4.0,
        step=5,
        precision=2,
        subtype='PIXEL',
        update=_on_pp_prop_update,
    )
    vg_scope: EnumProperty(
        name="Mesh Scope",
        description="Which meshes are rendered through Virtual Geometry",
        items=(
            ('AUTO_STATIC', "Auto Static Meshes", "Automatically virtualize static opaque meshes above Min Triangles (plus manually converted meshes)", 0),
            ('MARKED_ONLY', "Marked Only", "Only meshes explicitly converted via Object Data > Virtual Geometry", 1),
        ),
        default='AUTO_STATIC',
        update=_on_pp_prop_update,
    )
    vg_auto_min_tris: IntProperty(
        name="Min Triangles",
        description="Minimum triangle count for automatic static mesh virtualization",
        default=4000,
        min=256,
        max=1000000,
        step=500,
        update=_on_pp_prop_update,
    )
    vg_debug_view: EnumProperty(
        name="Debug View",
        description="Visualize Virtual Geometry clusters, LOD levels, raster path, or overdraw",
        items=(
            ('OFF', "Off", "Normal shaded rendering", 0),
            ('CLUSTERS', "Clusters", "Distinct hash color per cluster", 1),
            ('LOD_LEVEL', "LOD Level", "Color ramp by DAG LOD depth", 2),
            ('TRIANGLES', "Triangles", "Distinct hash color per micro-triangle", 3),
            ('RASTER_SW_HW', "SW / HW Raster", "Green = Compute SW raster, Blue = HW indirect raster", 4),
            ('OVERDRAW', "Overdraw", "Heatmap of pixel VisBuffer write contention", 5),
            ('MATERIAL_PATH', "Material Path", "Cyan = Bindless Fast Path, Orange = GPUMaterial Fallback", 6),
            ('WIREFRAME', "Wireframe", "Real GPU-culled Virtual Geometry LOD triangle wireframe over shaded view", 7),
        ),
        default='OFF',
        update=_on_pp_prop_update,
    )
    vg_hzb_occlusion: BoolProperty(
        name="2-Phase HZB Occlusion",
        description="Cull occluded clusters using previous-frame HZB and re-test disoccluded clusters against current-frame HZB",
        default=True,
        update=_on_pp_prop_update,
    )
    vg_sw_threshold_px: FloatProperty(
        name="SW Raster Threshold",
        description="Screen-space cluster diameter (px) below which Compute SW rasterizer is used instead of HW indirect",
        default=32.0,
        min=4.0,
        max=128.0,
        subtype='PIXEL',
        update=_on_pp_prop_update,
    )
    vg_vram_budget_mb: IntProperty(
        name="VRAM Pool Budget (MB)",
        description="Maximum VRAM budget for the paged Virtual Geometry cluster pool",
        default=768,
        min=128,
        max=8192,
        step=64,
        update=_on_pp_prop_update,
    )
    vg_rt_lod_tris: IntProperty(
        name="RT TLAS Budget / Mesh",
        description="Target triangle budget of the RT-LOD slice fed into EEVEE RTSceneManager TLAS",
        default=8000,
        min=1000,
        max=65000,
        step=500,
        update=_on_pp_prop_update,
    )
    vg_shadow_mode: EnumProperty(
        name="Shadow Mode",
        description="How Virtual Geometry meshes cast shadows",
        items=(
            ('RT_OR_PROXY', "RT / Proxy (Recommended)", "Use RT-LOD in RT Shadows/RTDI and Proxy LOD in VSM", 0),
            ('PROXY_VSM', "Proxy VSM", "Cast VSM shadows from the lightweight proxy LOD", 1),
            ('CLUSTER_VSM', "Cluster VSM", "Cull and rasterize clusters into active VSM shadow tiles", 2),
        ),
        default='RT_OR_PROXY',
        update=_on_pp_prop_update,
    )
    vg_use_workbench: BoolProperty(
        name="Use in Workbench",
        description="Render Virtual Geometry meshes from the VisBuffer in Workbench viewport shading",
        default=True,
        update=_on_pp_prop_update,
    )

    # Edge Detection Outline (Roberts Cross / Sobel / Scharr)
    use_pass_debug: BoolProperty(
        name="Enable Pass Debug",
        default=False,
        update=_on_pp_prop_update,
    )
    pd_mode: EnumProperty(
        name="Mode",
        items=(
            ('SHADING_NORMAL', "Shading Normal (World)", "Final shading normal including Normal Maps / Decals", 0),
            ('GEOMETRY_NORMAL', "Geometry Normal (Prepass)", "Raw geometric mesh normal without texture bump/normal maps", 1),
            ('NORMAL_DETAIL', "Normal Map Detail (Delta)", "Isolated |Shading - Geometry| texture normal contribution", 2),
            ('OPAQUE_SNAPSHOT', "Opaque Snapshot Normal", "Normals preserved behind Raytraced Refraction surfaces (EEVEE)", 3),
            ('ROUGHNESS', "Roughness (GBuffer)", "Surface roughness from GBuffer closure (EEVEE)", 4),
            ('LINEAR_DEPTH', "Linear Depth", "Camera linear depth normalized to Depth Far", 5),
            ('RAW_DEPTH', "Reverse-Z Raw Depth", "Hardware Reverse-Z depth buffer [1 near .. 0 far]", 6),
            ('VELOCITY', "Motion Vectors (Velocity)", "Screen-space velocity magnitude & direction", 7),
            ('OBJECT_ID', "Object ID", "Distinct hash color per Object ID", 8),
            ('TRANSMITTANCE_ALPHA', "Transmittance Alpha", "Combined buffer alpha channel (0 opaque .. 1 sky)", 9),
            ('HDR_HEATMAP', "HDR Luminance & NaN Check", "EV luminance heatmap; highlights NaN/Inf in blinking magenta", 10),
            ('POST_FX_DIFF', "Post-Processing Diff", "Amplified |After Post-FX - Before Post-FX| pixel delta", 11),
            ('BENT_NORMAL', "Bent Normal (World)", "World-space unoccluded bent normal direction (EEVEE)", 12),
        ),
        default='SHADING_NORMAL',
        update=_on_pp_prop_update,
    )
    pd_exposure: FloatProperty(
        name="Scale / Gain",
        default=1.0,
        min=0.01,
        soft_max=20.0,
        max=100.0,
        update=_on_pp_prop_update,
    )
    pd_depth_far: FloatProperty(
        name="Depth Far",
        default=50.0,
        min=0.1,
        soft_max=500.0,
        max=10000.0,
        subtype='DISTANCE',
        update=_on_pp_prop_update,
    )
    pd_split: FloatProperty(
        name="Split Wipe",
        description="0 = full debug view; >0 = vertical split comparing rendered scene (left) vs debug pass (right)",
        default=0.0,
        min=0.0,
        max=1.0,
        subtype='FACTOR',
        update=_on_pp_prop_update,
    )
    pd_bypass_tonemap: BoolProperty(
        name="Raw Un-Graded Data",
        description="Output raw debug values after tonemapping/grading so LUTs, Vignette and Film Grain do not distort debug colors",
        default=True,
        update=_on_pp_prop_update,
    )
    pd_show_sky_checker: BoolProperty(
        name="Dim Sky Background",
        default=True,
        update=_on_pp_prop_update,
    )

    use_edge_detection: BoolProperty(
        name="Enable Edge Detection Outline",
        default=False,
        update=_on_pp_prop_update,
    )
    ed_intensity: FloatProperty(
        name="Intensity", default=1.0, min=0.0, max=1.0, subtype='FACTOR', update=_on_pp_prop_update,
    )
    ed_blend_mode: EnumProperty(
        name="Blend Mode",
        items=[
            ('OVERLAY', "Overlay", "Blend outlines over rendered scene", 0),
            ('MULTIPLY', "Multiply", "Multiply outlines over rendered scene", 1),
            ('REPLACE', "Replace", "Replace background with solid color and draw outlines", 2),
        ],
        default='OVERLAY',
        update=_on_pp_prop_update,
    )
    ed_kernel: EnumProperty(
        name="Kernel",
        items=[
            ('ROBERTS', "Roberts Cross", "Fast 4-tap Roberts Cross edge detector", 0),
            ('SOBEL', "Sobel", "Smooth 3x3 Sobel edge detector", 1),
            ('SCHARR', "Scharr", "Isotropic 3x3 Scharr edge detector", 2),
        ],
        default='ROBERTS',
        update=_on_pp_prop_update,
    )
    ed_exclude_skybox: BoolProperty(
        name="Exclude Skybox", default=False, update=_on_pp_prop_update,
    )
    ed_contour_thickness: FloatProperty(
        name="Contour Thickness", default=2.5, min=0.5, max=10.0, subtype='PIXEL', update=_on_pp_prop_update,
    )
    ed_depth_threshold: FloatProperty(
        name="Depth Threshold", default=0.05, min=0.001, max=0.2, precision=3, update=_on_pp_prop_update,
    )
    ed_depth_view_angle_comp: FloatProperty(
        name="View-Angle Comp", default=1.0, min=0.0, max=2.0, subtype='FACTOR', update=_on_pp_prop_update,
    )
    ed_depth_edge_strength: FloatProperty(
        name="Depth Strength", default=1.0, min=0.0, max=5.0, update=_on_pp_prop_update,
    )
    ed_depth_remap: FloatVectorProperty(
        name="Depth Remap",
        description="Remap silhouette edge response (min/max range slider)",
        size=2,
        min=0.0,
        max=1.0,
        default=(0.0, 1.0),
        precision=2,
        update=_on_pp_prop_update,
    )
    ed_edge_color: FloatVectorProperty(
        name="Edge Color", subtype='COLOR', size=3, min=0.0, max=1.0, default=(0.0, 0.0, 0.0), update=_on_pp_prop_update,
    )
    ed_sky_edge_thickness: FloatProperty(
        name="Sky Edge Thickness", default=1.0, min=0.0, max=5.0, subtype='PIXEL', update=_on_pp_prop_update,
    )
    ed_detail_thickness: FloatProperty(
        name="Detail Thickness", default=1.0, min=0.5, max=5.0, subtype='PIXEL', update=_on_pp_prop_update,
    )
    ed_normal_threshold: FloatProperty(
        name="Normal Threshold", default=0.4, min=0.01, max=2.0, update=_on_pp_prop_update,
    )
    ed_normal_edge_strength: FloatProperty(
        name="Normal Strength", default=1.0, min=0.0, max=5.0, update=_on_pp_prop_update,
    )
    ed_normal_remap: FloatVectorProperty(
        name="Normal Remap",
        description="Remap crease/normal edge response (min/max range slider)",
        size=2,
        min=0.0,
        max=1.0,
        default=(0.0, 1.0),
        precision=2,
        update=_on_pp_prop_update,
    )
    ed_detail_intensity: FloatProperty(
        name="Detail Intensity", default=1.0, min=0.0, max=5.0, update=_on_pp_prop_update,
    )
    ed_detail_color: FloatVectorProperty(
        name="Detail Color", subtype='COLOR', size=3, min=0.0, max=1.0, default=(0.0, 0.0, 0.0), update=_on_pp_prop_update,
    )
    ed_edge_softness: FloatProperty(
        name="Edge Softness", default=0.0, min=0.0, max=1.0, subtype='FACTOR', update=_on_pp_prop_update,
    )
    ed_background_color: FloatVectorProperty(
        name="Background Color", subtype='COLOR', size=3, min=0.0, max=1.0, default=(1.0, 1.0, 1.0), update=_on_pp_prop_update,
    )
    ed_background_opacity: FloatProperty(
        name="Background Opacity", default=1.0, min=0.0, max=1.0, subtype='FACTOR', update=_on_pp_prop_update,
    )
    ed_show_decal_albedo: BoolProperty(
        name="Show Decal Albedo",
        description="Render unlit Decal Projector albedo over Background Color in Replace mode",
        default=False,
        update=_on_pp_prop_update,
    )
    ed_decal_albedo_opacity: FloatProperty(
        name="Decal Albedo Opacity",
        default=1.0,
        min=0.0,
        max=1.0,
        subtype='FACTOR',
        update=_on_pp_prop_update,
    )
    ed_use_ao: BoolProperty(
        name="AO Shading",
        description="Shade ambient occlusion crevices over Background Color in Replace mode",
        default=False,
        update=_on_pp_prop_update,
    )
    ed_ao_opacity: FloatProperty(
        name="AO Opacity", default=0.65, min=0.0, max=1.0, subtype='FACTOR', update=_on_pp_prop_update,
    )
    ed_ao_power: FloatProperty(
        name="AO Power", default=1.2, min=0.1, max=5.0, update=_on_pp_prop_update,
    )
    ed_ao_radius: FloatProperty(
        name="AO Radius", default=0.75, min=0.05, max=10.0, subtype='DISTANCE', update=_on_pp_prop_update,
    )
    ed_ao_color: FloatVectorProperty(
        name="AO Color", subtype='COLOR', size=3, min=0.0, max=1.0, default=(0.15, 0.15, 0.18), update=_on_pp_prop_update,
    )
    ed_use_shadows: BoolProperty(
        name="Shadow Shading",
        description="Render albedo-free shadows over Background Color in Replace mode",
        default=False,
        update=_on_pp_prop_update,
    )
    ed_shadow_mode: EnumProperty(
        name="Shadow Mode",
        items=[
            ('SOFT', "Soft", "Smooth shadow gradient"),
            ('CEL_1', "Cel (1 Step)", "Single toon shadow band"),
            ('CEL_2', "Cel (2 Steps)", "Two-band cel shadow shading"),
            ('CEL_3', "Cel (3 Steps)", "Three-band stylized shadow shading"),
        ],
        default='SOFT',
        update=_on_pp_prop_update,
    )
    ed_shadow_opacity: FloatProperty(
        name="Shadow Opacity", default=0.55, min=0.0, max=1.0, subtype='FACTOR', update=_on_pp_prop_update,
    )
    ed_shadow_threshold: FloatProperty(
        name="Shadow Threshold", default=0.45, min=0.01, max=0.99, subtype='FACTOR', update=_on_pp_prop_update,
    )
    ed_shadow_softness: FloatProperty(
        name="Shadow Softness", default=0.15, min=0.0, max=1.0, subtype='FACTOR', update=_on_pp_prop_update,
    )
    ed_shadow_color: FloatVectorProperty(
        name="Shadow Color", subtype='COLOR', size=3, min=0.0, max=1.0, default=(0.22, 0.22, 0.26), update=_on_pp_prop_update,
    )
    ed_use_shadow_edges: BoolProperty(
        name="Shadow Contours",
        description="Draw outline edges along cast shadow boundaries (works in all blend modes)",
        default=False,
        update=_on_pp_prop_update,
    )
    ed_shadow_edge_thickness: FloatProperty(
        name="Thickness", default=1.5, min=0.5, max=6.0, update=_on_pp_prop_update,
    )
    ed_shadow_edge_threshold: FloatProperty(
        name="Threshold", default=0.20, min=0.01, max=1.0, subtype='FACTOR', update=_on_pp_prop_update,
    )
    ed_shadow_edge_strength: FloatProperty(
        name="Strength", default=1.0, min=0.0, max=5.0, update=_on_pp_prop_update,
    )
    ed_shadow_edge_color: FloatVectorProperty(
        name="Color", subtype='COLOR', size=3, min=0.0, max=1.0, default=(0.0, 0.0, 0.0), update=_on_pp_prop_update,
    )
    ed_fade_start_distance: FloatProperty(
        name="Fade Start", default=50.0, min=0.0, subtype='DISTANCE', update=_on_pp_prop_update,
    )
    ed_fade_end_distance: FloatProperty(
        name="Fade End", default=150.0, min=0.1, subtype='DISTANCE', update=_on_pp_prop_update,
    )
    ed_edge_jitter: FloatProperty(
        name="Edge Jitter", default=0.0, min=0.0, max=5.0, update=_on_pp_prop_update,
    )
    ed_edge_noise_scale: FloatProperty(
        name="Noise Scale", default=50.0, min=1.0, max=500.0, update=_on_pp_prop_update,
    )
    ed_edge_noise_cutout: FloatProperty(
        name="Noise Cutout", default=0.0, min=0.0, max=1.0, subtype='FACTOR', update=_on_pp_prop_update,
    )
    ed_scale_with_resolution: BoolProperty(
        name="Scale With Resolution", default=True, update=_on_pp_prop_update,
    )
    ed_reference_resolution: FloatProperty(
        name="Reference Height", default=1080.0, min=100.0, max=4320.0, subtype='PIXEL', update=_on_pp_prop_update,
    )

    # Film Grain (Unity HDRP port)
    use_film_grain: BoolProperty(
        name="Film Grain",
        default=False,
        update=_on_pp_prop_update,
    )
    fg_type: EnumProperty(
        name="Type",
        description="Specifies the type of grain to use. Select Custom to provide your own Texture",
        items=[
            ('THIN1', "Thin 1", "Thin grain preset", 0),
            ('THIN2', "Thin 2", "Thin grain preset", 1),
            ('MEDIUM1', "Medium 1", "Medium grain preset", 2),
            ('MEDIUM2', "Medium 2", "Medium grain preset", 3),
            ('MEDIUM3', "Medium 3", "Medium grain preset", 4),
            ('MEDIUM4', "Medium 4", "Medium grain preset", 5),
            ('MEDIUM5', "Medium 5", "Medium grain preset", 6),
            ('MEDIUM6', "Medium 6", "Medium grain preset", 7),
            ('LARGE01', "Large 01", "Large grain preset", 8),
            ('LARGE02', "Large 02", "Large grain preset", 9),
            ('CUSTOM', "Custom", "Use a custom tileable grayscale grain texture (neutral 0.5)", 10),
        ],
        default='THIN1',
        update=_on_pp_prop_update,
    )
    fg_texture: PointerProperty(
        name="Texture",
        description="Tileable grayscale grain texture (neutral value is 0.5 in red/grayscale channel)",
        type=bpy.types.Image,
        update=_on_pp_prop_update,
    )
    fg_intensity: FloatProperty(
        name="Intensity",
        description="Strength of the Film Grain effect",
        default=0.0,
        min=0.0,
        max=1.0,
        subtype='FACTOR',
        update=_on_pp_prop_update,
    )
    fg_response: FloatProperty(
        name="Response",
        description="Controls the noisiness response curve (higher values mean less grain in bright areas)",
        default=0.8,
        min=0.0,
        max=1.0,
        subtype='FACTOR',
        update=_on_pp_prop_update,
    )
    fg_scale: FloatProperty(
        name="Scale",
        description="Controls the scale (size) of the film grain",
        default=1.0,
        min=0.1,
        max=10.0,
        update=_on_pp_prop_update,
    )
    fg_resolution_independent: BoolProperty(
        name="Resolution Independent",
        description="Keep the physical grain size visually identical across any resolution (normalized to 1080p)",
        default=True,
        update=_on_pp_prop_update,
    )
    fg_animate: BoolProperty(
        name="Animate (Per Frame)",
        description="Animate grain pattern deterministically (safe for multi-sample TAA/rendering)",
        default=True,
        update=_on_pp_prop_update,
    )
    fg_ignore_timeline: BoolProperty(
        name="Ignore Timeline",
        description="Animate film grain continuously in real time without playing the timeline",
        default=True,
        update=_on_pp_prop_update,
    )

    # --- Ray Tracing Settings (EEVEE Vulkan VK_KHR_ray_query) ---
    use_rt_settings: BoolProperty(
        name="Ray Tracing Settings",
        default=False,
        update=_on_pp_prop_update,
    )
    rt_ray_bias: FloatProperty(
        name="Ray Bias",
        description="Global surface offset to avoid self-intersection artifacts",
        default=0.002,
        min=0.00001,
        max=0.5,
        precision=5,
        update=_on_pp_prop_update,
    )
    rt_max_distance: FloatProperty(
        name="Max Ray Distance",
        description="Global maximum hardware ray tracing distance",
        default=200.0,
        min=0.1,
        max=5000.0,
        subtype='DISTANCE',
        update=_on_pp_prop_update,
    )
    rt_gi_clamp: FloatProperty(
        name="GI Clamp Value",
        description="Maximum physical radiance allowed from off-screen RT hits",
        default=25.0,
        min=0.5,
        max=500.0,
        update=_on_pp_prop_update,
    )
    use_rtao: BoolProperty(
        name="Ray-Traced Ambient Occlusion",
        default=False,
        update=_on_pp_prop_update,
    )
    rtao_intensity: FloatProperty(
        name="Intensity",
        default=1.0,
        min=0.0,
        max=4.0,
        soft_max=1.5,
        subtype='FACTOR',
        update=_on_pp_prop_update,
    )
    rtao_max_length: FloatProperty(
        name="Max Ray Length",
        default=2.5,
        min=0.01,
        max=500.0,
        soft_max=50.0,
        subtype='DISTANCE',
        update=_on_pp_prop_update,
    )
    rtao_sample_count: IntProperty(
        name="Sample Count",
        default=2,
        min=1,
        max=32,
        soft_max=16,
        update=_on_pp_prop_update,
    )
    rtao_direct_lighting_strength: FloatProperty(
        name="Direct Lighting Strength",
        default=0.0,
        min=0.0,
        max=1.0,
        subtype='FACTOR',
        update=_on_pp_prop_update,
    )
    rtao_specular_occlusion: FloatProperty(
        name="Specular Occlusion",
        default=0.65,
        min=0.0,
        max=1.0,
        subtype='FACTOR',
        update=_on_pp_prop_update,
    )
    rtao_full_resolution: BoolProperty(
        name="Full Resolution",
        default=True,
        update=_on_pp_prop_update,
    )
    rtao_denoise: BoolProperty(
        name="Denoise",
        default=True,
        update=_on_pp_prop_update,
    )
    rtao_denoiser_radius: FloatProperty(
        name="Denoiser Radius",
        default=0.6,
        min=0.0,
        max=2.0,
        subtype='FACTOR',
        update=_on_pp_prop_update,
    )
    rtao_svgf_iterations: IntProperty(
        name="Iterations",
        description="Number of SVGF A-Trous wavelet filter passes (1-5)",
        default=4,
        min=1,
        max=5,
        update=_on_pp_prop_update,
    )
    rtao_temporal_accumulation: BoolProperty(
        name="Temporal Accumulation",
        default=True,
        update=_on_pp_prop_update,
    )
    rtao_progressive: BoolProperty(
        name="Progressive Viewport",
        default=True,
        update=_on_pp_prop_update,
    )
    rtao_normal_bias: FloatProperty(
        name="Normal Bias",
        default=0.005,
        min=0.0001,
        max=0.2,
        precision=4,
        update=_on_pp_prop_update,
    )
    rtao_power: FloatProperty(
        name="Falloff Power",
        default=1.0,
        min=0.25,
        max=4.0,
        update=_on_pp_prop_update,
    )
    rtao_debug: EnumProperty(
        name="Debug",
        description="Isolate Ray Traced Ambient Occlusion internal buffers in the viewport",
        items=(
            ('OFF', "Off", "Normal rendering", 0),
            ('OCCLUSION', "Occlusion", "Full-range ray-traced ambient occlusion", 1),
            ('MICRO', "Micro Occlusion", "Short-range contact and normal-map occlusion applied over RTGI/RTR", 2),
            ('BENT_NORMAL', "Bent Normal", "World-space unoccluded bent normal direction", 3),
        ),
        default='OFF',
        update=_on_rtao_debug_update,
    )

    # Screen Space Ambient Occlusion & EEVEE SSRT SVGF
    use_ssao: BoolProperty(
        name="Screen Space Ambient Occlusion",
        default=False,
        update=_on_lighting_pp_prop_update,
    )
    ssao_mode: EnumProperty(
        name="Mode",
        description="Screen-space ambient occlusion integration method",
        items=(
            ('GROUND_TRUTH', "Ground Truth", "Analytical cosine-weighted dual-horizon integral (GTAO)", 0),
            ('HBAO_PLUS', "Horizon Based (HBAO+)", "Tangent-biased incremental horizon occlusion (HBAO+)", 1),
            ('HEMICUBE', "Hemicube", "5-face tangent-space radiosity hemicube with differential form-factors", 2),
        ),
        default='GROUND_TRUTH',
        update=_on_lighting_pp_prop_update,
    )
    ssao_intensity: FloatProperty(
        name="Intensity",
        default=1.0,
        min=0.0,
        max=4.0,
        soft_max=2.0,
        subtype='FACTOR',
        update=_on_lighting_pp_prop_update,
    )
    ssao_radius: FloatProperty(
        name="Radius",
        default=1.5,
        min=0.02,
        max=100.0,
        soft_max=10.0,
        subtype='DISTANCE',
        update=_on_lighting_pp_prop_update,
    )
    ssao_thickness: FloatProperty(
        name="Thickness",
        description="Assumed depth thickness of screen-space occluders behind visible surfaces",
        default=0.35,
        min=0.01,
        max=50.0,
        soft_max=5.0,
        subtype='DISTANCE',
        update=_on_lighting_pp_prop_update,
    )
    ssao_direct_lighting_strength: FloatProperty(
        name="Direct Lighting Strength",
        description="Directional Bent-Normal micro-shadowing applied to direct scene lights",
        default=0.0,
        min=0.0,
        max=1.0,
        subtype='FACTOR',
        update=_on_lighting_pp_prop_update,
    )
    ssao_specular_occlusion: FloatProperty(
        name="Specular Occlusion",
        description="Bent-Normal cone-cone specular reflection occlusion strength",
        default=0.5,
        min=0.0,
        max=1.0,
        subtype='FACTOR',
        update=_on_lighting_pp_prop_update,
    )
    ssao_direction_count: IntProperty(
        name="Directions",
        description="Number of horizon slices or hemicube ray pairs traced per pixel per sample",
        default=4,
        min=1,
        max=16,
        update=_on_lighting_pp_prop_update,
    )
    ssao_step_count: IntProperty(
        name="Steps",
        description="Depth march steps per direction",
        default=6,
        min=2,
        max=24,
        update=_on_lighting_pp_prop_update,
    )
    ssao_full_resolution: BoolProperty(
        name="Full Resolution",
        default=True,
        update=_on_lighting_pp_prop_update,
    )
    ssao_denoise: BoolProperty(
        name="Denoise",
        default=True,
        update=_on_lighting_pp_prop_update,
    )
    ssao_denoiser_radius: FloatProperty(
        name="Denoiser Radius",
        default=0.6,
        min=0.0,
        max=2.0,
        subtype='FACTOR',
        update=_on_lighting_pp_prop_update,
    )
    ssao_svgf_iterations: IntProperty(
        name="Iterations",
        description="Number of SVGF A-Trous wavelet passes (1-5)",
        default=4,
        min=1,
        max=5,
        update=_on_lighting_pp_prop_update,
    )
    ssao_temporal_accumulation: BoolProperty(
        name="Temporal Accumulation",
        description="Accumulate spatiotemporal samples across frames with hit-distance disocclusion",
        default=True,
        update=_on_lighting_pp_prop_update,
    )
    ssao_progressive: BoolProperty(
        name="Progressive",
        description="Unbiased 1/(N+1) multi-frame progressive accumulation when the view is static",
        default=False,
        update=_on_lighting_pp_prop_update,
    )
    ssao_max_accum_samples: IntProperty(
        name="Max Samples",
        description="Maximum number of progressive frames accumulated on a static camera",
        default=64,
        min=8,
        max=512,
        update=_on_lighting_pp_prop_update,
    )
    ssao_angle_bias: FloatProperty(
        name="Angle Bias",
        description="Self-occlusion tangent horizon bias in radians",
        default=0.10,
        min=0.0,
        max=0.8,
        precision=3,
        update=_on_lighting_pp_prop_update,
    )
    ssao_power: FloatProperty(
        name="Falloff Power",
        default=1.0,
        min=0.25,
        max=4.0,
        update=_on_lighting_pp_prop_update,
    )
    ssao_normal_bias: FloatProperty(
        name="Normal Bias",
        default=0.004,
        min=0.0001,
        max=0.2,
        precision=4,
        update=_on_lighting_pp_prop_update,
    )
    ssao_debug: EnumProperty(
        name="Debug",
        description="Inspect Screen Space Ambient Occlusion internal buffers in the viewport",
        items=(
            ('OFF', "Off", "Normal rendering", 0),
            ('OCCLUSION', "Occlusion", "Filtered macro ambient occlusion visibility", 1),
            ('MICRO', "Micro Occlusion", "Short-range contact & horizon occlusion", 2),
            ('BENT_NORMAL', "Bent Normal", "World-space unoccluded bent normal direction", 3),
            ('RAW', "Raw", "Unfiltered single-frame screen-space AO trace", 4),
        ),
        default='OFF',
        update=_on_ssao_debug_update,
    )

    # Screen Space Bent Normals
    use_ssbn: BoolProperty(
        name="Screen Space Bent Normals",
        default=False,
        update=_on_lighting_pp_prop_update,
    )
    ssbn_mode: EnumProperty(
        name="Mode",
        description="Screen-space unoccluded hemisphere integration method for Bent Normals",
        items=(
            ('GROUND_TRUTH', "Ground Truth", "Exact Jimenez Eq. 10 closed-form cosine-weighted dual-horizon bent normal integral (GTAO)", 0),
            ('HBAO_PLUS', "Horizon Based (HBAO+)", "Tangent-relative cosine-weighted half-slice horizon bent normal integral", 1),
            ('HEMICUBE', "Hemicube", "Control-variate 5-face tangent-space radiosity hemicube bent normal estimator", 2),
        ),
        default='GROUND_TRUTH',
        update=_on_lighting_pp_prop_update,
    )
    ssbn_indirect_diffuse: FloatProperty(
        name="Indirect Diffuse Bend",
        description="Steer Volume Irradiance SH, World Sky and Subsurface indirect lookup toward the unoccluded Bent Normal",
        default=1.0,
        min=0.0,
        max=1.0,
        subtype='FACTOR',
        update=_on_lighting_pp_prop_update,
    )
    ssbn_specular_probe: FloatProperty(
        name="Specular Probe Bend",
        description="Steer rough Glossy Sphere Probes and SSR off-screen fallback toward the unoccluded Bent Normal",
        default=0.8,
        min=0.0,
        max=1.0,
        subtype='FACTOR',
        update=_on_lighting_pp_prop_update,
    )
    ssbn_specular_occlusion: FloatProperty(
        name="Cone Specular Occlusion",
        description="Jimenez spherical-cap cone-cone specular occlusion against the Bent Normal visibility cone",
        default=0.75,
        min=0.0,
        max=1.0,
        subtype='FACTOR',
        update=_on_lighting_pp_prop_update,
    )
    ssbn_direct_micro_shadows: FloatProperty(
        name="Direct Micro-Shadows",
        description="Directional contact micro-shadowing when active scene lights fall outside the Bent Normal visibility cone",
        default=0.25,
        min=0.0,
        max=1.0,
        subtype='FACTOR',
        update=_on_lighting_pp_prop_update,
    )
    ssbn_radius: FloatProperty(
        name="Radius",
        description="World-space search radius for screen-space Bent Normal horizon integration",
        default=1.5,
        min=0.02,
        max=100.0,
        soft_max=10.0,
        subtype='DISTANCE',
        update=_on_lighting_pp_prop_update,
    )
    ssbn_thickness: FloatProperty(
        name="Thickness",
        description="Assumed depth thickness of screen-space occluders behind visible surfaces",
        default=0.35,
        min=0.01,
        max=50.0,
        soft_max=5.0,
        subtype='DISTANCE',
        update=_on_lighting_pp_prop_update,
    )
    ssbn_direction_count: IntProperty(
        name="Direction Count",
        default=4,
        min=1,
        max=16,
        soft_max=12,
        update=_on_lighting_pp_prop_update,
    )
    ssbn_step_count: IntProperty(
        name="Step Count",
        default=6,
        min=2,
        max=24,
        soft_max=16,
        update=_on_lighting_pp_prop_update,
    )
    ssbn_full_resolution: BoolProperty(
        name="Full Resolution",
        default=True,
        update=_on_lighting_pp_prop_update,
    )
    ssbn_denoise: BoolProperty(
        name="Denoise",
        default=True,
        update=_on_lighting_pp_prop_update,
    )
    ssbn_denoiser_radius: FloatProperty(
        name="Denoiser Radius",
        default=0.6,
        min=0.0,
        max=2.0,
        subtype='FACTOR',
        update=_on_lighting_pp_prop_update,
    )
    ssbn_svgf_iterations: IntProperty(
        name="Iterations",
        description="Number of SVGF A-Trous wavelet filter passes for Bent Normals (1-5)",
        default=4,
        min=1,
        max=5,
        update=_on_lighting_pp_prop_update,
    )
    ssbn_temporal_accumulation: BoolProperty(
        name="Temporal Accumulation",
        default=True,
        update=_on_lighting_pp_prop_update,
    )
    ssbn_progressive: BoolProperty(
        name="Progressive Viewport",
        default=True,
        update=_on_lighting_pp_prop_update,
    )
    ssbn_max_accum_samples: IntProperty(
        name="Max Accum Samples",
        default=64,
        min=8,
        max=512,
        soft_max=256,
        update=_on_lighting_pp_prop_update,
    )
    ssbn_angle_bias: FloatProperty(
        name="Angle Bias",
        default=0.08,
        min=0.0,
        max=0.8,
        subtype='FACTOR',
        update=_on_lighting_pp_prop_update,
    )
    ssbn_power: FloatProperty(
        name="Aperture Power",
        description="Visibility cone contrast for Cone Specular Occlusion and Direct Micro-Shadows",
        default=1.0,
        min=0.25,
        max=4.0,
        update=_on_lighting_pp_prop_update,
    )
    ssbn_normal_bias: FloatProperty(
        name="Normal Bias",
        default=0.004,
        min=0.0001,
        max=0.2,
        precision=4,
        update=_on_lighting_pp_prop_update,
    )
    ssbn_debug: EnumProperty(
        name="Debug",
        description="Inspect Screen Space Bent Normals internal buffers in the viewport",
        items=(
            ('OFF', "Off", "Normal rendering", 0),
            ('BENT_NORMAL', "Bent Normal", "Filtered 16-bit world-space unoccluded bent normal direction", 1),
            ('CONE_APERTURE', "Cone Aperture", "Unoccluded visibility cone angle used for Specular Occlusion", 2),
            ('MICRO_SHADOW', "Direct Micro-Shadows", "Directional bent-normal aperture micro-shadowing across scene lights", 3),
            ('RAW', "Raw", "Unfiltered single-frame screen-space bent normal trace", 4),
        ),
        default='OFF',
        update=_on_ssbn_debug_update,
    )

    use_ssr: BoolProperty(
        name="Screen Space Reflections",
        default=False,
        update=_on_lighting_pp_prop_update,
    )
    ssr_mode: EnumProperty(
        name="Algorithm",
        description="Screen-space reflection tracing and reuse algorithm",
        items=(
            ('RESTIR', "ReSTIR Stochastic", "Min-Z Hi-Z DDA + GGX VNDF + Specular ReSTIR reservoir reuse + SVGF", 0),
            ('FROSTBITE', "Frostbite Cone-Reuse", "9-tap BRDF-weighted hit-point reuse with Karis-prefiltered mip cone", 1),
            ('PERFORMANCE', "Performance", "Fast 1-SPP Min-Z Hi-Z DDA trace with virtual temporal SVGF", 2),
        ),
        default='RESTIR',
        update=_on_lighting_pp_prop_update,
    )
    ssr_intensity: FloatProperty(
        name="Intensity",
        default=1.0,
        min=0.0,
        max=4.0,
        subtype='FACTOR',
        update=_on_lighting_pp_prop_update,
    )
    ssr_max_roughness: FloatProperty(
        name="Max Roughness",
        default=0.65,
        min=0.05,
        max=1.0,
        subtype='FACTOR',
        update=_on_lighting_pp_prop_update,
    )
    ssr_max_distance: FloatProperty(
        name="Max Ray Distance",
        default=100.0,
        min=0.5,
        max=2000.0,
        subtype='DISTANCE',
        update=_on_lighting_pp_prop_update,
    )
    ssr_sample_count: IntProperty(
        name="Sample Count",
        default=1,
        min=1,
        max=8,
        update=_on_lighting_pp_prop_update,
    )
    ssr_max_steps: IntProperty(
        name="Max Steps",
        default=64,
        min=16,
        max=128,
        update=_on_lighting_pp_prop_update,
    )
    ssr_multi_bounce: BoolProperty(
        name="Multi-Bounce",
        description="Sample previous-frame Karis-prefiltered HDR scene color for reflections-in-reflections",
        default=True,
        update=_on_lighting_pp_prop_update,
    )
    ssr_reflect_sky: BoolProperty(
        name="Reflect Sky",
        description="Analytically reflect visible PBR Sky and volumetric clouds on ray miss",
        default=True,
        update=_on_lighting_pp_prop_update,
    )
    ssr_full_resolution: BoolProperty(
        name="Full Resolution",
        default=True,
        update=_on_lighting_pp_prop_update,
    )
    ssr_denoise: BoolProperty(
        name="Denoise",
        default=True,
        update=_on_lighting_pp_prop_update,
    )
    ssr_denoiser_radius: FloatProperty(
        name="Denoiser Radius",
        default=0.6,
        min=0.0,
        max=2.0,
        subtype='FACTOR',
        update=_on_lighting_pp_prop_update,
    )
    ssr_svgf_iterations: IntProperty(
        name="Iterations",
        description="Number of SVGF A-Trous wavelet filter passes (1-5)",
        default=4,
        min=1,
        max=5,
        update=_on_lighting_pp_prop_update,
    )
    ssr_temporal_accumulation: BoolProperty(
        name="Temporal Accumulation",
        description="Dual virtual-point/surface temporal accumulation with YCoCg variance clamping",
        default=True,
        update=_on_lighting_pp_prop_update,
    )
    ssr_progressive: BoolProperty(
        name="Progressive",
        description="Unbiased 1/(N+1) multi-frame progressive accumulation when the view is static",
        default=False,
        update=_on_lighting_pp_prop_update,
    )
    ssr_max_accum_samples: IntProperty(
        name="Max Samples",
        description="Maximum number of progressive frames accumulated on a static camera",
        default=64,
        min=8,
        max=512,
        update=_on_lighting_pp_prop_update,
    )
    ssr_thickness: FloatProperty(
        name="Thickness",
        default=0.25,
        min=0.01,
        max=20.0,
        subtype='DISTANCE',
        update=_on_lighting_pp_prop_update,
    )
    ssr_edge_fade: FloatProperty(
        name="Edge Fade",
        default=0.08,
        min=0.01,
        max=0.45,
        subtype='FACTOR',
        update=_on_lighting_pp_prop_update,
    )
    ssr_clamp_value: FloatProperty(
        name="Clamp Value",
        default=25.0,
        min=0.5,
        max=500.0,
        update=_on_lighting_pp_prop_update,
    )
    ssr_ambient_probe_dimmer: FloatProperty(
        name="Ambient Probe Dimmer",
        default=1.0,
        min=0.0,
        max=2.0,
        subtype='FACTOR',
        update=_on_lighting_pp_prop_update,
    )
    ssr_normal_bias: FloatProperty(
        name="Normal Bias",
        default=0.005,
        min=0.0001,
        max=0.2,
        precision=4,
        update=_on_lighting_pp_prop_update,
    )
    ssr_debug: EnumProperty(
        name="Debug",
        description="Inspect Screen Space Reflections internal buffers in the viewport",
        items=(
            ('OFF', "Off", "Normal rendering", 0),
            ('REFLECTIONS', "Reflections", "Resolved reflection radiance", 1),
            ('MASK', "Hit Mask", "Screen-space hit confidence mask", 2),
            ('HIT_DISTANCE', "Hit Distance", "False-color reflection ray distance", 3),
            ('RAW', "Raw", "Unfiltered single-frame SSR trace", 4),
        ),
        default='OFF',
        update=_on_ssr_debug_update,
    )

    ssrt_denoiser: EnumProperty(
        name="Denoiser",
        description="Spatial denoiser algorithm for Screen Space Ray Tracing and Fast GI",
        items=(
            ('SVGF', "SVGF", "Spatiotemporal Variance-Guided A-Trous Wavelet Denoiser", 0),
            ('CLASSIC', "Bilateral", "Classic EEVEE stochastic bilateral filter", 1),
        ),
        default='SVGF',
        update=_on_lighting_pp_prop_update,
    )
    ssrt_denoiser_radius: FloatProperty(
        name="Denoiser Radius",
        description="SVGF A-Trous wavelet kernel radius multiplier",
        default=1.0,
        min=0.0,
        max=2.0,
        subtype='FACTOR',
        update=_on_lighting_pp_prop_update,
    )
    ssrt_svgf_iterations: IntProperty(
        name="Iterations",
        description="Number of SVGF A-Trous wavelet filter passes (1-5)",
        default=4,
        min=1,
        max=5,
        update=_on_lighting_pp_prop_update,
    )
    use_rt_shadows: BoolProperty(
        name="Ray-Traced Shadows",
        default=False,
        update=_on_pp_prop_update,
    )
    rts_sample_count: IntProperty(
        name="Sample Count",
        default=2,
        min=1,
        max=16,
        update=_on_pp_prop_update,
    )
    rts_source_radius_scale: FloatProperty(
        name="Source Radius Multiplier",
        default=1.0,
        min=0.0,
        max=5.0,
        update=_on_pp_prop_update,
    )
    rts_affect_sun: BoolProperty(
        name="Directional (Sun)",
        default=True,
        update=_on_pp_prop_update,
    )
    rts_affect_punctual: BoolProperty(
        name="Punctual (Point / Spot)",
        default=True,
        update=_on_pp_prop_update,
    )
    rts_affect_area: BoolProperty(
        name="Area Lights",
        default=True,
        update=_on_pp_prop_update,
    )
    rts_denoise: BoolProperty(
        name="Denoise",
        default=True,
        update=_on_pp_prop_update,
    )
    rts_denoiser_radius: FloatProperty(
        name="Denoiser Radius",
        default=0.6,
        min=0.0,
        max=2.0,
        subtype='FACTOR',
        update=_on_pp_prop_update,
    )
    rts_temporal_accumulation: BoolProperty(
        name="Temporal Accumulation",
        default=True,
        update=_on_pp_prop_update,
    )
    rts_progressive: BoolProperty(
        name="Progressive Viewport",
        default=True,
        update=_on_pp_prop_update,
    )
    rts_normal_bias: FloatProperty(
        name="Normal Bias",
        default=0.006,
        min=0.0001,
        max=0.2,
        precision=4,
        update=_on_pp_prop_update,
    )
    rts_max_distance: FloatProperty(
        name="Max Shadow Distance",
        default=200.0,
        min=1.0,
        max=2000.0,
        subtype='DISTANCE',
        update=_on_pp_prop_update,
    )
    use_rtr: BoolProperty(
        name="Ray-Traced Reflections",
        default=False,
        update=_on_pp_prop_update,
    )
    rtr_mode: EnumProperty(
        name="Mode",
        items=(
            ('MIXED', "Mixed", "Screen-space + hardware ray tracing fallback"),
            ('PERFORMANCE', "Performance", "Fast 1-SPP hardware ray-traced reflections"),
            ('QUALITY', "Quality", "Multi-sample multi-bounce hardware ray-traced reflections"),
        ),
        default='MIXED',
        update=_on_pp_prop_update,
    )
    rtr_intensity: FloatProperty(
        name="Intensity",
        default=1.0,
        min=0.0,
        max=4.0,
        subtype='FACTOR',
        update=_on_pp_prop_update,
    )
    rtr_max_roughness: FloatProperty(
        name="Max Roughness",
        default=0.65,
        min=0.05,
        max=1.0,
        subtype='FACTOR',
        update=_on_pp_prop_update,
    )
    rtr_max_length: FloatProperty(
        name="Max Ray Length",
        default=100.0,
        min=0.5,
        max=2000.0,
        subtype='DISTANCE',
        update=_on_pp_prop_update,
    )
    rtr_sample_count: IntProperty(
        name="Sample Count",
        default=1,
        min=1,
        max=16,
        update=_on_pp_prop_update,
    )
    rtr_bounce_count: IntProperty(
        name="Bounce Count",
        default=1,
        min=1,
        max=2,
        update=_on_pp_prop_update,
    )
    rtr_full_resolution: BoolProperty(
        name="Full Resolution",
        default=True,
        update=_on_pp_prop_update,
    )
    rtr_denoise: BoolProperty(
        name="Denoise",
        default=True,
        update=_on_pp_prop_update,
    )
    rtr_denoiser_radius: FloatProperty(
        name="Denoiser Radius",
        default=0.6,
        min=0.0,
        max=2.0,
        subtype='FACTOR',
        update=_on_pp_prop_update,
    )
    rtr_svgf_iterations: IntProperty(
        name="Iterations",
        description="Number of SVGF A-Trous wavelet filter passes (1-5)",
        default=4,
        min=1,
        max=5,
        update=_on_pp_prop_update,
    )
    rtr_temporal_accumulation: BoolProperty(
        name="Temporal Accumulation",
        default=True,
        update=_on_pp_prop_update,
    )
    rtr_progressive: BoolProperty(
        name="Progressive Viewport",
        default=True,
        update=_on_pp_prop_update,
    )
    rtr_shader_displacement: BoolProperty(
        name="Shader Displacement",
        description="Build GPU-displaced acceleration structures for shader-displaced meshes in RT reflections and ray tracing (uses more VRAM on high-subdiv meshes)",
        default=False,
        update=_on_pp_prop_update,
    )
    rtr_restir: BoolProperty(
        name="ReSTIR",
        description="Spatiotemporal reservoir resampling for rough/glossy reflections (keeps sharp mirrors untouched)",
        default=True,
        update=_on_pp_prop_update,
    )
    rtr_clamp_value: FloatProperty(
        name="Clamp Value",
        default=25.0,
        min=0.5,
        max=500.0,
        update=_on_pp_prop_update,
    )
    rtr_normal_bias: FloatProperty(
        name="Normal Bias",
        default=0.005,
        min=0.0001,
        max=0.2,
        precision=4,
        update=_on_pp_prop_update,
    )
    rtr_ambient_probe_dimmer: FloatProperty(
        name="Ambient Probe Fallback",
        default=1.0,
        min=0.0,
        max=2.0,
        update=_on_pp_prop_update,
    )
    rtr_debug: EnumProperty(
        name="Debug",
        description="Isolate Ray Traced Reflections buffers in the viewport",
        items=(
            ('OFF', "Off", "Normal rendering", 0),
            ('REFLECTIONS', "Reflections", "Ray-traced reflection radiance", 1),
            ('MASK', "Coverage Mask", "Reflection blend weight and roughness cutoff mask", 2),
        ),
        default='OFF',
        update=_on_rtr_debug_update,
    )
    use_rtdi: BoolProperty(
        name="Direct Illumination",
        description="Trace all lamps and emissive meshes with hardware RT (replaces direct evaluation)",
        default=False,
        update=_on_pp_prop_update,
    )
    rtdi_intensity: FloatProperty(
        name="Intensity",
        default=1.0, min=0.0, max=4.0, soft_max=2.0,
        update=_on_pp_prop_update,
    )
    rtdi_sample_count: IntProperty(
        name="Sample Count",
        default=2, min=1, max=16,
        update=_on_pp_prop_update,
    )
    rtdi_emissive_lights: BoolProperty(
        name="Emissive Lights",
        description="Include emissive mesh triangles as direct light sources (scales with shader Strength)",
        default=True,
        update=_on_pp_prop_update,
    )
    rtdi_emissive_samples: IntProperty(
        name="Emissive Samples",
        default=2, min=1, max=16,
        update=_on_pp_prop_update,
    )
    rtdi_restir: BoolProperty(
        name="ReSTIR",
        description="Spatiotemporal reservoir resampling (ReSTIR DI) for emissive mesh lighting",
        default=True,
        update=_on_pp_prop_update,
    )
    rtdi_source_radius_scale: FloatProperty(
        name="Source Radius Scale",
        default=1.0, min=0.0, max=5.0, soft_max=3.0,
        update=_on_pp_prop_update,
    )
    rtdi_full_resolution: BoolProperty(
        name="Full Resolution",
        default=True,
        update=_on_pp_prop_update,
    )
    rtdi_denoise: BoolProperty(
        name="Denoise",
        default=True,
        update=_on_pp_prop_update,
    )
    rtdi_denoiser_radius: FloatProperty(
        name="Denoiser Radius",
        default=0.5, min=0.0, max=2.0, soft_max=1.5,
        update=_on_pp_prop_update,
    )
    rtdi_svgf_iterations: IntProperty(
        name="Iterations",
        description="Number of SVGF A-Trous wavelet filter passes (1-5)",
        default=4,
        min=1,
        max=5,
        update=_on_pp_prop_update,
    )
    rtdi_temporal_accumulation: BoolProperty(
        name="Temporal Accumulation",
        default=True,
        update=_on_pp_prop_update,
    )
    rtdi_progressive: BoolProperty(
        name="Progressive Viewport",
        default=True,
        update=_on_pp_prop_update,
    )
    rtdi_normal_bias: FloatProperty(
        name="Normal Bias",
        default=0.004, min=0.0001, max=0.2, precision=4,
        update=_on_pp_prop_update,
    )
    rtdi_max_distance: FloatProperty(
        name="Max Distance",
        default=200.0, min=0.1, max=5000.0, soft_max=500.0,
        update=_on_pp_prop_update,
    )
    rtdi_clamp_value: FloatProperty(
        name="Clamp Value",
        default=50.0, min=1.0, max=5000.0, soft_max=500.0,
        update=_on_pp_prop_update,
    )
    rtdi_debug: EnumProperty(
        name="Debug",
        description="Isolate Direct Illumination buffers in the viewport",
        items=(
            ('OFF', "Off", "Normal rendering", 0),
            ('COMBINED', "Combined", "Demodulated ray-traced direct diffuse and specular radiance", 1),
            ('DIFFUSE', "Diffuse", "Demodulated ray-traced direct diffuse irradiance", 2),
            ('SPECULAR', "Specular", "Demodulated ray-traced direct specular radiance", 3),
        ),
        default='OFF',
        update=_on_rtdi_debug_update,
    )

    use_dlss_rr: BoolProperty(
        name="Ray Reconstruction",
        description="Use neural Ray Reconstruction as a unified denoiser and upscaler for ray tracing effects",
        default=False,
        update=_on_pp_prop_update,
    )
    dlss_rr_quality: EnumProperty(
        name="Quality",
        description="Internal render resolution and Ray Reconstruction upscaling ratio",
        items=(
            ('DLAA', "Native", "100% native resolution (maximum sharpness)"),
            ('QUALITY', "Quality", "66.7% render scale"),
            ('BALANCED', "Balanced", "58.0% render scale"),
            ('PERFORMANCE', "Performance", "50.0% render scale"),
            ('ULTRA_PERFORMANCE', "Ultra Performance", "33.3% render scale"),
        ),
        default='DLAA',
        update=_on_pp_prop_update,
    )
    dlss_rr_preset: EnumProperty(
        name="Model",
        description="Ray Reconstruction neural network preset",
        items=(
            ('AUTO', "Auto", "Use driver default model"),
            ('RR2_F', "RR2", "Ray Reconstruction 2 (Preset F)"),
            ('TRANSFORMER_E', "Transformer E", "Transformer Preset E"),
            ('CNN_D', "Transformer D", "Transformer Preset D"),
        ),
        default='AUTO',
        update=_on_pp_prop_update,
    )
    dlss_rr_bypass_denoisers: BoolProperty(
        name="Override RT Denoisers",
        description="Automatically bypass per-effect temporal/spatial denoisers and force 1:1 full resolution so DLSS-RR receives raw RT signal",
        default=True,
        update=_on_pp_prop_update,
    )
    dlss_rr_use_hit_dist: BoolProperty(
        name="Use Specular Hit Distance",
        description="Pass RT Reflections hit distance as a guiding buffer to DLSS-RR",
        default=True,
        update=_on_pp_prop_update,
    )
    dlss_rr_reset_counter: IntProperty(
        name="Reset Counter",
        default=0,
        options={'HIDDEN'},
    )

    use_rtgi: BoolProperty(
        name="Ray-Traced Global Illumination",
        default=False,
        update=_on_pp_prop_update,
    )
    rtgi_mode: EnumProperty(
        name="Mode",
        items=(
            ('PERFORMANCE', "Performance", "Fast 1-bounce hardware ray-traced GI"),
            ('QUALITY', "Quality", "Multi-bounce hardware ray-traced diffuse GI"),
            ('MIXED', "Mixed", "Hybrid screen-space & hardware ray-traced GI"),
        ),
        default='PERFORMANCE',
        update=_on_pp_prop_update,
    )
    rtgi_intensity: FloatProperty(
        name="Intensity",
        default=1.0,
        min=0.0,
        max=4.0,
        subtype='FACTOR',
        update=_on_pp_prop_update,
    )
    rtgi_max_length: FloatProperty(
        name="Max Ray Length",
        default=30.0,
        min=0.5,
        max=500.0,
        subtype='DISTANCE',
        update=_on_pp_prop_update,
    )
    rtgi_sample_count: IntProperty(
        name="Sample Count",
        default=2,
        min=1,
        max=16,
        update=_on_pp_prop_update,
    )
    rtgi_bounce_count: IntProperty(
        name="Bounce Count",
        default=2,
        min=1,
        max=4,
        update=_on_pp_prop_update,
    )
    rtgi_full_resolution: BoolProperty(
        name="Full Resolution",
        default=True,
        update=_on_pp_prop_update,
    )
    rtgi_denoise: BoolProperty(
        name="Denoise",
        default=True,
        update=_on_pp_prop_update,
    )
    rtgi_denoiser_radius: FloatProperty(
        name="Denoiser Radius",
        default=0.7,
        min=0.0,
        max=2.0,
        subtype='FACTOR',
        update=_on_pp_prop_update,
    )
    rtgi_svgf_iterations: IntProperty(
        name="Iterations",
        description="Number of SVGF A-Trous wavelet filter passes (1-5)",
        default=4,
        min=1,
        max=5,
        update=_on_pp_prop_update,
    )
    rtgi_second_pass: BoolProperty(
        name="Second Filter Pass",
        default=False,
        update=_on_pp_prop_update,
    )
    rtgi_temporal_accumulation: BoolProperty(
        name="Temporal Accumulation",
        default=True,
        update=_on_pp_prop_update,
    )
    rtgi_progressive: BoolProperty(
        name="Progressive Viewport",
        default=True,
        update=_on_pp_prop_update,
    )
    rtgi_restir: BoolProperty(
        name="ReSTIR",
        description="Spatiotemporal reservoir resampling (ReSTIR GI) with visibility reuse",
        default=True,
        update=_on_pp_prop_update,
    )
    rtgi_clamp_value: FloatProperty(
        name="Clamp Value",
        default=25.0,
        min=0.5,
        max=500.0,
        update=_on_pp_prop_update,
    )
    rtgi_normal_bias: FloatProperty(
        name="Normal Bias",
        default=0.008,
        min=0.0001,
        max=0.2,
        precision=4,
        update=_on_pp_prop_update,
    )
    rtgi_ambient_probe_dimmer: FloatProperty(
        name="Ambient Probe Fallback",
        default=0.3,
        min=0.0,
        max=2.0,
        update=_on_pp_prop_update,
    )
    rtgi_debug: EnumProperty(
        name="Debug",
        description="Isolate Ray Traced Global Illumination buffers in the viewport",
        items=(
            ('OFF', "Off", "Normal rendering", 0),
            ('INDIRECT', "Indirect Diffuse", "Demodulated ray-traced indirect diffuse irradiance", 1),
            ('ALBEDO_GI', "Surface GI", "Indirect diffuse light multiplied by surface albedo", 2),
        ),
        default='OFF',
        update=_on_rtgi_debug_update,
    )
    rt_cull_backfaces: BoolProperty(
        name="Cull Backfaces",
        description="Skip back-facing triangles during hardware ray queries",
        default=False,
        update=_on_pp_prop_update,
    )


class POST_PROCESSING_OT_add_override(Operator):
    """Add a Post-Processing Volume Override to the current scene"""
    bl_idname = "post_processing.add_override"
    bl_label = "Add Override"
    bl_options = {'REGISTER', 'UNDO'}

    override_id: StringProperty(name="Override ID")

    def execute(self, context):
        scene = context.scene
        spec = VOLUME_OVERRIDE_SPECS.get(self.override_id)
        if spec is None:
            return {'CANCELLED'}

        items = _get_active_overrides(scene)
        if self.override_id not in items:
            items.append(self.override_id)
            _set_active_overrides(scene, items)

        if self.override_id == "EDGE_FUSION":
            scene.eevee.use_edge_fusion = True
        elif self.override_id == "EEVEE_SSRT":
            scene.eevee.use_raytracing = True
        elif self.override_id == "MOTION_BLUR":
            scene.render.use_motion_blur = True
        elif self.override_id == "COLOR_CURVES":
            scene.view_settings.use_curve_mapping = True
        elif spec.get("toggle"):
            _pp_materialize_override(scene.post_processing, self.override_id)
            setattr(scene.post_processing, spec["toggle"], True)

        prof = getattr(scene, "post_processing_profile", None)
        if prof is not None:
            sync_scene_to_profile(scene, prof)
        _tag_redraw_context(context)
        return {'FINISHED'}


class POST_PROCESSING_OT_remove_override(Operator):
    """Remove a Post-Processing Volume Override from the current scene"""
    bl_idname = "post_processing.remove_override"
    bl_label = "Remove Override"
    bl_options = {'REGISTER', 'UNDO'}

    override_id: StringProperty(name="Override ID")

    def execute(self, context):
        scene = context.scene
        spec = VOLUME_OVERRIDE_SPECS.get(self.override_id)
        if self.override_id == "EDGE_FUSION":
            scene.eevee.use_edge_fusion = False
        elif self.override_id == "EEVEE_SSRT":
            scene.eevee.use_raytracing = False
        elif self.override_id == "MOTION_BLUR":
            scene.render.use_motion_blur = False
        elif self.override_id == "COLOR_CURVES":
            scene.view_settings.use_curve_mapping = False
        elif spec is not None and spec.get("toggle"):
            setattr(scene.post_processing, spec["toggle"], False)
        if self.override_id == "VIRTUAL_GEOMETRY":
            _restore_all_vg_meshes_and_refresh(context)

        items = [tok for tok in _get_active_overrides(scene) if tok != self.override_id]
        _set_active_overrides(scene, items)
        prof = getattr(scene, "post_processing_profile", None)
        if prof is not None:
            sync_scene_to_profile(scene, prof)

        _tag_redraw_context(context)
        return {'FINISHED'}


class POST_PROCESSING_OT_reset_override(Operator):
    """Reset Post-Processing Volume Override parameters to defaults"""
    bl_idname = "post_processing.reset_override"
    bl_label = "Reset Override"
    bl_options = {'REGISTER', 'UNDO'}

    override_id: StringProperty(name="Override ID")

    def execute(self, context):
        _reset_override_props(context.scene, self.override_id)
        prof = getattr(context.scene, "post_processing_profile", None)
        if prof is not None:
            sync_scene_to_profile(context.scene, prof)
        _tag_redraw_context(context)
        return {'FINISHED'}


class POST_PROCESSING_OT_profile_new(Operator):
    """Create a new Post-Processing Volume Profile from current scene overrides"""
    bl_idname = "post_processing.profile_new"
    bl_label = "New Volume Profile"
    bl_options = {'REGISTER', 'UNDO'}

    def execute(self, context):
        scene = context.scene
        prof = bpy.data.node_groups.new("Volume Profile", "DuPostProcessProfile")
        prof.use_fake_user = True
        sync_scene_to_profile(scene, prof)
        global _PROFILE_SYNCING
        _PROFILE_SYNCING = True
        try:
            scene.post_processing_profile = prof
        finally:
            _PROFILE_SYNCING = False
        _tag_redraw_context(context)
        return {'FINISHED'}


class POST_PROCESSING_OT_profile_unlink(Operator):
    """Unlink the active Post-Processing Volume Profile (keeps current scene values)"""
    bl_idname = "post_processing.profile_unlink"
    bl_label = "Unlink Volume Profile"
    bl_options = {'REGISTER', 'UNDO'}

    def execute(self, context):
        global _PROFILE_SYNCING
        _PROFILE_SYNCING = True
        try:
            context.scene.post_processing_profile = None
        finally:
            _PROFILE_SYNCING = False
        _tag_redraw_context(context)
        return {'FINISHED'}


class POST_PROCESSING_OT_profile_mark_asset(Operator):
    """Mark the active Post-Processing Volume Profile as an Asset Browser asset with a 128x128 preview"""
    bl_idname = "post_processing.profile_mark_asset"
    bl_label = "Mark Profile as Asset"
    bl_options = {'REGISTER', 'UNDO'}

    def execute(self, context):
        prof = getattr(context.scene, "post_processing_profile", None)
        if prof is None:
            return {'CANCELLED'}
        sync_scene_to_profile(context.scene, prof)
        prof.asset_mark()
        _generate_profile_preview(prof)
        _tag_redraw_context(context)
        return {'FINISHED'}


class POST_PROCESSING_MT_add_lighting(Menu):
    bl_label = "Lighting"

    def draw(self, context):
        layout = self.layout
        active = set(_get_active_overrides(context.scene))
        for override_id, spec in VOLUME_OVERRIDE_SPECS.items():
            if spec["category"] != "LIGHTING":
                continue
            already = override_id in active
            row = layout.row()
            row.enabled = not already
            icon = 'CHECKMARK' if already else spec["icon"]
            op = row.operator("post_processing.add_override", text=spec["label"], icon=icon)
            op.override_id = override_id


class POST_PROCESSING_MT_add_rendering(Menu):
    bl_label = "Rendering"

    def draw(self, context):
        layout = self.layout
        active = set(_get_active_overrides(context.scene))
        for override_id, spec in VOLUME_OVERRIDE_SPECS.items():
            if spec["category"] != "RENDERING":
                continue
            already = override_id in active
            row = layout.row()
            row.enabled = not already
            icon = 'CHECKMARK' if already else spec["icon"]
            op = row.operator("post_processing.add_override", text=spec["label"], icon=icon)
            op.override_id = override_id


class POST_PROCESSING_MT_add_post_processing(Menu):
    bl_label = "Post-processing"

    def draw(self, context):
        layout = self.layout
        active = set(_get_active_overrides(context.scene))
        pp_items = [
            (oid, spec)
            for oid, spec in VOLUME_OVERRIDE_SPECS.items()
            if spec["category"] == "POST_PROCESSING"
        ]
        pp_items.sort(key=lambda pair: pair[1]["label"])
        for override_id, spec in pp_items:
            already = override_id in active
            row = layout.row()
            row.enabled = not already
            icon = 'CHECKMARK' if already else spec["icon"]
            op = row.operator("post_processing.add_override", text=spec["label"], icon=icon)
            op.override_id = override_id


class POST_PROCESSING_MT_add_ray_tracing(Menu):
    bl_label = "Ray Tracing"

    def draw(self, context):
        layout = self.layout
        active = set(_get_active_overrides(context.scene))
        for override_id, spec in VOLUME_OVERRIDE_SPECS.items():
            if spec["category"] != "RAY_TRACING":
                continue
            already = override_id in active
            row = layout.row()
            row.enabled = not already
            icon = 'CHECKMARK' if already else spec["icon"]
            op = row.operator("post_processing.add_override", text=spec["label"], icon=icon)
            op.override_id = override_id


class POST_PROCESSING_MT_add_override(Menu):
    bl_label = "Add Override"

    def draw(self, _context):
        layout = self.layout
        layout.menu("POST_PROCESSING_MT_add_lighting", text="Lighting", icon='LIGHT')
        layout.menu("POST_PROCESSING_MT_add_ray_tracing", text="Ray Tracing", icon='OUTLINER_OB_LIGHTPROBE')
        layout.menu("POST_PROCESSING_MT_add_post_processing", text="Post-processing", icon='SHADERFX')
        layout.menu("POST_PROCESSING_MT_add_rendering", text="Rendering", icon='SHADING_RENDERED')


class PostProcessingButtonsPanel:
    bl_space_type = 'PROPERTIES'
    bl_region_type = 'WINDOW'
    bl_context = "post_processing"


class _OverridePanelBase(PostProcessingButtonsPanel):
    _override_id = ""
    _toggle_prop = ""

    @classmethod
    def poll(cls, context):
        return _is_override_active(context.scene, cls._override_id)

    def draw_header(self, context):
        self.layout.prop(context.scene.post_processing, self._toggle_prop, text="")

    def draw_header_preset(self, _context):
        row = self.layout.row(align=True)
        op_reset = row.operator("post_processing.reset_override", text="", icon='LOOP_BACK', emboss=False)
        op_reset.override_id = self._override_id
        op_remove = row.operator("post_processing.remove_override", text="", icon='X', emboss=False)
        op_remove.override_id = self._override_id


class POST_PROCESSING_PT_volume_header(PostProcessingButtonsPanel, Panel):
    bl_label = "Volume Overrides"
    bl_options = {'HIDE_HEADER'}

    def draw(self, context):
        layout = self.layout

        row = layout.row(align=True)
        row.scale_y = 1.15
        row.menu("POST_PROCESSING_MT_add_override", text="Add Override", icon='ADD')


class POST_PROCESSING_PT_edge_fusion(PostProcessingButtonsPanel, Panel):
    bl_label = "Edge Fusion"

    @classmethod
    def poll(cls, context):
        return _is_override_active(context.scene, "EDGE_FUSION")

    def draw_header(self, context):
        self.layout.prop(context.scene.eevee, "use_edge_fusion", text="")

    def draw_header_preset(self, _context):
        row = self.layout.row(align=True)
        op_reset = row.operator("post_processing.reset_override", text="", icon='LOOP_BACK', emboss=False)
        op_reset.override_id = "EDGE_FUSION"
        op_remove = row.operator("post_processing.remove_override", text="", icon='X', emboss=False)
        op_remove.override_id = "EDGE_FUSION"

    def draw(self, context):
        scene = context.scene
        props = scene.eevee
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        cycles_active = _is_cycles_actually_active(context)
        if cycles_active:
            row = layout.row()
            row.label(text="Active only in EEVEE render engine", icon='INFO')

        col_root = layout.column()
        col_root.active = props.use_edge_fusion and not cycles_active

        col = col_root.column(align=True)
        col.prop(props, "edge_fusion_intensity")
        col.prop(props, "edge_fusion_world_radius")
        col.prop(props, "edge_fusion_max_distance")

        col = col_root.column(align=True)
        col.prop(props, "edge_fusion_shadow_protection")
        col.prop(props, "edge_fusion_contact_crevice")


class POST_PROCESSING_PT_edge_fusion_advanced(PostProcessingButtonsPanel, Panel):
    bl_label = "Advanced"
    bl_options = {'DEFAULT_CLOSED'}
    bl_parent_id = "POST_PROCESSING_PT_edge_fusion"

    @classmethod
    def poll(cls, context):
        return _is_override_active(context.scene, "EDGE_FUSION")

    def draw(self, context):
        props = context.scene.eevee
        layout = self.layout
        layout.active = props.use_edge_fusion and not _is_cycles_actually_active(context)
        layout.use_property_split = True
        layout.use_property_decorate = False

        col = layout.column(align=True)
        col.prop(props, "edge_fusion_max_screen_radius")
        col.prop(props, "edge_fusion_samples")
        col.prop(props, "edge_fusion_binary_steps")
        col.prop(props, "use_edge_fusion_jitter")

        col = layout.column(align=True)
        col.prop(props, "edge_fusion_noise_intensity")
        col.prop(props, "edge_fusion_noise_scale")

        col = layout.column(align=True)
        col.prop(props, "use_edge_fusion_intra_object")
        sub = col.column(align=True)
        sub.active = props.use_edge_fusion_intra_object
        sub.prop(props, "edge_fusion_intra_normal_threshold")
        sub.prop(props, "edge_fusion_intra_depth_threshold")

        col = layout.column(align=True)
        col.prop(props, "edge_fusion_debug_mode")
        col.prop(props, "use_edge_fusion_compare")
        sub = col.column(align=True)
        sub.active = props.use_edge_fusion_compare
        sub.prop(props, "edge_fusion_compare_split")


class POST_PROCESSING_PT_bloom(_OverridePanelBase, Panel):
    bl_label = "Bloom"
    _override_id = "BLOOM"
    _toggle_prop = "use_bloom"

    def draw(self, context):
        pp = context.scene.post_processing
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = pp.use_bloom

        col = layout.column(align=True)
        col.prop(pp, "bloom_threshold")
        col.prop(pp, "bloom_intensity")
        col.prop(pp, "bloom_blend_mode")
        col.prop(pp, "bloom_scatter")
        col.prop(pp, "bloom_tint")
        col.prop(pp, "bloom_clamp")

        col = layout.column(align=True)
        col.prop(pp, "bloom_resolution_independent")
        col.prop(pp, "bloom_anamorphic")


class POST_PROCESSING_PT_chromatic_aberration(_OverridePanelBase, Panel):
    bl_label = "Chromatic Aberration"
    _override_id = "CHROMATIC_ABERRATION"
    _toggle_prop = "use_chromatic_aberration"

    def draw(self, context):
        pp = context.scene.post_processing
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = pp.use_chromatic_aberration

        col = layout.column(align=True)
        col.prop(pp, "ca_mode")
        col.prop(pp, "ca_intensity")
        col.prop(pp, "ca_max_samples")


class POST_PROCESSING_PT_color_adjustments(_OverridePanelBase, Panel):
    bl_label = "Color Adjustments"
    _override_id = "COLOR_ADJUSTMENTS"
    _toggle_prop = "use_color_adjustments"

    def draw(self, context):
        pp = context.scene.post_processing
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = pp.use_color_adjustments

        col = layout.column(align=True)
        col.prop(pp, "ca_post_exposure")
        col.prop(pp, "ca_contrast")
        col.prop(pp, "ca_color_filter")
        col.prop(pp, "ca_hue_shift")
        col.prop(pp, "ca_saturation")


class POST_PROCESSING_PT_lift_gamma_gain(_OverridePanelBase, Panel):
    bl_label = "Lift, Gamma, Gain"
    _override_id = "LIFT_GAMMA_GAIN"
    _toggle_prop = "use_lift_gamma_gain"

    def draw(self, context):
        pp = context.scene.post_processing
        layout = self.layout
        layout.use_property_decorate = False
        layout.active = pp.use_lift_gamma_gain

        split = layout.split(factor=1.0 / 3.0)
        col = split.column()
        col.alignment = 'CENTER'
        col.label(text="Lift")
        col.template_color_picker(pp, "lgg_lift", value_slider=False)
        col.prop(pp, "lgg_lift", text="")
        col.prop(pp, "lgg_lift_w", text="", slider=True)

        split = split.split(factor=0.5)
        col = split.column()
        col.alignment = 'CENTER'
        col.label(text="Gamma")
        col.template_color_picker(pp, "lgg_gamma", value_slider=False)
        col.prop(pp, "lgg_gamma", text="")
        col.prop(pp, "lgg_gamma_w", text="", slider=True)

        col = split.column()
        col.alignment = 'CENTER'
        col.label(text="Gain")
        col.template_color_picker(pp, "lgg_gain", value_slider=False)
        col.prop(pp, "lgg_gain", text="")
        col.prop(pp, "lgg_gain_w", text="", slider=True)


class POST_PROCESSING_PT_screen_space_lens_flare(_OverridePanelBase, Panel):
    bl_label = "Screen Space Lens Flare"
    _override_id = "SCREEN_SPACE_LENS_FLARE"
    _toggle_prop = "use_lens_flare"

    def draw(self, context):
        pp = context.scene.post_processing
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = pp.use_lens_flare

        col = layout.column(align=True)
        col.prop(pp, "lf_intensity")
        col.prop(pp, "lf_tint")
        col.prop(pp, "lf_bloom_mip")

        col = layout.column(align=True)
        col.label(text="Flares")
        col.prop(pp, "lf_first_flare_intensity")
        col.prop(pp, "lf_secondary_flare_intensity")
        col.prop(pp, "lf_warped_flare_intensity")
        col.prop(pp, "lf_warped_flare_scale")
        col.prop(pp, "lf_samples")
        col.prop(pp, "lf_sample_dimmer")
        col.prop(pp, "lf_vignette_effect")
        col.prop(pp, "lf_starting_position")
        col.prop(pp, "lf_scale")

        col = layout.column(align=True)
        col.label(text="Streaks")
        col.prop(pp, "lf_streaks_intensity")
        col.prop(pp, "lf_streaks_length")
        col.prop(pp, "lf_streaks_orientation")
        col.prop(pp, "lf_streaks_threshold")

        col = layout.column(align=True)
        col.label(text="Chromatic Aberration")
        col.prop(pp, "lf_chromatic_aberration")
        col.prop(pp, "lf_chromatic_aberration_samples")


class POST_PROCESSING_PT_shadows_midtones_highlights(_OverridePanelBase, Panel):
    bl_label = "Shadows, Midtones, Highlights"
    _override_id = "SHADOWS_MIDTONES_HIGHLIGHTS"
    _toggle_prop = "use_smh"

    def draw(self, context):
        pp = context.scene.post_processing
        layout = self.layout
        layout.use_property_decorate = False
        layout.active = pp.use_smh

        split = layout.split(factor=1.0 / 3.0)
        col = split.column()
        col.alignment = 'CENTER'
        col.label(text="Shadows")
        col.template_color_picker(pp, "smh_shadows", value_slider=False)
        col.prop(pp, "smh_shadows", text="")
        col.prop(pp, "smh_shadows_w", text="", slider=True)

        split = split.split(factor=0.5)
        col = split.column()
        col.alignment = 'CENTER'
        col.label(text="Midtones")
        col.template_color_picker(pp, "smh_midtones", value_slider=False)
        col.prop(pp, "smh_midtones", text="")
        col.prop(pp, "smh_midtones_w", text="", slider=True)

        col = split.column()
        col.alignment = 'CENTER'
        col.label(text="Highlights")
        col.template_color_picker(pp, "smh_highlights", value_slider=False)
        col.prop(pp, "smh_highlights", text="")
        col.prop(pp, "smh_highlights_w", text="", slider=True)

        layout.use_property_split = True
        col = layout.column(align=True)
        col.label(text="Shadow Limits")
        col.prop(pp, "smh_shadows_start")
        col.prop(pp, "smh_shadows_end")
        col.label(text="Highlight Limits")
        col.prop(pp, "smh_highlights_start")
        col.prop(pp, "smh_highlights_end")


class POST_PROCESSING_PT_sharpening_tools(_OverridePanelBase, Panel):
    bl_label = "Sharpening Tools"
    _override_id = "SHARPENING_TOOLS"
    _toggle_prop = "use_sharpening_tools"

    def draw(self, context):
        pp = context.scene.post_processing
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = pp.use_sharpening_tools

        col = layout.column(align=True)
        col.label(text="Main")
        col.prop(pp, "st_cas_intensity")
        col.prop(pp, "st_cas_radius")
        col.prop(pp, "st_resolution_independent")

        col = layout.column(align=True)
        col.label(text="Local Contrast Enhancement")
        col.prop(pp, "st_enable_lce")
        sub = col.column(align=True)
        sub.active = pp.st_enable_lce
        sub.prop(pp, "st_lce_strength")
        sub.prop(pp, "st_lce_radius")


class POST_PROCESSING_PT_split_toning(_OverridePanelBase, Panel):
    bl_label = "Split Toning"
    _override_id = "SPLIT_TONING"
    _toggle_prop = "use_split_toning"

    def draw(self, context):
        pp = context.scene.post_processing
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = pp.use_split_toning

        col = layout.column(align=True)
        col.prop(pp, "st_shadows")
        col.prop(pp, "st_highlights")
        col.prop(pp, "st_balance")


class POST_PROCESSING_PT_tonemapping(_OverridePanelBase, Panel):
    bl_label = "Tonemapping"
    _override_id = "TONEMAPPING"
    _toggle_prop = "use_tonemapping"

    def draw(self, context):
        scene = context.scene
        pp = scene.post_processing
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = pp.use_tonemapping

        col = layout.column(align=True)
        col.prop(pp, "tm_unified_mode", text="Mode")

        unified = pp.tm_unified_mode
        if unified.startswith("OCIO_"):
            col.prop(scene.view_settings, "look")
        elif pp.tm_mode == 'ACES':
            col.prop(pp, "tm_use_full_aces")
        elif pp.tm_mode in _TM_PROFILE_DEFAULTS:
            col = layout.column(align=True)
            col.prop(pp, "tm_toe_strength")
            col.prop(pp, "tm_toe_length")
            col.prop(pp, "tm_shoulder_strength")
            col.prop(pp, "tm_shoulder_length")
            col.prop(pp, "tm_shoulder_angle")
            col.prop(pp, "tm_gamma")

        box = layout.box()
        box.use_property_split = True
        box.use_property_decorate = False
        box.prop(pp, "tm_use_adaptive_local")
        sub = box.column(align=True)
        sub.active = pp.tm_use_adaptive_local
        sub.prop(pp, "tm_local_highlight_contrast")
        sub.prop(pp, "tm_local_shadow_contrast")
        sub.prop(pp, "tm_local_detail_strength")
        sub.prop(pp, "tm_local_blurred_lum_blend")
        sub.prop(pp, "tm_local_middle_grey_bias")
        sub.prop(pp, "tm_local_max_ev")


class POST_PROCESSING_PT_tonemapping_advanced(PostProcessingButtonsPanel, Panel):
    bl_label = "Advanced"
    bl_options = {'DEFAULT_CLOSED'}
    bl_parent_id = "POST_PROCESSING_PT_tonemapping"

    @classmethod
    def poll(cls, context):
        return _is_override_active(context.scene, "TONEMAPPING")

    def draw(self, context):
        from bpy.app.translations import contexts as i18n_contexts

        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = context.scene.post_processing.use_tonemapping

        scene = context.scene
        view = scene.view_settings
        colorspace = context.blend_data.colorspace

        col = layout.column(align=True)
        col.prop(scene.display_settings, "display_device", text="Display")
        if view.is_hdr and context.window and not context.window.support_hdr_color:
            import gpu
            row = col.split(factor=col.property_split_factor)
            row.label()
            if gpu.platform.backend_type_get() == 'OPENGL':
                row.label(text="HDR not supported with OpenGL backend", icon='STATUS_INFO')
            else:
                row.label(text="HDR display not supported", icon='STATUS_INFO')

        layout.separator(factor=0.4)
        col = layout.column(align=True)
        split = col.split(factor=col.property_split_factor)
        row = split.row()
        row.label(text="File")
        row.alignment = 'RIGHT'
        split.operator_menu_enum(
            "wm.set_working_color_space",
            "working_space",
            text=colorspace.working_space,
            text_ctxt=i18n_contexts.color_management,
        )
        col.prop_with_menu(
            scene.sequencer_colorspace_settings,
            "name",
            text="Sequencer",
            menu="UI_MT_color_space_select",
        )

        layout.separator(factor=0.4)
        col = layout.column(align=True)
        sub = col.column(align=True)
        sub.active = scene.view_settings.support_emulation
        sub.prop(scene.display_settings, "emulation")

        source = colorspace.bl_rna.properties["ocio_config_source"].enum_items[colorspace.ocio_config_source]
        split = col.split(factor=layout.property_split_factor)
        row = split.row()
        row.alignment = 'RIGHT'
        row.label(text="OpenColorIO Config")
        info_col = split.column()
        info_col.active = False
        info_col.label(text=source.name)
        if colorspace.ocio_config_source != 'BLENDER' and colorspace.ocio_config_path:
            info_col.label(text=colorspace.ocio_config_path, translate=False)


class POST_PROCESSING_PT_curves(PostProcessingButtonsPanel, Panel):
    bl_label = "Curves"

    @classmethod
    def poll(cls, context):
        return _is_override_active(context.scene, "COLOR_CURVES")

    def draw_header(self, context):
        self.layout.prop(context.scene.view_settings, "use_curve_mapping", text="")

    def draw_header_preset(self, _context):
        row = self.layout.row(align=True)
        op_reset = row.operator("post_processing.reset_override", text="", icon='LOOP_BACK', emboss=False)
        op_reset.override_id = "COLOR_CURVES"
        op_remove = row.operator("post_processing.remove_override", text="", icon='X', emboss=False)
        op_remove.override_id = "COLOR_CURVES"

    def draw(self, context):
        layout = self.layout
        view = context.scene.view_settings
        layout.use_property_split = False
        layout.use_property_decorate = False
        layout.active = view.use_curve_mapping
        layout.template_curve_mapping(view, "curve_mapping", type='COLOR', levels=True)


class POST_PROCESSING_PT_vignette(_OverridePanelBase, Panel):
    bl_label = "Vignette"
    _override_id = "VIGNETTE"
    _toggle_prop = "use_vignette"

    def draw(self, context):
        pp = context.scene.post_processing
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = pp.use_vignette

        col = layout.column(align=True)
        col.prop(pp, "vig_color")
        col.prop(pp, "vig_center")
        col.prop(pp, "vig_intensity")
        col.prop(pp, "vig_smoothness")
        col.prop(pp, "vig_roundness")
        col.prop(pp, "vig_rounded")


class POST_PROCESSING_PT_white_balance(_OverridePanelBase, Panel):
    bl_label = "White Balance"
    _override_id = "WHITE_BALANCE"
    _toggle_prop = "use_white_balance"

    def draw(self, context):
        pp = context.scene.post_processing
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = pp.use_white_balance

        col = layout.column(align=True)
        col.prop(pp, "wb_temperature")
        col.prop(pp, "wb_tint")


class POST_PROCESSING_PT_eevee_ssrt_presets(PresetPanel, Panel):
    bl_label = "Raytracing Presets"
    preset_subdir = "eevee/raytracing"
    preset_operator = "script.execute_preset"
    preset_add_operator = "render.eevee_raytracing_preset_add"


class POST_PROCESSING_PT_eevee_ssrt(PostProcessingButtonsPanel, Panel):
    bl_label = "Screen Space Ray Tracing"

    @classmethod
    def poll(cls, context):
        return _is_override_active(context.scene, "EEVEE_SSRT")

    def draw_header(self, context):
        self.layout.prop(context.scene.eevee, "use_raytracing", text="")

    def draw_header_preset(self, _context):
        row = self.layout.row(align=True)
        POST_PROCESSING_PT_eevee_ssrt_presets.draw_panel_header(row)
        op_reset = row.operator("post_processing.reset_override", text="", icon='LOOP_BACK', emboss=False)
        op_reset.override_id = "EEVEE_SSRT"
        op_remove = row.operator("post_processing.remove_override", text="", icon='X', emboss=False)
        op_remove.override_id = "EEVEE_SSRT"

    def draw(self, context):
        scene = context.scene
        props = scene.eevee
        pp = scene.post_processing
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        cycles_active = _is_cycles_actually_active(context)
        if cycles_active:
            layout.label(text="Cycles is on, EEVEE required.", icon='INFO')
        elif props.use_raytracing and (pp.use_rtr or pp.use_rtgi):
            box = layout.box()
            box.alert = True
            over = []
            if pp.use_rtr:
                over.append("Ray Traced Reflections")
            if pp.use_rtgi:
                over.append("Ray Traced Global Illumination")
            box.label(text=f"Overridden by {' & '.join(over)}.", icon='ERROR')
        elif props.use_raytracing and pp.use_dlss_rr:
            box = layout.box()
            box.alert = True
            box.label(text="Ray Reconstruction is disabled with Screen Space RT.", icon='INFO')
        elif props.use_raytracing and pp.use_ssr:
            box = layout.box()
            box.label(text="GGX reflections handled by Screen Space Reflections.", icon='INFO')

        col = layout.column()
        col.active = props.use_raytracing and not cycles_active
        col.prop(props, "ray_tracing_method", text="Method")
        col.prop(props.ray_tracing_options, "resolution_scale")


class POST_PROCESSING_PT_eevee_ssrt_screen_trace(PostProcessingButtonsPanel, Panel):
    bl_label = "Screen Tracing"
    bl_options = {'DEFAULT_CLOSED'}
    bl_parent_id = "POST_PROCESSING_PT_eevee_ssrt"

    @classmethod
    def poll(cls, context):
        return _is_override_active(context.scene, "EEVEE_SSRT")

    def draw(self, context):
        scene = context.scene
        eevee = scene.eevee
        props = eevee.ray_tracing_options

        layout = self.layout
        layout.active = eevee.use_raytracing and not _is_cycles_actually_active(context)
        layout.use_property_split = True
        layout.use_property_decorate = False

        use_screen_trace = (eevee.ray_tracing_method == 'SCREEN')

        col = layout.column()
        sub = col.column(align=False)
        sub.active = use_screen_trace
        sub.prop(props, "screen_trace_quality", text="Precision")
        sub.prop(props, "screen_trace_thickness", text="Thickness")

        col = col.column(align=False, heading="Backface")
        row = col.row(align=True)
        sub = row.row(align=True)
        sub.active = use_screen_trace or eevee.use_fast_gi
        sub.prop(props, "use_backface_hit", text="")
        sub = sub.row(align=True)
        sub.active = props.use_backface_hit
        sub.prop(props, "backface_radiance_scale", text="")


class POST_PROCESSING_PT_eevee_ssrt_fast_gi(PostProcessingButtonsPanel, Panel):
    bl_label = "Fast GI Approximation"
    bl_options = {'DEFAULT_CLOSED'}
    bl_parent_id = "POST_PROCESSING_PT_eevee_ssrt"

    @classmethod
    def poll(cls, context):
        return _is_override_active(context.scene, "EEVEE_SSRT")

    def draw_header(self, context):
        self.layout.active = context.scene.eevee.use_raytracing and not _is_cycles_actually_active(context)
        self.layout.prop(context.scene.eevee, "use_fast_gi", text="")

    def draw(self, context):
        props = context.scene.eevee
        options = props.ray_tracing_options
        cycles_active = _is_cycles_actually_active(context)

        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        col = layout.column()
        col.active = props.use_raytracing and props.use_fast_gi and not cycles_active
        col.prop(options, "trace_max_roughness", text="Threshold")

        is_valid = (
            props.use_raytracing and
            props.use_fast_gi and
            options.trace_max_roughness < 1 and
            not cycles_active
        )

        col = layout.column()
        col.active = is_valid
        col.prop(props, "fast_gi_method")
        col.prop(props, "fast_gi_resolution", text="Resolution")

        sub = col.column(align=True)
        sub.prop(props, "fast_gi_ray_count", text="Rays")
        sub.prop(props, "fast_gi_step_count", text="Steps")
        sub.prop(props, "fast_gi_quality", text="Precision")

        sub = col.column(align=True)
        sub.prop(props, "fast_gi_distance")
        sub.prop(props, "fast_gi_thickness_near")

        col.prop(props, "fast_gi_bias", text="Bias")


class POST_PROCESSING_PT_eevee_ssrt_denoise(PostProcessingButtonsPanel, Panel):
    bl_label = "Denoising"
    bl_options = {'DEFAULT_CLOSED'}
    bl_parent_id = "POST_PROCESSING_PT_eevee_ssrt"

    @classmethod
    def poll(cls, context):
        return _is_override_active(context.scene, "EEVEE_SSRT")

    def draw_header(self, context):
        self.layout.active = context.scene.eevee.use_raytracing and not _is_cycles_actually_active(context)
        self.layout.prop(context.scene.eevee.ray_tracing_options, "use_denoise", text="")

    def draw(self, context):
        scene = context.scene
        eevee = scene.eevee
        pp = scene.post_processing
        props = eevee.ray_tracing_options

        layout = self.layout
        layout.active = eevee.use_raytracing and not _is_cycles_actually_active(context)
        layout.use_property_split = True
        layout.use_property_decorate = False

        col = layout.column(align=True)
        col.active = props.use_denoise
        col.prop(pp, "ssrt_denoiser")
        col.separator(factor=0.4)

        row = col.row()
        row.prop(props, "denoise_spatial")

        row = col.row()
        row.active = props.use_denoise and props.denoise_spatial
        row.prop(props, "denoise_temporal")

        row = col.row()
        row.active = props.use_denoise and props.denoise_spatial and props.denoise_temporal
        if pp.ssrt_denoiser == 'SVGF':
            row.prop(props, "denoise_bilateral", text="SVGF Wavelet")
            sub = col.column(align=True)
            sub.active = (
                props.use_denoise
                and (
                    (props.denoise_spatial and props.denoise_temporal and props.denoise_bilateral)
                    or eevee.use_fast_gi
                )
            )
            sub.prop(pp, "ssrt_denoiser_radius")
            sub.prop(pp, "ssrt_svgf_iterations")
        else:
            row.prop(props, "denoise_bilateral")


class POST_PROCESSING_PT_depth_of_field(_OverridePanelBase, Panel):
    bl_label = "Depth of Field"
    _override_id = "DEPTH_OF_FIELD"
    _toggle_prop = "use_dof"

    def draw(self, context):
        scene = context.scene
        pp = scene.post_processing
        eevee = scene.eevee
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        cycles_active = _is_cycles_actually_active(context)
        if cycles_active:
            layout.label(text="Cycles is on, EEVEE required.", icon='INFO')

        cam_obj = scene.camera
        cam = cam_obj.data if (cam_obj and cam_obj.type == 'CAMERA') else None
        dof_unsupported = (cam is not None and cam.type == 'PANO')

        if dof_unsupported and not cycles_active:
            layout.label(text="Panoramic Depth of Field is not supported yet", icon='ERROR')

        col_root = layout.column()
        col_root.active = pp.use_dof and not cycles_active and not dof_unsupported

        if cam is not None:
            dof = cam.dof
            col = col_root.column()
            col.prop(dof, "focus_object", text="Focus on Object")
            if dof.focus_object and dof.focus_object.type == 'ARMATURE':
                col.prop_search(dof, "focus_subtarget", dof.focus_object.data, "bones", text="Focus on Bone")

            sub = col.column()
            sub.active = (dof.focus_object is None)
            row = sub.row(align=True)
            row.prop(dof, "focus_distance", text="Focus Distance")
            row.operator(
                "ui.eyedropper_depth",
                icon='EYEDROPPER',
                text="",
            ).prop_data_path = "scene.camera.data.dof.focus_distance"

            col = col_root.column(align=True)
            col.prop(dof, "aperture_fstop")
            col.prop(dof, "aperture_blades")
            col.prop(dof, "aperture_rotation")
            col.prop(dof, "aperture_ratio")
        else:
            col = col_root.column(align=True)
            col.prop(pp, "dof_focus_distance")
            col.prop(pp, "dof_fstop")
            col.prop(pp, "dof_blades")

        col_root.separator(factor=0.5)
        col = col_root.column()
        col.prop(eevee, "bokeh_max_size")
        col.prop(eevee, "bokeh_threshold")
        col.prop(eevee, "bokeh_neighbor_max")

        col = col_root.column(align=False, heading="Jitter Camera")
        row = col.row(align=True)
        sub = row.row(align=True)
        sub.prop(eevee, "use_bokeh_jittered", text="")
        sub = sub.row(align=True)
        sub.active = eevee.use_bokeh_jittered
        sub.prop(eevee, "bokeh_overblur")


class POST_PROCESSING_PT_motion_blur(PostProcessingButtonsPanel, Panel):
    bl_label = "Motion Blur"

    @classmethod
    def poll(cls, context):
        return _is_override_active(context.scene, "MOTION_BLUR")

    def draw_header(self, context):
        self.layout.prop(context.scene.render, "use_motion_blur", text="")

    def draw_header_preset(self, _context):
        row = self.layout.row(align=True)
        op_reset = row.operator("post_processing.reset_override", text="", icon='LOOP_BACK', emboss=False)
        op_reset.override_id = "MOTION_BLUR"
        op_remove = row.operator("post_processing.remove_override", text="", icon='X', emboss=False)
        op_remove.override_id = "MOTION_BLUR"

    def draw(self, context):
        scene = context.scene
        props = scene.render
        eevee_props = scene.eevee
        layout = self.layout
        layout.use_property_split = True

        cycles_active = _is_cycles_actually_active(context)
        if cycles_active:
            layout.label(text="Cycles: Shutter & Static Volumes active.", icon='INFO')

        col = layout.column()
        col.active = props.use_motion_blur
        col.prop(props, "motion_blur_position", text="Position")
        col.prop(props, "motion_blur_shutter")
        col.separator()
        col.prop(eevee_props, "motion_blur_depth_scale")
        col.prop(eevee_props, "motion_blur_max")
        col.prop(eevee_props, "motion_blur_steps", text="Steps")


class POST_PROCESSING_PT_motion_blur_curve(PostProcessingButtonsPanel, Panel):
    bl_label = "Shutter Curve"
    bl_parent_id = "POST_PROCESSING_PT_motion_blur"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        return _is_override_active(context.scene, "MOTION_BLUR")

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        rd = context.scene.render
        layout.active = rd.use_motion_blur and not _is_cycles_actually_active(context)

        col = layout.column()
        col.template_curve_mapping(rd, "motion_blur_shutter_curve")

        col = layout.column(align=True)
        row = col.row(align=True)
        row.operator("render.shutter_curve_preset", icon='SMOOTHCURVE', text="").shape = 'SMOOTH'
        row.operator("render.shutter_curve_preset", icon='SPHERECURVE', text="").shape = 'ROUND'
        row.operator("render.shutter_curve_preset", icon='ROOTCURVE', text="").shape = 'ROOT'
        row.operator("render.shutter_curve_preset", icon='SHARPCURVE', text="").shape = 'SHARP'
        row.operator("render.shutter_curve_preset", icon='LINCURVE', text="").shape = 'LINE'
        row.operator("render.shutter_curve_preset", icon='NOCURVE', text="").shape = 'MAX'


class POST_PROCESSING_PT_pass_debug(_OverridePanelBase, Panel):
    bl_label = "Pass Debug"
    _override_id = "PASS_DEBUG"
    _toggle_prop = "use_pass_debug"

    def draw(self, context):
        pp = context.scene.post_processing
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        col = layout.column(align=True)
        col.active = pp.use_pass_debug
        col.prop(pp, "pd_mode")
        col.prop(pp, "pd_exposure")
        if pp.pd_mode == 'LINEAR_DEPTH':
            col.prop(pp, "pd_depth_far")
        col.prop(pp, "pd_split", slider=True)


class POST_PROCESSING_PT_pass_debug_advanced(Panel):
    bl_label = "Advanced"
    bl_space_type = 'PROPERTIES'
    bl_region_type = 'WINDOW'
    bl_context = "post_processing"
    bl_parent_id = "POST_PROCESSING_PT_pass_debug"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        return context.scene is not None and _is_override_active(context.scene, "PASS_DEBUG")

    def draw(self, context):
        pp = context.scene.post_processing
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = pp.use_pass_debug

        col = layout.column(align=True)
        col.prop(pp, "pd_bypass_tonemap")
        col.prop(pp, "pd_show_sky_checker")


class POST_PROCESSING_PT_virtual_geometry(_OverridePanelBase, Panel):
    bl_label = "Virtual Geometry"
    _override_id = "VIRTUAL_GEOMETRY"
    _toggle_prop = "use_virtual_geometry"

    def draw(self, context):
        pp = context.scene.post_processing
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        col = layout.column(align=True)
        col.active = pp.use_virtual_geometry
        col.prop(pp, "vg_pixel_error", slider=True)
        col.prop(pp, "vg_scope")
        if pp.vg_scope == 'AUTO_STATIC':
            col.prop(pp, "vg_auto_min_tris")
        col.prop(pp, "vg_debug_view")


class POST_PROCESSING_PT_virtual_geometry_advanced(Panel):
    bl_label = "Advanced"
    bl_space_type = 'PROPERTIES'
    bl_region_type = 'WINDOW'
    bl_context = "post_processing"
    bl_parent_id = "POST_PROCESSING_PT_virtual_geometry"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        return context.scene is not None and _is_override_active(context.scene, "VIRTUAL_GEOMETRY")

    def draw(self, context):
        pp = context.scene.post_processing
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = pp.use_virtual_geometry

        col = layout.column(align=True)
        col.prop(pp, "vg_hzb_occlusion")
        col.prop(pp, "vg_sw_threshold_px", slider=True)
        col.prop(pp, "vg_vram_budget_mb")
        col.prop(pp, "vg_rt_lod_tris")
        col.prop(pp, "vg_shadow_mode")


class POST_PROCESSING_PT_edge_detection(_OverridePanelBase, Panel):
    bl_label = "Edge Detection Outline"
    _override_id = "EDGE_DETECTION_OUTLINE"
    _toggle_prop = "use_edge_detection"

    def draw(self, context):
        pp = context.scene.post_processing
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        col = layout.column(align=True)
        col.active = pp.use_edge_detection
        col.prop(pp, "ed_intensity")
        col.prop(pp, "ed_blend_mode")
        if pp.ed_blend_mode == 'REPLACE':
            col.prop(pp, "ed_show_decal_albedo")
            sub = col.column(align=True)
            sub.active = pp.ed_show_decal_albedo
            sub.prop(pp, "ed_decal_albedo_opacity", slider=True)
            col.prop(pp, "ed_use_ao")
            if pp.ed_use_ao:
                col.prop(pp, "ed_ao_opacity", slider=True)
                col.prop(pp, "ed_ao_power")
                col.prop(pp, "ed_ao_color")
            col.prop(pp, "ed_use_shadows")
            if pp.ed_use_shadows:
                col.prop(pp, "ed_shadow_mode")
                col.prop(pp, "ed_shadow_opacity", slider=True)
                col.prop(pp, "ed_shadow_threshold", slider=True)
                col.prop(pp, "ed_shadow_softness", slider=True)
                col.prop(pp, "ed_shadow_color")
        col.prop(pp, "ed_kernel")
        col.prop(pp, "ed_exclude_skybox")

        col.separator()
        col.label(text="Silhouette (Depth)")
        col.prop(pp, "ed_contour_thickness")
        col.prop(pp, "ed_depth_threshold")
        col.prop(pp, "ed_depth_view_angle_comp")
        col.prop(pp, "ed_depth_edge_strength")
        col.template_minmax_slider(pp, "ed_depth_remap", text="Depth Remap")
        col.prop(pp, "ed_edge_color")
        if not pp.ed_exclude_skybox:
            col.prop(pp, "ed_sky_edge_thickness")

        col.separator()
        col.label(text="Crease (Normal)")
        col.prop(pp, "ed_detail_thickness")
        col.prop(pp, "ed_normal_threshold")
        col.prop(pp, "ed_normal_edge_strength")
        col.template_minmax_slider(pp, "ed_normal_remap", text="Normal Remap")
        col.prop(pp, "ed_detail_intensity")
        col.prop(pp, "ed_detail_color")

        col.separator()
        col.prop(pp, "ed_use_shadow_edges")
        if pp.ed_use_shadow_edges:
            col.prop(pp, "ed_shadow_edge_thickness")
            col.prop(pp, "ed_shadow_edge_threshold", slider=True)
            col.prop(pp, "ed_shadow_edge_strength")
            col.prop(pp, "ed_shadow_edge_color")


class POST_PROCESSING_PT_edge_detection_advanced(Panel):
    bl_label = "Advanced"
    bl_space_type = 'PROPERTIES'
    bl_region_type = 'WINDOW'
    bl_context = "post_processing"
    bl_parent_id = "POST_PROCESSING_PT_edge_detection"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        return (
            context.scene is not None
            and _is_override_active(context.scene, "EDGE_DETECTION_OUTLINE")
        )

    def draw(self, context):
        pp = context.scene.post_processing
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = pp.use_edge_detection

        col = layout.column(align=True)
        col.prop(pp, "ed_edge_softness")
        if pp.ed_blend_mode == 'REPLACE':
            col.prop(pp, "ed_background_color")
            col.prop(pp, "ed_background_opacity")
            if pp.ed_use_ao:
                col.prop(pp, "ed_ao_radius")
        col.separator()
        col.prop(pp, "ed_fade_start_distance")
        col.prop(pp, "ed_fade_end_distance")
        col.separator()
        col.prop(pp, "ed_edge_jitter")
        col.prop(pp, "ed_edge_noise_scale")
        col.prop(pp, "ed_edge_noise_cutout")
        col.separator()
        col.prop(pp, "ed_scale_with_resolution")
        if pp.ed_scale_with_resolution:
            col.prop(pp, "ed_reference_resolution")


class POST_PROCESSING_PT_film_grain(_OverridePanelBase, Panel):
    bl_label = "Film Grain"
    _override_id = "FILM_GRAIN"
    _toggle_prop = "use_film_grain"

    def draw(self, context):
        pp = context.scene.post_processing
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = pp.use_film_grain

        col = layout.column(align=True)
        col.prop(pp, "fg_type")
        if pp.fg_type == 'CUSTOM':
            sub = col.column(align=True)
            sub.prop(pp, "fg_texture")
        col.prop(pp, "fg_intensity")
        col.prop(pp, "fg_response")
        col.prop(pp, "fg_scale")
        col.prop(pp, "fg_resolution_independent")
        col.prop(pp, "fg_animate")
        sub = col.column(align=True)
        sub.active = pp.fg_animate
        sub.prop(pp, "fg_ignore_timeline")


class POST_PROCESSING_PT_indirect_lighting_controller(_OverridePanelBase, Panel):
    bl_label = "Indirect Lighting Controller"
    _override_id = "INDIRECT_LIGHTING_CONTROLLER"
    _toggle_prop = "use_indirect_lighting_controller"

    def draw(self, context):
        pp = context.scene.post_processing
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        cycles_active = _is_cycles_actually_active(context)
        if cycles_active:
            layout.label(text="Cycles is on, EEVEE required.", icon='INFO')

        col = layout.column(align=True)
        col.active = pp.use_indirect_lighting_controller and not cycles_active
        col.prop(pp, "ilc_indirect_diffuse_multiplier")
        col.prop(pp, "ilc_reflection_lighting_multiplier")
        col.prop(pp, "ilc_reflection_probe_intensity_multiplier")


class POST_PROCESSING_PT_rt_settings(_OverridePanelBase, Panel):
    bl_label = "Ray Tracing Settings"
    bl_options = {'DEFAULT_CLOSED'}
    _override_id = "RT_SETTINGS"
    _toggle_prop = "use_rt_settings"

    def draw(self, context):
        layout = self.layout
        if _is_cycles_actually_active(context):
            box = layout.box()
            box.label(text="Cycles is on, EEVEE required.", icon='INFO')
            return
        pp = context.scene.post_processing
        layout.use_property_split = True
        layout.use_property_decorate = False
        col = layout.column(align=True)
        col.active = pp.use_rt_settings
        col.prop(pp, "rt_ray_bias")
        col.prop(pp, "rt_max_distance")
        col.prop(pp, "rt_gi_clamp")
        col.prop(pp, "rt_cull_backfaces")


class POST_PROCESSING_PT_rt_ambient_occlusion(_OverridePanelBase, Panel):
    bl_label = "Ray Traced Ambient Occlusion"
    bl_options = {'DEFAULT_CLOSED'}
    _override_id = "RT_AMBIENT_OCCLUSION"
    _toggle_prop = "use_rtao"

    def draw(self, context):
        layout = self.layout
        if _is_cycles_actually_active(context):
            box = layout.box()
            box.label(text="Cycles is on, EEVEE required.", icon='INFO')
            return
        pp = context.scene.post_processing
        if pp.use_rtao and pp.use_ssao:
            box = layout.box()
            box.label(text="Overrides Screen Space Ambient Occlusion.", icon='INFO')
        if (
            pp.use_rtao
            and pp.use_dlss_rr
            and pp.dlss_rr_bypass_denoisers
            and not context.scene.eevee.use_raytracing
        ):
            box = layout.box()
            box.label(text="Denoise bypassed by Ray Reconstruction.", icon='INFO')
        layout.use_property_split = True
        layout.use_property_decorate = False
        col = layout.column(align=True)
        col.active = pp.use_rtao
        col.prop(pp, "rtao_intensity")
        col.prop(pp, "rtao_max_length")
        col.prop(pp, "rtao_direct_lighting_strength")
        col.prop(pp, "rtao_specular_occlusion")
        col.prop(pp, "rtao_sample_count")
        col.prop(pp, "rtao_full_resolution")
        col.prop(pp, "rtao_denoise")
        col.prop(pp, "rtao_debug")


class POST_PROCESSING_PT_rt_ambient_occlusion_advanced(PostProcessingButtonsPanel, Panel):
    bl_label = "Advanced"
    bl_parent_id = "POST_PROCESSING_PT_rt_ambient_occlusion"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        return (
            _is_override_active(context.scene, "RT_AMBIENT_OCCLUSION")
            and not _is_cycles_actually_active(context)
        )

    def draw(self, context):
        layout = self.layout
        pp = context.scene.post_processing
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = pp.use_rtao
        col = layout.column(align=True)
        sub = col.column(align=True)
        sub.active = pp.rtao_denoise
        sub.prop(pp, "rtao_denoiser_radius")
        sub.prop(pp, "rtao_svgf_iterations")
        col.prop(pp, "rtao_temporal_accumulation")
        col.prop(pp, "rtao_progressive")
        col.prop(pp, "rtao_power")
        col.prop(pp, "rtao_normal_bias")


class POST_PROCESSING_PT_ssao(_OverridePanelBase, Panel):
    bl_label = "Screen Space Ambient Occlusion"
    bl_idname = "POST_PROCESSING_PT_ssao"
    bl_options = {'DEFAULT_CLOSED'}
    _override_id = "SCREEN_SPACE_AMBIENT_OCCLUSION"
    _toggle_prop = "use_ssao"

    def draw(self, context):
        layout = self.layout
        if _is_cycles_actually_active(context):
            box = layout.box()
            box.label(text="Cycles is on, EEVEE required.", icon='INFO')
            return
        pp = context.scene.post_processing
        if pp.use_ssao and pp.use_rtao:
            box = layout.box()
            box.alert = True
            box.label(text="Bypassed: Ray Traced Ambient Occlusion is active.", icon='ERROR')
        layout.use_property_split = True
        layout.use_property_decorate = False
        col = layout.column(align=True)
        col.active = pp.use_ssao and not pp.use_rtao
        col.prop(pp, "ssao_mode")
        col.prop(pp, "ssao_intensity")
        col.prop(pp, "ssao_radius")
        col.prop(pp, "ssao_direct_lighting_strength")
        col.prop(pp, "ssao_specular_occlusion")
        col.prop(pp, "ssao_direction_count")
        col.prop(pp, "ssao_step_count")
        col.prop(pp, "ssao_temporal_accumulation")
        sub_prog = col.column(align=True)
        sub_prog.active = pp.ssao_temporal_accumulation
        sub_prog.prop(pp, "ssao_progressive")
        if pp.ssao_progressive:
            sub_prog.prop(pp, "ssao_max_accum_samples")
        col.prop(pp, "ssao_denoise")
        col.prop(pp, "ssao_debug")


class POST_PROCESSING_PT_ssao_advanced(PostProcessingButtonsPanel, Panel):
    bl_label = "Advanced"
    bl_idname = "POST_PROCESSING_PT_ssao_advanced"
    bl_parent_id = "POST_PROCESSING_PT_ssao"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        return (
            _is_override_active(context.scene, "SCREEN_SPACE_AMBIENT_OCCLUSION")
            and not _is_cycles_actually_active(context)
        )

    def draw(self, context):
        layout = self.layout
        pp = context.scene.post_processing
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = pp.use_ssao and not pp.use_rtao
        col = layout.column(align=True)
        col.prop(pp, "ssao_full_resolution")
        sub = col.column(align=True)
        sub.active = pp.ssao_denoise
        sub.prop(pp, "ssao_denoiser_radius")
        sub.prop(pp, "ssao_svgf_iterations")
        col.prop(pp, "ssao_thickness")
        col.prop(pp, "ssao_angle_bias")
        col.prop(pp, "ssao_power")
        col.prop(pp, "ssao_normal_bias")


class POST_PROCESSING_PT_ssbn(_OverridePanelBase, Panel):
    bl_label = "Screen Space Bent Normals"
    bl_idname = "POST_PROCESSING_PT_ssbn"
    bl_options = {'DEFAULT_CLOSED'}
    _override_id = "SCREEN_SPACE_BENT_NORMALS"
    _toggle_prop = "use_ssbn"

    def draw(self, context):
        layout = self.layout
        if _is_cycles_actually_active(context):
            box = layout.box()
            box.label(text="Cycles is on, EEVEE required.", icon='INFO')
            return
        pp = context.scene.post_processing
        shared_rtao = bool(pp.use_rtao and pp.rtao_intensity > 1e-4)
        shared_ssao = bool(not shared_rtao and pp.use_ssao and pp.ssao_intensity > 1e-4)
        if pp.use_ssbn and (shared_rtao or shared_ssao):
            box = layout.box()
            src_lbl = "Ray Traced AO" if shared_rtao else "Screen Space AO"
            box.label(text=f"Sharing active {src_lbl} trace pass (zero extra trace cost).", icon='INFO')
        layout.use_property_split = True
        layout.use_property_decorate = False
        col = layout.column(align=True)
        col.active = pp.use_ssbn
        col.prop(pp, "ssbn_indirect_diffuse")
        col.prop(pp, "ssbn_specular_probe")
        col.prop(pp, "ssbn_specular_occlusion")
        col.prop(pp, "ssbn_direct_micro_shadows")
        if not (shared_rtao or shared_ssao):
            col.separator()
            col.prop(pp, "ssbn_mode")
            col.prop(pp, "ssbn_radius")
            col.prop(pp, "ssbn_direction_count")
            col.prop(pp, "ssbn_step_count")
            col.prop(pp, "ssbn_temporal_accumulation")
            sub_prog = col.column(align=True)
            sub_prog.active = pp.ssbn_temporal_accumulation
            sub_prog.prop(pp, "ssbn_progressive")
            if pp.ssbn_progressive:
                sub_prog.prop(pp, "ssbn_max_accum_samples")
            col.prop(pp, "ssbn_denoise")
        col.prop(pp, "ssbn_debug")


class POST_PROCESSING_PT_ssbn_advanced(PostProcessingButtonsPanel, Panel):
    bl_label = "Advanced"
    bl_idname = "POST_PROCESSING_PT_ssbn_advanced"
    bl_parent_id = "POST_PROCESSING_PT_ssbn"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        return (
            _is_override_active(context.scene, "SCREEN_SPACE_BENT_NORMALS")
            and not _is_cycles_actually_active(context)
        )

    def draw(self, context):
        layout = self.layout
        pp = context.scene.post_processing
        shared_rtao = bool(pp.use_rtao and pp.rtao_intensity > 1e-4)
        shared_ssao = bool(not shared_rtao and pp.use_ssao and pp.ssao_intensity > 1e-4)
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = pp.use_ssbn
        col = layout.column(align=True)
        col.prop(pp, "ssbn_power")
        if not (shared_rtao or shared_ssao):
            col.prop(pp, "ssbn_full_resolution")
            sub = col.column(align=True)
            sub.active = pp.ssbn_denoise
            sub.prop(pp, "ssbn_denoiser_radius")
            sub.prop(pp, "ssbn_svgf_iterations")
            col.prop(pp, "ssbn_thickness")
            col.prop(pp, "ssbn_angle_bias")
            col.prop(pp, "ssbn_normal_bias")


class POST_PROCESSING_PT_ssr(_OverridePanelBase, Panel):
    bl_label = "Screen Space Reflections"
    bl_idname = "POST_PROCESSING_PT_ssr"
    bl_options = {'DEFAULT_CLOSED'}
    _override_id = "SCREEN_SPACE_REFLECTIONS"
    _toggle_prop = "use_ssr"

    def draw(self, context):
        layout = self.layout
        if _is_cycles_actually_active(context):
            box = layout.box()
            box.label(text="Cycles is on, EEVEE required.", icon='INFO')
            return
        scene = context.scene
        pp = scene.post_processing
        if pp.use_ssr and pp.use_rtr:
            box = layout.box()
            box.alert = True
            box.label(text="Bypassed: Ray Traced Reflections is active.", icon='ERROR')
        layout.use_property_split = True
        layout.use_property_decorate = False
        col = layout.column(align=True)
        col.active = pp.use_ssr and not pp.use_rtr
        col.prop(pp, "ssr_mode")
        col.prop(pp, "ssr_intensity")
        col.prop(pp, "ssr_max_roughness")
        col.prop(pp, "ssr_max_distance")
        if pp.ssr_mode != 'PERFORMANCE':
            col.prop(pp, "ssr_sample_count")
        col.prop(pp, "ssr_max_steps")
        col.prop(pp, "ssr_multi_bounce")
        col.prop(pp, "ssr_reflect_sky")
        col.prop(pp, "ssr_temporal_accumulation")
        sub_prog = col.column(align=True)
        sub_prog.active = pp.ssr_temporal_accumulation
        sub_prog.prop(pp, "ssr_progressive")
        if pp.ssr_progressive:
            sub_prog.prop(pp, "ssr_max_accum_samples")
        col.prop(pp, "ssr_denoise")
        col.prop(pp, "ssr_debug")


class POST_PROCESSING_PT_ssr_advanced(PostProcessingButtonsPanel, Panel):
    bl_label = "Advanced"
    bl_idname = "POST_PROCESSING_PT_ssr_advanced"
    bl_parent_id = "POST_PROCESSING_PT_ssr"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        return (
            _is_override_active(context.scene, "SCREEN_SPACE_REFLECTIONS")
            and not _is_cycles_actually_active(context)
        )

    def draw(self, context):
        layout = self.layout
        pp = context.scene.post_processing
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = pp.use_ssr and not pp.use_rtr
        col = layout.column(align=True)
        col.prop(pp, "ssr_full_resolution")
        sub = col.column(align=True)
        sub.active = pp.ssr_denoise
        sub.prop(pp, "ssr_denoiser_radius")
        sub.prop(pp, "ssr_svgf_iterations")
        col.prop(pp, "ssr_thickness")
        col.prop(pp, "ssr_edge_fade")
        col.prop(pp, "ssr_clamp_value")
        col.prop(pp, "ssr_ambient_probe_dimmer")
        col.prop(pp, "ssr_normal_bias")


class POST_PROCESSING_PT_rt_shadows(_OverridePanelBase, Panel):
    bl_label = "Ray Traced Shadows"
    bl_options = {'DEFAULT_CLOSED'}
    _override_id = "RT_SHADOWS"
    _toggle_prop = "use_rt_shadows"

    def draw(self, context):
        layout = self.layout
        if _is_cycles_actually_active(context):
            box = layout.box()
            box.label(text="Cycles is on, EEVEE required.", icon='INFO')
            return
        pp = context.scene.post_processing
        if pp.use_rt_shadows and pp.use_rtdi:
            box = layout.box()
            box.alert = True
            box.label(text="Bypassed: Direct Illumination traces shadows.", icon='ERROR')
        elif (
            pp.use_rt_shadows
            and pp.use_dlss_rr
            and pp.dlss_rr_bypass_denoisers
            and not context.scene.eevee.use_raytracing
        ):
            box = layout.box()
            box.label(text="Denoise bypassed by Ray Reconstruction.", icon='INFO')
        layout.use_property_split = True
        layout.use_property_decorate = False
        col = layout.column(align=True)
        col.active = pp.use_rt_shadows and not pp.use_rtdi
        col.prop(pp, "rts_sample_count")
        col.prop(pp, "rts_source_radius_scale")
        col.prop(pp, "rts_affect_sun")
        col.prop(pp, "rts_affect_punctual")
        col.prop(pp, "rts_affect_area")
        col.prop(pp, "rts_denoise")


class POST_PROCESSING_PT_rt_shadows_advanced(PostProcessingButtonsPanel, Panel):
    bl_label = "Advanced"
    bl_parent_id = "POST_PROCESSING_PT_rt_shadows"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        return (
            _is_override_active(context.scene, "RT_SHADOWS")
            and not _is_cycles_actually_active(context)
        )

    def draw(self, context):
        layout = self.layout
        pp = context.scene.post_processing
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = pp.use_rt_shadows
        col = layout.column(align=True)
        sub = col.column(align=True)
        sub.active = pp.rts_denoise
        sub.prop(pp, "rts_denoiser_radius")
        col.prop(pp, "rts_temporal_accumulation")
        col.prop(pp, "rts_progressive")
        col.prop(pp, "rts_normal_bias")
        col.prop(pp, "rts_max_distance")


class POST_PROCESSING_PT_rt_reflections(_OverridePanelBase, Panel):
    bl_label = "Ray Traced Reflections"
    bl_options = {'DEFAULT_CLOSED'}
    _override_id = "RT_REFLECTIONS"
    _toggle_prop = "use_rtr"

    def draw(self, context):
        layout = self.layout
        if _is_cycles_actually_active(context):
            box = layout.box()
            box.label(text="Cycles is on, EEVEE required.", icon='INFO')
            return
        scene = context.scene
        pp = scene.post_processing
        if pp.use_rtr and pp.use_ssr:
            box = layout.box()
            box.label(text="Overrides Screen Space Reflections.", icon='INFO')
        if pp.use_rtr and scene.eevee.use_raytracing:
            box = layout.box()
            box.alert = True
            box.label(text="Conflicts with Screen Space Ray Tracing.", icon='ERROR')
        if (
            pp.use_rtr
            and pp.use_dlss_rr
            and pp.dlss_rr_bypass_denoisers
            and not scene.eevee.use_raytracing
        ):
            box = layout.box()
            box.label(text="Denoise bypassed by Ray Reconstruction.", icon='INFO')
        layout.use_property_split = True
        layout.use_property_decorate = False
        col = layout.column(align=True)
        col.active = pp.use_rtr
        col.prop(pp, "rtr_mode")
        col.prop(pp, "rtr_intensity")
        col.prop(pp, "rtr_max_roughness")
        col.prop(pp, "rtr_max_length")
        col.prop(pp, "rtr_restir")
        if pp.rtr_mode == 'QUALITY':
            col.prop(pp, "rtr_sample_count")
            col.prop(pp, "rtr_bounce_count")
        else:
            col.prop(pp, "rtr_full_resolution")
        col.prop(pp, "rtr_denoise")
        col.prop(pp, "rtr_debug")


class POST_PROCESSING_PT_rt_reflections_advanced(PostProcessingButtonsPanel, Panel):
    bl_label = "Advanced"
    bl_parent_id = "POST_PROCESSING_PT_rt_reflections"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        return (
            _is_override_active(context.scene, "RT_REFLECTIONS")
            and not _is_cycles_actually_active(context)
        )

    def draw(self, context):
        layout = self.layout
        pp = context.scene.post_processing
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = pp.use_rtr
        col = layout.column(align=True)
        sub = col.column(align=True)
        sub.active = pp.rtr_denoise
        sub.prop(pp, "rtr_denoiser_radius")
        sub.prop(pp, "rtr_svgf_iterations")
        col.prop(pp, "rtr_temporal_accumulation")
        col.prop(pp, "rtr_progressive")
        col.prop(pp, "rtr_shader_displacement")
        col.prop(pp, "rtr_clamp_value")
        col.prop(pp, "rtr_ambient_probe_dimmer")
        col.prop(pp, "rtr_normal_bias")


class POST_PROCESSING_PT_rt_direct_illumination(_OverridePanelBase, Panel):
    bl_label = "Direct Illumination"
    bl_idname = "POST_PROCESSING_PT_rt_direct_illumination"
    bl_options = {'DEFAULT_CLOSED'}
    _override_id = "RT_DIRECT_ILLUMINATION"
    _toggle_prop = "use_rtdi"

    def draw(self, context):
        layout = self.layout
        if _is_cycles_actually_active(context):
            box = layout.box()
            box.label(text="Cycles is on, EEVEE required.", icon='INFO')
            return
        pp = context.scene.post_processing
        if pp.use_rtdi and pp.use_rt_shadows:
            box = layout.box()
            box.alert = True
            box.label(text="Ray Traced Shadows override is redundant and bypassed.", icon='ERROR')
        if (
            pp.use_rtdi
            and pp.use_dlss_rr
            and pp.dlss_rr_bypass_denoisers
            and not context.scene.eevee.use_raytracing
        ):
            box = layout.box()
            box.label(text="Denoise bypassed by Ray Reconstruction.", icon='INFO')
        layout.use_property_split = True
        layout.use_property_decorate = False
        col = layout.column(align=True)
        col.active = pp.use_rtdi
        col.prop(pp, "rtdi_intensity")
        col.prop(pp, "rtdi_sample_count")
        col.prop(pp, "rtdi_emissive_lights")
        sub = col.column(align=True)
        sub.active = pp.rtdi_emissive_lights
        sub.prop(pp, "rtdi_restir")
        sub.prop(pp, "rtdi_emissive_samples")
        col.prop(pp, "rtdi_source_radius_scale")
        col.prop(pp, "rtdi_debug")


class POST_PROCESSING_PT_rt_direct_illumination_advanced(PostProcessingButtonsPanel, Panel):
    bl_label = "Advanced"
    bl_idname = "POST_PROCESSING_PT_rt_direct_illumination_advanced"
    bl_parent_id = "POST_PROCESSING_PT_rt_direct_illumination"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        return (
            _is_override_active(context.scene, "RT_DIRECT_ILLUMINATION")
            and not _is_cycles_actually_active(context)
        )

    def draw(self, context):
        layout = self.layout
        pp = context.scene.post_processing
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = pp.use_rtdi
        col = layout.column(align=True)
        col.prop(pp, "rtdi_full_resolution")
        col.prop(pp, "rtdi_denoise")
        sub = col.column(align=True)
        sub.active = pp.rtdi_denoise
        sub.prop(pp, "rtdi_denoiser_radius")
        sub.prop(pp, "rtdi_svgf_iterations")
        col.prop(pp, "rtdi_temporal_accumulation")
        col.prop(pp, "rtdi_progressive")
        col.prop(pp, "rtdi_clamp_value")
        col.prop(pp, "rtdi_max_distance")
        col.prop(pp, "rtdi_normal_bias")


class POST_PROCESSING_OT_dlss_rr_reset_history(bpy.types.Operator):
    bl_idname = "post_processing.dlss_rr_reset_history"
    bl_label = "Reset History"
    bl_description = "Flush DLSS Ray Reconstruction temporal history on the next frame"
    bl_options = {'INTERNAL'}

    def execute(self, context):
        pp = context.scene.post_processing
        pp.dlss_rr_reset_counter = int(pp.dlss_rr_reset_counter) + 1
        _tag_redraw_context(context)
        return {'FINISHED'}


class POST_PROCESSING_PT_rt_ray_reconstruction(_OverridePanelBase, Panel):
    bl_label = "Ray Reconstruction"
    bl_idname = "POST_PROCESSING_PT_rt_ray_reconstruction"
    bl_options = {'DEFAULT_CLOSED'}
    _override_id = "RT_RAY_RECONSTRUCTION"
    _toggle_prop = "use_dlss_rr"

    def draw(self, context):
        layout = self.layout
        if _is_cycles_actually_active(context):
            box = layout.box()
            box.label(text="Cycles is on, EEVEE required.", icon='INFO')
            return
        scene = context.scene
        pp = scene.post_processing
        ssrt_on = bool(scene.eevee.use_raytracing)
        if pp.use_dlss_rr and ssrt_on:
            box = layout.box()
            box.alert = True
            box.label(text="Disabled: not supported with Screen Space RT.", icon='ERROR')
        elif pp.use_dlss_rr and not (
            pp.use_rtao or pp.use_rt_shadows or pp.use_rtdi or pp.use_rtr or pp.use_rtgi
        ):
            box = layout.box()
            box.label(text="Enable at least one Ray Tracing effect.", icon='INFO')
        layout.use_property_split = True
        layout.use_property_decorate = False
        col = layout.column(align=True)
        col.active = pp.use_dlss_rr and not ssrt_on
        col.prop(pp, "dlss_rr_quality")
        col.prop(pp, "dlss_rr_preset")
        col.prop(pp, "dlss_rr_bypass_denoisers")


class POST_PROCESSING_PT_rt_ray_reconstruction_advanced(PostProcessingButtonsPanel, Panel):
    bl_label = "Advanced"
    bl_idname = "POST_PROCESSING_PT_rt_ray_reconstruction_advanced"
    bl_parent_id = "POST_PROCESSING_PT_rt_ray_reconstruction"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        return (
            _is_override_active(context.scene, "RT_RAY_RECONSTRUCTION")
            and not _is_cycles_actually_active(context)
        )

    def draw(self, context):
        layout = self.layout
        pp = context.scene.post_processing
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = pp.use_dlss_rr and not context.scene.eevee.use_raytracing
        col = layout.column(align=True)
        col.prop(pp, "dlss_rr_use_hit_dist")
        col.operator("post_processing.dlss_rr_reset_history", icon='FILE_REFRESH')


class POST_PROCESSING_PT_rt_global_illumination(_OverridePanelBase, Panel):
    bl_label = "Ray Traced Global Illumination"
    bl_options = {'DEFAULT_CLOSED'}
    _override_id = "RT_GLOBAL_ILLUMINATION"
    _toggle_prop = "use_rtgi"

    def draw(self, context):
        layout = self.layout
        if _is_cycles_actually_active(context):
            box = layout.box()
            box.label(text="Cycles is on, EEVEE required.", icon='INFO')
            return
        scene = context.scene
        pp = scene.post_processing
        if pp.use_rtgi and scene.eevee.use_raytracing:
            box = layout.box()
            box.alert = True
            box.label(text="Conflicts with Screen Space Ray Tracing.", icon='ERROR')
        if (
            pp.use_rtgi
            and pp.use_dlss_rr
            and pp.dlss_rr_bypass_denoisers
            and not scene.eevee.use_raytracing
        ):
            box = layout.box()
            box.label(text="Denoise bypassed by Ray Reconstruction.", icon='INFO')
        layout.use_property_split = True
        layout.use_property_decorate = False
        col = layout.column(align=True)
        col.active = pp.use_rtgi
        col.prop(pp, "rtgi_mode")
        col.prop(pp, "rtgi_intensity")
        col.prop(pp, "rtgi_max_length")
        col.prop(pp, "rtgi_restir")
        col.prop(pp, "rtgi_sample_count")
        col.prop(pp, "rtgi_bounce_count")
        if pp.rtgi_mode != 'QUALITY':
            col.prop(pp, "rtgi_full_resolution")
        col.prop(pp, "rtgi_denoise")
        col.prop(pp, "rtgi_debug")


class POST_PROCESSING_PT_rt_global_illumination_advanced(PostProcessingButtonsPanel, Panel):
    bl_label = "Advanced"
    bl_parent_id = "POST_PROCESSING_PT_rt_global_illumination"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        return (
            _is_override_active(context.scene, "RT_GLOBAL_ILLUMINATION")
            and not _is_cycles_actually_active(context)
        )

    def draw(self, context):
        layout = self.layout
        pp = context.scene.post_processing
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = pp.use_rtgi
        col = layout.column(align=True)
        sub = col.column(align=True)
        sub.active = pp.rtgi_denoise
        sub.prop(pp, "rtgi_denoiser_radius")
        sub.prop(pp, "rtgi_svgf_iterations")
        col.prop(pp, "rtgi_temporal_accumulation")
        col.prop(pp, "rtgi_progressive")
        col.prop(pp, "rtgi_clamp_value")
        col.prop(pp, "rtgi_ambient_probe_dimmer")
        col.prop(pp, "rtgi_normal_bias")


classes = (
    ScenePostProcessingSettings,
    DuPostProcessProfile,
    POST_PROCESSING_OT_profile_new,
    POST_PROCESSING_OT_profile_unlink,
    POST_PROCESSING_OT_profile_mark_asset,
    POST_PROCESSING_OT_add_override,
    POST_PROCESSING_OT_remove_override,
    POST_PROCESSING_OT_reset_override,
    POST_PROCESSING_MT_add_lighting,
    POST_PROCESSING_MT_add_ray_tracing,
    POST_PROCESSING_MT_add_rendering,
    POST_PROCESSING_MT_add_post_processing,
    POST_PROCESSING_MT_add_override,
    POST_PROCESSING_PT_rt_settings,
    POST_PROCESSING_PT_rt_ambient_occlusion,
    POST_PROCESSING_PT_rt_ambient_occlusion_advanced,
    POST_PROCESSING_PT_rt_shadows,
    POST_PROCESSING_PT_rt_shadows_advanced,
    POST_PROCESSING_PT_rt_direct_illumination,
    POST_PROCESSING_PT_rt_direct_illumination_advanced,
    POST_PROCESSING_OT_dlss_rr_reset_history,
    POST_PROCESSING_PT_rt_ray_reconstruction,
    POST_PROCESSING_PT_rt_ray_reconstruction_advanced,
    POST_PROCESSING_PT_rt_reflections,
    POST_PROCESSING_PT_rt_reflections_advanced,
    POST_PROCESSING_PT_rt_global_illumination,
    POST_PROCESSING_PT_rt_global_illumination_advanced,
    POST_PROCESSING_PT_volume_header,
    POST_PROCESSING_PT_bloom,
    POST_PROCESSING_PT_chromatic_aberration,
    POST_PROCESSING_PT_color_adjustments,
    POST_PROCESSING_PT_curves,
    POST_PROCESSING_PT_depth_of_field,
    POST_PROCESSING_PT_pass_debug,
    POST_PROCESSING_PT_pass_debug_advanced,
    POST_PROCESSING_PT_virtual_geometry,
    POST_PROCESSING_PT_virtual_geometry_advanced,
    POST_PROCESSING_PT_edge_detection,
    POST_PROCESSING_PT_edge_detection_advanced,
    POST_PROCESSING_PT_edge_fusion,
    POST_PROCESSING_PT_edge_fusion_advanced,
    POST_PROCESSING_PT_eevee_ssrt_presets,
    POST_PROCESSING_PT_eevee_ssrt,
    POST_PROCESSING_PT_eevee_ssrt_screen_trace,
    POST_PROCESSING_PT_eevee_ssrt_fast_gi,
    POST_PROCESSING_PT_eevee_ssrt_denoise,
    POST_PROCESSING_PT_ssao,
    POST_PROCESSING_PT_ssao_advanced,
    POST_PROCESSING_PT_ssbn,
    POST_PROCESSING_PT_ssbn_advanced,
    POST_PROCESSING_PT_ssr,
    POST_PROCESSING_PT_ssr_advanced,
    POST_PROCESSING_PT_film_grain,
    POST_PROCESSING_PT_indirect_lighting_controller,
    POST_PROCESSING_PT_lift_gamma_gain,
    POST_PROCESSING_PT_motion_blur,
    POST_PROCESSING_PT_motion_blur_curve,
    POST_PROCESSING_PT_screen_space_lens_flare,
    POST_PROCESSING_PT_shadows_midtones_highlights,
    POST_PROCESSING_PT_sharpening_tools,
    POST_PROCESSING_PT_split_toning,
    POST_PROCESSING_PT_tonemapping,
    POST_PROCESSING_PT_tonemapping_advanced,
    POST_PROCESSING_PT_vignette,
    POST_PROCESSING_PT_white_balance,
)


_dynamic_custom_pass_classes = []


def _cp_make_prop(pdef):
    ptype = str(pdef.get("type", "FLOAT")).upper()
    name = str(pdef.get("name", pdef.get("id", "Param")))
    desc = str(pdef.get("description", ""))
    if ptype == "INT":
        kw = dict(name=name, description=desc, default=int(pdef.get("default", 0)), update=_on_pp_prop_update)
        if "min" in pdef:
            kw["min"] = int(pdef["min"])
        if "max" in pdef:
            kw["max"] = int(pdef["max"])
        return IntProperty(**kw)
    if ptype == "BOOL":
        return BoolProperty(name=name, description=desc, default=bool(pdef.get("default", False)), update=_on_pp_prop_update)
    if ptype == "ENUM":
        items = []
        for idx, item in enumerate(pdef.get("items", [])):
            if isinstance(item, dict):
                items.append((str(item["id"]), str(item.get("name", item["id"])), str(item.get("description", "")), int(item.get("value", idx))))
            elif isinstance(item, (list, tuple)) and len(item) >= 2:
                items.append((str(item[0]), str(item[1]), str(item[2]) if len(item) > 2 else "", int(item[3]) if len(item) > 3 else idx))
        if not items:
            items = [('DEFAULT', "Default", "", 0)]
        def_idx = int(pdef.get("default", 0))
        def_id = next((it[0] for it in items if it[3] == def_idx), items[0][0])
        return EnumProperty(name=name, description=desc, items=items, default=def_id, update=_on_pp_prop_update)
    if ptype == "MINMAX":
        dv = pdef.get("default", [0.0, 1.0])
        return FloatVectorProperty(
            name=name,
            description=desc,
            size=2,
            min=float(pdef.get("min", 0.0)),
            max=float(pdef.get("max", 1.0)),
            default=(float(dv[0]), float(dv[1])),
            precision=int(pdef.get("precision", 2)),
            update=_on_pp_prop_update,
        )
    if ptype == "COLOR":
        dv = pdef.get("default", [1.0, 1.0, 1.0])
        return FloatVectorProperty(
            name=name,
            description=desc,
            subtype='COLOR',
            size=3,
            min=0.0,
            max=1.0,
            default=(float(dv[0]), float(dv[1]), float(dv[2])),
            update=_on_pp_prop_update,
        )
    if ptype == "VEC2":
        dv = pdef.get("default", [0.0, 0.0])
        return FloatVectorProperty(name=name, description=desc, size=2, default=(float(dv[0]), float(dv[1])), update=_on_pp_prop_update)
    if ptype == "VEC3":
        dv = pdef.get("default", [0.0, 0.0, 0.0])
        return FloatVectorProperty(name=name, description=desc, size=3, default=(float(dv[0]), float(dv[1]), float(dv[2])), update=_on_pp_prop_update)
    if ptype == "VEC4":
        dv = pdef.get("default", [0.0, 0.0, 0.0, 1.0])
        return FloatVectorProperty(name=name, description=desc, size=4, default=(float(dv[0]), float(dv[1]), float(dv[2]), float(dv[3])), update=_on_pp_prop_update)
    kw = dict(name=name, description=desc, default=float(pdef.get("default", 0.0)), update=_on_pp_prop_update)
    if "min" in pdef:
        kw["min"] = float(pdef["min"])
    if "max" in pdef:
        kw["max"] = float(pdef["max"])
    if "soft_min" in pdef:
        kw["soft_min"] = float(pdef["soft_min"])
    if "soft_max" in pdef:
        kw["soft_max"] = float(pdef["soft_max"])
    if "precision" in pdef:
        kw["precision"] = int(pdef["precision"])
    if "subtype" in pdef:
        kw["subtype"] = str(pdef["subtype"])
    return FloatProperty(**kw)


def _cp_draw_param(col, pp, prop_name, pdef):
    ptype = str(pdef.get("type", "FLOAT")).upper()
    if ptype == "MINMAX":
        col.template_minmax_slider(pp, prop_name, text=str(pdef.get("name", prop_name)))
    else:
        col.prop(pp, prop_name)


def reload_custom_pass_ui():
    """Scan `<program_dir>/5.3/custom_passes/*.json` and register dynamic UI panels & props."""
    import json
    from pathlib import Path
    from bpy.utils import register_class, unregister_class

    for cls in list(_dynamic_custom_pass_classes):
        try:
            unregister_class(cls)
        except Exception:
            pass
    _dynamic_custom_pass_classes.clear()

    for oid in [k for k, v in VOLUME_OVERRIDE_SPECS.items() if v.get("_is_custom_pass")]:
        del VOLUME_OVERRIDE_SPECS[oid]

    cp_dir = Path(bpy.app.binary_path).parent / "5.3" / "custom_passes"
    if not cp_dir.is_dir():
        return 0

    count = 0
    for json_path in sorted(cp_dir.glob("*.json")):
        try:
            data = json.loads(json_path.read_text(encoding="utf-8"))
        except Exception:
            continue
        oid = str(data.get("id", "")).strip()
        if not oid:
            continue
        cid = oid.lower()
        toggle_prop = f"cp_{cid}_enabled"
        params = list(data.get("params", []))

        defaults = {}
        setattr(
            ScenePostProcessingSettings,
            toggle_prop,
            BoolProperty(name=str(data.get("label", oid)), default=False, update=_on_pp_prop_update),
        )
        main_params = []
        adv_params = []
        for pdef in params:
            pid = str(pdef.get("id", "")).strip()
            if not pid:
                continue
            prop_name = f"cp_{cid}_{pid}"
            setattr(ScenePostProcessingSettings, prop_name, _cp_make_prop(pdef))
            ptype = str(pdef.get("type", "FLOAT")).upper()
            if ptype == "INT":
                defaults[prop_name] = int(pdef.get("default", 0))
            elif ptype == "BOOL":
                defaults[prop_name] = bool(pdef.get("default", False))
            elif ptype == "ENUM":
                items = pdef.get("items", [])
                def_idx = int(pdef.get("default", 0))
                def_id = 'DEFAULT'
                for idx, it in enumerate(items):
                    if isinstance(it, dict) and int(it.get("value", idx)) == def_idx:
                        def_id = str(it["id"])
                        break
                    if isinstance(it, (list, tuple)) and len(it) >= 2 and (int(it[3]) if len(it) > 3 else idx) == def_idx:
                        def_id = str(it[0])
                        break
                defaults[prop_name] = def_id
            elif ptype in {"MINMAX", "VEC2", "COLOR", "VEC3", "VEC4"}:
                defaults[prop_name] = tuple(float(x) for x in pdef.get("default", [0.0, 1.0] if ptype in {"MINMAX", "VEC2"} else [1.0, 1.0, 1.0]))
            else:
                defaults[prop_name] = float(pdef.get("default", 0.0))

            if pdef.get("advanced", False):
                adv_params.append((prop_name, pdef))
            else:
                main_params.append((prop_name, pdef))

        stage = str(data.get("stage", "POST_FX")).upper()
        eevee_only = bool(data.get("eevee_only", False)) or (stage == "AFTER_OPAQUE")
        textures = list(data.get("textures", []))
        for tdef in textures:
            tprop = str(tdef.get("prop", "")).strip()
            if not tprop:
                continue
            prop_name = f"cp_{cid}_{tprop}"
            setattr(
                ScenePostProcessingSettings,
                prop_name,
                PointerProperty(
                    name=str(tdef.get("name", tprop)),
                    description=str(tdef.get("description", "Custom pass input image texture")),
                    type=bpy.types.Image,
                    update=_on_pp_prop_update,
                ),
            )
            defaults[prop_name] = None
            tex_pdef = {"type": "IMAGE", "name": str(tdef.get("name", tprop))}
            if tdef.get("advanced", False):
                adv_params.append((prop_name, tex_pdef))
            else:
                main_params.append((prop_name, tex_pdef))

        VOLUME_OVERRIDE_SPECS[oid] = {
            "category": str(data.get("category", "POST_PROCESSING")).upper(),
            "label": str(data.get("label", oid)),
            "description": str(data.get("description", "Custom compute pass")),
            "icon": str(data.get("icon", "SHADERFX")),
            "toggle": toggle_prop,
            "_is_custom_pass": True,
            "_eevee_only": eevee_only,
            "_cp_defaults": defaults,
        }

        panel_id = f"POST_PROCESSING_PT_cp_{cid}"

        def _make_draw(mp, tp, eo):
            def draw(self, context):
                pp = context.scene.post_processing
                layout = self.layout
                layout.use_property_split = True
                layout.use_property_decorate = False
                blocked_by_cycles = eo and _is_cycles_actually_active(context)
                if blocked_by_cycles:
                    layout.label(text="Cycles is on, EEVEE required.", icon='INFO')
                col = layout.column(align=True)
                col.active = getattr(pp, tp, False) and not blocked_by_cycles
                for pn, pd in mp:
                    if pd.get("type") == "IMAGE":
                        col.prop(pp, pn)
                    else:
                        _cp_draw_param(col, pp, pn, pd)
            return draw

        panel_cls = type(
            panel_id,
            (_OverridePanelBase, Panel),
            {
                "bl_idname": panel_id,
                "bl_label": str(data.get("label", oid)),
                "_override_id": oid,
                "_toggle_prop": toggle_prop,
                "draw": _make_draw(main_params, toggle_prop, eevee_only),
            },
        )
        try:
            register_class(panel_cls)
            _dynamic_custom_pass_classes.append(panel_cls)
        except Exception:
            continue

        if adv_params:
            adv_id = f"{panel_id}_advanced"

            def _make_adv_poll(override_id):
                @classmethod
                def poll(cls, context):
                    return context.scene is not None and _is_override_active(context.scene, override_id)
                return poll

            def _make_adv_draw(ap, tp, eo):
                def draw(self, context):
                    pp = context.scene.post_processing
                    layout = self.layout
                    layout.use_property_split = True
                    layout.use_property_decorate = False
                    blocked_by_cycles = eo and _is_cycles_actually_active(context)
                    layout.active = getattr(pp, tp, False) and not blocked_by_cycles
                    col = layout.column(align=True)
                    for pn, pd in ap:
                        if pd.get("type") == "IMAGE":
                            col.prop(pp, pn)
                        else:
                            _cp_draw_param(col, pp, pn, pd)
                return draw

            adv_cls = type(
                adv_id,
                (Panel,),
                {
                    "bl_idname": adv_id,
                    "bl_label": "Advanced",
                    "bl_space_type": 'PROPERTIES',
                    "bl_region_type": 'WINDOW',
                    "bl_context": "post_processing",
                    "bl_parent_id": panel_id,
                    "bl_options": {'DEFAULT_CLOSED'},
                    "poll": _make_adv_poll(oid),
                    "draw": _make_adv_draw(adv_params, toggle_prop, eevee_only),
                },
            )
            try:
                register_class(adv_cls)
                _dynamic_custom_pass_classes.append(adv_cls)
            except Exception:
                pass
        count += 1
    return count


@bpy.app.handlers.persistent
def _on_fg_load_post(_dummy=None):
    _ensure_fg_timer(getattr(bpy, "context", None))


def _poll_pp_profile(_self, nt):
    return nt.bl_idname == "DuPostProcessProfile"


_OVERRIDE_PROP_EXACT = {
    "CHROMATIC_ABERRATION": {"ca_intensity", "ca_max_samples", "ca_mode"},
    "COLOR_ADJUSTMENTS": {"ca_post_exposure", "ca_contrast", "ca_color_filter", "ca_hue_shift", "ca_saturation"},
    "SHARPENING_TOOLS": {
        "st_cas_intensity", "st_cas_radius", "st_enable_lce",
        "st_lce_radius", "st_lce_strength", "st_resolution_independent",
    },
    "SPLIT_TONING": {"st_balance", "st_highlights", "st_shadows"},
}

_OVERRIDE_PROP_PREFIX = {
    "BLOOM": "bloom_",
    "DEPTH_OF_FIELD": "dof_",
    "FILM_GRAIN": "fg_",
    "LIFT_GAMMA_GAIN": "lgg_",
    "SCREEN_SPACE_LENS_FLARE": "lf_",
    "SHADOWS_MIDTONES_HIGHLIGHTS": "smh_",
    "TONEMAPPING": "tm_",
    "VIGNETTE": "vig_",
    "WHITE_BALANCE": "wb_",
    "EDGE_DETECTION_OUTLINE": "ed_",
    "PASS_DEBUG": "pd_",
    "VIRTUAL_GEOMETRY": "vg_",
    "INDIRECT_LIGHTING_CONTROLLER": "ilc_",
    "SCREEN_SPACE_AMBIENT_OCCLUSION": "ssao_",
    "SCREEN_SPACE_BENT_NORMALS": "ssbn_",
    "SCREEN_SPACE_REFLECTIONS": "ssr_",
    "RT_SETTINGS": "rt_",
    "RT_AMBIENT_OCCLUSION": "rtao_",
    "RT_SHADOWS": "rts_",
    "RT_DIRECT_ILLUMINATION": "rtdi_",
    "RT_REFLECTIONS": "rtr_",
    "RT_GLOBAL_ILLUMINATION": "rtgi_",
    "RT_RAY_RECONSTRUCTION": "dlss_rr_",
}


def _pp_prop_belongs_to_override(prop_name, override_id):
    if prop_name in ("rna_type", "name", "tm_unified_mode"):
        return False
    spec = VOLUME_OVERRIDE_SPECS.get(override_id)
    if spec is not None and spec.get("toggle") == prop_name:
        return True
    exact = _OVERRIDE_PROP_EXACT.get(override_id)
    if exact is not None:
        return prop_name in exact
    pfx = _OVERRIDE_PROP_PREFIX.get(override_id)
    if pfx is not None:
        return prop_name.startswith(pfx)
    low = override_id.lower()
    return prop_name == f"use_cp_{low}" or prop_name.startswith(f"cp_{low}_")


def _pp_materialize_override(pp, override_id):
    if pp is None:
        return
    for prop in pp.bl_rna.properties:
        ident = prop.identifier
        if not _pp_prop_belongs_to_override(ident, override_id):
            continue
        if prop.is_readonly:
            continue
        try:
            if ident not in pp.keys():
                val = getattr(pp, ident)
                if prop.type == 'FLOAT' and prop.is_array:
                    setattr(pp, ident, tuple(float(x) for x in val))
                elif prop.type == 'INT' and prop.is_array:
                    setattr(pp, ident, tuple(int(x) for x in val))
                elif prop.type != 'POINTER':
                    setattr(pp, ident, val)
        except Exception:
            pass


def _reset_override_props_on_pp(pp, override_id):
    if pp is None:
        return
    spec = VOLUME_OVERRIDE_SPECS.get(override_id)
    if spec is not None and spec.get("_is_custom_pass"):
        for prop_name, default_val in spec.get("_cp_defaults", {}).items():
            if hasattr(pp, prop_name):
                try:
                    setattr(pp, prop_name, default_val)
                except Exception:
                    pass
        return
    for prop in pp.bl_rna.properties:
        ident = prop.identifier
        if not _pp_prop_belongs_to_override(ident, override_id):
            continue
        if spec is not None and ident == spec.get("toggle"):
            continue
        if prop.is_readonly or prop.type == 'POINTER':
            continue
        try:
            if prop.is_array:
                setattr(pp, ident, tuple(prop.default_array))
            else:
                setattr(pp, ident, prop.default)
        except Exception:
            pass


class _LocalPPSceneProxy:
    def __init__(self, real_scene, ob):
        self._real = real_scene
        self.post_processing = ob.post_processing

    def __getattr__(self, name):
        return getattr(self._real, name)


class _LocalPPContextProxy:
    def __init__(self, real_ctx, ob):
        self._real = real_ctx
        self.scene = _LocalPPSceneProxy(real_ctx.scene, ob)

    def __getattr__(self, name):
        return getattr(self._real, name)


class _LocalPPFakePanel:
    def __init__(self, layout):
        self.layout = layout


def _local_volume_panel_map():
    panel_map = {
        "BLOOM": (POST_PROCESSING_PT_bloom, None),
        "CHROMATIC_ABERRATION": (POST_PROCESSING_PT_chromatic_aberration, None),
        "COLOR_ADJUSTMENTS": (POST_PROCESSING_PT_color_adjustments, None),
        "DEPTH_OF_FIELD": (POST_PROCESSING_PT_depth_of_field, None),
        "FILM_GRAIN": (POST_PROCESSING_PT_film_grain, None),
        "LIFT_GAMMA_GAIN": (POST_PROCESSING_PT_lift_gamma_gain, None),
        "SCREEN_SPACE_LENS_FLARE": (POST_PROCESSING_PT_screen_space_lens_flare, None),
        "SHADOWS_MIDTONES_HIGHLIGHTS": (POST_PROCESSING_PT_shadows_midtones_highlights, None),
        "SHARPENING_TOOLS": (POST_PROCESSING_PT_sharpening_tools, None),
        "SPLIT_TONING": (POST_PROCESSING_PT_split_toning, None),
        "TONEMAPPING": (POST_PROCESSING_PT_tonemapping, POST_PROCESSING_PT_tonemapping_advanced),
        "VIGNETTE": (POST_PROCESSING_PT_vignette, None),
        "WHITE_BALANCE": (POST_PROCESSING_PT_white_balance, None),
        "EDGE_DETECTION_OUTLINE": (POST_PROCESSING_PT_edge_detection, POST_PROCESSING_PT_edge_detection_advanced),
        "PASS_DEBUG": (POST_PROCESSING_PT_pass_debug, POST_PROCESSING_PT_pass_debug_advanced),
        "VIRTUAL_GEOMETRY": (POST_PROCESSING_PT_virtual_geometry, POST_PROCESSING_PT_virtual_geometry_advanced),
        "INDIRECT_LIGHTING_CONTROLLER": (POST_PROCESSING_PT_indirect_lighting_controller, None),
        "SCREEN_SPACE_AMBIENT_OCCLUSION": (POST_PROCESSING_PT_ssao, POST_PROCESSING_PT_ssao_advanced),
        "SCREEN_SPACE_BENT_NORMALS": (POST_PROCESSING_PT_ssbn, POST_PROCESSING_PT_ssbn_advanced),
        "SCREEN_SPACE_REFLECTIONS": (POST_PROCESSING_PT_ssr, POST_PROCESSING_PT_ssr_advanced),
        "RT_SETTINGS": (POST_PROCESSING_PT_rt_settings, None),
        "RT_AMBIENT_OCCLUSION": (POST_PROCESSING_PT_rt_ambient_occlusion, POST_PROCESSING_PT_rt_ambient_occlusion_advanced),
        "RT_SHADOWS": (POST_PROCESSING_PT_rt_shadows, POST_PROCESSING_PT_rt_shadows_advanced),
        "RT_DIRECT_ILLUMINATION": (POST_PROCESSING_PT_rt_direct_illumination, POST_PROCESSING_PT_rt_direct_illumination_advanced),
        "RT_REFLECTIONS": (POST_PROCESSING_PT_rt_reflections, POST_PROCESSING_PT_rt_reflections_advanced),
        "RT_GLOBAL_ILLUMINATION": (POST_PROCESSING_PT_rt_global_illumination, POST_PROCESSING_PT_rt_global_illumination_advanced),
        "RT_RAY_RECONSTRUCTION": (POST_PROCESSING_PT_rt_ray_reconstruction, POST_PROCESSING_PT_rt_ray_reconstruction_advanced),
    }
    # Add dynamic Custom Passes
    cp_by_id = {}
    for cls in _dynamic_custom_pass_classes:
        oid = getattr(cls, "_override_id", None)
        if oid:
            cp_by_id[oid] = [cls, None]
    for cls in _dynamic_custom_pass_classes:
        parent_id = getattr(cls, "bl_parent_id", "")
        if parent_id:
            for oid, pair in cp_by_id.items():
                if getattr(pair[0], "bl_idname", "") == parent_id:
                    pair[1] = cls
    for oid, pair in cp_by_id.items():
        panel_map[oid] = (pair[0], pair[1])
    return panel_map


def draw_local_volume_overrides(layout, context, ob):
    if ob is None or not hasattr(ob, "post_processing"):
        return
    raw = ob.get(_OVERRIDES_PROP, "")
    active_ids = [
        tok for tok in str(raw).split(",")
        if tok in VOLUME_OVERRIDE_SPECS and VOLUME_OVERRIDE_SPECS[tok].get("toggle")
    ]
    if not active_ids:
        return

    pp = ob.post_processing
    proxy_ctx = _LocalPPContextProxy(context, ob)
    panel_map = _local_volume_panel_map()

    for oid in active_ids:
        spec = VOLUME_OVERRIDE_SPECS[oid]
        toggle = spec.get("toggle")
        box = layout.box()
        header, body = box.panel(f"ppv_ov_{oid}", default_closed=False)
        hrow = header.row(align=True)
        if toggle:
            hrow.prop(pp, toggle, text="")
        hrow.label(text=spec["label"])
        rrow = hrow.row(align=True)
        rrow.alignment = 'RIGHT'
        op_rst = rrow.operator("object.pp_volume_reset_override", text="", icon='LOOP_BACK', emboss=False)
        op_rst.override_id = oid
        op_rem = rrow.operator("object.pp_volume_remove_override", text="", icon='X', emboss=False)
        op_rem.override_id = oid

        if body is not None:
            pair = panel_map.get(oid)
            if pair is not None:
                main_cls, adv_cls = pair
                try:
                    main_cls.draw(_LocalPPFakePanel(body), proxy_ctx)
                except Exception:
                    pass
                if adv_cls is not None:
                    adv_hdr, adv_body = body.panel(f"ppv_ov_{oid}_adv", default_closed=True)
                    adv_hdr.label(text="Advanced")
                    if adv_body is not None:
                        try:
                            adv_cls.draw(_LocalPPFakePanel(adv_body), proxy_ctx)
                        except Exception:
                            pass


def register_props():
    if not hasattr(bpy.types.Scene, "post_processing"):
        bpy.types.Scene.post_processing = PointerProperty(type=ScenePostProcessingSettings)
    if not hasattr(bpy.types.Object, "post_processing"):
        bpy.types.Object.post_processing = PointerProperty(type=ScenePostProcessingSettings)
    if not hasattr(DuPostProcessProfile, "post_processing"):
        DuPostProcessProfile.post_processing = PointerProperty(type=ScenePostProcessingSettings)
    if not hasattr(bpy.types.Scene, "post_processing_profile"):
        bpy.types.Scene.post_processing_profile = PointerProperty(
            name="Profile",
            description="Post-Processing Volume Profile asset (never modifies World)",
            type=DuPostProcessProfile,
            poll=_poll_pp_profile,
            update=_on_scene_profile_changed,
        )
    if _on_fg_load_post not in bpy.app.handlers.load_post:
        bpy.app.handlers.load_post.append(_on_fg_load_post)
    try:
        reload_custom_pass_ui()
    except Exception:
        pass


def unregister_props():
    from bpy.utils import unregister_class
    global _FG_TIMER_REGISTERED
    if _on_fg_load_post in bpy.app.handlers.load_post:
        bpy.app.handlers.load_post.remove(_on_fg_load_post)
    if bpy.app.timers.is_registered(_fg_realtime_timer):
        bpy.app.timers.unregister(_fg_realtime_timer)
    _FG_TIMER_REGISTERED = False
    for cls in list(_dynamic_custom_pass_classes):
        try:
            unregister_class(cls)
        except Exception:
            pass
    _dynamic_custom_pass_classes.clear()
    if hasattr(bpy.types.Scene, "post_processing_profile"):
        del bpy.types.Scene.post_processing_profile
    if hasattr(DuPostProcessProfile, "post_processing"):
        del DuPostProcessProfile.post_processing
    if hasattr(bpy.types.Object, "post_processing"):
        del bpy.types.Object.post_processing
    if hasattr(bpy.types.Scene, "post_processing"):
        del bpy.types.Scene.post_processing


if __name__ == "__main__":  # only for live edit.
    from bpy.utils import register_class
    for cls in classes:
        register_class(cls)
    register_props()
