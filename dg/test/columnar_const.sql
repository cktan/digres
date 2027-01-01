-- Verify that a constant of another type than its column's bounds the scan
-- of a column store table, and that no answer changes by it (ISSUE.md
-- 2.51).
-- 1. Make a column store table of three row groups of a debug build's 1,000
--    rows, and two rows in its delta store: a column of each integer, float
--    and date type, with the ends of its range, NaN, infinities and nulls
--    among them. Copy it to a row store table.
-- 2. EXPLAIN ANALYZE of a scan shows, as rows removed by the filter, the
--    rows that the scan handed out and that do not match. There are none for
--    a number: the bound drops them. A timestamp's bound skips only row
--    groups, so the removed rows are of one row group, not of two.
-- 3. Each column by each operator, either way round, against constants of
--    each type of its family, at and past the ends of each type: list the
--    quals whose rows differ from the row store copy's. There are none.
-- 4. The same for lists of constants of another type, one of them null.
--    Then count the rows of each qual on an integer or a date column, which
--    fx does, and the row store copy's. awk reads the counts in pairs, and
--    prints the quals whose counts differ: none.
-- 5. A timestamptz against a date or a timestamp is by the time zone. In a
--    zone whose clock goes back, a date or a timestamp column against a
--    timestamptz gives what the row store copy gives.
set timezone = 'America/New_York';
create temp table const_t (
  id int, s smallint, i int, b bigint, r real, f float8,
  d date, ts timestamp, tz timestamptz)
  with (storage = columnar);
-- 1.
insert into const_t
  select g, g, g, g, g / 10.0, g / 10.0,
         date '2000-11-01' + g / 100,
         timestamp '2000-11-01' + g * interval '15 minutes',
         timestamptz '2000-11-01' + g * interval '15 minutes'
    from generate_series(-1000, 999) g;
insert into const_t
  select 1000 + g,
         case g % 4 when 0 then 32767 when 1 then -32768 when 2 then g end,
         case g % 4 when 0 then 2147483647 when 1 then -2147483648
                    when 2 then g end,
         case g % 4 when 0 then 9223372036854775807
                    when 1 then -9223372036854775808 when 2 then g end,
         case g % 7 when 0 then 'NaN' when 1 then 'Infinity'
                    when 2 then '-Infinity' when 3 then 3.4028235e38
                    when 4 then '-0' when 5 then 1e-45 end::real,
         case g % 7 when 0 then 'NaN' when 1 then 'Infinity'
                    when 2 then '-Infinity' when 3 then 1e300
                    when 4 then '-0' when 5 then 1e-300 end::float8,
         case g % 4 when 0 then 'infinity' when 1 then '-infinity'
                    when 2 then '5874897-12-31' end::date,
         case g % 4 when 0 then 'infinity' when 1 then '-infinity'
                    when 2 then '294276-12-31 12:00:00' end::timestamp,
         case g % 4 when 0 then 'infinity' when 1 then '-infinity'
                    when 2 then '294276-12-31 12:00:00' end::timestamptz
    from generate_series(0, 999) g;
insert into const_t values
  (5000, 10, 10, 10, 10, 10, '2000-11-01', '2000-11-01', '2000-11-01');
insert into const_t (id) values (5001);
create temp table const_r as select * from const_t;
-- 2.
explain (analyze, costs off, timing off, summary off, buffers off)
  select * from const_t where b = 10::bigint and id < 1000;
explain (analyze, costs off, timing off, summary off, buffers off)
  select * from const_t where b = 10 and id < 1000;
explain (analyze, costs off, timing off, summary off, buffers off)
  select * from const_t where s = 10;
explain (analyze, costs off, timing off, summary off, buffers off)
  select * from const_t where -990 > s and id < 1000;
explain (analyze, costs off, timing off, summary off, buffers off)
  select * from const_t where s in (10, 20, 100000);
explain (analyze, costs off, timing off, summary off, buffers off)
  select * from const_t where s = 100000;
explain (analyze, costs off, timing off, summary off, buffers off)
  select * from const_t where i = 10::bigint;
explain (analyze, costs off, timing off, summary off, buffers off)
  select * from const_t where r = 10 and id < 1000;
explain (analyze, costs off, timing off, summary off, buffers off)
  select * from const_t where f = 10::real;
explain (analyze, costs off, timing off, summary off, buffers off)
  select * from const_t where ts < date '2000-10-22' and id < 1000;
explain (analyze, costs off, timing off, summary off, buffers off)
  select * from const_t where tz < date '2000-10-22' and id < 1000;
explain (analyze, costs off, timing off, summary off, buffers off)
  select * from const_t where tz < timestamp '2000-10-22' and id < 1000;
explain (analyze, costs off, timing off, summary off, buffers off)
  select * from const_t where d < timestamp '2000-10-22 12:00' and id < 1000;
