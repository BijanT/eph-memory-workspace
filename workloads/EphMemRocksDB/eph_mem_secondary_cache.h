#ifndef EPH_MEM_SECONDARY_CACHE_H
#define EPH_MEM_SECONDARY_CACHE_H

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "rocksdb/cache.h"
#include "rocksdb/secondary_cache.h"
#include "rocksdb/slice.h"
#include "rocksdb/status.h"
#include "rocksdb/utilities/object_registry.h"
#include "rocksdb/utilities/options_type.h"

namespace ROCKSDB_NAMESPACE {

class EphMemSecondaryCacheResultHandle : public SecondaryCacheResultHandle {
 public:
  EphMemSecondaryCacheResultHandle(Cache::ObjectPtr value, size_t size)
      : value_(value), size_(size) {}
  ~EphMemSecondaryCacheResultHandle() override = default;

  EphMemSecondaryCacheResultHandle(
      const EphMemSecondaryCacheResultHandle&) = delete;
  EphMemSecondaryCacheResultHandle& operator=(
      const EphMemSecondaryCacheResultHandle&) = delete;
  EphMemSecondaryCacheResultHandle(EphMemSecondaryCacheResultHandle&&) =
      delete;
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
};

// EphMemSecondaryCache is an implementation of rocksdb::SecondaryCache.
// The semantics will be similar to CompressedSecondaryCache, except for the fact
// that the data is not compressed, and data that is put in the EphMemSecondaryCache
// may be evicted at any time, and the data will be lost.
//
// Like with CompressedSecondaryCache, when a block is found from
// EphMemSecondaryCache::Lookup, it is removed from the cache if advice_erase is true
// (leaving a dummy entry in its place), and is kept in the cache otherwise.
//
// Similarly, when a block is inserted via EphMemSecondaryCache::Insert, it
// will check if a dummy entry already exists, and if so, the dummy entry will be
// replaced with the new entry. Otherwise, a dummy entry will be inserted into the
// secondary cache. This prevents the secondary cache from being filled with
// infrequently accessed data.
class EphMemSecondaryCache : public SecondaryCache {
 public:
  static const char * kClassName() { return "EphMemSecondaryCache"; }
  const char* Name() const override { return kClassName(); }

  EphMemSecondaryCache();
  explicit EphMemSecondaryCache(const EphMemSecondaryCacheOptions& opts) : EphMemSecondaryCache() {
    opts_ = opts;
  }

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
  EphMemSecondaryCacheOptions opts_;
};

}  // namespace ROCKSDB_NAMESPACE

#endif // EPH_MEM_SECONDARY_CACHE_H