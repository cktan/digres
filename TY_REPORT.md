# TY_REPORT: review of `ty/`

This is a review of the library of the SQL types at `aa62cf48`.
It covers the bugs found, the API, and the unit tests that are
missing. No code was changed, and the bugs are filed in
`ISSUE.md`, by the numbers in §2. The smaller faults of §4.4 are
issue 1.96.

## 1. Scope and method

An earlier review of ty read the code, and found issues 1.59 to
1.67, all closed. So this review tested more than it read.

- **Compared with PostgreSQL 18.6.** The same random statements
  ran on digres and on PostgreSQL's own server, and the answers
  were compared. digres calls ty for all of these types.
- **Compared with exact arithmetic.** The `numeric` operations
  were checked by fractions in Python, as digres's `numeric` has
  other limits than PostgreSQL's.
- **Run under the address and the undefined behavior
  sanitizers:** the readers of text, the formats and the chunk,
  on random and damaged input.
- **Read in full:** the expression engine (`eval_*.cc`),
  `chunk.cc`, `text.cc`, `decimal.cc`, `math.cc`, `decscale.cc`,
  `format.cc`, `hll.cc`, `string_agg.cc`, `clock.cc`, `uuid.cc`,
  `int.cc`, and about half of `vec.cc` and `bytea.cc`.
- **Not read:** the ported files (`dtparse.cc`, `timezone.cc`,
  `unicode.cc`, `src/ryu/`), and `fromchar.cc`, `tochar.cc`,
  `tonum.cc`, `datetime*.cc` but for the places a test pointed
  to.
- **Run:** ty's unit suite with `gcov`, in a copy of the tree.
  All 204 cases passed.

**Reproduced** and **measured** mean that a program showed it.
**Read** means that nothing was run.

## 2. Summary

| # | Finding | Severity | State | Reached from digres | Issue |
|---|---|---|---|---|---|
| 4.1 | `ty_dch_parse()` reads past the end of a text that ends in half a UTF-8 character | Low | reproduced | no known way: digres checks UTF-8 when a text comes in | 1.97 |
| 4.2 | `to_char()` of a very long interval overflows an `int`, which C++ leaves undefined | Low | reproduced | yes; the answer is right today | 1.98 |
| 4.3 | ty reads and writes decimals and floats by the process's locale, and does not say so | Low | reproduced | no: digres keeps `LC_NUMERIC` at `C` | 1.99 |
| 5.1 | A chunk costs 180 to 1,050 ns a value to build | Medium | measured; known | yes, at each seal | 2.30 |

**No wrong answer was found in ty.** It is the best tested part
of the repository, and its answers are PostgreSQL's.

The comparison did find a bug outside ty. On a columnar table,
`SELECT g, sum(1.5) FROM t GROUP BY g` fails. It is in
`FX_REPORT.md` §3.3.

## 3. What was compared, and the differences

| Family | Statements | Differences that matter |
|---|---|---|
| Date, time, timestamp, interval: text in and out, `extract`, `date_trunc`, `age`, `date_bin`, zones, casts | 203,000 | none |
| `to_char`, `to_timestamp`, `to_date`, `to_number` | 406,000 | none |
| `text`, `LIKE`, regular expressions, `format`, `normalize`, `uuid`, `bool` | 203,000 | none |
| The integers and their casts | 83,000 | none |
| The floats, their functions and text | 83,000 | none |
| `bytea`, `encode`, hashes | 83,000 | none |
| `numeric`, against exact fractions | 24,000 | none |
| Queries with filters, groups, sorts and joins, over 16 types: row store, column store and PostgreSQL | 9,800 | none |
| Expressions that can fail, in filters and aggregates, over the same three | 29,400 | the bug in fx |

About two statements in five were an error in PostgreSQL, and
digres gave the same error. Both servers used the C collation.

These differences were seen, and are right as they are:

- **The last digits of some floats** (`interval * float8`,
  `asind`, `corr`). PostgreSQL's build on ARM fuses a
  multiplication and an addition. ty's build does not
  (`-ffp-contract=off`), so that its results are the same on
  every machine.
- **`right(s, -2147483648)`** is empty in ty, as the rule says.
  PostgreSQL overflows, and returns the whole string.
- **`to_char(int4, '9V99')` past the range of an `int4`** is an
  error in ty. PostgreSQL prints digits of a wrapped number.
