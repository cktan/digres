# DESIGN — ty, the operations of the SQL types

ty is a library of pure functions over the SQL types. sm calls
it, and digres calls it. It holds the arithmetic and the rules of
a type, and none of what a host adds: no session, no catalog, no
`palloc()`, no `ereport()`.

- [`README.md`](README.md) says how to build and test it.
- [`CODE.md`](CODE.md) holds the rules for code in ty, those of
  a simple vector operation among them.
- `include/ty.h` is the interface.
- This document says how ty is put together, and why.
- [`../sm/TYPEMOVE_PLAN.md`](../sm/TYPEMOVE_PLAN.md) says what
  moves into ty, and in what order.

ty holds the operations of the integers, floats, decimals, bool,
uuid, bytea, the string types, `date`, `time`, `timetz`,
`timestamp`, `timestamptz` and `interval`. `money`, `"char"`,
`oid`, arrays and `jsonb` are out of its scope.

---

## 1. Where ty stands

- **ty depends on nothing else in the repository**, as sq does.
  It needs the C++ standard library, POSIX, and zstd for the
  chunk (section 27).
- **sm and digres depend on ty.** sm uses it for the type API.
  digres calls it from its wrappers, which keep
  `PG_FUNCTION_ARGS`, the aggregates and the error text.
- **ty has its own error state and its own error codes.** sm
  maps a ty error to its own code. digres maps it to a SQLSTATE.
- **ty follows [`../sm/CODE.md`](../sm/CODE.md)**, with these
  changes: its names start with `ty_`, not `sm_`, and its errors
  are in `include/ty_error.h`.

## 2. The call

The interface is C in style and compiled as C++, as `sm.h` is.

- A call is a plain function. It takes no handle and looks
  nothing up, so a statement's instruction count does not move.
- A call returns 0 on success and -1 on failure. A call that
  yields a value gives it through its last parameter, set only on
  success.
- A unit of time, a date style, an interval style and a field
  order have an enum type each (`ty_unit_t`, `ty_datestyle_t`,
  `ty_intstyle_t`, `ty_dateorder_t`), with PostgreSQL's values. A
  flag that a call takes is a `bool`. So the compiler refuses an
  integer, or two arguments in the wrong order, for an enum.
- A call that cannot fail returns its result, and may be an
  inline function in the header, so that a host's wrapper costs
  no call: `ty_dec64_neg`, `_abs` and `_sign` are. So are the
  equal-scale paths of `add` and `sub`, and the whole of `mul`,
  for both types, each with an out-of-line `_scaled` function
  for two scales and the cold `ty_err_range()` for the error. So
  is the usual case of `ty_dec64_cmp`. A host that packs a
  decimal
  so that its words order as its values do may compare the
  words itself, as digres does: it costs a sort less than
  unpacking both (`../sm/TYPEMOVE_PLAN.md`, step 3).
- The error state is per thread: `ty_errnum()`, `ty_errmsg()`,
  `ty_erridx()`, `ty_errname()`. A message is copied into a
  buffer of the thread, so an error can be recorded when memory
  has run out. `ty_erridx()` is the row an operation on vectors
  failed on (§21), and 0 for any other error.
- No exception crosses the interface, in either direction.
- **What is not an operation is in `ty_cold.h`.** An in-line
  function needs its rare case and its error compiled out of
  line. Those `_slow`, `_scaled`, `_full` and `_error` functions
  are declared there. The headers include it, and a host calls
  the operation instead. `ty_dec64_cmp_scaled` and
  `ty_dec128_cmp_scaled` stay in `ty_decimal.h`: digres calls
  them. So do the calls of `ty.h` that record an error.
- **Some operations have no caller yet** in sm, digres, aa or fx.
  They complete the set of their type, and stay for a later
  caller:
	- `ty_bool_cmp`, `ty_int16_gcd`, `ty_int16_lcm`;
	- `ty_int64_to_fp32`, `ty_int64_to_fp64`, `ty_fp32_to_int64`;
	- `ty_text_starts_with`, `ty_bpchar_eq`, `ty_bpchar_truelen`:
	  digres has PostgreSQL's own, under the collation rules;
	- `ty_timestamptz_sub_interval`, `ty_tz_localtime`: digres
	  adds the negated interval, and calls `ty_tz_localtime_pg`;
	- `ty_tz_data_version`, `ty_tz_file`.

## 3. Memory

Three kinds of result, three answers:

| Result | Example | Memory |
| --- | --- | --- |
| By value | `decimal64 + decimal64` | none: it is the return value |
| Fixed width by reference | `decimal128`, `uuid` | the caller's storage: an out-parameter |
| Variable width | `text || text`, `replace()` | the thread's alloc function |

### 3.1 The alloc and free functions

```cpp
typedef void* (*ty_alloc_fn)(size_t size);
typedef void (*ty_free_fn)(void* ptr);

int ty_set_alloc(ty_alloc_fn alloc, ty_free_fn free);
```

These are the rules of every allocator in this repository: the
`sq_allocator_t` of `../sq/include/sq.h` follows them too.

1. `alloc` returns `size` bytes, aligned to at least 8, or NULL
   when it cannot.
2. `free` takes a pointer that `alloc` returned before. ty never
   passes it NULL.
3. Neither function may throw or `longjmp`. A host whose
   allocator throws wraps it: the wrapper catches the exception
   and returns NULL.
4. ty calls them only on the thread that set them. They need no
   thread safety of their own.
5. They have the signatures of `malloc` and `free`: no argument
   for a context.

A function that allocates fails with `TY_ERR_NOMEM` when `alloc`
returns NULL.

### 3.2 A setting belongs to a thread

- `ty_set_alloc` sets the functions of the calling thread, and
  no other thread.
- A thread that sets none has `malloc` and `free`.
- Both arguments NULL restores that default. Only one NULL fails
  with `TY_ERR_INVALID` and changes nothing.
- The host calls it at the start of each of its threads. digres
  calls it in `ty_thread_init()`, which the main thread, each
  session thread and each adopted thread run: the functions are
  `palloc_extended()` with `MCXT_ALLOC_NO_OOM` (and NULL past
  `MaxAllocSize`, so that none throws) and `pfree()`, so a result
  is in the memory context of the call. sm calls it at the start
  of each of its own threads (the garbage collector, the reaper
  of databases, the zeroing of the log, the index builders, the
  sealer and the btree reapers). Each makes an `sm0::arena_t` of
  its own, and gives ty a lambda that cuts from it (a piece is a
  multiple of 8 bytes, and `free` does nothing). The thread keeps
  the arena as its handle: a thread that runs jobs in a loop
  calls `arena.reset()` after each job, so that the arena does
  not grow without end, and no result of ty from a job may live
  past it. The arena goes at the thread's end. The timer thread
  of sm0 calls none, and sm0 does not link ty. An index-build
  thread that digres adopts is given the functions of digres
  then. sm's builds link ty (`ty.mk`).
- A thread calls it before its first call that returns a result.
  It does not change the functions while a result of the thread
  is live, as `free` would no longer match `alloc`.

Why per thread, and not per process:

- A host thread and sm's own thread need different memory. A
  digres backend thread takes a result from a memory context. An
  index-build worker, which is not a backend, takes it from an
  arena. A process-wide setting cannot do both.
- No call takes an allocator for an argument, so the type
  calls stay as plain as a call can be.
- The functions have no argument, so an arena-backed `alloc`
  reads its arena from a `thread_local` of its own.

### 3.2.1 The clock of the transaction

The start time of a transaction belongs to sm, not to ty and not
to digres. ty reads it for the operations that depend on it:
"now", CURRENT_DATE and the like, and the conversions that need
today's date or the offset a zone has now.

- sm1 keeps the time in the session, as a `timestamptz`
  (`int64_t`, microseconds since 2000-01-01 UTC). A host starts
  the clock with `sm_xact_clock_start` when its own transaction
  begins: sm reads the wall clock, with no sm transaction and no
  snapshot. Without that call, sm1 reads the clock when
  `sm1::begin` takes the first snapshot.
- `ty_set_xact_clock` gives ty a pointer to that value, for the
  calling thread. ty reads through the pointer at each call, so a
  new transaction needs no call to ty. `ty_xact_start` gives the
  time. It fails with `TY_ERR_INVALID` when the thread has no
  clock, or no transaction.
- A thread can have more than one sm session. sm opens one for
  its own work on the thread of its caller. `ty_xact_clock` says
  whose clock ty reads. A session clears the pointer only if it
  is its own. A session whose host never starts the clock takes
  the pointer only when ty has none, or the clock ty has holds no
  transaction.
- digres starts the clock in `StartTransaction`, so a call that
  reads the time, as the text in of 'today' does, has one before
  any call that needs an sm transaction. It keeps the time sm
  gave, so `now()` for a row reads a variable.
- `now()` is the time of BEGIN, as in PostgreSQL. PostgreSQL
  takes the time of the statement that begins the transaction,
  so `now() = statement_timestamp()` is true in a transaction of
  one statement. digres reads the clock again when the
  transaction begins, so there it is false, by some microseconds.
- `ty_set_session_zone` gives ty the session's zone, for the
  calling thread, as a setting of that thread. `ty_xact_now` gives
  the time of the transaction as the fields of that zone, kept for
  the instant and the zone. CURRENT_DATE, CURRENT_TIME and
  LOCALTIME, `time_timetz` and the offset of a zone at the start
  of the transaction (`ty_timetz_at_zone`, `ty_timetz_at_abbrev`)
  read it.

### 3.3 Who frees what

- **A result that ty returns is the caller's.** ty has no call
  to free one. The caller frees a result in the way its alloc
  function allows: one piece with its own free, or all at once,
  as a memory context does.
- **ty frees only what it allocated and did not return.** For
  example, to make X bigger, ty frees X and allocates a bigger
  X. There is no `realloc`.
