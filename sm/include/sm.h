/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * sm.h -- sm's API: the one entry into the stack, for
 * PostgreSQL to call (DESIGN.md sections 1 and 5). It is C in
 * style and compiled as C++: the standard types in it are
 * std::string and std::vector, which carry owned data, and
 * std::shared_ptr, in sm_tbl_stats (SM_API.md, Conventions).
 *
 * Every call is the sm1, sm2 or sm3 call of the same name with
 * sm_ in front, given a C signature: sm_commit is sm3::commit,
 * which is sm1::commit that also publishes the transaction's DDL.
 * The top level adds no notion of its own: it keeps each
 * database's sm3 catalog, and each session's sm3 session.
 *
 * Conventions that hold throughout:
 *
 *   - A function returning int returns 0 on success and -1 on
 *     error, as the level below does; the code and message are
 *     then read with sm_errnum() and sm_errmsg(). Where the level
 *     below returns 1 for "no row", so does the call here.
 *   - A call that yields a handle hands it back through its last
 *     parameter, sm_attach through its second, set only on success.
 *   - A handle given to a call -- an environment, a session, a
 *     table, a cursor -- must not be NULL: a NULL one is the
 *     caller's error. Some calls check, and fail with
 *     SM_ERR_INVALID; the others do not check.
 *   - Names are NUL-terminated strings; data is a pointer and a
 *     length. Both are read during the call and never retained.
 *   - A row or an index entry handed out points into engine
 *     memory, is not NUL-terminated and must not be freed. How
 *     long it stays valid depends on what handed it out, so that
 *     a caller can use it in place and copy only what it keeps:
 *       - from a cursor (sm_row_scannxt, sm_idx_scannxt), until
 *         the next call on that cursor, or until the cursor is
 *         closed, as the end of its transaction closes it. Calls
 *         on the session, on its tables and on its other cursors
 *         leave it alone: a scan's current row outlives the inner
 *         side of a join, a heap fetch and an insert. Only
 *         sm_release_all_pins drops an sm_row_scannxt row.
 *       - from a point read (sm_tbl_read, sm_tbl_read_latest),
 *         until the next call on the same session.
 *       - from a point read into a pin ref, or the old row of
 *         a write into one, until the pin is released: by the
 *         next read into the same ref, by sm_unpin, by
 *         sm_release_all_pins, by sm_prepare, or at the end of the
 *         session's transaction. Nothing else releases it.
 *       - from a cursor into a pin ref (sm_row_scannxt with a
 *         ref), as from the cursor: the ref goes stale with the
 *         row.
 *     What sm_tbl_deform, sm_tbl_idx_deform and sm_pin_deform
 *     hand out points into the row given to them, and lasts as
 *     long as it does.
 *   - Anything else handed out is the caller's own: a list is a
 *     std::vector and bytes are a std::string, filled by the call.
 *     Nothing is freed by hand.
 *   - No C++ exception crosses this boundary. Every call that
 *     returns int, and sm_tbl_def, catches everything:
 *     std::bad_alloc becomes SM_ERR_NOMEM, anything else
 *     SM_ERR_EXCEPTION, and when the call gives its catch-all a
 *     session, the session's transaction is aborted before -1 is
 *     returned, as it is after SM_ERR_NOMEM from below -- unless
 *     it is prepared: that is the coordinator's to resolve, and
 *     is left in doubt. Cursor, pin and deform calls give it none
 *     (SM_API.md, Conventions).
 *
 * Threading is sm1's: an environment may be used from any number
 * of threads, a session and its cursors by one thread at a time.
 */
#ifndef SM_H
#define SM_H

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "sm_catalog.h"
#include "sm_error.h"
#include "sm_lock.h"
#include "sm_options.h"
#include "sm_stats.h"

/*
 * An attached home directory: sm1::env_t, and the sm3 catalog of
 * each database opened, shared by its sessions.
 */
typedef struct sm_env_t sm_env_t;

/*
 * One database session: an sm3::session_t over an sm1::session_t,
 * so the transaction calls keep its DDL's overlay in step.
 */
typedef struct sm_session_t sm_session_t;

/*
 * The compiler flags sm was built with: one string if its levels
 * and the wrapper agree, "-O3 -DNDEBUG" for digres's release
 * build, else each one's, as "sm0 -O3; ...; wrapper -O1 -g".
 */
const char* sm_build_flags(void);

/* ---- errors: sm1's thread-local error state ---- */

/* The last error raised on the calling thread. */
sm_errnum_t sm_errnum(void);

/* Its message; never NULL, valid until the thread's next error. */
const char* sm_errmsg(void);

/* Its code's name without the SM_ prefix, e.g. "ERR_UPDATED". */
const char* sm_errname(void);

/* 1 if the last error is retryable, else 0. */
int sm_retryable(void);

/* Clear the thread's error back to SM_OK and "no error". */
void sm_reseterr(void);

/*
 * Record code and msg as the calling thread's error and return -1,
 * so a callback of the host's can fail as a call of the stack's
 * does: return sm_seterr(...).
 */
int sm_seterr(sm_errnum_t code, const char* msg);

/*
 * Where the calling thread's last error, SM_ERR_DUPKEY, met its
 * key, as far as the stack knows: the unique index's oid in
 * *index, 0 if not known, and in *row, if wanted, the key of a row
 * that holds it in its table, past the relid, as
 * sm_tbl_read_key() takes one (../ROWSTORE.md §2.7). Returns 1 with
 * a row's key, else 0; *index is 0 after any other error.
 */
int sm_errdup(uint64_t* index, std::string* row = nullptr);

/* ---- the log hook ---- */

enum sm_loglevel_t {
    SM_LOG_ERROR = 0,   /* something failed and nobody was told */
    SM_LOG_WARN  = 1,   /* something needs an operator's attention */
    SM_LOG_INFO  = 2    /* a notable event, such as recovery */
};

/*
 * A log hook: level, a NUL-terminated message valid only during
 * the call, and the arg given to sm_set_log().
 *
 * It may run on sm1's own threads, the garbage collector's among
 * them, and inside engine calls, where an error has nowhere to
 * go: so it is noexcept. A hook not declared so is not accepted,
 * and one that throws all the same ends the process.
 */
typedef void (*sm_log_fn)(void* arg, sm_loglevel_t level,
                          const char* msg) noexcept;

/* Install fn as the process-wide log hook; NULL removes it. */
int sm_set_log(sm_log_fn fn, void* arg);

/* ---- home directories and databases ---- */

/*
 * Make homedir, which must exist, an sm home directory. Fails with
 * SM_ERR_CORRUPT, and changes no database, if it holds databases and the
 * root db that names them is lost.
 */
int sm_init(const char* homedir);

/*
 * Attach the home directory homedir, recovering every database,
 * with opt's environment options (sm_options.h): the size of the
 * one block cache every database reads through, and max_sessions.
 * NULL means the defaults.
 */
int sm_attach(const char* homedir, sm_env_t** out,
              const sm_env_options_t* opt = nullptr);

/* Detach env; force != 0 closes its open sessions first. */
int sm_detach(sm_env_t* env, int force);

/*
 * Create database dbname and its catalog (sm3::cat_init); opt
 * NULL means the defaults. If the catalog cannot be made, or a thread
 * cannot start, the database is removed again.
 */
int sm_mkdb(sm_env_t* env, const char* dbname, const sm_options_t* opt);

/* Drop database dbname, and its catalog in memory. */
int sm_rmdb(sm_env_t* env, const char* dbname);

/* List the databases into names, which it replaces. */
int sm_lsdb(sm_env_t* env, std::vector<std::string>& names);

/*
 * The id of database dbname into *out: the number sm_mkdb gave it,
 * never given to another database of this home directory
 * (sm1::dbid). A SQL layer can use it as the database's oid.
 */
int sm_dbid(sm_env_t* env, const char* dbname, uint64_t* out);

/*
 * Open a session on dbname; opt NULL means the defaults. The
 * first session on a database loads its catalog (sm3::cat_open), and
 * starts its workers. If one cannot start, the open fails, and leaves
 * the database closed.
 */
int sm_opendb(sm_env_t* env, const char* dbname, const sm_options_t* opt,
              sm_session_t** out);

/* Close a session; NULL is a no-op. */
int sm_closedb(sm_session_t* session);

/* ---- transactions ---- */

enum sm_xctlevel_t {
    SM_XCT_READ_COMMITTED  = 0,
    SM_XCT_REPEATABLE_READ = 1,
    SM_XCT_SERIALIZABLE    = 2
};

/*
 * Begin a transaction at level. A nonzero read_only declares it
 * READ ONLY: a write fails with SM_ERR_READONLY, and at
 * SERIALIZABLE it costs SSI less (../XCTMGR.md §7.5).
 */
int sm_begin(sm_session_t* session, sm_xctlevel_t level, int read_only);

/* Commit the active transaction. */
int sm_commit(sm_session_t* session);

/*
 * Abort the active transaction. No active transaction, as after
 * a retryable error or SM_ERR_NOMEM, is not an error: this returns
 * 0, and SM_ERR_NOTRANS stays the thread's error (DESIGN.md
 * section 5).
 */
int sm_abort(sm_session_t* session);

/*
 * Start the clock of the transaction the host begins next: sm reads
 * the wall clock now and keeps it as the start time. A host whose
 * transaction begins before its first call into sm, as digres's
 * does, calls this when its own transaction begins; a function that
 * reads the time before sm_begin then has one. sm_begin keeps that
 * time, and so does each transaction sm makes for its own work on
 * the session, until the next call. It starts no sm transaction and
 * takes no snapshot.
 *
 * Errors: SM_ERR_INTRANS (a transaction is active).
 */
int sm_xact_clock_start(sm_session_t* session);

/*
 * The start time of the transaction, in *out, as a timestamptz:
 * microseconds since 2000-01-01 00:00:00 UTC. It is the time of
 * sm_xact_clock_start, or, with no such call, the wall clock when
 * the transaction took its first snapshot. It does not change until
 * the transaction ends. ty reads the same time for the calling
 * thread (ty_xact_start), for the operations that depend on it,
 * such as "now".
 *
 * Errors: SM_ERR_NOTRANS (no clock started and no transaction).
 */
int sm_xact_time(sm_session_t* session, int64_t* out);

/*
 * Begin a statement, a SQL command. Its reads see the
 * transaction's own writes made before it began, not those it
 * makes itself, as PostgreSQL's command id does; under READ
 * COMMITTED they also read at one snapshot, taken by the first
 * read. An update or delete of a row the statement has already
 * changed fails with SM_ERR_SELFMODIFIED and writes nothing: not
 * an abort, and the caller skips the row, or raises an error as
 * INSERT ... ON CONFLICT does. A statement runs until the next
 * sm_stmt_begin or the end of the transaction. A transaction that
 * never calls it sees all its own writes, call by call.
 */
int sm_stmt_begin(sm_session_t* session);

/*
 * A pin ref: what a read into a pin, a write's old row or a
 * cursor's row hands back, naming the pin the session keeps the
 * row in and the pin's generation. A plain value, zero for none,
 * which the caller keeps where it likes and never frees; once its
 * pin is released it is stale, and names nothing (../ROWSTORE.md §6.4).
 */
typedef struct sm_pin_ref_t {
    void*    pin;
    uint64_t gen;
} sm_pin_ref_t;

/*
 * Release the pin *ref names, if it is still held and no cursor's,
 * and zero *ref, stale or not. NULL is a no-op.
 */
void sm_unpin(sm_pin_ref_t* ref);

/*
 * Release every pin the session holds, as the end of its
 * transaction does, leaving the transaction open: every ref to
 * them is stale afterwards. A cursor keeps its pin, but its row
 * goes, and its refs go stale.
 */
void sm_release_all_pins(sm_session_t* session);

/*
 * Read at one snapshot of the rows committed by this call while on,
 * including at repeatable read and serializable. On when it is on
 * already keeps the snapshot. The caller must prevent concurrent
 * writes to every table it reads with table locks, or know that no
 * write can break what it decides. This does not relax write conflict
 * checks. Store the old setting in *previous when
 * non-NULL, and restore it after the operation, including on error.
 * The transaction's end turns it off (sm1::view_snapshot).
 */
int sm_view_latest(sm_session_t* session, bool on, bool* previous);

/* A statement put aside by sm_stmt_begin_inner: opaque. */
typedef struct sm_stmt_t sm_stmt_t;

/*
 * Begin a statement inside the running one, as a trigger's or a
 * function's commands run inside the statement that fired them.
 * The inner statement sees the outer's writes so far. The outer
 * is saved in *outer, which sm_stmt_end takes back and frees.
 */
int sm_stmt_begin_inner(sm_session_t* session, sm_stmt_t** outer);

/*
 * End a statement begun by sm_stmt_begin_inner: the outer one
 * resumes with its own snapshot, and again does not see its own
 * writes nor the inner one's. outer is freed either way.
 */
int sm_stmt_end(sm_session_t* session, sm_stmt_t* outer);

/*
 * Save the running statement's view, its snapshot and mark, in
 * *view, to read at again later in the transaction with
 * sm_stmt_resume, as a cursor reads at its DECLARE's view on each
 * FETCH. The running statement goes on unchanged. A view outlives
 * no transaction: the caller frees it with sm_stmt_free before
 * the transaction ends, or after.
 */
int sm_stmt_save(sm_session_t* session, sm_stmt_t** view);

