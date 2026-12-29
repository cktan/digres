/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_rfile.cc -- row files (include/sm0_rfile.h). The first four tests
 * are those of hop's unit/rfile1..4 that fit sm0, changed to its API.
 * hop's rfile2 tests a priority queue over sorted files, which sm0 does
 * not take: the Sort merges its own runs.
 */

#include "doctest.h"

#include "sm0.h"
#include "sm0_error.h"
#include "sm0_rfile.h"
#include "sm_error.h"

#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <filesystem>
#include <random>
#include <string>
#include <vector>

namespace {

/* A directory for the files, removed at the end. */
struct dir_t {
  std::string path;

  dir_t() {
    const char *base = getenv("TMPDIR");
    std::string pattern =
        std::string(base != nullptr ? base : "/tmp") + "/sm0_rfile_XXXXXX";
    std::vector<char> buf(pattern.begin(), pattern.end());
    buf.push_back('\0');
    REQUIRE(mkdtemp(buf.data()) != nullptr);
    path = buf.data();
  }
  ~dir_t() { std::filesystem::remove_all(path); }

  /* The files in the directory. */
  size_t files() const {
    if (!std::filesystem::exists(path)) {
      return 0;
    }
    auto it = std::filesystem::directory_iterator(path);
    return std::distance(it, std::filesystem::directory_iterator());
  }
};

/* A registry in dir, the rest of its options as given. */
sm0::rfile_registry_ptr_t make_registry(const std::string &dir,
                                        size_t buffer_bytes = 256 << 10,
                                        int fd_share = 4) {
  sm0::rfile_options_t opt;
  opt.dir = dir;
  opt.buffer_bytes = buffer_bytes;
  opt.fd_share = fd_share;
  sm0::rfile_registry_ptr_t reg;
  REQUIRE(0 == sm0::rfile_registry_open(opt, reg));
  return reg;
}

/* A new file of the registry, opened. */
sm0::rfile_t *new_file(const sm0::rfile_registry_ptr_t &reg) {
  int id;
  REQUIRE(0 == sm0::rfile_new(reg.get(), id));
  sm0::rfile_t *f = nullptr;
  REQUIRE(0 == sm0::rfile_open(reg.get(), id, f));
  return f;
}

/* Write the ints i..j, one to a record, with the hash 7. */
void write_ints(sm0::rfile_t *f, int i, int j) {
  for (; i < j; i++) {
    void *p = nullptr;
    REQUIRE(0 == sm0::rfile_emplace(f, sizeof(i), 7, p));
    memcpy(p, &i, sizeof(i));
  }
}

/* Read the ints i..j from the scan, in order, with the hash 7. */
void read_ints(sm0::rfilescan_t *s, int i, int j) {
  for (; i < j; i++) {
    const void *rec = nullptr;
    uint32_t len = 0;
    uint64_t hval = 0;
    REQUIRE(0 == sm0::rfilescan_next(s, rec, len, hval));
    REQUIRE(sizeof(int) == len);
    REQUIRE(7 == hval);
    int v;
    memcpy(&v, rec, sizeof(v));
    REQUIRE(i == v);
  }
}

/* The scan is at the end. */
void at_end(sm0::rfilescan_t *s) {
  const void *rec = nullptr;
  uint32_t len = 0;
  uint64_t hval = 0;
  CHECK(1 == sm0::rfilescan_next(s, rec, len, hval));
}

} // namespace

