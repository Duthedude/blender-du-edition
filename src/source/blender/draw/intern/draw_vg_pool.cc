/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <algorithm>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "BKE_virtual_geometry.hh"
#include "DNA_mesh_types.h"
#include "DRW_post_process.hh"
#include "GPU_storage_buffer.hh"

#include "draw_vg_pool.hh"

namespace blender::draw::vg {

static constexpr size_t VG_CLUSTER_U32_STRIDE = sizeof(bke::vg::VGClusterHeader) / sizeof(uint32_t);
static constexpr int VG_MAX_ASYNC_WORKERS = 2;
static constexpr size_t VG_MAX_PENDING_AUTO_JOBS = 64;

struct VGAsyncState {
  std::mutex mutex;
  std::deque<bke::vg::VGRawMeshSnapshot> pending;
  std::vector<std::shared_ptr<bke::vg::VGFileView>> completed;
  std::vector<uint64_t> failed;
  int active_workers = 0;
  uint64_t generation = 0;
};

static void vg_async_worker_loop(std::shared_ptr<VGAsyncState> state)
{
  for (;;) {
    bke::vg::VGRawMeshSnapshot job;
    uint64_t job_gen = 0;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->pending.empty()) {
        state->active_workers--;
        return;
      }
      job = std::move(state->pending.front());
      state->pending.pop_front();
      job_gen = state->generation;
    }

    const uint64_t hash = job.content_hash;
    std::shared_ptr<bke::vg::VGFileView> view = BKE_mesh_vg_build_runtime_from_snapshot(job);

    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->generation != job_gen) {
        continue;
      }
      if (view && !view->clusters.is_empty() && !view->pages_blob.is_empty()) {
        state->completed.push_back(std::move(view));
      }
      else {
        state->failed.push_back(hash);
      }
    }
  }
}

VGPagedPool::VGPagedPool() : async_state_(std::make_shared<VGAsyncState>()) {}

VGPagedPool::~VGPagedPool()
{
  free_buffers();
}

void VGPagedPool::clear_cpu_and_cancel()
{
  std::lock_guard<std::recursive_mutex> pool_lock(pool_mutex_);
  pool_generation_++;
  if (async_state_) {
    std::lock_guard<std::mutex> lock(async_state_->mutex);
    async_state_->generation++;
    async_state_->pending.clear();
    async_state_->completed.clear();
    async_state_->failed.clear();
  }
  cpu_cluster_words_.clear_and_shrink();
  cpu_data_words_.clear_and_shrink();
  entries_.clear();
  failed_hashes_.clear();
  budget_rejected_hashes_.clear();
  in_flight_hashes_.clear();
  invalidated_in_flight_hashes_.clear();
  gpu_dirty_ = false;
  needs_evict_next_frame_ = false;
  just_uploaded_auto_ = false;
  pending_gpu_free_ = true;
}

void VGPagedPool::invalidate_hash(uint64_t hash)
{
  std::lock_guard<std::recursive_mutex> pool_lock(pool_mutex_);
  failed_hashes_.erase(hash);
  budget_rejected_hashes_.erase(hash);
  if (in_flight_hashes_.count(hash) != 0) {
    invalidated_in_flight_hashes_.insert(hash);
  }
  auto it = entries_.find(hash);
  if (it != entries_.end()) {
    it->second.invalidated = true;
    needs_evict_next_frame_ = true;
  }
}

void VGPagedPool::free_gpu_buffers_unlocked()
{
  pending_gpu_free_ = false;
  if (clusters_ssbo_ != nullptr) {
    GPU_storagebuf_free(clusters_ssbo_);
    clusters_ssbo_ = nullptr;
    clusters_gpu_bytes_ = 0;
  }
  if (data_ssbo_ != nullptr) {
    GPU_storagebuf_free(data_ssbo_);
    data_ssbo_ = nullptr;
    data_gpu_bytes_ = 0;
  }
  gpu_dirty_ = false;
}

void VGPagedPool::free_buffers()
{
  std::lock_guard<std::recursive_mutex> pool_lock(pool_mutex_);
  clear_cpu_and_cancel();
  free_gpu_buffers_unlocked();
}