/*
 * Run view's statement inside the running one, saving the running
 * one in *outer, which sm_stmt_end takes back and frees. Reads
 * then see the transaction's writes made before view was saved,
 * at its snapshot, and none since. A view saved before its
 * statement took a snapshot takes it at its first resumed read,
 * and keeps it for every later resume.
 */
int sm_stmt_resume(sm_session_t* session, sm_stmt_t* view,
                   sm_stmt_t** outer);

/*
 * Free a view sm_stmt_save made; NULL is a no-op. Not while it is
 * resumed: the sm_stmt_end that ends that run still reads it.
 */
void sm_stmt_free(sm_stmt_t* view);

/*
 * Advance the running statement to now, as PostgreSQL's
 * CommandCounterIncrement does: its later reads see the
 * transaction's writes so far, its own included, at the same
 * snapshot. A table the statement made can then be written in
 * it, as CREATE TABLE AS writes its new table.
 */
int sm_stmt_advance(sm_session_t* session);

/*
 * FOR QA ONLY (rel's scripts); not how NOWAIT or SKIP LOCKED is
 * asked for, which is to be a flag on the calls that can wait.
 * Set whether the session waits for locks. On, a call that would
 * wait for another transaction's lock fails with SM_ERR_BLOCKED
 * instead, leaving the transaction active; the caller polls by
 * repeating the call. Off is the default.
 */
int sm_set_qa_nowait(sm_session_t* session, bool on);

/*
 * Give the session the host's number for it, by which
 * sm_waits_for names it: nonzero, and distinct among the host's
 * open sessions. 0, a session's number until this is called, is
 * none.
 */
int sm_session_tag(sm_session_t* session, uint64_t tag);

/*
 * Flush every memtable of the session's database to sorted files,
 * so the log files that held their writes are deleted, and the
 * next open has less to replay. SQL's CHECKPOINT. No commit needs
 * it to be durable. Needs no transaction. It waits for the
 * flushes. An interrupt that stops work (sm_should_stop()) fails
 * it with SM_ERR_INTERRUPTED before the next table's flush; those
 * flushed stay so.
 */
int sm_checkpoint(sm_session_t* session);

/*
 * Set how long the session waits for a lock or a writer before it
 * looks for a cycle of waits: ms > 0, or 0 for its database's
 * deadlock_ms (sm_options_t), the default. PostgreSQL's
 * deadlock_timeout. A session with a shorter one finds a cycle
 * first; the transaction ended is still the cycle's youngest.
 */
int sm_set_deadlock_ms(sm_session_t* session, int ms);

/*
 * Set the session's lock wait hook and its argument. NULL disables
 * it. The setting lasts across transactions. See sm_lock_wait_fn
 * in sm_lock.h for the callback contract.
 * Errors: SM_ERR_INVALID.
 */
int sm_set_lock_wait_hook(sm_session_t* session, sm_lock_wait_fn fn, void* arg);

/*
 * The numbers of the sessions the open session numbered tag waits
 * for now, into *out, cleared first: the holders of the lock it
 * waits on, or the transaction whose uncommitted write it waits
 * behind. Empty if it waits for none or no session has the
 * number; a session it waits for that has no number, or a
 * prepared transaction, is left out. Any thread may ask about any
 * session of env: it is what PostgreSQL's pg_blocking_pids()
 * reports.
 */
int sm_waits_for(sm_env_t* env, uint64_t tag, std::vector<uint64_t>* out);

/* What a lock names, as sm_lock_status reports it. */
typedef enum sm_lockname_t {
    SM_LOCKNAME_OBJECT = 0, /* an object by its oid: a table, an
                               index or a namespace */
    SM_LOCKNAME_ROW    = 1, /* a row of a table: FOR SHARE, FOR
                               UPDATE, an index build */
    SM_LOCKNAME_KEY    = 2  /* any other key: one of the catalog's
                               that DDL locks, or an index entry's */
} sm_lockname_t;

/* A lock held or waited for, as sm_lock_status reports it. */
typedef struct sm_lock_status_t {
    uint64_t      dbid;    /* its database's id (sm_dbid) */
    sm_lockname_t name;    /* what it names */
    uint64_t      oid;     /* OBJECT: the object's; ROW: its table's,
                              0 if no committed table has the row's
                              store. Not which row: sm keeps a
                              lock's id, not its key */
    sm_lockmode_t mode;    /* held, or asked */
    uint64_t      tag;     /* the session's number (sm_session_tag),
                              0 for none or a prepared transaction */
    bool          granted; /* held; false if waited for */
} sm_lock_status_t;

/*
 * Every lock of env's open databases, into out, cleared first: one
 * for each holder of each lock, in the mode it holds, and one for
 * each session waiting for one, in the mode it asks. A writer
 * waiting behind an uncommitted write holds and asks no lock, and
 * is not listed: sm_waits_for names whom it waits for. Any thread
 * may ask: it is what PostgreSQL's pg_locks lists.
 */
int sm_lock_status(sm_env_t* env, std::vector<sm_lock_status_t>& out);

/* Set a savepoint; returns its depth (>= 1), or -1. */
int sm_savepoint(sm_session_t* session);

/* Undo every write since the savepoint at depth, which survives. */
int sm_rollback(sm_session_t* session, int depth);

/* Forget the savepoint at depth and those inside it; keep writes. */
int sm_forget(sm_session_t* session, int depth);

/* ---- two-phase commit ---- */

/*
 * Prepare the active transaction under the global id gid. One that
 * made DDL is refused with SM_ERR_INVALID (sm3::prepare).
 */
int sm_prepare(sm_session_t* session, const char* gid);

/* One unresolved prepared transaction. */
struct sm_prepared_t {
    std::string gid;
    long long   prepared_at;   /* wall-clock, seconds since epoch */
};

/* List prepared transactions into out, which it replaces. */
int sm_list_prepared(sm_session_t* session, std::vector<sm_prepared_t>& out);

/* Commit the prepared transaction gid. */
int sm_commit_prepared(sm_session_t* session, const char* gid);

/* Abort the prepared transaction gid. */
int sm_abort_prepared(sm_session_t* session, const char* gid);

/*
 * ---- sequences, below the catalog ----
 *
 * A counter of the caller's own, with a name and no namespace. SQL's
 * CREATE SEQUENCE is sm_cat_create_sequence, a sequence in a
 * namespace with one of these behind it. A table's store and its _id sequence are made and dropped with
 * the table, by sm_cat_create_table and sm_cat_drop_table, and are
 * not reachable here. Names beginning "sm3." are sm3's own, a
 * table's _id sequence among them, and each call below refuses
 * one with SM_ERR_INVALID.
 */

/* Create the sequence name, handing out start, start+increment, ... */
int sm_mkseq(sm_session_t* session, const char* name, uint64_t start,
             uint64_t increment);

/* Drop the sequence name. */
int sm_rmseq(sm_session_t* session, const char* name);

/* Hand out the sequence's next value. */
int sm_nextseq(sm_session_t* session, const char* name, uint64_t* out);

/* ---- types and collations: sm2's ---- */

/* A type: sm2::type_t, opaque. */
typedef struct sm_type_t sm_type_t;

/* A collation for text, varchar and bpchar keys: sm2::collation_t. */
typedef struct sm_collation_t sm_collation_t;

/* The type with this frozen code (sm2/TYPE.md), or NULL. */
const sm_type_t* sm_type(uint8_t code);

/* A by-value type's width in bytes; 0 for a by-reference type. */
size_t sm_type_byval_width(const sm_type_t* type);

/*
 * Open the collation for locale, a BCP 47 tag or "C"/"POSIX" for
 * byte order. With expected_version non-empty, one whose ICU
 * version differs is refused; NULL means "". Byte order refuses
 * any expected_version, and deterministic false.
 */
int sm_collation_open(const char* locale, bool deterministic,
                      const char* expected_version, sm_collation_t** out);

/* Close a collation; NULL is a no-op. */
void sm_collation_close(sm_collation_t* collation);

/* The collation's ICU version, for the catalog; "" for byte order. */
const char* sm_collation_version(const sm_collation_t* collation);

/*
 * A datum, as PostgreSQL's 8-byte Datum (postgres.h).
 * For a by-value type, the value itself fits in the datum (int2,
 * int4, int8, bool, float4, float8, date, time, timestamp,
 * timestamptz). For a by-reference type, it is a pointer to the
 * bytes or varlena.
 */
typedef uintptr_t sm_datum_t;

/*
 * A value narrower than the datum is sign-extended, as PostgreSQL's
 * Int16GetDatum and Int32GetDatum extend theirs, so a datum from
 * here and one from there are the same bits: -1 is all ones.
 */
#define SM_DATUM_FROM_INT16(v) ((sm_datum_t)(int64_t)(int16_t)(v))
#define SM_DATUM_FROM_INT32(v) ((sm_datum_t)(int64_t)(int32_t)(v))
#define SM_DATUM_FROM_INT64(v) ((sm_datum_t)(uint64_t)(v))
#define SM_DATUM_FROM_BOOL(v)  ((sm_datum_t)((v) ? 1 : 0))
#define SM_DATUM_FROM_PTR(p)   ((sm_datum_t)(const void*)(p))

/*
 * The datum of type whose bytes are bytes, as a statistic keeps a
 * value (sm_stat_t): a by-value one built from them, a by-reference
 * one pointing into bytes, which must outlive it.
 */
sm_datum_t sm_datum_of_bytes(const sm_type_t* type, const std::string& bytes);

#define SM_DATUM_TO_INT16(d)   ((int16_t)(uint16_t)(d))
#define SM_DATUM_TO_INT32(d)   ((int32_t)(uint32_t)(d))
#define SM_DATUM_TO_INT64(d)   ((int64_t)(uint64_t)(d))
#define SM_DATUM_TO_BOOL(d)    (((uint8_t)(d)) != 0)
#define SM_DATUM_TO_PTR(d)     ((const void*)(uintptr_t)(d))

static inline sm_datum_t sm_datum_from_float(float f) {
    int32_t bits;
    memcpy(&bits, &f, sizeof(float));
    return SM_DATUM_FROM_INT32(bits);
}
static inline sm_datum_t sm_datum_from_double(double f) {
    sm_datum_t d = 0;
    memcpy(&d, &f, sizeof(double));
    return d;
}
static inline float sm_datum_to_float(sm_datum_t d) {
    float f;
    memcpy(&f, &d, sizeof(float));
    return f;
}
static inline double sm_datum_to_double(sm_datum_t d) {
    double f;
    memcpy(&f, &d, sizeof(double));
    return f;
}

/*
 * Parse PostgreSQL's canonical text for a value of type under
 * typmod, as the type's typinput does (sm2/TYPE.md §3). A by-value
 * result is *val itself, and buf is left empty. A by-reference
 * one -- fixed-width bytes, or a varlena for a variable-width
 * type -- is put in buf, and *val points at it, so buf must
 * outlive *val and not be changed meanwhile. Only the canonical
 * text is accepted; any other is SM_ERR_INVALID.
 */
int sm_type_in(const sm_type_t* type, int32_t typmod, const char* text,
               size_t len, sm_datum_t* val, std::string& buf);

/*
 * Print a non-null value of type under typmod as PostgreSQL's
 * canonical text, as the type's typoutput does, into text.
 */
int sm_type_out(const sm_type_t* type, int32_t typmod, sm_datum_t val,
                std::string& text);

/*
 * One attribute of a table's schema: its type and typmod, whether
 * it is dropped, and what a row older than it reads it as --
 * null, or missing when has_missing is set.
 */
struct sm_attribute_t {
    const sm_type_t* type;
    int32_t          typmod;
    bool             dropped;
    bool             has_missing;
    std::string      missing;
};

/* One key column of an index: its type and how it sorts. */
struct sm_key_column_t {
    const sm_type_t*      type;
    int32_t               typmod;
    const sm_collation_t* collation;   /* text, varchar, bpchar; NULL: bytes */
    bool                  desc;        /* descending */
    bool                  nulls_first; /* nulls before every value */
};

/*
 * A scan bound: the values of the index's first n columns, with
 * a null flag each, and whether an entry equal to them is inside
 * the bound. Bounds are in the index's own order, after direction
 * and null ordering.
 */
struct sm_bound_t {
    const sm_datum_t* prefix;
    const bool*           isnull;
    size_t                n;
    bool                  inclusive;
};

/*
 * ---- cursors over a table's rows and index entries, sm2's ----
 *
 * A row and an index entry are read and written through an open
 * table (sm_tbl_*, below), never through a heap or an index rel of
 * their own, so no caller can change a row and leave its index
 * entries behind (../INDEXBUILD.md section 2).
 */

/*
 * A cursor over a table's rows, in their key's order: _id order in
 * a table without a primary key (sm_row_scanopen_idrange,
 * sm_row_scanopen), the primary key's in one with (sm_row_scanopen,
 * sm_row_scanopen_with_index).
 */
typedef struct sm_row_scan_t sm_row_scan_t;

/* An open table, sm_tbl_open's (below); a cursor opens on one. */
struct sm_tbl_t;

/*
 * Open a cursor over every row of the table, in its key's order: its
 * primary key's, or with none its _id's (../CLUSTER.md section 5),
 * as sm_row_scannxt hands them out. What a sequential scan reads.
 */
int sm_row_scanopen(sm_tbl_t* tbl, sm_row_scan_t** out);

