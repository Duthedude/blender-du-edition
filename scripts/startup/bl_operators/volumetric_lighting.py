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
)
from bpy.types import Operator, PropertyGroup


def _pv_update(self, context):
    owner = getattr(self, "id_data", None)
    if owner is not None:
        owner.update_tag()
    # Also tag any scene object referencing this Light data-block so EEVEE/Cycles re-sync immediately.
    if isinstance(owner, bpy.types.Light):
        scene = getattr(context, "scene", None) if context else None
        if scene is not None:
            for ob in scene.objects:
                if ob.type == 'LIGHT' and ob.data == owner:
                    ob.update_tag()
    wm = getattr(context, "window_manager", None) if context else None
    if wm is not None:
        for win in wm.windows:
            screen = win.screen
            if screen is None:
                continue
            for area in screen.areas:
                if area.type in {'VIEW_3D', 'PROPERTIES'}:
                    area.tag_redraw()


class PerfVolumetricLightSettings(PropertyGroup):
    enabled: BoolProperty(
        name="Performance Volumetric Light",
        description="Enable analytical raymarched volumetric light scattering for this light source",
        default=False,
        update=_pv_update,
    )
    intensity: FloatProperty(
        name="Intensity",
        description="Volumetric scattering intensity multiplier",
        default=1.0,
        min=0.0,
        soft_max=10.0,
        max=1000.0,
        precision=3,
        update=_pv_update,
    )
    use_light_intensity: BoolProperty(
        name="Multiply by Light Power",
        description="Scale volumetric brightness proportionally with the light's physical energy/power",
        default=True,
        update=_pv_update,
    )
    spot_shape: EnumProperty(
        name="Volumetric Shape",
        description="Geometric beam shape for Spot volumetric scattering (ported from Unity HDRP Performance Volumetric Light)",
        items=(
            ('CONE', "Cone", "Conical spotlight beam following Spot Angle & Blend", 0),
            ('BOX', "Box", "Collimated rectangular shaft (window / projector beam)", 1),
            ('PYRAMID', "Pyramid", "Frustum pyramid beam expanding with Spot Angle & Aspect Ratio", 2),
        ),
        default='CONE',
        update=_pv_update,
    )
    box_size: FloatVectorProperty(
        name="Box Size",
        description="Cross-section width and height (X, Y) of the Box spotlight beam in meters",
        size=2,
        default=(2.0, 2.0),
        min=0.05,
        soft_max=50.0,
        max=500.0,
        subtype='XYZ_LENGTH',
        update=_pv_update,
    )
    pyramid_aspect: FloatProperty(
        name="Aspect Ratio",
        description="Width-to-height aspect ratio of the Pyramid spotlight beam",
        default=1.0,
        min=0.1,
        soft_max=4.0,
        max=10.0,
        precision=2,
        update=_pv_update,
    )
    anisotropy: FloatProperty(
        name="Anisotropy",
        description="Henyey-Greenstein forward/backward scattering phase (-0.9 back, 0 isotropic, +0.9 forward)",
        default=0.50,
        min=-0.90,
        max=0.90,
        subtype='FACTOR',
        update=_pv_update,
    )
    fade_distance: FloatProperty(
        name="Fade Distance",
        description="Maximum volumetric beam travel distance (0 = automatic from light power / cutoff)",
        default=0.0,
        min=0.0,
        soft_max=100.0,
        max=5000.0,
        subtype='DISTANCE',
        update=_pv_update,
    )
    use_shadows: BoolProperty(
        name="Volumetric Shadows",
        description="Occlude the volumetric beam using shadow maps (VSM in EEVEE, depth raymarch in Cycles)",
        default=True,
        update=_pv_update,
    )
    shadow_dimmer: FloatProperty(
        name="Shadow Dimmer",
        description="Strength of shadow occlusion inside the volumetric beam",
        default=1.0,
        min=0.0,
        max=1.0,
        subtype='FACTOR',
        update=_pv_update,
    )
    sampling_mode: EnumProperty(
        name="Sampling Mode",
        description="Raymarch integration strategy",
        items=(
            ('MULTI_SAMPLE', "Multi-Sample", "Jittered multi-step raymarch for smooth single-frame beams", 0),
            ('STOCHASTIC_1RAY', "Stochastic 1-Ray", "Ultra-fast 1-sample R2 quasi-Monte Carlo integration", 1),
        ),
        default='MULTI_SAMPLE',
        update=_pv_update,
    )
    samples: IntProperty(
        name="Samples",
        description="Number of raymarch steps along the volumetric beam",
        default=24,
        min=8,
        max=64,
        update=_pv_update,
    )
    depth_softness: FloatProperty(
        name="Depth Softness",
        description="Soft intersection fade distance near opaque surfaces",
        default=0.15,
        min=0.0,
        soft_max=2.0,
        max=5.0,
        subtype='DISTANCE',
        update=_pv_update,
    )
    noise_strength: FloatProperty(
        name="Noise Strength",
        description="3D atmospheric dust / smoke turbulence modulation",
        default=0.35,
        min=0.0,
        max=1.0,
        subtype='FACTOR',
        update=_pv_update,
    )
    noise_scale: FloatProperty(
        name="Noise Scale",
        description="World-space frequency of 3D volumetric turbulence",
        default=1.0,
        min=0.02,
        soft_max=10.0,
        max=50.0,
        update=_pv_update,
    )
    noise_speed: FloatProperty(
        name="Noise Speed",
        description="Animation drift speed of 3D turbulence over timeline playback",
        default=0.50,
        min=0.0,
        soft_max=5.0,
        max=25.0,
        update=_pv_update,
    )


