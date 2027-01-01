/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_page.cc -- pages (../BTREEINDEX.md §2): keys of class 0x04, written
 * outside every transaction and read through the buffer pool, apart
 * from every version of the store.
 */

#include "doctest.h"
#include "util.h"

#include "db.h"
#include "env.h"
#include "session.h"
#include "sm1.h"

#include <atomic>
#include <chrono>
#include <future>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <rocksdb/advanced_cache.h>

namespace {

/* A page to write, by write_pages. */
struct put_t {
  std::string_view key;
  std::string_view bytes;
  bool erase = false;
  unsigned flags = 0;
};

/* Pin pages exclusive, write them at once, and unpin them. */
void write_pages(sm1::session_t *s, uint64_t store,
                 const std::vector<put_t> &pages) {
  std::vector<sm1::page_put_t> puts;
  for (const put_t &p : pages) {
    sm1::page_t *pin = nullptr;
    std::string_view old;
    int r = sm1::pin_page(s, store, p.key, sm1::page_mode_t::ex,
                          p.flags | sm1::page_no_read, pin, old);
    REQUIRE_MESSAGE(r == 0, sm1::errmsg());
    puts.push_back({pin, p.key, p.bytes, p.erase});
  }
  REQUIRE_MESSAGE(sm1::page_write(s, store, puts) == 0, sm1::errmsg());
  for (const sm1::page_put_t &p : puts) {
    sm1::unpin_page(s, p.page);
  }
}

/* Write one page, failing the test on an error. */
void write_page(sm1::session_t *s, uint64_t store, std::string_view key,
                std::string_view bytes) {
  write_pages(s, store, {{key, bytes}});
}

/* The page at key as s reads it, or "<none>"; fails on an error. */
std::string read_page(sm1::session_t *s, uint64_t store, std::string_view key) {
  sm1::page_t *page = nullptr;
  std::string_view bytes;
  int r = sm1::pin_page(s, store, key, sm1::page_mode_t::sh, 0, page, bytes);
  REQUIRE_MESSAGE(r >= 0, sm1::errmsg());
  if (r == 1) {
    return "<none>";
  }
  std::string out(bytes);
  sm1::unpin_page(s, page);
  return out;
}

} // namespace

TEST_CASE("page: written outside the transaction, read through the pool") {
  // Verify a page's write commits when it is made, and is read back.
  // 1. A page never written reads as none.
  // 2. Write two pages in one call, in a transaction, and abort it:
  //    both are still there, from this session and from another.
  // 3. Rewrite one, erase the other in one call: the reads follow.
  // 4. Reattached, the store holds the page as last written.
  home_t home;
  REQUIRE(sm1::mkdb(home.env(), "db", nullptr) == 0);
  sm1::session_t *s = opendb(home.env(), "db");
  REQUIRE(s);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  uint64_t store = mkstore(s);
  REQUIRE(sm1::commit(s) == 0);

  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  CHECK("<none>" == read_page(s, store, "a"));
  write_pages(s, store, {{"a", "one"}, {"b", "two"}});
  REQUIRE(sm1::abort(s) == 0);

  sm1::session_t *t = opendb(home.env(), "db");
  REQUIRE(t);
  REQUIRE(sm1::begin(t, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK("one" == read_page(t, store, "a"));
  CHECK("two" == read_page(t, store, "b"));

  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  write_pages(s, store, {{"a", "uno"}, {"b", {}, true}});
  CHECK("uno" == read_page(t, store, "a"));
  CHECK("<none>" == read_page(t, store, "b"));
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::commit(t) == 0);
  REQUIRE(sm1::closedb(t) == 0);
  REQUIRE(sm1::closedb(s) == 0);

  home.reattach();
  s = opendb(home.env(), "db");
  REQUIRE(s);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  CHECK("uno" == read_page(s, store, "a"));
  CHECK("<none>" == read_page(s, store, "b"));
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::closedb(s) == 0);
}