/* What a predicate tests of its column's value. */
enum sm_op_t : uint8_t {
    SM_OP_EQ,       /* = value */
    SM_OP_NE,       /* <> value */
    SM_OP_LT,       /* < value */
    SM_OP_LE,       /* <= value */
    SM_OP_GT,       /* > value */
    SM_OP_GE,       /* >= value */
    SM_OP_IN,       /* = ANY (in[0..n_in)) */
    SM_OP_IS_NULL,  /* IS NULL */
    SM_OP_NOT_NULL, /* IS NOT NULL */
};

/*
 * A predicate on the column attnum, from 0, for the three scans of a
 * column store table: sm_row_scanopen_columns, sm_vec_scanopen and
 * sm_filter_open. Its datums are of the column's type, as a row's are:
 * value for EQ to GE, in for IN. An IN of no values is false for every
 * row. A comparison with a null is false for every row, so only IS NULL
 * is true of a null. A row meets a list of predicates if it meets each.
 *
 * A predicate compares keys: two datums that a SQL type calls equal but
 * that have two keys, as the intervals '1 mon' and '30 days', are two
 * values here (../sm2/TYPE.md section 3.10).
 *
 * Each scan skips a row group whose zonemaps and filters show that no
 * row meets the predicates; NE skips none. No scan leaves out a row that
 * meets them. The scans differ in the rows that fail, and so in what the
 * caller must test again:
 *
 *   sm_row_scanopen_columns  drops a row that fails, if it can tell
 *                            cheaply. Test every predicate on each row.
 *   sm_vec_scanopen          drops no row of a batch. Test every
 *                            predicate on each row, and skip the deleted.
 *   sm_filter_open           marks each row 1 or 0. Test nothing again if
 *                            the batch is exact; else test every
 *                            predicate on each row marked 1.
 */
struct sm_pred_t {
    int32_t           attnum;
    sm_op_t           op;
    sm_datum_t        value = 0;
    const sm_datum_t* in = nullptr;
    size_t            n_in = 0;
};

/*
 * Open a cursor over every row of a column store table, as
 * sm_row_scanopen does, reading of its row groups only the columns
 * that cols marks, ncols of them (every one with ncols 0), and the
 * columns of preds, and only the row groups that may hold a row meeting
 * every predicate of preds, npreds of them. A column not read is null in
 * a row group's row. A row that fails a predicate may come: the caller
 * tests each row (see sm_pred_t). On any other table,
 * sm_row_scanopen: every column, every row. A predicate on no live
 * column is SM_ERR_INVALID.
 */
int sm_row_scanopen_columns(sm_tbl_t* tbl, const bool* cols, size_t ncols,
                            const sm_pred_t* preds, size_t npreds,
                            sm_row_scan_t** out);

struct ty_chunk_vec_t;
struct sm_vec_scan_t;

/*
 * Open a batch scan, at the table's snapshot, of the live columns
 * attnums[0..nattnums) of a column store table, from 0. Each is of a
 * type the scan knows: bool, int2, int4, int8, float4, float8, date,
 * decimal64 (its vector is the datums, (value << 5) | scale), or bpchar,
 * varchar or text (its vector is a pointer to a varlena a row, a TOAST
 * pointer for a value out of line), and none is twice. The predicates
 * preds, npreds of them, prune the row groups that hold no row that meets
 * them, and drop no row: the caller tests each row of the batches (see
 * sm_pred_t). A column that is not as above, or a predicate on no live
 * column, is SM_ERR_INVALID.
 */
int sm_vec_scanopen(sm_tbl_t* tbl, const int32_t* attnums, size_t nattnums,
                    const sm_pred_t* preds, size_t npreds,
                    sm_vec_scan_t** out);

/*
 * Give one RG or up to max_delta rows from the delta store: for each
 * column of the scan, in the order it was opened, its ty vector in vecs[i]
 * and the owner of its buffers in owners[i], so nattnums of each. The
 * columns of a batch have the same rows. The owner keeps a vector's
 * buffers alive after the scan advances or closes. deleted has a byte a
 * row, TY_VEC_NOTVALID (ty_vec.h) if it is deleted, else 0; it is empty if
 * every row is live. Return 1 at the end or -1.
 */
int sm_vec_scannxt(sm_vec_scan_t* scan, uint32_t max_delta,
                   ty_chunk_vec_t* vecs, std::shared_ptr<const void>* owners,
                   std::vector<uint8_t>& deleted);

/* Close the scan. Release each batch when its last user is done. */
void sm_vec_scanclose(sm_vec_scan_t* scan);

/*
 * Open a cursor over the rows with _id first..last, both included, of
 * a table without a primary key; SM_ERR_INVALID in one with.
 */
int sm_row_scanopen_idrange(sm_tbl_t* tbl, uint64_t first,
                            uint64_t last, sm_row_scan_t** out);

/*
 * Open a cursor over the rows of the table's primary key, index,
 * between lo and hi as sm_idx_scanopen takes them, in key order:
 * the rows themselves, as sm_row_scannxt hands them out, with their
 * _id, one sorted run (../CLUSTER.md section 5). Or of a tree
 * (../BTREEINDEX.md section 5): each entry's row as the transaction sees
 * it, while it still has the entry's key, in the tree's order; a
 * tree's cursor seeks nothing. SM_ERR_INVALID if index is neither,
 * or not usable; SM_ERR_NOTFOUND if there is no such index. It
 * seeks no _id.
 */
int sm_row_scanopen_with_index(sm_tbl_t* tbl, uint64_t index,
                               const sm_bound_t* lo, const sm_bound_t* hi,
                               bool* widened, sm_row_scan_t** out);

/*
 * The next row: 0 with it, and *id its _id, 0 for a row of a table
 * with a primary key, which has none; 1 at the end, or -1. The
 * tuple is valid until the next call on this cursor.
 */
int sm_row_scannxt(sm_row_scan_t* scan, uint64_t* id, const void** tuple,
                   size_t* len);

/*
 * The next row, as above, in the cursor's pin, which *ref then
 * names, for sm_pin_deform; *ref is zero on 1 or -1. The cursor's
 * next call, its close, sm_release_all_pins and the end of its
 * transaction make the ref stale; sm_unpin leaves the cursor's pin
 * alone.
 */
int sm_row_scannxt(sm_row_scan_t* scan, uint64_t* id, sm_pin_ref_t* ref);

/*
 * A column store table's row's place (../COLSTORE.md §8): the row
 * group and its version it was read from, and its position there.
 * rg_id 0 is a row of the delta store.
 */
typedef struct sm_row_place_t {
    uint64_t rg_id; /* 0: the delta store */
    uint32_t ver;   /* the row group's version, 0 to 3 */
    uint32_t rno;
} sm_row_place_t;

/*
 * The place of a column store table's row that sm_row_scannxt
 * handed out last; rg_id 0 for a row of its delta store, and of any
 * other table.
 */
sm_row_place_t sm_row_scan_place(const sm_row_scan_t* scan);

/* Move a cursor by _id, of a keyless table, forward to _id id. */
int sm_row_scan_seek(sm_row_scan_t* scan, uint64_t id);

/*
 * Make a cursor of a tree's rows (sm_row_scanopen_with_index) an
 * index-only scan's: an entry on a leaf vacuum found all visible,
 * whose key gives its columns back, comes with its row unread
 * (../BTREEINDEX.md section 8). sm_row_scannxt's *ref then names no
 * row; sm_row_scan_cols gives the entry's columns. 0, or -1 with
 * SM_ERR_INVALID on any other cursor.
 */
int sm_row_scan_entries(sm_row_scan_t* scan);

/*
 * The key columns of the entry of a tree's rows that sm_row_scannxt
 * last gave, n of them, as sm_idx_scan_key gives an entry's: 0; 1 if
 * its key does not give them back, and its row, read, has them; -1 on
 * error. A by-reference datum is valid until the next call on the
 * cursor.
 */
int sm_row_scan_cols(sm_row_scan_t* scan, sm_datum_t* values, bool* isnull,
                     size_t n);

/*
 * Whether the entry of a tree's rows that sm_row_scannxt last gave is
 * whole: 1 if its key is not cut and gives its columns back, so
 * sm_row_scan_cols would return 0; else 0.
 */
int sm_row_scan_plain(const sm_row_scan_t* scan);

/*
 * Aim a cursor of a tree's rows (sm_row_scanopen_with_index) at the rows
 * between lo and hi, as if opened anew: an IN list's next probe, with
 * no cursor made for it. SM_ERR_INVALID on any other cursor.
 */
int sm_row_scan_rebound(sm_row_scan_t* scan, const sm_bound_t* lo,
                        const sm_bound_t* hi);

/*
 * The key of the row sm_row_scannxt last gave, past its relid, as
 * sm_idx_scan_row gives an entry's, encoded as sm_tbl_row_key
 * encodes a row's name: valid as the row is. 0, or -1.
 */
int sm_row_scan_key(sm_row_scan_t* scan, const void** key, size_t* len);

/*
 * Move a cursor in key order (sm_row_scanopen) forward to key, past
 * its relid, as sm_tbl_keys_at gives one: the next row is the first
 * at or after it. Moving back fails.
 */
int sm_row_scan_seek_key(sm_row_scan_t* scan, const void* key, size_t len);

/*
 * Close a cursor; NULL is a no-op.
 * Call it before the session's next begin. The transaction's end
 * only closes the cursor, so a read then fails with
 * SM_ERR_SCANCLOSED; the next begin frees sm1's part of one nobody
 * closed, and the rest of it stays allocated, so close every cursor.
 * A call after that begin is a double free.
 */
void sm_row_scanclose(sm_row_scan_t* scan);

/*
 * A filter over a column store table: it tests predicates on the
 * columns of each row, and hands out a byte for each row, in batches
 * (../COLSTORE.md section 12.2). It does not build rows. The caller
 * decides what to do with the bytes, such as to count them.
 */
typedef struct sm_filter_t sm_filter_t;

/*
 * A batch of rows of a filter. Row i has _id ids[i] and match[i] is
 * 1 if it meets every predicate, else 0: a row deleted, outside
 * first..last, or null where a predicate needs a value, is 0. A row
 * group's batch has its rg_id and ver, and row i is its rno i; a
 * batch of rg_id 0 is of the delta store's rows. The arrays stay
 * valid until the next sm_filter_next or sm_filter_close.
 *
 * exact says match is the whole answer. If false, a long value kept in
 * the annex, whose key the filter has not at hand, was not tested: its
 * row is 1, and the caller tests it.
 */
struct sm_batch_t {
    uint32_t        n = 0;
    uint64_t        rg_id = 0;
    uint32_t        ver = 0;
    const uint64_t* ids = nullptr;
    const uint8_t*  match = nullptr;
    bool            exact = true;
};

/*
 * Open a filter over the rows with _id first..last, both included,
 * of a column store table, at the transaction's view, by the
 * predicates preds, npreds of them, all of which a row must meet.
 * Predicates of one column are tested together. A column no
 * predicate names is not read, and a row group that no row can
 * meet, by its zonemaps and filters, is not read. On any other
 * table, SM_ERR_INVALID. SM_ERR_INVALID too for a predicate on no
 * live column.
 */
int sm_filter_open(sm_tbl_t* tbl, const sm_pred_t* preds, size_t npreds,
                   uint64_t first, uint64_t last, sm_filter_t** out);

/*
 * The next batch: 0 with *batch, 1 past the last, or -1. A row group
 * with no row to meet a predicate gives none. A row that fails in
 * the test, as a division by zero would, fails the call, as
 * PostgreSQL would on that row.
 */
int sm_filter_next(sm_filter_t* filter, sm_batch_t* batch);

/*
 * Close a filter; NULL is a no-op. Call it before the session's
 * next begin, and before the table's close, as for a cursor.
 */
void sm_filter_close(sm_filter_t* filter);

/* Encode values and isnull, one per attribute of schema, into tuple. */
int sm_tup_encode(const std::vector<sm_attribute_t>& schema,
                  const sm_datum_t* values, const bool* isnull,
                  std::string& tuple);

/*
 * A cursor over an index's entries, in key order; sm_idx_scanopen
 * opens one.
 */
typedef struct sm_idx_scan_t sm_idx_scan_t;

/*
 * Open a cursor over the entries of the table's index, by oid,
 * between lo and hi, either NULL for no bound; SM_ERR_NOTFOUND if
 * the table has no such index. A bound too long to encode widens
 * the scan, and *widened, if widened is not NULL, says so.
 */
int sm_idx_scanopen(sm_tbl_t* tbl, uint64_t index, const sm_bound_t* lo,
                    const sm_bound_t* hi, bool* widened,
                    sm_idx_scan_t** out);

/*
 * The next entry: 0 with it, and *id its row's _id, 0 for a row of a
 * table with a primary key; 1 at the end, or -1. The value is valid
 * until the next call on this cursor.
 */
int sm_idx_scannxt(sm_idx_scan_t* scan, uint64_t* id, bool* cut,
                   const void** value, size_t* len);

/*
 * Move the cursor forward to the first entry at or after lo.
 * SM_ERR_INVALID, with the cursor left where it is, for a lo before
 * the cursor's start or its last seek's lo, for one that is not past
 * the last entry sm_idx_scannxt returned, and once that has returned
 * 1. A lo too long to encode gives entries before it too, and
 * *widened, if widened is not NULL, says so: recheck what it gives.
 */