// Verify a file gives back what was put, and a scan marks and restores
// (hop's rfile1).
// 1. Write 100 records, and close the file, which stays.
// 2. Open it by its id, scan it, and read the 100 records and the end.
// 3. Read 10, mark, read 20, restore, and read the 20 again.
// 4. Dispose of the scan: the file is deleted.
TEST_CASE("rfile: write 100 and read 100, mark and restore") {
  dir_t dir;
  auto reg = make_registry(dir.path);
  sm0::rfile_t *f = new_file(reg);
  const int id = sm0::rfile_id(f);

  // 1.
  write_ints(f, 0, 100);
  REQUIRE(0 == sm0::rfile_close(f, false));
  CHECK(1 == dir.files());

  // 2.
  sm0::rfilescan_t *s = nullptr;
  REQUIRE(0 == sm0::rfilescan_open(reg.get(), id, s));
  read_ints(s, 0, 100);
  at_end(s);
  REQUIRE(0 == sm0::rfilescan_close(s, false));

  // 3.
  REQUIRE(0 == sm0::rfilescan_open(reg.get(), id, s));
  read_ints(s, 0, 10);
  sm0::rfilescan_mark(s);
  read_ints(s, 10, 30);
  REQUIRE(0 == sm0::rfilescan_restore(s));
  read_ints(s, 10, 30);

  // 4.
  REQUIRE(0 == sm0::rfilescan_close(s, true));
  CHECK(0 == dir.files());
  reg.reset();
}

// Verify a restore to a record out of the read buffer reads the file again.
// 1. Write 5,000 records, and scan them with a buffer of 100 bytes.
// 2. Mark at the 3rd, read 4,000, and restore.
// 3. Confirm the next record is the 3rd, and the rest follow to the end.
TEST_CASE("rfile: restore past the buffer") {
  dir_t dir;
  auto reg = make_registry(dir.path, 100);
  sm0::rfile_t *f = new_file(reg);
  write_ints(f, 0, 5000);
  sm0::rfilescan_t *s = nullptr;
  REQUIRE(0 == sm0::rfilescan_start(f, s));
  read_ints(s, 0, 3);
  sm0::rfilescan_mark(s);
  read_ints(s, 3, 4003);
  REQUIRE(0 == sm0::rfilescan_restore(s));
  read_ints(s, 3, 5000);
  at_end(s);
  REQUIRE(0 == sm0::rfile_close(f, true));
  reg.reset();
}

// Verify a reader follows a writer on one handle (hop's rfile3).
// 1. Each tick writes one record, for 100 ticks.
// 2. From tick 50, read two records a tick, while there are any.
// 3. Confirm every record came in order, and the end follows the 100th.
TEST_CASE("rfile: a reader that follows a writer") {
  dir_t dir;
  auto reg = make_registry(dir.path, 64);
  sm0::rfile_t *f = new_file(reg);
  sm0::rfilescan_t *s = nullptr;
  REQUIRE(0 == sm0::rfilescan_start(f, s));
  int cursor = 0;
  for (int tick = 0; tick < 200; tick++) {
    if (tick < 100) {
      write_ints(f, tick, tick + 1);
    }
    if (tick >= 50 && cursor < 100) {
      read_ints(s, cursor, cursor + 2);
      cursor += 2;
    }
  }
  CHECK(100 == cursor);
  at_end(s);
  REQUIRE(0 == sm0::rfile_close(f, true));
  reg.reset();
}

// Verify a reader that reads all that is there, again and again, follows
// the writer to its end (hop's rfile3, second case).
// 1. Each tick writes one record, for 100 ticks.
// 2. From tick 50, read until the end of what is written.
// 3. Confirm the records came in order, 100 in all.
TEST_CASE("rfile: a reader that reads to the end each tick") {
  dir_t dir;
  auto reg = make_registry(dir.path, 64);
  sm0::rfile_t *f = new_file(reg);
  sm0::rfilescan_t *s = nullptr;
  REQUIRE(0 == sm0::rfilescan_start(f, s));
  int cursor = 0;
  for (int tick = 0; tick < 200; tick++) {
    if (tick < 100) {
      write_ints(f, tick, tick + 1);
    }
    if (tick >= 50) {
      for (;;) {
        const void *rec;
        uint32_t len;
        uint64_t hval;
        const int rc = sm0::rfilescan_next(s, rec, len, hval);
        REQUIRE(rc >= 0);
        if (1 == rc) {
          break;
        }
        int v;
        memcpy(&v, rec, sizeof(v));
        REQUIRE(cursor == v);
        cursor++;
      }
    }
  }
  CHECK(100 == cursor);
  REQUIRE(0 == sm0::rfile_close(f, true));
  reg.reset();
}

