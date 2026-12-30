# Blender 5.3.1 — Du's Edition

> *«Рейтрейсинг в реальном времени, виртуальная геометрия и воркфлоу в духе Unity/HDRP — почти как Unreal Engine 5, только без скачивания 100+ ГБ (250 МБ portable).»*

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

Весь исходный код Blender и файлы сборки вынесены в подпапку **`src/`**. Утилита **`tools/du_core.py`** обеспечивает быстрый цикл разработки:
- `sync-ui` — синхронизация Python UI скриптов.
- `build-fx` — сборка hot-reload `du_core_fx.dll` за 2–4 секунды.
- `build` — инкрементальная сборка (Ninja + MSVC 2022, с фиксом UTF-8 depfiles через `tools/fix_ninja_deps.py`).
- `smoke` — автоматический Vulkan smoke-тест (`tools/smoke_vulkan.py`).
- `deploy` — деплой (включая NTFS hot-swap при запущенном `blender.exe` с кнопкой *Update Ready: Restart*).
- `all` — полный цикл: синхронизация, сборка, smoke-тест и деплой.
- **`Ctrl+Alt+R`** — мгновенный hot-reload шейдеров ядра (`shaders_override/`), Custom Pass и UI без перезапуска Blender.

---

## Последнее обновление (`v5.3.1-du-edition-r4`)

- **Качество `RTR`, `SSR` и `DLSS Ray Reconstruction`** — убрана белая рябь и мыльные текстуры в `RTR` с `DLSS RR`; исправлены чёрные края, зерно на глянце, швы на сглаженных мешах (`N_geom` vs `N_shade`) и темпоральное кипение в ReSTIR (`RTR`, `SSR`, `RTGI`, `RTDI`).
- **Производительность и проходы Cycles** — устранены лаги и лишние пересборки во вьюпорте/рендере Cycles, добавлен автопереход на нативное разрешение при активных доп. проходах F12 (`Depth`, `Normal`, `Cryptomatte`, AOV) с `DLSS`, исправлена работа `use_auto_tile`.
- **Оптимизация RT и VRAM без потери качества** — вдвое снижен расход VRAM под RT BLAS (`BLAS_RING_LEN` 4 → 2 с проверкой timeline и освобождением статических scratch-буферов), ускорена дедупликация Vulkan-барьеров до O(1), добавлен 2-слотовый LRU-пул хендлов `DLSS-RR` с автопропуском Material Preview (без фризов при нескольких вьюпортах) и батчинг TDR-флашей во вьюпорте при сохранении защиты F12.
- **Двойной аудит стабильности ядра** — исправлены ошибки времени жизни ресурсов, синхронизации, границ и UI во всех кастомных системах: Vulkan RT/bindless, EEVEE RT/SSR/DLSS-RR/HiZ/Velocity, `VG`, декали, Triplanar, облака/туман, `du_core_fx`, Outliner, Asset Browser и докинг.
- **Virtual Geometry (`VG`) — *экспериментальное превью*** — починен сломанный шейдинг `VG + RT` во всех 5 RT-модулях (`RTAO`, `RTGI`, `RTR`, `RTDI`, `RT Shadows`), включён флаг VG по умолчанию на всех добавляемых/импортируемых/перетаскиваемых мешах (скрыт и неактивен при выключенном VG в сцене) и добавлен живой вывод реальной GPU-статистики VG (`Vertices / Edges / Faces / Triangles` + `VG Clusters (SW / HW)`) в оверлей статистики 3D-вьюпорта.
- **Структура репозитория** — все папки и файлы исходного кода перенесены в `src/`, корень репозитория очищен.

---

## Лицензия

Как и оригинальный Blender, проект распространяется под лицензией **GNU General Public License v3.0 (GPL-3.0)**.
Подробнее см. `LICENSE` и [blender.org/about/license](https://www.blender.org/about/license).
