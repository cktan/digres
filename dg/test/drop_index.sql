-- Verify that a DROP INDEX keeps the index's entries until it commits, so
-- that a rollback gives the index back whole, and that an index made later
-- by its name has none of them (ISSUE.md 2.33).
-- 1. Make a table of 1,000 rows, with an index on each of two columns, and
--    scan by an index alone.
-- 2. Drop an index inside a savepoint, and roll back to it: a query by the
--    index finds its rows.
-- 3. Drop it in a transaction that rolls back: the same.
-- 4. Drop it, and write a row. The other index finds that row, and the old
--    ones.
-- 5. Make an index by the dropped one's name on other values: it finds the
--    rows by those, and none by the old values.
-- 6. Drop an index and its table in one transaction.
set enable_seqscan = off;
set enable_sort = off;
-- 1.
create temp table di (a int, b text);
insert into di select g, 'b' || g from generate_series(1, 1000) g;
create index di_a on di (a);
create index di_b on di (b);
explain (costs off) select * from di where a = 500;
-- 2.
begin;
savepoint s;
drop index di_a;
rollback to s;
select * from di where a = 500;
select count(*) from di where a > 0;
commit;
-- 3.
begin;
drop index di_a;
rollback;
explain (costs off) select * from di where a = 500;
select count(*) from di where a > 0;
-- 4.
drop index di_a;
insert into di values (1001, 'b1001');
select * from di where b in ('b500', 'b1001') order by b;
select count(*) from di where b > '';
-- 5.
create index di_a on di ((a + 5000));
explain (costs off) select * from di where a + 5000 = 5500;
select * from di where a + 5000 = 5500;
select count(*) from di where a + 5000 > 0;
select count(*) from di where a + 5000 <= 1001;
-- 6.
begin;
drop index di_b;
drop table di;
commit;