// Verify one writer and three readers, each at its own pace, see every
// record in order (hop's rfile4).
// 1. A writer writes 50 records at tick 1, then one a tick to 100.
// 2. Three readers read 2, 3 and 4 records a tick, from ticks 2, 0 and 20.
// 3. Confirm each reader read the 100 records in order.
TEST_CASE("rfile: one writer and three readers") {
  dir_t dir;
  auto reg = make_registry(dir.path, 100);
  sm0::rfile_t *f = new_file(reg);
  sm0::rfilescan_t *scan[3];
  for (auto &s : scan) {
    REQUIRE(0 == sm0::rfilescan_start(f, s));
  }
  const int pace[3] = {2, 3, 4};
  const int from[3] = {2, 0, 20};
  int cur[3] = {0, 0, 0};
  for (int tick = 1; tick < 200; tick++) {
    if (1 == tick) {
      write_ints(f, 0, 50);
    } else if (tick <= 51) {
      write_ints(f, tick - 2 + 50, tick - 1 + 50);
    }
    for (int r = 0; r < 3; r++) {
      for (int k = 0; k < pace[r] && tick >= from[r]; k++) {
        const void *rec;
        uint32_t len;
        uint64_t hval;
        const int rc = sm0::rfilescan_next(scan[r], rec, len, hval);
        REQUIRE(rc >= 0);
        if (0 == rc) {
          int v;
          memcpy(&v, rec, sizeof(v));
          REQUIRE(cur[r] == v);
          cur[r]++;
        }
      }
    }
  }
  for (int r = 0; r < 3; r++) {
    CHECK(100 == cur[r]);
  }
  REQUIRE(0 == sm0::rfile_close(f, true));
  reg.reset();
}

// Verify records of any size come back, across a small buffer, with their
// bytes and hashes.
// 1. Put 2,000 records of 1 to 5,000 bytes, bigger than the buffer of 256.
// 2. Scan them from the handle, and then reopen by id and scan again.
// 3. Confirm each record's bytes, length and hash, 8-aligned.
TEST_CASE("rfile: records bigger than the buffer") {
  dir_t dir;
  auto reg = make_registry(dir.path, 256);
  sm0::rfile_t *f = new_file(reg);
  const int id = sm0::rfile_id(f);
  std::mt19937 rng(11);
  std::vector<std::string> recs(2000);
  for (size_t i = 0; i < recs.size(); i++) {
    recs[i].resize(1 + rng() % 5000);
    for (char &c : recs[i]) {
      c = static_cast<char>(rng());
    }
    REQUIRE(0 == sm0::rfile_put(f, recs[i], i * 31));
  }
  auto check = [&](sm0::rfilescan_t *s) {
    for (size_t i = 0; i < recs.size(); i++) {
      const void *rec;
      uint32_t len;
      uint64_t hval;
      REQUIRE(0 == sm0::rfilescan_next(s, rec, len, hval));
      REQUIRE(0 == (reinterpret_cast<uintptr_t>(rec) & 7));
      REQUIRE(recs[i].size() == len);
      REQUIRE(i * 31 == hval);
      REQUIRE(0 == memcmp(recs[i].data(), rec, len));
    }
    at_end(s);
  };
  sm0::rfilescan_t *s = nullptr;
  REQUIRE(0 == sm0::rfilescan_start(f, s));
  check(s);
  REQUIRE(0 == sm0::rfile_close(f, false));
  REQUIRE(0 == sm0::rfilescan_open(reg.get(), id, s));
  check(s);
  REQUIRE(0 == sm0::rfilescan_close(s, true));
  reg.reset();
}

