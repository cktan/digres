-- Verify that COPY ... (FREEZE) loads its rows as a COPY does: digres takes
-- FREEZE and ignores it, where PostgreSQL takes it and where it refuses it
-- (../../ISSUE.md, dg issue 106).
-- Temporary tables, as the 8 sessions run.sh starts share one database.
-- 1. Create a table and COPY into it with FREEZE in one transaction, as
--    PostgreSQL allows: the rows are there after the commit.
-- 2. TRUNCATE the table and COPY into it with FREEZE in one transaction,
--    then abort: the table has its rows from before.
-- 3. TRUNCATE and COPY with FREEZE in a savepoint, then roll back to it:
--    the table has its rows from before.
-- 4. COPY with FREEZE into the table, which has rows, outside a
--    transaction block, which PostgreSQL refuses: the rows are added.
begin;
create temp table cf (a int primary key, b text);
copy cf from stdin (freeze);
1	one
2	two
3	three
\.
commit;
select count(*), sum(a) from cf;
begin;
truncate cf;
copy cf from stdin (freeze);
10	ten
\.
select count(*), sum(a) from cf;
rollback;
select count(*), sum(a) from cf;
begin;
savepoint s;
truncate cf;
copy cf from stdin (freeze);
20	twenty
\.
select count(*), sum(a) from cf;
rollback to savepoint s;
commit;
select count(*), sum(a) from cf;
copy cf from stdin (freeze);
4	four
5	five
\.
select a, b from cf order by a;
