/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_stats.cc -- what a store's LSM looks like now: the sizes
 * sm1::approxsize estimates and the runs sm1::probes counts.
 */

#include "doctest.h"
#include "util.h"

#include "db.h"
#include "session.h"
#include "sm0_codec.h"
#include "sm0_defer.h"
#include "sm1.h"
#include "sm_sys.h"
#include "version.h"

#include <chrono>
#include <fstream>
#include <future>
#include <string>
#include <utility>
#include <vector>

namespace {

/* A database "db" with one committed store. */
class stats_fixture_t {
public:
  /* Create "db", open it, and make the store. */
  stats_fixture_t() {
    REQUIRE(sm1::mkdb(m_home.env(), "db", nullptr) == 0);
    m_s = opendb(m_home.env(), "db", nullptr);
    REQUIRE_MESSAGE(m_s, sm1::errmsg());
    REQUIRE(sm1::begin(m_s, sm1::xctlevel_t::repeatable_read) == 0);
    REQUIRE(sm1::mkstore(m_s, m_store) == 0);
    REQUIRE(sm1::commit(m_s) == 0);
  }

  /* The fixture's session. */
  sm1::session_t *s() const { return m_s; }

  /* The store's storeid. */
  uint64_t store() const { return m_store; }

  /* Insert n rows of width bytes under prefix, in one transaction. */
  void load(char prefix, int n, size_t width) {
    REQUIRE(sm1::begin(m_s, sm1::xctlevel_t::repeatable_read) == 0);
    for (int i = 0; i < n; i++) {
      std::string key(1, prefix);
      sm0::put_be32(key, i);
      // Mostly repeated bytes, which would compress.
      std::string val(width, 'v');
      memcpy(val.data(), key.data(), key.size());
      REQUIRE(sm1::insert(m_s, m_store, key, val) == 0);
    }
    REQUIRE(sm1::commit(m_s) == 0);
  }

  /* Flush the store's memtables to a level-0 file. */
  void flush() {
    REQUIRE(m_s->db->rdb->Flush(rocksdb::FlushOptions(), cf()).ok());
  }

  /*
   * Seal the store's memtable with background work paused, so it
   * stays unflushed until flush_sealed().
   */
  void seal() {
    REQUIRE(m_s->db->rdb->PauseBackgroundWork().ok());
    rocksdb::FlushOptions opt;
    opt.wait = false;
    opt.allow_write_stall = true;
    REQUIRE(m_s->db->rdb->Flush(opt, cf()).ok());
  }

  /* Resume background work, and flush what seal() left sealed. */
  void flush_sealed() {
    REQUIRE(m_s->db->rdb->ContinueBackgroundWork().ok());
    flush();
  }

  /* Compact the whole store into its bottom level. */
  void compact() {
    rocksdb::CompactRangeOptions opt;
    opt.bottommost_level_compaction =
        rocksdb::BottommostLevelCompaction::kForce;
    REQUIRE(m_s->db->rdb->CompactRange(opt, cf(), nullptr, nullptr).ok());
  }

  /* The bytes of the store's sorted files, as RocksDB totals them. */
  uint64_t sst_bytes() {
    uint64_t v = 0;
    REQUIRE(m_s->db->rdb->GetIntProperty(
        cf(), rocksdb::DB::Properties::kTotalSstFilesSize, &v));
    return v;
  }

  /*
   * The compression of each sorted file of the column family cf,
   * the store's when cf is null, as RocksDB recorded it, by name:
   * "LZ4", not the "BuiltinV2;04;" a file's properties keep.
   */
  std::vector<std::string>
  compressions(rocksdb::ColumnFamilyHandle *cf = nullptr) {
    rocksdb::TablePropertiesCollection props;
    REQUIRE(m_s->db->rdb->GetPropertiesOfAllTables(cf ? cf : this->cf(), &props)
                .ok());
    std::vector<std::string> out;
    for (const auto &[file, p] : props) {
      out.push_back(
          rocksdb::ParseCompressionNameForDisplay(p->compression_name));
    }
    return out;
  }

  /*
   * The mean size of a data block in each sorted file of the
   * store, uncompressed: the keys' and values' bytes RocksDB
   * recorded for the file over its block count. block_size bounds
   * a block before compression, which data_size is after.
   */
  std::vector<uint64_t> mean_block_sizes() {
    rocksdb::TablePropertiesCollection props;
    REQUIRE(m_s->db->rdb->GetPropertiesOfAllTables(cf(), &props).ok());
    std::vector<uint64_t> out;
    for (const auto &[file, p] : props) {
      REQUIRE(p->num_data_blocks > 0);
      out.push_back((p->raw_key_size + p->raw_value_size) / p->num_data_blocks);
    }
    return out;
  }

