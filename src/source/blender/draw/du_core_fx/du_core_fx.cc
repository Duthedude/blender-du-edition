/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup draw
 *
 * Hot-reloadable post-processing & Custom Pass Host v2 plugin (du_core_fx.dll).
 * Pure C++20: communicates exclusively with blender.exe via DuCoreHostAPI.
 */

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "du_core_host_api.hh"

namespace {

const DuCoreHostAPI *g_host = nullptr;

/* -------------------------------------------------------------------- */
/* Math helpers (standalone, no BLI headers)                            */
/* -------------------------------------------------------------------- */

struct f2 {
  float x = 0.0f, y = 0.0f;
};
struct f3 {
  float x = 0.0f, y = 0.0f, z = 0.0f;
};
struct f4 {
  float x = 0.0f, y = 0.0f, z = 0.0f, w = 0.0f;
};
struct i4 {
  int x = 0, y = 0, z = 0, w = 0;
};

static inline float clampf(float v, float lo, float hi)
{
  return (v < lo) ? lo : ((v > hi) ? hi : v);
}
static inline int clampi(int v, int lo, int hi)
{
  return (v < lo) ? lo : ((v > hi) ? hi : v);
}
static inline float maxf(float a, float b)
{
  return (a > b) ? a : b;
}
static inline int maxi(int a, int b)
{
  return (a > b) ? a : b;
}
static inline float lerpf(float a, float b, float t)
{
  return a + (b - a) * t;
}
static inline int div_ceil(int a, int b)
{
  return (a + b - 1) / b;
}

static uint64_t fnv1a_hash(const std::string &s)
{
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) {
    h ^= c;
    h *= 1099511628211ULL;
  }
  return h;
}

static void mat4_mul_colmajor(const float a[16], const float b[16], float out[16])
{
  for (int c = 0; c < 4; c++) {
    for (int r = 0; r < 4; r++) {
      out[c * 4 + r] = a[0 * 4 + r] * b[c * 4 + 0] + a[1 * 4 + r] * b[c * 4 + 1] +
                       a[2 * 4 + r] * b[c * 4 + 2] + a[3 * 4 + r] * b[c * 4 + 3];
    }
  }
}

/* -------------------------------------------------------------------- */
/* Shared UBO layouts (must match draw_post_process_shared.hh)          */
/* -------------------------------------------------------------------- */

constexpr int PP_LOCAL_EXP_GRID_DEPTH = 32;
constexpr int PP_LOCAL_EXP_TILE_SIZE = 32;
constexpr int PP_TONEMAP_NONE = 0;
constexpr int PP_TONEMAP_ACES = 2;
constexpr int PP_BLOOM_ADDITIVE = 0;
constexpr int PP_FILM_GRAIN_THIN1 = 0;
constexpr int PP_FILM_GRAIN_CUSTOM = 10;

struct alignas(16) PPLocalExpData {
  f4 viewport_size;
  f4 grid_size;
  f4 params0;
  f4 params1;
};

struct alignas(16) PPBloomData {
  i4 size_params;
  f4 threshold_params;
  f4 filter_params;
  f4 extra_params;
};

struct alignas(16) PPFlareData {
  i4 size_samples;
  f4 params1;
  f4 params2;
  f4 params3;
  f4 streak_params;
  f4 warped_scale;
  f4 tint_color;
};

struct alignas(16) PPUberData {
  i4 flags0;
  i4 flags1;
  i4 flags2;
  i4 img_params;
  f4 ca_bloom_params;
  f4 bloom_tint;
  f4 bloom_curve;
  f4 vig_color_intensity;
  f4 vig_params;
  f4 vig_extra;
  f4 color_filter;
  f4 wb_lms;
  f4 split_shadows;
  f4 split_highlights;
  f4 smh_shadows;
  f4 smh_midtones;
  f4 smh_highlights;
  f4 smh_extra;
  f4 lgg_lift;
  f4 lgg_gamma;
  f4 lgg_gain;
  f4 hable_curve;
  f4 hable_toe_a;
  f4 hable_toe_b;
  f4 hable_mid_a;
  f4 hable_mid_b;
  f4 hable_sho_a;
  f4 hable_sho_b;
};

struct alignas(16) PPSharpenData {
  i4 size_flags;
  f4 params;
};

struct alignas(16) PPFilmGrainData {
  i4 size_flags;
  f4 grain_params;
  f4 tex_params;
};

/* -------------------------------------------------------------------- */
/* Unity HDRP ColorUtils & HableCurve                                   */
/* -------------------------------------------------------------------- */

static inline float gamma_to_linear(float c)
{
  c = maxf(c, 0.0f);
  return (c <= 0.04045f) ? (c / 12.92f) : std::pow((c + 0.055f) / 1.055f, 2.4f);
}
static inline f3 gamma_to_linear(f3 c)
{
  return {gamma_to_linear(c.x), gamma_to_linear(c.y), gamma_to_linear(c.z)};
}
static inline float linear_to_srgb_s(float c)
{
  c = clampf(c, 0.0f, 1.0f);
  return (c <= 0.0031308f) ? (c * 12.92f) : (1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f);
}
static inline f3 linear_to_srgb(f3 c)
{
  return {linear_to_srgb_s(c.x), linear_to_srgb_s(c.y), linear_to_srgb_s(c.z)};
}
static inline float unity_luma(f3 c)
{
  return c.x * 0.2126729f + c.y * 0.7151522f + c.z * 0.0721750f;
}

static f3 color_balance_to_lms(float temperature, float tint)
{
  float t1 = temperature / 65.0f;
  float t2 = tint / 65.0f;
  float x = 0.31271f - t1 * ((t1 < 0.0f) ? 0.1f : 0.05f);
  float y = maxf((2.87f * x - 3.0f * x * x - 0.27509507f) + t2 * 0.05f, 1e-4f);
  float X = x / y;
  float Z = (1.0f - x - y) / y;
  float L = 0.7328f * X + 0.4296f - 0.1624f * Z;
  float M = -0.7036f * X + 1.6975f + 0.0061f * Z;
  float S = 0.0030f * X + 0.0136f + 0.9834f * Z;
  return {0.949237f / maxf(L, 1e-4f), 1.03542f / maxf(M, 1e-4f), 1.08728f / maxf(S, 1e-4f)};
}

static void prepare_smh(f4 in_sh, f4 in_mid, f4 in_hi, f3 &out_sh, f3 &out_mid, f3 &out_hi)
{
  auto prep = [](f4 v) -> f3 {
    f3 lin = gamma_to_linear({v.x, v.y, v.z});
    float w = v.w * ((v.w < 0.0f) ? 1.0f : 4.0f);
    return {maxf(lin.x + w, 0.0f), maxf(lin.y + w, 0.0f), maxf(lin.z + w, 0.0f)};
  };
  out_sh = prep(in_sh);
  out_mid = prep(in_mid);
  out_hi = prep(in_hi);
}

static void prepare_lgg(f4 in_l, f4 in_g, f4 in_n, f3 &out_l, f3 &out_g, f3 &out_n)
{
  f3 l = gamma_to_linear({in_l.x, in_l.y, in_l.z});
  l = {l.x * 0.15f, l.y * 0.15f, l.z * 0.15f};
  float ll = unity_luma(l);
  out_l = {l.x - ll + in_l.w, l.y - ll + in_l.w, l.z - ll + in_l.w};

  f3 g = gamma_to_linear({in_g.x, in_g.y, in_g.z});
  g = {g.x * 0.8f, g.y * 0.8f, g.z * 0.8f};
  float lg = unity_luma(g);
  float gw = in_g.w + 1.0f;
  out_g = {1.0f / maxf(g.x - lg + gw, 1e-3f),
           1.0f / maxf(g.y - lg + gw, 1e-3f),
           1.0f / maxf(g.z - lg + gw, 1e-3f)};

  f3 n = gamma_to_linear({in_n.x, in_n.y, in_n.z});
  n = {n.x * 0.8f, n.y * 0.8f, n.z * 0.8f};
  float ln = unity_luma(n);
  float nw = in_n.w + 1.0f;
  out_n = {n.x - ln + nw, n.y - ln + nw, n.z - ln + nw};
}

struct HableSeg {
  float ox = 0.0f, oy = 0.0f, sx = 1.0f, sy = 1.0f, ln_a = 0.0f, b = 1.0f;
  float eval(float x) const
  {
    float x0 = (x - ox) * sx;
    float y0 = (x0 > 0.0f) ? std::exp(ln_a + b * std::log(x0)) : 0.0f;
    return y0 * sy + oy;
  }
};

static void hable_solve_ab(float &ln_a, float &b, float x0, float y0, float m)
{
  y0 = maxf(y0, 1e-6f);
  x0 = maxf(x0, 1e-6f);
  b = (m * x0) / y0;
  ln_a = std::log(y0) - b * std::log(x0);
}

static void hable_init(float toe_strength,
                       float toe_length,
                       float shoulder_strength,
                       float shoulder_length,
                       float shoulder_angle,
                       float gamma,
                       PPUberData &u)
{
  toe_length = std::pow(clampf(toe_length, 0.0f, 1.0f), 2.2f);
  toe_strength = clampf(toe_strength, 0.0f, 1.0f);
  shoulder_angle = clampf(shoulder_angle, 0.0f, 1.0f);
  shoulder_strength = clampf(shoulder_strength, 1e-5f, 1.0f - 1e-5f);
  shoulder_length = maxf(0.0f, shoulder_length);
  gamma = maxf(1e-5f, gamma);

  float x0 = toe_length * 0.5f;
  float y0 = (1.0f - toe_strength) * x0;
  float rem_y = 1.0f - y0;
  float init_w = x0 + rem_y;
  float y1_off = (1.0f - shoulder_strength) * rem_y;
  float x1 = x0 + y1_off;
  float y1 = y0 + y1_off;
  float extra_w = std::pow(2.0f, shoulder_length) - 1.0f;
  float W = maxf(init_w + extra_w, 1e-4f);

  float over_x = (W * 2.0f) * shoulder_angle * shoulder_length;
  float over_y = 0.5f * shoulder_angle * shoulder_length;
  float inv_w = 1.0f / W;
  float nx0 = x0 * inv_w;
  float nx1 = x1 * inv_w;
  float n_over_x = over_x * inv_w;
  float dx = nx1 - nx0;
  float dy = y1 - y0;
  float m = (std::abs(dx) < 1e-6f) ? 1.0f : (dy / dx);
  float b_lin = y0 - nx0 * m;

  HableSeg seg[3];
  seg[1].ox = -(b_lin / maxf(m, 1e-6f));
  seg[1].ln_a = gamma * std::log(maxf(m, 1e-6f));
  seg[1].b = gamma;

  auto deriv = [&](float x) -> float {
    return gamma * m * std::pow(maxf(m * x + b_lin, 1e-6f), gamma - 1.0f);
  };
  float py0 = maxf(1e-5f, std::pow(maxf(y0, 0.0f), gamma));
  float py1 = maxf(1e-5f, std::pow(maxf(y1, 0.0f), gamma));
  float p_over_y = std::pow(1.0f + over_y, gamma) - 1.0f;

  hable_solve_ab(seg[0].ln_a, seg[0].b, nx0, py0, deriv(nx0));
  hable_solve_ab(
      seg[2].ln_a, seg[2].b, (1.0f + n_over_x) - nx1, (1.0f + p_over_y) - py1, deriv(nx1));
  seg[2].ox = 1.0f + n_over_x;
  seg[2].oy = 1.0f + p_over_y;
  seg[2].sx = -1.0f;
  seg[2].sy = -1.0f;

  float sc = seg[2].eval(1.0f);
  float inv_sc = (std::abs(sc) > 1e-6f) ? (1.0f / sc) : 1.0f;
  for (int i = 0; i < 3; i++) {
    seg[i].oy *= inv_sc;
    seg[i].sy *= inv_sc;
  }

  u.hable_curve = {inv_w, nx0, nx1, gamma};
  u.hable_toe_a = {seg[0].ox, seg[0].oy, seg[0].sx, seg[0].sy};
  u.hable_toe_b = {seg[0].ln_a, seg[0].b, 0.0f, 0.0f};
  u.hable_mid_a = {seg[1].ox, seg[1].oy, seg[1].sx, seg[1].sy};
  u.hable_mid_b = {seg[1].ln_a, seg[1].b, 0.0f, 0.0f};
  u.hable_sho_a = {seg[2].ox, seg[2].oy, seg[2].sx, seg[2].sy};
  u.hable_sho_b = {seg[2].ln_a, seg[2].b, 0.0f, 0.0f};
}

/* -------------------------------------------------------------------- */
/* Film Grain Preset Textures (10 official Unity HDRP 512x512 PNGs)     */
/* -------------------------------------------------------------------- */

static std::array<DuGpuTexture *, 10> g_fg_presets = {};
static const char *kFgFiles[10] = {
    "Thin01.png",
    "Thin02.png",
    "Medium01.png",
    "Medium02.png",
    "Medium03.png",
    "Medium04.png",
    "Medium05.png",
    "Medium06.png",
    "Large01.png",
    "Large02.png",
};

static DuGpuTexture *get_fg_preset_tex(int idx)
{
  if (idx < 0 || idx >= 10) {
    return nullptr;
  }
  if (g_fg_presets[idx]) {
    return g_fg_presets[idx];
  }
  const std::filesystem::path p = std::filesystem::path(g_host->program_dir_get()) / "5.3" /
                                  "datafiles" / "film_grain" / kFgFiles[idx];
  int w = 0, h = 0;
  void *pixels = nullptr;
  void *handle = nullptr;
  if (!g_host->load_disk_image_rgba8(p.string().c_str(), &w, &h, &pixels, &handle)) {
    return nullptr;
  }
  DuGpuTexture *tex = g_host->tex_create_2d(kFgFiles[idx], w, h, DU_TEX_RGBA8_UNORM, false, nullptr);
  if (tex) {
    g_host->tex_update_ubytes(tex, pixels);
  }
  g_host->free_disk_image(handle);
  g_fg_presets[idx] = tex;
  return tex;
}

/* -------------------------------------------------------------------- */
/* HDRP Post-Processing Settings & Runner                               */
/* -------------------------------------------------------------------- */

struct PPSettings {
  bool use_bloom = false;
  float bloom_threshold = 0.9f, bloom_intensity = 0.0f, bloom_scatter = 0.7f;
  f3 bloom_tint = {1, 1, 1};
  float bloom_clamp = 65472.0f;
  int bloom_blend_mode = PP_BLOOM_ADDITIVE;
  bool bloom_res_independent = true;
  float bloom_anamorphic = 0.0f;

  bool use_ca = false;
  int ca_mode = 0; /* 0 = RADIAL, 1 = HORIZONTAL */
  float ca_intensity = 0.0f;
  int ca_max_samples = 6;

  bool use_color_adj = false;
  float post_exposure = 0.0f, contrast = 0.0f;
  f3 color_filter = {1, 1, 1};
  float hue_shift = 0.0f, saturation = 0.0f;

  bool use_lgg = false;
  f3 lgg_lift = {1, 1, 1}, lgg_gamma = {1, 1, 1}, lgg_gain = {1, 1, 1};
  float lgg_lift_w = 0.0f, lgg_gamma_w = 0.0f, lgg_gain_w = 0.0f;

  bool use_flare = false;
  float lf_intensity = 0.0f;
  f3 lf_tint = {1, 1, 1};
  int lf_bloom_mip = 1;
  float lf_first = 1.0f, lf_second = 1.0f, lf_warped = 1.0f;
  f2 lf_warped_scale = {1, 1};
  int lf_samples = 1;
  float lf_dimmer = 0.5f, lf_vig = 1.0f, lf_start = 1.25f, lf_scale = 1.5f;
  float lf_st_int = 0.0f, lf_st_len = 0.5f, lf_st_ori = 0.0f, lf_st_thr = 0.25f;
  float lf_ca_int = 0.5f;
  int lf_ca_samples = 3;

  bool use_smh = false;
  f3 smh_s = {1, 1, 1}, smh_m = {1, 1, 1}, smh_h = {1, 1, 1};
  float smh_sw = 0.0f, smh_mw = 0.0f, smh_hw = 0.0f;
  float smh_ss = 0.0f, smh_se = 0.3f, smh_hs = 0.55f, smh_he = 1.0f;

  bool use_sharpen = false;
  float sh_cas_int = 0.5f, sh_cas_rad = 1.0f;
  bool sh_res_indep = true, sh_lce = true;
  float sh_lce_int = 0.3f, sh_lce_rad = 2.0f;

  bool use_split = false;
  f3 split_s = {0.5f, 0.5f, 0.5f}, split_h = {0.5f, 0.5f, 0.5f};
  float split_bal = 0.0f;

  bool use_tm = false;
  int tm_mode = PP_TONEMAP_NONE;
  bool tm_full_aces = false;
  float tm_toe_s = 0.0f, tm_toe_l = 0.5f, tm_sho_s = 0.0f, tm_sho_l = 0.5f, tm_sho_a = 0.0f,
        tm_gamma = 1.0f;
  bool tm_local = false;
  float tm_lh = 0.75f, tm_ls = 0.75f, tm_ld = 1.0f, tm_lb = 0.6f, tm_lmg = 0.0f, tm_lmax = 4.0f;

  bool use_vig = false;
  f3 vig_col = {0, 0, 0};
  f2 vig_center = {0.5f, 0.5f};
  float vig_int = 0.0f, vig_smooth = 0.2f, vig_round = 1.0f;
  bool vig_rounded = false;

  bool use_wb = false;
  float wb_temp = 0.0f, wb_tint = 0.0f;

  bool use_fg = false;
  int fg_type = PP_FILM_GRAIN_THIN1;
  float fg_int = 0.0f, fg_resp = 0.8f, fg_scale = 1.0f;
  bool fg_res_indep = true, fg_anim = true, fg_ignore_tl = true;
  DuGpuTexture *fg_custom_tex = nullptr;

  bool use_pd = false;
  int pd_mode = 0;
  float pd_exposure = 1.0f;
  float pd_depth_far = 50.0f;
  float pd_split = 0.0f;
  bool pd_bypass_tm = true;
  bool pd_dim_sky = true;

  bool use_ed = false;
  float ed_intensity = 1.0f, ed_contour_thick = 2.5f, ed_depth_thresh = 0.05f,
        ed_view_angle_comp = 1.0f;
  float ed_depth_strength = 1.0f, ed_sky_thick = 1.0f, ed_detail_thick = 1.0f,
        ed_normal_thresh = 0.4f;
  float ed_normal_strength = 1.0f, ed_detail_intensity = 1.0f, ed_edge_softness = 0.0f,
        ed_bg_opacity = 1.0f;
  float ed_fade_start = 50.0f, ed_fade_end = 150.0f, ed_edge_jitter = 0.0f, ed_noise_scale = 50.0f;
  float ed_noise_cutout = 0.0f, ed_ref_res = 1080.0f, ed_decal_opacity = 1.0f;
  f2 ed_depth_remap = {0.0f, 1.0f}, ed_normal_remap = {0.0f, 1.0f};
  f3 ed_edge_color = {0.0f, 0.0f, 0.0f}, ed_detail_color = {0.0f, 0.0f, 0.0f},
     ed_bg_color = {1.0f, 1.0f, 1.0f};
  int ed_blend_mode = 0, ed_kernel = 0, ed_shadow_mode = 0;
  bool ed_exclude_skybox = false, ed_scale_with_res = true, ed_show_decal_albedo = false;
  bool ed_use_ao = false;
  float ed_ao_opacity = 0.65f, ed_ao_power = 1.2f, ed_ao_radius = 0.75f;
  f3 ed_ao_color = {0.15f, 0.15f, 0.18f};
  bool ed_use_shadows = false;
  float ed_shadow_opacity = 0.55f, ed_shadow_threshold = 0.45f, ed_shadow_softness = 0.15f;
  f3 ed_shadow_color = {0.22f, 0.22f, 0.26f};
  bool ed_use_shadow_edges = false;
  float ed_shadow_edge_thick = 1.5f, ed_shadow_edge_thresh = 0.20f, ed_shadow_edge_strength = 1.0f;
  f3 ed_shadow_edge_color = {0.0f, 0.0f, 0.0f};
};

static f2 read_f2(const DuIDPropHandle *pp, const char *n, f2 def)
{
  float v[2] = {def.x, def.y};
  g_host->idp_float_vec(pp, n, v, 2);
  return {v[0], v[1]};
}
static f3 read_f3(const DuIDPropHandle *pp, const char *n, f3 def)
{
  float v[3] = {def.x, def.y, def.z};
  g_host->idp_float_vec(pp, n, v, 3);
  return {v[0], v[1], v[2]};
}

