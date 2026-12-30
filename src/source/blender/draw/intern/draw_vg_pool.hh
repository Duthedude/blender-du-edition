/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup draw
 *
 * Shared GPU paged cluster pool for Virtual Geometry (Nanite) across EEVEE & Workbench.
 */

#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>

#include "BLI_vector.hh"
#include "DRW_gpu_wrapper.hh"

namespace blender {

struct Main;
struct Mesh;

namespace bke::vg {
struct VGFileView;
}

namespace draw::vg {

struct VGAsyncState;

struct VGPoolEntry {
  uint64_t content_hash = 0;
  uint32_t cluster_base = 0;
  uint32_t cluster_count = 0;
  uint32_t data_word_base = 0;
  uint32_t data_word_count = 0;
  uint64_t last_used_frame = 0;
};

class VGPagedPool {
 private:
  /**
   * Protects all pool state (entries_, CPU staging buffers, hash sets, GPU SSBO handles).
   * Lock ordering: ALWAYS acquire `pool_mutex_` before `async_state_->mutex` (never reverse).
   */
  mutable std::recursive_mutex pool_mutex_;

  uint64_t frame_counter_ = 0;
  uint64_t pool_generation_ = 0;
  size_t budget_bytes_ = 768ull * 1024ull * 1024ull;

  /* Flat resident GPU cluster headers + packed vertex/index words (patched offsets). */
  Vector<uint32_t> cpu_cluster_words_;
  Vector<uint32_t> cpu_data_words_;
  bool gpu_dirty_ = false;

  struct VGPoolEntryInternal {
    VGPoolEntry pub;
    std::weak_ptr<const bke::vg::VGFileView> source_view;
    bool has_source_view = false;
    bool invalidated = false;
  };

  std::map<uint64_t, VGPoolEntryInternal> entries_;
  std::set<uint64_t> failed_hashes_;
  std::set<uint64_t> budget_rejected_hashes_;
  std::set<uint64_t> in_flight_hashes_;
  std::set<uint64_t> invalidated_in_flight_hashes_;
  std::shared_ptr<VGAsyncState> async_state_;
  bool needs_evict_next_frame_ = false;
  bool just_uploaded_auto_ = false;
  bool pending_gpu_free_ = false;

  gpu::StorageBuf *clusters_ssbo_ = nullptr;
  gpu::StorageBuf *data_ssbo_ = nullptr;
  size_t clusters_gpu_bytes_ = 0;
  size_t data_gpu_bytes_ = 0;

  std::optional<VGPoolEntry> ingest_view(
      uint64_t hash,
      const bke::vg::VGFileView &view,
      const std::shared_ptr<const bke::vg::VGFileView> &source_view = nullptr,
      bool replace_existing = false);
  bool has_stale_or_invalid_entries_unlocked(uint64_t min_age_frames) const;
  bool compact_entries_unlocked(uint64_t min_age_frames);
  void free_gpu_buffers_unlocked();
  void drain_async_completed();
  size_t used_bytes_unlocked() const
  {
    return cpu_cluster_words_.size() * sizeof(uint32_t) +
           cpu_data_words_.size() * sizeof(uint32_t);
  }
  uint32_t total_clusters_unlocked() const
  {
    return uint32_t(cpu_cluster_words_.size() / 24u); /* sizeof(VGClusterHeader) == 96 == 24 u32 */
  }

 public:
  VGPagedPool();
  ~VGPagedPool();

  void free_buffers();
  /** Thread-safe reset without requiring a GPU context (cancels async builds & frees CPU pool). */
  void clear_cpu_and_cancel();
  /** Mark a specific content hash invalid so its GPU clusters are evicted & reloaded. */
  void invalidate_hash(uint64_t hash);
  bool needs_gpu_free() const
  {
    std::lock_guard<std::recursive_mutex> lock(pool_mutex_);
    return pending_gpu_free_;
  }

  void begin_frame(size_t budget_bytes);
  void end_frame();

  /**
   * Ensure an explicitly converted mesh's clusters & packed vertex/index data are resident.
   * Returns std::nullopt if mesh has no valid .vgbin or pool budget is exceeded.
   */
  std::optional<VGPoolEntry> ensure_mesh(const Main *bmain, const Mesh *mesh);

  /**
   * Non-destructive Automatic VG: ensures a regular static mesh's DAG is resident in the pool.
   * When `synchronous == false` (viewport), queues unbuilt meshes on background worker threads
   * and returns std::nullopt until ready (zero UI freeze!). When `synchronous == true` (F12
   * render), builds immediately on-thread.
   */
  std::optional<VGPoolEntry> ensure_auto_mesh(const Mesh *mesh, bool synchronous);

  /** Number of auto-VG meshes currently building in the background. */
  int pending_auto_builds() const;

  /** True if at least one newly built auto-VG mesh was uploaded during this frame. */
  bool consume_newly_ready()
  {
    std::lock_guard<std::recursive_mutex> lock(pool_mutex_);
    const bool v = just_uploaded_auto_;
    just_uploaded_auto_ = false;
    return v;
  }

  /** Upload dirty CPU-staged additions to GPU SSBOs before GPU culling/raster passes. */
  void flush_uploads();

  gpu::StorageBuf *clusters_buf() const
  {
    std::lock_guard<std::recursive_mutex> lock(pool_mutex_);
    return clusters_ssbo_;
  }
  gpu::StorageBuf *data_buf() const
  {
    std::lock_guard<std::recursive_mutex> lock(pool_mutex_);
    return data_ssbo_;
  }

  size_t used_bytes() const
  {
    std::lock_guard<std::recursive_mutex> lock(pool_mutex_);
    return used_bytes_unlocked();
  }
  uint32_t total_clusters() const
  {
    std::lock_guard<std::recursive_mutex> lock(pool_mutex_);
    return total_clusters_unlocked();
  }
  uint32_t total_data_words() const
  {
    std::lock_guard<std::recursive_mutex> lock(pool_mutex_);
    return uint32_t(cpu_data_words_.size());
  }
};

VGPagedPool &vg_paged_pool_get();

}  // namespace draw::vg
}  // namespace blender