// Verify a registry deletes every file it made, and makes none that is
// empty, and many files over a share of two fds each read back.
// 1. Make 12 files with a share of 2, and write one record to each.
// 2. Confirm a file with no record is not on disk.
// 3. Read each back through its id, in the opposite order.
// 4. Free the registry: the directory has no file.
TEST_CASE("rfile: many files over a small share of fds") {
  dir_t dir;
  auto reg = make_registry(dir.path, 4096, 2);
  std::vector<int> ids;
  for (int i = 0; i < 12; i++) {
    sm0::rfile_t *f = new_file(reg);
    ids.push_back(sm0::rfile_id(f));
    write_ints(f, i, i + 1);
    REQUIRE(0 == sm0::rfile_close(f, false));
  }
  int unused;
  REQUIRE(0 == sm0::rfile_new(reg.get(), unused));
  CHECK(12 == dir.files());
  for (int i = 11; i >= 0; i--) {
    sm0::rfilescan_t *s = nullptr;
    REQUIRE(0 == sm0::rfilescan_open(reg.get(), ids[i], s));
    read_ints(s, i, i + 1);
    at_end(s);
    REQUIRE(0 == sm0::rfilescan_close(s, false));
  }
  CHECK(12 == dir.files());
  reg.reset();
  CHECK(0 == dir.files());
}

// Verify a file is made only when it has bytes, in a directory that is
// made at the first, and the names of two registries do not meet.
// 1. Open a registry on a directory that is not there, and a file.
// 2. Confirm no directory yet; write a record and close: it is there.
// 3. Open a second registry on the same directory, and write: two files.
TEST_CASE("rfile: files and directory are made on demand") {
  dir_t dir;
  const std::string sub = dir.path + "/a/b";
  auto r1 = make_registry(sub);
  sm0::rfile_t *f1 = new_file(r1);
  CHECK(!std::filesystem::exists(sub));
  write_ints(f1, 0, 1);
  REQUIRE(0 == sm0::rfile_close(f1, false));
  CHECK(std::filesystem::exists(sub));
  auto r2 = make_registry(sub);
  sm0::rfile_t *f2 = new_file(r2);
  write_ints(f2, 0, 1);
  REQUIRE(0 == sm0::rfile_close(f2, false));
  CHECK(2 == std::distance(std::filesystem::directory_iterator(sub),
                           std::filesystem::directory_iterator()));
  r1.reset();
  r2.reset();
  CHECK(0 == std::distance(std::filesystem::directory_iterator(sub),
                           std::filesystem::directory_iterator()));
}

