/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_spill.cc -- a spill (include/sm0_spill.h). Its tests follow the
 * way hop's hash aggregation and hash join use its spill.c: write,
 * close, read each bucket, and run a bucket again at the next level.
 */

#include "doctest.h"

#include "sm0.h"
#include "sm0_spill.h"
#include "sm_error.h"

#include <stdlib.h>
#include <string.h>

#include <filesystem>
#include <map>
#include <new>
#include <random>
#include <set>
#include <string>
#include <vector>

namespace {

/*
 * Allocations until the next one fails, for a test of the spill's cleanup:
 * -1 for none. The test program's operator new counts down here, and
 * throws std::bad_alloc at 0, once.
 */
thread_local long fail_in = -1;

} // namespace

/* The program's operator new: as the default, but it fails when armed. */
void *operator new(std::size_t n) {
  if (0 == fail_in) {
    fail_in = -1;
    throw std::bad_alloc();
  }
  if (fail_in > 0) {
    --fail_in;
  }
  void *p = malloc(0 == n ? 1 : n);
  if (nullptr == p) {
    throw std::bad_alloc();
  }
  return p;
}

/*
 * The form that returns nullptr, over the one above, as the library's own
 * is. The address sanitizer's is not, and its memory is not free()'s:
 * std::stable_sort allocates by this form (../../../ISSUE.md, 1.35).
 */
void *operator new(std::size_t n, const std::nothrow_t &) noexcept {
  try {
    return operator new(n);
  } catch (const std::bad_alloc &) {
    return nullptr;
  }
}

/* The program's operator delete, to match. */
void operator delete(void *p) noexcept { free(p); }
void operator delete(void *p, std::size_t) noexcept { free(p); }
void operator delete(void *p, const std::nothrow_t &) noexcept { free(p); }

namespace {

/* A directory for the files, removed at the end. */
struct dir_t {
  std::string path;

  dir_t() {
    const char *base = getenv("TMPDIR");
    std::string pattern =
        std::string(base != nullptr ? base : "/tmp") + "/sm0_spill_XXXXXX";
    std::vector<char> buf(pattern.begin(), pattern.end());
    buf.push_back('\0');
    REQUIRE(mkdtemp(buf.data()) != nullptr);
    path = buf.data();
  }
  ~dir_t() { std::filesystem::remove_all(path); }

  /* The files in the directory. */
  size_t files() const {
    auto it = std::filesystem::directory_iterator(path);
    return std::distance(it, std::filesystem::directory_iterator());
  }
};

/* A registry in dir. */
sm0::rfile_registry_ptr_t make_registry(const std::string &dir,
                                        size_t buffer_bytes = 4096,
                                        int fd_share = 4) {
  sm0::rfile_options_t opt;
  opt.dir = dir;
  opt.buffer_bytes = buffer_bytes;
  opt.fd_share = fd_share;
  sm0::rfile_registry_ptr_t reg;
  REQUIRE(0 == sm0::rfile_registry_open(opt, reg));
  return reg;
}

/* A record that holds an int. */
std::string rec_of(int v) {
  return std::string(reinterpret_cast<char *>(&v), 4);
}

/* The int a record holds. */
int int_of(const void *rec) {
  int v;
  memcpy(&v, rec, sizeof(v));
  return v;
}

/* A hash of an int: any mix, that spreads. */
uint64_t hash_of(int v) {
  return sm0::spill_rehash(static_cast<uint64_t>(v), 1);
}

/* Read a bucket's records: the ints, in order, with their hashes. */
std::vector<std::pair<int, uint64_t>>
read_bucket(const sm0::rfile_registry_ptr_t &reg, const sm0::spill_ptr_t &sp,
            int b) {
  std::vector<std::pair<int, uint64_t>> out;
  sm0::rfilescan_t *s = nullptr;
  REQUIRE(0 ==
          sm0::rfilescan_open(reg.get(), sm0::spill_rfile_id(sp.get(), b), s));
  const void *rec;
  uint32_t len;
  uint64_t hval;
  int rc;
  while (0 == (rc = sm0::rfilescan_next(s, rec, len, hval))) {
    REQUIRE(4 == len);
    out.emplace_back(int_of(rec), hval);
  }
  REQUIRE(1 == rc);
  REQUIRE(0 == sm0::rfilescan_close(s, false));
  return out;
}

} // namespace

