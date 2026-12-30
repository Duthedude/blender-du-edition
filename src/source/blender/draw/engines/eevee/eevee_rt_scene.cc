/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Shared Vulkan VK_KHR_ray_query Top-Level Acceleration Structure (TLAS), persistent cross-frame
 * hit-shading geometry/UV/tangent cache, recursive bindless material texture extractor, and shared
 * ping-pong linear depth history for EEVEE Hardware Ray Tracing.
 */

#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>

#include "BKE_attribute.hh"
#include "BKE_decal_projector.hh"
#include "BKE_idprop.hh"
#include "BKE_image.hh"
#include "BKE_image_gpu.hh"
#include "BKE_material.hh"
#include "BKE_mesh.hh"
#include "BKE_mesh_wrapper.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "BKE_object.hh"
#include "BKE_subdiv_modifier.hh"
#include "BKE_virtual_geometry.hh"

#include "IMB_imbuf_types.hh"

#include "BLI_bounds.hh"
#include "BLI_math_half.hh"
#include "BLI_math_matrix.hh"
#include "BLI_math_vector.hh"
#include "BLI_task.hh"

#include "DEG_depsgraph_query.hh"

#include "DNA_color_types.h"
#include "DNA_image_types.h"
#include "DNA_material_types.h"
#include "DNA_mesh_types.h"
#include "DNA_node_types.h"
#include "DNA_scene_types.h"
#include "DNA_texture_types.h"

#include "GPU_capabilities.hh"
#include "GPU_debug.hh"
#include "GPU_index_buffer.hh"
#include "GPU_ray_tracing.hh"
#include "GPU_state.hh"
#include "GPU_texture.hh"
#include "GPU_vertex_format.hh"

#include "draw_cache.hh"

#include "DRW_post_process.hh"
#include "eevee_instance.hh"
#include "eevee_rt_scene.hh"

namespace blender::eevee {

namespace {

constexpr uint32_t RT_MAX_TRIANGLES = 8000000u;

static const IDProperty *rt_get_pp_group(const Instance &inst)
{
  return DRW_post_process_get_effective_group(inst.scene, inst.is_image_render || inst.is_playback);
}

static bool rt_pp_bool(const IDProperty *pp, const char *name, bool fallback)
{
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, name);
  if (!p) {
    return fallback;
  }
  if (p->type == IDP_BOOLEAN) {
    return IDP_bool_get(p) != 0;
  }
  if (p->type == IDP_INT) {
    return IDP_int_get(p) != 0;
  }
  return fallback;
}

static float rt_pp_float(const IDProperty *pp, const char *name, float fallback)
{
  const IDProperty *p = IDP_GetPropertyFromGroup_null(pp, name);
  if (!p) {
    return fallback;
  }
  if (p->type == IDP_FLOAT) {
    return IDP_float_get(p);
  }
  if (p->type == IDP_DOUBLE) {
    return float(IDP_double_get(p));
  }
  return fallback;
}

static float3 safe_norm(const float3 &v, const float3 &fallback = float3(0, 0, 1))
{
  const float len_sq = math::length_squared(v);
  return (len_sq > 1e-16f) ? (v * (1.0f / std::sqrt(len_sq))) : fallback;
}

/* Pack unit vector into octahedral 2x snorm16 packed in a single uint32. */
static uint32_t pack_oct_snorm16(const float3 &n_in)
{
  const float3 n = safe_norm(n_in);
  const float l1 = std::abs(n.x) + std::abs(n.y) + std::abs(n.z);
  float ox = n.x / math::max(l1, 1e-6f);
  float oy = n.y / math::max(l1, 1e-6f);
  if (n.z < 0.0f) {
    const float tx = (1.0f - std::abs(oy)) * (ox >= 0.0f ? 1.0f : -1.0f);
    const float ty = (1.0f - std::abs(ox)) * (oy >= 0.0f ? 1.0f : -1.0f);
    ox = tx;
    oy = ty;
  }
  const int16_t ix = int16_t(math::clamp(std::lround(ox * 32767.0f), -32767L, 32767L));
  const int16_t iy = int16_t(math::clamp(std::lround(oy * 32767.0f), -32767L, 32767L));
  return uint32_t(uint16_t(ix)) | (uint32_t(uint16_t(iy)) << 16u);
}

static uint32_t pack_half2(const float2 &v)
{
  return uint32_t(math::float_to_half(v.x)) | (uint32_t(math::float_to_half(v.y)) << 16u);
}

static float uint_as_float(uint32_t u)
{
  float f;
  std::memcpy(&f, &u, sizeof(f));
  return f;
}

static float2 apply_uv_mapping_cpu(float2 uv, float4 xform, float2 rot_cs, int map_type)
{
  if (map_type == 1) {
    float2 d = uv - float2(xform.z, xform.w);
    float2 r = float2(d.x * rot_cs.x + d.y * rot_cs.y, -d.x * rot_cs.y + d.y * rot_cs.x);
    float2 s_abs = float2(math::max(std::abs(xform.x), 1e-4f),
                          math::max(std::abs(xform.y), 1e-4f));
    float2 s_sgn = float2(xform.x >= 0.0f ? 1.0f : -1.0f, xform.y >= 0.0f ? 1.0f : -1.0f);
    return (r / s_abs) * s_sgn;
  }
  float2 s = float2(uv.x * xform.x, uv.y * xform.y);
  float2 r = float2(s.x * rot_cs.x - s.y * rot_cs.y, s.x * rot_cs.y + s.y * rot_cs.x);
  return (map_type == 2) ? r : (r + float2(xform.z, xform.w));
}

static float srgb_byte_to_lin_fast(uint8_t v)
{
  const float f = float(v) * (1.0f / 255.0f);
  return (f <= 0.04045f) ? (f * (1.0f / 12.92f)) : (f * f);
}

static uint64_t hash_bytes(uint64_t h, const void *ptr, size_t n)
{
  const uint8_t *p = static_cast<const uint8_t *>(ptr);
  for (size_t i = 0; i < n; i++) {
    h ^= uint64_t(p[i]);
    h *= 1099511628211ULL;
  }
  return h;
}

static uint64_t compute_rt_settings_hash(const IDProperty *pp)
{
  if (pp == nullptr || pp->type != IDP_GROUP) {
    return 0ULL;
  }
  uint64_t h = 1469598103934665603ULL;
  for (const IDProperty &p_ref : pp->data.group) {
    const IDProperty *p = &p_ref;
    const StringRef name(p->name);
    if (!name.startswith("use_rt") && !name.startswith("rt_") && !name.startswith("rtao_") &&
        !name.startswith("rts_") && !name.startswith("rtdi_") && !name.startswith("rtr_") &&
        !name.startswith("rtgi_") && !name.startswith("use_dlss_rr") &&
        !name.startswith("dlss_rr_"))
    {
      continue;
    }
    h = hash_bytes(h, name.data(), name.size());
    h = hash_bytes(h, &p->type, sizeof(p->type));
    switch (p->type) {
      case IDP_BOOLEAN: {
        const int v = IDP_bool_get(p);
        h = hash_bytes(h, &v, sizeof(v));
        break;
      }
      case IDP_INT: {
        const int v = IDP_int_get(p);
        h = hash_bytes(h, &v, sizeof(v));
        break;
      }
      case IDP_FLOAT: {
        const float v = IDP_float_get(p);
        h = hash_bytes(h, &v, sizeof(v));
        break;
      }
      case IDP_DOUBLE: {
        const double v = IDP_double_get(p);
        h = hash_bytes(h, &v, sizeof(v));
        break;
      }
      case IDP_STRING: {
        const char *s = IDP_string_get(p);
        if (s != nullptr) {
          h = hash_bytes(h, s, std::strlen(s));
        }
        break;
      }
      default:
        break;
    }
  }
  return h;
}

static uint64_t compute_mesh_fingerprint(const Mesh &mesh, const StringRef uv_name)
{
  uint64_t h = 1469598103934665603ULL;
  const Span<float3> pos = mesh.vert_positions();
  if (!pos.is_empty()) {
    const int64_t n = pos.size();
    const int64_t step = math::max(n / 16, int64_t(1));
    for (int64_t i = 0; i < n; i += step) {
      h = hash_bytes(h, &pos[i], sizeof(float3));
    }
    h = hash_bytes(h, &pos.last(), sizeof(float3));
  }
  if (!uv_name.is_empty()) {
    h = hash_bytes(h, uv_name.data(), uv_name.size());
  }
  return h;
}

static bool read_socket_rgba(const bNode *node, const UString name, float4 &r_col)
{
  const bNodeSocket *sock = bke::node_find_socket(*const_cast<bNode *>(node), SOCK_IN, name);
  if (!sock || sock->type != SOCK_RGBA || !sock->default_value) {
    return false;
  }
  const float *v = static_cast<const bNodeSocketValueRGBA *>(sock->default_value)->value;
  r_col = float4(v[0], v[1], v[2], v[3]);
  return true;
}

static bool read_socket_float(const bNode *node, const UString name, float &r_val)
{
  const bNodeSocket *sock = bke::node_find_socket(*const_cast<bNode *>(node), SOCK_IN, name);
  if (!sock || sock->type != SOCK_FLOAT || !sock->default_value) {
    return false;
  }
  r_val = static_cast<const bNodeSocketValueFloat *>(sock->default_value)->value;
  return true;
}

static bool eval_socket_float(const bNodeSocket *sock,
                              int depth,
                              const bNode *outer_group,
                              float &r_val,
                              bool tex_as_one = false)
{
  if (!sock || depth > 8) {
    return false;
  }
  if (!sock->link || !sock->link->fromnode) {
    if (sock->type == SOCK_FLOAT && sock->default_value) {
      r_val = static_cast<const bNodeSocketValueFloat *>(sock->default_value)->value;
      return true;
    }
    if (sock->type == SOCK_INT && sock->default_value) {
      r_val = float(static_cast<const bNodeSocketValueInt *>(sock->default_value)->value);
      return true;
    }
    return false;
  }
  const bNode *from = sock->link->fromnode;
  const bNodeSocket *from_sock = sock->link->fromsock;

  if (from->is_reroute() || (from->flag & NODE_MUTED)) {
    for (const bNodeSocket *in_s : from->input_sockets()) {
      if (in_s->link && eval_socket_float(in_s, depth + 1, outer_group, r_val, tex_as_one)) {
        return true;
      }
    }
    if (!from->input_sockets().is_empty()) {
      return eval_socket_float(from->input_sockets()[0], depth + 1, outer_group, r_val, tex_as_one);
    }
    return false;
  }

  if (from->is_group_input() && outer_group != nullptr && from_sock != nullptr) {
    const bNodeSocket *ext = bke::node_find_socket(
        *const_cast<bNode *>(outer_group), SOCK_IN, from_sock->identifier_ustr());
    if (ext) {
      return eval_socket_float(ext, depth + 1, nullptr, r_val, tex_as_one);
    }
    return false;
  }

  if (tex_as_one) {
    if (ELEM(from->type_legacy,
             SH_NODE_TEX_IMAGE,
             SH_NODE_TEX_NOISE,
             SH_NODE_TEX_VORONOI,
             SH_NODE_TEX_GRADIENT,
             SH_NODE_TEX_WAVE,
             SH_NODE_TEX_CHECKER,
             SH_NODE_TEX_BRICK,
             SH_NODE_TEX_MAGIC,
             SH_NODE_ATTRIBUTE))
    {
      r_val = 1.0f;
      return true;
    }
    if (ELEM(from->type_legacy,
             SH_NODE_RGBTOBW,
             SH_NODE_SEPARATE_COLOR,
             SH_NODE_SEPRGB_LEGACY,
             SH_NODE_INVERT,
             SH_NODE_GAMMA,
             SH_NODE_BRIGHTCONTRAST,
             SH_NODE_HUE_SAT,
             SH_NODE_CURVE_RGB,
             SH_NODE_VALTORGB))
    {
      const bNodeSocket *in_s = bke::node_find_socket(
          *const_cast<bNode *>(from), SOCK_IN, "Color"_ustr);
      if (!in_s) {
        in_s = bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "Fac"_ustr);
      }
      if (!in_s) {
        in_s = bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "Image"_ustr);
      }
      if (in_s && in_s->link && eval_socket_float(in_s, depth + 1, outer_group, r_val, true)) {
        return true;
      }
      r_val = 1.0f;
      return true;
    }
  }

  if (from->type_legacy == SH_NODE_VALUE) {
    if (!from->output_sockets().is_empty() && from->output_sockets()[0]->default_value) {
      r_val = static_cast<const bNodeSocketValueFloat *>(from->output_sockets()[0]->default_value)
                  ->value;
      return true;
    }
    return false;
  }

  if (from->type_legacy == SH_NODE_CLAMP) {
    float val = 0.0f;
    float cmin = 0.0f;
    float cmax = 1.0f;
    eval_socket_float(
        bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "Value"_ustr),
        depth + 1,
        outer_group,
        val,
        tex_as_one);
    eval_socket_float(
        bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "Min"_ustr),
        depth + 1,
        outer_group,
        cmin,
        tex_as_one);
    eval_socket_float(
        bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "Max"_ustr),
        depth + 1,
        outer_group,
        cmax,
        tex_as_one);
    const float lo = math::min(cmin, cmax);
    const float hi = math::max(cmin, cmax);
    r_val = math::clamp(val, lo, hi);
    return true;
  }

  if (from->type_legacy == SH_NODE_MATH) {
    const auto inputs = from->input_sockets();
    float a = 0.0f;
    float b = 0.0f;
    float c = 0.0f;
    if (inputs.size() >= 1) {
      eval_socket_float(inputs[0], depth + 1, outer_group, a, tex_as_one);
    }
    if (inputs.size() >= 2) {
      eval_socket_float(inputs[1], depth + 1, outer_group, b, tex_as_one);
    }
    if (inputs.size() >= 3) {
      eval_socket_float(inputs[2], depth + 1, outer_group, c, tex_as_one);
    }
    const int op = int(from->custom1);
    float res = a;
    switch (op) {
      case NODE_MATH_ADD:
        res = a + b;
        break;
      case NODE_MATH_SUBTRACT:
        res = a - b;
        break;
      case NODE_MATH_MULTIPLY:
        res = a * b;
        break;
      case NODE_MATH_DIVIDE:
        res = (std::abs(b) > 1e-8f) ? (a / b) : 0.0f;
        break;
      case NODE_MATH_POWER:
        res = std::pow(math::max(a, 0.0f), b);
        break;
      case NODE_MATH_MINIMUM:
        res = math::min(a, b);
        break;
      case NODE_MATH_MAXIMUM:
        res = math::max(a, b);
        break;
      case NODE_MATH_MULTIPLY_ADD:
        res = a * b + c;
        break;
      default:
        return false;
    }
    if (from->custom2 & SHD_MATH_CLAMP) {
      res = math::clamp(res, 0.0f, 1.0f);
    }
    r_val = res;
    return true;
  }

  if (from->type_legacy == SH_NODE_MAP_RANGE) {
    float val = 0.0f;
    float fmin = 0.0f;
    float fmax = 1.0f;
    float tmin = 0.0f;
    float tmax = 1.0f;
    eval_socket_float(
        bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "Value"_ustr),
        depth + 1,
        outer_group,
        val,
        tex_as_one);
    eval_socket_float(
        bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "From Min"_ustr),
        depth + 1,
        outer_group,
        fmin);
    eval_socket_float(
        bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "From Max"_ustr),
        depth + 1,
        outer_group,
        fmax);
    eval_socket_float(
        bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "To Min"_ustr),
        depth + 1,
        outer_group,
        tmin);
    eval_socket_float(
        bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "To Max"_ustr),
        depth + 1,
        outer_group,
        tmax);
    const float denom = fmax - fmin;
    float t = (std::abs(denom) > 1e-8f) ? ((val - fmin) / denom) : 0.0f;
    if (from->storage != nullptr &&
        static_cast<const NodeMapRange *>(from->storage)->clamp != 0)
    {
      t = math::clamp(t, 0.0f, 1.0f);
    }
    r_val = tmin + t * (tmax - tmin);
    return true;
  }

  if (from->type_legacy == SH_NODE_MIX && from->storage != nullptr) {
    const auto *mix_data = static_cast<const NodeShaderMix *>(from->storage);
    if (mix_data->data_type == SOCK_FLOAT) {
      float fac = 0.5f;
      float fa = 0.0f;
      float fb = 0.0f;
      eval_socket_float(
          bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "Factor_Float"_ustr),
          depth + 1,
          outer_group,
          fac,
          tex_as_one);
      if (mix_data->clamp_factor) {
        fac = math::clamp(fac, 0.0f, 1.0f);
      }
      eval_socket_float(
          bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "A_Float"_ustr),
          depth + 1,
          outer_group,
          fa,
          tex_as_one);
      eval_socket_float(
          bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "B_Float"_ustr),
          depth + 1,
          outer_group,
          fb,
          tex_as_one);
      r_val = math::interpolate(fa, fb, fac);
      return true;
    }
  }

  return false;
}

static float eval_tex_alpha_scale(const bNodeSocket *sock, int depth, const bNode *outer_group)
{
  if (!sock || !sock->link || !sock->link->fromnode || depth > 8) {
    return 1.0f;
  }
  const bNode *from = sock->link->fromnode;
  const bNodeSocket *from_sock = sock->link->fromsock;

  if (from->is_reroute() || (from->flag & NODE_MUTED)) {
    for (const bNodeSocket *in_s : from->input_sockets()) {
      if (in_s->link) {
        return eval_tex_alpha_scale(in_s, depth + 1, outer_group);
      }
    }
    return 1.0f;
  }

  if (from->is_group_input() && outer_group != nullptr && from_sock != nullptr) {
    const bNodeSocket *ext = bke::node_find_socket(
        *const_cast<bNode *>(outer_group), SOCK_IN, from_sock->identifier_ustr());
    return ext ? eval_tex_alpha_scale(ext, depth + 1, nullptr) : 1.0f;
  }

  if (from->type_legacy == SH_NODE_CLAMP) {
    const bNodeSocket *val_s = bke::node_find_socket(
        *const_cast<bNode *>(from), SOCK_IN, "Value"_ustr);
    float cmax = 1.0f;
    eval_socket_float(bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "Max"_ustr),
                      depth + 1,
                      outer_group,
                      cmax);
    return math::clamp(eval_tex_alpha_scale(val_s, depth + 1, outer_group), 0.0f, math::max(cmax, 0.0f));
  }

  if (from->type_legacy == SH_NODE_MATH && int(from->custom1) == NODE_MATH_MULTIPLY) {
    const auto inputs = from->input_sockets();
    if (inputs.size() >= 2) {
      float scale = 1.0f;
      if (inputs[0]->link && !inputs[1]->link) {
        eval_socket_float(inputs[1], depth + 1, outer_group, scale);
        return math::clamp(eval_tex_alpha_scale(inputs[0], depth + 1, outer_group) * scale, 0.0f, 1.0f);
      }
      if (inputs[1]->link && !inputs[0]->link) {
        eval_socket_float(inputs[0], depth + 1, outer_group, scale);
        return math::clamp(eval_tex_alpha_scale(inputs[1], depth + 1, outer_group) * scale, 0.0f, 1.0f);
      }
    }
    return 1.0f;
  }

  if (from->type_legacy == SH_NODE_MAP_RANGE) {
    float tmin = 0.0f;
    float tmax = 1.0f;
    eval_socket_float(bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "To Min"_ustr),
                      depth + 1,
                      outer_group,
                      tmin);
    eval_socket_float(bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "To Max"_ustr),
                      depth + 1,
                      outer_group,
                      tmax);
    if (std::abs(tmin) <= 1e-4f && tmax >= 0.0f && tmax <= 1.0f) {
      const bNodeSocket *val_s = bke::node_find_socket(
          *const_cast<bNode *>(from), SOCK_IN, "Value"_ustr);
      return math::clamp(eval_tex_alpha_scale(val_s, depth + 1, outer_group) * tmax, 0.0f, 1.0f);
    }
    return 1.0f;
  }

  return 1.0f;
}

static bool eval_socket_rgba(const bNodeSocket *sock,
                             int depth,
                             const bNode *outer_group,
                             float4 &r_col)
{
  if (!sock || depth > 8) {
    return false;
  }
  if (!sock->link || !sock->link->fromnode) {
    if (sock->type == SOCK_RGBA && sock->default_value) {
      const float *v = static_cast<const bNodeSocketValueRGBA *>(sock->default_value)->value;
      r_col = float4(v[0], v[1], v[2], v[3]);
      return true;
    }
    return false;
  }
  const bNode *from = sock->link->fromnode;
  const bNodeSocket *from_sock = sock->link->fromsock;

  if (from->is_reroute() || (from->flag & NODE_MUTED)) {
    for (const bNodeSocket *in_s : from->input_sockets()) {
      if (in_s->link && eval_socket_rgba(in_s, depth + 1, outer_group, r_col)) {
        return true;
      }
    }
    if (!from->input_sockets().is_empty()) {
      return eval_socket_rgba(from->input_sockets()[0], depth + 1, outer_group, r_col);
    }
    return false;
  }

  if (from->is_group_input() && outer_group != nullptr && from_sock != nullptr) {
    const bNodeSocket *ext = bke::node_find_socket(
        *const_cast<bNode *>(outer_group), SOCK_IN, from_sock->identifier_ustr());
    if (ext) {
      return eval_socket_rgba(ext, depth + 1, nullptr, r_col);
    }
    return false;
  }

  if (from->type_legacy == SH_NODE_RGB) {
    if (!from->output_sockets().is_empty() && from->output_sockets()[0]->default_value) {
      const float *v = static_cast<const bNodeSocketValueRGBA *>(
                           from->output_sockets()[0]->default_value)
                           ->value;
      r_col = float4(v[0], v[1], v[2], v[3]);
      return true;
    }
    return false;
  }

  if (from->type_legacy == SH_NODE_MIX && from->storage != nullptr) {
    const auto *mix_data = static_cast<const NodeShaderMix *>(from->storage);
    if (mix_data->data_type == SOCK_RGBA) {
      float fac = 0.5f;
      eval_socket_float(
          bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "Factor_Float"_ustr),
          depth + 1,
          outer_group,
          fac);
      if (mix_data->clamp_factor) {
        fac = math::clamp(fac, 0.0f, 1.0f);
      }
      float4 col_a(0.0f);
      float4 col_b(0.0f);
      eval_socket_rgba(bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "A_Color"_ustr),
                       depth + 1,
                       outer_group,
                       col_a);
      eval_socket_rgba(bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "B_Color"_ustr),
                       depth + 1,
                       outer_group,
                       col_b);
      if (mix_data->blend_type == MA_RAMP_MULT) {
        r_col = math::interpolate(col_a, col_a * col_b, fac);
      }
      else if (mix_data->blend_type == MA_RAMP_ADD) {
        r_col = col_a + col_b * fac;
      }
      else {
        r_col = math::interpolate(col_a, col_b, fac);
      }
      return true;
    }
  }

  return false;
}

static bool read_socket_vec3(const bNode *node, const UString name, float3 &r_vec)
{
  const bNodeSocket *sock = bke::node_find_socket(*const_cast<bNode *>(node), SOCK_IN, name);
  if (!sock || sock->type != SOCK_VECTOR || !sock->default_value) {
    return false;
  }
  const float *v = static_cast<const bNodeSocketValueVector *>(sock->default_value)->value;
  r_vec = float3(v[0], v[1], v[2]);
  return true;
}

struct UpstreamTexInfo {
  blender::Image *image = nullptr;
  bool repeat = true;
  bool invert = false;
  int channel = -1; /* -1 = default RGB/R, 0 = R, 1 = G, 2 = B, 3 = A */
  float2 uv_scale = float2(1.0f, 1.0f);
  float2 uv_offset = float2(0.0f, 0.0f);
  float uv_rot_z = 0.0f;
  int mapping_type = 0; /* 0 = POINT, 1 = TEXTURE, 2 = VECTOR */
  float normal_strength = 1.0f;
  bool normal_is_dx = false;
  float alpha_cutoff = 0.5f;
  bool has_alpha_cutoff = false;
  bool is_triplanar = false;
  int tri_space = 0;
  int tri_proj = 0;
  int tri_normal_blend = 0;
  bool tri_anti_tile = false;
  float3 tri_tiling = float3(1.0f, 1.0f, 1.0f);
  float3 tri_offset = float3(0.0f, 0.0f, 0.0f);
  float3 tri_rotation = float3(0.0f, 0.0f, 0.0f);
  float tri_blend = 4.0f;
  float tri_height_mul = 1.0f;
  float tri_height_contrast = 0.0f;
  float tri_anti_scale = 1.0f;
  float tri_anti_jitter = 1.0f;
  blender::Image *tri_height_image = nullptr;
};

static void read_mapping_transform(const bNode *tex_node, UpstreamTexInfo &r_info)
{
  const bNodeSocket *vec_in = bke::node_find_socket(
      *const_cast<bNode *>(tex_node), SOCK_IN, "Vector"_ustr);
  for (int step = 0; step < 4 && vec_in && vec_in->link && vec_in->link->fromnode; step++) {
    const bNode *from = vec_in->link->fromnode;
    if (from->is_reroute() || (from->flag & NODE_MUTED)) {
      vec_in = bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "Input"_ustr);
      if (!vec_in && !from->input_sockets().is_empty()) {
        vec_in = from->input_sockets()[0];
      }
      continue;
    }
    if (from->type_legacy == SH_NODE_MAPPING) {
      float3 loc(0.0f);
      float3 rot(0.0f);
      float3 scale(1.0f);
      read_socket_vec3(from, "Location"_ustr, loc);
      read_socket_vec3(from, "Rotation"_ustr, rot);
      read_socket_vec3(from, "Scale"_ustr, scale);
      r_info.uv_scale = float2(scale.x, scale.y);
      r_info.uv_offset = float2(loc.x, loc.y);
      r_info.uv_rot_z = rot.z;
      const int vtype = int(from->custom1);
      if (vtype == NODE_MAPPING_TYPE_TEXTURE) {
        r_info.mapping_type = 1;
      }
      else if (vtype == NODE_MAPPING_TYPE_VECTOR || vtype == NODE_MAPPING_TYPE_NORMAL) {
        r_info.mapping_type = 2;
        r_info.uv_offset = float2(0.0f, 0.0f);
      }
      else {
        r_info.mapping_type = 0;
      }
    }
    else if (from->type_legacy == SH_NODE_TRIPLANAR && from->storage != nullptr) {
      const auto *tri = static_cast<const NodeShaderTriplanar *>(from->storage);
      r_info.is_triplanar = true;
      r_info.tri_space = int(tri->space);
      r_info.tri_proj = int(tri->projection);
      r_info.tri_normal_blend = int(tri->normal_blend);
      r_info.tri_anti_tile = (tri->anti_tile != 0);
      r_info.tri_height_image = reinterpret_cast<blender::Image *>(from->id);
      read_socket_vec3(from, "Tiling"_ustr, r_info.tri_tiling);
      read_socket_vec3(from, "Offset"_ustr, r_info.tri_offset);
      read_socket_vec3(from, "Rotation"_ustr, r_info.tri_rotation);
      read_socket_float(from, "Blend"_ustr, r_info.tri_blend);
      read_socket_float(from, "Height"_ustr, r_info.tri_height_mul);
      read_socket_float(from, "Height Contrast"_ustr, r_info.tri_height_contrast);
      read_socket_float(from, "Anti-Tiling Scale"_ustr, r_info.tri_anti_scale);
      read_socket_float(from, "Anti-Tiling Jitter"_ustr, r_info.tri_anti_jitter);
      r_info.uv_scale = float2(r_info.tri_tiling.x, r_info.tri_tiling.y);
      r_info.uv_offset = float2(r_info.tri_offset.x, r_info.tri_offset.y);
    }
    break;
  }
}

