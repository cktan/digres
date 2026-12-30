/*
 * What RocksDB's MultiGet costs a row, with no sm: rows at scattered
 * keys, all in the block cache, from a store opened as sm1 opens one
 * (store_cf_options() of sm/sm1/src/db.cc), one setting changed at a
 * time (ISSUE.md 2.23).
 *
 * Build, from the top of the repository:
 *   g++ -O3 -DNDEBUG -std=c++20 -fno-rtti -Iext/rocksdb-11.13.2/include \
 *     -Ism/sm1/src -Ism/sm1/include -Ism/sm0/include \
 *     bench/micro/rocksdb-multiget.cc sm/sm1/src/version.cc \
 *     ext/rocksdb-11.13.2/release/librocksdb.a \
 *     -lsnappy -llz4 -lzstd -lz -lbz2 -lpthread \
 *     -o bench/build/rocksdb-multiget
 * Run:
 *   bench/build/rocksdb-multiget DIR ROWS THREADS SETTINGS...
 * SETTINGS is "base", or a list as bs=32,ri=8 of:
 *   bs     KB of a data block (16)
 *   ri     entries of a restart interval (4)
 *   hash   1: a hash index in each data block (1)
 *   bloom  bits a key of the filter, 0 for none (10)
 *   cmp    1: RocksDB's bytewise comparator, not sm1's (0)
 *   iri    entries of an index block's restart interval (1)
 *   parts  1: a partitioned index (0)
 *   fv     the format version (7)
 *   search 1: interpolation search of the index; needs cmp=1 (0)
 *   file   thousands of rows of a file (400, of about 64 MB)
 *   cache  0: HyperClock, growing; 1: HyperClock, fixed; 2: LRU (0)
 * It prints ns a row, for batches of 1, 8, 32 and 100 keys: the
 * median of 5 rounds. Each settings' store is made, and then removed.
 */
#include <rocksdb/advanced_cache.h>
#include <rocksdb/cache.h>
#include <rocksdb/db.h>
#include <rocksdb/filter_policy.h>
#include <rocksdb/sst_file_writer.h>
#include <rocksdb/table.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "version.h"

using settings_t = std::map<std::string, int>;

/* Exit with what's status if it failed. */
static void check(const rocksdb::Status &s, const char *what) {
  if (!s.ok()) {
    fprintf(stderr, "%s: %s\n", what, s.ToString().c_str());
    exit(1);
  }
}

/* The key of row id: a current key's class, a relid, and an int8. */
static std::string key_of(uint64_t id) {
  std::string k(1, sm1_internal::key_class_current);
  for (int i = 3; i >= 0; i--) {
    k.push_back(static_cast<char>(16400u >> (8 * i)));
  }
  id ^= 1ull << 63;
  for (int i = 7; i >= 0; i--) {
    k.push_back(static_cast<char>(id >> (8 * i)));
  }
  return k;
}

/* Parse "a=1,b=2" over the defaults; exit on a name that is not one. */
static settings_t parse(const std::string &spec) {
  settings_t v = {{"bs", 16},   {"ri", 4},  {"hash", 1},  {"bloom", 10},
                  {"cmp", 0},   {"iri", 1}, {"parts", 0}, {"fv", 7},
                  {"search", 0}, {"cache", 0}, {"file", 400}};
  for (size_t at = 0; spec != "base" && at < spec.size();) {
    const size_t end = std::min(spec.find(',', at), spec.size());
    const size_t eq = spec.find('=', at);
    if (eq >= end || !v.count(spec.substr(at, eq - at))) {
      fprintf(stderr, "bad settings: %s\n", spec.c_str());
      exit(2);
    }
    v[spec.substr(at, eq - at)] = atoi(spec.c_str() + eq + 1);
    at = end + 1;
  }
  return v;
}

/* The options of a store of sm1, but for v's settings. */
static rocksdb::Options options_of(const settings_t &v) {
  using bbto_t = rocksdb::BlockBasedTableOptions;
  rocksdb::Options o;
  o.create_if_missing = true;
  o.compression = rocksdb::kLZ4Compression;
  o.comparator = v.at("cmp") ? rocksdb::BytewiseComparator()
                             : sm1_internal::version_comparator();
  o.prefix_extractor = sm1_internal::version_prefix_extractor();
  bbto_t t;
  const size_t cap = 6ull << 30;
  if (2 == v.at("cache")) {
    t.block_cache = rocksdb::NewLRUCache(cap);
  } else {
    t.block_cache = rocksdb::HyperClockCacheOptions(
                        cap, v.at("cache") ? v.at("bs") << 10 : 0)
                        .MakeSharedCache();
  }
  t.block_size = static_cast<size_t>(v.at("bs")) << 10;
  t.data_block_index_type = v.at("hash") ? bbto_t::kDataBlockBinaryAndHash
                                         : bbto_t::kDataBlockBinarySearch;
  t.block_restart_interval = v.at("ri");
  t.index_block_restart_interval = v.at("iri");
  if (v.at("bloom")) {
    t.filter_policy.reset(rocksdb::NewBloomFilterPolicy(v.at("bloom")));
  }
  t.whole_key_filtering = false;
  t.format_version = v.at("fv");
  if (v.at("parts")) {
    t.index_type = bbto_t::kTwoLevelIndexSearch;
  }
  if (v.at("search")) {
    t.index_block_search_type = bbto_t::kInterpolation;
  }
  o.table_factory.reset(rocksdb::NewBlockBasedTableFactory(t));
  return o;
}