// Verify a spill sends each record to the bucket of its hash, and gives
// every record back, in order within a bucket.
// 1. Open a spill of 8 buckets, and put 10,000 ints with their hashes.
// 2. Close it: the writes are over, and a put is an error.
// 3. Read each bucket by its id.
// 4. Confirm each record is in bucket hash % 8, in the order put, that
//    the counts match, and that all 10,000 are there once.
// 5. Free the spill: the files are deleted.
TEST_CASE("spill: records go to the bucket of their hash") {
  dir_t dir;
  auto reg = make_registry(dir.path);
  sm0::spill_options_t opt;
  sm0::spill_ptr_t sp;
  REQUIRE(0 == sm0::spill_open(reg.get(), opt, sp));
  CHECK(8 == sm0::spill_buckets(sp.get()));
  for (int i = 0; i < 10000; i++) {
    REQUIRE(0 == sm0::spill_put(sp.get(), hash_of(i), rec_of(i)));
  }
  CHECK(10000 == sm0::spill_rows(sp.get()));
  CHECK(40000 == sm0::spill_bytes(sp.get()));
  REQUIRE(0 == sm0::spill_close(sp.get()));
  CHECK(0 == sm0::spill_close(sp.get()));
  CHECK(-1 == sm0::spill_put(sp.get(), 1, rec_of(1)));
  CHECK(SM_ERR_INVALID == sm0::errnum());

  std::set<int> seen;
  uint64_t counted = 0;
  for (int b = 0; b < 8; b++) {
    const auto got = read_bucket(reg, sp, b);
    CHECK(sm0::spill_rows(sp.get(), b) == got.size());
    counted += got.size();
    int last = -1;
    for (const auto &[v, h] : got) {
      CHECK(hash_of(v) == h);
      CHECK(b == static_cast<int>(h % 8));
      CHECK(v > last);
      last = v;
      CHECK(seen.insert(v).second);
    }
  }
  CHECK(10000 == counted);
  CHECK(10000 == seen.size());
  CHECK(8 == dir.files());
  sp.reset();
  CHECK(0 == dir.files());
  reg.reset();
}

// Verify a spill of no record makes no file, and one with a few buckets
// used makes only those.
// 1. Open a spill of 16 buckets, and put records for 3 of them.
// 2. Confirm 3 files, and the others empty when read.
// 3. Free the spill and the registry: the directory is empty.
TEST_CASE("spill: a file only for a bucket that has a record") {
  dir_t dir;
  auto reg = make_registry(dir.path);
  sm0::spill_options_t opt;
  opt.buckets = 16;
  sm0::spill_ptr_t sp;
  REQUIRE(0 == sm0::spill_open(reg.get(), opt, sp));
  CHECK(0 == dir.files());
  for (uint64_t b : {2, 5, 11}) {
    REQUIRE(0 == sm0::spill_put(sp.get(), b + 16 * 100,
                                rec_of(static_cast<int>(b))));
  }
  REQUIRE(0 == sm0::spill_close(sp.get()));
  CHECK(3 == dir.files());
  for (int b = 0; b < 16; b++) {
    const auto got = read_bucket(reg, sp, b);
    CHECK((2 == b || 5 == b || 11 == b ? 1u : 0u) == got.size());
  }
  sp.reset();
  reg.reset();
  CHECK(0 == dir.files());
}

// Verify the bloom filter says "ignore" only for a hash never spilled
// (hop's spill_can_ignore).
// 1. Spill 1,000 records with a filter of 1 Mi bits.
// 2. Confirm no spilled hash is ignored.
// 3. Confirm most of 10,000 other hashes are ignored.
// 4. Confirm a spill with no filter never ignores.
TEST_CASE("spill: the bloom filter") {
  dir_t dir;
  auto reg = make_registry(dir.path);
  sm0::spill_options_t opt;
  opt.bloom = true;
  opt.bloom_bits = 1u << 20;
  sm0::spill_ptr_t sp;
  REQUIRE(0 == sm0::spill_open(reg.get(), opt, sp));
  for (int i = 0; i < 1000; i++) {
    REQUIRE(0 == sm0::spill_put(sp.get(), hash_of(i), rec_of(i)));
  }
  for (int i = 0; i < 1000; i++) {
    CHECK(!sm0::spill_can_ignore(sp.get(), hash_of(i)));
  }
  int ignored = 0;
  for (int i = 1000; i < 11000; i++) {
    ignored += sm0::spill_can_ignore(sp.get(), hash_of(i));
  }
  CHECK(ignored > 9900);
  sp.reset();

  opt.bloom = false;
  REQUIRE(0 == sm0::spill_open(reg.get(), opt, sp));
  CHECK(!sm0::spill_can_ignore(sp.get(), hash_of(123456)));
  sp.reset();
  reg.reset();
}

