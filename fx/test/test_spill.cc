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
#include <string.h>

#include <algorithm>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "doctest.h"
#include "fx.h"
#include "fx_group.h"
#include "fx_spill.h"
#include "mem_source.h"

namespace {

/* Files kept in memory, with the calls counted, and a call that fails. */
struct fake_spill_t {
  struct file_t {
    std::vector<uint8_t> bytes;
    size_t pos = 0;
    bool live = true;
  };
  std::vector<file_t> files;
  int calls[4] = {}; /* create, write, rewind, read */
  int drops = 0;
  int fail_op = -1; /* the op whose fail_at-th call fails */
  int fail_at = 0;
  uint32_t chunk = 0; /* a read gives at most this many bytes; 0: any */

  /* Count a call of op; true if it is the one that fails. */
  bool fails(int op) {
    ++calls[op];
    return op == fail_op && calls[op] == fail_at;
  }
  /* The number of files not dropped. */
  int live() const {
    int n = 0;
    for (const file_t &f : files)
      n += f.live;
    return n;
  }
};

/* The spill's create: a new empty file. */
int f_create(void *ctx, int *file) {
  auto *s = static_cast<fake_spill_t *>(ctx);
  if (s->fails(0))
    return fx_set_error(FX_ERR_SPILL, "create failed");
  s->files.emplace_back();
  *file = static_cast<int>(s->files.size()) - 1;
  return 0;
}

/* The spill's write: append to the file. */
int f_write(void *ctx, int file, const void *buf, uint32_t len) {
  auto *s = static_cast<fake_spill_t *>(ctx);
  if (s->fails(1))
    return fx_set_error(FX_ERR_SPILL, "write failed");
  auto &f = s->files[file];
  REQUIRE(f.live);
  f.bytes.insert(f.bytes.end(), static_cast<const uint8_t *>(buf),
                 static_cast<const uint8_t *>(buf) + len);
  return 0;
}

/* The spill's rewind: read from the first byte. */
int f_rewind(void *ctx, int file) {
  auto *s = static_cast<fake_spill_t *>(ctx);
  if (s->fails(2))
    return fx_set_error(FX_ERR_SPILL, "rewind failed");
  s->files[file].pos = 0;
  return 0;
}

/* The spill's read: up to len bytes, in chunks if asked. */
int f_read(void *ctx, int file, void *buf, uint32_t len, uint32_t *got) {
  auto *s = static_cast<fake_spill_t *>(ctx);
  if (s->fails(3))
    return fx_set_error(FX_ERR_SPILL, "read failed");
  auto &f = s->files[file];
  REQUIRE(f.live);
  size_t n = std::min<size_t>(len, f.bytes.size() - f.pos);
  if (s->chunk)
    n = std::min<size_t>(n, s->chunk);
  memcpy(buf, f.bytes.data() + f.pos, n);
  f.pos += n;
  *got = static_cast<uint32_t>(n);
  return 0;
}

/* The spill's drop: the file goes, and only once. */
void f_drop(void *ctx, int file) {
  auto *s = static_cast<fake_spill_t *>(ctx);
  REQUIRE(s->files[file].live); /* once */
  s->files[file].live = false;
  ++s->drops;
}

/* The fx_spill_t of a fake. */
fx_spill_t spill_of(fake_spill_t &f) {
  fx_spill_t sp;
  sp.create = f_create;
  sp.write = f_write;
  sp.rewind = f_rewind;
  sp.read = f_read;
  sp.drop = f_drop;
  sp.ctx = &f;
  return sp;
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
 * and flags. A group that comes twice is an error. Returns 0, or -1 with
 * fx's error as it was.
 */
int collect(const fx_plan_t &plan, mem_source_t &src, groups_t &out) {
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
// 2. Read the file as a source, in batches of 7, with reads of 10 bytes.
// 3. Confirm every value, every null, the order, and the end.
// 4. Close the source: the file is dropped once.
TEST_CASE("spill: a file gives back its rows") {
  fake_spill_t fake;
  fake.chunk = 10;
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
    w.init(spill_of(fake), lay, 3 * lay.width);
    const void *values[3] = {a.data(), b.data(), c.data()};
    const uint8_t *flags[3] = {fa.data(), fb.data(), nullptr};
    for (uint32_t i = 0; i < 100; ++i)
      REQUIRE(0 == w.put(5, values, flags, i));
    CHECK(100 == w.rows());
    CHECK(w.has(5));
    CHECK(!w.has(4));
    REQUIRE(0 == w.finish());
    CHECK(1 == fake.calls[0]); /* one file, for one bucket */

    // 2.
    fx_source_t src;
    REQUIRE(0 == fx_spill_open_source(spill_of(fake), lay, w.take(5), src));
    CHECK(!w.has(5));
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
    CHECK(0 == fake.drops);
    src.close(src.ctx);
    CHECK(1 == fake.drops);
  }
  CHECK(1 == fake.drops); /* the writer gave the file up */
}

// Verify 16 files written in step keep their own rows in order, as hop's
// rfile tests do with many writers and readers on a file.
// 1. Write 4,000 rows, row i to bucket i % 16 or, for some, i % 5.
// 2. Finish, and read each file.
// 3. Confirm each file has its rows, in order, and the others' none.
// 4. Confirm a bucket with no row has no file, and the writer drops the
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
    fx_spill_writer_t w;
    w.init(spill_of(fake), lay, 64);
    // 1.
    for (uint32_t i = 0; i < 4000; ++i)
      REQUIRE(0 == w.put(i < 2000 ? i % 16 : i % 5, values, flags, i));
    REQUIRE(0 == w.finish());
    CHECK(16 == fake.calls[0]);
    // 2. and 3.
    for (uint32_t b = 0; b < 15; ++b) {
      fx_source_t src;
      REQUIRE(0 == fx_spill_open_source(spill_of(fake), lay, w.take(b), src));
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
}

// Verify a file cut within a row is an error and not a short row.
// 1. Write 3 rows, and cut the file by one byte.
// 2. Read: FX_ERR_SPILL.
TEST_CASE("spill: a file that ends within a row") {
  fake_spill_t fake;
  fx_spill_layout_t lay;
  lay.init({TY_EVAL_I64});
  int64_t v[3] = {1, 2, 3};
  const void *values[1] = {v};
  const uint8_t *flags[1] = {nullptr};
  fx_spill_writer_t w;
  w.init(spill_of(fake), lay);
  for (uint32_t i = 0; i < 3; ++i)
    REQUIRE(0 == w.put(0, values, flags, i));
  REQUIRE(0 == w.finish());
  fake.files[0].bytes.pop_back();
  fx_source_t src;
  REQUIRE(0 == fx_spill_open_source(spill_of(fake), lay, w.take(0), src));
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
// 1. Make 2,000 groups: the table is not full.
// 2. Feed 4,000 keys, 1,000 of them known: the table goes full at the
//    batch, the known keys find their rows, the others miss, in order.
// 3. Feed known keys and unknown ones again: no group is made, and a key
//    that missed misses again, with the same hash.
TEST_CASE("spill: a full table stays full") {
  fx_group_table_t t;
  t.init({TY_EVAL_I64}, 1, 300 * 1024);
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
  std::vector<int64_t> keys(2000);
  for (int i = 0; i < 2000; ++i)
    keys[i] = i;
  feed(keys, nmiss);
  CHECK(0 == nmiss);
  CHECK(2000 == t.count());
  CHECK(!t.full());
  std::vector<uint8_t *> row(5000, nullptr);
  for (int i = 0; i < 2000; ++i)
    row[i] = addr[i];
  uint64_t hash_of[5000] = {};

  // 2.
  keys.resize(4000);
  for (int i = 0; i < 4000; ++i)
    keys[i] = 1000 + i;
  feed(keys, nmiss);
  CHECK(t.full());
  CHECK(2000 == t.count());
  CHECK(3000 == nmiss); /* keys 2000..4999 */
  for (uint32_t j = 0; j < nmiss; ++j) {
    CHECK(j + 1000 == miss[j]);
    hash_of[keys[miss[j]]] = t.hash(miss[j]);
  }
  for (int i = 0; i < 1000; ++i)
    CHECK(row[1000 + i] == addr[i]);

  // 3.
  keys = {5, 4999, 1999, 2000, 3500, 0};
  feed(keys, nmiss);
  CHECK(2000 == t.count());
  CHECK(3 == nmiss);
  CHECK(1 == miss[0]);
  CHECK(3 == miss[1]);
  CHECK(4 == miss[2]);
  CHECK(hash_of[4999] == t.hash(1));
  CHECK(hash_of[3500] == t.hash(4));
  CHECK(row[5] == addr[0]);
  CHECK(row[1999] == addr[2]);
  CHECK(row[0] == addr[5]);
}

// Verify the misses of a batch keep the rows' order when one of them has to
// step past an entry with its salt, so that a spill file keeps the input's.
// 1. Find a key A and a key B whose hashes have the same salt and the same
//    first place in a table of 4,096 entries.
// 2. Make A a group, and fill the table with other keys.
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
  t.init({TY_EVAL_I64}, 1, 300 * 1024);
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
  std::vector<int64_t> keys(2000);
  for (int i = 0; i < 2000; ++i)
    keys[i] = i;
  feed(keys, nmiss);
  keys.resize(3000);
  for (int i = 0; i < 3000; ++i)
    keys[i] = 2000 + i;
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
// 2. Run them with a limit of 600 KB and a fake spill: the table holds
//    1,129 groups, so the files are read in a second level.
// 3. Confirm the two are equal, and that files were made on two levels.
// 4. Confirm every file was dropped once, and each source closed once.
TEST_CASE("spill: past the limit, the same groups") {
  const data_t d = make_data(100000, 30000);
  groups_t want, got;

  // 1.
  mem_source_t s0 = source_of(d);
  REQUIRE(0 == collect(group_plan(), s0, want));
  CHECK(want.size() > 28000);

  // 2.
  fake_spill_t fake;
  fake.chunk = 4096;
  fx_plan_t plan = group_plan();
  plan.memory_limit = 600 * 1024;
  plan.spill = spill_of(fake);
  mem_source_t s1 = source_of(d);
  REQUIRE(0 == collect(plan, s1, got));

  // 3.
  CHECK(want == got);
  CHECK(fake.calls[0] > 32);

  // 4.
  CHECK(fake.calls[0] == fake.drops);
  CHECK(0 == fake.live());
  CHECK(1 == s1.closed);
}

// Verify a limit with room for one level gives the same groups, with the
// files of the first level only.
// 1. Run 100,000 rows of 6,000 keys with a limit of 600 KB: 1,129 groups
//    stay, and the rest go to 16 files whose groups fit.
// 2. Confirm the groups equal those with no limit, and 16 files were made.
TEST_CASE("spill: one level") {
  const data_t d = make_data(100000, 6000);
  groups_t want, got;
  mem_source_t s0 = source_of(d);
  REQUIRE(0 == collect(group_plan(), s0, want));
  fake_spill_t fake;
  fx_plan_t plan = group_plan();
  plan.memory_limit = 600 * 1024;
  plan.spill = spill_of(fake);
  mem_source_t s1 = source_of(d);
  REQUIRE(0 == collect(plan, s1, got));
  CHECK(want == got);
  CHECK(16 == fake.calls[0]);
  CHECK(0 == fake.live());
}

// Verify a table that fills in the middle of a batch keeps a key whole: the
// rows of a key are all in the table or all in a file.
// 1. Make one batch of 10,000 rows: keys 0..4,999, then again.
// 2. Run it with a limit that holds 1,129 groups.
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
  plan.memory_limit = 600 * 1024;
  plan.spill = spill_of(fake);
  mem_source_t s1 = source_of(d);
  REQUIRE(0 == collect(plan, s1, got));
  CHECK(5000 == want.size());
  CHECK(want == got);
  CHECK(fake.calls[0] > 0);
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
  CHECK(fake.calls[0] > 0);
}

// Verify a failure of the files ends the plan with FX_ERR_SPILL, and every
// file is dropped once.
// 1. For each of create, write, rewind and read, and for the 1st, 3rd and
//    8th call of it, run a plan that spills with that call failing.
// 2. Confirm the plan fails with FX_ERR_SPILL if the call was made, and
//    that it gives the right groups if the call was never made.
// 3. Confirm no file is left live after fx_close.
TEST_CASE("spill: a failing file") {
  const data_t d = make_data(30000, 9000);
  groups_t want;
  mem_source_t s0 = source_of(d);
  REQUIRE(0 == collect(group_plan(), s0, want));
  for (int op = 0; op < 4; ++op) {
    for (int at : {1, 3, 8}) {
      fake_spill_t fake;
      fake.fail_op = op;
      fake.fail_at = at;
      fx_plan_t plan = group_plan();
      plan.memory_limit = 600 * 1024;
      plan.spill = spill_of(fake);
      mem_source_t s = source_of(d);
      groups_t got;
      const int rc = collect(plan, s, got);
      if (1 == at)
        CHECK(-1 == rc); /* every kind of call is made */
      if (fake.calls[op] >= at) {
        CHECK(-1 == rc);
        CHECK(FX_ERR_SPILL == fx_errnum());
      } else {
        CHECK(0 == rc);
        CHECK(want == got);
      }
      CHECK(0 == fake.live());
      CHECK(1 == s.closed);
    }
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
  CHECK(0 == fake.calls[0]);

  plan.group_cols.clear();
  plan.memory_limit = 1;
  plan.aggs = {{FX_AGG_COUNT_STAR, -1}, {FX_AGG_SUM, 1}};
  mem_source_t s1 = source_of(d);
  got.clear();
  REQUIRE(0 == collect(plan, s1, got));
  CHECK(0 == fake.calls[0]);

  const data_t big = make_data(100000, 30000);
  plan = group_plan();
  plan.memory_limit = 600 * 1024;
  mem_source_t s2 = source_of(big);
  got.clear();
  CHECK(-1 == collect(plan, s2, got));
  CHECK(FX_ERR_LIMIT == fx_errnum());
}

// Verify a plan with some of the callbacks only is not valid.
// 1. Set create only.
// 2. Confirm fx_open fails with FX_ERR_INVALID, and closes the source.
TEST_CASE("spill: a plan with some callbacks") {
  fake_spill_t fake;
  fx_plan_t plan = group_plan();
  plan.spill.create = f_create;
  mem_source_t s = source_of(make_data(10, 3));
  fx_exec_t *x;
  CHECK(-1 == fx_open(plan, mem_src(s), x));
  CHECK(FX_ERR_INVALID == fx_errnum());
  CHECK(1 == s.closed);
}