- **On an error, ty frees what it allocated** and returns no
  result.

### 3.4 The varlena

A value of variable width, text, bytea, `character(n)` and
`character varying(n)`, is a varlena: `include/ty_varlena.h`. It
is PostgreSQL's form, so that digres passes its Datum to ty and
takes ty's result with no copy.

- A varlena has a header, then the bytes. A short header is one
  byte and gives the size of the whole, up to 127. A long header
  is four bytes and gives the size, up to `0x3fffffff`.
- ty reads both forms. A value that ty makes has a long header.
- **ty does not handle toast.** A varlena that is compressed or
  stored outside the row is not an input. The host makes the
  bytes plain first: digres uses `PG_GETARG_TEXT_PP`, which
  detoasts and leaves a short header as it is.
- A function that makes a value calls `ty_vl_new`, which
  allocates with the thread's alloc function. A value past
  `TY_VARLENA_MAX_LEN` is `TY_ERR_RANGE` ("requested length too
  large"), and a NULL from the alloc function is `TY_ERR_NOMEM`.
- The host frees a value as its alloc function says. A function
  that gives its input back, as `replace` does when it finds
  nothing, sets the output to the input: the host must not free
  both.

## 4. Errors

- ty has its own codes, in `include/ty_error.h`:
  `TY_ERR_INVALID`, `TY_ERR_NOMEM`, `TY_ERR_EXCEPTION`,
  `TY_ERR_RANGE`, `TY_ERR_DIVZERO`, `TY_ERR_UNDERFLOW`,
  `TY_ERR_CORRUPT`, stored bytes that are not what they say, and
  `TY_ERR_LIMIT`, more of a thing than the process may have,
  today. An underflow is a result of `exp` or a power that
  is not zero, but is zero or below the smallest normal double.
- An error may have a hint, which says what to do about it, in
  PostgreSQL's words: `ty_errhint()`, "" if none. Each new error
  clears the hint of the last.
- `exp`, `ln`, `log` and the powers are computed in `double`,
  never `long double`: some 15 digits. `ty_dec128_to_double`
  and `_from_double` convert a value, rounded once.
- A type adds its own kinds when it moves: out of range,
  division by zero, bad text. Each is appended, and no value is
  reused.
- A host maps the kind to its own code, and writes its own text
  from the operands it still holds.

## 5. Copyright

Code copied from PostgreSQL keeps its copyright notice
([`../CLAUDE.md`](../CLAUDE.md)). The files that hold it are
`src/hash.cc` and `include/ty_hash.h` (section 10),
`src/dtparse.cc` (section 19), `src/timezone.cc` (section 20),
and `src/unicode.cc`, `src/unicode_category.cc` and
`src/unicode/` (section 25). The
decimal code and the integer code are new code, written for ty,
and have none. The
integer code takes the cases and the errors of PostgreSQL's
`int.c` and `int8.c`, and none of their text.

## 6. The integers

`ty_int.h` holds the operations of `int16`, `int32` and
`int64`, as `ty_decimal.h` holds those of the decimals. The
rule is the same: an operation on two values of one width gives
that width, exact or an error, and a caller who wants a wider
result widens an operand first. The mixed widths of SQL
(`int2 + int4`) are a wrapper's job: it passes the narrow
operand to the wider function.

- **Add, subtract, multiply, negate, abs, increment and
  decrement** fail with `TY_ERR_RANGE` on overflow.
- **Divide and remainder** fail with `TY_ERR_DIVZERO` for a zero
  divisor. The quotient cuts toward zero; the remainder has the
  sign of the dividend. `MIN / -1` is `TY_ERR_RANGE`; `x % -1`
  is 0 for every `x`.
- **`gcd` and `lcm`** are never negative. `gcd(MIN, 0)` and
  `gcd(MIN, MIN)` are `TY_ERR_RANGE`, as the answer is -`MIN`.
- **A shift** is by 0 to the width less one. Another count is
  `TY_ERR_RANGE`: C leaves it undefined, and PostgreSQL gave
  what the machine gave. This is a change for `int2`: its
  shifts went through `int`, so a count of 16 to 31 gave 0 or
  the sign.
- **A narrowing** (`int32` to `int16`, and so on) fails with
  `TY_ERR_RANGE` if the value does not fit.
- **A double to `int64`** rounds to the nearest, a tie to the
  even, and fails with `TY_ERR_RANGE` for NaN or a value that
  does not fit.
- **Compare**: `ty_intN_cmp` (-1, 0, 1) and `_eq`, `_ne`, `_lt`,
  `_le`, `_gt`, `_ge`, in line. A compare of two widths widens
  the narrower: `ty_int64_lt(a16, b64)`. digres's btree compares,
  sort comparators and skip support (`inc`, `dec`) call them.
- **`ty_int_in_range`** is the test of a window frame of RANGE
  offsets, for every width, done in int64; a negative offset is
  `TY_ERR_INVALID`.
- **Text.** `ty_intN_parse` reads decimal text, or `0x`, `0o` and
  `0b` forms, with a sign, space at both ends, and a single
  underscore between digits. A value that does not fit is
  `TY_ERR_RANGE`, found as soon as the digits pass what the type
  holds, so before a fault further on, as PostgreSQL does; other
  text is `TY_ERR_INVALID`. `ty_intN_format` writes the digits,
  and `ty_uint32_format_n` and `ty_uint64_format_n` the digits of
  an unsigned value. digres's `pg_strtoint*`, `pg_itoa`,
  `pg_ltoa`, `pg_lltoa`, `pg_ultoa_n` and `pg_ulltoa_n` call
  them. `ty_uint64_to_base` writes the digits of `to_bin`,
  `to_oct` and `to_hex`, in line so a constant base folds.
- **The small functions are in line**: `add`, `sub`,
  `mul`, `div`, `mod`, `neg`, `abs`, the bit operations and the
  shifts. Only `gcd`, `lcm` and the double conversion are out of
  line, in `src/int.cc`.

The tests of the integers are in `test/test_int.cc`, by hand, and
in `test/vectors.txt`, 39,874 lines of a reference in plain
Python integers for the three widths. Those of bool are in
`test/test_bool.cc` and 97 vectors.

## 7. bool

`ty_bool.h` holds `ty_bool_parse`. It takes the words of
PostgreSQL's boolean input: `true`, `yes`, `on`, `1` and `false`,
`no`, `off`, `0`, any case, and each cut short but `on` and `1`
and `0`, which are whole. `o` fails, as both `on` and `off` begin
with it. It skips no space: a caller that allows one trims first.
`ty_bool_parse_text` is SQL's input: it skips the space at both
ends, then parses. `ty_bool_out` is `t` or `f`, and
`ty_bool_text` `true` or `false`. `ty_bool_cmp` and the
predicates put false below true; `ty_bool_and` and `ty_bool_or`
are the logic of the aggregates' state functions;
`ty_bool_from_int32` and `ty_bool_to_int32` are the casts. The
hash is in section 10.

## 8. uuid

`ty_uuid.h` holds a uuid as its 16 bytes, `ty_uuid_t`, and these
functions:

- **`ty_uuid_parse`** reads 32 hexadecimal digits, a hyphen
  allowed after each group of four, in braces if you like, in
  any case. Other text is `TY_ERR_INVALID`.
- **`ty_uuid_format`** writes 8-4-4-4-12 lowercase digits.
- **`ty_uuid_cmp`** compares the bytes, as `memcmp` does.
- **`ty_uuid_hash`** is PostgreSQL's hash of the 16 bytes, 64
  bits with a seed; the low 32 bits with seed 0 are the standard
  hash (section 10).
- **`ty_uuid_increment` and `ty_uuid_decrement`** add or take 1
  as the 128-bit number of the bytes, for the skip support of an
  index; all ones, or all zeros, is `TY_ERR_RANGE`.
- **`ty_uuid_version`** gives the version, or -1 if the variant
  is not RFC 9562's.
- **`ty_uuid_unix_us`** gives the time of a version 1 or version
  7 uuid in microseconds since the Unix epoch. For any other
  uuid it returns 1, which is not an error.
- **`ty_uuid_v4` and `ty_uuid_v7`** make a uuid of random bytes
  from the system (`getrandom`), with the version and the
  variant set. Version 7 takes the time in milliseconds and the
  nanoseconds past it, kept in 12 bits, so uuids of one
  millisecond still order. The clock, and keeping it ascending,
  are the host's.

None of them allocates: a uuid is a value of 16 bytes. The tests
are in `test/test_uuid.cc` and 915 vectors.

## 9. bytea

`ty_bytea.h` holds the operations of a byte string. A bytea is a
varlena (section 3.4): ty reads its header, so the host gives the
value as it has it. A function that makes a bytea allocates it
with the thread's alloc function and gives it in an
out-parameter. The text forms, hex and escape, are C strings: a
pointer and a length.

- **Text.** `ty_bytea_parse` reads the hex form (`\x`, pairs of
  digits, any case, a space, tab, newline or return between
  pairs) and the escaped form (a byte, `\nnn` octal up to 377,
  `\\`). It makes the bytea. Its error is `TY_ERR_INVALID`, and
  its message is PostgreSQL's text for a hex fault.
  `ty_bytea_format_hex` and `ty_bytea_format_escape` write both
  forms to the caller's buffer, after `_hex_size` and
  `_escape_size` give its size; which one a session wants is
  the host's setting (`bytea_output`).
- **Compare and hash.** `ty_bytea_cmp` compares the bytes, and a
  prefix is less. `ty_bytea_hash` is PostgreSQL's hash of the
  bytes, 64 bits with a seed (section 10).
- **Making bytes.** `ty_bytea_cat`, `ty_bytea_reverse`, and
  `ty_bytea_overlay`. `ty_bytea_substr_range` gives the place and
  count that SUBSTRING names and needs no value, so a host that
  fetches part of a stored value fetches that part, and gives
  ty the part.
- **Looking inside.** `ty_bytea_position`, `ty_bytea_bit_count`,
  `ty_bytea_get_byte`, `ty_bytea_get_bit`; and
  `ty_bytea_set_byte` and `ty_bytea_set_bit`, which make a copy
  with the change. An index outside is `TY_ERR_RANGE`, with
  PostgreSQL's message.
- **Integers.** A bytea of at most N bytes is an unsigned number
  of N bytes, which then becomes the signed type, and a longer
  one is `TY_ERR_RANGE`. `ty_intN_to_bytea` is the other way, and
  makes a bytea.

`ty_bytea_eq` and the other predicates are in line with
`ty_bytea_cmp`. `ty_bytea_encoding`, `ty_bytea_encode` and
`ty_bytea_decode` are ENCODE and DECODE for hex, base64 (a line
feed after 76 characters) and escape. `encode` makes a text and
`decode` a bytea, and a fault is `TY_ERR_INVALID` with
PostgreSQL's message.

`ty_bytea_trim_range` is `btrim`, `ltrim` and `rtrim`: it gives
the place and the length of the part left, and the host copies
it, as for the other results of bytea. A set of one byte is
compared to, a set of up to 16 looked through, a longer one put
in a table of 256.

The state of `string_agg` over bytea is text's, in section 16.
The tests are in `test/test_bytea.cc` and 5,586 vectors;
`to_bin`, `to_oct`, `to_hex` and the trims in
`test/test_trimbase.cc`, by hand and by 274 lines of
`test/trimbase_known.txt`, which `test/gen_trimbase.py` took from
a digres built before they moved.

## 10. The hash

Every type's hash in ty is PostgreSQL's, bit for bit, so a system
that moves to ty keeps its hash partitions and its hash indexes,
and no regression file changes. The algorithm is Bob Jenkins's
lookup3, as PostgreSQL's `hash_bytes` has it. It moved from
digres's `src/common/hashfn.c` to `src/hash.cc`, with
PostgreSQL's notice; digres's four functions (`hash_bytes`,
`hash_bytes_extended`, `hash_bytes_uint32` and
`hash_bytes_uint32_extended`) now call it.

- **`ty_hash.h`** has the hash of a byte string and of a 32-bit
  value, each standard (32 bits) and extended (64 bits, by a
  seed). With seed 0 the low 32 bits of the extended hash are
  the standard hash.
- **An integer** hashes as PostgreSQL's `hashint8`: the low 32
  bits, with the high 32 bits folded in (the high half itself if
  the value is not negative, its complement if it is), as a
  32-bit value. A value that fits 32 bits then hashes as an
  `int32` does, so an `int16`, an `int32` and an `int64` of one
  value hash alike, and a hash join across the widths works.
  `ty_int16_hash`, `ty_int32_hash` and `ty_int64_hash`.
- **A bool** hashes as the 32-bit 0 or 1.
- **A uuid** and **a bytea** hash as their bytes.
- **A decimal** hashes as digres's did: a key of 32 bytes, the
  16 of the value in its shortest form (no zeros at the end past
  the point; a zero has scale 0), 2 of the scale, and 14 zeros,
  in the machine's order. Equal values then hash alike at any
  scale, and a `decimal64` hashes as the `decimal128` of its
  value.

The tests are `test/test_hash.cc`, which holds values that
PostgreSQL printed for the integers, bool and uuid, from a
digres built before the move; and the vectors of a reference of
lookup3 in Python, `gen_vectors.py`, for every type. The key of
a decimal is the one thing the reference takes from ty's
description, not from PostgreSQL: PostgreSQL has no decimal of
this form.

## 11. The floats

`ty_float.h` holds `float32` and `float64` (SQL's `real` and
`double precision`), as `ty_decimal.h` holds the decimals. The
cases and the errors are PostgreSQL's, from `float.c` and
`utils/float.h`; the code is new.

- **Arithmetic** (`add`, `sub`, `mul`, `div`) fails with
  `TY_ERR_RANGE` for a result that is infinite when no operand
  was, `TY_ERR_UNDERFLOW` for a product or quotient that is zero
  when no operand was, and `TY_ERR_DIVZERO` for a zero divisor
  unless the dividend is NaN. Infinity and NaN that come in go
  through.
- **Order.** All NaNs are equal and above every number, and `0`
  equals `-0`: `cmp`, `eq`, `ne`, `lt`, `le`, `gt`, `ge`,
  `larger` and `smaller`, in line.
- **Conversions.** `float64` to `float32` overflows or underflows
  as above. A float to an integer rounds to the nearest, a tie to
  the even, and is `TY_ERR_RANGE` for NaN or a value that does
  not fit. An integer to a float is C's.
- **Rounding**: `round`, `ceil`, `floor`, `trunc` and `sign`.
- **Powers and logarithms**: `sqrt`, `cbrt`, `exp`, `ln`, `log10`
  and `pow`. `pow` decides the NaN and the infinity cases itself,
  as POSIX says, so that no platform changes them. A domain error
  (the root of a negative, the logarithm of zero or of a
  negative, 0 to a negative power, a negative to a fraction) is
  `TY_ERR_INVALID` with PostgreSQL's message. The host picks the
  SQLSTATE: digres uses the power-function code for `sqrt` and
  `pow` and the logarithm code for `ln` and `log`.
- **`width_bucket`** of a float, in either direction.
- **The hash** is PostgreSQL's: `0` and `-0` hash as the seed,
  every NaN as one NaN, and a `float32` as the `float64` of its
  value.
- **Text.** `ty_fpN_format` takes `extra_float_digits` as an
  argument, not from a session: above 0 it prints the shortest
  text with PostgreSQL's Ryu, else `%.Ng` with `N` the digits of
  the type plus the argument. `ty_fpN_parse` reads what
  `strtod` (`strtof` for `float32`) takes, and the names NaN and
  Infinity, and reports the length of a number that is out of
  range so the host can quote it. This is how ty takes a setting:
  the host passes it (the plan's question of hooks,
  `TYPEMOVE_PLAN` section 8).
- **The process's locale changes no number.** `src/fptext.h` reads
  and writes a float's text as `strtod()` and `printf()` do in
  the C locale. The rest of ty calls it, and never `strtod()`, or
  `printf()` with `%e`, `%f` or `%g`.
  `test/test_fptext.cc` compares the two.
	- It writes by `std::to_chars()`, and reads a decimal by
	  `std::from_chars()`: both are fast, and read no locale.
	- It leaves every other text to `strtod_l()` with the C
	  locale: a hexadecimal number, a name, the payload of a
	  NaN, and a number at or below the smallest normal one.
	  `std::from_chars()` drops a payload, and does not say how
	  it rounded, on which `ERANGE` depends.
- **Ryu.** `src/ryu/` is PostgreSQL's copy of the Ryu printers,
  with its notices, as sm2 has one. Its functions are renamed
  (`ty_rename.h`) so that a host with functions of the old names,
  as digres has, does not capture ty's calls. digres's own copy
  is gone: its `double_to_shortest_decimal_buf` and the others
  call ty.


- **Trigonometry and the like.** `acos`, `asin`, `atan`, `atan2`,
  `cos`, `sin`, `tan` and `cot` in radians; the same in degrees,
  `acosd` to `cotd`, exact at the angles that have exact values
  (`sind(30)` is `0.5`, `tand(45)` is `1`), by PostgreSQL's
  method, scaling by values the library computes once; `sinh`,
  `cosh`, `tanh`, `asinh`, `acosh`, `atanh`, `erf`, `erfc`,
  `gamma` and `lgamma`; and `degrees`, `radians` and `pi`. A NaN
  gives NaN. An argument outside the domain, or an infinite
  angle, is `TY_ERR_INVALID` with the message "input is out of
  range"; digres gives it the out-of-range SQLSTATE.
- **Statistical aggregates.** `ty_float_var_t` and
  `ty_float_regr_t` are the states of `avg`, the variances and
  deviations, and the regression family, kept by the
  Youngs-Cramer method. `accum` adds a value, `combine` adds
  another state, and the final functions return 1 where SQL gives
  NULL. digres keeps its array of doubles as the state, and these
  functions do the arithmetic on it.
- **In line, for speed.** The common path of `sqrt`, `cbrt`,
  `exp`, `ln`, `log10`, `pow`, `sin`, `cos`, `tan`, `asin`,
  `acos` and `atan`, and the accumulate step of the aggregates,
  are in `ty_float.h`, so a wrapper in a host costs no call.
  Anything unusual goes to an out-of-line `_slow` function, which
  decides it. Even so, a query of nothing but ten math functions
  reads 1.4% more instructions than before the move; see the
  plan.

The tests are `test/test_float.cc`, by hand; the vectors of a
Python reference (`gen_vectors.py`), which use the libm of the
machine that made them, so a subnormal result of `exp` or `pow`
is left out, as `glibc`'s `errno` for it is not a rule; and
`test/float_text.txt`, 1,230 texts that digres printed before the
move (`test/gen_float_text.py`). No libm rounds sinh, cosh, tanh,
their inverses, erf, erfc, gamma or lgamma correctly, so another
machine may give the next float: the test takes one float apart
as the same for those, and needs the same bits for the rest.

`ty_fp64_in_range`, in line, is the test of a window frame of
RANGE offsets, for float8, and for float4 widened. digres has no
such frame yet, and reaches it by a call of `in_range` only.

## 12. HyperLogLog and abbreviated keys

`ty_hll.h` estimates the number of distinct values in a set from
a 32-bit hash of each, in 2^4 to 2^16 registers of a byte. A sort
uses it to decide when to stop its abbreviated keys, and a hash
aggregate to size its spill partitions. ty's code is new. Its
estimates are those of PostgreSQL's
`src/backend/lib/hyperloglog.c`, bit for bit, so a sort ends its
abbreviated keys at the row PostgreSQL's would:

- the register is the first `width` bits of the hash, and its
  value the most leading zeros of the rest, plus one;
- the estimate sums 2^-r over the registers in their order, and
  takes the paper's corrections for a small and a large number,
  with PostgreSQL's constants and in PostgreSQL's order of
  operations.

`ty_hll_add` is in line, as a sort calls it for each row. The
registers are the alloc function's. digres's `hyperloglog.c`
keeps PostgreSQL's names and errors, and calls ty.

`ty_hll_pack` writes a state of width 11 or less in a form to
store: two bytes for each register in use, or five bits for each
register, whichever is smaller. `ty_hll_merge` adds a packed
state to a state, as if its values were added. It checks the
bytes first. A chunk's sketch (section 27) is packed so.

`ty_abbrev.h` holds the abbreviated keys of a sort, which are
built on it. A key is the first 8 bytes of a value as an unsigned
integer in the machine's order, so a sort compares two integers
and reads the values only on a tie. There are two kinds:

- **uuid**: the first 8 of its 16 bytes. The state counts the
  values and estimates their distinct keys, until there are more
  than 100,000.
- **bytes in the C collation**: text, varchar, bpchar without its
  trailing spaces, and bytea. The key is the first 8 bytes, and 0
  after a shorter value. The state estimates both the distinct
  keys and the distinct values, the value by its first 128 bytes
  and its length. A host whose keys come from `strxfrm`, as
  digres's ICU collations do, makes the key and gives it to
  `ty_abbrev_bytes_count`.

Each kind has a rule, which the sort calls each time its rows
double: `ty_abbrev_uuid_abort` and `ty_abbrev_bytes_abort`. A
rule gives what it decided (wait, go on, end the count, abort)
and the numbers it judged by, so the host logs them as
PostgreSQL does (`trace_sort`). The keys, the hashes and the
rules are PostgreSQL's, so a sort aborts at the row PostgreSQL's
does. digres keeps the `SortSupport` wiring, the comparators of
the keys, and the `strxfrm` path of the collations that are not
C.

The tests: `test/test_hll.cc` compares 45 estimates, of 5 widths
and of 0 to 1,000,000 values, with those that PostgreSQL's file,
built alone, printed for the same hashes, and checks the
correction for a large number and the widths by error. It also
checks that packed states merge to the state of both sets, and
that a damaged one is refused.
`test/test_abbrev.cc` checks that keys order as their bytes, and
each rule's decisions, with numbers PostgreSQL logged for the same
values. digres's `server.sh` checks that a sort logs the
estimates of the digres before the move (`trace_sort`), and
`dg/test/select_sort_abbrev.sql` that sorts by the keys, aborted
or not, in the C collation and in ICU's, give the same order.

## 16. text

`ty_text.h` holds the operations of text: UTF-8 strings ordered
by their bytes, the C collation. digres has one encoding, UTF8; a
collation that is not C, or not deterministic, stays in digres,
which calls ty only for the C collation. The input is valid
UTF-8: the host checks it when the text comes in. A function
never reads past its string, whatever the bytes.

A text, and each `character(n)` and `character varying(n)`, is a
varlena (section 3.4). A function that makes a text allocates it
with the thread's alloc function and gives it in an
out-parameter, with a long header; `substr`, `left`, `right`,
`split_part` and the trims copy the part they cut. A function
that may have nothing to change (`replace`, `translate`,
`character(n)`) may give its input as its result, and says so. A
position or a count is in characters.

Inside, each function reads the bytes and the length of its
inputs, and calls a function of `src/text.cc` that works on a
pointer and a length (`src/text_raw.h`). That layer is not part
of the interface. The comparisons and the hash, with `a || b`,
are in line in `ty_text.h`. The `_bytes` forms
(`ty_text_cmp_bytes`, `ty_text_eq_bytes`, `ty_text_length_bytes`,
`ty_bpchar_truelen_bytes`, `ty_text_like_bytes`) are for a host's
own strings that are not varlenas, such as a collation's sort
key; `ty_ascii_lower`, `_upper` and `_initcap` work on a C
string.

The functions are `cmp`, `eq`, `starts_with` and the hash;
`length`; `substr`, `left`, `right`, `reverse` and `overlay`;
`position`, `replace` and `split_part`; `repeat`, `lpad`, `rpad`,
the trims and `translate`; and `ascii` and `chr`. The search is
glibc's `memmem()`. PostgreSQL's, a skip table, is slow on a
pattern that repeats a byte, such as `b` and 1,000 `a`. `replace`
counts the copies first, so that the result is made in one
allocation. The limits are PostgreSQL's: a result may not pass
`MaxAllocSize`, and `lpad` and `rpad` apply the limit to four
bytes a character, as PostgreSQL does.

`character(n)`, `character varying(n)` and `name` use the same
functions: `ty_bpchar_fit` cuts to n characters or pads to n with
spaces (a character cut off that is not a space is an error,
unless the cast is explicit), the order and the hash ignore
trailing spaces, and `ty_name_from_text` and `ty_name_parse` cut
a name to 63 bytes at a character boundary (a name is not a
varlena). The typmod text, the error text and the binary forms
stay in digres.

LIKE is `ty_text_like`, for text (a character is a whole UTF-8
character) and for bytea (a byte). It keeps PostgreSQL's three
values, a match, no match here and no match at any start, so that
the error for a backslash at the end of the pattern comes only if
the match gets to it, as in PostgreSQL. `ty_text_like_escape`
makes the pattern of an `ESCAPE` clause. The pattern with `%`
nests one call for each `%`, and a nesting of 5,000 is an error,
as the stack limit is in PostgreSQL. `ILIKE` still lowers both
strings in digres, then calls ty.

`lower`, `upper` and `initcap` for the C ctype are
`ty_ascii_lower`, `ty_ascii_upper` and `ty_ascii_initcap`: only
ASCII letters change. The other ctypes (the builtin Unicode
tables, ICU) depend on the collation and stay in digres.

`ty_text_cmp` is also the order of the pattern operators, `~<~`
and the rest, which compare the bytes whatever the collation is.
`ty_quote_literal` is `quote_literal`; `ty_quote_literal_bytes`
is its form for a C string. `quote_ident` needs the keywords and
a setting, and stays in digres.

`format` is a loop the host drives, as only the host has the
arguments and their text:

1. `ty_format_begin` takes the format string.
2. `ty_format_next` adds the text up to the next conversion to
   the result, and gives the conversion: its letter (`s`, `I` or
   `L`), the argument's place, the width or the width's place,
   and the `-` flag.
3. The host takes the arguments, makes their text and quotes it
   (`quote_identifier` needs the keywords and a setting), then
   calls `ty_format_put`, which pads the text to the width in
   characters.
4. `ty_format_finish` gives the result, a text.

So the errors come in PostgreSQL's order: an error of the format
string comes when the parse reaches it, after an error of an
argument before it. ty keeps the result in one buffer of the
thread's alloc function, made larger as it fills, and copies the
text of the format a byte at a time, as its pieces are short; an
argument with no width is added in line. It checks the
limit of PostgreSQL's `StringInfo` as PostgreSQL's appends would,
and gives the host the bytes for the detail, before it allocates
anything. A width near 1 GB fails at once, where PostgreSQL first
fills 1 GB with spaces.

`string_agg`, over text and over bytea, keeps its state in ty
(`ty_string_agg_t`): the bytes of the values, each after its
delimiter. The first value's delimiter stays in the state, as in
PostgreSQL, so that the parts of a parallel aggregate join up;
`ty_string_agg_finish` cuts it off and copies the rest, and
leaves the state as it was, for a window. The combine, serialize
and deserialize functions are ty's too, with PostgreSQL's bytes
for a serialized state. The state's bytes are the alloc
function's, so digres makes the aggregate's memory context
current around each call that adds. An add of a state that has
room is in line.

The regular expressions and the functions on arrays of text stay
in digres.

The tests: the vectors, from a reference of Python strings, whose
characters are code points as UTF-8's are (61,220); the hand
tests in `test/test_text.cc`, `test/test_format.cc` and
`test/test_string_agg.cc`; and `dg/test/select_text_ops.sql`,
`select_format_ops.sql` and `select_string_agg.sql`, which print
the same as the digres before the move.



## 18. interval

`ty_interval.h` holds the arithmetic of interval: a span of
months, days and microseconds, in PostgreSQL's layout (`int64`
time, `int32` day, `int32` month). The months, the days and the
microseconds are kept apart, as a month has no fixed number of
days and a day no fixed number of hours.