static bool read_pp_settings(const DuSceneHandle *scene, bool use_eval, PPSettings &s, bool acquire_tex)
{
  const DuIDPropHandle *pp = g_host->get_pp_group(scene, use_eval);
  if (!pp) {
    return false;
  }
  s.use_bloom = g_host->idp_bool(pp, "use_bloom", false);
  s.bloom_threshold = maxf(g_host->idp_float(pp, "bloom_threshold", 0.9f), 0.0f);
  s.bloom_intensity = maxf(g_host->idp_float(pp, "bloom_intensity", 0.0f), 0.0f);
  s.bloom_scatter = clampf(g_host->idp_float(pp, "bloom_scatter", 0.7f), 0.0f, 1.0f);
  s.bloom_tint = read_f3(pp, "bloom_tint", {1, 1, 1});
  s.bloom_clamp = maxf(g_host->idp_float(pp, "bloom_clamp", 65472.0f), 1.0f);
  s.bloom_blend_mode = clampi(g_host->idp_int(pp, "bloom_blend_mode", PP_BLOOM_ADDITIVE), 0, 4);
  s.bloom_res_independent = g_host->idp_bool(pp, "bloom_resolution_independent", true);
  s.bloom_anamorphic = clampf(g_host->idp_float(pp, "bloom_anamorphic", 0.0f), -1.0f, 1.0f);

  s.use_ca = g_host->idp_bool(pp, "use_chromatic_aberration", false);
  s.ca_mode = clampi(g_host->idp_int(pp, "ca_mode", 0), 0, 1);
  s.ca_intensity = clampf(g_host->idp_float(pp, "ca_intensity", 0.0f), 0.0f, 1.0f);
  s.ca_max_samples = clampi(g_host->idp_int(pp, "ca_max_samples", 6), 3, 24);

  s.use_color_adj = g_host->idp_bool(pp, "use_color_adjustments", false);
  s.post_exposure = g_host->idp_float(pp, "ca_post_exposure", 0.0f);
  s.contrast = clampf(g_host->idp_float(pp, "ca_contrast", 0.0f), -100.0f, 100.0f);
  s.color_filter = read_f3(pp, "ca_color_filter", {1, 1, 1});
  s.hue_shift = clampf(g_host->idp_float(pp, "ca_hue_shift", 0.0f), -180.0f, 180.0f);
  s.saturation = clampf(g_host->idp_float(pp, "ca_saturation", 0.0f), -100.0f, 100.0f);

  s.use_lgg = g_host->idp_bool(pp, "use_lift_gamma_gain", false);
  s.lgg_lift = read_f3(pp, "lgg_lift", {1, 1, 1});
  s.lgg_lift_w = g_host->idp_float(pp, "lgg_lift_w", 0.0f);
  s.lgg_gamma = read_f3(pp, "lgg_gamma", {1, 1, 1});
  s.lgg_gamma_w = g_host->idp_float(pp, "lgg_gamma_w", 0.0f);
  s.lgg_gain = read_f3(pp, "lgg_gain", {1, 1, 1});
  s.lgg_gain_w = g_host->idp_float(pp, "lgg_gain_w", 0.0f);

  s.use_flare = g_host->idp_bool(pp, "use_lens_flare", false);
  s.lf_intensity = maxf(g_host->idp_float(pp, "lf_intensity", 0.0f), 0.0f);
  s.lf_tint = read_f3(pp, "lf_tint", {1, 1, 1});
  s.lf_bloom_mip = clampi(g_host->idp_int(pp, "lf_bloom_mip", 1), 0, 5);
  s.lf_first = maxf(g_host->idp_float(pp, "lf_first_flare_intensity", 1.0f), 0.0f);
  s.lf_second = maxf(g_host->idp_float(pp, "lf_secondary_flare_intensity", 1.0f), 0.0f);
  s.lf_warped = maxf(g_host->idp_float(pp, "lf_warped_flare_intensity", 1.0f), 0.0f);
  s.lf_warped_scale = read_f2(pp, "lf_warped_flare_scale", {1, 1});
  s.lf_samples = clampi(g_host->idp_int(pp, "lf_samples", 1), 1, 3);
  s.lf_dimmer = clampf(g_host->idp_float(pp, "lf_sample_dimmer", 0.5f), 0.1f, 1.0f);
  s.lf_vig = clampf(g_host->idp_float(pp, "lf_vignette_effect", 1.0f), 0.0f, 1.0f);
  s.lf_start = clampf(g_host->idp_float(pp, "lf_starting_position", 1.25f), 1.0f, 3.0f);
  s.lf_scale = clampf(g_host->idp_float(pp, "lf_scale", 1.5f), 1.0f, 4.0f);
  s.lf_st_int = maxf(g_host->idp_float(pp, "lf_streaks_intensity", 0.0f), 0.0f);
  s.lf_st_len = clampf(g_host->idp_float(pp, "lf_streaks_length", 0.5f), 0.0f, 1.0f);
  s.lf_st_ori = g_host->idp_float(pp, "lf_streaks_orientation", 0.0f);
  s.lf_st_thr = maxf(g_host->idp_float(pp, "lf_streaks_threshold", 0.25f), 0.0f);
  s.lf_ca_int = clampf(g_host->idp_float(pp, "lf_chromatic_aberration", 0.5f), 0.0f, 1.0f);
  s.lf_ca_samples = clampi(g_host->idp_int(pp, "lf_chromatic_aberration_samples", 3), 3, 8);

  s.use_smh = g_host->idp_bool(pp, "use_smh", false);
  s.smh_s = read_f3(pp, "smh_shadows", {1, 1, 1});
  s.smh_sw = g_host->idp_float(pp, "smh_shadows_w", 0.0f);
  s.smh_m = read_f3(pp, "smh_midtones", {1, 1, 1});
  s.smh_mw = g_host->idp_float(pp, "smh_midtones_w", 0.0f);
  s.smh_h = read_f3(pp, "smh_highlights", {1, 1, 1});
  s.smh_hw = g_host->idp_float(pp, "smh_highlights_w", 0.0f);
  s.smh_ss = g_host->idp_float(pp, "smh_shadows_start", 0.0f);
  s.smh_se = g_host->idp_float(pp, "smh_shadows_end", 0.3f);
  s.smh_hs = g_host->idp_float(pp, "smh_highlights_start", 0.55f);
  s.smh_he = g_host->idp_float(pp, "smh_highlights_end", 1.0f);

  s.use_sharpen = g_host->idp_bool(pp, "use_sharpening_tools", false);
  s.sh_cas_int = clampf(g_host->idp_float(pp, "st_cas_intensity", 0.35f), 0.0f, 1.0f);
  s.sh_cas_rad = clampf(g_host->idp_float(pp, "st_cas_radius", 1.0f), 0.1f, 4.0f);
  s.sh_res_indep = g_host->idp_bool(pp, "st_resolution_independent", true);
  s.sh_lce = g_host->idp_bool(pp, "st_enable_lce", false);
  s.sh_lce_int = clampf(g_host->idp_float(pp, "st_lce_strength", 0.25f), 0.0f, 2.0f);
  s.sh_lce_rad = clampf(g_host->idp_float(pp, "st_lce_radius", 2.5f), 0.5f, 8.0f);

  s.use_split = g_host->idp_bool(pp, "use_split_toning", false);
  s.split_s = read_f3(pp, "st_shadows", {0.5f, 0.5f, 0.5f});
  s.split_h = read_f3(pp, "st_highlights", {0.5f, 0.5f, 0.5f});
  s.split_bal = clampf(g_host->idp_float(pp, "st_balance", 0.0f), -100.0f, 100.0f);

  s.use_tm = g_host->idp_bool(pp, "use_tonemapping", false);
  s.tm_mode = clampi(g_host->idp_int(pp, "tm_mode", PP_TONEMAP_NONE), 0, 6);
  s.tm_full_aces = g_host->idp_bool(pp, "tm_use_full_aces", false);
  s.tm_toe_s = clampf(g_host->idp_float(pp, "tm_toe_strength", 0.0f), 0.0f, 1.0f);
  s.tm_toe_l = clampf(g_host->idp_float(pp, "tm_toe_length", 0.5f), 0.0f, 1.0f);
  s.tm_sho_s = clampf(g_host->idp_float(pp, "tm_shoulder_strength", 0.0f), 0.0f, 1.0f);
  s.tm_sho_l = maxf(g_host->idp_float(pp, "tm_shoulder_length", 0.5f), 0.0f);
  s.tm_sho_a = clampf(g_host->idp_float(pp, "tm_shoulder_angle", 0.0f), 0.0f, 1.0f);
  s.tm_gamma = maxf(g_host->idp_float(pp, "tm_gamma", 1.0f), 0.001f);
  s.tm_local = g_host->idp_bool(pp, "tm_use_adaptive_local", false);
  s.tm_lh = clampf(g_host->idp_float(pp, "tm_local_highlight_contrast", 0.75f), 0.0f, 1.0f);
  s.tm_ls = clampf(g_host->idp_float(pp, "tm_local_shadow_contrast", 0.75f), 0.0f, 1.0f);
  s.tm_ld = clampf(g_host->idp_float(pp, "tm_local_detail_strength", 1.0f), 0.0f, 2.0f);
  s.tm_lb = clampf(g_host->idp_float(pp, "tm_local_blurred_lum_blend", 0.6f), 0.0f, 1.0f);
  s.tm_lmg = clampf(g_host->idp_float(pp, "tm_local_middle_grey_bias", 0.0f), -2.0f, 2.0f);
  s.tm_lmax = clampf(g_host->idp_float(pp, "tm_local_max_ev", 4.0f), 0.5f, 8.0f);

  s.use_vig = g_host->idp_bool(pp, "use_vignette", false);
  s.vig_col = read_f3(pp, "vig_color", {0, 0, 0});
  s.vig_center = read_f2(pp, "vig_center", {0.5f, 0.5f});
  s.vig_int = clampf(g_host->idp_float(pp, "vig_intensity", 0.0f), 0.0f, 1.0f);
  s.vig_smooth = clampf(g_host->idp_float(pp, "vig_smoothness", 0.2f), 0.01f, 1.0f);
  s.vig_round = clampf(g_host->idp_float(pp, "vig_roundness", 1.0f), 0.0f, 1.0f);
  s.vig_rounded = g_host->idp_bool(pp, "vig_rounded", false);

  s.use_wb = g_host->idp_bool(pp, "use_white_balance", false);
  s.wb_temp = clampf(g_host->idp_float(pp, "wb_temperature", 0.0f), -100.0f, 100.0f);
  s.wb_tint = clampf(g_host->idp_float(pp, "wb_tint", 0.0f), -100.0f, 100.0f);

  s.use_fg = g_host->idp_bool(pp, "use_film_grain", false);
  s.fg_type = clampi(g_host->idp_int(pp, "fg_type", PP_FILM_GRAIN_THIN1), 0, PP_FILM_GRAIN_CUSTOM);
  s.fg_int = clampf(g_host->idp_float(pp, "fg_intensity", 0.0f), 0.0f, 1.0f);
  s.fg_resp = clampf(g_host->idp_float(pp, "fg_response", 0.8f), 0.0f, 1.0f);
  s.fg_scale = clampf(g_host->idp_float(pp, "fg_scale", 1.0f), 0.1f, 10.0f);
  s.fg_res_indep = g_host->idp_bool(pp, "fg_resolution_independent", true);
  s.fg_anim = g_host->idp_bool(pp, "fg_animate", true);
  s.fg_ignore_tl = g_host->idp_bool(pp, "fg_ignore_timeline", true);
  if (acquire_tex && s.use_fg && s.fg_int > 1e-4f && s.fg_type == PP_FILM_GRAIN_CUSTOM) {
    s.fg_custom_tex = g_host->idp_acquire_image_gpu_tex(pp, "fg_texture");
  }

  s.use_pd = g_host->idp_bool(pp, "use_pass_debug", false);
  s.pd_mode = clampi(g_host->idp_int(pp, "pd_mode", 0), 0, 12);
  s.pd_exposure = clampf(g_host->idp_float(pp, "pd_exposure", 1.0f), 0.01f, 100.0f);
  s.pd_depth_far = maxf(g_host->idp_float(pp, "pd_depth_far", 50.0f), 0.1f);
  s.pd_split = clampf(g_host->idp_float(pp, "pd_split", 0.0f), 0.0f, 1.0f);
  s.pd_bypass_tm = g_host->idp_bool(pp, "pd_bypass_tonemap", true);
  s.pd_dim_sky = g_host->idp_bool(pp, "pd_show_sky_checker", true);

  s.use_ed = g_host->idp_bool(pp, "use_edge_detection", false);
  s.ed_intensity = clampf(g_host->idp_float(pp, "ed_intensity", 1.0f), 0.0f, 1.0f);
  s.ed_contour_thick = clampf(g_host->idp_float(pp, "ed_contour_thickness", 2.5f), 0.5f, 10.0f);
  s.ed_depth_thresh = clampf(g_host->idp_float(pp, "ed_depth_threshold", 0.05f), 0.001f, 0.2f);
  s.ed_view_angle_comp = clampf(g_host->idp_float(pp, "ed_depth_view_angle_comp", 1.0f), 0.0f, 2.0f);
  s.ed_depth_strength = clampf(g_host->idp_float(pp, "ed_depth_edge_strength", 1.0f), 0.0f, 5.0f);
  s.ed_sky_thick = clampf(g_host->idp_float(pp, "ed_sky_edge_thickness", 1.0f), 0.0f, 5.0f);
  s.ed_detail_thick = clampf(g_host->idp_float(pp, "ed_detail_thickness", 1.0f), 0.5f, 5.0f);
  s.ed_normal_thresh = clampf(g_host->idp_float(pp, "ed_normal_threshold", 0.4f), 0.01f, 2.0f);
  s.ed_normal_strength = clampf(g_host->idp_float(pp, "ed_normal_edge_strength", 1.0f), 0.0f, 5.0f);
  s.ed_detail_intensity = clampf(g_host->idp_float(pp, "ed_detail_intensity", 1.0f), 0.0f, 5.0f);
  s.ed_edge_softness = clampf(g_host->idp_float(pp, "ed_edge_softness", 0.0f), 0.0f, 1.0f);
  s.ed_bg_opacity = clampf(g_host->idp_float(pp, "ed_background_opacity", 1.0f), 0.0f, 1.0f);
  s.ed_fade_start = maxf(g_host->idp_float(pp, "ed_fade_start_distance", 50.0f), 0.0f);
  s.ed_fade_end = maxf(g_host->idp_float(pp, "ed_fade_end_distance", 150.0f), s.ed_fade_start + 0.01f);
  s.ed_edge_jitter = clampf(g_host->idp_float(pp, "ed_edge_jitter", 0.0f), 0.0f, 5.0f);
  s.ed_noise_scale = maxf(g_host->idp_float(pp, "ed_edge_noise_scale", 50.0f), 1.0f);
  s.ed_noise_cutout = clampf(g_host->idp_float(pp, "ed_edge_noise_cutout", 0.0f), 0.0f, 1.0f);
  s.ed_ref_res = maxf(g_host->idp_float(pp, "ed_reference_resolution", 1080.0f), 100.0f);
  s.ed_decal_opacity = clampf(g_host->idp_float(pp, "ed_decal_albedo_opacity", 1.0f), 0.0f, 1.0f);
  s.ed_depth_remap = read_f2(pp, "ed_depth_remap", {0.0f, 1.0f});
  s.ed_normal_remap = read_f2(pp, "ed_normal_remap", {0.0f, 1.0f});
  s.ed_edge_color = read_f3(pp, "ed_edge_color", {0.0f, 0.0f, 0.0f});
  s.ed_detail_color = read_f3(pp, "ed_detail_color", {0.0f, 0.0f, 0.0f});
  s.ed_bg_color = read_f3(pp, "ed_background_color", {1.0f, 1.0f, 1.0f});
  s.ed_blend_mode = clampi(g_host->idp_int(pp, "ed_blend_mode", 0), 0, 2);
  s.ed_kernel = clampi(g_host->idp_int(pp, "ed_kernel", 0), 0, 2);
  s.ed_exclude_skybox = g_host->idp_bool(pp, "ed_exclude_skybox", false);
  s.ed_scale_with_res = g_host->idp_bool(pp, "ed_scale_with_resolution", true);
  s.ed_show_decal_albedo = g_host->idp_bool(pp, "ed_show_decal_albedo", false);
  s.ed_use_ao = g_host->idp_bool(pp, "ed_use_ao", false);
  s.ed_ao_opacity = clampf(g_host->idp_float(pp, "ed_ao_opacity", 0.65f), 0.0f, 1.0f);
  s.ed_ao_power = clampf(g_host->idp_float(pp, "ed_ao_power", 1.2f), 0.1f, 5.0f);
  s.ed_ao_radius = clampf(g_host->idp_float(pp, "ed_ao_radius", 0.75f), 0.05f, 10.0f);
  s.ed_ao_color = read_f3(pp, "ed_ao_color", {0.15f, 0.15f, 0.18f});
  s.ed_use_shadows = g_host->idp_bool(pp, "ed_use_shadows", false);
  s.ed_shadow_mode = clampi(g_host->idp_int(pp, "ed_shadow_mode", 0), 0, 3);
  s.ed_shadow_opacity = clampf(g_host->idp_float(pp, "ed_shadow_opacity", 0.55f), 0.0f, 1.0f);
  s.ed_shadow_threshold = clampf(g_host->idp_float(pp, "ed_shadow_threshold", 0.45f), 0.01f, 0.99f);
  s.ed_shadow_softness = clampf(g_host->idp_float(pp, "ed_shadow_softness", 0.15f), 0.0f, 1.0f);
  s.ed_shadow_color = read_f3(pp, "ed_shadow_color", {0.22f, 0.22f, 0.26f});
  s.ed_use_shadow_edges = g_host->idp_bool(pp, "ed_use_shadow_edges", false);
  s.ed_shadow_edge_thick = clampf(g_host->idp_float(pp, "ed_shadow_edge_thickness", 1.5f), 0.5f, 6.0f);
  s.ed_shadow_edge_thresh = clampf(g_host->idp_float(pp, "ed_shadow_edge_threshold", 0.20f), 0.01f, 1.0f);
  s.ed_shadow_edge_strength = clampf(g_host->idp_float(pp, "ed_shadow_edge_strength", 1.0f), 0.0f, 5.0f);
  s.ed_shadow_edge_color = read_f3(pp, "ed_shadow_edge_color", {0.0f, 0.0f, 0.0f});
  return true;
}

static bool has_any_pp_effect(const PPSettings &s)
{
  const bool le = s.use_tm && s.tm_local &&
                  (s.tm_lh < 0.999f || s.tm_ls < 0.999f || std::abs(s.tm_ld - 1.0f) > 0.001f);
  const bool bl = s.use_bloom && s.bloom_intensity > 1e-4f;
  const bool lf = s.use_flare && s.lf_intensity > 1e-4f;
  const bool ca = s.use_ca && s.ca_intensity > 1e-4f;
  const bool vig = s.use_vig && s.vig_int > 1e-4f;
  const bool tm = s.use_tm && s.tm_mode != PP_TONEMAP_NONE;
  const bool sh = s.use_sharpen && ((s.sh_lce && s.sh_lce_int > 1e-4f) || s.sh_cas_int > 1e-4f);
  const bool fg = s.use_fg && s.fg_int > 1e-4f;
  const bool ed = s.use_ed && s.ed_intensity > 1e-4f;
  return le || bl || lf || ca || vig || s.use_color_adj || s.use_wb || s.use_split || s.use_smh ||
         s.use_lgg || tm || sh || fg || s.use_pd || ed;
}

/* Strict lock hierarchy across du_core_fx: ALWAYS acquire g_cp_mutex BEFORE g_pp_pool.mutex. */
static std::mutex g_cp_mutex;

static void run_cycles_edge_detection_locked(const PPSettings &s,
                                             DuGpuTexture *src_tx,
                                             DuGpuTexture *dst_tx,
                                             const DuFrameAuxContext *aux,
                                             int w,
                                             int h);

static void run_pass_debug_composite_locked(const PPSettings &s,
                                            DuGpuTexture *src_tx,
                                            DuGpuTexture *dst_tx,
                                            DuGpuTexture *pre_fx_tx,
                                            const DuFrameAuxContext *aux,
                                            int w,
                                            int h);

static bool fx_is_post_process_enabled(const DuSceneHandle *scene, bool use_evaluated)
{
  PPSettings s;
  if (!read_pp_settings(scene, use_evaluated, s, false)) {
    return false;
  }
  return has_any_pp_effect(s);
}

struct PPResourcePool {
  std::mutex mutex;
  int w = 0, h = 0;
  DuGpuTexture *ping = nullptr;
  DuGpuTexture *pong = nullptr;

  int le_gw = 0, le_gh = 0, le_gd = 0;
  DuGpuTexture *ga = nullptr;
  DuGpuTexture *gb = nullptr;
  DuGpuTexture *la = nullptr;
  DuGpuTexture *lb = nullptr;

  int bloom_w = 0, bloom_h = 0;
  std::vector<DuGpuTexture *> b_mips;
  std::vector<DuGpuTexture *> b_tmp;
  std::vector<std::pair<int, int>> b_sz;

  int flare_w = 0, flare_h = 0;
  DuGpuTexture *flare_out = nullptr;
  DuGpuTexture *black_fb = nullptr;

  int sh_bw = 0, sh_bh = 0;
  DuGpuTexture *sh_blur_a = nullptr;
  DuGpuTexture *sh_blur_b = nullptr;

  int cp_w = 0, cp_h = 0;
  DuGpuTexture *cp_tmp_out = nullptr;
  struct PooledCPBuf {
    DuGpuTexture *tex = nullptr;
    int w = 0, h = 0;
  };
  std::unordered_map<std::string, PooledCPBuf> cp_buffers;

  DuGpuUniformBuf *le_ubo = nullptr;
  DuGpuUniformBuf *bl_ubo = nullptr;
  DuGpuUniformBuf *lf_ubo = nullptr;
  DuGpuUniformBuf *uber_ubo = nullptr;
  DuGpuUniformBuf *sh_ubo = nullptr;
  DuGpuUniformBuf *fg_ubo = nullptr;
  DuGpuUniformBuf *cp_ubo = nullptr;

  void free_le()
  {
    if (ga) { g_host->tex_free(ga); ga = nullptr; }
    if (gb) { g_host->tex_free(gb); gb = nullptr; }
    if (la) { g_host->tex_free(la); la = nullptr; }
    if (lb) { g_host->tex_free(lb); lb = nullptr; }
    le_gw = le_gh = le_gd = 0;
  }

  void free_bloom()
  {
    for (auto *t : b_mips) {
      if (t) g_host->tex_free(t);
    }
    for (auto *t : b_tmp) {
      if (t) g_host->tex_free(t);
    }
    b_mips.clear();
    b_tmp.clear();
    b_sz.clear();
    bloom_w = bloom_h = 0;
  }

  void free_flare()
  {
    if (flare_out) {
      g_host->tex_free(flare_out);
      flare_out = nullptr;
    }
    flare_w = flare_h = 0;
  }

  void free_sharpen()
  {
    if (sh_blur_a) {
      g_host->tex_free(sh_blur_a);
      sh_blur_a = nullptr;
    }
    if (sh_blur_b) {
      g_host->tex_free(sh_blur_b);
      sh_blur_b = nullptr;
    }
    sh_bw = sh_bh = 0;
  }

