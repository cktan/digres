-- Verify that an expression that reads few columns of a wide row, each
-- fetched alone (smstore_fetch_cols()), gets their values, and that what
-- reads the rest of the row after it does too.  Temporary tables, as the 8
-- sessions run.sh starts share one database.  In each row column cN holds
-- N * 1000 + the row's id, so a wrong place shows.
-- 1. A table of 40 columns whose types alternate, its key in the middle.
-- 2. A filter on one column and the output of another; expressions, a
--    subquery that reads an outer column, tableoid, and the whole row.
-- 3. Rows that a sort, a hash join, a materialize and a cursor keep.
-- 4. An index scan: a key read again on the row, a qual of another column,
--    an expression index, and a nested loop's runtime key.
-- 5. UPDATE and DELETE ... WHERE CURRENT OF a cursor that does not select
--    the key, by a table scan and by an index scan.
-- 6. UPDATE with RETURNING, UPDATE ... FROM, and FOR UPDATE.
-- 7. A column added after the rows were written, and one dropped.
-- 8. A filter on one column, then the whole row into another table.
select 'create temp table w (' || string_agg(format('c%s %s', i,
      (array['int4', 'int8', 'text', 'int2'])[(i - 1) % 4 + 1]), ', '
      order by i) || ', primary key (c20))' from generate_series(1, 40) i \gexec
select format('insert into w select %s from generate_series(1, 20) g',
    string_agg(format((array['%s000 + g', '%s000 + g', '(%s000 + g)::text',
      '(%s000 %% 30000 + g)::int2'])[(i - 1) % 4 + 1], i), ', ' order by i))
  from generate_series(1, 40) i \gexec
select count(*), sum(c37), min(c39), max(c40) from w;
select c37, c3 from w where c38 = 38005;
select c39 from w where c1 < 1003 and c25 + c37 > 0 order by c39;
select c33, (select max(v.c34) from w v where v.c37 = w.c37) from w where c29 = 29007;
select tableoid::regclass, c37 from w where c33 = 33002;
select row(w.*) from w where c39 = '39004';
select c35, c37 from w order by c37 desc limit 3;
select a.c33, b.c39 from w a join w b on a.c37 = b.c37 where b.c38 < 38004 order by 1;
begin;
declare k scroll cursor for select c39 from w order by c38;
fetch 2 from k;
fetch last from k;
fetch first from k;
commit;
create index w_c29 on w (c29);
create index w_sum on w ((c25 + c37));
set enable_seqscan = off;
select c39 from w where c29 = 29007 and c34 > 0;
select c39 from w where c29 between 29003 and 29009 and c37 % 2 = 0 order by c29;
select c39 from w where c25 + c37 = 62010;
set enable_hashjoin = off;
set enable_mergejoin = off;
select a.c33, b.c39 from (values (33002), (33009)) a(c33), w b
  where b.c29 = a.c33 - 4000 order by 1;
begin;
declare i cursor for select c39 from w where c29 = 29011;
fetch 1 from i;
update w set c39 = 'by index' where current of i;
commit;
reset enable_seqscan;
begin;
declare s cursor for select c37 from w where c38 = 38012;
fetch 1 from s;
update w set c39 = 'by table' where current of s;
fetch 1 from s;
commit;
begin;
declare d cursor for select c37 from w where c38 = 38013;
fetch 1 from d;
delete from w where current of d;
commit;
select c1, c38, c39 from w where c29 between 29010 and 29014 order by c1;
update w set c37 = c37 + 500 where c38 = 38001 returning c1, c20, c36, c37, c40;
update w set c39 = v.c35 from w v where v.c37 = w.c37 and w.c1 = 1002
  returning w.c39, v.c40, w.c3;
select c37, c40 from w where c38 = 38003 for update;
alter table w add column c41 int8 default 41000;
alter table w drop column c30;
select c41, c39, c31 from w where c37 = 37005;
select count(*), sum(c37), sum(c41), count(c39) from w;
create temp table w2 as select * from w where c38 = 38007;
select count(*) from w join w2 on row(w.*) is not distinct from row(w2.*);
select c1, c2, c3, c19, c20, c21, c39, c40, c41 from w2;
