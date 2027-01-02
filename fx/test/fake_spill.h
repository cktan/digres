/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * fake_spill.h -- a spill directory and a host's hooks for the tests of the
 * spill and the join: the files are real, under TMPDIR.
 */
#ifndef FX_TEST_FAKE_SPILL_H
#define FX_TEST_FAKE_SPILL_H

#include <stdlib.h>

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "doctest.h"
#include "fx.h"
#include "fx_spill.h"

/*
 * A spill's directory, a real one, and what the host's hooks saw: the
 * bytes granted, the files that were deleted, and a refusal at a call.
 */
struct fake_spill_t {
  std::string dir;
  int grows = 0;   /* the calls of grow */
  int fail_at = 0; /* the call of grow that is refused; 0: none */
  uint64_t granted = 0;
  int checks = 0;  /* the calls of check */
  int stop_at = 0; /* the call of check that stops the plan; 0: none */
  std::vector<std::pair<std::string, uint64_t>> gone; /* path and size */

  /* Make a directory for the files, under TMPDIR. */
  fake_spill_t() {
    const char *base = getenv("TMPDIR");
    std::string pattern =
        std::string(base != nullptr ? base : "/tmp") + "/fx_spill_XXXXXX";
    std::vector<char> buf(pattern.begin(), pattern.end());
    buf.push_back('\0');
    REQUIRE(mkdtemp(buf.data()) != nullptr);
    dir = buf.data();
  }
  fake_spill_t(const fake_spill_t &) = delete;
  ~fake_spill_t() { std::filesystem::remove_all(dir); }

  /* The files in the directory: those not deleted. */
  size_t live() const {
    size_t n = 0;
    for (auto &e : std::filesystem::directory_iterator(dir))
      n += e.is_regular_file();
    return n;
  }
  /* The only file in the directory. */
  std::string only() const {
    REQUIRE(1 == live());
    return std::filesystem::directory_iterator(dir)->path().string();
  }
};

/* The host's grow: count the call, and refuse the one that is to fail. */
inline int f_grow(void *ctx, uint64_t bytes) {
  auto *s = static_cast<fake_spill_t *>(ctx);
  ++s->grows;
  if (s->grows == s->fail_at)
    return -1;
  s->granted += bytes;
  return 0;
}

/* The host's check: count the call, and stop the plan at the one to fail. */
inline int f_check(void *ctx) {
  auto *s = static_cast<fake_spill_t *>(ctx);
  ++s->checks;
  return s->checks == s->stop_at ? -1 : 0;
}

/* The host's gone: note the file, once. */
inline void f_gone(void *ctx, const char *path, uint64_t bytes) {
  static_cast<fake_spill_t *>(ctx)->gone.emplace_back(path, bytes);
}

/* The fx_spill_t of a fake. */
inline fx_spill_t spill_of(fake_spill_t &f) {
  fx_spill_t sp;
  sp.dir = f.dir;
  sp.grow = f_grow;
  sp.gone = f_gone;
  sp.ctx = &f;
  return sp;
}

/* The fx_cancel_t of a fake, for a plan with a spill or with none. */
inline fx_cancel_t cancel_of(fake_spill_t &f) { return {f_check, &f}; }

/* Let n levels spill, for the life of this. */
struct spill_levels_t {
  explicit spill_levels_t(int n) { fx_spill_levels = n; }
  spill_levels_t(const spill_levels_t &) = delete;
  ~spill_levels_t() { fx_spill_levels = FX_SPILL_MAX_LEVEL; }
};

/* A point where two threads wait for each other. */
struct meeting_t {
  std::mutex mu;
  std::condition_variable cv;
  int here = 0;
  bool met = true; /* false if one waited 30 seconds alone */

  /* Wait for the other thread. */
  void wait() {
    std::unique_lock lock(mu);
    ++here;
    cv.notify_all();
    met &= cv.wait_for(lock, std::chrono::seconds(30),
                       [this] { return here >= 2; });
  }
};

/* One of two threads that spill to one directory: its own counts, and the
 * meetings of the two. */
struct spill_party_t {
  fake_spill_t fake;
  meeting_t *first_write;
  meeting_t *first_delete;
};

/* The grow of a party: its first call waits for the other's. */
inline int party_grow(void *ctx, uint64_t bytes) {
  auto *p = static_cast<spill_party_t *>(ctx);
  if (0 == p->fake.grows)
    p->first_write->wait();
  return f_grow(&p->fake, bytes);
}

/* The gone of a party: its first call waits for the other's, so that the
 * files of both are in the directory until then. */
inline void party_gone(void *ctx, const char *path, uint64_t bytes) {
  auto *p = static_cast<spill_party_t *>(ctx);
  if (p->fake.gone.empty())
    p->first_delete->wait();
  f_gone(&p->fake, path, bytes);
}

/*
 * Run work(0, spill) and work(1, spill) on two threads that spill to one
 * directory, and check their files.
 * 1. Start both. Each waits at its first write for the other's, and at its
 *    first delete for the other's.
 * 2. Join both, and check that they met.
 * 3. Check that each made files, that no path is of both, that each file was
 *    deleted once, with the bytes granted for it, and that none is left.
 */
template <class F> void spill_side_by_side(F work) {
  fake_spill_t home;
  meeting_t first_write, first_delete;
  spill_party_t party[2] = {{{}, &first_write, &first_delete},
                            {{}, &first_write, &first_delete}};
  std::thread threads[2];
  for (int t = 0; t < 2; ++t) {
    fx_spill_t spill;
    spill.dir = home.dir;
    spill.grow = party_grow;
    spill.gone = party_gone;
    spill.ctx = &party[t];
    threads[t] = std::thread([&work, t, spill] { work(t, spill); });
  }
  for (std::thread &t : threads)
    t.join();
  CHECK(first_write.met);
  CHECK(first_delete.met);
  std::set<std::string> paths;
  size_t files = 0;
  for (const spill_party_t &p : party) {
    CHECK(!p.fake.gone.empty());
    uint64_t bytes = 0;
    for (const auto &g : p.fake.gone) {
      CHECK(home.dir == std::filesystem::path(g.first).parent_path());
      paths.insert(g.first);
      bytes += g.second;
    }
    files += p.fake.gone.size();
    CHECK(p.fake.granted == bytes);
  }
  CHECK(files == paths.size());
  CHECK(0 == home.live());
}

#endif /* FX_TEST_FAKE_SPILL_H */
