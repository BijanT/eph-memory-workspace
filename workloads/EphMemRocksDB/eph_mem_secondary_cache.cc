// Skeleton implementation of EphMemSecondaryCache. Every method is a stub
// that does nothing useful yet; it exists only so the plugin compiles and
// links.

#include <cstddef>

#include "eph_mem_secondary_cache.h"
#include "rocksdb/utilities/object_registry.h"
#include "rocksdb/utilities/options_type.h"

namespace ROCKSDB_NAMESPACE {
static std::unordered_map<std::string, OptionTypeInfo> eph_mem_secondary_cache_type_info = {
  {"requested_capacity",
    {offsetof(struct EphMemSecondaryCacheOptions, requested_capacity),
     OptionType::kSizeT, OptionVerificationType::kNormal,
     OptionTypeFlags::kNone}},
  {"num_shard_bits",
    {offsetof(struct EphMemSecondaryCacheOptions, num_shard_bits),
     OptionType::kInt, OptionVerificationType::kNormal,
     OptionTypeFlags::kNone}},
};

EphMemSecondaryCache::EphMemSecondaryCache() {
  RegisterOptions(&opts_, &eph_mem_secondary_cache_type_info);
}

Status EphMemSecondaryCache::PrepareOptions(const ConfigOptions& co) {
  // TODO: validate opts_, build the internal index, request ephemeral memory.
  return SecondaryCache::PrepareOptions(co);
}

Status EphMemSecondaryCache::Insert(const Slice& /*key*/,
                                    Cache::ObjectPtr /*value*/,
                                    const Cache::CacheItemHelper* /*helper*/,
                                    bool /*force_insert*/) {
  return Status::OK();
}

Status EphMemSecondaryCache::InsertSaved(const Slice& /*key*/,
                                         const Slice& /*saved*/,
                                         CompressionType /*type*/,
                                         CacheTier /*source*/) {
  return Status::OK();
}

std::unique_ptr<SecondaryCacheResultHandle> EphMemSecondaryCache::Lookup(
    const Slice& /*key*/, const Cache::CacheItemHelper* /*helper*/,
    Cache::CreateContext* /*create_context*/, bool /*wait*/,
    bool /*advise_erase*/, Statistics* /*stats*/, bool& kept_in_sec_cache) {
  kept_in_sec_cache = false;
  return nullptr;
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

extern "C" int RegisterEphMemSecondaryCache(ROCKSDB_NAMESPACE::ObjectLibrary& library, const std::string&)
{
  using namespace ROCKSDB_NAMESPACE;
  library.AddFactory<SecondaryCache>(
    EphMemSecondaryCache::kClassName(),
    [](const std::string&, std::unique_ptr<SecondaryCache>* guard, std::string* /*errmsg*/) {
	guard->reset(new EphMemSecondaryCache());
	return guard->get();
    });
  size_t num_types;
  return static_cast<int>(library.GetFactoryCount(&num_types));
}
