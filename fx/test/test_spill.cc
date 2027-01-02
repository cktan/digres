/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_spill.cc -- the spill of a grouped aggregation (SPILL_PLAN.md): the
 * files' writer and reader, the table that stays full, the seed of a
 * level, and whole plans past the limit, against the same plan with no
 * limit. The first tests are the ones of hop's rfile and hagg tests that
 * fit fx.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "doctest.h"
#include "fake_spill.h"
#include "fx.h"
#include "fx_group.h"
#include "fx_spill.h"
#include "mem_source.h"

namespace {

/* A registry of the fake's spill, with buffers of buffer_bytes. */
std::shared_ptr<fx_spill_registry_t> registry_of(fake_spill_t &f,
                                                 uint32_t buffer_bytes) {
  std::shared_ptr<fx_spill_registry_t> reg;
  REQUIRE(0 == fx_spill_registry_open(spill_of(f), reg, buffer_bytes));
  return reg;
}

/* A batch of the columns. */
mem_batch_t mk_batch(std::vector<mem_col_t> cols) {
  mem_batch_t b;
  b.n = cols[0].n;
  b.cols = std::move(cols);
  return b;
}

/* A deterministic stream of numbers. */
struct rng_t {
  uint64_t s = 88172645463325252ull;
  /* The next number of the stream. */
  uint64_t next() {
    s ^= s << 13;
    s ^= s >> 7;
    s ^= s << 17;
    return s;
  }
};

/* What a plan gave: the bytes of each group's aggregates, by its key. */
using groups_t = std::map<std::string, std::string>;

/*
 * Run a plan to its end, and put the groups in out, by their keys' bytes
 * and flags. A group that comes twice is an error. The plan's counts go to
 * *stats. Returns 0, or -1 with fx's error as it was.
 */
int collect(const fx_plan_t &plan, mem_source_t &src, groups_t &out,
            fx_stats_t *stats = nullptr) {
  fx_exec_t *x;
  if (0 != fx_open(plan, mem_src(src), x))
    return -1;
  std::vector<fx_type_t> types;
  REQUIRE(0 == fx_result_types(plan, types));
  const size_t nk = plan.group_cols.size();
  fx_result_t r;
  int rc;
  while (0 == (rc = fx_next(x, r))) {
    for (uint32_t i = 0; i < r.n; ++i) {
      std::string key, val;
      for (size_t c = 0; c < r.cols.size(); ++c) {
        const uint32_t w = fx_type_width(types[c]);
        std::string &dst = c < nk ? key : val;
        dst.push_back(static_cast<char>(r.cols[c].flags[i]));
        dst.append(static_cast<const char *>(r.cols[c].values) + i * w, w);
      }
      CHECK(out.emplace(key, val).second); /* a group is given once */
    }
  }
  if (stats)
    fx_exec_stats(x, *stats);
  if (rc < 0) {
    fx_close(x);
    return -1;
  }
  fx_close(x);
  return 0;
}

} // namespace

// Verify the writer and the reader give back what they were given, as a
// rfile gives its records (hop's rfile1).
// 1. Write 100 rows of an int4, an int8 and a bool, with nulls, to one
//    bucket, in a buffer that holds 3 rows.
// 2. Read the file as a source, in batches of 7, with a buffer of 10 bytes.
// 3. Confirm every value, every null, the order, and the end.
// 4. Close the source: the file is deleted, and the host hears of it once.
TEST_CASE("spill: a file gives back its rows") {
  fake_spill_t fake;
  fx_spill_layout_t lay;
  lay.init({TY_EVAL_I32, TY_EVAL_I64, TY_EVAL_BOOL});
  CHECK(1 + 4 + 8 + 1 == lay.width);

  // 1.
  std::vector<int32_t> a(100);
  std::vector<int64_t> b(100);
  std::vector<uint8_t> c(100);
  std::vector<uint8_t> fa(100, 0), fb(100, 0);
  for (int i = 0; i < 100; ++i) {
    a[i] = i * 3;
    b[i] = -static_cast<int64_t>(i) * 1000003;
    c[i] = i % 2;
    fa[i] = 0 == i % 17 ? TY_VEC_NULL : 0;
    fb[i] = 0 == i % 11 ? TY_VEC_NULL : 0;
  }
  {
    fx_spill_writer_t w;
    auto reg = registry_of(fake, 3 * lay.width);
    REQUIRE(0 == w.init(reg, lay));
    const void *values[3] = {a.data(), b.data(), c.data()};
    const uint8_t *flags[3] = {fa.data(), fb.data(), nullptr};
    for (uint32_t i = 0; i < 100; ++i)
      REQUIRE(0 == w.put(5, values, flags, i));
    CHECK(100 == w.rows());
    CHECK(w.has(5));
    CHECK(!w.has(4));
    REQUIRE(0 == w.finish());
    CHECK(1 == fake.live()); /* one file, for one bucket */

    // 2.
    fx_source_t src;
    REQUIRE(0 == fx_spill_open_source(reg, lay, w.take(5), src));
    uint32_t seen = 0;
    for (;;) {
      fx_batch_t batch;
      batch.cols.assign(3, ty_chunk_vec_t{});
      const int rc = src.next(src.ctx, 7, batch);
      REQUIRE(rc >= 0);
      if (rc > 0)
        break;
      CHECK(batch.n <= 7);
      // 3.
      for (uint32_t i = 0; i < batch.n; ++i, ++seen) {
        const bool na = 0 == seen % 17, nb = 0 == seen % 11;
        CHECK(na == (batch.cols[0].flags && batch.cols[0].flags[i]));
        CHECK(nb == (batch.cols[1].flags && batch.cols[1].flags[i]));
        if (!na)
          CHECK(a[seen] ==
                static_cast<const int32_t *>(batch.cols[0].values)[i]);
        if (!nb)
          CHECK(b[seen] ==
                static_cast<const int64_t *>(batch.cols[1].values)[i]);
        CHECK(c[seen] == static_cast<const uint8_t *>(batch.cols[2].values)[i]);
      }
    }
    CHECK(100 == seen);
    CHECK(1 == src.next(src.ctx, 7, *std::make_unique<fx_batch_t>()));

    // 4.
    CHECK(0 == fake.gone.size());
    src.close(src.ctx);
    CHECK(1 == fake.gone.size());
    CHECK(0 == fake.live());
    CHECK(100 * lay.width == fake.gone[0].second);
    CHECK(100 * lay.width == fake.granted);
  }
  CHECK(1 == fake.gone.size()); /* the writer had no file left */
}