TEST_CASE("page: a session with no transaction reads rows and writes pages") {
  // Verify a session set for no transaction reads settled rows and
  // pins and writes pages, sees the watermark, and can do nothing else
  // (../BTREEINDEX.md §9).
  // 1. Before it is set, each call fails with SM_ERR_NOTRANS.
  // 2. Set, it reads a row committed, gone, and in flight.
  // 3. It writes a page another session reads, and pins it exclusive.
  // 4. A plain read still fails: only these calls take no transaction.
  // 5. gc_watermark holds at an open snapshot, and moves once it ends.
  // 6. Once the store is dropped, each call fails with SM_ERR_NOTFOUND,
  //    and a page it holds pinned is not written.
  home_t home;
  REQUIRE(sm1::mkdb(home.env(), "db", nullptr) == 0);
  sm1::session_t *w = opendb(home.env(), "db");
  sm1::session_t *c = opendb(home.env(), "db");
  REQUIRE(w);
  REQUIRE(c);
  REQUIRE(sm1::begin(w, sm1::xctlevel_t::read_committed) == 0);
  uint64_t store = mkstore(w);
  REQUIRE(sm1::insert(w, store, "row", "v1") == 0);
  REQUIRE(sm1::commit(w) == 0);
  REQUIRE(sm1::begin(w, sm1::xctlevel_t::read_committed) == 0);
  write_page(w, store, "p", "one");
  REQUIRE(sm1::commit(w) == 0);

  sm1::rawpin_t *pin = sm1::rawpin_new();
  std::string_view data;
  sm1::page_t *page = nullptr;
  std::string_view bytes;
  CHECK(-1 == sm1::read_settled(c, store, "row", pin, data));
  CHECK(sm1::SM_ERR_NOTRANS == sm1::errnum());
  CHECK(-1 ==
        sm1::pin_page(c, store, "p", sm1::page_mode_t::sh, 0, page, bytes));
  CHECK(sm1::SM_ERR_NOTRANS == sm1::errnum());

  sm1::set_no_transaction(c);
  CHECK(0 == sm1::read_settled(c, store, "row", pin, data));
  CHECK("v1" == data);
  sm1::unpin(pin);
  CHECK(1 == sm1::read_settled(c, store, "never", pin, data));
  REQUIRE(sm1::begin(w, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::insert(w, store, "running", "v") == 0);
  CHECK(2 == sm1::read_settled(c, store, "running", pin, data));
  REQUIRE(sm1::abort(w) == 0);

  write_page(c, store, "p", "two");
  CHECK("two" == read_page(c, store, "p"));
  REQUIRE(sm1::begin(w, sm1::xctlevel_t::read_committed) == 0);
  CHECK("two" == read_page(w, store, "p"));
  REQUIRE(sm1::commit(w) == 0);

  CHECK(-1 == sm1::read(c, store, "row", data));
  CHECK(sm1::SM_ERR_NOTRANS == sm1::errnum());

  sm1::session_t *old = opendb(home.env(), "db");
  REQUIRE(old);
  REQUIRE(sm1::begin(old, sm1::xctlevel_t::repeatable_read) == 0);
  uint64_t held = sm1::gc_watermark(c);
  REQUIRE(sm1::begin(w, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::insert(w, store, "more", "v") == 0);
  REQUIRE(sm1::commit(w) == 0);
  CHECK(held == sm1::gc_watermark(c));
  REQUIRE(sm1::commit(old) == 0);
  REQUIRE(sm1::closedb(old) == 0);
  CHECK(held < sm1::gc_watermark(c));

  REQUIRE(0 ==
          sm1::pin_page(c, store, "p", sm1::page_mode_t::ex, 0, page, bytes));
  REQUIRE(sm1::begin(w, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::rmstore(w, store) == 0);
  REQUIRE(sm1::commit(w) == 0);
  std::vector<sm1::page_put_t> puts{{page, "p", "three"}};
  CHECK(-1 == sm1::page_write(c, store, puts));
  CHECK(sm1::SM_ERR_NOTFOUND == sm1::errnum());
  sm1::unpin_page(c, page);
  CHECK(-1 == sm1::read_settled(c, store, "row", pin, data));
  CHECK(sm1::SM_ERR_NOTFOUND == sm1::errnum());
  CHECK(-1 ==
        sm1::pin_page(c, store, "p", sm1::page_mode_t::sh, 0, page, bytes));
  CHECK(sm1::SM_ERR_NOTFOUND == sm1::errnum());

  sm1::rawpin_free(pin);
  REQUIRE(sm1::closedb(w) == 0);
  REQUIRE(sm1::closedb(c) == 0);
}

TEST_CASE("page: a pin of one page shuts out a writer of it") {
  // Verify a pin is a latch, through sm1.h.
  // 1. A reader pins a page shared.
  // 2. A writer's exclusive pin of it waits until the reader unpins.
  // 3. A page's key past a frame's tag, and bytes past a frame, fail.
  home_t home;
  REQUIRE(sm1::mkdb(home.env(), "db", nullptr) == 0);
  sm1::session_t *s = opendb(home.env(), "db");
  REQUIRE(s);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  uint64_t store = mkstore(s);
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  write_page(s, store, "a", "one");
  sm1::page_t *pin = nullptr;
  std::string_view bytes;
  REQUIRE(sm1::pin_page(s, store, "a", sm1::page_mode_t::sh, 0, pin, bytes) ==
          0);
  std::atomic<bool> pinned{false};
  std::thread writer([&] {
    sm1::session_t *w = opendb(home.env(), "db");
    sm1::begin(w, sm1::xctlevel_t::read_committed);
    sm1::page_t *p = nullptr;
    std::string_view b;
    if (sm1::pin_page(w, store, "a", sm1::page_mode_t::ex, 0, p, b) == 0) {
      pinned = true;
      sm1::unpin_page(w, p);
    }
    sm1::commit(w);
    sm1::closedb(w);
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  CHECK_FALSE(pinned);
  sm1::unpin_page(s, pin);
  writer.join();
  CHECK(pinned);

  std::string long_key(sm1::page_key_max + 1, 'k');
  CHECK(sm1::pin_page(s, store, long_key, sm1::page_mode_t::sh, 0, pin,
                      bytes) == -1);
  CHECK(sm1::SM_ERR_INVALID == sm1::errnum());
  REQUIRE(sm1::pin_page(s, store, "a", sm1::page_mode_t::ex, 0, pin, bytes) ==
          0);
  std::string big(sm1::page_size + 1, 'b');
  std::vector<sm1::page_put_t> puts{{pin, "a", big}};
  CHECK(sm1::page_write(s, store, puts) == -1);
  CHECK(sm1::SM_ERR_INVALID == sm1::errnum());
  sm1::unpin_page(s, pin);
  CHECK("one" == read_page(s, store, "a"));
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::closedb(s) == 0);
}

TEST_CASE("page: a read that misses never puts back a page replaced") {
  // Verify a miss holds its frame through its read, so a write cannot
  // land between, and no frame holds a page older than RocksDB's.
  // 1. Attach so the pages far outnumber the frames: reads miss.
  // 2. Four readers read the pages at random, missing and filling.
  // 3. A writer rewrites each page with a count that only rises, and
  //    reads it back at once: always what it wrote, never older.
  tmpdir_t tmp;
  REQUIRE(sm1::init(tmp.path()) == 0);
  sm1::env_options_t opt;
  opt.block_cache_bytes = 64 << 10;
  sm1::env_t *env = nullptr;
  REQUIRE_MESSAGE(sm1::attach(tmp.path(), env, &opt) == 0, sm1::errmsg());
  REQUIRE(sm1::mkdb(env, "db", nullptr) == 0);
  sm1::session_t *w = opendb(env, "db");
  REQUIRE(w);
  REQUIRE(sm1::begin(w, sm1::xctlevel_t::read_committed) == 0);
  uint64_t store = mkstore(w);
  REQUIRE(sm1::commit(w) == 0);

  constexpr int pages = 256;
  const std::string pad(4000, 'p');
  auto bytes_of = [&](int n) { return std::to_string(n) + "|" + pad; };
  auto count_of = [](std::string_view b) {
    return std::stoi(std::string(b.substr(0, b.find('|'))));
  };
  REQUIRE(sm1::begin(w, sm1::xctlevel_t::read_committed) == 0);
  for (int p = 0; p < pages; p++) {
    write_page(w, store, "k" + std::to_string(p), bytes_of(0));
  }

  std::atomic<bool> stop{false};
  std::vector<std::thread> readers;
  for (int r = 0; r < 4; r++) {
    readers.emplace_back([&, r] {
      sm1::session_t *s = opendb(env, "db");
      sm1::begin(s, sm1::xctlevel_t::read_committed);
      unsigned x = 12345 + r;
      while (!stop) {
        x = x * 1103515245 + 12345;
        sm1::page_t *page = nullptr;
        std::string_view b;
        std::string key = "k" + std::to_string((x >> 8) % pages);
        if (sm1::pin_page(s, store, key, sm1::page_mode_t::sh, 0, page, b) ==
            0) {
          sm1::unpin_page(s, page);
        }
      }
      sm1::commit(s);
      sm1::closedb(s);
    });
  }
  std::vector<int> counts(pages, 0);
  int stale = 0;
  for (int i = 0; i < 4000; i++) {
    int p = (i * 7) % pages;
    std::string key = "k" + std::to_string(p);
    write_page(w, store, key, bytes_of(++counts[p]));
    sm1::page_t *page = nullptr;
    std::string_view b;
    REQUIRE(sm1::pin_page(w, store, key, sm1::page_mode_t::sh, 0, page, b) ==
            0);
    if (count_of(b) != counts[p]) {
      stale++;
    }
    sm1::unpin_page(w, page);
  }
  stop = true;
  for (auto &th : readers) {
    th.join();
  }
  CHECK(0 == stale);
  REQUIRE(sm1::commit(w) == 0);
  REQUIRE(sm1::closedb(w) == 0);
  REQUIRE(sm1::detach(env, 1) == 0);
}

TEST_CASE("page: dropped by prefix, with their frames") {
  // Verify sm1::page_drop removes the pages under a prefix alone.
  // 1. Write pages under "i1", "i10" and "i2", and read each into
  //    the cache.
  // 2. Drop "i1": its pages, "i10"'s included, read as none, though
  //    they were cached; "i2"'s are still there.
  // 3. A page made again under "i1" reads as the new one.
  home_t home;
  REQUIRE(sm1::mkdb(home.env(), "db", nullptr) == 0);
  sm1::session_t *s = opendb(home.env(), "db");
  REQUIRE(s);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  uint64_t store = mkstore(s);
  for (const char *k : {"i1/0", "i1/1", "i10/0", "i2/0", "i2/1"}) {
    write_page(s, store, k, std::string("v") + k);
    CHECK(std::string("v") + k == read_page(s, store, k));
  }
  REQUIRE(sm1::page_drop(s, store, "i1") == 0);
  CHECK("<none>" == read_page(s, store, "i1/0"));
  CHECK("<none>" == read_page(s, store, "i1/1"));
  CHECK("<none>" == read_page(s, store, "i10/0"));
  CHECK("vi2/0" == read_page(s, store, "i2/0"));
  CHECK("vi2/1" == read_page(s, store, "i2/1"));
  write_page(s, store, "i1/0", "again");
  CHECK("again" == read_page(s, store, "i1/0"));
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::closedb(s) == 0);
}

TEST_CASE("page: a drop that finds no page does nothing") {
  // Verify sm1::page_drop writes nothing where no page is, as when a tree is
  // made in a new store, and so looks through no frame (ISSUE.md 2.42); and
  // that it misses no page, in memory or in files.
  // 1. Write a page under "i2", and a row. Drop "i1", which has no page:
  //    RocksDB's sequence number stays, and "i2"'s page is still there.
  // 2. Write a page under "i1", and drop it: the number moves, and the page
  //    is gone. Drop it again: the number stays.
  // 3. Write it again, and compact the store, so that it is in a file
  //    alone. Drop it: it is gone.
  // 4. Write it again: it reads as the new one.
  home_t home;
  REQUIRE(sm1::mkdb(home.env(), "db", nullptr) == 0);
  sm1::session_t *s = opendb(home.env(), "db");
  REQUIRE(s);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  uint64_t store = mkstore(s);
  put(s, store, "i1row", "r");
  write_page(s, store, "i2/0", "two");
  const auto seqno = [&] {
    return sm1_internal::db_store(s->db, store).rdb->GetLatestSequenceNumber();
  };
  // 1.
  uint64_t before = seqno();
  REQUIRE(sm1::page_drop(s, store, "i1") == 0);
  CHECK(seqno() == before);
  CHECK("two" == read_page(s, store, "i2/0"));
  // 2.
  write_page(s, store, "i1/0", "one");
  before = seqno();
  REQUIRE(sm1::page_drop(s, store, "i1") == 0);
  CHECK(seqno() > before);
  CHECK("<none>" == read_page(s, store, "i1/0"));
  before = seqno();
  REQUIRE(sm1::page_drop(s, store, "i1") == 0);
  CHECK(seqno() == before);
  // 3.
  write_page(s, store, "i1/0", "file");
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::compact(s, store) == 0);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  CHECK("file" == read_page(s, store, "i1/0"));
  REQUIRE(sm1::page_drop(s, store, "i1") == 0);
  CHECK("<none>" == read_page(s, store, "i1/0"));
  CHECK("two" == read_page(s, store, "i2/0"));
  // 4.
  write_page(s, store, "i1/0", "again");
  CHECK("again" == read_page(s, store, "i1/0"));
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::closedb(s) == 0);
}

TEST_CASE("page: a session's copy is good until its page changes") {
  // Verify a copy of a page reads as it was until the page is changed
  // or dropped, and is the session's own.
  // 1. Pin a page, keep a copy, unpin: the copy reads as the page.
  // 2. A read of the page by another session leaves the copy good.
  // 3. The page written again: the copy is no longer good; a new
  //    copy is.
  // 4. Another key, or another store, has no copy.
  // 5. The page dropped: the copy is no longer good.
  // 6. One copy past the most a session keeps drops the others.
  home_t home;
  REQUIRE(sm1::mkdb(home.env(), "db", nullptr) == 0);
  sm1::session_t *s = opendb(home.env(), "db");
  sm1::session_t *s2 = opendb(home.env(), "db");
  REQUIRE(s);
  REQUIRE(s2);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  uint64_t store = mkstore(s);
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::begin(s2, sm1::xctlevel_t::read_committed) == 0);
  write_page(s, store, "r/0", "one");
  auto keep = [&](std::string_view key) {
    sm1::page_t *page = nullptr;
    std::string_view bytes;
    REQUIRE(0 ==
            sm1::pin_page(s, store, key, sm1::page_mode_t::sh, 0, page, bytes));
    sm1::keep_page_copy(s, store, key, page, bytes);
    sm1::unpin_page(s, page);
  };
  auto copy = [&](uint64_t st, std::string_view key) {
    std::string_view bytes;
    return sm1::page_copy(s, st, key, bytes) ? std::string(bytes)
                                             : std::string("<none>");
  };
  keep("r/0");
  CHECK("one" == copy(store, "r/0"));

  CHECK("one" == read_page(s2, store, "r/0"));
  CHECK("one" == copy(store, "r/0"));

  write_page(s2, store, "r/0", "two");
  CHECK("<none>" == copy(store, "r/0"));
  keep("r/0");
  CHECK("two" == copy(store, "r/0"));

  CHECK("<none>" == copy(store, "r/1"));
  CHECK("<none>" == copy(store + 1, "r/0"));

  REQUIRE(0 == sm1::page_drop(s2, store, "r"));
  CHECK("<none>" == copy(store, "r/0"));

  for (size_t i = 0; i <= sm1::page_copies_max; i++) {
    std::string key = "c/" + std::to_string(i);
    write_page(s, store, key, key);
    keep(key);
  }
  CHECK("<none>" == copy(store, "c/0"));
  std::string last = "c/" + std::to_string(sm1::page_copies_max);
  CHECK(last == copy(store, last));
  REQUIRE(sm1::commit(s2) == 0);
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::closedb(s2) == 0);
  REQUIRE(sm1::closedb(s) == 0);
}

