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

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "doctest.h"
#include "fx.h"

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

#endif /* FX_TEST_FAKE_SPILL_H */