static bool find_upstream_image_texture(const bNodeSocket *sock, int depth, UpstreamTexInfo &r_info)
{
  if (!sock || !sock->link || !sock->link->fromnode || depth > 8) {
    return false;
  }
  const bNode *from = sock->link->fromnode;
  const bNodeSocket *from_sock = sock->link->fromsock;

  if (from->is_reroute() || (from->flag & NODE_MUTED)) {
    for (const bNodeSocket *in_s : from->input_sockets()) {
      if (in_s->link && find_upstream_image_texture(in_s, depth + 1, r_info)) {
        return true;
      }
    }
    return false;
  }

  if (from->type_legacy == SH_NODE_TEX_IMAGE) {
    blender::Image *ima = reinterpret_cast<blender::Image *>(from->id);
    if (!ima) {
      return false;
    }
    const NodeTexImage *storage = static_cast<const NodeTexImage *>(from->storage);
    r_info.image = ima;
    r_info.repeat = (storage == nullptr || storage->extension == SHD_IMAGE_EXTENSION_REPEAT);
    if (from_sock && STREQ(from_sock->identifier, "Alpha")) {
      r_info.channel = 3;
    }
    read_mapping_transform(from, r_info);
    return true;
  }

  if (from->type_legacy == SH_NODE_INVERT) {
    r_info.invert = !r_info.invert;
    const bNodeSocket *col_in = bke::node_find_socket(
        *const_cast<bNode *>(from), SOCK_IN, "Color"_ustr);
    return find_upstream_image_texture(col_in, depth + 1, r_info);
  }

  if (from->type_legacy == SH_NODE_SEPARATE_COLOR || from->type_legacy == SH_NODE_SEPRGB_LEGACY) {
    if (from_sock && r_info.channel < 0) {
      if (STREQ(from_sock->name, "Red") || STREQ(from_sock->name, "R")) {
        r_info.channel = 0;
      }
      else if (STREQ(from_sock->name, "Green") || STREQ(from_sock->name, "G")) {
        r_info.channel = 1;
      }
      else if (STREQ(from_sock->name, "Blue") || STREQ(from_sock->name, "B")) {
        r_info.channel = 2;
      }
    }
    const bNodeSocket *col_in = bke::node_find_socket(
        *const_cast<bNode *>(from), SOCK_IN, "Color"_ustr);
    if (!col_in) {
      col_in = bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "Image"_ustr);
    }
    return find_upstream_image_texture(col_in, depth + 1, r_info);
  }

  if (from->type_legacy == SH_NODE_NORMAL_MAP) {
    float str = 1.0f;
    if (read_socket_float(from, "Strength"_ustr, str)) {
      r_info.normal_strength = math::clamp(str, 0.0f, 10.0f);
    }
    if (from->storage != nullptr) {
      const auto *nm = static_cast<const NodeShaderNormalMap *>(from->storage);
      r_info.normal_is_dx = (nm->convention == SHD_NORMAL_MAP_CONVENTION_DIRECTX);
    }
    const bNodeSocket *col_in = bke::node_find_socket(
        *const_cast<bNode *>(from), SOCK_IN, "Color"_ustr);
    return find_upstream_image_texture(col_in, depth + 1, r_info);
  }

  if (from->type_legacy == SH_NODE_GAMMA || from->type_legacy == SH_NODE_BRIGHTCONTRAST ||
      from->type_legacy == SH_NODE_HUE_SAT || from->type_legacy == SH_NODE_CURVE_RGB ||
      from->type_legacy == SH_NODE_RGBTOBW)
  {
    const bNodeSocket *col_in = bke::node_find_socket(
        *const_cast<bNode *>(from), SOCK_IN, "Color"_ustr);
    return find_upstream_image_texture(col_in, depth + 1, r_info);
  }

  if (from->type_legacy == SH_NODE_MAP_RANGE || from->type_legacy == SH_NODE_CLAMP) {
    const bNodeSocket *val_in = bke::node_find_socket(
        *const_cast<bNode *>(from), SOCK_IN, "Value"_ustr);
    return find_upstream_image_texture(val_in, depth + 1, r_info);
  }

  if (from->type_legacy == SH_NODE_VALTORGB) {
    const bNodeSocket *fac_in = bke::node_find_socket(
        *const_cast<bNode *>(from), SOCK_IN, "Fac"_ustr);
    return find_upstream_image_texture(fac_in, depth + 1, r_info);
  }

  if (from->type_legacy == SH_NODE_MATH) {
    const int op = int(from->custom1);
    if ((op == NODE_MATH_GREATER_THAN || op == NODE_MATH_LESS_THAN) &&
        from->input_sockets().size() >= 2)
    {
      r_info.has_alpha_cutoff = true;
      if (op == NODE_MATH_LESS_THAN) {
        r_info.invert = !r_info.invert;
      }
      const bNodeSocket *in1 = from->input_sockets()[1];
      if (!in1->link && in1->type == SOCK_FLOAT && in1->default_value) {
        const float thresh = math::clamp(
            static_cast<const bNodeSocketValueFloat *>(in1->default_value)->value, 0.001f, 0.999f);
        r_info.alpha_cutoff = r_info.invert ? (1.0f - thresh) : thresh;
      }
    }
    for (const bNodeSocket *in_s : from->input_sockets()) {
      if (in_s->link && find_upstream_image_texture(in_s, depth + 1, r_info)) {
        return true;
      }
    }
    return false;
  }

  if (from->type_legacy == SH_NODE_MIX || from->type_legacy == SH_NODE_MIX_RGB_LEGACY) {
    for (const bNodeSocket *in_s : from->input_sockets()) {
      if ((in_s->type == SOCK_RGBA || in_s->type == SOCK_FLOAT) && in_s->link &&
          !STREQ(in_s->name, "Factor") && !STREQ(in_s->name, "Fac"))
      {
        if (find_upstream_image_texture(in_s, depth + 1, r_info)) {
          return true;
        }
      }
    }
    return false;
  }

  if (from->is_group()) {
    /* First inspect internal group tree output matching from_sock identifier (custom group
     * outputs use identifier="Socket_N", not socket name). */
    if (from->id != nullptr && from_sock != nullptr) {
      const bNodeTree *sub = reinterpret_cast<const bNodeTree *>(from->id);
      sub->ensure_topology_cache();
      for (const bNode *sn : sub->all_nodes()) {
        if (sn->is_group_output()) {
          const bNodeSocket *out_in = bke::node_find_socket(
              *const_cast<bNode *>(sn), SOCK_IN, from_sock->identifier_ustr());
          if (!out_in) {
            out_in = bke::node_find_enabled_socket(
                *const_cast<bNode *>(sn), SOCK_IN, from_sock->name);
          }
          if (out_in && out_in->link) {
            if (out_in->link->fromnode && out_in->link->fromnode->is_group_input() &&
                out_in->link->fromsock)
            {
              const bNodeSocket *ext_in = bke::node_find_socket(
                  *const_cast<bNode *>(from), SOCK_IN, out_in->link->fromsock->identifier_ustr());
              if (ext_in && ext_in->link &&
                  find_upstream_image_texture(ext_in, depth + 1, r_info))
              {
                return true;
              }
            }
            if (find_upstream_image_texture(out_in, depth + 1, r_info)) {
              return true;
            }
          }
        }
      }
    }
    /* Next try matching external socket input on the group node by name. */
    const bNodeSocket *matched = bke::node_find_enabled_socket(
        *const_cast<bNode *>(from), SOCK_IN, sock->name);
    if (matched && matched->link && find_upstream_image_texture(matched, depth + 1, r_info)) {
      return true;
    }
    for (const bNodeSocket *in_s : from->input_sockets()) {
      if (in_s->link && (in_s->type == sock->type || in_s->type == SOCK_RGBA)) {
        if (find_upstream_image_texture(in_s, depth + 1, r_info)) {
          return true;
        }
      }
    }
  }

  return false;
}

static int acquire_bindless_slot(Instance &inst, blender::Image *ima, bool repeat)
{
  if (!ima || !GPU_bindless_textures_support()) {
    return -1;
  }
  blender::Image *orig_ima = DEG_get_original(ima);
  blender::Image *src_ima = orig_ima ? orig_ima : ima;
  const ImageGPUTextures gpu_tex = BKE_image_acquire_gpu_material_texture(
      src_ima, nullptr, false, false);
  if (gpu_tex.texture == nullptr) {
    return -1;
  }
  inst.manager->hold_texture(gpu_tex.texture);
  if (gpu_tex.tile_mapping != nullptr) {
    inst.manager->hold_texture(gpu_tex.tile_mapping);
  }
  return GPU_bindless_texture_register(gpu_tex.texture, repeat);
}

static bool material_has_vertex_displacement(const blender::Material *bl_mat)
{
  if (bl_mat == nullptr || bl_mat->nodetree == nullptr ||
      bl_mat->displacement_method == MA_DISPLACEMENT_BUMP)
  {
    return false;
  }
  const bNodeTree &ntree = *bl_mat->nodetree;
  ntree.ensure_topology_cache();
  for (const bNode *node : ntree.all_nodes()) {
    if (node->type_legacy == SH_NODE_OUTPUT_MATERIAL && (node->flag & NODE_DO_OUTPUT)) {
      const bNodeSocket *disp_sock = bke::node_find_socket(
          *const_cast<bNode *>(node), SOCK_IN, "Displacement"_ustr);
      return disp_sock != nullptr && disp_sock->link != nullptr &&
             disp_sock->link->fromnode != nullptr;
    }
  }
  return false;
}

static uint64_t hash_material_nodetree_deep(const blender::Material *bl_mat)
{
  uint64_t h = 1469598103934665603ULL;
  if (bl_mat == nullptr) {
    return h;
  }
  h = hash_bytes(h, &bl_mat->displacement_method, sizeof(bl_mat->displacement_method));
  h = hash_bytes(h, &bl_mat->blend_flag, sizeof(bl_mat->blend_flag));
  h = hash_bytes(h, &bl_mat->decal_flag, sizeof(bl_mat->decal_flag));
  h = hash_bytes(h, &bl_mat->r, sizeof(float) * 3);
  h = hash_bytes(h, &bl_mat->roughness, sizeof(float));
  h = hash_bytes(h, &bl_mat->metallic, sizeof(float));
  if (bl_mat->nodetree == nullptr) {
    return h;
  }
  std::function<void(const bNodeTree *, int)> hash_tree = [&](const bNodeTree *nt, int depth) {
    if (nt == nullptr || depth > 4) {
      return;
    }
    nt->ensure_topology_cache();
    const uint32_t nc = uint32_t(nt->all_nodes().size());
    const uint32_t lc = uint32_t(nt->all_links().size());
    h = hash_bytes(h, &nc, sizeof(nc));
    h = hash_bytes(h, &lc, sizeof(lc));
    for (const bNode *node : nt->all_nodes()) {
      h = hash_bytes(h, &node->type_legacy, sizeof(node->type_legacy));
      h = hash_bytes(h, &node->custom1, sizeof(node->custom1));
      h = hash_bytes(h, &node->custom2, sizeof(node->custom2));
      h = hash_bytes(h, &node->flag, sizeof(node->flag));
      if (node->id != nullptr) {
        const uintptr_t id_ptr = uintptr_t(node->id);
        h = hash_bytes(h, &id_ptr, sizeof(id_ptr));
        if (node->type_legacy == SH_NODE_TEX_IMAGE) {
          const auto *ima = reinterpret_cast<const blender::Image *>(node->id);
          h = hash_bytes(h, &ima->id.session_uid, sizeof(ima->id.session_uid));
          h = hash_bytes(h, &ima->colorspace_settings.name, 32);
        }
        else if (node->is_group()) {
          hash_tree(reinterpret_cast<const bNodeTree *>(node->id), depth + 1);
        }
      }
      if (node->storage != nullptr) {
        if (node->type_legacy == SH_NODE_MIX) {
          const auto *ms = static_cast<const NodeShaderMix *>(node->storage);
          h = hash_bytes(h, ms, sizeof(NodeShaderMix));
        }
        else if (node->type_legacy == SH_NODE_VALTORGB) {
          const auto *cb = static_cast<const ColorBand *>(node->storage);
          h = hash_bytes(h, &cb->tot, sizeof(cb->tot));
          h = hash_bytes(h, &cb->ipotype, sizeof(cb->ipotype));
          for (int i = 0; i < math::clamp(int(cb->tot), 0, int(ARRAY_SIZE(cb->data))); i++) {
            h = hash_bytes(h, &cb->data[i], sizeof(CBData));
          }
        }
        else if (node->type_legacy == SH_NODE_CURVE_RGB) {
          const auto *cm = static_cast<const CurveMapping *>(node->storage);
          for (int c = 0; c < 4; c++) {
            const int tp = math::clamp(int(cm->cm[c].totpoint), 0, 64);
            h = hash_bytes(h, &tp, sizeof(tp));
            if (cm->cm[c].curve != nullptr) {
              h = hash_bytes(h, cm->cm[c].curve, size_t(tp) * sizeof(CurveMapPoint));
            }
          }
        }
        else if (node->type_legacy == SH_NODE_TEX_IMAGE) {
          const auto *ti = static_cast<const NodeTexImage *>(node->storage);
          h = hash_bytes(h, &ti->extension, sizeof(ti->extension));
          h = hash_bytes(h, &ti->projection, sizeof(ti->projection));
        }
        else if (node->type_legacy == SH_NODE_TRIPLANAR) {
          h = hash_bytes(h, node->storage, sizeof(NodeShaderTriplanar));
        }
      }
      for (const bNodeSocket *s : node->input_sockets()) {
        const uint8_t linked = (s->link != nullptr) ? 1u : 0u;
        h = hash_bytes(h, &linked, sizeof(linked));
        if (!linked && s->default_value != nullptr) {
          if (s->type == SOCK_FLOAT) {
            h = hash_bytes(
                h, &static_cast<const bNodeSocketValueFloat *>(s->default_value)->value, 4);
          }
          else if (s->type == SOCK_RGBA) {
            h = hash_bytes(
                h, static_cast<const bNodeSocketValueRGBA *>(s->default_value)->value, 16);
          }
          else if (s->type == SOCK_VECTOR) {
            h = hash_bytes(
                h, static_cast<const bNodeSocketValueVector *>(s->default_value)->value, 12);
          }
          else if (s->type == SOCK_INT) {
            h = hash_bytes(
                h, &static_cast<const bNodeSocketValueInt *>(s->default_value)->value, 4);
          }
          else if (s->type == SOCK_BOOLEAN) {
            h = hash_bytes(
                h, &static_cast<const bNodeSocketValueBoolean *>(s->default_value)->value, 1);
          }
        }
      }
    }
    for (const bNodeLink *lnk : nt->all_links()) {
      const uint64_t lsig = (uint64_t(uint32_t(lnk->fromnode ? lnk->fromnode->identifier : 0))
                             << 32) |
                            uint64_t(uint32_t(lnk->tonode ? lnk->tonode->identifier : 0));
      h = hash_bytes(h, &lsig, sizeof(lsig));
    }
  };
  hash_tree(bl_mat->nodetree, 0);
  return h;
}

struct RTBakeClassifyInfo {
  bool should_bake = false;
  bool is_proc_3d = false;
  int res = 1024;
  float proc_scale = 1.0f;
};

static int math_op_to_rt_op(int blender_op);

static bool rt_socket_is_linked(const bNode *node, const UString name)
{
  const bNodeSocket *s = bke::node_find_socket(*node, SOCK_IN, name);
  return s != nullptr && s->link != nullptr;
}

static RTBakeClassifyInfo classify_material_for_rt_bake(const blender::Material *bl_mat,
                                                        const RTMaterialData &cpu_md)
{
  RTBakeClassifyInfo info{};
  if (bl_mat == nullptr || bl_mat->nodetree == nullptr || !GPU_bindless_textures_support()) {
    return info;
  }
  const bool uses_triplanar = (int(cpu_md.triplanar_params0.x + 0.5f) & 1) != 0;
  bool has_complex_node = false;
  bool has_triplanar_node = uses_triplanar;
  bool has_image_tex = false;
  bool has_procedural = false;
  bool has_explicit_uv = false;
  bool has_only_simple_glass_or_transp = false;
  int shader_node_count = 0;

  std::function<void(const bNodeTree *, int)> scan_tree = [&](const bNodeTree *nt, int depth) {
    if (nt == nullptr || depth > 4) {
      return;
    }
    nt->ensure_topology_cache();
    for (const bNode *node : nt->all_nodes()) {
      if (node->flag & NODE_MUTED) {
        continue;
      }
      switch (node->type_legacy) {
        case SH_NODE_BSDF_PRINCIPLED:
          shader_node_count++;
          /* If Emission Color uses a non-trivial modifier node (not direct Image/Reroute),
           * bake so emission grading stays exact. */
          if (const bNodeSocket *ec = bke::node_find_socket(
                  *node, SOCK_IN, "Emission Color"_ustr))
          {
            if (ec->link && ec->link->fromnode &&
                ec->link->fromnode->type_legacy != SH_NODE_TEX_IMAGE &&
                !ec->link->fromnode->is_reroute())
            {
              has_complex_node = true;
            }
          }
          break;
        case SH_NODE_TRIPLANAR:
          has_triplanar_node = true;
          break;
        case SH_NODE_TEX_IMAGE:
          has_image_tex = true;
          break;
        case SH_NODE_UVMAP:
          has_explicit_uv = true;
          break;
        case SH_NODE_TEX_COORD: {
          const bNodeSocket *uv_out = bke::node_find_socket(
              *const_cast<bNode *>(node), SOCK_OUT, "UV"_ustr);
          if (uv_out && uv_out->is_directly_linked()) {
            has_explicit_uv = true;
          }
          break;
        }
        case SH_NODE_TEX_NOISE:
        case SH_NODE_TEX_VORONOI:
        case SH_NODE_TEX_WAVE:
        case SH_NODE_TEX_CHECKER:
        case SH_NODE_TEX_BRICK:
        case SH_NODE_TEX_GRADIENT:
        case SH_NODE_TEX_MAGIC:
        case SH_NODE_TEX_GABOR:
          has_procedural = true;
          has_complex_node = true;
          break;
        /* Tier-2 native full-resolution RTMatColorOp nodes: keep native 2K/4K bindless textures
         * and exact Mapping tiling whenever all secondary inputs are unlinked constants! */
        case SH_NODE_INVERT:
          if (rt_socket_is_linked(node, "Fac"_ustr)) {
            has_complex_node = true;
          }
          break;
        case SH_NODE_HUE_SAT:
          if (rt_socket_is_linked(node, "Hue"_ustr) ||
              rt_socket_is_linked(node, "Saturation"_ustr) ||
              rt_socket_is_linked(node, "Value"_ustr) || rt_socket_is_linked(node, "Fac"_ustr))
          {
            has_complex_node = true;
          }
          break;
        case SH_NODE_BRIGHTCONTRAST:
          if (rt_socket_is_linked(node, "Bright"_ustr) ||
              rt_socket_is_linked(node, "Contrast"_ustr))
          {
            has_complex_node = true;
          }
          break;
        case SH_NODE_GAMMA:
          if (rt_socket_is_linked(node, "Gamma"_ustr)) {
            has_complex_node = true;
          }
          break;
        case SH_NODE_CLAMP:
          if (rt_socket_is_linked(node, "Min"_ustr) || rt_socket_is_linked(node, "Max"_ustr)) {
            has_complex_node = true;
          }
          break;
        case SH_NODE_MAP_RANGE: {
          const auto *mr = static_cast<const NodeMapRange *>(node->storage);
          if ((mr && mr->interpolation_type != NODE_MAP_RANGE_LINEAR) ||
              rt_socket_is_linked(node, "From Min"_ustr) ||
              rt_socket_is_linked(node, "From Max"_ustr) ||
              rt_socket_is_linked(node, "To Min"_ustr) || rt_socket_is_linked(node, "To Max"_ustr))
          {
            has_complex_node = true;
          }
          break;
        }
        case SH_NODE_VALTORGB: {
          const auto *cb = static_cast<const ColorBand *>(node->storage);
          if (cb == nullptr || cb->tot > 2) {
            has_complex_node = true;
          }
          break;
        }
        case SH_NODE_MATH: {
          const auto inputs = node->input_sockets();
          int linked_cnt = 0;
          for (const bNodeSocket *in_s : inputs) {
            if (in_s->link != nullptr) {
              linked_cnt++;
            }
          }
          if (math_op_to_rt_op(int(node->custom1)) < 0 || linked_cnt > 1) {
            has_complex_node = true;
          }
          break;
        }
        case SH_NODE_MIX: {
          const auto *ms = static_cast<const NodeShaderMix *>(node->storage);
          if (ms == nullptr || ms->data_type != SOCK_RGBA ||
              rt_socket_is_linked(node, "Factor_Float"_ustr) ||
              (rt_socket_is_linked(node, "A_Color"_ustr) &&
               rt_socket_is_linked(node, "B_Color"_ustr)))
          {
            has_complex_node = true;
          }
          break;
        }
        case SH_NODE_SEPARATE_COLOR:
        case SH_NODE_SEPRGB_LEGACY:
        case SH_NODE_RGBTOBW:
          break;
        case SH_NODE_MIX_RGB_LEGACY:
        case SH_NODE_CURVE_RGB:
        case SH_NODE_VECTOR_MATH:
        case SH_NODE_BUMP:
        case SH_NODE_MIX_SHADER:
        case SH_NODE_ADD_SHADER:
        case SH_NODE_COMBINE_COLOR:
        case SH_NODE_VECTOR_ROTATE:
        case SH_NODE_AMBIENT_OCCLUSION:
        case SH_NODE_ATTRIBUTE:
        case SH_NODE_VERTEX_COLOR:
        case SH_NODE_NEW_GEOMETRY:
          has_complex_node = true;
          break;
        default:
          if (node->is_group() && node->id != nullptr) {
            has_complex_node = true;
            scan_tree(reinterpret_cast<const bNodeTree *>(node->id), depth + 1);
          }
          break;
      }
    }
  };
  scan_tree(bl_mat->nodetree, 0);

  if (shader_node_count != 1 && has_image_tex) {
    /* Non-Principled or multi-BSDF graphs still need Tier-1 baking. */
    has_complex_node = true;
  }

  /* Do not bake Triplanar Image-Texture materials into a 2D UV map (would break 3D world/object
   * projection); those use native 3-tap Triplanar + Tier 2 RTMatColorOp chain instead! */
  if (has_triplanar_node && has_image_tex) {
    return info;
  }
  /* Skip pure un-textured refractive glass or pure Transparent BSDF. */
  const int aflags = int(cpu_md.alpha_params.w + 0.5f);
  if ((aflags & 64) != 0 && !has_image_tex && !has_procedural) {
    has_only_simple_glass_or_transp = true;
  }
  if (!has_complex_node || has_only_simple_glass_or_transp) {
    return info;
  }
  info.should_bake = true;
  info.is_proc_3d = has_procedural && !has_image_tex && !has_explicit_uv;
  info.proc_scale = info.is_proc_3d ? 2.0f : 1.0f;
  /* Use sharp 2048x2048 for genuinely complex UV-mapped materials (1024x1024 for pure 3D proc). */
  info.res = info.is_proc_3d ? 1024 : 2048;
  return info;
}

static int math_op_to_rt_op(int blender_op)
{
  switch (blender_op) {
    case NODE_MATH_ADD:
      return 0;
    case NODE_MATH_SUBTRACT:
      return 1;
    case NODE_MATH_MULTIPLY:
      return 2;
    case NODE_MATH_DIVIDE:
      return 3;
    case NODE_MATH_POWER:
      return 4;
    case NODE_MATH_MINIMUM:
      return 5;
    case NODE_MATH_MAXIMUM:
      return 6;
    case NODE_MATH_MULTIPLY_ADD:
      return 7;
    case NODE_MATH_ABSOLUTE:
      return 8;
    case NODE_MATH_SQRT:
      return 9;
    case NODE_MATH_GREATER_THAN:
      return 10;
    case NODE_MATH_LESS_THAN:
      return 11;
    default:
      return -1;
  }
}

/* Extracts post-sample Color/Math node ops between a Principled socket and its upstream Image
 * Texture so Triplanar materials (which cannot be baked to 2D UV) still execute Mix Color (all
 * blend modes), Hue/Sat/Val, Bright/Contrast, Gamma, Invert, Map Range, Clamp, Math, and
 * ColorRamp accurately in Hardware RT shaders! */