  /* The restart interval of the index of each sorted file of the store. */
  std::vector<uint64_t> index_restart_intervals() {
    rocksdb::TablePropertiesCollection props;
    REQUIRE(m_s->db->rdb->GetPropertiesOfAllTables(cf(), &props).ok());
    std::vector<uint64_t> out;
    for (const auto &[file, p] : props) {
      out.push_back(p->index_block_restart_interval);
    }
    return out;
  }

  /* How many of the n rows that load() made under prefix a read finds. */
  int rows_read(char prefix, int n) {
    REQUIRE(sm1::begin(m_s, sm1::xctlevel_t::repeatable_read) == 0);
    int found = 0;
    for (int i = 0; i < n; i++) {
      std::string key(1, prefix);
      sm0::put_be32(key, i);
      std::string_view data;
      found += 0 == sm1::read(m_s, m_store, key, data) &&
               0 == data.compare(0, key.size(), key);
    }
    REQUIRE(sm1::commit(m_s) == 0);
    return found;
  }

  /*
   * The last word of the store's one data block, its restart count,
   * read from the file; the store must be one file of one block,
   * which starts the file.
   */
  uint32_t sole_block_restarts() {
    rocksdb::TablePropertiesCollection props;
    REQUIRE(m_s->db->rdb->GetPropertiesOfAllTables(cf(), &props).ok());
    REQUIRE(1 == props.size());
    const auto &[file, p] = *props.begin();
    REQUIRE(1 == p->num_data_blocks);
    // data_size counts the block's 5-byte trailer.
    std::ifstream in(file, std::ios::binary);
    in.seekg(p->data_size - 5 - 4);
    unsigned char w[4];
    REQUIRE(in.read(reinterpret_cast<char *>(w), 4));
    return w[0] | w[1] << 8 | w[2] << 16 | uint32_t(w[3]) << 24;
  }

  /* The entries of the store's one data block; one file of one block. */
  uint64_t sole_block_entries() {
    rocksdb::TablePropertiesCollection props;
    REQUIRE(m_s->db->rdb->GetPropertiesOfAllTables(cf(), &props).ok());
    REQUIRE(1 == props.size());
    REQUIRE(1 == props.begin()->second->num_data_blocks);
    return props.begin()->second->num_entries;
  }

  /* The version of the store's LSM tree, RocksDB's super version. */
  uint64_t tree_version() {
    uint64_t v = 0;
    REQUIRE(m_s->db->rdb->GetIntProperty(
        cf(), rocksdb::DB::Properties::kCurrentSuperVersionNumber, &v));
    return v;
  }

  /*
   * Keep bytes as the whole store's file bytes at the tree's version
   * now, under the range sm1::approxsize asks for with no bounds.
   */
  void plant_files(uint64_t bytes) {
    std::string top(sm1::max_keylen + 1, '\xff');
    sm1_internal::db_store(m_s->db, m_store)
        .files->put(sm1_internal::version_bound(rocksdb::Slice(), '\x00'),
                    sm1_internal::version_bound(rocksdb::Slice(top), '\x00'),
                    tree_version(), bytes);
  }

  /* The store's sm1::probes. */
  uint64_t probes() {
    uint64_t n = 0;
    REQUIRE_MESSAGE(sm1::probes(m_s, m_store, n) == 0, sm1::errmsg());
    return n;
  }

private:
  /* The store's column family. */
  rocksdb::ColumnFamilyHandle *cf() const {
    return sm1_internal::db_store(m_s->db, m_store).cf;
  }

