-- Verify that a cursor over an aggregate has no current row of its table,
-- so WHERE CURRENT OF of it fails, on a column store table, where one fx
-- node scans the table and aggregates it, as on a row store table (dg
-- issue 131).
-- 1. Make a column store table, and see that fx runs its aggregates.
-- 2. DELETE and UPDATE through a cursor over an aggregate, before and
--    after a FETCH: each says that the cursor is not updatable.
-- 3. The same with GROUP BY.
-- 4. The same with an aggregate on a row store table: the same error.
-- 5. A cursor over a scan of the column store table still names its row,
--    for a DELETE and an UPDATE.
-- 6. In a UNION ALL of a scan and an aggregate, the row of the scan is
--    named, and the row of the aggregate is no row of the table.
\set ON_ERROR_STOP off
create temp table ca (id int, v int) with (storage = columnar);
insert into ca select g, g % 5 from generate_series(1, 3000) g;
vacuum analyze ca;
\echo 1. the plans
explain (costs off) select sum(v) from ca where v > 2;
explain (costs off) select v, count(*) from ca where v > 2 group by v;
\echo 2. an aggregate
begin;
declare c cursor for select sum(v) from ca where v > 2;
savepoint s;
delete from ca where current of c;
rollback to s;
update ca set v = 9 where current of c;
rollback to s;
fetch 1 from c;
savepoint s;
delete from ca where current of c;
rollback to s;
update ca set v = 9 where current of c;
rollback;
\echo 3. with GROUP BY
begin;
declare c cursor for select v, count(*) from ca where v > 3 group by v;
savepoint s;
delete from ca where current of c;
rollback to s;
fetch 1 from c;
savepoint s;
delete from ca where current of c;
rollback to s;
update ca set v = 9 where current of c;
rollback;
\echo 4. a row store table
create temp table ra as select * from ca;
begin;
declare c cursor for select sum(v) from ra where v > 2;
fetch 1 from c;
delete from ra where current of c;
rollback;
\echo 5. a scan
begin;
declare c cursor for select id, v from ca where id in (70, 71);
fetch 1 from c;
delete from ca where current of c returning id;
fetch 1 from c;
update ca set v = 9 where current of c returning id, v;
select count(*) from ca;
rollback;
\echo 6. a scan and an aggregate
begin;
declare c cursor for select id from ca where id = 70
  union all select sum(v) from ca where v > 2;
fetch 1 from c;
delete from ca where current of c returning id;
fetch 1 from c;
delete from ca where current of c returning id;
rollback;
select count(*), sum(v) from ca;