TEST_CASE("page: sessions share one copy of a page") {
  // Verify two sessions' copies of one page are one copy, until the
  // page changes.
  // 1. Two sessions keep a copy of a page: their bytes lie at one
  //    address.
  // 2. The page written again: neither copy is good; one session's
  //    new copy is the new bytes, and the other's, kept after it, is
  //    the same copy.
  home_t home;
  REQUIRE(sm1::mkdb(home.env(), "db", nullptr) == 0);
  sm1::session_t *s1 = opendb(home.env(), "db");
  sm1::session_t *s2 = opendb(home.env(), "db");
  REQUIRE(s1);
  REQUIRE(s2);
  REQUIRE(sm1::begin(s1, sm1::xctlevel_t::read_committed) == 0);
  uint64_t store = mkstore(s1);
  REQUIRE(sm1::commit(s1) == 0);
  REQUIRE(sm1::begin(s1, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::begin(s2, sm1::xctlevel_t::read_committed) == 0);
  write_page(s1, store, "r/0", "one");
  auto keep = [&](sm1::session_t *s) {
    sm1::page_t *page = nullptr;
    std::string_view bytes;
    REQUIRE(0 == sm1::pin_page(s, store, "r/0", sm1::page_mode_t::sh, 0, page,
                               bytes));
    sm1::keep_page_copy(s, store, "r/0", page, bytes);
    sm1::unpin_page(s, page);
  };
  auto copy = [&](sm1::session_t *s, std::string_view &bytes) {
    return sm1::page_copy(s, store, "r/0", bytes);
  };
  std::string_view b1, b2;
  keep(s1);
  keep(s2);
  REQUIRE(copy(s1, b1));
  REQUIRE(copy(s2, b2));
  CHECK("one" == b1);
  CHECK(b1.data() == b2.data());

  write_page(s2, store, "r/0", "two");
  CHECK_FALSE(copy(s1, b1));
  CHECK_FALSE(copy(s2, b2));
  keep(s1);
  keep(s2);
  REQUIRE(copy(s1, b1));
  REQUIRE(copy(s2, b2));
  CHECK("two" == b1);
  CHECK(b1.data() == b2.data());
  REQUIRE(sm1::commit(s2) == 0);
  REQUIRE(sm1::commit(s1) == 0);
  REQUIRE(sm1::closedb(s2) == 0);
  REQUIRE(sm1::closedb(s1) == 0);
}

TEST_CASE("page: no version meets a page") {
  // Verify pages and versions of one store keep apart.
  // 1. In a chained store, write a version and pages under the same
  //    user key; update the version so an old one is chained.
  // 2. A scan of the store and a read of the key give the version;
  //    the page reads as written.
  // 3. Compaction, through the GC filter, keeps the page.
  // 4. With an old version compaction has not seen, reattached: the
  //    pages and the version read as written.
  // 5. A store holding only pages is empty to a load, and a rollback
  //    of the load to a savepoint before it leaves the pages.
  home_t home;
  REQUIRE(sm1::mkdb(home.env(), "db", nullptr) == 0);
  sm1::session_t *s = opendb(home.env(), "db");
  REQUIRE(s);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  uint64_t store = 0;
  REQUIRE(sm1::mkstore(s, store, false, true) == 0);
  uint64_t bare = mkstore(s);
  REQUIRE(sm1::commit(s) == 0);

  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::chain_insert(s, store, "k", "v1") == 0);
  write_page(s, store, "k", "page");
  write_page(s, store, std::string(8, '\xff'), "last page");
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::chain_update(s, store, "k", "v2") == 0);
  REQUIRE(sm1::commit(s) == 0);

  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  std::string_view data;
  REQUIRE(sm1::chain_read(s, store, "k", data) == 0);
  CHECK("v2" == data);
  sm1::scan_t *c = nullptr;
  REQUIRE(sm1::chain_scan(s, store, nullptr, 0, 0, nullptr, 0, 0, c) == 0);
  std::string_view key;
  int rows = 0;
  while (sm1::scannxt(c, key, data) == 0) {
    CHECK("k" == key);
    rows++;
  }
  sm1::scanend(c);
  CHECK(1 == rows);
  CHECK("page" == read_page(s, store, "k"));
  REQUIRE(sm1::commit(s) == 0);

  rocksdb::CompactRangeOptions copt;
  copt.bottommost_level_compaction = rocksdb::BottommostLevelCompaction::kForce;
  REQUIRE(s->db->rdb
              ->CompactRange(copt, sm1_internal::db_store(s->db, store).cf,
                             nullptr, nullptr)
              .ok());
  // An old version compaction has not seen.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::chain_update(s, store, "k", "v3") == 0);
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::closedb(s) == 0);

  home.reattach();
  s = opendb(home.env(), "db");
  REQUIRE(s);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  CHECK("page" == read_page(s, store, "k"));
  CHECK("last page" == read_page(s, store, std::string(8, '\xff')));
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::chain_read(s, store, "k", data) == 0);
  CHECK("v3" == data);
  REQUIRE(sm1::commit(s) == 0);

  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  write_page(s, bare, "meta", "m");
  bool empty = false;
  REQUIRE(sm1::store_empty(s, bare, empty) == 0);
  CHECK(empty);
  REQUIRE(sm1::savepoint(s) == 1);
  sm1::loader_t *l = nullptr;
  REQUIRE_MESSAGE(sm1::load_open(s, bare, l) == 0, sm1::errmsg());
  size_t stream = 0;
  REQUIRE(sm1::load_stream(l, true, stream) == 0);
  REQUIRE(sm1::load_put(l, stream, "row", "r") == 0);
  REQUIRE(sm1::load_close(l) == 0);
  CHECK("r" == get(s, bare, "row"));
  REQUIRE(sm1::rollback(s, 1) == 0);
  CHECK("<none>" == get(s, bare, "row"));
  CHECK("m" == read_page(s, bare, "meta"));
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::closedb(s) == 0);
}