  home_t m_home;
  sm1::session_t *m_s = nullptr;
  uint64_t m_store = 0;
};

/* A 2-byte prefix, big-endian, as sm2 writes a relid. */
std::string two_bytes(uint16_t prefix) {
  return std::string{static_cast<char>(prefix >> 8),
                     static_cast<char>(prefix & 0xff)};
}

/*
 * Insert n rows of width bytes under the 2-byte prefix, keyed from
 * first on, in one transaction; the bytes they put in the memtable,
 * each a version's key and value as sm1 writes them.
 */
uint64_t load_prefix(sm1::session_t *s, uint64_t store, uint16_t prefix, int n,
                     size_t width, int first = 0) {
  uint64_t bytes = 0;
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  for (int i = first; i < first + n; i++) {
    std::string key = two_bytes(prefix);
    sm0::put_be32(key, i);
    std::string val(width, 'v');
    REQUIRE(sm1::insert(s, store, key, val) == 0);
    bytes += sm1_internal::version_key(key, 0, 0).size() +
             sm1_internal::version_value(0, 0, val).size();
  }
  REQUIRE(sm1::commit(s) == 0);
  return bytes;
}

/* sm1::approxsize's memtable bytes of [lo, hi) as 2-byte prefixes, -1 open. */
uint64_t mem_of(sm1::session_t *s, uint64_t store, int lo, int hi,
                uint64_t &disk) {
  std::string l = lo >= 0 ? two_bytes(static_cast<uint16_t>(lo)) : "";
  std::string h = hi >= 0 ? two_bytes(static_cast<uint16_t>(hi)) : "";
  uint64_t mem = 0;
  REQUIRE_MESSAGE(sm1::approxsize(s, store, lo >= 0 ? l.data() : nullptr,
                                  l.size(), hi >= 0 ? h.data() : nullptr,
                                  h.size(), disk, mem) == 0,
                  sm1::errmsg());
  return mem;
}

/* sm1::approxsize of [lo, hi) as one-byte prefixes; 0 is open. */
void size_of(sm1::session_t *s, uint64_t store, char lo, char hi,
             uint64_t &disk, uint64_t &mem) {
  REQUIRE_MESSAGE(sm1::approxsize(s, store, lo ? &lo : nullptr, lo ? 1 : 0,
                                  hi ? &hi : nullptr, hi ? 1 : 0, disk,
                                  mem) == 0,
                  sm1::errmsg());
}

} // namespace

TEST_CASE("sm1_approxsize reports memtable and file bytes apart") {
  // Verify the two parts follow the rows from memtable to file.
  // 1. An empty store is 0 and 0, with no transaction.
  // 2. Rows not yet flushed are in mem only. Its amount is checked
  //    by prefix in the test below.
  // 3. After a flush and a compaction they are in disk only,
  //    and disk is the store's file bytes.
  // 4. An unknown store fails with SM_ERR_NOTFOUND.
  stats_fixture_t f;
  uint64_t disk = 1, mem = 1;
  size_of(f.s(), f.store(), 0, 0, disk, mem);
  CHECK(disk == 0);
  CHECK(mem == 0);

  // 2. Load, unflushed.
  f.load('a', 20000, 200);
  size_of(f.s(), f.store(), 0, 0, disk, mem);
  CHECK(disk == 0);
  CHECK(mem > 0);

  // 3. Flush and compact.
  f.flush();
  f.compact();
  size_of(f.s(), f.store(), 0, 0, disk, mem);
  CHECK(mem == 0);
  CHECK(disk > 0);
  CHECK(disk == f.sst_bytes());

  // 4. A storeid with no store.
  CHECK(sm1::approxsize(f.s(), f.store() + 1000, nullptr, 0, nullptr, 0, disk,
                        mem) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_NOTFOUND);
}

TEST_CASE("sm1_approxsize keeps a store's file bytes until its tree changes") {
  // Verify the file bytes are estimated once a version of the tree.
  // 1. An empty store is 0 on disk; a bulk load, past the small
  //    load's bytes, then ingests a file, and disk is its bytes, not
  //    the 0 kept.
  // 2. Another estimate kept for the whole store at the tree's
  //    version now is what approxsize answers: RocksDB is not asked.
  // 3. Rows loaded and flushed move the version: disk is RocksDB's
  //    estimate again, greater than before.
  // 4. A compaction moves it too: disk is the store's file bytes.
  stats_fixture_t f;
  uint64_t disk = 1, mem = 1, before = 0;
  size_of(f.s(), f.store(), 0, 0, disk, mem);
  CHECK(disk == 0);
  f.s()->db->load_small_bytes = 1;
  REQUIRE(sm1::begin(f.s(), sm1::xctlevel_t::repeatable_read) == 0);
  sm1::loader_t *l = nullptr;
  REQUIRE_MESSAGE(sm1::load_open(f.s(), f.store(), l) == 0, sm1::errmsg());
  size_t stream = 0;
  REQUIRE(sm1::load_stream(l, true, stream) == 0);
  for (int i = 0; i < 1000; i++) {
    std::string key(1, 'a');
    sm0::put_be32(key, i);
    REQUIRE(sm1::load_put(l, stream, key, std::string(200, 'v')) == 0);
  }
  REQUIRE_MESSAGE(sm1::load_close(l) == 0, sm1::errmsg());
  REQUIRE(sm1::commit(f.s()) == 0);
  size_of(f.s(), f.store(), 0, 0, disk, mem);
  CHECK(disk > 0);
  before = disk;

  // 2. Plant an estimate at the version now.
  f.plant_files(7);
  size_of(f.s(), f.store(), 0, 0, disk, mem);
  CHECK(disk == 7);

  // 3. Load and flush.
  f.load('b', 20000, 200);
  f.flush();
  size_of(f.s(), f.store(), 0, 0, disk, mem);
  CHECK(disk > before);

  // 4. Plant again, then compact.
  f.plant_files(7);
  f.compact();
  size_of(f.s(), f.store(), 0, 0, disk, mem);
  CHECK(disk == f.sst_bytes());
}

