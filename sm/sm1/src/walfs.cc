/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * walfs.cc -- a file system for RocksDB that gives a new write-ahead
 * log its size before RocksDB writes it; see walfs.h.
 *
 * RocksDB appends to its log, so each commit's sync would also commit
 * the file's new size to the file system's journal; written over
 * zeros the file already has, the sync leaves the size alone, at a
 * fifth of the cost on ext4 (../DBMGR.md section 8.4). So no write
 * waits for those zeros, the next log is made ahead, as a spare a
 * thread zeroes, and a new log takes its place (section 2).
 *
 * The zeros, and so the zeroing thread, are for WSL only: a home's
 * first attach asks for them only on a WSL kernel, and only where the
 * probe finds a sync that grows a file the dearer (wal_prealloc,
 * src/env.cc). Elsewhere the log is reserved with fallocate()
 * (../DBMGR.md section 8.4). Its blocks stay unwritten, so a sync
 * still commits the journal when it first writes into one, but not for
 * the file's size.
 */
#include "walfs.h"

#include "sm0_arena.h"
#include "ty.h"

#include <fcntl.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include <rocksdb/file_system.h>

namespace sm1_internal {

namespace {

/* Whether fname names a write-ahead log: digits, then ".log". */
bool is_wal(const std::string &fname) {
  size_t slash = fname.rfind('/');
  std::string base =
      slash == std::string::npos ? fname : fname.substr(slash + 1);
  const std::string ext = ".log";
  if (base.size() <= ext.size() ||
      0 != base.compare(base.size() - ext.size(), ext.size(), ext)) {
    return false;
  }
  for (size_t i = 0; i < base.size() - ext.size(); i++) {
    if (base[i] < '0' || base[i] > '9') {
      return false;
    }
  }
  return true;
}

/*
 * Write bytes of zeros into fname, opened with flags, and sync them:
 * whether all of it was. A log left short grows as RocksDB writes it,
 * which costs a sync more, not a record.
 */
bool zero_fill(const std::string &fname, uint64_t bytes, int flags) {
  static const char zeros[1 << 20] = {};
  // A descriptor of our own: RocksDB's writes from offset 0 on its.
  int fd = open(fname.c_str(), O_WRONLY | O_CLOEXEC | flags, 0644);
  if (fd < 0) {
    return false;
  }
  uint64_t off = 0;
  while (off < bytes) {
    size_t n = bytes - off < sizeof(zeros) ? bytes - off : sizeof(zeros);
    ssize_t w = pwrite(fd, zeros, n, static_cast<off_t>(off));
    if (w <= 0) {
      break;
    }
    off += static_cast<uint64_t>(w);
  }
  // Make the size durable once, so no commit's sync must.
  bool ok = off == bytes && 0 == fdatasync(fd);
  close(fd);
  return ok;
}

/*
 * Allocate fname, a log just made, to bytes. A file system that
 * refuses leaves the log to grow, which costs a sync more, not a
 * record.
 */
void reserve(const std::string &fname, uint64_t bytes) {
  // A descriptor of our own: RocksDB's writes from offset 0 on its.
  int fd = open(fname.c_str(), O_WRONLY | O_CLOEXEC);
  if (fd < 0) {
    return;
  }
  // Mode 0 sets the size too; with KEEP_SIZE a sync would still
  // commit each append's new size.
  (void)fallocate(fd, 0, 0, static_cast<off_t>(bytes));
  close(fd);
}

/* RocksDB's default file system, its new logs given their size. */
class walfs_t : public rocksdb::FileSystemWrapper {
public:
  /* Wrap target, giving each new log prealloc_bytes by fill. */
  walfs_t(const std::shared_ptr<rocksdb::FileSystem> &target,
          uint64_t prealloc_bytes, wal_fill_t fill)
      : FileSystemWrapper(target), m_prealloc_bytes(prealloc_bytes),
        m_fill(fill) {}

