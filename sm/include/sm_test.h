/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * sm_test.h -- the calls of sm's API for tests alone: rel's scripts make
 * them, and a host does not. They let a script run by hand what sm's own
 * threads do, look at what they made, and make row groups small. sm.h's
 * conventions hold here too.
 */
#ifndef SM_TEST_H
#define SM_TEST_H

#include "sm.h"

/* ---- waits and the reapers ---- */

/*
 * For rel's scripts; not how NOWAIT or SKIP LOCKED is asked for,
 * which is to be a flag on the calls that can wait.
 * Set whether the session waits for locks. On, a call that would
 * wait for another transaction's lock fails with SM_ERR_BLOCKED
 * instead, leaving the transaction active; the caller polls by
 * repeating the call. Off is the default.
 */
int sm_set_qa_nowait(sm_session_t* session, bool on);

/* One pass of dbname's btree reaper, then its row reaper, on this thread. */
int sm_reaper_run(sm_env_t* env, const char* dbname);

/* ---- the row groups of a column store table ---- */

/*
 * A version of a row group of a column store table, as the
 * transaction sees it (../COLSTORE.md §4.4).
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
 * count of all into *n.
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
 * in the session's transaction, at read committed: *done says whether
 * it did, false when it gave up on a writer or a lock holder, or must
 * wait for the watermark.
 */
int sm_tbl_rg_job(sm_tbl_t* tbl, sm_rg_job_t job, uint64_t rg_id,
                  uint32_t ver, bool* done);

/*
 * The rows deleted from version ver of row group rg_id of a column
 * store table that the transaction sees, of a version gone from it too,
 * into *n.
 */
int sm_tbl_rg_deletes(sm_tbl_t* tbl, uint64_t rg_id, uint32_t ver,
                      uint32_t* n);

/*
 * Give the column store tables of the session's catalog row groups
 * of rows rows, 1 to 10,000, or to 1,024 in a debug build
 * (../COLSTORE.md §7), before they have rows. The default is 10,000,
 * and 1,000 in a debug build
 * (../../BUILDING.md).
 */
int sm_set_rg_rows(sm_session_t* session, uint32_t rows);

/*
 * Give the column store tables of the session's catalog row groups
 * full at bytes bytes of values, 1 to 128 MB (../COLSTORE.md §7),
 * before they have rows. The default is 128 MB, and 1 MB in a debug
 * build.
 */
int sm_set_rg_bytes(sm_session_t* session, uint64_t bytes);

/*
 * Give the column store tables of the session's catalog row groups
 * full at bytes bytes in all, their annexed values' lengths included,
 * 1 to 4 GB (../COLANNEX_PLAN.md §6.1), before they have rows. The
 * default is 4 GB, and 16 MB in a debug build.
 */
int sm_set_rg_total_bytes(sm_session_t* session, uint64_t bytes);

/*
 * Wait until the seal's job of the session's database has nothing
 * to do: the tables a commit queued are sealed (../COLSTORE.md
 * §10.4).
 */
int sm_seal_wait(sm_session_t* session);

#endif /* SM_TEST_H */