  void free_all()
  {
    if (!g_host) {
      return;
    }
    if (ping) { g_host->tex_free(ping); ping = nullptr; }
    if (pong) { g_host->tex_free(pong); pong = nullptr; }
    w = h = 0;
    free_le();
    free_bloom();
    free_flare();
    free_sharpen();
    if (black_fb) { g_host->tex_free(black_fb); black_fb = nullptr; }
    if (cp_tmp_out) { g_host->tex_free(cp_tmp_out); cp_tmp_out = nullptr; }
    cp_w = cp_h = 0;
    for (auto &kv : cp_buffers) {
      if (kv.second.tex) g_host->tex_free(kv.second.tex);
    }
    cp_buffers.clear();

    if (le_ubo) { g_host->ubo_free(le_ubo); le_ubo = nullptr; }
    if (bl_ubo) { g_host->ubo_free(bl_ubo); bl_ubo = nullptr; }
    if (lf_ubo) { g_host->ubo_free(lf_ubo); lf_ubo = nullptr; }
    if (uber_ubo) { g_host->ubo_free(uber_ubo); uber_ubo = nullptr; }
    if (sh_ubo) { g_host->ubo_free(sh_ubo); sh_ubo = nullptr; }
    if (fg_ubo) { g_host->ubo_free(fg_ubo); fg_ubo = nullptr; }
    if (cp_ubo) { g_host->ubo_free(cp_ubo); cp_ubo = nullptr; }
  }
};

static PPResourcePool g_pp_pool;

static void fx_apply_post_process(const DuSceneHandle *scene,
                                  DuGpuTexture *color_tx,
                                  const DuFrameAuxContext *aux)
{
  if (!color_tx) {
    return;
  }
  const bool use_eval = aux ? aux->use_evaluated : true;
  PPSettings s;
  if (!read_pp_settings(scene, use_eval, s, true) || !has_any_pp_effect(s)) {
    std::lock_guard pool_lock(g_pp_pool.mutex);
    if (g_pp_pool.ping || g_pp_pool.pong || g_pp_pool.ga || !g_pp_pool.b_mips.empty() ||
        g_pp_pool.flare_out || g_pp_pool.sh_blur_a)
    {
      if (g_pp_pool.ping) { g_host->tex_free(g_pp_pool.ping); g_pp_pool.ping = nullptr; }
      if (g_pp_pool.pong) { g_host->tex_free(g_pp_pool.pong); g_pp_pool.pong = nullptr; }
      g_pp_pool.w = g_pp_pool.h = 0;
      g_pp_pool.free_le();
      g_pp_pool.free_bloom();
      g_pp_pool.free_flare();
      g_pp_pool.free_sharpen();
    }
    return;
  }

  const int w = g_host->tex_width(color_tx);
  const int h = g_host->tex_height(color_tx);
  if (w < 4 || h < 4) {
    return;
  }

  const bool need_cycles_ed =
      (aux && aux->is_cycles && s.use_ed && s.ed_intensity > 1e-4f && aux->depth_tx);
  const bool need_cp_lock = need_cycles_ed || s.use_pd;
  std::unique_lock<std::mutex> cp_lock(g_cp_mutex, std::defer_lock);
  if (need_cp_lock) {
    cp_lock.lock();
  }
  std::lock_guard pool_lock(g_pp_pool.mutex);
  if (g_pp_pool.w != w || g_pp_pool.h != h || !g_pp_pool.ping || !g_pp_pool.pong) {
    if (g_pp_pool.ping) { g_host->tex_free(g_pp_pool.ping); g_pp_pool.ping = nullptr; }
    if (g_pp_pool.pong) { g_host->tex_free(g_pp_pool.pong); g_pp_pool.pong = nullptr; }
    g_pp_pool.ping = g_host->tex_create_2d("pp_ping", w, h, DU_TEX_RGBA16F, true, nullptr);
    g_pp_pool.pong = g_host->tex_create_2d("pp_pong", w, h, DU_TEX_RGBA16F, true, nullptr);
    g_pp_pool.w = w;
    g_pp_pool.h = h;
  }
  DuGpuTexture *ping = g_pp_pool.ping;
  DuGpuTexture *pong = g_pp_pool.pong;
  if (!ping || !pong) {
    return;
  }

  DuGpuTexture *pre_fx_copy = nullptr;
  if (s.use_pd && s.pd_mode == 11) {
    pre_fx_copy = g_host->tex_create_2d("pp_prefx", w, h, DU_TEX_RGBA16F, false, nullptr);
    if (pre_fx_copy) {
      g_host->tex_copy(pre_fx_copy, color_tx);
    }
  }

  g_host->tex_copy(ping, color_tx);
  g_host->memory_barrier(DU_BARRIER_TEXTURE_UPDATE | DU_BARRIER_TEXTURE_FETCH |
                         DU_BARRIER_SHADER_IMAGE_ACCESS);

  DuGpuTexture *cur_src = ping;
  DuGpuTexture *cur_dst = pong;
  auto swap_buf = [&]() {
    std::swap(cur_src, cur_dst);
    g_host->memory_barrier(DU_BARRIER_SHADER_IMAGE_ACCESS | DU_BARRIER_TEXTURE_FETCH);
  };

  /* 0. Edge Detection Outline in Cycles (matches EEVEE AFTER_FOG ordering) */
  if (need_cycles_ed) {
    run_cycles_edge_detection_locked(s, cur_src, cur_dst, aux, w, h);
    swap_buf();
  }

  /* 1. Adaptive Local Tonemapping */
  const bool do_le = s.use_tm && s.tm_local &&
                     (s.tm_lh < 0.999f || s.tm_ls < 0.999f || std::abs(s.tm_ld - 1.0f) > 0.001f);
  if (do_le) {
    const int gw = maxi(1, div_ceil(w, PP_LOCAL_EXP_TILE_SIZE));
    const int gh = maxi(1, div_ceil(h, PP_LOCAL_EXP_TILE_SIZE));
    const int gd = PP_LOCAL_EXP_GRID_DEPTH;
    if (g_pp_pool.le_gw != gw || g_pp_pool.le_gh != gh || g_pp_pool.le_gd != gd || !g_pp_pool.ga) {
      g_pp_pool.free_le();
      g_pp_pool.ga = g_host->tex_create_3d("pp_ga", gw, gh, gd, DU_TEX_RGBA16F);
      g_pp_pool.gb = g_host->tex_create_3d("pp_gb", gw, gh, gd, DU_TEX_RGBA16F);
      g_pp_pool.la = g_host->tex_create_2d("pp_la", gw, gh, DU_TEX_RGBA16F, true, nullptr);
      g_pp_pool.lb = g_host->tex_create_2d("pp_lb", gw, gh, DU_TEX_RGBA16F, true, nullptr);
      g_pp_pool.le_gw = gw;
      g_pp_pool.le_gh = gh;
      g_pp_pool.le_gd = gd;
    }
    DuGpuTexture *ga = g_pp_pool.ga;
    DuGpuTexture *gb = g_pp_pool.gb;
    DuGpuTexture *la = g_pp_pool.la;
    DuGpuTexture *lb = g_pp_pool.lb;

    PPLocalExpData le{};
    le.viewport_size = {float(w), float(h), 1.0f / w, 1.0f / h};
    le.grid_size = {float(gw), float(gh), float(gd), 0.0f};
    le.params0 = {s.tm_lh, s.tm_ls, s.tm_ld, s.tm_lb};
    le.params1 = {s.tm_lmg, s.tm_lmax, 0.0f, 0.0f};
    if (!g_pp_pool.le_ubo) {
      g_pp_pool.le_ubo = g_host->ubo_create(sizeof(le), &le, "pp_le_ubo");
    }
    else {
      g_host->ubo_update(g_pp_pool.le_ubo, &le);
    }
    DuGpuUniformBuf *ubo = g_pp_pool.le_ubo;

    DuGpuShader *sh = g_host->shader_get_static("draw_pp_local_exp_build");
    g_host->shader_bind(sh);
    g_host->ubo_bind(ubo, 0);
    g_host->tex_bind_ex(cur_src, DU_SAMPLER_NEAREST, DU_SAMPLER_CLAMP, 0);
    g_host->tex_image_bind(ga, 0);
    g_host->tex_image_bind(la, 1);
    g_host->compute_dispatch(sh, div_ceil(gw, 8), div_ceil(gh, 8), 1);
    g_host->memory_barrier(DU_BARRIER_SHADER_IMAGE_ACCESS | DU_BARRIER_TEXTURE_FETCH);

    sh = g_host->shader_get_static("draw_pp_local_exp_blur_x");
    g_host->shader_bind(sh);
    g_host->ubo_bind(ubo, 0);
    g_host->tex_bind_ex(ga, DU_SAMPLER_NEAREST, DU_SAMPLER_CLAMP, 0);
    g_host->tex_bind_ex(la, DU_SAMPLER_NEAREST, DU_SAMPLER_CLAMP, 1);
    g_host->tex_image_bind(gb, 0);
    g_host->tex_image_bind(lb, 1);
    g_host->compute_dispatch(sh, div_ceil(gw, 8), div_ceil(gh, 8), gd);
    g_host->memory_barrier(DU_BARRIER_SHADER_IMAGE_ACCESS | DU_BARRIER_TEXTURE_FETCH);

    sh = g_host->shader_get_static("draw_pp_local_exp_blur_y");
    g_host->shader_bind(sh);
    g_host->ubo_bind(ubo, 0);
    g_host->tex_bind_ex(gb, DU_SAMPLER_NEAREST, DU_SAMPLER_CLAMP, 0);
    g_host->tex_bind_ex(lb, DU_SAMPLER_NEAREST, DU_SAMPLER_CLAMP, 1);
    g_host->tex_image_bind(ga, 0);
    g_host->tex_image_bind(la, 1);
    g_host->compute_dispatch(sh, div_ceil(gw, 8), div_ceil(gh, 8), gd);
    g_host->memory_barrier(DU_BARRIER_SHADER_IMAGE_ACCESS | DU_BARRIER_TEXTURE_FETCH);

    sh = g_host->shader_get_static("draw_pp_local_exp_blur_z");
    g_host->shader_bind(sh);
    g_host->ubo_bind(ubo, 0);
    g_host->tex_bind_ex(ga, DU_SAMPLER_NEAREST, DU_SAMPLER_CLAMP, 0);
    g_host->tex_bind_ex(la, DU_SAMPLER_NEAREST, DU_SAMPLER_CLAMP, 1);
    g_host->tex_image_bind(gb, 0);
    g_host->tex_image_bind(lb, 1);
    g_host->compute_dispatch(sh, div_ceil(gw, 8), div_ceil(gh, 8), gd);
    g_host->memory_barrier(DU_BARRIER_SHADER_IMAGE_ACCESS | DU_BARRIER_TEXTURE_FETCH);

    sh = g_host->shader_get_static("draw_pp_local_exp_apply");
    g_host->shader_bind(sh);
    g_host->ubo_bind(ubo, 0);
    g_host->tex_bind_ex(cur_src, DU_SAMPLER_NEAREST, DU_SAMPLER_CLAMP, 0);
    g_host->tex_bind_ex(gb, DU_SAMPLER_LINEAR, DU_SAMPLER_CLAMP, 1);
    g_host->tex_bind_ex(la, DU_SAMPLER_LINEAR, DU_SAMPLER_CLAMP, 2);
    g_host->tex_image_bind(cur_dst, 0);
    g_host->compute_dispatch(sh, div_ceil(w, 8), div_ceil(h, 8), 1);

    g_host->tex_image_unbind_all();
    swap_buf();
  }
  else if (g_pp_pool.ga) {
    g_pp_pool.free_le();
  }

  /* 2. Bloom & 3. Lens Flare */
  const bool do_bloom = s.use_bloom && s.bloom_intensity > 1e-4f;
  const bool do_flare = s.use_flare && s.lf_intensity > 1e-4f;
  DuGpuTexture *bloom_out = nullptr;
  DuGpuTexture *flare_out = nullptr;
  DuGpuTexture *black_fb = nullptr;
  std::vector<DuGpuTexture *> b_mips, b_tmp;
  std::vector<std::pair<int, int>> b_sz;

  const float b_thr = s.bloom_threshold;
  const float b_knee = maxf(b_thr * 0.5f, 1e-4f);
  const f4 b_curve = {b_thr, b_thr - b_knee, b_knee * 2.0f, 0.25f / b_knee};

  if (do_bloom || do_flare) {
    const float rs = s.bloom_res_independent ? (float(h) / 1080.0f) : 1.0f;
    const float ax = (s.bloom_anamorphic >= 0.0f) ? (1.0f + s.bloom_anamorphic * 2.5f) :
                                                    (1.0f / (1.0f - s.bloom_anamorphic * 2.5f));
    const float ay = (s.bloom_anamorphic <= 0.0f) ? (1.0f - s.bloom_anamorphic * 2.5f) :
                                                    (1.0f / (1.0f + s.bloom_anamorphic * 2.5f));
    if (g_pp_pool.bloom_w != w || g_pp_pool.bloom_h != h || g_pp_pool.b_mips.empty()) {
      g_pp_pool.free_bloom();
      int mw = maxi(2, w / 2), mh = maxi(2, h / 2);
      for (int m = 0; m < 6 && mw >= 2 && mh >= 2; m++) {
        g_pp_pool.b_mips.push_back(
            g_host->tex_create_2d("pp_bm", mw, mh, DU_TEX_RGBA16F, true, nullptr));
        g_pp_pool.b_tmp.push_back(
            g_host->tex_create_2d("pp_bt", mw, mh, DU_TEX_RGBA16F, true, nullptr));
        g_pp_pool.b_sz.push_back({mw, mh});
        mw /= 2;
        mh /= 2;
      }
      g_pp_pool.bloom_w = w;
      g_pp_pool.bloom_h = h;
    }
    b_mips = g_pp_pool.b_mips;
    b_tmp = g_pp_pool.b_tmp;
    b_sz = g_pp_pool.b_sz;
    if (!g_pp_pool.bl_ubo) {
      g_pp_pool.bl_ubo = g_host->ubo_create(sizeof(PPBloomData), nullptr, "pp_bl_ubo");
    }
    DuGpuUniformBuf *bl_ubo = g_pp_pool.bl_ubo;
    {
      PPBloomData bd{};
      bd.size_params = {b_sz[0].first, b_sz[0].second, w, h};
      bd.threshold_params = b_curve;
      bd.filter_params = {s.bloom_clamp, s.bloom_scatter, 1.0f / w, 1.0f / h};
      bd.extra_params = {0.0f, 1.0f, ax * rs, ay * rs};
      g_host->ubo_update(bl_ubo, &bd);
      DuGpuShader *sh = g_host->shader_get_static("draw_pp_bloom_prefilter");
      g_host->shader_bind(sh);
      g_host->ubo_bind(bl_ubo, 0);
      g_host->tex_bind_ex(cur_src, DU_SAMPLER_LINEAR, DU_SAMPLER_CLAMP, 0);
      g_host->tex_bind_ex(cur_src, DU_SAMPLER_LINEAR, DU_SAMPLER_CLAMP, 1);
      g_host->tex_image_bind(b_mips[0], 0);
      g_host->compute_dispatch(sh, div_ceil(b_sz[0].first, 8), div_ceil(b_sz[0].second, 8), 1);
      g_host->memory_barrier(DU_BARRIER_SHADER_IMAGE_ACCESS | DU_BARRIER_TEXTURE_FETCH);
    }
    for (int m = 0; m < int(b_mips.size()); m++) {
      int cw = b_sz[m].first, ch = b_sz[m].second;
      int pw = (m > 0) ? b_sz[m - 1].first : cw;
      int ph = (m > 0) ? b_sz[m - 1].second : ch;
      DuGpuTexture *src_tex = (m > 0) ? b_mips[m - 1] : b_mips[0];
      PPBloomData bd{};
      bd.size_params = {cw, ch, pw, ph};
      bd.threshold_params = {0.0f, 0.0f, 1e-4f, 0.0f};
      bd.filter_params = {s.bloom_clamp, s.bloom_scatter, 1.0f / pw, 1.0f / ph};
      bd.extra_params = {1.0f, 0.0f, ax * rs, ay * rs};
      g_host->ubo_update(bl_ubo, &bd);
      DuGpuShader *sh = g_host->shader_get_static("draw_pp_bloom_blur");
      g_host->shader_bind(sh);
      g_host->ubo_bind(bl_ubo, 0);
      g_host->tex_bind_ex(src_tex, DU_SAMPLER_LINEAR, DU_SAMPLER_CLAMP, 0);
      g_host->tex_bind_ex(src_tex, DU_SAMPLER_LINEAR, DU_SAMPLER_CLAMP, 1);
      g_host->tex_image_bind(b_tmp[m], 0);
      g_host->compute_dispatch(sh, div_ceil(cw, 8), div_ceil(ch, 8), 1);
      g_host->memory_barrier(DU_BARRIER_SHADER_IMAGE_ACCESS | DU_BARRIER_TEXTURE_FETCH);

      bd.extra_params.x = 0.0f;
      bd.filter_params.z = 1.0f / cw;
      bd.filter_params.w = 1.0f / ch;
      g_host->ubo_update(bl_ubo, &bd);
      g_host->tex_bind_ex(b_tmp[m], DU_SAMPLER_LINEAR, DU_SAMPLER_CLAMP, 0);
      g_host->tex_image_bind(b_mips[m], 0);
      g_host->compute_dispatch(sh, div_ceil(cw, 8), div_ceil(ch, 8), 1);
      g_host->memory_barrier(DU_BARRIER_SHADER_IMAGE_ACCESS | DU_BARRIER_TEXTURE_FETCH);
    }
    if (do_flare) {
      int fmip = clampi(s.lf_bloom_mip, 0, int(b_mips.size()) - 1);
      int fw = maxi(2, w / 2), fh = maxi(2, h / 2);
      if (g_pp_pool.flare_w != fw || g_pp_pool.flare_h != fh || !g_pp_pool.flare_out) {
        g_pp_pool.free_flare();
        g_pp_pool.flare_out = g_host->tex_create_2d(
            "pp_flare", fw, fh, DU_TEX_RGBA16F, true, nullptr);
        g_pp_pool.flare_w = fw;
        g_pp_pool.flare_h = fh;
      }
      flare_out = g_pp_pool.flare_out;
      PPFlareData lf{};
      lf.size_samples = {fw, fh, s.lf_samples, s.lf_ca_samples};
      lf.params1 = {s.lf_intensity, s.lf_first, s.lf_second, s.lf_warped};
      lf.params2 = {s.lf_vig, s.lf_start, s.lf_scale, b_thr};
      lf.params3 = {s.lf_dimmer, s.lf_ca_int, float(w) / float(h), 0.0f};
      lf.streak_params = {s.lf_st_int, s.lf_st_len, s.lf_st_ori, s.lf_st_thr};
      lf.warped_scale = {s.lf_warped_scale.x, s.lf_warped_scale.y, 0.0f, 0.0f};
      lf.tint_color = {s.lf_tint.x, s.lf_tint.y, s.lf_tint.z, 1.0f};
      if (!g_pp_pool.lf_ubo) {
        g_pp_pool.lf_ubo = g_host->ubo_create(sizeof(lf), &lf, "pp_lf_ubo");
      }
      else {
        g_host->ubo_update(g_pp_pool.lf_ubo, &lf);
      }
      DuGpuUniformBuf *lf_ubo = g_pp_pool.lf_ubo;
      DuGpuShader *sh = g_host->shader_get_static("draw_pp_lens_flare");
      g_host->shader_bind(sh);
      g_host->ubo_bind(lf_ubo, 0);
      g_host->tex_bind_ex(b_mips[fmip], DU_SAMPLER_LINEAR, DU_SAMPLER_CLAMP, 0);
      g_host->tex_image_bind(flare_out, 0);
      g_host->compute_dispatch(sh, div_ceil(fw, 8), div_ceil(fh, 8), 1);
      g_host->memory_barrier(DU_BARRIER_SHADER_IMAGE_ACCESS | DU_BARRIER_TEXTURE_FETCH);
    }
    else if (g_pp_pool.flare_out) {
      g_pp_pool.free_flare();
    }
    if (do_bloom) {
      DuGpuTexture *cur_low = b_mips.back();
      for (int m = int(b_mips.size()) - 2; m >= 0; m--) {
        int dw = b_sz[m].first, dh = b_sz[m].second;
        int lw = b_sz[m + 1].first, lh = b_sz[m + 1].second;
        PPBloomData bd{};
        bd.size_params = {dw, dh, lw, lh};
        bd.filter_params = {s.bloom_clamp, s.bloom_scatter, 1.0f / lw, 1.0f / lh};
        g_host->ubo_update(bl_ubo, &bd);
        DuGpuShader *sh = g_host->shader_get_static("draw_pp_bloom_upsample");
        g_host->shader_bind(sh);
        g_host->ubo_bind(bl_ubo, 0);
        g_host->tex_bind_ex(cur_low, DU_SAMPLER_LINEAR, DU_SAMPLER_CLAMP, 0);
        g_host->tex_bind_ex(b_mips[m], DU_SAMPLER_LINEAR, DU_SAMPLER_CLAMP, 1);
        g_host->tex_image_bind(b_tmp[m], 0);
        g_host->compute_dispatch(sh, div_ceil(dw, 8), div_ceil(dh, 8), 1);
        g_host->memory_barrier(DU_BARRIER_SHADER_IMAGE_ACCESS | DU_BARRIER_TEXTURE_FETCH);
        cur_low = b_tmp[m];
      }
      bloom_out = cur_low;
    }
    g_host->tex_image_unbind_all();
  }
  else {
    if (!g_pp_pool.b_mips.empty()) {
      g_pp_pool.free_bloom();
    }
    if (g_pp_pool.flare_out) {
      g_pp_pool.free_flare();
    }
  }

  /* 4. UberPost */
  const bool do_ca = s.use_ca && s.ca_intensity > 1e-4f;
  const bool do_vig = s.use_vig && s.vig_int > 1e-4f;
  const bool do_tm = s.use_tm && s.tm_mode != PP_TONEMAP_NONE;
  const bool do_uber = do_ca || do_bloom || do_flare || do_vig || s.use_color_adj || s.use_wb ||
                       s.use_split || s.use_smh || s.use_lgg || do_tm;
  if (do_uber) {
    if (!bloom_out || !flare_out) {
      if (!g_pp_pool.black_fb) {
        float z[4] = {0, 0, 0, 0};
        g_pp_pool.black_fb = g_host->tex_create_2d("pp_blk", 1, 1, DU_TEX_RGBA16F, false, z);
      }
      black_fb = g_pp_pool.black_fb;
    }
    PPUberData u{};
    const int ca_flag = do_ca ? ((s.ca_mode == 1) ? 2 : 1) : 0;
    u.flags0 = {ca_flag, do_bloom ? 1 : 0, do_flare ? 1 : 0, do_vig ? 1 : 0};
    u.flags1 = {s.use_color_adj ? 1 : 0, s.use_wb ? 1 : 0, s.use_split ? 1 : 0, s.use_smh ? 1 : 0};
    u.flags2 = {s.use_lgg ? 1 : 0, s.use_tm ? s.tm_mode : PP_TONEMAP_NONE, s.tm_full_aces ? 1 : 0,
                s.bloom_blend_mode};
    u.img_params = {w, h, s.ca_max_samples, 0};
    u.ca_bloom_params = {s.ca_intensity, s.bloom_intensity, 1.0f, std::pow(2.0f, s.post_exposure)};
    u.bloom_tint = {s.bloom_tint.x, s.bloom_tint.y, s.bloom_tint.z, b_curve.x};
    u.bloom_curve = {b_curve.y, b_curve.z, b_curve.w, 0.0f};
    float vs = std::pow(1.0f / maxf(s.vig_smooth, 1e-3f), 0.7f) * 2.0f;
    float vr = lerpf(6.0f, 1.0f, s.vig_round);
    u.vig_color_intensity = {s.vig_col.x, s.vig_col.y, s.vig_col.z, s.vig_int};
    u.vig_params = {s.vig_center.x, s.vig_center.y, vs, vr};
    u.vig_extra = {s.vig_rounded ? (float(w) / float(h)) : 1.0f,
                   (s.contrast * 0.01f) + 1.0f,
                   s.hue_shift / 360.0f,
                   (s.saturation * 0.01f) + 1.0f};
    u.color_filter = {s.color_filter.x, s.color_filter.y, s.color_filter.z, 0.0f};
    f3 wb = color_balance_to_lms(s.wb_temp, s.wb_tint);
    u.wb_lms = {wb.x, wb.y, wb.z, 0.0f};
    f3 ss = linear_to_srgb(s.split_s), sh = linear_to_srgb(s.split_h);
    u.split_shadows = {ss.x, ss.y, ss.z, s.split_bal * 0.01f};
    u.split_highlights = {sh.x, sh.y, sh.z, 0.0f};
    f3 sm_s, sm_m, sm_h;
    prepare_smh({s.smh_s.x, s.smh_s.y, s.smh_s.z, s.smh_sw},
                {s.smh_m.x, s.smh_m.y, s.smh_m.z, s.smh_mw},
                {s.smh_h.x, s.smh_h.y, s.smh_h.z, s.smh_hw},
                sm_s,
                sm_m,
                sm_h);
    const float smh_se = maxf(s.smh_se, s.smh_ss + 1e-4f);
    const float smh_he = maxf(s.smh_he, s.smh_hs + 1e-4f);
    u.smh_shadows = {sm_s.x, sm_s.y, sm_s.z, s.smh_ss};
    u.smh_midtones = {sm_m.x, sm_m.y, sm_m.z, smh_se};
    u.smh_highlights = {sm_h.x, sm_h.y, sm_h.z, s.smh_hs};
    u.smh_extra = {smh_he, 0.0f, 0.0f, 0.0f};
    f3 lg_l, lg_g, lg_n;
    prepare_lgg({s.lgg_lift.x, s.lgg_lift.y, s.lgg_lift.z, s.lgg_lift_w},
                {s.lgg_gamma.x, s.lgg_gamma.y, s.lgg_gamma.z, s.lgg_gamma_w},
                {s.lgg_gain.x, s.lgg_gain.y, s.lgg_gain.z, s.lgg_gain_w},
                lg_l,
                lg_g,
                lg_n);
    u.lgg_lift = {lg_l.x, lg_l.y, lg_l.z, 0.0f};
    u.lgg_gamma = {lg_g.x, lg_g.y, lg_g.z, 0.0f};
    u.lgg_gain = {lg_n.x, lg_n.y, lg_n.z, 0.0f};
    if (do_tm && s.tm_mode != PP_TONEMAP_ACES) {
      hable_init(s.tm_toe_s, s.tm_toe_l, s.tm_sho_s, s.tm_sho_l, s.tm_sho_a, s.tm_gamma, u);
    }

    if (!g_pp_pool.uber_ubo) {
      g_pp_pool.uber_ubo = g_host->ubo_create(sizeof(u), &u, "pp_uber_ubo");
    }
    else {
      g_host->ubo_update(g_pp_pool.uber_ubo, &u);
    }
    DuGpuUniformBuf *u_ubo = g_pp_pool.uber_ubo;
    DuGpuShader *sh_u = g_host->shader_get_static("draw_pp_uber");
    g_host->shader_bind(sh_u);
    g_host->ubo_bind(u_ubo, 0);
    g_host->tex_bind_ex(cur_src, DU_SAMPLER_LINEAR, DU_SAMPLER_CLAMP, 0);
    g_host->tex_bind_ex(bloom_out ? bloom_out : black_fb, DU_SAMPLER_LINEAR, DU_SAMPLER_CLAMP, 1);
    g_host->tex_bind_ex(flare_out ? flare_out : black_fb, DU_SAMPLER_LINEAR, DU_SAMPLER_CLAMP, 2);
    g_host->tex_image_bind(cur_dst, 0);
    g_host->compute_dispatch(sh_u, div_ceil(w, 8), div_ceil(h, 8), 1);
    g_host->tex_image_unbind_all();
    swap_buf();
  }

  /* 5. Sharpening Tools (Perceptual Separable LCE + Anti-Ringing AMD FidelityFX CAS) */
  if (s.use_sharpen) {
    const float rs = s.sh_res_indep ? (float(h) / 1080.0f) : 1.0f;
    const bool dlce = s.sh_lce && s.sh_lce_int > 1e-4f;
    const bool dcas = s.sh_cas_int > 1e-4f;
    if (dlce || dcas) {
      if (!g_pp_pool.sh_ubo) {
        g_pp_pool.sh_ubo = g_host->ubo_create(sizeof(PPSharpenData), nullptr, "pp_sh_ubo");
      }
      DuGpuUniformBuf *sh_ubo = g_pp_pool.sh_ubo;
      DuGpuShader *sh = g_host->shader_get_static("draw_pp_sharpen");

      DuGpuTexture *lce_blur_tex = cur_src;
      if (dlce) {
        const int hw = maxi(2, w / 2);
        const int hh = maxi(2, h / 2);
        if (g_pp_pool.sh_bw != hw || g_pp_pool.sh_bh != hh || !g_pp_pool.sh_blur_a ||
            !g_pp_pool.sh_blur_b)
        {
          g_pp_pool.free_sharpen();
          g_pp_pool.sh_blur_a = g_host->tex_create_2d("pp_sh_ba", hw, hh, DU_TEX_RGBA16F, true, nullptr);
          g_pp_pool.sh_blur_b = g_host->tex_create_2d("pp_sh_bb", hw, hh, DU_TEX_RGBA16F, true, nullptr);
          g_pp_pool.sh_bw = hw;
          g_pp_pool.sh_bh = hh;
        }
        const float half_r = maxf(s.sh_lce_rad * rs * 0.5f, 0.5f);
        /* Pass 1: Half-res Horizontal Gaussian blur of perceptual luma */
        {
          PPSharpenData sd{{hw, hh, 1, 0}, {half_r, 0.0f, 0.0f, 0.0f}};
          g_host->ubo_update(sh_ubo, &sd);
          g_host->shader_bind(sh);
          g_host->ubo_bind(sh_ubo, 0);
          g_host->tex_bind_ex(cur_src, DU_SAMPLER_LINEAR, DU_SAMPLER_CLAMP, 0);
          g_host->tex_bind_ex(cur_src, DU_SAMPLER_LINEAR, DU_SAMPLER_CLAMP, 1);
          g_host->tex_image_bind(g_pp_pool.sh_blur_a, 0);
          g_host->compute_dispatch(sh, div_ceil(hw, 8), div_ceil(hh, 8), 1);
          g_host->memory_barrier(DU_BARRIER_SHADER_IMAGE_ACCESS | DU_BARRIER_TEXTURE_FETCH);
        }
        /* Pass 2: Half-res Vertical Gaussian blur */
        {
          PPSharpenData sd{{hw, hh, 2, 0}, {half_r, 0.0f, 0.0f, 0.0f}};
          g_host->ubo_update(sh_ubo, &sd);
          g_host->shader_bind(sh);
          g_host->ubo_bind(sh_ubo, 0);
          g_host->tex_bind_ex(g_pp_pool.sh_blur_a, DU_SAMPLER_LINEAR, DU_SAMPLER_CLAMP, 0);
          g_host->tex_bind_ex(g_pp_pool.sh_blur_a, DU_SAMPLER_LINEAR, DU_SAMPLER_CLAMP, 1);
          g_host->tex_image_bind(g_pp_pool.sh_blur_b, 0);
          g_host->compute_dispatch(sh, div_ceil(hw, 8), div_ceil(hh, 8), 1);
          g_host->memory_barrier(DU_BARRIER_SHADER_IMAGE_ACCESS | DU_BARRIER_TEXTURE_FETCH);
        }
        lce_blur_tex = g_pp_pool.sh_blur_b;
      }
      else if (g_pp_pool.sh_blur_a) {
        g_pp_pool.free_sharpen();
      }

      /* Pass 3: Single Full-Res Combined LCE + Perceptual Anti-Ringing CAS.
       * CAS stays pixel-anchored (max 1.25px at 4K when Resolution Independent is enabled)
       * so high-res 4K/8K detail is NEVER skipped or double-edged. */
      const float cas_rs = s.sh_res_indep ? lerpf(1.0f, clampf(rs, 1.0f, 2.5f), 0.25f) : 1.0f;
      const int mode_bits = (dlce ? 1 : 0) | (dcas ? 2 : 0);
      PPSharpenData sd{
          {w, h, 0, mode_bits},
          {s.sh_lce_int, s.sh_lce_rad * rs, s.sh_cas_int, s.sh_cas_rad * cas_rs},
      };
      g_host->ubo_update(sh_ubo, &sd);
      g_host->shader_bind(sh);
      g_host->ubo_bind(sh_ubo, 0);
      g_host->tex_bind_ex(cur_src, DU_SAMPLER_LINEAR, DU_SAMPLER_CLAMP, 0);
      g_host->tex_bind_ex(lce_blur_tex, DU_SAMPLER_LINEAR, DU_SAMPLER_CLAMP, 1);
      g_host->tex_image_bind(cur_dst, 0);
      g_host->compute_dispatch(sh, div_ceil(w, 8), div_ceil(h, 8), 1);
      g_host->tex_image_unbind_all();
      swap_buf();
    }
    else if (g_pp_pool.sh_blur_a) {
      g_pp_pool.free_sharpen();
    }
  }
  else if (g_pp_pool.sh_blur_a) {
    g_pp_pool.free_sharpen();
  }

  /* 6. Film Grain (Unity HDRP FinalPass + Ignore Timeline) */
  if (s.use_fg && s.fg_int > 1e-4f) {
    DuGpuTexture *gt =
        (s.fg_type == PP_FILM_GRAIN_CUSTOM) ? s.fg_custom_tex : get_fg_preset_tex(s.fg_type);
    if (gt) {
      const int tw = maxi(1, g_host->tex_width(gt));
      const int th = maxi(1, g_host->tex_height(gt));
      const float gs = maxf(s.fg_scale, 0.001f);
      const float rf = s.fg_res_indep ? (1080.0f / float(h)) : 1.0f;
      const float usx = (float(w) / float(tw)) * (rf / gs);
      const float usy = (float(h) / float(th)) * (rf / gs);

      float ox = 0.0f, oy = 0.0f;
      if (s.fg_anim) {
        int frame = 1;
        double fps = 24.0;
        g_host->scene_time_get(scene, &frame, &fps);
        uint32_t seed = uint32_t(frame);
        if (s.fg_ignore_tl) {
          static const auto kT0 = std::chrono::steady_clock::now();
          double elapsed =
              std::chrono::duration<double>(std::chrono::steady_clock::now() - kT0).count();
          seed = uint32_t(elapsed * fps);
        }
        auto h32 = [](uint32_t x) -> float {
          x ^= x >> 16;
          x *= 0x7feb352du;
          x ^= x >> 15;
          x *= 0x846ca68bu;
          x ^= x >> 16;
          return float(x & 0x00FFFFFFu) / float(0x01000000u);
        };
        ox = h32(seed * 2u + 1337u);
        oy = h32(seed * 2u + 7919u);
      }

      PPFilmGrainData fg{};
      fg.size_flags = {w, h, 0, 0};
      fg.grain_params = {s.fg_int * 4.0f, s.fg_resp, 0.0f, 0.0f};
      fg.tex_params = {usx, usy, ox, oy};
      if (!g_pp_pool.fg_ubo) {
        g_pp_pool.fg_ubo = g_host->ubo_create(sizeof(fg), &fg, "pp_fg_ubo");
      }
      else {
        g_host->ubo_update(g_pp_pool.fg_ubo, &fg);
      }
      DuGpuUniformBuf *fg_ubo = g_pp_pool.fg_ubo;
      DuGpuShader *sh = g_host->shader_get_static("draw_pp_film_grain");
      g_host->shader_bind(sh);
      g_host->ubo_bind(fg_ubo, 0);
      g_host->tex_bind_ex(cur_src, DU_SAMPLER_LINEAR, DU_SAMPLER_CLAMP, 0);
      g_host->tex_bind_ex(gt, DU_SAMPLER_LINEAR, DU_SAMPLER_REPEAT, 1);
      g_host->tex_image_bind(cur_dst, 0);
      g_host->compute_dispatch(sh, div_ceil(w, 8), div_ceil(h, 8), 1);
      g_host->tex_image_unbind_all();
      swap_buf();
    }
  }

  /* 7. Pass Debug Override Composite (after all post-FX so POST_FX_DIFF & Split Wipe are exact) */
  if (s.use_pd) {
    run_pass_debug_composite_locked(s, cur_src, cur_dst, pre_fx_copy, aux, w, h);
    swap_buf();
  }
  if (pre_fx_copy) {
    g_host->tex_free(pre_fx_copy);
  }

  g_host->tex_copy(color_tx, cur_src);
  g_host->memory_barrier(DU_BARRIER_TEXTURE_UPDATE | DU_BARRIER_TEXTURE_FETCH |
                         DU_BARRIER_SHADER_IMAGE_ACCESS);
  g_host->shader_unbind();
}

