-- Verify a column store table takes values past 2,048 bytes, holds them
-- in the annexes of its row groups, and reads each back whole
-- (../../sm/COLANNEX_PLAN.md).
-- 1. INSERT ... SELECT loads 12,000 rows, every tenth with a text of
--    3,000 to 102,900 bytes: row groups full at a debug build's 1,000
--    rows or 16 MB in all, its annex files of 4 MB
--    (../../BUILDING.md), the rest in the delta store.
-- 2. The count, the lengths and an md5 of the long values match the
--    values built again.
-- 3. INSERT ... SELECT into a row store table copies them whole.
-- 4. An UPDATE that leaves the long column alone: each long value
--    reads back the same.
-- 5. A row of 40 values of 10,000 bytes reads back whole.
-- 6. INSERT ... SELECT loads 32 rows of 40 values of 1,800 bytes, each
--    in place: 72,000 bytes a row, past a tuple's 65,535 (dg issue 99).
--    Each full row group stores some of them for ANALYZE, and the rest go
--    to the delta store. ANALYZE of them is in estimate_drift.sh: a
--    temporary table is not analyzed.
create temp table annex_c (id int, b text) with (storage = columnar);
create temp view annex_want as
  select g as id,
    case when g % 10 = 0 then repeat(chr(97 + g % 26), 3000 + g * 10)
      else 's' || g end as b
  from generate_series(1, 12000) g;
insert into annex_c select * from annex_want;
select count(*), sum(length(b)) from annex_c where length(b) > 2048;
select (select md5(string_agg(md5(b), '' order by id)) from annex_c)
  = (select md5(string_agg(md5(b), '' order by id)) from annex_want)
  as same;
create temp table annex_r (id int, b text);
insert into annex_r select * from annex_c;
select (select md5(string_agg(md5(b), '' order by id)) from annex_r)
  = (select md5(string_agg(md5(b), '' order by id)) from annex_want)
  as copied;
update annex_c set id = id + 100000 where id % 20 = 0;
select (select md5(string_agg(md5(b), '' order by id % 100000))
          from annex_c)
  = (select md5(string_agg(md5(b), '' order by id)) from annex_want)
  as updated;
create temp table annex_w (c1 text, c2 text, c3 text, c4 text, c5 text,
  c6 text, c7 text, c8 text, c9 text, c10 text, c11 text, c12 text,
  c13 text, c14 text, c15 text, c16 text, c17 text, c18 text, c19 text,
  c20 text, c21 text, c22 text, c23 text, c24 text, c25 text, c26 text,
  c27 text, c28 text, c29 text, c30 text, c31 text, c32 text, c33 text,
  c34 text, c35 text, c36 text, c37 text, c38 text, c39 text, c40 text)
  with (storage = columnar);
insert into annex_w select r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r,
  r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r
  from (select repeat('w', 10000) r) s;
select length(c1) + length(c20) + length(c40), md5(c33) = md5(repeat('w', 10000))
  from annex_w;
drop table annex_w;
create temp table annex_s (c1 text, c2 text, c3 text, c4 text, c5 text,
  c6 text, c7 text, c8 text, c9 text, c10 text, c11 text, c12 text,
  c13 text, c14 text, c15 text, c16 text, c17 text, c18 text, c19 text,
  c20 text, c21 text, c22 text, c23 text, c24 text, c25 text, c26 text,
  c27 text, c28 text, c29 text, c30 text, c31 text, c32 text, c33 text,
  c34 text, c35 text, c36 text, c37 text, c38 text, c39 text, c40 text)
  with (storage = columnar);
insert into annex_s select r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r,
  r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r
  from (select left((select string_agg(md5(g || ':' || k), '')
                       from generate_series(1, 57) k), 1800) r
          from generate_series(1, 32) g) s;
select count(*), sum(length(c40)) from annex_s;
drop table annex_s;
drop table annex_r;
drop view annex_want;
drop table annex_c;