explain (costs off) select count(*) from const_t where b = 10;
-- 3. and 5.
create temp table const_q (q text);
insert into const_q
  with cols (fam, c) as (values
    ('n', 's'), ('n', 'i'), ('n', 'b'), ('f', 'r'), ('f', 'f'),
    ('t', 'd'), ('t', 'ts'), ('t', 'tz')),
  consts (fam, k) as (
    select 'n', quote_literal(v) || '::' || t
      from (values ('int2', -32768), ('int2', 10), ('int2', 32767)) x (t, v)
    union all
    select 'n', quote_literal(v) || '::' || t
      from unnest(array['int4', 'int8']) t,
           unnest(array[-2147483648, -32769, -32768, 10, 32767, 32768,
                        2147483647]) v
    union all
    select 'n', quote_literal(v) || '::int8'
      from unnest(array[-9223372036854775808, -2147483649, 2147483648,
                        9223372036854775807]) v
    union all
    select 'f', quote_literal(v) || '::' || t
      from unnest(array['float4', 'float8']) t,
           unnest(array['NaN', 'Infinity', '-Infinity', '0', '-0', '10',
                        '0.1', '-0.1', '3.4028235e38']) v
    union all
    select 'f', quote_literal(v) || '::float8'
      from unnest(array['1e300', '-1e300', '1e-300', '-1e-300', '1e-45',
                        '3.4028235e38', '-3.5e38', '10.00000001',
                        '9.99999999']) v
    union all
    select 't', quote_literal(v) || '::' || t
      from unnest(array['date', 'timestamp', 'timestamptz']) t,
           unnest(array['infinity', '-infinity', '2000-10-29', '2000-11-01',
                        '2000-11-02']) v
    union all
    select 't', quote_literal(v) || '::date'
      from unnest(array['5874897-12-31', '294277-01-01', '4713-01-01 BC']) v
    union all
    select 't', quote_literal(v) || '::' || t
      from unnest(array['timestamp', 'timestamptz']) t,
           unnest(array['2000-10-29 01:00', '2000-10-29 01:30',
                        '2000-10-29 02:00', '2000-11-01 12:00',
                        '2000-11-01 23:59:59.999999',
                        '294276-12-31 12:00', '4713-01-01 BC']) v)
  select case when flip then k || ' ' || op || ' ' || c
              else c || ' ' || op || ' ' || k end
    from cols join consts using (fam),
         unnest(array['<', '<=', '=', '>=', '>']) op,
         unnest(array[false, true]) flip;
-- 4.
insert into const_q values
  ('s in (10, 20, null, 32768)'), ('s in (32768, -32769)'),
  ('s in (10::bigint, -32768)'), ('i in (10::bigint, 2147483648)'),
  ('i = any (''{-2147483648,2147483648}''::bigint[])'),
  ('b = any (''{10,null,32767}''::int2[])'),
  ('r = any (''{0.1,10,NaN,1e300}''::float8[])'),
  ('f = any (''{0.5,10,NaN,Infinity}''::float4[])'),
  ('d = any (''{2000-11-01,2000-11-02 12:00,infinity}''::timestamp[])'),
  ('ts = any (''{2000-11-01,2000-10-29,-infinity}''::date[])'),
  ('tz = any (''{2000-11-01,2000-10-29,-infinity}''::date[])'),
  ('tz = any (''{2000-10-29 01:30,294276-12-31 12:00}''::timestamp[])'),
  ('ts = any (''{2000-10-29 01:30,2000-11-01}''::timestamptz[])'),
  ('s = any (''{}''::int[])'), ('s = any (''{null}''::int[])'),
  ('s <> all (''{10,20}''::int[])');
select count(*) as quals from const_q;
create temp table const_bad (q text, rows int, in_row_store int);
\set ECHO none
select format('insert into const_bad select %L, cardinality(a.x), '
              'cardinality(b.x) from '
              '(select coalesce(array_agg(id order by id), ''{}'') as x '
              'from const_t where %s) a, '
              '(select coalesce(array_agg(id order by id), ''{}'') as x '
              'from const_r where %s) b where a.x <> b.x', q, q, q)
  from const_q \gexec
\pset format unaligned
\pset tuples_only on
\o | awk -F '|' 'NR % 2 { n = $1; next } n != $1 { print "fx:", n, $0 } END { print NR / 2, "counts of fx compared" }'
select format('select count(*) from const_t where %s', q),
       format('select count(*), %L from const_r where %s', q, q)
  from const_q where q ~ '(^| )[sibd]( |$)' \gexec
\o
\pset tuples_only off
\pset format aligned
\set ECHO all
select * from const_bad order by q;
drop table const_t, const_r, const_q, const_bad;
reset timezone;