int sm_idx_scan_seek(sm_idx_scan_t* scan, const sm_bound_t* lo,
                     bool* widened);

/*
 * The key columns of the entry sm_idx_scannxt last returned, into
 * values and isnull, n of each, one per key column, as a bound
 * gives them: 0; 1 if the key does not give them back -- it was
 * cut, a text column is under a non-deterministic collation, or a
 * float is -0 --
 * so the row must; or -1. An entry an LSM index's cursor returns
 * is one the transaction sees, as its row is; a tree's row decides
 * (SM_API.md, sm_idx_scannxt). A by-reference value is valid until
 * the next call on the cursor.
 */
int sm_idx_scan_key(sm_idx_scan_t* scan, sm_datum_t* values, bool* isnull,
                    size_t n);

/*
 * The key, in its table, of the row of the entry sm_idx_scannxt last
 * returned, for sm_tbl_read_key: valid until the next call on the
 * cursor. 0, or -1.
 */
int sm_idx_scan_row(sm_idx_scan_t* scan, const void** key, size_t* len);

/*
 * Close a cursor; NULL is a no-op.
 * Call it before the session's next begin. The transaction's end
 * only closes the cursor, so a read then fails with
 * SM_ERR_SCANCLOSED; the next begin frees sm1's part of one nobody
 * closed, and the rest of it stays allocated, so close every cursor.
 * A call after that begin is a double free.
 */
void sm_idx_scanclose(sm_idx_scan_t* scan);

/* ---- the catalog: sm3's ---- */

/* The built-in namespaces' oids (sm3::nsp_pg_catalog, nsp_public). */
#define SM_NSP_PG_CATALOG 11
#define SM_NSP_PUBLIC     2200

/*
 * The namespace of a session's temporary tables: none
 * (sm3::nsp_temp). The lookups by name take it to mean the
 * session's own temporary tables and their indexes, and a temporary
 * table's definition has it for its namespace.
 */
#define SM_NSP_TEMP 0

/* A column, as a table is created with it. */
struct sm_column_spec_t {
    const char* name;
    uint8_t     type_code;  /* sm2/TYPE.md section 3 */
    int32_t     typmod;
    bool        not_null;
    const char* default_expr = nullptr; /* the host's default, opaque */
    sm_identity_t identity = SM_IDENTITY_NONE;
    uint64_t    identity_seq = 0; /* an identity column's sequence */
    const char* on_update_expr = nullptr; /* the host's update default */
    /* Its NOT NULL constraint's name; nullptr: sm3 makes one. */
    const char* not_null_name = nullptr;
    /*
     * A generated column (GENERATED.md): default_expr is its
     * expression, generated_reads the 0-based places of the columns
     * it reads.
     */
    sm_generated_t       generated = SM_GENERATED_NONE;
    std::vector<int32_t> generated_reads = {};
};

/*
 * A key column, as an index is created with it; no collation yet.
 * With attnum -1 it is an expression, which has no column behind
 * it and so gives its own type code and typmod.
 */
struct sm_index_key_spec_t {
    int32_t attnum;         /* the column's 0-based place; -1: expression */
    bool    desc;
    bool    nulls_first;
    uint8_t type_code;      /* an expression's (sm2/TYPE.md section 3) */
    int32_t typmod;         /* an expression's */
};

/* A column of a table definition. */
struct sm_column_def_t {
    std::string name;
    uint8_t     type_code;
    int32_t     typmod;
    bool        not_null;
    bool        dropped;
    bool        has_default;
    std::string default_expr; /* the host's, opaque; "" if none */
    sm_identity_t identity;
    uint64_t    identity_seq; /* an identity column's sequence */
    bool        has_on_update;
    std::string on_update_expr; /* the host's update default; "" if none */
    uint64_t    not_null_oid;   /* its NOT NULL constraint; 0 if none */
    std::string not_null_name;  /* its name (NOTNULL.md) */
    sm_generated_t generated = SM_GENERATED_NONE; /* (GENERATED.md) */
    std::vector<int32_t> generated_reads; /* the columns it reads */
};

/* Where an index's build stands (sm3::index_state_t). */
enum sm_index_state_t {
    SM_INDEX_PENDING  = 0,  /* maintained, not yet filled; not scanned */
    SM_INDEX_VALID    = 1,
    SM_INDEX_FAILED   = 2,  /* its build failed; it can only be dropped */
    SM_INDEX_BUILDING = 3   /* pending, and being filled now */
};

/*
 * An index of a table definition: its key and INCLUDE columns, by
 * 0-based place in the table and as sm2 lays them out; where its
 * build stands; and, if the build failed, the error it failed
 * with and that error's message.
 */
struct sm_index_def_t {
    uint64_t                     oid;
    std::string                  name;
    bool                         unique;
    std::vector<int32_t>         key_attnums;
    std::vector<sm_key_column_t> key;
    std::vector<int32_t>         include_attnums;
    std::vector<sm_attribute_t>  include;
    sm_index_state_t             state;
    int                          error;   /* SM_OK unless failed */
    std::string                  reason;
    /*
     * A partial or an expression index: eval is its predicate and
     * its expressions as the host gave them, empty for a plain
     * index; reads the columns they read. A key column that is an
     * expression has -1 in key_attnums.
     */
    std::string                  eval;
    std::vector<int32_t>         reads;
    bool                         primary = false; /* the primary key */
    bool                         constraint = false; /* of a UNIQUE or PRIMARY KEY constraint */
    bool                         tree = false; /* a B+tree of its own pages (../BTREEINDEX.md) */
};

/*
 * A foreign key of a table, its child (FOREIGNKEY.md): the parent,
 * ref_table, its unique index on ref_columns, and the column pairs
 * by 0-based place. The actions, the match type and deferrable are
 * the host's to act on; sm only keeps them, and host, the host's
 * bytes.
 */
struct sm_fkey_def_t {
    uint64_t             oid = 0;
    std::string          name;
    uint64_t             ref_table = 0;
    uint64_t             ref_index = 0;
    std::vector<int32_t> columns;
    std::vector<int32_t> ref_columns;
    sm_fk_action_t       on_update = SM_FK_NO_ACTION;
    sm_fk_action_t       on_delete = SM_FK_NO_ACTION;
    sm_fk_match_t        match = SM_FK_MATCH_SIMPLE;
    bool                 deferrable = false;
    bool                 deferred = false;
    bool                 validated = true; /* the rows there were checked */
    std::string          host;
};

/*
 * A check constraint of a table (CHECK.md): the columns its
 * expression reads, by 0-based place, and host, the host's bytes:
 * the expression and its flags, which sm never reads. The host checks
 * the rows; validated is its word that the rows there were checked.
 */
struct sm_check_def_t {
    uint64_t             oid = 0;
    std::string          name;
    std::vector<int32_t> columns;
    bool                 validated = true;
    std::string          host;
};

/* A foreign key that references a table: its child, and its oid. */
struct sm_fkey_ref_t {
    uint64_t table;
    uint64_t fkey;
};

/* sm_table_def_t's version while its transaction has changed it. */
#define SM_VERSION_OWN UINT64_MAX

/*
 * A table definition: its columns, with schema their attributes
 * as sm2 lays a row out by, and its indexes.
 *
 * version tells a host when what it caches of the table has gone
 * stale: it is the count of the catalog's publish that last changed
 * the definition or the table's statistics, or made one of its
 * indexes valid, and SM_VERSION_OWN while the transaction reading it
 * has changed the definition or the statistics and not committed.
 * Read under the table-oid lock IS or IX, it changes only by an
 * analyze or an index made valid, which no DDL's X keeps out.
 */
struct sm_table_def_t {
    uint64_t                     oid;
    uint64_t                     nspoid;
    std::string                  name;
    std::vector<sm_column_def_t> columns;
    std::vector<sm_attribute_t>  schema;
    std::vector<sm_index_def_t>  indexes;
    uint64_t                     version = 0;
    std::vector<sm_fkey_def_t>   fkeys;         /* its own */
    std::vector<sm_fkey_ref_t>   referenced_by; /* those that reference it */
    std::vector<sm_check_def_t>  checks;        /* its check constraints */
    bool column_store = false; /* a column store table (../COLSTORE.md) */
};

/*
 * The namespaces' epoch: the count of the catalog's publish that last
 * made or dropped a namespace. A namespace's lookup by name takes no
 * lock, so a host caching namespaces, or a search path over them,
 * drops them when the epoch has moved.
 */
uint64_t sm_cat_namespace_epoch(sm_session_t* session);

/*
 * The catalog's epoch as the session sees it: a number that moves
 * whenever a DDL, an analyze or an index made valid is published to
 * what the session looks up, its temporary tables' changes among
 * them; UINT64_MAX while the session's transaction has DDL of its
 * own. A host that caches what it looks up -- names, statistics,
 * sizes -- reads it before each lookup, and keeps an answer while it
 * reads the same (../dg/SCHEMACACHE.md).
 */
uint64_t sm_cat_epoch(sm_session_t* session);

/*
 * The count of the catalog's publishes, whatever the session's own
 * transaction has done: one load, for a host that asks at every lock
 * and makes its own DDL known to itself. A publish that moves
 * sm_cat_namespace_epoch() moves this after, so one who reads this
 * moved reads that moved too.
 */
uint64_t sm_cat_publishes(sm_session_t* session);

/*
 * Create the namespace name, SQL's schema, in the session's
 * transaction, which sees it at once and others at commit; its oid
 * is set in oid. A name another namespace has fails with
 * SM_ERR_DUPKEY.
 */
int sm_cat_create_namespace(sm_session_t* session, const char* name,
                            uint64_t* oid);

/*
 * Drop the namespace oid. One that still holds a table, a
 * collation, a sequence or a view fails with SM_ERR_INUSE, and
 * SM_NSP_PG_CATALOG and SM_NSP_PUBLIC with SM_ERR_INVALID.
 */
int sm_cat_drop_namespace(sm_session_t* session, uint64_t oid);

/*
 * The oid of the namespace named name, as the session's transaction
 * sees it: 0, or 1 if there is none.
 */
int sm_cat_namespace_oid(sm_session_t* session, const char* name,
                         uint64_t* oid);

/*
 * The name of the namespace oid, as the session's transaction sees
 * it, into name: 0, or 1 if there is none.
 */
int sm_cat_namespace_name(sm_session_t* session, uint64_t oid,
                          std::string& name);

/*
 * The names of the namespaces, sorted, as the session's transaction
 * sees them, into names, which it replaces.
 */
int sm_cat_list_namespaces(sm_session_t* session,
                           std::vector<std::string>& names);

/*
 * The oid of the table named name in nspoid, as the session's
 * transaction sees it: 0, or 1 if there is none. It takes no
 * lock: sm_tbl_open then finds a table dropped since.
 */
int sm_cat_table_oid(sm_session_t* session, uint64_t nspoid,
                     const char* name, uint64_t* oid);

/*
 * The names of the tables in nspoid, sorted, as the session's
 * transaction sees them, into names, which it replaces.
 */
int sm_cat_list_tables(sm_session_t* session, uint64_t nspoid,
                       std::vector<std::string>& names);

/*
 * The definition of the table named name in nspoid, as the
 * session's transaction sees it, into out: 0, or 1 if there is
 * none. It takes no lock, so a DDL that commits meanwhile is not
 * waited for: it is for listing tables, as a catalog query does,
 * not for using one, which sm_tbl_open is for.
 */
int sm_cat_table_def(sm_session_t* session, uint64_t nspoid,
                     const char* name, sm_table_def_t& out);

/* As sm_cat_table_def, of the table oid: 0, or 1 if there is none. */
int sm_cat_table_def_oid(sm_session_t* session, uint64_t oid,
                         sm_table_def_t& out);

/*
 * The version of the table oid (sm_table_def_t's) as the session's
 * transaction sees it, into *version: 0, or 1 if there is none.
 * It takes no lock and copies no definition: a host that caches
 * the table asks it whether what it has is still current.
 */
int sm_cat_table_version_oid(sm_session_t* session, uint64_t oid,
                             uint64_t* version);

/* The index named name in nspoid, and its table: 0, or 1 if none. */
int sm_cat_index_oid(sm_session_t* session, uint64_t nspoid,
                     const char* name, uint64_t* table, uint64_t* index);

/* The table of the index index, with no lock: 0, or 1 if none has it. */
int sm_cat_index_table(sm_session_t* session, uint64_t index, uint64_t* table);

/*
 * Create the sequence name in nspoid, SQL's CREATE SEQUENCE, in the
 * session's transaction, handing out start, start + increment, ...;
 * its oid is set in oid. Its name is a relation's: one a table or
 * an index of nspoid has fails with SM_ERR_DUPKEY. An increment of
 * 0 fails with SM_ERR_INVALID.
 */
int sm_cat_create_sequence(sm_session_t* session, uint64_t nspoid,
                           const char* name, uint64_t start,
                           uint64_t increment, uint64_t* oid);

/*
 * Drop the sequence oid, in the session's transaction. One a
 * column owns fails with SM_ERR_INUSE.
 */
int sm_cat_drop_sequence(sm_session_t* session, uint64_t oid);