// Verify rows packed by column, and one by one, have the layout's bytes, and
// a file of them reads back the same, for every width and for nulls.
// 1. Make 1,000 rows of 11 columns, of every width, so that the null bits take
//    two bytes: a column has no flags, the others nulls, and dead rows, which
//    are written as nulls.
// 2. Choose rows, with gaps, and make the bytes of each by the layout.
// 3. Confirm pack and pack_rows make these bytes, and no byte past them.
// 4. Write them with put_rows, by 1, 255 and 256 rows, and with put, to one
//    bucket: the file has the bytes of all, in order.
// 5. Read it in batches of 1, 300 and the most, so that rows lie across the
//    buffer's ends and the batches': each value and flag is right, and a
//    null's value is zero.
TEST_CASE("spill: the bytes of a row, by column") {
  const std::vector<fx_type_t> types = {
      TY_EVAL_BOOL, TY_EVAL_I16, TY_EVAL_I32, TY_EVAL_I64,
      TY_EVAL_D128, TY_EVAL_F32, TY_EVAL_F64, TY_EVAL_D64,
      TY_EVAL_BOOL, TY_EVAL_I64, TY_EVAL_I16};
  const size_t nc = types.size();
  fx_spill_layout_t lay;
  lay.init(types);
  CHECK(2 + 1 + 2 + 4 + 8 + 16 + 4 + 8 + 8 + 1 + 8 + 2 == lay.width);

  // 1.
  constexpr uint32_t N = 1000;
  rng_t rng;
  std::vector<std::vector<uint8_t>> v(nc), f(nc);
  std::vector<const void *> values;
  std::vector<const uint8_t *> flags;
  for (size_t c = 0; c < nc; ++c) {
    v[c].resize(static_cast<size_t>(N) * fx_type_width(types[c]));
    for (uint8_t &b : v[c])
      b = static_cast<uint8_t>(rng.next() >> 24);
    f[c].resize(N);
    for (uint8_t &b : f[c]) {
      const uint64_t k = (rng.next() >> 24) % 10;
      b = 0 == k ? TY_VEC_NULL : 1 == k ? TY_VEC_NOTVALID : 0;
    }
    values.push_back(v[c].data());
    flags.push_back(2 == c ? nullptr : f[c].data());
  }

  // 2.
  std::vector<uint32_t> rows;
  for (uint32_t r = 0; r < N; r += 1 + (rng.next() >> 24) % 2)
    rows.push_back(r);
  REQUIRE(rows.size() > 2 * FX_SPILL_PACK);
  const auto is_null = [&](size_t c, uint32_t r) {
    return nullptr != flags[c] && 0 != flags[c][r];
  };
  std::string want;
  for (uint32_t r : rows) {
    std::string row(2, '\0');
    for (size_t c = 0; c < nc; ++c) {
      const uint32_t w = fx_type_width(types[c]);
      if (is_null(c, r)) {
        row[c / 8] = static_cast<char>(row[c / 8] | 1 << c % 8);
        row.append(w, '\0');
      } else {
        row.append(reinterpret_cast<const char *>(v[c].data()) + r * w, w);
      }
    }
    want += row;
  }
  const size_t width = lay.width;

  // 3.
  std::string got(FX_SPILL_PACK * width + 1, 'x');
  uint8_t *dest = reinterpret_cast<uint8_t *>(got.data());
  lay.pack_rows(values.data(), flags.data(), rows.data(), FX_SPILL_PACK, dest);
  CHECK(got == want.substr(0, FX_SPILL_PACK * width) + "x");
  got.assign(width + 1, 'x');
  for (size_t i = 0; i < 100; ++i) {
    lay.pack(values.data(), flags.data(), rows[i],
             reinterpret_cast<uint8_t *>(got.data()));
    CHECK(got == want.substr(i * width, width) + "x");
  }

  for (uint32_t max_n : {1u, 300u, 1u << 30}) {
    // 4.
    fake_spill_t fake;
    auto reg = registry_of(fake, 1000);
    fx_spill_writer_t w;
    REQUIRE(0 == w.init(reg, lay));
    const std::vector<uint32_t> buckets(FX_SPILL_PACK, 3);
    uint32_t done = 0;
    for (uint32_t n : {1u, 255u, 256u}) {
      REQUIRE(0 == w.put_rows(buckets.data(), values.data(), flags.data(),
                              rows.data() + done, n));
      done += n;
    }
    for (; done < rows.size(); ++done)
      REQUIRE(0 == w.put(3, values.data(), flags.data(), rows[done]));
    CHECK(rows.size() == w.rows_in(3));
    REQUIRE(0 == w.finish());
    std::ifstream file(fake.only(), std::ios::binary);
    CHECK(want == std::string(std::istreambuf_iterator<char>(file), {}));

    // 5.
    fx_source_t src;
    REQUIRE(0 == fx_spill_open_source(reg, lay, w.take(3), src));
    fx_batch_t batch;
    batch.cols.assign(nc, ty_chunk_vec_t{});
    size_t seen = 0, bad = 0;
    while (0 == src.next(src.ctx, max_n, batch)) {
      CHECK(batch.n == std::min<size_t>(max_n, rows.size() - seen));
      for (uint32_t i = 0; i < batch.n; ++i, ++seen) {
        for (size_t c = 0; c < nc; ++c) {
          const ty_chunk_vec_t &col = batch.cols[c];
          const uint32_t wc = fx_type_width(types[c]);
          const uint8_t flag = nullptr == col.flags ? 0 : col.flags[i];
          bad += (is_null(c, rows[seen]) ? TY_VEC_NULL : 0) != flag;
          bad += 0 != memcmp(static_cast<const uint8_t *>(col.values) + i * wc,
                             want.data() + seen * width + lay.off[c], wc);
        }
      }
    }
    CHECK(rows.size() == seen);
    CHECK(0 == bad);
    src.close(src.ctx);
  }
}

