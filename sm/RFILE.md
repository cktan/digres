# RFILE: Row Files and Spill

A **row file** is a temporary file of records, written once in
order and read back in order. A **spill** sends the records of an
operator that does not fit its memory to a fixed number of row
files, by a hash, so that each file can be run again alone. Both
are general: the Sort's runs, a hash aggregate and a hash join
can all use them.

The code is `sm0/src/rfile.cc` and `sm0/src/spill.cc`. The APIs
are `sm0/include/sm0_rfile.h` and `sm0/include/sm0_spill.h`. The
tests are `sm0/test/test_rfile.cc` and `sm0/test/test_spill.cc`.

The design and the code are those of `rfile.c`, `rfilereg.c`,
`spill.c` and `mbloom.c` in hop, the author's project, on sm0's
virtual file descriptors ([`sm0/VFD.md`](sm0/VFD.md)) and error
state. hop's hash aggregation is the model of a user: see
[`../fx/SPILL_PLAN.md`](../fx/SPILL_PLAN.md).

**Warning.**

- A registry, its files, its scans and its spill belong to one
  thread. Their file descriptors are one virtual fd cache, which
  takes no lock. Create, use and free them on the same thread.
- A record from `rfilescan_next` is good only until the next call
  on the scan.
- The registry deletes every file it made when it is freed.
  After a crash the files stay: the caller owns the directory.
- sm does not count these files against any limit. A host that
  has such a limit, as `temp_file_limit` in dg, must do it at its
  own level.

---

## 1. Row file

### 1.1 Record format

A record in a file is a 16-byte header, the bytes, and zeros up
to a multiple of 8.

| Field | Bytes | Meaning |
| --- | --- | --- |
| magic | 2 | `0x2024`; a scan stops with `SM_ERR_CORRUPT` on any other |
| padding | 1 | the zeros after the bytes |
| unused | 1 | zero |
| len | 4 | the bytes, 1 to `RFILE_MAX_RECORD` (1 GiB) |
| hval | 8 | a hash the caller gives; a spill routes by it |

A record's place in a buffer is 8-aligned, so a caller can use
it as a struct.

### 1.2 Registry

A **registry** owns the row files of one user, in one directory.

1. `rfile_registry_open` takes the options and makes no file.
2. `rfile_new` gives the next id, from 1. The file on disk is
   made at its first flush, with a name from the prefix, the
   pid, the registry's number and the id. An empty file is never
   on disk.
3. The directory is made, with its parents, when the first file
   is. The caller names it.
4. `rfile_drop` and `rfile_registry_free` delete files. The free
   deletes all of them.

The registry holds the files as sm0 virtual fds, so more files
than `fd_share` may be open. A file whose real fd was taken
reopens at its next use.

### 1.3 Writing

`rfile_open` gives a handle. `rfile_emplace` gives the place of
a record in the handle's write buffer, and the caller copies the
bytes there. `rfile_put` does both for a `string_view`.

1. The buffer starts at `buffer_bytes` and holds whole records.
2. A record that does not fit flushes the buffer first.
3. A record bigger than the buffer makes the buffer bigger.
4. A flush writes at the end of the file with `sm_vfd_writev`.
5. `rfile_close` flushes, unless the call disposes of the file.
6. A write that fails is final for the file, as rows are lost.
   Each later write, flush and close fails with the same error,
   and so does a handle opened again on the file. Only a close
   that disposes of the file succeeds.

### 1.4 Scanning

A scan reads the records of a handle in the order they were put.
Any number of scans may run on one handle at once.

1. A scan has its own read buffer, which starts at `buffer_bytes`
   and grows for a bigger record.
2. When the scan reaches what the writer has put and not yet
   flushed, it reads that from the writer's buffer. A reader
   follows its writer without a flush.
3. `rfilescan_mark` and `rfilescan_restore` go back to a record.
   A mark inside the read buffer costs no read.
4. `rfilescan_next` returns 1 at the end. A header with a bad
   magic or length, or a record cut short, is `SM_ERR_CORRUPT`.

`rfilescan_open` opens a handle and a scan together, and its
close closes both. That is how a spill's bucket is read.

### 1.5 Raw registry

A registry made with `raw` in its options holds **raw** files:
the bytes the caller writes, with no header, no hash and no
padding. The caller frames its own records. The Sort does this:
each of its records starts with its length.

