# Coding in ty

ty follows [`../sm/CODE.md`](../sm/CODE.md). This file adds what
is particular to ty. [`DESIGN.md`](DESIGN.md) says how ty is put
together, and why.

## 1. Simple vector operations

A vector operation is one call on the n values of a column
(`include/ty_vec.h`, [`DESIGN.md`](DESIGN.md#21-vectors) §21).
A *simple* one has a SIMD form: the same few instructions on
each row of a vector, such as add, a compare or `IS NULL`.

**These rules are for simple operations only.** They do not
apply to a complicated one, whose work differs from row to row,
such as a search for a string in each row (`strstr`). The rules
for those are not set.

A row is *computed* if its flag has neither `TY_VEC_NOTVALID`
nor `TY_VEC_NULL`.

### 1.1 The call

- **The name is `tyvec_<type>_<operation>`**, such as
  `tyvec_int32_add_vv` and `tyvec_bool_not`. A float's type is
  `fp32` or `fp64`, as in the scalar `ty_fp32_add`. The type is
  `flag` if the operation reads only the flags:
  `tyvec_flag_isnull`. The prefix keeps it apart from the scalar
  `ty_int32_add`.
- **An operation of two operands ends with its shape**, a letter
  for each: `_vv` of two vectors, `_vs` of a vector and a scalar,
  `_sv` of a scalar and a vector. Write a `_sv` only where the
  operands cannot change places: sub, div and mod.
- **A scalar operand goes by value**, with no flag: `(n, flag, a,
  b, out, err)`. It is neither null nor failed. The caller
  settles both, as each row then has the same answer.
- **A `_vs` or a `_sv` is never slower than its `_vv`.** Measure
  it at `-O2` and `-O3`.
- **The return is `int`**: 0, or 1 if a row failed and is marked.
  An operation that cannot fail also returns `int`, always 0, so
  that all operations have one shape.
- **Each input comes with its flags.** An operation of one input
  takes `uint8_t *flag`, with no `const`: the input's flags in,
  the results' out. Binary arithmetic takes `uint8_t *flag_a` and
  `const uint8_t *flag_b`, and writes the results' over
  `flag_a` (`flag_b` may be NULL). Binary vector comparisons
  (`tyvec_*_eq_vv`, `_lt`, etc.) take a single `uint8_t *flag`.
- **Keep the parameters few.** The order is `n`, each input after
  its flags, `out`, then `err` if the operation of two inputs can
  fail or carries errors: `(n, flag_a, a, flag_b, b, out, err)`.
  `err` is a `std::vector<ty_rowerr_t>&`, to which the operation
  appends its own failing rows and their errors.
- **A bool result is one byte a row**: 1 for true, 0 for false.
- **Say in `ty_vec.h` which arrays may be the same one.**

### 1.2 The result

- **Each computed row gets what the scalar operation gives.**
- **The result's flags are right for `out`.** An operation whose
  result is never null, such as `IS NULL`, sets each
  `TY_VEC_NULL` to 0. A caller that needs the inputs' flags
  afterwards copies them first.
- **A row not valid has an `out` that means nothing**, and it
  keeps its `TY_VEC_NOTVALID`. Do not spend instructions on it.
- **The other bits of a flag stay as they are.**
- **An operation that cannot fail computes every row**, valid or
  not, when that is cheaper. It usually is.
- **An operation that can fail marks each computed row that
  fails**, also when `out` is over an input: its `TY_VEC_ERROR`,
  and an entry in `err`, in row order. It never marks a row not
  computed, and writes nothing to `err` while no row fails.

### 1.3 The loop

- **Use explicit SIMD whenever possible**: GCC's vector types of
  16 bytes (`__attribute__((vector_size(16)))`), which become
  NEON on aarch64 and SSE on x86-64. Do not leave it to the
  compiler to vectorize a plain loop: GCC may do so at `-O3` and
  not at `-O2`.
- **Look at the code GCC makes** (`objdump -d`): it can make
  scalar code of a vector type's operation, such as a
  `__builtin_convertvector` from bytes, or a multiplication of
  64-bit lanes. Use a shuffle or the machine's intrinsics there,
  with the vector types as the fallback.
- **Load and store with `memcpy`**: an array may not be aligned
  to 16 bytes.
- **No branch a row.** Gather the errors of a block of rows, test
  them once a block, and only then look for the row.
- **The rows past the last whole vector go one at a time**, by
  the same rule.

### 1.4 The tests

In `test/test_vec.cc`:

- Compare each computed row with the scalar operation.
- Use sizes around the lanes of a vector and the block.
- Cover a row not valid and a null row, and each error at the
  first and the last row of a block and past the last whole
  vector.
- Test the results written over an input, with an error and
  without, if the operation allows it.
