/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_api.cc -- the tests of sm.h that a script of rel cannot express: what
 * a call that fails leaves in its caller's outputs.
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include "sm.h"

#include <cstdlib>
#include <filesystem>
#include <new>
#include <string>
#include <vector>

namespace {

/*
 * Allocations of this thread until one fails: -1 for none. The program's
 * operator new counts down here, and throws std::bad_alloc at 0, once.
 */
thread_local long fail_in = -1;

} // namespace

/*
 * The program's operator new: as the default, but it fails when armed.
 * noinline, here and in operator delete: inlined, free() seems to gcc to
 * take what is not malloc()'s.
 */
[[gnu::noinline]] void *operator new(std::size_t n) {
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

/* The form that returns nullptr, over the one above. */
void *operator new(std::size_t n, const std::nothrow_t &) noexcept {
  try {
    return operator new(n);
  } catch (const std::bad_alloc &) {
    return nullptr;
  }
}

/* The program's operator delete, to match. */
[[gnu::noinline]] void operator delete(void *p) noexcept { free(p); }
[[gnu::noinline]] void operator delete(void *p, std::size_t) noexcept {
  free(p);
}
void operator delete(void *p, const std::nothrow_t &) noexcept { free(p); }

namespace {

/* A database with a keyless table of one int8 column, and two rows. */
struct two_rows_t {
  std::string home;
  sm_env_t *env = nullptr;
  sm_session_t *s = nullptr;
  sm_tbl_t *tbl = nullptr;
  uint64_t oid = 0;
  uint64_t ids[2] = {0, 0};

  two_rows_t() {
    std::string path =
        (std::filesystem::temp_directory_path() / "sm_api_XXXXXX").string();
    REQUIRE(nullptr != mkdtemp(path.data()));
    home = path;
    REQUIRE(0 == sm_init(home.c_str()));
    REQUIRE(0 == sm_attach(home.c_str(), &env));
    REQUIRE(0 == sm_mkdb(env, "db", nullptr));
    REQUIRE(0 == sm_opendb(env, "db", nullptr, &s));
    REQUIRE(0 == sm_begin(s, SM_XCT_READ_COMMITTED, 0));
    // Type code 4 is int8 (sm_type()).
    std::vector<sm_column_spec_t> cols = {{"a", 4, -1, false}};
    REQUIRE(0 == sm_cat_create_table(s, SM_NSP_PUBLIC, "t", cols, &oid));
    REQUIRE(0 == sm_commit(s));
    begin(SM_LOCKMODE_IX);
    for (int i = 0; i < 2; i++) {
      sm_datum_t v = SM_DATUM_FROM_INT64(10 + i);
      bool isnull = false;
      REQUIRE(0 == sm_tbl_insert(tbl, &v, &isnull, 1, &ids[i]));
    }
    sm_tbl_close(tbl);
    REQUIRE(0 == sm_commit(s));
  }

  ~two_rows_t() {
    sm_closedb(s);
    sm_detach(env, 1);
    std::filesystem::remove_all(home);
  }

  /* Begin a transaction, and open the table in it. */
  void begin(sm_lockmode_t mode) {
    REQUIRE(0 == sm_begin(s, SM_XCT_READ_COMMITTED, 0));
    REQUIRE(0 == sm_tbl_open(s, oid, mode, &tbl));
  }

  /* End the transaction, which a call out of memory has aborted. */
  void end() {
    sm_tbl_close(tbl);
    sm_abort(s);
  }
};

} // namespace

TEST_CASE("sm.h: a batch read out of memory leaves no earlier result") {
  // Verify sm_tbl_read_keys clears every output on an error, as sm.h says,
  // whichever of its allocations fails (../../../ISSUE.md, 1.140).
  // 1. In a transaction, read two rows, and check that each output is set.
  // 2. Read them again with the same arrays, one allocation failing.
  // 3. Check that found is false, and each ref, tuple and length zero.
  // 4. Do so for each of the first six allocations: the four of sm.cc and
  //    the two of sm3. None is RocksDB's, which a throw inside it breaks.
  two_rows_t f;
  for (int k = 0; k < 6; k++) {
    CAPTURE(k);
    f.begin(SM_LOCKMODE_IS);
    std::string enc[2];
    const void *keys[2];
    size_t klens[2];
    for (int i = 0; i < 2; i++) {
      sm_datum_t v = SM_DATUM_FROM_INT64(f.ids[i]);
      bool isnull = false;
      REQUIRE(0 == sm_tbl_row_key(f.tbl, {&v, &isnull, 1}, enc[i]));
      keys[i] = enc[i].data();
      klens[i] = enc[i].size();
    }
    // 1.
    sm_pin_ref_t refs[2] = {};
    const void *tuples[2];
    size_t lens[2];
    bool found[2];
    REQUIRE(0 ==
            sm_tbl_read_keys(f.tbl, keys, klens, 2, refs, tuples, lens, found));
    for (int i = 0; i < 2; i++) {
      REQUIRE(found[i]);
      REQUIRE(nullptr != refs[i].pin);
      REQUIRE(nullptr != tuples[i]);
      REQUIRE(0 != lens[i]);
    }
    // 2.
    fail_in = k;
    const int rc =
        sm_tbl_read_keys(f.tbl, keys, klens, 2, refs, tuples, lens, found);
    fail_in = -1;
    // 3.
    CHECK(-1 == rc);
    CHECK(SM_ERR_NOMEM == sm_errnum());
    for (int i = 0; i < 2; i++) {
      CAPTURE(i);
      CHECK(!found[i]);
      CHECK(nullptr == refs[i].pin);
      CHECK(nullptr == tuples[i]);
      CHECK(0 == lens[i]);
    }
    f.end();
  }
}

TEST_CASE("sm.h: a read into a ref that fails leaves the ref zero") {
  // Verify the reads of one row into a ref zero it on an error, as sm.h
  // says (../../../ISSUE.md, 1.140).
  // 1. Read a row into a ref, by its _id.
  // 2. Read into the ref again with a key whose arrays are null, by
  //    sm_tbl_read, sm_tbl_read_latest and sm_tbl_read_key in turn.
  // 3. Check that the call fails, found is false, and the ref is zero.
  two_rows_t f;
  sm_datum_t v = SM_DATUM_FROM_INT64(f.ids[0]);
  bool isnull = false;
  const sm_row_key_t good = {&v, &isnull, 1}, bad = {nullptr, nullptr, 1};
  f.begin(SM_LOCKMODE_IS);
  for (int call = 0; call < 3; call++) {
    CAPTURE(call);
    sm_pin_ref_t ref = {};
    bool found = false;
    // 1.
    REQUIRE(0 == sm_tbl_read(f.tbl, good, &ref, nullptr, nullptr, found));
    REQUIRE(found);
    REQUIRE(nullptr != ref.pin);
    // 2.
    const void *tuple;
    size_t len;
    int rc = 0;
    switch (call) {
    case 0:
      rc = sm_tbl_read(f.tbl, bad, &ref, nullptr, nullptr, found);
      break;
    case 1:
      rc = sm_tbl_read_latest(f.tbl, bad, &ref, nullptr, nullptr, found);
      break;
    default:
      rc = sm_tbl_read_key(f.tbl, nullptr, 8, &ref, &tuple, &len, found);
      break;
    }
    // 3.
    CHECK(-1 == rc);
    CHECK(SM_ERR_INVALID == sm_errnum());
    CHECK(!found);
    CHECK(nullptr == ref.pin);
  }
  f.end();
}