/*
 * Make the column attnum (0-based) of the table table own the
 * sequence oid, SQL's ALTER SEQUENCE ... OWNED BY, in the session's
 * transaction: dropping the table or the column drops it. Table 0
 * is OWNED BY NONE. A table in another namespace, or a column it
 * does not have, fails with SM_ERR_INVALID; an identity column's
 * sequence, which is its for good, with SM_ERR_INUSE.
 */
int sm_cat_own_sequence(sm_session_t* session, uint64_t oid, uint64_t table,
                        int32_t attnum);

/*
 * The oid of the sequence named name in nspoid, as a table's oid is
 * found by its name: the transaction's own creates and drops, then
 * every committed sequence, not as of the transaction's snapshot --
 * 0, or 1 if there is none. It reads no store.
 */
int sm_cat_sequence_oid(sm_session_t* session, uint64_t nspoid,
                        const char* name, uint64_t* oid);

/*
 * The namespace and name of the sequence oid, as sm_cat_sequence_oid
 * finds a sequence by them: 0, or 1 if there is no such sequence, an
 * oid of a table or an index among them. It reads no store.
 */
int sm_cat_sequence_name(sm_session_t* session, uint64_t oid,
                         uint64_t* nspoid, std::string& name);

/* A sequence: its namespace, name, START and INCREMENT, and owner. */
struct sm_sequence_def_t {
    uint64_t    nspoid;
    std::string name;
    uint64_t    start;
    uint64_t    increment;
    uint64_t    owner;        /* the table whose column owns it, or 0 */
    int32_t     owner_attnum; /* that column, 0-based, or -1 */
};

/*
 * The sequence oid, as the session's transaction, which must be
 * open, sees it, into out: 0, or 1 if there is no such sequence.
 */
int sm_cat_sequence_def(sm_session_t* session, uint64_t oid,
                        sm_sequence_def_t* out);

/*
 * The names of the sequences in nspoid, sorted, as
 * sm_cat_sequence_oid finds them, into names. It needs no open
 * transaction.
 */
int sm_cat_list_sequences(sm_session_t* session, uint64_t nspoid,
                          std::vector<std::string>& names);

/*
 * Hand out the next value of the sequence oid. It is not
 * transactional: a rollback does not give it back. A sequence not
 * there, as the session's transaction sees it, fails with
 * SM_ERR_NOTFOUND; one past UINT64_MAX with SM_ERR_INVALID.
 */
int sm_cat_nextval(sm_session_t* session, uint64_t oid, uint64_t* out);

/*
 * ---- views (VIEW.md) ----
 *
 * A view is a name in a namespace, a relation's, with the host's
 * query behind it: sm keeps the query and never reads it, and keeps
 * the view true to the relations it reads. A view has a table's
 * oid lock: a query takes it SM_LOCKMODE_IS, and DDL on the view
 * SM_LOCKMODE_EX, so each waits for the other.
 */

/* A relation a view reads: a table's column, 0-based, or -1 for all. */
struct sm_view_read_t {
    uint64_t relation;
    int32_t  attnum;
};

/* A view: its namespace, name, the host's query and what it reads. */
struct sm_view_def_t {
    uint64_t                    nspoid = 0;
    std::string                 name;
    std::string                 query;    /* the host's, opaque */
    std::string                 options;  /* the host's, or empty */
    std::vector<sm_view_read_t> reads;
    uint64_t                    version = 0;
};

/*
 * Create the view name in nspoid, in the session's transaction; its
 * oid is set in oid. def's query, options and reads are kept, and
 * its name, namespace and version ignored. Each relation read is
 * locked SM_LOCKMODE_IS to the end of the transaction, and must be
 * a table, with a live column where one is named, or a view, with
 * none named: or SM_ERR_NOTFOUND, or SM_ERR_INVALID. SM_NSP_TEMP
 * makes a temporary view, the session's (VIEW.md section 12), which
 * alone may read a temporary table or view: a permanent one that
 * would is SM_ERR_INVALID. A name a relation of nspoid has, or for a
 * temporary view one of the session's temporary relations, is
 * SM_ERR_DUPKEY.
 */
int sm_cat_create_view(sm_session_t* session, uint64_t nspoid,
                       const char* name, const sm_view_def_t& def,
                       uint64_t* oid);

/*
 * Replace the query, options and reads of the view oid with def's,
 * SQL's CREATE OR REPLACE VIEW, under its lock SM_LOCKMODE_EX. The
 * reads are checked as sm_cat_create_view's, and one that reaches
 * the view itself, through other views, is SM_ERR_INVALID.
 */
int sm_cat_replace_view(sm_session_t* session, uint64_t oid,
                        const sm_view_def_t& def);

/* Rename the view oid, under its lock SM_LOCKMODE_EX. */
int sm_cat_rename_view(sm_session_t* session, uint64_t oid, const char* name);

/*
 * Drop the view oid, under its lock SM_LOCKMODE_EX. One another
 * view reads is SM_ERR_INUSE: the host drops those first, for
 * CASCADE. So is a table, a column or a namespace a view reads or
 * holds, to sm_cat_drop_table, sm_cat_drop_column and
 * sm_cat_drop_namespace. Another session's temporary view, a reader
 * sm_cat_view_readers gives as other, takes no lock: once this
 * transaction commits, its session sees it no more, nor its own
 * temporary views that read it, and drops them at its next
 * transaction (VIEW.md section 12.4).
 */
int sm_cat_drop_view(sm_session_t* session, uint64_t oid);

/*
 * Take the view oid's lock in mode, held to the end of the
 * transaction, and set *version to its version under the lock, as
 * sm_table_def_t's of a table: 0, or 1 if there is no such view,
 * one dropped while the caller waited among them.
 */
int sm_cat_lock_view(sm_session_t* session, uint64_t oid, sm_lockmode_t mode,
                     uint64_t* version);

/*
 * The oid of the view named name in nspoid, as the session's
 * transaction sees it, with no lock: 0, or 1 if there is none.
 */
int sm_cat_view_oid(sm_session_t* session, uint64_t nspoid, const char* name,
                    uint64_t* oid);

/*
 * The view oid, as the session's transaction sees it, with no lock,
 * into out: 0, or 1 if there is none.
 */
int sm_cat_view_def(sm_session_t* session, uint64_t oid, sm_view_def_t& out);

/*
 * The names of the views in nspoid, sorted, as the session's
 * transaction sees them, into names, which it replaces.
 */
int sm_cat_list_views(sm_session_t* session, uint64_t nspoid,
                      std::vector<std::string>& names);

/*
 * A view that reads a relation: its oid, name and what it reads, and
 * whether it is another session's temporary view, which
 * sm_cat_view_def does not find (VIEW.md section 12.3).
 */
struct sm_view_reader_t {
    uint64_t                    oid;
    std::string                 name;
    std::vector<sm_view_read_t> reads;
    bool                        other = false;
};

/*
 * The views that read the relation oid, a table or a view, directly,
 * sorted by oid, as the session's transaction sees them, and other
 * sessions' temporary views that do, but those the transaction has
 * dropped, into views, which it replaces.
 */
int sm_cat_view_readers(sm_session_t* session, uint64_t oid,
                        std::vector<sm_view_reader_t>& views);

/*
 * Wait until the build of the table's index has ended. An index
 * made on a committed table is built in the background, and may
 * not be scanned until it is valid; this is for a caller that
 * wants it at once. Returns 0 once it is valid. If the build
 * failed it fails with the build's own error, code and message,
 * as the index keeps them; SM_ERR_INTRANS inside a transaction;
 * SM_ERR_NOTFOUND if there is no such table or index;
 * SM_ERR_INVALID if it is pending and no build of it runs.
 *
 * An interrupt to the calling thread that stops the work, as the host's
 * stop function judges it (sm_sys.h), ends the wait with
 * SM_ERR_INTERRUPTED, for the caller to act on.
 */
int sm_cat_index_wait(sm_session_t* session, uint64_t table, uint64_t index);

/*
 * The host's evaluator of partial and expression indexes
 * (../INDEXBUILD.md section 2). The stack evaluates nothing
 * itself: where it must know whether a row belongs in such an
 * index, and what its expression key columns are, it calls this.
 *
 * It is given the table's oid and the index's, the index's eval
 * as it was given to sm_cat_create_index, and a row image as n
 * values and null flags, one per column; a by-reference value
 * points at memory good only for the call. It sets *belongs, and
 * for each key column that is an expression, in key order, puts
 * the value's bytes in out -- a by-value type's bytes, a
 * fixed-width type's, or a varlena for a variable-width one -- or
 * sets its flag in out_isnull; both come sized to the count of
 * expression columns. It returns 0, or -1 with the error set.
 *
 * It is noexcept: it runs on the index build's workers and
 * inside a write, where what it throws has nowhere to go. It
 * fails by returning -1; an evaluator not declared noexcept is
 * not accepted, and one that throws all the same ends the
 * process. It must give the same answer for the same row every
 * time. It may be called from any thread,
 * the index build's workers among them, and must not call this
 * API, on any session: sm holds buffers of the thread while it runs,
 * and a call would write over them.
 */
typedef int (*sm_index_eval_fn)(void* ctx, uint64_t table, uint64_t index,
                                const std::string& eval,
                                const sm_datum_t* values, const bool* isnull,
                                size_t n, bool* belongs,
                                std::vector<std::string>& out,
                                bool* out_isnull) noexcept;

/*
 * Give env its evaluator: once, before any database is opened,
 * since opening one may at once resume the build of such an
 * index. Without one, no partial or expression index can be
 * created, and a write to a table that has one fails.
 */
int sm_set_index_evaluator(sm_env_t* env, sm_index_eval_fn fn, void* ctx);

/*
 * TOAST: a row's long values stored out of line
 * (../TOAST.md section 2).
 *
 * Off, the default, every value is in its row's tuple, and a row
 * is at most 65535 bytes. A host turns it on to say it reads TOAST
 * pointers: a tuple may then hold, where a variable-width value
 * was, a pointer to it, 22 bytes whose first is 0x01, which
 * sm_datum_is_toast tells and sm_tbl_fetch reads. sm moves a row's
 * longest values out once its tuple passes 2000 bytes.
 *
 * A column store table's row group holds a value past 2,048 bytes in
 * its annex, with TOAST on or off (../COLANNEX_PLAN.md): a scan of
 * it gives an annex pointer, 31 bytes whose first is 0x01 and second
 * 0x41, which sm_datum_is_toast tells too, and sm_tbl_fetch and
 * sm_toast_fetch read. Given back to a write, it is read, and the
 * value written.
 *
 * A write is given values. One of the row's own pointers, given
 * back to sm_tbl_update for a column it leaves alone, is kept
 * without a write; sm_tbl_insert given a pointer stores a copy of
 * its value. An index is made of values always: its key and its
 * INCLUDE columns are fetched, so an entry never holds a pointer,
 * and is held to 65535 bytes itself. sm_tbl_analyze counts a value
 * out of line as too wide to sort, and fetches none.
 */

/*
 * Turn TOAST on or off for env, before any database is opened.
 * Not to be turned off again over tables written with it on.
 */
int sm_set_toast(sm_env_t* env, int on);

/*
 * The btree reaper's threads a database gets, 4 by default, set
 * before any database is opened (../BTREEINDEX.md §9). 0 runs none: for a
 * test, which runs a pass itself by sm_reaper_run. A negative
 * count is SM_ERR_INVALID.
 */
int sm_set_reaper_workers(sm_env_t* env, int workers);

/* One pass of dbname's btree reaper, on this thread: for tests. */
int sm_reaper_run(sm_env_t* env, const char* dbname);

/*
 * Whether val, a non-null variable-width value, is a TOAST pointer or
 * an annex pointer.
 */
static inline bool sm_datum_is_toast(sm_datum_t val) {
    return *(const char*)val == 1;
}

/*
 * ---- tables: a row and its index entries, sm3's ----
 *
 * An open table: its definition under the table-oid lock, its heap
 * and its indexes. A write through it keeps every index of the
 * table in step with the heap (../INDEXBUILD.md section 2).
 */
typedef struct sm_tbl_t sm_tbl_t;

/*
 * Open the table oid in the session's transaction, taking its
 * table-oid lock in mode, held to the end of the transaction:
 * SM_LOCKMODE_IS to read its rows, SM_LOCKMODE_IX, SIX or EX
 * to write them. Its definition cannot change until then. A table
 * dropped while the caller waited is SM_ERR_NOTFOUND. The handle
 * is good for this transaction only; close it before or after the
 * transaction ends.
 */
int sm_tbl_open(sm_session_t* session, uint64_t oid, sm_lockmode_t mode,
                sm_tbl_t** out);

/*
 * As sm_tbl_open, but never waiting for the table-oid lock: 0 with
 * the table open in *out; 1, with nothing taken and *out untouched,
 * if another transaction holds the lock in a mode that conflicts; or
 * -1. SQL's LOCK TABLE ... NOWAIT fails on 1.
 */
int sm_tbl_tryopen(sm_session_t* session, uint64_t oid, sm_lockmode_t mode,
                   sm_tbl_t** out);

/* Close a table; NULL is a no-op. */
void sm_tbl_close(sm_tbl_t* tbl);

/* The closed handles the session keeps for its next opens of a table. */
size_t sm_tbl_parked(const sm_session_t* session);

/*
 * The table's definition, valid until sm_tbl_close; NULL, with the
 * error set, if it cannot be built. The first call builds it, so
 * its index states and version are as of that call; the columns
 * and indexes are the open's.
 */
