-- Verify a column store table, made WITH (storage = columnar): its keys
-- and indexes taken with a warning and not made, its rows loaded,
-- inserted, read, updated and deleted.
-- 1. Make one, with a primary key, a unique key and a foreign key:
--    each is a warning, and the primary key's NOT NULL holds.
-- 2. CREATE INDEX is a warning too.
-- 3. INSERT ... SELECT loads 25,000 rows into row groups; one INSERT
--    puts a row into the delta store; scans read every row.
-- 4. UPDATE, DELETE ... RETURNING and SELECT ... FOR UPDATE of rows of
--    a row group, by the scan's name of the row; a DELETE by _id, a
--    TID scan's, which sm finds the row group of; an UPDATE in a
--    REPEATABLE READ transaction.
-- 5. Scans with bounds, by each kind of qual a bound is made from,
--    give what the same scans of a row store copy give; a scan of
--    some columns gives them; an UPDATE writes every column, as
--    its scan reads them all.
-- 6. ADD COLUMN with a default, DROP COLUMN, ALTER COLUMN TYPE, a
--    rewrite, and TRUNCATE.
-- 7. CREATE TABLE AS and COPY load one too.
-- 8. A SERIALIZABLE transaction cannot read it: a feature not
--    supported, SQLSTATE 0A000.
-- 9. storage = 'row' is a row store table ('row' quoted, as ROW is a
--    keyword); another value is refused.
-- 10. A row store table's foreign key that references a column store
--     table fails, as the referenced column has no unique key.
-- 12. TABLESAMPLE is refused: a feature not supported.
-- 14. Values of 2,048 and 2,049 bytes are taken: one past 2,048 bytes
--     goes to its row group's annex at the seal (COLANNEX_PLAN.md).
-- 13. A DELETE ... USING whose join matches a row of a row group twice,
--     the scan on the row each time, deletes it once, at REPEATABLE
--     READ too, as PostgreSQL does.
-- 11. Bounds on a numeric(10,2) column, of constants at a finer scale
--     or past its precision, give what a row store copy gives: 25 row
--     groups of a debug build's 1,000 rows (../../BUILDING.md), d 0.00
--     to 9.99, 10.00 to 19.99 and so on, 100.00 the first of one.
-- 15. A text column of a row group holding 'NaN', 'zebra', '!' and
--     '-Infinity': s > 'p' and s < '#' give what a row store copy
--     gives, as text has no NaN or infinity to sort outside min and
--     max.
\set ON_ERROR_STOP off
create temp table columnar_ref (id int primary key);
create temp table columnar_t (
  id int primary key,
  code text unique,
  ref int references columnar_ref (id),
  amount int)
  with (storage = columnar);
insert into columnar_t values (null, 'x', null, 1);
create index columnar_t_amount on columnar_t (amount);
insert into columnar_t
  select g, 'c' || g, null, g % 10 from generate_series(1, 25000) g;
insert into columnar_t values (0, 'zero', 7, 0);
select count(*), sum(amount), min(id), max(id) from columnar_t;
select amount, count(*) from columnar_t group by amount order by amount;
select * from columnar_t where id = 0;
select code from columnar_t where id between 12000 and 12002 order by id;
update columnar_t set amount = 100 where id = 1;
update columnar_t set amount = 200 where id = 0;
select id, amount from columnar_t where id in (0, 1) order by id;
delete from columnar_t where id between 2 and 4 returning id, code;
select id, code from columnar_t where id = 5 for update;
select _id as columnar_victim from columnar_t where id = 6 \gset
delete from columnar_t where _id = :columnar_victim returning id;
begin isolation level repeatable read;
update columnar_t set amount = amount + 1 where id = 7;
commit;
select count(*), sum(amount) from columnar_t;
select id, amount from columnar_t where id between 1 and 7 order by id;
create temp table columnar_rs as select * from columnar_t;
select 'columnar' as t, count(*), sum(amount), min(code), max(code)
  from columnar_t where id >= 15000
union all select 'row', count(*), sum(amount), min(code), max(code)
  from columnar_rs where id >= 15000;
select 'columnar' as t, count(*), sum(amount), min(code), max(code)
  from columnar_t where 15000 > id and amount <= 3
union all select 'row', count(*), sum(amount), min(code), max(code)
  from columnar_rs where 15000 > id and amount <= 3;
select 'columnar' as t, count(*), sum(amount), min(code), max(code)
  from columnar_t where id in (3, 12000, 24000, 0)
union all select 'row', count(*), sum(amount), min(code), max(code)
  from columnar_rs where id in (3, 12000, 24000, 0);
select 'columnar' as t, count(*), sum(amount), min(code), max(code)
  from columnar_t where code = 'c12345' or code = 'zero'
union all select 'row', count(*), sum(amount), min(code), max(code)
  from columnar_rs where code = 'c12345' or code = 'zero';
select 'columnar' as t, count(*), sum(amount), min(code), max(code)
  from columnar_t where code = 'c12345'