The functions are the order (the span in 128 bits, with a month
of 30 days and a day of 24 hours, so that it cannot overflow),
the sign, the hash, `-`, `+` and `-` of two values, `*` and `/`
by a float (the fraction of a month goes to days, and the
fraction of a day to microseconds, as PostgreSQL does), and
`justify_hours`, `justify_days` and `justify_interval`. Minus
infinity and plus infinity are the values with the smallest and
the largest value in all three fields; the cases of an operand
that is infinite are PostgreSQL's.

The text in is `ty_interval_parse`: the tokenizer, the decoder of
the postgres and sql forms (the words `ago`, `@`, the units and
their abbreviations, signs, fractions), and the decoder of the
ISO 8601 form, with the interval style passed in. The code is
PostgreSQL's (`datetime.c`), moved with its notice into
`src/dtparse.cc`, and is checked against what the old digres
did with about 1,070 texts; the codes of the errors are
PostgreSQL's, and the host words them. The text out, `extract`,
`date_trunc` and `age` are in section 19; the text of a typmod
stays in digres. The typmod itself is
`ty_interval_adjust_typmod`: the fields to the right of the range
are zeroed, and the microseconds are rounded to the precision.
`make_interval` is `ty_interval_make`.

The tests: the vectors, from Python integers for the order and
the sum, and from a port of the steps of PostgreSQL's code in
Python floats for the product, the quotient and the justify
functions (5,887); `test/test_interval.cc`; and
`dg/test/select_interval_ops.sql` and `select_interval_in.sql`,
which print the same as the digres before the move.