bool VGPagedPool::has_stale_or_invalid_entries_unlocked(uint64_t min_age_frames) const
{
  for (const auto &kv : entries_) {
    const VGPoolEntryInternal &e = kv.second;
    if (e.invalidated || (e.has_source_view && e.source_view.expired())) {
      return true;
    }
    if (frame_counter_ > min_age_frames && e.pub.last_used_frame < frame_counter_ - min_age_frames)
    {
      return true;
    }
  }
  return false;
}

bool VGPagedPool::compact_entries_unlocked(uint64_t min_age_frames)
{
  Vector<uint32_t> new_clusters;
  Vector<uint32_t> new_data;
  std::map<uint64_t, VGPoolEntryInternal> new_entries;
  for (const auto &kv : entries_) {
    const VGPoolEntryInternal &old_wrap = kv.second;
    const VGPoolEntry &old_e = old_wrap.pub;
    const bool is_invalid = old_wrap.invalidated ||
                            (old_wrap.has_source_view && old_wrap.source_view.expired());
    const bool is_stale = (frame_counter_ > min_age_frames) &&
                          (old_e.last_used_frame < frame_counter_ - min_age_frames);
    if (is_invalid || is_stale) {
      continue;
    }
    VGPoolEntryInternal wrap = old_wrap;
    VGPoolEntry &e = wrap.pub;
    e.cluster_base = uint32_t(new_clusters.size() / VG_CLUSTER_U32_STRIDE);
    e.data_word_base = uint32_t(new_data.size());
    const int64_t d_delta = int64_t(e.data_word_base) - int64_t(old_e.data_word_base);
    const size_t dst_c = new_clusters.size();
    new_clusters.resize(dst_c + size_t(e.cluster_count) * VG_CLUSTER_U32_STRIDE);
    for (uint32_t i = 0; i < e.cluster_count; i++) {
      bke::vg::VGClusterHeader ch;
      std::memcpy(&ch,
                  cpu_cluster_words_.data() +
                      size_t(old_e.cluster_base + i) * VG_CLUSTER_U32_STRIDE,
                  sizeof(ch));
      ch.pos_word_offset = uint32_t(int64_t(ch.pos_word_offset) + d_delta);
      ch.attr_word_offset = uint32_t(int64_t(ch.attr_word_offset) + d_delta);
      ch.index_word_offset = uint32_t(int64_t(ch.index_word_offset) + d_delta);
      std::memcpy(new_clusters.data() + dst_c + size_t(i) * VG_CLUSTER_U32_STRIDE,
                  &ch,
                  sizeof(ch));
    }
    const size_t dst_d = new_data.size();
    new_data.resize(dst_d + size_t(e.data_word_count));
    std::memcpy(new_data.data() + dst_d,
                cpu_data_words_.data() + size_t(old_e.data_word_base),
                size_t(e.data_word_count) * sizeof(uint32_t));
    new_entries.emplace(kv.first, std::move(wrap));
  }
  const bool removed_entries = new_entries.size() < entries_.size();
  const bool reclaimed_words = (new_clusters.size() < cpu_cluster_words_.size()) ||
                               (new_data.size() < cpu_data_words_.size());
  if (removed_entries || reclaimed_words) {
    entries_ = std::move(new_entries);
    cpu_cluster_words_ = std::move(new_clusters);
    cpu_data_words_ = std::move(new_data);
    if (entries_.empty()) {
      cpu_cluster_words_.clear_and_shrink();
      cpu_data_words_.clear_and_shrink();
    }
    budget_rejected_hashes_.clear();
    gpu_dirty_ = true;
    return true;
  }
  return false;
}

