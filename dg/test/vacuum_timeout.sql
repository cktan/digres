-- Verify that a statement timeout fails a VACUUM of several tables, and that
-- they can be vacuumed after it (ISSUE.md, dg issue 113).
-- 1. Make two tables of 20000 rows, in a schema of this session's own.
-- 2. VACUUM the first, named 100 times, with a statement_timeout of 1 ms. It
--    fails: sm does not stop inside a table, so digres acts on the timeout
--    as one ends. A busy machine can fire the timer some milliseconds late,
--    after a VACUUM of a few tables has ended (dg issue 146), but not one of
--    100. It is one table, as the open of another looks for a timeout too.
--    The timeout is the transaction's own, so it cuts short no statement
--    but VACUUM. The check after the last table is vacuum_timeout.sh's.
-- 3. With no timeout, VACUUM of both ends, and each has its rows.
select 'vacuum_timeout_' || pg_backend_pid() as sch \gset
create schema :sch;
set search_path = :sch;
create table va (a int primary key, b text);
create table vb (a int, b text);
insert into va select i, md5(i::text) from generate_series(1, 20000) i;
insert into vb select i, md5(i::text) from generate_series(1, 20000) i;
select string_agg('va', ', ') as tables from generate_series(1, 100) \gset
begin;
set local statement_timeout = '1ms';
\set ON_ERROR_STOP off
vacuum :tables;
\set ON_ERROR_STOP on
rollback;
vacuum va, vb;
select count(*), sum(a) from va;
select count(*), sum(a) from vb;
set client_min_messages = warning;
drop schema :sch cascade;
