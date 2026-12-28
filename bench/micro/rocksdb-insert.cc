/*
 * What a digres insert-and-commit costs in RocksDB alone, with no sm:
 * put(row), put(commit record), sync the log.
 *
 * Build, from the top of the repository:
 *   g++ -O3 -DNDEBUG -std=c++20 -fno-rtti -Iext/rocksdb-11.13.2/include \
 *     bench/micro/rocksdb-insert.cc ext/rocksdb-11.13.2/release/librocksdb.a \
 *     -lsnappy -llz4 -lzstd -lz -lbz2 -lpthread -o bench/build/rocksdb-insert
 * Run:
 *   bench/build/rocksdb-insert DIR THREADS SECONDS SYNC ZSTD WRITES [LOG]
 * SYNC 0 syncs nothing; 1 writes the commit record with
 * WriteOptions.sync; 2 writes it unsynced and calls FlushWAL(true),
 * as sm1 does. ZSTD 1 compresses the log, and WRITES 1 puts both
 * records in one batch (sm1 makes 2). LOG 0 is RocksDB's growing
 * log, 1 preallocates it with fallocate(), 2 reuses old logs.
 */
#include <fcntl.h>
#include <rocksdb/db.h>
#include <rocksdb/env.h>
#include <rocksdb/file_system.h>
#include <rocksdb/write_batch.h>
#include <sys/resource.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <thread>
#include <vector>

/* Exit with what's status if it failed. */
static void check(const rocksdb::Status &s, const char *what) {
  if (!s.ok()) {
    fprintf(stderr, "%s: %s\n", what, s.ToString().c_str());
    exit(1);
  }
}

/* Write back everything dirty, so it does not slow the timed run. */
static void sync_file_system() { ::sync(); }

/* Append v to out, big-endian, in n bytes. */
static void put_be(std::string &out, uint64_t v, int n) {
  for (int i = n - 1; i >= 0; i--) {
    out.push_back(static_cast<char>(v >> (8 * i)));
  }
}

