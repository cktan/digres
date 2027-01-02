# Storage Manager — the `sm1::` C++ API

This is the interface contract for the MVCC storage manager
described in [`SM1_DESIGN.md`](SM1_DESIGN.md). It is the
specification of
`include/sm1.h`.

The interface is C++, in `namespace sm1`, as every level's is;
only the top level wraps the stack in a C API
([`DESIGN.md`](../DESIGN.md#5-cross-level-decisions) §5
at the top level). Callers qualify every name — `sm1::begin`,
`sm1::read` — and never write `using namespace sm1`, since
`sm1::abort` and `sm1::read` would then shadow the C library's
`abort` and POSIX `read`. No RocksDB type appears in the
interface, and the handles are opaque.

---

## Conventions

### Return values

- A call returns an `int`: **0 on success** and **-1 on
  error**, except where a positive return is documented for
  that specific call, which is never an error. `sm1::read`,
  `sm1::read_latest`, `sm1::chain_read`,
  `sm1::chain_read_latest` and `sm1::scannxt` return 1 to mean
  "no row"; `sm1::lastseq` 1 to mean "no value handed out
  yet"; `sm1::trylock_row`, `sm1::trylock_oid` and
  `sm1::chain_trylock_row` 1 to mean "it
  would have waited".
- A call that yields a handle — `sm1::attach`, `sm1::opendb`,
  `sm1::scan` — returns 0 or -1 like any other, and hands the
  handle back through its last parameter, set only on success.
- On any error return, the error code and message are
  available from `sm1::errnum()` / `sm1::errmsg()`.
- Results come back through out-parameters in one shape
  ([`DESIGN.md`](../DESIGN.md#5-cross-level-decisions) §5 at the
  top level): a required output is a
  reference, an optional one a pointer that may be `nullptr`,
  a list a `std::vector&`, and bytes in engine memory a
  `std::string_view&`.

### Errors

```cpp
/* include/sm_error.h, at the root */
typedef enum sm_errnum_t {
    SM_OK                = 0,

    /* caller/programming errors */
    SM_ERR_INVALID       = 1,   /* bad argument */
    SM_ERR_NOTRANS       = 2,   /* op requires an active transaction */
    SM_ERR_INTRANS       = 3,   /* op forbidden inside a transaction */
    SM_ERR_PREPARED      = 4,   /* op forbidden on a prepared transaction */
    SM_ERR_NOSAVEPOINT   = 5,   /* no savepoint at the given depth */

    /* data errors */
    SM_ERR_NOTFOUND      = 6,   /* store or key does not exist */
    SM_ERR_DUPKEY        = 7,   /* insert onto a live key */
    SM_ERR_EXISTS        = 8,   /* home dir, database, sequence, gid exists */
    SM_ERR_INUSE         = 9,   /* database or sessions still open */

    /* concurrency errors — RETRYABLE */
    SM_ERR_CONFLICT      = 10,  /* write-write conflict */
    SM_ERR_SERIALIZATION = 11,  /* SSI validation failure */
    SM_ERR_DEADLOCK      = 12,  /* chosen as deadlock victim */

    /* environment errors */
    SM_ERR_CORRUPT       = 13,
    SM_ERR_IO            = 14,
    SM_ERR_NOMEM         = 15,
    SM_ERR_DISKFULL      = 16,
    SM_ERR_PERMISSION    = 17,
    SM_ERR_VERSION       = 18,  /* home dir format not supported */

    /* NOT retryable, and not an abort */
    SM_ERR_UPDATED       = 19,  /* newer commit; sm1::read_latest, then retry */

    /* sm2's: types and tuples (../LSMINDEX.md §2.4, ../sm2/TUPLE.md §10, ../ROWSTORE.md §8) */
    SM_ERR_KEYTOOLONG    = 20,  /* a key that may not be cut is too long */
    SM_ERR_ROWTOOLONG    = 22,  /* a tuple past sm2::max_tup_len */

    /* the C wrapper's: an exception reached its catch-all */
    SM_ERR_EXCEPTION     = 21,

    /* sm1's: NOT retryable, and not an abort */
    SM_ERR_BLOCKED       = 23,  /* would wait for a lock; repeat the call */

    /* sm3's: constraints */
    SM_ERR_NOTNULL       = 24,  /* a NULL in a NOT NULL column */

    /* sm1's: NOT retryable; the transaction is to be aborted */
    SM_ERR_UNDOLIMIT     = 25,  /* the savepoint can no longer be rolled back to */

    /* sm1's: NOT an abort; the caller skips the row */
    SM_ERR_SELFMODIFIED  = 26,  /* the statement already changed this row */

    /* sm1's: NOT an abort; nothing was written */
    SM_ERR_READONLY      = 27,  /* the transaction was declared read-only */

    /* sm1's: NOT an abort; a wait an interrupt ended (sm_sys.h) */
    SM_ERR_INTERRUPTED   = 28,  /* the wait was interrupted */

    /* sm0's: no file descriptor to be had (sm_vfd.h) */
    SM_ERR_NOFDS         = 29,  /* out of file descriptors */

    /* sm1's: a rollback to a savepoint failed; only abort is left */
    SM_ERR_DOOMED        = 30,  /* the transaction can only be aborted */

    /* sm1's: NOT an abort; a rollback closed the cursor */
    SM_ERR_SCANCLOSED    = 31,  /* a rollback closed the cursor */

    /* sm1's: NOT an abort; the newest version is a move's tombstone */
    SM_ERR_MOVED         = 32,  /* the row moved to another key */

    /* sm1's: NOT an abort; a move of sm's own took the row */
    SM_ERR_SEALED        = 33,  /* a move of sm's own took the row */

    /* sm3's: NOT an abort; a call sm does not support */
    SM_ERR_UNSUPPORTED   = 34,  /* the call is not supported */

    /* sm3's: NOT an abort; a column store table's value too long */
    SM_ERR_VALUETOOLONG  = 35,  /* a value past its column's limit */

    /* The highest code, for code that walks them all. */
    SM_ERR_LAST          = SM_ERR_VALUETOOLONG
} sm_errnum_t;

/* sm1.h */
namespace sm1 {
using errnum_t = ::sm_errnum_t;
using enum ::sm_errnum_t;
}
```

The codes are one namespace for the whole stack: every
level's are defined in the root's `include/sm_error.h`, a C
header the C wrapper shares, and `sm1.h` brings them into
`namespace sm1`, so a caller outside it writes
`sm1::SM_ERR_UPDATED`. Values are explicit and
stable. New codes are appended, grouped by the level that
produces them; existing values never change.

The error state and the calls below are level 0's
(`../sm0/include/sm0.h`); `sm1.h` brings each into
`namespace sm1`, so they are called as `sm1::` names like the
rest of this API.

```cpp
errnum_t    errnum();
const char* errmsg();
const char* errname();
int         seterr(errnum_t code, std::string_view msg);
void        reseterr();
const dupkey_t& errdup();
void        setdup(const dupkey_t& d);
int32_t     errattnum();
void        setattnum(int32_t attnum);
```

`sm1::errnum()` and `sm1::errmsg()` report the last error
raised **on the calling thread**. They are only meaningful
immediately after a call that returned an error indication;
a successful call leaves them untouched, so do not use them
to test for success. `sm1::errmsg()` returns a NUL-terminated
string owned by the library, valid until the next failing
call on this thread. It is never NULL.

`sm1::errname()` names the current code without its `SM_`
prefix — `"ERR_UPDATED"` for `SM_ERR_UPDATED`, `"OK"` for
`SM_OK` — as a static string, never NULL.
`sm1::seterr(code, msg)` records an error for any level of the
stack, copying `msg` into the thread's buffer (cut short if it
does not fit), and returns -1, so a failing path is
`return sm1::seterr(...);`. `sm1::reseterr()` restores `SM_OK`
and "no error", the one way to start a sequence of calls from
a known state.

`sm1::errdup()` says where an `SM_ERR_DUPKEY` met its key, as
far as the level that raised it knows, in a `dupkey_t`:

```cpp
struct dupkey_t {
    uint64_t    index = 0;   /* the unique index's oid; 0 if not known */
    std::string row;         /* a row key; empty if not known */
};
```

`row` is the key of a row that holds the duplicate key in its
table, past the relid
([`../ROWSTORE.md`](../ROWSTORE.md#27-duplicates-and-lock-status)
§2.7): a host reads the
row by it to say the key. `sm1::setdup(d)` records it
with the error just set, and a level above may call it again
to add what it knows; setting the next error, or
`reseterr()`, clears it. In C it is `sm_errdup()`.

`sm1::errattnum()` is the column, from 0, that an
`SM_ERR_NOTNULL` found a NULL in, or -1 if the level that raised
it did not say. That level records it with `sm1::setattnum()`,
and it is cleared as `errdup()` is. In C it is `sm_errattnum()`.

#### Retryable errors

`SM_ERR_CONFLICT`, `SM_ERR_SERIALIZATION`, and
`SM_ERR_DEADLOCK` mean the transaction cannot proceed but
the same work may succeed if attempted again. On any of
them the transaction is **already aborted by the engine**:
the caller must not call `sm1::abort`, and must not issue
further data operations. The correct response is to
`sm1::begin` a fresh transaction and redo the work.

```cpp
int retryable();   /* 1 if sm1::errnum() is retryable, else 0 */
```

`sm1::retryable` tests the last error on the calling thread,
so like `sm1::errnum` it is only meaningful immediately after
a call that returned an error indication. Callers should use
it rather than comparing against the three codes: a
retryable code added later is appended to the enum like any
other, so the retryable codes are not guaranteed to stay
contiguous.

Under `sm1::xctlevel_t::serializable` these are a normal
outcome, not an exceptional one. A caller that cannot retry
should not use that level.

All other errors leave the transaction active and
unchanged, and the caller decides whether to continue or
abort. There are two exceptions. `sm1::commit`: once it is
called on an active transaction, the transaction is no
longer active, unless a bulk load is open or it fails with
`SM_ERR_DOOMED`. `sm1::prepare`: on
`SM_ERR_IO` the transaction is no longer active (see there).

#### Running out of memory

`sm1::attach` installs a new-handler, unless the process
already has one, that makes running out of memory fatal,
whatever thread and whatever code allocates: a failing
allocation reports `*** FATAL ***` on stderr and to the log
hook, then aborts, so no sm1 call ever throws
`std::bad_alloc`. A `std::bad_alloc` thrown from inside RocksDB
leaves it unreliable, and only a fresh open's WAL replay
recovers safely. A handler the host installed first is kept,
but one that throws is unsupported: sm1 does not recover from
a `std::bad_alloc` inside it
([`DESIGN.md`](../DESIGN.md#5-cross-level-decisions) §5 at the
top
level).

### Memory and lifetimes

Byte strings passed *in* (`key`, `data`, `homedir`,
`dbname`, `gid`, a sequence `name`) are `std::string_view`s,
read during the call and never retained. The caller may free
or reuse what they view immediately afterwards.

Byte strings handed *out* by `sm1::read`, `sm1::read_latest`,
`sm1::scannxt`, and the old row of `sm1::update` and
`sm1::erase` are `std::string_view`s into engine-owned memory.
They are not NUL-terminated. Each is always assigned: the
value, or empty for "no row", at the end of a range, and on
failure. Their validity windows differ and are narrow:

| Producer | View stays valid until |
| --- | --- |
| `sm1::read`, `sm1::read_latest`, the old row | the next call on that **session** |
| `sm1::read`, `sm1::read_latest`, the old row, into a raw pin | the pin is **emptied** (below) |
| `sm1::scannxt` | the next call on that **scan cursor** |

A caller that needs a value beyond that window must copy it.
Note in particular that an `sm1::read` result is invalidated
by a subsequent `sm1::read`, `sm1::insert`, `sm1::commit`, or
any other call on the same session — including one made on
behalf of an unrelated part of the program.

### Lists

A call that lists several things — `sm1::lsdb`,
`sm1::lsstore`, `sm1::list_prepared` — fills a `std::vector&`
the caller owns. On success the vector is replaced, and may
be empty; on failure it is untouched. A list holds no engine
state — no lock, no snapshot, no session reference. A
`sm1::scan_t` left open is a different matter; see
`sm1::scanend`.

### Threading

- An `sm1::env_t` may be used from any number of threads
  concurrently.
- An `sm1::session_t` and its `sm1::scan_t` cursors may be
  used by **one thread at a time**. Concurrent use of a single
  session from two threads is a caller error, not a
  supported mode, and is not diagnosed.
- Distinct sessions may be used concurrently from distinct
  threads without external synchronization.
- A `homedir` may be used by **at most one process**, and
  by at most one environment in it. The library does not
  enforce this: serializing processes is the caller's job,
  and violating it is a caller error. A second `sm1::attach`
  usually fails inside RocksDB, which locks each database it
  opens, but nothing guarantees it, and `sm1::attach`,
  `sm1::mkdb`, and `sm1::rmdb` assume they are alone in the
  home directory.
- All sessions opened on the same database share one
  underlying database instance.

### Keys, values and names

Keys and values are arbitrary byte strings, passed as
`std::string_view`, and may contain embedded NUL bytes. Keys
are ordered **bytewise** (`memcmp` order), and that ordering
is what `sm1::scan` exposes. A zero-length key is legal —
including a default `std::string_view`, whose `data()` is
null. A zero-length value is legal and is distinct from a
deleted key.

An individual key or value must not exceed
`sm1::max_keylen` / `sm1::max_datalen`; exceeding either fails
with `SM_ERR_INVALID`. A name — a database, sequence or gid —
must be 1 to its bound in bytes and must not hold a NUL byte,
since the engine keeps names as C strings; otherwise the call
fails with `SM_ERR_INVALID`.

`sm1::scan` alone keeps its bounds as a pointer and a
length, because a NULL bound means "no bound" and the empty
key is a valid bound: a `std::string_view` cannot say both.

### Types

```cpp
struct env_t;       /* opaque */
struct session_t;   /* opaque */
struct scan_t;      /* opaque */
struct loader_t;    /* opaque: a bulk load (sm1::load_open) */
struct rawpin_t;    /* opaque: a raw pin (sm1::rawpin_new) */
```

### Isolation levels

```cpp
enum class xctlevel_t {
    read_committed  = 0,
    repeatable_read = 1,
    serializable    = 2
};
```

READ UNCOMMITTED is deliberately absent: under MVCC there
is no state in which a caller could observe an uncommitted
version, so the level has no meaning here.

### Options

```cpp
/* include/sm_options.h, at the root */
typedef struct sm_options_t {
    int         durability_sync;       /* default 1 */
    int         deadlock_ms;           /* default 50 */
    int         ssi_max_entries;       /* default 1 << 20 */
    long long   ts_lease;              /* default 1000000 */
    const char* rocksdb_options;       /* default NULL: RocksDB's */
    int         commit_cache_entries;  /* default 65536 */
    long long   savepoint_undo_bytes;  /* default 64 MB */
    long long   idle_close_ms;         /* default 60000 */
    long long   load_small_bytes;      /* default 4 MB */
    long long   load_sort_bytes;       /* default 256 MB */
    long long   load_file_bytes;       /* default 256 MB */
} sm_options_t;

/* sm1.h */
struct options_t : ::sm_options_t {
    options_t() { sm_options_init(this); }
};
```

The fields and their defaults are the root's
`include/sm_options.h`, shared with the C wrapper, whose
`sm_options_init()` fills them; `sm1::options_t` adds only the
constructor that calls it.

A default-constructed `sm1::options_t` holds every default,
so a caller sets only the fields it cares about, and fields
added later keep theirs. Passing `nullptr` wherever a
`const sm1::options_t*` is accepted — the default — also means
"all defaults".

`durability_sync = 0` trades a bounded window of
committed-transaction loss on power failure for throughput.
The database remains crash-*consistent*; it is no longer
crash-*durable*. It does not weaken isolation.

`ssi_max_entries` is about how many reads, of a row or a range,
the database keeps of its SERIALIZABLE transactions. Past it,
they are tracked coarsely ([`XCTMGR.md`](../XCTMGR.md) §7.8). No
anomaly is missed, but more transactions fail with
`SM_ERR_SERIALIZATION`. It must be at least 1.

`commit_cache_entries` is the number of slots, rounded up to
even, in the in-memory cache from transaction id to commit
timestamp that spares readers a status-table lookup
(../DBMGR.md §6.6, ../XCTMGR.md). A slot is 16 bytes. It
must be at least 1; a smaller cache costs lookups, never
correctness.

`savepoint_undo_bytes` caps what one transaction keeps in
memory to roll back to its savepoints (../XCTMGR.md §6).
Past it the transaction keeps writing, a warning is logged,
and the savepoints then set can no longer be rolled back to.
It must be at least 1.

The three `load_` options are a bulk load's
([`../BULKLOAD.md`](../BULKLOAD.md)
§5), each at least 1. `load_small_bytes` is the size below
which a load is written as one batch and not as files;
`load_sort_bytes` is the memory a load sorts in before it
writes a run to disk; `load_file_bytes` is the size at which a
sorted file is closed and the next begun.

### Logging

```cpp
enum class loglevel_t {
    error = 0,   /* something failed and nobody was told */
    warn  = 1,   /* something needs an operator's attention */
    info  = 2    /* a notable event, such as recovery */
};

using log_fn = void (*)(void* arg, loglevel_t level,
                        const char* msg) noexcept;

void set_log(log_fn fn, void* arg);   /* nullptr removes it */
```

The hook is `noexcept`. It is called from sm's own threads and
with a library lock held, where an error has nowhere to go: a
hook not declared `noexcept` does not compile as one, and one
that throws ends the process.

The hook, like the error state, is level 0's, brought into
`namespace sm1` by `sm1.h`.

sm never writes a log of its own. `sm1::set_log` installs a
process-wide hook, in the manner of SQLite's
`SQLITE_CONFIG_LOG`, so the host can route sm's messages
into its own logging. With no hook installed, nothing is
formatted or reported.

The hook hears only what no caller would otherwise learn.
Errors a call returns are not logged: its caller already
has them.

| Level | Event |
| --- | --- |
| `error` | a background GC step failed: a tombstone purge, a flush, a column family drop, or a `CF:txn` sweep |
| `error` | a status record write or its WAL sync failed, and the process is aborting (`*** FATAL ***`) |
| `error` | the process ran out of memory and is aborting (`*** FATAL ***`) |
| `warn` | the compaction filter kept versions unstamped because it could not judge them; once per compaction |
| `warn` | a `CF:txn` sweep was abandoned rather than delete records still needed |
| `warn` | one snapshot has held back garbage collection for over 60 seconds; once per snapshot |
| `info` | `sm1::attach` destroyed an unnamed database directory |
| `info` | `sm1::attach` is about to recover a database, naming it and its directory |
| `info` | recovery restored a prepared transaction in doubt, or dropped an orphaned column family |
| `info` | a `CF:txn` sweep deleted status records |

The hook may be called from any thread, including sm's own
GC thread, but never twice at once. `msg` is valid only for
the duration of the call. The hook must not call back into
sm, because it runs with a library lock held.

RocksDB still writes its own `LOG` files in each database
directory; `rocksdb_options` controls those for a database.

---

## Isolation and visibility semantics

Three behaviours here are caller-visible and are not what a
reader coming from another engine will assume. They are
part of the contract.

**1. A statement's snapshot depends on the level.** Under
`sm1::xctlevel_t::read_committed`, every `sm1::read` takes a
fresh snapshot, and every `sm1::scan` takes one snapshot that the
cursor then holds for its whole life — so a single scan is
internally consistent even though two scans in the same
transaction may disagree. Under
`sm1::xctlevel_t::repeatable_read` and
`sm1::xctlevel_t::serializable`, one snapshot is taken at
`sm1::begin` and held to the end.

A read-committed caller whose statement spans several calls
brackets it with `sm1::stmt_begin`, which makes those calls
share one snapshot.

**2. Writes can fail if the row changed after the
transaction's snapshot.** If another transaction committed a
change to the same key after this transaction's snapshot, the
write is rejected. At `sm1::xctlevel_t::repeatable_read` and
`sm1::xctlevel_t::serializable` it fails with `SM_ERR_CONFLICT`,
the transaction is aborted, and the caller retries. At
`sm1::xctlevel_t::read_committed` an update or delete fails with
`SM_ERR_UPDATED`, which does not abort: the transaction stays
active, holding the key's row lock, which the refused write
takes
([`../LOCKMGR.md`](../LOCKMGR.md#19-read-committed-write-re-read-write)
§1.9). The caller calls
`sm1::read_latest`, re-evaluates the row, and writes again, as
PostgreSQL's executor does at its default level. The engine
never applies the write to the newer row on its own: a write
that skips the re-read is refused again. An insert at
READ COMMITTED needs none of this; it is judged against the
newest committed version.

**3. A scan does not observe writes made by its own
transaction after the cursor was opened.** The cursor's
view is fixed at `sm1::scan` time. This is deliberate — it is
Halloween protection, and it is what makes "scan a range and
update every row in it" safe. Writes made *before* the
cursor was opened are visible to it.

`sm1::xctlevel_t::repeatable_read` is snapshot isolation: no
dirty reads, no lost updates, no non-repeatable reads, no
phantoms — but write skew is possible. Callers that cannot
tolerate write skew must use `sm1::xctlevel_t::serializable`.

DDL is transactional. `sm1::mkstore`, `sm1::rmstore`,
`sm1::mkseq`, and `sm1::rmseq` take effect at commit and roll
back with the transaction. The values `sm1::nextseq` hands out do
not.

---

## Environment API

An environment is a process's handle on a home directory,
`homedir`, under which its databases live. Every database
and session call goes through one.

A home directory is laid out like a PostgreSQL data
directory: `global`, which holds the root db, and `base`,
which holds one directory per database. `sm1::init` builds
that structure once; `sm1::attach` and `sm1::detach` bracket
each process's use of it. The split is PostgreSQL's, between
`initdb` and starting a server.

### int sm1::init(std::string_view homedir)

Make `homedir` an sm home directory. It must already
exist. Creates `global` and `base`, creates the root db in
`global`, and records the format version in it.

Call it once in a home directory's life, not once per
process. It locks `global` while it works: of two processes
racing on a fresh directory, the second fails with
`SM_ERR_EXISTS`. It finishes an init that a crash cut short.

It makes no new root db over databases. If `base` holds any and
the root db that names them is lost, it fails with
`SM_ERR_CORRUPT`, and leaves them as they are.

Errors: `SM_ERR_EXISTS` (already an sm home directory),
`SM_ERR_CORRUPT` (databases with no root db),
`SM_ERR_NOTFOUND` (no such directory), `SM_ERR_PERMISSION`,
`SM_ERR_IO`, `SM_ERR_DISKFULL`, `SM_ERR_INVALID`.

### int sm1::attach(std::string_view homedir, sm1::env_t*& out, const sm1::env_options_t* opt = nullptr)

Create an environment on a home directory `sm1::init` has
already prepared. Every database is recovered, then closed
again: none stays open.

`opt`'s `block_cache_bytes`, 128 MB by default, sets the
environment's cache budget: 3/4 goes to RocksDB's
`HyperClockCache` block cache (shared across all databases,
column families, and the root and temporary instances) and 1/4
to the B-tree buffer pool. `opt`'s `max_sessions` (default 0)
hints the session count for the buffer pool frame floor (at
least 64 frames). A `block_cache_bytes` less than 1 fails with
`SM_ERR_INVALID`.

The caller must ensure that no other environment, in this
process or another, has `homedir` attached; the library
takes no lock of its own (see "Threading").

`sm1::attach` opens the root db, checks the recorded format
version, and destroys any directory under `base` the root
db does not name — what a crash during `sm1::mkdb` or
`sm1::rmdb` leaves behind. It then opens each database the
root db names, with the default options, which recovers it
([`../DBMGR.md`](../DBMGR.md#91-startup) §9.1): RocksDB replays
its WAL, prepared
transactions are restored and orphaned column families
dropped. It closes each again, so a prepared transaction
stays in doubt until the next `sm1::opendb` restores it. A
database that cannot be recovered fails the attach, with its
error. It creates nothing: a `homedir`
that was never initialized is an error, not a new home
directory, so a mistyped path fails instead of quietly
becoming an empty one.

A process may attach to different home directories, but
only once to a given `homedir`.

Unless the process already has one, `sm1::attach` installs a
new-handler (`std::set_new_handler`) that makes running out
of memory fatal, anywhere in the process: it reports
`*** FATAL ***` on stderr and to the log hook, then aborts. A
`std::bad_alloc` thrown from inside RocksDB leaves it
unreliable, and only a fresh open's WAL replay recovers safely
([`DESIGN.md`](../DESIGN.md#5-cross-level-decisions) §5 at the
top level). A process that installs its
own handler first keeps it; one that throws is unsupported.

Returns 0 with the environment in `out`, or -1 on error:
`SM_ERR_NOTFOUND` (no such directory, or not an sm home
directory), `SM_ERR_VERSION` (written by an incompatible
version), `SM_ERR_CORRUPT`, `SM_ERR_PERMISSION`,
`SM_ERR_NOMEM`, `SM_ERR_INVALID`.

### int sm1::detach(sm1::env_t* env, int force)

Release an environment. The home directory is left intact;
this is the counterpart of `sm1::attach`, not of `sm1::init`.

With `force` **0**, fails with `SM_ERR_INUSE` if any
session opened through `env` is still open; `env` then
stays valid, and the caller closes the sessions and calls
`sm1::detach` again.

With `force` **non-zero**, those sessions are closed first,
each exactly as `sm1::closedb` would close it: cursors are
closed and an active transaction is aborted, but a
**prepared** transaction is left in doubt for its
coordinator, to be found again by `sm1::list_prepared` after
the next `sm1::opendb`. Their `sm1::session_t` handles are
invalid once `sm1::detach` returns, so a forced detach is a
shutdown path, not a way to reclaim an environment the
caller means to keep using.

`force` closes sessions; it does not preempt the threads
using them. A session being closed while another thread is
inside an `sm1::` call on it is the same caller error as any
other concurrent use of one session from two threads, and
is not diagnosed. Quiesce first, then force.

On success `env` is invalid, and another process may
attach `homedir`. Passing NULL is a no-op returning 0, whatever
`force` says.

Errors: `SM_ERR_INUSE` (only when `force` is 0).

---

## Database API

A database name `dbname` is a `std::string_view` of 1 to
`sm1::max_dbname` bytes, otherwise unrestricted: any byte
but NUL, in any position. `sm1::max_dbname` is 63, matching
PostgreSQL's `NAMEDATALEN - 1`, so every name PostgreSQL
accepts for a database is a name sm accepts. A name
outside those bounds fails with `SM_ERR_INVALID`.

A `dbname` is never a path. It is a key in the environment's root
db, which maps it to the number naming the directory the database
actually lives in
([`../DBMGR.md`](../DBMGR.md#4-the-home-directory) §4).
`sm1::mkdb(env, "a/../b")`
creates a database called `a/../b`, not a directory, and reaches
nothing outside `homedir`.

Two divergences from PostgreSQL, both deliberate:

- **Names are compared bytewise and never folded.**
  PostgreSQL lower-cases *unquoted* identifiers in its
  parser; sm has no parser, so `sm1::mkdb(env, "Foo")` is
  `CREATE DATABASE "Foo"`, and `Foo` and `foo` are two
  databases. A SQL layer above sm does its own folding.
- **An over-long name is an error, not a truncation.**
  PostgreSQL truncates at `NAMEDATALEN - 1` and emits a
  `NOTICE`. This API has no channel for a notice, and
  silent truncation would silently merge two distinct
  names into one database.

### int sm1::mkdb(sm1::env_t* env, std::string_view dbname, const sm1::options_t* opt = nullptr)

Create the database `dbname`. Its directory is created if
it does not exist. The database is not opened; call
`sm1::opendb` afterwards.

Errors: `SM_ERR_EXISTS` (a database already exists there),
`SM_ERR_PERMISSION`, `SM_ERR_DISKFULL`, `SM_ERR_IO`,
`SM_ERR_INVALID`.

### int sm1::rmdb(sm1::env_t* env, std::string_view dbname)

Delete the database `dbname`, including all its data.
**This call is destructive and cannot be undone.**

Fails if any session in this environment is open on the
database. No other process can be using it, provided the
caller keeps to one attached process per `homedir`.

Errors: `SM_ERR_INUSE`, `SM_ERR_NOTFOUND` (no database
there), `SM_ERR_PERMISSION`, `SM_ERR_IO`,
`SM_ERR_INVALID`.

### int sm1::lsdb(sm1::env_t* env, std::vector<std::string>& out)

List the names of the databases in `homedir`, in bytewise
order.

On success `out` is replaced by the names; on failure it is
untouched.

A database directory is named by number, so the names
exist only in the root db and this is the only way to
enumerate them; reading `homedir` will not tell a caller
what is there.

Errors: `SM_ERR_NOMEM`, `SM_ERR_IO`.

### int sm1::dbid(sm1::env_t* env, std::string_view dbname, uint64_t* out)

Set `*out` to the `dbid` of the database `dbname`: the number
`sm1::mkdb` gave it, which no other database in `homedir` has
had or will have
([`../DBMGR.md`](../DBMGR.md#4-the-home-directory) §4). It names
the
database's directory, and a caller may use it as the
database's id for as long as the database exists; a SQL
layer's database oid, say.

Errors: `SM_ERR_NOTFOUND`, `SM_ERR_CORRUPT`, `SM_ERR_IO`,
`SM_ERR_INVALID`.

---

## Session API

### int sm1::opendb(sm1::env_t* env, std::string_view dbname, sm1::session_t*& out, const sm1::options_t* opt = nullptr)

Open the database `dbname` and start a new session on it.
The database must already exist; `sm1::opendb` never creates
one.

The first `sm1::opendb` on a database in this process opens
the database and its `opt` takes effect. Later sessions on
the same database join the open instance, and their `opt`
is ignored except for fields documented as per-session
(currently none). Recovery — restoring prepared
transactions and their locks — happens during that first
open.

A new session has no active transaction. It belongs to
`env`, which must not be released while the session is
open.

Returns 0 with the session in `out`, or -1 on error:
`SM_ERR_NOTFOUND` (no database there), `SM_ERR_CORRUPT`,
`SM_ERR_PERMISSION`, `SM_ERR_NOMEM`, `SM_ERR_IO`,
`SM_ERR_INVALID`.

### int sm1::closedb(sm1::session_t* session)

Close the session and release it. Any open scan cursors are
closed. An active transaction is forcibly aborted; a
transaction that has been **prepared** is not — it stays
in-doubt and awaits its coordinator (see the 2PC API).

`session` is invalid after this call, whether it succeeded
or not. Passing NULL is a no-op returning 0.

Closing the last session on a database leaves it open for
`idle_close_ms`, 60 seconds by default, so a session that comes
in meanwhile finds it as it was; a thread of the environment's
then closes it. With `idle_close_ms` 0 it closes at once. A
session that asks an idle database for
other options than it was opened with gets it opened anew with
them; while any session has it open, options are ignored.
Closing it writes each sequence's place, in one synced write,
so a clean reopen goes on from there. `sm1::rmdb` of a database
left idle closes it first, and `sm1::detach` closes every one.

---

## Transaction API

Exactly one transaction may be active on a session at a
time. There is no nesting.

### int sm1::begin(sm1::session_t* session, sm1::xctlevel_t level, bool read_only = false)

Begin a transaction at `level`, and take its snapshot if
the level calls for one.

`read_only` declares the transaction will not write, as
SQL's `READ ONLY`. A write, `sm1::mkstore`, `sm1::rmstore`,
`sm1::mkseq` or `sm1::rmseq` then fails with
`SM_ERR_READONLY`; it is not an abort, and nothing is
written. `sm1::lock_row` and `sm1::nextseq` are not refused:
refusing `SELECT FOR UPDATE` and `nextval` is the host's.
At SERIALIZABLE the declaration costs SSI less: the
read-only rule applies from here on, and the transaction's
SIREAD entries go once its snapshot is safe
([`../XCTMGR.md`](../XCTMGR.md#75-who-takes-part) §7.5). At the
other levels it changes
nothing else.

Errors: `SM_ERR_INTRANS` (a transaction is already active),
`SM_ERR_INVALID` (unknown level).

### int sm1::commit(sm1::session_t* session)

Commit the active transaction, making its writes durable
and visible. Releases all locks, discards the savepoints,
and closes any open scan cursors on this session.

For a prepared transaction, this is the coordinator's
commit decision: validation already happened at prepare time,
but `SM_ERR_IO` leaves it in doubt.
`SM_ERR_NOTFOUND` means another resolver holds it. The session
stays in doubt until that resolver finishes the resolution.

On `SM_ERR_SERIALIZATION` the transaction has been aborted
and its effects discarded; the caller retries.

A failed write or sync of the commit record aborts the
process (`sm0::fatal()`): the record may or may not have
reached the log, so the outcome is unknown. After the
database is reopened, the transaction is committed or not
according to what reached the log.

On `SM_ERR_IO`, an ordinary transaction did not commit.
The timestamp lease write failed before the commit record
was written. The transaction is aborted.

Errors: `SM_ERR_SERIALIZATION` (retryable),
`SM_ERR_NOTRANS`, `SM_ERR_NOTFOUND` (a prepared resolver holds
the transaction), `SM_ERR_IO` (no commit record was written).

### int sm1::commit(sm1::session_t* session, std::shared_mutex& mu, std::function<void()> publish)

Commit as above, and run `publish`, which puts into memory what
the transaction changed there. `mu` guards that memory. Every
such commit of a database must pass the same mutex.

1. The commit is made durable, with `mu` free.
2. `mu` is taken exclusive, the commit becomes visible, `publish`
   runs, and `mu` is released.
3. The transaction's locks are released.

A session that finds the commit, or gets one of its locks, and
then takes `mu`, reads what `publish` put there. Publishes run in
commit order.

`publish` can run on another session's thread, while this one
waits. It must not use the thread's state, throw, call sm1, or
wait. It does not run if the commit fails. No thread can wait for
a commit or a lock while it holds `mu`.

Errors: as above, but a prepared session fails with
`SM_ERR_PREPARED`.

### int sm1::abort(sm1::session_t* session)

Abort the active transaction, discarding all of its writes.
Releases all locks, discards the savepoints, and closes any
open scan cursors on this session.

Aborting a **prepared** transaction is legal and is the
coordinator's abort decision.
`SM_ERR_NOTFOUND` leaves it in doubt while another resolver
holds it.

Must not be called after a retryable error, which already
aborted the transaction.

Errors: `SM_ERR_NOTRANS`, `SM_ERR_NOTFOUND` (a prepared resolver
holds the transaction).

### int sm1::on_commit(sm1::session_t* session, std::function<void()> fn)

Have `fn` run once the active transaction has committed: at
the end of the call that commits it, on that call's thread,
outside any transaction. It runs once, and must not throw.
It does not run if the transaction aborts or its commit
fails.

Functions run newest first: after `on_commit(A)` and
`on_commit(B)`, B runs before A. A rollback to a savepoint
drops the functions added since it.

The commit is durable before `fn` runs, and `fn` is not: if
the machine crashes right after the commit, `fn` never runs,
though the transaction committed. The caller must account
for that, by finding the work `fn` would have done when it
next starts.

A **prepared** transaction keeps its functions, and whichever
call commits it runs them: `sm1::commit` on the session that
prepared it, or `sm1::commit_prepared` on any session. They
are memory, not part of the prepared record, so a
transaction committed after a restart runs none. What a
function does must therefore be something the caller can
also find to do again when it starts.

There is no function that runs before the commit. After a
prepare the outcome is no longer the transaction's to
change, so the last moment such a function could act is
before the prepare; that would be an `on_prepare`, which
is not built.

Errors: `SM_ERR_NOTRANS`, `SM_ERR_PREPARED`,
`SM_ERR_INVALID` (no function).

### uint64_t sm1::committed_ts()

The `commit_ts` of the transaction this thread last committed, with
`sm1::commit` or `sm1::commit_prepared`, or 0 if it wrote nothing.
A snapshot sees the transaction if and only if its `snapshot_ts` is
at least this. An `on_commit` function sees the `commit_ts` of the
transaction that runs it. The caller of `sm1::commit` sees it just
after the call returns, whatever the functions committed.

### uint64_t sm1::visible_ts(sm1::session_t* session)

The newest snapshot a transaction of the database can take now.
Every commit with a `commit_ts` at or below it is visible.

### size_t sm1::on_commit_count(sm1::session_t* session)

The functions `on_commit` has put on the active transaction:
for tests.

### Interrupting a wait

There is no call for it: a wait is ended through `sm_sys.h`
([`../sm0/INTERRUPT.md`](../sm0/INTERRUPT.md)). A wait for
another transaction — on
a lock another holds, or on a row another is writing — is a
`sm_wait_work()` on the waiting thread's wait mask
(`sm_wait_mask()`). An interrupt to that thread with a
bit in the mask (`sm_interrupt()`) makes the call fail with
`SM_ERR_INTERRUPTED`, unless the host's stop function
(`sm_set_stop_fn()`) says that it stops nothing. The wait then
goes on. The failure is not an abort and not retryable:
the transaction stays active and holds exactly what it held,
and the caller decides whether to abort it. A host's query
cancel, statement timeout and lock timeout are all made this
way, from any thread or an `sm_sys.h` timer.

**sm1 takes no bit.** It stays pending until the thread, or the
stop function, takes it (`sm_take()`), and until then every wait
the thread makes fails the same way, one begun later included. So
an interrupt raised just before a wait begins is not lost, a
caller that goes on after `SM_ERR_INTERRUPTED` cannot wait again
by mistake, and when the interrupt is spent is the host's choice:
PostgreSQL's rule, a cancel ends the statement, is the host
taking the bit as it handles it.

Every wait a session can be put in for another transaction
ends this way: sm1 waits in one place, the lock table's
condition, for locks and for uncommitted writers alike.

### bool sm1::in_doubt(sm1::session_t* session)

Whether `session` prepared a transaction that no session has
resolved yet. While it is, `sm1::commit` and `sm1::abort` on
the session resolve that prepared transaction rather than an
active one, so a caller that must never undo a prepared
transaction asks first: the C wrapper's catch-all aborts the
session's transaction only when this is false
([`DESIGN.md`](../DESIGN.md)
§5).

Only the session's own thread can prepare, so a false answer
stays false; a true one may turn false at any moment, when
another session resolves the gid. `NULL` is false. It needs
no transaction and sets no error.

### int sm1::stmt_begin(sm1::session_t* session)

Begin a statement. Under `sm1::xctlevel_t::read_committed` every
row the statement reads then comes from **one** snapshot,
instead of a fresh one per call.

Without it, each `sm1::read` and each `sm1::scan` takes its own
snapshot, so a caller whose statement spans several calls —
an index lookup is one scan plus N reads — sees N+1
committed states and can return a mixture of them that never
existed at any instant.

The snapshot is taken by the statement's first **read**, not
by this call and not by a write. A statement may therefore
lock, wait, or write first and still read everything
committed up to the moment it starts reading. The statement
runs until the next `sm1::stmt_begin`, which starts another, or
until the transaction ends.

Once called, the transaction reads this way for the rest of
its life; there is no returning to a snapshot per call. Under
`sm1::xctlevel_t::repeatable_read` and
`sm1::xctlevel_t::serializable` the whole transaction already
reads at one snapshot.

**A statement does not see its own writes**, at any level. Its
reads, point reads and cursors alike, see the transaction's
own writes made before it began, as PostgreSQL's command id
does (../XCTMGR.md §5).

Writes still check for a newer commit against the snapshot
taken by `sm1::begin`, so `SM_ERR_UPDATED` can still arrive on
a row this statement has just read; `sm1::read_latest` then
gives the newest version. An `sm1::update` or `sm1::erase` of a
key this statement has already written fails with
`SM_ERR_SELFMODIFIED` and writes nothing. It is not an abort:
the caller skips the row.

Errors: `SM_ERR_NOTRANS`, `SM_ERR_PREPARED`, `SM_ERR_INVALID`.

### int sm1::stmt_begin(sm1::session_t* session, sm1::stmt_t& outer)

Begin a statement inside the running one, as a trigger's or a
function's commands run inside the statement that fired them.
The outer statement's snapshot and mark are saved in `outer`.
The inner statement sees the outer's writes so far.

### int sm1::stmt_end(sm1::session_t* session, const sm1::stmt_t& outer)

End a statement begun inside another. The outer one resumes
with its own snapshot and mark, and again sees neither its own
writes nor the inner one's.

Errors: `SM_ERR_NOTRANS`, `SM_ERR_PREPARED`.

### int sm1::stmt_advance(sm1::session_t* session)

Advance the running statement's mark to now, as PostgreSQL's
`CommandCounterIncrement` does: its later reads see the
transaction's writes so far, the statement's own included, at
the statement's snapshot, which stays. A store or a sequence
the statement made is usable after it, as by a statement that
makes a table and fills it. With no statement begun every own
write is seen already, and it does nothing.

Errors: `SM_ERR_NOTRANS`, `SM_ERR_PREPARED`.

### int sm1::set_qa_nowait(sm1::session_t* session, bool on)

**For QA only.** It lets one thread play several sessions in a
test. `NOWAIT` and `SKIP LOCKED` are to be explicit flags on
the calls that can wait, not this.

Sets whether the session waits for locks. Off, the default, a
write, `sm1::lock_row` or `sm1::lock_oid` blocks while another
transaction holds
the lock in a conflicting mode. On, such a call fails at once
with `SM_ERR_BLOCKED`. That is not an abort and it is not
retryable: the transaction stays active and holds exactly what
it held before. The caller polls by repeating the call, which
fails the same way or goes through, and then runs the checks
it always ran, so `SM_ERR_UPDATED` and `SM_ERR_CONFLICT` still
arrive as before. The setting lasts until it is changed, across
transactions.

A session that polls is never a deadlock victim, and sessions
polling each other's locks poll for ever: breaking that cycle
is the caller's.

Errors: `SM_ERR_INVALID`.

### int sm1::set_tag(sm1::session_t* session, uint64_t tag)

Gives the session the host's number for it, by which
`sm1::waits_for` names it. 0, a session's number until this is
called, is none. The host keeps the numbers distinct among its
open sessions; sm1 does not check.

Errors: `SM_ERR_INVALID`.

### int sm1::set_deadlock_ms(sm1::session_t* session, int ms)

Sets how long the session waits for a lock, or behind another
transaction's version, before it looks for a cycle of waits
through itself
([`../LOCKMGR.md`](../LOCKMGR.md#32-the-lock-table) §3.2): `ms` >
0, or 0 for its
database's `deadlock_ms`, the default. It is PostgreSQL's
`deadlock_timeout`: of the sessions on a cycle, the one with the
shortest finds it first. Which transaction is ended does not
change: the youngest on the cycle. Only the session's own waits
read it.

Errors: `SM_ERR_INVALID`, for a negative `ms`.

### int sm1::set_lock_wait_hook(sm1::session_t* session, sm_lock_wait_fn fn, void* arg)

Sets a hook for the session's lock waits. NULL disables it.
The setting lasts across transactions. A conflict calls
`fn(arg, true)` once. If it returns true, the wait calls
`fn(arg, false)` when it ends. Wakeups do not repeat the start.
Neither call holds a lock mutex or may throw. The hook can use
`sm_sys.h` timers, but must not reenter the storage engine. An
uncontended operation calls no hook.

The host can arm a timer at the start and disarm it at the end.
This excludes sorting and file writes from the timed interval.

Errors: `SM_ERR_INVALID` (a NULL session).

### int sm1::waits_for(sm1::env_t* env, uint64_t tag, std::vector<uint64_t>* out)

The numbers of the sessions that the open session numbered
`tag` waits for now, into `*out`, cleared first: its edges in
the waits-for graph
([`../LOCKMGR.md`](../LOCKMGR.md#32-the-lock-table) §3.2). That
is the holders
of the lock it waits on, or the transaction whose uncommitted
version of a key it waits behind. Empty if it waits for none,
or no open session has the number. A session it waits for
that has no number, or a prepared transaction, is left out.

Any thread may ask about any session of `env`: it is what
PostgreSQL's `pg_blocking_pids()` reports, and what its
isolation tester asks to tell a step that waits from one that
runs. It takes the env's mutex, then the database's lock
mutex, and reads only sessions still registered with the env:
an edge to one that has since closed is passed over.

Errors: `SM_ERR_INVALID`.

### int sm1::lock_status(sm1::env_t* env, std::vector<sm1::lock_status_t>& out)

Every lock of `env`'s open databases, into `out`, cleared
first: one `lock_status_t` for each holder of each lock, in the
mode it holds, `granted`; and one for each session waiting in
`sm1::lock_row` or `sm1::lock_oid`, in the mode it asks, not
`granted`. Each names its database (`dbname`, `dbid`), the lock
by its id, not its key (`type`, `storeid`, `word`:
`LOCKTYPE_OID`, 0 and the oid for an oid's; a row's key hash
for a row's), the `kind` its taker gave (0 for an oid's; a
write waiting on a row's lock gives none and lists its
holder's), and the session by its number (`set_tag`; 0 for
none, or for a prepared transaction). A writer waiting behind
an uncommitted version holds and asks no lock and is not
listed: `waits_for` names whom it waits for.

Any thread may ask: it is what PostgreSQL's `pg_locks` lists.
It takes the env's mutex, then each database's lock mutex in
turn, so a lock taken or let go meanwhile may be in or out.

Errors: `SM_ERR_INVALID`.

### int sm1::lock_row(sm1::session_t* session, uint64_t storeid, std::string_view key, sm1::lockmode_t mode, bool as_read = false, uint16_t kind = 0)

`lockmode_t` is the root's `sm_lockmode_t`, as `errnum_t` is
the root's `sm_errnum_t`: one enum the C wrapper and sm1
share, defined in `include/sm_lock.h` and brought into
namespace `sm1` by a using-enum.

```cpp
typedef enum sm_lockmode_t {
    SM_LOCKMODE_SH  = 0,  /* S */
    SM_LOCKMODE_EX  = 1,  /* X */
    SM_LOCKMODE_IS  = 2,  /* IS */
    SM_LOCKMODE_IX  = 3,  /* IX */
    SM_LOCKMODE_SIX = 4,  /* SIX */
    SM_LOCKMODE_KS  = 5,  /* FOR KEY SHARE (row locks) */
    SM_LOCKMODE_NKU = 6   /* FOR NO KEY UPDATE (row locks) */
} sm_lockmode_t;
```

Lock a row without writing it: SQL's `SELECT ... FOR SHARE`
and `FOR UPDATE`, and the intention locks of Gray's scheme for
locking at several granularities. The key need not exist.
The caller passes the key whole: sm1 hashes it for its lock
table, and two keys hashing alike are one lock: they wait for
each other needlessly, and a transaction that locks one holds
both, in one mode.

The modes are Gray's. An intention mode locks a key that stands
for something larger — a table's catalog row, say — to announce
locks on what lies below it; sm1 keeps no hierarchy itself,
only this table on each key:

| held \ asked | IS | IX | S | SIX | X |
| --- | --- | --- | --- | --- | --- |
| IS | ok | ok | ok | ok | — |
| IX | ok | ok | — | — | — |
| S | ok | — | ok | — | — |
| SIX | ok | — | — | — | — |
| X | — | — | — | — | — |

A write meets a lock on its key as an exclusive one would, so
every mode stops others writing the key. The write itself
keeps no lock: a lock the transaction already holds on the key
it converts to exclusive, and otherwise it takes none
([`../LOCKMGR.md`](../LOCKMGR.md)).

The call **blocks** while another transaction holds the row
in a conflicting mode, exactly as a write does, or has written
the row and not yet ended, and can fail with `SM_ERR_DEADLOCK`
for the same reason. A transaction
already holding the row and asking for a mode it does not
cover — including by writing it — **converts** to the weakest
mode covering both (IX and S make SIX; anything and X make X),
waiting for the other holders that conflict with it. Two
transactions converting on the same row deadlock, and the
younger is the victim.

Once the lock is held, the call runs the same check a write
runs: if another transaction committed a version of this key
after this transaction's snapshot, it fails with
`SM_ERR_CONFLICT`. A successful `sm1::lock_row` therefore
means what the caller reads next under that lock is current,
which is what makes "lock, then read, then act" safe. At
`sm1::xctlevel_t::read_committed` the call does not fail on a
newer commit; the caller reads the row with `sm1::read_latest`,
which returns the newest committed version.

`as_read` says the row is one the running statement read, as
SQL's `FOR UPDATE` and `FOR SHARE` lock it. Then a row whose
newest version this transaction wrote after the statement
began (`sm1::stmt_begin`) is not locked: the call fails with
`SM_ERR_SELFMODIFIED`, as a write of it does, since the
statement does not see that version. It is not an abort;
PostgreSQL's `FOR UPDATE` passes over such a row. Without it,
no such check is made.

The lock is held to the end of the transaction, or until an
`sm1::rollback` past the point it was taken. A conversion is
never undone by a rollback: the row stays locked in the
stronger mode until the transaction ends.

`kind` is the caller's, kept with the lock and never read by
sm1: `sm1::lock_status` reports it, as it does not the key. sm2
passes the key's relid, so a host tells a row's lock from an
index entry's. A lock already held keeps the kind it was taken
with.

A transaction holding locks it took with `sm1::lock_row` or
`sm1::lock_oid` may be prepared. They survive in the prepared
transaction, each in its mode, and are restored after a crash,
so nothing conflicting may take them until a coordinator
resolves it.

Errors: `SM_ERR_CONFLICT` (not at READ COMMITTED) /
`SM_ERR_DEADLOCK` (retryable), `SM_ERR_BLOCKED` (under
`sm1::set_qa_nowait`), `SM_ERR_SELFMODIFIED` (`as_read`),
`SM_ERR_NOTFOUND` (no such store), `SM_ERR_NOTRANS`,
`SM_ERR_PREPARED`, `SM_ERR_INVALID`.

### int sm1::trylock_row(sm1::session_t* session, uint64_t storeid, std::string_view key, sm1::lockmode_t mode, bool as_read = false, uint16_t kind = 0)

Take a row's lock as `sm1::lock_row` does, if it can be had at
once. It never waits. Returns 0 with the lock held to the end
of the transaction; 1, with nothing taken, if it would have
waited: another transaction holds the lock in a mode that
conflicts, or has written the row and not yet ended; or -1. It
is for a caller that would go another way sooner than wait:
SQL's `NOWAIT` and `SKIP LOCKED`.

The lock taken is `sm1::lock_row`'s, with its check: above
READ COMMITTED a row changed since the snapshot fails the
call, and the transaction, with `SM_ERR_CONFLICT`.

Errors: as `sm1::lock_row`, but for `SM_ERR_DEADLOCK`,
`SM_ERR_BLOCKED` and `SM_ERR_INTERRUPTED`, which come of
waiting.

### int sm1::lock_oid(sm1::session_t* session, uint64_t oid, sm1::lockmode_t mode)

Lock an object id in no store, which nothing ever writes:
what a level above locks to stand for an object of its own.
sm3 locks a table's definition this way. No store is read and
no version is checked, at any isolation level; taken IS or IX,
the lock is a slot of the session's own
([`../LOCKMGR.md`](../LOCKMGR.md#32-the-lock-table) §3.2,
the fast path). It blocks, converts, is held and survives a
prepare as `sm1::lock_row`'s lock does, in the same modes. An
oid lock and a row lock never conflict; `sm1::lock_status`
lists it as `LOCKTYPE_OID`, storeid 0, word the oid.

Errors: `SM_ERR_DEADLOCK` (retryable), `SM_ERR_BLOCKED` (under
`sm1::set_qa_nowait`), `SM_ERR_INTERRUPTED`, `SM_ERR_NOTRANS`,
`SM_ERR_PREPARED`, `SM_ERR_INVALID`.

### int sm1::trylock_oid(sm1::session_t* session, uint64_t oid, sm1::lockmode_t mode)

Take an oid's lock as `sm1::lock_oid` does, if it can be had at
once: 0 with the lock held; 1, with nothing taken, if another
transaction holds it in a mode that conflicts; or -1. A bulk
load asks for its table so.

Errors: `SM_ERR_NOTRANS`, `SM_ERR_PREPARED`, `SM_ERR_INVALID`.

### int sm1::savepoint(sm1::session_t* session)

Set a savepoint at the current point in the transaction
and return its **depth**: 1 for the first, 2 for one set
inside it, and so on.

Savepoints nest. A transaction may hold up to
`sm1::max_savepoints` (256) of them, and they are all
discarded at commit or abort.

**A depth is reused.** Once the mark holding a depth is
gone — rolled past, or released by `sm1::forget` — the next
`sm1::savepoint` hands that depth out again, and it then
names a different mark. A caller that keeps savepoints by
name must drop a name as soon as its mark goes, exactly as
SQL requires of `RELEASE` and of rollback to an outer
savepoint. The engine cannot tell a stale depth from a
current one.

Returns the depth (>= 1), or -1 on error.

Errors: `SM_ERR_NOTRANS`, `SM_ERR_PREPARED`,
`SM_ERR_INVALID` (the stack is full, or a bulk load is open).

### int sm1::rollback(sm1::session_t* session, int depth)

Undo every write made since the savepoint at `depth`. That
savepoint survives, so the same mark may be rolled back to
more than once; the savepoints set inside it are gone. Row
locks acquired since the mark are released; locks held from
before it are kept. The transaction remains active.

**Scan cursors opened after the savepoint are closed**: a
read or seek on one fails with `SM_ERR_SCANCLOSED` until it
is ended with `sm1::scanend`, which frees it, as after the
transaction's end. A cursor opened before the
savepoint stays open and keeps its position. A cursor's
view is fixed when it is created, so one opened after the
mark would otherwise go on returning rows this call just
undid.

Requires a savepoint at that depth. To be able to roll a
transaction back to its start, call `sm1::savepoint`
immediately after `sm1::begin` and keep the depth it
returned.

**Rollback does not undo read tracking.** Under
`sm1::xctlevel_t::serializable`, reads performed and then rolled
back still count towards serialization checking and can still
cause `SM_ERR_SERIALIZATION` at commit. This is
conservative and safe, never unsafe.

**A savepoint can be lost.** What a rollback deletes is
remembered in memory, up to `savepoint_undo_bytes` for each
transaction. A transaction that writes more than that while a
savepoint is set keeps writing, and the savepoints then set
are lost: a rollback to one fails with `SM_ERR_UNDOLIMIT`,
changes nothing, and leaves the transaction to be aborted. A
savepoint set afterwards works as usual, and forgetting a
lost one is allowed.

A rollback that fails past its checks, at a lost savepoint or
on `SM_ERR_IO`, **dooms** the transaction: the writes it was
to undo are still there, so every later call on it but
`sm1::abort` fails with `SM_ERR_DOOMED`, the commit too.

Errors: `SM_ERR_NOSAVEPOINT` (no savepoint at that depth),
`SM_ERR_UNDOLIMIT`, `SM_ERR_IO`, `SM_ERR_INVALID` (a bulk load
is open), `SM_ERR_NOTRANS`, `SM_ERR_PREPARED`,
`SM_ERR_DOOMED`.

### int sm1::forget(sm1::session_t* session, int depth)

Forget the savepoint at `depth` and every savepoint set
inside it, so none of them can be rolled back to again.
This is SQL's `RELEASE SAVEPOINT`.

The writes made since the mark stay, and so do the row
locks taken since it: they now belong to the enclosing
savepoint, or to the transaction when there is none.

A layer that brackets each of its statements with a
savepoint releases it this way at the end of the statement,
so the stack does not grow with the transaction.

Errors: `SM_ERR_NOSAVEPOINT` (no savepoint at that depth),
`SM_ERR_NOTRANS`, `SM_ERR_PREPARED`.

---

## Two-phase commit API

`sm1::prepare` makes a transaction durable but not visible.
Once prepared, a transaction survives a crash: it is
restored at the next `sm1::opendb`, still holding its row
locks, and waits for a coordinator decision. It cannot be
told "no" by the engine.

An abandoned prepared transaction blocks writers on its
keys and prevents reclamation of space indefinitely. This
is inherent to 2PC and is exposed here rather than hidden;
`sm1::abort_prepared` is the operator escape hatch.

### int sm1::prepare(sm1::session_t* session, std::string_view gid)

Prepare the active transaction for commit under the global
transaction id `gid`, a `std::string_view` of 1 to
`sm1::max_gid` bytes holding no NUL, unique among unresolved
prepared transactions in this database.

Runs serialization validation, then durably records the
prepared state. On success the transaction is `PREPARED`:
data operations, savepoints, and rollback are rejected with
`SM_ERR_PREPARED`; only `sm1::commit` and `sm1::abort` are
accepted. `sm1::closedb` leaves it in-doubt rather than
aborting it.

From prepare on, the transaction belongs to the database,
not the session: any session may resolve it by `gid` with
`sm1::commit_prepared` or `sm1::abort_prepared`. While it is
unresolved, the preparing session's `sm1::begin` fails with
`SM_ERR_INTRANS`. Once any session has resolved it, the
preparing session has no transaction: its `sm1::commit` and
`sm1::abort` fail with `SM_ERR_NOTRANS`, and `sm1::begin`
succeeds.

While another resolver holds the gid, the preparing session's
commit or abort returns `SM_ERR_NOTFOUND` and keeps the gid.
The session remains in doubt. If the other resolver fails,
the preparing session can retry its decision.

A failed write of the prepared record aborts the process
(`sm0::fatal()`): the record may or may not have reached the
log, so the outcome is unknown. After the database is
reopened, the transaction is either listed by
`sm1::list_prepared` under `gid`, or it was never prepared
and is aborted. The coordinator checks the list; since the
participant never voted yes, `sm1::abort_prepared` is always
a correct resolution.

Errors: `SM_ERR_SERIALIZATION` (retryable; the transaction
is aborted and *not* prepared), `SM_ERR_NOTRANS`,
`SM_ERR_EXISTS` (`gid` already in use), `SM_ERR_INVALID`,
`SM_ERR_IO`.

### int sm1::list_prepared(sm1::session_t* session, std::vector<sm1::prepared_t>& out)

List the prepared transactions in this database that have
not yet been resolved, including those restored from before
a crash.

```cpp
struct prepared_t {
    std::string gid;
    long long   prepared_at;   /* wall-clock, seconds since epoch */
};
```

On success `out` is replaced by the list, which may be
empty; on failure it is untouched.

This call does not require an active transaction and does
not start one.

Errors: `SM_ERR_NOMEM`, `SM_ERR_IO`.

### int sm1::commit_prepared(sm1::session_t* session, std::string_view gid)
### int sm1::abort_prepared(sm1::session_t* session, std::string_view gid)

Resolve a prepared transaction by global id, committing or
discarding its writes and releasing its locks. Used by a
coordinator, typically on a session other than the one that
prepared it — in particular after a restart, when the
original session no longer exists.

Neither call requires an active transaction on `session`,
and neither disturbs one if present.

A failed write of the `COMMITTED` or `ABORTED` record, or of
the commit's sync, aborts the process (`sm0::fatal()`), as in
`sm1::commit`: after the database is reopened, the
transaction is resolved or still listed, according to what
reached the log.

Errors: `SM_ERR_NOTFOUND` (no unresolved prepared
transaction with that `gid`), `SM_ERR_DISKFULL`,
`SM_ERR_IO`.

---

## Store API

A store is an ordered map from key to value, named by a
`uint64_t` storeid that the library allocates. Storeid 0 is the
catalog's own slot, never a store: `sm1::rmstore` given it
fails with `SM_ERR_INVALID`. The level above may keep its own
catalog there, under `sm1::upper_prefix` (`"U"`): `read`,
`read_latest`, `insert`, `update`, `erase` and `lock` take
store 0 for a key that begins with it, and `scan` for bounds
that stay inside it — a start key under it, and an end key
under it or `"V"`, exclusive. Any other key in store 0 fails
with `SM_ERR_INVALID`, so sm1's own rows stay its own.

### int sm1::mkstore(sm1::session_t* session, uint64_t& storeid, bool temporary = false, bool chained = false)

Create a store and hand out its storeid in `storeid`.
Transactional: visible to others only at commit, and undone
by abort or by a rollback that spans it. A storeid from a
transaction that aborts is simply never used.

A storeid is never reused, so it never names two stores,
and one dropped by `sm1::rmstore` never comes back. Storeids rise
in creation order, so the lowest one `sm1::lsstore` lists is the
first store the database ever had. A layer above that needs a
catalog of its own keeps it in store 0 under
`sm1::upper_prefix`, which needs no finding.

With `temporary`, the store is a **temporary store**
([`TEMPTABLE.md`](../TEMPTABLE.md) at the top level). It is the
session's alone:
to every other session its storeid names nothing, and
`sm1::lsstore` does not list it. It is dropped when the session
closes, and nothing of it survives a restart. Its rows are
not logged. They commit, abort and roll back with the
transaction as any row does, but take no lock, meet no
conflict and are tracked by no SERIALIZABLE check;
`sm1::lock_row` on one succeeds and holds nothing, and
`sm1::read_latest` on one needs no lock. A transaction declared
read-only may make, write and drop one. A transaction that
has done any of the three cannot `sm1::prepare`.

With `chained`, the store is a **chained store**
([`../ROWSTORE.md`](../ROWSTORE.md)): it also holds chained keys,
reached by the
`chain_` calls below, each key's newest version under the
plain key and the older ones chained behind it. Its column
family is `chain.<storeid>` rather than `store.<storeid>`. The
other calls reach its versioned keys as any store's. A
temporary store may be chained too.

Errors: `SM_ERR_NOTRANS`, `SM_ERR_CONFLICT` (retryable),
`SM_ERR_INVALID`, `SM_ERR_PREPARED`,
`SM_ERR_DISKFULL`, `SM_ERR_IO`.

### int sm1::rmstore(sm1::session_t* session, uint64_t storeid, bool locked = false)

Drop a store and all of its rows. Transactional, as
`sm1::mkstore`.

With `locked = false`, a transaction with an older snapshot
can still read the store by its storeid after the drop commits.
The GC worker removes the store once no snapshot can see it.

With `locked = true`, the caller must hold a lock that excludes
all readers until commit. Later readers must use the latest
catalog state so they cannot find the dropped store.

After `sm1::commit` or `sm1::commit_prepared` for a locked drop,
call `sm1::finish_drops(session)` outside all caller mutexes.
It can remove the store immediately, even if older snapshots
still exist.

Errors: `SM_ERR_NOTFOUND`, `SM_ERR_NOTRANS`,
`SM_ERR_CONFLICT` (retryable), `SM_ERR_UPDATED`,
`SM_ERR_INVALID` (storeid 0), `SM_ERR_PREPARED`.

### int sm1::lsstore(sm1::session_t* session, std::vector<uint64_t>& out)

List the storeids of the stores the transaction sees, in
ascending order. It reads the catalog as `sm1::scan` reads a
store: at the transaction's snapshot, including its own
uncommitted DDL. Under `sm1::xctlevel_t::serializable` the whole
list is recorded as read, so a concurrent `sm1::mkstore` or
`sm1::rmstore` is a read-write conflict.

On success `out` is replaced by the storeids, which may be
none; on failure it is untouched.

Errors: `SM_ERR_NOTRANS`, `SM_ERR_PREPARED`,
`SM_ERR_INVALID`, `SM_ERR_NOMEM`, `SM_ERR_CORRUPT`,
`SM_ERR_IO`.

### int sm1::approxsize(sm1::session_t* session, uint64_t storeid, const char* lo, size_t lolen, const char* hi, size_t hilen, uint64_t& disk, uint64_t& mem, uint64_t* raw = nullptr)

Estimate the bytes of the userkeys from `lo` up to but
excluding `hi`, every version and tombstone counted, in two
parts: `disk`, those in sorted files, as stored, and `mem`,
those in memtables, as a memtable holds them. A NULL `lo` or `hi` leaves
that end open. Neither part is corrected, and they are not to
be added as they stand: rows not yet flushed are counted at
full size, several times what they take once flushed
([`STATISTICS.md`](../STATISTICS.md#6-what-was-measured) §6 at
the stack's root).

`mem` is counted, not estimated, for a range of whole 2-byte key
prefixes — `lo` and `hi` each 2 bytes or NULL, as an sm2 relid's
range is: the bytes of every version and tombstone written under
those prefixes into a memtable not yet flushed, each its key and
value as sm1 writes them, without RocksDB's own overhead. sm1
counts them as it writes, by prefix, and drops a memtable's count
once RocksDB has flushed it. A write that races a memtable's
sealing may be counted in the next memtable's count, until that
one is flushed too. RocksDB's count of the sealed memtables not
yet flushed, which says how many of sm1's are still in memory, is
kept under the tree's version, as `disk` is below: a seal and a
flush each move it. Of any other range, `mem` is RocksDB's
estimate from sampling its memtables, an order of magnitude and
no better: for a range among others it was measured from 0 to 4
times, and 0 in one trial of thirty.

`disk` is RocksDB's estimate, which reads the index of every
sorted file the range touches. The store keeps it for the range,
under the version of its LSM tree it was made at (RocksDB's
super version number, which a flush, a compaction or an ingest
raises before it returns), and answers from it until that
version moves: the same answer, without the reads. It keeps 4096
ranges at most, and starts over past them.

It reads RocksDB's estimates, not rows, so it needs no
transaction, takes no lock and sees no snapshot. A store
created by a transaction not yet committed, and one dropped and
not yet reclaimed, are measured all the same: the caller names
the store it means.

Errors: `SM_ERR_NOTFOUND` (no such store), `SM_ERR_INVALID`,
`SM_ERR_PREPARED`, `SM_ERR_IO`.

### int sm1::probes(sm1::session_t* session, uint64_t storeid, uint64_t& out)

Count the sorted runs a point lookup in the store may visit
now: the active memtable if it holds anything, each immutable
memtable, each file of level 0, whose files overlap, and each
level below that has a file. It is what the store knows of a
lookup's cost, in place of a B-tree's height. Needs no
transaction, as `sm1::approxsize`.

Errors: `SM_ERR_NOTFOUND` (no such store), `SM_ERR_INVALID`,
`SM_ERR_PREPARED`.

### int sm1::compact(sm1::session_t* session, uint64_t storeid)

Compact the store: flush its memtables, then merge every level
into the bottom one (RocksDB's `CompactRange` over the whole
store, its bottom level compacted once), so a point lookup
visits one sorted run, as `sm1::probes` counts it. The
compaction filter meets every version on the way, so the
versions no snapshot needs go, and the tombstones among them
are queued for the purge ([`../GC.md`](../GC.md)). It waits
for the compaction, seconds for a store of hundreds of
megabytes; other stores' compactions go on meanwhile. Needs no
transaction, as `sm1::approxsize`; the caller keeps the store
from being dropped until it returns. It is SQL's VACUUM.

An interrupt that stops the caller's work (`sm_should_stop()`)
ends the compaction at the next key. The store reads as before,
and a later call does the whole work. RocksDB stops for a flag
alone, and only the caller's thread can judge its interrupts. So
the compaction runs on a thread of its own, and the caller waits
for it by `sm_wait_work()`. Two parts are waited out: the flush,
and another compaction that this one waits behind.

Errors: `SM_ERR_NOTFOUND` (no such store), `SM_ERR_INVALID`,
`SM_ERR_PREPARED`, `SM_ERR_INTERRUPTED`, `SM_ERR_IO`.

### int sm1::checkpoint(sm1::session_t* session)

Flush every memtable of the session's database, one column family
after the other, so RocksDB deletes the logs that held their
writes ([`../DBMGR.md`](../DBMGR.md#103-database-options) §10.3).
It holds no lock while it flushes: a store dropped meanwhile is
passed over, and a temporary store has no log. No commit needs it
to be durable. Needs no transaction, as `sm1::approxsize`. It is
SQL's CHECKPOINT. An interrupt that stops the caller's work ends
it before the next flush, and what is flushed stays so.

Errors: `SM_ERR_INVALID`, `SM_ERR_PREPARED`, `SM_ERR_INTERRUPTED`,
`SM_ERR_IO`.

---

## Sequence API

A sequence name is a `std::string_view` of 1 to
`sm1::max_seqname` (63) bytes, any byte but NUL, like a
database name. A name outside those bounds fails with
`SM_ERR_INVALID`.

A sequence is a named counter belonging to a database. It
hands out `start`, `start + increment`, `start + 2 *
increment`, and so on, and it is the way a caller gets ids
of its own — row ids, index ids, anything that must be
unique across restarts.

```cpp
int mkseq(session_t* session, std::string_view name,
          uint64_t start, uint64_t increment,
          bool temporary = false);
int rmseq(session_t* session, std::string_view name);
int nextseq(session_t* session, std::string_view name,
            uint64_t& out);
int lastseq(session_t* session, std::string_view name,
            uint64_t& out);
```

`sm1::mkseq` and `sm1::rmseq` are transactional, like
`sm1::mkstore` and `sm1::rmstore`: they need an active
transaction, take effect at commit, and roll back with it.
`increment` must not be
0. A name used again after a drop is
a new sequence, starting at its own `start`.

The **values** are not transactional, like a PostgreSQL
sequence: `sm1::nextseq` needs no active transaction, never
blocks, and an abort does not give a value back. Values are
unique but not dense: besides aborts, a crash skips the rest
of a block reserved in advance (the `ts_lease` size),
leaving a gap. Distinct sessions may call it concurrently.

Inside a transaction, `sm1::nextseq` sees that transaction's
snapshot, so a sequence it created itself is usable before
it commits. When the next value would pass `UINT64_MAX`, the
sequence is exhausted and every further call fails with
`SM_ERR_INVALID`.

With `temporary`, `sm1::mkseq` makes a **temporary
sequence** ([`TEMPTABLE.md`](../TEMPTABLE.md) at the top level).
It is kept in
the session's memory: it writes nothing to the database, no
other session knows its name, and it is gone when the
session closes. To its session the name means the temporary
sequence, whatever else has it. A transaction declared
read-only may make and drop one, and one that has cannot
`sm1::prepare`. A name the transaction dropped is free again
once it commits.

Errors for `sm1::mkseq`: `SM_ERR_EXISTS`, `SM_ERR_NOTRANS`,
`SM_ERR_CONFLICT` (retryable), `SM_ERR_INVALID`,
`SM_ERR_PREPARED`, `SM_ERR_DISKFULL`, `SM_ERR_IO`. For
`sm1::rmseq`: `SM_ERR_NOTFOUND` and the same otherwise. For
`sm1::nextseq`: `SM_ERR_NOTFOUND` (no such sequence),
`SM_ERR_INVALID` (NULL session, bad name, or exhausted),
`SM_ERR_PREPARED`, `SM_ERR_CORRUPT`, `SM_ERR_IO` (persisting
the next block failed), `SM_ERR_DISKFULL`.

`sm1::lastseq` reports the last value handed out, drawing none:
no lease is extended and nothing is written. It returns 1 if
the sequence never handed one out. It is exact, but after a
crash: a clean close keeps the sequence's place. Until it hands
out a value after a crash it is the value below the block
reserved last, an upper bound, since the crash skips the rest
of that block. It needs no
transaction, and inside one reads the definition at its
snapshot, as `sm1::nextseq` does. Errors: `SM_ERR_NOTFOUND`,
`SM_ERR_INVALID`, `SM_ERR_PREPARED`, `SM_ERR_CORRUPT`,
`SM_ERR_IO`.

### int sm1::seqref(sm1::session_t* session, std::string_view name, sm1::seqref_t& ref)

### int sm1::nextseq(sm1::session_t* session, const sm1::seqref_t& ref, uint64_t& out)

```cpp
struct seqref_t {
    std::string name;   /* a temporary sequence's; else "" */
    uint64_t seqid = 0; /* 0 for a temporary sequence */
    uint64_t start = 0;
    uint64_t increment = 0;
};
```

`sm1::seqref` looks the sequence `name` up into `ref`, as
`sm1::nextseq` does: at the transaction's view if there is
one, else at the newest committed state. The second
`sm1::nextseq` takes `ref` in place of a name and draws from
the sequence it holds, with no look-up of the name, a read of
the catalog, each time: a session's temporary sequence by its
name, which is the session's own, and any other by its seqid.
`ref` stays good while the sequence is not dropped, which the
caller sees to, as sm2 does by the table it has open. Errors
as `sm1::nextseq`'s.

---

## Update API

All three require an active, non-prepared transaction. All
three can fail with `SM_ERR_CONFLICT` at REPEATABLE READ and
SERIALIZABLE, and `sm1::update` and `sm1::erase` with
`SM_ERR_UPDATED` at READ COMMITTED, when another transaction
committed a change to the same key after this transaction's
snapshot.

Each blocks while another active transaction has written the
same key and not ended, or holds a lock on it taken with
`sm1::lock_row`, until that transaction ends. A blocked call can
return `SM_ERR_DEADLOCK` if it is selected as the victim of a
deadlock cycle. A write itself keeps no lock: its uncommitted
version is what the next writer waits for
([`../LOCKMGR.md`](../LOCKMGR.md)).

```cpp
int insert(session_t* session, uint64_t storeid,
           std::string_view key, std::string_view data);

int update(session_t* session, uint64_t storeid,
           std::string_view key, std::string_view data,
           std::string_view* old = nullptr);

int erase(session_t* session, uint64_t storeid,
          std::string_view key, std::string_view* old = nullptr);
```

- `sm1::insert` requires that the key not exist, and fails
  with `SM_ERR_DUPKEY` if it does.
- `sm1::update` requires that the key exist, and fails with
  `SM_ERR_NOTFOUND` if it does not. It replaces the value
  entirely; there is no partial update.
- `sm1::erase` requires that the key exist, and fails with
  `SM_ERR_NOTFOUND` if it does not.

There is no upsert. A caller wanting one attempts
`sm1::insert` and falls back to `sm1::update` on
`SM_ERR_DUPKEY`.

**The old row.** `sm1::update` and `sm1::erase` return the
row they replaced through `old`. A caller maintaining
secondary indexes needs it, to remove the entries the old
value produced; leave it `nullptr`, the default, to skip it.
The write already reads that row to check the key exists, so
asking for it costs no seek and no copy: the row is pinned
where RocksDB has it.

`*old` is valid only until the next call on this session —
the same rule as `sm1::read`, and the same pin, so either
call invalidates what the other returned. The forms that
take a `rawpin_t*` pin the old row there instead, valid
until the pin is emptied, as a read into a raw pin is:

```cpp
int update(session_t* session, uint64_t storeid,
           std::string_view key, std::string_view data,
           rawpin_t* pin, std::string_view& old);
int erase(session_t* session, uint64_t storeid,
          std::string_view key, rawpin_t* pin,
          std::string_view& old);
```

The row `pin` held before is let go only when the write
succeeds, so `data` may view it. On failure `old` is empty,
and `pin` keeps what it held.

Errors for all three: `SM_ERR_CONFLICT` /
`SM_ERR_DEADLOCK` (retryable), `SM_ERR_UPDATED` (READ
COMMITTED; not retryable, the transaction stays active; call
`sm1::read_latest`, then write again), `SM_ERR_NOTFOUND` (store
or, for update/delete, key), `SM_ERR_MOVED` (update/delete of
a key a move erased, `sm1::erase_moved`; not an abort),
`SM_ERR_SEALED` (a write of a key whose newest committed
version a move of sm's own wrote, `sm1::erase_sealed` and
`sm1::insert_sealed`; not an abort), `SM_ERR_DUPKEY` (insert),
`SM_ERR_NOTRANS`, `SM_ERR_PREPARED`, `SM_ERR_INVALID`,
`SM_ERR_DISKFULL`, `SM_ERR_IO`.

### int sm1::insert_new(sm1::session_t* session, uint64_t storeid, std::string_view key, std::string_view data)

`sm1::insert` of a key no version of has ever been written,
which the caller knows: one made from a sequence of its own,
as sm2 makes a row's `_id`. With no version to check against,
the write reads nothing, where `sm1::insert` reads the key's
newest version; a lock taken on the key is still waited for,
and under SERIALIZABLE the write still finds the readers it
invalidates. A debug build reads the key, and asserts it has
no version. Errors as `sm1::insert`'s.

### int sm1::erase_owned(sm1::session_t* session, uint64_t storeid, std::string_view key)

`sm1::erase` of a key that belongs to a row this transaction has
just updated or erased, as a chunk of a value the row held out of
line does ([`../ROWSTORE.md`](../ROWSTORE.md) §4.3). The row's
write was judged against the snapshot for both. So at READ
COMMITTED the erase goes ahead against the newest version, where
`sm1::erase` fails with `SM_ERR_UPDATED`. It is `sm1::erase` in
all else, and at the other levels.

### int sm1::erase_moved(sm1::session_t* session, uint64_t storeid, std::string_view key, sm1::rawpin_t* pin, std::string_view& old)

`sm1::erase` of a row that moved to another key
([`../ROWSTORE.md`](../ROWSTORE.md)
§2.5): its tombstone is marked a move's, flags bit 2
([`../DBMGR.md`](../DBMGR.md#62-key-classes) §6.2). A reader sees
it as any tombstone. A writer
that meets it as the key's newest version, an `sm1::update` or
`sm1::erase`, fails with `SM_ERR_MOVED` where a plain tombstone
is `SM_ERR_NOTFOUND`, and so does `sm1::read_latest` where a
plain one returns 1: at READ COMMITTED, after `SM_ERR_UPDATED`,
the writer learns the row lives on elsewhere. The row erased is
pinned into `pin`, as `sm1::erase`'s. Errors as `sm1::erase`'s.

### int sm1::erase_sealed(sm1::session_t* session, uint64_t storeid, std::string_view key, sm1::rawpin_t* pin, std::string_view& old)

`sm1::erase` of a row that a move of sm's own takes elsewhere,
changing nothing in it
([`../COLSTORE.md`](../COLSTORE.md) §10.2): its tombstone is
sealed, flag `0x40`. A reader sees it as any
tombstone. A write or a row lock that meets it as the key's
newest committed version judges first-committer-wins by the
committed version under it, not by the move; none under it, as GC
dropped what every snapshot passes, is no conflict. An
`sm1::update` or `sm1::erase` that passes the check then fails
with `SM_ERR_SEALED`, and so does `sm1::read_latest`; an
`sm1::insert` goes in over it. The row erased is pinned into
`pin`, as `sm1::erase`'s. Errors as `sm1::erase`'s.

### int sm1::insert_sealed(sm1::session_t* session, uint64_t storeid, std::string_view key, std::string_view data)

`sm1::insert` of a live version that a move of sm's own writes, a
moved marker ([`../COLSTORE.md`](../COLSTORE.md) §11): sealed, as
`sm1::erase_sealed`'s tombstone is. A reader sees it as any
version. A write or a row lock that meets it as the key's newest
committed version is judged by the version under it, as over a
sealed tombstone; every write that passes, an insert too, then
fails with `SM_ERR_SEALED`, and so does `sm1::read_latest`.
Errors as `sm1::insert`'s.

### int sm1::insert_moved_in(sm1::session_t* session, uint64_t storeid, std::string_view key, std::string_view data)

`sm1::insert` of a row that a move of sm's own takes into `key`
from elsewhere, unchanged, a moved-in version
([`../COLSTORE.md`](../COLSTORE.md) §11.3): it goes in over a
sealed tombstone, or where no version is. A reader sees it as any
version. A write or a row lock that meets it as the key's newest
committed version is judged by the committed version under it,
past sealed ones, as over a sealed version; none under it is no
conflict. A write that passes goes on over it as over any live
version, and `sm1::read_latest` returns it. Errors as
`sm1::insert`'s.

### int sm1::insert_tombstone(sm1::session_t* session, uint64_t storeid, std::string_view key)

`sm1::insert` of a plain tombstone: where no row is live, over a
sealed tombstone too, with `sm1::insert`'s checks. The Column
Store puts one over a seal's tombstone, for a transaction whose
snapshot is older than the seal and still reads the row under it
([`../COLSTORE.md`](../COLSTORE.md) §9). It is one write, so the
running statement changes the row once. A reader sees it, and a
later write meets it, as `sm1::erase`'s tombstone. Errors as
`sm1::insert`'s.

### bool sm1::wrote_over_moved_in(sm1::session_t* session)

Whether a write of the session that succeeded, of any store, since
the last call or since its transaction began, went over a moved-in
version that its snapshot does not see: the row was elsewhere for
the snapshot, where the caller may hide it from the transaction's
own reads ([`../COLSTORE.md`](../COLSTORE.md) §9). The call clears
it, so a later write of TOAST chunks does not hide it.

---

## Bulk load API

A load fills an empty store without a write a key
([`../BULKLOAD.md`](../BULKLOAD.md#5-file-mode) §5, file mode).
Its keys are written to
sorted files and handed to RocksDB whole when the load is
closed, past the log, the memtable and the compactions. A
load that ends under `options_t::load_small_bytes` is written
as one batch instead. Either way the keys are the
transaction's own versions: no other transaction sees them
until it commits, and an abort leaves none.

- **The store is empty, and the caller keeps every other
  transaction out of it**, readers too, from before the load
  opens until the transaction ends: sm3 holds the table's
  lock exclusive. sm1 checks only that the store holds no
  key (`sm1::store_empty`). A load takes no lock and no latch
  and reads nothing from the store. A key is new if no other
  key of the load equals it. While a load is open, the
  transaction's other writes to that store are refused with
  `SM_ERR_INVALID`.
- **Keys go in by stream.** A stream's keys are a range of the
  store that no other stream's fall in. One declared ascending
  is given its keys in order and written straight to a file;
  any other is sorted, in memory up to
  `options_t::load_sort_bytes`, then in runs on disk that the
  close merges.
- **While a load is open its transaction cannot commit**,
  prepare, set a savepoint or roll back to one: a load is
  whole. After the close it can prepare. A rollback after the
  close to a savepoint set before the load empties the store,
  which held nothing else.
- **An abort of any kind ends an open load**, deletes its
  files and frees it.
- **A load's files are temporary files**: the sorted files and
  the sort's runs are written under
  `{homedir}/base/pgsql_tmp/sm/load`, whatever the store, and a
  database's own directory holds nothing of a load that is not
  closed. RocksDB links them into the database at the close,
  or copies them if that directory is on another filesystem.
  `sm1::attach` empties the temporary instance, so it removes
  what a crash left.

### int sm1::load_open(sm1::session_t* session, uint64_t storeid, sm1::loader_t*& out)

Open a load into `storeid`. Fails with `SM_ERR_INVALID` if the
store holds a key already, or the transaction has a load open;
`SM_ERR_READONLY` in a read-only transaction, unless the store
is temporary.

### int sm1::store_empty(sm1::session_t* session, uint64_t storeid, bool& empty)

Whether `storeid` holds no key at all: no version of any kind,
live, dead or deleted, of any transaction. It is what
`load_open` requires, asked without opening anything; without
a lock on the store the answer may change at once.

Errors: `SM_ERR_NOTFOUND`, `SM_ERR_NOTRANS`,
`SM_ERR_PREPARED`, `SM_ERR_IO`.

### int sm1::load_stream(sm1::loader_t* loader, bool ascending, size_t& stream, bool chained = false)

Declare a stream; they are numbered from 0 in the order
declared. With `ascending`, every key put to it must be
greater than the one before. With `chained`, its keys are the
store's chained keys (`sm1::chain_insert`), which a chained
store alone has (`SM_ERR_INVALID`).

### int sm1::load_put(sm1::loader_t* loader, size_t stream, std::string_view key, std::string_view value)

Put a key and its value into a stream. A key equal to another
of the load fails with `SM_ERR_DUPKEY`, here in an ascending
stream and at the close in any other; a key out of order in an
ascending stream fails with `SM_ERR_INVALID`. After a failure
the transaction is to be aborted.

### int sm1::load_close(sm1::loader_t* loader)

Sort and merge what is left, check that no two keys are equal
and no two streams overlap (`SM_ERR_INVALID`), and put every
key into the store at once. The loader is freed whatever the
call returns. The transaction then reads what it loaded, and
is still to commit; after a failure the store holds nothing of
the load, and the transaction may go on.

## Read API

Reads never block and never take locks; `sm1::lock_row` is how a
caller takes one deliberately. They cannot return
`SM_ERR_CONFLICT` or `SM_ERR_DEADLOCK`. Under
`sm1::xctlevel_t::serializable` a read is recorded, and may
contribute to an `SM_ERR_SERIALIZATION` failure later, at
commit.

### int sm1::read(sm1::session_t* session, uint64_t storeid, std::string_view key, std::string_view& data)

Read one key.

Returns **0** if the key exists — `data` then views the
value, subject to the lifetime rules above. Returns **1** if
the key does not exist, leaving `data` empty; this is not an
error and does not set the error state. Returns **-1** on
error, also leaving `data` empty.

Errors: `SM_ERR_NOTFOUND` (the *store* does not exist —
a missing key returns 1, not an error), `SM_ERR_NOTRANS`,
`SM_ERR_PREPARED`, `SM_ERR_INVALID`, `SM_ERR_CORRUPT`,
`SM_ERR_IO`.

### int sm1::read_latest(sm1::session_t* session, uint64_t storeid, std::string_view key, std::string_view& data)

Read the newest committed version of one key, ignoring the
snapshot. Returns as `sm1::read` does: **0** found, **1** no
such key (or deleted), **-1** on error.

It exists for `sm1::xctlevel_t::read_committed`. Above it, it
reads only a newest version that is the transaction's own,
which its snapshot cannot hide and no other writer can change,
as an insert's arbiter reads a key its own statement took. It
needs a row lock the transaction already holds on the key: the
one a write that failed with `SM_ERR_UPDATED` left behind, or
one taken with `sm1::lock_row`. A write of the key by the
transaction, still in effect, does as well, since every other
writer waits for it. That is what keeps the version from
changing before commit. Above read committed with no version
of its own, or with neither, it fails with `SM_ERR_INVALID`.

Under an exclusive lock the call also lets the next write of
this key go ahead, once. Under a shared lock it reads but
lets nothing through, since a shared holder cannot write
without upgrading. The write clears the permission, so a
second write after a savepoint rollback needs a fresh read.

Typical use, for `UPDATE ... WHERE`:

```cpp
rc = sm1::update(s, store, key, newval);
if (rc != 0 && sm1::errnum() == sm1::SM_ERR_UPDATED) {
    std::string_view data;
    sm1::read_latest(s, store, key, data);
    /* re-check the WHERE clause; recompute newval from data */
    rc = sm1::update(s, store, key, newval);
}
```

Errors: `SM_ERR_NOTFOUND` (the *store* does not exist),
`SM_ERR_NOTRANS`, `SM_ERR_PREPARED`, `SM_ERR_INVALID`
(above READ COMMITTED with no version of the transaction's
own, or neither a lock held nor a write of the key),
`SM_ERR_MOVED` (the newest version is a move's tombstone,
`sm1::erase_moved`), `SM_ERR_CORRUPT`, `SM_ERR_IO`.

### Raw pins

A read into a raw pin hands out the row without copying it: the
pin keeps the iterator that found it, and the row's bytes stay
where RocksDB has them
([`../ROWSTORE.md`](../ROWSTORE.md#63-the-raw-pin) §6.3). The
caller owns
the pin: it makes it with `sm1::rawpin_new`, keeps it where it
likes, and frees it with `sm1::rawpin_free`. sm1 keeps no list of
them; sm3 keeps the pool, the refs and their generations that its
clients use
([`../ROWSTORE.md`](../ROWSTORE.md#64-the-pin-and-its-ref) §6.4).
The row stays valid until
the pin is emptied, which happens at the first of:

- the next read or write into the same pin;
- `sm1::unpin(pin)`;
- `sm1::rawpin_free(pin)`.

Nothing else empties it: not the end of the transaction, a
rollback to a savepoint, nor the drop of the row's store,
whose column family's data RocksDB keeps while an iterator
holds it. A point read's iterator holds no RocksDB snapshot,
so a pin left past its transaction holds memory, not a view.
Every raw pin is emptied before its database closes, since
RocksDB closes none with an iterator open.

The lent forms of `sm1::read` and `sm1::read_latest` above,
and a write's old row with no pin, use a raw pin the session
keeps, which the next of them reuses, and which the end of
the transaction and the session's close empty.

### int sm1::read(sm1::session_t* session, uint64_t storeid, std::string_view key, sm1::rawpin_t* pin, std::string_view& data)

### int sm1::read_latest(sm1::session_t* session, uint64_t storeid, std::string_view key, sm1::rawpin_t* pin, std::string_view& data)

Read as the forms without `pin` do, into the raw pin, which
lets go of the row it held first. On **0** `data` views the
pin's row; on **1** or **-1** the pin is empty and `data` is
empty. Errors as the forms without `pin`.

### sm1::rawpin_t* sm1::rawpin_new()

Make an empty raw pin, or return `NULL` with `SM_ERR_NOMEM`.

### void sm1::rawpin_free(sm1::rawpin_t* pin)

Empty `pin`, then free it. A `NULL` pin is a no-op.

### void sm1::unpin(sm1::rawpin_t* pin)

Let go of the row `pin` holds, if any; it is then empty.
Unpinning an empty pin, or `NULL`, does nothing.

### int sm1::scan(sm1::session_t* session, uint64_t storeid, const char* skey, size_t sklen, int skey_inclusive, const char* ekey, size_t eklen, int ekey_inclusive, sm1::scan_t*& out)

Open a cursor over the keys of `storeid` in ascending
bytewise order, from `skey` to `ekey`.

- `skey == NULL` starts at the first key; `sklen` and
  `skey_inclusive` are then ignored.
- `ekey == NULL` runs to the last key; `eklen` and
  `ekey_inclusive` are then ignored.
- The `*_inclusive` flags say whether a key exactly equal
  to the bound is returned.
- An empty range is legal and yields no rows.

Both bounds are required (rather than only a start key)
because under `sm1::xctlevel_t::serializable` the range is the
predicate that is tracked for conflicts. Scanning to the
end of the store and discarding rows in the caller
records a far larger predicate and causes needless
serialization failures.

Scanning is **forward only**. Descending iteration is not
supported, and is not a planned addition: no index serves a
backward scan ([`SM1_OBJECTIVE.md`](SM1_OBJECTIVE.md)). A caller
that needs
descending order builds it into the key, inverted key bytes
scanned forward, rather than keeping a mirror store for the
other direction
([`../PGFORK.md`](../PGFORK.md#5-the-one-conflict-with-a-decision-already-made)
§5).

The cursor's view is fixed at this call (see "Isolation and
visibility semantics", point 3). Its snapshot also pins
storage reclamation, so a cursor left open indefinitely
prevents space from being reclaimed; close cursors
promptly.

The cursor is owned by the session, must be used only from
the thread using that session, and is invalidated by
`sm1::commit`, `sm1::abort`, and `sm1::closedb`. An
`sm1::rollback` to a savepoint older than it closes it: it then
fails each read, and `sm1::scanend` frees it. Multiple cursors
may be open on one session at once.

Returns 0 with the cursor in `out`, or -1 on error:
`SM_ERR_NOTFOUND` (no such store), `SM_ERR_NOTRANS`,
`SM_ERR_PREPARED`, `SM_ERR_INVALID`, `SM_ERR_NOMEM`,
`SM_ERR_IO`.

### int sm1::scannxt(sm1::scan_t* scan, std::string_view& key, std::string_view& data)

Advance to the next row.

Returns **0** if a row was produced — `key` and `data` then
view it, valid until the next call on this cursor. Returns
**1** at end of range, leaving both empty; this is not an
error and does not set the error state. Returns **-1** on
error, also leaving both empty.

Once it has returned 1 or -1, further calls on the cursor
return the same thing.

Errors: `SM_ERR_CORRUPT`, `SM_ERR_IO`.

### int sm1::scan_seek(sm1::scan_t* scan, std::string_view key, int inclusive)

Move an open cursor to `key`, so the next `sm1::scannxt`
returns from there. This is how a caller probes a store
repeatedly — an index nested-loop join, an IN-list, a skip
scan — without closing and reopening a cursor per probe.

`inclusive` says whether a row at `key` itself is returned.

The cursor keeps its snapshot and its view, so a reposition
does **not** see writes made since `sm1::scan`, and it keeps
its bounds: it returns rows only from the range `sm1::scan`
was given.

Seeking moves **forward only**. A key before the last one
the cursor read fails with `SM_ERR_INVALID`, as does a key
below the scan's start key. A key past the scan's end key
is allowed and leaves the cursor at its end, where
`sm1::scannxt` returns 1.

Under `sm1::xctlevel_t::serializable` the keys skipped over still
count as read: the cursor's predicate covers its start key
through the furthest key it reached, gaps included. That is
an over-approximation, so it can only cause a serialization
failure that was not strictly necessary, never miss one.

Errors: `SM_ERR_INVALID` (a backward seek, a key below the
start key, or a cursor that already failed).

### void sm1::scanend(sm1::scan_t* scan)

Close a cursor and release its resources, including the
snapshot it was pinning. Passing NULL is a no-op.

Under `sm1::xctlevel_t::serializable`, this is where the range
the cursor actually traversed is registered for conflict
tracking. A cursor abandoned early registers the shorter
range it really read, which is both correct and tighter
than the requested range — so closing early is preferable
to draining a scan whose rows are not needed.

A transaction's end closes its cursors: each read then fails with
`SM_ERR_SCANCLOSED`. It frees none. The session's next
`sm1::begin` and its close free those nobody ended, so call
`sm1::scanend` before the next `sm1::begin`.

`scan` is invalid after this call. Closing a cursor never
fails, which is why it returns nothing: a caller has no
useful recovery from a failure to release resources.

### bool sm1::scan_rolled_back(const sm1::scan_t* scan)

Whether a rollback to a savepoint set before the cursor
opened has closed it: its last row is then gone, and it reads
no more. sm3 asks it after a rollback, to make the refs to
such a cursor's row stale
([`../ROWSTORE.md`](../ROWSTORE.md#69-when-a-pin-is-released)
§6.9).

### int sm1::scan_usable(const sm1::scan_t* scan)

Returns 0 if the cursor can still move and read, at its end or
not. Otherwise it returns -1, with the error that
`sm1::scan_seek` gives:

- `SM_ERR_SCANCLOSED`: a rollback or the transaction's end closed
  the cursor.
- `SM_ERR_DOOMED`: the transaction can only be aborted.
- `SM_ERR_INVALID`: the cursor failed.

sm2 asks it before it answers an index cursor's seek by itself.

## Chained keys API

Chained keys ([`../ROWSTORE.md`](../ROWSTORE.md)) are kept in a
store
`sm1::mkstore` made chained. A chained key keeps its newest
version under the plain key and the older ones chained behind
it, so a read is a Get, and one that does not see the newest
follows the chain. Its keys are apart from the store's
versioned ones: a chained key and a versioned key of the same
bytes are two keys.

Each call is the call of its name without `chain_`, with the
same checks, conflicts, waits and errors (`sm1::insert`,
`sm1::insert_new`, `sm1::update`, `sm1::erase`,
`sm1::erase_moved`, `sm1::erase_sealed`, `sm1::insert_sealed`,
`sm1::insert_moved_in`, `sm1::insert_tombstone`, `sm1::read`,
`sm1::read_latest`,
`sm1::lock_row` and `sm1::trylock_row`), and
`SM_ERR_INVALID` besides on a store that is not chained. An
abort leaves its versions for readers to pass and GC to
remove; a rollback to a savepoint puts the chain back.

```cpp
int chain_insert(session_t* session, uint64_t storeid,
                 std::string_view key, std::string_view data,
                 const std::vector<put_t>* entries = nullptr);
int chain_insert_new(session_t* session, uint64_t storeid,
                     std::string_view key, std::string_view data,
                     const std::vector<put_t>* entries = nullptr);
int chain_update(session_t* session, uint64_t storeid,
                 std::string_view key, std::string_view data,
                 key_kept_fn kept = nullptr, void* ctx = nullptr);
int chain_update(session_t* session, uint64_t storeid,
                 std::string_view key, std::string_view data,
                 rawpin_t* pin, std::string_view& old,
                 key_kept_fn kept = nullptr, void* ctx = nullptr);
int chain_erase(session_t* session, uint64_t storeid,
                std::string_view key);
int chain_erase(session_t* session, uint64_t storeid,
                std::string_view key, rawpin_t* pin,
                std::string_view& old);
int chain_erase_moved(session_t* session, uint64_t storeid,
                      std::string_view key, rawpin_t* pin,
                      std::string_view& old);
int chain_erase_sealed(session_t* session, uint64_t storeid,
                       std::string_view key, rawpin_t* pin,
                       std::string_view& old);
int chain_insert_sealed(session_t* session, uint64_t storeid,
                        std::string_view key, std::string_view data);
int chain_insert_moved_in(session_t* session, uint64_t storeid,
                          std::string_view key, std::string_view data);
int chain_insert_tombstone(session_t* session, uint64_t storeid,
                           std::string_view key);
int chain_read(session_t* session, uint64_t storeid,
               std::string_view key, rawpin_t* pin,
               std::string_view& data);
int chain_read(session_t* session, uint64_t storeid,
               std::string_view key, std::string_view& data);
int chain_read_latest(session_t* session, uint64_t storeid,
                      std::string_view key, std::string_view& data);
int chain_read_latest(session_t* session, uint64_t storeid,
                      std::string_view key, rawpin_t* pin,
                      std::string_view& data);
int chain_read_batch(session_t* session, uint64_t storeid,
                     const std::string_view* keys, size_t n,
                     rawpin_t** pins, std::string_view* data, int* rc,
                     batch_iter_t* iter = nullptr);
int chain_lock_row(session_t* session, uint64_t storeid,
                   std::string_view key, lockmode_t mode,
                   bool as_read = false, uint16_t kind = 0);
int chain_trylock_row(session_t* session, uint64_t storeid,
                      std::string_view key, lockmode_t mode,
                      bool as_read = false, uint16_t kind = 0);
```

`entries` are versioned keys to write with the new row, in one
WriteBatch: an index's entries, for example
([`../INSERT_BATCH_PLAN.md`](../INSERT_BATCH_PLAN.md)). An
`sm1::put_t` holds the `storeid`, the `key` and the `value`.

- The store is one of the row's database. It may be the row's
  own.
- The value is at most `sm1::max_datalen` bytes.
- The insert checks no entry for a duplicate. Each key must be
  free whenever the row's key is, as the key of a non-unique
  index's entry is: it ends with the row's key.
- Only the row's writer may write the key, and no one may lock
  it.

`kept` says whether an update keeps the row's key
([`../LOCKMGR.md`](../LOCKMGR.md) §1.13). It gets `ctx`, the
tuple the update replaces and the new tuple. It returns true if
no key column changes, and false if in doubt.

- An update that keeps the key is written in NKU. It does not
  wait for a KS lock.
- With no `kept`, each update is X.
- `kept` runs under the key's latch, so it must not call sm1.
  It is `noexcept`.

`sm1::chain_read_batch` is `sm1::chain_read` of `n` keys in one
call ([`../ROWSTORE.md`](../ROWSTORE.md)): key `i`'s row into
`pins[i]` and
`data[i]`, `rc[i]` 0, or `rc[i]` 1 if the read sees none, its
pin then empty. The keys' newest versions are read together,
in RocksDB's MultiGet, in any order; each key is checked,
takes its SIREAD entry and is resolved as a single read of it
is. Keys in ascending order are read by one iterator: `iter`'s,
if given, brought up to date, or one made and kept in `iter`. A
batch whose keys are too far apart to step between marks
`iter`, and its later batches of the store are read by MultiGet
alone. Returns 0, or -1 on an error, the rows then undefined.

### sm1::batch_iter_t* sm1::batch_iter_new(bool scattered = false)

A batch read's iterator, which the caller keeps from one
`sm1::chain_read_batch` to the next, as a cursor reads its rows
in batches ([`../ROWSTORE.md`](../ROWSTORE.md) §7.2). It holds no
RocksDB iterator yet. With `scattered`, the caller says its keys
are far apart in the store, as an uncorrelated index's rows are:
every batch is read by MultiGet alone, and `iter` never holds
an iterator.

The caller makes it, keeps it and frees it. sm1 lets go of the
RocksDB iterator it holds at the end of the transaction, at a
rollback to a savepoint, and as the session closes. So an
unfreed `batch_iter_t` holds no RocksDB files.

### void sm1::batch_iter_free(sm1::batch_iter_t* iter)

Let go of `iter`'s RocksDB iterator, then free `iter`. A
`nullptr` is a no-op.

### bool sm1::batch_iter_held(const sm1::batch_iter_t* iter)

Whether `iter` holds a RocksDB iterator now. For tests.

### int sm1::store_chained(sm1::session_t* session, uint64_t storeid, bool& out)

Whether `storeid` was made chained (`sm1::mkstore`), in `out`:
fixed when the store is made, so read with no transaction.

Errors: `SM_ERR_INVALID`, `SM_ERR_NOTFOUND`.

### int sm1::chain_approxsize(sm1::session_t* session, uint64_t storeid, const char* lo, size_t lolen, const char* hi, size_t hilen, uint64_t& disk, uint64_t& mem, bool old = false, uint64_t* raw = nullptr)

`sm1::approxsize` of a chained store's chained keys in
[`lo`, `hi`): their newest versions alone; with `old`, the
store's older versions too, which no key range divides.

### int sm1::chain_scan(sm1::session_t* session, uint64_t storeid, const char* skey, size_t sklen, int skey_inclusive, const char* ekey, size_t eklen, int ekey_inclusive, sm1::scan_t*& out)

`sm1::scan` over a chained store's chained keys: the same
bounds, view, SIREAD range and forward-only order, and the
same `sm1::scannxt`, `sm1::scan_seek` and `sm1::scanend`. A
key whose newest version the cursor does not see is handed
out as the version it does, read from the chain as the store
stood when the cursor opened.

### int sm1::read_settled(sm1::session_t* session, uint64_t storeid, std::string_view key, sm1::rawpin_t* pin, std::string_view& data)

The newest version of `key`, whether or not the snapshot sees it,
as vacuum judges a tree's entry by its row
([`../BTREEINDEX.md`](../BTREEINDEX.md)
§9): 0 with its row in `pin` and `data`, or 1 if it is gone, when
the version is settled, committed at or below the GC watermark; 2
when it is not: written by a transaction still running, this one
included, or committed past the watermark. A chained store's key
is read as `sm1::chain_read` reads one. It locks nothing and
waits for no one.

### int sm1::read_settled_versioned(sm1::session_t* session, uint64_t storeid, std::string_view key, sm1::rawpin_t* pin, std::string_view& data)

`sm1::read_settled` of a key written by `sm1::insert` in any
store, a chained one too: a TOAST chunk's, which is versioned in
every store.

### void sm1::set_no_transaction(sm1::session_t* session)

Lets `session` call `sm1::read_settled`,
`sm1::read_settled_versioned`, `sm1::pin_page`,
`sm1::page_enter` and `sm1::page_write` with no transaction, for
good: a background btree reaper's session
([`../BTREEINDEX.md`](../BTREEINDEX.md#9-reaping-vacuum-and-the-btree-reaper)
§9). It
judges a row by its newest version, so it needs no snapshot and
holds no watermark back. Every other call still needs a
transaction.

### uint64_t sm1::gc_watermark(sm1::session_t* session)

The GC watermark of the session's database: the oldest snapshot
still registered, or everything published if none.

### int64_t sm1::row_reap_pass(sm1::session_t* session, const std::atomic<bool>* stop = nullptr)

One pass of the row reaper over the session's database
([`../GC.md`](../GC.md#135-reaping-by-the-reapers-threads)
§13.5). It takes the chained keys readers queued: a reader queues
a key whose CURR version it sees committed with an older version
behind it. For each key whose CURR is now settled, at or below
the watermark read once for the pass, it deletes the OLD entries
of the chain and writes CURR again with no `prev`. A key not
settled, gone, or changed is skipped, and a later read queues it
again. `stop`, if given and set, ends the pass after the key it is
on. It needs no transaction: the reapers' threads run it on a
session of their pass.

Returns the keys reaped, or -1 on an error, which drops the rest
of the batch.

### size_t sm1::row_reaps_pending(sm1::env_t* env, std::string_view dbname)

The keys queued for the row reaper of database `dbname`, read with
no session, so that asking never keeps a database open: 0 if the
database is not open.

### int sm1::read_newest(sm1::session_t* session, uint64_t storeid, std::string_view key, sm1::rawpin_t* pin, std::string_view& data, uint64_t& writer)

The newest version of `key`, past the snapshot, as a unique
tree checks a key against the rows its equal entries name
([`../BTREEINDEX.md`](../BTREEINDEX.md#7-uniqueness) §7): 0 with
its row in `pin` and `data`,
committed or this transaction's own; 1 if it is gone; 2 if
another transaction still running wrote it, `writer` set to
it. Locks nothing.

### int sm1::read_unseen(sm1::session_t* session, uint64_t storeid, std::string_view key, std::string& data)

The newest live version of a versioned `key` that another
transaction committed after the snapshot, whatever erased it
since: 0 with its row copied into `data`, or 1 if there is none.
It is for a key that is written once and then only erased, as a
chunk of a value out of line
([`../ROWSTORE.md`](../ROWSTORE.md#55-reads-past-the-snapshot)
§5.5). Locks nothing.

### int sm1::wait_writer(sm1::session_t* session, uint64_t writer)

Wait until `writer`, which `sm1::read_newest` named, ends, or
rolls back to a savepoint, as a write waits for a row's
uncommitted version: cut short as every wait is, and in the
deadlock check. The caller reads the key again after.

### int sm1::ssi_read_range(sm1::session_t* session, uint64_t storeid, const char* lo, size_t lolen, int lo_inclusive, const char* hi, size_t hilen, int hi_inclusive)

Under serializable, an SIREAD on a range of keys no scan of
sm1's reads: a tree's entries, read through its pages
([`../BTREEINDEX.md`](../BTREEINDEX.md#13-cases) §13). A
concurrent write of a key in it, a
version's or `sm1::ssi_write_key`'s, makes an rw-edge, as a
scan's range does. It is not narrowed. Below serializable,
nothing.

### int sm1::ssi_write_key(sm1::session_t* session, uint64_t storeid, std::string_view key)

Under serializable, a write of a key that is no version: a
tree's entry. An rw-edge from every concurrent reader whose
SIREAD covers it. Below serializable, nothing.

## File set API

A file set is a group of immutable files, named by a versioned
key of a store: a row group's id, `rg_id`, and its version,
`ver`, 0 to `fileset_last_ver` (3)
([`../COLSTORE.md`](../COLSTORE.md#45-file-sets) §4.5). Its
files are under the store's RocksDB directory, at
`colstore/<storeid>/<rg_id % 64>/<rg_id / 16384>/<rg_id>.<ver>.<name>`:
64 directories, each with one subdirectory for each 16,384 row
groups. The caller writes the files, then puts the key, in one
transaction; the key's versions decide which snapshots see the
files. A `(rg_id, ver)` is used once: the caller draws `rg_id`
from a sequence of its own. A `ver` past 3 is `SM_ERR_INVALID`.

- An abort, or a rollback to a savepoint set before a file was
  written, unlinks the file.
- GC deletes the files once no snapshot sees the key: when the
  put is dead, or when the erase is at or below the watermark
  ([`../GC.md`](../GC.md) §6.1).
- The open of a database deletes the files no committed or
  prepared version of their key names.
- A drop of the store removes its directory.

### int sm1::fileset_write(sm1::session_t* session, uint64_t storeid, uint64_t rg_id, uint32_t ver, std::string_view name, std::string_view bytes)

Write one file, `name`, of file set `(rg_id, ver)`, and make it
durable:
the file and its directory are fsynced, and a directory made for
it too. A file is written once: an existing one fails with
`SM_ERR_IO`. `name` is letters, digits, `.` and `_`, at most 64
bytes. Errors: `SM_ERR_NOTFOUND` (store), `SM_ERR_INVALID`,
`SM_ERR_IO`, `SM_ERR_DISKFULL`, `SM_ERR_NOTRANS`,
`SM_ERR_PREPARED`.

### int sm1::fileset_read(sm1::session_t* session, uint64_t storeid, uint64_t rg_id, uint32_t ver, std::string_view name, uint64_t offset, uint64_t length, std::string& out)

Read `length` bytes from `offset` of a file of file set
`(rg_id, ver)`
into `out`; `UINT64_MAX` reads to the end. A missing or short
file is `SM_ERR_CORRUPT`: a visible key names it. Errors:
`SM_ERR_NOTFOUND` (store), `SM_ERR_CORRUPT`, `SM_ERR_IO`,
`SM_ERR_INVALID`, `SM_ERR_NOTRANS`, `SM_ERR_PREPARED`.

### int sm1::fileset_put(sm1::session_t* session, uint64_t storeid, uint64_t rg_id, uint32_t ver, std::string_view payload)

Put the key of file set `(rg_id, ver)`, with `payload`, once its
files are written. It is new, so nothing is read. A rollback to a
savepoint set before it erases it. Errors: `SM_ERR_NOTFOUND`
(store), `SM_ERR_INVALID`, `SM_ERR_NOTRANS`, `SM_ERR_PREPARED`,
`SM_ERR_READONLY`.

### int sm1::fileset_erase(sm1::session_t* session, uint64_t storeid, uint64_t rg_id, uint32_t ver)

Erase the key of file set `(rg_id, ver)`. A writer of it in
flight is waited for. Above READ COMMITTED, a commit of it after the
snapshot fails with `SM_ERR_CONFLICT`, retryable. Errors:
`SM_ERR_NOTFOUND` (store, or no live file set), `SM_ERR_CONFLICT`,
`SM_ERR_DEADLOCK`, `SM_ERR_NOTRANS`, `SM_ERR_PREPARED`,
`SM_ERR_READONLY`.

### int sm1::fileset_get(sm1::session_t* session, uint64_t storeid, uint64_t rg_id, uint32_t ver, std::string& payload)

The file set `(rg_id, ver)`, if the transaction sees it: its
payload into `payload`. It reads that key alone. It is a read,
as `fileset_list` is. Returns 1 if the transaction sees the set,
0 if not, or -1. Errors: `SM_ERR_NOTFOUND` (store),
`SM_ERR_INVALID` (`ver`), `SM_ERR_CORRUPT`, `SM_ERR_NOTRANS`,
`SM_ERR_PREPARED`.

### int sm1::fileset_list(sm1::session_t* session, uint64_t storeid, std::vector<sm1::fileset_t>& out)

Every file set of `storeid` the transaction sees, in
`(rg_id, ver)` order, as `fileset_t`: its `rg_id`, `ver` and
`payload`. A listing is a read. Under a statement boundary, a
listing that comes first in a statement takes the statement's
snapshot. Errors: `SM_ERR_NOTFOUND` (store),
`SM_ERR_CORRUPT`, `SM_ERR_NOTRANS`, `SM_ERR_PREPARED`.

### int sm1::fileset_open(sm1::session_t* session, uint64_t storeid, sm1::fileset_cursor_t& cursor)

Opens a listing of `storeid` that `fileset_next` reads in
batches. It reads no key, but it is a read, as `fileset_list`
is. The cursor keeps the view of its open: a later write, of
this transaction or another, is not listed. It holds nothing
of the database, and is not closed. It is good for its
transaction alone. Errors: `SM_ERR_NOTFOUND` (store),
`SM_ERR_NOTRANS`, `SM_ERR_PREPARED`.

### int sm1::fileset_next(sm1::session_t* session, sm1::fileset_cursor_t& cursor, size_t max_sets, size_t max_bytes, std::vector<sm1::fileset_t>& out)

The next file sets of `cursor`, in `(rg_id, ver)` order, in
place of what `out` held; none at the end. A batch ends at
`max_sets` file sets, or at the one whose payload takes the
batch to `max_bytes`. Errors: as `fileset_list`.

---

## Page API

Pages ([`../BTREEINDEX.md`](../BTREEINDEX.md#2-decisions) §2):
keys of a store the level above
lays out as B+tree pages, apart from its versions and none of a
transaction's. A page is written outside every transaction, in
one RocksDB write batch that commits when it is made, whatever
the caller's transaction then does, and read as it is, through
the environment's buffer pool ([`../BUFMGR.md`](../BUFMGR.md)),
which every
session shares. Its key is the caller's, at most
`sm1::page_key_max` bytes, under the class byte `0x04`
([`../DBMGR.md`](../DBMGR.md#62-key-classes) §6.2), so no scan,
read or write of versions meets
it; the GC filter keeps it as it is. Its bytes are at most
`sm1::page_size`. Each call needs an active transaction (unless
`sm1::set_no_transaction` is set), only to name the store.

A pin is a latch, shared or exclusive, held only as long as a
latch is. A frame is never dirty: a page's writer pins it
exclusive, writes to RocksDB, then copies the page in, which
cannot fail, so an error leaves every frame equal to RocksDB's.
A miss holds its frame exclusive through its read, so no write
passes it.

### int sm1::pin_page(sm1::session_t* session, uint64_t storeid, std::string_view key, sm1::page_mode_t mode, unsigned flags, sm1::page_t*& out, std::string_view& bytes)

Pin the page at `key`, `sm1::page_mode_t::sh` or `ex`: 0 with it
in `out` and its bytes in `bytes`, valid until
`sm1::unpin_page(session, out)`; 1 if there is none. `flags`:
`sm1::page_inner`, which the clock ages after other pages, and
`sm1::page_no_read`, with `ex` alone, for a new page: a page not
in the pool is not read, and its frame goes back unused unless
it is written before it is unpinned.

Exclusive pins are taken in one order, a level's left before
right and a child before its parent, so none wait on each other
in a cycle. A thread may pin a page shared again, but no other
second pin of a page is allowed. A wait may be interrupted.

Errors: `SM_ERR_INVALID` (store 0, a key too long),
`SM_ERR_NOTFOUND`, `SM_ERR_NOTRANS`, `SM_ERR_PREPARED`,
`SM_ERR_IO`, `SM_ERR_CORRUPT` (a page past `sm1::page_size`),
`SM_ERR_INTERRUPTED`.

### int sm1::page_enter(sm1::session_t* session, uint64_t storeid, const sm1::page_store_t*& out)

Make `sm1::pin_page`'s checks of a transaction and a store once,
for many pins, as a tree's descent does: 0 with the store's
handle in `out`, good until the session's next call that is no
pin of a page. A second `sm1::pin_page` takes `storeid` and that
handle, and makes no check of its own.

### void sm1::unpin_page(sm1::session_t* session, sm1::page_t* page)

Release a page `sm1::pin_page` pinned; `nullptr` is a no-op.

### bool sm1::page_cached(sm1::session_t* session, uint64_t storeid, std::string_view key)

Whether the page at `key` is in the pool: for tests.

### size_t sm1::pages_exclusive(sm1::session_t* session)

The pages pinned exclusive now, by anyone: for tests.

### int sm1::page_write(sm1::session_t* session, uint64_t storeid, const std::vector<sm1::page_put_t>& puts)

Write `puts` at once, each a page pinned exclusive, its key, and
its bytes or `erase`: in RocksDB's WAL, unsynced, as a later
commit's sync covers it, and never logged in the temporary
instance. Once RocksDB has them each page is copied into its
frame; on an error every frame is as it was.

### int sm1::page_approxsize(sm1::session_t* session, uint64_t storeid, std::string_view prefix, uint64_t& disk, uint64_t& mem)

The bytes of the pages whose keys start with `prefix`,
RocksDB's estimate, in its sorted files and in its memtables
apart: a tree's size, for the planner's statistics.

### int sm1::page_drop(sm1::session_t* session, uint64_t storeid, std::string_view prefix)

Remove every page whose key starts with `prefix`, with a range
delete, and empty each one's frame, waiting out its pins: how a
tree goes, when one is made under its relid and when DROP INDEX
of one commits. With no such page it does nothing. It may be made
with no transaction active, from an `sm1::on_commit` function:
the store is then taken as the database has it, and a store gone
is no error. It is then work on the store
(`sm1::store_work_begin`), and does nothing if a transaction that
drops the store holds its X.

### int sm1::keys_drop(sm1::session_t* session, uint64_t storeid, std::string_view prefix)

Remove every version of every key that starts with `prefix`, for
good, with a range delete: how the entries of a dropped LSM index
go. Chained keys and pages stay. It is outside every transaction
and every snapshot, so the caller must see to it that no
transaction uses such a key, now or later. The prefix may have
any length, and a key shorter than it stays. It is made from an
`sm1::on_commit` function, and in a transaction it is
`SM_ERR_INTRANS`. It is work on the store, as `sm1::page_drop` is
outside one. With no such key it writes nothing. It is not
synced: a crash before a later commit's sync can leave the keys.

## Build

### const char* sm1::build_flags()

The compiler flags this level was built with, its Makefile's
`OPTFLAGS` and `ARCH_FLAGS`: `"-O1 -g"` for a debug build or
`"-O3 -DNDEBUG"` for a release build (plus `-march=x86-64-v3`
on x86-64).

---

## Divergences from the earlier sketch

These changes were made against the earlier sketch.
Each is a decision, not a detail, and
[`../ROWSTORE.md`](../ROWSTORE.md#58-the-shape-of-the-read-calls)
§5.8 and
§12.1 should be reconciled with the ones marked (D).

They were made while the API was C. The conversion to C++
that followed replaced some of their shapes — the string list,
`malloc`'d arrays, and pointer-and-length pairs — with those
under "Conventions" above; the names below are the current
ones.

1. **`sm1::errnum_t` became reachable, and both accessors are
   now functions.** (D) The old file exposed no way to read
   the code, only a message string, and callers cannot
   implement the retry contract without a machine-readable
   one. The names are unchanged, but `sm1::errnum` and
   `sm1::errmsg` are now calls rather than the old
   `extern thread_local int` / `char[200]` globals.
   Exported thread-local *data* is a poor fit for a C ABI:
   it needs `__declspec(dllimport)` on the consumer side on
   Windows, can fail to `dlopen` under the initial-exec TLS
   model, freezes the 200-byte buffer size into the ABI, is
   writable by the caller, and is unreachable through
   `dlsym` and other FFI. A call also lets the message be
   formatted only when someone asks for it, which matters
   because serialization failures here are a normal
   outcome rather than a rare one. glibc exposes `errno`
   as a function for the same reasons.
2. **Return convention repaired.** The old file promised
   0/-1 everywhere, then documented `sm1::rmdb` as returning
   true/false, and had two calls that need three outcomes.
3. **`sm1::read`/`sm1::scannxt` use a tri-state return**
   rather than [`SM1_DESIGN.md`](SM1_DESIGN.md)'s separate `int*
   found`. One
   idiom for "no row" across both calls. (D)
4. **The `schema` parameter is gone** from the read calls.
   No such concept exists anywhere else in the API.
5. **Lengths are `size_t`,** and every byte-string
   parameter has one. The old `sm1::read`/`sm1::scan` had none
   at all and could not carry binary keys or values. (D)
6. **2PC entry points added** — `gid` on `sm1::prepare`, plus
   `sm1::list_prepared` / `sm1::free_prepared` /
   `sm1::commit_prepared` / `sm1::abort_prepared`. Without
   them a prepared transaction that survives a restart is
   unreachable forever.
7. **`sm1::options_t` added.**
   [`../DBMGR.md`](../DBMGR.md#10-configuration) §10 specifies
   configuration knobs, including one (`durability_sync`)
   that changes the durability guarantee, and there was no
   surface to set any of them.
8. **`sm1::rollback` takes the depth of the savepoint to
   undo to**, and requires a savepoint there instead of
   silently rolling back to `sm1::begin` when none is set.
   The old behaviour makes one call mean either "undo the
   last few writes" or "undo everything" depending on
   invisible state. `sm1::savepoint` right after `sm1::begin`
   recovers the old capability explicitly. (D)
9. **`sm1::scan` gained an end key** (required for
   serializable predicate tracking) and an inclusivity flag
   for it.
10. **`sm1::scanend` returns void.** A release call that can
    fail gives the caller nothing to do about it. (D)
11. **Types are `sm1_`-prefixed and opaque** —
    `sm1::session_t`, `sm1::scan_t` — rather than occupying the
    global names `session_t` and `scan_t`.
12. **Preconditions, error sets, lifetimes, threading, key
    ordering, and the three surprising isolation
    behaviours are now stated.** They were decided in
    [`SM1_DESIGN.md`](SM1_DESIGN.md) but invisible to a caller reading only the
    API.
13. **A misspelling fixed.** The level was spelled
    `SM1_XCT_READ_COMMITED`; it became `SM1_XCT_READ_COMMITTED`,
    and is now `sm1::xctlevel_t::read_committed`.
14. **Databases are named within an environment.** (D)
    `sm1::attach(homedir)` returns an `sm1::env_t`, and
    `sm1::mkdb`, `sm1::rmdb`, and `sm1::opendb` take an env and a
    single-component `dbname` instead of a `dbpath`. The
    env is thread-safe and separate from the per-thread
    session, so concurrent sessions keep working as
    before. It gives the registry of open
    databases an owner, and a place for resources shared
    across databases. Process exclusion is the caller's:
    one process attaches a `homedir`, so `sm1::rmdb` can see
    every session on its database.
15. **A `dbname` is a name, not a path.** (D) The
    environment keeps a root db, `{homedir}/global/root`,
    mapping each name to the number that names its
    directory under `{homedir}/base`, so a `dbname` may be
    any 1..63 bytes —
    every name PostgreSQL allows. Restricting the
    spelling would have been simpler, but it would have
    made sm reject database names a SQL layer above it
    must accept. Containment no longer rests on the
    spelling: no path is built from a `dbname` at all.
    `sm1::lsdb` comes with it, because the directory names
    stop being readable.
16. **A list of names is a `std::vector<std::string>`.** (D)
    `sm1::lsdb` fills one the caller owns, rather than a
    `char***` with a paired `size_t*`, and `sm1::free_dbs` is
    gone. The count travels with the list, so the two cannot
    disagree, and the list frees itself. An intermediate
    `sm1::strlist_t` handle did the same in C, and went with
    the move to C++.
17. **Preparing a home directory is separate from using
    one.** (D) `sm1::init` creates the structure once and
    returns an `int`; `sm1::attach` / `sm1::detach` bracket a
    process's use of it and replace `sm1::final`. The old
    `sm1::init` did both, which forced it to create `global`
    and `base` when absent — so it could not tell a
    directory that is not an sm home from one that is
    brand new, and a mistyped path became an empty home
    rather than an error. The split is `initdb` against
    starting a server, it leaves `sm1::attach` with no
    creation path at all, and it gives the format version
    somewhere to be written and checked
    (`SM_ERR_VERSION`).
18. **`sm1::detach` takes a `force` flag.** (D) Shutdown
    otherwise has to walk the caller's own list of open
    sessions and close each one before the environment can
    go, which every caller writes identically and which a
    caller winding down after an error may not be able to
    do at all. `force` does not change what closing a
    session means — `sm1::closedb`'s rules apply unchanged, so
    a prepared transaction still survives.
19. **Savepoints nest, and `sm1::forget` releases one.** (D)
    The sketch gave a session one savepoint. A layer that
    wraps each of its own statements in a savepoint cannot
    then offer SQL savepoints to its caller, since the two
    uses collide on the single mark. `sm1::savepoint` now
    returns a depth, `sm1::rollback` takes one, and
    `sm1::forget` is `RELEASE SAVEPOINT`. [`../XCTMGR.md`](../XCTMGR.md#6-savepoints) §6
    has the case that asked for it.

20. **`sm1::lock` added.** (D) Locking a row without writing it
    is how a layer does `SELECT ... FOR UPDATE`, and its
    shared mode is what lets a secondary-index builder wait
    out the writers that cannot yet know the index exists.
    The index build ([`../INDEXBUILD.md`](../INDEXBUILD.md#2-the-protocol) §2) is the case that
    asked for it; it was the only missing primitive whose
    absence made correct behaviour impossible rather than
    merely awkward.

21. **`sm1::scan_seek` added.** (D) Repositioning a cursor is
    what an index nested-loop join, an IN-list, and a skip
    scan all need; without it each probe closes and reopens
    a cursor, and under READ COMMITTED every reopen takes a
    new snapshot as well. [`../ROWSTORE.md`](../ROWSTORE.md#56-a-scan) §5.6.

22. **`sm1::update` and `sm1::erase` return the row they
    replaced.** (D) The write already reads it to check the
    key exists, so a layer maintaining secondary indexes
    would otherwise pay a second seek and a copy for
    something the engine had in hand. [`../ROWSTORE.md`](../ROWSTORE.md#45-the-old-row) §4.5.