/* -------------------------------------------------------------------- */
/* Custom Pass Host v2 (Multi-Pass / History / Custom Textures & LUTs)  */
/* -------------------------------------------------------------------- */

constexpr const char *kDuCustomPassLibGLSL = R"GLSL(
/* Du's Core Engine v2 — Custom Pass Helper Library (auto-prepended). */
ivec2 du_clamp_coord(ivec2 c)
{
  return clamp(c, ivec2(0, 0), max(du_pass.screen.xy - ivec2(1, 1), ivec2(0, 0)));
}
vec2 du_uv(ivec2 pc)
{
  return (vec2(pc) + 0.5) / vec2(max(du_pass.screen.xy, ivec2(1, 1)));
}
bool du_has_history()
{
  return (du_pass.screen.w & 2) != 0;
}
bool du_is_cycles()
{
  return (du_pass.screen.w & 4) != 0;
}
vec4 du_load_color(ivec2 c)
{
  return texelFetch(du_in_color_tx, du_clamp_coord(c), 0);
}
void du_store_color(ivec2 pc, vec3 rgb, float orig_a)
{
  imageStore(du_out_color_img, pc, vec4(rgb, orig_a));
}
float du_load_depth_raw(ivec2 c)
{
  ivec2 fc = clamp(ivec2(round(du_uv(c) * vec2(du_pass.full_screen.xy) - 0.5)),
                   ivec2(0, 0),
                   max(du_pass.full_screen.xy - ivec2(1, 1), ivec2(0, 0)));
  return texelFetch(du_depth_tx, fc, 0).r;
}
float du_load_depth_std(ivec2 c)
{
  return 1.0 - du_load_depth_raw(c);
}
bool du_is_sky_depth(float d_std)
{
  return d_std >= 0.999999;
}
vec3 du_reconstruct_view_pos(vec2 uv, float d_std)
{
  vec4 clip = vec4(uv * 2.0 - 1.0, d_std * 2.0 - 1.0, 1.0);
  vec4 vp = du_pass.wininv * clip;
  return vp.xyz / max(vp.w, 1e-6);
}
vec3 du_reconstruct_world_pos(vec2 uv, float d_std)
{
  vec3 vp = du_reconstruct_view_pos(uv, d_std);
  return (du_pass.viewinv * vec4(vp, 1.0)).xyz;
}
vec2 du_reproject_prev_uv(vec2 uv, float d_std)
{
  vec3 wp = du_reconstruct_world_pos(uv, d_std);
  vec4 prev_clip = du_pass.prev_persmat * vec4(wp, 1.0);
  return (prev_clip.xy / max(prev_clip.w, 1e-6)) * 0.5 + 0.5;
}
vec3 du_octahedral_unpack(vec2 p)
{
  p = p * 2.0 - 1.0;
  vec3 n = vec3(p.x, p.y, 1.0 - abs(p.x) - abs(p.y));
  float t = clamp(-n.z, 0.0, 1.0);
  n.x += (n.x >= 0.0) ? -t : t;
  n.y += (n.y >= 0.0) ? -t : t;
  float len = length(n);
  return (len > 1e-6) ? (n / len) : vec3(0.0, 0.0, 1.0);
}
vec3 du_load_shading_normal(ivec2 c)
{
  ivec2 cc = clamp(ivec2(round(du_uv(c) * vec2(du_pass.full_screen.xy) - 0.5)),
                   ivec2(0, 0),
                   max(du_pass.full_screen.xy - ivec2(1, 1), ivec2(0, 0)));
  if (du_is_sky_depth(du_load_depth_std(c))) {
    return vec3(0.0, 0.0, 1.0);
  }
  if ((du_pass.screen.w & 1) != 0) {
    uint hdr = texelFetch(du_gbuf_header_tx, ivec3(cc, 0), 0).r;
    if (hdr != 0u) {
      return du_octahedral_unpack(texelFetch(du_gbuf_normal_tx, ivec3(cc, 0), 0).rg);
    }
    uint opq_hdr = texelFetch(du_opq_header_tx, ivec3(cc, 0), 0).r;
    if (opq_hdr != 0u) {
      return du_octahedral_unpack(texelFetch(du_opq_normal_tx, ivec3(cc, 0), 0).rg);
    }
  }
  vec3 raw = texelFetch(du_prepass_normal_tx, cc, 0).rgb;
  if (dot(raw, raw) > 1e-5) {
    bool is_signed = (du_pass.full_screen.w & 1) != 0;
    vec3 n = is_signed ? raw : (raw * 2.0 - 1.0);
    float len = length(n);
    return (len > 1e-6) ? (n / len) : vec3(0.0, 0.0, 1.0);
  }
  return vec3(0.0, 0.0, 1.0);
}
)GLSL";

struct alignas(16) DuCPDataV2 {
  float winmat[16];
  float wininv[16];
  float viewmat[16];
  float viewinv[16];
  float prev_persmat[16];
  f4 camera_pos;
  i4 screen;      /* xy: pass size, z: frame, w: bit0=gbuf_live bit1=history_valid bit2=is_cycles */
  i4 full_screen; /* xy: full size, z: pass_index, w: bit0=prepass_normal_is_signed */
  f4 params[16];
};

struct OwnedParam {
  std::string prop_name;
  uint8_t type = DU_CP_FLOAT;
  int slot = 0;
  f4 default_val{};
  int default_int = 0;
  bool default_bool = false;
};
struct OwnedTex {
  int slot = 0;
  std::string file;
  std::string prop;
  uint32_t filter = DU_SAMPLER_LINEAR;
  uint32_t wrap = DU_SAMPLER_CLAMP;
  bool raw_bytes = true;
};
struct OwnedBuf {
  std::string name;
  float scale = 1.0f;
};
struct OwnedSubPass {
  std::string shader_path;
  std::string define_name;
  std::string inputs[3];
  std::string output;
};
struct OwnedManifest {
  std::string id;
  std::string toggle_prop;
  std::string json_path;
  int stage = DU_STAGE_POST_FX;
  int order = 100;
  bool needs_gbuffer = false;
  bool needs_history = false;
  bool eevee_only = false;
  std::vector<OwnedParam> params;
  std::vector<OwnedTex> textures;
  std::vector<OwnedBuf> buffers;
  std::vector<OwnedSubPass> passes;
};

struct CachedShader {
  DuGpuShader *shader = nullptr;
  int64_t mtime_ns = 0;
  uint64_t hash = 0;
  int64_t last_check_ms = -999999;
};
struct CachedDiskTex {
  DuGpuTexture *tex = nullptr;
  int64_t mtime_ns = 0;
  int64_t last_check_ms = -999999;
};
struct HistoryEntry {
  DuGpuTexture *tex = nullptr;
  int w = 0, h = 0;
  int last_frame = -999999;
  float prev_persmat[16] = {};
  bool valid = false;
};

static int64_t now_monotonic_ms()
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

static std::vector<OwnedManifest> g_manifests;
static bool g_manifests_loaded = false;
static std::unordered_map<std::string, CachedShader> g_cp_shaders;
static std::unordered_map<std::string, CachedDiskTex> g_cp_disk_tex;
static std::unordered_map<std::string, HistoryEntry> g_cp_history;
static DuGpuTexture *g_dummy_black_2d = nullptr;
static DuGpuTexture *g_dummy_gray_2d = nullptr;
static DuGpuTexture *g_dummy_white_2d = nullptr;
static DuGpuTexture *g_dummy_hdr_arr = nullptr;
static DuGpuTexture *g_dummy_nrm_arr = nullptr;