TEST_CASE("sm1_approxsize charges a small range its own bytes") {
  // Verify a range beside a much larger one is not charged it.
  // 1. Load many rows under one prefix and few under another,
  //    then flush and compact.
  // 2. The two ranges sum to the whole store, within 5%.
  // 3. The small range is charged a small fraction of the large.
  stats_fixture_t f;
  f.load('a', 50000, 200);
  f.load('b', 100, 200);
  f.flush();
  f.compact();

  // 2. Each range, and the whole.
  uint64_t da, db, dall, mem;
  size_of(f.s(), f.store(), 'a', 'b', da, mem);
  size_of(f.s(), f.store(), 'b', 'c', db, mem);
  size_of(f.s(), f.store(), 0, 0, dall, mem);
  CHECK(da + db >= dall * 95 / 100);
  CHECK(da + db <= dall * 105 / 100);

  // 3. The hundred rows against the fifty thousand.
  CHECK(db < da / 50);
}

TEST_CASE("sm1_approxsize measures a store not yet committed") {
  // Verify a store made by a running transaction can be sized.
  // 1. Make a store and write a row in a transaction left open.
  // 2. Size it before the transaction ends: its rows are there.
  stats_fixture_t f;
  REQUIRE(sm1::begin(f.s(), sm1::xctlevel_t::repeatable_read) == 0);
  uint64_t store = 0;
  REQUIRE(sm1::mkstore(f.s(), store) == 0);
  REQUIRE(sm1::insert(f.s(), store, "k", std::string(1000, 'x')) == 0);

  // 2. Size it while the transaction is still open.
  uint64_t disk = 0, mem = 0;
  REQUIRE(sm1::approxsize(f.s(), store, nullptr, 0, nullptr, 0, disk, mem) ==
          0);
  CHECK(mem > 0);
  REQUIRE(sm1::abort(f.s()) == 0);
}

TEST_CASE("sm1_probes counts the sorted runs a lookup may visit") {
  // Verify probes follow memtables, level-0 files and levels.
  // 1. An empty store has none.
  // 2. Rows in the memtable make one.
  // 3. A flush turns it into one level-0 file: still one.
  // 4. A second flush adds a second level-0 file: two.
  // 5. A compaction leaves one level: one.
  stats_fixture_t f;
  CHECK(f.probes() == 0);
  f.load('a', 100, 100);
  CHECK(f.probes() == 1);
  f.flush();
  CHECK(f.probes() == 1);
  f.load('b', 100, 100);
  f.flush();
  CHECK(f.probes() == 2);
  f.compact();
  CHECK(f.probes() == 1);
}