static bool extract_socket_color_ops(Instance &inst,
                                     const bNodeSocket *sock,
                                     int depth,
                                     const bNode *outer_group,
                                     std::vector<RTMatColorOp> &r_ops,
                                     std::vector<std::pair<blender::Image *, bool>> &r_aux_refs)
{
  if (!sock || !sock->link || !sock->link->fromnode || depth > 10 || r_ops.size() >= 12) {
    return false;
  }
  const bNode *from = sock->link->fromnode;
  const bNodeSocket *from_sock = sock->link->fromsock;

  if (from->type_legacy == SH_NODE_TEX_IMAGE) {
    return true;
  }
  if (from->is_reroute() || (from->flag & NODE_MUTED)) {
    for (const bNodeSocket *in_s : from->input_sockets()) {
      if (in_s->link &&
          extract_socket_color_ops(inst, in_s, depth + 1, outer_group, r_ops, r_aux_refs))
      {
        return true;
      }
    }
    return false;
  }
  if (from->is_group_input() && outer_group != nullptr && from_sock != nullptr) {
    const bNodeSocket *ext = bke::node_find_socket(
        *const_cast<bNode *>(outer_group), SOCK_IN, from_sock->identifier_ustr());
    return ext && extract_socket_color_ops(inst, ext, depth + 1, nullptr, r_ops, r_aux_refs);
  }
  if (ELEM(from->type_legacy, SH_NODE_SEPARATE_COLOR, SH_NODE_SEPRGB_LEGACY, SH_NODE_RGBTOBW)) {
    const bNodeSocket *in_s = bke::node_find_socket(
        *const_cast<bNode *>(from), SOCK_IN, "Color"_ustr);
    if (!in_s && !from->input_sockets().is_empty()) {
      in_s = from->input_sockets()[0];
    }
    return in_s && extract_socket_color_ops(inst, in_s, depth + 1, outer_group, r_ops, r_aux_refs);
  }

  auto push_op = [&](const RTMatColorOp &op, blender::Image *aux_img = nullptr, bool rep = true) {
    if (r_ops.size() < 12) {
      r_ops.push_back(op);
      r_aux_refs.push_back({aux_img, rep});
    }
  };

  if (from->type_legacy == SH_NODE_MIX && from->storage != nullptr) {
    const auto *ms = static_cast<const NodeShaderMix *>(from->storage);
    if (ms->data_type == SOCK_RGBA) {
      const bNodeSocket *sa = bke::node_find_socket(
          *const_cast<bNode *>(from), SOCK_IN, "A_Color"_ustr);
      const bNodeSocket *sb = bke::node_find_socket(
          *const_cast<bNode *>(from), SOCK_IN, "B_Color"_ustr);
      const bNodeSocket *sf = bke::node_find_socket(
          *const_cast<bNode *>(from), SOCK_IN, "Factor_Float"_ustr);
      float fac = 0.5f;
      eval_socket_float(sf, 0, outer_group, fac);
      const size_t mark = r_ops.size();
      const bool a_has_tex = sa && sa->link &&
                             extract_socket_color_ops(
                                 inst, sa, depth + 1, outer_group, r_ops, r_aux_refs);
      bool swapped = false;
      const bNodeSocket *other_s = sb;
      if (!a_has_tex) {
        r_ops.resize(mark);
        r_aux_refs.resize(mark);
        if (sb && sb->link &&
            extract_socket_color_ops(inst, sb, depth + 1, outer_group, r_ops, r_aux_refs))
        {
          swapped = true;
          other_s = sa;
        }
        else {
          return false;
        }
      }
      RTMatColorOp op{};
      op.header = int4(RT_COLOR_OP_MIX,
                       int(ms->blend_type),
                       (ms->clamp_result ? 1 : 0) | (swapped ? 2 : 0),
                       -1);
      float4 other_col(0.5f);
      eval_socket_rgba(other_s, 0, outer_group, other_col);
      blender::Image *aux_img = nullptr;
      bool aux_rep = true;
      if (other_s && other_s->link) {
        UpstreamTexInfo oti{};
        if (find_upstream_image_texture(other_s, 0, oti) && oti.image != nullptr) {
          const int slot = acquire_bindless_slot(inst, oti.image, oti.repeat);
          if (slot >= 0) {
            op.header.z |= 4;
            op.header.w = slot;
            aux_img = oti.image;
            aux_rep = oti.repeat;
          }
        }
      }
      op.p0 = float4(other_col.x, other_col.y, other_col.z, fac);
      push_op(op, aux_img, aux_rep);
      return true;
    }
  }

  if (from->type_legacy == SH_NODE_HUE_SAT) {
    const bNodeSocket *sc = bke::node_find_socket(
        *const_cast<bNode *>(from), SOCK_IN, "Color"_ustr);
    if (sc && sc->link &&
        extract_socket_color_ops(inst, sc, depth + 1, outer_group, r_ops, r_aux_refs))
    {
      float hue = 0.5f, sat = 1.0f, val = 1.0f, fac = 1.0f;
      eval_socket_float(
          bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "Hue"_ustr),
          0,
          outer_group,
          hue);
      eval_socket_float(
          bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "Saturation"_ustr),
          0,
          outer_group,
          sat);
      eval_socket_float(
          bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "Value"_ustr),
          0,
          outer_group,
          val);
      eval_socket_float(
          bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "Fac"_ustr),
          0,
          outer_group,
          fac);
      RTMatColorOp op{};
      op.header = int4(RT_COLOR_OP_HSV, 0, 0, -1);
      op.p0 = float4(hue, sat, val, fac);
      push_op(op);
      return true;
    }
    return false;
  }

  if (from->type_legacy == SH_NODE_BRIGHTCONTRAST) {
    const bNodeSocket *sc = bke::node_find_socket(
        *const_cast<bNode *>(from), SOCK_IN, "Color"_ustr);
    if (sc && sc->link &&
        extract_socket_color_ops(inst, sc, depth + 1, outer_group, r_ops, r_aux_refs))
    {
      float br = 0.0f, co = 0.0f;
      eval_socket_float(
          bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "Bright"_ustr),
          0,
          outer_group,
          br);
      eval_socket_float(
          bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "Contrast"_ustr),
          0,
          outer_group,
          co);
      RTMatColorOp op{};
      op.header = int4(RT_COLOR_OP_BRIGHT_CONTRAST, 0, 0, -1);
      op.p0 = float4(br, co, 0.0f, 0.0f);
      push_op(op);
      return true;
    }
    return false;
  }

  if (from->type_legacy == SH_NODE_GAMMA) {
    const bNodeSocket *sc = bke::node_find_socket(
        *const_cast<bNode *>(from), SOCK_IN, "Color"_ustr);
    if (sc && sc->link &&
        extract_socket_color_ops(inst, sc, depth + 1, outer_group, r_ops, r_aux_refs))
    {
      float g = 1.0f;
      eval_socket_float(
          bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "Gamma"_ustr),
          0,
          outer_group,
          g);
      RTMatColorOp op{};
      op.header = int4(RT_COLOR_OP_GAMMA, 0, 0, -1);
      op.p0 = float4(g, 0.0f, 0.0f, 0.0f);
      push_op(op);
      return true;
    }
    return false;
  }

  if (from->type_legacy == SH_NODE_INVERT) {
    const bNodeSocket *sc = bke::node_find_socket(
        *const_cast<bNode *>(from), SOCK_IN, "Color"_ustr);
    if (sc && sc->link &&
        extract_socket_color_ops(inst, sc, depth + 1, outer_group, r_ops, r_aux_refs))
    {
      float fac = 1.0f;
      eval_socket_float(
          bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "Fac"_ustr),
          0,
          outer_group,
          fac);
      RTMatColorOp op{};
      op.header = int4(RT_COLOR_OP_INVERT, 0, 0, -1);
      op.p0 = float4(fac, 0.0f, 0.0f, 0.0f);
      push_op(op);
      return true;
    }
    return false;
  }

  if (from->type_legacy == SH_NODE_MAP_RANGE) {
    const bNodeSocket *sv = bke::node_find_socket(
        *const_cast<bNode *>(from), SOCK_IN, "Value"_ustr);
    if (sv && sv->link &&
        extract_socket_color_ops(inst, sv, depth + 1, outer_group, r_ops, r_aux_refs))
    {
      float fmin = 0.0f, fmax = 1.0f, tmin = 0.0f, tmax = 1.0f;
      eval_socket_float(
          bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "From Min"_ustr),
          0,
          outer_group,
          fmin);
      eval_socket_float(
          bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "From Max"_ustr),
          0,
          outer_group,
          fmax);
      eval_socket_float(
          bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "To Min"_ustr),
          0,
          outer_group,
          tmin);
      eval_socket_float(
          bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "To Max"_ustr),
          0,
          outer_group,
          tmax);
      const auto *mr = static_cast<const NodeMapRange *>(from->storage);
      RTMatColorOp op{};
      op.header = int4(RT_COLOR_OP_MAP_RANGE, 0, (mr && mr->clamp) ? 1 : 0, -1);
      op.p0 = float4(fmin, fmax, tmin, tmax);
      push_op(op);
      return true;
    }
    return false;
  }

  if (from->type_legacy == SH_NODE_CLAMP) {
    const bNodeSocket *sv = bke::node_find_socket(
        *const_cast<bNode *>(from), SOCK_IN, "Value"_ustr);
    if (sv && sv->link &&
        extract_socket_color_ops(inst, sv, depth + 1, outer_group, r_ops, r_aux_refs))
    {
      float mn = 0.0f, mx = 1.0f;
      eval_socket_float(
          bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "Min"_ustr),
          0,
          outer_group,
          mn);
      eval_socket_float(
          bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "Max"_ustr),
          0,
          outer_group,
          mx);
      RTMatColorOp op{};
      op.header = int4(RT_COLOR_OP_CLAMP, 0, 0, -1);
      op.p0 = float4(mn, mx, 0.0f, 0.0f);
      push_op(op);
      return true;
    }
    return false;
  }

  if (from->type_legacy == SH_NODE_MATH) {
    const int rtop = math_op_to_rt_op(int(from->custom1));
    const auto inputs = from->input_sockets();
    if (rtop >= 0 && inputs.size() >= 2) {
      const size_t mark = r_ops.size();
      const bool in0 = inputs[0]->link &&
                       extract_socket_color_ops(
                           inst, inputs[0], depth + 1, outer_group, r_ops, r_aux_refs);
      bool swapped = false;
      float other_v = 0.0f;
      float c_v = 0.0f;
      if (in0) {
        eval_socket_float(inputs[1], 0, outer_group, other_v);
      }
      else {
        r_ops.resize(mark);
        r_aux_refs.resize(mark);
        if (inputs[1]->link &&
            extract_socket_color_ops(inst, inputs[1], depth + 1, outer_group, r_ops, r_aux_refs))
        {
          swapped = true;
          eval_socket_float(inputs[0], 0, outer_group, other_v);
        }
        else {
          return false;
        }
      }
      if (inputs.size() >= 3) {
        eval_socket_float(inputs[2], 0, outer_group, c_v);
      }
      const int clamp_flag = (from->custom2 & SHD_MATH_CLAMP) ? 1 : 0;
      RTMatColorOp op{};
      op.header = int4(RT_COLOR_OP_MATH, rtop, clamp_flag | (swapped ? 2 : 0), -1);
      op.p0 = float4(other_v, c_v, 0.0f, 0.0f);
      push_op(op);
      return true;
    }
    return false;
  }

  if (from->type_legacy == SH_NODE_VALTORGB && from->storage != nullptr) {
    const bNodeSocket *sf = bke::node_find_socket(
        *const_cast<bNode *>(from), SOCK_IN, "Fac"_ustr);
    if (sf && sf->link &&
        extract_socket_color_ops(inst, sf, depth + 1, outer_group, r_ops, r_aux_refs))
    {
      const auto *cb = static_cast<const ColorBand *>(from->storage);
      if (cb->tot >= 2) {
        const CBData &s0 = cb->data[0];
        const CBData &s1 = cb->data[cb->tot - 1];
        const int ipo = (cb->ipotype == COLBAND_INTERP_CONSTANT) ?
                            2 :
                            ((cb->ipotype == COLBAND_INTERP_EASE) ? 1 : 0);
        RTMatColorOp op{};
        op.header = int4(RT_COLOR_OP_COLOR_RAMP, ipo, 0, -1);
        op.p0 = float4(s0.r, s0.g, s0.b, s0.pos);
        op.p1 = float4(s1.r, s1.g, s1.b, s1.pos);
        push_op(op);
        return true;
      }
    }
    return false;
  }

  return false;
}

}  // namespace

bool RTSceneManager::any_rt_override_enabled() const
{
  if (inst_.is_light_bake || !GPU_ray_query_support()) {
    return false;
  }
  const IDProperty *pp = rt_get_pp_group(inst_);
  if (pp == nullptr) {
    return false;
  }
  /* Note: RT_SETTINGS is only a parameter container; do not build TLAS/BLAS/hit buffers unless
   * at least one actual RT effect (RTAO, RT Shadows, RTDI, RTR, RTGI) is enabled. */
  if (rt_pp_bool(pp, "use_rtao", false) && rt_pp_float(pp, "rtao_intensity", 1.0f) > 1e-4f) {
    return true;
  }
  if (rt_pp_bool(pp, "use_rt_shadows", false)) {
    return true;
  }
  if (rt_pp_bool(pp, "use_rtdi", false) && rt_pp_float(pp, "rtdi_intensity", 1.0f) > 1e-4f) {
    return true;
  }
  if (rt_pp_bool(pp, "use_rtr", false) && rt_pp_float(pp, "rtr_intensity", 1.0f) > 1e-4f) {
    return true;
  }
  if (rt_pp_bool(pp, "use_rtgi", false) && rt_pp_float(pp, "rtgi_intensity", 1.0f) > 1e-4f) {
    return true;
  }
  return false;
}

bool RTSceneManager::any_hit_shading_override_enabled() const
{
  /* Persistent triangle cache makes hit buffers cheap across camera orbit, enabling exact
   * alpha-cutout traversal in RTAO and RT Shadows as well as RTR and RTGI. */
  return any_rt_override_enabled();
}

void RTSceneManager::init()
{
  const IDProperty *pp = rt_get_pp_group(inst_);
  const uint64_t cur_hash = compute_rt_settings_hash(pp);
  if (has_settings_hash_ && cur_hash != last_settings_hash_) {
    if (inst_.is_viewport()) {
      inst_.sampling.reset();
    }
  }
  last_settings_hash_ = cur_hash;
  has_settings_hash_ = true;

  enabled_ = !inst_.is_light_bake && GPU_ray_query_support() && any_rt_override_enabled();
  needs_hit_buffers_ = enabled_ && any_hit_shading_override_enabled();
  use_rt_settings_ = enabled_ && (pp != nullptr) && rt_pp_bool(pp, "use_rt_settings", false);

  ray_bias_ = 0.002f;
  max_distance_ = 200.0f;
  gi_clamp_ = 25.0f;
  cull_backfaces_ = false;
  rtr_shader_displacement_ = false;

  if (!enabled_) {
    tlas_ = nullptr;
    free_disp_and_bake_caches();
    mesh_tri_cache_.clear();
    frame_mat_cache_.clear();
    frame_mat_em_images_.clear();
    frame_mat_em_str_images_.clear();
    emissive_tex_cache_.clear();
    triangles_buf_.clear();
    mat_ops_buf_.clear();
    triangles_dirty_ = true;
    triangles_full_upload_ = true;
    uploaded_tri_ssbo_ = nullptr;
    dirty_tri_ranges_.clear();
    pending_tri_reset_ = false;
    reclaimable_tris_ = 0;
    linear_depth_tx_[0].free();
    linear_depth_tx_[1].free();
    depth_extent_ = int2(0);
    depth_history_valid_ = false;
    return;
  }

  if (!needs_hit_buffers_) {
    mesh_tri_cache_.clear();
    frame_mat_cache_.clear();
    triangles_buf_.clear();
    mat_ops_buf_.clear();
    triangles_dirty_ = true;
    triangles_full_upload_ = true;
    uploaded_tri_ssbo_ = nullptr;
    dirty_tri_ranges_.clear();
    reclaimable_tris_ = 0;
  }

  if (pp != nullptr) {
    ray_bias_ = math::clamp(rt_pp_float(pp, "rt_ray_bias", 0.002f), 1e-5f, 0.5f);
    max_distance_ = math::clamp(rt_pp_float(pp, "rt_max_distance", 200.0f), 0.1f, 5000.0f);
    gi_clamp_ = math::clamp(rt_pp_float(pp, "rt_gi_clamp", 25.0f), 0.5f, 500.0f);
    cull_backfaces_ = rt_pp_bool(pp, "rt_cull_backfaces", false);
    rtr_shader_displacement_ = rt_pp_bool(pp, "rtr_shader_displacement", false);
  }
  if (!rtr_shader_displacement_ && !disp_blas_cache_.empty()) {
    disp_blas_cache_.clear();
    disp_dummy_tx_.free();
    /* Restore original smooth normals on GPU (rt_disp_normals_comp mutates triangles_buf_
     * in-place on GPU) and reclaim per-object displaced triangle slices. */
    mesh_tri_cache_.clear();
    triangles_buf_.clear();
    dirty_tri_ranges_.clear();
    reclaimable_tris_ = 0;
    uploaded_tri_ssbo_ = nullptr;
    triangles_dirty_ = true;
    triangles_full_upload_ = true;
  }
}

void RTSceneManager::free_disp_and_bake_caches()
{
  const bool had_disp = !disp_blas_cache_.empty();
  disp_blas_cache_.clear();
  pending_disp_blas_.clear();
  disp_dummy_tx_.free();
  vg_rt_lod_blas_cache_.clear();
  baked_mat_cache_.clear();
  pending_mat_bakes_.clear();
  pending_bake_slot_patches_.clear();
  gpu_work_pending_ = false;
  tlas_deferred_ = false;
  if (had_disp) {
    triangles_dirty_ = true;
    triangles_full_upload_ = true;
  }
}

void RTSceneManager::begin_sync()
{
  if (!enabled_) {
    tlas_ = nullptr;
    prev_tlas_instances_.clear();
    next_tlas_instances_.clear();
    persistent_mat_cache_.clear();
    any_blas_dirty_ = false;
    return;
  }

  ++sync_epoch_;
  if (!tlas_) {
    tlas_ = gpu::TopLevelASPtr(GPU_ray_tracing_tlas_alloc("EEVEE_SceneTLAS"));
    prev_tlas_instances_.clear();
  }
  next_tlas_instances_.clear();
  any_blas_dirty_ = false;
  if (persistent_mat_cache_.size() > 2048) {
    for (auto it = persistent_mat_cache_.begin(); it != persistent_mat_cache_.end();) {
      if (it->second.last_seen_epoch + 120 < sync_epoch_) {
        it = persistent_mat_cache_.erase(it);
      }
      else {
        ++it;
      }
    }
  }
  if (emissive_tex_cache_.size() > 256) {
    emissive_tex_cache_.clear();
  }
  if (!vg_rt_lod_blas_cache_.empty()) {
    for (auto it = vg_rt_lod_blas_cache_.begin(); it != vg_rt_lod_blas_cache_.end();) {
      if (it->second.last_seen_epoch + 16 < sync_epoch_) {
        it = vg_rt_lod_blas_cache_.erase(it);
      }
      else {
        ++it;
      }
    }
  }
  if (mesh_tri_cache_.size() > 4096) {
    for (auto it = mesh_tri_cache_.begin(); it != mesh_tri_cache_.end();) {
      if (it->second.last_seen_epoch + 600 < sync_epoch_) {
        reclaimable_tris_ += it->second.tri_capacity;
        it = mesh_tri_cache_.erase(it);
      }
      else {
        ++it;
      }
    }
  }

  instances_buf_.clear();
  materials_buf_.clear();
  mat_ops_buf_.clear();
  pending_mat_bakes_.clear();
  pending_bake_slot_patches_.clear();
  pending_disp_blas_.clear();
  gpu_work_pending_ = false;
  tlas_deferred_ = false;
  frame_mat_em_images_.clear();
  frame_mat_em_str_images_.clear();
  emissive_tris_buf_.clear();
  decals_buf_.clear();
  cutout_bounds_.clear();
  all_decal_bounds_.clear();
  active_decal_count_ = 0;
  emissive_tri_count_ = 0;
  emissive_total_power_ = 0.0f;
  frame_mat_cache_.clear();
  triangles_dirty_ = false;
  dirty_tri_ranges_.clear();

  /* Pack active DecalProjectors into RTDecalData SSBO with bindless texture slots and cutout
   * chain, plus world-space AABBs for cutout decals so affected objects skip FORCE_OPAQUE. */
  {
    const Span<DecalProjectorEntry> decals = inst_.uniform_data.decal_projectors;
    const int decal_count = math::min(int(decals.size()), DECAL_MAX_PROJECTORS);
    active_decal_count_ = uint32_t(decal_count);
    int cutout_head = -1;
    int prev_cutout_idx = -1;
    for (int i = 0; i < decal_count; i++) {
      const DecalProjectorEntry &entry = decals[i];
      const DecalPackedParams &p = entry.params;
      RTDecalData rd{};
      std::memcpy(&rd.world_to_decal, p.world_to_decal, sizeof(float4x4));
      std::memcpy(&rd.normal_to_world, p.normal_to_world, sizeof(float4x4));
      rd.size_opacity = float4(
          p.size_opacity[0], p.size_opacity[1], p.size_opacity[2], p.size_opacity[3]);
      rd.uv_scale_bias = float4(
          p.uv_scale_bias[0], p.uv_scale_bias[1], p.uv_scale_bias[2], p.uv_scale_bias[3]);
      rd.fade_clip = float4(
          p.fade_params[0], p.fade_params[1], p.pivot_edge_fade[3], p.emission_color[3]);
      rd.base_color = float4(
          p.base_color[0], p.base_color[1], p.base_color[2], p.base_color[3]);
      rd.alpha_color_params = float4(
          p.alpha_params[0], p.alpha_params[1], p.alpha_params[3], p.color_params[2]);
      rd.proj_params = float4(
          p.proj_params0[0], p.proj_params0[1], p.proj_params0[3], p.proj_params1[0]);
      rd.pbr_params = float4(
          p.pbr_scalar[0], p.pbr_scalar[1], p.height_params[3], p.color_params[3]);
      rd.remap_params = float4(p.remap0[0], p.remap0[1], p.remap0[2], p.remap0[3]);
      const float em_str = math::max(p.pbr_scalar[3], 0.0f);
      rd.emission_color = float4(p.emission_color[0] * em_str,
                                 p.emission_color[1] * em_str,
                                 p.emission_color[2] * em_str,
                                 p.color_params[0]);

      int base_slot = ((p.tex_flags & DECAL_TEX_BASE) != 0u && entry.base_color_map) ?
                          acquire_bindless_slot(inst_, entry.base_color_map, true) :
                          -1;
      int alpha_slot = -1;
      int alpha_chan = p.custom_alpha_channel;
      int flags0 = p.flags0;
      uint32_t tex_flags = p.tex_flags;
      if (entry.baked_alpha_gpu_tx != nullptr) {
        const int reg_slot = GPU_bindless_texture_register(entry.baked_alpha_gpu_tx, true, true);
        if (reg_slot >= 0) {
          alpha_slot = reg_slot;
          alpha_chan = 3;
          flags0 |= DECAL_FLAG0_CUSTOM_ALPHA;
          tex_flags |= DECAL_TEX_CUSTOM_ALPHA;
        }
      }
      if (alpha_slot < 0 && (p.tex_flags & DECAL_TEX_CUSTOM_ALPHA) != 0u &&
          entry.custom_alpha_map)
      {
        alpha_slot = acquire_bindless_slot(inst_, entry.custom_alpha_map, true);
      }
      int norm_slot = ((p.tex_flags & DECAL_TEX_NORMAL) != 0u && entry.normal_map) ?
                          acquire_bindless_slot(inst_, entry.normal_map, true) :
                          -1;
      int mask_slot = ((p.tex_flags & DECAL_TEX_MASK) != 0u && entry.mask_map) ?
                          acquire_bindless_slot(inst_, entry.mask_map, true) :
                          -1;
      int em_slot = ((p.tex_flags & DECAL_TEX_EMISSIVE) != 0u && entry.emissive_map) ?
                        acquire_bindless_slot(inst_, entry.emissive_map, true) :
                        -1;

      rd.tex_ids0 = int4(base_slot, alpha_slot, norm_slot, mask_slot);
      rd.tex_ids1 = int4(em_slot, alpha_chan, p.color_blend_mode, flags0);
      rd.mask_flags = uint4(
          p.affects_flags, tex_flags, p.object_layer_mask, p.collection_bit);
      rd.filter_links = int4(p.use_layer_mask, p.linking_mode, -1, p.normal_blend_src);
      int32_t sat_bits = 0;
      const float alb_sat = p.color_params[1];
      std::memcpy(&sat_bits, &alb_sat, sizeof(int32_t));
      int32_t tri_sharp_bits = 0;
      const float tri_sharp = std::max(p.proj_params0[2], 0.1f);
      std::memcpy(&tri_sharp_bits, &tri_sharp, sizeof(int32_t));
      rd.counts_head = int4(0, -1, sat_bits, tri_sharp_bits);
      decals_buf_.append(rd);

      const bool missing_required_bake = entry.uses_nodetree && entry.alpha_needs_gpu_bake &&
                                         alpha_slot < 0;
      const bool is_cutout = (p.flags0 & DECAL_FLAG0_ALPHA_CLIP) != 0 &&
                             p.size_opacity[3] > 1e-4f && !missing_required_bake;
      if (i < 63 || is_cutout) {
        /* Compute conservative world-space AABB of the decal box for fast per-object overlap. */
        float4x4 d2w;
        std::memcpy(&d2w, p.decal_to_world, sizeof(float4x4));
        const float3 hs = float3(
            p.size_opacity[0], p.size_opacity[1], p.size_opacity[2]) * 0.5f;
        float3 bmin(1e30f);
        float3 bmax(-1e30f);
        for (int cx = -1; cx <= 1; cx += 2) {
          for (int cy = -1; cy <= 1; cy += 2) {
            for (int cz = -1; cz <= 1; cz += 2) {
              const float3 corner = math::transform_point(
                  d2w, float3(float(cx) * hs.x, float(cy) * hs.y, float(cz) * hs.z));
              bmin = math::min(bmin, corner);
              bmax = math::max(bmax, corner);
            }
          }
        }
        const CutoutDecalBounds db{
            bmin, bmax, p.object_layer_mask, p.collection_bit, p.use_layer_mask, p.linking_mode, i};
        if (i < 63 && p.size_opacity[3] > 1e-4f) {
          all_decal_bounds_.push_back(db);
        }
        if (is_cutout) {
          if (cutout_head < 0) {
            cutout_head = i;
          }
          else {
            decals_buf_[prev_cutout_idx].filter_links.z = i;
          }
          prev_cutout_idx = i;
          cutout_bounds_.push_back(db);
        }
      }
    }
    if (decals_buf_.size() == 0) {
      RTDecalData dummy_d{};
      dummy_d.tex_ids0 = int4(-1, -1, -1, -1);
      dummy_d.tex_ids1 = int4(-1, 0, 0, 0);
      dummy_d.filter_links = int4(0, 0, -1, 0);
      dummy_d.counts_head = int4(0, -1, 0, 0);
      decals_buf_.append(dummy_d);
    }
    else {
      decals_buf_[0].counts_head.x = decal_count;
      decals_buf_[0].counts_head.y = cutout_head;
    }
  }

  if (needs_hit_buffers_ && pending_tri_reset_) {
    triangles_buf_.clear();
    mesh_tri_cache_.clear();
    triangles_full_upload_ = true;
    dirty_tri_ranges_.clear();
    reclaimable_tris_ = 0;
    pending_tri_reset_ = false;
  }

  /* Persist triangles_buf_ & mesh_tri_cache_ across frames; only initialize slot 0 if empty. */
  if (needs_hit_buffers_) {
    RTInstanceData dummy_inst{};
    dummy_inst.object_to_world = float4x4::identity();
    dummy_inst.normal_to_world = float4x4::identity();
    dummy_inst.fallback_albedo_roughness = float4(0.8f, 0.8f, 0.8f, 0.5f);
    instances_buf_.append(dummy_inst);

    if (triangles_buf_.size() == 0) {
      RTTriangleData dummy_tri{};
      dummy_tri.packed_normals_mat = uint4(pack_oct_snorm16(float3(0, 0, 1)),
                                           pack_oct_snorm16(float3(0, 0, 1)),
                                           pack_oct_snorm16(float3(0, 0, 1)),
                                           0u);
      dummy_tri.geom_normal_uv2 = float4(0, 0, 1, 0);
      dummy_tri.packed_uv01_tangent = uint4(0u, 0u, pack_oct_snorm16(float3(1, 0, 0)), 1u);
      triangles_buf_.append(dummy_tri);
      triangles_dirty_ = true;
      triangles_full_upload_ = true;
    }

    RTMaterialData dummy_mat{};
    dummy_mat.albedo_roughness = float4(0.8f, 0.8f, 0.8f, 0.5f);
    dummy_mat.emission_metallic = float4(0.0f);
    dummy_mat.tex_ids = int4(-1, -1, -1, -1);
    dummy_mat.uv_transform = float4(1.0f, 1.0f, 0.0f, 0.0f);
    dummy_mat.uv_transform_nrm = float4(1.0f, 1.0f, 0.0f, 0.0f);
    dummy_mat.uv_transform_alpha = float4(1.0f, 1.0f, 0.0f, 0.0f);
    dummy_mat.normal_params = float4(-1.0f, 1.0f, 0.0f, 0.0f);
    dummy_mat.alpha_params = float4(-1.0f, 0.5f, 1.0f, 3.0f);
    dummy_mat.uv_rot_base_nrm = float4(1.0f, 0.0f, 1.0f, 0.0f);
    dummy_mat.uv_rot_alpha = float4(1.0f, 0.0f, -1.0f, 0.0f);
    dummy_mat.triplanar_params0 = float4(0.0f);
    dummy_mat.triplanar_params1 = float4(0.0f, 0.0f, 0.0f, 1.0f);
    dummy_mat.triplanar_params2 = float4(1.0f, 0.0f, 1.0f, -1.0f);
    dummy_mat.color_ops = uint4(0u);
    materials_buf_.append(dummy_mat);
    frame_mat_em_images_.push_back(nullptr);
    frame_mat_em_str_images_.push_back(nullptr);

    RTMatColorOp dummy_op{};
    dummy_op.header = int4(0, 0, 0, -1);
    mat_ops_buf_.append(dummy_op);
  }
}