// Verify a bad argument, a file in the way, and a damaged file are errors.
// 1. A record of 0 bytes, and a registry with no directory: SM_ERR_INVALID.
// 2. A registry whose directory is a file: the first write is SM_ERR_IO.
// 3. Flip the magic of the first record: the scan is SM_ERR_CORRUPT.
// 4. Cut the file in the middle of a record: the scan is SM_ERR_IO.
// 5. An id that does not exist cannot be opened.
TEST_CASE("rfile: errors") {
  dir_t dir;
  auto reg = make_registry(dir.path);
  sm0::rfile_t *f = new_file(reg);
  void *dest;
  // 1.
  CHECK(-1 == sm0::rfile_emplace(f, 0, 0, dest));
  CHECK(SM_ERR_INVALID == sm0::errnum());
  sm0::rfile_options_t none;
  sm0::rfile_registry_ptr_t bad;
  CHECK(-1 == sm0::rfile_registry_open(none, bad));
  CHECK(SM_ERR_INVALID == sm0::errnum());
  // 5.
  sm0::rfile_t *g = nullptr;
  CHECK(-1 == sm0::rfile_open(reg.get(), 99, g));
  CHECK(SM_ERR_INVALID == sm0::errnum());

  // 3.
  const int id = sm0::rfile_id(f);
  write_ints(f, 0, 10);
  REQUIRE(0 == sm0::rfile_close(f, false));
  const std::string path = [&] {
    for (auto &e : std::filesystem::directory_iterator(dir.path)) {
      return e.path().string();
    }
    return std::string();
  }();
  FILE *fp = fopen(path.c_str(), "r+b");
  REQUIRE(nullptr != fp);
  fputc(0x55, fp);
  fclose(fp);
  sm0::rfilescan_t *s = nullptr;
  REQUIRE(0 == sm0::rfilescan_open(reg.get(), id, s));
  const void *rec;
  uint32_t len;
  uint64_t hval;
  CHECK(-1 == sm0::rfilescan_next(s, rec, len, hval));
  CHECK(SM_ERR_CORRUPT == sm0::errnum());
  REQUIRE(0 == sm0::rfilescan_close(s, false));

  // 4.
  fp = fopen(path.c_str(), "r+b");
  REQUIRE(nullptr != fp);
  fputc(0x24, fp); /* the magic's low byte, 0x2024, again */
  fclose(fp);
  REQUIRE(0 == truncate(path.c_str(), 16 + 8 + 16 + 3));
  REQUIRE(0 == sm0::rfilescan_open(reg.get(), id, s));
  CHECK(0 == sm0::rfilescan_next(s, rec, len, hval));
  CHECK(-1 == sm0::rfilescan_next(s, rec, len, hval));
  CHECK(SM_ERR_IO == sm0::errnum());
  REQUIRE(0 == sm0::rfilescan_close(s, true));
  reg.reset();

  // 2.
  const std::string blocker = dir.path + "/blocker";
  fp = fopen(blocker.c_str(), "w");
  REQUIRE(nullptr != fp);
  fclose(fp);
  reg = make_registry(blocker + "/sub");
  f = new_file(reg);
  write_ints(f, 0, 1);
  CHECK(-1 == sm0::rfile_close(f, false));
  CHECK(SM_ERR_IO == sm0::errnum());
  reg.reset();
}

// Verify a raw registry keeps the bytes as written and gives them back
// by peek and consume, across a small buffer, with a follow of the
// writer, a prefetch, and a peek of more than the buffer.
// 1. Write 3,000 pieces of 1 to 700 bytes, each led by its length.
// 2. Read them back from a scan on the handle while writing, by peek
//    of 2 bytes, then of the piece, which grows the 100-byte buffer.
// 3. Close the file, reopen it by id, and read all again.
// 4. Confirm the file holds exactly the bytes written, no header.
TEST_CASE("rfile: raw bytes, framed by the caller") {
  dir_t dir;
  sm0::rfile_options_t opt;
  opt.dir = dir.path;
  opt.buffer_bytes = 100;
  opt.raw = true;
  sm0::rfile_registry_ptr_t reg;
  REQUIRE(0 == sm0::rfile_registry_open(opt, reg));
  sm0::rfile_t *f = new_file(reg);
  const int id = sm0::rfile_id(f);
  std::mt19937 rng(5);
  std::vector<std::string> pieces(3000);
  uint64_t total = 0;
  for (size_t i = 0; i < pieces.size(); i++) {
    const uint16_t n = static_cast<uint16_t>(1 + rng() % 700);
    pieces[i].assign(reinterpret_cast<const char *>(&n), 2);
    pieces[i].append(n, static_cast<char>('a' + i % 26));
    total += pieces[i].size();
    REQUIRE(0 == sm0::rfile_write(f, pieces[i].data(), pieces[i].size()));
  }
  auto read_all = [&](sm0::rfilescan_t *s, size_t from) {
    for (size_t i = from; i < pieces.size(); i++) {
      const void *p;
      size_t avail;
      REQUIRE(0 == sm0::rfilescan_peek(s, 2, p, avail));
      REQUIRE(avail >= 2);
      uint16_t n;
      memcpy(&n, p, 2);
      REQUIRE(0 == sm0::rfilescan_peek(s, 2u + n, p, avail));
      REQUIRE(avail >= 2u + n);
      REQUIRE(0 == memcmp(p, pieces[i].data(), pieces[i].size()));
      sm0::rfilescan_consume(s, 2u + n);
    }
    const void *p;
    size_t avail;
    REQUIRE(0 == sm0::rfilescan_peek(s, 2, p, avail));
    CHECK(0 == avail);
  };
  // 2.
  sm0::rfilescan_t *s = nullptr;
  REQUIRE(0 == sm0::rfilescan_start(f, s));
  read_all(s, 0);
  // 3.
  REQUIRE(0 == sm0::rfile_close(f, false));
  REQUIRE(0 == sm0::rfilescan_open(reg.get(), id, s));
  read_all(s, 0);
  REQUIRE(0 == sm0::rfilescan_close(s, true));
  CHECK(total == 0 + [&] {
    uint64_t t = 0;
    for (auto &p : pieces) {
      t += p.size();
    }
    return t;
  }());
  reg.reset();
}