// Verify 16 files written in step keep their own rows in order, as hop's
// rfile tests do with many writers and readers on a file.
// 1. Write 4,000 rows, row i to bucket i % 16 or, for some, i % 5.
// 2. Finish, and read each file.
// 3. Confirm each file has its rows, in order, and the others' none.
// 4. Confirm a bucket with no row has no file, and the writer deletes the
//    files it was not asked for.
TEST_CASE("spill: 16 files in step") {
  fake_spill_t fake;
  fx_spill_layout_t lay;
  lay.init({TY_EVAL_I32});
  std::vector<int32_t> v(4000);
  for (int i = 0; i < 4000; ++i)
    v[i] = i;
  const void *values[1] = {v.data()};
  const uint8_t *flags[1] = {nullptr};
  {
    auto reg = registry_of(fake, 64);
    fx_spill_writer_t w;
    REQUIRE(0 == w.init(reg, lay));
    // 1.
    for (uint32_t i = 0; i < 4000; ++i)
      REQUIRE(0 == w.put(i < 2000 ? i % 16 : i % 5, values, flags, i));
    REQUIRE(0 == w.finish());
    CHECK(16 == fake.live());
    // 2. and 3.
    for (uint32_t b = 0; b < 15; ++b) {
      fx_source_t src;
      REQUIRE(0 == fx_spill_open_source(reg, lay, w.take(b), src));
      fx_batch_t batch;
      batch.cols.assign(1, ty_chunk_vec_t{});
      int32_t last = -1;
      uint32_t n = 0;
      while (0 == src.next(src.ctx, 10000, batch)) {
        for (uint32_t i = 0; i < batch.n; ++i, ++n) {
          const int32_t x =
              static_cast<const int32_t *>(batch.cols[0].values)[i];
          CHECK(x > last);
          CHECK((x < 2000 ? x % 16 : x % 5) == static_cast<int32_t>(b));
          last = x;
        }
      }
      CHECK(n > 0);
      src.close(src.ctx);
    }
    // 4.
    CHECK(w.has(15));
    CHECK(1 == fake.live());
  }
  CHECK(0 == fake.live());
  CHECK(16 == fake.gone.size());
}

// Verify a file cut within a row is an error and not a short row.
// 1. Write 3 rows, and cut the file by one byte.
// 2. Read: FX_ERR_SPILL, from the file being shorter than it was written.
TEST_CASE("spill: a file that ends within a row") {
  fake_spill_t fake;
  fx_spill_layout_t lay;
  lay.init({TY_EVAL_I64});
  int64_t v[3] = {1, 2, 3};
  const void *values[1] = {v};
  const uint8_t *flags[1] = {nullptr};
  auto reg = registry_of(fake, 4096);
  fx_spill_writer_t w;
  REQUIRE(0 == w.init(reg, lay));
  for (uint32_t i = 0; i < 3; ++i)
    REQUIRE(0 == w.put(0, values, flags, i));
  REQUIRE(0 == w.finish());
  const std::string path = fake.only();
  REQUIRE(0 == truncate(path.c_str(), 23));
  fx_source_t src;
  REQUIRE(0 == fx_spill_open_source(reg, lay, w.take(0), src));
  fx_batch_t batch;
  batch.cols.assign(1, ty_chunk_vec_t{});
  CHECK(-1 == src.next(src.ctx, 100, batch));
  CHECK(FX_ERR_SPILL == fx_errnum());
  src.close(src.ctx);
  CHECK(0 == fake.live());
}

// Verify a level's seed splits the rows that shared a file, so that a level
// below makes progress.
// 1. Hash 16,384 int8 keys at seed 0, and keep those in bucket 5.
// 2. Hash the kept keys at the seed of level 1.
// 3. Confirm they spread over the 16 buckets, none with a third of them.
TEST_CASE("spill: a seed splits a bucket") {
  auto buckets = [](uint64_t seed, const std::vector<int64_t> &keys) {
    fx_group_table_t t;
    t.init({TY_EVAL_I64}, 1, 1ull << 30);
    t.set_seed(seed);
    std::vector<uint32_t> sel(keys.size()), miss(keys.size());
    for (size_t i = 0; i < keys.size(); ++i)
      sel[i] = static_cast<uint32_t>(i);
    std::vector<uint8_t *> addr(keys.size());
    fx_key_col_t k{TY_EVAL_I64, keys.data(), nullptr};
    uint32_t nmiss = 0;
    REQUIRE(0 == t.find_or_create(&k, sel.data(),
                                  static_cast<uint32_t>(keys.size()),
                                  addr.data(), miss.data(), nmiss));
    CHECK(0 == nmiss);
    std::vector<uint32_t> b(keys.size());
    for (size_t i = 0; i < keys.size(); ++i)
      b[i] = fx_spill_bucket(t.hash(static_cast<uint32_t>(i)));
    return b;
  };
  // 1.
  std::vector<int64_t> all(9000), kept;
  for (int i = 0; i < 9000; ++i)
    all[i] = static_cast<int64_t>(i) << 20;
  const std::vector<uint32_t> b0 = buckets(0, all);
  for (size_t i = 0; i < all.size(); ++i) {
    if (5 == b0[i])
      kept.push_back(all[i]);
  }
  CHECK(kept.size() > 300);
  // 2.
  const std::vector<uint32_t> b1 = buckets(fx_spill_seed(1), kept);
  // 3.
  std::vector<size_t> count(16, 0);
  for (uint32_t b : b1)
    ++count[b];
  size_t used = 0;
  for (size_t n : count) {
    used += n > 0;
    CHECK(n < kept.size() / 3);
  }
  CHECK(used >= 12);
}

// Verify a full table stays full, and keeps its groups whole.
// 1. Make 2,500 groups: the table is not full.
// 2. Feed 4,000 keys, 1,000 of them known: the limit has no room for a
//    larger table, so the table takes new groups to its threshold of
//    2,730 (4,096 entries over the load factor), and goes full. The known
//    keys find their rows, the others miss, in order.
// 3. Feed known keys and unknown ones again: no group is made, and a key
//    that missed misses again, with the same hash.
TEST_CASE("spill: a full table stays full") {
  fx_group_table_t t;
  t.init({TY_EVAL_I64}, 1, 170 * 1024);
  std::vector<uint32_t> sel(10000), miss(10000);
  std::vector<uint8_t *> addr(10000);
  for (uint32_t i = 0; i < 10000; ++i)
    sel[i] = i;
  auto feed = [&](const std::vector<int64_t> &keys, uint32_t &nmiss) {
    fx_key_col_t k{TY_EVAL_I64, keys.data(), nullptr};
    REQUIRE(0 == t.find_or_create(&k, sel.data(),
                                  static_cast<uint32_t>(keys.size()),
                                  addr.data(), miss.data(), nmiss));
  };
  uint32_t nmiss = 0;
  // 1.
  std::vector<int64_t> keys(2500);
  for (int i = 0; i < 2500; ++i)
    keys[i] = i;
  feed(keys, nmiss);
  CHECK(0 == nmiss);
  CHECK(2500 == t.count());
  CHECK(!t.full());
  std::vector<uint8_t *> row(5500, nullptr);
  for (int i = 0; i < 2500; ++i)
    row[i] = addr[i];
  uint64_t hash_of[5500] = {};

  // 2.
  keys.resize(4000);
  for (int i = 0; i < 4000; ++i)
    keys[i] = 1500 + i;
  feed(keys, nmiss);
  CHECK(t.full());
  CHECK(2730 == t.count());
  CHECK(2770 == nmiss); /* keys 2730..5499 */
  for (uint32_t j = 0; j < nmiss; ++j) {
    CHECK(j + 1230 == miss[j]);
    hash_of[keys[miss[j]]] = t.hash(miss[j]);
  }
  for (int i = 0; i < 1000; ++i)
    CHECK(row[1500 + i] == addr[i]);
  for (int i = 1000; i < 1230; ++i)
    row[1500 + i] = addr[i]; /* the groups made: keys 2500..2729 */

  // 3.
  keys = {5, 5499, 2499, 2500, 3500, 0};
  feed(keys, nmiss);
  CHECK(2730 == t.count());
  CHECK(2 == nmiss);
  CHECK(1 == miss[0]);
  CHECK(4 == miss[1]);
  CHECK(hash_of[5499] == t.hash(1));
  CHECK(hash_of[3500] == t.hash(4));
  CHECK(row[5] == addr[0]);
  CHECK(row[2499] == addr[2]);
  CHECK(row[2500] == addr[3]);
  CHECK(row[0] == addr[5]);
}