const RTSceneManager::EmissionTexGrid *RTSceneManager::get_emission_tex_grid(
    blender::Image *ima, const int flags) const
{
  if (ima == nullptr) {
    return nullptr;
  }
  blender::Image *orig_ima = DEG_get_original(ima);
  blender::Image *src_ima = orig_ima ? orig_ima : ima;
  void *lock = nullptr;
  ImBuf *ibuf = BKE_image_acquire_ibuf(src_ima, nullptr, &lock);
  if (ibuf == nullptr || ibuf->x <= 0 || ibuf->y <= 0) {
    if (ibuf != nullptr) {
      BKE_image_release_ibuf(src_ima, ibuf, lock);
    }
    return nullptr;
  }

  const int eff_flags = flags & 15;
  const uint64_t cache_key = (uint64_t(uint32_t(src_ima->id.session_uid)) << 4) |
                             uint64_t(eff_flags);
  EmissionTexGrid &entry = emissive_tex_cache_[cache_key];
  if (entry.ibuf_ptr == ibuf && entry.width == ibuf->x && entry.height == ibuf->y &&
      entry.max_luma.size() == size_t(EM_TEX_GRID_RES * EM_TEX_GRID_RES))
  {
    BKE_image_release_ibuf(src_ima, ibuf, lock);
    return &entry;
  }

  const int w = ibuf->x;
  const int h = ibuf->y;
  const int cells = EM_TEX_GRID_RES * EM_TEX_GRID_RES;
  entry.ibuf_ptr = ibuf;
  entry.width = w;
  entry.height = h;
  entry.global_max_luma = 0.0f;
  entry.max_luma.assign(cells, 0.0f);
  entry.avg_luma.assign(cells, 0.0f);
  std::vector<uint32_t> counts(cells, 0u);

  const float *fdata = ibuf->float_data();
  const uint8_t *bdata = ibuf->byte_data();
  const int channels = math::max(ibuf->channels, 1);
  const int step = math::max(1, math::max(w, h) / 1024);
  const bool use_luma = (eff_flags & 8) != 0;
  const int ch = eff_flags & 3;
  const bool inv = (eff_flags & 4) != 0;

  if (fdata != nullptr) {
    for (int y = 0; y < h; y += step) {
      const int gy = math::clamp((y * EM_TEX_GRID_RES) / h, 0, EM_TEX_GRID_RES - 1);
      const float *row = fdata + size_t(y) * size_t(w) * size_t(channels);
      for (int x = 0; x < w; x += step) {
        const float *px = row + size_t(x) * size_t(channels);
        const float r = math::max(px[0], 0.0f);
        const float g = (channels >= 2) ? math::max(px[1], 0.0f) : r;
        const float b = (channels >= 3) ? math::max(px[2], 0.0f) : r;
        const float a = (channels >= 4) ? math::max(px[3], 0.0f) : 1.0f;
        float val = use_luma ? (0.2126f * r + 0.7152f * g + 0.0722f * b) :
                               ((ch == 0) ? r : ((ch == 1) ? g : ((ch == 2) ? b : a)));
        if (inv) {
          val = math::max(1.0f - val, 0.0f);
        }
        const int gx = math::clamp((x * EM_TEX_GRID_RES) / w, 0, EM_TEX_GRID_RES - 1);
        const int idx = gy * EM_TEX_GRID_RES + gx;
        entry.max_luma[idx] = math::max(entry.max_luma[idx], val);
        entry.avg_luma[idx] += val;
        counts[idx]++;
        entry.global_max_luma = math::max(entry.global_max_luma, val);
      }
    }
  }
  else if (bdata != nullptr) {
    for (int y = 0; y < h; y += step) {
      const int gy = math::clamp((y * EM_TEX_GRID_RES) / h, 0, EM_TEX_GRID_RES - 1);
      const uint8_t *row = bdata + size_t(y) * size_t(w) * 4u;
      for (int x = 0; x < w; x += step) {
        const uint8_t *px = row + size_t(x) * 4u;
        const float r = srgb_byte_to_lin_fast(px[0]);
        const float g = srgb_byte_to_lin_fast(px[1]);
        const float b = srgb_byte_to_lin_fast(px[2]);
        const float a = float(px[3]) * (1.0f / 255.0f);
        float val = use_luma ? (0.2126f * r + 0.7152f * g + 0.0722f * b) :
                               ((ch == 0) ? r : ((ch == 1) ? g : ((ch == 2) ? b : a)));
        if (inv) {
          val = math::max(1.0f - val, 0.0f);
        }
        const int gx = math::clamp((x * EM_TEX_GRID_RES) / w, 0, EM_TEX_GRID_RES - 1);
        const int idx = gy * EM_TEX_GRID_RES + gx;
        entry.max_luma[idx] = math::max(entry.max_luma[idx], val);
        entry.avg_luma[idx] += val;
        counts[idx]++;
        entry.global_max_luma = math::max(entry.global_max_luma, val);
      }
    }
  }

  for (int i = 0; i < cells; i++) {
    if (counts[i] > 0u) {
      entry.avg_luma[i] /= float(counts[i]);
    }
  }

  BKE_image_release_ibuf(src_ima, ibuf, lock);
  return &entry;
}

RTMaterialData RTSceneManager::extract_material_data(
    const blender::Material *bl_mat,
    blender::Image *&r_em_image,
    blender::Image *&r_em_str_image,
    PersistentMaterialEntry *r_cache_out,
    std::vector<RTMatColorOp> *r_ops_out,
    std::vector<CachedMatTexRef> *r_op_aux_out) const
{
  r_em_image = nullptr;
  r_em_str_image = nullptr;
  if (r_ops_out != nullptr) {
    r_ops_out->clear();
  }
  if (r_op_aux_out != nullptr) {
    r_op_aux_out->clear();
  }
  RTMaterialData out{};
  out.albedo_roughness = float4(0.8f, 0.8f, 0.8f, 0.5f);
  out.emission_metallic = float4(0.0f);
  out.tex_ids = int4(-1, -1, -1, -1);
  out.uv_transform = float4(1.0f, 1.0f, 0.0f, 0.0f);
  out.uv_transform_nrm = float4(1.0f, 1.0f, 0.0f, 0.0f);
  out.uv_transform_alpha = float4(1.0f, 1.0f, 0.0f, 0.0f);
  out.normal_params = float4(-1.0f, 1.0f, 0.0f, 0.0f);
  out.alpha_params = float4(-1.0f, 0.5f, 1.0f, 3.0f);
  out.uv_rot_base_nrm = float4(1.0f, 0.0f, 1.0f, 0.0f);
  out.uv_rot_alpha = float4(1.0f, 0.0f, -1.0f, 0.0f);
  out.triplanar_params0 = float4(0.0f);
  out.triplanar_params1 = float4(0.0f, 0.0f, 0.0f, 1.0f);
  out.triplanar_params2 = float4(1.0f, 0.0f, 1.0f, -1.0f);
  out.color_ops = uint4(0u);
  if (bl_mat == nullptr) {
    return out;
  }

  std::unordered_map<int, CachedMatTexRef> slot_to_ref;

  out.albedo_roughness = float4(bl_mat->r, bl_mat->g, bl_mat->b, bl_mat->roughness);
  out.emission_metallic = float4(0.0f, 0.0f, 0.0f, bl_mat->metallic);

  const bool disable_decals = (bl_mat->decal_flag & MA_DECAL_DISABLE_RECEIVE) != 0;
  const bool opaque_shadow = (bl_mat->blend_flag & MA_BL_TRANSPARENT_SHADOW) == 0;
  auto finalize_mat = [&](RTMaterialData &md) -> RTMaterialData {
    const int cur_aflags = int(md.alpha_params.w + 0.5f);
    const bool is_refractive = (cur_aflags & 64) != 0;
    int extra_aflags = 0;
    if (disable_decals) {
      extra_aflags |= 8;
    }
    if (opaque_shadow && !is_refractive) {
      extra_aflags |= 16;
    }
    if (extra_aflags != 0) {
      md.alpha_params.w = float(cur_aflags | extra_aflags);
    }
    if (r_cache_out != nullptr) {
      auto lookup_ref = [&](int slot) -> CachedMatTexRef {
        if (slot < 0) {
          return {};
        }
        auto it = slot_to_ref.find(slot);
        return (it != slot_to_ref.end()) ? it->second : CachedMatTexRef{};
      };
      r_cache_out->data = md;
      r_cache_out->tex_base = lookup_ref(md.tex_ids.x);
      r_cache_out->tex_rough = lookup_ref(md.tex_ids.y);
      r_cache_out->tex_metal = lookup_ref(md.tex_ids.z);
      r_cache_out->tex_em = lookup_ref(md.tex_ids.w);
      r_cache_out->tex_nrm = lookup_ref(int(md.normal_params.x));
      r_cache_out->tex_alpha = lookup_ref(int(md.alpha_params.x));
      r_cache_out->tex_em_str = (md.uv_rot_alpha.z >= -0.5f) ?
                                    lookup_ref(int(md.uv_rot_alpha.z + 0.5f)) :
                                    CachedMatTexRef{};
      r_cache_out->tex_tri_height = (md.triplanar_params2.w >= -0.5f) ?
                                        lookup_ref(int(md.triplanar_params2.w + 0.5f)) :
                                        CachedMatTexRef{};
      r_cache_out->em_img = r_em_image;
      r_cache_out->em_str_img = r_em_str_image;
    }
    return md;
  };

  if (bl_mat->nodetree == nullptr) {
    return finalize_mat(out);
  }
  const bNodeTree &ntree = *bl_mat->nodetree;
  ntree.ensure_topology_cache();

  const bNode *active_output = nullptr;
  for (const bNode *node : ntree.all_nodes()) {
    if (node->type_legacy == SH_NODE_OUTPUT_MATERIAL && (node->flag & NODE_DO_OUTPUT)) {
      active_output = node;
      break;
    }
  }

  bool has_uv_transform = false;
  int base_map_type = 0;
  int nrm_map_type = 0;
  int alpha_map_type = 0;
  int rough_chan = 1;
  bool rough_chan_explicit = false;
  bool rough_invert = false;
  int met_chan = 0;

  /* Tier 0 fix: apply UV & Triplanar transforms directly into target `dst` (not outer `out`),
   * so Mix Shader / Add Shader branches preserve independent Mapping & Triplanar transforms. */
  auto apply_uv_transform = [&](RTMaterialData &target,
                                bool &target_has_uv,
                                const UpstreamTexInfo &ti) {
    if (!target_has_uv && ti.image != nullptr) {
      target.uv_transform = float4(ti.uv_scale.x, ti.uv_scale.y, ti.uv_offset.x, ti.uv_offset.y);
      target.uv_rot_base_nrm.x = std::cos(ti.uv_rot_z);
      target.uv_rot_base_nrm.y = std::sin(ti.uv_rot_z);
      base_map_type = ti.mapping_type & 3;
      /* Default normal & alpha mapping to base until overridden by dedicated Mapping nodes. */
      target.uv_transform_nrm = target.uv_transform;
      target.uv_rot_base_nrm.z = target.uv_rot_base_nrm.x;
      target.uv_rot_base_nrm.w = target.uv_rot_base_nrm.y;
      nrm_map_type = base_map_type;
      target.uv_transform_alpha = target.uv_transform;
      target.uv_rot_alpha.x = target.uv_rot_base_nrm.x;
      target.uv_rot_alpha.y = target.uv_rot_base_nrm.y;
      alpha_map_type = base_map_type;
      if (ti.is_triplanar) {
        const int tflags = 1 | ((ti.tri_space == 1) ? 2 : 0) | ((ti.tri_proj & 3) << 2) |
                           (ti.tri_anti_tile ? 16 : 0) | ((ti.tri_normal_blend == 1) ? 32 : 0) |
                           (ti.normal_is_dx ? 64 : 0);
        target.triplanar_params0 = float4(
            float(tflags), ti.tri_blend, ti.tri_tiling.z, ti.tri_offset.z);
        target.triplanar_params1 = float4(
            ti.tri_rotation.x, ti.tri_rotation.y, ti.tri_rotation.z, ti.tri_anti_scale);
        int h_slot = -1;
        if (ti.tri_height_image != nullptr) {
          h_slot = acquire_bindless_slot(inst_, ti.tri_height_image, true);
          if (h_slot >= 0 && r_cache_out != nullptr) {
            slot_to_ref[h_slot] = {ti.tri_height_image, true};
          }
        }
        target.triplanar_params2 = float4(
            ti.tri_anti_jitter, ti.tri_height_contrast, ti.tri_height_mul, float(h_slot));
      }
      target_has_uv = true;
    }
    else if (ti.is_triplanar && ti.normal_is_dx &&
             (int(target.triplanar_params0.x + 0.5f) & 1) != 0)
    {
      target.triplanar_params0.x = float(int(target.triplanar_params0.x + 0.5f) | 64);
    }
  };

  auto extract_socket_tex = [&](RTMaterialData &target,
                                bool &target_has_uv,
                                const bNode *node,
                                const UString sock_name,
                                UpstreamTexInfo &r_ti) {
    const bNodeSocket *sock = bke::node_find_socket(*const_cast<bNode *>(node), SOCK_IN, sock_name);
    if (!sock || !sock->link) {
      return -1;
    }
    if (!find_upstream_image_texture(sock, 0, r_ti) || !r_ti.image) {
      return -1;
    }
    apply_uv_transform(target, target_has_uv, r_ti);
    const int slot = acquire_bindless_slot(inst_, r_ti.image, r_ti.repeat);
    if (slot >= 0 && r_cache_out != nullptr) {
      slot_to_ref[slot] = {r_ti.image, r_ti.repeat};
    }
    return slot;
  };

  auto socket_multiplied_by_zero = [&](const bNodeSocket *sock, const bNode *outer_group) -> bool {
    if (!sock || !sock->link || !sock->link->fromnode) {
      return false;
    }
    const bNode *from = sock->link->fromnode;
    if (from->type_legacy == SH_NODE_MIX && from->storage != nullptr) {
      const auto *mix_data = static_cast<const NodeShaderMix *>(from->storage);
      if (mix_data->data_type == SOCK_RGBA && mix_data->blend_type == MA_RAMP_MULT) {
        float fac = 1.0f;
        eval_socket_float(
            bke::node_find_socket(*const_cast<bNode *>(from), SOCK_IN, "Factor_Float"_ustr),
            0,
            outer_group,
            fac);
        if (fac >= 0.999f) {
          const bNodeSocket *sa = bke::node_find_socket(
              *const_cast<bNode *>(from), SOCK_IN, "A_Color"_ustr);
          const bNodeSocket *sb = bke::node_find_socket(
              *const_cast<bNode *>(from), SOCK_IN, "B_Color"_ustr);
          float4 ca(1.0f), cb(1.0f);
          if (sa && !sa->link && eval_socket_rgba(sa, 0, outer_group, ca) &&
              (ca.x + ca.y + ca.z) <= 1e-5f)
          {
            return true;
          }
          if (sb && !sb->link && eval_socket_rgba(sb, 0, outer_group, cb) &&
              (cb.x + cb.y + cb.z) <= 1e-5f)
          {
            return true;
          }
        }
      }
    }
    if (from->type_legacy == SH_NODE_MATH && int(from->custom1) == NODE_MATH_MULTIPLY) {
      for (const bNodeSocket *in_s : from->input_sockets()) {
        float v = 1.0f;
        if (!in_s->link && eval_socket_float(in_s, 0, outer_group, v) && std::abs(v) <= 1e-6f) {
          return true;
        }
      }
    }
    return false;
  };

  struct BranchOps {
    std::vector<RTMatColorOp> ops;
    std::vector<CachedMatTexRef> aux;
    uint8_t base_op_count = 0;
    uint8_t rough_op_count = 0;
    uint8_t metal_op_count = 0;
  };

  std::function<bool(const bNode *,
                     int,
                     const bNode *,
                     RTMaterialData &,
                     blender::Image *&,
                     blender::Image *&,
                     BranchOps &)>
      extract_from_node;
  extract_from_node = [&](const bNode *node,
                          int depth,
                          const bNode *outer_group,
                          RTMaterialData &dst,
                          blender::Image *&dst_em_img,
                          blender::Image *&dst_em_str_img,
                          BranchOps &dst_ops) -> bool {
    if (!node || depth > 4) {
      return false;
    }
    if (node->type_legacy == SH_NODE_MIX_SHADER || node->type_legacy == SH_NODE_ADD_SHADER) {
      const bNodeSocket *s1 = bke::node_find_socket(
          *const_cast<bNode *>(node), SOCK_IN, "Shader"_ustr);
      const bNodeSocket *s2 = bke::node_find_socket(
          *const_cast<bNode *>(node), SOCK_IN, "Shader_001"_ustr);
      if (!s2) {
        int found = 0;
        for (const bNodeSocket *in_s : node->input_sockets()) {
          if (in_s->type == SOCK_SHADER) {
            if (found == 1) {
              s2 = in_s;
              break;
            }
            found++;
          }
        }
      }
      if (node->type_legacy == SH_NODE_MIX_SHADER) {
        const bool s1_transp = s1 && s1->link && s1->link->fromnode &&
                               s1->link->fromnode->type_legacy == SH_NODE_BSDF_TRANSPARENT;
        const bool s2_transp = s2 && s2->link && s2->link->fromnode &&
                               s2->link->fromnode->type_legacy == SH_NODE_BSDF_TRANSPARENT;
        if (s1_transp != s2_transp) {
          const bNodeSocket *solid = s1_transp ? s2 : s1;
          if (solid && solid->link && solid->link->fromnode) {
            extract_from_node(solid->link->fromnode,
                              depth + 1,
                              outer_group,
                              dst,
                              dst_em_img,
                              dst_em_str_img,
                              dst_ops);
          }
          const bNodeSocket *fac_sock = bke::node_find_socket(
              *const_cast<bNode *>(node), SOCK_IN, "Fac"_ustr);
          UpstreamTexInfo a_ti{};
          int a_id = extract_socket_tex(dst, has_uv_transform, node, "Fac"_ustr, a_ti);
          if (a_id >= 0) {
            const int ac = (a_ti.channel >= 0) ? a_ti.channel : 0;
            const bool inv = s2_transp ? !a_ti.invert : a_ti.invert;
            const float eff_cutoff = s2_transp ? (1.0f - a_ti.alpha_cutoff) : a_ti.alpha_cutoff;
            const int aflags = (ac & 3) | (inv ? 4 : 0) | (a_ti.has_alpha_cutoff ? 32 : 0);
            const float a_scale = (!a_ti.has_alpha_cutoff && !inv) ?
                                      eval_tex_alpha_scale(fac_sock, 0, outer_group) :
                                      1.0f;
            dst.alpha_params = float4(
                float(a_id), eff_cutoff, math::clamp(a_scale, 0.0f, 1.0f), float(aflags));
            dst.uv_transform_alpha = float4(
                a_ti.uv_scale.x, a_ti.uv_scale.y, a_ti.uv_offset.x, a_ti.uv_offset.y);
            dst.uv_rot_alpha.x = std::cos(a_ti.uv_rot_z);
            dst.uv_rot_alpha.y = std::sin(a_ti.uv_rot_z);
            alpha_map_type = a_ti.mapping_type & 3;
            dst.normal_params.w = float(
                (base_map_type & 3) | ((nrm_map_type & 3) << 2) | ((alpha_map_type & 3) << 4));
          }
          else {
            float fac = 0.5f;
            eval_socket_float(fac_sock, 0, outer_group, fac);
            fac = math::clamp(fac, 0.0f, 1.0f);
            const float opacity = s2_transp ? (1.0f - fac) : fac;
            dst.alpha_params.z = math::clamp(dst.alpha_params.z * opacity, 0.0f, 1.0f);
          }
          return true;
        }
      }
      RTMaterialData m1 = dst;
      RTMaterialData m2 = dst;
      blender::Image *em1 = nullptr;
      blender::Image *em2 = nullptr;
      blender::Image *ems1 = nullptr;
      blender::Image *ems2 = nullptr;
      BranchOps ops1{};
      BranchOps ops2{};
      m1.emission_metallic.x = m1.emission_metallic.y = m1.emission_metallic.z = 0.0f;
      m2.emission_metallic.x = m2.emission_metallic.y = m2.emission_metallic.z = 0.0f;
      m1.uv_rot_alpha.z = -1.0f;
      m1.uv_rot_alpha.w = 0.0f;
      m2.uv_rot_alpha.z = -1.0f;
      m2.uv_rot_alpha.w = 0.0f;
      const bool saved_has_uv = has_uv_transform;
      has_uv_transform = false;
      const bool ok1 = s1 && s1->link && s1->link->fromnode &&
                       extract_from_node(
                           s1->link->fromnode, depth + 1, outer_group, m1, em1, ems1, ops1);
      has_uv_transform = false;
      const bool ok2 = s2 && s2->link && s2->link->fromnode &&
                       extract_from_node(
                           s2->link->fromnode, depth + 1, outer_group, m2, em2, ems2, ops2);
      has_uv_transform = saved_has_uv || ok1 || ok2;
      if (!ok1 && !ok2) {
        return false;
      }
      if (ok1 && !ok2) {
        dst = m1;
        dst_em_img = em1;
        dst_em_str_img = ems1;
        dst_ops = std::move(ops1);
        return true;
      }
      if (!ok1 && ok2) {
        dst = m2;
        dst_em_img = em2;
        dst_em_str_img = ems2;
        dst_ops = std::move(ops2);
        return true;
      }
      if (node->type_legacy == SH_NODE_ADD_SHADER) {
        const bool m1_pure_em = (m1.albedo_roughness.x + m1.albedo_roughness.y +
                                 m1.albedo_roughness.z) < 1e-4f &&
                                m1.tex_ids.x < 0;
        dst = m1_pure_em ? m2 : m1;
        dst_em_img = m1_pure_em ? em2 : em1;
        dst_em_str_img = m1_pure_em ? ems2 : ems1;
        dst_ops = std::move(m1_pure_em ? ops2 : ops1);
        dst.emission_metallic.x = m1.emission_metallic.x + m2.emission_metallic.x;
        dst.emission_metallic.y = m1.emission_metallic.y + m2.emission_metallic.y;
        dst.emission_metallic.z = m1.emission_metallic.z + m2.emission_metallic.z;
        if (dst.tex_ids.w < 0) {
          dst.tex_ids.w = (m1.tex_ids.w >= 0) ? m1.tex_ids.w : m2.tex_ids.w;
          dst_em_img = (m1.tex_ids.w >= 0) ? em1 : em2;
        }
        if (dst.uv_rot_alpha.z < -0.5f) {
          if (m1.uv_rot_alpha.z >= -0.5f) {
            dst.uv_rot_alpha.z = m1.uv_rot_alpha.z;
            dst.uv_rot_alpha.w = m1.uv_rot_alpha.w;
            dst_em_str_img = ems1;
          }
          else if (m2.uv_rot_alpha.z >= -0.5f) {
            dst.uv_rot_alpha.z = m2.uv_rot_alpha.z;
            dst.uv_rot_alpha.w = m2.uv_rot_alpha.w;
            dst_em_str_img = ems2;
          }
        }
      }
      else {
        float fac = 0.5f;
        const bNodeSocket *fac_sock = bke::node_find_socket(
            *const_cast<bNode *>(node), SOCK_IN, "Fac"_ustr);
        eval_socket_float(fac_sock, 0, outer_group, fac);
        fac = math::clamp(fac, 0.0f, 1.0f);
        const bool pick_m2 = (fac >= 0.5f);
        dst = pick_m2 ? m2 : m1;
        dst_em_img = pick_m2 ? em2 : em1;
        dst_em_str_img = pick_m2 ? ems2 : ems1;
        dst_ops = std::move(pick_m2 ? ops2 : ops1);
        dst.albedo_roughness = math::interpolate(m1.albedo_roughness, m2.albedo_roughness, fac);
        dst.emission_metallic = math::interpolate(
            m1.emission_metallic, m2.emission_metallic, fac);
        if (dst.tex_ids.w < 0) {
          dst.tex_ids.w = (m2.tex_ids.w >= 0) ? m2.tex_ids.w : m1.tex_ids.w;
          dst_em_img = (m2.tex_ids.w >= 0) ? em2 : em1;
        }
        if (dst.uv_rot_alpha.z < -0.5f) {
          if (m2.uv_rot_alpha.z >= -0.5f) {
            dst.uv_rot_alpha.z = m2.uv_rot_alpha.z;
            dst.uv_rot_alpha.w = m2.uv_rot_alpha.w;
            dst_em_str_img = ems2;
          }
          else if (m1.uv_rot_alpha.z >= -0.5f) {
            dst.uv_rot_alpha.z = m1.uv_rot_alpha.z;
            dst.uv_rot_alpha.w = m1.uv_rot_alpha.w;
            dst_em_str_img = ems1;
          }
        }
      }
      return true;
    }
    if (node->is_group() && node->id != nullptr) {
      const bNodeTree *sub = reinterpret_cast<const bNodeTree *>(node->id);
      sub->ensure_topology_cache();
      for (const bNode *sn : sub->all_nodes()) {
        if (sn->is_group_output()) {
          const bNodeSocket *surf = bke::node_find_socket(
              *const_cast<bNode *>(sn), SOCK_IN, "Surface"_ustr);
          if (!surf) {
            surf = bke::node_find_enabled_socket(*const_cast<bNode *>(sn), SOCK_IN, "Surface");
          }
          if (!surf) {
            for (const bNodeSocket *in_s : sn->input_sockets()) {
              if (in_s->type == SOCK_SHADER && in_s->link && in_s->link->fromnode) {
                surf = in_s;
                break;
              }
            }
          }
          if (surf && surf->link && surf->link->fromnode) {
            if (extract_from_node(surf->link->fromnode,
                                  depth + 1,
                                  node,
                                  dst,
                                  dst_em_img,
                                  dst_em_str_img,
                                  dst_ops))
            {
              return true;
            }
          }
        }
      }
      return false;
    }
    if (node->type_legacy == SH_NODE_BSDF_PRINCIPLED) {
      dst_ops = {};
      auto append_channel_ops = [&](const UString sock_name, uint32_t &r_packed_range, uint8_t &r_cnt) {
        r_packed_range = 0u;
        r_cnt = 0u;
        if (r_ops_out == nullptr) {
          return;
        }
        const bNodeSocket *s = bke::node_find_socket(
            *const_cast<bNode *>(node), SOCK_IN, sock_name);
        if (!s || !s->link) {
          return;
        }
        std::vector<RTMatColorOp> local_ops;
        std::vector<std::pair<blender::Image *, bool>> local_refs;
        if (extract_socket_color_ops(inst_, s, 0, outer_group, local_ops, local_refs) &&
            !local_ops.empty())
        {
          const uint32_t base_off = uint32_t(dst_ops.ops.size());
          const uint32_t cnt = uint32_t(math::min<size_t>(local_ops.size(), 12u));
          for (uint32_t oi = 0; oi < cnt; oi++) {
            dst_ops.ops.push_back(local_ops[oi]);
            dst_ops.aux.push_back({local_refs[oi].first, local_refs[oi].second});
          }
          r_packed_range = (base_off << 8u) | cnt;
          r_cnt = uint8_t(cnt);
        }
      };

      float4 bc = dst.albedo_roughness;
      if (eval_socket_rgba(
              bke::node_find_socket(*const_cast<bNode *>(node), SOCK_IN, "Base Color"_ustr),
              0,
              outer_group,
              bc))
      {
        dst.albedo_roughness.x = bc.x;
        dst.albedo_roughness.y = bc.y;
        dst.albedo_roughness.z = bc.z;
      }
      UpstreamTexInfo bc_ti{};
      int bc_id = extract_socket_tex(dst, has_uv_transform, node, "Base Color"_ustr, bc_ti);
      if (bc_id >= 0) {
        dst.tex_ids.x = bc_id;
        dst.albedo_roughness.x = 1.0f;
        dst.albedo_roughness.y = 1.0f;
        dst.albedo_roughness.z = 1.0f;
        uint8_t bc_cnt = 0;
        append_channel_ops("Base Color"_ustr, dst.color_ops.x, bc_cnt);
        dst_ops.base_op_count = bc_cnt;
      }

      float rough = dst.albedo_roughness.w;
      if (eval_socket_float(
              bke::node_find_socket(*const_cast<bNode *>(node), SOCK_IN, "Roughness"_ustr),
              0,
              outer_group,
              rough))
      {
        dst.albedo_roughness.w = math::clamp(rough, 0.0f, 1.0f);
      }
      UpstreamTexInfo r_ti{};
      int r_id = extract_socket_tex(dst, has_uv_transform, node, "Roughness"_ustr, r_ti);
      if (r_id >= 0) {
        dst.tex_ids.y = r_id;
        rough_invert = r_ti.invert;
        rough_chan = (r_ti.channel >= 0) ? r_ti.channel : 0;
        rough_chan_explicit = true;
        uint8_t r_cnt = 0;
        append_channel_ops("Roughness"_ustr, dst.color_ops.y, r_cnt);
        if (r_cnt > 0) {
          /* Invert op is already included inside the color_ops chain; avoid double invert. */
          rough_invert = false;
        }
        dst_ops.rough_op_count = r_cnt;
      }

      float met = dst.emission_metallic.w;
      if (eval_socket_float(
              bke::node_find_socket(*const_cast<bNode *>(node), SOCK_IN, "Metallic"_ustr),
              0,
              outer_group,
              met))
      {
        dst.emission_metallic.w = math::clamp(met, 0.0f, 1.0f);
      }
      UpstreamTexInfo m_ti{};
      int m_id = extract_socket_tex(dst, has_uv_transform, node, "Metallic"_ustr, m_ti);
      if (m_id >= 0) {
        dst.tex_ids.z = m_id;
        met_chan = (m_ti.channel >= 0) ? m_ti.channel : 0;
        uint8_t m_cnt = 0;
        append_channel_ops("Metallic"_ustr, dst.color_ops.z, m_cnt);
        dst_ops.metal_op_count = m_cnt;
      }

      float4 em_col(0.0f);
      float em_str = 0.0f;
      const bNodeSocket *em_col_sock = bke::node_find_socket(
          *const_cast<bNode *>(node), SOCK_IN, "Emission Color"_ustr);
      const bNodeSocket *em_str_sock = bke::node_find_socket(
          *const_cast<bNode *>(node), SOCK_IN, "Emission Strength"_ustr);
      eval_socket_rgba(em_col_sock, 0, outer_group, em_col);
      UpstreamTexInfo es_ti{};
      int es_id = extract_socket_tex(dst, has_uv_transform, node, "Emission Strength"_ustr, es_ti);
      eval_socket_float(em_str_sock, 0, outer_group, em_str, es_id >= 0);
      em_str = math::max(em_str, 0.0f);
      if (em_str > 0.0f && !socket_multiplied_by_zero(em_col_sock, outer_group) &&
          !socket_multiplied_by_zero(em_str_sock, outer_group))
      {
        UpstreamTexInfo e_ti{};
        int e_id = extract_socket_tex(dst, has_uv_transform, node, "Emission Color"_ustr, e_ti);
        if (e_id >= 0) {
          dst.tex_ids.w = e_id;
          dst_em_img = e_ti.image;
          dst.emission_metallic.x = em_str;
          dst.emission_metallic.y = em_str;
          dst.emission_metallic.z = em_str;
        }
        else {
          dst.tex_ids.w = -1;
          dst_em_img = nullptr;
          dst.emission_metallic.x = math::max(em_col.x, 0.0f) * em_str;
          dst.emission_metallic.y = math::max(em_col.y, 0.0f) * em_str;
          dst.emission_metallic.z = math::max(em_col.z, 0.0f) * em_str;
        }
        if (es_id >= 0) {
          const int es_flags = ((es_ti.channel >= 0) ? (es_ti.channel & 3) : 8) |
                               (es_ti.invert ? 4 : 0);
          dst.uv_rot_alpha.z = float(es_id);
          dst.uv_rot_alpha.w = float(es_flags);
          dst_em_str_img = es_ti.image;
        }
        else {
          dst.uv_rot_alpha.z = -1.0f;
          dst.uv_rot_alpha.w = 0.0f;
          dst_em_str_img = nullptr;
        }
      }
      else {
        dst.tex_ids.w = -1;
        dst_em_img = nullptr;
        dst.uv_rot_alpha.z = -1.0f;
        dst.uv_rot_alpha.w = 0.0f;
        dst_em_str_img = nullptr;
        dst.emission_metallic.x = 0.0f;
        dst.emission_metallic.y = 0.0f;
        dst.emission_metallic.z = 0.0f;
      }

      UpstreamTexInfo n_ti{};
      int n_id = extract_socket_tex(dst, has_uv_transform, node, "Normal"_ustr, n_ti);
      bool nrm_is_dx = false;
      if (n_id >= 0) {
        dst.normal_params.x = float(n_id);
        dst.normal_params.y = n_ti.normal_strength;
        dst.uv_transform_nrm = float4(
            n_ti.uv_scale.x, n_ti.uv_scale.y, n_ti.uv_offset.x, n_ti.uv_offset.y);
        dst.uv_rot_base_nrm.z = std::cos(n_ti.uv_rot_z);
        dst.uv_rot_base_nrm.w = std::sin(n_ti.uv_rot_z);
        nrm_map_type = n_ti.mapping_type & 3;
        nrm_is_dx = n_ti.normal_is_dx;
      }

      float trans_w = 0.0f;
      if (eval_socket_float(
              bke::node_find_socket(*const_cast<bNode *>(node), SOCK_IN, "Transmission Weight"_ustr),
              0,
              outer_group,
              trans_w))
      {
        trans_w = math::clamp(trans_w, 0.0f, 1.0f);
      }

      const bNodeSocket *alpha_sock = bke::node_find_socket(
          *const_cast<bNode *>(node), SOCK_IN, "Alpha"_ustr);
      UpstreamTexInfo a_ti{};
      int a_id = extract_socket_tex(dst, has_uv_transform, node, "Alpha"_ustr, a_ti);
      if (a_id >= 0) {
        const int ac = (a_ti.channel >= 0) ? a_ti.channel : 0;
        int aflags = (ac & 3) | (a_ti.invert ? 4 : 0) | (a_ti.has_alpha_cutoff ? 32 : 0) |
                     ((trans_w > 0.5f) ? 64 : 0);
        float a_scale = (!a_ti.has_alpha_cutoff && !a_ti.invert) ?
                            eval_tex_alpha_scale(alpha_sock, 0, outer_group) :
                            1.0f;
        if (trans_w > 0.05f) {
          a_scale *= math::clamp(1.0f - trans_w * 0.88f, 0.06f, 1.0f);
        }
        dst.alpha_params = float4(
            float(a_id), a_ti.alpha_cutoff, math::clamp(a_scale, 0.0f, 1.0f), float(aflags));
        dst.uv_transform_alpha = float4(
            a_ti.uv_scale.x, a_ti.uv_scale.y, a_ti.uv_offset.x, a_ti.uv_offset.y);
        dst.uv_rot_alpha.x = std::cos(a_ti.uv_rot_z);
        dst.uv_rot_alpha.y = std::sin(a_ti.uv_rot_z);
        alpha_map_type = a_ti.mapping_type & 3;
      }
      else {
        float alpha_const = 1.0f;
        if (eval_socket_float(alpha_sock, 0, outer_group, alpha_const)) {
          alpha_const = math::clamp(alpha_const, 0.0f, 1.0f);
        }
        if (trans_w > 0.05f) {
          alpha_const *= math::clamp(1.0f - trans_w * 0.88f, 0.06f, 1.0f);
        }
        dst.alpha_params.z = alpha_const;
        if (trans_w > 0.5f) {
          dst.alpha_params.w = float(int(dst.alpha_params.w + 0.5f) | 64);
        }
      }

      const int rc = rough_chan_explicit ? (rough_chan & 3) : 0;
      const int packed_flags = rc | (rough_invert ? 4 : 0) | ((met_chan & 3) << 3) |
                               (nrm_is_dx ? 32 : 0);
      dst.normal_params.z = float(packed_flags);
      dst.normal_params.w = float(
          (base_map_type & 3) | ((nrm_map_type & 3) << 2) | ((alpha_map_type & 3) << 4));
      return true;
    }
    if (node->type_legacy == SH_NODE_EMISSION) {
      float4 em_col(1.0f);
      float em_str = 1.0f;
      const bNodeSocket *em_col_sock = bke::node_find_socket(
          *const_cast<bNode *>(node), SOCK_IN, "Color"_ustr);
      const bNodeSocket *em_str_sock = bke::node_find_socket(
          *const_cast<bNode *>(node), SOCK_IN, "Strength"_ustr);
      eval_socket_rgba(em_col_sock, 0, outer_group, em_col);
      UpstreamTexInfo es_ti{};
      int es_id = extract_socket_tex(dst, has_uv_transform, node, "Strength"_ustr, es_ti);
      eval_socket_float(em_str_sock, 0, outer_group, em_str, es_id >= 0);
      em_str = math::max(em_str, 0.0f);
      dst.albedo_roughness = float4(0.0f, 0.0f, 0.0f, 1.0f);
      if (em_str > 0.0f && !socket_multiplied_by_zero(em_col_sock, outer_group) &&
          !socket_multiplied_by_zero(em_str_sock, outer_group))
      {
        UpstreamTexInfo e_ti{};
        int e_id = extract_socket_tex(dst, has_uv_transform, node, "Color"_ustr, e_ti);
        if (e_id >= 0) {
          dst.tex_ids.w = e_id;
          dst_em_img = e_ti.image;
          dst.emission_metallic = float4(em_str, em_str, em_str, 0.0f);
        }
        else {
          dst.tex_ids.w = -1;
          dst_em_img = nullptr;
          dst.emission_metallic = float4(math::max(em_col.x, 0.0f) * em_str,
                                         math::max(em_col.y, 0.0f) * em_str,
                                         math::max(em_col.z, 0.0f) * em_str,
                                         0.0f);
        }
        if (es_id >= 0) {
          const int es_flags = ((es_ti.channel >= 0) ? (es_ti.channel & 3) : 8) |
                               (es_ti.invert ? 4 : 0);
          dst.uv_rot_alpha.z = float(es_id);
          dst.uv_rot_alpha.w = float(es_flags);
          dst_em_str_img = es_ti.image;
        }
        else {
          dst.uv_rot_alpha.z = -1.0f;
          dst.uv_rot_alpha.w = 0.0f;
          dst_em_str_img = nullptr;
        }
      }
      else {
        dst.tex_ids.w = -1;
        dst_em_img = nullptr;
        dst.uv_rot_alpha.z = -1.0f;
        dst.uv_rot_alpha.w = 0.0f;
        dst_em_str_img = nullptr;
        dst.emission_metallic = float4(0.0f);
      }
      dst.normal_params.w = float(base_map_type & 3);
      return true;
    }
    if (node->type_legacy == SH_NODE_BSDF_TRANSPARENT) {
      dst.albedo_roughness = float4(1.0f, 1.0f, 1.0f, 0.0f);
      dst.emission_metallic = float4(0.0f);
      dst.alpha_params = float4(-1.0f, 0.5f, 0.0f, 3.0f);
      dst.normal_params.w = float(base_map_type & 3);
      return true;
    }
    if (node->type_legacy == SH_NODE_BSDF_GLASS || node->type_legacy == SH_NODE_BSDF_REFRACTION) {
      float4 bc(1.0f);
      if (eval_socket_rgba(
              bke::node_find_socket(*const_cast<bNode *>(node), SOCK_IN, "Color"_ustr),
              0,
              outer_group,
              bc))
      {
        dst.albedo_roughness.x = bc.x;
        dst.albedo_roughness.y = bc.y;
        dst.albedo_roughness.z = bc.z;
      }
      UpstreamTexInfo bc_ti{};
      int bc_id = extract_socket_tex(dst, has_uv_transform, node, "Color"_ustr, bc_ti);
      if (bc_id >= 0) {
        dst.tex_ids.x = bc_id;
        dst.albedo_roughness.x = 1.0f;
        dst.albedo_roughness.y = 1.0f;
        dst.albedo_roughness.z = 1.0f;
      }
      float rough = 0.05f;
      if (eval_socket_float(
              bke::node_find_socket(*const_cast<bNode *>(node), SOCK_IN, "Roughness"_ustr),
              0,
              outer_group,
              rough))
      {
        dst.albedo_roughness.w = math::clamp(rough, 0.0f, 1.0f);
      }
      else {
        dst.albedo_roughness.w = 0.05f;
      }
      dst.emission_metallic = float4(0.0f);
      /* Low shadow opacity (90% light transmission) + bit 64 refractive flag (skips RTAO). */
      dst.alpha_params = float4(-1.0f, 0.5f, 0.10f, float(3 | 64));
      dst.normal_params.w = float(base_map_type & 3);
      return true;
    }
    if (node->type_legacy == SH_NODE_BSDF_TRANSLUCENT) {
      float4 bc(0.8f);
      if (eval_socket_rgba(
              bke::node_find_socket(*const_cast<bNode *>(node), SOCK_IN, "Color"_ustr),
              0,
              outer_group,
              bc))
      {
        dst.albedo_roughness.x = bc.x;
        dst.albedo_roughness.y = bc.y;
        dst.albedo_roughness.z = bc.z;
      }
      UpstreamTexInfo bc_ti{};
      int bc_id = extract_socket_tex(dst, has_uv_transform, node, "Color"_ustr, bc_ti);
      if (bc_id >= 0) {
        dst.tex_ids.x = bc_id;
        dst.albedo_roughness.x = 1.0f;
        dst.albedo_roughness.y = 1.0f;
        dst.albedo_roughness.z = 1.0f;
      }
      dst.albedo_roughness.w = 0.8f;
      dst.emission_metallic = float4(0.0f);
      dst.alpha_params = float4(-1.0f, 0.5f, 0.65f, 3.0f);
      dst.normal_params.w = float(base_map_type & 3);
      return true;
    }
    if (node->type_legacy == SH_NODE_BSDF_DIFFUSE || node->type_legacy == SH_NODE_BSDF_GLOSSY) {
      float4 bc = dst.albedo_roughness;
      if (eval_socket_rgba(
              bke::node_find_socket(*const_cast<bNode *>(node), SOCK_IN, "Color"_ustr),
              0,
              outer_group,
              bc))
      {
        dst.albedo_roughness.x = bc.x;
        dst.albedo_roughness.y = bc.y;
        dst.albedo_roughness.z = bc.z;
      }
      UpstreamTexInfo bc_ti{};
      int bc_id = extract_socket_tex(dst, has_uv_transform, node, "Color"_ustr, bc_ti);
      if (bc_id >= 0) {
        dst.tex_ids.x = bc_id;
        dst.albedo_roughness.x = 1.0f;
        dst.albedo_roughness.y = 1.0f;
        dst.albedo_roughness.z = 1.0f;
      }
      float rough = dst.albedo_roughness.w;
      if (eval_socket_float(
              bke::node_find_socket(*const_cast<bNode *>(node), SOCK_IN, "Roughness"_ustr),
              0,
              outer_group,
              rough))
      {
        dst.albedo_roughness.w = math::clamp(rough, 0.0f, 1.0f);
      }
      dst.emission_metallic.w = (node->type_legacy == SH_NODE_BSDF_GLOSSY) ? 1.0f : 0.0f;
      dst.normal_params.w = float(base_map_type & 3);
      return true;
    }
    return false;
  };

  auto commit_branch_ops = [&](const BranchOps &bops, RTMaterialData &md) {
    md.color_ops.x = 0u;
    md.color_ops.y = 0u;
    md.color_ops.z = 0u;
    if (r_cache_out != nullptr) {
      r_cache_out->base_op_count = bops.base_op_count;
      r_cache_out->rough_op_count = bops.rough_op_count;
      r_cache_out->metal_op_count = bops.metal_op_count;
    }
    if (r_ops_out != nullptr && !bops.ops.empty()) {
      const uint32_t base_off = uint32_t(r_ops_out->size());
      r_ops_out->insert(r_ops_out->end(), bops.ops.begin(), bops.ops.end());
      if (r_op_aux_out != nullptr) {
        r_op_aux_out->insert(r_op_aux_out->end(), bops.aux.begin(), bops.aux.end());
      }
      uint32_t cursor = base_off;
      if (bops.base_op_count > 0) {
        md.color_ops.x = (cursor << 8u) | uint32_t(bops.base_op_count);
        cursor += uint32_t(bops.base_op_count);
      }
      if (bops.rough_op_count > 0) {
        md.color_ops.y = (cursor << 8u) | uint32_t(bops.rough_op_count);
        cursor += uint32_t(bops.rough_op_count);
      }
      if (bops.metal_op_count > 0) {
        md.color_ops.z = (cursor << 8u) | uint32_t(bops.metal_op_count);
      }
    }
  };

  if (active_output) {
    const bNodeSocket *surf = bke::node_find_socket(
        *const_cast<bNode *>(active_output), SOCK_IN, "Surface"_ustr);
    if (surf && surf->link && surf->link->fromnode) {
      BranchOps top_ops{};
      if (extract_from_node(
              surf->link->fromnode, 0, nullptr, out, r_em_image, r_em_str_image, top_ops))
      {
        commit_branch_ops(top_ops, out);
        return finalize_mat(out);
      }
    }
  }

  for (const bNode *node : ntree.all_nodes()) {
    BranchOps top_ops{};
    if (extract_from_node(node, 0, nullptr, out, r_em_image, r_em_str_image, top_ops)) {
      commit_branch_ops(top_ops, out);
      return finalize_mat(out);
    }
  }
  return finalize_mat(out);
}