  /* The name RocksDB knows this file system by. */
  static const char *kClassName() { return "SmWalFileSystem"; }

  /* The name RocksDB knows this file system by. */
  const char *Name() const override { return kClassName(); }

  /* Wait for the spare's thread, and remove what it made. */
  ~walfs_t() override {
    std::string spare = take_spare();
    if (!spare.empty()) {
      unlink(spare.c_str());
    }
  }

  /*
   * Make the file. A log is reserved; or else is taken from the spare,
   * or zero-filled here.
   */
  rocksdb::IOStatus
  NewWritableFile(const std::string &fname, const rocksdb::FileOptions &opts,
                  std::unique_ptr<rocksdb::FSWritableFile> *result,
                  rocksdb::IODebugContext *dbg) override {
    if (!is_wal(fname)) {
      return target()->NewWritableFile(fname, opts, result, dbg);
    }
    if (wal_fill_t::reserve == m_fill) {
      rocksdb::IOStatus s = target()->NewWritableFile(fname, opts, result, dbg);
      if (s.ok()) {
        reserve(fname, m_prealloc_bytes);
      }
      return s;
    }
    std::string spare = take_spare();
    if (!spare.empty()) {
      // Renamed to fname and opened untruncated: RocksDB writes from
      // offset 0 over the zeros.
      rocksdb::IOStatus s =
          target()->ReuseWritableFile(fname, spare, opts, result, dbg);
      if (s.ok()) {
        make_spare(fname);
        return s;
      }
      // Its database dropped, say: make the log the long way.
      unlink(spare.c_str());
    }
    rocksdb::IOStatus s = target()->NewWritableFile(fname, opts, result, dbg);
    if (s.ok()) {
      (void)zero_fill(fname, m_prealloc_bytes, 0);
      make_spare(fname);
    }
    return s;
  }

private:
  /* The finished spare's path, waiting for one being made; or empty. */
  std::string take_spare() {
    std::lock_guard<std::mutex> guard(m_mutex);
    if (!m_zeroing) {
      return {};
    }
    // Waits at most what zeroing the log here would.
    pthread_join(m_zeroer, nullptr);
    m_zeroing = false;
    return m_spare_ok ? m_spare : std::string();
  }

  /*
   * Start zeroing a spare beside log, a log just made.
   * 1. If log is its directory's first log since the open, remove what
   *    a crash left there, and start no spare: a database that never
   *    switches logs writes no second 64 MB.
   * 2. Else start a thread that zeroes the spare. With no thread to be
   *    had, the next log is zeroed in place.
   * The thread runs only under this file system: on WSL alone.
   */
  void make_spare(const std::string &log) {
    size_t slash = log.rfind('/');
    std::string dir = slash == std::string::npos ? "." : log.substr(0, slash);
    std::string path = dir + "/" + wal_spare_name;
    std::lock_guard<std::mutex> guard(m_mutex);
    if (m_dirs.insert(dir).second) {
      unlink(path.c_str());
      return;
    }
    if (m_zeroing) {
      return;
    }
    m_spare = path;
    m_spare_ok = false;
    // On a thread of its own: 64 MB and a sync are what no write
    // should wait for. pthread_create fails with a code, not a throw,
    // in this RocksDB callback (sm/CODE.md section 5).
    m_zeroing = 0 == pthread_create(&m_zeroer, nullptr, zero_main, this);
  }

  /* The spare's thread: zero m_spare, set before it started. */
  static void *zero_main(void *arg) {
    walfs_t *fs = static_cast<walfs_t *>(arg);
    // ty on this thread allocates from an arena of the thread, which the
    // thread's end frees.
    sm0::arena_t arena;
    static thread_local sm0::arena_t *t_arena;
    t_arena = &arena;
    // ty keeps its functions per thread, so each thread sets its own.
    ty_set_alloc(
        [](size_t n) -> void * { return t_arena->alloc((n + 7) & ~(size_t)7); },
        [](void *) {});
    fs->m_spare_ok =
        zero_fill(fs->m_spare, fs->m_prealloc_bytes, O_CREAT | O_TRUNC);
    return nullptr;
  }

