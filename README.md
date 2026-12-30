# Blender 5.3.1 — Du's Edition

> *"Real-time ray tracing, virtualized geometry, and a Unity/HDRP-style workflow — basically Unreal Engine 5, minus the 100+ GB install (250 MB portable)."*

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

All Blender source code and build configuration files live under **`src/`**. The **`tools/du_core.py`** utility drives a fast iteration loop:
- `sync-ui` — sync Python UI scripts.
- `build-fx` — rebuild hot-reloadable `du_core_fx.dll` in 2–4 seconds.
- `build` — incremental Ninja + MSVC 2022 build (with UTF-8 depfile fix via `tools/fix_ninja_deps.py`).
- `smoke` — automated Vulkan smoke test (`tools/smoke_vulkan.py`).
- `deploy` — deploy runtime binaries (including NTFS hot-swap when `blender.exe` is running, surfacing an *Update Ready: Restart* button).
- `all` — full pipeline: sync, build, smoke test, and deploy.
- **`Ctrl+Alt+R`** — live hot-reload for core shaders (`shaders_override/`), Custom Passes, and UI without restarting Blender.

---

## Latest Update (`v5.3.1-du-edition-r4`)

- **RTR, SSR & DLSS Ray Reconstruction Quality** — fixed white noise ripples and blurry textures in `RTR` under `DLSS RR`; eliminated ReSTIR dark edges, glossy grain, low-poly facet seams (`N_geom` vs `N_shade`), and temporal boiling across `RTR`, `SSR`, `RTGI`, and `RTDI`.
- **Cycles Performance & Passes** — eliminated Cycles viewport/render stalls and overhead, fixed `DLSS` native-resolution fallback when auxiliary F12 passes (`Depth`, `Normal`, `Cryptomatte`, AOVs) are active, and respected `use_auto_tile`.
- **Lossless RT Performance & VRAM Optimization** — halved RT BLAS ring VRAM (`BLAS_RING_LEN` 4 → 2 with timeline idle guard and static scratch release), upgraded Vulkan barrier dedup to O(1) with single-stage AS visibility, added a 2-slot LRU `DLSS-RR` handle pool with Material Preview bypass (zero multi-viewport stalls), and batched viewport TDR flushes while preserving F12 TDR protection.
- **Core Stability Audit (2 Passes)** — fixed resource-lifetime, synchronization, bounds, and UI edge-case bugs across Vulkan RT/bindless, EEVEE RT/SSR/DLSS-RR/HiZ/Velocity, `VG`, Decals, Triplanar, Volumetrics/Clouds, `du_core_fx`, Outliner, Asset Browser, and docking/UI.
- **Virtual Geometry (`VG`) — *Experimental Preview*** — fixed `VG + RT` self-intersection holes across all 5 RT modules (`RTAO`, `RTGI`, `RTR`, `RTDI`, `RT Shadows`), enabled `OB_VG_STATIC_ON` by default on newly created/imported/dropped meshes (hidden/inactive when VG is off), and wired real-time zero-stall GPU VG counts (`Triangles`, `Vertices`, `VG Clusters (SW / HW)`) into the 3D Viewport Statistics overlay.
- **Repository Structure** — moved all Blender source directories and build files into `src/`, leaving a clean repository root.

---

## License

Like upstream Blender, this project is licensed under the **GNU General Public License v3.0 (GPL-3.0)**.
See `LICENSE` and [blender.org/about/license](https://www.blender.org/about/license) for details.