// Verify the misses of a batch keep the rows' order when one of them has to
// step past an entry with its salt, so that a spill file keeps the input's.
// 1. Find a key A and a key B whose hashes have the same salt and the same
//    first place in a table of 4,096 entries.
// 2. Make A a group, and fill the table of 4,096 entries with other keys:
//    the limit has no room for a larger table.
// 3. Feed B, then a key C that is in no group, with C's first place empty.
// 4. Confirm both miss, B first.
TEST_CASE("spill: misses in the order of the rows") {
  // 1.
  const int N = 600000;
  std::vector<uint64_t> hashes(N);
  {
    fx_group_table_t big;
    big.init({TY_EVAL_I64}, 1, 1ull << 31);
    std::vector<uint32_t> sel(10000), miss(10000);
    std::vector<uint8_t *> addr(10000);
    for (uint32_t i = 0; i < 10000; ++i)
      sel[i] = i;
    for (int from = 0; from < N; from += 10000) {
      std::vector<int64_t> keys(10000);
      for (int i = 0; i < 10000; ++i)
        keys[i] = from + i;
      fx_key_col_t k{TY_EVAL_I64, keys.data(), nullptr};
      uint32_t nmiss = 0;
      REQUIRE(0 == big.find_or_create(&k, sel.data(), 10000, addr.data(),
                                      miss.data(), nmiss));
      for (int i = 0; i < 10000; ++i)
        hashes[from + i] = big.hash(i);
    }
  }
  auto first_place = [&](int i) { return hashes[i] & 4095; };
  auto salt = [&](int i) { return hashes[i] >> 48; };
  int a = -1, b = -1;
  for (int i = 0; i < 2000 && a < 0; ++i) {
    for (int j = 5000; j < N; ++j) {
      if (first_place(i) == first_place(j) && salt(i) == salt(j)) {
        a = i;
        b = j;
        break;
      }
    }
  }
  REQUIRE(a >= 0);

  // 2.
  fx_group_table_t t;
  t.init({TY_EVAL_I64}, 1, 170 * 1024);
  std::vector<uint32_t> sel(10000), miss(10000);
  std::vector<uint8_t *> addr(10000);
  for (uint32_t i = 0; i < 10000; ++i)
    sel[i] = i;
  auto feed = [&](const std::vector<int64_t> &keys, uint32_t &nmiss) {
    fx_key_col_t k{TY_EVAL_I64, keys.data(), nullptr};
    REQUIRE(0 == t.find_or_create(&k, sel.data(),
                                  static_cast<uint32_t>(keys.size()),
                                  addr.data(), miss.data(), nmiss));
  };
  uint32_t nmiss = 0;
  std::vector<int64_t> keys(2500);
  for (int i = 0; i < 2500; ++i)
    keys[i] = i;
  feed(keys, nmiss);
  for (int i = 0; i < 2500; ++i)
    keys[i] = 2500 + i;
  feed(keys, nmiss);
  REQUIRE(t.full());

  // 3.
  int c = -1;
  for (int j = 5000; j < N && c < 0; ++j) {
    bool taken = false;
    for (int i = 0; i < 2000; ++i)
      taken |= first_place(i) == first_place(j);
    if (!taken && j != b)
      c = j;
  }
  REQUIRE(c >= 0);
  keys = {b, c};
  feed(keys, nmiss);

  // 4.
  REQUIRE(2 == nmiss);
  CHECK(0 == miss[0]);
  CHECK(1 == miss[1]);
}

namespace {

/* The columns of the plans below: i32 key, i16, i64 and f64 values. */
struct data_t {
  std::vector<int32_t> key;
  std::vector<uint32_t> key_null;
  std::vector<int16_t> a;
  std::vector<uint32_t> a_null;
  std::vector<int64_t> b;
  std::vector<double> c;
};

/* n rows of nkeys distinct keys, with nulls and the floats that tie. */
data_t make_data(uint32_t n, uint32_t nkeys) {
  rng_t rng;
  data_t d;
  const double specials[] = {-0.0, 0.0, NAN, 1.5, -2.5, 1e300, -1e300, 7.0};
  for (uint32_t r = 0; r < n; ++r) {
    d.key.push_back(static_cast<int32_t>(rng.next() % nkeys));
    if (0 == r % 97)
      d.key_null.push_back(r);
    d.a.push_back(static_cast<int16_t>(rng.next() % 100));
    if (0 == r % 13)
      d.a_null.push_back(r);
    d.b.push_back(static_cast<int64_t>(rng.next() % 2000001) - 1000000);
    d.c.push_back(specials[rng.next() % 8]);
  }
  return d;
}

/* A source of the data, in batches of 10,000. */
mem_source_t source_of(const data_t &d) {
  mem_source_t s;
  const uint32_t n = static_cast<uint32_t>(d.key.size());
  for (uint32_t from = 0; from < n; from += 10000) {
    const uint32_t to = std::min(n, from + 10000);
    auto cut = [&](const std::vector<uint32_t> &nulls) {
      std::vector<uint32_t> v;
      for (uint32_t r : nulls) {
        if (r >= from && r < to)
          v.push_back(r - from);
      }
      return v;
    };
    s.batches.push_back(mk_batch(
        {col_of(std::vector<int32_t>(d.key.begin() + from, d.key.begin() + to),
                cut(d.key_null)),
         col_of(std::vector<int16_t>(d.a.begin() + from, d.a.begin() + to),
                cut(d.a_null)),
         col_of(std::vector<int64_t>(d.b.begin() + from, d.b.begin() + to)),
         col_of(std::vector<double>(d.c.begin() + from, d.c.begin() + to))}));
  }
  return s;
}

/* A plan that groups by the key, with every kind of aggregate. */
fx_plan_t group_plan() {
  fx_plan_t p;
  p.columns = {TY_EVAL_I32, TY_EVAL_I16, TY_EVAL_I64, TY_EVAL_F64};
  p.group_cols = {0};
  p.aggs = {{FX_AGG_COUNT_STAR, -1}, {FX_AGG_COUNT, 1}, {FX_AGG_SUM, 1},
            {FX_AGG_MIN, 2},         {FX_AGG_MAX, 2},   {FX_AGG_MIN, 3},
            {FX_AGG_MAX, 3},         {FX_AGG_MIN, 1},   {FX_AGG_MAX, 0}};
  return p;
}

} // namespace

