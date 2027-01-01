/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * db.cc -- sm1::mkdb, sm1::rmdb, sm1::lsdb, and the
 * column family layout every database shares (../DBMGR.md §6,
 * ../DBMGR.md §4, §7).
 */

#include "db.h"

#include "env.h"
#include "error.h"
#include "log.h"
#include "session.h"
#include "sm0_codec.h"
#include "sm0_defer.h"
#include "sm_sys.h"
#include "version.h"
#include "walfs.h"

#include <inttypes.h>
#include <stdio.h>

#include <algorithm>
#include <memory>
#include <new>
#include <vector>

#include <rocksdb/convenience.h>
#include <rocksdb/filter_policy.h>
#include <rocksdb/table.h>
#include <rocksdb/write_batch.h>

using namespace sm1_internal;

namespace {

/* The root db key naming dbname: "D" | dbname. */
std::string dbname_key(const char *dbname) {
  return std::string(SM1_ROOT_DBNAME_PREFIX) + dbname;
}

/*
 * Create a database at path: the directory, CF:txn, CF:meta
 * with its initial contents, and the catalog CF:store.0.
 */
int create_db(const std::string &path, rocksdb::DBOptions dbo) {
  // Create the directory and every column family, fresh only.
  dbo.create_if_missing = true;
  dbo.create_missing_column_families = true;
  dbo.error_if_exists = true;

  // The fixed CFs: default, CF:txn, CF:meta, and the catalog.
  std::vector<rocksdb::ColumnFamilyDescriptor> cfs = {
      {rocksdb::kDefaultColumnFamilyName, fixed_cf_options()},
      {SM1_CF_TXN, fixed_cf_options()},
      {SM1_CF_META, fixed_cf_options()},
      {store_cf_name(0), store_cf_options()},
  };
  std::vector<rocksdb::ColumnFamilyHandle *> handles;
  // Create the RocksDB instance with every fixed column family. It is
  // held by a raw pointer, as every instance of sm1's is.
  std::unique_ptr<rocksdb::DB> opened;
  rocksdb::Status s = rocksdb::DB::Open(dbo, path, cfs, &handles, &opened);
  rocksdb::DB *db = opened.release();
  // Fail if RocksDB could not create the database.
  if (!s.ok()) {
    return set_status_error(s, path.c_str());
  }
  // On the way out, destroy the handles, then close the database:
  // sm1::mkdb leaves it unopened.
  defer {
    for (rocksdb::ColumnFamilyHandle *h : handles) {
      db->DestroyColumnFamilyHandle(h);
    }
    db->Close();
    delete db;
  };

  // Seed CF:meta: format version and the allocators' leases. A
  // persisted lease of 0 resumes both allocators at 1 (../XCTMGR.md §2.3),
  // so storeid 0 stays the catalog's.
  std::string version, zero;
  sm0::put_be64(version, SM1_DB_VERSION);
  sm0::put_be64(zero, 0);
  rocksdb::WriteBatch batch;
  batch.Put(handles[2], SM1_META_VERSION, version);
  batch.Put(handles[2], SM1_META_NEXT_TS, zero);
  batch.Put(handles[2], SM1_META_NEXT_OBJID, zero);
  // Write the seed synced.
  rocksdb::WriteOptions wo;
  wo.sync = true;
  // Write the batch.
  s = db->Write(wo, &batch);
  // Fail if the seed did not make it.
  if (!s.ok()) {
    return set_status_error(s, path.c_str());
  }
  return 0;
}

/* sm1::mkdb, minus the out-of-memory guard. */
int mkdb(sm1::env_t *env, const char *dbname, const sm1::options_t *opt) {
  // Reject a NULL environment.
  if (!env) {
    return set_error(sm1::SM_ERR_INVALID, "sm1_mkdb: env is NULL");
  }
  // Validate the database name.
  if (check_name(dbname, sm1::max_dbname, "database") != 0) {
    return -1;
  }
  // Parse the pass-through RocksDB options.
  rocksdb::DBOptions dbo;
  if (db_options(opt, &dbo) != 0) {
    return -1;
  }
  // Its logs through the environment's file system (../DBMGR.md).
  if (env->wal_env) {
    dbo.env = env->wal_env.get();
  }

  // Hold the env mutex for the root db and the registry.
  std::lock_guard<std::mutex> guard(env->mu);
  // Look the name up in the root db.
  std::string dkey = dbname_key(dbname);
  std::string val;
  rocksdb::Status s = env->root->Get(rocksdb::ReadOptions(), dkey, &val);
  // Refuse a name already taken.
  if (s.ok()) {
    return set_error(sm1::SM_ERR_EXISTS, "database {} already exists", dbname);
  }
  // Fail on any other root db error.
  if (!s.IsNotFound()) {
    return set_status_error(s, "read root db");
  }

  // Allocate a dbid, durably, before its directory exists, so
  // a dbid is never reused (../DBMGR.md §4).
  s = env->root->Get(rocksdb::ReadOptions(), SM1_ROOT_NEXT_DBID, &val);
  // Fail if the root db has no usable next_dbid.
  if (!s.ok() || val.size() != 8) {
    return set_error(sm1::SM_ERR_CORRUPT, "root db has no next_dbid");
  }
  // Take the next dbid.
  uint64_t dbid = sm0::get_be64(val.data());
  // Advance next_dbid past it.
  std::string next;
  sm0::put_be64(next, dbid + 1);
  // Persist the advance synced.
  rocksdb::WriteOptions wo;
  wo.sync = true;
  s = env->root->Put(wo, SM1_ROOT_NEXT_DBID, next);
  // Fail if the advance did not persist.
  if (!s.ok()) {
    return set_status_error(s, "write root db");
  }

  // Build the database. On failure its directory is unnamed,
  // and the next sm1::attach sweeps it.
  if (create_db(env_db_path(env, dbid), dbo) != 0) {
    return -1;
  }

  // Name the database last: the mapping is the truth (../DBMGR.md §4).
  std::string dbid_val;
  // Encode the dbid as the name's value.
  sm0::put_be64(dbid_val, dbid);
  // Write the name, synced.
  s = env->root->Put(wo, dkey, dbid_val);
  // Fail if the name did not persist.
  if (!s.ok()) {
    return set_status_error(s, "write root db");
  }
  return 0;
}

/* sm1::rmdb, minus the out-of-memory guard. */
int rmdb(sm1::env_t *env, const char *dbname) {
  // Reject a NULL environment.
  if (!env) {
    return set_error(sm1::SM_ERR_INVALID, "sm1_rmdb: env is NULL");
  }
  // Validate the database name.
  if (check_name(dbname, sm1::max_dbname, "database") != 0) {
    return -1;
  }

  // Hold the env mutex for the root db and the registry.
  std::lock_guard<std::mutex> guard(env->mu);
  // Refuse while any session has the database open; one left idle
  // is closed first.
  auto open = env->dbs.find(dbname);
  if (open != env->dbs.end()) {
    if (open->second->nsessions > 0) {
      return set_error(sm1::SM_ERR_INUSE, "database {} is open", dbname);
    }
    db_t *idle = open->second;
    env->dbs.erase(open);
    delete idle;
  }
  // Look the name up in the root db.
  std::string dkey = dbname_key(dbname);
  std::string val;
  rocksdb::Status s = env->root->Get(rocksdb::ReadOptions(), dkey, &val);
  // Refuse a name that does not exist.
  if (s.IsNotFound()) {
    return set_error(sm1::SM_ERR_NOTFOUND, "database {} does not exist",
                     dbname);
  }
  // Fail on any other root db error.
  if (!s.ok()) {
    return set_status_error(s, "read root db");
  }
  // Reject a malformed dbid.
  if (val.size() != 8) {
    return set_error(sm1::SM_ERR_CORRUPT, "bad dbid for database {}", dbname);
  }
  // Decode the dbid.
  uint64_t dbid = sm0::get_be64(val.data());

  // Drop the name first: the mapping is the truth (../DBMGR.md §4).
  rocksdb::WriteOptions wo;
  wo.sync = true;
  // Delete the name, synced.
  s = env->root->Delete(wo, dkey);
  // Fail if the delete did not persist.
  if (!s.ok()) {
    return set_status_error(s, "write root db");
  }

  // Stop the thread that zeroes the database's next log: it would write
  // to the directory as it is removed.
  const std::string path = env_db_path(env, dbid);
  walfs_drop_dir(env->wal_env.get(), path);

  // Destroy the directory. If this fails the database is
  // already gone by name, and the next sm1::attach sweeps the
  // directory; the error still reports that it is left.
  return env_destroy_db_dir(path);
}

/* sm1::lsdb, minus the out-of-memory guard. */
int lsdb(sm1::env_t *env, std::vector<std::string> &out) {
  // Reject a NULL env.
  if (!env) {
    return set_error(sm1::SM_ERR_INVALID, "sm1_lsdb: env is NULL");
  }
  // Collect every database name.
  std::vector<std::string> names;
  {
    // Hold the env mutex while scanning the root db.
    std::lock_guard<std::mutex> guard(env->mu);
    std::unique_ptr<rocksdb::Iterator> it(
        env->root->NewIterator(rocksdb::ReadOptions()));
    // Walk the "D" rows in bytewise order.
    for (it->Seek(SM1_ROOT_DBNAME_PREFIX);
         it->Valid() && it->key().starts_with(SM1_ROOT_DBNAME_PREFIX);
         it->Next()) {
      // Strip the "D" prefix from the key.
      rocksdb::Slice k = it->key();
      k.remove_prefix(1);
      // Keep the name.
      names.push_back(k.ToString());
    }
    // Fail if the scan failed.
    if (!it->status().ok()) {
      return set_status_error(it->status(), "scan root db");
    }
  }
  // Hand the names to the caller.
  out = std::move(names);
  return 0;
}

/* The dbid of dbname, from the root db, into *out. */
int dbid(sm1::env_t *env, const char *dbname, uint64_t *out) {
  // Reject a NULL environment or result.
  if (!env || !out) {
    return set_error(sm1::SM_ERR_INVALID, "sm1_dbid: env or out is NULL");
  }
  // Validate the database name.
  if (check_name(dbname, sm1::max_dbname, "database") != 0) {
    return -1;
  }
  // Hold the env mutex for the root db, as mkdb and rmdb do.
  std::lock_guard<std::mutex> guard(env->mu);
  // Look the name up in the root db.
  std::string val;
  rocksdb::Status s =
      env->root->Get(rocksdb::ReadOptions(), dbname_key(dbname), &val);
  // Report a name that does not exist.
  if (s.IsNotFound()) {
    return set_error(sm1::SM_ERR_NOTFOUND, "database {} does not exist",
                     dbname);
  }
  // Fail on any other root db error.
  if (!s.ok()) {
    return set_status_error(s, "read root db");
  }
  // Reject a malformed dbid.
  if (val.size() != 8) {
    return set_error(sm1::SM_ERR_CORRUPT, "bad dbid for database {}", dbname);
  }
  *out = sm0::get_be64(val.data());
  return 0;
}

} // namespace

