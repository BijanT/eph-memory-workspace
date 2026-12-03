#include "eph_mem_secondary_cache.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "rocksdb/utilities/object_registry.h"
#include "rocksdb/utilities/options_type.h"

namespace ROCKSDB_NAMESPACE {

namespace {

std::unordered_map<std::string, OptionTypeInfo>
    eph_mem_secondary_cache_type_info = {
        {"requested_capacity",
         {offsetof(struct EphMemSecondaryCacheOptions, requested_capacity),
          OptionType::kSizeT, OptionVerificationType::kNormal,
          OptionTypeFlags::kNone}},
        {"num_shard_bits",
         {offsetof(struct EphMemSecondaryCacheOptions, num_shard_bits),
          OptionType::kInt, OptionVerificationType::kNormal,
          OptionTypeFlags::kNone}},
        {"dummy_ratio",
         {offsetof(struct EphMemSecondaryCacheOptions, dummy_ratio),
          OptionType::kDouble, OptionVerificationType::kNormal,
          OptionTypeFlags::kNone}},
};

void libephmem_callback(void* arg, size_t size) {
  auto* cache = static_cast<EphMemSecondaryCache*>(arg);
  cache->EphMemGrantedCallback(size);
}

}  // namespace

EphMemSecondaryCache::EphMemSecondaryCache() {
  RegisterOptions(&opts_, &eph_mem_secondary_cache_type_info);
}

EphMemSecondaryCache::~EphMemSecondaryCache() {
  {
    std::lock_guard<std::mutex> lock(reclaim_mutex_);
    reclaim_stop_ = true;
  }
  reclaim_cv_.notify_one();
  if (reclaim_thread_.joinable()) {
    reclaim_thread_.join();
  }
  // libephmem threads may outlive the cache, so unregister the callback to
  // avoid use-after-free errors.
  libephmem_release(0);
  libephmem_register_callback(nullptr, nullptr);
}

void EphMemSecondaryCache::EphMemGrantedCallback(size_t size) {
  size_t count = size / kEphFileSize;
  if (count == 0) {
    return;
  }
  std::vector<libephmem_handle*> handles(count);
  ssize_t n = libephmem_alloc_multi(kEphFileSize, count, handles.data());
  if (n <= 0) {
    return;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  for (ssize_t i = 0; i < n; ++i) {
    available_handles_.emplace_back(handles[i]);
  }
  num_available_handles_.fetch_add(static_cast<size_t>(n),
                                   std::memory_order_relaxed);

  // Add the total ephemeral memory capacity to the dummy_lru_.
  // This will overestimate the amount of memory available to store objects
  // since it does not account for the external fragmentation due to splitting
  // the ephemeral memory into slabs. But, since the dummy_lru_ isn't actually
  // storing objects, but is a hint for if a object is worth keeping, this is
  // probably fine.
  size_t added_capacity =
      static_cast<size_t>(n * kEphFileSize * opts_.dummy_ratio);
  dummy_lru_->SetCapacity(dummy_lru_->GetCapacity() + added_capacity);
}

Status EphMemSecondaryCache::PrepareOptions(const ConfigOptions& co) {
  // Protect against repeated calls to PrepareOptions
  if (global_cache_ != nullptr) {
    return Status::OK();
  }

  int shard_bits = opts_.num_shard_bits;
  if (shard_bits < 0) {
    shard_bits = 4;  // Default to 16 shards
  }

  if (opts_.dummy_ratio <= 0.0 || opts_.dummy_ratio > 1.0) {
    return Status::InvalidArgument(
        "EphMemSecondaryCacheOptions::dummy_ratio must be between 0.0 and 1.0");
  }

  // LRUCacheOptions::MakeSharedCache() returns nullptr for 20 or more.
  if (shard_bits >= 20) {
    return Status::InvalidArgument(
        "EphMemSecondaryCacheOptions::num_shard_bits must be less than 20");
  }

  // Build the cache helpers
  dummy_helper_ = Cache::CacheItemHelper{
      CacheEntryRole::kMisc,
      // The dummy helper just stores a nullptr, so there is nothing to delete.
      nullptr,
  };
  global_cache_helper_ = Cache::CacheItemHelper{
      CacheEntryRole::kMisc,
      // The global cache just stores the slab size cast into a pointer,
      // so there is nothing to delete.
      nullptr,
  };
  local_cache_helper_ = Cache::CacheItemHelper{
      CacheEntryRole::kMisc,
      [](Cache::ObjectPtr obj, MemoryAllocator* /*allocator*/) {
        // Return the slab to the free list of the segment.
        EphMemCacheEntry* entry = static_cast<EphMemCacheEntry*>(obj);
        if (entry->segment == nullptr) {
          delete entry;
          return;
        }
        {
          std::lock_guard<std::mutex> lock(entry->segment->mutex);
          size_t slab_index = entry->slab_offset / entry->segment->slab_size;
          entry->segment->free_slabs.push_back(slab_index);
          entry->segment->slab_keys[slab_index].clear();
        }
        delete entry;
      },
  };

  // Cache options for the bin local caches
  LRUCacheOptions cache_opts;
  cache_opts.capacity = 0;  // Will grow as segments are created
  cache_opts.num_shard_bits = shard_bits;
  // We can't fudge the eph memory capacity
  cache_opts.strict_capacity_limit = true;
  cache_opts.high_pri_pool_ratio = 0.0;  // Plain LRU
  cache_opts.low_pri_pool_ratio = 0.0;
  cache_opts.metadata_charge_policy = kDontChargeCacheMetadata;

  for (size_t slab_size : kBinSizes) {
    std::shared_ptr<Cache> bin_cache = cache_opts.MakeSharedCache();
    if (bin_cache == nullptr) {
      return Status::InvalidArgument("Failed to create a bin LRU cache");
    }
    segments_[slab_size] = std::vector<std::shared_ptr<EphMemSegment>>();
    bin_mutexes_[slab_size];  // Default-constructs the bin's mutex
    bin_lru_caches_[slab_size] = bin_cache;
    // Capture a pointer to the counter, since std::map::operator[] is not
    // safe to call concurrently.
    std::atomic<uint64_t>* evictions = &bin_evictions_[slab_size];
    bin_cache->SetEvictionCallback([this, evictions](const Slice& key,
                                                     Cache::Handle* /*h*/,
                                                     bool /*was_hit*/) {
      // Remove the entry from the global cache
      this->global_cache_->Erase(key);
      // Record the pressure so MaybeGrowBin() gives this bin more memory.
      evictions->fetch_add(1, std::memory_order_relaxed);
      return false;  // Not taking ownership.
    });
  }

  // The global cache and dummy LRU do not actually use ephemeral memory, so it
  // does not need to be strict.
  cache_opts.strict_capacity_limit = false;
  dummy_lru_ = cache_opts.MakeSharedCache();
  if (dummy_lru_ == nullptr) {
    return Status::InvalidArgument("Failed to create the dummy LRU cache");
  }

  // The global cache is not actually a cache, but a map from key to slab size.
  // We don't want it to evict anything, so give it a huge capacity.
  // Eviction will be handled when an entry is removed from a local cache.
  cache_opts.capacity = SIZE_MAX / 2;  // Div by 2 to avoid internal overflows.
  global_cache_ = cache_opts.MakeSharedCache();
  if (global_cache_ == nullptr) {
    return Status::InvalidArgument("Failed to create the global cache");
  }

  // Request ephemeral memory
  libephmem_register_callback(libephmem_callback, this);
  // There's nothing we can do on error, so we ignore the return value.
  libephmem_request(opts_.requested_capacity);

  // Start the thread for reclaiming revoked segments.
  reclaim_thread_ = std::thread(&EphMemSecondaryCache::ReclaimThread, this);

  return SecondaryCache::PrepareOptions(co);
}

bool EphMemSecondaryCache::MaybeInsertDummy(const Slice& key,
                                            size_t slab_size) {
  Cache::Handle* lru_handle = dummy_lru_->Lookup(key);
  if (lru_handle == nullptr) {
    dummy_lru_->Insert(key, /*obj=*/nullptr, &dummy_helper_, slab_size)
        .PermitUncheckedError();
    return true;
  }
  // The key is about to be admitted, so its dummy is no longer needed. Erase
  // it so dummy_lru_ only holds candidates that have not been admitted yet.
  dummy_lru_->Release(lru_handle, /*erase_if_last_ref=*/true);
  return false;
}

void EphMemSecondaryCache::MaybeGrowBin(size_t slab_size) {
  // Fast path without mutex_: nothing to grow with. Once all granted memory
  // is assigned to bins, this is the common case.
  if (num_available_handles_.load(std::memory_order_relaxed) == 0) {
    return;
  }
  std::atomic<uint64_t>& evictions = bin_evictions_.at(slab_size);

  std::lock_guard<std::mutex> bin_lock(bin_mutexes_.at(slab_size));
  auto& segments = segments_.at(slab_size);
  bool has_live_segment = false;
  for (const auto& segment : segments) {
    if (!segment->revoked.load(std::memory_order_acquire)) {
      has_live_segment = true;
      break;
    }
  }
  // Grow based on eviction pressure rather than on the free lists. Capacity
  // is split evenly across shards, so a bin can keep evicting even though
  // some of its slabs are free (rounding, or one shard filling up first).
  if (has_live_segment && evictions.load(std::memory_order_relaxed) == 0) {
    return;
  }

  EphMemHandlePtr handle;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (available_handles_.empty()) {
      return;  // Nothing to grow with, so the insert will have to evict
    }
    handle = std::move(available_handles_.back());
    available_handles_.pop_back();
    num_available_handles_.fetch_sub(1, std::memory_order_relaxed);
  }

  // Building the segment's free list is done outside mutex_, so it only
  // blocks this bin.
  std::shared_ptr<EphMemSegment> new_segment =
      std::make_shared<EphMemSegment>(std::move(handle), slab_size);
  evictions.store(0, std::memory_order_relaxed);
  const size_t num_slabs = new_segment->free_slabs.size();
  segments.push_back(new_segment);

  // Raise the capacity only after the new slabs are available, so an insert
  // admitted by the higher capacity can find a free slab.
  auto& bin_cache = bin_lru_caches_.at(slab_size);
  size_t added_capacity = num_slabs * slab_size;
  bin_cache->SetCapacity(bin_cache->GetCapacity() + added_capacity);
}

void EphMemSecondaryCache::RemoveRevokedSegment(
    std::shared_ptr<EphMemSegment> segment) {
  // Make sure only one thread is responsible for removing this segment
  bool expected = false;
  if (!segment->revoked.compare_exchange_strong(expected, true,
                                                std::memory_order_seq_cst)) {
    return;  // Another thread already revoked this segment
  }

  // Remove the segment from the segments_ list. This is safe because the
  // segment is stored in a shared_ptr, so the references to it in
  // EphMemCacheEntry objects will be kept alive.
  std::mutex& bin_mutex = bin_mutexes_.at(segment->slab_size);
  {
    std::lock_guard<std::mutex> bin_lock(bin_mutex);
    auto& segments = segments_.at(segment->slab_size);
    auto it = std::find(segments.begin(), segments.end(), segment);
    if (it != segments.end()) {
      segments.erase(it);
    }
  }

  // Hand the segment to the reclaim thread.
  {
    std::lock_guard<std::mutex> lock(reclaim_mutex_);
    revoked_segments_.push_back(std::move(segment));
  }
  reclaim_cv_.notify_one();
}

bool EphMemSecondaryCache::AllocateSlab(EphMemCacheEntry* entry,
                                        size_t slab_size, const Slice& key) {
  std::string key_str = key.ToString();
  std::lock_guard<std::mutex> bin_lock(bin_mutexes_.at(slab_size));
  auto& segments = segments_.at(slab_size);
  for (auto& segment : segments) {
    std::lock_guard<std::mutex> seg_lock(segment->mutex);
    if (segment->revoked.load(std::memory_order_acquire)) {
      continue;  // Don't allocate from a revoked segment
    }
    if (!segment->free_slabs.empty()) {
      size_t slab_index = segment->free_slabs.back();
      segment->free_slabs.pop_back();
      Status s = entry->AssignSegment(segment, slab_index);
      if (!s.ok()) {
        // This should never happen because we checked the slab size before
        // allocating the entry.
        segment->free_slabs.push_back(slab_index);
        return false;
      }
      segment->slab_keys[slab_index] = std::move(key_str);
      return true;
    }
  }
  // No free slabs. New segments are only added by MaybeGrowBin(), before the
  // entry is inserted into the bin cache.
  return false;
}

Status EphMemSecondaryCache::FillEntry(EphMemCacheEntry* entry,
                                       size_t slab_size, const Slice& key,
                                       Cache::ObjectPtr value,
                                       const Cache::CacheItemHelper* helper,
                                       bool* filled, bool* revoked) {
  *filled = false;
  *revoked = false;

  // Now, try to allocate a slab of ephemeral memory for the entry.
  if (!AllocateSlab(entry, slab_size, key)) {
    return Status::OK();
  }

  // Copy the data into the entry
  if (entry->slab_offset + entry->size >
      libephmem_size(entry->segment->handle.get())) {
    return Status::InvalidArgument(
        "EphMem slab offset + size exceeds segment size");
  }
  Status s;
  int ret = libephmem_attempt(
      entry->segment->handle.get(),
      [helper, value, entry, &s](void* ptr, size_t /*size*/) mutable {
        char* data_ptr = static_cast<char*>(ptr) + entry->slab_offset;
        s = helper->saveto_cb(value, 0, entry->size, data_ptr);
      });
  if (ret < 0) {
    return Status::IOError("Invalid parameters to libephmem_attempt");
  }
  if (ret > 0) {
    *revoked = true;
    return Status::OK();
  }
  if (!s.ok()) {
    return s;
  }

  // With the data copied, mark the entry as ready and add the entry to
  // the global cache.
  s = entry->Ready();
  if (!s.ok()) {
    return s;
  }

  // Was this segment revoked before we marked the entry as ready?
  if (entry->segment->revoked.load(std::memory_order_seq_cst)) {
    return Status::OK();
  }

  *filled = true;
  return Status::OK();
}

Status EphMemSecondaryCache::Insert(const Slice& key, Cache::ObjectPtr value,
                                    const Cache::CacheItemHelper* helper,
                                    bool force_insert) {
  if (value == nullptr || helper == nullptr) {
    return Status::InvalidArgument("value and helper must not be null");
  }

  const size_t data_size = helper->size_cb(value);
  size_t slab_size = 0;
  for (size_t size : kBinSizes) {
    if (data_size <= size) {
      slab_size = size;
      break;
    }
  }
  if (slab_size == 0) {
    return Status::OK();
  }

  if (!force_insert && MaybeInsertDummy(key, slab_size)) {
    return Status::OK();
  }

  // Use unassigned ephemeral memory for this bin before resorting to evicting
  // entries. This also raises the bin cache's capacity so the insert below
  // can succeed.
  MaybeGrowBin(slab_size);

  // This entry is not yet assigned to a segment. First, we have to make
  // room in the LRU list.
  EphMemCacheEntry* entry = new EphMemCacheEntry(data_size);

  // Add the unfinished entry to the local LRU cache to force an eviction if
  // necessary to make room for the new entry.
  auto& bin_cache = bin_lru_caches_.at(slab_size);
  Cache::Handle* h = nullptr;
  Status s = bin_cache->Insert(key, entry, &local_cache_helper_,
                               /*charge=*/slab_size, &h);
  if (!s.ok()) {
    // We have to manually delete entry here since the LRU cache did not take
    // ownership of it. After this point, the entry will be owned by the LRU
    // cache.
    delete entry;
    return s.IsMemoryLimit() ? Status::OK() : s;
  }

  bool filled = false;
  bool revoked = false;
  s = FillEntry(entry, slab_size, key, value, helper, &filled, &revoked);
  if (filled) {
    // Encode the slab size in the pointer value, since that is the type the
    // cache will accept.
    Cache::ObjectPtr slab_size_ptr =
        reinterpret_cast<Cache::ObjectPtr>(static_cast<uintptr_t>(slab_size));
    Cache::Handle* global_handle = nullptr;
    s = global_cache_->Insert(key, slab_size_ptr, &global_cache_helper_,
                              /*charge=*/slab_size, &global_handle);
    // If the entry was removed from the local cache, we have to remove it
    // from the global cache as well.
    bool evicted = bin_cache->Release(h, /*erase_if_last_ref=*/false);
    if (global_handle != nullptr) {
      global_cache_->Release(global_handle, /*erase_if_last_ref=*/evicted);
    }
    return s;
  }

  // If this insert is overwriting an existing entry, that entry will still
  // exist in the global cache, so we should also remove it.
  global_cache_->Erase(key);
  // Remove the entry from the local LRU cache if it was not successfully
  // inserted into the ephemeral memory.
  // Save a local version of segment, since Release will drop the reference.
  std::shared_ptr<EphMemSegment> segment = entry->segment;
  bin_cache->Release(h, /*erase_if_last_ref=*/true);
  if (revoked) {
    // Must be called after bin_cache->Release()
    RemoveRevokedSegment(segment);
  }
  return s;
}

Status EphMemSecondaryCache::InsertSaved(const Slice& /*key*/,
                                         const Slice& /*saved*/,
                                         CompressionType /*type*/,
                                         CacheTier /*source*/) {
  // Don't support this for now
  return Status::OK();
}

std::unique_ptr<SecondaryCacheResultHandle> EphMemSecondaryCache::Lookup(
    const Slice& key, const Cache::CacheItemHelper* helper,
    Cache::CreateContext* create_context, bool /*wait*/, bool advise_erase,
    Statistics* /*stats*/, bool& kept_in_sec_cache) {
  assert(helper);
  kept_in_sec_cache = false;

  Cache::Handle* global_handle = global_cache_->Lookup(key);
  if (global_handle == nullptr) {
    // Cache miss. Check if there's a dummy hit, to refresh it in the dummy LRU.
    Cache::Handle* dummy_handle = dummy_lru_->Lookup(key);
    if (dummy_handle != nullptr) {
      dummy_lru_->Release(dummy_handle, /*erase_if_last_ref=*/false);
    }
    return nullptr;
  }
  size_t slab_size = static_cast<size_t>(
      reinterpret_cast<uintptr_t>(global_cache_->Value(global_handle)));

  // Is the entry in the bin cache?
  auto& bin_cache = bin_lru_caches_.at(slab_size);
  Cache::Handle* bin_handle = bin_cache->Lookup(key);
  if (bin_handle == nullptr) {
    // The entry was evicted from the bin cache, so remove it from the global
    // cache as well.
    global_cache_->Release(global_handle, /*erase_if_last_ref=*/true);
    return nullptr;
  }
  EphMemCacheEntry* entry =
      static_cast<EphMemCacheEntry*>(bin_cache->Value(bin_handle));
  if (!entry->ready.load(std::memory_order_seq_cst)) {
    // If the entry is still being filled, the Insert thread will have a
    // handle for it, so this will not remove it. If the Insert failed,
    // we will want to make sure the entry is removed.
    bool gone = bin_cache->Release(bin_handle, /*erase_if_last_ref=*/true);
    global_cache_->Release(global_handle, /*erase_if_last_ref=*/gone);
    return nullptr;
  }

  // Copy data from ephemeral memory to a local buffer. We can't just call
  // helper->create_cb() in the attempt context since it allocates data, which
  // we may not be able to free in the case of a revoke.
  // TODO: Maybe having thread local buffer instead of allocating would be
  // faster
  std::unique_ptr<char[]> buffer(new char[entry->size]);
  int ret = libephmem_get(entry->segment->handle.get(), buffer.get(),
                          entry->slab_offset, entry->size);
  if (ret != 0) {
    assert(ret != -1);
    std::shared_ptr<EphMemSegment> segment = entry->segment;
    bool gone = bin_cache->Release(bin_handle, /*erase_if_last_ref=*/true);
    global_cache_->Release(global_handle, /*erase_if_last_ref=*/gone);
    if (ret == 1) {
      // The segment was revoked
      RemoveRevokedSegment(segment);
    }
    return nullptr;
  }

  Slice data(buffer.get(), entry->size);
  Cache::ObjectPtr result_value = nullptr;
  size_t result_charge = 0;
  Status s =
      helper->create_cb(data, /*type=*/kNoCompression, CacheTier::kVolatileTier,
                        create_context, nullptr, &result_value, &result_charge);
  if (!s.ok()) {
    bool gone = bin_cache->Release(bin_handle, /*erase_if_last_ref=*/true);
    global_cache_->Release(global_handle, /*erase_if_last_ref=*/gone);
    return nullptr;
  }

  if (advise_erase) {
    // The primary cache is going to keep this entry, so we can remove it from
    // the secondary cache.
    bool gone = bin_cache->Release(bin_handle, /*erase_if_last_ref=*/true);
    global_cache_->Release(global_handle, /*erase_if_last_ref=*/gone);

    // But add it to the dummy LRU so it can be readded in the future if needed
    if (gone) {
      dummy_lru_->Insert(key, /*obj=*/nullptr, &dummy_helper_, slab_size)
          .PermitUncheckedError();
    }
  } else {
    if (bin_cache->Release(bin_handle, /*erase_if_last_ref=*/false)) {
      global_cache_->Release(global_handle, /*erase_if_last_ref=*/true);
    } else {
      kept_in_sec_cache = true;
      global_cache_->Release(global_handle, /*erase_if_last_ref=*/false);
    }
  }

  return std::make_unique<EphMemSecondaryCacheResultHandle>(result_value,
                                                            result_charge);
}

void EphMemSecondaryCache::ReclaimSegment(
    const std::shared_ptr<EphMemSegment>& segment) {
  // Remove all keys from the segment. Copy them out of the segment
  // so we can erase them outside of the mutex
  std::vector<std::string> keys;
  {
    std::lock_guard<std::mutex> seg_lock(segment->mutex);
    for (std::string& key : segment->slab_keys) {
      if (!key.empty()) {
        keys.push_back(std::move(key));
        key.clear();
      }
    }
  }
  auto& bin_cache = bin_lru_caches_.at(segment->slab_size);
  for (const auto& key : keys) {
    bin_cache->Erase(key);
    // The eviction callback does not trigger on erase, so remove the entry
    // from the global cache manually.
    global_cache_->Erase(key);
  }

  // Reduce the capacity of the bin cache and dummy lru by the number of
  // slabs in the revoked segment.
  size_t removed_handle_size = libephmem_size(segment->handle.get());
  // Round down to nearest slab size
  size_t removed_capacity =
      removed_handle_size - removed_handle_size % segment->slab_size;
  {
    auto& bin_mutex = bin_mutexes_.at(segment->slab_size);
    std::lock_guard<std::mutex> bin_lock(bin_mutex);
    bin_cache->SetCapacity(bin_cache->GetCapacity() - removed_capacity);
  }
  size_t removed_dummy_capacity =
      static_cast<size_t>(removed_handle_size * opts_.dummy_ratio);
  std::lock_guard<std::mutex> lock(mutex_);
  dummy_lru_->SetCapacity(dummy_lru_->GetCapacity() - removed_dummy_capacity);
}

void EphMemSecondaryCache::ReclaimThread() {
  std::unique_lock<std::mutex> lock(reclaim_mutex_);
  while (true) {
    reclaim_cv_.wait(
        lock, [this] { return reclaim_stop_ || !revoked_segments_.empty(); });
    if (reclaim_stop_) {
      // Segments may still be queued, but this object is being destroyed, so
      // they'll be cleaned up anyway.
      break;
    }

    std::shared_ptr<EphMemSegment> segment =
        std::move(revoked_segments_.front());
    revoked_segments_.pop_front();

    // Actually reclaiming the segment takes some time, so don't hold the lock
    lock.unlock();
    ReclaimSegment(segment);
    // If this is the last reference to segment, it being dropped will free the
    // ephemeral memory handle, which involves punching a hole in the backing
    // file and munmaping the memory. Do it here instead of when we have the
    // lock.
    segment.reset();
    lock.lock();
  }
}

void EphMemSecondaryCache::Erase(const Slice& /*key*/) {}

Status EphMemSecondaryCache::SetCapacity(size_t /*capacity*/) {
  return Status::NotSupported();
}

Status EphMemSecondaryCache::GetCapacity(size_t& /*capacity*/) {
  return Status::NotSupported();
}

Status EphMemSecondaryCache::Deflate(size_t /*decrease*/) {
  return Status::NotSupported();
}

Status EphMemSecondaryCache::Inflate(size_t /*increase*/) {
  return Status::NotSupported();
}

std::string EphMemSecondaryCache::GetPrintableOptions() const { return ""; }

}  // namespace ROCKSDB_NAMESPACE

extern "C" int RegisterEphMemSecondaryCache(
    ROCKSDB_NAMESPACE::ObjectLibrary& library, const std::string& /*arg*/) {
  library.AddFactory<ROCKSDB_NAMESPACE::SecondaryCache>(
      ROCKSDB_NAMESPACE::EphMemSecondaryCache::kClassName(),
      [](const std::string& /*uri*/,
         std::unique_ptr<ROCKSDB_NAMESPACE::SecondaryCache>* guard,
         std::string* /*errmsg*/) {
        guard->reset(new ROCKSDB_NAMESPACE::EphMemSecondaryCache());
        return guard->get();
      });
  size_t num_types;
  return static_cast<int>(library.GetFactoryCount(&num_types));
}