void RTSceneManager::apply_baked_entry_to_mat(const RTBakedMaterialEntry &entry,
                                              const bool disable_decals,
                                              const bool opaque_shadow,
                                              RTMaterialData &r_md) const
{
  gpu::Texture *alb_tx = entry.albedo_alpha_tx;
  gpu::Texture *nrm_tx = entry.normal_rm_tx;
  gpu::Texture *em_tx = entry.emission_tx;
  if (alb_tx == nullptr || nrm_tx == nullptr) {
    return;
  }
  const int alb_slot = GPU_bindless_texture_register(alb_tx, true);
  const int nrm_slot = GPU_bindless_texture_register(nrm_tx, true);
  const int em_slot = (entry.has_emission && em_tx != nullptr) ?
                          GPU_bindless_texture_register(em_tx, true) :
                          -1;
  if (alb_slot < 0 || nrm_slot < 0) {
    return;
  }

  r_md.albedo_roughness = float4(1.0f, 1.0f, 1.0f, 0.5f);
  r_md.emission_metallic = (em_slot >= 0) ? float4(1.0f, 1.0f, 1.0f, 0.0f) : float4(0.0f);
  r_md.tex_ids = int4(alb_slot, nrm_slot, nrm_slot, em_slot);
  r_md.uv_transform = float4(1.0f, 1.0f, 0.0f, 0.0f);
  r_md.uv_transform_nrm = float4(1.0f, 1.0f, 0.0f, 0.0f);
  r_md.uv_transform_alpha = float4(1.0f, 1.0f, 0.0f, 0.0f);
  r_md.uv_rot_base_nrm = float4(1.0f, 0.0f, 1.0f, 0.0f);
  r_md.uv_rot_alpha = float4(1.0f, 0.0f, -1.0f, 0.0f);
  r_md.normal_params = float4(float(nrm_slot), 1.0f, 0.0f, 0.0f);
  int aflags = 3 | (disable_decals ? 8 : 0) | (opaque_shadow ? 16 : 0);
  if (entry.has_alpha) {
    r_md.alpha_params = float4(float(alb_slot), 0.5f, 1.0f, float(aflags));
  }
  else {
    r_md.alpha_params = float4(-1.0f, 0.5f, 1.0f, float(aflags));
  }
  if (entry.is_proc_3d) {
    r_md.uv_transform = float4(0.5f, 0.5f, 0.0f, 0.0f);
    r_md.triplanar_params0 = float4(1.0f, 4.0f, 0.5f, 0.0f);
    r_md.triplanar_params1 = float4(0.0f, 0.0f, 0.0f, 1.0f);
    r_md.triplanar_params2 = float4(0.0f, 0.0f, 1.0f, -1.0f);
    r_md.color_ops = uint4(0u, 0u, 0u, RT_MAT_FLAG_BAKED_PACKED_NRM_RM);
  }
  else {
    r_md.triplanar_params0 = float4(0.0f);
    r_md.triplanar_params1 = float4(0.0f, 0.0f, 0.0f, 1.0f);
    r_md.triplanar_params2 = float4(1.0f, 0.0f, 1.0f, -1.0f);
    r_md.color_ops = uint4(
        0u, 0u, 0u, RT_MAT_FLAG_BAKED_PACKED_NRM_RM | RT_MAT_FLAG_BAKED_USE_RAW_UV);
  }
}

RTSceneManager::CachedFrameMaterial &RTSceneManager::get_cached_material_value(
    const blender::Material *bl_mat)
{
  auto it = frame_mat_cache_.find(bl_mat);
  if (it != frame_mat_cache_.end()) {
    return it->second;
  }
  CachedFrameMaterial cm{};
  cm.single_slot = -1;

  auto append_ops_to_frame = [&](const std::vector<RTMatColorOp> &ops,
                                 const std::vector<CachedMatTexRef> &aux_refs,
                                 const uint8_t bc_cnt,
                                 const uint8_t r_cnt,
                                 const uint8_t m_cnt,
                                 RTMaterialData &md) {
    md.color_ops.x = 0u;
    md.color_ops.y = 0u;
    md.color_ops.z = 0u;
    if (ops.empty()) {
      return;
    }
    const uint32_t frame_base = uint32_t(mat_ops_buf_.size());
    for (size_t i = 0; i < ops.size(); i++) {
      RTMatColorOp op = ops[i];
      if ((op.header.z & 4) != 0 && i < aux_refs.size() && aux_refs[i].image != nullptr) {
        op.header.w = acquire_bindless_slot(inst_, aux_refs[i].image, aux_refs[i].repeat);
      }
      mat_ops_buf_.append(op);
    }
    uint32_t cursor = frame_base;
    if (bc_cnt > 0) {
      md.color_ops.x = (cursor << 8u) | uint32_t(bc_cnt);
      cursor += uint32_t(bc_cnt);
    }
    if (r_cnt > 0) {
      md.color_ops.y = (cursor << 8u) | uint32_t(r_cnt);
      cursor += uint32_t(r_cnt);
    }
    if (m_cnt > 0) {
      md.color_ops.z = (cursor << 8u) | uint32_t(m_cnt);
    }
  };

  const bNodeTree *ntree = (bl_mat != nullptr) ? bl_mat->nodetree : nullptr;
  bool any_subgroup_recalc = false;
  if (ntree != nullptr) {
    ntree->ensure_topology_cache();
    for (const bNode *node : ntree->all_nodes()) {
      if (node->is_group() && node->id != nullptr) {
        const bNodeTree *sub = reinterpret_cast<const bNodeTree *>(node->id);
        if (sub->id.recalc != 0 || sub->adt != nullptr) {
          any_subgroup_recalc = true;
          break;
        }
      }
    }
  }
  const bool can_persist = (bl_mat != nullptr) && (bl_mat->id.session_uid != 0) &&
                           (bl_mat->id.recalc == 0) && (bl_mat->adt == nullptr) &&
                           (ntree == nullptr ||
                            (ntree->id.recalc == 0 && ntree->adt == nullptr &&
                             !any_subgroup_recalc));
  const uint64_t mat_key = (bl_mat != nullptr && bl_mat->id.session_uid != 0) ?
                               uint64_t(bl_mat->id.session_uid) :
                               uint64_t(uintptr_t(bl_mat));
  uint32_t node_cnt = 0;
  uint32_t link_cnt = 0;
  uint32_t chg_flag = 0;
  if (can_persist && ntree != nullptr) {
    ntree->ensure_topology_cache();
    node_cnt = uint32_t(ntree->all_nodes().size());
    link_cnt = uint32_t(ntree->all_links().size());
    chg_flag = ntree->runtime->changed_flag;
  }

  bool got_cpu_data = false;
  if (can_persist) {
    auto pit = persistent_mat_cache_.find(mat_key);
    if (pit != persistent_mat_cache_.end()) {
      PersistentMaterialEntry &pm = pit->second;
      if (pm.node_count == node_cnt && pm.link_count == link_cnt &&
          pm.ntree_changed_flag == chg_flag && pm.mat_decal_flag == uint32_t(bl_mat->decal_flag) &&
          pm.mat_blend_flag == uint32_t(bl_mat->blend_flag) &&
          pm.base_rgb[0] == bl_mat->r && pm.base_rgb[1] == bl_mat->g &&
          pm.base_rgb[2] == bl_mat->b && pm.roughness == bl_mat->roughness &&
          pm.metallic == bl_mat->metallic)
      {
        pm.last_seen_epoch = sync_epoch_;
        cm.data = pm.data;
        cm.em_img = pm.em_img;
        cm.em_str_img = pm.em_str_img;
        auto rebind = [&](const CachedMatTexRef &ref) -> int {
          return (ref.image != nullptr) ? acquire_bindless_slot(inst_, ref.image, ref.repeat) : -1;
        };
        cm.data.tex_ids.x = rebind(pm.tex_base);
        cm.data.tex_ids.y = rebind(pm.tex_rough);
        cm.data.tex_ids.z = rebind(pm.tex_metal);
        cm.data.tex_ids.w = rebind(pm.tex_em);
        cm.data.normal_params.x = float(rebind(pm.tex_nrm));
        cm.data.alpha_params.x = float(rebind(pm.tex_alpha));
        const int em_str_slot = rebind(pm.tex_em_str);
        cm.data.uv_rot_alpha.z = (em_str_slot >= 0) ? float(em_str_slot) : -1.0f;
        const int tri_h_slot = rebind(pm.tex_tri_height);
        cm.data.triplanar_params2.w = (tri_h_slot >= 0) ? float(tri_h_slot) : -1.0f;
        append_ops_to_frame(pm.color_ops,
                            pm.color_op_aux_refs,
                            pm.base_op_count,
                            pm.rough_op_count,
                            pm.metal_op_count,
                            cm.data);
        got_cpu_data = true;
      }
    }
  }

  if (!got_cpu_data) {
    std::vector<RTMatColorOp> local_ops;
    std::vector<CachedMatTexRef> local_aux;
    if (can_persist) {
      PersistentMaterialEntry pm{};
      pm.node_count = node_cnt;
      pm.link_count = link_cnt;
      pm.ntree_changed_flag = chg_flag;
      pm.mat_decal_flag = uint32_t(bl_mat->decal_flag);
      pm.mat_blend_flag = uint32_t(bl_mat->blend_flag);
      pm.base_rgb[0] = bl_mat->r;
      pm.base_rgb[1] = bl_mat->g;
      pm.base_rgb[2] = bl_mat->b;
      pm.roughness = bl_mat->roughness;
      pm.metallic = bl_mat->metallic;
      pm.last_seen_epoch = sync_epoch_;
      cm.data = extract_material_data(bl_mat, cm.em_img, cm.em_str_img, &pm, &local_ops, &local_aux);
      pm.color_ops = local_ops;
      pm.color_op_aux_refs = local_aux;
      append_ops_to_frame(
          local_ops, local_aux, pm.base_op_count, pm.rough_op_count, pm.metal_op_count, cm.data);
      persistent_mat_cache_[mat_key] = std::move(pm);
    }
    else {
      if (bl_mat != nullptr && bl_mat->id.session_uid != 0) {
        persistent_mat_cache_.erase(uint64_t(bl_mat->id.session_uid));
      }
      PersistentMaterialEntry dummy_counts{};
      cm.data = extract_material_data(
          bl_mat, cm.em_img, cm.em_str_img, &dummy_counts, &local_ops, &local_aux);
      append_ops_to_frame(local_ops,
                          local_aux,
                          dummy_counts.base_op_count,
                          dummy_counts.rough_op_count,
                          dummy_counts.metal_op_count,
                          cm.data);
    }
  }

  /* Tier 1: GPU-bake arbitrary UV/procedural Shader Editor node trees (MAT_PIPE_RT_BAKE) so
   * Mix Color, ColorRamp, RGB Curves, Mix/Add Shader, Bump, Procedurals, and Node Groups match
   * EEVEE 1:1 inside RT reflections and GI. */
  if (bl_mat != nullptr && bl_mat->nodetree != nullptr) {
    const RTBakeClassifyInfo binfo = classify_material_for_rt_bake(bl_mat, cm.data);
    if (binfo.should_bake) {
      const bool disable_decals = (bl_mat->decal_flag & MA_DECAL_DISABLE_RECEIVE) != 0;
      const bool opaque_shadow = (bl_mat->blend_flag & MA_BL_TRANSPARENT_SHADOW) == 0;
      const uint64_t bhash = hash_material_nodetree_deep(bl_mat);
      auto bit = baked_mat_cache_.find(mat_key);
      if (bit != baked_mat_cache_.end() && bit->second.baked_valid && bit->second.hash == bhash &&
          bit->second.res == binfo.res && bit->second.is_proc_3d == binfo.is_proc_3d)
      {
        bit->second.last_seen_epoch = sync_epoch_;
        apply_baked_entry_to_mat(bit->second, disable_decals, opaque_shadow, cm.data);
        cm.em_img = nullptr;
        cm.em_str_img = nullptr;
      }
      else {
        /* If an older bake exists, use it temporarily until re-bake completes this frame;
         * otherwise keep CPU-extracted fallback until async shader compilation finishes. */
        if (bit != baked_mat_cache_.end() && bit->second.baked_valid) {
          bit->second.last_seen_epoch = sync_epoch_;
          apply_baked_entry_to_mat(bit->second, disable_decals, opaque_shadow, cm.data);
          cm.em_img = nullptr;
          cm.em_str_img = nullptr;
        }
        bool already_queued = false;
        for (const PendingMatBake &pb : pending_mat_bakes_) {
          if (pb.mat_key == mat_key) {
            already_queued = true;
            break;
          }
        }
        if (!already_queued) {
          GPUMaterial *bake_gpumat = inst_.shaders.material_shader_get(
              const_cast<blender::Material *>(bl_mat),
              bl_mat->nodetree,
              MAT_PIPE_RT_BAKE,
              MAT_GEOM_WORLD,
              !inst_.is_image_render,
              nullptr);
          if (bake_gpumat != nullptr) {
            PendingMatBake task{};
            task.mat_key = mat_key;
            task.hash = bhash;
            task.gpumat = bake_gpumat;
            task.proc_scale = binfo.proc_scale;
            task.res = binfo.res;
            task.is_proc_3d = binfo.is_proc_3d;
            task.disable_decals = disable_decals;
            task.opaque_shadow = opaque_shadow;
            pending_mat_bakes_.push_back(task);
          }
        }
        cm.pending_bake_key = mat_key;
      }
    }
  }

  auto inserted = frame_mat_cache_.emplace(bl_mat, cm);
  return inserted.first->second;
}