namespace sm1_internal {

/* store.<storeid>, or chain.<storeid>, in decimal. */
std::string store_cf_name(uint64_t storeid, bool chained) {
  return (chained ? "chain." : "store.") + std::to_string(storeid);
}

/*
 * RocksDB's default options with LZ4 compression, at every
 * level: a block takes less disk, and a read from disk pays its
 * decompression before the block cache holds it (../DBMGR.md §10).
 * With cache, the CF's blocks are read through it, the one block
 * cache of the environment, not a cache of the CF's own.
 */
rocksdb::ColumnFamilyOptions
fixed_cf_options(const std::shared_ptr<rocksdb::Cache> &cache) {
  rocksdb::ColumnFamilyOptions cfo;
  // Every level, the bottommost too, as it follows compression.
  cfo.compression = rocksdb::kLZ4Compression;
  if (cache) {
    rocksdb::BlockBasedTableOptions bbto;
    bbto.block_cache = cache;
    cfo.table_factory.reset(rocksdb::NewBlockBasedTableFactory(bbto));
  }
  return cfo;
}

/*
 * The comparator and prefix extractor are part of the format
 * (../DBMGR.md §6.2). The bloom filter keys on the userkey prefix; whole
 * version keys are never looked up, so no whole-key filter. No
 * row_cache: DeleteRange, which a loaded store's rollback and a dropped
 * index use, is not supported with one; and a memtable holding
 * store_max_range_deletions of those range tombstones is flushed, so
 * reads stop re-examining them (../GC.md §5).
 */
rocksdb::ColumnFamilyOptions store_cf_options(db_t *db, uint64_t storeid) {
  // Start from a fixed CF's options: LZ4.
  rocksdb::ColumnFamilyOptions cfo = fixed_cf_options();
  // Attach the GC filter when opening a real database.
  if (db) {
    cfo.compaction_filter_factory = gc_filter_factory(db, storeid);
  }
  // Order keys by the sm.store.v2 comparator: by class, then within it.
  cfo.comparator = version_comparator();
  // Key bloom filters on the userkey.
  cfo.prefix_extractor = version_prefix_extractor();
  // Build a table with a userkey bloom filter, read through the
  // environment's block cache when the database has one.
  rocksdb::BlockBasedTableOptions bbto;
  if (db) {
    bbto.block_cache = db->block_cache;
  }
  // Blocks larger than RocksDB's 4 KB (store_block_size).
  bbto.block_size = store_block_size;
  // A hash index in each data block, so a Get jumps to its key's
  // restart interval instead of searching the block (../DBMGR.md §10).
  bbto.data_block_index_type =
      rocksdb::BlockBasedTableOptions::kDataBlockBinaryAndHash;
  // A restart point every few entries, where that index lands.
  bbto.block_restart_interval = store_restart_interval;
  // And one every few entries of an index block, so that its search reads
  // fewer lines of memory.
  bbto.index_block_restart_interval = store_index_restart_interval;
  // Ten bits per key.
  bbto.filter_policy.reset(rocksdb::NewBloomFilterPolicy(10));
  // Whole version keys are never looked up.
  bbto.whole_key_filtering = false;
  // Install the table factory.
  cfo.table_factory.reset(rocksdb::NewBlockBasedTableFactory(bbto));
  // Flush once the purge's range tombstones pile up (../GC.md §1).
  cfo.memtable_max_range_deletions = store_max_range_deletions;
  return cfo;
}

/*
 * Set sm1's DBOptions defaults on *out, then parse the pass-through
 * RocksDB option string over them.
 */
int db_options(const sm1::options_t *opt, rocksdb::DBOptions *out) {
  // Compress the WAL: a tree's page put logs its page whole
  // (../DBMGR.md §10.3). The option string may turn it off.
  out->wal_compression = rocksdb::kZSTD;
  // One thread fills the memtables for a write group: the writers then
  // do not wait for each other (../DBMGR.md §10.3). The option string
  // may turn it on.
  out->allow_concurrent_memtable_write = false;
  // Let no idle column family keep more log than this alive: RocksDB
  // then flushes the ones that hold the oldest.
  out->max_total_wal_size = wal_max_bytes;
  // No option string: keep the defaults.
  if (!opt || !opt->rocksdb_options) {
    return 0;
  }
  rocksdb::ConfigOptions cfg;
  rocksdb::DBOptions parsed;
  // Parse the string over the current options.
  rocksdb::Status s =
      rocksdb::GetDBOptionsFromString(cfg, *out, opt->rocksdb_options, &parsed);
  // Reject an unparsable string.
  if (!s.ok()) {
    return set_error(sm1::SM_ERR_INVALID, "rocksdb_options: {}",
                     s.ToString().c_str());
  }
  // Adopt the parsed options.
  *out = parsed;
  return 0;
}

/*
 * Parse "store.<storeid>" or "chain.<storeid>", setting *chained;
 * false if name is not a store CF's.
 */
static bool parse_store_cf_name(const std::string &name, uint64_t *storeid,
                                bool *chained = nullptr) {
  // Require a prefix, a number, and a canonical spelling.
  bool c = name.compare(0, 6, "chain.") == 0;
  if (chained) {
    *chained = c;
  }
  return (c || name.compare(0, 6, "store.") == 0) &&
         sscanf(name.c_str() + 6, "%" SCNu64, storeid) == 1 &&
         store_cf_name(*storeid, c) == name;
}

/*
 * Read a CF:meta value's bytes: 0 found, 1 missing, -1 on error.
 * The key is a slice, because a sequence's lease key carries an
 * 8-byte id whose bytes include NUL.
 */
static int read_meta_bytes(db_t *db, rocksdb::Slice key, std::string *val) {
  // Let a test fail the read.
  if (db->test_before_meta_read) {
    rocksdb::Status hs = db->test_before_meta_read(key);
    if (!hs.ok()) {
      return set_status_error(hs, (db->name + ": read CF:meta").c_str());
    }
  }
  // Read the key from CF:meta.
  rocksdb::Status s =
      db->rdb->Get(rocksdb::ReadOptions(), db->cf_meta, key, val);
  if (s.IsNotFound()) {
    return 1;
  }
  if (!s.ok()) {
    return set_status_error(s, (db->name + ": read CF:meta").c_str());
  }
  return 0;
}

/* Decode an 8-byte CF:meta value: 0, or -1 if it is not 8 bytes. */
static int decode_meta(db_t *db, const std::string &val, uint64_t *out) {
  if (val.size() != 8) {
    return set_error(sm1::SM_ERR_CORRUPT, "{}: CF:meta value is not 8 bytes",
                     db->name.c_str());
  }
  *out = sm0::get_be64(val.data());
  return 0;
}

/* Read an 8-byte CF:meta value: 0 found, 1 missing, -1 on error. */
static int read_meta(db_t *db, rocksdb::Slice key, uint64_t *out) {
  std::string val;
  int rc = read_meta_bytes(db, key, &val);
  return 0 == rc ? decode_meta(db, val, out) : rc;
}

/* Read a required CF:meta value, reporting its absence as corruption. */
static int required_meta(db_t *db, rocksdb::Slice key, uint64_t *out) {
  int rc = read_meta(db, key, out);
  return 1 == rc ? set_error(sm1::SM_ERR_CORRUPT, "{}: CF:meta is incomplete",
                             db->name.c_str())
                 : rc;
}

/* Open every column family of the database and load CF:meta. */
db_t *db_open(const std::string &path, const char *dbname,
              const sm1::options_t *opt,
              const std::shared_ptr<rocksdb::Cache> &cache,
              rocksdb::Env *renv) {
  sm1::options_t defaults;
  // No options: use the defaults.
  if (!opt) {
    opt = &defaults;
  }
  // Reject an empty commit cache.
  if (opt->commit_cache_entries < 1) {
    set_error(sm1::SM_ERR_INVALID, "commit_cache_entries must be at least 1");
    return nullptr;
  }
  // Reject an undo list that could hold nothing.
  if (opt->savepoint_undo_bytes < 1) {
    set_error(sm1::SM_ERR_INVALID, "savepoint_undo_bytes must be at least 1");
    return nullptr;
  }
  // Reject an SSI tracker that could hold nothing.
  if (opt->ssi_max_entries < 1) {
    set_error(sm1::SM_ERR_INVALID, "ssi_max_entries must be at least 1");
    return nullptr;
  }
  // Reject a load that could buffer, sort or file nothing.
  if (opt->load_small_bytes < 1 || opt->load_sort_bytes < 1 ||
      opt->load_file_bytes < 1) {
    set_error(sm1::SM_ERR_INVALID, "the load_ options must be at least 1");
    return nullptr;
  }
  // Reject a non-positive deadlock timeout.
  if (opt->deadlock_ms <= 0) {
    set_error(sm1::SM_ERR_INVALID, "deadlock_ms must be positive");
    return nullptr;
  }
  // Reject a non-positive timestamp lease.
  if (opt->ts_lease <= 0) {
    set_error(sm1::SM_ERR_INVALID, "ts_lease must be positive");
    return nullptr;
  }
  // Reject a negative idle time.
  if (opt->idle_close_ms < 0) {
    set_error(sm1::SM_ERR_INVALID, "idle_close_ms must not be negative");
    return nullptr;
  }
  rocksdb::DBOptions dbo;
  // Parse the pass-through RocksDB options.
  if (db_options(opt, &dbo) != 0) {
    return nullptr;
  }

  std::vector<std::string> names;
  // List the column families the database has.
  rocksdb::Status s = rocksdb::DB::ListColumnFamilies(dbo, path, &names);
  // Fail if the database cannot be read.
  if (!s.ok()) {
    set_status_error(s, path.c_str());
    return nullptr;
  }
  // Allocate the shared database object.
  std::unique_ptr<db_t> db(new db_t);
  db->name = dbname;
  db->block_cache = cache;
  db->idle_close_ms = opt->idle_close_ms;
  db->opts = *opt;
  db->rocksdb_options = opt->rocksdb_options ? opt->rocksdb_options : "";
  db->opts.rocksdb_options = nullptr;
  std::vector<rocksdb::ColumnFamilyDescriptor> cfs;
  // Give each store CF its options, GC filter included.
  for (const std::string &name : names) {
    uint64_t storeid;
    // A store CF: comparator, prefix extractor, GC filter.
    if (parse_store_cf_name(name, &storeid)) {
      cfs.emplace_back(name, store_cf_options(db.get(), storeid));
    } else {
      // A fixed CF: default options, LZ4.
      cfs.emplace_back(name, fixed_cf_options(cache));
    }
  }

  std::vector<rocksdb::ColumnFamilyHandle *> handles;
  // Count each store's memtable bytes as RocksDB seals and flushes them.
  db->listener = std::make_shared<memcount_listener_t>();
  dbo.listeners.push_back(db->listener);
  // Its logs through the environment's file system (../DBMGR.md).
  if (renv) {
    dbo.env = renv;
  }
  // Open RocksDB with every column family; this replays the WAL.
  std::unique_ptr<rocksdb::DB> opened;
  s = rocksdb::DB::Open(dbo, path, cfs, &handles, &opened);
  db->rdb = opened.release();
  // Fail if RocksDB could not open it.
  if (!s.ok()) {
    set_status_error(s, path.c_str());
    return nullptr;
  }
  bool bad_name = false;
  // Sort each handle into its slot by name.
  for (size_t i = 0; i < handles.size(); i++) {
    const std::string &name = names[i];
    uint64_t storeid;
    bool chained;
    // The default CF, unused but always present.
    if (name == rocksdb::kDefaultColumnFamilyName) {
      db->cf_default = handles[i];
      // The status table.
    } else if (name == SM1_CF_TXN) {
      db->cf_txn = handles[i];
      // The bootstrap state.
    } else if (name == SM1_CF_META) {
      db->cf_meta = handles[i];
      // A store's CF.
    } else if (parse_store_cf_name(name, &storeid, &chained)) {
      // Its memtables were flushed in recovery: its counts start at 0.
      auto mem = std::make_shared<memcount_t>();
      db->listener->add(name, mem);
      db->stores[storeid] = store_t{db->rdb,
                                    handles[i],
                                    nullptr,
                                    mem,
                                    std::make_shared<filesize_t>(),
                                    chained,
                                    hold_cf(db->rdb, handles[i])};
    } else {
      // Unknown CF: release its handle and fail the open.
      db->rdb->DestroyColumnFamilyHandle(handles[i]);
      bad_name = true;
    }
  }
  // Require the fixed CFs and the catalog.
  if (bad_name || !db->cf_txn || !db->cf_meta || !db->stores.count(0)) {
    set_error(sm1::SM_ERR_CORRUPT, "{}: unexpected column families", dbname);
    return nullptr;
  }

  uint64_t version, next_ts, next_objid;
  // Read the format version and both leases.
  if (0 != required_meta(db.get(), SM1_META_VERSION, &version) ||
      0 != required_meta(db.get(), SM1_META_NEXT_TS, &next_ts) ||
      0 != required_meta(db.get(), SM1_META_NEXT_OBJID, &next_objid)) {
    return nullptr;
  }
  // Reject a format this build does not understand.
  if (version != SM1_DB_VERSION) {
    set_error(sm1::SM_ERR_VERSION, "{}: format version {}, expected {}", dbname,
              version, SM1_DB_VERSION);
    return nullptr;
  }

  // Resume the allocators one past their persisted leases, and
  // publish everything below the ts lease (../XCTMGR.md §2.3).
  db->lease = opt->ts_lease;
  db->durability_sync = opt->durability_sync;
  // Resume ts one past the lease; that value is never handed out.
  db->global_ts = next_ts + 1;
  db->ts_limit = next_ts + 1;
  // Everything below the lease is published.
  db->visible_ts = next_ts;
  // Resume object ids the same way, but never below the first
  // unreserved one, in a new database or an older one.
  db->next_objid = std::max<uint64_t>(next_objid + 1, SM1_FIRST_OBJID);
  db->objid_limit = db->next_objid;
  // Size the commit cache.
  // Two slots a set, the entries asked for rounded up to even.
  db->cache_sets = (static_cast<size_t>(opt->commit_cache_entries) + 1) / 2;
  db->cache.assign(2 * db->cache_sets, db_t::cache_slot_t{});
  // Cap each transaction's undo list.
  db->undo_max_bytes = static_cast<size_t>(opt->savepoint_undo_bytes);
  // Cap the SSI tracker's entries.
  db->ssi_max = static_cast<size_t>(opt->ssi_max_entries);
  db->ssi_trip = db->ssi_max;
  // And the sizes of a bulk load.
  db->load_small_bytes = static_cast<size_t>(opt->load_small_bytes);
  db->load_sort_bytes = static_cast<size_t>(opt->load_sort_bytes);
  db->load_file_bytes = static_cast<size_t>(opt->load_file_bytes);
  // Arm deadlock detection.
  db->deadlock_ms = opt->deadlock_ms;

  // Restore prepared transactions and sweep orphaned CFs
  // before any session or compaction filter can look (../DBMGR.md §9.1).
  if (recover(db.get()) != 0) {
    return nullptr;
  }
  // Settle the pending file sets a crash left, now that the prepared
  // are restored: unlink the files no committed key keeps
  // (../COLSTORE.md §13).
  fileset_recover(db.get());

  // Everything the compaction filter reads is in place: let it
  // collect, and start the worker that purges and drops.
  db->gc_ready = true;
  // Start the GC worker.
  gc_start(db.get());
  return db.release();
}

/* Write new_limit as the lease at key, synced: 0, or -1. */
static int persist_lease(db_t *db, const char *key, uint64_t new_limit) {
  // Encode it.
  std::string val;
  sm0::put_be64(val, new_limit);
  // The lease must be durable before any value under it.
  rocksdb::WriteOptions wo;
  wo.sync = true;
  // Let a test fail the lease write.
  rocksdb::Status s;
  if (db->test_before_lease) {
    s = db->test_before_lease();
  }
  // Persist the new lease unless the hook failed it.
  if (s.ok()) {
    s = db->rdb->Put(wo, db->cf_meta, key, val);
  }
  // Fail if the new lease did not persist.
  if (!s.ok()) {
    return set_status_error(s, "persist lease");
  }
  return 0;
}

/*
 * Hand out *next from a lease, with db->alloc_mu held: 0, or -1. No
 * value is handed out twice across a restart (../XCTMGR.md §2.3).
 * 1. If the lease is used up, persist a new limit, *next plus
 *    db->lease, before any value under it is handed out.
 * 2. Hand out *next, and advance it.
 */
static int alloc_leased_locked(db_t *db, uint64_t *next, uint64_t *limit,
                               const char *key, uint64_t *out) {
  // Lease used up: persist a new limit first.
  if (*next >= *limit) {
    // Extend the lease from here.
    uint64_t new_limit = *next + db->lease;
    // Persist the new lease.
    if (persist_lease(db, key, new_limit) != 0) {
      return -1;
    }
    // Adopt the new limit.
    *limit = new_limit;
  }
  // Hand out the next value.
  *out = (*next)++;
  return 0;
}

/* alloc_leased_locked under db->alloc_mu. */
static int alloc_leased(db_t *db, uint64_t *next, uint64_t *limit,
                        const char *key, uint64_t *out) {
  // Hold alloc_mu around the allocation.
  std::lock_guard<std::mutex> guard(db->alloc_mu);
  return alloc_leased_locked(db, next, limit, key, out);
}

/*
 * Make sure the persisted lease covers timestamp n, with alloc_mu
 * held. A value the lease does not cover is never handed out, so a
 * failure only burns n.
 */
static int cover_ts_locked(db_t *db, uint64_t n) {
  // Another thread may have extended the lease while we waited.
  if (n < db->ts_limit.load()) {
    return 0;
  }
  // Extend the lease from n.
  uint64_t new_limit = n + db->lease;
  // Persist the new lease before n is handed out.
  if (persist_lease(db, SM1_META_NEXT_TS, new_limit) != 0) {
    return -1;
  }
  // Adopt the new limit.
  db->ts_limit.store(new_limit);
  return 0;
}

/* Allocate a timestamp: a lock-free fetch_add, but for a lease renewal. */
int db_alloc_ts(db_t *db, uint64_t *out) {
  // Take the next value.
  uint64_t n = db->global_ts.fetch_add(1);
  // Past the persisted lease: renew it under alloc_mu first.
  if (n >= db->ts_limit.load()) {
    // Hold alloc_mu around the lease write.
    std::lock_guard<std::mutex> guard(db->alloc_mu);
    if (cover_ts_locked(db, n) != 0) {
      return -1;
    }
  }
  *out = n;
  return 0;
}

/* Allocate an object id: a storeid or a seqid. */
int db_alloc_objid(db_t *db, uint64_t *out) {
  return alloc_leased(db, &db->next_objid, &db->objid_limit,
                      SM1_META_NEXT_OBJID, out);
}

/* The CF:meta key holding sequence seqid's lease. */
static std::string seq_meta_key(uint64_t seqid) {
  std::string key(SM1_META_SEQ_PREFIX);
  sm0::put_be64(key, seqid);
  return key;
}

/*
 * The lease of a sequence that a clean close left with UINT64_MAX still to
 * hand out: UINT64_MAX and a byte 1. The 8 bytes alone say that the last
 * block began, and that its last value may be gone.
 */
static std::string seq_last_left() {
  std::string val;
  sm0::put_be64(val, UINT64_MAX);
  val.push_back('\1');
  return val;
}

/*
 * The state of sequence seqid as its lease gives it, into *st: 0, 1 if it
 * has no lease, so none of its values went out, or -1 on an error.
 * 1. With no lease, it is at its start.
 * 2. Else it resumes at the lease. After a crash the rest of the block is
 *    skipped.
 * 3. A lease of UINT64_MAX is the last block's, written before the last
 *    value went out: that value may be gone, so hand out no more. The last
 *    value is the largest one that whole steps from start reach.
 */
static int recover_seq(db_t *db, uint64_t seqid, uint64_t start,
                       uint64_t increment, db_t::seq_state_t *st) {
  std::string val;
  int rc = read_meta_bytes(db, seq_meta_key(seqid), &val);
  if (rc < 0) {
    return -1;
  }
  st->increment = increment;
  // 1. With no lease, it is at its start.
  st->next = start;
  if (0 == rc) {
    // 2. Else it resumes at the lease.
    if (seq_last_left() == val) {
      st->next = UINT64_MAX;
    } else if (decode_meta(db, val, &st->next) != 0) {
      return -1;
    } else if (UINT64_MAX == st->next) {
      // 3. The last block's: hand out no more.
      st->exhausted = true;
      st->next -= (UINT64_MAX - start) % increment;
    }
  }
  st->limit = st->next;
  return rc;
}

/* A wait for the end of sequence seqid's renewal. */
struct seq_wait_t {
  db_t *db;
  uint64_t seqid;
};

/*
 * Whether no draw is renewing the sequence of arg, a seq_wait_t; seq_mu is
 * held. It looks the state up each time: a drop may have erased the one the
 * waiter saw.
 */
static bool seq_settled(void *arg) {
  const seq_wait_t *w = static_cast<const seq_wait_t *>(arg);
  auto it = w->db->seqs.find(w->seqid);
  return it == w->db->seqs.end() || !it->second.renewing;
}

/*
 * Write st's next lease, seqid's, and adopt it: 0 or -1. guard holds
 * seq_mu, and holds it again at the return.
 * 1. Mark the state, so that no other draw renews it and no drop erases
 *    it, and let seq_mu go: other sequences do not wait for the disk.
 * 2. Write the lease, synced: it must be durable before any value under it.
 * 3. Take seq_mu, clear the mark, and wake who waits for this sequence.
 * 4. Adopt the lease, if it was written.
 */
static int renew_seq(db_t *db, std::unique_lock<std::mutex> &guard,
                     uint64_t seqid, db_t::seq_state_t &st) {
  // Extend by a whole block, stopping at the largest value.
  uint64_t room = (UINT64_MAX - st.next) / st.increment;
  uint64_t blocks = room < db->lease ? room : db->lease;
  uint64_t new_limit = st.next + blocks * st.increment;
  // No room left for a whole step: this block is the last one.
  if (new_limit == st.next) {
    new_limit = UINT64_MAX;
  }
  std::string val;
  sm0::put_be64(val, new_limit);
  rocksdb::WriteOptions wo;
  wo.sync = true;
  rocksdb::Status s;
  {
    // 1. Mark the state, and let seq_mu go.
    st.renewing = true;
    guard.unlock();
    // 3. However the write ends, the mark goes.
    defer {
      guard.lock();
      st.renewing = false;
      db->seq_cv.notify_all();
    };
    // 2. Write the lease, unless a test's hook fails it.
    if (db->test_before_seq_lease) {
      s = db->test_before_seq_lease();
    }
    if (s.ok()) {
      s = db->rdb->Put(wo, db->cf_meta, seq_meta_key(seqid), val);
    }
  }
  if (!s.ok()) {
    return set_status_error(s, "persist sequence lease");
  }
  // 4. Adopt the lease.
  st.limit = new_limit;
  return 0;
}

/*
 * Hand out seqid's next value.
 * 1. On first use in this process, recover the sequence's state, with
 *    seq_mu let go: another draw may have put it in the map meanwhile,
 *    and its state is the one to use.
 * 2. Refuse a sequence whose last value is already handed out.
 * 3. With the lease used up, renew it. If another draw is renewing it,
 *    wait, and look again from the start: a drop may have taken the
 *    state, and the renewal may have failed.
 * 4. Hand out the value, and step.
 */
int db_next_seq(db_t *db, uint64_t seqid, uint64_t start, uint64_t increment,
                uint64_t *out) {
  // Hold seq_mu, which guards the sequences' states.
  std::unique_lock<std::mutex> guard(db->seq_mu);
  for (;;) {
    auto it = db->seqs.find(seqid);
    // 1. First use in this process: recover the sequence's state.
    if (it == db->seqs.end()) {
      db_t::seq_state_t recovered;
      guard.unlock();
      if (recover_seq(db, seqid, start, increment, &recovered) < 0) {
        return -1;
      }
      guard.lock();
      it = db->seqs.emplace(seqid, recovered).first;
    }
    db_t::seq_state_t &st = it->second;
    // 2. Refuse a sequence whose last value is already handed out.
    if (st.exhausted) {
      return set_error(sm1::SM_ERR_INVALID, "sequence is exhausted");
    }
    // 3. Lease used up: renew it, or wait for the draw that does.
    if (st.next >= st.limit) {
      if (st.renewing) {
        seq_wait_t wait{db, seqid};
        if (SM_WAIT_INTERRUPTED ==
            sm_wait_work(&guard, &db->seq_cv, seq_settled, &wait, SM_FOREVER)) {
          return set_error(sm1::SM_ERR_INTERRUPTED,
                           "interrupted while waiting for a sequence's lease");
        }
        continue;
      }
      if (renew_seq(db, guard, seqid, st) != 0) {
        return -1;
      }
    }
    // 4. Hand out the value, and stop here if another step would wrap.
    *out = st.next;
    if (st.next > UINT64_MAX - st.increment) {
      st.exhausted = true;
    } else {
      st.next += st.increment;
    }
    return 0;
  }
}

/* The last value seqid handed out, or its upper bound. */
int db_last_seq(db_t *db, uint64_t seqid, uint64_t start, uint64_t increment,
                uint64_t *out) {
  // Hold seq_mu, which guards the sequences' states.
  std::unique_lock<std::mutex> guard(db->seq_mu);
  auto it = db->seqs.find(seqid);
  db_t::seq_state_t st;
  if (it == db->seqs.end()) {
    // Not in use: read its lease, with seq_mu let go. A draw may have
    // put it in use meanwhile.
    guard.unlock();
    if (recover_seq(db, seqid, start, increment, &st) < 0) {
      return -1;
    }
    guard.lock();
    it = db->seqs.find(seqid);
  }
  if (it != db->seqs.end()) {
    // In use in this process: the state knows exactly.
    st = it->second;
  }
  // An exhausted sequence's next is the last value it gave.
  if (st.exhausted) {
    *out = st.next;
    return 0;
  }
  // Still at start: it has no lease, or its first failed to persist.
  if (st.next == start) {
    return 1;
  }
  // Values below next may have been handed out.
  *out = st.next - increment;
  return 0;
}

/* Drop seqid's in-memory state and its persisted lease. */
void db_forget_seq(db_t *db, uint64_t seqid) {
  {
    std::unique_lock<std::mutex> guard(db->seq_mu);
    // Wait for a renewal under way, one synced write: it uses the state,
    // and its lease would outlive the delete below. The drop has
    // committed, so no interrupt ends this wait.
    seq_wait_t wait{db, seqid};
    db->seq_cv.wait(guard, [&] { return seq_settled(&wait); });
    db->seqs.erase(seqid);
  }
  // Delete the lease; nobody waits on this, so log a failure.
  rocksdb::Status s = db->rdb->Delete(rocksdb::WriteOptions(), db->cf_meta,
                                      seq_meta_key(seqid));
  if (!s.ok()) {
    log_msg(sm1::loglevel_t::error,
            "database {}: deleting sequence {}'s lease failed: {}",
            db->name.c_str(), seqid, s.ToString().c_str());
  }
}

/* The owner of rdb's handle cf; see db.h. */
std::shared_ptr<cf_owner_t> hold_cf(rocksdb::DB *rdb,
                                    rocksdb::ColumnFamilyHandle *cf) {
  auto owner = std::make_shared<cf_owner_t>();
  owner->rdb = rdb;
  owner->cf = cf;
  return owner;
}

/* Look up store storeid under the shared lock. */
store_t db_store(db_t *db, uint64_t storeid) {
  // Hold store_mu shared while reading the map.
  std::shared_lock<std::shared_mutex> guard(db->store_mu);
  // Look up storeid's instance and handle.
  auto it = db->stores.find(storeid);
  return it == db->stores.end() ? store_t{} : it->second;
}

/* The store storeid's handle, the session's own; see session.h. */
const store_t &session_store(sm1::session_t *s, uint64_t storeid) {
  static const store_t none;
  db_t *db = s->db;
  // Before the map is read: a change after it reads as one again.
  uint64_t version = db->stores_version.load(std::memory_order_acquire);
  auto it = s->store_handles.find(storeid);
  if (it != s->store_handles.end() && it->second.version == version) {
    // Kept weakly since the last transaction: take it back. A handle
    // gone since is a store dropped; the map says so below.
    if (!it->second.store.hold && it->second.store.cf) {
      it->second.store.hold = it->second.weak.lock();
    }
    if (it->second.store.hold || !it->second.store.cf) {
      return it->second.store;
    }
  }
  // Hold store_mu shared while reading the map.
  std::shared_lock<std::shared_mutex> guard(db->store_mu);
  auto found = db->stores.find(storeid);
  // Gone: an entry stays for the transaction's end to erase, as a
  // reference to it may be held.
  if (found == db->stores.end()) {
    return none;
  }
  sm1::session_t::store_handle_t &h = s->store_handles[storeid];
  h.store = found->second;
  h.version = version;
  return h.store;
}

/*
 * Create store.<storeid>, chain.<storeid> if chained, or a temporary
 * store's <dbid>.<storeid>, chained or not, in
 * the temporary instance, and register its handle.
 */
int db_create_store_cf(db_t *db, uint64_t storeid, sm1::session_t *owner,
                       bool chained) {
  rocksdb::ColumnFamilyHandle *h = nullptr;
  // A temporary store is named by its database too: two databases
  // hand out the same storeids.
  rocksdb::DB *rdb = owner ? db->tmp : db->rdb;
  std::string name =
      owner ? std::to_string(db->dbid) + "." + std::to_string(storeid)
            : store_cf_name(storeid, chained);
  // Create the store's column family; this is not transactional.
  rocksdb::Status s =
      rdb->CreateColumnFamily(store_cf_options(db, storeid), name, &h);
  // Fail if RocksDB could not create it.
  if (!s.ok()) {
    return set_status_error(s, "create column family");
  }
  // Its memtable bytes, counted from the first write.
  auto mem = std::make_shared<memcount_t>();
  (owner ? db->tmp_listener : db->listener.get())->add(name, mem);
  // Hold store_mu exclusively while registering it.
  std::unique_lock<std::shared_mutex> guard(db->store_mu);
  // Register the handle, with the instance it is in.
  // A chained store's flag; a temporary one's lives only here.
  db->stores[storeid] = store_t{rdb,
                                h,
                                owner,
                                mem,
                                std::make_shared<filesize_t>(),
                                chained,
                                hold_cf(rdb, h)};
  db->had_temp = db->had_temp || owner;
  // Sessions read their handles again (../DBMGR.md).
  db->stores_version.fetch_add(1, std::memory_order_release);
  return 0;
}

/*
 * Drop store.<storeid> and unregister its handle. With gone, *gone is
 * set once the handle's last copy is destroyed; it stays empty if the
 * store was already gone, or if another thread is dropping it.
 * 1. Take the store out of the map, under store_mu. It comes first, so a
 *    store in the map is never one RocksDB has dropped.
 * 2. Drop the column family with no lock held: RocksDB writes and syncs
 *    its manifest, and lookups of other stores go on meanwhile.
 * 3. Remove the store's file sets. After a crash before this, the open
 *    removes them.
 * 4. Our copy of the handle goes as we return. The handle goes with its
 *    last copy: a sweep, statistics or a session may hold one, with no
 *    lock.
 */
int db_drop_store_cf(db_t *db, uint64_t storeid,
                     std::shared_ptr<std::atomic<bool>> *gone) {
  store_t st;
  {
    // Hold store_mu exclusively while taking the store out of the map.
    std::unique_lock<std::shared_mutex> guard(db->store_mu);
    auto it = db->stores.find(storeid);
    // Already gone: nothing to do.
    if (it == db->stores.end()) {
      return 0;
    }
    st = std::move(it->second);
    // It goes whether the drop below succeeds or not.
    db->stores.erase(it);
    // Sessions read their handles again, before this one goes.
    db->stores_version.fetch_add(1, std::memory_order_release);
  }
  if (gone && st.hold) {
    *gone = st.hold->gone;
  }
  // Stop counting the store's memtables.
  const std::string name = st.cf->GetName();
  (st.owner ? db->tmp_listener : db->listener.get())->remove(name);
  rocksdb::Status s;
  // Let a test stall or fail the drop.
  if (db->test_before_cf_drop) {
    s = db->test_before_cf_drop();
  }
  if (s.ok()) {
    s = st.rdb->DropColumnFamily(st.cf);
  }
  if (s.ok()) {
    fileset_drop_store(db, st.rdb, storeid);
  }
  // Report a failed drop; most callers cannot act on it, so log it.
  if (!s.ok()) {
    log_msg(sm1::loglevel_t::error,
            "database {}: dropping column family {} failed: {}",
            db->name.c_str(), name.c_str(), s.ToString().c_str());
    return set_status_error(s, "drop column family");
  }
  return 0;
}

} // namespace sm1_internal

