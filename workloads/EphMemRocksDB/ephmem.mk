# RocksDB plugin definition for the ephemeral memory secondary cache.
#
# RocksDB's Makefile includes plugin/<name>/*.mk for each <name> in
# ROCKSDB_PLUGINS, so this directory must be reachable as
# workloads/rocksdb/plugin/ephmem (e.g. via a symlink), and the variable
# prefix below must match that name.
#
# Build from workloads/rocksdb with:
#   ROCKSDB_PLUGINS=ephmem make db_bench
#
# Paths are relative to $(CURDIR), which is workloads/rocksdb when make is
# run there.

EPHMEM_LIBEPHMEM_DIR = $(CURDIR)/../../libephmem

ephmem_SOURCES  = eph_mem_secondary_cache.cc
ephmem_HEADERS  = eph_mem_secondary_cache.h
ephmem_FUNC     = RegisterEphMemSecondaryCache
ephmem_CXXFLAGS = -I$(EPHMEM_LIBEPHMEM_DIR)
ephmem_LDFLAGS  = $(EPHMEM_LIBEPHMEM_DIR)/libephmem.a