## 19. date, time and timestamp

`ty_datetime.h` holds the calendar and the arithmetic of date,
time and timestamp, without a time zone and without text. A date
is an `int32` count of days since 2000-01-01, a time an `int64`
count of microseconds, and a timestamp an `int64` count of
microseconds since 2000-01-01; the smallest and the largest value
of a date and of a timestamp are the infinities.

The functions are the Julian day of a date and back (`date2j`,
`j2date`, `j2day`); `make_date` and `make_time`, with their
checks and PostgreSQL's messages; `date + n`, `date - n` and
`date - date`; `time + interval`, `time - interval` and `time -
time`; a timestamp as year, month, day, hour, minute, second and
microseconds, and back; `timestamp + interval` and `- interval`
(the months first, with the day cut to the last day of the month,
then the days, then the microseconds); and `timestamp -
timestamp`, which justifies the hours into days.

The text of these types is in `ty_datetime_text.h`, so a host
that only computes does not see it. The text out of date, time,
timestamp, timestamptz and interval is there (`ty_date_format`,
`ty_time_format`, `ty_timestamp_format` and
`ty_interval_format`), by the settings the host passes in: the
date style, the date order and the interval style, with
PostgreSQL's values. For a timestamptz the host finds the
broken-down time in its zone and the name of the zone, and passes
them. The special values, infinity, are written by the host. The
text in of timestamptz and timetz, `AT TIME ZONE` and the casts
that need a zone are ty's too, given the zone (section 20);
digres keeps the lookup of a zone by its name.