const sm_table_def_t* sm_tbl_def(const sm_tbl_t* tbl);

/*
 * The table's version, sm_table_def_t's, as its session sees it
 * now: changed by a DDL, an ANALYZE or an index made valid, and
 * UINT64_MAX while the session's transaction has changed the table
 * or its statistics and not committed, through every such change.
 * It copies nothing: a host that only checks what it caches of the
 * table asks this, not sm_tbl_def.
 */
uint64_t sm_tbl_version(const sm_tbl_t* tbl);

/*
 * The writes. Each is the heap write, then a write or two to every
 * index it changes, and sets no savepoint: one that fails after
 * its first step leaves the earlier steps done, and the caller
 * rolls back to a savepoint of its own, or aborts, before going
 * on. SM_ERR_UPDATED needs no rollback; it comes from the heap
 * write, the first step. A table not opened to write fails with
 * SM_ERR_INVALID, and a row with a NULL in a NOT NULL column with
 * SM_ERR_NOTNULL; both before anything is written. A key a unique
 * index holds already is SM_ERR_DUPKEY, the index's oid in
 * sm_errdup().
 */

/*
 * Insert a row of n values and null flags; *id is its _id, 0 in a
 * table with a primary key, whose rows have none (../ROWSTORE.md §2.2).
 */
int sm_tbl_insert(sm_tbl_t* tbl, const sm_datum_t* values,
                  const bool* isnull, size_t n, uint64_t* id);

/*
 * Insert a row unless a row already has its key in one of the
 * narbiters unique indexes arbiters names by oid, or in any unique
 * index of the table if narbiters is 0: INSERT ... ON CONFLICT.
 * Returns 0 with the new row's _id in *id, as sm_tbl_insert's; 1,
 * with nothing written, with the _id of the row that has the key, 0
 * in a table with a primary key, and its tuple in *row if wanted,
 * from which the caller takes its key; or -1.
 *
 * It finds a conflict before the row is written, and leaves
 * nothing locked by it: it waits for a transaction that has
 * inserted the key and not yet ended, and takes no lock on the
 * key but the row's own entry, once inserted. Above READ
 * COMMITTED a key taken since the snapshot fails the call and the
 * transaction. A duplicate in a unique index that is not an
 * arbiter fails with SM_ERR_DUPKEY, as sm_tbl_insert's does.
 *
 * The row found is not locked: for DO UPDATE the caller locks it
 * (sm_tbl_lock), and if it is gone by then, calls this again.
 */
int sm_tbl_insert_arbiter(sm_tbl_t* tbl, const sm_datum_t* values,
                          const bool* isnull, size_t n,
                          const uint64_t* arbiters, size_t narbiters,
                          uint64_t* id, std::string* row = nullptr);

/*
 * A BULK LOAD (BULKLOAD.md section 5, section 13): many rows into
 * one table, for COPY, a restore, CREATE TABLE AS.
 *
 * A load, on a table opened to write:
 * 1. Call sm_tbl_load_begin.
 * 2. Call sm_tbl_load_add for each row.
 * 3. Call sm_tbl_load_end.
 * The rows are the transaction's own, as inserted ones are: no one
 * else sees them before it commits, and an abort leaves none.
 *
 * Into an EMPTY table -- a new one, a truncated one, any whose
 * store holds no version of a row -- the rows are written to
 * sorted files that the store takes whole when the load ends,
 * past its log and its compactions. A duplicate key among them is
 * found when the load ends, not at its row. For that the lock of
 * a table not temporary is taken exclusive, to the end of the
 * transaction: no one else reads or writes the table meanwhile.
 * The lock is taken only if it is free when the load begins; the
 * load never waits for it, and with another transaction using the
 * table, even to read, the rows are inserted instead. A table with
 * a unique tree has its rows inserted always. The first row that
 * must be stored out of line (sm_set_toast), or is too long,
 * ends the files: what was handed over goes into the table, and
 * the rest are inserted.
 *
 * Into a table that has rows, every row is inserted, as
 * sm_tbl_insert would, and no lock is taken but the table's own.
 *
 * While a load into files is under way the transaction
 * cannot commit, set a savepoint or roll back to one, and the
 * table's other writes fail with SM_ERR_INVALID. After one the
 * transaction cannot be prepared. After a failed call the
 * transaction is to be aborted; a load not ended is ended by its
 * transaction's end, and its handle freed by sm_tbl_close. One
 * failure may be followed: sm_tbl_load_add's SM_ERR_INTERRUPTED, an
 * interrupt found before the row went in, after which the same row
 * may be handed again. A load's sorts stop for an interrupt only
 * between rows and at sm_tbl_load_end, and then only as the host's
 * stop function judges it (sm_sys.h's sm_set_stop_fn).
 */
int sm_tbl_load_begin(sm_tbl_t* tbl);

/* Hand over one row of n values and null flags; *id as sm_tbl_insert's. */
int sm_tbl_load_add(sm_tbl_t* tbl, const sm_datum_t* values,
                    const bool* isnull, size_t n, uint64_t* id);

/* End the load: every row handed over is in the table. */
int sm_tbl_load_end(sm_tbl_t* tbl);

/*
 * Replace the row with _id id, in a table without a primary key,
 * whose key the _id is: a table with one names its row by its key
 * (sm_row_key_t, below), and SM_ERR_INVALID here. The calls below by
 * _id are so. With ref, the tuple replaced -- at read committed the
 * newest, not the one the caller read -- is pinned into *ref, and
 * *old and *len view it until the pin is released. The row *ref held
 * before is released only when the write succeeds, so values may
 * point into it. On failure *old is NULL, and *ref keeps what it
 * held. old and len may both be NULL, for a caller that reads the row by
 * its ref (sm_pin_deform). A column store table's row in a row group is
 * then given at any length; its tuple, if asked, fails the call after
 * the write when it is longer than 65,535 bytes, with *ref zero.
 */
int sm_tbl_update(sm_tbl_t* tbl, uint64_t id, const sm_datum_t* values,
                  const bool* isnull, size_t n, sm_pin_ref_t* ref = nullptr,
                  const void** old = nullptr, size_t* len = nullptr);

/* Delete the row with _id id; ref, old and len as sm_tbl_update's. */
int sm_tbl_delete(sm_tbl_t* tbl, uint64_t id, sm_pin_ref_t* ref = nullptr,
                  const void** old = nullptr, size_t* len = nullptr);

/*
 * A column store table's row by its name (place, id), place the one
 * sm_row_scan_place gave, rg_id 0 for the delta store
 * (../COLSTORE.md §8, §9): sm3's tbl_delete_at and tbl_update_at.
 * At read committed, a row updated since fails with SM_ERR_UPDATED;
 * the caller reads it again by (rg_id 0, id).
 */
int sm_tbl_delete_at(sm_tbl_t* tbl, sm_row_place_t place, uint64_t id);
int sm_tbl_update_at(sm_tbl_t* tbl, sm_row_place_t place, uint64_t id,
                     const sm_datum_t* values, const bool* isnull, size_t n);

/*
 * Seal a row group of the delta store of column store table oid, in
 * a transaction of its own at read committed, which it begins and
 * ends: the session has none (../COLSTORE.md §10). *sealed says
 * whether one was; with too few rows, the transaction aborts.
 */
int sm_tbl_seal(sm_session_t* session, uint64_t oid, bool* sealed);

/*
 * A version of a row group of a column store table, as the
 * transaction sees it (../COLSTORE.md §4.4): for tests.
 */
typedef struct sm_rg_info_t {
    uint64_t rg_id;
    uint32_t ver;     /* the row group's version, 0 to 3 */
    uint32_t rows;    /* its rows */
    uint32_t dead;    /* its rows deleted */
} sm_rg_info_t;

/*
 * The versions of row groups of a column store table that the
 * transaction sees, in (rg_id, ver) order: the first cap into out, and the
 * count of all into *n. For tests.
 */
int sm_tbl_row_groups(sm_tbl_t* tbl, sm_rg_info_t* out, size_t cap,
                      size_t* n);

/* The jobs of the sealer (../COLSTORE.md §11), to run by hand. */
typedef enum sm_rg_job_t {
    SM_RG_COMPACT,   /* the next version, or elimination at the last (§11.2) */
    SM_RG_ELIMINATE, /* the live rows into the delta store (§11.3) */
    SM_RG_CLEANUP    /* an old version's deletes entry (§11.4) */
} sm_rg_job_t;

/*
 * Run job on version ver of row group rg_id of a column store table,
 * in the session's transaction, at read committed: *done says whether it did, false
 * when it gave up on a writer or a lock holder, or must wait for the
 * watermark. For tests.
 */
int sm_tbl_rg_job(sm_tbl_t* tbl, sm_rg_job_t job, uint64_t rg_id,
                  uint32_t ver, bool* done);

/*
 * The rows deleted from version ver of row group rg_id of a column
 * store table that the transaction sees, of a version gone from it too, into *n. For
 * tests.
 */
int sm_tbl_rg_deletes(sm_tbl_t* tbl, uint64_t rg_id, uint32_t ver,
                      uint32_t* n);

/*
 * Give the column store tables of the session's catalog row groups
 * of rows rows, 1 to 10,000, or to 1,024 in a debug build
 * (../COLSTORE.md §7), before they have rows. The default is 10,000,
 * and 1,000 in a debug build
 * (../../BUILDING.md). For tests.
 */
int sm_set_rg_rows(sm_session_t* session, uint32_t rows);

/*
 * Give the column store tables of the session's catalog row groups
 * full at bytes bytes of values, 1 to 128 MB (../COLSTORE.md §7),
 * before they have rows. The default is 128 MB, and 1 MB in a debug
 * build. For tests.
 */
int sm_set_rg_bytes(sm_session_t* session, uint64_t bytes);

/*
 * Give the column store tables of the session's catalog row groups
 * full at bytes bytes in all, their annexed values' lengths included,
 * 1 to 4 GB (../COLANNEX_PLAN.md §6.1), before they have rows. The
 * default is 4 GB, and 16 MB in a debug build. For tests.
 */
int sm_set_rg_total_bytes(sm_session_t* session, uint64_t bytes);

/*
 * Wait until the seal's job of the session's database has nothing
 * to do: the tables a commit queued are sealed (../COLSTORE.md
 * §10.4). For tests.
 */
int sm_seal_wait(sm_session_t* session);

/*
 * Read the row with _id id: 0 with its tuple, 1 if none, or -1. The
 * tuple is valid only until the next call on this session.
 */
int sm_tbl_read(sm_tbl_t* tbl, uint64_t id, const void** tuple,
                size_t* len);

/*
 * Read the newest committed version of the row with _id id, which a
 * read committed writer does after SM_ERR_UPDATED, before it
 * writes again.
 */
int sm_tbl_read_latest(sm_tbl_t* tbl, uint64_t id, const void** tuple,
                       size_t* len);

/* What sm_tbl_read_keys keeps between calls (sm_tbl_read_batch_new). */
typedef struct sm_read_batch_t sm_read_batch_t;

/*
 * Read the rows at n keys, as index entries name them, each into a
 * pin as sm_tbl_read_key does, in one call (../ROWSTORE.md): key
 * i's row in refs[i], tuples[i] and tuple_lens[i], rc[i] 0, or rc[i]
 * 1 with refs[i] zero if there is none. batch, if given, is the
 * scan's, kept from one call to the next. Returns 0, or -1 on an
 * error, every ref then zero.
 */
int sm_tbl_read_keys(sm_tbl_t* tbl, const void* const* keys,
                     const size_t* lens, size_t n, sm_pin_ref_t* refs,
                     const void** tuples, size_t* tuple_lens, int* rc,
                     sm_read_batch_t* batch = nullptr);

/*
 * A read batch: what sm_tbl_read_keys keeps from one call to the next
 * of a scan that reads index's rows in batches (../ROWSTORE.md §7.3),
 * passed to each. *out is NULL on failure. The caller frees it with
 * sm_read_batch_free, before the session closes; one left unfreed at
 * the transaction's end holds no RocksDB files.
 */
int sm_tbl_read_batch_new(sm_tbl_t* tbl, uint64_t index,
                          sm_read_batch_t** out);

/* Free a read batch; NULL is a no-op. */
void sm_read_batch_free(sm_read_batch_t* batch);

/*
 * Read the row at key, as an index entry names it (sm_idx_scan_row),
 * into a pin as sm_tbl_read does. 0, 1 if none, or -1.
 */
int sm_tbl_read_key(sm_tbl_t* tbl, const void* key, size_t len,
                    sm_pin_ref_t* ref, const void** tuple, size_t* tlen);

/*
 * sm_tbl_read into a pin, with no copy: the tuple is valid until
 * the pin *ref then names is released. A pin *ref names already
 * is released first; on 1 or -1 *ref is zero. tuple and len may both be
 * NULL, for a caller that reads the row by its ref (sm_pin_deform): so
 * alone is a column store table's row read that is longer than a tuple,
 * 65,535 bytes.
 */
int sm_tbl_read(sm_tbl_t* tbl, uint64_t id, sm_pin_ref_t* ref,
                const void** tuple, size_t* len);

/* sm_tbl_read_latest into a pin, as sm_tbl_read into one. */
int sm_tbl_read_latest(sm_tbl_t* tbl, uint64_t id, sm_pin_ref_t* ref,
                       const void** tuple, size_t* len);