/*
 * Make the store: files of per_file rows in key order, written by 4 threads, and
 * ingested, so that it is one sorted run.
 */
static void load(rocksdb::DB *db, const rocksdb::Options &o,
                 const std::string &dir, uint64_t rows, uint64_t per_file) {
  const uint64_t files = (rows + per_file - 1) / per_file;
  std::vector<std::string> paths(files);
  std::vector<std::thread> threads;
  for (uint64_t t = 0; t < 4; t++) {
    threads.emplace_back([&, t] {
      std::mt19937_64 rng(t);
      std::string row(150, 0);
      for (uint64_t f = t; f < files; f += 4) {
        rocksdb::SstFileWriter w(rocksdb::EnvOptions(), o);
        paths[f] = dir + "/load" + std::to_string(f);
        check(w.Open(paths[f]), "open a file");
        for (uint64_t id = f * per_file;
             id < std::min(rows, (f + 1) * per_file); id++) {
          for (char &c : row) {
            c = "0123456789abcdef"[rng() & 15];
          }
          check(w.Put(key_of(id), row), "write a row");
        }
        check(w.Finish(), "finish a file");
      }
    });
  }
  for (std::thread &t : threads) {
    t.join();
  }
  rocksdb::IngestExternalFileOptions io;
  io.move_files = true;
  check(db->IngestExternalFile(paths, io), "ingest");
}

/* Read n keys drawn at random, batch at a time; the ns a row took. */
static double read_rows(rocksdb::DB *db, uint64_t rows, size_t n, size_t batch,
                        uint64_t seed) {
  std::mt19937_64 rng(seed);
  std::vector<std::string> keys(n);
  for (std::string &k : keys) {
    k = key_of(rng() % rows);
  }
  std::vector<rocksdb::Slice> slices(keys.begin(), keys.end());
  std::vector<rocksdb::PinnableSlice> got(batch);
  std::vector<rocksdb::Status> status(batch);
  const rocksdb::ReadOptions ro;
  uint64_t sum = 0;
  const auto t0 = std::chrono::steady_clock::now();
  for (size_t at = 0; at + batch <= n; at += batch) {
    db->MultiGet(ro, db->DefaultColumnFamily(), batch, &slices[at], got.data(),
                 status.data(), false);
    for (size_t i = 0; i < batch; i++) {
      check(status[i], "read a row");
      sum += got[i][got[i].size() / 2];
      got[i].Reset();
    }
  }
  const std::chrono::duration<double, std::nano> d =
      std::chrono::steady_clock::now() - t0;
  if (0 == sum) {
    exit(3);
  }
  return d.count() / static_cast<double>(n / batch * batch);
}

/* Load, warm and time one store. */
static void run(const std::string &dir, uint64_t rows, int threads,
                const std::string &spec) {
  const rocksdb::Options o = options_of(parse(spec));
  check(rocksdb::DestroyDB(dir, o), "remove the store");
  std::unique_ptr<rocksdb::DB> db;
  check(rocksdb::DB::Open(o, dir, &db), "open");
  load(db.get(), o, dir, rows, parse(spec).at("file") * 1000ull);
  // Every block into the cache.
  {
    rocksdb::ReadOptions ro;
    ro.total_order_seek = true;
    std::unique_ptr<rocksdb::Iterator> it(db->NewIterator(ro));
    uint64_t n = 0;
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      n++;
    }
    if (n != rows) {
      fprintf(stderr, "%s: %llu rows\n", spec.c_str(), (unsigned long long)n);
      exit(1);
    }
  }
  uint64_t index = 0;
  db->GetIntProperty("rocksdb.estimate-table-readers-mem", &index);
  printf("%-28s", spec.c_str());
  for (size_t batch : {1, 8, 32, 100}) {
    std::vector<double> rounds;
    for (int r = 0; r < 5; r++) {
      std::vector<double> ns(threads);
      std::vector<std::thread> ts;
      for (int t = 0; t < threads; t++) {
        ts.emplace_back([&, t] {
          ns[t] = read_rows(db.get(), rows, 100000, batch, r * 100 + t + 1);
        });
      }
      double all = 0;
      for (int t = 0; t < threads; t++) {
        ts[t].join();
        all += ns[t] / threads;
      }
      rounds.push_back(all);
    }
    std::sort(rounds.begin(), rounds.end());
    printf(" %6.0f", rounds[2]);
    fflush(stdout);
  }
  printf("  %5.0f MB cache %4.0f MB readers\n",
         o.table_factory->GetOptions<rocksdb::BlockBasedTableOptions>()
                 ->block_cache->GetUsage() /
             1e6,
         index / 1e6);
  db.reset();
  check(rocksdb::DestroyDB(dir, o), "remove the store");
}

/* Time each of the settings named. */
int main(int argc, char **argv) {
  if (argc < 5) {
    fprintf(stderr, "usage: %s DIR ROWS THREADS SETTINGS...\n", argv[0]);
    return 2;
  }
  printf("%-28s %6s %6s %6s %6s  (ns a row, by keys in a batch)\n",
         "settings", "1", "8", "32", "100");
  for (int i = 4; i < argc; i++) {
    run(argv[1], strtoull(argv[2], nullptr, 10), atoi(argv[3]), argv[i]);
  }
  return 0;
}