`ty_date_cmp`, `ty_time_cmp` and `ty_timestamp_cmp` order two
values as their integers, in line: the infinities of a date and a
timestamp are the least and the greatest integer, so they order
first and last. digres's compares, `larger` and `smaller` of the
three, and `timestamp_cmp_internal`, call them.

The text in of date, time and timestamp is `ty_date_parse`,
`ty_time_parse` and `ty_timestamp_parse` (`src/dtparse.cc`, with
the text in of interval). They are PostgreSQL's `DecodeDateTime`
and `DecodeTimeOnly`, moved with their notice. The date order is
an argument. The words that name a zone or read the clock are the
host's, through `ty_dtzone_t`, a table of four hooks that the
call passes: is a word a zone abbreviation, is it the name of a
zone, does a zone have one offset, and what is the time of the
transaction. A hook may be NULL, for a host without one: then no
zone word and no clock word is known. The hooks are the third
kind of setting of the plan, where the host reads it, as a zone
database is not a number that can be passed. ty does not compute
the offset of a zone: no caller of these three reads it. A bad
text gives -1 and `TY_ERR_INVALID`, with PostgreSQL's code in
`*dterr` and the zone name for the message in `*extra`; a value
out of range gives `TY_ERR_RANGE` and a code of 0. digres words
both. The typmod stays with `ty_time_adjust_typmod` and
`ty_timestamp_adjust_typmod`.

The text in of timestamptz and timetz is `ty_timestamptz_parse` and
`ty_timetz_parse`, from the same decoders. They need two more
hooks, for the offsets: `offset` gives the offset of a zone at a
local time (the session's zone if the zone is NULL; a time with no
date has `mday` 0, and means today's date in the session's zone),
and `abbrev_offset` the offset of a dynamic abbreviation. A host
that leaves them NULL gets the zone of the text, and UTC if there
is none. The three types with no zone leave them NULL, so they do
not pay for an offset nobody reads. The tests of these two: 5,748
known answers (the zones with a fixed offset), hand tests of the
hooks, and `dg/test/select_datetimetz_in.sql`, which runs on the
zones of the database.

`ty_dtzone_default` (`src/dtzone.cc`) is a ready table of these
hooks, for a host that uses ty's zones and has no abbreviations
of its own. It knows the zones of ty's database, the
abbreviations of the session's zone, and `Z`. digres does not use
it: its abbreviations are a setting. The locale hooks of section
22 need no such table, as a NULL there means English names and the
C locale's symbols. `test/test_dtzone.cc` compares it with a
host's own hooks across the changes of daylight time.

The tests: 4,383 known answers from the old digres, for the three
types in the three date orders (`gen_known.py --dtin`), with a
host of a few abbreviations and zones; hand tests of the hooks
(the clock, a dynamic abbreviation, an unknown zone, a hook that
fails, no hooks); and `dg/test/select_datetime_in.sql`, which
prints the same as the digres before the move, with the message
of each error.

`ty_timestamp_adjust_typmod` and `ty_time_adjust_typmod` round a
timestamp and a time to the precision of `timestamp(p)` and
`time(p)`.

`ty_timestamp_trunc` is `date_trunc`, `ty_timestamp_bin` is
`date_bin`, and `ty_timestamp_age` is `age` of two timestamps.
The ISO week functions are `ty_date2isoweek`, `ty_date2isoyear`,
`ty_date2isoyearday`, `ty_isoweek2j` and `ty_isoweek2date`.
`ty_datetime_unit` tells if a word is a unit, and gives its code.

`ty_timetz_t` is time with time zone. `ty_timetz_cmp` orders by
the time in UTC, then by the zone. `ty_timetz_hash` xors the hash
of the time with the hash of the zone. `ty_time_in_range` and
`ty_timetz_in_range` are the RANGE offsets of a window frame; the
timetz one compares in 128 bits, because a sum may be far from a
time of day.

`ty_timestamp_part`, `ty_date_part`, `ty_time_part`,
`ty_timetz_part` and `ty_interval_part` are `extract` and
`date_part`. A `ty_part_t`
holds the exact value, as an integer, a scaled integer, or a sum,
and the float8 that `date_part` gives. digres makes the numeric
from it. `ty_datetime_part_unit` looks up a word: the words that
extract is nearly always asked with are found without the tables.
An epoch of a timestamp at the end of the range is exact now: the
old numeric division rounded it to three digits. The infinities
and the numeric are still in digres.

`ty_interval_trunc` is `date_trunc` of an interval: the fields
are cut at the unit, as for a timestamp. A week is not a unit of
an interval.

`ty_overlaps_i64` and `ty_overlaps_timetz` are the SQL OVERLAPS
operator. A null end is a null pointer. The answer is true, false
or null, as the SQL standard says, which gives a result that is
not null for some inputs with nulls.

`ty_date_to_timestamp`, `ty_timestamp_to_date`,
`ty_timestamp_to_time`, `ty_datetime_to_timestamp` and
`ty_interval_to_time` are the conversions between date, time,
timestamp and interval; section 20 has those that need a zone.
`ty_timestamptz_from_epoch` is `to_timestamp` of a number, in
line. `ty_timestamp_bin` serves `date_bin` of timestamptz too,
whose arithmetic is the same. `ty_zone_offset_parse` reads a zone
written as a number, such as `+05:30`.

The tests: the vectors, from Python integers and a second
formulation of the Julian day (the Wikipedia formula and
Richards' inverse, not PostgreSQL's), 6,195 lines;
`test/test_datetime.cc`; and `dg/test/select_datetime_ops.sql`,
which prints the same as the digres before the move.


## 20. Time zones

`ty_timezone.h` holds the rules of the IANA time zone database,
and the data of the zones. A zone is found by its name in any case,
by a POSIX spec (`EST5EDT`, `UTC+3`), or by an offset, as
PostgreSQL's `pg_tzset` and `pg_tzset_offset` do. The pointer it
gives stays good for the life of the process, and the calls are
safe for many threads: a lookup takes a lock, so a host that asks
often keeps the pointer.

The code is PostgreSQL's, with its notices, in `src/timezone.cc`:
the IANA library of `localtime.c` (the zone file reader, the POSIX
rule parser, UTC to local time, the next DST boundary, the
meaning of an abbreviation), `pg_tzset` of `pgtz.c`, and
`DetermineTimeZoneOffset` of `datetime.c`. Three things differ
from PostgreSQL's:

1. A zone file is not read from the disk. The data is in
   `src/tzdata.cc`, as C data, and `ty_tz_find` reads a zone from
   it. [`TZDATA.md`](TZDATA.md) says how the file is made, and how
   to make it again when PostgreSQL has newer data.
2. The zones found are kept for the process, in one table, not for
   a thread. The table is never emptied, so it takes at most
   `TY_TZ_SPECS_MAX` zones that are not the database's: those of a
   POSIX spec, and those of an offset. Past that, a new one is
   `TY_ERR_LIMIT`. An offset of whole quarter hours, which people
   use, does not count: there are some 1,340, 31 MB at most.
3. No setting is read: the session's zone is the host's, who
   passes the zone, or NULL where a call has one.

The functions: `ty_tz_localtime` (a UTC instant in a zone: the
fields, the offset, the abbreviation); `ty_tz_offset_for_local` (the
offset of a local time, with the rule for a time a transition
skips and for one it repeats); `ty_tz_abbrev_offset`,
`ty_tz_abbrev_at` and `ty_tz_abbrev_is_known` (what a zone means
by an abbreviation); `ty_tz_fixed_offset`; and the data's release
and names. A host with a file of zones may give ty a pack to use
in place of its own, by `ty_tz_use_data`; ty checks it first.