union all select 'row', count(*), sum(amount), min(code), max(code)
  from columnar_rs where code = 'c12345';
select 'columnar' as t, count(*), sum(amount), min(code), max(code)
  from columnar_t where code > 'c24990'
union all select 'row', count(*), sum(amount), min(code), max(code)
  from columnar_rs where code > 'c24990';
select 'columnar' as t, count(*), sum(amount), min(code), max(code)
  from columnar_t where code < 'c10'
union all select 'row', count(*), sum(amount), min(code), max(code)
  from columnar_rs where code < 'c10';
select 'columnar' as t, count(*), sum(amount), min(code), max(code)
  from columnar_t where code in ('c5', 'zero')
union all select 'row', count(*), sum(amount), min(code), max(code)
  from columnar_rs where code in ('c5', 'zero');
select 'columnar' as t, count(*), sum(amount), min(code), max(code)
  from columnar_t where ref is null and id between 9990 and 10010
union all select 'row', count(*), sum(amount), min(code), max(code)
  from columnar_rs where ref is null and id between 9990 and 10010;
select 'columnar' as t, count(*) from columnar_t where ref is not null
union all select 'row', count(*) from columnar_rs where ref is not null;
explain (verbose, costs off)
  select sum(amount), min(code) from columnar_t where id > 100;
select code from columnar_t where id = 12345;
update columnar_t set amount = amount + 0 where id = 12345
  returning id, code, amount;
select * from columnar_t where id = 12345;
drop table columnar_rs;
alter table columnar_t add column z int default 42;
select count(*), sum(z) from columnar_t;
alter table columnar_t drop column code;
alter table columnar_t alter column amount type bigint;
select count(*), sum(amount), sum(z) from columnar_t;
select * from columnar_t where id = 7;
truncate columnar_t;
select count(*) from columnar_t;
create temp table columnar_ctas with (storage = columnar) as
  select g as id, g % 3 as k from generate_series(1, 12000) g;
copy columnar_ctas from stdin;
12001	5
12002	5
\.
select count(*), sum(k) from columnar_ctas;
select * from columnar_ctas where k = 5 order by id;
drop table columnar_ctas;
begin isolation level serializable;
select count(*) from columnar_t;
\echo :SQLSTATE
rollback;
create temp table columnar_row (a int) with (storage = 'row');
insert into columnar_row values (1);
select * from columnar_row;
create temp table columnar_bad (a int) with (storage = banana);
create temp table columnar_child (r int references columnar_t (id));
create temp table columnar_n (d numeric(10,2)) with (storage = columnar);
insert into columnar_n select g / 100.0 from generate_series(0, 24999) g;
create temp table columnar_nr as select * from columnar_n;
select 'columnar' as t, count(*), min(d), max(d) from columnar_n
  where d < 100.004
union all select 'row', count(*), min(d), max(d) from columnar_nr
  where d < 100.004;
select 'columnar' as t, count(*), min(d), max(d) from columnar_n
  where d > 99.985
union all select 'row', count(*), min(d), max(d) from columnar_nr
  where d > 99.985;
select 'columnar' as t, count(*) from columnar_n where d = 100.000
union all select 'row', count(*) from columnar_nr where d = 100.000;
select 'columnar' as t, count(*) from columnar_n where d < 1e20
union all select 'row', count(*) from columnar_nr where d < 1e20;
drop table columnar_nr;
drop table columnar_n;
select count(*) from columnar_t tablesample bernoulli (100);
\echo :SQLSTATE
create temp table columnar_dup (id int, v int) with (storage = columnar);
insert into columnar_dup select g, g from generate_series(1, 20000) g;
explain (costs off) delete from columnar_dup using (values (1), (2)) d (x)
  where columnar_dup.id = 100;
begin isolation level repeatable read;
delete from columnar_dup using (values (1), (2)) d (x)
  where columnar_dup.id = 100;
select count(*) from columnar_dup where id = 100;
rollback;
drop table columnar_dup;
create temp table columnar_len (s text) with (storage = columnar);
insert into columnar_len values (repeat('x', 2048));
insert into columnar_len values (repeat('x', 2049));
\echo :SQLSTATE
select octet_length(s) from columnar_len;
drop table columnar_len;
create temp table columnar_s (s text) with (storage = columnar);
insert into columnar_s
  select case g when 1 then 'NaN' when 2 then 'zebra' when 3 then '!'
    when 4 then '-Infinity' else 'm' end
  from generate_series(1, 10000) g;
create temp table columnar_sr as select * from columnar_s;
select 'columnar' as t, count(*) from columnar_s where s > 'p'
union all select 'row', count(*) from columnar_sr where s > 'p';
select 'columnar' as t, count(*) from columnar_s where s < '#'
union all select 'row', count(*) from columnar_sr where s < '#';
drop table columnar_sr;
drop table columnar_s;
drop table columnar_row;
drop table columnar_t;
drop table columnar_ref;