uint32_t RTSceneManager::get_or_add_material(const blender::Material *bl_mat, RTMaterialData &r_mat)
{
  CachedFrameMaterial &cm = get_cached_material_value(bl_mat);
  if (cm.single_slot < 0) {
    cm.single_slot = int64_t(materials_buf_.size());
    materials_buf_.append(cm.data);
    frame_mat_em_images_.push_back(cm.em_img);
    frame_mat_em_str_images_.push_back(cm.em_str_img);
    if (cm.pending_bake_key != 0 && bl_mat != nullptr) {
      pending_bake_slot_patches_.push_back(
          {cm.pending_bake_key,
           uint32_t(cm.single_slot),
           (bl_mat->decal_flag & MA_DECAL_DISABLE_RECEIVE) != 0,
           (bl_mat->blend_flag & MA_BL_TRANSPARENT_SHADOW) == 0});
    }
  }
  r_mat = cm.data;
  return uint32_t(cm.single_slot);
}

bool RTSceneManager::is_mesh_closed_cached(uint64_t cache_key, const Mesh &mesh)
{
  auto it = mesh_tri_cache_.find(cache_key);
  if (it != mesh_tri_cache_.end() && it->second.is_closed >= 0) {
    return it->second.is_closed != 0;
  }
  bool closed = false;
  if (mesh.faces_num >= 4 && mesh.edges_num > 0) {
    const Span<int> c_edges = mesh.corner_edges();
    std::vector<uint8_t> edge_cnt(size_t(mesh.edges_num), 0u);
    for (const int e : c_edges) {
      if (e >= 0 && e < mesh.edges_num && edge_cnt[size_t(e)] < 2u) {
        edge_cnt[size_t(e)]++;
      }
    }
    closed = true;
    for (const uint8_t c : edge_cnt) {
      if (c < 2u) {
        closed = false;
        break;
      }
    }
  }
  if (it != mesh_tri_cache_.end()) {
    it->second.is_closed = closed ? 1 : 0;
  }
  return closed;
}

namespace {

struct VGRtPosKey {
  uint32_t x;
  uint32_t y;
  uint32_t z;
  bool operator==(const VGRtPosKey &o) const
  {
    return x == o.x && y == o.y && z == o.z;
  }
};

struct VGRtPosKeyHash {
  size_t operator()(const VGRtPosKey &k) const
  {
    uint64_t h = uint64_t(k.x) * 73856093ULL ^ uint64_t(k.y) * 19349663ULL ^
                 uint64_t(k.z) * 83492791ULL;
    h ^= (h >> 33);
    h *= 0xff51afd7ed558ccdULL;
    h ^= (h >> 33);
    return size_t(h);
  }
};

static VGRtPosKey vg_rt_pos_key(const float v[3])
{
  VGRtPosKey k{};
  std::memcpy(&k.x, &v[0], sizeof(uint32_t));
  std::memcpy(&k.y, &v[1], sizeof(uint32_t));
  std::memcpy(&k.z, &v[2], sizeof(uint32_t));
  return k;
}

static uint64_t vg_rt_lod_signature(const bke::vg::VGFileView &vg_view)
{
  const uint32_t tri_count = uint32_t(vg_view.rt_lod.size());
  const uint64_t ptr_bits = uint64_t(uintptr_t(vg_view.rt_lod.data()));
  auto mix_u64 = [](uint64_t h, uint64_t v) -> uint64_t {
    h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    return h;
  };
  uint64_t sig = vg_view.header.content_hash;
  sig = mix_u64(sig, ptr_bits);
  sig = mix_u64(sig, uint64_t(tri_count));
  if (tri_count > 0u) {
    const VGRtPosKey k0 = vg_rt_pos_key(vg_view.rt_lod[0].v0);
    const VGRtPosKey k1 = vg_rt_pos_key(vg_view.rt_lod[tri_count - 1u].v2);
    sig = mix_u64(sig, (uint64_t(k0.x) << 32) | uint64_t(k0.y));
    sig = mix_u64(sig, (uint64_t(k0.z) << 32) | uint64_t(k1.x));
    sig = mix_u64(sig, (uint64_t(k1.y) << 32) | uint64_t(k1.z));
  }
  return sig;
}

}  // namespace

gpu::BottomLevelAS *RTSceneManager::get_or_build_vg_rt_lod_blas(
    const bke::vg::VGFileView &vg_view)
{
  const uint32_t tri_count = uint32_t(vg_view.rt_lod.size());
  if (tri_count == 0u) {
    return nullptr;
  }
  const uint64_t cache_key =
      (vg_view.header.content_hash != 0ULL) ?
          vg_view.header.content_hash :
          (uint64_t(uintptr_t(vg_view.rt_lod.data())) ^ (uint64_t(tri_count) << 32));
  const uint64_t geom_sig = vg_rt_lod_signature(vg_view);
  auto it = vg_rt_lod_blas_cache_.find(cache_key);
  if (it != vg_rt_lod_blas_cache_.end() && it->second.tri_count == tri_count &&
      it->second.content_hash == geom_sig && it->second.blas != nullptr)
  {
    it->second.last_seen_epoch = sync_epoch_;
    return it->second.blas.get();
  }

  std::unordered_map<VGRtPosKey, uint32_t, VGRtPosKeyHash> vert_map;
  vert_map.reserve(size_t(tri_count));
  std::vector<float3> unique_verts;
  unique_verts.reserve(size_t(tri_count));
  std::vector<uint32_t> indices;
  indices.reserve(size_t(tri_count) * 3u);

  auto add_vert = [&](const float v[3]) -> uint32_t {
    const VGRtPosKey key = vg_rt_pos_key(v);
    auto vit = vert_map.find(key);
    if (vit != vert_map.end()) {
      return vit->second;
    }
    const uint32_t idx = uint32_t(unique_verts.size());
    unique_verts.emplace_back(v[0], v[1], v[2]);
    vert_map.emplace(key, idx);
    return idx;
  };

  for (const bke::vg::VGRtLodTri &rt : vg_view.rt_lod) {
    indices.push_back(add_vert(rt.v0));
    indices.push_back(add_vert(rt.v1));
    indices.push_back(add_vert(rt.v2));
  }
  if (unique_verts.empty() || indices.size() < 3u) {
    return nullptr;
  }

  static GPUVertFormat vg_rt_pos_fmt = []() {
    GPUVertFormat fmt{};
    GPU_vertformat_attr_add(&fmt, "pos", gpu::VertAttrType::SFLOAT_32_32_32);
    return fmt;
  }();

  VGRtLodBLASCacheEntry entry{};
  entry.pos_vbo = gpu::VertBufPtr(
      GPU_vertbuf_create_with_format_ex(vg_rt_pos_fmt, GPU_USAGE_STATIC));
  entry.pos_vbo->allocate(uint32_t(unique_verts.size()));
  std::memcpy(entry.pos_vbo->data<float3>().data(),
              unique_verts.data(),
              unique_verts.size() * sizeof(float3));
  entry.ibo = gpu::IndexBufPtr(GPU_indexbuf_build_from_memory(GPU_PRIM_TRIS,
                                                              indices.data(),
                                                              int32_t(tri_count),
                                                              0,
                                                              int32_t(unique_verts.size() - 1u),
                                                              false));
  entry.blas = gpu::BottomLevelASPtr(GPU_ray_tracing_blas_alloc("VGRtLodBLAS"));
  if (!entry.pos_vbo || !entry.ibo || !entry.blas) {
    return nullptr;
  }
  entry.blas->add_geometry(*entry.ibo, *entry.pos_vbo);
  entry.blas->build();
  entry.content_hash = geom_sig;
  entry.tri_count = tri_count;
  entry.last_seen_epoch = sync_epoch_;
  any_blas_dirty_ = true;

  gpu::BottomLevelAS *ret = entry.blas.get();
  vg_rt_lod_blas_cache_[cache_key] = std::move(entry);
  return ret;
}

uint32_t RTSceneManager::append_vg_rt_lod_triangles(const bke::vg::VGFileView &vg_view,
                                                    const int mat_num,
                                                    uint32_t &r_tri_count,
                                                    uint64_t &r_cache_key)
{
  const uint32_t needed_tris = uint32_t(vg_view.rt_lod.size());
  const uint64_t content_hash =
      (vg_view.header.content_hash != 0ULL) ?
          vg_view.header.content_hash :
          (uint64_t(uintptr_t(vg_view.rt_lod.data())) ^ (uint64_t(needed_tris) << 32));
  const uint64_t geom_sig = vg_rt_lod_signature(vg_view);
  const uint64_t cache_key = (uint64_t(1ULL << 61)) |
                             ((content_hash & 0x0000FFFFFFFFFFFFULL) ^
                              (uint64_t(uint32_t(mat_num & 0xFFFF)) << 48));
  r_cache_key = cache_key;

  auto it = mesh_tri_cache_.find(cache_key);
  if (it != mesh_tri_cache_.end() && it->second.corner_tris_num == needed_tris &&
      it->second.mat_num == mat_num && it->second.fingerprint == geom_sig)
  {
    it->second.last_seen_epoch = sync_epoch_;
    r_tri_count = it->second.tri_count;
    return it->second.tri_offset;
  }

  bool reuse_in_place = false;
  uint32_t tri_offset = 0u;
  uint32_t tri_capacity = needed_tris;
  if (it != mesh_tri_cache_.end() && it->second.last_seen_epoch != sync_epoch_ &&
      needed_tris > 0u && needed_tris <= it->second.tri_capacity &&
      (it->second.tri_offset + it->second.tri_capacity) <= uint32_t(triangles_buf_.size()))
  {
    reuse_in_place = true;
    tri_offset = it->second.tri_offset;
    tri_capacity = it->second.tri_capacity;
  }
  else {
    if (uint32_t(triangles_buf_.size()) + needed_tris > RT_MAX_TRIANGLES) {
      bool has_stale = (reclaimable_tris_ > 0u);
      if (!has_stale) {
        for (const auto &kv : mesh_tri_cache_) {
          if (kv.second.last_seen_epoch + 1 < sync_epoch_) {
            has_stale = true;
            break;
          }
        }
      }
      if (has_stale) {
        pending_tri_reset_ = true;
      }
      r_tri_count = 0u;
      return 0u;
    }
    if (it != mesh_tri_cache_.end()) {
      reclaimable_tris_ += it->second.tri_capacity;
    }
    tri_offset = uint32_t(triangles_buf_.size());
    tri_capacity = needed_tris;
  }

  if (needed_tris > 0u) {
    if (!reuse_in_place) {
      const RTTriangleData zero_td{};
      for (uint32_t k = 0; k < needed_tris; k++) {
        triangles_buf_.append(zero_td);
      }
    }

    /* Accumulate area-weighted smooth vertex normals across welded rt_lod positions. */
    std::unordered_map<VGRtPosKey, uint32_t, VGRtPosKeyHash> vert_map;
    vert_map.reserve(size_t(needed_tris));
    std::vector<float3> vert_normals;
    vert_normals.reserve(size_t(needed_tris));
    std::vector<uint32_t> tri_vidx;
    tri_vidx.resize(size_t(needed_tris) * 3u);

    auto get_vid = [&](const float v[3]) -> uint32_t {
      const VGRtPosKey key = vg_rt_pos_key(v);
      auto vit = vert_map.find(key);
      if (vit != vert_map.end()) {
        return vit->second;
      }
      const uint32_t idx = uint32_t(vert_normals.size());
      vert_normals.emplace_back(0.0f, 0.0f, 0.0f);
      vert_map.emplace(key, idx);
      return idx;
    };

    for (uint32_t t = 0; t < needed_tris; t++) {
      const bke::vg::VGRtLodTri &rt = vg_view.rt_lod[t];
      const uint32_t v0 = get_vid(rt.v0);
      const uint32_t v1 = get_vid(rt.v1);
      const uint32_t v2 = get_vid(rt.v2);
      tri_vidx[size_t(t) * 3u + 0u] = v0;
      tri_vidx[size_t(t) * 3u + 1u] = v1;
      tri_vidx[size_t(t) * 3u + 2u] = v2;
      const float3 p0(rt.v0[0], rt.v0[1], rt.v0[2]);
      const float3 p1(rt.v1[0], rt.v1[1], rt.v1[2]);
      const float3 p2(rt.v2[0], rt.v2[1], rt.v2[2]);
      const float3 fn = math::cross(p1 - p0, p2 - p0);
      vert_normals[v0] += fn;
      vert_normals[v1] += fn;
      vert_normals[v2] += fn;
    }
    for (float3 &vn : vert_normals) {
      vn = safe_norm(vn);
    }

    const int mat_last = math::max(mat_num - 1, 0);
    for (uint32_t t = 0; t < needed_tris; t++) {
      const bke::vg::VGRtLodTri &rt = vg_view.rt_lod[t];
      const float3 p0(rt.v0[0], rt.v0[1], rt.v0[2]);
      const float3 p1(rt.v1[0], rt.v1[1], rt.v1[2]);
      const float3 p2(rt.v2[0], rt.v2[1], rt.v2[2]);
      const float3 geom_n = safe_norm(math::cross(p1 - p0, p2 - p0));

      const float3 vn0 = vert_normals[tri_vidx[size_t(t) * 3u + 0u]];
      const float3 vn1 = vert_normals[tri_vidx[size_t(t) * 3u + 1u]];
      const float3 vn2 = vert_normals[tri_vidx[size_t(t) * 3u + 2u]];
      const float3 n0 = (math::dot(vn0, geom_n) > 0.5f) ? vn0 : geom_n;
      const float3 n1 = (math::dot(vn1, geom_n) > 0.5f) ? vn1 : geom_n;
      const float3 n2 = (math::dot(vn2, geom_n) > 0.5f) ? vn2 : geom_n;

      const float2 uv(rt.uv0[0], rt.uv0[1]);
      const uint32_t uv_packed = pack_half2(uv);
      const float3 up = (std::abs(geom_n.z) < 0.99f) ? float3(0, 0, 1) : float3(1, 0, 0);
      const float3 tangent = safe_norm(math::cross(up, geom_n));
      const int mat_slot = math::clamp(int(rt.material_index), 0, mat_last);

      RTTriangleData td{};
      td.packed_normals_mat = uint4(pack_oct_snorm16(n0),
                                    pack_oct_snorm16(n1),
                                    pack_oct_snorm16(n2),
                                    uint32_t(mat_slot));
      td.geom_normal_uv2 = float4(geom_n.x, geom_n.y, geom_n.z, uint_as_float(uv_packed));
      td.packed_uv01_tangent = uint4(uv_packed, uv_packed, pack_oct_snorm16(tangent), 1u);
      triangles_buf_[tri_offset + t] = td;
    }

    triangles_dirty_ = true;
    if (!triangles_full_upload_) {
      dirty_tri_ranges_.push_back(uint2(tri_offset, tri_offset + needed_tris));
    }
  }

  mesh_tri_cache_[cache_key] = {int(vg_view.header.orig_vert_count),
                                int(needed_tris),
                                mat_num,
                                needed_tris,
                                geom_sig,
                                0ULL,
                                0ULL,
                                tri_offset,
                                needed_tris,
                                tri_capacity,
                                sync_epoch_,
                                -1};
  r_tri_count = needed_tris;
  return tri_offset;
}

uint32_t RTSceneManager::append_mesh_triangles(const Object *ob,
                                               const Mesh &mesh,
                                               uint32_t &r_tri_count,
                                               uint64_t &r_cache_key,
                                               const bool force_unique_slice,
                                               const uint32_t unique_inst_salt)
{
  const Span<int3> corner_tris = mesh.corner_tris();
  const StringRef uv_name = mesh.active_uv_map_name();
  const uint64_t uv_hash = uv_name.is_empty() ?
                               0ULL :
                               hash_bytes(1469598103934665603ULL, uv_name.data(), uv_name.size());
  const int mat_num = (ob != nullptr) ? math::max(BKE_object_material_used_with_fallback_eval(*ob), 1) :
                                        1;
  const bool geom_recalc = (ob != nullptr) && ((ob->id.recalc & ID_RECALC_GEOMETRY) != 0);
  const uint64_t cur_geom_update = (ob != nullptr && ob->runtime != nullptr) ?
                                       ob->runtime->last_update_geometry :
                                       0ULL;

  const bool use_hide = (ob != nullptr) && (ob->mode == OB_MODE_EDIT);
  const Mesh *orig_mesh = (ob != nullptr && ob->data != nullptr) ?
                              DEG_get_original(reinterpret_cast<const Mesh *>(ob->data)) :
                              nullptr;
  /* Displaced objects mutate RTTriangleData normals in-place on GPU; never share slices across
   * linked duplicates when shader displacement is active. */
  const bool can_share_by_mesh = !force_unique_slice && (orig_mesh != nullptr) && !use_hide &&
                                 (orig_mesh->id.session_uid != 0) &&
                                 (mesh.vert_positions().data() ==
                                  orig_mesh->vert_positions().data()) &&
                                 (mesh.verts_num == orig_mesh->verts_num) &&
                                 (mesh.faces_num == orig_mesh->faces_num);
  /* Share triangle slices across non-deformed objects referencing the same Mesh datablock,
   * and also share identical evaluated Subsurf meshes across linked duplicates (Alt+D).
   * For per-object deformed/edited/displaced meshes, key strictly on ob->id.session_uid so
   * reallocating an evaluated Mesh* never orphans slices; only mix &mesh when one GN object
   * emits multiple anonymous meshes within the same sync_epoch_. */
  uint64_t fp = 0ULL;
  bool fp_computed = false;
  auto get_fp = [&]() -> uint64_t {
    if (!fp_computed) {
      fp = compute_mesh_fingerprint(mesh, uv_name);
      fp_computed = true;
    }
    return fp;
  };

  uint64_t cache_key = 0ULL;
  bool shared_subdiv_hit = false;
  if (can_share_by_mesh) {
    cache_key = (uint64_t(uint32_t(orig_mesh->id.session_uid)) << 16) ^
                uint64_t(uint32_t(mat_num & 0xFFFF));
  }
  else {
    /* Try sharing identical subdivided evaluated meshes (e.g., Alt+D Subsurf cubes) by
     * (orig_mesh->session_uid, verts_num, faces_num, mat_num) verified via full fingerprint. */
    if (!force_unique_slice && !use_hide && orig_mesh != nullptr &&
        orig_mesh->id.session_uid != 0 && mesh.verts_num > orig_mesh->verts_num)
    {
      const uint64_t sd_key = (uint64_t(1ULL << 62)) |
                              ((uint64_t(uint32_t(orig_mesh->id.session_uid)) << 24) ^
                               (uint64_t(uint32_t(mesh.verts_num)) << 8) ^
                               uint64_t(uint32_t(mat_num & 0xFF)));
      auto sd_it = mesh_tri_cache_.find(sd_key);
      if (sd_it == mesh_tri_cache_.end()) {
        cache_key = sd_key;
        shared_subdiv_hit = true;
      }
      else if (sd_it->second.verts_num == mesh.verts_num &&
               sd_it->second.faces_num == mesh.faces_num &&
               sd_it->second.mat_num == mat_num &&
               sd_it->second.corner_tris_num == uint32_t(corner_tris.size()) &&
               sd_it->second.fingerprint == get_fp())
      {
        cache_key = sd_key;
        shared_subdiv_hit = true;
      }
    }
    if (!shared_subdiv_hit) {
      if (ob != nullptr && ob->id.session_uid != 0) {
        const uint64_t base_key = uint64_t(1ULL << 63) |
                                  ((uint64_t(uint32_t(ob->id.session_uid)) << 16) ^
                                   uint64_t(uint32_t(mat_num & 0xFFFF)) ^
                                   (uint64_t(unique_inst_salt) << 40));
        auto base_it = mesh_tri_cache_.find(base_key);
        if (base_it != mesh_tri_cache_.end() && base_it->second.last_seen_epoch == sync_epoch_) {
          /* Same object emitted multiple distinct anonymous GN meshes in this frame. */
          cache_key = uint64_t(1ULL << 63) |
                      ((uint64_t(uint32_t(ob->id.session_uid)) << 31) ^
                       (uint64_t(uintptr_t(&mesh)) & 0x7FFFFFFFULL));
        }
        else {
          cache_key = base_key;
        }
      }
      else {
        cache_key = uint64_t(uintptr_t(&mesh));
      }
    }
  }
  r_cache_key = cache_key;
  auto it = mesh_tri_cache_.find(cache_key);
  if (!geom_recalc && !use_hide && it != mesh_tri_cache_.end() &&
      it->second.verts_num == mesh.verts_num && it->second.faces_num == mesh.faces_num &&
      it->second.mat_num == mat_num &&
      it->second.corner_tris_num == uint32_t(corner_tris.size()) &&
      it->second.uv_name_hash == uv_hash)
  {
    const bool fast_hit = ((can_share_by_mesh || shared_subdiv_hit) &&
                           it->second.last_seen_epoch == sync_epoch_) ||
                          (!can_share_by_mesh && !shared_subdiv_hit && cur_geom_update != 0ULL &&
                           it->second.last_geom_update == cur_geom_update);
    if (fast_hit) {
      it->second.last_seen_epoch = sync_epoch_;
      r_tri_count = it->second.tri_count;
      return it->second.tri_offset;
    }
  }
  fp = get_fp();
  if (!geom_recalc && !use_hide && it != mesh_tri_cache_.end() &&
      it->second.verts_num == mesh.verts_num && it->second.faces_num == mesh.faces_num &&
      it->second.mat_num == mat_num &&
      it->second.corner_tris_num == uint32_t(corner_tris.size()) &&
      it->second.fingerprint == fp)
  {
    it->second.last_geom_update = cur_geom_update;
    it->second.uv_name_hash = uv_hash;
    it->second.last_seen_epoch = sync_epoch_;
    r_tri_count = it->second.tri_count;
    return it->second.tri_offset;
  }

  /* Match extract_tris_mesh() in draw_cache_extract_mesh_render_data.cc verbatim:
   * Vulkan BLAS IBOType::Tris groups triangles by clamped material_index (and skips hide_poly in
   * edit mode). */
  const OffsetIndices faces = mesh.faces();
  const bke::AttributeAccessor attrs = mesh.attributes();
  const VArray<int> mat_indices = *attrs.lookup_or_default<int>(
      "material_index", bke::AttrDomain::Face, 0);
  const VArray<bool> hide_poly = use_hide ?
                                     *attrs.lookup_or_default<bool>(
                                         ".hide_poly", bke::AttrDomain::Face, false) :
                                     VArray<bool>();

  const int mat_last = mat_num - 1;
  std::vector<int> mat_tri_counts(mat_num, 0);
  for (const int face : faces.index_range()) {
    if (use_hide && !hide_poly.is_empty() && hide_poly[face]) {
      continue;
    }
    const int mat = math::clamp(mat_indices[face], 0, mat_last);
    mat_tri_counts[mat] += bke::mesh::face_triangles_num(faces[face].size());
  }
  std::vector<int> mat_tri_starts(mat_num, 0);
  int visible_tris = 0;
  for (int m = 0; m < mat_num; m++) {
    mat_tri_starts[m] = visible_tris;
    visible_tris += mat_tri_counts[m];
  }

  /* Reuse existing slice in-place during deformation / edits whenever capacity suffices! */
  const uint32_t needed_tris = uint32_t(std::max(visible_tris, 0));
  bool reuse_in_place = false;
  uint32_t tri_offset = 0u;
  uint32_t tri_capacity = needed_tris;
  if (it != mesh_tri_cache_.end() && it->second.last_seen_epoch != sync_epoch_ &&
      needed_tris > 0u && needed_tris <= it->second.tri_capacity &&
      (it->second.tri_offset + it->second.tri_capacity) <= uint32_t(triangles_buf_.size()))
  {
    reuse_in_place = true;
    tri_offset = it->second.tri_offset;
    tri_capacity = it->second.tri_capacity;
  }
  else {
    /* Never clear triangles_buf_ mid-frame (earlier instances hold live offsets into it);
     * only schedule reset if stale/orphaned slices can actually be reclaimed. */
    if (uint32_t(triangles_buf_.size()) + needed_tris > RT_MAX_TRIANGLES) {
      bool has_stale = (reclaimable_tris_ > 0u);
      if (!has_stale) {
        for (const auto &kv : mesh_tri_cache_) {
          if (kv.second.last_seen_epoch + 1 < sync_epoch_) {
            has_stale = true;
            break;
          }
        }
      }
      if (has_stale) {
        pending_tri_reset_ = true;
      }
      r_tri_count = 0;
      return 0u;
    }
    if (it != mesh_tri_cache_.end()) {
      reclaimable_tris_ += it->second.tri_capacity;
    }
    tri_offset = uint32_t(triangles_buf_.size());
    tri_capacity = needed_tris;
  }

  const Span<float3> positions = mesh.vert_positions();
  const Span<float3> vert_normals = mesh.vert_normals();
  const Span<float3> corner_normals = mesh.corner_normals();
  const bool has_corner_normals = (corner_normals.size() == mesh.corners_num);
  const Span<int> corner_verts = mesh.corner_verts();

  VArray<float2> uv_map;
  if (!uv_name.is_empty()) {
    uv_map = *attrs.lookup_or_default<float2>(uv_name, bke::AttrDomain::Corner, float2(0.0f));
  }
  const bool has_uv = !uv_map.is_empty();

  const uint32_t tri_count = needed_tris;

  if (tri_count > 0u) {
    if (!reuse_in_place) {
      /* Grow item_len_ properly via StorageVectorBuffer::append (resize() only grows capacity!). */
      const RTTriangleData zero_td{};
      for (uint32_t k = 0; k < tri_count; k++) {
        triangles_buf_.append(zero_td);
      }
    }
    auto pack_face = [&](const int face, int dst_t, const int mat_slot) {
      const IndexRange face_tris = bke::mesh::face_triangles_range(faces, face);
      for (const int t : face_tris) {
        const int3 tri = corner_tris[t];
        const int v0 = corner_verts[tri.x];
        const int v1 = corner_verts[tri.y];
        const int v2 = corner_verts[tri.z];

        const float3 p0 = positions[v0];
        const float3 p1 = positions[v1];
        const float3 p2 = positions[v2];
        const float3 e1 = p1 - p0;
        const float3 e2 = p2 - p0;
        const float3 geom_n = safe_norm(math::cross(e1, e2));

        const float2 uv0 = has_uv ? uv_map[tri.x] : float2(0.0f);
        const float2 uv1 = has_uv ? uv_map[tri.y] : float2(0.0f);
        const float2 uv2 = has_uv ? uv_map[tri.z] : float2(0.0f);

        float3 tangent(1.0f, 0.0f, 0.0f);
        uint32_t t_sign = 1u;
        const float2 duv1 = uv1 - uv0;
        const float2 duv2 = uv2 - uv0;
        const float det = duv1.x * duv2.y - duv2.x * duv1.y;
        if (std::abs(det) > 1e-8f) {
          const float inv_det = 1.0f / det;
          tangent = safe_norm((e1 * duv2.y - e2 * duv1.y) * inv_det, float3(1.0f, 0.0f, 0.0f));
          t_sign = (det >= 0.0f) ? 1u : 0u;
        }
        else {
          const float3 up = (std::abs(geom_n.z) < 0.99f) ? float3(0, 0, 1) : float3(1, 0, 0);
          tangent = safe_norm(math::cross(up, geom_n));
        }

        const float3 n0 = has_corner_normals ? corner_normals[tri.x] : vert_normals[v0];
        const float3 n1 = has_corner_normals ? corner_normals[tri.y] : vert_normals[v1];
        const float3 n2 = has_corner_normals ? corner_normals[tri.z] : vert_normals[v2];
        RTTriangleData td{};
        td.packed_normals_mat = uint4(pack_oct_snorm16(n0),
                                      pack_oct_snorm16(n1),
                                      pack_oct_snorm16(n2),
                                      uint32_t(mat_slot));
        td.geom_normal_uv2 = float4(geom_n.x, geom_n.y, geom_n.z, uint_as_float(pack_half2(uv2)));
        td.packed_uv01_tangent = uint4(pack_half2(uv0),
                                       pack_half2(uv1),
                                       pack_oct_snorm16(tangent),
                                       t_sign);
        triangles_buf_[tri_offset + uint32_t(dst_t++)] = td;
      }
    };

    if (faces.size() >= 1024) {
      std::vector<int> face_dst_starts(size_t(faces.size()), -1);
      std::vector<int> face_mats(size_t(faces.size()), 0);
      for (const int face : faces.index_range()) {
        if (use_hide && !hide_poly.is_empty() && hide_poly[face]) {
          continue;
        }
        const int mat_slot = math::clamp(mat_indices[face], 0, mat_last);
        const IndexRange face_tris = bke::mesh::face_triangles_range(faces, face);
        face_dst_starts[size_t(face)] = mat_tri_starts[mat_slot];
        face_mats[size_t(face)] = mat_slot;
        mat_tri_starts[mat_slot] += int(face_tris.size());
      }
      threading::parallel_for(faces.index_range(), 256, [&](const IndexRange range) {
        for (const int face : range) {
          const int dst_t = face_dst_starts[size_t(face)];
          if (dst_t >= 0) {
            pack_face(face, dst_t, face_mats[size_t(face)]);
          }
        }
      });
    }
    else {
      for (const int face : faces.index_range()) {
        if (use_hide && !hide_poly.is_empty() && hide_poly[face]) {
          continue;
        }
        const int mat_slot = math::clamp(mat_indices[face], 0, mat_last);
        const IndexRange face_tris = bke::mesh::face_triangles_range(faces, face);
        const int dst_t = mat_tri_starts[mat_slot];
        mat_tri_starts[mat_slot] += int(face_tris.size());
        pack_face(face, dst_t, mat_slot);
      }
    }
    triangles_dirty_ = true;
    if (!triangles_full_upload_) {
      dirty_tri_ranges_.push_back(uint2(tri_offset, tri_offset + tri_count));
    }
  }

  mesh_tri_cache_[cache_key] = {mesh.verts_num,
                                mesh.faces_num,
                                mat_num,
                                uint32_t(corner_tris.size()),
                                fp,
                                cur_geom_update,
                                uv_hash,
                                tri_offset,
                                tri_count,
                                tri_capacity,
                                sync_epoch_,
                                -1};
  r_tri_count = tri_count;
  return tri_offset;
}