TEST_CASE("page: the bytes of a prefix's pages") {
  // Verify sm1::page_approxsize counts a prefix's pages alone.
  // 1. Write 200 pages of 4 KB under "a", one under "b".
  // 2. Before a flush they are in memtables: "a"'s more than "b"'s,
  //    "c"'s none.
  // 3. Compacted, they are in files: "a"'s over 400 KB, "c"'s none.
  home_t home;
  REQUIRE(sm1::mkdb(home.env(), "db", nullptr) == 0);
  sm1::session_t *s = opendb(home.env(), "db");
  REQUIRE(s);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  uint64_t store = mkstore(s);
  // Bytes that do not compress, as a page's keys mostly do not.
  std::string bytes(4096, '\0');
  uint64_t x = 88172645463325252ULL;
  auto fill = [&] {
    for (char &c : bytes) {
      x ^= x << 13;
      x ^= x >> 7;
      x ^= x << 17;
      c = static_cast<char>(x);
    }
  };
  for (int i = 0; i < 200; i++) {
    fill();
    write_page(s, store, "a" + std::to_string(1000 + i), bytes);
  }
  write_page(s, store, "b", bytes);
  uint64_t ad = 0, am = 0, bd = 0, bm = 0, cd = 0, cm = 0;
  REQUIRE(sm1::page_approxsize(s, store, "a", ad, am) == 0);
  REQUIRE(sm1::page_approxsize(s, store, "b", bd, bm) == 0);
  REQUIRE(sm1::page_approxsize(s, store, "c", cd, cm) == 0);
  CHECK(am > bm);
  CHECK(0u == cd + cm);
  REQUIRE(sm1::compact(s, store) == 0);
  REQUIRE(sm1::page_approxsize(s, store, "a", ad, am) == 0);
  REQUIRE(sm1::page_approxsize(s, store, "c", cd, cm) == 0);
  CHECK(ad > 400u * 1000);
  CHECK(0u == cd + cm);
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::closedb(s) == 0);
}