std::optional<VGPoolEntry> VGPagedPool::ingest_view(
    uint64_t hash,
    const bke::vg::VGFileView &view,
    const std::shared_ptr<const bke::vg::VGFileView> &source_view,
    bool replace_existing)
{
  std::lock_guard<std::recursive_mutex> pool_lock(pool_mutex_);
  auto existing = entries_.find(hash);
  if (existing != entries_.end() && !replace_existing) {
    const bool invalid = existing->second.invalidated ||
                         (existing->second.has_source_view &&
                          existing->second.source_view.expired());
    if (!invalid) {
      existing->second.pub.last_used_frame = frame_counter_;
      return existing->second.pub;
    }
    replace_existing = true;
  }
  if (view.clusters.is_empty() || view.pages_blob.is_empty()) {
    return std::nullopt;
  }

  const size_t add_bytes = size_t(view.clusters.size()) * sizeof(bke::vg::VGClusterHeader) +
                           size_t(view.pages_blob.size()) * sizeof(uint32_t);
  if (used_bytes_unlocked() + add_bytes > budget_bytes_) {
    /* Only schedule next-frame eviction if stale or invalid entries exist to reclaim; avoids
     * wiping 100% of active meshes every frame when a single scene exceeds the nominal budget. */
    if (replace_existing || has_stale_or_invalid_entries_unlocked(1)) {
      needs_evict_next_frame_ = true;
    }
    /* Remember budget rejection so Auto-VG does not infinitely rebuild this mesh every frame
     * while all existing pool entries remain active. Cleared when budget grows or entries evict. */
    if (!replace_existing) {
      budget_rejected_hashes_.insert(hash);
    }
    return std::nullopt;
  }

  VGPoolEntry entry;
  entry.content_hash = hash;
  entry.cluster_base = total_clusters_unlocked();
  entry.cluster_count = uint32_t(view.clusters.size());
  entry.data_word_base = uint32_t(cpu_data_words_.size());
  entry.data_word_count = uint32_t(view.pages_blob.size());
  entry.last_used_frame = frame_counter_;

  /* Patch relative word offsets inside each cluster header to global pool offsets. */
  const size_t old_cwords = cpu_cluster_words_.size();
  cpu_cluster_words_.resize(old_cwords + size_t(entry.cluster_count) * VG_CLUSTER_U32_STRIDE);
  for (uint32_t i = 0; i < entry.cluster_count; i++) {
    bke::vg::VGClusterHeader ch = view.clusters[i];
    ch.pos_word_offset += entry.data_word_base;
    ch.attr_word_offset += entry.data_word_base;
    ch.index_word_offset += entry.data_word_base;
    std::memcpy(cpu_cluster_words_.data() + old_cwords + size_t(i) * VG_CLUSTER_U32_STRIDE,
                &ch,
                sizeof(ch));
  }

  const size_t old_dwords = cpu_data_words_.size();
  cpu_data_words_.resize(old_dwords + size_t(entry.data_word_count));
  std::memcpy(cpu_data_words_.data() + old_dwords,
              view.pages_blob.data(),
              size_t(entry.data_word_count) * sizeof(uint32_t));

  VGPoolEntryInternal wrap;
  wrap.pub = entry;
  if (source_view) {
    wrap.source_view = source_view;
    wrap.has_source_view = true;
  }
  wrap.invalidated = false;

  gpu_dirty_ = true;
  if (existing != entries_.end()) {
    existing->second = std::move(wrap);
    /* Reclaim the orphaned old words on next frame compaction. */
    needs_evict_next_frame_ = true;
    return existing->second.pub;
  }
  auto [ins_it, _] = entries_.emplace(hash, std::move(wrap));
  return ins_it->second.pub;
}

void VGPagedPool::drain_async_completed()
{
  std::lock_guard<std::recursive_mutex> pool_lock(pool_mutex_);
  if (!async_state_) {
    return;
  }
  std::vector<std::shared_ptr<bke::vg::VGFileView>> done;
  std::vector<uint64_t> failed;
  {
    std::lock_guard<std::mutex> lock(async_state_->mutex);
    done.swap(async_state_->completed);
    failed.swap(async_state_->failed);
  }
  for (uint64_t h : failed) {
    in_flight_hashes_.erase(h);
    if (invalidated_in_flight_hashes_.erase(h) == 0) {
      failed_hashes_.insert(h);
    }
  }
  for (const auto &v : done) {
    if (!v) {
      continue;
    }
    const uint64_t h = v->header.content_hash;
    in_flight_hashes_.erase(h);
    if (invalidated_in_flight_hashes_.erase(h) != 0) {
      continue;
    }
    if (ingest_view(h, *v).has_value()) {
      just_uploaded_auto_ = true;
    }
  }
}

