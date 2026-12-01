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

# RocksDB build flavor for db_bench/db_stress. Defaults to a release build for
# benchmarking; override with e.g. `make db_stress DEBUG_LEVEL=1` to keep
# asserts for correctness testing. AUTO_CLEAN=1 makes RocksDB clean its object
# files when the flavor changes, since mixing flavors causes link errors.
DEBUG_LEVEL ?= 0
# Flags for RocksDB's make. $(MAKE) must appear directly in each recipe (not via
# a variable) so -j is passed through. env -u MAKELEVEL makes RocksDB's make
# run as top level; its AUTO_CLEAN check only runs when MAKELEVEL is 0.
ROCKSDB_MAKEFLAGS = -C $(ROCKSDB_DIR) ROCKSDB_PLUGINS=ephmem \
                    DEBUG_LEVEL=$(DEBUG_LEVEL) AUTO_CLEAN=1

.PHONY: check db_bench db_stress tools

# Compile the plugin sources only (no object output, no link).
check:
	$(CXX) $(CHECK_CXXFLAGS) -fsyntax-only $(SOURCES)

# The targets below require $(ROCKSDB_DIR)/plugin/ephmem to point at this
# directory.

db_bench:
	env -u MAKELEVEL $(MAKE) $(ROCKSDB_MAKEFLAGS) db_bench

db_stress:
	env -u MAKELEVEL $(MAKE) $(ROCKSDB_MAKEFLAGS) db_stress

tools:
	env -u MAKELEVEL $(MAKE) $(ROCKSDB_MAKEFLAGS) db_bench db_stress