TEST_CASE("page: a page not inner is evicted before an inner page") {
  // Verify every page written is in the pool, and which outlast which.
  // 1. Attach with the fewest frames a pool has.
  // 2. Write a page "once" and an inner page.
  // 3. Write as many other pages as there are frames, and two more.
  // 4. "once" is gone; the inner page stayed, and the last page
  //    written, not inner, is in the pool.
  tmpdir_t tmp;
  REQUIRE(sm1::init(tmp.path()) == 0);
  sm1::env_options_t opt;
  opt.block_cache_bytes = 256 << 10;
  sm1::env_t *env = nullptr;
  REQUIRE_MESSAGE(sm1::attach(tmp.path(), env, &opt) == 0, sm1::errmsg());
  REQUIRE(sm1::mkdb(env, "db", nullptr) == 0);
  sm1::session_t *s = opendb(env, "db");
  REQUIRE(s);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  uint64_t store = mkstore(s);
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  write_page(s, store, "once", "a");
  write_pages(s, store, {{"inner", "c", false, sm1::page_inner}});
  const std::string pad(4000, 'p');
  int others = static_cast<int>(sm1_internal::bufpool_min_frames);
  for (int i = 0; i < others; i++) {
    write_page(s, store, "k" + std::to_string(i), pad);
  }
  CHECK_FALSE(sm1::page_cached(s, store, "once"));
  CHECK(sm1::page_cached(s, store, "inner"));
  CHECK(sm1::page_cached(s, store, "k" + std::to_string(others - 1)));
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::closedb(s) == 0);
  REQUIRE(sm1::detach(env, 1) == 0);
}

TEST_CASE("page: a good copy keeps its page in the pool") {
  // Verify a page read from a session's copy, never pinned again, is
  // not evicted while the copy is read, so the copy stays good.
  // 1. Attach with the fewest frames a pool has.
  // 2. Write an inner page, and keep a copy of it.
  // 3. Write three times as many other pages as there are frames,
  //    reading the copy after each: it is good every time.
  // 4. The page is still in the pool.
  tmpdir_t tmp;
  REQUIRE(sm1::init(tmp.path()) == 0);
  sm1::env_options_t opt;
  opt.block_cache_bytes = 256 << 10;
  sm1::env_t *env = nullptr;
  REQUIRE_MESSAGE(sm1::attach(tmp.path(), env, &opt) == 0, sm1::errmsg());
  REQUIRE(sm1::mkdb(env, "db", nullptr) == 0);
  sm1::session_t *s = opendb(env, "db");
  REQUIRE(s);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  uint64_t store = mkstore(s);
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  write_pages(s, store, {{"root", "r", false, sm1::page_inner}});
  sm1::page_t *page = nullptr;
  std::string_view bytes;
  REQUIRE(0 == sm1::pin_page(s, store, "root", sm1::page_mode_t::sh,
                             sm1::page_inner, page, bytes));
  sm1::keep_page_copy(s, store, "root", page, bytes);
  sm1::unpin_page(s, page);
  const std::string pad(4000, 'p');
  int others = 3 * static_cast<int>(sm1_internal::bufpool_min_frames);
  int good = 0;
  for (int i = 0; i < others; i++) {
    write_page(s, store, "k" + std::to_string(i), pad);
    std::string_view copy;
    good += sm1::page_copy(s, store, "root", copy) && "r" == copy ? 1 : 0;
  }
  CHECK(others == good);
  CHECK(sm1::page_cached(s, store, "root"));
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::closedb(s) == 0);
  REQUIRE(sm1::detach(env, 1) == 0);
}

TEST_CASE("page: dropped outside a transaction, after a commit") {
  // Verify sm1::page_drop with no transaction active, as an
  // on_commit function makes it.
  // 1. Write pages under "t"; commit with a function that drops them.
  // 2. After the commit they are gone, read in a new transaction.
  // 3. A store dropped is no error, outside a transaction.
  // 4. Outside a transaction, store 0 and a prefix too long are refused,
  //    each with its own message.
  home_t home;
  REQUIRE(sm1::mkdb(home.env(), "db", nullptr) == 0);
  sm1::session_t *s = opendb(home.env(), "db");
  REQUIRE(s);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  uint64_t store = mkstore(s);
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  write_page(s, store, "t1", "a");
  write_page(s, store, "t2", "b");
  write_page(s, store, "u1", "c");
  int rc = -2;
  REQUIRE(sm1::on_commit(s, [&] { rc = sm1::page_drop(s, store, "t"); }) == 0);
  REQUIRE(sm1::commit(s) == 0);
  CHECK(0 == rc);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  CHECK("<none>" == read_page(s, store, "t1"));
  CHECK("<none>" == read_page(s, store, "t2"));
  CHECK("c" == read_page(s, store, "u1"));
  REQUIRE(sm1::rmstore(s, store) == 0);
  REQUIRE(sm1::commit(s) == 0);
  CHECK(0 == sm1::page_drop(s, store, "u"));

  // 4.
  CHECK(-1 == sm1::page_drop(s, 0, "u"));
  CHECK(sm1::SM_ERR_INVALID == sm1::errnum());
  CHECK(std::string(sm1::errmsg()) == "store 0 holds no pages");
  CHECK(-1 == sm1::page_drop(s, store, std::string(sm1::max_keylen, 'k')));
  CHECK(sm1::SM_ERR_INVALID == sm1::errnum());
  CHECK(std::string(sm1::errmsg()) == "a page's key is too long");
  REQUIRE(sm1::closedb(s) == 0);
}