/*
 * Lock the row with _id id in mode without writing it, to the end
 * of the transaction, in a row mode (../LOCKMGR.md §1.13):
 * SM_LOCKMODE_KS, as a foreign key check locks the parent row,
 * which an update that keeps the row's key passes; SM_LOCKMODE_SH,
 * as SELECT ... FOR SHARE, which every writer waits for;
 * SM_LOCKMODE_NKU, as FOR NO KEY UPDATE; or SM_LOCKMODE_EX, as FOR
 * UPDATE. NKU and EX need the table opened to write. The row need not
 * exist. It waits as a write does. A row the transaction changed
 * after the running statement began is not locked:
 * SM_ERR_SELFMODIFIED, as a write of it, which a FOR UPDATE cursor
 * passes over.
 */
int sm_tbl_lock(sm_tbl_t* tbl, uint64_t id, sm_lockmode_t mode);

/*
 * As sm_tbl_lock, but never waiting: 0 with the row locked; 1,
 * with nothing taken, if another transaction holds the row in a
 * mode that conflicts or has written it and not yet ended; or -1.
 * SELECT ... FOR UPDATE NOWAIT fails on 1, and SKIP LOCKED passes
 * over the row.
 */
int sm_tbl_trylock(sm_tbl_t* tbl, uint64_t id, sm_lockmode_t mode);

/*
 * A row's name (../ROWSTORE.md §2.1): values and isnull, n of each, the
 * values of its table's primary key's columns in the key's order; in
 * a table without one, its _id alone, an int8. Each call below that
 * takes one is the call of its name by _id, the row named by its
 * key: a null, or an n that is not the key's, fails with
 * SM_ERR_INVALID. A write follows no row that moved.
 */
typedef struct sm_row_key_t {
    const sm_datum_t* values;
    const bool*       isnull;
    size_t            n;
} sm_row_key_t;

int sm_tbl_update(sm_tbl_t* tbl, const sm_row_key_t& key,
                  const sm_datum_t* values, const bool* isnull, size_t n,
                  sm_pin_ref_t* ref = nullptr, const void** old = nullptr,
                  size_t* len = nullptr);
int sm_tbl_delete(sm_tbl_t* tbl, const sm_row_key_t& key,
                  sm_pin_ref_t* ref = nullptr, const void** old = nullptr,
                  size_t* len = nullptr);
int sm_tbl_read(sm_tbl_t* tbl, const sm_row_key_t& key, const void** tuple,
                size_t* len);
int sm_tbl_read(sm_tbl_t* tbl, const sm_row_key_t& key, sm_pin_ref_t* ref,
                const void** tuple, size_t* len);
int sm_tbl_read_latest(sm_tbl_t* tbl, const sm_row_key_t& key,
                       const void** tuple, size_t* len);
int sm_tbl_read_latest(sm_tbl_t* tbl, const sm_row_key_t& key,
                       sm_pin_ref_t* ref, const void** tuple, size_t* len);
int sm_tbl_lock(sm_tbl_t* tbl, const sm_row_key_t& key, sm_lockmode_t mode);

/*
 * The key's encoding, past the table's relid, into out: what
 * sm_row_scan_key() gives of a row a cursor is on, to tell two rows
 * apart.
 */
int sm_tbl_row_key(sm_tbl_t* tbl, const sm_row_key_t& key, std::string& out);
int sm_tbl_trylock(sm_tbl_t* tbl, const sm_row_key_t& key,
                   sm_lockmode_t mode);

/*
 * Empty the table, as SQL's TRUNCATE: its rows and every index's
 * entries go, in the table's transaction, at the same cost however
 * many there are. The handle must hold the table SM_LOCKMODE_EX,
 * from its open or a bulk load, SM_ERR_INVALID if not. Columns,
 * indexes and the row numbering are kept, so new rows go on from
 * the last _id handed out. The handle stays open on the emptied
 * table; a definition sm_tbl_def has built changes only its
 * version. A transaction that began before the truncate committed
 * and first reads the table after finds it empty, as in PostgreSQL.
 */
int sm_tbl_truncate(sm_tbl_t* tbl);

/*
 * The first n attributes of a row's tuple into values and isnull,
 * n of each, one per column, n at most the table's column count.
 * Every column checks the whole tuple; fewer, only what is read.
 * A by-reference value points into the tuple, so it shares the
 * tuple's lifetime.
 */
int sm_tbl_deform(sm_tbl_t* tbl, const void* tuple, size_t len,
                  sm_datum_t* values, bool* isnull, size_t n);

/*
 * Attributes from to n - 1 of the row ref pins, into values and
 * isnull at those places, each indexed by attribute and at least n
 * long, as sm3::pin_deform: resuming where the last deform of the
 * row stopped, or at attribute 0 if from is before that, filling
 * those places too, and checking only what it reads.
 * A by-reference value points into the row. SM_ERR_INVALID if ref
 * is stale.
 */
int sm_pin_deform(sm_pin_ref_t ref, size_t from, size_t n,
                  sm_datum_t* values, bool* isnull);

/*
 * The ncols attributes that cols names, in ascending order, of the
 * row ref pins, into values and isnull at those places, each indexed
 * by attribute and natts long, as sm3::pin_deform_cols: the others'
 * places are left as they are, and no attribute between is looked
 * at. For a reader that knows the columns it needs.
 * SM_ERR_INVALID if ref is stale, or a column is natts or more.
 */
int sm_pin_deform_cols(sm_pin_ref_t ref, const uint32_t* cols, size_t ncols,
                       sm_datum_t* values, bool* isnull, size_t natts);

/* One attribute of the row ref pins, by ordinal; as sm_tbl_decode. */
int sm_pin_decode(sm_pin_ref_t ref, size_t ordinal, sm_datum_t* val,
                  bool* isnull);

/*
 * Copy the row from pins into a pin of its own, which *ref then names,
 * until sm_unpin: for a caller that keeps a cursor's row past the
 * cursor's next one. What *ref held is not released. 0, or -1 with *ref
 * zero.
 */
int sm_pin_copy(sm_pin_ref_t from, sm_pin_ref_t* ref);

/*
 * The bytes of the row ref pins; SM_ERR_INVALID if ref is stale, and
 * SM_ERR_ROWTOOLONG if a row group's row is longer than a tuple, 65,535
 * bytes.
 */
int sm_pin_tuple(sm_pin_ref_t ref, const void** tuple, size_t* len);

/*
 * One attribute of a row's tuple, by ordinal, into *val and
 * *isnull; a null or dropped attribute sets *isnull.
 */
int sm_tbl_decode(sm_tbl_t* tbl, const void* tuple, size_t len,
                  size_t ordinal, sm_datum_t* val, bool* isnull);

/*
 * Read the value the TOAST pointer or annex pointer val names, one
 * sm_tbl_deform or sm_tbl_decode gave of this table, into *out: its
 * bytes, with no varlena header. It reads as the session's transaction sees the
 * table, so a pointer is to be fetched in the statement that read
 * it. The old tuple sm_tbl_update and sm_tbl_delete hand back
 * names values that write erased: the statement that made the
 * write still sees them (sm_stmt_begin), and no later one does.
 * Fails with SM_ERR_INVALID if val is not a pointer of the table,
 * and SM_ERR_NOTFOUND if the value is gone.
 */
int sm_tbl_fetch(sm_tbl_t* tbl, sm_datum_t val, std::string* out);

/*
 * Read the value the TOAST pointer or annex pointer val names as
 * sm_tbl_fetch does, with no table: the pointer names the store that
 * holds the value.
 * The table it was read from is open in the session's transaction,
 * which keeps the store from being dropped. Fails with
 * SM_ERR_INVALID if val is not a pointer, and SM_ERR_NOTFOUND if
 * the value is gone.
 */
int sm_toast_fetch(sm_session_t* session, sm_datum_t val, std::string* out);

/*
 * Whether the session may scan the table's index now. Not while it
 * is pending, never once it has failed, and not in a statement or
 * transaction whose snapshot is older than the index's build.
 * sm_idx_scanopen fails with SM_ERR_INVALID on one that may not be.
 */
bool sm_tbl_index_usable(const sm_tbl_t* tbl, uint64_t index);

/*
 * Whether the table's index is a tree (../BTREEINDEX.md), whose rows a scan
 * reads as sm_row_scanopen_with_index gives them; false for no such index.
 */
bool sm_tbl_index_tree(const sm_tbl_t* tbl, uint64_t index);

/*
 * The number of attributes in an entry's value in that index: the
 * cut flag, the INCLUDE columns, null in a tree's entry, then the
 * row's key (../ROWSTORE.md §2.2); 0 if there is no such index.
 */
size_t sm_tbl_idx_ncols(const sm_tbl_t* tbl, uint64_t index);

/*
 * The first n attributes of an entry's value in that index, as
 * sm_tbl_deform.
 */
int sm_tbl_idx_deform(sm_tbl_t* tbl, uint64_t index, const void* value,
                      size_t len, sm_datum_t* values, bool* isnull,
                      size_t n);

/*
 * ---- statistics, for the host's planner (../STATISTICS.md §9) ----
 *
 * What the table's LSM looks like now, read live and stored
 * nowhere: the heap's bytes and the index's, in sorted files
 * (disk) and in memtables (mem), apart, never summed; N, the last
 * _id handed out, 0 if none, as in a table with a primary key,
 * whose rows draw none; and the sorted runs a lookup in the table's
 * store may visit. sm_tbl_size sets *raw, if raw is not NULL, to
 * the heap's bytes in sorted files before compression, which
 * compare with mem: a flush moves bytes from mem to raw, not less.
 * Of a column store table, raw is its delta store's, as the files of
 * its row groups are compressed; and sm_tbl_size sets *sealed, if
 * sealed is not NULL, to the rows of its row groups, a deleted one
 * included until its row group is compacted: 0 for a row store table.
 */
int sm_tbl_size(sm_tbl_t* tbl, uint64_t* disk, uint64_t* mem, uint64_t* raw,
                uint64_t* sealed = nullptr);

/*
 * The keys at fractions fs[0..n) of the bytes of the table's rows,
 * each in [0, 1), ascending, into keys, one each: positions in key
 * order, past the relid, below which about that share of the bytes
 * lie, by sm's estimates, to a data block or so; no row is read,
 * and none need have the key (../ROWSTORE.md §2.6). What a sample
 * scan of a table with a primary key cuts it into blocks by.
 */
int sm_tbl_keys_at(sm_tbl_t* tbl, const double* fs, size_t n,
                   std::vector<std::string>& keys);
int sm_tbl_idx_size(sm_tbl_t* tbl, uint64_t index, uint64_t* disk,
                    uint64_t* mem);
int sm_tbl_rowno_limit(sm_tbl_t* tbl, uint64_t* n);
int sm_tbl_probes(sm_tbl_t* tbl, uint64_t* n);

/*
 * Compact the table's store, its heap and indexes: flush its
 * memtables and merge every level into the bottom one, so a lookup
 * visits one sorted run and old versions no reader needs are
 * dropped. Each tree's dead entries go too, and a leaf with none
 * in doubt is set all visible (../BTREEINDEX.md §9). SQL's VACUUM.
 * It waits for the compaction, seconds for a table of hundreds of
 * megabytes; the handle's lock keeps DDL out meanwhile. An
 * interrupt that stops work (sm_should_stop()) fails it with
 * SM_ERR_INTERRUPTED: the table reads as before, and the next call
 * does the whole work. The transaction stays active.
 */
int sm_tbl_compact(sm_tbl_t* tbl);

/*
 * A table's statistics, sm_stats_t, and its parts, sm_stat_t and
 * sm_stats_index_t, are in sm_stats.h: sm3's own, handed out as
 * sm3 keeps them.
 */

/*
 * Analyze the table, in its transaction: sample up to 300 x target
 * of its rows, reading no more than ten times that in _ids
 * whatever its size, and record each column's statistics, each
 * partial or expression index's from the evaluator, and the sizes.
 * They commit and roll back with the transaction. A table whose
 * heap holds no bytes and whose sample reads no row, as a new or
 * truncated one, is not analyzed. An interrupt that stops work
 * (sm_should_stop()) fails it with SM_ERR_INTERRUPTED, with nothing
 * recorded: the caller may call it again.
 */
int sm_tbl_analyze(sm_tbl_t* tbl, int32_t target);

/*
 * As sm_tbl_analyze, but never waiting for another analyze of the
 * table: 0 analyzed; 1, having recorded nothing, if another
 * transaction's analyze of it has not ended; or -1. SQL's ANALYZE
 * (SKIP_LOCKED) passes over the table on 1.
 */
int sm_tbl_tryanalyze(sm_tbl_t* tbl, int32_t target);

/*
 * The table oid's statistics, as the session sees them: 0 with them
 * in out, or 1 if it was never analyzed, is temporary or is not
 * there. They are sm3's, shared, read-only, by every caller in the
 * process: held in memory, loaded once on first use, never copied,
 * and taking no lock. A holder keeps the ones it was given,
 * whatever is analyzed since.
 */
int sm_tbl_stats(sm_session_t* session, uint64_t oid,
                 std::shared_ptr<const sm_stats_t>& out);

/* What a table's creation takes beside the columns. */
struct sm_table_options_t {
    bool column_store = false; /* its rows in row groups (COLSTORE.md) */
};