// Verify the two modes do not mix, and a short raw file is an error.
// 1. On a raw registry, a record call is SM_ERR_INVALID.
// 2. On a record registry, a raw call is SM_ERR_INVALID.
// 3. Cut a raw file short: peek is SM_ERR_IO.
TEST_CASE("rfile: the modes do not mix") {
  dir_t dir;
  sm0::rfile_options_t opt;
  opt.dir = dir.path;
  opt.raw = true;
  sm0::rfile_registry_ptr_t raw;
  REQUIRE(0 == sm0::rfile_registry_open(opt, raw));
  sm0::rfile_t *f = new_file(raw);
  void *dest;
  CHECK(-1 == sm0::rfile_emplace(f, 8, 0, dest));
  CHECK(SM_ERR_INVALID == sm0::errnum());
  REQUIRE(0 == sm0::rfile_write(f, "0123456789", 10));
  REQUIRE(0 == sm0::rfile_close(f, false));
  const std::string path =
      std::filesystem::directory_iterator(dir.path)->path().string();
  REQUIRE(0 == truncate(path.c_str(), 4));
  sm0::rfilescan_t *s = nullptr;
  REQUIRE(0 == sm0::rfilescan_open(raw.get(), 1, s));
  const void *p;
  size_t avail;
  CHECK(-1 == sm0::rfilescan_peek(s, 8, p, avail));
  CHECK(SM_ERR_IO == sm0::errnum());
  REQUIRE(0 == sm0::rfilescan_close(s, true));
  raw.reset();

  auto rec = make_registry(dir.path);
  f = new_file(rec);
  CHECK(-1 == sm0::rfile_write(f, "x", 1));
  CHECK(SM_ERR_INVALID == sm0::errnum());
  REQUIRE(0 == sm0::rfile_close(f, true));
  rec.reset();
}

namespace {

/* What a host's hooks saw. */
struct hook_log_t {
  uint64_t granted = 0;
  uint64_t limit = UINT64_MAX;
  std::vector<std::pair<std::string, uint64_t>> gone;
};

/* A host's grow: grant bytes up to a limit. */
int hook_grow(void *ctx, uint64_t bytes) {
  auto *log = static_cast<hook_log_t *>(ctx);
  if (log->granted + bytes > log->limit) {
    return -1;
  }
  log->granted += bytes;
  return 0;
}

/* A host's gone: note the file and its size. */
void hook_gone(void *ctx, const char *path, uint64_t bytes) {
  static_cast<hook_log_t *>(ctx)->gone.emplace_back(path, bytes);
}

} // namespace