void VGPagedPool::begin_frame(size_t budget_bytes)
{
  std::lock_guard<std::recursive_mutex> pool_lock(pool_mutex_);
  frame_counter_++;
  if (pending_gpu_free_) {
    free_gpu_buffers_unlocked();
  }
  const size_t new_budget = std::max<size_t>(budget_bytes, 64ull * 1024ull * 1024ull);
  if (new_budget > budget_bytes_) {
    budget_rejected_hashes_.clear();
  }
  budget_bytes_ = new_budget;

  /* Break budget_rejected_hashes_ deadlocks and prevent deleted/hidden VG meshes from leaking
   * VRAM permanently:
   * - Under budget pressure (rejected hashes pending, explicit eviction flag, or >85% budget),
   *   compact any entry unused on the previous frame (last_used_frame + 1 < frame_counter_).
   * - Otherwise proactively compact genuinely stale entries (unused for >2 frames) or any
   *   invalidated/expired explicit VG views. */
  const bool high_pressure = needs_evict_next_frame_ || !budget_rejected_hashes_.empty() ||
                             (used_bytes_unlocked() > (budget_bytes_ * 85ull) / 100ull);
  if (high_pressure) {
    if (needs_evict_next_frame_ || has_stale_or_invalid_entries_unlocked(1)) {
      compact_entries_unlocked(1);
    }
  }
  else if (has_stale_or_invalid_entries_unlocked(2)) {
    compact_entries_unlocked(2);
  }
  needs_evict_next_frame_ = false;

  if (entries_.empty() && (clusters_ssbo_ != nullptr || data_ssbo_ != nullptr)) {
    free_gpu_buffers_unlocked();
  }

  drain_async_completed();
}

void VGPagedPool::end_frame()
{
  std::lock_guard<std::recursive_mutex> pool_lock(pool_mutex_);
  if (pending_gpu_free_) {
    free_gpu_buffers_unlocked();
  }
  if (!budget_rejected_hashes_.empty()) {
    for (const auto &kv : entries_) {
      const VGPoolEntryInternal &e = kv.second;
      if (e.invalidated || (e.has_source_view && e.source_view.expired()) ||
          e.pub.last_used_frame < frame_counter_)
      {
        needs_evict_next_frame_ = true;
        break;
      }
    }
  }
  if (entries_.empty() && (clusters_ssbo_ != nullptr || data_ssbo_ != nullptr)) {
    free_gpu_buffers_unlocked();
  }
}

std::optional<VGPoolEntry> VGPagedPool::ensure_mesh(const Main *bmain, const Mesh *mesh)
{
  if (!BKE_mesh_vg_is_enabled(mesh)) {
    return std::nullopt;
  }
  const uint64_t hash = mesh->vg_content_hash;
  uint64_t gen_before = 0;
  bool replace_existing = false;
  {
    std::lock_guard<std::recursive_mutex> pool_lock(pool_mutex_);
    auto it = entries_.find(hash);
    if (it != entries_.end()) {
      const bool invalid = it->second.invalidated ||
                           (it->second.has_source_view && it->second.source_view.expired());
      if (!invalid) {
        it->second.pub.last_used_frame = frame_counter_;
        return it->second.pub;
      }
      /* Cached .vgbin view was invalidated via BKE_mesh_vg_cache_invalidate(): reload fresh. */
      replace_existing = true;
      failed_hashes_.erase(hash);
      budget_rejected_hashes_.erase(hash);
    }
    else if (budget_rejected_hashes_.count(hash) != 0) {
      return std::nullopt;
    }
    gen_before = pool_generation_;
  }

  std::shared_ptr<bke::vg::VGFileView> view = BKE_mesh_vg_load_view(bmain, mesh);
  if (!view) {
    return std::nullopt;
  }

  std::lock_guard<std::recursive_mutex> pool_lock(pool_mutex_);
  if (pool_generation_ != gen_before) {
    return std::nullopt;
  }
  return ingest_view(hash, *view, view, replace_existing);
}

