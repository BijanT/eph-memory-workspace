#pragma once

#include <array>
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "libephmem.h"
#include "rocksdb/cache.h"
#include "rocksdb/convenience.h"
#include "rocksdb/secondary_cache.h"
#include "rocksdb/slice.h"
#include "rocksdb/status.h"

namespace ROCKSDB_NAMESPACE {

struct EphMemHandleDeleter {
  void operator()(libephmem_handle* handle) const {
    if (handle != nullptr) {
      libephmem_free(handle);
    }
  }
};
using EphMemHandlePtr = std::unique_ptr<libephmem_handle, EphMemHandleDeleter>;

// One, relatively large ephemeral memory allocation that is chunked
// into slabs for individual cache entries.
struct EphMemSegment {
  EphMemHandlePtr handle;
  size_t slab_size;                    // The size of each slab in this segment
  std::deque<size_t> free_slabs;       // Indices of free slabs in this segment
  std::vector<std::string> slab_keys;  // The keys of the entries in each slab
  std::mutex mutex;                    // Protects free_slabs and slab_keys
  std::atomic<bool> revoked;
  EphMemSegment(EphMemHandlePtr _handle, size_t _slab_size)
      : handle(std::move(_handle)), slab_size(_slab_size), revoked(false) {
    size_t slab_count = libephmem_size(handle.get()) / slab_size;
    slab_keys.resize(slab_count);
    for (size_t i = 0; i < slab_count; i++) {
      free_slabs.push_back(i);
    }
  }
};

// A cache entry to be saved in the EphMemSecondaryCache
struct EphMemCacheEntry {
  std::shared_ptr<EphMemSegment> segment;
  size_t slab_offset;       // The byte-offset of the slab in the segment
  size_t size;              // The size of the data in this slab
  std::atomic<bool> ready;  // Whether data has been copied to the slab.

  explicit EphMemCacheEntry(size_t _size)
      : segment(nullptr), slab_offset(0), size(_size), ready(false) {}

  Status AssignSegment(std::shared_ptr<EphMemSegment> seg, size_t index) {
    if (seg->slab_size < size) {
      return Status::InvalidArgument(
          "Segment slab size is smaller than entry size");
    }
    segment = seg;
    slab_offset = index * segment->slab_size;
    return Status::OK();
  }

  Status Ready() {
    if (segment == nullptr) {
      return Status::InvalidArgument("Segment is not assigned");
    }
    ready.store(true, std::memory_order_seq_cst);
    return Status::OK();
  }
};

class EphMemSecondaryCacheResultHandle : public SecondaryCacheResultHandle {
 public:
  EphMemSecondaryCacheResultHandle(Cache::ObjectPtr value, size_t size)
      : value_(value), size_(size) {}
  ~EphMemSecondaryCacheResultHandle() override = default;

  EphMemSecondaryCacheResultHandle(const EphMemSecondaryCacheResultHandle&) =
      delete;
  EphMemSecondaryCacheResultHandle& operator=(
      const EphMemSecondaryCacheResultHandle&) = delete;
  EphMemSecondaryCacheResultHandle(EphMemSecondaryCacheResultHandle&&) = delete;
  EphMemSecondaryCacheResultHandle& operator=(
      EphMemSecondaryCacheResultHandle&&) = delete;

  bool IsReady() override { return true; }

  void Wait() override {}

  Cache::ObjectPtr Value() override { return value_; }

  size_t Size() override { return size_; }

 private:
  Cache::ObjectPtr value_;
  size_t size_;
};

struct EphMemSecondaryCacheOptions {
  static const char* kName() { return "EphMemSecondaryCacheOptions"; }
  size_t requested_capacity = 0;
  int num_shard_bits = -1;
  // Size of the dummy lru relative to the total capacity of the secondary
  // cache.
  double dummy_ratio = 1.0;
};

// EphMemSecondaryCache is an implementation of rocksdb::SecondaryCache.
// The semantics will be similar to CompressedSecondaryCache, except for the
// fact that the data is not compressed, and data that is put in the
// EphMemSecondaryCache may be revoked at any time, and the data will be lost.
//
// Like with CompressedSecondaryCache, when a block is found from
// EphMemSecondaryCache::Lookup, it is removed from the cache if advise_erase is
// true (leaving a dummy entry in its place), and is kept in the cache
// otherwise.
//
// Similarly, when a block is inserted via EphMemSecondaryCache::Insert, it
// will check if a dummy entry already exists, and if so, the real entry will
// be added to the cache. Otherwise, a dummy entry will be inserted
// into the secondary cache. This prevents the secondary cache from being filled
// with infrequently accessed data.
class EphMemSecondaryCache : public SecondaryCache {
 public:
  static const char* kClassName() { return "EphMemSecondaryCache"; }
  const char* Name() const override { return kClassName(); }

  EphMemSecondaryCache();
  ~EphMemSecondaryCache() override;

  void EphMemGrantedCallback(size_t size);

  Status PrepareOptions(const ConfigOptions& co) override;

  Status Insert(const Slice& key, Cache::ObjectPtr value,
                const Cache::CacheItemHelper* helper,
                bool force_insert) override;

  Status InsertSaved(const Slice& key, const Slice& saved, CompressionType type,
                     CacheTier source) override;

