# RFILE: Row Files and Spill

A **row file** is a temporary file of bytes, written once in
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
- The bytes from `rfilescan_peek` are good only until the next
  call on the scan.
- The registry deletes every file it made when it is freed.
  After a crash the files stay: the caller owns the directory.
- sm does not count these files against any limit. A host that
  has such a limit, as `temp_file_limit` in dg, must do it at its
  own level.

---

## 1. Row file

### 1.1 What a file holds

A file holds the bytes the caller writes and no more: no header,
no hash and no padding. The caller must know where each of its
records ends. There are two ways in use:

- **A length first.** Each record of the Sort starts with its
  length.
- **One width.** All the rows that fx puts in a file have the
  same width.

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

`rfile_open` gives a handle, and `rfile_write` adds bytes at the
end of the file.

1. The bytes go into the handle's write buffer, of
   `buffer_bytes`.
2. Bytes that do not fit flush the buffer first.
3. A write bigger than the buffer goes out as it is, after what
   the buffer holds.
4. A write of 0 bytes adds nothing.
5. A flush writes at the end of the file with `sm_vfd_writev`.
6. `rfile_close` flushes, unless the call disposes of the file.
7. A write that fails is final for the file, as rows are lost.
   Each later write, flush and close fails with the same error,
   and so does a handle opened again on the file. Only a close
   that disposes of the file succeeds.

### 1.4 Scanning

A scan reads the bytes of a file in the order they were written.
Any number of scans may run on one handle at once.

1. `rfilescan_peek(want)` gives the bytes ahead of the scan: at
   least `want` of them, if the file has so many. Fewer means the
   end of the file.
2. `rfilescan_consume(n)` steps past `n` bytes of the peek.
3. A scan has its own read buffer, which starts at `buffer_bytes`
   and grows for a bigger `want`.
4. When the scan reaches what the writer has put and not yet
   flushed, it reads that from the writer's buffer. A reader
   follows its writer without a flush.
5. `rfilescan_mark` and `rfilescan_restore` go back to a place.
   A mark inside the read buffer costs no read.
6. A file shorter than it was written is `SM_ERR_IO`.

`rfilescan_open` opens a handle and a scan together, and its
close closes both. That is how a spill's bucket is read.

### 1.5 Ownership and hooks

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
2. `spill_write` adds a record. A bucket's handle opens at its
   first record. The hash is not stored: the caller puts it in
   the record, or computes it again.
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
| `SM_ERR_INVALID` | no directory; no buffer; fewer than 1 fd; buckets out of 1 to 1024; a write after `spill_close`; no such id |
| `SM_ERR_IO` | the directory or a file cannot be made, written or read; a file shorter than it was written |
| `SM_ERR_DISKFULL` | `ENOSPC`, from the virtual fd |
| `SM_ERR_CORRUPT` | a peek of more than 2 GiB |

`rfile_close` returns -1 if its flush fails, and closes the
handle anyway.

---

## 4. What is not here

- hop's `rfilepq`, a priority queue that merges sorted files.
  The Sort merges its own runs.
- hop's record header, with a length and a hash, 16 bytes for
  each record. sm0 had it, and no one used it.
- Interrupts. rfile and spill never look for one: a call is
  short, and a host that must stop a plan does it between calls
  (fx has a `check` hook for this). The Sort checks in its own
  code.