void RTSceneManager::sync_mesh(const ObjectRef &ob_ref,
                               const MaterialArray &mat_array,
                               const draw::ResourceHandleRange res_handle)
{
  UNUSED_VARS(mat_array);
  if (!enabled_ || !tlas_) {
    return;
  }

  Object *ob = ob_ref.object;
  if (ob == nullptr || ob->type != OB_MESH) {
    return;
  }

  const Mesh &raw_mesh = DRW_object_get_data_for_drawing<Mesh>(*ob);
  const Mesh &mesh = (raw_mesh.runtime->wrapper_type == ME_WRAPPER_TYPE_SUBD) ?
                         *BKE_mesh_wrapper_ensure_subdivision(&raw_mesh) :
                         raw_mesh;
  /* CRITICAL: Guard against empty meshes to prevent vertex_len - 1 UINT32_MAX underflow in
   * VKBottomLevelAS::add_geometry(). */
  if (mesh.faces_num <= 0 || mesh.verts_num <= 0) {
    return;
  }

  bool ob_has_shader_disp = false;
  std::vector<GPUMaterial *> disp_slot_gpumats;
  uint64_t disp_mats_hash = 1469598103934665603ULL;
  if (rtr_shader_displacement_ && res_handle.is_valid()) {
    const int n_disp_mats = math::max(BKE_object_material_used_with_fallback_eval(*ob), 1);
    for (int m = 0; m < n_disp_mats; m++) {
      blender::Material *bl_mat = BKE_object_material_get_eval(ob, m + 1);
      if (material_has_vertex_displacement(bl_mat)) {
        ob_has_shader_disp = true;
        break;
      }
    }
    if (ob_has_shader_disp) {
      DRW_cache_object_surface_blas_disp_request(ob);
      disp_slot_gpumats.reserve(size_t(n_disp_mats));
      for (int m = 0; m < n_disp_mats; m++) {
        blender::Material *bl_mat = BKE_object_material_get_eval(ob, m + 1);
        const bool slot_disp = material_has_vertex_displacement(bl_mat);
        blender::Material *target_mat = slot_disp ? bl_mat : inst_.materials.default_surface;
        GPUMaterial *dgm = (target_mat != nullptr && target_mat->nodetree != nullptr) ?
                               inst_.shaders.material_shader_get(target_mat,
                                                                 target_mat->nodetree,
                                                                 MAT_PIPE_RT_DISP,
                                                                 MAT_GEOM_MESH,
                                                                 !inst_.is_image_render,
                                                                 nullptr) :
                               nullptr;
        disp_slot_gpumats.push_back(dgm);
        const uint64_t mh = slot_disp ? hash_material_nodetree_deep(bl_mat) : 0ULL;
        disp_mats_hash = hash_bytes(disp_mats_hash, &mh, sizeof(mh));
        if (dgm != nullptr && GPU_material_flag_get(dgm, GPU_MATFLAG_SCENE_TIME)) {
          const float cfra = float(inst_.scene->r.cfra) + inst_.scene->r.subframe;
          disp_mats_hash = hash_bytes(disp_mats_hash, &cfra, sizeof(cfra));
        }
      }
    }
  }

  /* When Virtual Geometry is active and an explicit VG mesh has a higher-detail multi-material
   * rt_lod slice in its .vgbin cache, feed that rt_lod geometry instead of the coarser proxy. */
  std::shared_ptr<bke::vg::VGFileView> vg_rt_view;
  gpu::BottomLevelAS *blas = nullptr;
  if (!ob_has_shader_disp && inst_.vg.enabled() && ob->mode != OB_MODE_EDIT &&
      BKE_mesh_vg_is_enabled(&raw_mesh))
  {
    std::shared_ptr<bke::vg::VGFileView> view = BKE_mesh_vg_load_view(
        DEG_get_bmain(inst_.depsgraph), &raw_mesh);
    if (view != nullptr && !view->rt_lod.is_empty()) {
      blas = get_or_build_vg_rt_lod_blas(*view);
      if (blas != nullptr) {
        vg_rt_view = std::move(view);
      }
    }
  }
  if (blas == nullptr) {
    blas = DRW_cache_object_surface_blas_get(ob);
  }
  if (blas == nullptr) {
    return;
  }

  uint8_t mask = RT_INSTANCE_MASK_ALL;
  if (ob->visibility_flag & OB_HIDE_SHADOW) {
    mask &= uint8_t(~(RT_INSTANCE_MASK_SHADOW_CASTER | RT_INSTANCE_MASK_AO));
  }

  uint32_t tri_offset = 0;
  uint32_t tri_count = 0;
  uint32_t mat_offset = 0;
  uint32_t mat_count = 1;
  RTMaterialData first_mat{};
  first_mat.albedo_roughness = float4(0.8f, 0.8f, 0.8f, 0.5f);
  first_mat.tex_ids = int4(-1, -1, -1, -1);
  first_mat.uv_transform = float4(1.0f, 1.0f, 0.0f, 0.0f);
  first_mat.normal_params = float4(-1.0f, 1.0f, 0.0f, 0.0f);
  first_mat.alpha_params = float4(-1.0f, 0.5f, 1.0f, 3.0f);
  first_mat.uv_transform_nrm = float4(1.0f, 1.0f, 0.0f, 0.0f);
  first_mat.uv_transform_alpha = float4(1.0f, 1.0f, 0.0f, 0.0f);
  first_mat.uv_rot_base_nrm = float4(1.0f, 0.0f, 1.0f, 0.0f);
  first_mat.uv_rot_alpha = float4(1.0f, 0.0f, -1.0f, 0.0f);
  first_mat.triplanar_params0 = float4(0.0f);
  first_mat.triplanar_params1 = float4(0.0f, 0.0f, 0.0f, 1.0f);
  first_mat.triplanar_params2 = float4(1.0f, 0.0f, 1.0f, -1.0f);

  const uint32_t obj_decal_layer_mask = ob->decal_layer_mask;
  const uint32_t obj_decal_coll_bits = BKE_decal_object_collection_bits(
      ob, inst_.uniform_data.decal_collections);
  uint64_t mesh_cache_key = 0;
  bool any_mat_receives_decals = true;
  bool all_slots_opaque = true;
  bool all_slots_refractive = false;
  if (needs_hit_buffers_) {
    const int n_mats = math::max(BKE_object_material_used_with_fallback_eval(*ob), 1);
    if (vg_rt_view != nullptr) {
      tri_offset = append_vg_rt_lod_triangles(*vg_rt_view, n_mats, tri_count, mesh_cache_key);
    }
    else {
      tri_offset = append_mesh_triangles(
          ob, mesh, tri_count, mesh_cache_key, ob_has_shader_disp, 0u);
    }
    mat_count = uint32_t(n_mats);
    auto is_mat_opaque = [](const RTMaterialData &md) -> bool {
      if (int(md.alpha_params.x) >= 0) {
        return false;
      }
      const int aflags = int(md.alpha_params.w + 0.5f);
      if ((aflags & 64) != 0) {
        return false;
      }
      if ((aflags & 32) != 0) {
        return md.alpha_params.z >= md.alpha_params.y;
      }
      return md.alpha_params.z >= 0.999f;
    };
    auto is_mat_refractive = [](const RTMaterialData &md) -> bool {
      return (int(md.alpha_params.w + 0.5f) & 64) != 0;
    };
    auto mat_receives_decals = [](const RTMaterialData &md) -> bool {
      return (int(md.alpha_params.w + 0.5f) & 8) == 0;
    };
    if (n_mats == 1) {
      blender::Material *bl_mat = BKE_object_material_get_eval(ob, 1);
      mat_offset = get_or_add_material(bl_mat, first_mat);
      all_slots_opaque = is_mat_opaque(first_mat);
      all_slots_refractive = is_mat_refractive(first_mat);
      any_mat_receives_decals = mat_receives_decals(first_mat);
    }
    else {
      /* Multi-material objects require contiguous material slots [mat_offset .. mat_offset+n),
       * while deduplicating the expensive shader node-tree extraction via frame_mat_cache_. */
      mat_offset = uint32_t(materials_buf_.size());
      any_mat_receives_decals = false;
      all_slots_refractive = true;
      for (int m = 0; m < n_mats; m++) {
        blender::Material *bl_mat = BKE_object_material_get_eval(ob, m + 1);
        CachedFrameMaterial &cm = get_cached_material_value(bl_mat);
        if (cm.single_slot < 0) {
          cm.single_slot = int64_t(materials_buf_.size());
        }
        const RTMaterialData &md = cm.data;
        if (m == 0) {
          first_mat = md;
        }
        if (!is_mat_opaque(md)) {
          all_slots_opaque = false;
        }
        if (!is_mat_refractive(md)) {
          all_slots_refractive = false;
        }
        if (mat_receives_decals(md)) {
          any_mat_receives_decals = true;
        }
        const uint32_t cur_slot = uint32_t(materials_buf_.size());
        materials_buf_.append(md);
        frame_mat_em_images_.push_back(cm.em_img);
        frame_mat_em_str_images_.push_back(cm.em_str_img);
        if (cm.pending_bake_key != 0 && bl_mat != nullptr) {
          pending_bake_slot_patches_.push_back(
              {cm.pending_bake_key,
               cur_slot,
               (bl_mat->decal_flag & MA_DECAL_DISABLE_RECEIVE) != 0,
               (bl_mat->blend_flag & MA_BL_TRANSPARENT_SHADOW) == 0});
        }
      }
    }
    const float first_em_max = math::max(
        first_mat.emission_metallic.x,
        math::max(first_mat.emission_metallic.y, first_mat.emission_metallic.z));
    if ((!all_slots_opaque && first_em_max > 1e-3f && mesh.faces_num <= 16) || all_slots_refractive)
    {
      /* Emissive VFX billboards and pure refractive glass / eye corneas should not cast solid
       * black RTAO shadows onto irises or interior window frames. */
      mask &= uint8_t(~RT_INSTANCE_MASK_AO);
    }
  }

  const std::optional<Bounds<float3>> local_bounds = BKE_object_boundbox_get(ob);

  for (int i : IndexRange(ob_ref.instances_count())) {
    const float4x4 &obmat = ob_ref.object_to_world(i);
    bool inst_opaque = all_slots_opaque;
    if (inst_opaque && any_mat_receives_decals && !cutout_bounds_.empty()) {
      float3 ob_min(1e30f);
      float3 ob_max(-1e30f);
      const bool has_bb = local_bounds.has_value();
      if (has_bb) {
        const std::array<float3, 8> corners = bounds::corners(*local_bounds);
        for (const float3 &c : corners) {
          const float3 wc = math::transform_point(obmat, c);
          ob_min = math::min(ob_min, wc);
          ob_max = math::max(ob_max, wc);
        }
      }
      for (const CutoutDecalBounds &cb : cutout_bounds_) {
        if (cb.use_layer_mask != 0 && (obj_decal_layer_mask & cb.object_layer_mask) == 0u) {
          continue;
        }
        if (cb.collection_bit != 0u) {
          const bool in_coll = (obj_decal_coll_bits & cb.collection_bit) != 0u;
          if ((cb.linking_mode == 0 && !in_coll) || (cb.linking_mode == 1 && in_coll)) {
            continue;
          }
        }
        if (!has_bb ||
            (ob_max.x >= cb.bmin.x && ob_min.x <= cb.bmax.x && ob_max.y >= cb.bmin.y &&
             ob_min.y <= cb.bmax.y && ob_max.z >= cb.bmin.z && ob_min.z <= cb.bmax.z))
        {
          inst_opaque = false;
          break;
        }
      }
    }
    if ((ob->id.recalc & ID_RECALC_GEOMETRY) != 0 || ob->mode == OB_MODE_EDIT || triangles_dirty_) {
      any_blas_dirty_ = true;
    }
    gpu::InstanceID iid{int64_t(next_tlas_instances_.size())};
    next_tlas_instances_.push_back({blas, obmat, mask, inst_opaque, mat_offset, mat_count});
    uint32_t inst_tri_offset = tri_offset;
    uint32_t inst_tri_count = tri_count;
    if (needs_hit_buffers_ && ob_has_shader_disp && i > 0) {
      uint64_t inst_cache_key = 0ULL;
      inst_tri_offset = append_mesh_triangles(
          ob, mesh, inst_tri_count, inst_cache_key, true, uint32_t(i));
    }
    if (ob_has_shader_disp && !disp_slot_gpumats.empty()) {
      const uint64_t disp_key = (uint64_t(uint32_t(ob->id.session_uid)) << 16) ^
                                uint64_t(uint32_t(i));
      uint64_t dhash = disp_mats_hash;
      dhash = hash_bytes(dhash, &mesh.verts_num, sizeof(mesh.verts_num));
      dhash = hash_bytes(dhash, &mesh.faces_num, sizeof(mesh.faces_num));
      const uint64_t geom_upd = (ob->runtime != nullptr) ? ob->runtime->last_update_geometry : 0ULL;
      dhash = hash_bytes(dhash, &geom_upd, sizeof(geom_upd));
      dhash = hash_bytes(dhash, &obmat, sizeof(float4x4));
      PendingDispBLAS task{};
      task.disp_key = disp_key;
      task.disp_hash = dhash;
      task.ob = ob;
      task.res_handle = res_handle.sub_handle(i);
      task.tlas_inst_idx = uint32_t(iid.id);
      task.tri_offset = inst_tri_offset;
      task.tri_count = inst_tri_count;
      task.slot_gpumats = disp_slot_gpumats;
      pending_disp_blas_.push_back(std::move(task));
    }
    if (needs_hit_buffers_ && iid.id >= 0) {
      uint64_t decal_overlap_mask = 0ULL;
      if (any_mat_receives_decals && active_decal_count_ > 0u) {
        if (active_decal_count_ > 63u || !local_bounds.has_value()) {
          decal_overlap_mask = ~0ULL;
        }
        else {
          float3 ob_min(1e30f);
          float3 ob_max(-1e30f);
          const std::array<float3, 8> corners = bounds::corners(*local_bounds);
          for (const float3 &c : corners) {
            const float3 wc = math::transform_point(obmat, c);
            ob_min = math::min(ob_min, wc);
            ob_max = math::max(ob_max, wc);
          }
          for (const CutoutDecalBounds &db : all_decal_bounds_) {
            if (db.use_layer_mask != 0 && (obj_decal_layer_mask & db.object_layer_mask) == 0u) {
              continue;
            }
            if (db.collection_bit != 0u) {
              const bool in_coll = (obj_decal_coll_bits & db.collection_bit) != 0u;
              if ((db.linking_mode == 0 && !in_coll) || (db.linking_mode == 1 && in_coll)) {
                continue;
              }
            }
            if (ob_max.x >= db.bmin.x && ob_min.x <= db.bmax.x && ob_max.y >= db.bmin.y &&
                ob_min.y <= db.bmax.y && ob_max.z >= db.bmin.z && ob_min.z <= db.bmax.z)
            {
              decal_overlap_mask |= (1ULL << uint64_t(db.slot));
            }
          }
        }
      }
      RTInstanceData inst_data{};
      inst_data.object_to_world = obmat;
      inst_data.normal_to_world = float4x4(math::transpose(math::invert(float3x3(obmat))));
      inst_data.offsets = uint4(inst_tri_offset, inst_tri_count, mat_offset, mat_count);
      inst_data.fallback_albedo_roughness = first_mat.albedo_roughness;
      inst_data.fallback_emission_metallic = first_mat.emission_metallic;
      inst_data.decal_meta = uint4(
          obj_decal_layer_mask,
          obj_decal_coll_bits,
          (any_mat_receives_decals ? 1u : 0u) | uint32_t((decal_overlap_mask & 0x7FFFFFFFULL) << 1u),
          uint32_t((decal_overlap_mask >> 31u) & 0xFFFFFFFFULL));
      /* Strictly index instances_buf_ by Vulkan TLAS instanceCustomIndex/iid.id. */
      const uint32_t target_idx = uint32_t(iid.id);
      while (uint32_t(instances_buf_.size()) <= target_idx) {
        RTInstanceData pad{};
        pad.object_to_world = float4x4::identity();
        pad.normal_to_world = float4x4::identity();
        instances_buf_.append(pad);
      }
      instances_buf_[target_idx] = inst_data;

      /* Collect world-space emissive triangles for RTDI CDF importance sampling.
       * Pre-filter textured emission (both color and strength masks) via cached 64x64 luma grids
       * so black/partial emission maps never create fake white emitters or waste slots. */
      std::vector<const EmissionTexGrid *> slot_em_grids(mat_count, nullptr);
      std::vector<const EmissionTexGrid *> slot_em_str_grids(mat_count, nullptr);
      std::vector<bool> slot_is_emissive(mat_count, false);
      bool any_emissive = false;
      bool any_tex_emissive = false;
      for (uint32_t m = 0; m < mat_count; m++) {
        const uint32_t mat_idx = mat_offset + m;
        const RTMaterialData &md = materials_buf_[mat_idx];
        const float em_max = math::max(
            md.emission_metallic.x, math::max(md.emission_metallic.y, md.emission_metallic.z));
        if (em_max <= 1e-4f) {
          continue;
        }
        if (md.tex_ids.w >= 0) {
          blender::Image *em_img = (mat_idx < frame_mat_em_images_.size()) ?
                                       frame_mat_em_images_[mat_idx] :
                                       nullptr;
          if (em_img != nullptr) {
            const EmissionTexGrid *grid = get_emission_tex_grid(em_img, 8);
            if (grid == nullptr || grid->global_max_luma <= 1e-4f) {
              continue;
            }
            slot_em_grids[m] = grid;
          }
          /* GPU-baked emissive materials (MAT_PIPE_RT_BAKE) have md.tex_ids.w >= 0 pointing to
           * entry.emission_tx with em_img == nullptr; keep them in emissive_tris_buf_ using
           * md.emission_metallic as fallback power weight and GPU texture lookup for radiance. */
          any_tex_emissive = true;
        }
        if (md.uv_rot_alpha.z >= -0.5f) {
          blender::Image *em_str_img = (mat_idx < frame_mat_em_str_images_.size()) ?
                                           frame_mat_em_str_images_[mat_idx] :
                                           nullptr;
          const int em_sf = int(md.uv_rot_alpha.w + 0.5f) & 15;
          const EmissionTexGrid *str_grid = get_emission_tex_grid(em_str_img, em_sf);
          if (str_grid == nullptr || str_grid->global_max_luma <= 1e-4f) {
            continue;
          }
          slot_em_str_grids[m] = str_grid;
          any_tex_emissive = true;
        }
        slot_is_emissive[m] = true;
        any_emissive = true;
      }
      if (any_emissive && emissive_tris_buf_.size() < RT_MAX_EMISSIVE_TRIS &&
          !(ob->visibility_flag & OB_HIDE_DIFFUSE))
      {
        /* Detect closed manifold meshes (e.g. torus, sphere, cube) once per cached mesh topology
         * so RTDI only samples front-facing emissive triangles instead of wasting >50% of samples
         * on self-occluded backfaces. Open planes/cards keep two-sided emission. */
        const bool mesh_is_closed = is_mesh_closed_cached(mesh_cache_key, mesh);
        const uint32_t base_tri_flags = mesh_is_closed ? RT_EMISSIVE_FLAG_SINGLE_SIDED : 0u;
        const bool flip_winding = (math::determinant(float3x3(obmat)) < 0.0f);

        const Span<int3> corner_tris = mesh.corner_tris();
        const Span<float3> positions = mesh.vert_positions();
        const Span<int> corner_verts = mesh.corner_verts();
        const OffsetIndices faces = mesh.faces();
        const bke::AttributeAccessor attrs = mesh.attributes();
        const VArray<int> mat_indices = *attrs.lookup_or_default<int>(
            "material_index", bke::AttrDomain::Face, 0);
        const int mat_last = int(mat_count) - 1;

        VArray<float2> uv_map;
        if (any_tex_emissive) {
          const StringRef uv_name = mesh.active_uv_map_name();
          if (!uv_name.is_empty()) {
            uv_map = *attrs.lookup_or_default<float2>(uv_name, bke::AttrDomain::Corner, float2(0));
          }
        }
        const bool has_uv = !uv_map.is_empty();

        /* Per-object striding caps huge dense meshes at ~8192 representative tris while scaling
         * area by stride so total radiated flux is conserved and smaller emissives are never
         * starved out of RT_MAX_EMISSIVE_TRIS. */
        uint32_t candidate_tris = 0;
        for (const int face : faces.index_range()) {
          const int m_slot = math::clamp(mat_indices[face], 0, mat_last);
          if (slot_is_emissive[uint32_t(m_slot)]) {
            candidate_tris += uint32_t(bke::mesh::face_triangles_num(faces[face].size()));
          }
        }
        const uint32_t obj_cap = 8192u;
        const uint32_t stride = (candidate_tris > obj_cap) ?
                                    ((candidate_tris + obj_cap - 1u) / obj_cap) :
                                    1u;
        const float area_stride_scale = float(stride);
        /* Subdivide low-poly textured emissive cards (e.g. 2-tri VFX fire planes) so dark smoke /
         * transparent regions are culled and RTDI concentrates samples directly on the flames. */
        const int card_subdiv = (any_tex_emissive && stride == 1u && candidate_tris <= 16u) ?
                                    8 :
                                    ((any_tex_emissive && stride == 1u && candidate_tris <= 64u) ?
                                         4 :
                                         1);
        uint32_t seen_em_tri = 0u;

        auto query_grid_uv_tri = [](const EmissionTexGrid *grid_col,
                                    const EmissionTexGrid *grid_str,
                                    float2 uv0,
                                    float2 uv1,
                                    float2 uv2,
                                    float &r_max_luma,
                                    float &r_avg_luma) {
          const float umin = math::min(uv0.x, math::min(uv1.x, uv2.x));
          const float umax = math::max(uv0.x, math::max(uv1.x, uv2.x));
          const float vmin = math::min(uv0.y, math::min(uv1.y, uv2.y));
          const float vmax = math::max(uv0.y, math::max(uv1.y, uv2.y));
          const int res = EM_TEX_GRID_RES;
          const int x0 = int(std::floor(umin * float(res)));
          const int x1 = int(std::floor(umax * float(res)));
          const int y0 = int(std::floor(vmin * float(res)));
          const int y1 = int(std::floor(vmax * float(res)));
          const int nx = math::min(x1 - x0 + 1, res);
          const int ny = math::min(y1 - y0 + 1, res);
          float max_l = 0.0f;
          float sum_l = 0.0f;
          int cnt = 0;
          for (int dy = 0; dy < ny; dy++) {
            const int gy = ((y0 + dy) % res + res) % res;
            const int row = gy * res;
            for (int dx = 0; dx < nx; dx++) {
              const int gx = ((x0 + dx) % res + res) % res;
              const int idx = row + gx;
              const float c_max = grid_col ? grid_col->max_luma[idx] : 1.0f;
              const float c_avg = grid_col ? grid_col->avg_luma[idx] : 1.0f;
              const float s_max = grid_str ? grid_str->max_luma[idx] : 1.0f;
              const float s_avg = grid_str ? grid_str->avg_luma[idx] : 1.0f;
              max_l = math::max(max_l, c_max * s_max);
              sum_l += c_avg * s_avg;
              cnt++;
            }
          }
          r_max_luma = max_l;
          r_avg_luma = (cnt > 0) ? (sum_l / float(cnt)) : 0.0f;
        };

        auto emit_emissive_tri = [&](const float3 &tw0,
                                     const float3 &tw1,
                                     const float3 &tw2,
                                     const float2 &tuv0,
                                     const float2 &tuv1,
                                     const float2 &tuv2,
                                     const float3 &em,
                                     const float em_luma,
                                     const float em_tex_w,
                                     const uint32_t packed_flags,
                                     const EmissionTexGrid *grid_col,
                                     const EmissionTexGrid *grid_str) {
          if (emissive_tris_buf_.size() >= RT_MAX_EMISSIVE_TRIS) {
            return;
          }
          float tex_weight = 1.0f;
          if (grid_col != nullptr || grid_str != nullptr) {
            float t_max_l = 0.0f;
            float t_avg_l = 0.0f;
            query_grid_uv_tri(grid_col, grid_str, tuv0, tuv1, tuv2, t_max_l, t_avg_l);
            if (t_max_l <= 1e-4f) {
              return;
            }
            tex_weight = math::max(t_avg_l, t_max_l * 0.25f);
          }
          const float3 e1 = tw1 - tw0;
          const float3 e2 = tw2 - tw0;
          const float area = 0.5f * math::length(math::cross(e1, e2)) * area_stride_scale;
          if (area <= 1e-7f) {
            return;
          }
          const float power = area * em_luma * tex_weight;
          if (power <= 1e-8f) {
            return;
          }
          emissive_total_power_ += power;
          RTEmissiveTriData et{};
          et.v0_area = float4(tw0.x, tw0.y, tw0.z, area);
          et.e1_cdf = float4(e1.x, e1.y, e1.z, emissive_total_power_);
          et.e2_weight = float4(e2.x, e2.y, e2.z, power);
          et.emission_tex = float4(em.x, em.y, em.z, em_tex_w);
          et.uv_flags = uint4(pack_half2(tuv0), pack_half2(tuv1), pack_half2(tuv2), packed_flags);
          emissive_tris_buf_.append(et);
        };

        for (const int face : faces.index_range()) {
          if (emissive_tris_buf_.size() >= RT_MAX_EMISSIVE_TRIS) {
            break;
          }
          const int m_slot = math::clamp(mat_indices[face], 0, mat_last);
          if (!slot_is_emissive[uint32_t(m_slot)]) {
            continue;
          }
          const RTMaterialData &md = materials_buf_[mat_offset + uint32_t(m_slot)];
          const float3 em(
              md.emission_metallic.x, md.emission_metallic.y, md.emission_metallic.z);
          const float em_luma = 0.2126f * em.x + 0.7152f * em.y + 0.0722f * em.z;
          const EmissionTexGrid *grid_col = slot_em_grids[uint32_t(m_slot)];
          const EmissionTexGrid *grid_str = slot_em_str_grids[uint32_t(m_slot)];
          const bool tri_has_grid = (grid_col != nullptr || grid_str != nullptr);
          const bool tri_has_tex = tri_has_grid || (md.tex_ids.w >= 0) ||
                                   (md.uv_rot_alpha.z >= -0.5f);
          const bool is_baked_em = (md.color_ops.w & RT_MAT_FLAG_BAKED_PACKED_NRM_RM) != 0u;
          const int base_map_type = int(md.normal_params.w + 0.5f) & 3;
          const float2 rot_cs(md.uv_rot_base_nrm.x, md.uv_rot_base_nrm.y);
          uint32_t packed_flags = base_tri_flags;
          if (md.uv_rot_alpha.z >= -0.5f) {
            const uint32_t em_str_id = uint32_t(int(md.uv_rot_alpha.z + 0.5f));
            const uint32_t em_sf = uint32_t(int(md.uv_rot_alpha.w + 0.5f)) & 15u;
            packed_flags |= (em_sf << 1u) | (((em_str_id + 1u) & 0xFFFFu) << 8u);
          }

          const IndexRange face_tris = bke::mesh::face_triangles_range(faces, face);
          for (const int t : face_tris) {
            if (emissive_tris_buf_.size() >= RT_MAX_EMISSIVE_TRIS) {
              break;
            }
            if ((seen_em_tri++ % stride) != 0u) {
              continue;
            }
            const int3 tri = corner_tris[t];
            float3 w0 = math::transform_point(obmat, positions[corner_verts[tri.x]]);
            float3 w1 = math::transform_point(obmat, positions[corner_verts[tri.y]]);
            float3 w2 = math::transform_point(obmat, positions[corner_verts[tri.z]]);

            float2 muv0(0.0f), muv1(0.0f), muv2(0.0f);
            if (tri_has_tex) {
              if (is_baked_em) {
                if (has_uv) {
                  muv0 = uv_map[tri.x];
                  muv1 = uv_map[tri.y];
                  muv2 = uv_map[tri.z];
                }
                else {
                  /* Procedural 3D baked emitter on a UV-less mesh: span canonical [0,1]^2 bake. */
                  muv0 = float2(0.0f, 0.0f);
                  muv1 = float2(1.0f, 0.0f);
                  muv2 = float2(0.0f, 1.0f);
                }
              }
              else {
                const float2 raw0 = has_uv ? uv_map[tri.x] : float2(0.0f);
                const float2 raw1 = has_uv ? uv_map[tri.y] : float2(0.0f);
                const float2 raw2 = has_uv ? uv_map[tri.z] : float2(0.0f);
                muv0 = apply_uv_mapping_cpu(raw0, md.uv_transform, rot_cs, base_map_type);
                muv1 = apply_uv_mapping_cpu(raw1, md.uv_transform, rot_cs, base_map_type);
                muv2 = apply_uv_mapping_cpu(raw2, md.uv_transform, rot_cs, base_map_type);
              }
            }

            if (flip_winding) {
              std::swap(w1, w2);
              std::swap(muv1, muv2);
            }

            const int N = tri_has_grid ? card_subdiv : 1;
            if (N <= 1) {
              emit_emissive_tri(w0,
                                w1,
                                w2,
                                muv0,
                                muv1,
                                muv2,
                                em,
                                em_luma,
                                float(md.tex_ids.w),
                                packed_flags,
                                grid_col,
                                grid_str);
            }
            else {
              const float inv_n = 1.0f / float(N);
              auto interp_p = [&](int iu, int iv) -> float3 {
                const float u = float(iu) * inv_n;
                const float v = float(iv) * inv_n;
                return w0 * (1.0f - u - v) + w1 * u + w2 * v;
              };
              auto interp_uv = [&](int iu, int iv) -> float2 {
                const float u = float(iu) * inv_n;
                const float v = float(iv) * inv_n;
                return muv0 * (1.0f - u - v) + muv1 * u + muv2 * v;
              };
              for (int iv = 0; iv < N; iv++) {
                for (int iu = 0; iu < N - iv; iu++) {
                  /* Lower-left upright sub-triangle. */
                  emit_emissive_tri(interp_p(iu, iv),
                                    interp_p(iu + 1, iv),
                                    interp_p(iu, iv + 1),
                                    interp_uv(iu, iv),
                                    interp_uv(iu + 1, iv),
                                    interp_uv(iu, iv + 1),
                                    em,
                                    em_luma,
                                    float(md.tex_ids.w),
                                    packed_flags,
                                    grid_col,
                                    grid_str);
                  /* Upper-right inverted sub-triangle (preserves winding). */
                  if (iu + iv + 1 < N) {
                    emit_emissive_tri(interp_p(iu + 1, iv),
                                      interp_p(iu + 1, iv + 1),
                                      interp_p(iu, iv + 1),
                                      interp_uv(iu + 1, iv),
                                      interp_uv(iu + 1, iv + 1),
                                      interp_uv(iu, iv + 1),
                                      em,
                                      em_luma,
                                      float(md.tex_ids.w),
                                      packed_flags,
                                      grid_col,
                                      grid_str);
                  }
                }
              }
            }
          }
        }
      }
    }
  }
}

