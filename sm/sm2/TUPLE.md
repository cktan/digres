# TUPLE — sm2, a row's bytes

The reference for the tuple format: the bytes `tup_encode`
writes and `tup_decode` and `tup_deform` read, which a heap
`rel` stores as an sm1 value.
[`TUPLE.md`](TUPLE.md#10-why-the-codec-is-an-api-of-its-own) §10
argues *why*;
[`VARLENA.md`](VARLENA.md) is a variable-width datum's bytes
inside it; this
file is the rest.

**Status: built**, in `src/tuple/tuple.cc`, with the pinned
examples of §7 in `test/test_tuple.cc`. A datum is inline, or
out of line with one of sm2's TOAST pointers in its place,
which the codec stores as it is; the heap `rel` decides which
([`../TOAST.md`](../TOAST.md#2-design) §2).

---

## 1. The layout

```
[ header | null bitmap | fixed part | var data ]
```

Each part follows the one before it with no padding, and the
whole ends exactly where the last variable datum does. Every
multi-byte integer is little-endian.

A tuple is at most **65535 bytes**, TOAST aside
(`max_tup_len` in `include/sm2.h`): the writer refuses a
longer row with `SM_ERR_ROWTOOLONG`, so a 2-byte slot (§4)
reaches any byte of any tuple.

The fixed part is a table of the row's attributes, a fixed-width
entry for each, null or not: a fixed-width datum's bytes, or a
variable-width datum's **slot**, saying where its varlena
starts. So every attribute is at the same offset in every row,
and a varlena's header, not the table, holds its length.

The parts are laid out by the row's **schema**, the table's
attributes in order: each attribute's type and typmod give its
**width** (`datum_width` in `include/sm2.h`) — the type's own
width, or *variable* for `text`, `varchar`, `bpchar` and
`bytea`.

## 2. The header

The header is 2 bytes, little-endian:

| Bits | Meaning |
| --- | --- |
| 0 to 12 | `natts`, the row's attribute count when written |
| 13, 14 | reserved |
| 15 | has nulls: the null bitmap is present |

`natts` is at most the reading schema's count, and at most 8,191
(`max_natts` in `include/sm2.h`).

Reserved bits must be 0, and a reader refuses a tuple with one
set, so that a tuple using a feature added later is never
misread by an older reader.

## 3. The null bitmap

Present only when the has-nulls bit is set: one bit for each
of the row's `natts` attributes, **set for a null**.

- size: `ALIGN8(natts) / 8` bytes
- attribute `i`'s byte: `i / 8`
- attribute `i`'s bit in that byte: `i % 8`
- bits past `natts` are ignored

A null keeps its entry in the fixed part (§4), and has no varlena
in the variable data. The bit says that it is null, not the
entry.

## 4. The fixed part

An entry for each of the row's first `natts` attributes, in
schema order, end to end:

- a **fixed-width** attribute's entry is its datum, exactly its
  width;
- a **variable-width** attribute's entry is its **slot**: the
  position of its varlena, counted from the start of the
  tuple, 2 bytes;
- a **null** attribute's entry is as wide as if it were not null,
  and all zeros. So equal rows have equal bytes.

## 5. The variable data

The non-null variable-width attributes' varlenas, in schema
order, end to end, each in its shortest form
([`VARLENA.md`](VARLENA.md)),
starting just past the fixed part. A varlena's length is in its
own header.

The slots must agree: the first slot that is not null
points just past the fixed part, each next one's where the
varlena before it ends, and the last varlena ends at the
tuple's end. With no variable datums, the fixed part ends the
tuple.

## 6. Finding an attribute

To read attribute `k` without the others:

1. Read the header, and the null bitmap if present; the fixed
   part begins after the bitmap.
2. If `k` is at or past `natts`, the row was written before
   `k` was added: it reads as the attribute's missing value,
   or null if it has none.
3. If `k`'s bit is set, it is null.
4. Otherwise its entry starts at `fixed + off[k]`, where `fixed`
   is where the fixed part starts (step 1).
5. A fixed-width `k` is the entry. A variable-width `k` is the
   varlena at the position its slot holds, as long as that
   varlena's header says.

A dropped attribute reads as null, whatever the row holds:
an old row's bytes for it are skipped, and a new row stores it
as null.

`off[k]` is the sum of the entry widths of attributes `0` to
`k - 1`: a constant of the schema, as each width is one, a fixed
width or 2 for a slot. PostgreSQL's `attcacheoff` is the same
idea, but stops at the first null or variable-width attribute;
this does not.

**The map.** The codec keeps what it needs of a schema in a
`tup_desc_t` (`include/sm2.h`), built once per schema. `rel_open`
and `idx_open` build theirs when opened, while sm3's opens borrow
one built once per table definition (`rel_open_desc`,
`idx_open_layout`). For each attribute it holds:

- `off`, above;
- `kind`, how the entry is read: a by-value datum of 1, 2, 4 or 8
  bytes, a fixed-width datum by its address, a slot, or a dropped
  attribute, which is not read;
- `run_end`, where the run that it is in ends. A run is 8 or more
  attributes next to each other, all by-value datums of 4 bytes,
  or all of 8.

**Reading the first `n` attributes** (`read_attrs`):

1. Let `m` be the smaller of `n` and `natts`. Check once that the
   tuple holds the fixed part up to `off[m]`.
2. Read a run in a loop of its own, with no look at the kind: the
   compiler makes vector instructions of it.
3. Read each other attribute at its `off`, by its kind. Check a
   varlena, each one, as its slot can point anywhere.
4. From `m` to `n - 1`, read the missing values.

A tuple with no null bitmap goes through a copy of the loop that
does not test the bits. `../../bench/micro/tupdecode.sh` measures
the decode against PostgreSQL's.

## 7. Examples

Pinned by `test/test_tuple.cc`:

| Schema | Row | Tuple, in hex |
| --- | --- | --- |
| `int4, text, int8, bool` | `7, 'hi', NULL, true` | `04 80` `04` `07 00 00 00` `12 00` `00 00 00 00 00 00 00 00` `01` `07 68 69` |
| `int4, text` | `7, ''` | `02 00` `07 00 00 00` `08 00` `03` |

The first, part by part: the header, `natts` 4 and has nulls;
the bitmap `04`, attribute 2 null; the fixed part, in schema
order — `int4` 7, the text's slot 18, 8 zeros for the null `int8`,
`bool` true; then at byte 18, the varlena `07 68 69`, "hi".

## 8. A malformed tuple

`tup_deform` of every attribute reads the whole tuple. It
refuses, with `SM_ERR_CORRUPT`, a tuple that:

- is shorter than its header, or longer than 65535 bytes;
- has a reserved bit set, or a `natts` past the schema's count;
- is cut short in its bitmap or its fixed part;
- has a slot that does not point where its varlena should start
  (§5);
- holds a varlena that is not valid
  ([`VARLENA.md`](VARLENA.md#4-reading-what-is-valid) §4);
- has bytes past its last varlena.

`tup_check` refuses the same, as `SM_ERR_INVALID`, before a tuple
is written. It also refuses a null whose entry is not zeros. A
read does not test that.

`tup_decode` reads one attribute, so it checks only what it
reads: the header and bitmap, the attribute's entry, and for a
variable attribute its slot and varlena, each within the tuple.
A flaw elsewhere in the tuple is not its to find, as a
PostgreSQL attribute fetch does not check the rest of its row;
it never reads outside the tuple.

`tup_deform` of fewer than every attribute checks only what
it reads, in the same way: the header and bitmap, and the
entry and varlena of each attribute it reads.

## 9. Codec API

`sm2.h` takes and returns a row in one form.

- **Datums and null flags**, the shape of PostgreSQL's
  `heap_form_tuple` and `heap_deform_tuple`: a by-value
  type's value sits in the `datum_t`, sm2's `Datum`, itself;
  a by-reference type's `datum_t` points to its fixed-width
  bytes or its varlena.
  - `tup_encode(desc, datums, isnull, tuple)` writes the
    layout of §2 to §6, each varlena in its shortest form.
  - `tup_decode(desc, tuple, ordinal, val, isnull)`
    decodes one attribute without decoding the others. It
    finds its entry by `off[]` (§6), and checks only what it
    reads (§8).
  - `tup_deform(desc, tuple, datums, isnull)` decodes the
    first attributes, as many as `datums` has room for, every
    one at most, in one pass into the caller's arrays; fewer
    than every one are checked as `tup_decode` checks (§8).
    It allocates nothing, using the prebuilt `tup_desc_t`.
  - `tup_read_begin(desc, tuple, r)` and `tup_read(r, n, datums,
    isnull)` read a tuple attribute by attribute
    ([`../ROWSTORE.md`](../ROWSTORE.md#68-deforming) §6.8): the header and bitmap parsed once,
    then each call decodes the attributes from where the last
    stopped up to `n`, checking only what it reads.
  - `tup_read_cols(r, cols, datums, isnull)` decodes the
    attributes of a list alone, each at its `off[]`, and leaves
    `r` where it is.
  - `tup_size(desc, datums, isnull, len, null_len)` gives the
    length `tup_encode` would make, a length past `max_tup_len`
    given, not refused, and how much of it the entries of nulls
    take.

  A by-reference `datum_t` either one hands back points into
  the tuple, or into the schema's missing value, and lives
  as long as that does. `datum_bytes(type, typmod, d, out)`
  gives the bytes a `datum_t` stands for — a fixed-width
  datum's, or a variable-width one's varlena — as the key
  encoding reads them. A `datum_t` carries no length, so a
  varlena's header is trusted, as in PostgreSQL.

`tup_check(desc, tuple)` accepts only a tuple
`tup_encode` could have written: well formed (§8), with
every attribute of the schema, none dropped that is not null,
and zeros in the entry of each null. A heap `rel` checks a
pre-encoded tuple against it before writing it
([`../ROWSTORE.md`](../ROWSTORE.md#8-the-tuple-relation) §8).

---

## 10. Why the codec is an API of its own

**Decision: the tuple codec is a separate component with its own
calls and its own tests**, not a private detail of the tuple
relation.

- **It is the part with a permanent on-disk format.** It deserves
  golden-bytes fixtures of its own, not tests that reach it
  through a relation, a session and a transaction.
- **It has several callers.** A heap `rel` stores a row with it.
  An index `rel` stores the entry's value with it, the INCLUDE
  columns among them, with no base relation in sight. The Catalog
  stores each part of a value with it
  ([`../CATALOG.md`](../CATALOG.md)).
- **It needs no database.** It calls none of sm1's storage
  functions, only sm1's error state. So a unit test exercises it
  with no database in it.

**The datums are PostgreSQL's, and the framing is sm2's.**
[`TYPE.md`](TYPE.md) fixes what each column's bytes are, and
stops there.
The tuple around them owes `HeapTupleHeader` nothing. So sm2's
TOAST is in sm2's own format: a TOASTed datum is sm2's pointer,
in PostgreSQL's external form with a tag of sm2's own
([`VARLENA.md`](VARLENA.md#2-the-forms) §2,
[`../TOAST.md`](../TOAST.md)).

## 11. Why the format is so

### 11.1 What the format must do

- **Find a column without decoding every column before it**, with
  a null bitmap and a split of fixed-width from variable-width
  data.
- **Keep an attribute count in each row, as PostgreSQL's
  `natts`**, so `ADD COLUMN` is O(1). Columns are only appended.
  A row holds the first `natts` of them, and a column past a
  row's count reads as its missing value: null, or a default kept
  once in the catalog, PostgreSQL's `attmissingval`.
- **Keep no schema version.** A change to a column's stored
  bytes, such as a new type, rewrites the table, as in
  PostgreSQL. So every row reads under the one current schema,
  which sm2 is handed.
- **Keep a dropped column's place**, marked dropped, as
  PostgreSQL's `attisdropped` does. An old row's bytes for it are
  skipped, a new row stores it as null, and the columns after it
  do not move.
- **Be cheap to turn into a PostgreSQL tuple.** The executor
  works in tuple slots, so a bespoke encoding pays a conversion
  on every row, in both directions. The threaded fork removes the
  IPC boundary, not the conversion.
- **Decide TOAST per tuple, not per datum.** Many columns, each
  under a threshold for one datum, can still pass the limit.
  [`../TOAST.md`](../TOAST.md) has the rule.

### 11.2 The layout

**Decision: the datums are serial, in schema order, split into a
fixed part and a variable part, with no padding.**

- **No alignment.** PostgreSQL pads each attribute to its
  `typalign`, because its tuples start MAXALIGNed on aligned
  pages, so padding buys aligned loads. An sm2 tuple is a RocksDB
  value, which starts wherever it lies in a block. Padding inside
  it would align offsets relative to an unaligned start, and buy
  nothing. A fixed-width datum is read with `memcpy`, which on
  the targets, x86-64 and ARMv8, is one unaligned load (checked:
  `ldr` on aarch64).
- **Schema order, not permuted.** The tuple reads in the order
  the schema declares, so there is no map, and an appended column
  follows the same rule.
- **A null keeps its place.** Nulls are rare, so their space is
  not worth saving. Every entry's position is then a constant of
  the schema, and every row reads like a C struct. PostgreSQL
  stores nothing for a null, and walks the bytes once an earlier
  column is null or variable-width.
- **Every column is found the same way.** A variable-width column
  has a fixed-width slot in the table, so its entry is found by
  the same map, and its varlena is one step further.
- **A variable-width datum is a PostgreSQL varlena**, its bytes
  as PostgreSQL's `varatt.h` lays them out, so the host can hand
  PostgreSQL a `Datum` pointing into the tuple. The header says
  what the datum is. So a TOAST pointer travels through the
  executor's slot as itself, and is fetched only when a function
  needs the value. An `UPDATE` that leaves the column alone
  writes it back without a fetch. A `Datum` is one pointer, so
  the length must be in the bytes it points at.
- **Every varlena stays in place, in its shortest form,
  unpadded.** Up to 126 bytes of data takes the 1-byte header,
  which PostgreSQL reads unaligned. A longer one takes the 4-byte
  header, which the host hands to the executor in place too,
  unaligned: its header is one 4-byte load, which on the targets
  takes any address. A TOASTed datum is copied when fetched. The
  codec takes either header on input, because PostgreSQL makes
  4-byte headers for short data after it detoasts, and it writes
  the shortest
  ([`VARLENA.md`](VARLENA.md#3-writing-the-shortest-form) §3,
  §5).
- **A slot holds where its varlena starts, and nothing else.**
  The varlena's header holds its length, so the slot does not
  repeat it. A position from the tuple's start goes straight to
  the bytes. A slot is always 2 bytes.
- **A tuple is at most 65535 bytes, TOAST aside.** It is the
  furthest a 2-byte slot reaches. The writer refuses a longer row
  with `SM_ERR_ROWTOOLONG`, which the host maps to PostgreSQL's
  `program_limit_exceeded`, as for an over-long key. Every slot
  is then 2 bytes and every entry's width a constant of the
  schema, so a column's position is computed per schema, not per
  tuple. It is eight times PostgreSQL's 8 KB page, which bounds
  its tuples.
- **TOAST does not make every row fit.** Fixed-width datums never
  move out of line. 1600 columns of 16 bytes take 25,600 bytes,
  and 1600 TOAST pointers take 38,400 with their slots, so these
  fit. A `name` is 64 bytes, so a row of over 1,000 `name`
  columns, null or not, does not, and the writer refuses it.
- **The header is one 2-byte word**: `natts`, and a bit that
  plays the part of PostgreSQL's `HEAP_HASNULL`. One load reads
  it, and the null bitmap starts at the same byte in every row.
  Reserved bits are refused, not ignored, so a tuple written with
  a later feature is never misread by an older reader. PostgreSQL
  has `natts` in 11 bits of `t_infomask2`; 13 bits leave room for
  the 4,096 columns of MySQL.
- **The null bitmap follows, when present**: a bit for each of
  the row's `natts` columns, set for a null, rounded up to whole
  bytes.

**Open:** whether sm2 ever compresses a datum inline, as
PostgreSQL does. The compressed 4-byte form already provides for
it.

## 12. Costs accepted

- **A tuple is not a PostgreSQL tuple, but its columns are
  PostgreSQL datums.** The conversion at the executor boundary is
  per tuple, not per datum: the framing is rebuilt, and the
  column bytes are copied. The threaded fork removed the IPC
  boundary, not this
  ([`../PGFORK.md`](../PGFORK.md#2-the-blocker-the-process-model)
  §2).
- **A null takes its column's width**: 8 bytes for an `int8`, 2
  for a `text`. So a row with many nulls is longer in the block
  cache, and its first columns are slower to read. On disk, the
  compression packs the zeros.
- **A dropped column takes its width in each new row**, as a new
  row stores it as null. Old rows have its place, so it cannot
  go.

## 13. Rejected

- **A count of variable length.** It saves nothing: a flag byte
  and a count of 1 byte take the 2 bytes that hold both in one
  word. And a read decodes it a byte at a time.
- **No entry for a null**, as in PostgreSQL. An entry's position
  is then `off[k]` less the widths of the nulls before `k`. To
  read one column costs a step for each such null, and a loop
  over the columns cannot read by constant offsets.
- **A version stamp in each row, in place of `natts`.** It would
  let a type change skip the rewrite. The price is sm3 keeping
  every schema a table ever had, and sm2 resolving a stamp on
  every read.
- **Packing by alignment**, 8-byte columns first, then 4, 2 and
  1. Its one gain, aligned loads, is the one it cannot deliver
  here, and it costs a permutation from schema order to the
  tuple's.
- **A mark for TOAST in a bitmap beside the null bitmap.** The
  executor would have to carry a flag with every datum. The mark
  is in the datum.
- **A tag byte with no length.** A `Datum` is one pointer, so
  such a datum could not be handed out alone.
- **Copying every tuple into an aligned buffer**, and padding
  within it. It would copy every row for loads the targets do
  unaligned anyway.
- **4-byte slots, under a header flag, in a tuple past 64 KB.**
  It let the TOAST threshold be set on its own merits. But the
  slot width, and every position after a variable-width column,
  depended on the tuple.
- **A separate table of end offsets after the fixed part.** It
  stored each length twice once the varlena had its own header.
- **No positions at all, walking the varlena headers**, as
  PostgreSQL does. It saves the 2 bytes, but a variable-width
  column costs a walk over those before it. The slot buys O(1)
  access to every column.

## 14. Tests

Run on the debug build ([`../../CLAUDE.md`](../../CLAUDE.md)).
`test/test_tuple.cc` needs no database, since the codec touches
no storage.

- **Golden bytes.** §7's tuples are pinned, so a tuple written
  today decodes tomorrow.
- **A row read after DDL.** A row written with N attributes reads
  correctly after columns are added, each missing one as null or
  its default, and after a column is dropped.
- **Round trips.** Every tuple round trips, any one column
  decodes alone, and a wide row does so across bitmap words.
- **A null keeps its place.** For each set of nulls in a row, the
  entries that are not null are where they are with none.
- **Refusals.** A tuple past 65535 bytes, a malformed tuple (§8),
  and arguments that do not fit the schema are refused.
  `tup_check` accepts what the codec writes, and nothing else.
