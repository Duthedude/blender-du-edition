/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup draw
 *
 * Pure C++20 ABI host-plugin interface between blender.exe (host) and du_core_fx.dll.
 * Zero Blender internal headers allowed here so du_core_fx.dll never links static bf_* libs.
 */

#pragma once

#include <cstddef>
#include <cstdint>

constexpr uint32_t DU_CORE_FX_ABI_VERSION = 3u;

/* Opaque host handles. */
struct DuGpuTexture;
struct DuGpuShader;
struct DuGpuUniformBuf;
struct DuSceneHandle;
struct DuIDPropHandle;

/* Sampler filter/wrap enums mirroring GPU values safely across ABI. */
enum DuSamplerFilter : uint32_t {
  DU_SAMPLER_NEAREST = 0,
  DU_SAMPLER_LINEAR = 1,
};

enum DuSamplerWrap : uint32_t {
  DU_SAMPLER_CLAMP = 0,
  DU_SAMPLER_REPEAT = 1,
};

/* Texture formats supported by host helpers. */
enum DuTexFormat : uint32_t {
  DU_TEX_RGBA16F = 0,
  DU_TEX_RGBA8_UNORM = 1,
  DU_TEX_R32F = 2,
  DU_TEX_UINT32_ARRAY = 3,
  DU_TEX_UNORM16_16_ARRAY = 4,
};

/* Barrier bits mirrored safely. */
enum DuBarrierBits : uint32_t {
  DU_BARRIER_SHADER_IMAGE_ACCESS = (1u << 0),
  DU_BARRIER_TEXTURE_FETCH = (1u << 1),
  DU_BARRIER_TEXTURE_UPDATE = (1u << 2),
};

/* Custom pass stages (matches eevee::CustomPassStage). */
enum DuCustomPassStage : int {
  DU_STAGE_AFTER_OPAQUE = 0,
  DU_STAGE_AFTER_FOG = 1,
  DU_STAGE_POST_FX = 2,
};

/* Dynamic pyGPU compute shader description. */
enum DuPySamplerType : uint32_t {
  DU_SAMP_FLOAT_2D = 0,
  DU_SAMP_DEPTH_2D = 1,
  DU_SAMP_UINT_2D_ARRAY = 2,
  DU_SAMP_FLOAT_2D_ARRAY = 3,
  DU_SAMP_UINT_2D = 4,
};

struct DuPySamplerBinding {
  int slot;
  uint32_t type; /* DuPySamplerType */
  const char *name;
};

struct DuPyComputeDesc {
  const char *typedef_source;
  const char *ubo_type_name;
  const char *ubo_name;
  int ubo_slot;
  const DuPySamplerBinding *samplers;
  int sampler_count;
  int out_image_slot;
  const char *out_image_name;
  int local_size_x;
  int local_size_y;
  int local_size_z;
  const char *compute_source;
};

/* Flattened custom pass manifest structures filled by host JSON parser. */
enum DuCPParamType : uint8_t {
  DU_CP_FLOAT = 0,
  DU_CP_INT,
  DU_CP_BOOL,
  DU_CP_ENUM,
  DU_CP_MINMAX,
  DU_CP_COLOR,
  DU_CP_VEC2,
  DU_CP_VEC3,
  DU_CP_VEC4,
};

struct DuCPParamDesc {
  const char *prop_name;
  uint8_t type; /* DuCPParamType */
  int slot;     /* 0..15 */
  float default_val[4];
  int default_int;
  bool default_bool;
};

struct DuCPTextureDesc {
  int slot;             /* 0..3 -> du_custom0..3_tx */
  const char *file;     /* relative to 5.3/custom_passes/ or nullptr */
  const char *prop;     /* RNA Image prop_name on scene.post_processing or nullptr */
  uint32_t filter;      /* DuSamplerFilter */
  uint32_t wrap;        /* DuSamplerWrap */
  bool raw_bytes;       /* true = raw UNORM_8_8_8_8 without sRGB->linear */
};

struct DuCPBufferDesc {
  const char *name;
  float scale;
};

struct DuCPSubPassDesc {
  const char *shader_path; /* full path */
  const char *define_name; /* optional #define name or nullptr */
  const char *inputs[3];   /* "SCENE", "HISTORY", or buffer name (nullptr if unused) */
  const char *output;      /* "SCENE" or buffer name */
};

struct DuCPManifestDesc {
  const char *id;
  const char *toggle_prop;
  const char *json_path;
  int stage; /* DuCustomPassStage */
  int order;
  bool needs_gbuffer;
  bool needs_history;
  bool eevee_only;
  const DuCPParamDesc *params;
  int param_count;
  const DuCPTextureDesc *textures;
  int texture_count;
  const DuCPBufferDesc *buffers;
  int buffer_count;
  const DuCPSubPassDesc *passes;
  int pass_count;
};

using DuManifestVisitFn = void (*)(const DuCPManifestDesc *manifest, void *user_data);

/* Auxiliary per-frame context passed from EEVEE, Cycles viewport prepass, or Cycles F12. */
struct DuFrameAuxContext {
  float winmat[16];
  float wininv[16];
  float viewmat[16];
  float viewinv[16];
  float prev_persmat[16];
  float camera_pos[4]; /* xyz: world cam pos, w: is_perspective (1/0) */
  int width;
  int height;
  int frame;
  double fps;
  bool is_cycles;
  bool is_image_render;
  bool is_playback;
  bool use_evaluated;
  uint64_t view_key;

