# AA_REPORT: review of `aa/`

This is a review of the roles and privileges library at
`aa62cf48`. It covers the bugs found, the API, and the unit tests
that are missing. No code was changed, and the bugs are filed in
`ISSUE.md`, by the numbers in §2.

## 1. Scope and method

- **Read:** all of `aa/include`, `aa/src` and the names of its 49
  test cases, `AA_DESIGN.md`, and digres's calls in
  `pg_global.c`, `auth.c`, `miscinit.c` and `xact.c`.
- **Run:** aa's unit suite, built with `gcov` in a copy of the
  tree. It passed. A small program against the optimized library
  gave the times in §4.
- **Reproduced** means that a script or a program showed the
  fault. **Read** means that the fault was found in the code, and
  nothing was run to show it.
- `ISSUE.md` records 1.71 to 1.74, 1.76, 1.82 and 1.83 for this
  library, all closed. They are not repeated.

## 2. Summary

| # | Finding | Severity | State | Issue |
|---|---|---|---|---|
| 3.1 | One commit that hangs stops every GRANT, `CREATE TABLE` and `DROP TABLE` on the server, and no cancel ends the wait | High | reproduced in SQL | 1.87 |
| 3.2 | `aa_subabort()` does not undo role changes, nor `aa_forget_database()`, and `aa.h` does not say so | Low | read; digres refuses both in a block | 1.96 |
| 3.3 | `aa_object_mask()` does not count superusers, and `aa.h` does not say so | Low | read; digres adds them | 1.96 |
| 4 | Each commit that changes an entry copies the entries of every object of every database | Low today | measured | 2.31 |

The library is in good condition. The checks of the privileges
follow PostgreSQL's, the commit protocol fails towards fewer
privileges, and its tests cover the crash between the two
commits. No wrong grant was found.

## 3. Bugs

### 3.1 One hung commit stops all DDL, and no cancel ends the wait

**High. Reproduced in SQL.**

- **Where:** `commit_changes()` (`src/aa.cc`) locks
  `objects_commit_mutex`. `aa_post_commit()` or `aa_abort()`
  unlocks it. The whole commit of the database is between them.
- `aa_object_settled()` waits for the same mutex, at each GRANT,
  REVOKE, change of an owner, and new object.
- The mutex is a `std::mutex`. A cancel, a `statement_timeout` or
  the end of the client does not end a wait for it.

What was seen:

1. Session B reads a table, rolls back to a savepoint, and stays
   in its transaction.
2. Session A drops the table. Its commit takes aa's mutex, and
   then waits in sm for B's copy of the store's handle
   (`SM_REPORT.md` §3.8).
3. Session B runs `CREATE TABLE`, and waits for aa's mutex. A and
   B now wait for each other.
4. `CREATE TABLE` in any other session waits too, in every
   database. `pg_cancel_backend()` had no effect. A restart was
   needed.

- sm's wait is the cause, and is to be fixed there. aa's part is
  that a fault or a slow disk in one commit becomes a stop of the
  whole server. `AA_DESIGN.md` §5 records that commits wait for
  one another across the WAL sync. It does not record that the
  wait has no end.
- `sm/CODE.md` §7 asks that every wait can be cut short, and that
  a guard holds every mutex. aa follows `sm/CODE.md`, and this
  mutex breaks both rules.
- **Fix, in order:**
  1. Replace the mutex with a flag, and wait for the flag by
     `sm_wait_work()`, as sm's waits do. The host's cancel then
     ends the wait with no new code in the host.
     `aa_object_settled()` must then return an `int`.
  2. In sm, move the wait for the files out of the commit, so
     that aa's order is held for the WAL sync only.

### 3.2 What a savepoint's abort does not undo

**Low. Read.**

- `aa_subabort()` says that the changes of the level go. It cuts
  the objects' changes and the temporary objects' changes. It
  keeps the role changes and the databases to forget, which carry
  no level.
- digres refuses `CREATE ROLE`, `DROP ROLE` and `DROP DATABASE`
  in a transaction block (checked in SQL for `CREATE ROLE`), so
  nothing reaches this today. `AA_DESIGN.md` §5 says this for
  roles, and `aa.h` does not.
