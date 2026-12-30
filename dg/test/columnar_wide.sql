-- Verify that a column store row of more than 65,535 bytes in place, too
-- long for a tuple of sm's, is updated, deleted and locked in its row group,
-- as a row of a row store is (dg issue 114).
-- 1. Load 60 rows of 40 text values of 1,984 bytes, distinct, into a column
--    store table and a row store one: full row groups on any build, with row
--    groups of 16 MB or 1,000 rows on a debug one.
-- 2. DELETE one row; DELETE one RETURNING its values, first and last.
-- 3. UPDATE one column: the other 39 stay, and RETURNING gives them.
-- 4. DELETE by a join, whose scan is no longer on the row.
-- 5. FOR UPDATE and FOR SHARE, at READ COMMITTED and REPEATABLE READ.
-- 6. DELETE and UPDATE of a cursor's row, RETURNING.
-- 7. A DELETE rolled back to a savepoint leaves its row.
-- 8. A rewrite of the table, ALTER COLUMN TYPE, and SET NOT NULL read the
--    rows; the same writes then work again.
-- 9. The rows left are the row store's, after the same statements.
-- 10. DELETE of every row.
select 'columnar_wide_' || pg_backend_pid() as sch \gset
create schema :sch;
set search_path = :sch;
\set QUIET on
select 'create table ' || t || ' (id int, '
    || string_agg('c' || i || ' text', ', ' order by i) || ')' || w
  from generate_series(1, 40) i,
    (values ('wc', ' with (storage = columnar)'), ('wr', '')) k(t, w)
  group by t, w order by t \gexec
select 'insert into wr select g, '
    || string_agg('rpad(g || ''.' || i || '.'', 1984, md5((g * 100 + '
         || i || ')::text))', ', ' order by i)
    || ' from generate_series(1, 60) g'
  from generate_series(1, 40) i \gexec
insert into wc select * from wr;
\echo 2. DELETE
delete from wc where id = 1;
delete from wc where id = 2
  returning id, left(c1, 5), left(c40, 5), length(c40);
\echo 3. UPDATE
update wc set c7 = 'seven' where id = 3
  returning id, c7, left(c40, 5), length(c40);
update wc set c40 = c1 where id = 4 returning id, left(c40, 5);
\echo 4. DELETE by a join
delete from wc using (values (5), (6), (6)) j(k) where id = k
  returning id, left(c39, 5);
\echo 5. locks
select id, left(c40, 5) from wc where id = 8 for update;
select id, left(c40, 5) from wc where id = 8 for share;
begin isolation level repeatable read;
select id, left(c40, 5) from wc where id = 9 for update;
update wc set c1 = 'nine' where id = 9;
delete from wc where id = 10 returning left(c40, 6);
commit;
\echo 6. a cursor
begin;
declare c cursor for select id, left(c40, 6) from wc where id in (11, 12)
  for update;
fetch c;
delete from wc where current of c returning id, left(c1, 5);
fetch c;
update wc set c2 = 'two' where current of c returning id, left(c1, 5), c2;
commit;
\echo 7. a savepoint
begin;
savepoint a;
delete from wc where id = 13;
rollback to a;
select count(*) from wc where id = 13;
commit;
\echo 8. a rewrite
alter table wc alter column id type bigint;
alter table wc alter column c40 set not null;
delete from wc where id = 14 returning id, left(c40, 6);
update wc set c1 = 'fifteen' where id = 15;
\echo 9. as a row store
delete from wr where id in (1, 2, 5, 6, 10, 11, 14);
update wr set c7 = 'seven' where id = 3;
update wr set c40 = c1 where id = 4;
update wr set c1 = 'nine' where id = 9;
update wr set c2 = 'two' where id = 12;
update wr set c1 = 'fifteen' where id = 15;
select 'create view ' || t || '_sum as select id, md5('
    || string_agg('c' || i, ' || ' order by i) || ') as sum from ' || t
  from generate_series(1, 40) i, (values ('wc'), ('wr')) k(t)
  group by t order by t \gexec
select count(*), count(c.id), count(r.id), sum((c.sum = r.sum)::int) as same
  from wc_sum c full join wr_sum r on c.id = r.id;
\echo 10. every row
delete from wc;
select count(*) from wc;
drop view wc_sum, wr_sum;
drop table wc, wr;
drop schema :sch;