The operations of timestamptz that need a zone are in ty too, each
taking the zone: `ty_timestamptz_to_local` (the fields of an instant
in a zone, the offset and the abbreviation: `timestamp2tm` with a
zone), `ty_timestamp_to_timestamptz` and `ty_timestamptz_to_timestamp`
(the casts, and the full-zone branch of `AT TIME ZONE`),
`ty_date_to_timestamptz` and `ty_timestamptz_to_date`. The infinities
pass through, an overflow is an error or, if the caller asks, an
infinity and a flag, and the messages are PostgreSQL's.

The arithmetic and the parts of a timestamptz are there as well:
`ty_timestamptz_add_interval` and `_sub_interval` (the months, then the
days, each time finding the offset of the new local time, so that a day
is a day of the clock across a change of daylight time; then the
microseconds), `ty_timestamptz_trunc`, `ty_timestamptz_part` (the units
of the local time, the zone's own, and the epoch, which is the instant)
and `ty_timestamptz_age`. Each works on the fields once, as the code of
PostgreSQL does: `ty_tm_trunc`, `ty_tm_part` and `ty_age_of_fields`
are the cores of the timestamp versions, which take the fields, so that
no call turns the fields into a timestamp and back.

The text in of timestamptz and timetz asks the host for the offset
of a zone (section 19). The host may now answer from these calls.

digres uses these zones and no other: its own copy of the IANA
library (`src/timezone/localtime.c`) is gone. A `pg_tz` of digres is
a `ty_tz_t`, and `pg_tzset`, `pg_localtime`, `pg_tz_acceptable` and
the others of `pgtime.h` are calls into ty, with the names and the
shapes of PostgreSQL's: `ty_tz_localtime_pg` gives a `pg_tm` (the
month from 0, the year from 1900) in storage of the thread, and
`ty_tz_next_abbrev` lists the abbreviations of a zone.
`DetermineTimeZoneOffset` and its relatives in `datetime.c` call
`ty_tz_offset_for_local`, `ty_tz_abbrev_offset` and
`ty_tz_abbrev_at`. A lookup by name keeps the last answer of the
thread, so the zone of a repeated name takes no lock.

The tests: `test/tz_known.txt`, 29,002 lines that Python's
`zoneinfo` gave for the same zone files, for every distinct zone
(341), at fixed instants and local times and around the
transitions of the zone, with the rule of PostgreSQL for a skipped
and a repeated time; and hand tests of the lookup, the POSIX
specs, the abbreviations, the bad packs, and a process that is
given a pack of the host.

## 21. Vectors

`ty_vec.h` holds the operations on vectors: one call on the n
values of a column at once, for a columnar executor
([`../REPORT.md`](../REPORT.md) §9). The integers' add, sub,
mul, div and mod, the floats' add, sub, mul and div, the
compares, and the flag and bool operations are built.

- **A vector is an array of n values and an array of n flags**,
  a byte a row. Bit 0, `TY_VEC_NOTVALID`, is 1 for a row that is
  not valid, such as a row a filter dropped; bit 1,
  `TY_VEC_NULL`, is 1 for a null; bit 2, `TY_VEC_ERROR`, is 1 for
  a row that failed. The other bits are 0 for now.
- **The call**: `tyvec_intN_add_vv(n, flag_a, a, flag_b, b, out,
  err)`, and the same for `_sub`, `_mul`, `_div` and `_mod`. Each
  input comes with its flags. `out` gets the results, and
  `flag_a` their flags: the two inputs' ORed, in the loop that
  computes, so a null input gives a null result, and a failed one
  a failed result. That costs 3 instructions for 16 rows, where a
  pass of its own before the call cost twice as much.
- **`flag_b` may be NULL**, for an input with no flags, such as a
  constant: NULLs are rare. Then the call reads one flag array.
- **A row not valid, null or failed is never computed.** Its
  result means nothing.
- **A failing row does not fail the call.** The operation marks
  it, and goes on: it sets the row's `TY_VEC_ERROR`, and appends
  the row and its error, a `ty_rowerr_t`, to `err`, its own
  alone: `TY_ERR_RANGE` if it overflows, `TY_ERR_DIVZERO` if it
  divides by 0. It returns 1 if it marked a row, and 0 if not.
  Errors are rare, so nothing is written to `err` while no row
  fails.
- **A caller asks for the error with `tyvec_flag_error`**: -1
  with the lowest row that is valid and failed, its error from
  `err`, and `ty_erridx()` its index: the row PostgreSQL, going
  row by row, would fail on. It reads only the rows `err` names.
- **`tyvec_err_merge` merges the inputs' errors after the call.**
  A caller that keeps a list for each input appends to the
  first's the entries of `b`'s rows that the result has failed
  and the list does not name: when both fail, the left one's
  error is raised, as PostgreSQL computes it first
  ([`EVAL_PLAN.md`](EVAL_PLAN.md) §3).
- **A scalar operand has functions of its own**: `_vs(n, flag, a,
  b, out, err)` of a vector and a scalar, and `_sv` of a scalar
  and a vector. The scalar goes by value, and is neither null nor
  failed: a caller settles those with no call. `_sv` is there for
  sub, div and mod alone. For add and mul, a caller turns the
  operands around; for a compare, it takes the mirror, `_gt_vs`
  for `_lt`.
	- The loops of the shapes are one template. Its operand is an
	  array, or a scalar in each lane of a register, so a `_vs`
	  reads one array where `_vv` reads two.
	- A product of 64 bits by a scalar needs no 128 bits. The
	  scalar gives the range of `a` whose product fits, before the
	  loop, by one or two divisions. A row then takes one
	  multiplication and one compare.
	- On Neoverse-N3, `_vs` against `_vv`: a product of int64 0.86
	  and of decimal64 0.68 of the time, compares 0.71 to 1.00,
	  floats 0.80 to 0.91, int32's mod 0.7. The sums of integers,
	  and the products of int16 and int32, take the same time.
- **They run on vector instructions** (`src/vec.cc`): GCC's
  vector types of 16 bytes, which the compiler turns into NEON on
  aarch64 and SSE on x86-64. A loop computes with wrap-around and
  gathers the failures of the rows computed, with no branch
  a row. It tests them once a block of 256 rows, and only then
  looks for the rows that failed, one at a time, and marks them.
- **An overflow's bits**: a sum's sign differs from both
  operands' signs. A difference's operands differ in sign, and
  its sign is not `a`'s. A product of 16 or 32 bits is made in
  twice the width, and its high half is not all the sign of its
  low half.
- **A division fails for a divisor of 0, and for MIN / -1**,
  found by two compares. Such a row is divided by 1, computed or
  not, as the machine may trap on it. NEON and SSE do not divide
  integers: 16 bits are divided as floats, and 32 bits as
  doubles, and the quotient is cut to zero. That is exact: one
  that is no integer is 1 / |b| or more from the next integer,
  and the rounding error is less. 64 bits are divided one row at
  a time.
- **A remainder fails for a divisor of 0.** It is the dividend
  less the quotient times the divisor. A divisor of 0 or -1 is
  taken as 1, as the machine may trap on it, and any `a % -1` is
  0.
- **The floats' are `tyvec_fp32_add_vv` and `tyvec_fp64_add_vv`**, and
  the same for `_sub`, `_mul` and `_div`, with the call of the
  integers'. Their errors are PostgreSQL's, as in §11's scalars:
  a result that is infinite when no input is, RANGE; one that is
  0 when no input is, `TY_ERR_UNDERFLOW`; and a divisor of 0.
  Their `out` may be `a`, `b` or both, and is saved as mul's.
- **The compares are `tyvec_int32_eq_vv`**, and `_ne`, `_lt`, `_le`,
  `_gt` and `_ge`, `(n, flag, a, b, out)`, for int16, int32,
  int64, fp32, fp64 and bool. `out` is a vector of bool, and
  `flag` stays as it is. The masks of 16 rows are narrowed to
  their bytes by shuffles. All NaNs are equal and above every
  number, as in §11's scalars. `out` may be `a` or `b` if the
  type is bool only.
- **Two multiplications are not plain vector types.** int32's
  takes NEON's intrinsics on aarch64, as GCC 13 makes scalar ones
  of the vector types'. On x86-64 it takes SSE4.1's `pmuldq` if
  the build's `-march` has SSE4.1, as GCC without AVX2 makes 52
  instructions of the vector types'. int64's is one row at a
  time: neither NEON nor SSE multiplies 64 bits by 64 bits.
- **x86-64's intrinsics follow the build's `-march`**, with no
  check at run time. The mask of kept rows is SSE2's
  `pmovmskb`, which every x86-64 has. The shuffle is SSSE3's
  `pshufb`, and int32's multiplication SSE4.1's. A build for
  plain x86-64 has neither, and takes the vector types: correct,
  but its shuffle is a byte at a time. GCC on Ubuntu 26.10
  builds for x86-64-v3, which has both.
- **A flag is widened to its row's lane by interleaving** the
  flags' vector with itself. GCC makes a move a row of
  `__builtin_convertvector` from bytes.
- **An operation that cannot fail may compute every row**, valid
  or not, as that is cheaper.
- **`IS NULL` is `tyvec_flag_isnull(n, flag, out)`**: `out[i]`
  is 1 if row i is null, or else 0, for every row, so `out` is a
  vector of bool. Its result is never null: it sets each
  `TY_VEC_NULL` to 0, and leaves the other bits. A caller that
  needs the input's nulls afterwards, as in
  `WHERE x IS NULL OR x > 3`, copies the flags first.
- **`IS NOT NULL` is `tyvec_flag_isnotnull`**, with the same
  parameters and the same change to `flag`.
- **`IS TRUE` and `IS FALSE` are `tyvec_bool_istrue` and
  `tyvec_bool_isfalse`**, `(n, flag, vec, out)`, of the bools of
  `vec`. A null row is neither, and `flag` changes in the same
  way.
- **`NOT` is `tyvec_bool_not(n, flag, vec, out)`**. `NOT` of a
  null is null, so `flag` stays as it is.