static void ensure_dummies_locked()
{
  if (!g_dummy_black_2d) {
    float px[4] = {0, 0, 0, 0};
    g_dummy_black_2d = g_host->tex_create_2d("du_cp_blk", 1, 1, DU_TEX_RGBA16F, false, px);
  }
  if (!g_dummy_gray_2d) {
    float px[4] = {0.5f, 0.5f, 0.5f, 1.0f};
    g_dummy_gray_2d = g_host->tex_create_2d("du_cp_gry", 1, 1, DU_TEX_RGBA16F, false, px);
  }
  if (!g_dummy_white_2d) {
    float px[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    g_dummy_white_2d = g_host->tex_create_2d("du_cp_wht", 1, 1, DU_TEX_RGBA16F, false, px);
  }
  if (!g_dummy_hdr_arr) {
    g_dummy_hdr_arr = g_host->tex_create_2d_array("du_cp_dhdr", 1, 1, 1, DU_TEX_UINT32_ARRAY);
  }
  if (!g_dummy_nrm_arr) {
    g_dummy_nrm_arr = g_host->tex_create_2d_array("du_cp_dnrm", 1, 1, 1, DU_TEX_UNORM16_16_ARRAY);
  }
}

static void manifest_visitor(const DuCPManifestDesc *d, void * /*user_data*/)
{
  OwnedManifest m;
  m.id = d->id ? d->id : "";
  m.toggle_prop = d->toggle_prop ? d->toggle_prop : "";
  m.json_path = d->json_path ? d->json_path : "";
  m.stage = d->stage;
  m.order = d->order;
  m.needs_gbuffer = d->needs_gbuffer;
  m.needs_history = d->needs_history;
  m.eevee_only = d->eevee_only;
  for (int i = 0; i < d->param_count; i++) {
    const auto &p = d->params[i];
    m.params.push_back({p.prop_name ? p.prop_name : "",
                        p.type,
                        p.slot,
                        {p.default_val[0], p.default_val[1], p.default_val[2], p.default_val[3]},
                        p.default_int,
                        p.default_bool});
  }
  for (int i = 0; i < d->texture_count; i++) {
    const auto &t = d->textures[i];
    m.textures.push_back(
        {t.slot, t.file ? t.file : "", t.prop ? t.prop : "", t.filter, t.wrap, t.raw_bytes});
  }
  for (int i = 0; i < d->buffer_count; i++) {
    const auto &b = d->buffers[i];
    m.buffers.push_back({b.name ? b.name : "", b.scale});
  }
  for (int i = 0; i < d->pass_count; i++) {
    const auto &sp = d->passes[i];
    OwnedSubPass osp;
    osp.shader_path = sp.shader_path ? sp.shader_path : "";
    osp.define_name = sp.define_name ? sp.define_name : "";
    for (int k = 0; k < 3; k++) {
      osp.inputs[k] = sp.inputs[k] ? sp.inputs[k] : "";
    }
    osp.output = sp.output ? sp.output : "SCENE";
    m.passes.push_back(std::move(osp));
  }
  g_manifests.push_back(std::move(m));
}

static void load_manifests_locked()
{
  g_manifests.clear();
  g_manifests_loaded = true;
  const std::string dir =
      (std::filesystem::path(g_host->program_dir_get()) / "5.3" / "custom_passes").string();
  g_host->parse_custom_pass_manifests(dir.c_str(), manifest_visitor, nullptr);
  std::sort(g_manifests.begin(), g_manifests.end(), [](const OwnedManifest &a,
                                                       const OwnedManifest &b) {
    return (a.order != b.order) ? (a.order < b.order) : (a.id < b.id);
  });
}

static DuGpuShader *compile_cp_shader(const std::string &path, const std::string &define_name)
{
  std::ifstream ifs(path);
  if (!ifs) {
    std::cerr << "CustomPass v2: Cannot open " << path << std::endl;
    return nullptr;
  }
  std::stringstream ss;
  ss << ifs.rdbuf();
  std::string body = ss.str();

  std::string src;
  src.reserve(std::strlen(kDuCustomPassLibGLSL) + body.size() + 128);
  if (!define_name.empty()) {
    src += "#define " + define_name + " 1\n";
  }
  src += kDuCustomPassLibGLSL;
  src += "\n";
  src += body;

  const DuPySamplerBinding samplers[15] = {
      {0, DU_SAMP_FLOAT_2D, "du_in_color_tx"},
      {1, DU_SAMP_DEPTH_2D, "du_depth_tx"},
      {2, DU_SAMP_FLOAT_2D, "du_prepass_normal_tx"},
      {3, DU_SAMP_UINT_2D_ARRAY, "du_gbuf_header_tx"},
      {4, DU_SAMP_FLOAT_2D_ARRAY, "du_gbuf_normal_tx"},
      {5, DU_SAMP_UINT_2D_ARRAY, "du_opq_header_tx"},
      {6, DU_SAMP_FLOAT_2D_ARRAY, "du_opq_normal_tx"},
      {7, DU_SAMP_FLOAT_2D, "du_velocity_tx"},
      {8, DU_SAMP_FLOAT_2D, "du_pass_in1_tx"},
      {9, DU_SAMP_FLOAT_2D, "du_pass_in2_tx"},
      {10, DU_SAMP_FLOAT_2D, "du_history_tx"},
      {11, DU_SAMP_FLOAT_2D, "du_custom0_tx"},
      {12, DU_SAMP_FLOAT_2D, "du_custom1_tx"},
      {13, DU_SAMP_FLOAT_2D, "du_custom2_tx"},
      {14, DU_SAMP_FLOAT_2D, "du_custom3_tx"},
  };

  DuPyComputeDesc desc{};
  desc.typedef_source =
      "struct DuCustomPassData {\n"
      "  mat4 winmat;\n"
      "  mat4 wininv;\n"
      "  mat4 viewmat;\n"
      "  mat4 viewinv;\n"
      "  mat4 prev_persmat;\n"
      "  vec4 camera_pos;\n"
      "  ivec4 screen;\n"
      "  ivec4 full_screen;\n"
      "  vec4 params[16];\n"
      "};\n";
  desc.ubo_type_name = "DuCustomPassData";
  desc.ubo_name = "du_pass";
  desc.ubo_slot = 0;
  desc.samplers = samplers;
  desc.sampler_count = 15;
  desc.out_image_slot = 0;
  desc.out_image_name = "du_out_color_img";
  desc.local_size_x = 8;
  desc.local_size_y = 8;
  desc.local_size_z = 1;
  desc.compute_source = src.c_str();
  return g_host->shader_compile_pygpu_compute(&desc);
}

static DuGpuShader *get_cp_shader_locked(const std::string &path,
                                         const std::string &define_name,
                                         bool skip_stat = false)
{
  const std::string key = define_name.empty() ? path : (path + "#" + define_name);
  const int64_t now_ms = now_monotonic_ms();
  auto it = g_cp_shaders.find(key);
  if (it != g_cp_shaders.end() && it->second.shader &&
      (skip_stat || (now_ms - it->second.last_check_ms) < 1000))
  {
    return it->second.shader;
  }

  std::error_code ec;
  auto mt = std::filesystem::last_write_time(path, ec);
  int64_t mtime_ns =
      ec ? 0 : std::chrono::duration_cast<std::chrono::nanoseconds>(mt.time_since_epoch()).count();

  if (it != g_cp_shaders.end() && it->second.shader && it->second.mtime_ns == mtime_ns) {
    it->second.last_check_ms = now_ms;
    return it->second.shader;
  }

  std::ifstream ifs(path);
  if (!ifs) {
    return nullptr;
  }
  std::stringstream ss;
  ss << ifs.rdbuf();
  uint64_t h = fnv1a_hash(ss.str() + "#" + define_name);

  if (it != g_cp_shaders.end() && it->second.shader && it->second.hash == h) {
    it->second.mtime_ns = mtime_ns;
    it->second.last_check_ms = now_ms;
    return it->second.shader;
  }

  DuGpuShader *new_sh = compile_cp_shader(path, define_name);
  if (new_sh) {
    if (it != g_cp_shaders.end() && it->second.shader) {
      g_host->shader_free(it->second.shader);
    }
    g_cp_shaders[key] = {new_sh, mtime_ns, h, now_ms};
    return new_sh;
  }
  return (it != g_cp_shaders.end()) ? it->second.shader : nullptr;
}

static DuGpuTexture *get_cp_disk_tex_locked(const std::string &path,
                                            bool /*raw_bytes*/,
                                            bool skip_stat = false)
{
  const int64_t now_ms = now_monotonic_ms();
  auto it = g_cp_disk_tex.find(path);
  if (it != g_cp_disk_tex.end() && it->second.tex &&
      (skip_stat || (now_ms - it->second.last_check_ms) < 1000))
  {
    return it->second.tex;
  }

  std::error_code ec;
  auto mt = std::filesystem::last_write_time(path, ec);
  int64_t mtime_ns =
      ec ? 0 : std::chrono::duration_cast<std::chrono::nanoseconds>(mt.time_since_epoch()).count();
  if (it != g_cp_disk_tex.end() && it->second.tex && it->second.mtime_ns == mtime_ns) {
    it->second.last_check_ms = now_ms;
    return it->second.tex;
  }
  int w = 0, h = 0;
  void *pixels = nullptr;
  void *handle = nullptr;
  if (!g_host->load_disk_image_rgba8(path.c_str(), &w, &h, &pixels, &handle)) {
    return nullptr;
  }
  DuGpuTexture *tex = g_host->tex_create_2d("du_cp_lut", w, h, DU_TEX_RGBA8_UNORM, false, nullptr);
  if (tex) {
    g_host->tex_update_ubytes(tex, pixels);
  }
  g_host->free_disk_image(handle);
  if (it != g_cp_disk_tex.end() && it->second.tex) {
    g_host->tex_free(it->second.tex);
  }
  g_cp_disk_tex[path] = {tex, mtime_ns, now_ms};
  return tex;
}

static DuGpuShader *g_pd_capture_sh = nullptr;
static DuGpuShader *g_pd_comp_sh = nullptr;
static DuGpuShader *g_ed_cycles_sh = nullptr;
static DuGpuTexture *g_dummy_obj_id = nullptr;

static void free_pd_resources_locked()
{
  if (g_pd_capture_sh) {
    g_host->shader_free(g_pd_capture_sh);
    g_pd_capture_sh = nullptr;
  }
  if (g_pd_comp_sh) {
    g_host->shader_free(g_pd_comp_sh);
    g_pd_comp_sh = nullptr;
  }
  if (g_ed_cycles_sh) {
    g_host->shader_free(g_ed_cycles_sh);
    g_ed_cycles_sh = nullptr;
  }
  if (g_dummy_obj_id) {
    g_host->tex_free(g_dummy_obj_id);
    g_dummy_obj_id = nullptr;
  }
}

static void clear_cp_resources(bool clear_manifests)
{
  std::lock_guard lock(g_cp_mutex);
  {
    std::lock_guard pool_lock(g_pp_pool.mutex);
    g_pp_pool.free_all();
  }
  free_pd_resources_locked();
  for (auto &kv : g_cp_shaders) {
    if (kv.second.shader) g_host->shader_free(kv.second.shader);
  }
  g_cp_shaders.clear();
  for (auto &kv : g_cp_disk_tex) {
    if (kv.second.tex) g_host->tex_free(kv.second.tex);
  }
  g_cp_disk_tex.clear();
  for (auto &kv : g_cp_history) {
    if (kv.second.tex) g_host->tex_free(kv.second.tex);
  }
  g_cp_history.clear();
  if (g_dummy_black_2d) {
    g_host->tex_free(g_dummy_black_2d);
    g_dummy_black_2d = nullptr;
  }
  if (g_dummy_gray_2d) {
    g_host->tex_free(g_dummy_gray_2d);
    g_dummy_gray_2d = nullptr;
  }
  if (g_dummy_white_2d) {
    g_host->tex_free(g_dummy_white_2d);
    g_dummy_white_2d = nullptr;
  }
  if (g_dummy_hdr_arr) {
    g_host->tex_free(g_dummy_hdr_arr);
    g_dummy_hdr_arr = nullptr;
  }
  if (g_dummy_nrm_arr) {
    g_host->tex_free(g_dummy_nrm_arr);
    g_dummy_nrm_arr = nullptr;
  }
  if (clear_manifests) {
    g_manifests.clear();
    g_manifests_loaded = false;
  }
}

static void fx_on_unload()
{
  {
    std::lock_guard pool_lock(g_pp_pool.mutex);
    for (auto *&t : g_fg_presets) {
      if (t) {
        g_host->tex_free(t);
        t = nullptr;
      }
    }
  }
  clear_cp_resources(true);
}

static void fx_on_hot_reload()
{
  clear_cp_resources(true);
  std::lock_guard lock(g_cp_mutex);
  load_manifests_locked();
}

static void fx_query_custom_pass_requirements(const DuSceneHandle *scene,
                                              bool use_evaluated,
                                              bool is_cycles,
                                              bool *r_needs_gbuffer,
                                              bool *r_has_after_opaque,
                                              bool *r_has_after_fog,
                                              bool *r_has_post_fx)
{
  if (r_needs_gbuffer) *r_needs_gbuffer = false;
  if (r_has_after_opaque) *r_has_after_opaque = false;
  if (r_has_after_fog) *r_has_after_fog = false;
  if (r_has_post_fx) *r_has_post_fx = false;

  const DuIDPropHandle *pp = g_host->get_pp_group(scene, use_evaluated);
  if (!pp) {
    return;
  }
  std::lock_guard lock(g_cp_mutex);
  if (!g_manifests_loaded) {
    load_manifests_locked();
  }
  for (const auto &m : g_manifests) {
    if (is_cycles && m.eevee_only) {
      continue;
    }
    if (!g_host->idp_bool(pp, m.toggle_prop.c_str(), false)) {
      continue;
    }
    if (m.needs_gbuffer && r_needs_gbuffer) {
      *r_needs_gbuffer = true;
    }
    if (m.stage == DU_STAGE_AFTER_OPAQUE && r_has_after_opaque) *r_has_after_opaque = true;
    if (m.stage == DU_STAGE_AFTER_FOG && r_has_after_fog) *r_has_after_fog = true;
    if (m.stage == DU_STAGE_POST_FX && r_has_post_fx) *r_has_post_fx = true;
  }
}

constexpr const char *kCyclesEdgeDetectionGLSL = R"GLSL(
ivec2 ed_clamp(ivec2 c, ivec2 sz) { return clamp(c, ivec2(0), sz - ivec2(1)); }

float ed_hash21(vec2 p) {
  p = fract(p * vec2(123.34, 456.21));
  p += dot(p, p + 45.32);
  return fract(p.x * p.y);
}

float ed_noise2d(vec2 uv) {
  vec2 i = floor(uv);
  vec2 f = fract(uv);
  f = f * f * (3.0 - 2.0 * f);
  return mix(mix(ed_hash21(i), ed_hash21(i + vec2(1.0, 0.0)), f.x),
             mix(ed_hash21(i + vec2(0.0, 1.0)), ed_hash21(i + vec2(1.0, 1.0)), f.x), f.y);
}

float ed_depth_std(ivec2 c, ivec2 sz) {
  return 1.0 - texelFetch(du_depth_tx, ed_clamp(c, sz), 0).r;
}

bool ed_is_sky(float d_std) { return d_std >= 0.999999; }

float ed_lin_depth(ivec2 c, ivec2 sz, vec2 inv_sz) {
  ivec2 cc = ed_clamp(c, sz);
  float d = ed_depth_std(cc, sz);
  if (ed_is_sky(d)) return 1e5;
  vec2 uv = (vec2(cc) + 0.5) * inv_sz;
  vec4 clip = vec4(uv * 2.0 - 1.0, d * 2.0 - 1.0, 1.0);
  vec4 vp = ed.wininv * clip;
  float w = (abs(vp.w) > 1e-6) ? vp.w : 1e-6;
  return max(-(vp.z / w), 0.001);
}

vec3 ed_norm(ivec2 c, ivec2 sz) {
  ivec2 cc = ed_clamp(c, sz);
  if (ed_is_sky(ed_depth_std(cc, sz))) return vec3(0.0, 0.0, 1.0);
  vec3 raw = texelFetch(du_prepass_normal_tx, cc, 0).xyz;
  vec3 n = ((ed.screen.w & 1) != 0) ? raw : (raw * 2.0 - 1.0);
  float lsq = dot(n, n);
  return (lsq > 1e-8) ? (n * inversesqrt(lsq)) : vec3(0.0, 0.0, 1.0);
}

float ed_lin_depth_filt(vec2 p, ivec2 sz, vec2 inv_sz) {
  vec2 f = floor(p);
  vec2 t = p - f;
  ivec2 c = ivec2(f);
  return mix(mix(ed_lin_depth(c, sz, inv_sz), ed_lin_depth(c + ivec2(1, 0), sz, inv_sz), t.x),
             mix(ed_lin_depth(c + ivec2(0, 1), sz, inv_sz), ed_lin_depth(c + ivec2(1, 1), sz, inv_sz), t.x), t.y);
}

vec3 ed_norm_filt(vec2 p, ivec2 sz) {
  vec2 f = floor(p);
  vec2 t = p - f;
  ivec2 c = ivec2(f);
  vec3 n = mix(mix(ed_norm(c, sz), ed_norm(c + ivec2(1, 0), sz), t.x),
               mix(ed_norm(c + ivec2(0, 1), sz), ed_norm(c + ivec2(1, 1), sz), t.x), t.y);
  float lsq = dot(n, n);
  return (lsq > 1e-8) ? (n * inversesqrt(lsq)) : vec3(0.0, 0.0, 1.0);
}

float ed_fade(float ld, float fs, float fe) {
  return 1.0 - clamp((ld - fs) / max(fe - fs, 0.001), 0.0, 1.0);
}

float ed_eval_depth(vec2 ctr, float th, bool filt, int kern, ivec2 sz, vec2 inv_sz) {
  ivec2 ci = ivec2(ctr);
  float d0 = filt ? ed_lin_depth_filt(ctr, sz, inv_sz) : ed_lin_depth(ci, sz, inv_sz);
  float rd = max(d0, 0.001);
  int si = max(int(round(th)), 1);
  if (kern == 0) {
    float dL = filt ? ed_lin_depth_filt(ctr + vec2(-th, 0.0), sz, inv_sz) : ed_lin_depth(ci + ivec2(-si, 0), sz, inv_sz);
    float dR = filt ? ed_lin_depth_filt(ctr + vec2(th, 0.0), sz, inv_sz) : ed_lin_depth(ci + ivec2(si, 0), sz, inv_sz);
    float dT = filt ? ed_lin_depth_filt(ctr + vec2(0.0, -th), sz, inv_sz) : ed_lin_depth(ci + ivec2(0, -si), sz, inv_sz);
    float dB = filt ? ed_lin_depth_filt(ctr + vec2(0.0, th), sz, inv_sz) : ed_lin_depth(ci + ivec2(0, si), sz, inv_sz);
    float eL = max(0.0, d0 - dL) / rd, eR = max(0.0, d0 - dR) / rd;
    float eT = max(0.0, d0 - dT) / rd, eB = max(0.0, d0 - dB) / rd;
    return sqrt(eL*eL + eR*eR + eT*eT + eB*eB) * 2.0;
  }
  float dTL = filt ? ed_lin_depth_filt(ctr + vec2(-th, -th), sz, inv_sz) : ed_lin_depth(ci + ivec2(-si, -si), sz, inv_sz);
  float dTC = filt ? ed_lin_depth_filt(ctr + vec2(0.0, -th), sz, inv_sz) : ed_lin_depth(ci + ivec2(0, -si), sz, inv_sz);
  float dTR = filt ? ed_lin_depth_filt(ctr + vec2(th, -th), sz, inv_sz) : ed_lin_depth(ci + ivec2(si, -si), sz, inv_sz);
  float dML = filt ? ed_lin_depth_filt(ctr + vec2(-th, 0.0), sz, inv_sz) : ed_lin_depth(ci + ivec2(-si, 0), sz, inv_sz);
  float dMR = filt ? ed_lin_depth_filt(ctr + vec2(th, 0.0), sz, inv_sz) : ed_lin_depth(ci + ivec2(si, 0), sz, inv_sz);
  float dBL = filt ? ed_lin_depth_filt(ctr + vec2(-th, th), sz, inv_sz) : ed_lin_depth(ci + ivec2(-si, si), sz, inv_sz);
  float dBC = filt ? ed_lin_depth_filt(ctr + vec2(0.0, th), sz, inv_sz) : ed_lin_depth(ci + ivec2(0, si), sz, inv_sz);
  float dBR = filt ? ed_lin_depth_filt(ctr + vec2(th, th), sz, inv_sz) : ed_lin_depth(ci + ivec2(si, si), sz, inv_sz);
  float gx, gy;
  if (kern == 1) {
    gx = ((dTR - dTL) + 2.0 * (dMR - dML) + (dBR - dBL)) / (4.0 * rd);
    gy = ((dBL - dTL) + 2.0 * (dBC - dTC) + (dBR - dTR)) / (4.0 * rd);
  } else {
    gx = (3.0 * (dTR - dTL) + 10.0 * (dMR - dML) + 3.0 * (dBR - dBL)) / (32.0 * rd);
    gy = (3.0 * (dBL - dTL) + 10.0 * (dBC - dTC) + 3.0 * (dBR - dTR)) / (32.0 * rd);
  }
  return sqrt(gx*gx + gy*gy) * 2.0;
}

float ed_eval_norm(vec2 ctr, float th, bool filt, int kern, ivec2 sz) {
  ivec2 ci = ivec2(ctr);
  int si = max(int(round(th)), 1);
  if (kern == 0) {
    vec3 nL = filt ? ed_norm_filt(ctr + vec2(-th, 0.0), sz) : ed_norm(ci + ivec2(-si, 0), sz);
    vec3 nR = filt ? ed_norm_filt(ctr + vec2(th, 0.0), sz) : ed_norm(ci + ivec2(si, 0), sz);
    vec3 nT = filt ? ed_norm_filt(ctr + vec2(0.0, -th), sz) : ed_norm(ci + ivec2(0, -si), sz);
    vec3 nB = filt ? ed_norm_filt(ctr + vec2(0.0, th), sz) : ed_norm(ci + ivec2(0, si), sz);
    vec3 gx = nR - nL, gy = nB - nT;
    return sqrt(dot(gx, gx) + dot(gy, gy));
  }
  vec3 nTL = filt ? ed_norm_filt(ctr + vec2(-th, -th), sz) : ed_norm(ci + ivec2(-si, -si), sz);
  vec3 nTC = filt ? ed_norm_filt(ctr + vec2(0.0, -th), sz) : ed_norm(ci + ivec2(0, -si), sz);
  vec3 nTR = filt ? ed_norm_filt(ctr + vec2(th, -th), sz) : ed_norm(ci + ivec2(si, -si), sz);
  vec3 nML = filt ? ed_norm_filt(ctr + vec2(-th, 0.0), sz) : ed_norm(ci + ivec2(-si, 0), sz);
  vec3 nMR = filt ? ed_norm_filt(ctr + vec2(th, 0.0), sz) : ed_norm(ci + ivec2(si, 0), sz);
  vec3 nBL = filt ? ed_norm_filt(ctr + vec2(-th, th), sz) : ed_norm(ci + ivec2(-si, si), sz);
  vec3 nBC = filt ? ed_norm_filt(ctr + vec2(0.0, th), sz) : ed_norm(ci + ivec2(0, si), sz);
  vec3 nBR = filt ? ed_norm_filt(ctr + vec2(th, th), sz) : ed_norm(ci + ivec2(si, si), sz);
  vec3 gx, gy;
  if (kern == 1) {
    gx = ((nTR - nTL) + 2.0 * (nMR - nML) + (nBR - nBL)) * 0.25;
    gy = ((nBL - nTL) + 2.0 * (nBC - nTC) + (nBR - nTR)) * 0.25;
  } else {
    gx = (3.0 * (nTR - nTL) + 10.0 * (nMR - nML) + 3.0 * (nBR - nBL)) * (1.0 / 32.0);
    gy = (3.0 * (nBL - nTL) + 10.0 * (nBC - nTC) + 3.0 * (nBR - nTR)) * (1.0 / 32.0);
  }
  return sqrt(dot(gx, gx) + dot(gy, gy));
}

float ed_process(float raw, float th, float st, float rmin, float rmax) {
  float e = smoothstep(th * 0.3, th * 4.0, raw);
  return clamp((e - rmin) / max(rmax - rmin, 0.0001), 0.0, 1.0) * st;
}

float ed_eval_shadow_mask(float shade_vis, int mode, float thresh, float soft) {
  float s = clamp(shade_vis, 0.0, 1.0);
  if (mode == 0) {
    float w = 0.18 + soft * 0.35;
    return 1.0 - smoothstep(max(thresh - w, 0.0), min(thresh + w, 1.0), s);
  }
  float aa = max(soft * 0.25, 0.008);
  if (mode == 1) {
    return 1.0 - smoothstep(max(thresh - aa, 0.0), min(thresh + aa, 1.0), s);
  }
  if (mode == 2) {
    float t1 = thresh * 0.55;
    float lit = 0.5 * smoothstep(max(t1 - aa, 0.0), min(t1 + aa, 1.0), s) +
                0.5 * smoothstep(max(thresh - aa, 0.0), min(thresh + aa, 1.0), s);
    return 1.0 - lit;
  }
  float t1 = thresh * 0.40;
  float t2 = thresh * 0.80;
  float t3 = min(thresh * 1.25, 0.98);
  float lit = (smoothstep(max(t1 - aa, 0.0), min(t1 + aa, 1.0), s) +
               smoothstep(max(t2 - aa, 0.0), min(t2 + aa, 1.0), s) +
               smoothstep(max(t3 - aa, 0.0), min(t3 + aa, 1.0), s)) * (1.0 / 3.0);
  return 1.0 - lit;
}

float ed_cast_gated(ivec2 c, float s0, float d0, vec3 n0, ivec2 sz, vec2 inv_sz) {
  ivec2 cc = ed_clamp(c, sz);
  if (ed_is_sky(ed_depth_std(cc, sz))) return s0;
  if (abs(ed_lin_depth(cc, sz, inv_sz) - d0) > max(d0 * 0.05, 0.03)) return s0;
  if (dot(ed_norm(cc, sz), n0) < 0.80) return s0;
  return clamp(texelFetch(du_ao_shadow_tx, cc, 0).b, 0.0, 1.0);
}

float ed_cast_gated_filt(vec2 p, float s0, float d0, vec3 n0, ivec2 sz, vec2 inv_sz) {
  vec2 f = floor(p);
  vec2 t = p - f;
  ivec2 c = ivec2(f);
  return mix(mix(ed_cast_gated(c, s0, d0, n0, sz, inv_sz), ed_cast_gated(c + ivec2(1, 0), s0, d0, n0, sz, inv_sz), t.x),
             mix(ed_cast_gated(c + ivec2(0, 1), s0, d0, n0, sz, inv_sz), ed_cast_gated(c + ivec2(1, 1), s0, d0, n0, sz, inv_sz), t.x), t.y);
}

float ed_eval_shadow_edge(vec2 ctr, float s0, float d0, vec3 n0, float th, bool filt, int kern, ivec2 sz, vec2 inv_sz) {
  ivec2 ci = ivec2(ctr);
  int si = max(int(round(th)), 1);
  if (kern == 0) {
    float sL = filt ? ed_cast_gated_filt(ctr + vec2(-th, 0.0), s0, d0, n0, sz, inv_sz) : ed_cast_gated(ci + ivec2(-si, 0), s0, d0, n0, sz, inv_sz);
    float sR = filt ? ed_cast_gated_filt(ctr + vec2(th, 0.0), s0, d0, n0, sz, inv_sz) : ed_cast_gated(ci + ivec2(si, 0), s0, d0, n0, sz, inv_sz);
    float sT = filt ? ed_cast_gated_filt(ctr + vec2(0.0, -th), s0, d0, n0, sz, inv_sz) : ed_cast_gated(ci + ivec2(0, -si), s0, d0, n0, sz, inv_sz);
    float sB = filt ? ed_cast_gated_filt(ctr + vec2(0.0, th), s0, d0, n0, sz, inv_sz) : ed_cast_gated(ci + ivec2(0, si), s0, d0, n0, sz, inv_sz);
    return sqrt((sR - sL) * (sR - sL) + (sB - sT) * (sB - sT));
  }
  float vTL = filt ? ed_cast_gated_filt(ctr + vec2(-th, -th), s0, d0, n0, sz, inv_sz) : ed_cast_gated(ci + ivec2(-si, -si), s0, d0, n0, sz, inv_sz);
  float vTC = filt ? ed_cast_gated_filt(ctr + vec2(0.0, -th), s0, d0, n0, sz, inv_sz) : ed_cast_gated(ci + ivec2(0, -si), s0, d0, n0, sz, inv_sz);
  float vTR = filt ? ed_cast_gated_filt(ctr + vec2(th, -th), s0, d0, n0, sz, inv_sz) : ed_cast_gated(ci + ivec2(si, -si), s0, d0, n0, sz, inv_sz);
  float vML = filt ? ed_cast_gated_filt(ctr + vec2(-th, 0.0), s0, d0, n0, sz, inv_sz) : ed_cast_gated(ci + ivec2(-si, 0), s0, d0, n0, sz, inv_sz);
  float vMR = filt ? ed_cast_gated_filt(ctr + vec2(th, 0.0), s0, d0, n0, sz, inv_sz) : ed_cast_gated(ci + ivec2(si, 0), s0, d0, n0, sz, inv_sz);
  float vBL = filt ? ed_cast_gated_filt(ctr + vec2(-th, th), s0, d0, n0, sz, inv_sz) : ed_cast_gated(ci + ivec2(-si, si), s0, d0, n0, sz, inv_sz);
  float vBC = filt ? ed_cast_gated_filt(ctr + vec2(0.0, th), s0, d0, n0, sz, inv_sz) : ed_cast_gated(ci + ivec2(0, si), s0, d0, n0, sz, inv_sz);
  float vBR = filt ? ed_cast_gated_filt(ctr + vec2(th, th), s0, d0, n0, sz, inv_sz) : ed_cast_gated(ci + ivec2(si, si), s0, d0, n0, sz, inv_sz);
  float gx, gy;
  if (kern == 1) {
    gx = ((vTR - vTL) + 2.0 * (vMR - vML) + (vBR - vBL)) * 0.25;
    gy = ((vBL - vTL) + 2.0 * (vBC - vTC) + (vBR - vTR)) * 0.25;
  } else {
    gx = (3.0 * (vTR - vTL) + 10.0 * (vMR - vML) + 3.0 * (vBR - vBL)) * (1.0 / 32.0);
    gy = (3.0 * (vBL - vTL) + 10.0 * (vBC - vTC) + 3.0 * (vBR - vTR)) * (1.0 / 32.0);
  }
  return sqrt(gx * gx + gy * gy);
}
)GLSL";

