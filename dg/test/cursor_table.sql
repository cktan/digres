-- Verify that a cursor reads on by the table handle its scan began with,
-- when that handle is closed for every other use (dg issue 46).
-- Temporary tables, as the 8 sessions run.sh starts share one database.
-- 1. A foreign key made to the table a cursor reads: its DDL forgets the
--    table's definition, and the cursor reads the rest of the rows.
-- 2. The same in a savepoint that rolls back; another query opens the
--    table, and the cursor reads the rest.
-- 3. A cursor whose scan opens the table at its first fetch, as its keys
--    are known only then: the fetch is in a savepoint, after such a DDL,
--    and the savepoint rolls back. The cursor reads the rest.
-- 4. Two cursors on one handle: one closes, LOCK TABLE opens the table
--    again, and the other cursor reads on.
-- 5. DROP TABLE ... CASCADE drops a foreign key of the table a cursor
--    reads, and the cursor reads the rest.
-- 6. A cursor that fails in a savepoint after the DDL: the transaction
--    goes on, and reads the table.
create temp table ct_top (id int primary key);
insert into ct_top values (1);
create temp table ct (id int primary key, k int, v int,
  t int references ct_top);
insert into ct select i, 1, i, 1 from generate_series(1, 100) i;
create index ct_k on ct (k);
set enable_seqscan = off;
set enable_bitmapscan = off;
begin;
declare c cursor for select v from ct where k = 1;
fetch 2 from c;
create temp table ct_child1 (p int references ct);
move 95 in c;
fetch all from c;
commit;
begin;
declare c cursor for select v from ct where k = 1;
savepoint s;
create temp table ct_child2 (p int references ct);
fetch 2 from c;
rollback to s;
select count(*) from ct where id < 3;
move 95 in c;
fetch all from c;
commit;
begin;
declare c cursor for select v from ct
  where id = any ((select array_agg(i) from generate_series(1, 100) i)::int[]);
savepoint s;
create temp table ct_child5 (p int references ct);
fetch 2 from c;
rollback to s;
move 95 in c;
fetch all from c;
commit;
begin;
declare c cursor for select v from ct where k = 1;
declare d cursor for select v from ct where k = 1;
fetch 2 from c;
fetch 3 from d;
create temp table ct_child3 (p int references ct);
close c;
lock table ct in access share mode;
move 95 in d;
fetch all from d;
commit;
begin;
declare c cursor for select v from ct where k = 1;
fetch 2 from c;
drop table ct_top cascade;
move 95 in c;
fetch all from c;
rollback;
begin;
declare c cursor for select 100 / (v - 50) as q from ct where k = 1;
fetch 2 from c;
savepoint s;
create temp table ct_child4 (p int references ct);
\set ON_ERROR_STOP 0
move 95 in c;
\set ON_ERROR_STOP 1
rollback to s;
select count(*) from ct where id < 3;
close c;
commit;
select sum(v) from ct where id > 0;