- **A shift by the width or more** is an error in digres.
- **The zero that stands for a group** of `0` and `-0` has either
  sign: it is the first one met, and the two servers read the
  rows in another order.
- **`numeric`** has 17 or 36 digits, no NaN and no infinity, and
  `ln`, `exp` and `power` have a `double`'s digits
  (`dg/DECIMAL.md`).

## 4. Bugs

### 4.1 A date read by a format can read past its text

**Low. Reproduced with the address sanitizer.**

- **Where:** `from_char()` (`src/fromchar.cc:411`, `:422` and
  `:425`), and the two like it at `:336` and `:339`. They step
  over a character by the length that its first byte says. They
  do not look for the NUL.
- The case: the format `x-YYYY`, and a text of the one byte `E6`.
  The step is 3 bytes, over the NUL and past the end. The loop
  goes on in the memory after it.
- `ty_text.h` promises that no function reads past its string,
  whatever the bytes. `ty_tochar.h` says only that the text ends
  in NUL.
- **Fix:** stop at a NUL inside the character. The cost is for a
  character of 2 bytes or more only.

The other readers took 80,000 rounds of random bytes, half of
them not UTF-8, with no fault: text, `LIKE`, `normalize`,
`unistr`, `encode`, `decode`, `uuid`, dates, intervals, floats
and decimals.

### 4.2 The days of a long interval overflow an `int`

**Low. Reproduced with the undefined behavior sanitizer.**

- **Where:** `ty_date2j()` (`src/datetime.cc:62`). Other
  intervals reach `ty_date2isoweek()`, `ty_date2isoyear()` and
  `ty_date2isoyearday()` (`:493`, `:518` and `:531`).
- The case: `to_char(interval '2147483647 days', 'IYYY')`. The
  days are taken as the day of a month, and are added to a Julian
  day in an `int`.
- digres prints what PostgreSQL prints today. PostgreSQL is built
  with `-fwrapv`, which makes the overflow wrap. `dg/Makefile`
  has the flag and `ty/Makefile` does not, so a new compiler may
  change ty's answer.
- **Fix:** add `-fwrapv` to ty's flags, as ty holds code ported
  from PostgreSQL. It can cost a loop with an `int` index a
  little: measure `bench/` first. Or refuse such a field, or
  compute in `int64_t`.

### 4.3 The locale of the process changes decimals

**Low for digres. Reproduced.**

- **Where:** `strtod()`, `strtof()` and `snprintf("%.*f")` in
  `float.cc`, `math.cc` and `decin.cc`.
- With `LC_NUMERIC` set to `de_DE.utf8`:
  - `ty_fp64_parse("1.5")` gives 1, with no error;
  - `ty_dec128_from_double(2.5, 1)` gives 166, with no error:
    `parse_fixed()` takes the comma for a digit.

- digres sets `LC_NUMERIC` to `C` and never changes it. sm is to
  serve other database systems, and their process may have
  another locale.
- **Fix:** say it in `ty.h`, as a rule for the host. A better one
  is `std::from_chars()` and `std::to_chars()`, which read no
  locale. `from_chars()` is usually faster than `strtod()` too.
  Compare its answers with `strtod()`'s on the known vectors
  first.

### 4.4 Smaller faults

All are read, and Low.

| Where | Fault |
|---|---|
| `ty_chunk_build()` | It does not check that a value is a whole varlena, as the header asks. One whose header is wrong builds a chunk that `ty_chunk_open()` then refuses as damaged, when the row is gone from the row store. The check is `is_varlena()`, in the same file |
| `ty_uuid_v4()`, `ty_uuid_v7()` | A failure of `getrandom()` is `TY_ERR_EXCEPTION`, which `ty_error.h` says is a bug in ty |
| `tyr_bytea_parse()` (`src/bytea.cc`) | The loop of the escaped form is there twice: `decode_escape()` in the same file is the same code |
| `char_len()`, `clen()`, `mblen_at()` | The length of a UTF-8 character is written in six files, with small differences. One in a header of `src/` is enough, with a form that takes the end of the text. 4.1 comes from this |
| `eval_compile.cc:635` | `isalpha()` follows the process's locale, as in 4.3: the names a program may use change with it |