// Verify a plan past its limit gives the groups of the plan with no limit,
// byte for byte, and that a group is given once (hop's hagg tests).
// 1. Run 100,000 rows of 30,000 keys, with nulls, floats that tie, and
//    every aggregate, with no limit.
// 2. Run them with a limit of 300 KB and a fake spill: the table holds
//    about 1,180 groups, so the files are read in a second level.
// 3. Confirm the two are equal, and that files were made on two levels.
// 4. Confirm every file was deleted once, the bytes the host granted are
//    those of the files it heard of, and each source closed once.
TEST_CASE("spill: past the limit, the same groups") {
  const data_t d = make_data(100000, 30000);
  groups_t want, got;

  // 1.
  mem_source_t s0 = source_of(d);
  REQUIRE(0 == collect(group_plan(), s0, want));
  CHECK(want.size() > 28000);

  // 2.
  fake_spill_t fake;
  fx_plan_t plan = group_plan();
  plan.memory_limit = 300 * 1024;
  plan.spill = spill_of(fake);
  mem_source_t s1 = source_of(d);
  REQUIRE(0 == collect(plan, s1, got));

  // 3.
  CHECK(want == got);
  CHECK(fake.gone.size() > 32);

  // 4.
  uint64_t gone_bytes = 0;
  for (const auto &g : fake.gone)
    gone_bytes += g.second;
  CHECK(fake.granted == gone_bytes);
  CHECK(0 == fake.live());
  CHECK(1 == s1.closed);
}

// Verify a plan counts the rows it spills, at every level, and that the
// counts of its input and its groups are those of the plan that fits.
// 1. Run 100,000 rows with no limit: the groups are counted, and no spill.
// 2. Run 6,000 keys with a limit of 300 KB: one level of spill.
// 3. Run 30,000 keys with it: two levels.
// 4. Confirm each counts the same rows in and groups out as the plan that
//    fits, the children's rows left out.
// 5. Confirm the bytes are those of the files the host heard of, and the
//    rows are those bytes over the width of a row: a bitmap of the nulls,
//    an int4, an int2, an int8 and a double.
TEST_CASE("spill: the counts of a plan") {
  for (uint32_t nkeys : {6000, 30000}) {
    INFO("keys ", nkeys);
    const data_t d = make_data(100000, nkeys);
    groups_t want, got;
    fx_stats_t fits, st;

    // 1.
    mem_source_t s0 = source_of(d);
    REQUIRE(0 == collect(group_plan(), s0, want, &fits));
    CHECK(100000 == fits.rows_in);
    CHECK(want.size() == fits.rows_out);
    CHECK(0 == fits.rows_removed);
    CHECK(0 == fits.build_rows);
    CHECK(0 == fits.spill_rows);
    CHECK(0 == fits.spill_bytes);
    CHECK(0 == fits.spill_depth);

    // 2. and 3.
    fake_spill_t fake;
    fx_plan_t plan = group_plan();
    plan.memory_limit = 300 * 1024;
    plan.spill = spill_of(fake);
    mem_source_t s1 = source_of(d);
    REQUIRE(0 == collect(plan, s1, got, &st));
    CHECK((6000 == nkeys ? 1 : 2) == st.spill_depth);

    // 4.
    CHECK(fits.rows_in == st.rows_in);
    CHECK(fits.rows_out == st.rows_out);
    CHECK(0 == st.rows_removed);

    // 5.
    uint64_t file_bytes = 0;
    for (const auto &g : fake.gone)
      file_bytes += g.second;
    CHECK(file_bytes > 0);
    CHECK(file_bytes == st.spill_bytes);
    CHECK(file_bytes == st.spill_rows * (1 + 4 + 2 + 8 + 8));
  }
}

// Verify a child deletes its file when it has read it, before its own
// children run, so that the rows are not on disk twice (ISSUE.md 1.29).
// 1. Run 100,000 rows of 30,000 keys with a limit of 300 KB: each of the 16
//    files of the first level spills again.
// 2. Confirm the first file deleted is one of the first level, whose ids are
//    1 to 16, and that the 17th deleted is not, as a child's children go
//    before the next child.
TEST_CASE("spill: a file goes when it is read") {
  const data_t d = make_data(100000, 30000);
  fake_spill_t fake;
  fx_plan_t plan = group_plan();
  plan.memory_limit = 300 * 1024;
  plan.spill = spill_of(fake);
  mem_source_t s = source_of(d);
  groups_t got;
  REQUIRE(0 == collect(plan, s, got));
  REQUIRE(fake.gone.size() > 32);
  // A file's name ends with its id.
  auto id = [&](size_t i) {
    const std::string &path = fake.gone[i].first;
    return atoi(path.c_str() + path.rfind('-') + 1);
  };
  CHECK(id(0) <= 16);
  CHECK(id(16) > 16);
  CHECK(1 == s.closed);
}

// Verify a limit with room for one level gives the same groups, with the
// files of the first level only.
// 1. Run 100,000 rows of 6,000 keys with a limit of 300 KB: about 1,180
//    groups stay, and the rest go to 16 files whose groups fit.
// 2. Confirm the groups equal those with no limit, and 16 files were made.
TEST_CASE("spill: one level") {
  const data_t d = make_data(100000, 6000);
  groups_t want, got;
  mem_source_t s0 = source_of(d);
  REQUIRE(0 == collect(group_plan(), s0, want));
  fake_spill_t fake;
  fx_plan_t plan = group_plan();
  plan.memory_limit = 300 * 1024;
  plan.spill = spill_of(fake);
  mem_source_t s1 = source_of(d);
  REQUIRE(0 == collect(plan, s1, got));
  CHECK(want == got);
  CHECK(16 == fake.gone.size());
  CHECK(0 == fake.live());
}