TEST_CASE("sm1_compact merges a store into one sorted run") {
  // Verify sm1::compact leaves a store one run, its rows all there.
  // 1. Two loads, each flushed, and a third in the memtable: three
  //    probes.
  // 2. After sm1::compact, one probe, and no bytes in memtables.
  // 3. A row of each load reads as written.
  // 4. A store not there is SM_ERR_NOTFOUND.
  stats_fixture_t f;
  f.load('a', 1000, 100);
  f.flush();
  f.load('b', 1000, 100);
  f.flush();
  f.load('c', 1000, 100);
  CHECK(f.probes() == 3);

  // 2. Compact.
  REQUIRE_MESSAGE(sm1::compact(f.s(), f.store()) == 0, sm1::errmsg());
  CHECK(f.probes() == 1);
  uint64_t disk = 0, mem = 1;
  REQUIRE(sm1::approxsize(f.s(), f.store(), nullptr, 0, nullptr, 0, disk,
                          mem) == 0);
  CHECK(mem == 0);
  CHECK(disk > 0);

  // 3. Read a row of each load.
  REQUIRE(sm1::begin(f.s(), sm1::xctlevel_t::repeatable_read) == 0);
  for (char prefix : {'a', 'b', 'c'}) {
    std::string key(1, prefix);
    sm0::put_be32(key, 500);
    std::string_view d;
    REQUIRE(sm1::read(f.s(), f.store(), key, d) == 0);
    CHECK(d.size() == 100);
    CHECK(d.substr(0, key.size()) == key);
  }
  REQUIRE(sm1::commit(f.s()) == 0);

  // 4. No such store.
  CHECK(sm1::compact(f.s(), f.store() + 1000) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_NOTFOUND);
}

TEST_CASE("sm1_compact stops for an interrupt") {
  // Verify an interrupt ends a compaction under way, loses nothing, and
  // leaves the next compaction to run.
  // 1. Two loads, each flushed: two probes. Hold RocksDB's compactions.
  // 2. Compact in a second thread, whose compaction waits for the hold,
  //    and interrupt it.
  // 3. Once it cancels its compaction, end the hold: sm1::compact fails,
  //    SM_ERR_INTERRUPTED, and both runs are there.
  // 4. An interrupt pending that does not stop the work, as the host says,
  //    stops no compaction: one probe.
  // 5. A row of each load reads as written.
  stats_fixture_t f;
  f.load('a', 1000, 100);
  f.flush();
  f.load('b', 1000, 100);
  f.flush();
  REQUIRE(f.probes() == 2);

  // 2. A compaction that waits.
  std::promise<void> canceled;
  f.s()->db->test_compact_canceled = [&] { canceled.set_value(); };
  std::promise<sm_thread_ref_t> self;
  std::future<std::pair<int, sm1::errnum_t>> done;
  {
    compaction_hold_t hold(f.s()->db->rdb->GetEnv());
    done = std::async(std::launch::async, [&] {
      self.set_value(sm_thread_self());
      int rc = sm1::compact(f.s(), f.store());
      return std::pair(rc, sm1::errnum());
    });
    sm_interrupt(self.get_future().get(), 1);
    CHECK(canceled.get_future().wait_for(std::chrono::seconds(10)) ==
          std::future_status::ready);
  }

  // 3. It failed, and the store is as it was.
  auto [rc, err] = done.get();
  CHECK(rc == -1);
  CHECK(err == sm1::SM_ERR_INTERRUPTED);
  CHECK(f.probes() == 2);
  f.s()->db->test_compact_canceled = nullptr;

  // 4. The host says to go on.
  {
    sm_set_stop_fn([] {
      sm_take(1);
      return false;
    });
    defer { sm_set_stop_fn(nullptr); };
    sm_interrupt_self(1);
    REQUIRE_MESSAGE(sm1::compact(f.s(), f.store()) == 0, sm1::errmsg());
  }
  CHECK(f.probes() == 1);

  // 5. Nothing is lost.
  REQUIRE(sm1::begin(f.s(), sm1::xctlevel_t::repeatable_read) == 0);
  for (char prefix : {'a', 'b'}) {
    std::string key(1, prefix);
    sm0::put_be32(key, 999);
    CHECK(get(f.s(), f.store(), key).substr(0, key.size()) == key);
  }
  REQUIRE(sm1::commit(f.s()) == 0);
}

TEST_CASE("sm1_checkpoint stops for an interrupt") {
  // Verify an interrupt ends a checkpoint before its next flush, and that
  // the next checkpoint does the work.
  // 1. Load a store: its rows are in the memtable.
  // 2. Checkpoint with an interrupt pending: SM_ERR_INTERRUPTED, the rows
  //    still in the memtable, and the interrupt still pending.
  // 3. Take the interrupt, and checkpoint again: the memtable is empty.
  stats_fixture_t f;
  f.load('a', 1000, 100);
  auto mem_bytes = [&] {
    uint64_t disk = 0, mem = 0;
    REQUIRE(sm1::approxsize(f.s(), f.store(), nullptr, 0, nullptr, 0, disk,
                            mem) == 0);
    return mem;
  };
  CHECK(mem_bytes() > 0);

  // 2. Stopped.
  sm_thread_self();
  sm_interrupt_self(1);
  CHECK(sm1::checkpoint(f.s()) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INTERRUPTED);
  CHECK(mem_bytes() > 0);
  CHECK(sm_take(1) == 1);

  // 3. Done.
  REQUIRE_MESSAGE(sm1::checkpoint(f.s()) == 0, sm1::errmsg());
  CHECK(mem_bytes() == 0);
}