// Verify a host's hooks see the bytes a file takes, can refuse them, and
// hear of every file that goes.
// 1. Open a raw registry with a limit of 10,000 bytes.
// 2. Write 3,000 bytes to a file and close it: the host granted 3,000.
// 3. Write 8,000 bytes to a second file: the flush is SM_ERR_DISKFULL.
// 4. Dispose of the first file: gone is called once, with its size.
// 5. Free the registry: gone is called for the second file, which was
//    made but got no byte, with a size of 0.
TEST_CASE("rfile: a host's hooks on the bytes of the files") {
  dir_t dir;
  hook_log_t log;
  log.limit = 10000;
  sm0::rfile_options_t opt;
  opt.dir = dir.path;
  opt.raw = true;
  opt.grow = hook_grow;
  opt.gone = hook_gone;
  opt.hook_ctx = &log;
  sm0::rfile_registry_ptr_t reg;
  REQUIRE(0 == sm0::rfile_registry_open(opt, reg));

  // 2.
  sm0::rfile_t *a = new_file(reg);
  const std::string bytes(3000, 'x');
  REQUIRE(0 == sm0::rfile_write(a, bytes.data(), bytes.size()));
  REQUIRE(0 == sm0::rfile_close(a, false));
  CHECK(3000 == log.granted);
  CHECK(log.gone.empty());

  // 3.
  sm0::rfile_t *b = new_file(reg);
  const std::string more(8000, 'y');
  REQUIRE(0 == sm0::rfile_write(b, more.data(), more.size()));
  CHECK(-1 == sm0::rfile_close(b, false));
  CHECK(SM_ERR_DISKFULL == sm0::errnum());
  CHECK(3000 == log.granted);

  // 4.
  sm0::rfile_drop(reg.get(), 1);
  REQUIRE(1 == log.gone.size());
  CHECK(3000 == log.gone[0].second);
  CHECK(std::filesystem::path(log.gone[0].first).parent_path() == dir.path);

  // 5.
  reg.reset();
  REQUIRE(2 == log.gone.size());
  CHECK(0 == log.gone[1].second);
  CHECK(0 == dir.files());
}

namespace {

/* A host that refuses one growth: the call number refuse, from 1. */
struct refuse_once_t {
  int calls = 0;
  int refuse = 0;
};

/* The grow of a refuse_once_t. */
int refuse_once(void *ctx, uint64_t) {
  auto *r = static_cast<refuse_once_t *>(ctx);
  return ++r->calls == r->refuse ? -1 : 0;
}

} // namespace

// Verify a row file whose write failed stays failed, so that no row is lost
// behind a call that succeeds (ISSUE.md 1.28).
// 1. For records, raw rows, and raw rows over the buffer, open a file whose
//    host refuses the 2nd growth alone, and put rows until one fails.
// 2. Confirm each later put, flush and close fails, with the code and the
//    message of the first failure, and that the host was not asked again.
// 3. Confirm a handle opened again on the file cannot add to it.
// 4. Confirm the registry deletes the file.
TEST_CASE("rfile: a file whose write failed stays failed") {
  for (int mode = 0; mode < 3; ++mode) {
    INFO("mode ", mode);
    dir_t dir;
    refuse_once_t host;
    host.refuse = 2;
    sm0::rfile_options_t opt;
    opt.dir = dir.path;
    opt.buffer_bytes = 256;
    opt.raw = mode > 0;
    opt.grow = refuse_once;
    opt.hook_ctx = &host;
    sm0::rfile_registry_ptr_t reg;
    REQUIRE(0 == sm0::rfile_registry_open(opt, reg));
    sm0::rfile_t *f = new_file(reg);
    const int id = sm0::rfile_id(f);
    const std::string row(2 == mode ? 300 : 32, 'x');
    auto put = [&](sm0::rfile_t *file) {
      return 0 == mode ? sm0::rfile_put(file, row, 7)
                       : sm0::rfile_write(file, row.data(), row.size());
    };
    // 1.
    int n = 0;
    while (n < 100 && 0 == put(f)) {
      n++;
    }
    REQUIRE(n < 100);
    REQUIRE(SM_ERR_DISKFULL == sm0::errnum());
    const std::string why = sm0::errmsg();
    // 2.
    for (int i = 0; i < 20; i++) {
      CHECK(-1 == put(f));
    }
    CHECK(-1 == sm0::rfile_flush(f));
    CHECK(-1 == sm0::rfile_close(f, false));
    CHECK(SM_ERR_DISKFULL == sm0::errnum());
    CHECK(why == sm0::errmsg());
    CHECK(2 == host.calls);
    // 3.
    f = nullptr;
    REQUIRE(0 == sm0::rfile_open(reg.get(), id, f));
    CHECK(-1 == put(f));
    CHECK(-1 == sm0::rfile_close(f, false));
    CHECK(2 == host.calls);
    // 4.
    reg.reset();
    CHECK(0 == dir.files());
  }
}