// Verify a level's seed parts records that shared a bucket, so that a
// bucket run again spreads, and the levels together give every record
// once (the way hop's hash aggregation recurses).
// 1. Spill 20,000 ints into 8 buckets.
// 2. Read bucket 3, and spill its records again into 8 buckets with the
//    hash mixed with level 1's seed.
// 3. Confirm the records spread over all 8, none with half of them.
// 4. Confirm the records of the second level are those of bucket 3.
TEST_CASE("spill: a bucket run again at the next level") {
  dir_t dir;
  auto reg = make_registry(dir.path);
  sm0::spill_options_t opt;
  sm0::spill_ptr_t l0, l1;
  REQUIRE(0 == sm0::spill_open(reg.get(), opt, l0));
  for (int i = 0; i < 20000; i++) {
    REQUIRE(0 == sm0::spill_put(l0.get(), hash_of(i), rec_of(i)));
  }
  REQUIRE(0 == sm0::spill_close(l0.get()));
  const auto first = read_bucket(reg, l0, 3);
  REQUIRE(first.size() > 2000);

  REQUIRE(0 == sm0::spill_open(reg.get(), opt, l1));
  for (const auto &[v, h] : first) {
    REQUIRE(0 == sm0::spill_put(l1.get(), sm0::spill_rehash(h, 1), rec_of(v)));
  }
  REQUIRE(0 == sm0::spill_close(l1.get()));
  std::set<int> second;
  for (int b = 0; b < 8; b++) {
    const auto got = read_bucket(reg, l1, b);
    CHECK(got.size() > 0);
    CHECK(got.size() < first.size() / 2);
    for (const auto &[v, h] : got) {
      CHECK(second.insert(v).second);
    }
  }
  std::set<int> want;
  for (const auto &p : first) {
    want.insert(p.first);
  }
  CHECK(want == second);
  l0.reset();
  l1.reset();
  reg.reset();
  CHECK(0 == dir.files());
}

// Verify a bad number of buckets, and a record of no bytes, are refused.
// 1. Open a spill of 0 buckets, and of 5,000: SM_ERR_INVALID.
// 2. Put a record of 0 bytes: SM_ERR_INVALID.
TEST_CASE("spill: errors") {
  dir_t dir;
  auto reg = make_registry(dir.path);
  sm0::spill_options_t opt;
  sm0::spill_ptr_t sp;
  opt.buckets = 0;
  CHECK(-1 == sm0::spill_open(reg.get(), opt, sp));
  CHECK(SM_ERR_INVALID == sm0::errnum());
  opt.buckets = 5000;
  CHECK(-1 == sm0::spill_open(reg.get(), opt, sp));
  CHECK(SM_ERR_INVALID == sm0::errnum());
  opt.buckets = 4;
  REQUIRE(0 == sm0::spill_open(reg.get(), opt, sp));
  CHECK(-1 == sm0::spill_put(sp.get(), 1, std::string_view()));
  CHECK(SM_ERR_INVALID == sm0::errnum());
  sp.reset();
  reg.reset();
}

