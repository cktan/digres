-- Verify that an UPDATE or DELETE of a unique key uses its index, even in
-- a small analyzed table: dead versions soon make a scan slow.
--
-- 1. Make a table of 100 rows with a primary key, and one with a key of
--    two columns, and vacuum analyze both.
-- 2. Explain an update and a delete of one key of each, by a constant and
--    by a parameter: each uses the index.
-- 3. Explain an update of a range, and of one column of the two-column
--    key: each may match many rows, and scans.
-- 4. Explain a select of one key: it keeps PostgreSQL's scan.
-- 5. With index scans off, explain an update of one key: it scans,
--    disabled.
-- A schema of its own, as the 8 sessions run.sh starts share one
-- database.
select 'kl_' || pg_backend_pid() as s \gset
create schema :s;
set search_path = :s;
create table kl (id int primary key, v int);
insert into kl select g, 0 from generate_series(1, 100) g;
create table kl2 (a int, b int, v int, primary key (a, b));
insert into kl2 select g, g, 0 from generate_series(1, 100) g;
vacuum analyze kl;
vacuum analyze kl2;

explain (costs off) update kl set v = v + 1 where id = 7;
explain (costs off) delete from kl where id = 7;
explain (costs off) update kl2 set v = 1 where a = 7 and b = 7;
set plan_cache_mode = force_generic_plan;
prepare u(int) as update kl set v = v + 1 where id = $1;
explain (costs off) execute u(7);
reset plan_cache_mode;

explain (costs off) update kl set v = 1 where id > 7;
explain (costs off) update kl2 set v = 1 where a = 7;

explain (costs off) select v from kl where id = 7;

set enable_indexscan = off;
set enable_bitmapscan = off;
explain (costs off) update kl set v = 1 where id = 7;
reset enable_indexscan;
reset enable_bitmapscan;

drop table kl, kl2;
reset search_path;
drop schema :s;
