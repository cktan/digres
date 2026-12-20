# bench.oltp

The OLTP write mix of pgbench on PostgreSQL 18 and digres.

`run.sh` runs three of pgbench's built-in scripts:

- `tpcb-like`: three updates, one select and one insert in one
  transaction. Every client updates one of a few branch rows, so
  at many clients it measures row-lock waits as well.
- `simple-update`: an account update, a select and a history
  insert. It has no hot rows.
- `select-only`: one select by primary key.

## Run

    bench.oltp/run.sh          both systems, and the ratio
    bench.oltp/run.sh pg|dg    one system

- Settings: `SCALE` (10), `CLIENTS` ("1 16"),
  `SECONDS_PER_RUN` (10), `ROUNDS` (3), `PORT`.
- Each run is prepared (`-M prepared`). The table shows the
  median of the rounds.
- `PG18` names PostgreSQL 18's install. The default is
  `bench/build/pg18`, else `ext/pg18.6/install`.
- digres must be `dg/build/digres-release` (`make -C dg release
  -j4`). Rules for the builds are in
  [`../bench.old/CODE.md`](../bench.old/CODE.md).
- Data directories and logs are under `build/run`.