1. `rfile_write` adds bytes at the end. It copies into the write
   buffer, and a write over the buffer goes out as it is.
2. `rfilescan_peek(want)` gives the bytes ahead of the scan: at
   least `want` of them, if the file has so many. Fewer means the
   end of the file. A `want` over the read buffer grows it.
3. `rfilescan_consume(n)` steps past `n` bytes of the peek.
4. A peek is good until the next call on the scan.
5. A file shorter than it was written is `SM_ERR_IO`.

A registry is raw or it is not. A record call on a raw registry
is `SM_ERR_INVALID`, and so is a byte call on the other. A raw
file costs no bytes past the caller's own, so a user that keeps
many small records, as the Sort does, pays no header for each.

### 1.6 Ownership and hooks

A registry is a `shared_ptr`. Every open file, scan and spill
holds one, so the registry lives until the last of them is
gone, and then deletes every file left. A handle and a spill
close themselves when a `unique_ptr` lets them go: `rfile_ptr_t`,
`rfilescan_ptr_t` and `spill_ptr_t`. The close of a handle keeps
the file, and loses an error of its flush. To see the error, or
to delete the file, call `rfile_close` or `rfilescan_close` on
`release()`.

A host may hook the bytes of the files, for a limit and a log:

1. `grow(ctx, bytes)` is called before a file grows. A nonzero
   return refuses, and the write fails with `SM_ERR_DISKFULL`.
2. `gone(ctx, path, bytes)` is called when a file that was made
   is deleted, with the bytes `grow` allowed it. It must not
   fail.

dg uses them for `temp_file_limit` and `log_temp_files`.

`rfile_registry_release_fds` closes the real fds of the files
and keeps the files. A user that holds many registries gives its
fds back between uses.

---

## 2. Spill

A spill has `buckets` row files, 1 to 1024. A record goes to
bucket `hval % buckets`.

1. `spill_open` takes a registry and makes the ids. No file is
   on disk until a record goes to its bucket.
2. `spill_emplace` and `spill_put` add a record. A bucket's
   handle opens at its first record.
3. `spill_close` flushes and closes every handle, and no record
   may be added after. The files stay, to be read by
   `spill_rfile_id` and `rfilescan_open`. At the first failure
   it stops writing: it discards the later files with their
   buffers, so a host that refuses a growth is asked once. Then
   only `spill_free` is good.
4. `spill_free` deletes the files.

### 2.1 Levels

A bucket that is still too big for memory is run again, and its
records spill again. With the same hash they would go to the
same bucket. `spill_rehash(hval, seed)` mixes a seed that is
different at each level into the hash, so that records of one
bucket part at the next level. A user must stop at a depth, and
report an error, when a level cannot hold one group of records:
the hash cannot part records that are equal.

### 2.2 Bloom filter

With `bloom` in the options the spill keeps one bit for the hash
of each record, in a table of `bloom_bits` bits, 1 MiB by
default. `spill_can_ignore(hval)` is true only if no record with
that hash was put. A hash join uses it: a probe row that could
match only a spilled build row, and that has no bit, is dropped
and not spilled.

The bit is `(hval >> 13) & mask`, as in hop, so the low 13 bits
of the hash are free for the bucket.

---

## 3. Errors

| Code | When |
| --- | --- |
| `SM_ERR_INVALID` | no directory; fewer than 1 fd; a record of 0 bytes or over the maximum; buckets out of 1 to 1024; a put after `spill_close`; no such id |
| `SM_ERR_IO` | the directory or a file cannot be made, written or read; a file shorter than it was written |
| `SM_ERR_DISKFULL` | `ENOSPC`, from the virtual fd |
| `SM_ERR_CORRUPT` | a bad record header, or a last record cut short |

`rfile_close` returns -1 if its flush fails, and closes the
handle anyway.

---

## 4. What is not here

- hop's `rfilepq`, a priority queue that merges sorted files.
  The Sort merges its own runs.
- The Sort uses a raw registry for its runs, and not the
  records of rfile: see [`SORT.md`](SORT.md). A record header
  would add 16 bytes and padding to each of its records.
- Interrupts. rfile and spill never look for one: a call is
  short, and a host that must stop a plan does it between calls
  (fx has a `check` hook for this). The Sort checks in its own
  code.
