# Blender 5.3.1 — Du's Edition

A custom fork of **Blender 5.3.1** (Windows x64, **Vulkan** backend) focused on real-time EEVEE rendering, hardware ray tracing (`VK_KHR_ray_query`), an extensible post-processing pipeline, Unity/HDRP-inspired workflow, and fast core/shader iteration.

> **Русская версия:** [README.ru.md](README.ru.md)

---

## Contents
- [Hardware Ray Tracing (EEVEE)](#hardware-ray-tracing-eevee)
- [Screen-Space Effects & Lighting](#screen-space-effects--lighting)
- [Volumetrics, Decals & Special Objects](#volumetrics-decals--special-objects)
- [Post-Processing & Custom Pass Host](#post-processing--custom-pass-host)
- [Unity-Inspired UI & Workflow](#unity-inspired-ui--workflow)
- [Asset Browser & Libraries](#asset-browser--libraries)
- [Developer Tools & Build](#developer-tools--build)
- [License](#license)

---

## Hardware Ray Tracing (EEVEE)

Built on a shared per-frame **`RTSceneManager`** pipeline (`VK_KHR_ray_query`):
- Shared cached **TLAS/BVH** per frame with buffer reuse and a persistent triangle, UV, and tangent cache.
- **Vulkan 1.2 Bindless Textures** for ray-hit shading with independent `Mapping` (Base / Normal / Alpha) and **alpha-cutout** non-opaque traversal.
- Shared ping-pong linear depth buffer and **TDR protection** (banded dispatch for heavy scenes and high resolutions).
- **DLSS Ray Reconstruction** integration (`RT_RAY_RECONSTRUCTION`) with optional built-in denoiser bypass.

### RT Effects (*Post-Processing → Add Override → Ray Tracing*)
| Effect | Highlights |
| --- | --- |
| **RT Settings** | Shared distance limits, ray bias, and global tracing parameters. |
| **RT Ambient Occlusion (RTAO)** | SVGF denoiser, temporal accumulation, bent normals, debug views, automatic priority over SSAO (no double occlusion). |
| **RT Shadows** | Hardware light shadows with temporal accumulation and spatial filtering. |
| **RT Direct Illumination (RTDI)** | Direct lighting with ReSTIR and emissive light support. |
| **RT Reflections (RTR)** | `Mixed`, `Performance`, and `Quality` modes; world-space hit shading; integration with `RTDI`, `RTGI`, `RTAO`, and emission; `ClearCoat`, ReSTIR, and `PROGRESSIVE` accumulation. Screen-space reuse is strictly limited to `Mixed` mode. |
| **RT Global Illumination (RTGI)** | `Performance`, `Quality`, and `Mixed` modes; multi-bounce/feedback, ReSTIR, `PROGRESSIVE` accumulation, two-pass SVGF filtering, and debug output. |

---

## Screen-Space Effects & Lighting

- **Screen-Space Ambient Occlusion (SSAO)** — 3 modes: `Ground Truth`, `HBAO+`, `Hemicube`; temporal accumulation, SVGF denoiser, and debug modes (`OFF`, `OCCLUSION`, `MICRO`, `BENT_NORMAL`, `RAW`).
- **Screen-Space Reflections (SSR)** — 3 modes: `ReSTIR`, `Frostbite`, `Performance`; Hi-Z tracing, multi-bounce, sky reflection, `PROGRESSIVE` accumulation, SVGF, and debug masks (raw / hit mask / hit dist).
- **Indirect Lighting Controller** — unified indirect lighting controls.
- **Edge Detection / Edge Fusion** — screen-space outlines with shadows, AO, and preserved opaque normals under refraction.
- **Visual Environment** — decoupled environment and skybox controls.

---

## Volumetrics, Decals & Special Objects

- **Performance Volumetric Light** — optimized volumetric lighting for light sources.
- **Local Volumetric Fog** (`Shift+A → Rendering`) — local fog volumes compatible with Performance Volumetric Light.
- **Motion Blur Volume** — localized motion blur volume with inner radius, `Falloff`, strength, and both **EEVEE** and **Cycles** support.
- **Decal Projectors** — decal projection in **EEVEE** (deferred) and **Cycles** (SVM) with full **Shader Editor** material editing.
- **Billboard Sprites** (`Shift+A → Rendering`) — sprites that automatically face the active camera / viewport.
- **Workbench Alpha Clip** — alpha threshold clipping directly in Workbench.

---

## Post-Processing & Custom Pass Host

Built-in **Post-Processing** tab with an override stack:
- **Color & Camera:** `Bloom`, `Chromatic Aberration`, `Color Adjustments`, `Lift Gamma Gain`, `Shadows Midtones Highlights`, `Split Toning`, `White Balance`, `Tonemapping`, `Sharpening Tools`, `Screen Space Lens Flare`, `Vignette`, `Film Grain`, `Depth of Field`.
- **Pass Debug** — buffer inspector (normals, depth, velocity, object ID, roughness, HDR heatmap, post-FX diff) with `Split Wipe`.
- **Post-Processing Volume Profiles** (`DuPostProcessProfile`) — reusable asset profiles with previews and viewport drag-and-drop.
- **Custom Pass Host v2** — declarative JSON + pure GLSL compute effects (`Blender/5.3/custom_passes/`), supporting multi-pass, history/temporal, external textures, `AFTER_OPAQUE` / `AFTER_FOG` / `POST_FX` stages, and a **Cycles hybrid bridge**.
- **Hot-reloadable `du_core_fx.dll`** — rebuild and reload C++ post-FX without restarting Blender.

---

## Unity-Inspired UI & Workflow

- **Unity-style tab docking** — optional tab-based window management without native corner-splitting (toggleable in *Preferences → Interface → Window Management*).
- **Game View** — clean full-window camera view with zoom support.
- **HDRP Lit Material UI** — compact Unity HDRP-style material inspector (texture slots with auto-created nodes, Smoothness/Roughness, Normal α, Emission, Advanced) while remaining fully editable in the **Shader Editor**.
- **Borderless Fullscreen** — 0px borderless fullscreen viewport with GMod-style camera controls (`WASD/QE`, FoV, Roll) and position/rotation/FoV transfer to cameras.
- **`Properties → Add-ons` tab** — consolidated 3D View Sidebar add-on panels inside Properties:
  - deduplication (normalized category keys, collapsing duplicate single-panel headers, readable fallback labels for repeated sibling headers from third-party add-ons);
  - custom user categories (create, rename, delete, move add-on categories, persisted in `du_addons_menu.json`);
  - case-insensitive `A-Z / Z-A` sorting.
- Quality-of-life tweaks: `Ctrl+Shift+G` (create collection & move selection), avoiding redundant `.001` suffixes on duplicates, not expanding the armature tree when selecting a skinned mesh.

---

## Asset Browser & Libraries

- Native catalog editing in **All Libraries** with instant auto-save.
- Direct **drag-and-drop** of assets from external `.blend` files (placed without adopting surface tilt).
- Exact catalog filtering and persistent hidden assets.
- Improved Workbench previews for objects/collections and batch preview regeneration.

---

## Developer Tools & Build

The **`tools/du_core.py`** utility drives a fast iteration loop:
- `sync-ui` — sync Python UI scripts.
- `build-fx` — rebuild hot-reloadable `du_core_fx.dll` in 2–4 seconds.
- `build` — incremental Ninja + MSVC 2022 build (with UTF-8 depfile fix via `tools/fix_ninja_deps.py`).
- `smoke` — automated Vulkan smoke test (`tools/smoke_vulkan.py`).
- `deploy` — deploy runtime binaries (including NTFS hot-swap when `blender.exe` is running, surfacing an *Update Ready: Restart* button).
- `all` — full pipeline: sync, build, smoke test, and deploy.
- **`Ctrl+Alt+R`** — live hot-reload for core shaders (`shaders_override/`), Custom Passes, and UI without restarting Blender.

---

## Latest Update (`v5.3.1-du-edition-r2`)

- **Native `ShaderNodeTriplanar`** — HDRP-style Triplanar / Planar projection node in **EEVEE**, **Cycles CPU**, **Cycles GPU (CUDA + OptiX)**, and hardware RT, with RNM normals, Height Blend, 1-Tap stochastic mode, and Anti-Tiling.
- **Volumetric Clouds & Custom Cloud Layers** — upgraded procedural volumetric clouds with anti-tiling controls and up to 8 custom layers, compatible with EEVEE and Cycles.
- **Local Post-Processing Volumes** — spatial override volumes blending cleanly with global Post-Processing settings in both viewport and camera.
- **Virtual Geometry (`VG`) — *Preview / Unfinished*** — early experimental cluster DAG / visibility-buffer pipeline (`meshoptimizer` integration). **Not production-ready yet**: expect missing features, edge cases, and visual/material mismatches while work continues.
- **EEVEE & TDR Rendering Fixes** — faster F12 / viewport rendering and improved TDR pacing.
- **Sharpening Tools Overhaul** — rewritten in exposure-invariant `Log2-EV` space with half-res separable Gaussian LCE, pixel-anchored 4K CAS, RCAS anti-ringing, and noise coring.
- **Unity-Style UX & Multi-Object Editing** — drag-toggle Outliner visibility icons, hierarchy drag-reparenting without transform jump, unified multi-select editing, horizontal Chromatic Aberration mode, and `Alt`/RMB fly navigation refinements.
- **Fixes** — fixed Preferences tabs stuck on *Interface* (rebuilt stale `UserDef` DNA objects), fixed black `Triplanar` shaders on Cycles CUDA/OptiX (recompiled all 13 GPU kernels), fixed Color Picker RMB reverting the selected color, and fixed `tbbmalloc` crash when linking fresh `Triplanar` nodes.

---

## License

Like upstream Blender, this project is licensed under the **GNU General Public License v3.0 (GPL-3.0)**.
See `LICENSE` and [blender.org/about/license](https://www.blender.org/about/license) for details.
