-- An insert writes the entries of its non-unique indexes with its row,
-- so they appear and go with it.
-- 1. Make a table with a primary key, a unique index and 3 others.
-- 2. Read each row back through each index.
-- 3. Roll back an insert to a savepoint, and abort one.
-- 4. Delete a row and insert the same one again, in one transaction
--    and in the next.
-- 5. Insert a duplicate primary key and a duplicate unique value.
-- 6. Make an index after the rows, then insert more.
-- The table is in a schema of the session's own, as run.sh runs this file
-- in eight sessions at once.
select 'ii_' || pg_backend_pid() as ii \gset
create schema :ii;
set search_path to :ii;
create table ii (id int primary key, u int, a int, b text, c int);
create unique index ii_u on ii (u);
create index ii_a on ii (a);
create index ii_b on ii (b) include (c);
create index ii_c on ii (c) where c > 0;
insert into ii values (1, 1, 10, 'x', 1), (2, 2, 10, 'y', 0),
  (3, 3, null, null, 3);
set enable_seqscan = off;
set enable_bitmapscan = off;
explain (costs off) select id from ii where a = 10;
select id from ii where a = 10 order by id;
select b, c from ii where b = 'y';
select id from ii where c > 0 order by id;
select id from ii where a is null;

begin;
savepoint s;
insert into ii values (4, 4, 10, 'x', 4);
select id from ii where a = 10 order by id;
rollback to s;
select id from ii where a = 10 order by id;
insert into ii values (5, 5, 10, 'x', 5);
commit;
select id from ii where a = 10 order by id;

begin;
insert into ii values (6, 6, 10, 'x', 6);
rollback;
select id from ii where b = 'x' order by id;

begin;
delete from ii where id = 1;
insert into ii values (1, 1, 10, 'x', 1);
select id from ii where a = 10 order by id;
commit;
delete from ii where id = 2;
select id from ii where a = 10 order by id;
insert into ii values (2, 2, 10, 'y', 0);
select id from ii where a = 10 order by id;
select id from ii where b = 'y';

\set ON_ERROR_STOP 0
insert into ii values (1, 7, 10, 'z', 7);
insert into ii values (7, 1, 10, 'z', 7);
\set ON_ERROR_STOP 1
select id from ii where b = 'z';

create index ii_ab on ii (a, b);
insert into ii values (8, 8, 20, 'w', 8);
explain (costs off) select id from ii where a = 20 and b = 'w';
select id from ii where a = 20 and b = 'w';
select id from ii where a = 10 order by id;
drop table ii;