// Verify a write of no bytes adds nothing, and does not hide that a write
// before it failed (ISSUE.md 1.38). The sanitizers' build also shows that it
// copies nothing to or from a null pointer.
// 1. On a fresh raw file, write 0 bytes, from a null pointer too: each
//    succeeds, and the host is asked for nothing.
// 2. Write a row, 0 bytes, and a row that fills the buffer, then 0 bytes
//    more: the file has the two rows, and no other byte.
// 3. Make a write of another file fail, then write 0 bytes: it fails, with
//    the code and the message of the first failure.
// 4. On a registry that is not raw, it is SM_ERR_INVALID.
TEST_CASE("rfile: a write of no bytes") {
  dir_t dir;
  refuse_once_t host;
  host.refuse = 2;
  sm0::rfile_options_t opt;
  opt.dir = dir.path;
  opt.buffer_bytes = 256;
  opt.raw = true;
  opt.grow = refuse_once;
  opt.hook_ctx = &host;
  sm0::rfile_registry_ptr_t reg;
  REQUIRE(0 == sm0::rfile_registry_open(opt, reg));
  // 1.
  sm0::rfile_t *f = new_file(reg);
  const int id = sm0::rfile_id(f);
  CHECK(0 == sm0::rfile_write(f, nullptr, 0));
  CHECK(0 == sm0::rfile_write(f, "", 0));
  CHECK(0 == host.calls);
  // 2.
  const std::string row(128, 'x');
  REQUIRE(0 == sm0::rfile_write(f, row.data(), row.size()));
  CHECK(0 == sm0::rfile_write(f, nullptr, 0));
  REQUIRE(0 == sm0::rfile_write(f, row.data(), row.size()));
  CHECK(0 == sm0::rfile_write(f, nullptr, 0));
  CHECK(0 == host.calls);
  REQUIRE(0 == sm0::rfile_close(f, false));
  CHECK(1 == host.calls);
  CHECK(256 == sm0::rfile_bytes(reg.get(), id));
  // 3.
  f = new_file(reg);
  const std::string big(300, 'y');
  REQUIRE(-1 == sm0::rfile_write(f, big.data(), big.size()));
  REQUIRE(SM_ERR_DISKFULL == sm0::errnum());
  const std::string why = sm0::errmsg();
  sm0::set_error(SM_ERR_INVALID, "another error");
  CHECK(-1 == sm0::rfile_write(f, nullptr, 0));
  CHECK(SM_ERR_DISKFULL == sm0::errnum());
  CHECK(why == sm0::errmsg());
  CHECK(-1 == sm0::rfile_write(f, "", 0));
  CHECK(2 == host.calls);
  REQUIRE(0 == sm0::rfile_close(f, true));
  reg.reset();
  // 4.
  auto rec = make_registry(dir.path);
  f = new_file(rec);
  CHECK(-1 == sm0::rfile_write(f, nullptr, 0));
  CHECK(SM_ERR_INVALID == sm0::errnum());
  REQUIRE(0 == sm0::rfile_close(f, true));
}