std::optional<VGPoolEntry> VGPagedPool::ensure_auto_mesh(const Mesh *mesh, bool synchronous)
{
  if (mesh == nullptr) {
    return std::nullopt;
  }
  const uint64_t hash = BKE_mesh_vg_compute_runtime_hash(mesh);
  if (hash == 0) {
    return std::nullopt;
  }

  if (synchronous) {
    uint64_t gen_before = 0;
    bool replace_existing = false;
    {
      std::lock_guard<std::recursive_mutex> pool_lock(pool_mutex_);
      auto it = entries_.find(hash);
      if (it != entries_.end()) {
        if (!it->second.invalidated) {
          it->second.pub.last_used_frame = frame_counter_;
          return it->second.pub;
        }
        replace_existing = true;
        failed_hashes_.erase(hash);
        budget_rejected_hashes_.erase(hash);
      }
      else if (failed_hashes_.count(hash) != 0 || budget_rejected_hashes_.count(hash) != 0) {
        return std::nullopt;
      }
      gen_before = pool_generation_;
    }

    bke::vg::VGRawMeshSnapshot snap;
    if (!BKE_mesh_vg_extract_snapshot(mesh, hash, snap)) {
      std::lock_guard<std::recursive_mutex> pool_lock(pool_mutex_);
      if (pool_generation_ == gen_before) {
        failed_hashes_.insert(hash);
      }
      return std::nullopt;
    }
    std::shared_ptr<bke::vg::VGFileView> view = BKE_mesh_vg_build_runtime_from_snapshot(snap);
    std::lock_guard<std::recursive_mutex> pool_lock(pool_mutex_);
    if (pool_generation_ != gen_before) {
      return std::nullopt;
    }
    if (!view) {
      failed_hashes_.insert(hash);
      return std::nullopt;
    }
    return ingest_view(hash, *view, nullptr, replace_existing);
  }

  std::lock_guard<std::recursive_mutex> pool_lock(pool_mutex_);
  auto it = entries_.find(hash);
  if (it != entries_.end() && !it->second.invalidated) {
    it->second.pub.last_used_frame = frame_counter_;
    return it->second.pub;
  }
  if (failed_hashes_.count(hash) != 0 || budget_rejected_hashes_.count(hash) != 0) {
    return std::nullopt;
  }

  /* Viewport interactive mode: build on background worker thread without hitching UI. */
  if (in_flight_hashes_.count(hash) != 0) {
    return std::nullopt;
  }
  if (in_flight_hashes_.size() >= VG_MAX_PENDING_AUTO_JOBS) {
    return std::nullopt;
  }

  bke::vg::VGRawMeshSnapshot snap;
  if (!BKE_mesh_vg_extract_snapshot(mesh, hash, snap)) {
    failed_hashes_.insert(hash);
    return std::nullopt;
  }

  in_flight_hashes_.insert(hash);
  if (async_state_) {
    std::lock_guard<std::mutex> lock(async_state_->mutex);
    async_state_->pending.push_back(std::move(snap));
    if (async_state_->active_workers < VG_MAX_ASYNC_WORKERS) {
      async_state_->active_workers++;
      std::thread(vg_async_worker_loop, async_state_).detach();
    }
  }
  return std::nullopt;
}

int VGPagedPool::pending_auto_builds() const
{
  std::lock_guard<std::recursive_mutex> pool_lock(pool_mutex_);
  if (!async_state_) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(async_state_->mutex);
  return int(async_state_->pending.size()) + async_state_->active_workers +
         int(async_state_->completed.size());
}