class LocalVolumetricFogSettings(PropertyGroup):
    shape: EnumProperty(
        name="Shape",
        description="Bounding geometry of the Local Volumetric Fog volume",
        items=(
            ('BOX', "Box", "Oriented box volume with soft per-axis edge blending", 0),
            ('SPHERE', "Sphere", "Spherical volume with radial edge blending", 1),
        ),
        default='BOX',
        update=_pv_update,
    )
    size: FloatVectorProperty(
        name="Size",
        description="Local dimensions (Width X, Depth Y, Height Z) of the fog volume",
        size=3,
        default=(10.0, 10.0, 4.0),
        min=0.1,
        soft_max=100.0,
        max=5000.0,
        subtype='XYZ_LENGTH',
        update=_pv_update,
    )
    blend_distance: FloatProperty(
        name="Blend Distance",
        description="World-space soft fade distance inward from the volume boundary",
        default=1.50,
        min=0.0,
        soft_max=10.0,
        max=500.0,
        subtype='DISTANCE',
        update=_pv_update,
    )
    height_falloff: FloatProperty(
        name="Height Falloff",
        description="Vertical density falloff from bottom (-Z) toward top (+Z) of the volume",
        default=0.25,
        min=0.0,
        max=1.0,
        subtype='FACTOR',
        update=_pv_update,
    )
    albedo: FloatVectorProperty(
        name="Albedo",
        description="Single-scattering tint color of the fog medium",
        size=3,
        default=(0.75, 0.80, 0.86),
        min=0.0,
        max=1.0,
        subtype='COLOR',
        update=_pv_update,
    )
    density: FloatProperty(
        name="Density",
        description="Extinction / scattering density coefficient (Beer-Lambert)",
        default=0.18,
        min=0.0,
        step=1,
        precision=3,
        update=_pv_update,
    )
    ambient_intensity: FloatProperty(
        name="Ambient",
        description="Base ambient in-scattering brightness inside the fog",
        default=0.35,
        min=0.0,
        soft_max=5.0,
        max=50.0,
        update=_pv_update,
    )
    receive_sun_light: BoolProperty(
        name="Sun Scattering",
        description="Scatter directional Sun light (including Physically Based Sky sun tint) inside the fog",
        default=True,
        update=_pv_update,
    )
    sun_intensity: FloatProperty(
        name="Sun Intensity",
        description="Multiplier for directional Sun light scattering",
        default=1.0,
        min=0.0,
        soft_max=5.0,
        max=50.0,
        update=_pv_update,
    )
    receive_local_lights: BoolProperty(
        name="Local Lights",
        description="Scatter scene Point, Spot, and Area lights inside the fog volume",
        default=True,
        update=_pv_update,
    )
    local_light_intensity: FloatProperty(
        name="Local Light Intensity",
        description="Multiplier for Point, Spot, and Area light scattering inside the fog",
        default=1.0,
        min=0.0,
        soft_max=5.0,
        max=50.0,
        update=_pv_update,
    )
    anisotropy: FloatProperty(
        name="Anisotropy",
        description="Henyey-Greenstein phase anisotropy for directional & local light scattering",
        default=0.55,
        min=-0.90,
        max=0.90,
        subtype='FACTOR',
        update=_pv_update,
    )
    receive_shadows: BoolProperty(
        name="Receive Shadows",
        description="Apply scene shadow occlusion inside the fog volume",
        default=True,
        update=_pv_update,
    )
    shadow_dimmer: FloatProperty(
        name="Shadow Dimmer",
        description="Strength of shadow darkening inside the fog volume",
        default=0.85,
        min=0.0,
        max=1.0,
        subtype='FACTOR',
        update=_pv_update,
    )
    sample_count: IntProperty(
        name="Samples",
        description="Number of Beer-Lambert raymarch steps through the fog volume",
        default=16,
        min=4,
        max=64,
        update=_pv_update,
    )
    depth_softness: FloatProperty(
        name="Depth Softness",
        description="Legacy unused property kept for compatibility",
        default=0.0,
        min=0.0,
        soft_max=3.0,
        max=5.0,
        subtype='DISTANCE',
        update=_pv_update,
    )
    noise_strength: FloatProperty(
        name="Noise Strength",
        description="3D turbulence density modulation inside the fog volume",
        default=0.45,
        min=0.0,
        max=1.0,
        subtype='FACTOR',
        update=_pv_update,
    )
    noise_scale: FloatProperty(
        name="Noise Scale",
        description="World-space frequency of 3D fog turbulence",
        default=0.25,
        min=0.02,
        soft_max=5.0,
        max=50.0,
        update=_pv_update,
    )
    noise_speed: FloatProperty(
        name="Noise Speed",
        description="Animation drift speed of 3D fog turbulence",
        default=0.35,
        min=0.0,
        soft_max=5.0,
        max=25.0,
        update=_pv_update,
    )