constexpr const char *kCyclesEdgeDetectionGLSL_Main = R"GLSL(
void main() {
  ivec2 sz = ed.screen.xy;
  ivec2 pc = ivec2(gl_GlobalInvocationID.xy);
  if (pc.x >= sz.x || pc.y >= sz.y) return;
  vec2 inv_sz = 1.0 / vec2(max(sz, ivec2(1)));
  vec4 scene = texelFetch(du_in_color_tx, pc, 0);

  float intensity = ed.silhouette0.x;
  float contour_thick = ed.silhouette0.y;
  float depth_thresh = ed.silhouette0.z;
  float view_angle_comp = ed.silhouette0.w;
  float depth_strength = ed.silhouette1.x;
  float sky_thick = ed.silhouette1.y;
  float detail_thick = ed.silhouette1.z;
  float normal_thresh = ed.silhouette1.w;
  float normal_strength = ed.crease0.x;
  float detail_intensity = ed.crease0.y;
  float edge_softness = ed.crease0.z;
  float bg_opacity = ed.crease0.w;
  float fade_start = ed.fade_noise.x;
  float fade_end = ed.fade_noise.y;
  float edge_jitter = ed.fade_noise.z;
  float noise_scale = ed.fade_noise.w;
  float noise_cutout = ed.misc.x;
  float ref_res = ed.misc.y;
  float decal_opacity = ed.misc.z;
  int blend_mode = ed.config.x;
  int kernel_type = ed.config.y;
  int flags = ed.config.z;
  int shadow_mode = ed.config.w;
  bool exclude_skybox = (flags & 1) != 0;
  bool scale_with_res = (flags & 2) != 0;
  bool show_decal = (flags & 4) != 0;
  bool use_ao = (flags & 8) != 0;
  bool use_shadows = (flags & 16) != 0;
  bool use_shadow_edges = (flags & 32) != 0;
  float res_scale = scale_with_res ? (float(sz.y) / max(ref_res, 10.0)) : 1.0;

  float raw_d = ed_depth_std(pc, sz);
  bool is_sky = ed_is_sky(raw_d);
  vec4 ao_shd = vec4(1.0);
  if (!is_sky && ((blend_mode == 2 && (use_ao || use_shadows)) || use_shadow_edges)) {
    ao_shd = texelFetch(du_ao_shadow_tx, pc, 0);
  }

  if (blend_mode == 2) {
    scene.rgb = mix(scene.rgb, ed.background_color.rgb, bg_opacity * intensity);
    if (show_decal && decal_opacity > 1e-4 && !is_sky) {
      vec4 dcol = texelFetch(du_decal_albedo_tx, pc, 0);
      if (dcol.a > 1e-4) {
        vec3 drgb = dcol.rgb / max(dcol.a, 1e-4);
        scene.rgb = mix(scene.rgb, drgb, clamp(dcol.a * decal_opacity, 0.0, 1.0));
      }
    }
    if (!is_sky) {
      float bg_lum = clamp(dot(ed.background_color.rgb, vec3(0.2126, 0.7152, 0.0722)) * 2.0, 0.0, 1.0);
      if (use_shadows) {
        float shd_mask = ed_eval_shadow_mask(ao_shd.g, shadow_mode, ed.shadow_params.y, ed.shadow_params.z);
        vec3 tcol = mix(ed.shadow_color.rgb, scene.rgb * ed.shadow_color.rgb, bg_lum);
        scene.rgb = mix(scene.rgb, tcol, clamp(shd_mask * ed.shadow_params.x * intensity, 0.0, 1.0));
      }
      if (use_ao) {
        float ao_occ = clamp(1.0 - pow(max(ao_shd.r, 1e-4), max(ed.ao_params.y, 0.05)), 0.0, 1.0);
        vec3 tcol = mix(ed.ao_color.rgb, scene.rgb * ed.ao_color.rgb, bg_lum);
        scene.rgb = mix(scene.rgb, tcol, clamp(ao_occ * ed.ao_params.x * intensity, 0.0, 1.0));
      }
    }
  }

  if (exclude_skybox && is_sky) {
    imageStore(du_out_color_img, pc, scene);
    return;
  }

  vec2 uv = (vec2(pc) + 0.5) * inv_sz;
  vec3 nc = ed_norm(pc, sz);
  vec4 clip = vec4(uv * 2.0 - 1.0, raw_d * 2.0 - 1.0, 1.0);
  vec4 vp = ed.wininv * clip;
  vp /= max(abs(vp.w), 1e-6) * (vp.w < 0.0 ? -1.0 : 1.0);
  vec3 wp = (ed.viewinv * vp).xyz;
  bool is_ortho = (ed.screen.z != 0);
  vec3 vdir = is_sky ? vec3(0.0, 0.0, 1.0) :
                       (is_ortho ? normalize(ed.viewinv[2].xyz) :
                                   normalize(ed.viewinv[3].xyz - wp));
  float ndotv = clamp(abs(dot(nc, vdir)), 0.0, 1.0);
  float eff_dth = depth_thresh * mix(1.0, max(1.0, 1.0 / max(ndotv, 0.08)), view_angle_comp);

  float eff_sil = max(0.5, contour_thick * res_scale);
  float eff_cre = max(0.5, detail_thick * res_scale);
  vec2 nuv = uv * noise_scale;
  vec2 ctr = vec2(pc);
  bool filt = false;
  if (edge_jitter > 0.001) {
    ctr += vec2(ed_noise2d(nuv) - 0.5, ed_noise2d(nuv + vec2(17.1, 31.7)) - 0.5) * (edge_jitter * res_scale);
    filt = true;
  }

  float sil = ed_process(ed_eval_depth(ctr, eff_sil, filt, kernel_type, sz, inv_sz), eff_dth, depth_strength, ed.remap.x, ed.remap.y);
  float cre = ed_process(ed_eval_norm(ctr, eff_cre, filt, kernel_type, sz), normal_thresh, normal_strength, ed.remap.z, ed.remap.w);
  float se = 0.0;
  float lin_d0 = is_sky ? 1e5 : ed_lin_depth(pc, sz, inv_sz);
  float eff_shd_th = max(0.5, ed.shadow_edge_params.x * res_scale);
  float se_th = ed.shadow_edge_params.y;
  float se_st = ed.shadow_edge_params.z;
  if (use_shadow_edges && !is_sky && se_st > 1e-4) {
    float rse = ed_eval_shadow_edge(ctr, clamp(ao_shd.b, 0.0, 1.0), lin_d0, nc, eff_shd_th, filt, kernel_type, sz, inv_sz);
    se = smoothstep(se_th * 0.4, se_th * 1.8, rse) * se_st;
  }

  if (edge_softness >= 0.01) {
    float rad = edge_softness * res_scale * 2.0;
    float sig = max(rad * 0.5, 0.3);
    float inv2 = 1.0 / (2.0 * sig * sig);
    float ss = sil, sc = cre, sse = se, wt = 1.0;
    float w1 = exp(-(rad * rad) * inv2);
    vec2 t1[4] = vec2[4](vec2(-rad, 0.0), vec2(rad, 0.0), vec2(0.0, -rad), vec2(0.0, rad));
    for (int i = 0; i < 4; i++) {
      ss += ed_process(ed_eval_depth(ctr + t1[i], eff_sil, true, kernel_type, sz, inv_sz), eff_dth, depth_strength, ed.remap.x, ed.remap.y) * w1;
      sc += ed_process(ed_eval_norm(ctr + t1[i], eff_cre, true, kernel_type, sz), normal_thresh, normal_strength, ed.remap.z, ed.remap.w) * w1;
      if (use_shadow_edges && !is_sky && se_st > 1e-4) {
        float rse = ed_eval_shadow_edge(ctr + t1[i], clamp(ao_shd.b, 0.0, 1.0), lin_d0, nc, eff_shd_th, true, kernel_type, sz, inv_sz);
        sse += smoothstep(se_th * 0.4, se_th * 1.8, rse) * se_st * w1;
      }
      wt += w1;
    }
    sil = ss / wt;
    cre = sc / wt;
    se = sse / wt;
  }

  float sky_e = 0.0;
  if (!exclude_skybox && sky_thick >= 0.01) {
    int s0 = max(int(round(sky_thick * res_scale)), 1);
    float sk0 = is_sky ? 1.0 : 0.0;
    float eL = max(0.0, sk0 - (ed_is_sky(ed_depth_std(pc + ivec2(-s0, 0), sz)) ? 1.0 : 0.0));
    float eR = max(0.0, sk0 - (ed_is_sky(ed_depth_std(pc + ivec2(s0, 0), sz)) ? 1.0 : 0.0));
    float eT = max(0.0, sk0 - (ed_is_sky(ed_depth_std(pc + ivec2(0, -s0), sz)) ? 1.0 : 0.0));
    float eB = max(0.0, sk0 - (ed_is_sky(ed_depth_std(pc + ivec2(0, s0), sz)) ? 1.0 : 0.0));
    sky_e = sqrt(eL*eL + eR*eR + eT*eT + eB*eB) * depth_strength;
  }
  sil = clamp(sqrt(sil * sil + sky_e * sky_e), 0.0, 1.0);

  float fd = 1.0;
  if (!is_sky) {
    fd = ed_fade(lin_d0, fade_start, fade_end);
  }
  float ff = smoothstep(0.0, 0.3, fd) * fd;
  sil = clamp(sil * ff * intensity, 0.0, 1.0);
  cre = clamp(cre * ff * detail_intensity * intensity * (1.0 - sil), 0.0, 1.0);
  float se_geom_mask = 1.0 - smoothstep(0.05, 0.35, max(sil, cre));
  se = clamp(se * ff * intensity * se_geom_mask, 0.0, 1.0);

  if (noise_cutout > 0.001) {
    float cut = smoothstep(noise_cutout * 0.5, noise_cutout * 0.5 + 0.5, ed_noise2d(nuv));
    sil *= cut;
    cre *= cut;
    se *= cut;
  }

  vec3 out_col;
  if (blend_mode == 1) {
    out_col = scene.rgb * mix(vec3(1.0), ed.shadow_edge_color.rgb, se) *
              mix(vec3(1.0), ed.detail_color.rgb, cre) * mix(vec3(1.0), ed.edge_color.rgb, sil);
  } else {
    vec3 r = mix(scene.rgb, ed.shadow_edge_color.rgb, se);
    r = mix(r, ed.detail_color.rgb, cre);
    out_col = mix(r, ed.edge_color.rgb, sil);
  }
  imageStore(du_out_color_img, pc, vec4(out_col, scene.a));
}
)GLSL";

struct alignas(16) CyclesEdgeDetUBO {
  float wininv[16];
  float viewinv[16];
  f4 silhouette0;
  f4 silhouette1;
  f4 crease0;
  f4 fade_noise;
  f4 misc;
  f4 remap;
  f4 edge_color;
  f4 detail_color;
  f4 background_color;
  i4 config;
  i4 screen;
  f4 ao_params;
  f4 ao_color;
  f4 shadow_params;
  f4 shadow_color;
  f4 shadow_edge_params;
  f4 shadow_edge_color;
};