/*
 * Persist each sequence's next value as its lease, so the next open
 * resumes there: one synced batch, however many sequences there are.
 * A sequence that handed out its block's last value, or none, is left
 * as it is, but one with UINT64_MAX still to hand out is marked so
 * (seq_last_left()), as its lease is the one of a used-up sequence.
 * A failure is logged, and the next open skips the rest of
 * each block, as after a crash.
 */
static void keep_seq_positions(sm1_internal::db_t *db) {
  rocksdb::WriteBatch batch;
  size_t n = 0;
  for (const auto &[seqid, st] : db->seqs) {
    std::string val;
    if (st.exhausted) {
      continue;
    }
    if (UINT64_MAX == st.next) {
      val = sm1_internal::seq_last_left();
    } else if (st.next < st.limit) {
      sm0::put_be64(val, st.next);
    } else {
      continue;
    }
    batch.Put(db->cf_meta, sm1_internal::seq_meta_key(seqid), val);
    n++;
  }
  if (n == 0) {
    return;
  }
  // Durable before the database closes, as a lease renewal is.
  rocksdb::WriteOptions wo;
  wo.sync = true;
  rocksdb::Status s = db->rdb->Write(wo, &batch);
  if (!s.ok()) {
    log_msg(sm1::loglevel_t::warn,
            "database {}: the sequences' places were not kept, and the "
            "next open skips the rest of their blocks: {}",
            db->name.c_str(), s.ToString().c_str());
  }
}