- **Fix:** say it in `aa.h` at `aa_put_role()` and at
  `aa_forget_database()`. Better, fail such a change made at a
  level over 1.

### 3.3 Smaller faults

All are read, and Low.

| Where | Fault |
|---|---|
| `aa.h`, `aa_object_mask()` | It says "the privileges roleid holds". It does not add a superuser's, nor those of `pg_read_all_data` and `pg_write_all_data`. digres adds them in `aclchk.c`. Another host would refuse its superuser |
| `aa.h`, `aa_kept_mask()` | A null `s` is allowed in the calls near it, and crashes here |
| `aa_auth_method()` | It returns `AA_PEER` for a role that does not exist, if the OS user has that name. The login fails later, so only the log's reason can differ |
| `dropped_roles` (`aa_internal.h`) | It keeps an oid for each role dropped since the server started, and is never cut |
| `write_session()` | A session that made one GRANT keeps an sm session on `pg_global` until it ends |
| `src/aa_error.cc` | A message over 1,024 bytes is cut. An sm message with a long name in it can lose its end |

## 4. Performance and memory

Measured with the optimized library, on a home of its own. A row
is one commit that changes one entry, both of aa's halves, the
mean of 20.

| Objects in `pg_global` | New entry | First ACL | ACL that takes something away |
|---|---|---|---|
| 0 | 0.4 ms | 1.2 ms | 1.9 ms |
| 1,000 | 1.1 ms | 1.5 ms | 2.2 ms |
| 10,000 | 2.3 ms | 2.2 ms | 3.0 ms |
| 50,000 | 8.3 ms | 10.3 ms | 12.9 ms |
| 200,000 | 20.4 ms | 23.1 ms | 23.7 ms |

- **The cause:** `publish_objects()` copies the whole `std::map`,
  with a string for each ACL, at each commit. It copies it twice
  if the commit takes a privilege away. The copy runs under the
  commit order, so it adds to every other commit's wait.