  uint64_t m_prealloc_bytes;
  wal_fill_t m_fill;
  std::mutex m_mutex;           /* guards all below, but m_spare_ok */
  pthread_t m_zeroer;           /* the spare's, joined to take it */
  bool m_zeroing = false;       /* whether m_zeroer is yet to be joined */
  std::string m_spare;          /* the spare's path; fixed while zeroing */
  bool m_spare_ok = false;      /* written by m_zeroer, read after join */
  std::set<std::string> m_dirs; /* directories that have had a log */
};

/* Monotonic microseconds. */
double now_us() {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

/* The median of v, which is not empty. */
double median(std::vector<double> v) {
  std::sort(v.begin(), v.end());
  return v[v.size() / 2];
}

} // namespace

/* Time append and overwrite syncs in a scratch file; see walfs.h. */
int wal_probe(const std::string &dir, double *append_us, double *overwrite_us) {
  const int rounds = 8;
  const char rec[100] = {};
  std::string path = dir + "/sm_walprobe";
  // A file of our own, gone however the probe ends.
  int fd = open(path.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
  if (fd < 0) {
    return -1;
  }
  std::vector<double> append, overwrite;
  bool ok = true;
  // Appends: each sync grows the file.
  for (int i = 0; ok && i < rounds; i++) {
    double t = now_us();
    ok = write(fd, rec, sizeof(rec)) == sizeof(rec) && fdatasync(fd) == 0;
    append.push_back(now_us() - t);
  }
  // Overwrites of the same bytes: each sync leaves its size alone.
  for (int i = 0; ok && i < rounds; i++) {
    double t = now_us();
    ok = pwrite(fd, rec, sizeof(rec), static_cast<off_t>(i) * sizeof(rec)) ==
             sizeof(rec) &&
         fdatasync(fd) == 0;
    overwrite.push_back(now_us() - t);
  }
  close(fd);
  unlink(path.c_str());
  if (!ok) {
    return -1;
  }
  *append_us = median(append);
  *overwrite_us = median(overwrite);
  return 0;
}

/* Whether release names Microsoft, in either case; see walfs.h. */
bool wal_release_is_wsl(const std::string &release) {
  std::string lower(release);
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  return lower.find("microsoft") != std::string::npos;
}

/* What a test says the kernel is: -1 for ask it; see walfs.h. */
std::atomic<int> g_wsl_for_test{-1};

/* Set the answer of wal_on_wsl() for a test; see walfs.h. */
void wal_set_wsl_for_test(int answer) {
  g_wsl_for_test.store(answer, std::memory_order_relaxed);
}

/* Whether this kernel is WSL's; see walfs.h. */
bool wal_on_wsl() {
  int forced = g_wsl_for_test.load(std::memory_order_relaxed);
  if (forced >= 0) {
    return forced != 0;
  }
  // WSL's kernels name themselves here, in both of its versions.
  char buf[256];
  int fd = open("/proc/sys/kernel/osrelease", O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return false;
  }
  ssize_t n = read(fd, buf, sizeof(buf));
  close(fd);
  return n > 0 && wal_release_is_wsl(std::string(buf, static_cast<size_t>(n)));
}

/* Zero-fill when growing a file makes a sync half again as dear. */
bool wal_prealloc_pays(double append_us, double overwrite_us) {
  return overwrite_us > 0 && append_us >= 1.5 * overwrite_us;
}

/* An Env over the default file system, new logs given their size. */
std::unique_ptr<rocksdb::Env> walfs_env(uint64_t prealloc_bytes,
                                        wal_fill_t fill) {
  return rocksdb::NewCompositeEnv(std::make_shared<walfs_t>(
      rocksdb::FileSystem::Default(), prealloc_bytes, fill));
}

} // namespace sm1_internal