class OBJECT_OT_local_volumetric_fog_add(Operator):
    """Add a Local Volumetric Fog volume compatible with Performance Volumetric Lights"""
    bl_idname = "object.local_volumetric_fog_add"
    bl_label = "Local Volumetric Fog"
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

        ob = bpy.data.objects.new("LocalVolumetricFog", None)
        ob.empty_display_type = 'LOCAL_FOG'
        ob.empty_display_size = 1.0
        ob.location = scene.cursor.location.copy()

        # Always place directly in root Scene Collection.
        scene.collection.objects.link(ob)

        # Materialize IDProperty group so C++ overlay/renderer immediately sees defaults.
        lvf = ob.local_volumetric_fog
        lvf.shape = 'BOX'
        lvf.size = (10.0, 10.0, 4.0)
        lvf.blend_distance = 1.50
        lvf.height_falloff = 0.25
        lvf.albedo = (0.75, 0.80, 0.86)
        lvf.density = 0.18
        lvf.ambient_intensity = 0.35
        lvf.receive_sun_light = True
        lvf.sun_intensity = 1.0
        lvf.receive_local_lights = True
        lvf.local_light_intensity = 1.0
        lvf.anisotropy = 0.55
        lvf.receive_shadows = True
        lvf.shadow_dimmer = 0.85
        lvf.sample_count = 16
        lvf.depth_softness = 0.0
        lvf.noise_strength = 0.45
        lvf.noise_scale = 0.25
        lvf.noise_speed = 0.35

        space_data = context.space_data
        if space_data and space_data.type == 'VIEW_3D' and space_data.local_view:
            ob.local_view_set(space_data, True)

        ob.select_set(True)
        view_layer.objects.active = ob
        ob.update_tag()
        return {'FINISHED'}


classes = (
    PerfVolumetricLightSettings,
    LocalVolumetricFogSettings,
    OBJECT_OT_local_volumetric_fog_add,
)


def register():
    bpy.types.Light.perf_volumetric = PointerProperty(
        name="Performance Volumetric Light",
        description="Unity HDRP-style analytical Performance Volumetric Light settings",
        type=PerfVolumetricLightSettings,
    )
    bpy.types.Object.local_volumetric_fog = PointerProperty(
        name="Local Volumetric Fog",
        description="Local Volumetric Fog volume settings",
        type=LocalVolumetricFogSettings,
    )


def unregister():
    if hasattr(bpy.types.Object, "local_volumetric_fog"):
        del bpy.types.Object.local_volumetric_fog
    if hasattr(bpy.types.Light, "perf_volumetric"):
        del bpy.types.Light.perf_volumetric
