/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * tupdecode.cc -- the time sm2's tuple codec takes to decode, with no
 * storage: ../tupdecode.sh builds and runs it.
 *
 * 1. Lay 100,000 tuples of 100 columns end to end in memory.
 * 2. Decode the first n columns of each, as the executor asks for them.
 * 3. Decode column n alone.
 * Prints the best of 40 passes, in ns a row, a line for each:
 * "digres <table> <n> <first|alone> <ns> <bytes a row> <sum>".
 */

#include "sm2.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

namespace {

constexpr size_t nrows = 100000;
constexpr size_t ncols = 100;
constexpr int passes = 40;

/* The type of column g, from 1, of table shape. */
const sm2::type_t *type_of(char shape, size_t g) {
  if (shape == 't') {
    return g % 10 == 5 ? &sm2::type_text : &sm2::type_int4;
  }
  // No two columns next to each other are read the same way.
  if (shape == 'm' && g > 1) {
    const sm2::type_t *cycle[] = {&sm2::type_int4, &sm2::type_int8,
                                  &sm2::type_text, &sm2::type_bool,
                                  &sm2::type_int8};
    return cycle[g % 5];
  }
  return &sm2::type_int4;
}

/* Whether column g, from 1, of table shape is null. */
bool is_null(char shape, size_t g) {
  return shape == 'n' && g % 2 == 1 && g > 1;
}

/* Time decode over rows, and print its line. */
template <typename F>
void run(const char *table, size_t col, const char *how, size_t bytes,
         const std::vector<std::string_view> &rows, F decode) {
  double best = 1e18;
  long sum = 0;
  for (int pass = 0; pass < passes; pass++) {
    sum = 0;
    const auto start = std::chrono::steady_clock::now();
    for (std::string_view row : rows) {
      sum += decode(row);
    }
    const std::chrono::duration<double, std::nano> took =
        std::chrono::steady_clock::now() - start;
    best = std::min(best, took.count());
  }
  printf("digres %s %zu %s %.1f %zu %ld\n", table, col, how, best / nrows,
         bytes / nrows, sum);
}

/* Build table's rows, and time each decode of them. */
void bench(const char *table) {
  const char shape = table[0];
  // 1. The schema, and the rows end to end in one string.
  std::vector<sm2::attribute_t> schema;
  for (size_t g = 1; g <= ncols; g++) {
    schema.push_back({type_of(shape, g), -1, false, std::nullopt});
  }
  const sm2::tup_desc_t desc(schema);
  std::vector<sm2::datum_t> datums(ncols);
  std::unique_ptr<bool[]> nulls(new bool[ncols]);
  const std::span<bool> isnull(nulls.get(), ncols);
  std::string arena, tuple;
  std::vector<size_t> ends;
  for (size_t r = 1; r <= nrows; r++) {
    const std::string text = sm2::make_varlena("abcdefgh" + std::to_string(r));
    for (size_t g = 1; g <= ncols; g++) {
      isnull[g - 1] = is_null(shape, g);
      const sm2::type_t *type = type_of(shape, g);
      datums[g - 1] = &sm2::type_text == type
                          ? sm2::datum_from_ptr(text.data())
                      : &sm2::type_bool == type
                          ? sm2::datum_from_bool(true)
                          : sm2::datum_from_int32(static_cast<int32_t>(r + g));
    }
    if (sm2::tup_encode(desc, datums, isnull, tuple) != 0) {
      abort();
    }
    arena += tuple;
    ends.push_back(arena.size());
  }
  std::vector<std::string_view> rows;
  size_t start = 0;
  for (size_t end : ends) {
    rows.emplace_back(arena.data() + start, end - start);
    start = end;
  }
  for (size_t n : {1, 10, 50, 100}) {
    // 2. The first n columns.
    run(table, n, "first", arena.size(), rows, [&](std::string_view row) {
      sm2::tup_reader_t reader;
      if (sm2::tup_read_begin(desc, row, reader) != 0 ||
          sm2::tup_read(reader, n, datums, isnull) != 0) {
        abort();
      }
      return sm2::datum_to_int32(datums[n - 1]);
    });
    // 3. Column n alone.
    run(table, n, "alone", arena.size(), rows, [&](std::string_view row) {
      sm2::tup_reader_t reader;
      const uint32_t col = static_cast<uint32_t>(n - 1);
      if (sm2::tup_read_begin(desc, row, reader) != 0 ||
          sm2::tup_read_cols(reader, {&col, 1}, datums, isnull) != 0) {
        abort();
      }
      return sm2::datum_to_int32(datums[n - 1]);
    });
  }
}

} // namespace

/* Time the four tables. */
int main() {
  for (const char *table : {"int", "null", "text", "mixed"}) {
    bench(table);
  }
}