// Verify a spill on a raw registry routes the caller's bytes by hash, and
// they come back in order, framed by the caller.
// 1. Open a raw registry and a spill of 16 buckets.
// 2. Write 20,000 rows of 12 bytes (an int, and 8 bytes of its square),
//    each by the hash of the int.
// 3. Close it, and read each bucket by peek and consume, 12 bytes a row.
// 4. Confirm each row is in bucket hash % 16, in order, 20,000 in all,
//    and the files have no header: 240,000 bytes.
// 5. Confirm a record call on it, and a raw call on a record registry,
//    are SM_ERR_INVALID.
TEST_CASE("spill: raw bytes, by hash") {
  dir_t dir;
  sm0::rfile_options_t ropt;
  ropt.dir = dir.path;
  ropt.raw = true;
  ropt.buffer_bytes = 4096;
  sm0::rfile_registry_ptr_t reg;
  REQUIRE(0 == sm0::rfile_registry_open(ropt, reg));
  sm0::spill_options_t opt;
  opt.buckets = 16;
  sm0::spill_ptr_t sp;
  REQUIRE(0 == sm0::spill_open(reg.get(), opt, sp));
  for (int i = 0; i < 20000; i++) {
    char row[12];
    const uint64_t sq = static_cast<uint64_t>(i) * i;
    memcpy(row, &i, 4);
    memcpy(row + 4, &sq, 8);
    REQUIRE(0 == sm0::spill_write(sp.get(), hash_of(i), row, sizeof(row)));
  }
  CHECK(20000 == sm0::spill_rows(sp.get()));
  CHECK(240000 == sm0::spill_bytes(sp.get()));
  CHECK(-1 == sm0::spill_put(sp.get(), 1, rec_of(1)));
  CHECK(SM_ERR_INVALID == sm0::errnum());
  REQUIRE(0 == sm0::spill_close(sp.get()));

  uint64_t total = 0;
  for (int b = 0; b < 16; b++) {
    sm0::rfilescan_t *s = nullptr;
    REQUIRE(0 == sm0::rfilescan_open(reg.get(),
                                     sm0::spill_rfile_id(sp.get(), b), s));
    int last = -1;
    for (;;) {
      const void *p;
      size_t avail;
      REQUIRE(0 == sm0::rfilescan_peek(s, 12, p, avail));
      if (0 == avail) {
        break;
      }
      REQUIRE(avail >= 12);
      int v;
      uint64_t sq;
      memcpy(&v, p, 4);
      memcpy(&sq, static_cast<const char *>(p) + 4, 8);
      CHECK(static_cast<uint64_t>(v) * v == sq);
      CHECK(b == static_cast<int>(hash_of(v) % 16));
      CHECK(v > last);
      last = v;
      total++;
      sm0::rfilescan_consume(s, 12);
    }
    REQUIRE(0 == sm0::rfilescan_close(s, false));
  }
  CHECK(20000 == total);
  sp.reset();
  reg.reset();
  CHECK(0 == dir.files());

  // 5.
  auto rec = make_registry(dir.path);
  REQUIRE(0 == sm0::spill_open(rec.get(), opt, sp));
  CHECK(-1 == sm0::spill_write(sp.get(), 1, "x", 1));
  CHECK(SM_ERR_INVALID == sm0::errnum());
  sp.reset();
  rec.reset();
}

// Verify a spill that fails to allocate, at any point, is cleaned up: no
// crash, and no file or registry entry left.
// 1. For each n from 0, let the nth allocation fail, from the open of a
//    spill of 16 buckets with a filter, and 40 puts after it.
// 2. Catch the failure, and let the spill and the registry go.
// 3. Confirm the directory is empty each time, until a run has no failure.
TEST_CASE("spill: an allocation failure at any point") {
  dir_t dir;
  bool failed = true;
  int fails = 0;
  for (long n = 0; failed && n < 400; n++) {
    failed = false;
    {
      auto reg = make_registry(dir.path);
      sm0::spill_ptr_t sp;
      sm0::spill_options_t opt;
      opt.buckets = 16;
      opt.bloom = true;
      opt.bloom_bits = 1u << 12;
      fail_in = n;
      try {
        if (0 == sm0::spill_open(reg.get(), opt, sp)) {
          for (int i = 0; i < 40; i++) {
            sm0::spill_put(sp.get(), hash_of(i), rec_of(i));
          }
        }
      } catch (const std::bad_alloc &) {
        failed = true;
        fails++;
      }
      fail_in = -1;
    }
    CHECK(0 == dir.files());
  }
  CHECK(fails > 10);
  CHECK(!failed);
}