// Verify a table that fills in the middle of a batch keeps a key whole: the
// rows of a key are all in the table or all in a file.
// 1. Make one batch of 10,000 rows: keys 0..4,999, then again.
// 2. Run it with a limit that holds about 1,180 groups.
// 3. Confirm the groups equal those of the plan with no limit.
TEST_CASE("spill: a table that fills in a batch") {
  data_t d;
  rng_t rng;
  for (uint32_t r = 0; r < 10000; ++r) {
    d.key.push_back(static_cast<int32_t>(r % 5000));
    d.a.push_back(static_cast<int16_t>(rng.next() % 100));
    d.b.push_back(static_cast<int64_t>(r));
    d.c.push_back(static_cast<double>(r % 7));
  }
  groups_t want, got;
  mem_source_t s0 = source_of(d);
  REQUIRE(0 == collect(group_plan(), s0, want));
  fake_spill_t fake;
  fx_plan_t plan = group_plan();
  plan.memory_limit = 300 * 1024;
  plan.spill = spill_of(fake);
  mem_source_t s1 = source_of(d);
  REQUIRE(0 == collect(plan, s1, got));
  CHECK(5000 == want.size());
  CHECK(want == got);
  CHECK(fake.gone.size() > 0);
}

// Verify keys that differ only in their high bits, and two keys, spill
// right (hop's hagg6 used a hash that put everything in a bucket).
// 1. Group an int8 key (k << 32) and an int2 key by a count, 40,000 rows.
// 2. Run it with no limit, and with a limit of 600 KB.
// 3. Confirm the groups are equal.
TEST_CASE("spill: keys that differ in high bits, and two keys") {
  rng_t rng;
  std::vector<int64_t> k1;
  std::vector<int16_t> k2;
  for (int r = 0; r < 40000; ++r) {
    k1.push_back(static_cast<int64_t>(rng.next() % 9000) << 32);
    k2.push_back(static_cast<int16_t>(rng.next() % 3));
  }
  auto src = [&]() {
    mem_source_t s;
    for (int from = 0; from < 40000; from += 10000)
      s.batches.push_back(
          mk_batch({col_of(std::vector<int64_t>(k1.begin() + from,
                                                k1.begin() + from + 10000)),
                    col_of(std::vector<int16_t>(k2.begin() + from,
                                                k2.begin() + from + 10000))}));
    return s;
  };
  fx_plan_t plan;
  plan.columns = {TY_EVAL_I64, TY_EVAL_I16};
  plan.group_cols = {0, 1};
  plan.aggs = {{FX_AGG_COUNT_STAR, -1}, {FX_AGG_MAX, 1}};
  groups_t want, got;
  mem_source_t s0 = src();
  REQUIRE(0 == collect(plan, s0, want));
  fake_spill_t fake;
  plan.memory_limit = 600 * 1024;
  plan.spill = spill_of(fake);
  mem_source_t s1 = src();
  REQUIRE(0 == collect(plan, s1, got));
  CHECK(want.size() > 20000);
  CHECK(want == got);
  CHECK(fake.gone.size() > 0);
}

// Verify a table whose limit cannot take the room for a whole batch of new
// groups still takes the groups that fit, whatever the batch size.
// 1. Run 20,000 rows of one key, in batches of 10,000, with no limit, and
//    with limits from 300 KB, where a block of rows and the smallest table
//    leave no room for the table of a batch of new groups.
// 2. Run 26,000 rows of 6,000 keys the same way.
// 3. Confirm each limited run gives the groups of the run with no limit,
//    and no file is left.
TEST_CASE("spill: a limit with no room for a batch of new groups") {
  for (uint32_t nkeys : {1u, 6000u}) {
    const data_t d = make_data(nkeys == 1 ? 20000 : 26000, nkeys);
    groups_t want;
    mem_source_t s0 = source_of(d);
    REQUIRE(0 == collect(group_plan(), s0, want));
    for (uint64_t kb : {300, 320, 400, 600}) {
      fake_spill_t fake;
      fx_plan_t plan = group_plan();
      plan.memory_limit = kb * 1024;
      plan.spill = spill_of(fake);
      mem_source_t s = source_of(d);
      groups_t got;
      INFO("keys ", nkeys, ", limit ", kb, " KB");
      CHECK(0 == collect(plan, s, got));
      CHECK(want == got);
      CHECK(0 == fake.live());
    }
  }
}

// Verify a host that refuses a file's growth ends the plan with
// FX_ERR_SPILL, and every file is deleted.
// 1. For the 1st, 3rd and 8th call of the host's grow, run a plan that
//    spills with that call refused.
// 2. Confirm the plan fails with FX_ERR_SPILL if the call was made, and
//    that it gives the right groups if the call was never made.
// 3. Confirm no file is left after fx_close, and the source is closed.
// 4. Confirm the host was not asked again after its refusal: a host that
//    raises an error for each refusal would run out of room for them.
TEST_CASE("spill: a host that refuses") {
  const data_t d = make_data(30000, 9000);
  groups_t want;
  mem_source_t s0 = source_of(d);
  REQUIRE(0 == collect(group_plan(), s0, want));
  for (int at : {1, 3, 8, 16, 17, 24, 40}) {
    fake_spill_t fake;
    fake.fail_at = at;
    fx_plan_t plan = group_plan();
    plan.memory_limit = 600 * 1024;
    plan.spill = spill_of(fake);
    mem_source_t s = source_of(d);
    groups_t got;
    const int rc = collect(plan, s, got);
    if (1 == at)
      CHECK(-1 == rc); /* a plan that spills grows a file */
    if (fake.grows >= at) {
      CHECK(-1 == rc);
      CHECK(FX_ERR_SPILL == fx_errnum());
      CHECK(at == fake.grows);
    } else {
      CHECK(0 == rc);
      CHECK(want == got);
    }
    CHECK(0 == fake.live());
    CHECK(1 == s.closed);
  }
}

