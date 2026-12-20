-- Verify a cursor that reads a table by an index reads on when a DDL
-- makes the next statement open the same index again (dg issue 47). The
-- relation cache reloads an open index in place, and an index of sm's has
-- no pg_class row to read it from.
-- Temporary tables, as the 8 sessions run.sh starts share one database.
-- 1. A cursor on an index; ALTER TABLE ... ADD FOREIGN KEY on a table that
--    has rows, whose check reads the referenced table by that index; the
--    cursor reads the rest.
-- 2. The same in a savepoint that rolls back: the cursor reads the rest.
-- 3. A second cursor, opened after the DDL, reads by the same index.
create temp table ci (id int primary key, k int, v int);
insert into ci select i, 1, i from generate_series(1, 100) i;
create index ci_k on ci (k);
create temp table ci_kid1 (p int);
insert into ci_kid1 values (1), (2), (3);
create temp table ci_kid2 (p int);
insert into ci_kid2 values (4), (5);
set enable_seqscan = off;
set enable_bitmapscan = off;
begin;
declare c cursor for select v from ci where k = 1;
fetch 2 from c;
alter table ci_kid1 add foreign key (p) references ci;
move 95 in c;
fetch all from c;
declare d cursor for select v from ci where k = 1 and id < 4;
fetch all from d;
commit;
begin;
declare c cursor for select v from ci where k = 1;
fetch 2 from c;
savepoint s;
alter table ci_kid2 add foreign key (p) references ci;
rollback to s;
move 95 in c;
fetch all from c;
select count(*) from ci where id < 3;
commit;