TEST_CASE("keys_drop removes every version under a prefix, and no more") {
  // Verify sm1::keys_drop, by which a dropped LSM index's entries go: it
  // takes every version of the keys under a prefix, from a commit on, and
  // nothing beside them.
  // 1. Commit keys under "a\xFF", one of them updated and one erased, keys
  //    on both sides of the prefix, and a page under it.
  // 2. In a transaction it is SM_ERR_INTRANS. With no session, store 0, or
  //    no prefix, it is SM_ERR_INVALID.
  // 3. Put it on a transaction that aborts: every key reads as before.
  // 4. Put it on one that commits: no key is under the prefix, in any
  //    version, and the keys beside it and the page read as before.
  // 5. Do it again: it writes nothing, as RocksDB's sequence number shows.
  // 6. Compact the store, and attach again: the keys are still gone.
  // 7. A key put there later reads as any does, and its update too.
  // 8. A store dropped is no error.
  home_t home;
  REQUIRE(sm1::mkdb(home.env(), "db", nullptr) == 0);
  sm1::session_t *s = opendb(home.env(), "db");
  REQUIRE(s);
  const auto begin = [&] {
    REQUIRE(0 == sm1::begin(s, sm1::xctlevel_t::read_committed));
  };
  begin();
  const uint64_t store = mkstore(s);
  const std::string p = "a\xFF";
  for (const std::string &k : {std::string("a\xFE\xFF"), p + "1", p + "2",
                               p + "3", std::string("b"), std::string("b1")}) {
    put(s, store, k, "one");
  }
  write_page(s, store, p + "1", "page");
  REQUIRE(0 == sm1::commit(s));
  begin();
  REQUIRE(0 == sm1::update(s, store, p + "2", "two"));
  REQUIRE(0 == sm1::erase(s, store, p + "3"));
  REQUIRE(0 == sm1::commit(s));
  // The version keys of class 0x00 in [lo, hi), live or not.
  const auto versions = [&](const std::string &lo, const std::string &hi) {
    const sm1_internal::store_t st = sm1_internal::db_store(s->db, store);
    rocksdb::ReadOptions ro;
    ro.total_order_seek = true;
    std::unique_ptr<rocksdb::Iterator> it(st.rdb->NewIterator(ro, st.cf));
    const std::string from = std::string(1, '\0') + lo;
    const std::string to = std::string(1, '\0') + hi;
    int n = 0;
    for (it->Seek(from); it->Valid() && it->key().compare(to) < 0; it->Next()) {
      n++;
    }
    return n;
  };
  REQUIRE(5 == versions(p, "b"));

  // 2.
  begin();
  CHECK(-1 == sm1::keys_drop(s, store, p));
  CHECK(sm1::SM_ERR_INTRANS == sm1::errnum());
  REQUIRE(0 == sm1::abort(s));
  CHECK(-1 == sm1::keys_drop(nullptr, store, p));
  CHECK(sm1::SM_ERR_INVALID == sm1::errnum());
  CHECK(-1 == sm1::keys_drop(s, 0, p));
  CHECK(sm1::SM_ERR_INVALID == sm1::errnum());
  CHECK(-1 == sm1::keys_drop(s, store, ""));
  CHECK(sm1::SM_ERR_INVALID == sm1::errnum());
  CHECK(5 == versions(p, "b"));

  // 3.
  int rc = -2;
  begin();
  REQUIRE(0 == sm1::on_commit(s, [&] { rc = sm1::keys_drop(s, store, p); }));
  REQUIRE(0 == sm1::abort(s));
  CHECK(-2 == rc);
  CHECK(5 == versions(p, "b"));

  // 4.
  begin();
  REQUIRE(0 == sm1::on_commit(s, [&] { rc = sm1::keys_drop(s, store, p); }));
  REQUIRE(0 == sm1::commit(s));
  CHECK(0 == rc);
  const auto check = [&] {
    CHECK(0 == versions(p, "b"));
    begin();
    for (const char *t : {"1", "2", "3"}) {
      std::string_view v;
      CHECK(1 == sm1::read(s, store, p + t, v));
    }
    CHECK("one" == get(s, store, "a\xFE\xFF"));
    CHECK("one" == get(s, store, "b"));
    CHECK("one" == get(s, store, "b1"));
    CHECK("page" == read_page(s, store, p + "1"));
    REQUIRE(0 == sm1::commit(s));
  };
  check();

  // 5.
  const auto seqno = [&] {
    return sm1_internal::db_store(s->db, store).rdb->GetLatestSequenceNumber();
  };
  const uint64_t before = seqno();
  CHECK(0 == sm1::keys_drop(s, store, p));
  CHECK(before == seqno());

  // 6.
  REQUIRE(0 == sm1::compact(s, store));
  check();
  REQUIRE(0 == sm1::closedb(s));
  home.detach();
  home.attach();
  s = opendb(home.env(), "db");
  REQUIRE(s);
  check();

  // 7.
  begin();
  put(s, store, p + "1", "new");
  REQUIRE(0 == sm1::commit(s));
  begin();
  CHECK("new" == get(s, store, p + "1"));
  REQUIRE(0 == sm1::update(s, store, p + "1", "newer"));
  REQUIRE(0 == sm1::commit(s));
  begin();
  CHECK("newer" == get(s, store, p + "1"));

  // 8.
  REQUIRE(0 == sm1::rmstore(s, store));
  REQUIRE(0 == sm1::commit(s));
  CHECK(0 == sm1::keys_drop(s, store, p));
  REQUIRE(0 == sm1::closedb(s));
}

TEST_CASE("keys_drop takes a prefix of any length") {
  // Verify the bounds of sm1::keys_drop's range: a version key ends in 12
  // bytes that are not the userkey's, and a prefix that long must not lose
  // its own last bytes to them (ISSUE.md 1.124).
  // For prefixes of 1 to 30 bytes, as they are, with a last byte 0xFF, and
  // of 0xFF alone, each in a store of its own:
  // 1. Commit keys that start with the prefix, the prefix itself one of
  //    them, and keys that do not: beside it, shorter than it, and short
  //    and long ones far from it. Then update each.
  // 2. Drop the prefix.
  // 3. Every key that starts with it is gone, and every other one reads as
  //    before.
  // 4. The store holds both versions of each other key, and no more.
  home_t home;
  REQUIRE(sm1::mkdb(home.env(), "db", nullptr) == 0);
  sm1::session_t *s = opendb(home.env(), "db");
  REQUIRE(s);
  const auto begin = [&] {
    REQUIRE(0 == sm1::begin(s, sm1::xctlevel_t::read_committed));
  };
  std::vector<std::string> prefixes;
  for (size_t n : {1, 2, 10, 11, 12, 13, 14, 24, 25, 30}) {
    prefixes.push_back(std::string(n, 'k'));
    prefixes.push_back(std::string(n, 'k') + '\xFF');
    prefixes.push_back(std::string(n, '\xFF'));
  }
  for (const std::string &p : prefixes) {
    CAPTURE(p.size());
    CAPTURE(rocksdb::Slice(p).ToString(true));
    // 1.
    std::set<std::string> keys = {p, p + '\0', p + "1",
                                  p + std::string(20, 'x'), p + '\xFF'};
    for (char c : {'a', 'j', 'l', '\xFE'}) {
      for (size_t n : {1, 11, 12, 13, 30}) {
        keys.insert(std::string(n, c));
      }
    }
    for (int d : {-1, 1}) {
      std::string beside = p;
      beside.back() = static_cast<char>(beside.back() + d);
      keys.insert(beside);
      keys.insert(beside + std::string(12, 'x'));
    }
    if (p.size() > 1) {
      keys.insert(p.substr(0, p.size() - 1));
      keys.insert(p.substr(0, 1));
    }
    begin();
    const uint64_t store = mkstore(s);
    for (const std::string &k : keys) {
      put(s, store, k, "one");
    }
    REQUIRE(0 == sm1::commit(s));
    begin();
    for (const std::string &k : keys) {
      REQUIRE(0 == sm1::update(s, store, k, "two"));
    }
    REQUIRE(0 == sm1::commit(s));

    // 2.
    CHECK(0 == sm1::keys_drop(s, store, p));

    // 3.
    int kept = 0;
    begin();
    for (const std::string &k : keys) {
      CAPTURE(rocksdb::Slice(k).ToString(true));
      std::string_view v;
      const int rc = sm1::read(s, store, k, v);
      if (k.starts_with(p)) {
        CHECK(1 == rc);
      } else {
        CHECK(0 == rc);
        kept++;
      }
    }
    REQUIRE(0 == sm1::commit(s));

    // 4.
    const sm1_internal::store_t st = sm1_internal::db_store(s->db, store);
    rocksdb::ReadOptions ro;
    ro.total_order_seek = true;
    std::unique_ptr<rocksdb::Iterator> it(st.rdb->NewIterator(ro, st.cf));
    int versions = 0;
    for (it->SeekToFirst(); it->Valid() && it->key()[0] == '\0'; it->Next()) {
      versions++;
    }
    CHECK(2 * kept == versions);
  }
  REQUIRE(0 == sm1::closedb(s));
}