- At 10,000 objects this is small beside the cost of `CREATE
  TABLE` in RocksDB (issue 1.81, won't fix). It matters for GRANT
  on a server of many databases.
- **Fix, if it ever matters:** one map for each database behind a
  `shared_ptr`. A commit then copies the entries of one database,
  and shares the rest.

Others, all read:

| Where | Cost | Suggestion |
|---|---|---|
| `stamp_of()` (`aa_authz.cc`) | One stamp for all caches. A `CREATE TABLE` in any database empties every session's masks, membership lists and superuser answer | Stamp the superuser answer and the lists with the roles' epoch, the session's counter and the database's owner. The masks need the objects' epoch |
| `closure()` | Walks every membership for each role it reaches | Sort the members once in the snapshot, by member, and search |
| `aa_is_superuser()`, `role_named()` | Walk every role | The roles are in oid order already: search |
| `aa_objects_of()` | Walks every entry and parses every ACL, for each `DROP ROLE` | Leave it: drops are rare |

## 5. The API

### 5.1 What is good

- It has no type of PostgreSQL's or of sm's but the environment.
  It is small: about 50 functions.
- The error state has the same shape as sm's.
- The checks take the environment, the session and the database
  by value, so they are easy to test with no server.
- The predicates carry the name of PostgreSQL's function in their
  comment. This makes them easy to check.

### 5.2 Suggested improvements, in order of value

1. **Let a wait fail.** `aa_object_settled()` returns `void`. It
   is the one call that can wait for another session. Return an
   `int`, and add `AA_ERR_INTERRUPTED`.
2. **One name for what a check looks at.** Ten calls begin with
   `env, s, dbid`, with rules on which can be null. A session
   holds its environment already. Make a small `aa_view_t` of the
   three, or let the session keep its `dbid`, and give the
   no-session case a call of its own.
3. **Hide the nesting level.** Six calls take `level`, and a
   wrong one undoes too much or too little. With `aa_subbegin()`,
   the session knows its level.
4. **One object call, not two sets.** A host calls
   `aa_set_temp_owner()`, `aa_set_temp_acl()`, `aa_temp_owner()`,
   `aa_temp_acl()` and `aa_forget_temp()` for a temporary object,
   and three others for the rest. A `bool temporary` in
   `aa_object_t` removes five calls, and the `if (temp)` in each
   caller.
5. **Make the commit hard to misuse.** `aa_commit()` can hold the
   commit order when it returns 0, and nothing in the type says
   that one of two calls must follow. After a failure the host
   must still call `aa_abort()` to drop the changes. Return a
   commit handle whose end releases the order, or say the rule in
   the first line of each comment.
6. **Name the reason of a failure.** `AA_ERR_CONFLICT` covers
   four cases: an entry changed, a role row changed, a named role
   was dropped, and a dropped role was named. The host can only
   pass on the text. Say in `aa.h` that all four may be tried
   again.
7. **Follow `sm/CODE.md` §4 for the outputs.** A required output
   is a reference there. aa uses pointers for all.
8. **Do not hand out the whole maps.** `aa_objects()` and
   `aa_roles()` give the inner containers, so the fix of §4
   changes the API. Give a call that visits the entries of one
   database.
9. **Use an enum for `classid`,** with the three classes aa
   knows. A wrong number today gives a relation's or an empty
   default.
10. **Move aa to sm's catalog sequences.** aa is the only user of
    `sm_mkseq()` and `sm_nextseq()`.

## 6. Missing tests

### 6.1 Coverage of the unit suite

| File | Lines |
|---|---|
| `aa.cc` | 91.8% |
| `aa_store.cc` | 85.6% |
| `aa_authz.cc` | 97.7% |
| `aa_auth.cc` | 97.6% |
| `aa_acl.cc` | 94.6% |

- `aa_objects_stale()` is the one function of the library's work
  that no unit test calls. digres calls it at every lock.
  `aa_errmsg()` is not called either.
- Most of the other lines not reached are a failure of sm. The
  tests can fail one `sm_begin()`, and nothing else.

### 6.2 Tests to add

| Test | Why |
|---|---|
| A commit held between its two halves, and a cancel of a session that waits in `aa_object_settled()` | §3.1. It needs the fix first |
| `DROP TABLE` after another session rolled back to a savepoint, then `CREATE TABLE` in that session | §3.1, in `dg/test/server.sh` |
| GRANT, REVOKE, owner change, `CREATE ROLE` and `DROP ROLE` at random on many threads. Compare the result with the same commits in order, in memory and after a restart | The commit order, the epochs and the conflicts are the hard part of aa. Each has a test of two sessions by hand, and none has many |
| `aa_objects_stale()` before and after another session's change | No test calls it |
| A failure of sm at each call in turn: write, commit, read back. Then a restart | `aa_store.cc` has the lowest coverage, and its failures decide what is granted |
| `sm_commit()` that fails in `aa_commit()` with both a role and an entry changed | `aa.cc:499-511` is not reached |
| Two sessions that make the same membership, or two roles of one name | `aa_store.cc:645`: the duplicate key becomes `AA_ERR_CONFLICT` |
| `aa_new_oid()` at the last oid | `AA_ERR_LIMIT` is not reached |
| A home whose `pg_global` lacks a table | `AA_ERR_NOTABLE` is not reached |
| Memberships in a circle, and a role reached by two ways with different INHERIT and SET | `closure()` must end, and must not take the first way for both |
| More than 4,096 masks in one session, and more than 4,096 kept masks | `aa_authz.cc:395` and `:425` are not reached |
| `aa_can_set_role()` for the role itself, and for a superuser | `aa_authz.cc:180` is not reached |
| `aa_forget_database()` with entries of the databases before and after it, then a restart | The range of keys is easy to get wrong by one |
| A temporary object's ACL seen by `aa_object_mask()` | `aa_authz.cc:362` is not reached |

## 7. What to do first

1. Fix sm's wait in `DROP TABLE` (`SM_REPORT.md` §3.8). It
   removes the hang that was seen.
2. Make aa's wait end at a cancel.
3. Add the random test on many threads.
4. Say the rules of §3.2 and §3.3 in `aa.h`.