void RTSceneManager::finalize_tlas_build()
{
  /* Diff against previous frame's instance sequence to skip redundant TLAS rebuilds/refits. */
  bool can_update_tlas = tlas_->has_instances() &&
                         (prev_tlas_instances_.size() == next_tlas_instances_.size());
  if (can_update_tlas) {
    for (size_t i = 0; i < next_tlas_instances_.size(); i++) {
      if (prev_tlas_instances_[i].blas != next_tlas_instances_[i].blas ||
          prev_tlas_instances_[i].force_opaque != next_tlas_instances_[i].force_opaque)
      {
        can_update_tlas = false;
        break;
      }
    }
  }
  if (can_update_tlas) {
    bool any_xf_dirty = false;
    for (size_t i = 0; i < next_tlas_instances_.size(); i++) {
      const PendingTLASInstance &prev_i = prev_tlas_instances_[i];
      const PendingTLASInstance &next_i = next_tlas_instances_[i];
      if (prev_i.mask != next_i.mask ||
          std::memcmp(&prev_i.obmat, &next_i.obmat, sizeof(float4x4)) != 0)
      {
        tlas_->update_instance({int64_t(i)}, next_i.obmat, next_i.mask);
        any_xf_dirty = true;
      }
    }
    if (any_xf_dirty || any_blas_dirty_) {
      tlas_->mark_dirty();
      tlas_->build();
    }
  }
  else {
    tlas_->clear_instances();
    for (const PendingTLASInstance &ni : next_tlas_instances_) {
      tlas_->add_instance(*ni.blas, ni.obmat, ni.mask, ni.force_opaque);
    }
    /* Always build the TLAS (even with 0 instances) so vk_acceleration_structure_ is never
     * left as VK_NULL_HANDLE when all scene meshes are hidden, deleted, or in Sculpt Mode. */
    tlas_->build();
  }
  prev_tlas_instances_ = std::move(next_tlas_instances_);
  next_tlas_instances_.clear();
}

void RTSceneManager::end_sync()
{
  if (!enabled_ || !tlas_) {
    return;
  }

  /* Defer TLAS build to prepare_gpu_frame() when GPU shader-displaced BLASes or GPU Shader Editor
   * material bakes are queued (requires draw::Manager::end_sync() to have uploaded Model/Infos). */
  tlas_deferred_ = !pending_disp_blas_.empty() || !pending_mat_bakes_.empty();
  gpu_work_pending_ = tlas_deferred_;
  if (!tlas_deferred_) {
    finalize_tlas_build();
  }

  int flags = 0;
  if (cull_backfaces_) {
    flags |= 1;
  }
  if (GPU_ray_query_support()) {
    flags |= 2;
  }

  settings_buf_.params0 = float4(ray_bias_, max_distance_, gi_clamp_, 1.0f);
  settings_buf_.counts_flags = int4(int(instances_buf_.size()),
                                    int(triangles_buf_.size()),
                                    int(materials_buf_.size()),
                                    flags);
  settings_buf_.push_update();

  if (pending_disp_blas_.empty() && !disp_blas_cache_.empty()) {
    /* All displaced objects disappeared or lost their Displacement node: clear stale displaced
     * BLAS entries and re-upload pristine smooth CPU normals to GPU. */
    disp_blas_cache_.clear();
    triangles_dirty_ = true;
    triangles_full_upload_ = true;
  }

  if (needs_hit_buffers_) {
    if (instances_buf_.size() == 0) {
      RTInstanceData dummy{};
      dummy.object_to_world = float4x4::identity();
      dummy.normal_to_world = float4x4::identity();
      instances_buf_.append(dummy);
    }
    instances_buf_.push_update();
    if (triangles_dirty_ || triangles_full_upload_) {
      gpu::StorageBuf *cur_ssbo = static_cast<gpu::StorageBuf *>(triangles_buf_);
      if (triangles_full_upload_ || cur_ssbo != uploaded_tri_ssbo_ || dirty_tri_ranges_.empty()) {
        triangles_buf_.push_update();
        uploaded_tri_ssbo_ = cur_ssbo;
        triangles_full_upload_ = false;
        ++tri_ssbo_generation_;
      }
      else {
        /* Coalesce dirty slices and upload only modified triangle ranges (e.g. posed character
         * meshes) instead of re-staging the entire multi-tens-of-MB RTTriangles SSBO. */
        std::sort(dirty_tri_ranges_.begin(),
                  dirty_tri_ranges_.end(),
                  [](const uint2 &a, const uint2 &b) { return a.x < b.x; });
        uint32_t total_dirty = 0u;
        std::vector<uint2> merged;
        merged.reserve(dirty_tri_ranges_.size());
        for (const uint2 &r : dirty_tri_ranges_) {
          if (merged.empty() || r.x > merged.back().y + 64u) {
            merged.push_back(r);
          }
          else {
            merged.back().y = std::max(merged.back().y, r.y);
          }
        }
        for (const uint2 &r : merged) {
          total_dirty += (r.y - r.x);
        }
        if (total_dirty * 2u >= uint32_t(triangles_buf_.size())) {
          triangles_buf_.push_update();
          ++tri_ssbo_generation_;
        }
        else {
          const void *base_ptr = triangles_buf_.data();
          for (const uint2 &r : merged) {
            const size_t byte_off = size_t(r.x) * sizeof(RTTriangleData);
            const size_t byte_sz = size_t(r.y - r.x) * sizeof(RTTriangleData);
            GPU_storagebuf_update_sub(cur_ssbo, byte_off, byte_sz, base_ptr);
          }
          ++tri_ssbo_generation_;
        }
      }
      dirty_tri_ranges_.clear();
      triangles_dirty_ = false;
    }
    materials_buf_.push_update();
    if (mat_ops_buf_.size() == 0) {
      RTMatColorOp dummy_op{};
      dummy_op.header = int4(0, 0, 0, -1);
      mat_ops_buf_.append(dummy_op);
    }
    mat_ops_buf_.push_update();
    decals_buf_.push_update();

    emissive_tri_count_ = uint32_t(emissive_tris_buf_.size());
    if (emissive_tri_count_ > 0u && emissive_total_power_ > 1e-6f) {
      const float inv_total = 1.0f / emissive_total_power_;
      for (uint32_t i = 0; i < emissive_tri_count_; i++) {
        emissive_tris_buf_[i].e1_cdf.w *= inv_total;
        emissive_tris_buf_[i].e2_weight.w *= inv_total;
      }
      emissive_tris_buf_[emissive_tri_count_ - 1u].e1_cdf.w = 1.0f;
    }
    else {
      emissive_tris_buf_.clear();
      emissive_tri_count_ = 0u;
      emissive_total_power_ = 0.0f;
      RTEmissiveTriData dummy_et{};
      dummy_et.emission_tex = float4(0.0f, 0.0f, 0.0f, -1.0f);
      emissive_tris_buf_.append(dummy_et);
    }
    emissive_tris_buf_.push_update();

    /* Compute fast hashes of emissive geometry and instance transforms for RTDI/RT temporal
     * invalidation when lights, objects, displacement, or materials change. */
    {
      uint64_t eh = 1469598103934665603ULL;
      eh = hash_bytes(eh, &emissive_tri_count_, sizeof(emissive_tri_count_));
      eh = hash_bytes(eh, &emissive_total_power_, sizeof(emissive_total_power_));
      if (emissive_tri_count_ > 0u) {
        const uint32_t step = math::max(emissive_tri_count_ / 64u, 1u);
        for (uint32_t i = 0; i < emissive_tri_count_; i += step) {
          eh = hash_bytes(eh, &emissive_tris_buf_[i], sizeof(RTEmissiveTriData));
        }
        eh = hash_bytes(
            eh, &emissive_tris_buf_[emissive_tri_count_ - 1u], sizeof(RTEmissiveTriData));
      }
      emissive_hash_ = eh;

      const uint32_t inst_n = uint32_t(instances_buf_.size());
      uint64_t gh = 1469598103934665603ULL;
      gh = hash_bytes(gh, &inst_n, sizeof(inst_n));
      gh = hash_bytes(gh, &rtr_shader_displacement_, sizeof(rtr_shader_displacement_));
      if (inst_n > 0u) {
        const uint32_t step = math::max(inst_n / 64u, 1u);
        for (uint32_t i = 0; i < inst_n; i += step) {
          gh = hash_bytes(gh, &instances_buf_[i].object_to_world, sizeof(float4x4));
        }
        gh = hash_bytes(gh, &instances_buf_[inst_n - 1u].object_to_world, sizeof(float4x4));
      }
      const uint32_t mat_n = uint32_t(materials_buf_.size());
      gh = hash_bytes(gh, &mat_n, sizeof(mat_n));
      for (uint32_t i = 0; i < mat_n; i++) {
        gh = hash_bytes(gh, &materials_buf_[i].alpha_params, sizeof(float4));
        gh = hash_bytes(gh, &materials_buf_[i].albedo_roughness, sizeof(float4));
      }
      for (const PendingDispBLAS &pd : pending_disp_blas_) {
        gh = hash_bytes(gh, &pd.disp_hash, sizeof(pd.disp_hash));
      }
      for (const PendingMatBake &pb : pending_mat_bakes_) {
        gh = hash_bytes(gh, &pb.hash, sizeof(pb.hash));
      }
      scene_geom_hash_ = gh;
    }
  }
}

void RTSceneManager::prepare_gpu_frame(draw::View &render_view)
{
  if (!enabled_ || !tlas_ || !gpu_work_pending_) {
    return;
  }
  gpu_work_pending_ = false;

  GPU_debug_group_begin("RTScene.PrepareGPU");

  /* 1. Phase 3: GPU shader-displaced BLAS evaluation + in-place RTTriangleData normal update. */
  if (!pending_disp_blas_.empty()) {
    disp_dummy_tx_.ensure_2d(gpu::TextureFormat::UNORM_8_8_8_8,
                             int2(1, 1),
                             GPU_TEXTURE_USAGE_ATTACHMENT | GPU_TEXTURE_USAGE_SHADER_READ);
    disp_dummy_fb_.ensure(GPU_ATTACHMENT_NONE, GPU_ATTACHMENT_TEXTURE(disp_dummy_tx_));

    gpu::Shader *normals_sh = inst_.shaders.static_shader_get(RT_DISP_NORMALS);

    static GPUVertFormat disp_pos_fmt = []() {
      GPUVertFormat fmt{};
      GPU_vertformat_attr_add(&fmt, "pos", gpu::VertAttrType::SFLOAT_32_32_32);
      return fmt;
    }();

    for (const PendingDispBLAS &task : pending_disp_blas_) {
      if (task.tlas_inst_idx >= next_tlas_instances_.size()) {
        continue;
      }
      DisplacedBLASCacheEntry &entry = disp_blas_cache_[task.disp_key];
      entry.last_seen_epoch = sync_epoch_;

      gpu::IndexBuf *ibo = nullptr;
      gpu::VertBuf *pos_vbo = nullptr;
      Span<gpu::Batch *> per_mat_batches;
      if (!DRW_cache_object_surface_blas_disp_data_get(task.ob, ibo, pos_vbo, per_mat_batches) ||
          ibo == nullptr || pos_vbo == nullptr || pos_vbo->vertex_len == 0 ||
          per_mat_batches.is_empty())
      {
        continue;
      }

      const bool up_to_date = entry.valid && (entry.hash == task.disp_hash) &&
                              (entry.vert_count == pos_vbo->vertex_len) &&
                              (entry.blas != nullptr) && (entry.disp_pos_vbo != nullptr);
      bool ran_disp_capture = false;
      if (!up_to_date) {
        bool all_ready = true;
        for (GPUMaterial *gm : task.slot_gpumats) {
          if (gm == nullptr || GPU_material_status(gm) != GPU_MAT_SUCCESS) {
            all_ready = false;
            break;
          }
        }
        if (!all_ready) {
          /* Keep undisplaced BLAS while async shader compiles in viewport. */
          continue;
        }
        if (!entry.disp_pos_vbo || entry.vert_count != pos_vbo->vertex_len) {
          entry.disp_pos_vbo = gpu::VertBufPtr(
              GPU_vertbuf_create_with_format_ex(disp_pos_fmt, GPU_USAGE_DEVICE_ONLY));
          entry.disp_pos_vbo->allocate(pos_vbo->vertex_len);
          entry.vert_count = pos_vbo->vertex_len;
          entry.blas.reset();
        }
        if (!entry.blas) {
          entry.blas = gpu::BottomLevelASPtr(GPU_ray_tracing_blas_alloc("RTDispBLAS"));
        }

        disp_ps_.init();
        disp_ps_.framebuffer_set(&disp_dummy_fb_);
        disp_ps_.bind_resources(inst_.uniform_data);
        disp_ps_.bind_resources(inst_.sampling);
        disp_ps_.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
        disp_ps_.bind_ssbo(RT_DISP_OUT_BUF_SLOT, entry.disp_pos_vbo.get());
        for (int64_t m = 0; m < per_mat_batches.size(); m++) {
          gpu::Batch *mb = per_mat_batches[m];
          const int64_t gm_idx = math::min<int64_t>(m, int64_t(task.slot_gpumats.size()) - 1);
          GPUMaterial *gm = task.slot_gpumats[size_t(gm_idx)];
          if (mb == nullptr || gm == nullptr) {
            continue;
          }
          PassSimple::Sub &sub = disp_ps_.sub("RTDispSlot");
          sub.state_set(DRW_STATE_WRITE_COLOR);
          sub.material_set(*inst_.manager, gm, false, inst_.anisotropic_filtering);
          sub.push_constant("rt_disp_vert_count", int(pos_vbo->vertex_len));
          sub.draw(mb, draw::ResourceHandleRange(task.res_handle));
        }
        disp_ps_.barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_VERTEX_ATTRIB_ARRAY);
        inst_.manager->submit(disp_ps_, render_view);

        if (!entry.blas->try_refit(*ibo, *entry.disp_pos_vbo)) {
          entry.blas->add_geometry(*ibo, *entry.disp_pos_vbo);
          entry.blas->build();
        }
        entry.hash = task.disp_hash;
        entry.valid = true;
        ran_disp_capture = true;
        any_blas_dirty_ = true;
      }

      if (entry.valid && entry.blas != nullptr) {
        next_tlas_instances_[task.tlas_inst_idx].blas = entry.blas.get();
        if (needs_hit_buffers_ && normals_sh != nullptr && task.tri_count > 0u &&
            (ran_disp_capture || entry.last_normals_tri_gen != tri_ssbo_generation_))
        {
          const uint32_t ibo_tris = ibo->index_len_get() / 3u;
          const uint32_t dispatch_tris = math::min(task.tri_count, ibo_tris);
          if (dispatch_tris > 0u) {
            disp_normals_ps_.init();
            disp_normals_ps_.shader_set(normals_sh);
            disp_normals_ps_.bind_ssbo(0, ibo);
            disp_normals_ps_.bind_ssbo(1, entry.disp_pos_vbo.get());
            disp_normals_ps_.bind_ssbo(2, &triangles_buf_);
            disp_normals_ps_.push_constant("tri_offset", int(task.tri_offset));
            disp_normals_ps_.push_constant("tri_count", int(dispatch_tris));
            disp_normals_ps_.push_constant("vert_count", int(pos_vbo->vertex_len));
            disp_normals_ps_.push_constant("index_start", int(ibo->index_start_get()));
            disp_normals_ps_.push_constant("index_base", int(ibo->index_base_get()));
            disp_normals_ps_.push_constant("is_16bit", ibo->is_32bit() ? 0 : 1);
            disp_normals_ps_.dispatch(int3((int(dispatch_tris) + 63) / 64, 1, 1));
            disp_normals_ps_.barrier(GPU_BARRIER_SHADER_STORAGE);
            inst_.manager->submit(disp_normals_ps_, render_view);
          }
          entry.last_normals_tri_gen = tri_ssbo_generation_;
        }
      }
    }

    /* Evict stale displaced BLAS entries not seen recently to avoid VRAM buildup, and restore
     * clean CPU smooth normals on GPU if any displaced object stopped using displacement. */
    bool evicted_disp = false;
    for (auto it = disp_blas_cache_.begin(); it != disp_blas_cache_.end();) {
      if (it->second.last_seen_epoch + 4 < sync_epoch_) {
        it = disp_blas_cache_.erase(it);
        evicted_disp = true;
      }
      else {
        ++it;
      }
    }
    if (evicted_disp) {
      triangles_dirty_ = true;
      triangles_full_upload_ = true;
    }
    pending_disp_blas_.clear();
  }

  /* 2. Phase 4 Tier 1: GPU-bake dirty Shader Editor materials (MAT_PIPE_RT_BAKE). */
  if (!pending_mat_bakes_.empty()) {
    float4x4 viewmat = math::from_location<float4x4>(float3(0.0f, 0.0f, -2.0f));
    float4x4 winmat = float4x4::identity();
    winmat[2][2] = -0.2f;
    winmat[3][2] = -1.0f;
    bake_view_.sync(viewmat, winmat);

    bool any_mat_patched = false;
    for (const PendingMatBake &task : pending_mat_bakes_) {
      if (task.gpumat == nullptr || GPU_material_status(task.gpumat) != GPU_MAT_SUCCESS) {
        continue;
      }
      RTBakedMaterialEntry &entry = baked_mat_cache_[task.mat_key];
      entry.last_seen_epoch = sync_epoch_;

      const int res = math::clamp(task.res, 128, 2048);
      const int mip_len = (res >= 2048) ? 11 : ((res >= 1024) ? 10 : 8);
      const eGPUTextureUsage alb_usage = GPU_TEXTURE_USAGE_SHADER_READ |
                                         GPU_TEXTURE_USAGE_ATTACHMENT |
                                         GPU_texture_mipmap_usage(
                                             gpu::TextureFormat::SFLOAT_16_16_16_16);
      const eGPUTextureUsage nrm_usage = GPU_TEXTURE_USAGE_SHADER_READ |
                                         GPU_TEXTURE_USAGE_ATTACHMENT |
                                         GPU_texture_mipmap_usage(
                                             gpu::TextureFormat::UNORM_8_8_8_8);
      entry.albedo_alpha_tx.ensure_2d(
          gpu::TextureFormat::SFLOAT_16_16_16_16, int2(res, res), alb_usage, nullptr, mip_len);
      entry.normal_rm_tx.ensure_2d(
          gpu::TextureFormat::UNORM_8_8_8_8, int2(res, res), nrm_usage, nullptr, mip_len);
      entry.emission_tx.ensure_2d(
          gpu::TextureFormat::SFLOAT_16_16_16_16, int2(res, res), alb_usage, nullptr, mip_len);

      bake_fb_.ensure(GPU_ATTACHMENT_NONE,
                      GPU_ATTACHMENT_TEXTURE(entry.albedo_alpha_tx),
                      GPU_ATTACHMENT_TEXTURE(entry.normal_rm_tx),
                      GPU_ATTACHMENT_TEXTURE(entry.emission_tx));

      bake_ps_.init();
      bake_ps_.framebuffer_set(&bake_fb_);
      bake_ps_.state_set(DRW_STATE_WRITE_COLOR);
      bake_ps_.material_set(*inst_.manager, task.gpumat, false, inst_.anisotropic_filtering);
      bake_ps_.push_constant("rt_bake_proc_scale", task.proc_scale);
      bake_ps_.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
      bake_ps_.bind_resources(inst_.uniform_data);
      bake_ps_.bind_resources(inst_.sampling);
      bake_ps_.draw_procedural(GPU_PRIM_TRIS, 1, 3);
      bake_ps_.barrier(GPU_BARRIER_FRAMEBUFFER | GPU_BARRIER_TEXTURE_FETCH);
      inst_.manager->submit(bake_ps_, bake_view_);

      GPU_texture_update_mipmap_chain(entry.albedo_alpha_tx);
      GPU_texture_update_mipmap_chain(entry.normal_rm_tx);
      GPU_texture_update_mipmap_chain(entry.emission_tx);

      entry.hash = task.hash;
      entry.res = res;
      entry.is_proc_3d = task.is_proc_3d;
      entry.has_emission = GPU_material_flag_get(task.gpumat, GPU_MATFLAG_EMISSION);
      entry.has_alpha = GPU_material_flag_get(task.gpumat, GPU_MATFLAG_TRANSPARENT);
      entry.baked_valid = true;

      /* Patch all live RTMaterialData slots referencing this material for Frame-1 accuracy. */
      for (const PendingBakeSlotPatch &sp : pending_bake_slot_patches_) {
        if (sp.mat_key == task.mat_key && sp.mat_slot < uint32_t(materials_buf_.size())) {
          apply_baked_entry_to_mat(
              entry, sp.disable_decals, sp.opaque_shadow, materials_buf_[sp.mat_slot]);
          any_mat_patched = true;
          if (entry.has_alpha) {
            for (PendingTLASInstance &ni : next_tlas_instances_) {
              if (sp.mat_slot >= ni.mat_offset && sp.mat_slot < ni.mat_offset + ni.mat_count) {
                ni.force_opaque = false;
              }
            }
          }
        }
      }
    }
    if (any_mat_patched) {
      materials_buf_.push_update();
    }

    /* LRU cap at 64 baked materials to keep VRAM bounded. */
    if (baked_mat_cache_.size() > 64) {
      uint64_t oldest_key = 0;
      uint64_t oldest_epoch = UINT64_MAX;
      for (const auto &kv : baked_mat_cache_) {
        if (kv.second.last_seen_epoch < oldest_epoch) {
          oldest_epoch = kv.second.last_seen_epoch;
          oldest_key = kv.first;
        }
      }
      if (oldest_epoch < sync_epoch_) {
        baked_mat_cache_.erase(oldest_key);
      }
    }
    pending_mat_bakes_.clear();
    pending_bake_slot_patches_.clear();
  }

  /* 3. Finalize TLAS build now that displaced BLASes and baked material opacity flags are ready. */
  if (tlas_deferred_) {
    finalize_tlas_build();
    tlas_deferred_ = false;
  }

  GPU_debug_group_end();
}

void RTSceneManager::begin_render_frame(int2 extent)
{
  if (!enabled_) {
    return;
  }
  constexpr eGPUTextureUsage rw_usage = GPU_TEXTURE_USAGE_SHADER_READ |
                                        GPU_TEXTURE_USAGE_SHADER_WRITE;
  const bool r0 = linear_depth_tx_[0].ensure_2d(gpu::TextureFormat::SFLOAT_32_32, extent, rw_usage);
  const bool r1 = linear_depth_tx_[1].ensure_2d(gpu::TextureFormat::SFLOAT_32_32, extent, rw_usage);
  if (r0 || r1 || depth_extent_ != extent) {
    linear_depth_tx_[0].clear(float4(1e6f, 0.0f, 0.0f, 0.0f));
    linear_depth_tx_[1].clear(float4(1e6f, 0.0f, 0.0f, 0.0f));
    depth_extent_ = extent;
    depth_history_valid_ = false;
  }
  depth_written_this_frame_ = false;
}

bool RTSceneManager::claim_linear_depth_write()
{
  if (!depth_written_this_frame_) {
    depth_written_this_frame_ = true;
    return true;
  }
  return false;
}

void RTSceneManager::end_render_frame()
{
  if (!enabled_) {
    return;
  }
  if (depth_written_this_frame_) {
    depth_hist_idx_ ^= 1;
    depth_history_valid_ = true;
    depth_written_this_frame_ = false;
  }
}

void RTSceneManager::free_render_buffers()
{
  linear_depth_tx_[0].free();
  linear_depth_tx_[1].free();
  depth_extent_ = int2(0);
  depth_history_valid_ = false;
  depth_written_this_frame_ = false;
}

void RTSceneManager::swap_anim_history(AnimHistory &h)
{
  auto swap_tex = [](draw::Texture &a, draw::Texture &b) {
    draw::Texture tmp;
    tmp = std::move(a);
    a = std::move(b);
    b = std::move(tmp);
  };
  swap_tex(linear_depth_tx_[0], h.linear_depth_tx[0]);
  swap_tex(linear_depth_tx_[1], h.linear_depth_tx[1]);
  std::swap(depth_hist_idx_, h.depth_hist_idx);
  std::swap(depth_extent_, h.depth_extent);
  std::swap(depth_history_valid_, h.depth_history_valid);
  depth_written_this_frame_ = false;
}

}  // namespace blender::eevee