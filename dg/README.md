# digres

A fork of PostgreSQL that runs on the storage stack in `../sm`.
[`../sm/PGFORK.md`](../sm/PGFORK.md#10-digres-how-the-fork-is-to-be-made)
§10 says how it is to be made, and §9 what it
calls.

**It starts, `psql` connects to it, and its tables are sm's.**
`build/digres --init DIR` makes a data directory, `build/digres
-D DIR` serves it, and PostgreSQL's own `psql` runs statements on
it. What runs so far, each a step of
[`WORKNOTE.md`](WORKNOTE.md):

- databases and schemas, created and dropped;
- tables of the types sm stores
  ([`../sm/sm2/TYPE.md`](../sm/sm2/TYPE.md#3-the-types) §3):
  `bool`, the integers and floats, `numeric` as sm's
  decimals, `text`, `varchar`, `char(n)`, `name`, `bytea`,
  `date`, `time`, `timestamp`, `timestamptz`, `interval` and
  `uuid`; with NOT NULL (including named constraints), CHECK,
  DEFAULT, generated columns, PRIMARY KEY, UNIQUE and FOREIGN
  KEY, SERIAL and identity columns, and indexes on them,
  partial and expression ones too;
- column store tables (`WITH (storage = columnar)`) and the
  `fx` columnar executor for simple aggregates and joins;
- a column's update default, `DEFAULT x ON UPDATE`, digres's
  own ([`ONUPDATE.md`](ONUPDATE.md));
- ALTER TABLE's ADD, DROP, ALTER COLUMN TYPE and RENAME, a
  primary key and a unique constraint among them, and CREATE
  TABLE AS;
- views, temporary ones too;
- temporary tables, with ON COMMIT;
- sequences;
- SELECT ... FOR UPDATE, FOR NO KEY UPDATE, FOR SHARE and
  FOR KEY SHARE, with NOWAIT and SKIP LOCKED;
- INSERT ... ON CONFLICT, DO NOTHING and DO UPDATE;
- INSERT, UPDATE and DELETE, with RETURNING; TRUNCATE; COPY
  to and from a table, into an empty one as a bulk load from
  sorted files;
- sequential, index and index-only scans, an index scan of
  `= ANY(array)` and `IN (...)` too, joins, GROUP BY and ORDER
  BY;
- transactions and savepoints at READ COMMITTED, REPEATABLE
  READ and SERIALIZABLE, which are sm's;
- roles, with owners, GRANT, REVOKE and TLS, kept in the
  database `pg_global` ([`../aa/ROLE.md`](../aa/ROLE.md));
- ANALYZE, and the planner reading its statistics;
- psql's `\d` commands, on catalog relations made from sm's
  catalog and the rows compiled in
  ([`SYSCATALOG.md`](SYSCATALOG.md)).

`make -j4` generates what is generated, compiles every file as
strict C++ with no `-fpermissive`, and links `build/digres`
with `../sq`, `../ty`, `../fx`, `../aa`, `../sm` and RocksDB.
The server has no catalog tables:
its catalog is being replaced, not created
([`../sm/PGFORK.md`](../sm/PGFORK.md)
§10).

- [`WORKNOTE.md`](WORKNOTE.md): the decisions taken along the
  way, a step
  at a time.
- [`CODE.md`](CODE.md): the rules for changing the code.
- [`ISSUE.md`](../ISSUE.md): the problems known and left unfixed.
- [`UNSUPPORTED.md`](UNSUPPORTED.md): what of PostgreSQL digres
  refuses, has
  removed, or does otherwise.
- [`DESIGN.md`](DESIGN.md): digres's design of record: one
  process with a
  thread a session, how it got there, and its §4 the decisions
  of record.
- [`SYSCATALOG.md`](SYSCATALOG.md): the catalog relations psql's
  `\d`
  commands read; being built.
- [`DECIMAL.md`](DECIMAL.md): `numeric` as sm's two decimals;
  built.
- [`STATISTICS.md`](STATISTICS.md): how ANALYZE and the planner
  use sm's
  statistics.
- [`SCHEMACACHE.md`](SCHEMACACHE.md): a session's schema kept
  across
  transactions; built.
- [`EXPRINDEX.md`](EXPRINDEX.md): partial and expression indexes;
  built.
- [`INLIST.md`](INLIST.md): an index scan of `= ANY(array)` and
  `IN
  (...)`; built.
- [`ONUPDATE.md`](ONUPDATE.md): a column's default on UPDATE;
  built.
- [`PKDDL.md`](PKDDL.md): primary keys and unique constraints
  added and
  dropped; built.
- [`ALTERTYPE.md`](ALTERTYPE.md): `ALTER COLUMN TYPE`, key
  columns among them; built.
- [`GUCPLAN.md`](GUCPLAN.md): moving GUC settings into the
  control blocks.
- [`DUCKPLAN.md`](DUCKPLAN.md): differential testing against
  DuckDB's SQL tests.
- [`test/pgregress/README.md`](test/pgregress/README.md):
  PostgreSQL 18's regression
  files, ported to digres.
- [`SHMEM.md`](SHMEM.md): what is left of PostgreSQL's shared
  memory,
  locks and signals, and what replaces it.

## Building

`Makefile` builds the whole tree, with the rules in it and the
generated sources. A file that is not compiled is named in the
`SKIP` list of `Makefile`, with the reason beside it. TLS is
built (OpenSSL is always linked); GSSAPI files stay in `SKIP`.

Two tools made the C compile as C++, and are kept for the code
still to come from PostgreSQL: `src/tools/cxx_keywords.py`
renames identifiers that are C++ keywords, and
`src/tools/cxx_casts.py` writes the casts C does not ask for.
`src/tools/cut_builtins.py` takes built-in functions out of the
catalog data, with every row that refers to them.

## The parser

digres parses with `../sq`, a library of its own: PostgreSQL
18's grammar and scanner, which know nothing of the server.
`make` builds it and links it in. `src/backend/parser/parser.c`
is what joins the two: sq builds its tree in the current memory
context, as digres's own nodes, and the analyzer reads it as it
is. `sq_nodes.c`, which sq's generator writes, holds at compile
time that sq's nodes are digres's, and refuses what digres has
no part of.

`make test` checks it. `build/digres --parse` parses standard
input and prints the trees, with no server started, and sq's
tests hold what it prints to what PostgreSQL's parser printed.

## The catalog

PostgreSQL's catalog is being replaced, a lookup at a time
([`../sm/PGFORK.md`](../sm/PGFORK.md#10-digres-how-the-fork-is-to-be-made)
§10, [`WORKNOTE.md`](WORKNOTE.md) step 6). What is built in —
types, functions, operators — is compiled in:
`src/backend/catalog/gen_cat.py` writes `cat_builtin.c` from the
catalog data, and a caller gets a row with `cat_type(oid)`,
`cat_proc(oid)` and the like, and keeps the pointer.

`build/digres --parse --analyze` prints the analyzed query
tree without a server. The debug build's `--parse --plan`
mode can fail the planner's active-snapshot assertion.
Use a running server to execute SQL or obtain a query plan
with `EXPLAIN`. The SQL execution tests under `test/` use a
running server.

## The data directory

`build/digres --init DIR` makes a data directory: an sm home
directory holding the database `postgres`, the database
`pg_global`, which holds the roles and which no client connects
to ([`../aa/ROLE.md`](../aa/ROLE.md)), and a `PG_VERSION` file.
Its one role at first is the superuser, with the SCRAM secret of
its password if one is given. There is no `initdb`: `--init` is
an option of the server, and `digres --init --help` lists its
options. The encoding is UTF8 and the default collation is C.
Peer authentication on a local socket accepts a matching OS
user or the data directory's owner as the bootstrap superuser.
Other logins use SCRAM-SHA-256
([`../aa/ROLE.md`](../aa/ROLE.md#5-how-a-client-gets-in)).

## The server

`build/digres -D DIR` starts on such a directory, with no
configuration file and no installation, and listens on TCP and
on a local socket (`-p PORT`, `-k SOCKETDIR`). It reads the
roles from `pg_global` and the list of databases from the
directory. There is no `pg_hba.conf`: a client gets in as the
data directory section above says
([`../aa/ROLE.md`](../aa/ROLE.md#5-how-a-client-gets-in) §5,
[`WORKNOTE.md`](WORKNOTE.md) steps 320 and 327).
[`WORKNOTE.md`](WORKNOTE.md) step 9 lists
what was cut to get here. What does not work yet fails with an
error: a statement that still looks in a catalog table, and
what a table in sm does not take, such as a column of another
type, MERGE.
`make test` starts a server and connects with `ext/pg18.6`'s
`psql`, which `Makefile` puts first on `PATH`.

## Where it came from

PostgreSQL 18.6, commit `724edf9bde9d356724ad384a2e196edc3c9f80f7`,
copied from its tracked files, not branched from its history.
`COPYRIGHT` is PostgreSQL's notice, which its licence requires
to travel with the code.

## What was copied

| Path | What it is |
| --- | --- |
| `src/backend` | the server |
| `src/include` | its headers, and the catalog data, `catalog/*.dat` |
| `src/common`, `src/port` | code the server and the clients share |
| `src/timezone` | the time zone code |

## What was left out

- Every procedural language (`src/pl`), `contrib`, `ecpg`, the
  tests, the documentation, and every client: `libpq` and `psql`
  came with the copy and were removed, since PostgreSQL's own
  `psql` speaks to digres as it is.
- The time zone compiler `zic` and the time zone data files:
  `ty/` compiles the IANA time zone data into the binary
  ([`../ty/TZDATA.md`](../ty/TZDATA.md)).
- From the server: the catalog bootstrap (`bootstrap`), full-text
  search (`snowball`, `tsearch`, and the `tsvector` and `tsquery`
  types), the JIT, replication and base backup, and the index
  methods the stack does not have: `gin`, `gist`, `spgist`,
  `brin`, `hash`. Their callers, headers and built-in functions
  are removed too.
- The grammar and scanner for SQL, `gram.y` and `scan.l`: sq has
  them.
- The translations, and PostgreSQL's build files: autoconf, meson
  and every `Makefile`. digres gets Makefiles of its own.

More is to be cut, a piece at a time.

## Known incompatibilities

Where digres behaves otherwise than PostgreSQL, by choice;
[`ISSUE.md`](../ISSUE.md#3-digres-known-issues) has the bugs.

- **A savepoint does not survive a serialization failure or a
  deadlock.** sm aborts the whole transaction for either. A
  `ROLLBACK TO` after it fails with SQLSTATE `40000`, and the
  block stays aborted: roll back, and run the transaction again.
  In PostgreSQL the transaction goes on from the savepoint. After
  any other error it does so here too.
- **A scan begun inside a savepoint ends at a rollback to
  it.** A FETCH inside a savepoint may begin a scan again, as
  a nested loop's inner index scan begins for each outer row.
  After `ROLLBACK TO` that savepoint, a FETCH that reads on
  from that scan fails with "cannot recreate the old view of
  a scan closed by a rollback to a savepoint" (SQLSTATE
  0A000), where PostgreSQL goes on. sm closes every scan
  begun after a savepoint at a rollback to it, as its view,
  fixed when it began, would still show the rows the rollback
  undid ([`../sm/XCTMGR.md`](../sm/XCTMGR.md#6-savepoints) §6),
  and does not
  recreate it. A cursor whose scans all began before the
  savepoint goes on. `test/slt/point_read.test` shows both.

## Formatting

Every `.c` and `.h` file was reformatted once with the
repository's `.clang-format`, so nothing here lines up with
PostgreSQL's source any more, on purpose: this is a hard fork.

`.clang-format-ignore` lists the headers that are left as
PostgreSQL wrote them. Three Perl generators read them line by
line — `genbki.pl` and `Gen_fmgrtab.pl` the catalog headers,
`gen_node_support.pl` the node headers — and fail on the
reformatted text. They run cleanly on the headers as kept.
