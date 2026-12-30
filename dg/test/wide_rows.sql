-- Verify that a wide row with nulls reads right by any set of its
-- columns: a null keeps its entry in sm's tuple, so each column is at the
-- same offset in every row (../sm/sm2/TUPLE.md).  Temporary tables, as
-- the 8 sessions run.sh starts share one database.
-- 1. Fill a table of 60 columns, in turn int4, int8, text, bool, numeric
--    and float8, where column i of row r is null if (i + r) % 7 = 0.
-- 2. Count, for each column alone, the rows where it is not what it was
--    given: none.
-- 3. Read a whole row, and one column by a filter on another.
-- 4. Set a column to null and back, with RETURNING; lock a row FOR UPDATE.
-- 5. Undo an update to null by a rollback to a savepoint.
-- 6. Add a column and drop two, then count again, for the old rows and
--    for new ones.
-- 7. Read a column out of an index alone, null or not.
-- 8. Make a table of 1,010 names and a text.  With each name null, a text
--    of 1000 bytes does not fit in the row, and goes out of line (../ISSUE.md,
--    issue 1.47): by an INSERT, an UPDATE and a COPY.
create temp table given as
  select r, i, case when (i + r) % 7 = 0 then null
    else case (i - 1) % 6 when 0 then (r * i)::text
      when 1 then (r * i * 10000000000)::text
      when 2 then repeat('x', r % 5) || i
      when 3 then ((r + i) % 2 = 0)::text
      when 4 then (r * i)::text || '.25'
      else (r * i)::text || '.5' end end as v
  from generate_series(1, 50) r, generate_series(1, 60) i;
-- The statements that name 60 columns are made by psql: \gexec runs what
-- a query gives, and :wrong is the count of step 2, of the columns there.
select 'create temp table wide (r int primary key, ' ||
    string_agg(format('c%s %s', i, (array['int4', 'int8', 'text', 'bool',
      'numeric(12,2)', 'float8'])[(i - 1) % 6 + 1]), ', ' order by i) || ')'
  from generate_series(1, 60) i \gexec
select 'insert into wide select r, ' ||
    string_agg(format('max(v) filter (where i = %s)::%s', i,
      (array['int4', 'int8', 'text', 'bool', 'numeric(12,2)', 'float8'])
      [(i - 1) % 6 + 1]), ', ' order by i) || ' from given group by r'
  from generate_series(1, 60) i \gexec
select 'select count(*) as cols, sum(n) as wrong from (' ||
    string_agg(format('select count(*) as n from wide w join given g
      on g.r = w.r and g.i = %s where w.%s::text is distinct from g.v',
      substr(attname, 2), attname), ' union all ' order by attnum) || ') x'
    as wrong from pg_attribute where attrelid = 'wide'::regclass
    and attname ~ '^c[0-9]+$' and not attisdropped \gset
:wrong;
select * from wide where r = 3;
select r, c60 from wide where c1 = 21;
select r, c2 from wide where c59 is null order by r limit 3;
select count(c1), count(c30), count(c60), sum(c55) from wide;
update wide set c31 = null where r = 3 returning r, c30, c31, c32, c33;
update wide set c31 = 93 where r = 3 returning r, c30, c31, c32, c33;
select c58, c59, c60 from wide where r = 3 for update;
:wrong;
begin;
savepoint a;
update wide set c1 = null, c33 = null, c60 = null;
select count(c1), count(c2), count(c33), count(c60) from wide;
rollback to a;
:wrong;
commit;
alter table wide add column extra int8 default 7;
alter table wide drop column c2, drop column c33;
select 'select count(*) as cols, sum(n) as wrong from (' ||
    string_agg(format('select count(*) as n from wide w join given g
      on g.r = w.r and g.i = %s where w.%s::text is distinct from g.v',
      substr(attname, 2), attname), ' union all ' order by attnum) || ') x'
    as wrong from pg_attribute where attrelid = 'wide'::regclass
    and attname ~ '^c[0-9]+$' and not attisdropped \gset
:wrong;
insert into given select r + 50, i, v from given;
select format('insert into wide (r, %s) select r + 50, %s from wide',
    string_agg(attname, ', ' order by attnum),
    string_agg(attname, ', ' order by attnum))
  from pg_attribute where attrelid = 'wide'::regclass
    and attname ~ '^c[0-9]+$' and not attisdropped \gexec
:wrong;
select extra, count(*) from wide group by extra;
create index wide_c1 on wide (c1) include (c32, c39, c60);
set enable_seqscan = off;
explain (costs off) select c1, c32, c39, c60 from wide where c1 between 2 and 5;
select c1, c32, c39, c60 from wide where c1 between 2 and 5 order by c1, c60;
select 'create temp table names (' ||
    string_agg(format('n%s name', i), ', ' order by i) || ', t text)'
  from generate_series(1, 1010) i \gexec
insert into names (t) values (repeat('a', 1000)), ('short');
update names set t = repeat('b', 900) where t = 'short';
copy names (t) from stdin;
cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc
\.
select length(t), left(t, 1), t = repeat(left(t, 1), length(t)) as same,
    n1 is null and n1010 is null as nulls from names order by 1;
