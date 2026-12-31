-- Verify that a scan of a column store table of many row groups, whose
-- list it reads in batches of 64 (ISSUE.md 2.26), gives the rows that its
-- statement sees, whatever its transaction writes before it ends.
-- 1. INSERT ... SELECT makes 100 row groups of a debug build's 1,000 rows
--    (../../BUILDING.md).
-- 2. A selective query and one with LIMIT 1, on the first and on the last
--    row groups, and one that no row group can answer.
-- 3. A cursor reads one row. Its transaction then loads 5,000 rows, and
--    deletes 300 of a row group that the cursor has not reached.
-- 4. The cursor goes on: 99,999 rows more, the deleted ones among them.
-- 5. A new query sees the writes.
create temp table cl (id int not null, v int) with (storage = columnar);
insert into cl select g, g from generate_series(1, 100000) g;
\echo 2. queries of few row groups
select * from cl where id = 5;
select * from cl where id = 99995;
select v from cl where id > 99000 order by id limit 1;
select count(*) from cl where id > 200000;
\echo 3. a cursor, and writes after it opened
begin;
declare c no scroll cursor for select id from cl;
fetch 1 from c;
insert into cl select g, g from generate_series(200001, 205000) g;
delete from cl where id between 99001 and 99300;
\echo 4. the rest of the cursor
fetch all from c \g | tail -n 3
close c;
\echo 5. a new query
select count(*), max(id) from cl;
commit;