/*
 * Create the table name in nspoid with these columns: its store,
 * its _id sequence and its definition, seen by the session's
 * transaction at once and by others at commit. An identity column
 * owns its sequence from then on (sm3::create_table).
 */
int sm_cat_create_table(sm_session_t* session, uint64_t nspoid,
                        const char* name,
                        const std::vector<sm_column_spec_t>& columns,
                        uint64_t* oid,
                        const sm_table_options_t& opts = {});

/*
 * Create the temporary table name with these columns
 * (TEMPTABLE.md): the session's alone, seen by no other and gone
 * when the session closes. It is in no namespace, and is found by
 * name with SM_NSP_TEMP. Its rows are never logged and take no
 * locks, but follow the session's transactions as any table's do.
 * The other calls take its oid as they take any table's, but
 * sm_tbl_analyze fails with SM_ERR_INVALID, and so does preparing
 * a transaction that made, changed or wrote one. A name another of
 * the session's temporary tables or their indexes has fails with
 * SM_ERR_DUPKEY.
 */
int sm_cat_create_temp_table(sm_session_t* session, const char* name,
                             const std::vector<sm_column_spec_t>& columns,
                             uint64_t* oid,
                        const sm_table_options_t& opts = {});

/*
 * Drop the table oid: its store, rows, indexes and sequence. One a
 * view reads, or another table's foreign key references, fails
 * with SM_ERR_INUSE.
 */
int sm_cat_drop_table(sm_session_t* session, uint64_t oid);

/* Rename the table oid to name, in its namespace (sm3::rename_table). */
int sm_cat_rename_table(sm_session_t* session, uint64_t oid,
                        const char* name);

/*
 * Append col to the table oid. A row written before it reads it as
 * the datum *missing of col's type, or as null when missing is
 * nullptr; a NOT NULL column without one needs an empty table, and
 * fails at once, SM_ERR_BLOCKED, if the table is in use, and
 * SM_ERR_NOTNULL if it has rows (sm3::add_column).
 */
int sm_cat_add_column(sm_session_t* session, uint64_t oid,
                      const sm_column_spec_t& col, const sm_datum_t* missing);

/*
 * Make the column name of the table oid NOT NULL, SM_ERR_NOTNULL if
 * a row holds a null in it, its constraint named constraint, or by
 * sm3 if nullptr; a name taken is SM_ERR_DUPKEY (sm3::set_not_null).
 */
int sm_cat_set_not_null(sm_session_t* session, uint64_t oid,
                        const char* name, const char* constraint = nullptr);

/*
 * Rename the NOT NULL constraint of the column name of the table oid
 * to to (sm3::rename_not_null).
 */
int sm_cat_rename_not_null(sm_session_t* session, uint64_t oid,
                           const char* name, const char* to);

/*
 * Let the column name of the table oid hold a null: SM_ERR_INUSE
 * for a primary key's column, SM_ERR_INVALID for an identity
 * column (sm3::drop_not_null).
 */
int sm_cat_drop_not_null(sm_session_t* session, uint64_t oid,
                         const char* name);

/*
 * Set the default of the column name of the table oid to the host's
 * expr, or drop it with expr nullptr; the update default stays.
 * SM_ERR_INVALID for an identity column (sm3::set_default).
 */
int sm_cat_set_default(sm_session_t* session, uint64_t oid, const char* name,
                       const char* expr);

/*
 * Make the column name of the table oid generated, of kind, not none,
 * its expression expr reading the columns reads (sm3::set_generated).
 */
int sm_cat_set_generated(sm_session_t* session, uint64_t oid,
                         const char* name, sm_generated_t kind,
                         const char* expr,
                         const std::vector<int32_t>& reads);

/*
 * A column's new type, as sm_cat_alter_column_type takes it: sm2's
 * code and typmod, and the host's default and update default for
 * the new type, nullptr for none, which replace the column's.
 */
struct sm_column_type_t {
    uint8_t     type_code;  /* sm2/TYPE.md section 3 */
    int32_t     typmod;
    const char* default_expr = nullptr;   /* the host's, opaque */
    const char* on_update_expr = nullptr; /* the host's update default */
};

/*
 * The host's conversion of one row's value of a column to its new
 * type (sm3::column_conv_fn). Given ctx and the row as n values and
 * null flags, one per column before the change, it puts the new
 * value's bytes in out -- a by-value type's bytes, a fixed-width
 * type's, or a varlena for a variable-width one -- or sets
 * *out_isnull. A by-reference value of the row points at memory
 * good only for the call. It returns 0, or -1 with the error set
 * (sm_seterr).
 *
 * It is noexcept: it runs inside the rewrite, where what it throws
 * has nowhere to go. It runs on the thread of the session that
 * called sm_cat_alter_column_type, and must not call this API on
 * that session, except to draw a sequence value (sm_cat_nextval).
 * That one call is safe: a draw is not part of the transaction. It
 * takes no lock, scan or savepoint of the session, only the
 * database's lease mutex, and a lease renewal may wait for it
 * across a synced write. A volatile default needs it.
 */
typedef int (*sm_column_conv_fn)(void* ctx, const sm_datum_t* values,
                                 const bool* isnull, size_t n,
                                 std::string& out, bool* out_isnull) noexcept;

/*
 * Change the column name of the table oid to the type to, under the
 * table-oid lock X (sm3::alter_column_type). With conv, a table
 * with rows is rewritten into a new store: each row's value of the
 * column is conv's, given ctx, and every index on the column is
 * made under the new type, a key column's rows keyed anew. With
 * conv NULL only the record changes, which is taken only when every
 * value stays as it is (sm_retype_keeps_values).
 * The column's statistics go.
 *
 * Errors: SM_ERR_NOTFOUND, no such column; SM_ERR_INUSE, a column an
 * expression or a partial index, a foreign key on either side or a
 * view reads; SM_ERR_INVALID, an identity column, or a change
 * without conv whose values would change; SM_ERR_DUPKEY, two rows
 * with one key, a row's key in sm_errdup; SM_ERR_NOTNULL, conv's
 * null in a NOT NULL column; conv's own error.
 */
int sm_cat_alter_column_type(sm_session_t* session, uint64_t oid,
                             const char* name, const sm_column_type_t& to,
                             sm_column_conv_fn conv, void* ctx);

/* What keeps a column's type from changing (sm_cat_column_use). */
typedef enum sm_column_use_t {
    SM_COLUMN_USE_NONE,
    SM_COLUMN_USE_INDEX,      /* an expression or a partial index reads it */
    SM_COLUMN_USE_FKEY,       /* a foreign key of the table names it */
    SM_COLUMN_USE_REFERENCED, /* a foreign key referencing it names it */
    SM_COLUMN_USE_VIEW,       /* a view reads it */
    SM_COLUMN_USE_IDENTITY,   /* it is an identity column */
    SM_COLUMN_USE_CHECK,      /* a check constraint reads it */
    SM_COLUMN_USE_GENERATED   /* it is generated, or a generated one reads it */
} sm_column_use_t;

/*
 * What keeps the column at, 0-based, of the table oid from changing
 * type, in *use, with its name in by: what sm_cat_alter_column_type
 * refuses, asked first for a host's own words. A view first, then as
 * sm_column_use_t lists them. It takes the table-oid lock X.
 *
 * Errors: SM_ERR_NOTFOUND, no such table; SM_ERR_INVALID, no such
 * column.
 */
int sm_cat_column_use(sm_session_t* session, uint64_t oid, int32_t at,
                      sm_column_use_t* use, std::string& by);

/*
 * Whether every stored value and key of a column stays a value of
 * the new type: then sm_cat_alter_column_type takes the change with
 * no converter (sm3::retype_keeps_values).
 */
bool sm_retype_keeps_values(uint8_t from_code, int32_t from_typmod,
                            uint8_t to_code, int32_t to_typmod);

/*
 * Make the column name of the table oid an identity column, identity
 * not none, owning the sequence seq (sm3::set_identity).
 */
int sm_cat_set_identity(sm_session_t* session, uint64_t oid,
                        const char* name, sm_identity_t identity,
                        uint64_t seq);

/* Rename the column name of the table oid (sm3::rename_column). */
int sm_cat_rename_column(sm_session_t* session, uint64_t oid,
                         const char* name, const char* new_name);

/*
 * Drop the column name of the table oid: it reads as null from then
 * on, and the sequences it owns go with it (sm3::drop_column). One
 * a view reads or a foreign key of the table uses fails with
 * SM_ERR_INUSE, and one an index uses with SM_ERR_INVALID.
 */
int sm_cat_drop_column(sm_session_t* session, uint64_t oid,
                       const char* name);

/*
 * What an index's creation takes beside its key: none of it, and the
 * index is a plain one that is not unique.
 */
struct sm_index_options_t {
    bool                 unique = false;
    bool                 primary = false;    /* the table's primary key */
    bool                 constraint = false; /* of a UNIQUE or PRIMARY KEY */
    bool                 tree = false;       /* a B+tree (BTREEINDEX.md) */
    std::vector<int32_t> includes = {};      /* the INCLUDE columns, 0-based */
    /* A partial or an expression index's: see sm_cat_create_index. */
    std::string          eval = {};
    std::vector<int32_t> reads = {};
};

/*
 * Create the index name on the table, keyed by keys, with the
 * options opts. On a table this
 * transaction made it is filled and valid at once, and so is a
 * primary index on any table. On any other it is recorded as
 * pending, and filled in the background once the transaction
 * commits: sm_cat_index_wait waits for that.
 *
 * A partial or an expression index gives eval, its predicate and
 * its expressions serialized as the host likes -- the stack keeps
 * the bytes and hands them to the evaluator -- and reads, the
 * columns they read, so an update that changes none of them can
 * leave the index alone. A plain index gives both empty.
 *
 * A primary index is the table's primary key: unique, on columns
 * alone, each NOT NULL, no tree, and the table's only one, or it
 * fails with SM_ERR_INVALID (sm3::create_index). A constraint index
 * is one a UNIQUE or PRIMARY KEY constraint made, not CREATE UNIQUE
 * INDEX: unique and on columns alone, a mark the host reads.
 *
 * A unique key on an interval compares its stored fields: P1M and
 * P30D are two keys, though SQL calls them equal (sm2/TYPE.md §5.4).
 * A host that wants SQL's rule refuses such a key.
 */
int sm_cat_create_index(sm_session_t* session, uint64_t table,
                        const char* name,
                        const std::vector<sm_index_key_spec_t>& keys,
                        uint64_t* oid, const sm_index_options_t& opts = {});

/* Drop the index oid of the table, and its entries. */
int sm_cat_drop_index(sm_session_t* session, uint64_t table, uint64_t index);

/*
 * Add the foreign key def to the table, its child (FOREIGNKEY.md
 * §5), in the session's transaction, under the child's table-oid
 * lock X and then the parent's; its oid, def.oid ignored, is set in
 * oid. It needs known actions and match type, 1 to 32 column pairs,
 * every column live, def.ref_index a valid unique index of the
 * parent with no predicate or expression whose keys are
 * def.ref_columns in any order, both tables temporary or neither,
 * and a name free among the child's foreign keys: else
 * SM_ERR_INVALID, or SM_ERR_DUPKEY for the name. No row is read:
 * def.validated is the caller's word, after checking them. Once it
 * is there, dropping the parent, its index, or a column of the
 * child it uses is SM_ERR_INUSE.
 */
int sm_cat_create_fkey(sm_session_t* session, uint64_t table,
                       const sm_fkey_def_t& def, uint64_t* oid);

/* Drop the foreign key fkey of the table, under both tables' locks X. */
int sm_cat_drop_fkey(sm_session_t* session, uint64_t table, uint64_t fkey);

/* Mark the foreign key fkey of the table validated, its rows checked. */
int sm_cat_validate_fkey(sm_session_t* session, uint64_t table,
                         uint64_t fkey);

/* Rename the foreign key fkey of the table; a taken name is DUPKEY. */
int sm_cat_rename_fkey(sm_session_t* session, uint64_t table, uint64_t fkey,
                       const char* name);

/*
 * The foreign key with the oid fkey and its table, the child, as the
 * session's transaction sees them: 0, or 1 if there is none. It
 * takes no lock: the host holds the child's.
 */
int sm_cat_fkey(sm_session_t* session, uint64_t fkey, uint64_t* table,
                sm_fkey_def_t* out);

/*
 * Add the check constraint def to the table (CHECK.md §5.1), in the
 * session's transaction, under its table-oid lock X; its oid, def.oid
 * ignored, is set in oid. Every column of def.columns must be live,
 * else SM_ERR_INVALID, and its name free among the table's
 * constraints, else SM_ERR_DUPKEY. No row is read: def.validated is
 * the caller's word, after checking them. Once it is there, dropping
 * or retyping a column it reads is SM_ERR_INUSE.
 */
int sm_cat_create_check(sm_session_t* session, uint64_t table,
                        const sm_check_def_t& def, uint64_t* oid);

/* Drop the check constraint check of the table, under its lock X. */
int sm_cat_drop_check(sm_session_t* session, uint64_t table, uint64_t check);

/* Mark the check constraint check of the table validated, under its lock X. */
int sm_cat_validate_check(sm_session_t* session, uint64_t table,
                          uint64_t check);

/* Rename the check constraint check of the table; a taken name is DUPKEY. */
int sm_cat_rename_check(sm_session_t* session, uint64_t table, uint64_t check,
                        const char* name);

#endif /* SM_H */