void VGPagedPool::flush_uploads()
{
  std::lock_guard<std::recursive_mutex> pool_lock(pool_mutex_);
  if (pending_gpu_free_) {
    free_gpu_buffers_unlocked();
  }
  if (!budget_rejected_hashes_.empty()) {
    for (const auto &kv : entries_) {
      const VGPoolEntryInternal &e = kv.second;
      if (e.invalidated || (e.has_source_view && e.source_view.expired()) ||
          e.pub.last_used_frame < frame_counter_)
      {
        needs_evict_next_frame_ = true;
        break;
      }
    }
  }
  if (entries_.empty()) {
    free_gpu_buffers_unlocked();
    return;
  }

  const size_t cbytes = std::max<size_t>(16u, cpu_cluster_words_.size() * sizeof(uint32_t));
  const size_t dbytes = std::max<size_t>(16u, cpu_data_words_.size() * sizeof(uint32_t));

  /* Shrink GPU SSBOs when resident data dropped well below allocated capacity after eviction
   * so reclaimed pool bytes are actually returned to VRAM. */
  const bool shrink_clusters =
      (clusters_ssbo_ != nullptr) &&
      (clusters_gpu_bytes_ > std::max<size_t>(16ull * 1024ull * 1024ull, cbytes * 2));
  if (clusters_ssbo_ == nullptr || clusters_gpu_bytes_ < cbytes || shrink_clusters) {
    if (clusters_ssbo_) {
      GPU_storagebuf_free(clusters_ssbo_);
    }
    clusters_gpu_bytes_ = shrink_clusters ? cbytes : std::max(cbytes, clusters_gpu_bytes_ * 2);
    clusters_ssbo_ = GPU_storagebuf_create_ex(
        clusters_gpu_bytes_, nullptr, GPU_USAGE_DYNAMIC, "VG_Clusters");
    gpu_dirty_ = true;
  }
  const bool shrink_data =
      (data_ssbo_ != nullptr) &&
      (data_gpu_bytes_ > std::max<size_t>(16ull * 1024ull * 1024ull, dbytes * 2));
  if (data_ssbo_ == nullptr || data_gpu_bytes_ < dbytes || shrink_data) {
    if (data_ssbo_) {
      GPU_storagebuf_free(data_ssbo_);
    }
    data_gpu_bytes_ = shrink_data ? dbytes : std::max(dbytes, data_gpu_bytes_ * 2);
    data_ssbo_ = GPU_storagebuf_create_ex(data_gpu_bytes_, nullptr, GPU_USAGE_DYNAMIC, "VG_Data");
    gpu_dirty_ = true;
  }

  if (gpu_dirty_) {
    if (!cpu_cluster_words_.is_empty()) {
      const size_t pad_words = clusters_gpu_bytes_ / sizeof(uint32_t);
      if (pad_words > cpu_cluster_words_.size()) {
        Vector<uint32_t> padded(pad_words, 0u);
        std::memcpy(padded.data(),
                    cpu_cluster_words_.data(),
                    cpu_cluster_words_.size() * sizeof(uint32_t));
        GPU_storagebuf_update(clusters_ssbo_, padded.data());
      }
      else {
        GPU_storagebuf_update(clusters_ssbo_, cpu_cluster_words_.data());
      }
    }
    if (!cpu_data_words_.is_empty()) {
      const size_t pad_words = data_gpu_bytes_ / sizeof(uint32_t);
      if (pad_words > cpu_data_words_.size()) {
        Vector<uint32_t> padded(pad_words, 0u);
        std::memcpy(
            padded.data(), cpu_data_words_.data(), cpu_data_words_.size() * sizeof(uint32_t));
        GPU_storagebuf_update(data_ssbo_, padded.data());
      }
      else {
        GPU_storagebuf_update(data_ssbo_, cpu_data_words_.data());
      }
    }
    gpu_dirty_ = false;
  }
}

VGPagedPool &vg_paged_pool_get()
{
  static VGPagedPool pool;
  return pool;
}

}  // namespace blender::draw::vg

namespace blender {

void DRW_vg_pool_clear_cpu_and_cancel()
{
  draw::vg::vg_paged_pool_get().clear_cpu_and_cancel();
}

}  // namespace blender
