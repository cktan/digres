/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * walfs.h -- the Env a database's RocksDB instance writes through, so
 * a commit's sync does not grow its write-ahead log: a new log is
 * given its size first, zero-filled on WSL and reserved with
 * fallocate() elsewhere (../DBMGR.md).
 */
#ifndef SM1_WALFS_H
#define SM1_WALFS_H

#include <stdint.h>

#include <memory>
#include <string>

#include <rocksdb/env.h>

namespace sm1_internal {

/* The size a new log is given before RocksDB writes it. */
constexpr uint64_t wal_prealloc_bytes = 64ULL << 20;

/*
 * The bytes of log a database keeps before RocksDB flushes the column
 * families that hold the oldest, as PostgreSQL's max_wal_size (../DBMGR.md
 * §10.3). RocksDB's own limit grows with the number of stores.
 */
constexpr uint64_t wal_max_bytes = 1ULL << 30;

/*
 * A reserved log synced this many times, with this many bytes or fewer for
 * each, has the next log zeroed ahead (../DBMGR.md §8.4).
 */
constexpr uint64_t wal_often_syncs = 256;
constexpr uint64_t wal_small_sync_bytes = 64 << 10;

/* The pause after each 1 MB of zeros written while commits run. */
constexpr unsigned wal_zero_pause_us = 10000;

/* The next log, made ahead, beside the log that called for it. */
constexpr const char *wal_spare_name = "sm_walspare";

/* How a new log is given its size. */
enum class wal_fill_t {
  zeros,  /* written with zeros and synced: WSL */
  reserve /* allocated with fallocate(), its blocks unwritten, but for
             a log made while commits synced the last one often */
};

/*
 * An Env over RocksDB's default file system whose new write-ahead
 * logs, NNNNNN.log, are prealloc_bytes long before RocksDB writes
 * them. Every other file and call passes through.
 * - zeros: a thread makes the next log ahead, one for the Env, and a
 *   log takes it; a log with none is zeroed in place.
 * - reserve: the log is allocated in place. Where the file system
 *   refuses, the log grows as RocksDB writes it. Once commits sync it
 *   often, a thread makes the next log ahead, as above; a log made before
 *   that one is ready does not wait for it.
 */
std::unique_ptr<rocksdb::Env> walfs_env(uint64_t prealloc_bytes,
                                        wal_fill_t fill = wal_fill_t::zeros);

/*
 * Before the directory dir of a database is removed: remove the spare in it,
 * if it is there, and stop the thread that makes it, so nothing writes to dir
 * any more. No log in dir may be open. env is of walfs_env, or null for none.
 */
void walfs_drop_dir(rocksdb::Env *env, const std::string &dir);

/*
 * Time a sync after a small append and after a small overwrite, in a
 * scratch file in dir, the medians in microseconds into *append_us and
 * *overwrite_us. Returns 0, or -1 if the file could not be written.
 */
int wal_probe(const std::string &dir, double *append_us, double *overwrite_us);

/* Whether release, a kernel's, is WSL's, as "...microsoft-standard". */
bool wal_release_is_wsl(const std::string &release);

/*
 * Whether this kernel is WSL's: there new logs are zero-filled, and
 * elsewhere they are reserved.
 */
bool wal_on_wsl();

/*
 * For the tests: make wal_on_wsl() answer 1 (WSL) or 0 (not WSL) whatever
 * the kernel is, or -1 to ask the kernel again, which is the default.
 */
void wal_set_wsl_for_test(int answer);

/* Whether a sync that grows a file costs enough more to zero-fill. */
bool wal_prealloc_pays(double append_us, double overwrite_us);

} // namespace sm1_internal

#endif