- **`AND` and `OR` are `tyvec_bool_and_vv` and `tyvec_bool_or_vv`**,
  `(n, flag_a, a, flag_b, b, out, err)`, with SQL's three values. A
  row with a null input is null, but `false AND null` is false,
  and `true OR null` is true. So which input is null matters, and
  each has its flags. The results' flags go over `flag_a`. A row
  not valid in `a` or in `b` is not valid in the result.
- **`AND` and `OR` carry errors**, `(n, flag_a, a, flag_b, b,
  out, err)`, and add none: they cannot fail. A row that failed
  in an input has failed, but `false AND <failed>` is false, and
  `true OR <failed>` is true. Only `a` drops `b`'s error, never
  the other way: in PostgreSQL, `false AND 1/0 = 1` is false, but
  `1/0 = 1 AND false` raises. `tyvec_err_merge` then takes only
  the entries of `b` whose rows are still failed.
- **The IS tests keep an error**: a failed row stays failed, as
  PostgreSQL raises before it tests.
- **`out` of `AND` and `OR` may be `a`, `b` or both.**
- **`out` of another bool operation may be `vec`.** `flag` may
  not overlap an input or `out`.
- **`out` of add, sub, mul, div and mod may be `a` or `b`.** When
  a block fails, its results are already over that input, and its
  rows are computed again, one at a time, to find those that
  failed. Add and sub take the input back from the result and the
  other input. The others cannot, so they save each block of that
  input first, which costs a copy of 256 rows. Add does not allow
  `a`, `b` and `out` to be one array, as it has no other input
  then. Sub does, as `a - a` never overflows, and so do the
  others.
- **`tyvec_squeeze(n, flag, vec)` drops the rows not valid.**
  The other rows' values and flags move to the front of `vec`
  and `flag`, in their order, and it returns their count. Each
  column has its own flags, so a batch squeezes each column with
  its own. No row may have failed: a caller raises a vector's
  errors with `tyvec_flag_error` first, so no error list names
  rows that would move. A debug build asserts it. Only a value's width matters: there is one for each C
  type of a column's vector, of 1, 2, 4, 8 or 16 bytes. A
  varlena type's vector is of `const char *`, and a dictionary's
  of its `uint16_t` codes.
- **Squeeze works on 16 rows at a time.** A block with no row
  dropped, which a test of two words of its flags shows, moves
  at once, or stays where it is. A block with all rows dropped
  is passed. In another, the mask of its kept rows picks a row
  of a table of byte places, made at compile time, and one
  shuffle packs each 16 bytes of values, `tbl` on NEON and
  `pshufb` on x86-64. The
  flags take two shuffles of 8 bytes. A row of 16 bytes is one
  vector: each is stored, and the place steps past it if it is
  kept. No branch depends on a row.
- **`tyvec_dict_mark` marks a dictionary's entries no row
  uses**, after a squeeze or before it: the rows that are not
  valid or null use none. Its `dict_flag` makes the dictionary a
  vector whose unused entries are not valid, so an operation on
  the dictionary computes only the entries used. For a varlena
  type, its `out_dict` has the address of each entry used, and
  of an empty varlena for each other one, so a dictionary sent
  over the wire has only the bytes of the entries used. The
  codes do not change, so the dictionary keeps its order, and
  the CG's dictionary is not written.

- **The decimals are on the values alone**: `tyvec_dec64_add_vv`,
  `_sub` and `_mul`, and `tyvec_dec128_add_vv`, `_sub` and `_mul`.
  A decimal's vector is its integers, as a column's scale is
  static. The caller puts both operands to one scale for add and
  sub, and adds the scales for mul. A result with more digits
  than the type holds, 17 or 36, is RANGE, as the scalars of §6
  and the decimal header fail. The compares of a decimal64 are
  the int64's, as the values order as the decimals do;
  `tyvec_dec128_eq_vv` and the others are for a decimal128.
- **Add and sub of a decimal64 run on vector instructions.** The
  sum of two values of 17 digits cannot wrap, so one unsigned
  compare of `r + MAX` against `2 * MAX` finds both ends. A
  product is one row at a time, in 128 bits, as the int64's is.
  Everything of 128 bits is one row at a time: neither NEON nor
  SSE has 128-bit integers.
- **`tyvec_dec64_widemul_vv` is the exact product in 128 bits**: two
  values of 17 digits have a product of at most 34. It cannot
  fail, so a plan that must not fail on a product multiplies in
  128 bits, as DuckDB does. `tyvec_dec64_to_dec128` widens.
- **The sums are `tyvec_dec64_sum` and `tyvec_dec128_sum`**:
  `*sum += ` the rows counted, `*count += ` their number, for a
  batch of a hash aggregate. A decimal64's adds 2 values to 2
  sums in 64 bits, as 64 values under 10^17 cannot overflow,
  and adds those to the 128-bit total every 128 rows. A group of
  16 rows with none not counted takes no mask. On Neoverse-V2 at
  `-O3`: 0.17 ns a row, against 0.50 for a scalar loop in 128
  bits. A decimal128's keeps a carry past 128 bits and cannot
  fail: its caller tests the 36 digits on the final sum.

- **The engine's `d64` and `d128` call these** (`EVAL_PLAN.md`
  §4): `add.d64.vv` is `tyvec_dec64_add_vv`, `widemul.d64.vv` is
  `tyvec_dec64_widemul_vv`, `mul.d128.vv` is `tyvec_dec128_mul_vv`, and
  the compares of `d64` are the int64's. A program holds a decimal's
  value alone, and its scale stays with its caller.

The tests are `test/test_vec.cc`: each row against the scalar
`ty_intN_add`, `_sub`, `_mul`, `_div` and `_mod`, at sizes around
the vector's lanes and the loop's blocks; each failing row marked
with the scalar's error, in row order, and no other; the lowest
failing row among several, one past the last whole vector, and
one in a row not valid, a null row and a failed row, which are no
error; and the results written over an input, with and without an
overflow. `AND` and `OR` are tested on every pair of true, false,
null and failed. The
flag and bool operations are tested on every value of a flag. Div
and mod are tested around multiples of the divisor, where a
float's rounding would show. The floats are tested on every pair
of a list of special values, at each lane, and on random bits.
The compares are tested on every pair of a list of values, at
each lane.

## 22. to_char and its reverse

`ty_tochar.h` writes `to_char` of a timestamp, a timestamptz
and an interval by a format: keywords (`YYYY`, `MM`, `HH24`,
`Month`, `TZ` and the others), a prefix `FM` or `TM` before one
and a suffix `TH`, `th` or `SP` after it, and text, quoted or
not. The code is new. The keywords, the output and the errors
are those of PostgreSQL's `formatting.c`, byte for byte.

1. `ty_dch_compile` reads the format once into nodes, as
   PostgreSQL's `parse_format` does: the first keyword that
   matches wins, so `HH24` is read before `HH`.
2. `ty_timestamp_to_char`, `ty_timestamptz_to_char` and
   `ty_interval_to_char` take a value's fields and write each
   node.

A timestamptz takes its zone, and ty finds the zone's
abbreviation and offset (`ty_tz_t`). `TM` takes the localized
names from the host, through a function in a
`ty_tochar_locale_t`: the host has the names of its `lc_time`
and cases them under its collation. With no host locale, `TM`
writes the C locale's English names. The result is a text of
room for 12 bytes a byte of format, as PostgreSQL allots, and
no field writes more.

digres compiles a call site's format once and keeps it in the
call's `fn_extra`, with the format's text, so a format that is
the same for each row is read once. It forgets the old format
before it compiles a new one, so a format that fails leaves no
pointer to freed memory.

The numbers' `to_char` is in the same header: `ty_num_compile`
reads a format of `9`, `0`, the point and `D`, the comma and
`G`, the signs (`S`, `MI`, `PL`, `SG`, `PR`), `L`, `B`, `FM`,
`V`, `TH`, `RN` and `EEEE`, and checks it with PostgreSQL's
errors. ty makes the digits of an int4, an int8, a float4 and a
float8, and writes them by the format, as PostgreSQL's
`NUM_processor` does. A float's digits are those of PostgreSQL's
`snprintf`, whose NaN is `NaN` where libc's is `nan`. D, G, L and
S take the host's `lconv` symbols, through a function in a
`ty_num_locale_t` that is called only for a format that uses one.
digres makes a decimal's digits, and gives them to
`ty_num_to_char_digits`.

The reverse parse of a date format is `ty_dch_parse`: the text
read field by field, as PostgreSQL's `DCH_from_char`, then the
fields made a date and time, as its `do_to_timestamp`. It serves
`to_timestamp`, `to_date` and jsonpath's `datetime()`, whose
standard mode `ty_dch_compile` and `ty_dch_parse` take as `std`.
`ty_dch_to_timestamp` and `ty_dch_to_date` finish the first two.
The host gives two functions, in a `ty_dch_parse_host_t`: the
localized names that TM matches, folded by its collation, and
the zone abbreviations of its session's table. An error comes
with PostgreSQL's code, detail and hint (`ty_dch_error_t`), or
as `DateTimeParseError`'s code, whose message the host writes
from the text. digres keeps its cache of date formats, which
now holds ty's compiled formats, as jsonpath calls the parse with
no FmgrInfo to keep one in.

`to_number` is `ty_num_from_char`: the text read by a number
format, as PostgreSQL's `NUM_processor` reads it, into the text
`numeric_in` reads, with the precision and the scale of the
result. digres makes the decimal of it, and divides by V's power
of 10. `formatting.c` now holds only digres's glue: the caches of
formats, the host's functions, and the decimal steps.