// Verify an allocation failure at any point of a spill that is written and
// read back over one real fd leaves no file: each file is closed for want of
// an fd, and reopened (ISSUE.md 1.30).
// 1. For n from 0, open a spill of 4 buckets whose registry has a share of
//    1 fd, fail the n-th allocation from there, put 40 records, close the
//    spill, and read each bucket.
// 2. Let the spill and the registry go, and confirm no file is left.
// 3. End when n is past the last allocation, and confirm that run read all
//    the records.
TEST_CASE("spill: an allocation failure over one fd") {
  dir_t dir;
  bool failed = true;
  int fails = 0;
  for (long n = 0; failed && n < 1000; n++) {
    failed = false;
    int rows = 0;
    {
      auto reg = make_registry(dir.path, 64, 1);
      sm0::spill_ptr_t sp;
      sm0::spill_options_t opt;
      opt.buckets = 4;
      fail_in = n;
      // No check of doctest's here: it would catch the failure.
      try {
        int rc = sm0::spill_open(reg.get(), opt, sp);
        for (int i = 0; 0 == rc && i < 40; i++) {
          rc = sm0::spill_put(sp.get(), i, "a record");
        }
        if (0 == rc) {
          rc = sm0::spill_close(sp.get());
        }
        for (int b = 0; 0 == rc && b < 4; b++) {
          sm0::rfilescan_t *s = nullptr;
          rc = sm0::rfilescan_open(reg.get(), sm0::spill_rfile_id(sp.get(), b),
                                   s);
          const sm0::rfilescan_ptr_t scan(s);
          const void *rec;
          uint32_t len;
          uint64_t hval;
          while (0 == rc && 0 == sm0::rfilescan_next(s, rec, len, hval)) {
            rows++;
          }
        }
      } catch (const std::bad_alloc &) {
        failed = true;
        fails++;
      }
      fail_in = -1;
    }
    CHECK(0 == dir.files());
    CHECK((failed || 40 == rows));
  }
  CHECK(fails > 20);
  CHECK(!failed);
}

namespace {

/* A host that grants nothing, and counts the asks. */
int refusing_grow(void *ctx, uint64_t) {
  ++*static_cast<int *>(ctx);
  return -1;
}

} // namespace

// Verify spill_close stops at the first failure: a host that refuses a
// growth is asked once, and the files after it are discarded.
// 1. Open a raw registry whose host refuses every growth, and a spill of 8
//    buckets, and write a row to each, which the buffers hold.
// 2. Close the spill: it fails with SM_ERR_DISKFULL.
// 3. Confirm the host was asked once, and then, with the spill freed and
//    the registry gone, no file is left.
TEST_CASE("spill: close stops at the first refusal") {
  dir_t dir;
  int asks = 0;
  sm0::rfile_options_t ropt;
  ropt.dir = dir.path;
  ropt.raw = true;
  ropt.grow = refusing_grow;
  ropt.hook_ctx = &asks;
  sm0::rfile_registry_ptr_t reg;
  REQUIRE(0 == sm0::rfile_registry_open(ropt, reg));
  sm0::spill_options_t opt;
  opt.buckets = 8;
  sm0::spill_ptr_t sp;
  REQUIRE(0 == sm0::spill_open(reg.get(), opt, sp));
  for (uint64_t b = 0; b < 8; b++) {
    REQUIRE(0 == sm0::spill_write(sp.get(), b, "0123456789", 10));
  }
  CHECK(0 == asks);
  CHECK(-1 == sm0::spill_close(sp.get()));
  CHECK(SM_ERR_DISKFULL == sm0::errnum());
  CHECK(1 == asks);
  sp.reset();
  reg.reset();
  CHECK(0 == dir.files());
}

// Verify a spill whose write failed cannot be closed as if it were whole
// (ISSUE.md 1.28).
// 1. Open a raw spill of 1 bucket, with a buffer of 64 bytes, and a host that
//    refuses every growth.
// 2. Write rows of 32 bytes until one fails.
// 3. Confirm the next write and the close fail, and no file is left.
TEST_CASE("spill: a close after a failed write fails") {
  dir_t dir;
  int asks = 0;
  sm0::rfile_options_t ropt;
  ropt.dir = dir.path;
  ropt.raw = true;
  ropt.buffer_bytes = 64;
  ropt.grow = refusing_grow;
  ropt.hook_ctx = &asks;
  sm0::rfile_registry_ptr_t reg;
  REQUIRE(0 == sm0::rfile_registry_open(ropt, reg));
  sm0::spill_options_t opt;
  opt.buckets = 1;
  sm0::spill_ptr_t sp;
  REQUIRE(0 == sm0::spill_open(reg.get(), opt, sp));
  const char row[32] = "a row";
  REQUIRE(0 == sm0::spill_write(sp.get(), 0, row, sizeof(row)));
  REQUIRE(0 == sm0::spill_write(sp.get(), 0, row, sizeof(row)));
  REQUIRE(-1 == sm0::spill_write(sp.get(), 0, row, sizeof(row)));
  CHECK(-1 == sm0::spill_write(sp.get(), 0, row, sizeof(row)));
  CHECK(-1 == sm0::spill_close(sp.get()));
  CHECK(SM_ERR_DISKFULL == sm0::errnum());
  CHECK(1 == asks);
  sp.reset();
  reg.reset();
  CHECK(0 == dir.files());
}
