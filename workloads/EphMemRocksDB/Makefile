# Convenience targets for the ephemeral memory RocksDB plugin.
# RocksDB itself only reads ephmem.mk; this Makefile is not used by its build.

ROCKSDB_DIR   = ../rocksdb
LIBEPHMEM_DIR = ../../libephmem
CXX          ?= g++

# Match the flags RocksDB compiles plugin sources with closely enough to catch
# real errors quickly, without building all of RocksDB.
# Warning flags mirror WARNING_FLAGS and CXXFLAGS in $(ROCKSDB_DIR)/Makefile.
CHECK_CXXFLAGS = -std=c++20 -fno-rtti \
                 -W -Wextra -Wall -Wsign-compare -Wshadow -Wunused-parameter \
                 -Woverloaded-virtual -Wnon-virtual-dtor \
                 -Wno-missing-field-initializers -Wno-invalid-offsetof -Werror \
                 -DROCKSDB_PLATFORM_POSIX -DROCKSDB_LIB_IO_POSIX -DOS_LINUX \
                 -I$(ROCKSDB_DIR) -I$(ROCKSDB_DIR)/include -I$(LIBEPHMEM_DIR)

SOURCES = eph_mem_secondary_cache.cc

.PHONY: check db_bench

# Compile the plugin sources only (no object output, no link).
check:
	$(CXX) $(CHECK_CXXFLAGS) -fsyntax-only $(SOURCES)

# Build db_bench with this plugin. Requires $(ROCKSDB_DIR)/plugin/ephmem to
# point at this directory.
db_bench:
	$(MAKE) -C $(ROCKSDB_DIR) ROCKSDB_PLUGINS=ephmem DEBUG_LEVEL=0 db_bench
