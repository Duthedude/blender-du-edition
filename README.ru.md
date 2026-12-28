# Blender 5.3.1 — Du's Edition

Пользовательский форк **Blender 5.3.1** (Windows x64, бэкенд **Vulkan**) с упором на реалтайм-рендер в EEVEE, аппаратный рейтрейсинг (`VK_KHR_ray_query`), расширяемый пайплайн пост-процессинга, интерфейс в духе Unity/HDRP и ускоренную разработку ядра и шейдеров.

> **English version:** [README.md](README.md)

---

## Содержание
- [Аппаратный рейтрейсинг (EEVEE)](#аппаратный-рейтрейсинг-eevee)
- [Screen-Space эффекты и освещение](#screen-space-эффекты-и-освещение)
- [Объёмные эффекты, декали и спецобъекты](#объёмные-эффекты-декали-и-спецобъекты)
- [Пост-процессинг и Custom Pass Host](#пост-процессинг-и-custom-pass-host)
- [Интерфейс и рабочий процесс в стиле Unity](#интерфейс-и-рабочий-процесс-в-стиле-unity)
- [Asset Browser и библиотеки](#asset-browser-и-библиотеки)
- [Инструменты разработки и сборка](#инструменты-разработки-и-сборка)
- [Лицензия](#лицензия)

---

## Аппаратный рейтрейсинг (EEVEE)

Построен на едином покадровом пайплайне **`RTSceneManager`** (`VK_KHR_ray_query`):
- Общий кэшированный **TLAS/BVH** за кадр с переиспользованием буферов и постоянным кэшем треугольников, UV и тангентов.
- **Vulkan 1.2 Bindless Textures** для шейдинга попаданий лучей с независимыми `Mapping` (Base / Normal / Alpha) и поддержкой **alpha-cutout** (non-opaque traversal).
- Общий ping-pong буфер линейной глубины и **TDR-защита** (полосный dispatch для тяжёлых сцен и высоких разрешений).
- Интеграция **DLSS Ray Reconstruction** (`RT_RAY_RECONSTRUCTION`) с опциональным обходом встроенных денойзеров.

### RT-эффекты (через *Post-Processing → Add Override → Ray Tracing*)
| Эффект | Возможности |
| --- | --- |
| **RT Settings** | Общие лимиты дистанции, bias и глобальные параметры трассировки. |
| **RT Ambient Occlusion (RTAO)** | SVGF-денойзер, темпоральное накопление, bent normals, debug-режимы, авто-приоритет над SSAO (без двойного затенения). |
| **RT Shadows** | Аппаратные тени от источников света с темпоральным накоплением и пространственным фильтром. |
| **RT Direct Illumination (RTDI)** | Прямое освещение с поддержкой ReSTIR и эмиссивных источников. |
| **RT Reflections (RTR)** | Режимы `Mixed`, `Performance` и `Quality`; world-space шейдинг попаданий; взаимодействие с `RTDI`, `RTGI`, `RTAO` и эмиссией; `ClearCoat`, ReSTIR и `PROGRESSIVE`-накопление. Screen-space переиспользование ограничено строго режимом `Mixed`. |
| **RT Global Illumination (RTGI)** | Режимы `Performance`, `Quality`, `Mixed`; multi-bounce/feedback, ReSTIR, `PROGRESSIVE`-накопление, двухпроходная SVGF-фильтрация и debug-вывод. |

---

## Screen-Space эффекты и освещение

- **Screen-Space Ambient Occlusion (SSAO)** — 3 режима: `Ground Truth`, `HBAO+`, `Hemicube`; темпоральное накопление, SVGF-денойзер и debug-визуализация (`OFF`, `OCCLUSION`, `MICRO`, `BENT_NORMAL`, `RAW`).
- **Screen-Space Reflections (SSR)** — 3 режима: `ReSTIR`, `Frostbite`, `Performance`; Hi-Z трассировка, multi-bounce, отражение неба, `PROGRESSIVE`-накопление, SVGF и debug-маски (raw / hit mask / hit dist).
- **Indirect Lighting Controller** — единый контроль непрямого освещения.
- **Edge Detection / Edge Fusion** — экранная обводка с поддержкой теней, AO и корректным сохранением нормалей непрозрачной геометрии при включённой рефракции.
- **Visual Environment** — независимые настройки окружения и скайбокса.

---

## Объёмные эффекты, декали и спецобъекты

- **Performance Volumetric Light** — оптимизированный объёмный свет для источников освещения.
- **Local Volumetric Fog** (`Shift+A → Rendering`) — локальные объёмы тумана, совместимые с Performance Volumetric Light.
- **Motion Blur Volume** — локальный объём размытия движения с внутренним радиусом, `Falloff`, силой и поддержкой **EEVEE** и **Cycles**.
- **Decal Projectors** — проекция декалей в **EEVEE** (deferred) и **Cycles** (SVM) с полноценным редактированием материалов через **Shader Editor**.
- **Billboard Sprites** (`Shift+A → Rendering`) — спрайты с автоматическим поворотом на активную камеру / вьюпорт.
- **Workbench Alpha Clip** — обрезка прозрачности по порогу прямо в Workbench.

---

## Пост-процессинг и Custom Pass Host

Встроенная вкладка **Post-Processing** со стеком оверрайдов:
- **Цветокоррекция и камера:** `Bloom`, `Chromatic Aberration`, `Color Adjustments`, `Lift Gamma Gain`, `Shadows Midtones Highlights`, `Split Toning`, `White Balance`, `Tonemapping`, `Sharpening Tools`, `Screen Space Lens Flare`, `Vignette`, `Film Grain`, `Depth of Field`.
- **Pass Debug** — инспектор служебных буферов (нормали, глубина, velocity, object ID, roughness, HDR heatmap, diff пост-обработки) с режимом `Split Wipe`.
- **Post-Processing Volume Profiles** (`DuPostProcessProfile`) — переносимые ассеты профилей пост-обработки с превью и drag-and-drop во вьюпорт.
- **Custom Pass Host v2** — декларативные эффекты через JSON + чистый GLSL compute (`Blender/5.3/custom_passes/`), поддержка multi-pass, history/temporal, внешних текстур, этапов `AFTER_OPAQUE`, `AFTER_FOG`, `POST_FX` и **гибридного моста для Cycles**.
- **Hot-reload модуль `du_core_fx.dll`** — сборка и перезагрузка C++ пост-эффектов без перезапуска Blender.

---

## Интерфейс и рабочий процесс в стиле Unity

- **Unity-подобная система вкладок и докинга** — опциональное управление окнами через вкладки без нативного вытягивания углов (переключается в *Preferences → Interface → Window Management*).
- **Game View** — чистый вид с камеры на всё окно с возможностью масштабирования.
- **HDRP Lit Material UI** — компактный инспектор материала в стиле Unity HDRP (слоты текстур с автосозданием нод, Smoothness/Roughness, Normal α, Emission, Advanced) с полным сохранением совместимости с **Shader Editor**.
- **Borderless Fullscreen** — безрамочный полноэкранный вьюпорт с управлением камерой в стиле GMod (`WASD/QE`, FoV, Roll) и переносом позиции/поворота/FoV на камеру.
- **Вкладка `Properties → Add-ons`** — консолидированные панели аддонов из N-панели в Properties:
  - защита от дублей (нормализация ключей категорий, схлопывание дублирующих одиночных заголовков, понятные подписи для повторяющихся дочерних панелей от сторонних аддонов);
  - пользовательские категории (создание, переименование, удаление, перенос аддон-категорий, сохранение в `du_addons_menu.json`);
  - регистронезависимая сортировка `A-Z / Z-A`.
- Мелкие улучшения удобства: `Ctrl+Shift+G` (создать коллекцию и перенести выделенное), отключение лишнего `.001` при дубликатах, нераскрывание скелета при выборе привязанного меша.

---

## Asset Browser и библиотеки

- Нативное редактирование каталогов в режиме **All Libraries** с мгновенным автосохранением.
- Прямой **drag-and-drop** ассетов из внешних `.blend` файлов (с установкой без принятия наклона поверхности).
- Точная фильтрация каталогов и постоянное скрытие ненужных ассетов.
- Улучшенные Workbench-превью объектов/коллекций и пакетная перегенерация превью.

---

## Инструменты разработки и сборка

Утилита **`tools/du_core.py`** обеспечивает быстрый цикл разработки:
- `sync-ui` — синхронизация Python UI скриптов.
- `build-fx` — сборка hot-reload `du_core_fx.dll` за 2–4 секунды.
- `build` — инкрементальная сборка (Ninja + MSVC 2022, с фиксом UTF-8 depfiles через `tools/fix_ninja_deps.py`).
- `smoke` — автоматический Vulkan smoke-тест (`tools/smoke_vulkan.py`).
- `deploy` — деплой (включая NTFS hot-swap при запущенном `blender.exe` с кнопкой *Update Ready: Restart*).
- `all` — полный цикл: синхронизация, сборка, smoke-тест и деплой.
- **`Ctrl+Alt+R`** — мгновенный hot-reload шейдеров ядра (`shaders_override/`), Custom Pass и UI без перезапуска Blender.

---

## Последнее обновление (`v5.3.1-du-edition-r2`)

- **Нативная нода `ShaderNodeTriplanar`** — Triplanar / Planar проекция в стиле HDRP для **EEVEE**, **Cycles CPU**, **Cycles GPU (CUDA + OptiX)** и аппаратного RT (RNM нормали, Height Blend, 1-Tap стохастика, Anti-Tiling).
- **Объёмные облака и кастомные слои** — обновлённая система объёмных облаков с анти-тайлингом и поддержкой до 8 кастомных слоёв (EEVEE + Cycles).
- **Локальные Post-Processing Volume** — пространственные объёмы постобработки с автопереключением и наследованием глобальных параметров для камеры и вьюпорта.
- **Virtual Geometry (`VG`) — *Превью / не доделано*** — ранняя экспериментальная система кластерного DAG / Visibility Buffer (на базе `meshoptimizer`). **Пока не готова для продакшена**: возможны недоработки, баги с материалами/тенями и ограничения совместимости.
- **Оптимизация рендера EEVEE и TDR** — ускорение финального/вьюпортного рендера и доработка TDR-защиты.
- **Переработка `Sharpening Tools`** — перевод в экспозиционно-инвариантное пространство `Log2-EV`, полуразрешённый Gaussian LCE, привязка CAS к пиксельной сетке на 4K, RCAS anti-ringing и noise coring.
- **Unity-UX и мульти-редактирование** — протягивание иконок видимости в Outliner, drag-reparenting без сдвига трансформов, редактирование общих параметров на нескольких объектах, горизонтальная Chromatic Aberration, улучшения Fly-навигации.
- **Исправления** — починено залипание вкладок Preferences (пересобраны устаревшие `UserDef` DNA `.obj`), чёрный `Triplanar` на Cycles CUDA/OptiX (пересобраны все 13 GPU-ядер), сброс цвета по ПКМ в Color Picker и краш `tbbmalloc` при подключении пустой ноды `Triplanar`.

---

## Лицензия

Как и оригинальный Blender, проект распространяется под лицензией **GNU General Public License v3.0 (GPL-3.0)**.
Подробнее см. `LICENSE` и [blender.org/about/license](https://www.blender.org/about/license).
