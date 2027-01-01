# Running digres

How to make a data directory, start the server and connect
to it. [`BUILDING.md`](BUILDING.md) says how to build
`dg/build/digres`.

## Make a data directory

```
dg/build/digres --init /path/to/data
```

`digres --init` makes a data directory, as PostgreSQL's
`initdb` does; digres has no `initdb` (`--init --help` lists
its options). It makes the database `postgres`, and
`pg_global`, which holds the roles and which no client
connects to, with one superuser:

- **`-U NAME`**: the superuser, by default your OS user name.
- **`-W`** (prompt) or **`--pwfile=FILE`**: its password.
  The bootstrap superuser needs a password to connect over TCP.
- The encoding is UTF8 and the collation is C. On a local
  socket, peer authentication accepts a matching OS user.
  It also accepts the data directory's owner as the bootstrap
  superuser. Other logins use the role's password over
  SCRAM-SHA-256. These rules are fixed.
  See [`aa/ROLE.md`](aa/ROLE.md#5-how-a-client-gets-in).

## Start the server

```
dg/build/digres -D /path/to/data -p 5432 -k /tmp
```

- It runs in the foreground and logs to stderr; Ctrl-C, or
  `kill -INT $(head -1 /path/to/data/postmaster.pid)`, shuts
  it down.
- **`-p`**: the TCP port, 5432 by default. **`-k`**: the
  socket's directory, `/tmp` by default; keep its path short,
  as a socket's may not pass 107 bytes. It listens on
  `localhost`.
- **Settings**: `-c NAME=VALUE`, or lines in
  `/path/to/data/postgresql.conf`, which `--init` does not
  write. `shared_buffers` (128MB by default) sets the memory
  budget, split 3/4 to RocksDB's block cache and 1/4 to `sm1`'s
  btree buffer pool: the row store benchmark uses 4GB.
- The release build, `dg/build/digres-release`, runs the same
  way.

## Connect

```
psql -h /tmp -p 5432 -d postgres                 # the socket, as your OS user
psql -h localhost -p 5432 -U NAME -d postgres    # TCP, with the password
```

- **Use PostgreSQL 18's `psql`** (`ext/pg18.6/install/bin`,
  [`BUILDING.md`](BUILDING.md)). Ubuntu 24.04's `psql` 16
  connects and runs SQL, and `\d`, `\dt` and `\di` work, but
  `\l` fails, as it does
  against PostgreSQL 18 itself: it reads
  `pg_database.daticulocale`, which PostgreSQL 17 renamed
  `datlocale`. Any PostgreSQL driver connects.
- `CREATE DATABASE app` makes another database. Each database
  has a numbered directory, `base/<dbid>`.