/* The process's CPU time so far, user and system, in microseconds. */
static double cpu_us() {
  rusage u;
  getrusage(RUSAGE_SELF, &u);
  return (u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1e6 + u.ru_utime.tv_usec +
         u.ru_stime.tv_usec;
}

/*
 * A log file that RocksDB does not preallocate, so that Close() does
 * not truncate it and a reused log keeps its length.
 */
class keep_file_t : public rocksdb::FSWritableFileOwnerWrapper {
public:
  using rocksdb::FSWritableFileOwnerWrapper::FSWritableFileOwnerWrapper;
  /* Ignore the preallocation block size. */
  void SetPreallocationBlockSize(size_t) override {}
  /* Preallocate nothing before a write. */
  void PrepareWrite(size_t, size_t, const rocksdb::IOOptions &,
                    rocksdb::IODebugContext *) override {}
};

/* The file system that changes how log files are made. */
class log_fs_t : public rocksdb::FileSystemWrapper {
public:
  /* Wrap base; mode is the LOG argument. */
  log_fs_t(const std::shared_ptr<rocksdb::FileSystem> &base, int mode)
      : rocksdb::FileSystemWrapper(base), m_mode(mode) {}
  /* The wrapper's name. */
  const char *Name() const override { return "log_fs"; }
  /* Make a file; preallocate or wrap it if it is a log. */
  rocksdb::IOStatus
  NewWritableFile(const std::string &name, const rocksdb::FileOptions &o,
                  std::unique_ptr<rocksdb::FSWritableFile> *f,
                  rocksdb::IODebugContext *dbg) override {
    auto s = target()->NewWritableFile(name, o, f, dbg);
    if (s.ok() && name.ends_with(".log")) {
      if (m_mode == 1) {
        // Set the file's size now, with unwritten extents.
        int fd = open(name.c_str(), O_WRONLY | O_CLOEXEC);
        if (fd < 0 || fallocate(fd, 0, 0, 64 << 20) != 0) {
          perror("fallocate");
          exit(1);
        }
        close(fd);
      }
      *f = std::make_unique<keep_file_t>(std::move(*f));
    }
    return s;
  }
  /* Wrap a reused log too. */
  rocksdb::IOStatus
  ReuseWritableFile(const std::string &name, const std::string &old_name,
                    const rocksdb::FileOptions &o,
                    std::unique_ptr<rocksdb::FSWritableFile> *f,
                    rocksdb::IODebugContext *dbg) override {
    auto s = target()->ReuseWritableFile(name, old_name, o, f, dbg);
    if (s.ok()) {
      *f = std::make_unique<keep_file_t>(std::move(*f));
    }
    return s;
  }

private:
  int m_mode;
};

/* The file system's journal commits so far, or 0 if not readable. */
static long journal_commits() {
  long n = 0;
  if (FILE *f = fopen("/proc/fs/jbd2/nvme0n1p1-8/info", "r")) {
    if (fscanf(f, "%ld", &n) != 1) {
      n = 0;
    }
    fclose(f);
  }
  return n;
}

/* Open a fresh database, run the transactions, print one line. */
int main(int argc, char **argv) {
  if (argc != 7 && argc != 8) {
    fprintf(stderr, "usage: %s DIR THREADS SECONDS SYNC ZSTD WRITES [LOG]\n",
            argv[0]);
    return 1;
  }
  const std::string dir = argv[1];
  const int threads = atoi(argv[2]), seconds = atoi(argv[3]);
  const int sync = atoi(argv[4]);
  const bool zstd = atoi(argv[5]);
  const int writes = atoi(argv[6]);
  const int log_mode = argc == 8 ? atoi(argv[7]) : 0;

  rocksdb::Options opt;
  opt.create_if_missing = true;
  opt.create_missing_column_families = true;
  opt.wal_compression = zstd ? rocksdb::kZSTD : rocksdb::kNoCompression;
  std::unique_ptr<rocksdb::Env> env;
  if (log_mode != 0) {
    env = rocksdb::NewCompositeEnv(std::make_shared<log_fs_t>(
        rocksdb::FileSystem::Default(), log_mode));
    opt.env = env.get();
  }
  if (log_mode == 2) {
    opt.recycle_log_file_num = 4;
  }
  // Start from nothing.
  check(rocksdb::DestroyDB(dir, opt), "destroy");
  // As in sm1: rows and commit records in column families of their own.
  std::vector<rocksdb::ColumnFamilyDescriptor> cfs = {
      {rocksdb::kDefaultColumnFamilyName, opt}, {"rows", opt}, {"meta", opt}};
  std::vector<rocksdb::ColumnFamilyHandle *> h;
  rocksdb::DB *db = nullptr;
  std::unique_ptr<rocksdb::DB> owner;
  // Open the database, which takes its file lock.
  check(rocksdb::DB::Open(opt, dir, cfs, &h, &owner), "open");
  db = owner.get();

  if (log_mode == 2) {
    // Make logs of 32 MB and flush, so that later logs reuse them.
    // Random bytes, which the log's zstd cannot shrink.
    std::string fill(1000, '\0');
    std::mt19937 rng(1);
    for (char &c : fill) {
      c = static_cast<char>(rng());
    }
    for (int round = 0; round < 6; round++) {
      for (int i = 0; i < 32 * 1024; i++) {
        std::string k("f");
        put_be(k, round * 100000 + i, 8);
        for (char &c : fill) {
          c = static_cast<char>(rng());
        }
        check(db->Put(rocksdb::WriteOptions(), h[1], k, fill), "fill");
      }
      // Flush every column family, which makes the log obsolete.
      check(db->Flush(rocksdb::FlushOptions(), h), "flush");
    }
    // Let the flushes' writeback finish.
    sync_file_system();
  }

  std::atomic<uint64_t> next{1}, done{0};
  std::atomic<bool> stop{false};
  /* One client: put a row, then its commit record, until told to stop. */
  auto client = [&]() {
    rocksdb::WriteOptions plain, commit;
    commit.sync = sync == 1;
    while (!stop.load(std::memory_order_relaxed)) {
      const uint64_t id = next.fetch_add(1);
      // The row: a class byte and _id; a 29-byte version header, a tuple.
      std::string key("c"), val;
      put_be(key, id, 8);
      val.push_back(0);
      put_be(val, id, 8);  // xid
      put_be(val, id, 8);  // wts
      put_be(val, 1, 4);   // seq
      put_be(val, 0, 8);   // prev
      for (uint64_t col : {uint64_t{1}, uint64_t{1}, id * 2654435761u % 10000000,
                           uint64_t{1}}) {
        put_be(val, col, 4);  // tid, bid, aid, delta
      }
      put_be(val, 845000000000000ull + id * 37, 8);  // mtime
      val.append(16, '\0');  // the tuple's header and null filler
      // The commit record: the xid; a state, commit_ts and a time.
      std::string ckey, cval(1, 1);
      put_be(ckey, id, 8);
      put_be(cval, id + 1, 8);
      put_be(cval, 845000000000000ull + id * 37, 8);
      if (writes == 2) {
        check(db->Put(plain, h[1], key, val), "put row");
        check(db->Put(commit, h[2], ckey, cval), "put commit");
      } else {
        rocksdb::WriteBatch b;
        check(b.Put(h[1], key, val), "batch row");
        check(b.Put(h[2], ckey, cval), "batch commit");
        check(db->Write(commit, &b), "write");
      }
      if (sync == 2) {
        // Sync the log past both records: the commit point.
        check(db->FlushWAL(true), "sync");
      }
      done.fetch_add(1, std::memory_order_relaxed);
    }
  };
  std::vector<std::thread> team;
  const long commits0 = journal_commits();
  const double cpu0 = cpu_us();
  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < threads; i++) {
    team.emplace_back(client);
  }
  std::this_thread::sleep_for(std::chrono::seconds(seconds));
  stop = true;
  for (auto &t : team) {
    t.join();
  }
  const double wall = std::chrono::duration<double>(
                          std::chrono::steady_clock::now() - t0)
                          .count();
  const double cpu = cpu_us() - cpu0;
  const long commits = journal_commits() - commits0;
  printf("log %d threads %d sync %d zstd %d writes %d tps %.0f latency %.1f us"
         " cpu %.1f us journal_commits/s %.0f\n",
         log_mode, threads, sync, zstd, writes, done / wall,
         wall * 1e6 * threads / done, cpu / done, commits / wall);
  for (auto *c : h) {
    check(db->DestroyColumnFamilyHandle(c), "close cf");
  }
  // Close the database before env goes.
  owner.reset();
  return 0;
}