// Verify a host that stops the plan, from its check, ends it with
// FX_ERR_INTERRUPTED, in the writing of the files and in the reading, and every
// file is deleted.
// 1. Run a plan that spills with no stop, and count the calls of check.
// 2. For a call in the first third, and one in the last third, stop there.
// 3. Confirm FX_ERR_INTERRUPTED, no file left, and the source closed.
TEST_CASE("spill: a host that stops the plan") {
  const data_t d = make_data(30000, 9000);
  fx_plan_t plan = group_plan();
  plan.memory_limit = 600 * 1024;
  int total;
  {
    fake_spill_t fake;
    plan.spill = spill_of(fake);
    plan.cancel = cancel_of(fake);
    mem_source_t s = source_of(d);
    groups_t got;
    REQUIRE(0 == collect(plan, s, got));
    total = fake.checks;
    CHECK(total > 8);
  }
  for (int at : {total / 3, total * 5 / 6}) {
    fake_spill_t fake;
    fake.stop_at = at;
    plan.spill = spill_of(fake);
    plan.cancel = cancel_of(fake);
    mem_source_t s = source_of(d);
    groups_t got;
    CHECK(-1 == collect(plan, s, got));
    CHECK(FX_ERR_INTERRUPTED == fx_errnum());
    CHECK(0 == fake.live());
    CHECK(1 == s.closed);
  }
}

// Verify a limit that holds no group fails, and leaves no file.
// 1. Run a plan with a limit of 1 byte and a spill.
// 2. Confirm FX_ERR_LIMIT and no file live after the close.
TEST_CASE("spill: a limit that holds no group") {
  const data_t d = make_data(20000, 100);
  fake_spill_t fake;
  fx_plan_t plan = group_plan();
  plan.memory_limit = 1;
  plan.spill = spill_of(fake);
  mem_source_t s = source_of(d);
  groups_t got;
  CHECK(-1 == collect(plan, s, got));
  CHECK(FX_ERR_LIMIT == fx_errnum());
  CHECK(0 == fake.live());
}

// Verify a plan whose groups need one level of spill more than fx has fails,
// and leaves no file (ISSUE.md 8.9). fx has ten levels: the test lets fewer
// spill.
// 1. Run 100,000 rows of 30,000 keys with a limit of 300 KB, and count its
//    levels of spill: two or more.
// 2. Let as many levels spill: the same groups.
// 3. Let each smaller number spill, down to none: FX_ERR_LIMIT, which says
//    why. Each file made was deleted once, none is left, and the source is
//    closed once. With no level, no file was made.
TEST_CASE("spill: more levels than fx has") {
  const data_t d = make_data(100000, 30000);
  // 1.
  groups_t want;
  fx_stats_t st;
  fx_plan_t plan = group_plan();
  plan.memory_limit = 300 * 1024;
  {
    fake_spill_t fake;
    plan.spill = spill_of(fake);
    mem_source_t s = source_of(d);
    REQUIRE(0 == collect(plan, s, want, &st));
    REQUIRE(st.spill_depth >= 2);
  }
  for (int levels = static_cast<int>(st.spill_depth); levels >= 0; --levels) {
    INFO("levels ", levels);
    const spill_levels_t few(levels);
    fake_spill_t fake;
    plan.spill = spill_of(fake);
    mem_source_t s = source_of(d);
    groups_t got;
    if (levels == static_cast<int>(st.spill_depth)) {
      // 2.
      REQUIRE(0 == collect(plan, s, got));
      CHECK(want == got);
    } else {
      // 3.
      CHECK(-1 == collect(plan, s, got));
      CHECK(FX_ERR_LIMIT == fx_errnum());
      CHECK(std::string(fx_errmsg()).find("more levels") != std::string::npos);
    }
    CHECK((levels > 0) == !fake.gone.empty());
    uint64_t gone_bytes = 0;
    for (const auto &g : fake.gone)
      gone_bytes += g.second;
    CHECK(fake.granted == gone_bytes);
    CHECK(0 == fake.live());
    CHECK(1 == s.closed);
  }
}

// Verify two aggregations on two threads spill to one directory, and do not
// meet in its files (ISSUE.md 8.9).
// 1. Make two sets of 50,000 rows, of 12,000 keys and of 15,000, and group
//    each with no limit.
// 2. Group each with a limit of 300 KB on a thread of its own, both with the
//    files of the other in the directory (spill_side_by_side).
// 3. Confirm each gives its own groups.
TEST_CASE("spill: two threads in one directory") {
  // 1.
  const data_t d[2] = {make_data(50000, 12000), make_data(50000, 15000)};
  groups_t want[2], got[2];
  for (int t = 0; t < 2; ++t) {
    mem_source_t s = source_of(d[t]);
    REQUIRE(0 == collect(group_plan(), s, want[t]));
  }
  CHECK(want[0] != want[1]);
  // 2.
  int rc[2] = {-1, -1};
  spill_side_by_side([&](int t, const fx_spill_t &spill) {
    fx_plan_t plan = group_plan();
    plan.memory_limit = 300 * 1024;
    plan.spill = spill;
    mem_source_t s = source_of(d[t]);
    rc[t] = collect(plan, s, got[t]);
  });
  // 3.
  for (int t = 0; t < 2; ++t) {
    CHECK(0 == rc[t]);
    CHECK(want[t] == got[t]);
  }
}

// Verify a small limit holds groups and spills: a block is a sixty-fourth
// of the limit, and the first table may be smaller than 4,096 entries.
// 1. Run 20,000 rows of 1,000 keys with no limit.
// 2. Run them with limits from 1 KB to 280 KB and a fake spill.
// 3. Confirm each gives the groups of the run with no limit, made files,
//    and left none.
TEST_CASE("spill: a small limit holds groups") {
  const data_t d = make_data(20000, 1000);
  groups_t want;
  // 1.
  mem_source_t s0 = source_of(d);
  REQUIRE(0 == collect(group_plan(), s0, want));
  for (uint64_t kb : {1, 8, 64, 128, 280}) {
    // 2.
    fake_spill_t fake;
    fx_plan_t plan = group_plan();
    plan.memory_limit = kb * 1024;
    plan.spill = spill_of(fake);
    mem_source_t s = source_of(d);
    groups_t got;
    INFO("limit ", kb, " KB");
    REQUIRE(0 == collect(plan, s, got));
    // 3.
    CHECK(want == got);
    CHECK(fake.gone.size() >= 16);
    CHECK(0 == fake.live());
  }
}