TEST_CASE("a drop by prefix after a commit never writes to a dropped store") {
  // Verify sm1::page_drop and sm1::keys_drop, outside a transaction, hold
  // the store against a drop of it: a write to a dropped column family
  // fails every later write of the database (ISSUE.md 1.121).
  // For each of the two calls:
  // 1. Commit a store with a key and a page under "i", and a second store.
  // 2. Call it, outside a transaction. Between its look for keys and its
  //    write, a thread of its own drops the store, commits, and runs the
  //    GC, which drops the column family. Give that 300 ms.
  // 3. The store was still there at the write, as the drop waited for the
  //    call, which succeeds. Then the store goes: at that GC run, or at a
  //    later one if the watermark had not passed the drop yet.
  // 4. A commit to the second store works.
  for (bool keys : {false, true}) {
    CAPTURE(keys);
    home_t home;
    REQUIRE(0 == sm1::mkdb(home.env(), "db", nullptr));
    sm1::session_t *s = opendb(home.env(), "db");
    REQUIRE(s);
    REQUIRE(0 == sm1::begin(s, sm1::xctlevel_t::read_committed));
    const uint64_t store = mkstore(s), other = mkstore(s);
    put(s, store, "i1", "one");
    write_page(s, store, "i1", "page");
    REQUIRE(0 == sm1::commit(s));
    sm1_internal::db_t *db = s->db;

    // 2.
    std::future<bool> dropped;
    bool there = false;
    db->test_before_drop_range = [&] {
      dropped = std::async(std::launch::async, [&] {
        sm1::session_t *s2 = opendb(home.env(), "db");
        const bool ok = s2 &&
                        0 == sm1::begin(s2, sm1::xctlevel_t::read_committed) &&
                        0 == sm1::rmstore(s2, store) && 0 == sm1::commit(s2);
        sm1_internal::gc_run_once(db);
        sm1::closedb(s2);
        return ok;
      });
      dropped.wait_for(std::chrono::milliseconds(300));
      there = nullptr != sm1_internal::db_store(db, store).cf;
    };
    const int rc =
        keys ? sm1::keys_drop(s, store, "i") : sm1::page_drop(s, store, "i");
    db->test_before_drop_range = nullptr;

    // 3.
    CHECK_MESSAGE(0 == rc, sm1::errmsg());
    CHECK(there);
    REQUIRE(dropped.valid());
    CHECK(dropped.get());
    for (int i = 0; i < 1000 && sm1_internal::db_store(db, store).cf; i++) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(nullptr == sm1_internal::db_store(db, store).cf);

    // 4.
    REQUIRE(0 == sm1::begin(s, sm1::xctlevel_t::read_committed));
    CHECK_MESSAGE(0 == sm1::insert(s, other, "k", "v"), sm1::errmsg());
    CHECK_MESSAGE(0 == sm1::commit(s), sm1::errmsg());
    sm1::closedb(s);
  }
}

TEST_CASE("a drop by prefix passes over a store that is being dropped") {
  // Verify sm1::page_drop and sm1::keys_drop, outside a transaction, do not
  // wait for a transaction that drops the store, and do nothing.
  // 1. Commit a store with a key and a page under "i".
  // 2. A second session drops the store, and does not commit. Both calls
  //    return 0 at once, and RocksDB's sequence number stays.
  // 3. It aborts: the key and the page are still there.
  // 4. Both calls work now: the key and the page are gone.
  home_t home;
  REQUIRE(0 == sm1::mkdb(home.env(), "db", nullptr));
  sm1::session_t *s = opendb(home.env(), "db");
  sm1::session_t *s2 = opendb(home.env(), "db");
  REQUIRE(s);
  REQUIRE(s2);
  const auto begin = [](sm1::session_t *x) {
    REQUIRE(0 == sm1::begin(x, sm1::xctlevel_t::read_committed));
  };
  begin(s);
  const uint64_t store = mkstore(s);
  put(s, store, "i1", "one");
  write_page(s, store, "i1", "page");
  REQUIRE(0 == sm1::commit(s));

  // 2.
  begin(s2);
  REQUIRE(0 == sm1::rmstore(s2, store));
  const auto seqno = [&] {
    return sm1_internal::db_store(s->db, store).rdb->GetLatestSequenceNumber();
  };
  const uint64_t before = seqno();
  CHECK(0 == sm1::page_drop(s, store, "i"));
  CHECK(0 == sm1::keys_drop(s, store, "i"));
  CHECK(before == seqno());

  // 3.
  REQUIRE(0 == sm1::abort(s2));
  begin(s);
  CHECK("one" == get(s, store, "i1"));
  CHECK("page" == read_page(s, store, "i1"));
  REQUIRE(0 == sm1::commit(s));

  // 4.
  CHECK(0 == sm1::page_drop(s, store, "i"));
  CHECK(0 == sm1::keys_drop(s, store, "i"));
  begin(s);
  std::string_view v;
  CHECK(1 == sm1::read(s, store, "i1", v));
  CHECK("<none>" == read_page(s, store, "i1"));
  REQUIRE(0 == sm1::commit(s));
  REQUIRE(0 == sm1::closedb(s2));
  REQUIRE(0 == sm1::closedb(s));
}

