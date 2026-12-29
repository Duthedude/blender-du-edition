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
  in_flight_hashes_.clear();
  gpu_dirty_ = false;
  needs_evict_next_frame_ = false;
  just_uploaded_auto_ = false;
  pending_gpu_free_ = true;
}

void VGPagedPool::free_buffers()
{
  clear_cpu_and_cancel();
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
}

const VGPoolEntry *VGPagedPool::ingest_view(uint64_t hash, const bke::vg::VGFileView &view)
{
  auto existing = entries_.find(hash);
  if (existing != entries_.end()) {
    existing->second.last_used_frame = frame_counter_;
    return &existing->second;
  }
  if (view.clusters.is_empty() || view.pages_blob.is_empty()) {
    return nullptr;
  }

  const size_t add_bytes = size_t(view.clusters.size()) * sizeof(bke::vg::VGClusterHeader) +
                           size_t(view.pages_blob.size()) * sizeof(uint32_t);
  if (used_bytes() + add_bytes > budget_bytes_) {
    /* Only schedule next-frame eviction if stale entries exist to reclaim; avoids wiping 100%
     * of active meshes every single frame when a single scene exceeds the nominal pool budget. */
    for (const auto &kv : entries_) {
      if (kv.second.last_used_frame + 1 < frame_counter_) {
        needs_evict_next_frame_ = true;
        break;
      }
    }
    return nullptr;
  }

  VGPoolEntry entry;
  entry.content_hash = hash;
  entry.cluster_base = total_clusters();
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

  gpu_dirty_ = true;
  auto [ins_it, _] = entries_.emplace(hash, entry);
  return &ins_it->second;
}

void VGPagedPool::drain_async_completed()
{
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
    failed_hashes_.insert(h);
  }
  for (const auto &v : done) {
    if (!v) {
      continue;
    }
    const uint64_t h = v->header.content_hash;
    in_flight_hashes_.erase(h);
    if (ingest_view(h, *v) != nullptr) {
      just_uploaded_auto_ = true;
    }
  }
}

void VGPagedPool::begin_frame(size_t budget_bytes)
{
  frame_counter_++;
  budget_bytes_ = std::max<size_t>(budget_bytes, 64ull * 1024ull * 1024ull);

  if (needs_evict_next_frame_) {
    /* Compact only stale entries not used on the previous frame (true LRU compaction). */
    Vector<uint32_t> new_clusters;
    Vector<uint32_t> new_data;
    std::map<uint64_t, VGPoolEntry> new_entries;
    for (const auto &kv : entries_) {
      const VGPoolEntry &old_e = kv.second;
      if (old_e.last_used_frame + 1 < frame_counter_) {
        continue;
      }
      VGPoolEntry e = old_e;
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
      new_entries.emplace(kv.first, e);
    }
    if (new_entries.size() < entries_.size()) {
      entries_ = std::move(new_entries);
      cpu_cluster_words_ = std::move(new_clusters);
      cpu_data_words_ = std::move(new_data);
      gpu_dirty_ = true;
    }
    needs_evict_next_frame_ = false;
  }

  drain_async_completed();
}

const VGPoolEntry *VGPagedPool::ensure_mesh(const Main *bmain, const Mesh *mesh)
{
  if (!BKE_mesh_vg_is_enabled(mesh)) {
    return nullptr;
  }
  const uint64_t hash = mesh->vg_content_hash;
  auto it = entries_.find(hash);
  if (it != entries_.end()) {
    it->second.last_used_frame = frame_counter_;
    return &it->second;
  }

  std::shared_ptr<bke::vg::VGFileView> view = BKE_mesh_vg_load_view(bmain, mesh);
  if (!view) {
    return nullptr;
  }
  return ingest_view(hash, *view);
}

const VGPoolEntry *VGPagedPool::ensure_auto_mesh(const Mesh *mesh, bool synchronous)
{
  if (mesh == nullptr) {
    return nullptr;
  }
  const uint64_t hash = BKE_mesh_vg_compute_runtime_hash(mesh);
  if (hash == 0) {
    return nullptr;
  }

  auto it = entries_.find(hash);
  if (it != entries_.end()) {
    it->second.last_used_frame = frame_counter_;
    return &it->second;
  }
  if (failed_hashes_.count(hash) != 0) {
    return nullptr;
  }

  if (synchronous) {
    bke::vg::VGRawMeshSnapshot snap;
    if (!BKE_mesh_vg_extract_snapshot(mesh, hash, snap)) {
      failed_hashes_.insert(hash);
      return nullptr;
    }
    std::shared_ptr<bke::vg::VGFileView> view = BKE_mesh_vg_build_runtime_from_snapshot(snap);
    if (!view) {
      failed_hashes_.insert(hash);
      return nullptr;
    }
    return ingest_view(hash, *view);
  }

  /* Viewport interactive mode: build on background worker thread without hitching UI. */
  if (in_flight_hashes_.count(hash) != 0) {
    return nullptr;
  }
  if (in_flight_hashes_.size() >= VG_MAX_PENDING_AUTO_JOBS) {
    return nullptr;
  }

  bke::vg::VGRawMeshSnapshot snap;
  if (!BKE_mesh_vg_extract_snapshot(mesh, hash, snap)) {
    failed_hashes_.insert(hash);
    return nullptr;
  }

  in_flight_hashes_.insert(hash);
  {
    std::lock_guard<std::mutex> lock(async_state_->mutex);
    async_state_->pending.push_back(std::move(snap));
    if (async_state_->active_workers < VG_MAX_ASYNC_WORKERS) {
      async_state_->active_workers++;
      std::thread(vg_async_worker_loop, async_state_).detach();
    }
  }
  return nullptr;
}

int VGPagedPool::pending_auto_builds() const
{
  if (!async_state_) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(async_state_->mutex);
  return int(async_state_->pending.size()) + async_state_->active_workers +
         int(async_state_->completed.size());
}

void VGPagedPool::flush_uploads()
{
  const size_t cbytes = std::max<size_t>(16u, cpu_cluster_words_.size() * sizeof(uint32_t));
  const size_t dbytes = std::max<size_t>(16u, cpu_data_words_.size() * sizeof(uint32_t));

  if (clusters_ssbo_ == nullptr || clusters_gpu_bytes_ < cbytes) {
    if (clusters_ssbo_) {
      GPU_storagebuf_free(clusters_ssbo_);
    }
    clusters_gpu_bytes_ = std::max(cbytes, clusters_gpu_bytes_ * 2);
    clusters_ssbo_ = GPU_storagebuf_create_ex(
        clusters_gpu_bytes_, nullptr, GPU_USAGE_DYNAMIC, "VG_Clusters");
    gpu_dirty_ = true;
  }
  if (data_ssbo_ == nullptr || data_gpu_bytes_ < dbytes) {
    if (data_ssbo_) {
      GPU_storagebuf_free(data_ssbo_);
    }
    data_gpu_bytes_ = std::max(dbytes, data_gpu_bytes_ * 2);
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
