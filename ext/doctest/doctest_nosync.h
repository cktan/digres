/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * doctest_nosync.h -- fsync() and fdatasync() that return at once, in a
 * test binary. Each test makes a home directory, and a RocksDB create,
 * open and close syncs the files and directories of it: on a cloud disk
 * that is 60 syncs and most of the time of a small test. No test can see
 * what a sync is for. A power loss is not a thing a test can make: a
 * killed process leaves its writes in the page cache, and the next open
 * reads them. A test that checks which directory sm syncs reads sm's
 * own hook, not the call.
 *
 * The binary's own definitions replace the C library's, for the
 * RocksDB library linked into the binary too. TEST_REAL_SYNC=1 in the
 * environment syncs for real: use it to see the cost of the disk.
 *
 * A test can hold every sync back, to look at what waits for the disk:
 * see hold_syncs.
 *
 * A test binary's main.cc includes it once.
 */
#ifndef DOCTEST_NOSYNC_H
#define DOCTEST_NOSYNC_H

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace doctest_nosync {

/* Whether a sync is to be real: TEST_REAL_SYNC is set and not "0". */
inline bool real_sync() {
  static const bool real = [] {
    const char *v = getenv("TEST_REAL_SYNC");
    return v && v[0] != '\0' && v[0] != '0';
  }();
  return real;
}

/*
 * While hold_syncs is set, each sync waits; syncs_held counts those that
 * do. To let them go, clear it and call its notify_all(). A test file
 * declares both extern.
 */
std::atomic<bool> hold_syncs{false};
std::atomic<int> syncs_held{0};

/* Sync fd by the system call NR, or return at once for a good fd. */
inline int sync_fd(long nr, int fd) {
  if (hold_syncs.load()) {
    syncs_held++;
    hold_syncs.wait(true);
    syncs_held--;
  }
  if (real_sync()) {
    return (int)syscall(nr, fd);
  }
  // A bad descriptor is still an error, as the real call reports it.
  if (fcntl(fd, F_GETFD) < 0) {
    return -1;
  }
  return 0;
}

} // namespace doctest_nosync

/* The C library's fsync(), here a no-op. */
extern "C" int fsync(int fd) { return doctest_nosync::sync_fd(SYS_fsync, fd); }

/* The C library's fdatasync(), here a no-op. */
extern "C" int fdatasync(int fd) {
  return doctest_nosync::sync_fd(SYS_fdatasync, fd);
}

#endif
