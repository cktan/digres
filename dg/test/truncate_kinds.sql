-- Verify that TRUNCATE of what is no table is an error, also when the session
-- has the relation in its relcache, and that its checks come before it takes
-- a lock or empties anything (ISSUE.md, dg issue 115).
-- 1. Make a table with an index and a view, and read by each: the session now
--    has their descriptors.
-- 2. TRUNCATE each but the table: an error, "is not a table", with ONLY and
--    CASCADE too. So is a list that names the table first, which keeps its
--    row. So is a system catalog, by its own error, and a sequence, made in
--    a transaction that ends there: no other session sees it.
-- 3. The table itself, named twice, is emptied, and a rollback gives its row
--    back.
-- 4. A role with no TRUNCATE privilege on it is refused; with it, but none on
--    a table that references it, TRUNCATE ... CASCADE is refused.
-- 5. With both, both are emptied. Without CASCADE, a table that another
--    references is an error, and keeps its row.
-- The tables are in a schema of the session's own, and its role has a name of
-- its own, as run.sh runs this file in eight sessions at once.
select 'tk_' || pg_backend_pid() as tk \gset
create schema :tk;
set search_path to :tk;
create table tk_t (a int4 primary key, b int4);
create index tk_i on tk_t (b);
create view tk_v as select a, b from tk_t;
insert into tk_t values (1, 1);
select * from tk_v;
set enable_seqscan = off;
select b from tk_t where b = 1;
reset enable_seqscan;
-- 2.
\set ON_ERROR_STOP off
\set VERBOSITY terse
truncate tk_v;
truncate tk_i;
truncate only tk_v cascade;
truncate tk_t, tk_v;
truncate tk_t, tk_i;
truncate tk_t, pg_class;
truncate tk_none;
begin;
create sequence tk_s;
select nextval('tk_s');
truncate tk_s;
rollback;
select * from tk_t;
-- 3.
begin;
truncate tk_t, tk_t;
select count(*) from tk_t;
rollback;
select * from tk_t;
-- 4.
create table tk_c (a int4 references tk_t);
insert into tk_c values (1);
create role :tk;
grant usage on schema :tk to :tk;
set role :tk;
truncate tk_t;
truncate tk_v;
reset role;
grant truncate on tk_t to :tk;
set role :tk;
truncate tk_t cascade;
reset role;
select (select count(*) from tk_t) as t, (select count(*) from tk_c) as c;
-- 5.
truncate tk_t;
grant truncate on tk_c to :tk;
set role :tk;
truncate tk_t cascade;
reset role;
select (select count(*) from tk_t) as t, (select count(*) from tk_c) as c;
\set ON_ERROR_STOP on
\set VERBOSITY default
set client_min_messages = warning;
drop schema :tk cascade;
drop role :tk;