These suspicions were tested, and are not faults: a `cond` of
8,000 pairs (it compiles, and a longer one is refused), a `let`
value used after the operation that overwrote its place, a
`max_n` of 4 billion (it is `TY_ERR_NOMEM`), and expressions 200
deep.

## 5. Performance

### 5.1 The build of a chunk

**Measured,** on the optimized library, 10,000 values a chunk:

| Values | Build, a value | Open, a value |
|---|---|---|
| `int4`, 100 distinct | 178 ns | 1.3 ns |
| `int4`, all distinct | 562 ns | 0.9 ns |
| `int8`, all distinct | 554 ns | 1.6 ns |
| `int8`, ascending | 329 ns | 1.7 ns |
| Text of 10 bytes | 628 ns | 18 ns |
| Text of 40 bytes | 1,047 ns | 52 ns |

- `sm/COLSTORE_REVIEW.md` records the cost for a distinct `int4`
  (535 ns). The table adds the other types.
- At 550 ns, one million rows of 20 columns take 11 seconds of
  CPU to seal. To open a chunk of integers is more than 100 times
  cheaper.
- **Why:** each value is a `std::string` three times (its key,
  its entry in the set of distinct keys, its datum). The distinct
  keys are sorted, and so are the distinct datums. `pack()`
  writes one bit at a time.
- **Fix, in order of gain for the work:**
  1. Give a fixed type of 2, 4 or 8 bytes a path of its own. Its
     key and its datum fit a `uint64_t`: sort an array of
     numbers, and count the distinct ones in it. The set, the
     strings and one sort go away.
  2. Stop the set of distinct keys, and the dictionary, once they
     cannot be of use. A chunk of distinct values needs the
     hashes only, as the chunks with an external pointer do.
  3. Write `pack()` a word at a time, as `unpack()` reads.
- The bytes of the file do not change, so the old and the new
  path can be compared on random values.

### 5.2 Others

| Where | Cost |
|---|---|
| `filter_may_hold()` | It copies each key of an exact filter into a `std::string` to compare it, and goes through all of them for each value of an `IN`. The keys are sorted, and a `string_view` compares with no copy. It runs once a chunk, so the gain is small |
| `tyr_bytea_position()` | It tries each place with `memcmp()`. `text`'s search has a skip table in `text.cc` and works on bytes. It would serve both |

## 6. The API

### 6.1 What is good

- A function is pure, takes no handle and allocates only where
  the header says so. This makes it easy to test, and to compare
  with PostgreSQL.
- One rule for an error: -1, a code, a message, and for a vector
  the row.
- The vector operations have one shape, and `CODE.md` §1 says how
  to write the next one.
- The chunk takes a type's key as a function. So ty knows no
  column and no collation, and a reader needs neither.

### 6.2 Suggested improvements, in order of value

1. **One way to report the reason of a failure.** There are five
   today:
   - `ty_errnum()` alone, for most;
   - `int *why` (`ty_dec128_parse()`, `ty_text_unistr()`);
   - `int *dterr` and a `ty_dtin_extra_t` (dates);
   - `ty_dch_error_t`, with a detail and a hint (`to_timestamp`);
   - the fields `had` and `need` of a state (`format`,
     `string_agg`).

   Put a reason, a detail and a hint in the thread's error state,
   as `ty_erridx()` is. The host then has one function that turns
   ty's error into its own, and sm can say more than "invalid".
2. **Give sm the text of a value in one call.**
   `ty_timestamptz_parse()` needs a table of five hooks.
   `fromchar` has another table, and `to_char` two more for
   locales. A host with ty's own zones and no session table, such
   as sm, needs a default: NULL for the hooks could mean "ty's
   zones, and no abbreviations".
3. **Use enums, not `int`, for a unit, a style and an order.**
   `ty_timestamp_trunc(int code, ...)` and `ty_date_format(tm,
   int style, int order, ...)` accept any number, and two swapped
   arguments compile. `ty_chunk.h` and `ty_eval.h` have enums.
4. **Use `bool` where a value is one.** `has_count`, `utf8`,
   `force`, `pad`, `left` and `right` are `int`. In
   `ty_bpchar_fit(s, 5, 1, 0, &out)`, the reader cannot tell
   which is which. `sm/CODE.md`'s shape of a call asks for this
   too.
5. **Hide what is not an operation.** 590 functions are declared,
   and the hosts name 450 of them. Of the other 140, some 35 are
   the cold halves of inline functions (`_slow`, `_error`,
   `_scaled`, `_full`) and stand among the operations. Move them
   to one header, `ty_inline.h`, which the others include.
