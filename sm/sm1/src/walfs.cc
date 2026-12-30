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
 * Every log is zeroed on WSL only: a home's first attach asks for it
 * only on a WSL kernel, and only where the probe finds a sync that grows
 * a file the dearer (wal_prealloc, src/env.cc). Elsewhere a log is
 * reserved with fallocate() (../DBMGR.md section 8.4). Its blocks stay
 * unwritten, so a sync still commits the journal when it first writes
 * into one, but not for the file's size. While such a log is synced
 * often, by commits, the next one is zeroed ahead after all
 * (counted_log_t).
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
 * which costs a sync more, not a record. With gently, sync each 1 MB and
 * pause after it: one sync of it all would hold up every commit meanwhile.
 * Once *stop is set, if stop is given, end within 1 MB: not all of it was.
 */
bool zero_fill(const std::string &fname, uint64_t bytes, int flags, bool gently,
               const std::atomic<bool> *stop) {
  static const char zeros[1 << 20] = {};
  // A descriptor of our own: RocksDB's writes from offset 0 on its.
  int fd = open(fname.c_str(), O_WRONLY | O_CLOEXEC | flags, 0644);
  if (fd < 0) {
    return false;
  }
  uint64_t off = 0;
  while (off < bytes) {
    if (stop && stop->load(std::memory_order_relaxed)) {
      // Nobody takes the file now: a last sync would be for nothing.
      close(fd);
      return false;
    }
    size_t n = bytes - off < sizeof(zeros) ? bytes - off : sizeof(zeros);
    ssize_t w = pwrite(fd, zeros, n, static_cast<off_t>(off));
    if (w <= 0) {
      break;
    }
    off += static_cast<uint64_t>(w);
    if (gently) {
      if (0 != fdatasync(fd)) {
        // A later sync may not report the error again.
        close(fd);
        return false;
      }
      usleep(wal_zero_pause_us);
    }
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

class walfs_t;

/*
 * A log, off WSL, that asks for a zeroed spare once commits sync it often.
 * 1. Count its syncs, and the bytes written between them.
 * 2. At every wal_often_syncs syncs, look at the bytes since the last look.
 *    If they are wal_small_sync_bytes a sync or less, start the spare, and
 *    count no more.
 * A load syncs seldom, or much at a time: the journal is then a small part
 * of a sync, and zeros would double what the load writes.
 */
class counted_log_t : public rocksdb::FSWritableFileOwnerWrapper {
public:
  /* Wrap file, the log at path, made by fs, which outlives it. */
  counted_log_t(std::unique_ptr<rocksdb::FSWritableFile> &&file,
                const std::string &path, walfs_t *fs)
      : FSWritableFileOwnerWrapper(std::move(file)), m_path(path), m_fs(fs) {}

  /* Append, counting the bytes. */
  rocksdb::IOStatus Append(const rocksdb::Slice &data,
                           const rocksdb::IOOptions &opts,
                           rocksdb::IODebugContext *dbg) override {
    m_bytes.fetch_add(data.size(), std::memory_order_relaxed);
    return target()->Append(data, opts, dbg);
  }

  /* The same, with a checksum of data. */
  rocksdb::IOStatus Append(const rocksdb::Slice &data,
                           const rocksdb::IOOptions &opts,
                           const rocksdb::DataVerificationInfo &info,
                           rocksdb::IODebugContext *dbg) override {
    m_bytes.fetch_add(data.size(), std::memory_order_relaxed);
    return target()->Append(data, opts, info, dbg);
  }

  /* Sync, and count it. */
  rocksdb::IOStatus Sync(const rocksdb::IOOptions &opts,
                         rocksdb::IODebugContext *dbg) override {
    rocksdb::IOStatus s = target()->Sync(opts, dbg);
    count_sync();
    return s;
  }

  /* Sync with the file's metadata, and count it. */
  rocksdb::IOStatus Fsync(const rocksdb::IOOptions &opts,
                          rocksdb::IODebugContext *dbg) override {
    rocksdb::IOStatus s = target()->Fsync(opts, dbg);
    count_sync();
    return s;
  }

private:
  /* Count a sync, and start the spare if there are many small ones. */
  void count_sync();

  std::string m_path;
  walfs_t *m_fs;
  /* Atomic: RocksDB syncs a log while another thread appends to it. */
  std::atomic<uint64_t> m_bytes{0};
  std::atomic<uint64_t> m_syncs{0};
  std::atomic<uint64_t> m_mark{0}; /* m_bytes at the last look */
  std::atomic<bool> m_asked{false};
};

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

  /* Stop the spare's thread, and remove what it made. */
  ~walfs_t() override { drop_spare(nullptr); }

  /*
   * Make the file. A log takes the spare. With none, it is reserved, or
   * on WSL zero-filled here.
   */
  rocksdb::IOStatus
  NewWritableFile(const std::string &fname, const rocksdb::FileOptions &opts,
                  std::unique_ptr<rocksdb::FSWritableFile> *result,
                  rocksdb::IODebugContext *dbg) override {
    if (!is_wal(fname)) {
      return target()->NewWritableFile(fname, opts, result, dbg);
    }
    const bool reserved = wal_fill_t::reserve == m_fill;
    // Reserving is quicker than to wait for a spare not ready.
    std::string spare = take_spare(!reserved);
    if (!spare.empty()) {
      // Renamed to fname and opened untruncated: RocksDB writes from
      // offset 0 over the zeros.
      rocksdb::IOStatus s =
          target()->ReuseWritableFile(fname, spare, opts, result, dbg);
      if (s.ok()) {
        made_log(fname, result);
        return s;
      }
      // Its database dropped, say: make the log the long way.
      unlink(spare.c_str());
    }
    rocksdb::IOStatus s = target()->NewWritableFile(fname, opts, result, dbg);
    if (s.ok()) {
      if (reserved) {
        reserve(fname, m_prealloc_bytes);
      } else {
        (void)zero_fill(fname, m_prealloc_bytes, 0, false, nullptr);
      }
      made_log(fname, result);
    }
    return s;
  }

  /*
   * Start a thread that zeroes a spare beside log, unless there is one or
   * it is being made. With no thread to be had, the next log has none.
   */
  void make_spare(const std::string &log) {
    std::string path = dir_of(log) + "/" + wal_spare_name;
    std::lock_guard<std::mutex> guard(m_mutex);
    if (m_zeroing) {
      return;
    }
    m_spare = path;
    m_spare_ok = false;
    m_spare_done.store(false, std::memory_order_relaxed);
    // On a thread of its own: 64 MB and a sync are what no write
    // should wait for. pthread_create fails with a code, not a throw,
    // in this RocksDB callback (sm/CODE.md section 5).
    m_zeroing = 0 == pthread_create(&m_zeroer, nullptr, zero_main, this);
  }

  /*
   * Remove the spare, if it is in the directory *dir, or wherever it is if
   * dir is null, and forget *dir. One being made is stopped, not waited
   * for: that is 64 MB, with a pause after each 1 MB.
   */
  void drop_spare(const std::string *dir) {
    std::lock_guard<std::mutex> guard(m_mutex);
    if (dir) {
      m_dirs.erase(*dir);
    }
    if (!m_zeroing || (dir && dir_of(m_spare) != *dir)) {
      return;
    }
    m_stop.store(true, std::memory_order_relaxed);
    pthread_join(m_zeroer, nullptr);
    m_stop.store(false, std::memory_order_relaxed);
    m_zeroing = false;
    if (m_spare_ok) {
      // It was done; its thread removes one that is not.
      unlink(m_spare.c_str());
    }
  }

private:
  /* The directory of the file path. */
  static std::string dir_of(const std::string &path) {
    size_t slash = path.rfind('/');
    return slash == std::string::npos ? "." : path.substr(0, slash);
  }

  /*
   * What follows the making of log, whose file is *file.
   * 1. If it is its directory's first log since the open, remove the spare
   *    a crash left there.
   * 2. Else, on WSL, start the next spare: a database that never switches
   *    logs writes no second 64 MB.
   * 3. Off WSL, let the log's syncs say whether to start one.
   */
  void made_log(const std::string &log,
                std::unique_ptr<rocksdb::FSWritableFile> *file) {
    const std::string dir = dir_of(log);
    bool first = false;
    {
      std::lock_guard<std::mutex> guard(m_mutex);
      first = m_dirs.insert(dir).second;
      // Not one this process makes there for another log.
      if (first && !(m_zeroing && m_spare == dir + "/" + wal_spare_name)) {
        unlink((dir + "/" + wal_spare_name).c_str());
      }
    }
    if (wal_fill_t::reserve == m_fill) {
      *file = std::make_unique<counted_log_t>(std::move(*file), log, this);
    } else if (!first) {
      make_spare(log);
    }
  }

  /*
   * The finished spare's path, or empty. With wait, wait for one being
   * made; without, leave it for a later log.
   */
  std::string take_spare(bool wait) {
    std::lock_guard<std::mutex> guard(m_mutex);
    if (!m_zeroing ||
        (!wait && !m_spare_done.load(std::memory_order_acquire))) {
      return {};
    }
    // Waits at most what zeroing the log here would.
    pthread_join(m_zeroer, nullptr);
    m_zeroing = false;
    return m_spare_ok ? m_spare : std::string();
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
    // Off WSL no log waits for the spare, and commits run meanwhile.
    fs->m_spare_ok =
        zero_fill(fs->m_spare, fs->m_prealloc_bytes, O_CREAT | O_TRUNC,
                  wal_fill_t::reserve == fs->m_fill, &fs->m_stop);
    if (!fs->m_spare_ok) {
      // The disk is full, say, or it was stopped: give back what it took.
      unlink(fs->m_spare.c_str());
    }
    fs->m_spare_done.store(true, std::memory_order_release);
    return nullptr;
  }

  uint64_t m_prealloc_bytes;
  wal_fill_t m_fill;
  std::mutex m_mutex;      /* guards all below, but m_spare_ok, atomics */
  pthread_t m_zeroer;      /* the spare's, joined to take it */
  bool m_zeroing = false;  /* whether m_zeroer is yet to be joined */
  std::string m_spare;     /* the spare's path; fixed while zeroing */
  bool m_spare_ok = false; /* written by m_zeroer, read after join */
  std::atomic<bool> m_spare_done{false}; /* set as m_zeroer ends */
  std::atomic<bool> m_stop{false};       /* tells m_zeroer to end early */
  std::set<std::string> m_dirs;          /* directories that have had a log */
};

/* Count a sync, and start the spare if there are many small ones. */
void counted_log_t::count_sync() {
  if (m_asked.load(std::memory_order_relaxed) ||
      m_syncs.fetch_add(1, std::memory_order_relaxed) + 1 < wal_often_syncs) {
    return;
  }
  m_syncs.store(0, std::memory_order_relaxed);
  uint64_t bytes = m_bytes.load(std::memory_order_relaxed);
  uint64_t since = bytes - m_mark.exchange(bytes, std::memory_order_relaxed);
  if (since <= wal_often_syncs * wal_small_sync_bytes) {
    m_asked.store(true, std::memory_order_relaxed);
    m_fs->make_spare(m_path);
  }
}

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

/* Remove dir's spare, its thread stopped first; see walfs.h. */
void walfs_drop_dir(rocksdb::Env *env, const std::string &dir) {
  if (nullptr == env) {
    return;
  }
  if (walfs_t *fs = env->GetFileSystem()->CheckedCast<walfs_t>()) {
    fs->drop_spare(&dir);
  }
}

} // namespace sm1_internal