// Verify a plan that fits, and one with no keys, make no file, and a plan
// with no spill still fails at the limit (hop's hagg4 and hagg5).
// 1. Run 100,000 rows of 2 keys with a spill and the default limit.
// 2. Run an aggregate with no keys, with a spill and a limit of 1 byte.
// 3. Run 30,000 keys with a limit of 600 KB and no spill.
// 4. Confirm no file in the first two, and FX_ERR_LIMIT in the third.
TEST_CASE("spill: no file unless the table is full") {
  const data_t d = make_data(100000, 2);
  fake_spill_t fake;
  fx_plan_t plan = group_plan();
  plan.spill = spill_of(fake);
  mem_source_t s = source_of(d);
  groups_t got;
  REQUIRE(0 == collect(plan, s, got));
  CHECK(0 == fake.gone.size());

  plan.group_cols.clear();
  plan.memory_limit = 1;
  plan.aggs = {{FX_AGG_COUNT_STAR, -1}, {FX_AGG_SUM, 1}};
  mem_source_t s1 = source_of(d);
  got.clear();
  REQUIRE(0 == collect(plan, s1, got));
  CHECK(0 == fake.gone.size());

  const data_t big = make_data(100000, 30000);
  plan = group_plan();
  plan.memory_limit = 600 * 1024;
  mem_source_t s2 = source_of(big);
  got.clear();
  CHECK(-1 == collect(plan, s2, got));
  CHECK(FX_ERR_LIMIT == fx_errnum());
}

// Verify a spill that has a hook or a prefix, and no directory, is not
// valid.
// 1. Set grow only, and then a prefix only.
// 2. Confirm fx_open fails with FX_ERR_INVALID, and closes the source.
TEST_CASE("spill: a plan with hooks and no directory") {
  fx_plan_t plan = group_plan();
  plan.spill.grow = f_grow;
  mem_source_t s = source_of(make_data(10, 3));
  fx_exec_t *x;
  CHECK(-1 == fx_open(plan, mem_src(s), x));
  CHECK(FX_ERR_INVALID == fx_errnum());
  CHECK(1 == s.closed);
  plan.spill = {};
  plan.spill.prefix = "p";
  mem_source_t s2 = source_of(make_data(10, 3));
  CHECK(-1 == fx_open(plan, mem_src(s2), x));
  CHECK(FX_ERR_INVALID == fx_errnum());
  CHECK(1 == s2.closed);
}

// Verify groups of a bool key and an int4 key are the same in memory and
// through the files, whatever the byte under a null bool (ISSUE.md 7.14).
// 1. Make 60,000 rows of a bool, a third of them null over odd bytes, and an
//    int4 of 5,000 values, and count each pair by hand.
// 2. Group by both with no limit, and with one that spills.
// 3. Confirm both give the counts made by hand, and that the second spilled
//    and left no file.
TEST_CASE("spill: a bool key") {
  // 1.
  rng_t rng;
  mem_source_t s0, s1;
  groups_t want;
  std::map<std::string, int64_t> count;
  for (int b = 0; b < 6; ++b) {
    std::vector<uint8_t> flag_key;
    std::vector<uint32_t> nulls;
    std::vector<int32_t> k;
    for (uint32_t r = 0; r < 10000; ++r) {
      const bool null = 0 == rng.next() % 3;
      if (null)
        nulls.push_back(r);
      flag_key.push_back(static_cast<uint8_t>(rng.next() % (null ? 256 : 2)));
      k.push_back(static_cast<int32_t>(rng.next() % 5000));
      // As collect writes a key: its flag and its bytes, zero for a null.
      std::string key;
      key.push_back(static_cast<char>(null ? TY_VEC_NULL : 0));
      key.push_back(static_cast<char>(null ? 0 : flag_key.back()));
      key.push_back(0);
      key.append(reinterpret_cast<const char *>(&k.back()), 4);
      ++count[key];
    }
    s0.batches.push_back(mk_batch({col_of(flag_key, nulls), col_of(k)}));
  }
  s1.batches = s0.batches;
  for (const auto &[key, n] : count) {
    std::string val(1, '\0');
    val.append(reinterpret_cast<const char *>(&n), 8);
    want.emplace(key, val);
  }

  // 2.
  fx_plan_t plan;
  plan.columns = {TY_EVAL_BOOL, TY_EVAL_I32};
  plan.group_cols = {0, 1};
  plan.aggs = {{FX_AGG_COUNT_STAR, -1}};
  groups_t in_memory, spilled;
  REQUIRE(0 == collect(plan, s0, in_memory));
  fake_spill_t fake;
  plan.memory_limit = 300 * 1024;
  plan.spill = spill_of(fake);
  REQUIRE(0 == collect(plan, s1, spilled));

  // 3.
  CHECK(want.size() > 14000);
  CHECK(want == in_memory);
  CHECK(want == spilled);
  CHECK(fake.gone.size() >= 16);
  CHECK(0 == fake.live());
}

// Verify an execution owns its spill's directory and prefix: the host may
// free its plan and both strings at once (ISSUE.md 7.13).
// 1. Make a plan that spills, with the strings in buffers of the test.
// 2. Open it, free the plan, and blank the buffers.
// 3. Run it to its end: the groups are those of a plan with no limit, on two
//    levels, and each file was in the directory with the prefix.
TEST_CASE("spill: the host frees its strings") {
  // 1.
  const data_t d = make_data(100000, 30000);
  fake_spill_t fake;
  std::vector<char> dir(fake.dir.c_str(),
                        fake.dir.c_str() + fake.dir.size() + 1);
  char prefix[] = "a_prefix_longer_than_a_short_string";
  const std::string start = fake.dir + "/" + prefix + "-";
  auto plan = std::make_unique<fx_plan_t>(group_plan());
  plan->memory_limit = 300 * 1024;
  plan->spill = spill_of(fake);
  plan->spill.dir = dir.data();
  plan->spill.prefix = prefix;
  mem_source_t s = source_of(d);

  // 2.
  fx_exec_t *x;
  REQUIRE(0 == fx_open(*plan, mem_src(s), x));
  plan.reset();
  std::fill(dir.begin(), dir.end(), '\0');
  memset(prefix, 0, sizeof(prefix));

  // 3.
  fx_result_t r;
  int rc;
  size_t groups = 0;
  while (0 == (rc = fx_next(x, r)))
    groups += r.n;
  fx_close(x);
  CHECK(1 == rc);
  groups_t want;
  mem_source_t s0 = source_of(d);
  REQUIRE(0 == collect(group_plan(), s0, want));
  CHECK(want.size() == groups);
  CHECK(fake.gone.size() > 32);
  for (const auto &[path, bytes] : fake.gone)
    CHECK(0 == path.compare(0, start.size(), start));
  CHECK(0 == fake.live());
}
