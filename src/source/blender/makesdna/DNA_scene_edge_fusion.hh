/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup DNA
 *
 * Bit-packed accessor helpers for SceneEEVEE Edge Fusion parameters.
 * Packs all Edge Fusion settings into SceneEEVEE's existing padding slots
 * so sizeof(SceneEEVEE) and all DNA struct offsets remain ABI-identical.
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "DNA_scene_types.h"

namespace blender::eevee_ef {

constexpr uint32_t EF_INIT_BIT = (1u << 31u);

inline uint32_t pack_bits(uint32_t val, uint32_t shift, uint32_t mask)
{
  return (val & mask) << shift;
}

inline uint32_t unpack_bits(uint32_t word, uint32_t shift, uint32_t mask)
{
  return (word >> shift) & mask;
}

inline uint32_t set_bits(uint32_t word, uint32_t val, uint32_t shift, uint32_t mask)
{
  return (word & ~(mask << shift)) | ((val & mask) << shift);
}

inline uint32_t default_packed0()
{
  /* intensity=0.85 (850/1000, 10b), world_radius=0.25m (250mm, 12b), max_dist=60m (120*0.5m, 10b) */
  return pack_bits(850u, 0u, 0x3FFu) | pack_bits(250u, 10u, 0xFFFu) | pack_bits(120u, 22u, 0x3FFu);
}

inline uint32_t default_packed1()
{
  /* max_screen_rad=24 (7b), samples=8 (5b), bin_steps=3 (3b), flags=JITTER(1) (4b),
   * debug=0 (3b), shadow_protection=0.85 (850/1000, 10b) */
  return pack_bits(24u, 0u, 0x7Fu) | pack_bits(8u, 7u, 0x1Fu) | pack_bits(3u, 12u, 0x7u) |
         pack_bits(uint32_t(SCE_EEVEE_EDGE_FUSION_JITTER), 15u, 0xFu) | pack_bits(0u, 19u, 0x7u) |
         pack_bits(850u, 22u, 0x3FFu);
}

inline uint32_t default_packed2()
{
  /* noise_intensity=0.35 (350/1000, 10b), noise_scale=2.5 (250*0.01, 11b),
   * contact_crevice=0.0 (0/1000, 10b), init_bit=1 (1b) */
  return pack_bits(350u, 0u, 0x3FFu) | pack_bits(250u, 10u, 0x7FFu) | pack_bits(0u, 21u, 0x3FFu) |
         EF_INIT_BIT;
}

inline uint32_t default_packed3()
{
  /* intra_normal=0.80 (800/1000, 10b), intra_depth=0.12 (120/1000, 10b),
   * compare_split=0.50 (500/1000, 10b) */
  return pack_bits(800u, 0u, 0x3FFu) | pack_bits(120u, 10u, 0x3FFu) | pack_bits(500u, 20u, 0x3FFu);
}

inline bool is_initialized(const SceneEEVEE &e)
{
  return (uint32_t(e.edge_fusion_packed2) & EF_INIT_BIT) != 0u;
}

inline void ensure_initialized(SceneEEVEE &e)
{
  if (!is_initialized(e)) {
    e.edge_fusion_packed0 = int(default_packed0());
    e.edge_fusion_packed1 = int(default_packed1());
    e.edge_fusion_packed2 = int(default_packed2());
    e.edge_fusion_packed3 = int(default_packed3());
  }
}

inline uint32_t get_p0(const SceneEEVEE &e)
{
  return is_initialized(e) ? uint32_t(e.edge_fusion_packed0) : default_packed0();
}
inline uint32_t get_p1(const SceneEEVEE &e)
{
  return is_initialized(e) ? uint32_t(e.edge_fusion_packed1) : default_packed1();
}
inline uint32_t get_p2(const SceneEEVEE &e)
{
  return is_initialized(e) ? uint32_t(e.edge_fusion_packed2) : default_packed2();
}
inline uint32_t get_p3(const SceneEEVEE &e)
{
  return is_initialized(e) ? uint32_t(e.edge_fusion_packed3) : default_packed3();
}

/* Getters */
inline float get_intensity(const SceneEEVEE &e)
{
  return float(unpack_bits(get_p0(e), 0u, 0x3FFu)) * 0.001f;
}
inline float get_world_radius(const SceneEEVEE &e)
{
  return float(unpack_bits(get_p0(e), 10u, 0xFFFu)) * 0.001f;
}
inline float get_max_distance(const SceneEEVEE &e)
{
  return float(unpack_bits(get_p0(e), 22u, 0x3FFu)) * 0.5f;
}
inline int get_max_screen_radius(const SceneEEVEE &e)
{
  return int(unpack_bits(get_p1(e), 0u, 0x7Fu));
}
inline int get_samples(const SceneEEVEE &e)
{
  return int(unpack_bits(get_p1(e), 7u, 0x1Fu));
}
inline int get_binary_steps(const SceneEEVEE &e)
{
  return int(unpack_bits(get_p1(e), 12u, 0x7u));
}
inline int get_flags(const SceneEEVEE &e)
{
  return int(unpack_bits(get_p1(e), 15u, 0xFu));
}
inline int get_debug_mode(const SceneEEVEE &e)
{
  return int(unpack_bits(get_p1(e), 19u, 0x7u));
}
inline float get_shadow_protection(const SceneEEVEE &e)
{
  return float(unpack_bits(get_p1(e), 22u, 0x3FFu)) * 0.001f;
}
inline float get_noise_intensity(const SceneEEVEE &e)
{
  return float(unpack_bits(get_p2(e), 0u, 0x3FFu)) * 0.001f;
}
inline float get_noise_scale(const SceneEEVEE &e)
{
  return float(unpack_bits(get_p2(e), 10u, 0x7FFu)) * 0.01f;
}
inline float get_contact_crevice(const SceneEEVEE &e)
{
  return float(unpack_bits(get_p2(e), 21u, 0x3FFu)) * 0.001f;
}
inline float get_intra_normal_threshold(const SceneEEVEE &e)
{
  return float(unpack_bits(get_p3(e), 0u, 0x3FFu)) * 0.001f;
}
inline float get_intra_depth_threshold(const SceneEEVEE &e)
{
  return float(unpack_bits(get_p3(e), 10u, 0x3FFu)) * 0.001f;
}
inline float get_compare_split(const SceneEEVEE &e)
{
  return float(unpack_bits(get_p3(e), 20u, 0x3FFu)) * 0.001f;
}

/* Setters */
inline void set_intensity(SceneEEVEE &e, float v)
{
  ensure_initialized(e);
  uint32_t q = uint32_t(std::lround(std::clamp(v, 0.0f, 1.0f) * 1000.0f));
  e.edge_fusion_packed0 = int(set_bits(uint32_t(e.edge_fusion_packed0), q, 0u, 0x3FFu));
}
inline void set_world_radius(SceneEEVEE &e, float v)
{
  ensure_initialized(e);
  uint32_t q = uint32_t(std::lround(std::clamp(v, 0.005f, 3.0f) * 1000.0f));
  e.edge_fusion_packed0 = int(set_bits(uint32_t(e.edge_fusion_packed0), q, 10u, 0xFFFu));
}
inline void set_max_distance(SceneEEVEE &e, float v)
{
  ensure_initialized(e);
  uint32_t q = uint32_t(std::lround(std::clamp(v, 1.0f, 500.0f) * 2.0f));
  e.edge_fusion_packed0 = int(set_bits(uint32_t(e.edge_fusion_packed0), q, 22u, 0x3FFu));
}
inline void set_max_screen_radius(SceneEEVEE &e, int v)
{
  ensure_initialized(e);
  uint32_t q = uint32_t(std::clamp(v, 2, 64));
  e.edge_fusion_packed1 = int(set_bits(uint32_t(e.edge_fusion_packed1), q, 0u, 0x7Fu));
}
inline void set_samples(SceneEEVEE &e, int v)
{
  ensure_initialized(e);
  uint32_t q = uint32_t(std::clamp(v, 4, 24));
  e.edge_fusion_packed1 = int(set_bits(uint32_t(e.edge_fusion_packed1), q, 7u, 0x1Fu));
}
inline void set_binary_steps(SceneEEVEE &e, int v)
{
  ensure_initialized(e);
  uint32_t q = uint32_t(std::clamp(v, 0, 5));
  e.edge_fusion_packed1 = int(set_bits(uint32_t(e.edge_fusion_packed1), q, 12u, 0x7u));
}
inline void set_flag_bit(SceneEEVEE &e, int bit, bool on)
{
  ensure_initialized(e);
  uint32_t flags = unpack_bits(uint32_t(e.edge_fusion_packed1), 15u, 0xFu);
  if (on) {
    flags |= uint32_t(bit);
  }
  else {
    flags &= ~uint32_t(bit);
  }
  e.edge_fusion_packed1 = int(set_bits(uint32_t(e.edge_fusion_packed1), flags, 15u, 0xFu));
}
inline void set_debug_mode(SceneEEVEE &e, int v)
{
  ensure_initialized(e);
  uint32_t q = uint32_t(std::clamp(v, 0, 5));
  e.edge_fusion_packed1 = int(set_bits(uint32_t(e.edge_fusion_packed1), q, 19u, 0x7u));
}
inline void set_shadow_protection(SceneEEVEE &e, float v)
{
  ensure_initialized(e);
  uint32_t q = uint32_t(std::lround(std::clamp(v, 0.0f, 1.0f) * 1000.0f));
  e.edge_fusion_packed1 = int(set_bits(uint32_t(e.edge_fusion_packed1), q, 22u, 0x3FFu));
}
inline void set_noise_intensity(SceneEEVEE &e, float v)
{
  ensure_initialized(e);
  uint32_t q = uint32_t(std::lround(std::clamp(v, 0.0f, 1.0f) * 1000.0f));
  e.edge_fusion_packed2 = int(set_bits(uint32_t(e.edge_fusion_packed2), q, 0u, 0x3FFu) |
                              EF_INIT_BIT);
}
inline void set_noise_scale(SceneEEVEE &e, float v)
{
  ensure_initialized(e);
  uint32_t q = uint32_t(std::lround(std::clamp(v, 0.1f, 20.0f) * 100.0f));
  e.edge_fusion_packed2 = int(set_bits(uint32_t(e.edge_fusion_packed2), q, 10u, 0x7FFu) |
                              EF_INIT_BIT);
}
inline void set_contact_crevice(SceneEEVEE &e, float v)
{
  ensure_initialized(e);
  uint32_t q = uint32_t(std::lround(std::clamp(v, 0.0f, 1.0f) * 1000.0f));
  e.edge_fusion_packed2 = int(set_bits(uint32_t(e.edge_fusion_packed2), q, 21u, 0x3FFu) |
                              EF_INIT_BIT);
}
inline void set_intra_normal_threshold(SceneEEVEE &e, float v)
{
  ensure_initialized(e);
  uint32_t q = uint32_t(std::lround(std::clamp(v, 0.0f, 0.99f) * 1000.0f));
  e.edge_fusion_packed3 = int(set_bits(uint32_t(e.edge_fusion_packed3), q, 0u, 0x3FFu));
}
inline void set_intra_depth_threshold(SceneEEVEE &e, float v)
{
  ensure_initialized(e);
  uint32_t q = uint32_t(std::lround(std::clamp(v, 0.01f, 1.0f) * 1000.0f));
  e.edge_fusion_packed3 = int(set_bits(uint32_t(e.edge_fusion_packed3), q, 10u, 0x3FFu));
}
inline void set_compare_split(SceneEEVEE &e, float v)
{
  ensure_initialized(e);
  uint32_t q = uint32_t(std::lround(std::clamp(v, 0.0f, 1.0f) * 1000.0f));
  e.edge_fusion_packed3 = int(set_bits(uint32_t(e.edge_fusion_packed3), q, 20u, 0x3FFu));
}

}  // namespace blender::eevee_ef
