-- Verify that a table reads and writes as before once ROLLBACK TO has undone
-- its TRUNCATE, though the transaction locked the table exclusively before
-- the savepoint (dg issue 108). A row store and a column store table.
-- 1. LOCK TABLE, then TRUNCATE in a savepoint, and roll back to it: the rows
--    are back, and an insert, an update and a delete work.
-- 2. TRUNCATE twice, the second in a savepoint: the rollback gives the table
--    as the first one, and an insert after it, left it.
-- 3. TRUNCATE in a savepoint that is released, inside one that is rolled
--    back to: the rows are back.
-- 4. TRUNCATE in a savepoint that is released: the table is empty, and stays
--    so after a later savepoint is rolled back to.
-- 5. TRUNCATE at two nested savepoints, and roll back each in turn.
-- 6. After each commit, the table has what the transaction last saw.
-- The tables are in a schema of the session's own, as run.sh runs this file
-- in eight sessions at once.
select 'tsp_' || pg_backend_pid() as tsp \gset
create schema :tsp;
set search_path to :tsp;
create table tsp_row (a int primary key, b text);
create table tsp_col (a int, b text) with (storage = columnar);
insert into tsp_row values (1, 'one'), (2, 'two');
insert into tsp_col values (1, 'one'), (2, 'two');

-- tsp_row, step 1.
begin;
lock table tsp_row in access exclusive mode;
savepoint x;
truncate tsp_row;
select count(*) from tsp_row;
rollback to x;
select * from tsp_row order by a;
insert into tsp_row values (3, 'three');
update tsp_row set b = 'TWO' where a = 2;
delete from tsp_row where a = 1;
select * from tsp_row order by a;
commit;
select * from tsp_row order by a;
-- tsp_row, step 2.
begin;
truncate tsp_row;
insert into tsp_row values (4, 'four');
savepoint x;
truncate tsp_row;
insert into tsp_row values (5, 'five');
select * from tsp_row order by a;
rollback to x;
select * from tsp_row order by a;
insert into tsp_row values (6, 'six');
commit;
select * from tsp_row order by a;
-- tsp_row, step 3.
begin;
lock table tsp_row in access exclusive mode;
savepoint x;
savepoint y;
truncate tsp_row;
release y;
select count(*) from tsp_row;
rollback to x;
select * from tsp_row order by a;
commit;
-- tsp_row, step 4.
begin;
lock table tsp_row in access exclusive mode;
savepoint x;
truncate tsp_row;
release x;
savepoint y;
insert into tsp_row values (7, 'seven');
rollback to y;
select count(*) from tsp_row;
insert into tsp_row values (8, 'eight');
commit;
select * from tsp_row order by a;
-- tsp_row, step 5.
begin;
lock table tsp_row in access exclusive mode;
savepoint x;
truncate tsp_row;
insert into tsp_row values (9, 'nine');
savepoint y;
truncate tsp_row;
select count(*) from tsp_row;
rollback to y;
select * from tsp_row order by a;
rollback to x;
select * from tsp_row order by a;
commit;
select * from tsp_row order by a;

-- tsp_col, step 1.
begin;
lock table tsp_col in access exclusive mode;
savepoint x;
truncate tsp_col;
select count(*) from tsp_col;
rollback to x;
select * from tsp_col order by a;
insert into tsp_col values (3, 'three');
update tsp_col set b = 'TWO' where a = 2;
delete from tsp_col where a = 1;
select * from tsp_col order by a;
commit;
select * from tsp_col order by a;
-- tsp_col, step 2.
begin;
truncate tsp_col;
insert into tsp_col values (4, 'four');
savepoint x;
truncate tsp_col;
insert into tsp_col values (5, 'five');
select * from tsp_col order by a;
rollback to x;
select * from tsp_col order by a;
insert into tsp_col values (6, 'six');
commit;
select * from tsp_col order by a;
-- tsp_col, step 3.
begin;
lock table tsp_col in access exclusive mode;
savepoint x;
savepoint y;
truncate tsp_col;
release y;
select count(*) from tsp_col;
rollback to x;
select * from tsp_col order by a;
commit;
-- tsp_col, step 4.
begin;
lock table tsp_col in access exclusive mode;
savepoint x;
truncate tsp_col;
release x;
savepoint y;
insert into tsp_col values (7, 'seven');
rollback to y;
select count(*) from tsp_col;
insert into tsp_col values (8, 'eight');
commit;
select * from tsp_col order by a;
-- tsp_col, step 5.
begin;
lock table tsp_col in access exclusive mode;
savepoint x;
truncate tsp_col;
insert into tsp_col values (9, 'nine');
savepoint y;
truncate tsp_col;
select count(*) from tsp_col;
rollback to y;
select * from tsp_col order by a;
rollback to x;
select * from tsp_col order by a;
commit;
select * from tsp_col order by a;

drop table tsp_row, tsp_col;
drop schema :tsp;