/* Caller must hold g_cp_mutex (strict order: g_cp_mutex -> g_pp_pool.mutex). */
static void run_cycles_edge_detection_locked(const PPSettings &s,
                                             DuGpuTexture *src_tx,
                                             DuGpuTexture *dst_tx,
                                             const DuFrameAuxContext *aux,
                                             int w,
                                             int h)
{
  ensure_dummies_locked();
  if (!g_ed_cycles_sh) {
    const DuPySamplerBinding samplers[5] = {
        {0, DU_SAMP_FLOAT_2D, "du_in_color_tx"},
        {1, DU_SAMP_DEPTH_2D, "du_depth_tx"},
        {2, DU_SAMP_FLOAT_2D, "du_prepass_normal_tx"},
        {3, DU_SAMP_FLOAT_2D, "du_decal_albedo_tx"},
        {4, DU_SAMP_FLOAT_2D, "du_ao_shadow_tx"},
    };
    DuPyComputeDesc desc{};
    desc.typedef_source =
        "struct CyclesEdgeDetData {\n"
        "  mat4 wininv;\n"
        "  mat4 viewinv;\n"
        "  vec4 silhouette0;\n"
        "  vec4 silhouette1;\n"
        "  vec4 crease0;\n"
        "  vec4 fade_noise;\n"
        "  vec4 misc;\n"
        "  vec4 remap;\n"
        "  vec4 edge_color;\n"
        "  vec4 detail_color;\n"
        "  vec4 background_color;\n"
        "  ivec4 config;\n"
        "  ivec4 screen;\n"
        "  vec4 ao_params;\n"
        "  vec4 ao_color;\n"
        "  vec4 shadow_params;\n"
        "  vec4 shadow_color;\n"
        "  vec4 shadow_edge_params;\n"
        "  vec4 shadow_edge_color;\n"
        "};\n";
    desc.ubo_type_name = "CyclesEdgeDetData";
    desc.ubo_name = "ed";
    desc.ubo_slot = 0;
    desc.samplers = samplers;
    desc.sampler_count = 5;
    desc.out_image_slot = 0;
    desc.out_image_name = "du_out_color_img";
    desc.local_size_x = 8;
    desc.local_size_y = 8;
    desc.local_size_z = 1;
    static std::string ed_src = std::string(kCyclesEdgeDetectionGLSL) + kCyclesEdgeDetectionGLSL_Main;
    desc.compute_source = ed_src.c_str();
    g_ed_cycles_sh = g_host->shader_compile_pygpu_compute(&desc);
    if (!g_ed_cycles_sh) return;
  }

  CyclesEdgeDetUBO u{};
  std::memcpy(u.wininv, aux->wininv, sizeof(u.wininv));
  std::memcpy(u.viewinv, aux->viewinv, sizeof(u.viewinv));
  const float d_rmin = clampf(s.ed_depth_remap.x, 0.0f, 1.0f);
  const float d_rmax = clampf(s.ed_depth_remap.y, d_rmin, 1.0f);
  const float n_rmin = clampf(s.ed_normal_remap.x, 0.0f, 1.0f);
  const float n_rmax = clampf(s.ed_normal_remap.y, n_rmin, 1.0f);
  u.silhouette0 = {s.ed_intensity, s.ed_contour_thick, s.ed_depth_thresh, s.ed_view_angle_comp};
  u.silhouette1 = {s.ed_depth_strength, s.ed_sky_thick, s.ed_detail_thick, s.ed_normal_thresh};
  u.crease0 = {s.ed_normal_strength, s.ed_detail_intensity, s.ed_edge_softness, s.ed_bg_opacity};
  u.fade_noise = {s.ed_fade_start, s.ed_fade_end, s.ed_edge_jitter, s.ed_noise_scale};
  u.misc = {s.ed_noise_cutout, s.ed_ref_res, s.ed_decal_opacity, 0.0f};
  u.remap = {d_rmin, d_rmax, n_rmin, n_rmax};
  u.edge_color = {s.ed_edge_color.x, s.ed_edge_color.y, s.ed_edge_color.z, 1.0f};
  u.detail_color = {s.ed_detail_color.x, s.ed_detail_color.y, s.ed_detail_color.z, 1.0f};
  u.background_color = {s.ed_bg_color.x, s.ed_bg_color.y, s.ed_bg_color.z, 1.0f};
  int flags = 0;
  if (s.ed_exclude_skybox) flags |= 1;
  if (s.ed_scale_with_res) flags |= 2;
  if (s.ed_blend_mode == 2 && s.ed_show_decal_albedo && s.ed_decal_opacity > 1e-4f &&
      aux->decal_albedo_tx)
  {
    flags |= 4;
  }
  if (aux->ed_ao_shadow_tx) {
    if (s.ed_blend_mode == 2 && s.ed_use_ao && s.ed_ao_opacity > 1e-4f) flags |= 8;
    if (s.ed_blend_mode == 2 && s.ed_use_shadows && s.ed_shadow_opacity > 1e-4f) flags |= 16;
    if (s.ed_use_shadow_edges && s.ed_shadow_edge_strength > 1e-4f) flags |= 32;
  }
  u.config = {s.ed_blend_mode, s.ed_kernel, flags, s.ed_shadow_mode};
  u.screen = {w, h, (aux->winmat[15] != 0.0f) ? 1 : 0, aux->prepass_normal_is_signed ? 1 : 0};
  u.ao_params = {s.ed_ao_opacity, s.ed_ao_power, s.ed_ao_radius, 0.0f};
  u.ao_color = {s.ed_ao_color.x, s.ed_ao_color.y, s.ed_ao_color.z, 1.0f};
  u.shadow_params = {s.ed_shadow_opacity, s.ed_shadow_threshold, s.ed_shadow_softness, 0.0f};
  u.shadow_color = {s.ed_shadow_color.x, s.ed_shadow_color.y, s.ed_shadow_color.z, 1.0f};
  u.shadow_edge_params = {s.ed_shadow_edge_thick, s.ed_shadow_edge_thresh, s.ed_shadow_edge_strength, 0.0f};
  u.shadow_edge_color = {s.ed_shadow_edge_color.x, s.ed_shadow_edge_color.y, s.ed_shadow_edge_color.z, 1.0f};

  DuGpuUniformBuf *ubo = g_host->ubo_create(sizeof(u), &u, "du_ed_cyc_ubo");
  g_host->shader_bind(g_ed_cycles_sh);
  g_host->ubo_bind(ubo, 0);
  g_host->tex_bind_ex(src_tx, DU_SAMPLER_NEAREST, DU_SAMPLER_CLAMP, 0);
  g_host->tex_bind_ex(aux->depth_tx, DU_SAMPLER_NEAREST, DU_SAMPLER_CLAMP, 1);
  g_host->tex_bind_ex(aux->prepass_normal_tx ? aux->prepass_normal_tx : g_dummy_black_2d,
                      DU_SAMPLER_NEAREST,
                      DU_SAMPLER_CLAMP,
                      2);
  g_host->tex_bind_ex(aux->decal_albedo_tx ? aux->decal_albedo_tx : g_dummy_black_2d,
                      DU_SAMPLER_NEAREST,
                      DU_SAMPLER_CLAMP,
                      3);
  g_host->tex_bind_ex(aux->ed_ao_shadow_tx ? aux->ed_ao_shadow_tx : g_dummy_white_2d,
                      DU_SAMPLER_NEAREST,
                      DU_SAMPLER_CLAMP,
                      4);
  g_host->tex_image_bind(dst_tx, 0);
  g_host->memory_barrier(DU_BARRIER_SHADER_IMAGE_ACCESS | DU_BARRIER_TEXTURE_FETCH);
  g_host->compute_dispatch(g_ed_cycles_sh, div_ceil(w, 8), div_ceil(h, 8), 1);
  g_host->memory_barrier(DU_BARRIER_SHADER_IMAGE_ACCESS | DU_BARRIER_TEXTURE_FETCH);
  g_host->tex_image_unbind_all();
  g_host->ubo_free(ubo);
  g_host->shader_unbind();
}

constexpr const char *kPassDebugCaptureGLSL = R"GLSL(
vec3 pd_oct_unpack(vec2 p) {
  vec3 v = vec3(p.x, p.y, 1.0 - abs(p.x) - abs(p.y));
  if (v.z < 0.0) {
    vec2 s = vec2(v.x >= 0.0 ? 1.0 : -1.0, v.y >= 0.0 ? 1.0 : -1.0);
    v.xy = (1.0 - abs(v.yx)) * s;
  }
  return normalize(v);
}

vec3 pd_read_prepass_normal(ivec2 c) {
  vec3 raw = texelFetch(du_prepass_normal_tx, c, 0).xyz;
  vec3 n = ((du_pass.full_screen.w & 1) != 0) ? raw : (raw * 2.0 - 1.0);
  float lsq = dot(n, n);
  return (lsq > 1e-10) ? (n * inversesqrt(lsq)) : vec3(0.0, 0.0, 1.0);
}

vec3 pd_read_gbuf_normal(ivec2 c, bool use_opq, out bool ok) {
  ok = false;
  if ((du_pass.screen.w & 1) == 0) return vec3(0.0, 0.0, 1.0);
  uint h = use_opq ? texelFetch(du_opq_header_tx, ivec3(c, 0), 0).r
                   : texelFetch(du_gbuf_header_tx, ivec3(c, 0), 0).r;
  if ((h & 0x0FFFu) == 0u) return vec3(0.0, 0.0, 1.0);
  vec2 enc = use_opq ? texelFetch(du_opq_normal_tx, ivec3(c, 0), 0).xy
                     : texelFetch(du_gbuf_normal_tx, ivec3(c, 0), 0).xy;
  ok = true;
  return pd_oct_unpack(enc * 2.0 - 1.0);
}

float pd_read_roughness(ivec2 c, out bool ok) {
  ok = false;
  if ((du_pass.screen.w & 1) == 0) return 0.0;
  uint h = texelFetch(du_gbuf_header_tx, ivec3(c, 0), 0).r;
  if ((h & 0x0FFFu) == 0u) {
    h = texelFetch(du_opq_header_tx, ivec3(c, 0), 0).r;
  }
  uint m0 = h & 15u;
  uint m1 = (h >> 4u) & 15u;
  uint m2 = (h >> 8u) & 15u;
  int cl_count = int(m0 != 0u) + int(m1 != 0u) + int(m2 != 0u);
  if (cl_count <= 0) return 0.0;
  int lid = 0;
  for (int b = 0; b < 3; b++) {
    uint m = (h >> (uint(b) * 4u)) & 15u;
    if (m == 0u) continue;
    /* GBUF_REFLECTION=2, GBUF_REFRACTION=8, GBUF_THIN_REFRACTION=12 -> data1.x */
    /* GBUF_REFLECTION_COLORLESS=3, GBUF_REFRACTION_COLORLESS=9, GBUF_THIN_REFRACTION_COLORLESS=13 -> data0.x */
    if (m == 2u || m == 8u || m == 12u) {
      ok = true;
      return clamp(texelFetch(du_gbuf_closure_tx, ivec3(c, lid + cl_count), 0).x, 0.0, 1.0);
    }
    if (m == 3u || m == 9u || m == 13u) {
      ok = true;
      return clamp(texelFetch(du_gbuf_closure_tx, ivec3(c, lid), 0).x, 0.0, 1.0);
    }
    lid++;
  }
  ok = true;
  return 1.0; /* pure diffuse */
}

vec3 pd_hash_id(uint id) {
  if (id == 0u) return vec3(0.0);
  uint x = id * 0x9E3779B9u;
  x ^= x >> 16u; x *= 0x85EBCA6Bu; x ^= x >> 13u;
  uint r = x & 255u;
  uint g = (x >> 8u) & 255u;
  uint b = (x >> 16u) & 255u;
  return vec3(0.18 + 0.82 * float(r) / 255.0,
              0.18 + 0.82 * float(g) / 255.0,
              0.18 + 0.82 * float(b) / 255.0);
}

vec3 pd_oct_to_dir(vec2 e) {
  vec3 n = vec3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
  if (n.z < 0.0) {
    float tx = (1.0 - abs(n.y)) * (n.x >= 0.0 ? 1.0 : -1.0);
    float ty = (1.0 - abs(n.x)) * (n.y >= 0.0 ? 1.0 : -1.0);
    n.x = tx;
    n.y = ty;
  }
  float lsq = dot(n, n);
  return (lsq > 1e-10) ? (n * inversesqrt(lsq)) : vec3(0.0, 0.0, 1.0);
}

void main() {
  ivec2 pc = ivec2(gl_GlobalInvocationID.xy);
  if (pc.x >= du_pass.screen.x || pc.y >= du_pass.screen.y) return;
  int mode = int(du_pass.params[0].x + 0.5);
  float gain = du_pass.params[0].y;
  float depth_far = max(du_pass.params[0].z, 0.1);
  bool dim_sky = du_pass.params[1].x > 0.5;
  bool is_cycles = (du_pass.screen.w & 4) != 0;

  float d_raw = texelFetch(du_depth_tx, pc, 0).r;
  float d_std = 1.0 - d_raw;
  bool is_sky = (d_std >= 0.99999);
  vec3 sky_col = dim_sky ? vec3(0.03) : vec3(0.0);
  vec3 out_rgb = sky_col;

  if (mode == 0) { /* SHADING_NORMAL */
    if (!is_sky) {
      bool ok = false;
      vec3 n = pd_read_gbuf_normal(pc, false, ok);
      if (!ok) {
        n = pd_read_gbuf_normal(pc, true, ok);
      }
      if (!ok) {
        n = pd_read_prepass_normal(pc);
      }
      out_rgb = n * 0.5 + 0.5;
    }
  } else if (mode == 1) { /* GEOMETRY_NORMAL */
    if (!is_sky) {
      out_rgb = pd_read_prepass_normal(pc) * 0.5 + 0.5;
    }
  } else if (mode == 2) { /* NORMAL_DETAIL */
    if (!is_sky) {
      bool ok = false;
      vec3 ns = pd_read_gbuf_normal(pc, false, ok);
      if (!ok) ns = pd_read_gbuf_normal(pc, true, ok);
      vec3 ng = pd_read_prepass_normal(pc);
      out_rgb = ok ? clamp(abs(ns - ng) * gain, 0.0, 1.0) : vec3(0.0);
    } else {
      out_rgb = vec3(0.0);
    }
  } else if (mode == 3) { /* OPAQUE_SNAPSHOT */
    if (!is_sky) {
      bool ok = false;
      vec3 n = pd_read_gbuf_normal(pc, true, ok);
      if (!ok) n = pd_read_gbuf_normal(pc, false, ok);
      if (!ok) n = pd_read_prepass_normal(pc);
      out_rgb = n * 0.5 + 0.5;
    }
  } else if (mode == 4) { /* ROUGHNESS */
    if (!is_sky && !is_cycles) {
      bool ok = false;
      float r = pd_read_roughness(pc, ok);
      out_rgb = ok ? vec3(r) : vec3(0.0);
    }
  } else if (mode == 5) { /* LINEAR_DEPTH */
    if (is_sky) {
      out_rgb = vec3(1.0);
    } else {
      vec2 uv = (vec2(pc) + 0.5) / vec2(max(du_pass.screen.xy, ivec2(1)));
      vec4 clip = vec4(uv * 2.0 - 1.0, d_std * 2.0 - 1.0, 1.0);
      vec4 vp = du_pass.wininv * clip;
      float lin = abs(vp.z / max(abs(vp.w), 1e-6));
      out_rgb = vec3(clamp(lin / depth_far, 0.0, 1.0));
    }
  } else if (mode == 6) { /* RAW_DEPTH */
    out_rgb = vec3(clamp(d_raw * gain, 0.0, 1.0));
  } else if (mode == 7) { /* VELOCITY */
    vec2 v = texelFetch(du_velocity_tx, pc, 0).xy * gain * 25.0;
    out_rgb = vec3(abs(v.x), abs(v.y), clamp(length(v), 0.0, 1.0));
  } else if (mode == 8) { /* OBJECT_ID */
    uint oid = texelFetch(du_object_id_tx, pc, 0).r;
    out_rgb = is_sky ? sky_col : pd_hash_id(oid);
  } else if (mode == 12) { /* BENT_NORMAL */
    if (!is_sky && !is_cycles) {
      vec3 nb = pd_oct_to_dir(texelFetch(du_bent_normal_tx, pc, 0).rg);
      out_rgb = nb * 0.5 + 0.5;
    }
  }
  imageStore(du_out_color_img, pc, vec4(out_rgb, 1.0));
}
)GLSL";

constexpr const char *kPassDebugCompositeGLSL = R"GLSL(
vec3 pd_ev_heatmap(float lum) {
  float ev = log2(max(lum, 1e-5));
  float t = clamp((ev + 6.0) / 12.0, 0.0, 1.0);
  vec3 c0 = vec3(0.05, 0.05, 0.35);
  vec3 c1 = vec3(0.0, 0.7, 0.9);
  vec3 c2 = vec3(0.1, 0.85, 0.25);
  vec3 c3 = vec3(1.0, 0.85, 0.1);
  vec3 c4 = vec3(1.0, 0.15, 0.1);
  if (t < 0.25) return mix(c0, c1, t * 4.0);
  if (t < 0.50) return mix(c1, c2, (t - 0.25) * 4.0);
  if (t < 0.75) return mix(c2, c3, (t - 0.50) * 4.0);
  return mix(c3, c4, (t - 0.75) * 4.0);
}

void main() {
  ivec2 pc = ivec2(gl_GlobalInvocationID.xy);
  if (pc.x >= du_pass.screen.x || pc.y >= du_pass.screen.y) return;
  vec2 uv = (vec2(pc) + 0.5) / vec2(max(du_pass.screen.xy, ivec2(1)));
  vec4 src = texelFetch(du_in_color_tx, pc, 0);

  int mode = int(du_pass.params[0].x + 0.5);
  float gain = du_pass.params[0].y;
  float depth_far = max(du_pass.params[0].z, 0.1);
  float split = du_pass.params[0].w;
  bool dim_sky = du_pass.params[1].x > 0.5;
  bool has_aov = du_pass.params[1].y > 0.5;

  if (split > 0.001) {
    float edge = abs(uv.x - split) * float(du_pass.screen.x);
    if (edge < 1.0) {
      imageStore(du_out_color_img, pc, vec4(1.0, 1.0, 1.0, src.a));
      return;
    }
    if (uv.x < split) {
      imageStore(du_out_color_img, pc, src);
      return;
    }
  }

  vec3 dbg = vec3(0.0);
  if (mode == 9) { /* TRANSMITTANCE_ALPHA */
    dbg = vec3(clamp(src.a, 0.0, 1.0));
  } else if (mode == 10) { /* HDR_HEATMAP */
    bool bad = any(isnan(src.rgb)) || any(isinf(src.rgb));
    if (bad) {
      float blink = (mod(float(du_pass.screen.z), 2.0) < 1.0) ? 1.0 : 0.25;
      dbg = vec3(1.0, 0.0, 1.0) * blink;
    } else {
      float lum = dot(max(src.rgb, vec3(0.0)), vec3(0.2126, 0.7152, 0.0722)) * gain;
      dbg = pd_ev_heatmap(lum);
    }
  } else if (mode == 11) { /* POST_FX_DIFF */
    vec3 pre = texelFetch(du_pass_in2_tx, pc, 0).rgb;
    dbg = clamp(abs(src.rgb - pre) * gain, 0.0, 1.0);
  } else if (has_aov) {
    dbg = texelFetch(du_pass_in1_tx, pc, 0).rgb;
  } else {
    /* Cycles F12 fallback directly from depth_tx & prepass_normal_tx. */
    float d_raw = texelFetch(du_depth_tx, pc, 0).r;
    float d_std = 1.0 - d_raw;
    bool is_sky = (d_std >= 0.99999);
    vec3 sky_col = dim_sky ? vec3(0.03) : vec3(0.0);
    if (mode == 5) {
      if (is_sky) {
        dbg = vec3(1.0);
      } else {
        vec4 clip = vec4(uv * 2.0 - 1.0, d_std * 2.0 - 1.0, 1.0);
        vec4 vp = du_pass.wininv * clip;
        dbg = vec3(clamp(abs(vp.z / max(abs(vp.w), 1e-6)) / depth_far, 0.0, 1.0));
      }
    } else if (mode == 6) {
      dbg = vec3(clamp(d_raw * gain, 0.0, 1.0));
    } else if (!is_sky && (mode == 0 || mode == 1 || mode == 3)) {
      vec3 raw = texelFetch(du_prepass_normal_tx, pc, 0).xyz;
      vec3 n = ((du_pass.full_screen.w & 1) != 0) ? raw : (raw * 2.0 - 1.0);
      float lsq = dot(n, n);
      n = (lsq > 1e-10) ? (n * inversesqrt(lsq)) : vec3(0.0, 0.0, 1.0);
      dbg = n * 0.5 + 0.5;
    } else {
      dbg = sky_col;
    }
  }
  imageStore(du_out_color_img, pc, vec4(dbg, src.a));
}
)GLSL";

static DuGpuShader *ensure_pd_shader_locked(bool is_capture)
{
  DuGpuShader *&slot = is_capture ? g_pd_capture_sh : g_pd_comp_sh;
  if (slot) {
    return slot;
  }
  const DuPySamplerBinding samplers[11] = {
      {0, DU_SAMP_FLOAT_2D, "du_in_color_tx"},
      {1, DU_SAMP_DEPTH_2D, "du_depth_tx"},
      {2, DU_SAMP_FLOAT_2D, "du_prepass_normal_tx"},
      {3, DU_SAMP_UINT_2D_ARRAY, "du_gbuf_header_tx"},
      {4, DU_SAMP_FLOAT_2D_ARRAY, "du_gbuf_normal_tx"},
      {5, DU_SAMP_FLOAT_2D_ARRAY, "du_gbuf_closure_tx"},
      {6, DU_SAMP_UINT_2D_ARRAY, "du_opq_header_tx"},
      {7, DU_SAMP_FLOAT_2D_ARRAY, "du_opq_normal_tx"},
      {8, DU_SAMP_FLOAT_2D, "du_velocity_tx"},
      {9, DU_SAMP_UINT_2D, "du_object_id_tx"},
      {10, DU_SAMP_FLOAT_2D, "du_bent_normal_tx"},
  };
  const DuPySamplerBinding comp_samplers[5] = {
      {0, DU_SAMP_FLOAT_2D, "du_in_color_tx"},
      {1, DU_SAMP_DEPTH_2D, "du_depth_tx"},
      {2, DU_SAMP_FLOAT_2D, "du_prepass_normal_tx"},
      {3, DU_SAMP_FLOAT_2D, "du_pass_in1_tx"},
      {4, DU_SAMP_FLOAT_2D, "du_pass_in2_tx"},
  };
  DuPyComputeDesc desc{};
  desc.typedef_source =
      "struct DuPassDebugData {\n"
      "  mat4 winmat;\n"
      "  mat4 wininv;\n"
      "  mat4 viewmat;\n"
      "  mat4 viewinv;\n"
      "  ivec4 screen;\n"
      "  ivec4 full_screen;\n"
      "  vec4 params[4];\n"
      "};\n";
  desc.ubo_type_name = "DuPassDebugData";
  desc.ubo_name = "du_pass";
  desc.ubo_slot = 0;
  desc.samplers = is_capture ? samplers : comp_samplers;
  desc.sampler_count = is_capture ? 11 : 5;
  desc.out_image_slot = 0;
  desc.out_image_name = "du_out_color_img";
  desc.local_size_x = 8;
  desc.local_size_y = 8;
  desc.local_size_z = 1;
  desc.compute_source = is_capture ? kPassDebugCaptureGLSL : kPassDebugCompositeGLSL;
  slot = g_host->shader_compile_pygpu_compute(&desc);
  return slot;
}

struct alignas(16) DuPassDebugUBO {
  float winmat[16];
  float wininv[16];
  float viewmat[16];
  float viewinv[16];
  i4 screen;
  i4 full_screen;
  f4 params[4];
};

