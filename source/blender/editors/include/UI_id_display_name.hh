/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include <cstddef>
#include <cstring>
#include <string>

namespace blender::ui {

/**
 * Return the display length of an ID name with a trailing Blender numeric duplicate suffix
 * stripped (a dot followed by 3 or more ASCII digits, e.g. ".001", ".002", ".1000"),
 * while keeping at least one character before the dot.
 */
inline size_t id_display_name_len(const char *name, const size_t len)
{
  if (name == nullptr || len < 5) {
    return len;
  }
  size_t i = len;
  while (i > 0 && name[i - 1] >= '0' && name[i - 1] <= '9') {
    i--;
  }
  const size_t digits = len - i;
  if (digits >= 3 && i >= 2 && name[i - 1] == '.') {
    return i - 1;
  }
  return len;
}

inline size_t id_display_name_len(const char *name)
{
  return name ? id_display_name_len(name, std::strlen(name)) : 0;
}

inline void id_display_name_strip_inplace(char *str)
{
  if (str == nullptr) {
    return;
  }
  const size_t len = std::strlen(str);
  const size_t new_len = id_display_name_len(str, len);
  if (new_len < len) {
    str[new_len] = '\0';
  }
}

/**
 * Strip a trailing Blender numeric duplicate suffix from the ID name segment inside
 * `str[prefix_offset..sep]` while keeping any prefix before `prefix_offset` and any
 * separator + library suffix starting at `sep_char`.
 */
inline void id_display_name_strip_with_prefix_inplace(char *str,
                                                      const int prefix_offset,
                                                      const char sep_char)
{
  if (str == nullptr || prefix_offset < 0) {
    return;
  }
  char *seg = str + prefix_offset;
  char *sep = (sep_char != '\0') ? std::strchr(seg, sep_char) : nullptr;
  const size_t seg_len = sep ? size_t(sep - seg) : std::strlen(seg);
  const size_t new_len = id_display_name_len(seg, seg_len);
  if (new_len < seg_len) {
    if (sep) {
      std::memmove(seg + new_len, sep, std::strlen(sep) + 1);
    }
    else {
      seg[new_len] = '\0';
    }
  }
}

inline void id_display_name_copy(char *dst, const size_t dst_size, const char *src)
{
  if (dst == nullptr || dst_size == 0) {
    return;
  }
  if (src == nullptr) {
    dst[0] = '\0';
    return;
  }
  const size_t len = id_display_name_len(src);
  const size_t copy_len = (len < dst_size - 1) ? len : (dst_size - 1);
  if (copy_len > 0) {
    std::memcpy(dst, src, copy_len);
  }
  dst[copy_len] = '\0';
}

inline std::string id_display_name_string(const char *src)
{
  if (src == nullptr) {
    return {};
  }
  return std::string(src, id_display_name_len(src));
}

}  // namespace blender::ui