TEST_CASE("sm1_checkpoint frees the logs that an idle store holds") {
  // Verify sm1::checkpoint flushes every store, so no log but the one in
  // use is kept, and loses nothing.
  // 1. Write one row to a store that is then idle, make a temporary store
  //    with a row, and drop a third store.
  // 2. Load the main store and flush it alone, four times: the idle
  //    store's row holds every log.
  // 3. Checkpoint, twice: one log is left each time.
  // 4. Write a row after it, reopen the database, and read the idle row
  //    and the new one.
  // 5. A session with no database is refused.
  home_t home;
  REQUIRE(sm1::mkdb(home.env(), "db", nullptr) == 0);
  sm1::session_t *s = opendb(home.env(), "db", nullptr);
  REQUIRE(s);
  rocksdb::DB *rdb = s->db->rdb;
  auto logs = [&] {
    rocksdb::VectorWalPtr files;
    REQUIRE(rdb->GetSortedWalFiles(files).ok());
    return files.size();
  };
  auto begin = [&] {
    REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  };

  // 1. An idle store, a temporary one, and a dropped one.
  begin();
  uint64_t idle = mkstore(s), busy = mkstore(s), gone = mkstore(s), temp = 0;
  REQUIRE(sm1::mkstore(s, temp, true) == 0);
  put(s, idle, "k", "idle");
  put(s, temp, "k", "temp");
  put(s, gone, "k", "gone");
  REQUIRE(sm1::commit(s) == 0);
  begin();
  REQUIRE(sm1::rmstore(s, gone) == 0);
  REQUIRE(sm1::commit(s) == 0);

  // 2. Four logs' worth of the busy store.
  for (int i = 0; i < 4; i++) {
    begin();
    put(s, busy, "b" + std::to_string(i), std::string(1000, 'x'));
    REQUIRE(sm1::commit(s) == 0);
    REQUIRE(
        rdb->Flush(rocksdb::FlushOptions(), s->db->stores.at(busy).cf).ok());
  }
  CHECK(logs() >= 4);

  // 3. The logs go.
  REQUIRE_MESSAGE(sm1::checkpoint(s) == 0, sm1::errmsg());
  CHECK(1u == logs());
  REQUIRE(sm1::checkpoint(s) == 0);
  CHECK(1u == logs());

  // 4. Nothing is lost.
  begin();
  CHECK("temp" == get(s, temp, "k"));
  put(s, idle, "k2", "after");
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::closedb(s) == 0);
  home.reattach();
  s = opendb(home.env(), "db", nullptr);
  REQUIRE(s);
  begin();
  CHECK("idle" == get(s, idle, "k"));
  CHECK("after" == get(s, idle, "k2"));
  CHECK(1000u == get(s, busy, "b3").size());
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::closedb(s) == 0);

  // 5. No session.
  CHECK(-1 == sm1::checkpoint(nullptr));
  CHECK(sm1::SM_ERR_INVALID == sm1::errnum());
}

TEST_CASE("sm1_approxsize counts a 2-byte prefix's memtable bytes exactly") {
  // Verify the memtable bytes of a range of whole 2-byte prefixes, a
  // heap's or an index's in sm2, are what was written there, not a
  // sample of the memtable that may read 0 for a range among others.
  // 1. 2,000 rows of 200 bytes under prefix 1 and 1,000 of 20 under
  //    prefix 2, unflushed: each prefix's mem is exactly its rows'
  //    versions, a prefix with none is 0, the whole store is both,
  //    and disk is 0.
  // 2. After a flush every mem is 0 and the store's disk is not.
  // 3. 500 more rows under prefix 1: its mem is exactly theirs.
  stats_fixture_t f;
  uint64_t a = load_prefix(f.s(), f.store(), 1, 2000, 200);
  uint64_t b = load_prefix(f.s(), f.store(), 2, 1000, 20);
  uint64_t disk = 1;
  CHECK(mem_of(f.s(), f.store(), 1, 2, disk) == a);
  CHECK(disk == 0);
  CHECK(mem_of(f.s(), f.store(), 2, 3, disk) == b);
  CHECK(mem_of(f.s(), f.store(), 3, -1, disk) == 0);
  CHECK(mem_of(f.s(), f.store(), -1, -1, disk) == a + b);

  f.flush();
  CHECK(mem_of(f.s(), f.store(), 1, 2, disk) == 0);
  CHECK(mem_of(f.s(), f.store(), 2, 3, disk) == 0);
  CHECK(mem_of(f.s(), f.store(), -1, -1, disk) == 0);
  CHECK(disk > 0);

  uint64_t c = load_prefix(f.s(), f.store(), 1, 500, 200, 2000);
  CHECK(mem_of(f.s(), f.store(), 1, 2, disk) == c);
  CHECK(mem_of(f.s(), f.store(), 2, 3, disk) == 0);
}

