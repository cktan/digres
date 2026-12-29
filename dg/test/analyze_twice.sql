-- Verify that ANALYZE can name a table twice, as PostgreSQL's can
-- (ISSUE.md, dg issue 112).
-- 1. Make a row store table of 100 rows and a column store table of 100000,
--    in a schema of this session's own: a temporary table is not analyzed,
--    and a column store table with no row group yet has no statistics.
-- 2. ANALYZE each twice in one statement, and the two in turn. Both have
--    statistics.
-- 3. The same after VACUUM, with VACUUM (ANALYZE).
-- 4. The same in a transaction block, at READ COMMITTED, REPEATABLE READ and
--    SERIALIZABLE, after an INSERT of the block's own.
-- 5. A block's ANALYZE that rolls back leaves the statistics as they were.
select 'analyze_twice_' || pg_backend_pid() as sch \gset
create schema :sch;
set search_path = :sch;
create table tw_row (a int primary key, b int);
create table tw_col (a int, b int) with (storage = columnar);
insert into tw_row select i, i % 10 from generate_series(1, 100) i;
insert into tw_col select i, i % 10 from generate_series(1, 100000) i;
analyze tw_row, tw_row;
analyze tw_col, tw_col;
analyze tw_row, tw_col, tw_row, tw_col;
select 'row' as t, attname, n_distinct from pg_stats('tw_row')
  union all select 'col', attname, n_distinct from pg_stats('tw_col')
  order by 1, 2;
vacuum (analyze) tw_row, tw_col, tw_row, tw_col;
begin;
insert into tw_row values (101, 10);
analyze tw_row, tw_row;
commit;
begin isolation level repeatable read;
insert into tw_row values (102, 11);
analyze tw_row, tw_row;
commit;
begin isolation level serializable;
insert into tw_row values (103, 12);
analyze tw_row, tw_row;
commit;
select attname, n_distinct from pg_stats('tw_row') order by 1;
begin;
insert into tw_row values (104, 13);
analyze tw_row, tw_row;
rollback;
select attname, n_distinct from pg_stats('tw_row') order by 1;
set client_min_messages = warning;
drop schema :sch cascade;