TEST_CASE("a drop by prefix after a commit keeps the caller's cursors") {
  // Verify sm1::page_drop and sm1::keys_drop, run by a commit, free no
  // cursor the caller has yet to end (ISSUE.md 1.127).
  // For each of the two calls:
  // 1. Commit a store with a key and a page under "i", and a second store
  //    with a row.
  // 2. Open a cursor on the second store, register the call on the first
  //    with sm1::on_commit, and commit. The call succeeds.
  // 3. The session still lists the cursor, and a read of it fails with
  //    SM_ERR_SCANCLOSED. End it: the session lists none.
  // 4. Do step 2 again, and do not end the cursor: the next begin frees it.
  for (bool keys : {false, true}) {
    CAPTURE(keys);
    home_t home;
    REQUIRE(0 == sm1::mkdb(home.env(), "db", nullptr));
    sm1::session_t *s = opendb(home.env(), "db");
    REQUIRE(s);
    REQUIRE(0 == sm1::begin(s, sm1::xctlevel_t::read_committed));
    const uint64_t store = mkstore(s), other = mkstore(s);
    put(s, store, "i1", "one");
    write_page(s, store, "i1", "page");
    put(s, other, "k", "v");
    REQUIRE(0 == sm1::commit(s));

    std::string_view k, d;
    for (bool end_it : {true, false}) {
      CAPTURE(end_it);
      // 2.
      REQUIRE(0 == sm1::begin(s, sm1::xctlevel_t::read_committed));
      sm1::scan_t *c = scan(s, other, nullptr, 0, 0, nullptr, 0, 0);
      REQUIRE_MESSAGE(c, sm1::errmsg());
      REQUIRE(0 == sm1::scannxt(c, k, d));
      int rc = -1;
      REQUIRE(0 == sm1::on_commit(s, [&] {
                rc = keys ? sm1::keys_drop(s, store, "i")
                          : sm1::page_drop(s, store, "i");
              }));
      REQUIRE(0 == sm1::commit(s));
      CHECK(0 == rc);

      // 3. The list is read first: a cursor it lost is freed memory.
      REQUIRE(1 == s->scans.count(c));
      if (end_it) {
        CHECK(-1 == sm1::scannxt(c, k, d));
        CHECK(sm1::SM_ERR_SCANCLOSED == sm1::errnum());
        sm1::scanend(c);
        CHECK(s->scans.empty());
      }
    }

    // 4.
    REQUIRE(0 == sm1::begin(s, sm1::xctlevel_t::read_committed));
    CHECK(s->scans.empty());
    REQUIRE(0 == sm1::commit(s));
    REQUIRE(0 == sm1::closedb(s));
  }
}

TEST_CASE("page: a store's checks made once, for many pins") {
  // Verify page_enter checks a call on a store, and a pin by its handle
  // makes none of its own.
  // 1. With no transaction, store 0, and a store never made, it fails
  //    as a pin does.
  // 2. Its handle pins pages, of either mode, as a pin by the store's
  //    id does, and a page there is none of is 1.
  // 3. A store dropped in the transaction is gone to page_enter, and
  //    stays good to a handle taken before, until the commit.
  home_t home;
  REQUIRE(sm1::mkdb(home.env(), "db", nullptr) == 0);
  sm1::session_t *s = opendb(home.env(), "db");
  REQUIRE(s);
  const sm1::page_store_t *h = nullptr;
  CHECK(sm1::page_enter(s, 1, h) == -1);
  CHECK(sm1::SM_ERR_NOTRANS == sm1::errnum());
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  uint64_t store = mkstore(s);
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  CHECK(sm1::page_enter(s, 0, h) == -1);
  CHECK(sm1::SM_ERR_INVALID == sm1::errnum());
  CHECK(sm1::page_enter(s, store + 1000, h) == -1);
  CHECK(sm1::SM_ERR_NOTFOUND == sm1::errnum());

  write_page(s, store, "a", "one");
  REQUIRE(sm1::page_enter(s, store, h) == 0);
  sm1::page_t *pin = nullptr;
  std::string_view bytes;
  REQUIRE(sm1::pin_page(s, store, h, "a", sm1::page_mode_t::sh, 0, pin,
                        bytes) == 0);
  CHECK("one" == bytes);
  sm1::unpin_page(s, pin);
  REQUIRE(sm1::pin_page(s, store, h, "a", sm1::page_mode_t::ex, 0, pin,
                        bytes) == 0);
  sm1::unpin_page(s, pin);
  CHECK(sm1::pin_page(s, store, h, "none", sm1::page_mode_t::sh, 0, pin,
                      bytes) == 1);

  REQUIRE(sm1::rmstore(s, store) == 0);
  const sm1::page_store_t *gone = nullptr;
  CHECK(sm1::page_enter(s, store, gone) == -1);
  CHECK(sm1::SM_ERR_NOTFOUND == sm1::errnum());
  REQUIRE(sm1::pin_page(s, store, h, "a", sm1::page_mode_t::sh, 0, pin,
                        bytes) == 0);
  CHECK("one" == bytes);
  sm1::unpin_page(s, pin);
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::closedb(s) == 0);
}

TEST_CASE("page: a miss leaves no second copy in the block cache") {
  // Verify a page read into a frame is not cached by RocksDB as well.
  // 1. Write 200 pages that do not compress, into a sorted file.
  // 2. Reattached, read one, so RocksDB's index blocks are loaded.
  // 3. Read the rest: the block cache has grown by no page's worth of
  //    its blocks, though they were all read from it.
  home_t home;
  REQUIRE(sm1::mkdb(home.env(), "db", nullptr) == 0);
  sm1::session_t *s = opendb(home.env(), "db");
  REQUIRE(s);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  uint64_t store = mkstore(s);
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  std::string bytes(4000, '\0');
  uint64_t x = 88172645463325252ULL;
  auto key_of = [](int i) { return "p" + std::to_string(1000 + i); };
  for (int i = 0; i < 200; i++) {
    for (char &c : bytes) {
      x ^= x << 13;
      x ^= x >> 7;
      x ^= x << 17;
      c = static_cast<char>(x);
    }
    write_page(s, store, key_of(i), bytes);
  }
  REQUIRE(sm1::compact(s, store) == 0);
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::closedb(s) == 0);

  home.reattach();
  s = opendb(home.env(), "db");
  REQUIRE(s);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  CHECK(4000u == read_page(s, store, key_of(0)).size());
  size_t before = home.env()->block_cache->GetUsage();
  for (int i = 1; i < 60; i++) {
    CHECK(4000u == read_page(s, store, key_of(i)).size());
  }
  CHECK(home.env()->block_cache->GetUsage() < before + 4000);
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::closedb(s) == 0);
}