static void run_pass_debug_capture(const DuSceneHandle *scene,
                                   DuGpuTexture *out_aov_tx,
                                   const DuFrameAuxContext *aux)
{
  if (!out_aov_tx || !aux) return;
  PPSettings s;
  if (!read_pp_settings(scene, aux->use_evaluated, s, false) || !s.use_pd) return;

  std::lock_guard lock(g_cp_mutex);
  ensure_dummies_locked();
  if (!g_dummy_obj_id) {
    g_dummy_obj_id = g_host->tex_create_2d("du_pd_doid", 1, 1, DU_TEX_UINT32_ARRAY, false, nullptr);
  }
  DuGpuShader *sh = ensure_pd_shader_locked(true);
  if (!sh) return;

  const int w = maxi(1, g_host->tex_width(out_aov_tx));
  const int h = maxi(1, g_host->tex_height(out_aov_tx));
  const bool gbuf_live = aux->gbuf_header_tx && aux->gbuf_normal_tx;
  DuPassDebugUBO u{};
  std::memcpy(u.winmat, aux->winmat, sizeof(u.winmat));
  std::memcpy(u.wininv, aux->wininv, sizeof(u.wininv));
  std::memcpy(u.viewmat, aux->viewmat, sizeof(u.viewmat));
  std::memcpy(u.viewinv, aux->viewinv, sizeof(u.viewinv));
  u.screen = {w, h, aux->frame, (gbuf_live ? 1 : 0) | (aux->is_cycles ? 4 : 0)};
  u.full_screen = {w, h, 0, aux->prepass_normal_is_signed ? 1 : 0};
  u.params[0] = {float(s.pd_mode), s.pd_exposure, s.pd_depth_far, s.pd_split};
  u.params[1] = {s.pd_dim_sky ? 1.0f : 0.0f, 1.0f, 0.0f, 0.0f};

  DuGpuUniformBuf *ubo = g_host->ubo_create(sizeof(u), &u, "du_pd_cap_ubo");
  g_host->shader_bind(sh);
  g_host->ubo_bind(ubo, 0);
  g_host->tex_bind_ex(g_dummy_black_2d, DU_SAMPLER_NEAREST, DU_SAMPLER_CLAMP, 0);
  g_host->tex_bind_ex(aux->depth_tx ? aux->depth_tx : g_dummy_black_2d,
                      DU_SAMPLER_NEAREST,
                      DU_SAMPLER_CLAMP,
                      1);
  g_host->tex_bind_ex(aux->prepass_normal_tx ? aux->prepass_normal_tx : g_dummy_black_2d,
                      DU_SAMPLER_NEAREST,
                      DU_SAMPLER_CLAMP,
                      2);
  g_host->tex_bind_ex(gbuf_live ? aux->gbuf_header_tx : g_dummy_hdr_arr,
                      DU_SAMPLER_NEAREST,
                      DU_SAMPLER_CLAMP,
                      3);
  g_host->tex_bind_ex(gbuf_live ? aux->gbuf_normal_tx : g_dummy_nrm_arr,
                      DU_SAMPLER_NEAREST,
                      DU_SAMPLER_CLAMP,
                      4);
  g_host->tex_bind_ex((gbuf_live && aux->gbuf_closure_tx) ? aux->gbuf_closure_tx : g_dummy_nrm_arr,
                      DU_SAMPLER_NEAREST,
                      DU_SAMPLER_CLAMP,
                      5);
  g_host->tex_bind_ex((gbuf_live && aux->opq_header_tx) ? aux->opq_header_tx :
                          (gbuf_live ? aux->gbuf_header_tx : g_dummy_hdr_arr),
                      DU_SAMPLER_NEAREST,
                      DU_SAMPLER_CLAMP,
                      6);
  g_host->tex_bind_ex((gbuf_live && aux->opq_normal_tx) ? aux->opq_normal_tx :
                          (gbuf_live ? aux->gbuf_normal_tx : g_dummy_nrm_arr),
                      DU_SAMPLER_NEAREST,
                      DU_SAMPLER_CLAMP,
                      7);
  g_host->tex_bind_ex(aux->velocity_tx ? aux->velocity_tx : g_dummy_black_2d,
                      DU_SAMPLER_NEAREST,
                      DU_SAMPLER_CLAMP,
                      8);
  g_host->tex_bind_ex(aux->object_id_tx ? aux->object_id_tx : g_dummy_obj_id,
                      DU_SAMPLER_NEAREST,
                      DU_SAMPLER_CLAMP,
                      9);
  g_host->tex_bind_ex(aux->bent_normal_tx ? aux->bent_normal_tx : g_dummy_black_2d,
                      DU_SAMPLER_NEAREST,
                      DU_SAMPLER_CLAMP,
                      10);
  g_host->tex_image_bind(out_aov_tx, 0);
  g_host->memory_barrier(DU_BARRIER_SHADER_IMAGE_ACCESS | DU_BARRIER_TEXTURE_FETCH);
  g_host->compute_dispatch(sh, div_ceil(w, 8), div_ceil(h, 8), 1);
  g_host->memory_barrier(DU_BARRIER_SHADER_IMAGE_ACCESS | DU_BARRIER_TEXTURE_FETCH);
  g_host->tex_image_unbind_all();
  g_host->ubo_free(ubo);
  g_host->shader_unbind();
}

/* Caller must hold g_cp_mutex (strict order: g_cp_mutex -> g_pp_pool.mutex). */
static void run_pass_debug_composite_locked(const PPSettings &s,
                                            DuGpuTexture *src_tx,
                                            DuGpuTexture *dst_tx,
                                            DuGpuTexture *pre_fx_tx,
                                            const DuFrameAuxContext *aux,
                                            int w,
                                            int h)
{
  ensure_dummies_locked();
  DuGpuShader *sh = ensure_pd_shader_locked(false);
  if (!sh) return;

  const bool has_aov = (aux && aux->debug_aov_tx && !(aux->is_cycles && aux->is_image_render) &&
                        g_host->tex_width(aux->debug_aov_tx) == w &&
                        g_host->tex_height(aux->debug_aov_tx) == h);
  DuPassDebugUBO u{};
  if (aux) {
    std::memcpy(u.winmat, aux->winmat, sizeof(u.winmat));
    std::memcpy(u.wininv, aux->wininv, sizeof(u.wininv));
    std::memcpy(u.viewmat, aux->viewmat, sizeof(u.viewmat));
    std::memcpy(u.viewinv, aux->viewinv, sizeof(u.viewinv));
    u.screen = {w, h, aux->frame, aux->is_cycles ? 4 : 0};
    u.full_screen = {w, h, 0, aux->prepass_normal_is_signed ? 1 : 0};
  }
  else {
    u.screen = {w, h, 1, 0};
  }
  u.params[0] = {float(s.pd_mode), s.pd_exposure, s.pd_depth_far, s.pd_split};
  u.params[1] = {s.pd_dim_sky ? 1.0f : 0.0f, has_aov ? 1.0f : 0.0f, 0.0f, 0.0f};

  DuGpuUniformBuf *ubo = g_host->ubo_create(sizeof(u), &u, "du_pd_comp_ubo");
  g_host->shader_bind(sh);
  g_host->ubo_bind(ubo, 0);
  g_host->tex_bind_ex(src_tx, DU_SAMPLER_NEAREST, DU_SAMPLER_CLAMP, 0);
  g_host->tex_bind_ex((aux && aux->depth_tx) ? aux->depth_tx : g_dummy_black_2d,
                      DU_SAMPLER_NEAREST,
                      DU_SAMPLER_CLAMP,
                      1);
  g_host->tex_bind_ex((aux && aux->prepass_normal_tx) ? aux->prepass_normal_tx : g_dummy_black_2d,
                      DU_SAMPLER_NEAREST,
                      DU_SAMPLER_CLAMP,
                      2);
  g_host->tex_bind_ex(has_aov ? aux->debug_aov_tx : g_dummy_black_2d,
                      DU_SAMPLER_NEAREST,
                      DU_SAMPLER_CLAMP,
                      3);
  g_host->tex_bind_ex(pre_fx_tx ? pre_fx_tx : src_tx, DU_SAMPLER_NEAREST, DU_SAMPLER_CLAMP, 4);
  g_host->tex_image_bind(dst_tx, 0);
  g_host->compute_dispatch(sh, div_ceil(w, 8), div_ceil(h, 8), 1);
  g_host->tex_image_unbind_all();
  g_host->ubo_free(ubo);
  g_host->shader_unbind();
}

static void fx_run_custom_passes(int stage,
                                 const DuSceneHandle *scene,
                                 DuGpuTexture *target_tx,
                                 const DuFrameAuxContext *aux)
{
  if (stage == 3) {
    run_pass_debug_capture(scene, target_tx, aux);
    return;
  }
  if (!target_tx || !aux) {
    return;
  }
  const DuIDPropHandle *pp = g_host->get_pp_group(scene, aux->use_evaluated);
  if (!pp) {
    return;
  }
  std::lock_guard lock(g_cp_mutex);
  if (!g_manifests_loaded) {
    load_manifests_locked();
  }
  ensure_dummies_locked();

  const int full_w = maxi(1, aux->width > 0 ? aux->width : g_host->tex_width(target_tx));
  const int full_h = maxi(1, aux->height > 0 ? aux->height : g_host->tex_height(target_tx));
  const bool gbuf_live = (stage != DU_STAGE_POST_FX) && aux->gbuf_header_tx && aux->gbuf_normal_tx;
  DuGpuTexture *gbuf_hdr = gbuf_live ? aux->gbuf_header_tx : g_dummy_hdr_arr;
  DuGpuTexture *gbuf_nrm = gbuf_live ? aux->gbuf_normal_tx : g_dummy_nrm_arr;
  DuGpuTexture *opq_hdr = (gbuf_live && aux->opq_header_tx) ? aux->opq_header_tx : gbuf_hdr;
  DuGpuTexture *opq_nrm = (gbuf_live && aux->opq_normal_tx) ? aux->opq_normal_tx : gbuf_nrm;
  DuGpuTexture *depth_tx = aux->depth_tx ? aux->depth_tx : g_dummy_black_2d;
  DuGpuTexture *pre_nrm = aux->prepass_normal_tx ? aux->prepass_normal_tx : g_dummy_black_2d;
  DuGpuTexture *vel_tx = aux->velocity_tx ? aux->velocity_tx : g_dummy_black_2d;

  float cur_persmat[16] = {};
  mat4_mul_colmajor(aux->winmat, aux->viewmat, cur_persmat);

  for (const auto &m : g_manifests) {
    if (m.stage != stage || (aux->is_cycles && m.eevee_only)) {
      continue;
    }
    if (!g_host->idp_bool(pp, m.toggle_prop.c_str(), false)) {
      continue;
    }

    /* Pack UBO params */
    DuCPDataV2 u{};
    std::memcpy(u.winmat, aux->winmat, sizeof(u.winmat));
    std::memcpy(u.wininv, aux->wininv, sizeof(u.wininv));
    std::memcpy(u.viewmat, aux->viewmat, sizeof(u.viewmat));
    std::memcpy(u.viewinv, aux->viewinv, sizeof(u.viewinv));
    u.camera_pos = {aux->camera_pos[0], aux->camera_pos[1], aux->camera_pos[2], float(aux->frame)};
    for (const auto &pm : m.params) {
      f4 v{};
      switch (pm.type) {
        case DU_CP_INT:
        case DU_CP_ENUM:
          v.x = float(g_host->idp_int(pp, pm.prop_name.c_str(), pm.default_int));
          break;
        case DU_CP_BOOL:
          v.x = g_host->idp_bool(pp, pm.prop_name.c_str(), pm.default_bool) ? 1.0f : 0.0f;
          break;
        case DU_CP_MINMAX:
        case DU_CP_VEC2: {
          float arr[2] = {pm.default_val.x, pm.default_val.y};
          g_host->idp_float_vec(pp, pm.prop_name.c_str(), arr, 2);
          v.x = arr[0];
          v.y = arr[1];
          break;
        }
        case DU_CP_COLOR:
        case DU_CP_VEC3: {
          float arr[3] = {pm.default_val.x, pm.default_val.y, pm.default_val.z};
          g_host->idp_float_vec(pp, pm.prop_name.c_str(), arr, 3);
          v = {arr[0], arr[1], arr[2], 1.0f};
          break;
        }
        case DU_CP_VEC4: {
          float arr[4] = {pm.default_val.x, pm.default_val.y, pm.default_val.z, pm.default_val.w};
          g_host->idp_float_vec(pp, pm.prop_name.c_str(), arr, 4);
          v = {arr[0], arr[1], arr[2], arr[3]};
          break;
        }
        default:
          v.x = g_host->idp_float(pp, pm.prop_name.c_str(), pm.default_val.x);
          break;
      }
      u.params[pm.slot] = v;
    }

    /* Temporal history lookup */
    HistoryEntry *hist = nullptr;
    bool history_valid = false;
    DuGpuTexture *hist_tex = target_tx;
    if (m.needs_history) {
      std::string hkey =
          m.id + "_" + std::to_string(aux->view_key) + (aux->is_image_render ? "_R" : "_V");
      hist = &g_cp_history[hkey];
      if (hist->tex && (hist->w != full_w || hist->h != full_h)) {
        g_host->tex_free(hist->tex);
        hist->tex = nullptr;
        hist->valid = false;
      }
      if (!hist->tex) {
        hist->tex =
            g_host->tex_create_2d("du_cp_hist", full_w, full_h, DU_TEX_RGBA16F, true, nullptr);
        hist->w = full_w;
        hist->h = full_h;
        hist->valid = false;
      }
      if (hist->valid && std::abs(aux->frame - hist->last_frame) <= 1) {
        history_valid = true;
        hist_tex = hist->tex;
        std::memcpy(u.prev_persmat, hist->prev_persmat, sizeof(u.prev_persmat));
      }
      else {
        std::memcpy(u.prev_persmat, cur_persmat, sizeof(u.prev_persmat));
      }
    }
    else {
      std::memcpy(u.prev_persmat, cur_persmat, sizeof(u.prev_persmat));
    }

    /* Custom textures / LUTs (slots 0..3 -> sampler 11..14) */
    DuGpuTexture *custom_tex[4] = {
        g_dummy_gray_2d, g_dummy_gray_2d, g_dummy_gray_2d, g_dummy_gray_2d};
    uint32_t custom_filt[4] = {
        DU_SAMPLER_LINEAR, DU_SAMPLER_LINEAR, DU_SAMPLER_LINEAR, DU_SAMPLER_LINEAR};
    uint32_t custom_wrap[4] = {
        DU_SAMPLER_CLAMP, DU_SAMPLER_CLAMP, DU_SAMPLER_CLAMP, DU_SAMPLER_CLAMP};
    for (const auto &td : m.textures) {
      if (td.slot < 0 || td.slot > 3) continue;
      custom_filt[td.slot] = td.filter;
      custom_wrap[td.slot] = td.wrap;
      if (!td.prop.empty()) {
        /* Borrowed from Image GPU cache — do NOT call tex_free(). */
        DuGpuTexture *img_t = g_host->idp_acquire_image_gpu_tex(pp, td.prop.c_str());
        if (img_t) {
          custom_tex[td.slot] = img_t;
          continue;
        }
      }
      if (!td.file.empty()) {
        DuGpuTexture *dt = get_cp_disk_tex_locked(
            td.file, td.raw_bytes, aux->is_playback || aux->is_image_render);
        if (dt) {
          custom_tex[td.slot] = dt;
        }
      }
    }

    /* Acquire pooled named intermediate buffers (avoiding per-frame alloc/free). */
    std::lock_guard pool_lock(g_pp_pool.mutex);
    std::unordered_map<std::string, DuGpuTexture *> bufs;
    for (const auto &bd : m.buffers) {
      int bw = maxi(1, int(std::round(full_w * bd.scale)));
      int bh = maxi(1, int(std::round(full_h * bd.scale)));
      const std::string pkey = m.id + "::" + bd.name;
      auto &entry = g_pp_pool.cp_buffers[pkey];
      if (!entry.tex || entry.w != bw || entry.h != bh) {
        if (entry.tex) g_host->tex_free(entry.tex);
        entry.tex = g_host->tex_create_2d(bd.name.c_str(), bw, bh, DU_TEX_RGBA16F, true, nullptr);
        entry.w = bw;
        entry.h = bh;
      }
      bufs[bd.name] = entry.tex;
    }

    auto resolve_input = [&](const std::string &name) -> DuGpuTexture * {
      if (name.empty() || name == "SCENE") return target_tx;
      if (name == "HISTORY") return hist_tex;
      auto it = bufs.find(name);
      return (it != bufs.end() && it->second) ? it->second : g_dummy_black_2d;
    };

    if (!g_pp_pool.cp_ubo) {
      g_pp_pool.cp_ubo = g_host->ubo_create(sizeof(u), &u, "du_cp_ubo");
    }
    else {
      g_host->ubo_update(g_pp_pool.cp_ubo, &u);
    }
    DuGpuUniformBuf *ubo = g_pp_pool.cp_ubo;
    g_host->debug_group_begin(m.id.c_str());

    for (size_t pi = 0; pi < m.passes.size(); pi++) {
      const auto &sp = m.passes[pi];
      DuGpuShader *sh = get_cp_shader_locked(
          sp.shader_path, sp.define_name, aux->is_playback || aux->is_image_render);
      if (!sh) continue;

      const bool write_scene = (sp.output.empty() || sp.output == "SCENE");
      DuGpuTexture *out_buf = nullptr;
      DuGpuTexture *tmp_scene_out = nullptr;
      if (write_scene) {
        if (g_pp_pool.cp_w != full_w || g_pp_pool.cp_h != full_h || !g_pp_pool.cp_tmp_out) {
          if (g_pp_pool.cp_tmp_out) {
            g_host->tex_free(g_pp_pool.cp_tmp_out);
            g_pp_pool.cp_tmp_out = nullptr;
          }
          g_pp_pool.cp_tmp_out = g_host->tex_create_2d(
              "du_cp_tmp_out", full_w, full_h, DU_TEX_RGBA16F, true, nullptr);
          g_pp_pool.cp_w = full_w;
          g_pp_pool.cp_h = full_h;
        }
        tmp_scene_out = g_pp_pool.cp_tmp_out;
        out_buf = tmp_scene_out;
      }
      else {
        auto it = bufs.find(sp.output);
        if (it == bufs.end() || !it->second) continue;
        out_buf = it->second;
      }

      const int out_w = maxi(1, g_host->tex_width(out_buf));
      const int out_h = maxi(1, g_host->tex_height(out_buf));
      u.screen = {out_w,
                  out_h,
                  aux->frame,
                  (gbuf_live ? 1 : 0) | (history_valid ? 2 : 0) | (aux->is_cycles ? 4 : 0)};
      u.full_screen = {full_w, full_h, int(pi), aux->prepass_normal_is_signed ? 1 : 0};
      g_host->ubo_update(ubo, &u);

      g_host->shader_bind(sh);
      g_host->ubo_bind(ubo, 0);
      g_host->tex_bind_ex(resolve_input(sp.inputs[0]), DU_SAMPLER_LINEAR, DU_SAMPLER_CLAMP, 0);
      g_host->tex_bind_ex(depth_tx, DU_SAMPLER_NEAREST, DU_SAMPLER_CLAMP, 1);
      g_host->tex_bind_ex(pre_nrm, DU_SAMPLER_NEAREST, DU_SAMPLER_CLAMP, 2);
      g_host->tex_bind_ex(gbuf_hdr, DU_SAMPLER_NEAREST, DU_SAMPLER_CLAMP, 3);
      g_host->tex_bind_ex(gbuf_nrm, DU_SAMPLER_NEAREST, DU_SAMPLER_CLAMP, 4);
      g_host->tex_bind_ex(opq_hdr, DU_SAMPLER_NEAREST, DU_SAMPLER_CLAMP, 5);
      g_host->tex_bind_ex(opq_nrm, DU_SAMPLER_NEAREST, DU_SAMPLER_CLAMP, 6);
      g_host->tex_bind_ex(vel_tx, DU_SAMPLER_NEAREST, DU_SAMPLER_CLAMP, 7);
      g_host->tex_bind_ex(
          sp.inputs[1].empty() ? g_dummy_black_2d : resolve_input(sp.inputs[1]),
          DU_SAMPLER_LINEAR,
          DU_SAMPLER_CLAMP,
          8);
      g_host->tex_bind_ex(
          sp.inputs[2].empty() ? g_dummy_black_2d : resolve_input(sp.inputs[2]),
          DU_SAMPLER_LINEAR,
          DU_SAMPLER_CLAMP,
          9);
      g_host->tex_bind_ex(hist_tex, DU_SAMPLER_LINEAR, DU_SAMPLER_CLAMP, 10);
      for (int s_i = 0; s_i < 4; s_i++) {
        g_host->tex_bind_ex(custom_tex[s_i], custom_filt[s_i], custom_wrap[s_i], 11 + s_i);
      }
      g_host->tex_image_bind(out_buf, 0);
      g_host->memory_barrier(DU_BARRIER_SHADER_IMAGE_ACCESS | DU_BARRIER_TEXTURE_FETCH);
      g_host->compute_dispatch(sh, div_ceil(out_w, 8), div_ceil(out_h, 8), 1);
      g_host->memory_barrier(DU_BARRIER_SHADER_IMAGE_ACCESS | DU_BARRIER_TEXTURE_UPDATE |
                             DU_BARRIER_TEXTURE_FETCH);
      g_host->tex_image_unbind_all();

      if (tmp_scene_out) {
        g_host->tex_copy(target_tx, tmp_scene_out);
        g_host->memory_barrier(DU_BARRIER_TEXTURE_UPDATE | DU_BARRIER_TEXTURE_FETCH |
                               DU_BARRIER_SHADER_IMAGE_ACCESS);
      }
    }

    g_host->debug_group_end();
    g_host->shader_unbind();

    if (hist && hist->tex) {
      g_host->tex_copy(hist->tex, target_tx);
      g_host->memory_barrier(DU_BARRIER_TEXTURE_UPDATE | DU_BARRIER_TEXTURE_FETCH);
      std::memcpy(hist->prev_persmat, cur_persmat, sizeof(hist->prev_persmat));
      hist->last_frame = aux->frame;
      hist->valid = true;
    }
  }
}

static const DuCorePluginExports g_exports = {
    DU_CORE_FX_ABI_VERSION,
    fx_on_unload,
    fx_on_hot_reload,
    fx_is_post_process_enabled,
    fx_apply_post_process,
    fx_query_custom_pass_requirements,
    fx_run_custom_passes,
};

}  // namespace

extern "C" __declspec(dllexport) const DuCorePluginExports *du_core_fx_get_exports(
    const DuCoreHostAPI *host)
{
  g_host = host;
  return &g_exports;
}