/* Destroy every CF handle, then close RocksDB. */
sm1_internal::db_t::~db_t() {
  // Stop the GC worker, then wait out running compactions,
  // whose filters read the handles destroyed below.
  gc_stop(this);
  // Free the SSI nodes still kept for overlapping transactions;
  // with the database closing, none can overlap any more.
  for (ssi_node_t *n : ssi_nodes) {
    delete n;
  }
  ssi_nodes.clear();
  // Free the in-doubt transactions; their PREPARED records
  // restore them at the next open.
  for (auto &kv : prepared) {
    delete kv.second.g;
  }
  prepared.clear();
  // Nothing more to do if RocksDB never opened.
  if (!rdb) {
    return;
  }
  // Keep each sequence's exact place, so a clean reopen goes on from
  // it and skips none of its block, as only a crash then does.
  keep_seq_positions(this);
  // Wait out running compactions, whose filters read the handles.
  rocksdb::CancelAllBackgroundWork(rdb, true);
  // Destroy every store CF handle now, before RocksDB closes, copies
  // left or not; a temporary store a session left behind is dropped
  // first, as it is no use to anyone.
  for (auto &kv : stores) {
    if (kv.second.owner) {
      kv.second.rdb->DropColumnFamily(kv.second.cf);
    }
    kv.second.hold->destroy();
  }
  stores.clear();
  // A compaction of the temporary instance may still be running a
  // filter that reads this database, on a store just dropped. Wait
  // it out: with the stores gone, no other can start.
  if (had_temp) {
    tmp->PauseBackgroundWork();
    tmp->ContinueBackgroundWork();
  }
  // Destroy the fixed CF handles.
  for (rocksdb::ColumnFamilyHandle *h : {cf_default, cf_txn, cf_meta}) {
    if (h) {
      rdb->DestroyColumnFamilyHandle(h);
    }
  }
  // Close the database's RocksDB instance.
  rdb->Close();
  delete rdb;
}