  /* Optional geometry / GBuffer textures (nullptr when unavailable at current stage). */
  DuGpuTexture *depth_tx;
  DuGpuTexture *prepass_normal_tx;
  bool prepass_normal_is_signed; /* true: raw [-1..1] float, false: N*0.5+0.5 */
  DuGpuTexture *gbuf_header_tx;
  DuGpuTexture *gbuf_normal_tx;
  DuGpuTexture *gbuf_closure_tx;
  DuGpuTexture *opq_header_tx;
  DuGpuTexture *opq_normal_tx;
  DuGpuTexture *velocity_tx;
  DuGpuTexture *object_id_tx;
  DuGpuTexture *debug_aov_tx;     /* optional pre-captured EEVEE Pass Debug AOV */
  DuGpuTexture *decal_albedo_tx;  /* optional pre-rendered unlit decal albedo (premultiplied RGBA) */
  DuGpuTexture *ed_ao_shadow_tx;  /* optional Edge Detection (AO, shade, cast_vis, lin_z) */
  DuGpuTexture *bent_normal_tx;   /* optional EEVEE RG16F world-space octahedral Bent Normal */
};

/* Host-provided function table implemented inside blender.exe. */
struct DuCoreHostAPI {
  uint32_t abi_version;

  const char *(*program_dir_get)();

  /* Scene / IDProperty access */
  const DuIDPropHandle *(*get_pp_group)(const DuSceneHandle *scene, bool use_evaluated);
  bool (*idp_bool)(const DuIDPropHandle *pp, const char *name, bool fallback);
  int (*idp_int)(const DuIDPropHandle *pp, const char *name, int fallback);
  float (*idp_float)(const DuIDPropHandle *pp, const char *name, float fallback);
  void (*idp_float_vec)(const DuIDPropHandle *pp, const char *name, float *out, int count);
  DuGpuTexture *(*idp_acquire_image_gpu_tex)(const DuIDPropHandle *pp, const char *name);
  void (*scene_time_get)(const DuSceneHandle *scene, int *r_frame, double *r_fps);

  /* Shaders */
  DuGpuShader *(*shader_get_static)(const char *info_name);
  DuGpuShader *(*shader_compile_pygpu_compute)(const DuPyComputeDesc *desc);
  void (*shader_free)(DuGpuShader *shader);
  void (*shader_bind)(DuGpuShader *shader);
  void (*shader_unbind)();
  void (*compute_dispatch)(DuGpuShader *shader, int gx, int gy, int gz);

  /* Textures */
  DuGpuTexture *(*tex_create_2d)(const char *name,
                                 int w,
                                 int h,
                                 uint32_t fmt, /* DuTexFormat */
                                 bool shader_write,
                                 const void *initial_data);
  DuGpuTexture *(*tex_create_3d)(const char *name, int w, int h, int d, uint32_t fmt);
  DuGpuTexture *(*tex_create_2d_array)(const char *name, int w, int h, int layers, uint32_t fmt);
  void (*tex_free)(DuGpuTexture *tex);
  int (*tex_width)(DuGpuTexture *tex);
  int (*tex_height)(DuGpuTexture *tex);
  void (*tex_update_ubytes)(DuGpuTexture *tex, const void *data);
  void (*tex_copy)(DuGpuTexture *dst, DuGpuTexture *src);
  void (*tex_bind_ex)(DuGpuTexture *tex, uint32_t filter, uint32_t wrap, int slot);
  void (*tex_image_bind)(DuGpuTexture *tex, int slot);
  void (*tex_image_unbind_all)();

  /* Uniform Buffers */
  DuGpuUniformBuf *(*ubo_create)(size_t size, const void *data, const char *name);
  void (*ubo_update)(DuGpuUniformBuf *ubo, const void *data);
  void (*ubo_bind)(DuGpuUniformBuf *ubo, int slot);
  void (*ubo_free)(DuGpuUniformBuf *ubo);

  /* Sync & Debug */
  void (*memory_barrier)(uint32_t bits);
  void (*debug_group_begin)(const char *name);
  void (*debug_group_end)();

  /* Disk Assets & Manifest Parsing */
  bool (*load_disk_image_rgba8)(const char *filepath,
                                int *r_w,
                                int *r_h,
                                void **r_pixels,
                                void **r_handle);
  void (*free_disk_image)(void *handle);
  void (*parse_custom_pass_manifests)(const char *dir_path,
                                      DuManifestVisitFn visit_fn,
                                      void *user_data);
};

/* Plugin-provided function table exported by du_core_fx.dll. */
struct DuCorePluginExports {
  uint32_t abi_version;

  void (*on_unload)();
  void (*on_hot_reload)();

  bool (*is_post_process_enabled)(const DuSceneHandle *scene, bool use_evaluated);
  void (*apply_post_process)(const DuSceneHandle *scene,
                             DuGpuTexture *color_tx,
                             const DuFrameAuxContext *aux);

  void (*query_custom_pass_requirements)(const DuSceneHandle *scene,
                                         bool use_evaluated,
                                         bool is_cycles,
                                         bool *r_needs_gbuffer,
                                         bool *r_has_after_opaque,
                                         bool *r_has_after_fog,
                                         bool *r_has_post_fx);
  void (*run_custom_passes)(int stage,
                            const DuSceneHandle *scene,
                            DuGpuTexture *target_tx,
                            const DuFrameAuxContext *aux);
};

using DuCoreFxGetExportsFn = const DuCorePluginExports *(*)(const DuCoreHostAPI *host);
