-- Verify that a statement timeout ends an ANALYZE while it samples, and
-- that the table can be analyzed after it (ISSUE.md 1.36). A column store
-- table's ANALYZE takes some milliseconds, too short for a timer:
-- sm/sm3/test/test_analyze_stop.cc stops one.
-- 1. Make a table with a primary key and one with none, which sm samples in
--    two ways, in a schema of this session's own: a temporary table is not
--    analyzed.
-- 2. At the largest statistics target, ANALYZE reads every row, which takes
--    many times 1 ms. With that statement_timeout, it fails, for each table
--    and for both in one statement. The timeout is the transaction's own, so
--    the failure ends it, and it cuts short no statement but ANALYZE.
-- 3. Neither table has statistics.
-- 4. With no timeout, ANALYZE of both ends, and both have them.
select 'analyze_timeout_' || pg_backend_pid() as sch \gset
create schema :sch;
set search_path = :sch;
create table an_key (a int primary key, b text);
create table an_heap (a int, b text);
insert into an_key select i, md5(i::text) from generate_series(1, 50000) i;
insert into an_heap select i, md5(i::text) from generate_series(1, 50000) i;
set default_statistics_target = 10000;
begin;
set local statement_timeout = '1ms';
\set ON_ERROR_STOP off
analyze an_key;
\set ON_ERROR_STOP on
rollback;
begin;
set local statement_timeout = '1ms';
\set ON_ERROR_STOP off
analyze an_heap;
\set ON_ERROR_STOP on
rollback;
begin;
set local statement_timeout = '1ms';
\set ON_ERROR_STOP off
analyze an_heap, an_key;
\set ON_ERROR_STOP on
rollback;
select tablename, attname from pg_stats('an_key')
  union all select tablename, attname from pg_stats('an_heap') order by 1, 2;
analyze an_heap, an_key;
select tablename, attname from pg_stats('an_key')
  union all select tablename, attname from pg_stats('an_heap') order by 1, 2;
set client_min_messages = warning;
drop schema :sch cascade;
