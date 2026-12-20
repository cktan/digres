-- Verify that count(*) over an index-only scan of an LSM index counts the
-- rows its bounds name, with no column of an entry read where the bounds
-- hold every key: text equalities around the 64 bytes the scan trusts,
-- integer equalities, ranges and IN lists, cut entries, and an expression
-- key, which the scan cannot trust. Also verify that an index scan reads
-- the right rows, by the row key each entry names, of a table keyed by a
-- primary key and of one with none. Temporary tables, as the 8 sessions
-- run.sh starts share one database.
-- 1. Make a keyless table of short, prefix, long and null text values and
--    integers, with LSM indexes on text, on varchar, on (int, text) and on
--    an expression, then delete and update some rows.
-- 2. Count by each index, as index-only scans.
-- 3. Count the same by a sequential scan: the two sets must agree.
-- 4. Make a keyed table, and read rows by its LSM index, then by a
--    sequential scan: the two must agree.
-- 5. Read the rows of a key through the index in batches, rows close
--    in the store then far apart, and through a cursor whose reads
--    ahead cross a rollback to a savepoint: each gives the rows a
--    sequential scan gives. A temporary table keeps no statistics, so
--    ANALYZE's scattered rows are sm3's test (test_tree.cc).
create temp table il (t text, v varchar(5000), n int, b int8);
insert into il select 'k' || (i % 7), 'v' || (i % 5), i % 11, i
  from generate_series(1, 700) i;
insert into il values ('k1x', 'v1x', 0, 0), ('k', 'v', 0, 0),
  (null, null, null, null);
insert into il select repeat('p', 1400) || (i % 3), repeat('p', 1400) || (i % 3),
  i % 11, i from generate_series(1, 30) i;
insert into il select repeat('r', 64 + i % 3), 'v', 3, i
  from generate_series(1, 30) i;
-- Keys longer than an entry's budget: cut, in the (n, t) index.
insert into il select repeat('c', 4100) || (i % 2), 'v', 5, i
  from generate_series(1, 12) i;
delete from il where t = 'k3' and b < 100;
update il set t = 'k9' where t = 'k2' and b < 50;
update il set n = 4 where n = 6 and b < 300;
create index il_t on il (t);
create index il_v on il (v);
create index il_nt on il (n, t);
create index il_b on il (b);
create index il_lower on il (lower(t));
set enable_seqscan = off;
set enable_bitmapscan = off;
explain (costs off) select count(*) from il where t = 'k3';
explain (costs off) select count(*) from il where n = 5;
select count(*) from il where t = 'k3';
select count(*) from il where t = 'k1';
select count(*) from il where t = 'k';
select count(*) from il where t = 'k1x';
select count(*) from il where t = 'k9';
select count(*) from il where t = 'zz';
select count(*) from il where t = repeat('p', 1400) || '0';
select count(*) from il where t = repeat('p', 1400);
select count(*) from il where t = repeat('r', 64);
select count(*) from il where t = repeat('r', 65);
select count(*) from il where t = repeat('r', 66);
select count(*) from il where t = repeat('c', 4100) || '1';
select count(*) from il where t is null;
select count(*) from il where v = 'v2';
select count(*) from il where v = 'v';
select count(*) from il where n = 5;
select count(*) from il where n = 6;
select count(*) from il where n = 4;
select count(*) from il where n = 3 and t = repeat('r', 65);
select count(*) from il where n > 8;
select count(*) from il where n >= 2 and n < 5;
select count(*) from il where n in (1, 5, 9);
select count(*) from il where n = 5::int8;
select count(*) from il where b = 7;
select count(*) from il where b between 100 and 199;
select count(*) from il where b > 600;
select count(*) from il where b = 7::int2;
select count(*) from il where lower(t) = 'k3';
set enable_indexonlyscan = off;
set enable_indexscan = off;
set enable_seqscan = on;
select count(*) from il where t = 'k3';
select count(*) from il where t = 'k1';
select count(*) from il where t = 'k';
select count(*) from il where t = 'k1x';
select count(*) from il where t = 'k9';
select count(*) from il where t = 'zz';
select count(*) from il where t = repeat('p', 1400) || '0';
select count(*) from il where t = repeat('p', 1400);
select count(*) from il where t = repeat('r', 64);
select count(*) from il where t = repeat('r', 65);
select count(*) from il where t = repeat('r', 66);
select count(*) from il where t = repeat('c', 4100) || '1';
select count(*) from il where t is null;
select count(*) from il where v = 'v2';
select count(*) from il where v = 'v';
select count(*) from il where n = 5;
select count(*) from il where n = 6;
select count(*) from il where n = 4;
select count(*) from il where n = 3 and t = repeat('r', 65);
select count(*) from il where n > 8;
select count(*) from il where n >= 2 and n < 5;
select count(*) from il where n in (1, 5, 9);
select count(*) from il where n = 5::int8;
select count(*) from il where b = 7;
select count(*) from il where b between 100 and 199;
select count(*) from il where b > 600;
select count(*) from il where b = 7::int2;
select count(*) from il where lower(t) = 'k3';
reset enable_indexonlyscan;
reset enable_indexscan;
reset enable_seqscan;
create temp table ik (id int8 primary key, t text, phone text);
insert into ik select i, 'k' || (i % 7), 'ph' || i from generate_series(1, 200) i;
delete from ik where t = 'k3' and id < 50;
update ik set t = 'k3' where id in (1, 2);
create index ik_t on ik (t);
set enable_seqscan = off;
set enable_bitmapscan = off;
explain (costs off) select phone from ik where t = 'k3' order by phone;
select phone from ik where t = 'k3' order by phone;
select sum(b) from il where t = 'k4';
set enable_indexscan = off;
set enable_seqscan = on;
select phone from ik where t = 'k3' order by phone;
select sum(b) from il where t = 'k4';
insert into ik select i, 'many', 'm' || i from generate_series(300, 340) i;
insert into ik select i, 'many', 'm' || i from generate_series(1000, 1020) i;
set enable_seqscan = off;
set enable_indexscan = on;
select count(*), sum(id), string_agg(phone, ',' order by id) from ik
  where t = 'many';
begin;
declare c cursor for select id, phone from ik where t = 'many';
fetch 5 from c;
savepoint s1;
insert into ik values (2000, 'many', 'gone');
fetch 9 from c;
rollback to s1;
fetch all from c;
commit;
set enable_indexscan = off;
set enable_seqscan = on;
select count(*), sum(id), string_agg(phone, ',' order by id) from ik
  where t = 'many';
