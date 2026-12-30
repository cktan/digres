-- Verify that deletes and updates in one row group of a column store table,
-- whose deleted rows are one entry (../sm/COLSTORE.md §9), give what a row
-- store gives: each count below is PostgreSQL's.
-- 1. Make a table of 3000 rows, in row groups of 1000 on a debug build.
-- 2. A join that finds each row twice deletes it once.
-- 3. A DELETE in a WITH: the main query does not see it.
-- 4. Savepoints: rows deleted, rolled back, and deleted again; an update
--    under a savepoint that is released.
-- 5. A cursor opened before a delete still gives the rows.
-- 6. A REPEATABLE READ block sees its own deletes; an aborted one leaves
--    none.
-- 7. A delete, then a change of its table in the same transaction: a
--    rewrite, ADD COLUMN, TRUNCATE, DROP. The change sees the delete,
--    and the commit does not fail on a store that is gone.
select 'columnar_deletes_' || pg_backend_pid() as sch \gset
create schema :sch;
set search_path = :sch;
create table cd (id int, v int) with (storage = columnar);
insert into cd select i, 0 from generate_series(1, 3000) i;
delete from cd using (values (10), (10), (11)) j(k) where id = k;
select count(*), sum(id) from cd;
with d as (delete from cd where id between 20 and 29 returning id)
  select (select count(*) from d), (select count(*) from cd);
select count(*), sum(id) from cd;
begin;
delete from cd where id = 30;
savepoint a;
delete from cd where id between 31 and 40;
select count(*), sum(id) from cd;
rollback to a;
select count(*), sum(id) from cd;
delete from cd where id between 31 and 32;
savepoint b;
update cd set v = 1 where id between 33 and 40;
release b;
update cd set v = v + 1 where id between 39 and 42;
select count(*), sum(id), sum(v) from cd;
commit;
select count(*), sum(id), sum(v) from cd;
begin;
declare c cursor for select id from cd where id between 50 and 55 order by id;
fetch 2 from c;
delete from cd where id between 50 and 55;
fetch all from c;
select count(*), sum(id), sum(v) from cd;
rollback;
begin isolation level repeatable read;
select count(*), sum(id), sum(v) from cd;
delete from cd where id % 3 = 0;
delete from cd where id % 5 = 0;
select count(*), sum(id), sum(v) from cd;
rollback;
select count(*), sum(id), sum(v) from cd;
delete from cd where id % 3 = 0;
select count(*), sum(id), sum(v) from cd;
begin;
delete from cd where id % 7 = 0;
alter table cd alter column v type bigint;
select count(*), sum(id), sum(v) from cd;
delete from cd where id % 11 = 0;
commit;
select count(*), sum(id), sum(v) from cd;
begin;
delete from cd where id % 17 = 0;
alter table cd add column w int default 5;
delete from cd where id % 19 = 0;
savepoint a;
truncate cd;
select count(*) from cd;
rollback to a;
select count(*), sum(id), sum(w) from cd;
commit;
begin;
delete from cd where id % 23 = 0;
truncate cd;
insert into cd select i, 0, 0 from generate_series(1, 2000) i;
delete from cd where id % 2 = 0;
commit;
select count(*), sum(id) from cd;
create table cd2 (id int) with (storage = columnar);
insert into cd2 select i from generate_series(1, 2000) i;
begin;
delete from cd2 where id % 23 = 0;
drop table cd2;
commit;
select count(*), sum(id) from cd;
set client_min_messages = warning;
drop schema :sch cascade;