TEST_CASE("sm1_approxsize counts a sealed memtable until it is flushed") {
  // Verify the count of sealed memtables not yet flushed, kept by
  // the tree's version, is read again once a seal moves it.
  // 1. 1,000 rows under prefix 1, in the active memtable: its mem is
  //    theirs, and none sealed is kept at the tree's version.
  // 2. The memtable sealed and, background work paused, not flushed:
  //    its mem is still theirs, not 0 by the count kept before.
  // 3. Once flushed, its mem is 0.
  stats_fixture_t f;
  uint64_t a = load_prefix(f.s(), f.store(), 1, 1000, 200);
  uint64_t disk = 0;
  CHECK(mem_of(f.s(), f.store(), 1, 2, disk) == a);

  // 2. Seal, unflushed.
  f.seal();
  CHECK(mem_of(f.s(), f.store(), 1, 2, disk) == a);

  // 3. Flush.
  f.flush_sealed();
  CHECK(mem_of(f.s(), f.store(), 1, 2, disk) == 0);
}

TEST_CASE("sm1_approxsize gives a range's file bytes before compression") {
  // Verify raw counts flushed rows as they were in the memtable, so a
  // flush does not read as a shrink.
  // 1. 2,000 rows of 200 bytes under prefix 1 and 1,000 of 20 under
  //    prefix 2, unflushed: raw is 0, as no file holds them.
  // 2. After a flush, the whole store's raw is the rows' memtable
  //    bytes within 10%, and more than twice disk, as rows of one
  //    repeated byte compress.
  // 3. Without raw asked for, approxsize answers as before.
  // 4. chain_approxsize of a chained store, compacted, gives raw the
  //    same way.
  stats_fixture_t f;
  uint64_t a = load_prefix(f.s(), f.store(), 1, 2000, 200);
  uint64_t b = load_prefix(f.s(), f.store(), 2, 1000, 20);
  uint64_t disk = 1, mem = 1, raw = 1;
  REQUIRE(sm1::approxsize(f.s(), f.store(), nullptr, 0, nullptr, 0, disk, mem,
                          &raw) == 0);
  CHECK(disk == 0);
  CHECK(raw == 0);
  CHECK(mem == a + b);

  // 2. Flush.
  f.flush();
  REQUIRE(sm1::approxsize(f.s(), f.store(), nullptr, 0, nullptr, 0, disk, mem,
                          &raw) == 0);
  CHECK(mem == 0);
  CHECK(raw > 2 * disk);
  CHECK(raw > (a + b) * 9 / 10);
  CHECK(raw < (a + b) * 11 / 10);

  // 3. No raw.
  uint64_t disk2 = 0;
  REQUIRE(sm1::approxsize(f.s(), f.store(), nullptr, 0, nullptr, 0, disk2,
                          mem) == 0);
  CHECK(disk2 == disk);

  // 4. A chained store.
  uint64_t cs = 0;
  REQUIRE(sm1::begin(f.s(), sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(sm1::mkstore(f.s(), cs, false, true) == 0);
  REQUIRE(sm1::commit(f.s()) == 0);
  uint64_t c = 0;
  REQUIRE(sm1::begin(f.s(), sm1::xctlevel_t::repeatable_read) == 0);
  for (int i = 0; i < 2000; i++) {
    std::string key = two_bytes(1);
    sm0::put_be32(key, i);
    std::string val(200, 'v');
    REQUIRE(sm1::chain_insert(f.s(), cs, key, val) == 0);
    c += key.size() + val.size();
  }
  REQUIRE(sm1::commit(f.s()) == 0);
  REQUIRE(sm1::compact(f.s(), cs) == 0);
  REQUIRE(sm1::chain_approxsize(f.s(), cs, nullptr, 0, nullptr, 0, disk, mem,
                                false, &raw) == 0);
  CHECK(raw > 2 * disk);
  CHECK(raw > c);
}

TEST_CASE("every sorted file is LZ4") {
  // Verify sm1 compresses every column family's blocks with LZ4.
  // 1. Load rows of repeated bytes, which compress, and flush the
  //    store, then compact it into its bottom level.
  // 2. Every file of the store says LZ4.
  // 3. So does every file of CF:txn and CF:meta, flushed.
  stats_fixture_t f;
  f.load('a', 2000, 200);
  f.flush();
  REQUIRE(!f.compressions().empty());
  for (const std::string &c : f.compressions()) {
    CHECK(c == "LZ4");
  }
  f.compact();
  for (const std::string &c : f.compressions()) {
    CHECK(c == "LZ4");
  }
  sm1_internal::db_t *db = f.s()->db;
  for (rocksdb::ColumnFamilyHandle *cf : {db->cf_txn, db->cf_meta}) {
    REQUIRE(db->rdb->Flush(rocksdb::FlushOptions(), cf).ok());
    for (const std::string &c : f.compressions(cf)) {
      CHECK(c == "LZ4");
    }
  }
}

TEST_CASE("a store's data blocks carry a hash index") {
  // Verify a store CF writes its data blocks with a hash index, which
  // a Get looks its key up in.
  // 1. Load a few short rows and flush: one file of one data block,
  //    at the start of the file.
  // 2. Read the block's last word, its restart count: its top bit
  //    marks a block with a hash index.
  stats_fixture_t f;
  f.load('a', 20, 10);
  f.flush();
  CHECK(0 != (f.sole_block_restarts() & 0x80000000u));
}

TEST_CASE("a store's data blocks restart every store_restart_interval") {
  // Verify a store CF writes a restart point every
  // store_restart_interval entries of a data block, not RocksDB's 16.
  // 1. Load 20 short rows and flush: one file of one data block.
  // 2. The block's restart count, its last word less the hash index's
  //    bit, is its entries over store_restart_interval, rounded up.
  stats_fixture_t f;
  f.load('a', 20, 10);
  f.flush();
  uint64_t n = f.sole_block_entries();
  REQUIRE(n >= 20);
  CHECK((n + sm1_internal::store_restart_interval - 1) /
            sm1_internal::store_restart_interval ==
        (f.sole_block_restarts() & 0x7fffffffu));
}

TEST_CASE("a store's index blocks restart every "
          "store_index_restart_interval") {
  // Verify a store CF writes a restart point every
  // store_index_restart_interval entries of an index block, not at each
  // entry, as RocksDB does, and finds its rows by such an index
  // (ISSUE.md 2.23).
  // 1. Load about 450 KB of rows and flush: each file has the interval.
  // 2. So has each file after compacting into the bottom level.
  // 3. Each row is read by its key.
  stats_fixture_t f;
  f.load('a', 2000, 200);
  f.flush();
  const uint64_t want = sm1_internal::store_index_restart_interval;
  REQUIRE(want > 1);
  REQUIRE(!f.index_restart_intervals().empty());
  for (uint64_t n : f.index_restart_intervals()) {
    CHECK(want == n);
  }
  f.compact();
  for (uint64_t n : f.index_restart_intervals()) {
    CHECK(want == n);
  }
  CHECK(2000 == f.rows_read('a', 2000));
}

TEST_CASE("a store's blocks are store_block_size") {
  // Verify a store CF writes blocks of store_block_size, not
  // RocksDB's 4 KB.
  // 1. Load about 450 KB of rows and flush the store.
  // 2. Every file's mean block is over three quarters of
  //    store_block_size, which 4 KB blocks are not.
  // 3. So is every file's after compacting into the bottom level.
  stats_fixture_t f;
  f.load('a', 2000, 200);
  f.flush();
  REQUIRE(!f.mean_block_sizes().empty());
  for (uint64_t n : f.mean_block_sizes()) {
    CHECK(n > sm1_internal::store_block_size * 3 / 4);
  }
  f.compact();
  for (uint64_t n : f.mean_block_sizes()) {
    CHECK(n > sm1_internal::store_block_size * 3 / 4);
  }
}