  std::unique_ptr<SecondaryCacheResultHandle> Lookup(
      const Slice& key, const Cache::CacheItemHelper* helper,
      Cache::CreateContext* create_context, bool /*wait*/, bool advise_erase,
      Statistics* stats, bool& kept_in_sec_cache) override;

  bool SupportForceErase() const override { return true; }

  void Erase(const Slice& key) override;

  void WaitAll(std::vector<SecondaryCacheResultHandle*> /*handles*/) override {}

  Status SetCapacity(size_t capacity) override;

  Status GetCapacity(size_t& capacity) override;

  Status Deflate(size_t decrease) override;

  Status Inflate(size_t increase) override;

  std::string GetPrintableOptions() const override;

 private:
  bool MaybeInsertDummy(const Slice& key, size_t slab_size);
  // If an unassigned handle is available and the bin for slab_size either has
  // no live segment or has evicted entries since it last grew, turns the
  // handle into a new segment for the bin and raises the bin cache's capacity
  // by the new slabs.
  void MaybeGrowBin(size_t slab_size);
  // Removes a revoked segment from the list of available segments and queues
  // it to be cleaned up by the ReclaimThread.
  void RemoveRevokedSegment(std::shared_ptr<EphMemSegment> segment);
  // The thread that reclaims revoked segments.
  void ReclaimThread();
  // Erases entries associated with the segment and lowers the bin cache and
  // dummy_lru_ capacities accordingly.
  void ReclaimSegment(const std::shared_ptr<EphMemSegment>& segment);
  // Allocates a slab for entry, copies value into it, and marks the entry
  // ready. Sets *filled to true if the entry is ready to be published.
  // Otherwise, the returned Status is the result of Insert(). Sets *revoked
  // to true if libephmem_attempt reported that the segment was revoked.
  Status FillEntry(EphMemCacheEntry* entry, size_t slab_size, const Slice& key,
                   Cache::ObjectPtr value, const Cache::CacheItemHelper* helper,
                   bool* filled, bool* revoked);
  // Assigns a free slab from an existing segment of the bin to entry.
  // Returns false if the bin has no free slabs.
  bool AllocateSlab(EphMemCacheEntry* entry, size_t slab_size,
                    const Slice& key);

  static constexpr size_t kEphFileSize = 16 * 1024 * 1024;  // 16MB
  // Slab sizes for EphMemSegment structs. We should probably do some
  // profiling to determine the best bins, but for now, just use what
  // Claude recommends.
  static constexpr std::array kBinSizes{
      512,  1024, 2048, 3072, 3584,  3840,  4096,  4352,  4864,
      5120, 6144, 7168, 8192, 12288, 16384, 24576, 32768, 49152};
  // Available libephmem_handles that have not been assigned a slab size yet.
  std::deque<EphMemHandlePtr> available_handles_;
  // Size of available_handles_, readable without holding mutex_.
  std::atomic<size_t> num_available_handles_{0};
  // Number of capacity evictions per bin since the bin last grew. Nonzero
  // means the bin is under pressure. Populated in PrepareOptions and never
  // resized afterwards, so element addresses are stable.
  std::map<size_t, std::atomic<uint64_t>> bin_evictions_;
  // Map from slab size to EphMemSegment structs that have been created.
  std::map<size_t, std::vector<std::shared_ptr<EphMemSegment>>> segments_;
  // Per-bin mutexes. Each protects segments_[slab_size] and read-modify-write
  // updates of that bin cache's capacity. Populated in PrepareOptions and
  // never resized afterwards.
  std::map<size_t, std::mutex> bin_mutexes_;
  // Protects available_handles_ and read-modify-write updates of dummy_lru_'s
  // capacity.
  // Lock order: a bin mutex may be held while taking mutex_ or an
  // EphMemSegment::mutex (including indirectly, via del_cb when SetCapacity
  // evicts entries). Never take a bin mutex while holding mutex_. del_cb and
  // the bin eviction callback must not take a bin mutex or mutex_.
  std::mutex mutex_;
  Cache::CacheItemHelper dummy_helper_;
  Cache::CacheItemHelper global_cache_helper_;
  Cache::CacheItemHelper local_cache_helper_;
  // Global LRU to keep track of dummy entries. Used to ensure things we
  // actually add to the cache are worth it
  std::shared_ptr<Cache> dummy_lru_;
  // Global cache, that maps keys to slab size. This is used to find which
  // bin local LRU cache to search. It is sized to never evict, since eviction
  // will be handled when an entry is removed from the local LRU caches. We
  // choose this over a simple hash map since this data structure has sharding
  // and thread safety built in.
  std::shared_ptr<Cache> global_cache_;
  // Map from slab size to the bin local LRU cache
  std::map<size_t, std::shared_ptr<Cache>> bin_lru_caches_;

  // Fields used to clean up revoked segments
  std::mutex reclaim_mutex_;
  std::condition_variable reclaim_cv_;
  std::deque<std::shared_ptr<EphMemSegment>> revoked_segments_;
  bool reclaim_stop_ = false;
  std::thread reclaim_thread_;

  EphMemSecondaryCacheOptions opts_;
};

}  // namespace ROCKSDB_NAMESPACE