The tests: `test/tochar_known.txt`, 18,484 lines that the digres
before the move printed (`test/gen_tochar.py`), of timestamps,
timestamptz in 11 zones and intervals, each keyword with each
prefix and suffix, and mixed formats; `test/tonum_known.txt`,
7,973 lines of int4, int8, float4, float8 and numeric by 99
number formats (`test/gen_tonum.py`); `test/fromchar_known.txt`,
8,736 texts by formats through `to_timestamp` and `to_date`, of
which 1,433 are errors, each with its message, detail and hint
(`test/gen_fromchar.py`); `test/test_tochar.cc` for
the errors, the host's names and symbols, and the edges; and
`dg/test/select_tochar_ops.sql`, `select_tonum_ops.sql`,
`select_fromchar_ops.sql` and `select_tonumber_ops.sql`, with a
German locale, zone abbreviations, jsonpath's standard mode, and
PostgreSQL's own `to_number` cases.

## 23. Regular expressions

ty has no regular expression engine of its own: a host gives
one, for the whole process, through `ty_set_regex` in
`ty_regex.h`, and a caller of ty matches `~` and `~*` by
`ty_text_regex`. ty passes the bytes of the pattern and the
text, the flags and the host's collation id, and gives back
the answer, or the engine's message as `TY_ERR_INVALID`; with
no engine set, `~` is an error. The pointer is an atomic, so a
host may set it while other threads read it.

digres sets PostgreSQL's engine (`regexp.c`), so a match through
ty is digres's own, with its collations, its character classes
and its cache of compiled patterns. Its engine catches an error
and gives back its message: ty and its callers report errors by
their return codes, and digres's `ereport`, a C++ exception,
would cross them unseen, in the middle of their work. A cancel
during a match comes back as such an error. digres's own `~` calls its engine directly,
not through ty. The engine stays out of ty because it is Henry
Spencer's library, 13,335 lines, whose character classes are
the collation's: a rewrite could not match it, and a copy is
not wanted.

The tests: `test/test_regex.cc`, with an engine of its own, for
the arguments passed, the answers, an engine's error and no
engine. Nothing in digres calls `ty_text_regex` yet; when the
hook went in, a build whose `~` and `~*` went through it passed
all 231 pgregress files and printed digres's own errors.

## 24. The text of a decimal

`ty_decimal.h` holds a decimal's text, as digres's `numeric_in`
and `numeric_out` had it; the code is digres's own, moved.
`ty_dec128_parse` reads a number with a sign, spaces, a point, an
exponent and single underscores between digits, or an integer in
base 16, 8 or 2 after `0x`, `0o` or `0b`, where an underscore may
follow the prefix too. A typmod rounds it half away from zero and
checks the digits before the point. A value of
more than 36 significant digits is refused, not rounded. The
reason of a refusal is `*why`, one of `TY_DEC_IN_*`, so the host
words PostgreSQL's message and detail: syntax, NaN or infinity,
range, 36 digits, or the typmod's field. `ty_dec128_format`
writes every place of the scale and no exponent.

The binary form stays digres's, but its digits go through ty:
`ty_dec_digits_t` holds up to 154 of them, and `_drop`, `_pad`,
`_typmod` and `_pack` make the value, as the text does. A
`decimal64` is read and written as the `decimal128` of its value.
`ty_dec128_min_scale` and `ty_dec128_trim_scale` are inline. The
float casts go by the text, as PostgreSQL's do:
`ty_dec128_to_fp64` and `_to_fp32` read a decimal's text as
`strtod` and `strtof` do, and `ty_dec128_from_float` reads a float's
`"%.*g"` text, 15 digits for a float8 and 6 for a float4.

The tests: `test/test_decin.cc`, by hand, and by
`test/decin_known.txt`, 6,668 lines that `test/gen_decin.py`
took from a digres built before the move: each text under 10
typmods or none, with its error's kind, the scale functions and
the float casts both ways. In digres a bare `numeric` is a
`decimal64`, so the vectors with no typmod refuse what a
`decimal64` cannot hold.

## 25. Unicode

`ty_unicode.h` holds `normalize` (`ty_text_normalize`), the test
`IS NORMALIZED` (`ty_text_is_normalized`), `unicode_assigned`
(`ty_text_is_assigned`) and `unistr` (`ty_text_unistr`), and the
properties of a character (`ty_u_category`, `ty_u_isalpha` and
the rest). `ty_norm_chars` is the normal form of an array of code
points: digres's SASLprep calls it for a password. The regular
expressions' engine and the builtin collation provider of digres
call the properties, through wrappers in line
(`common/unicode_category.h`).

The normal forms, the properties and their tables are
PostgreSQL's, with its notices, in `src/unicode.cc`,
`src/unicode_category.cc` and `src/unicode/`. There is one copy:
digres has none. `dg/src/common/unicode/README` says how to make
the tables for a new version of Unicode. The tables of letter
case stay in digres: only its collation provider reads them.

An array of code points is the thread's alloc function's, and is
freed before the call returns, but for that of `ty_norm_chars`.
`ty_text_unistr` gives the reason of a refusal in `*why`
(`TY_UNISTR_*`), as the host's SQLSTATE depends on it.

The tests: `test/test_unicode.cc`, by hand, and by
`test/unicode_known.txt`, 3,592 lines that `test/gen_unicode.py`
took from a digres built before the move: the four forms of every
code point, by a hash of each 4,096, how many of them are
normalized and assigned, 508 texts of marks and starters, and 200
texts of escapes. A program of one use compared the properties of
every code point with the old functions.

## 26. The scale of a decimal's result

A quotient, a root, a logarithm, an exponential and a power are
not exact, so PostgreSQL's numeric gives each a scale by rules of
its own, in base 10,000: at least 16 significant digits, and not
below the arguments' scales. `src/decscale.cc` holds the rules.
`ty_dec128_div_scale`, `_sqrt_scale`, `_exp_scale`, `_ln_scale`,
`_log_scale` and `_var_scale` give the scale, and the caller
passes it to the function that computes; sm may pass another.
`ty_dec128_power` is the power whole, with its errors.
`ty_dec128_typmod` is the assignment to `numeric(p, s)`,
`ty_dec128_to_int64`, in line, the casts to the integers, and
`ty_dec128_digits` and `ty_dec128_scale_up` the parts a host
needs. The aggregates' states stay in digres.

The tests: `test/test_decscale.cc`, by hand, and by
`test/decscale_known.txt`, 5,333 lines that
`test/gen_decscale.py` took from a digres built before the move.
A variance is checked by its count of places: the sum of squares
is the host's. `test/gen_vectors.py` computes the same power,
typmod and cast to an int8 from Python integers, with the edges
of the other operations, and calls neither digres nor ty.
`test/test_rest.cc` and `test/rest_known.txt`
(`test/gen_rest.py`) do the same for `date_bin`, `in_range`,
`to_timestamp`, the pattern operators, `quote_literal` and
`extract` of a timetz.

## 27. The chunk

A chunk holds the values of one type, in order, as one immutable
run of bytes: `include/ty_chunk.h`, `src/chunk.cc`. It has its
encodings, a zstd body, a CRC32C, a zonemap, a filter, a sketch
and a pruning test. ty builds, checks and reads the bytes. The host
stores them. sm's column group is one column's chunk of one row
group ([`../sm/COLSTORE.md`](../sm/COLSTORE.md) section 5).

ty knows no column or table, and has no collation but C
(section 16). The host gives:

- the width of a value, and whether it is an integer;
- a function that makes the key of a value;
- the keys of NaN and the infinities;
- the version of the order of the keys.

**Why the key is the host's.** A key is the format of sm's
indexes, and the key of text needs its collation. ty has neither
today (`../sm/NEXT.md` section 3). Reading a chunk needs only the
width and the integer flag, so a reader links no sm and no ICU.

**The filter** is the set of the distinct keys, sorted, if they
total 4 KB or less, and else a bloom filter. The pruning test
reads the keys where they lie. An equality reads the set up to
its value's place. A list of two values or more reads the set
once into an array of views, and looks up each value with a
binary search. A bloom filter has 20 bits for each key and 6
probes. The filter is not in the chunk's bytes: the host stores
it. A chunk of an older build has a copy, which is not read.

**A pointer in place of a value.** A host can keep a large value
outside the chunk, and put a pointer in its place. ty keeps the
pointer and hands it back. It reads only the first two bytes and
the length (`TY_CHUNK_PTR_MARK`, `TY_CHUNK_EXT_TAG`,
`TY_CHUNK_EXT_LEN`). This is the one place where ty takes a
varlena that section 3.4 excludes.

**The writer accepts up to `TY_CHUNK_ITEM_MAX` rows.** This
is 10,000 in a release build and 1,024 in a debug build.
Larger inputs fail with `TY_ERR_INVALID`. The reader accepts
up to `TY_CHUNK_READ_MAX` rows (10,000) with its build's magic.
A dictionary has at most one value per row, so a code fits in
a `uint16_t`. A 16-byte vector holds eight codes. The codes
of 10,000 rows take 20,000 bytes.

**The sketch** is a HyperLogLog of 1,024 registers over the
distinct keys (section 12), packed. `ty_chunk_build` has each
key's hash for the filter, and a sketch takes the same hash. It
is not in the chunk's bytes: the host stores it, and merges the
sketches of many chunks to count their distinct values.

**The magic number** is `TYC1` from a release build and `TYCD`
from a debug build. Each build refuses the chunk of the other.

**A fixed type's values take their bytes alone** in a plain
body and in a dictionary: a read copies them to its array at
once. A null row's value is zeros. A varlena has a 4-byte length
before it. The writer takes a dictionary where its exact size is
less than plain's.

**Memory.** A chunk uses the C++ allocator, not the alloc
function of section 3.1, as a host keeps it past one call. No
exception leaves a call.

CRC32C is a copy of sm0's, in `src/crc.cc`.

The tests: `test/test_chunk.cc`, with keys that the test makes.
sm2's `test/test_cg.cc` tests the keys of the real types.