/* Create the database dbname. */
int sm1::mkdb(sm1::env_t *env, std::string_view dbname_arg,
              const sm1::options_t *opt) {
  // Take the name as a C string, as the engine uses it.
  std::string dbname_str;
  if (copy_name(dbname_arg, "database", dbname_str) != 0) {
    return -1;
  }
  const char *dbname = dbname_str.c_str();
  return ::mkdb(env, dbname, opt);
}

/* Delete the database dbname and all of its data. */
int sm1::rmdb(sm1::env_t *env, std::string_view dbname_arg) {
  // Take the name as a C string, as the engine uses it.
  std::string dbname_str;
  if (copy_name(dbname_arg, "database", dbname_str) != 0) {
    return -1;
  }
  const char *dbname = dbname_str.c_str();
  return ::rmdb(env, dbname);
}

/* List the databases in the home directory, in bytewise order. */
int sm1::lsdb(sm1::env_t *env, std::vector<std::string> &out) {
  return ::lsdb(env, out);
}

/* The dbid sm1::mkdb gave the database dbname. */
int sm1::dbid(sm1::env_t *env, std::string_view dbname_arg, uint64_t *out) {
  // Take the name as a C string, as the engine uses it.
  std::string dbname_str;
  if (copy_name(dbname_arg, "database", dbname_str) != 0) {
    return -1;
  }
  return ::dbid(env, dbname_str.c_str(), out);
}