6. **Remove, or say who will use it.** No code outside ty's tests
   calls these: `ty_int16_gcd()`, `ty_int16_lcm()`,
   `ty_bool_cmp()`, `ty_bpchar_eq()`, `ty_text_starts_with()`,
   `ty_text_regex()` with the engine it needs and
   `ty_tz_data_version()`. `tyvec_dict_mark()` is in
   `FX_PLAN.md`, so it can stay. `ty_float_regr_combine()` serves
   a parallel aggregate, and digres has none.
7. **Split `ty_datetime.h`** (758 lines) into the arithmetic and
   the text. sm needs the first only.
8. **Say the cost of a run of the engine.** `ty_run_new()` takes
   `max_n` values for each slot of the stack: 20 MB for an
   expression 200 deep on 10,000 rows. Give the size as a
   function of the program, so that a host can count it in its
   memory limit.

## 7. Missing tests

### 7.1 Coverage of the unit suite

`TEST_REVIEW.md` gives ty 96.3% of lines and 85.2% of branches.
The files below 95%, in the unit suite alone:

| File | Lines | What is not run |
|---|---|---|
| `eval_run.cc` | 62.4% | Counted for each type of a template: many can never run, such as a cast from `d128`. Of those that can: the scalar compares of `d64` and `d128` |
| `unicode_category.cc` | 72.4% | `ty_u_cased()`, `ty_u_case_ignorable()`, `ty_u_isalnum()`, `ty_u_isgraph()` |
| `aggfloat.cc` | 72.7% | `ty_float_regr_combine()` |
| `error.cc` | 72.7% | The names of three codes |
| `float.cc` | 83.7% | `ty_fp64_cbrt_slow()` |
| `format.cc` | 85.2% | The path for a result near 1 GB |
| `timezone.cc` | 86.8% | `gmtload()`, `gmtsub()`, `ty_tz_file()`: ported code |
| `tonum.cc` | 89.6% | `ty_num_describe()`, `ty_num_to_char_digits()`: digres's tests run them |
| `chunk.cc` | 92.9% | The catch of an exception; keys of infinities alone in a bound; statistics cut short |
| `abbrev.cc`, `dtparse.cc`, `fromchar.cc` | 93% to 94% | Rare fields |

### 7.2 Tests to add

| Test | Why |
|---|---|
| **The comparison with PostgreSQL, kept in the repository and run each night with new seeds** | It is the test of §3. PostgreSQL 18.6 is in `ext/` already, for `psql`. `nightly.sh` has no such job yet |
| **The same rows and queries in the row store and the column store, compared** | It found the bug in fx, twice in its first 1,800 statements. Give it literals alone, `CASE`, errors and nulls |
| The readers and the formats under the sanitizers, on random bytes | Such a run found 4.1 and 4.2, and long formats are what issue 1.59 was. `make asan` runs the cases by hand only |
| A damaged chunk with a right CRC | 8,000 rounds passed for this review. A case by hand covers each check, and random damage covers their mixes |
| `ty_dch_parse()` of a text cut in a character | 4.1 |
| `to_char()` of an interval of the most and the fewest days, for `IYYY`, `IW` and `IDDD` | 4.2 |
| `numeric` against exact fractions, with a seed | The known vectors come from digres itself, so they cannot find a fault that was there when they were made |
| The engine: scalar `d64` and `d128` compares | Not reached. The random test of programs makes no decimal |
| Two threads that find new time zones, while one uses them | `TEST_REVIEW.md` §3.1 says that no test of the zone cache was found |
| `ty_errname()` for each code up to `TY_ERR_LAST` | A loop, so that a new code cannot be forgotten |
| `ty_vl_new()` at `TY_VARLENA_MAX_LEN` and one past it, with an allocator that refuses | The limit is checked only through functions that reach it with small values |

The programs of this review are not in git.

## 8. What to do first

1. Fix the failing aggregate of a constant (`FX_REPORT.md` §3.3).
   It is the one fault here that a user can meet.
2. Keep the comparisons as nightly tests.
3. Build a chunk of integers without strings.
4. Stop the read past the text, and add `-fwrapv`.
5. Decide on one error state with a reason, before sm calls more
   of ty.
