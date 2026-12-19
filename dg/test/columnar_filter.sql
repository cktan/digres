-- Verify a scan of a column store table with quals returns what the
-- same scan of a row store copy returns, for each type a scan can
-- test on its own (a number, a float with NaN and infinity, a
-- decimal, a date, a bool, a text), so a row the scan drops is a row
-- the qual rejects.
-- 1. Make a column store table of 3,500 rows: row groups, then delta
--    rows, nulls in each column, and values at the edges of a type.
-- 2. Delete and update some rows of a row group.
-- 3. Copy it into a row store table.
-- 4. For each qual, count the rows the column store table gives, and
--    the rows it gives that the row store table does not (extra) and
--    the reverse (missing). The last two must be 0.
\set ON_ERROR_STOP on
create temp table cf_t (
  id int, i2 int2, i8 int8, f8 float8, d numeric(10,2), dt date,
  b bool, s text) with (storage = columnar);
insert into cf_t
  select g,
    case when g % 11 = 0 then null else (g % 100)::int2 end,
    case when g % 13 = 0 then null
         when g = 1234 then 1234567890123
         else (g::int8 * 1000003) % 5000000000 end,
    case when g % 17 = 0 then null
         when g % 19 = 0 then 'NaN'::float8
         when g % 23 = 0 then 'Infinity'::float8
         when g % 29 = 0 then '-Infinity'::float8
         else ((g % 50) / 2.0)::float8 end,
    case when g % 7 = 0 then null
         when g = 5 then 12.34
         else (((g * 37) % 1000000) - 2000)::numeric / 100 end,
    case when g % 31 = 0 then null
         when g % 37 = 0 then 'infinity'::date
         when g % 41 = 0 then '-infinity'::date
         else (date '2024-01-01' + (g % 365)) end,
    case when g % 5 = 0 then null else g % 3 = 0 end,
    case when g % 9 = 0 then null
         when g % 101 = 0 then ''
         when g = 17 then 'a long text, kept apart: ' || repeat('x', 2100)
         else 's' || (g % 100) end
  from generate_series(1, 3500) g;
delete from cf_t where id % 10 = 3 and id < 2000;
update cf_t set i2 = 7 where id % 10 = 4 and id < 2000;
create temp table cf_r as select * from cf_t;

select 'i2 = 7' as qual, (select count(*) from cf_t where i2 = 7) as rows,
  (select count(*) from (select id from cf_t where i2 = 7 except select id from cf_r where i2 = 7) x) as extra,
  (select count(*) from (select id from cf_r where i2 = 7 except select id from cf_t where i2 = 7) x) as missing;
select 'i2 >= 90' as qual, (select count(*) from cf_t where i2 >= 90) as rows,
  (select count(*) from (select id from cf_t where i2 >= 90 except select id from cf_r where i2 >= 90) x) as extra,
  (select count(*) from (select id from cf_r where i2 >= 90 except select id from cf_t where i2 >= 90) x) as missing;
select 'i2 < 3' as qual, (select count(*) from cf_t where i2 < 3) as rows,
  (select count(*) from (select id from cf_t where i2 < 3 except select id from cf_r where i2 < 3) x) as extra,
  (select count(*) from (select id from cf_r where i2 < 3 except select id from cf_t where i2 < 3) x) as missing;
select 'i2 is null' as qual, (select count(*) from cf_t where i2 is null) as rows,
  (select count(*) from (select id from cf_t where i2 is null except select id from cf_r where i2 is null) x) as extra,
  (select count(*) from (select id from cf_r where i2 is null except select id from cf_t where i2 is null) x) as missing;
select 'i2 is not null' as qual, (select count(*) from cf_t where i2 is not null) as rows,
  (select count(*) from (select id from cf_t where i2 is not null except select id from cf_r where i2 is not null) x) as extra,
  (select count(*) from (select id from cf_r where i2 is not null except select id from cf_t where i2 is not null) x) as missing;
select 'i8 = 1234567890123' as qual, (select count(*) from cf_t where i8 = 1234567890123) as rows,
  (select count(*) from (select id from cf_t where i8 = 1234567890123 except select id from cf_r where i8 = 1234567890123) x) as extra,
  (select count(*) from (select id from cf_r where i8 = 1234567890123 except select id from cf_t where i8 = 1234567890123) x) as missing;
select 'i8 > 4000000000' as qual, (select count(*) from cf_t where i8 > 4000000000) as rows,
  (select count(*) from (select id from cf_t where i8 > 4000000000 except select id from cf_r where i8 > 4000000000) x) as extra,
  (select count(*) from (select id from cf_r where i8 > 4000000000 except select id from cf_t where i8 > 4000000000) x) as missing;
select 'i8 <= 100' as qual, (select count(*) from cf_t where i8 <= 100) as rows,
  (select count(*) from (select id from cf_t where i8 <= 100 except select id from cf_r where i8 <= 100) x) as extra,
  (select count(*) from (select id from cf_r where i8 <= 100 except select id from cf_t where i8 <= 100) x) as missing;
select 'i8 in (5, 77, 3000000000)' as qual, (select count(*) from cf_t where i8 in (5, 77, 3000000000)) as rows,
  (select count(*) from (select id from cf_t where i8 in (5, 77, 3000000000) except select id from cf_r where i8 in (5, 77, 3000000000)) x) as extra,
  (select count(*) from (select id from cf_r where i8 in (5, 77, 3000000000) except select id from cf_t where i8 in (5, 77, 3000000000)) x) as missing;
select 'f8 = ''NaN''' as qual, (select count(*) from cf_t where f8 = 'NaN') as rows,
  (select count(*) from (select id from cf_t where f8 = 'NaN' except select id from cf_r where f8 = 'NaN') x) as extra,
  (select count(*) from (select id from cf_r where f8 = 'NaN' except select id from cf_t where f8 = 'NaN') x) as missing;
select 'f8 > ''NaN''' as qual, (select count(*) from cf_t where f8 > 'NaN') as rows,
  (select count(*) from (select id from cf_t where f8 > 'NaN' except select id from cf_r where f8 > 'NaN') x) as extra,
  (select count(*) from (select id from cf_r where f8 > 'NaN' except select id from cf_t where f8 > 'NaN') x) as missing;
select 'f8 >= 1.5' as qual, (select count(*) from cf_t where f8 >= 1.5) as rows,
  (select count(*) from (select id from cf_t where f8 >= 1.5 except select id from cf_r where f8 >= 1.5) x) as extra,
  (select count(*) from (select id from cf_r where f8 >= 1.5 except select id from cf_t where f8 >= 1.5) x) as missing;
select 'f8 > 1.5' as qual, (select count(*) from cf_t where f8 > 1.5) as rows,
  (select count(*) from (select id from cf_t where f8 > 1.5 except select id from cf_r where f8 > 1.5) x) as extra,
  (select count(*) from (select id from cf_r where f8 > 1.5 except select id from cf_t where f8 > 1.5) x) as missing;
select 'f8 < 1.5' as qual, (select count(*) from cf_t where f8 < 1.5) as rows,
  (select count(*) from (select id from cf_t where f8 < 1.5 except select id from cf_r where f8 < 1.5) x) as extra,
  (select count(*) from (select id from cf_r where f8 < 1.5 except select id from cf_t where f8 < 1.5) x) as missing;
select 'f8 <= 1.5' as qual, (select count(*) from cf_t where f8 <= 1.5) as rows,
  (select count(*) from (select id from cf_t where f8 <= 1.5 except select id from cf_r where f8 <= 1.5) x) as extra,
  (select count(*) from (select id from cf_r where f8 <= 1.5 except select id from cf_t where f8 <= 1.5) x) as missing;
select 'f8 = ''Infinity''' as qual, (select count(*) from cf_t where f8 = 'Infinity') as rows,
  (select count(*) from (select id from cf_t where f8 = 'Infinity' except select id from cf_r where f8 = 'Infinity') x) as extra,
  (select count(*) from (select id from cf_r where f8 = 'Infinity' except select id from cf_t where f8 = 'Infinity') x) as missing;
select 'f8 < ''-Infinity''' as qual, (select count(*) from cf_t where f8 < '-Infinity') as rows,
  (select count(*) from (select id from cf_t where f8 < '-Infinity' except select id from cf_r where f8 < '-Infinity') x) as extra,
  (select count(*) from (select id from cf_r where f8 < '-Infinity' except select id from cf_t where f8 < '-Infinity') x) as missing;
select 'f8 <> 2.5' as qual, (select count(*) from cf_t where f8 <> 2.5) as rows,
  (select count(*) from (select id from cf_t where f8 <> 2.5 except select id from cf_r where f8 <> 2.5) x) as extra,
  (select count(*) from (select id from cf_r where f8 <> 2.5 except select id from cf_t where f8 <> 2.5) x) as missing;
select 'f8 in (''NaN'', 3.5, ''-Infinity'')' as qual, (select count(*) from cf_t where f8 in ('NaN', 3.5, '-Infinity')) as rows,
  (select count(*) from (select id from cf_t where f8 in ('NaN', 3.5, '-Infinity') except select id from cf_r where f8 in ('NaN', 3.5, '-Infinity')) x) as extra,
  (select count(*) from (select id from cf_r where f8 in ('NaN', 3.5, '-Infinity') except select id from cf_t where f8 in ('NaN', 3.5, '-Infinity')) x) as missing;
select 'd = 12.34' as qual, (select count(*) from cf_t where d = 12.34) as rows,
  (select count(*) from (select id from cf_t where d = 12.34 except select id from cf_r where d = 12.34) x) as extra,
  (select count(*) from (select id from cf_r where d = 12.34 except select id from cf_t where d = 12.34) x) as missing;
select 'd = 12.345' as qual, (select count(*) from cf_t where d = 12.345) as rows,
  (select count(*) from (select id from cf_t where d = 12.345 except select id from cf_r where d = 12.345) x) as extra,
  (select count(*) from (select id from cf_r where d = 12.345 except select id from cf_t where d = 12.345) x) as missing;
select 'd > 12.345' as qual, (select count(*) from cf_t where d > 12.345) as rows,
  (select count(*) from (select id from cf_t where d > 12.345 except select id from cf_r where d > 12.345) x) as extra,
  (select count(*) from (select id from cf_r where d > 12.345 except select id from cf_t where d > 12.345) x) as missing;
select 'd >= 12.345' as qual, (select count(*) from cf_t where d >= 12.345) as rows,
  (select count(*) from (select id from cf_t where d >= 12.345 except select id from cf_r where d >= 12.345) x) as extra,
  (select count(*) from (select id from cf_r where d >= 12.345 except select id from cf_t where d >= 12.345) x) as missing;
select 'd < 12.345' as qual, (select count(*) from cf_t where d < 12.345) as rows,
  (select count(*) from (select id from cf_t where d < 12.345 except select id from cf_r where d < 12.345) x) as extra,
  (select count(*) from (select id from cf_r where d < 12.345 except select id from cf_t where d < 12.345) x) as missing;
select 'd <= 99999999.99' as qual, (select count(*) from cf_t where d <= 99999999.99) as rows,
  (select count(*) from (select id from cf_t where d <= 99999999.99 except select id from cf_r where d <= 99999999.99) x) as extra,
  (select count(*) from (select id from cf_r where d <= 99999999.99 except select id from cf_t where d <= 99999999.99) x) as missing;
select 'd > 999999999.99' as qual, (select count(*) from cf_t where d > 999999999.99) as rows,
  (select count(*) from (select id from cf_t where d > 999999999.99 except select id from cf_r where d > 999999999.99) x) as extra,
  (select count(*) from (select id from cf_r where d > 999999999.99 except select id from cf_t where d > 999999999.99) x) as missing;
select 'd < -5' as qual, (select count(*) from cf_t where d < -5) as rows,
  (select count(*) from (select id from cf_t where d < -5 except select id from cf_r where d < -5) x) as extra,
  (select count(*) from (select id from cf_r where d < -5 except select id from cf_t where d < -5) x) as missing;
select 'd in (1.00, 2.5, 3.25)' as qual, (select count(*) from cf_t where d in (1.00, 2.5, 3.25)) as rows,
  (select count(*) from (select id from cf_t where d in (1.00, 2.5, 3.25) except select id from cf_r where d in (1.00, 2.5, 3.25)) x) as extra,
  (select count(*) from (select id from cf_r where d in (1.00, 2.5, 3.25) except select id from cf_t where d in (1.00, 2.5, 3.25)) x) as missing;
select 'dt = date ''2024-03-05''' as qual, (select count(*) from cf_t where dt = date '2024-03-05') as rows,
  (select count(*) from (select id from cf_t where dt = date '2024-03-05' except select id from cf_r where dt = date '2024-03-05') x) as extra,
  (select count(*) from (select id from cf_r where dt = date '2024-03-05' except select id from cf_t where dt = date '2024-03-05') x) as missing;
select 'dt >= date ''2024-06-01''' as qual, (select count(*) from cf_t where dt >= date '2024-06-01') as rows,
  (select count(*) from (select id from cf_t where dt >= date '2024-06-01' except select id from cf_r where dt >= date '2024-06-01') x) as extra,
  (select count(*) from (select id from cf_r where dt >= date '2024-06-01' except select id from cf_t where dt >= date '2024-06-01') x) as missing;
select 'dt < date ''2024-01-10''' as qual, (select count(*) from cf_t where dt < date '2024-01-10') as rows,
  (select count(*) from (select id from cf_t where dt < date '2024-01-10' except select id from cf_r where dt < date '2024-01-10') x) as extra,
  (select count(*) from (select id from cf_r where dt < date '2024-01-10' except select id from cf_t where dt < date '2024-01-10') x) as missing;
select 'dt = ''infinity''' as qual, (select count(*) from cf_t where dt = 'infinity') as rows,
  (select count(*) from (select id from cf_t where dt = 'infinity' except select id from cf_r where dt = 'infinity') x) as extra,
  (select count(*) from (select id from cf_r where dt = 'infinity' except select id from cf_t where dt = 'infinity') x) as missing;
select 'dt > ''-infinity''' as qual, (select count(*) from cf_t where dt > '-infinity') as rows,
  (select count(*) from (select id from cf_t where dt > '-infinity' except select id from cf_r where dt > '-infinity') x) as extra,
  (select count(*) from (select id from cf_r where dt > '-infinity' except select id from cf_t where dt > '-infinity') x) as missing;
select 'b' as qual, (select count(*) from cf_t where b) as rows,
  (select count(*) from (select id from cf_t where b except select id from cf_r where b) x) as extra,
  (select count(*) from (select id from cf_r where b except select id from cf_t where b) x) as missing;
select 'not b' as qual, (select count(*) from cf_t where not b) as rows,
  (select count(*) from (select id from cf_t where not b except select id from cf_r where not b) x) as extra,
  (select count(*) from (select id from cf_r where not b except select id from cf_t where not b) x) as missing;
select 'b = true' as qual, (select count(*) from cf_t where b = true) as rows,
  (select count(*) from (select id from cf_t where b = true except select id from cf_r where b = true) x) as extra,
  (select count(*) from (select id from cf_r where b = true except select id from cf_t where b = true) x) as missing;
select 'b is null' as qual, (select count(*) from cf_t where b is null) as rows,
  (select count(*) from (select id from cf_t where b is null except select id from cf_r where b is null) x) as extra,
  (select count(*) from (select id from cf_r where b is null except select id from cf_t where b is null) x) as missing;
select 's = ''s7''' as qual, (select count(*) from cf_t where s = 's7') as rows,
  (select count(*) from (select id from cf_t where s = 's7' except select id from cf_r where s = 's7') x) as extra,
  (select count(*) from (select id from cf_r where s = 's7' except select id from cf_t where s = 's7') x) as missing;
select 's > ''s90''' as qual, (select count(*) from cf_t where s > 's90') as rows,
  (select count(*) from (select id from cf_t where s > 's90' except select id from cf_r where s > 's90') x) as extra,
  (select count(*) from (select id from cf_r where s > 's90' except select id from cf_t where s > 's90') x) as missing;
select 's < ''s1''' as qual, (select count(*) from cf_t where s < 's1') as rows,
  (select count(*) from (select id from cf_t where s < 's1' except select id from cf_r where s < 's1') x) as extra,
  (select count(*) from (select id from cf_r where s < 's1' except select id from cf_t where s < 's1') x) as missing;
select 's in (''s3'', ''s42'', ''none'')' as qual, (select count(*) from cf_t where s in ('s3', 's42', 'none')) as rows,
  (select count(*) from (select id from cf_t where s in ('s3', 's42', 'none') except select id from cf_r where s in ('s3', 's42', 'none')) x) as extra,
  (select count(*) from (select id from cf_r where s in ('s3', 's42', 'none') except select id from cf_t where s in ('s3', 's42', 'none')) x) as missing;
select 's = ''''' as qual, (select count(*) from cf_t where s = '') as rows,
  (select count(*) from (select id from cf_t where s = '' except select id from cf_r where s = '') x) as extra,
  (select count(*) from (select id from cf_r where s = '' except select id from cf_t where s = '') x) as missing;
select 's is null' as qual, (select count(*) from cf_t where s is null) as rows,
  (select count(*) from (select id from cf_t where s is null except select id from cf_r where s is null) x) as extra,
  (select count(*) from (select id from cf_r where s is null except select id from cf_t where s is null) x) as missing;
select 's = ''a long text, kept apart: '' || repeat(''x'', 2100)' as qual, (select count(*) from cf_t where s = 'a long text, kept apart: ' || repeat('x', 2100)) as rows,
  (select count(*) from (select id from cf_t where s = 'a long text, kept apart: ' || repeat('x', 2100) except select id from cf_r where s = 'a long text, kept apart: ' || repeat('x', 2100)) x) as extra,
  (select count(*) from (select id from cf_r where s = 'a long text, kept apart: ' || repeat('x', 2100) except select id from cf_t where s = 'a long text, kept apart: ' || repeat('x', 2100)) x) as missing;
select 'id between 1000 and 1100' as qual, (select count(*) from cf_t where id between 1000 and 1100) as rows,
  (select count(*) from (select id from cf_t where id between 1000 and 1100 except select id from cf_r where id between 1000 and 1100) x) as extra,
  (select count(*) from (select id from cf_r where id between 1000 and 1100 except select id from cf_t where id between 1000 and 1100) x) as missing;
select 'id > 3200 and i2 = 5' as qual, (select count(*) from cf_t where id > 3200 and i2 = 5) as rows,
  (select count(*) from (select id from cf_t where id > 3200 and i2 = 5 except select id from cf_r where id > 3200 and i2 = 5) x) as extra,
  (select count(*) from (select id from cf_r where id > 3200 and i2 = 5 except select id from cf_t where id > 3200 and i2 = 5) x) as missing;
select 'i2 = 7 and s = ''s7'' and d > 10' as qual, (select count(*) from cf_t where i2 = 7 and s = 's7' and d > 10) as rows,
  (select count(*) from (select id from cf_t where i2 = 7 and s = 's7' and d > 10 except select id from cf_r where i2 = 7 and s = 's7' and d > 10) x) as extra,
  (select count(*) from (select id from cf_r where i2 = 7 and s = 's7' and d > 10 except select id from cf_t where i2 = 7 and s = 's7' and d > 10) x) as missing;
select 'id in (-1, 0, 1, 2999, 3000, 3499)' as qual, (select count(*) from cf_t where id in (-1, 0, 1, 2999, 3000, 3499)) as rows,
  (select count(*) from (select id from cf_t where id in (-1, 0, 1, 2999, 3000, 3499) except select id from cf_r where id in (-1, 0, 1, 2999, 3000, 3499)) x) as extra,
  (select count(*) from (select id from cf_r where id in (-1, 0, 1, 2999, 3000, 3499) except select id from cf_t where id in (-1, 0, 1, 2999, 3000, 3499)) x) as missing;

-- Verify a strict bound outside a decimal column's range keeps the
-- rows at the column's ends, as a row store scan does.
-- 1. Make a row store and a column store table of numeric(6,2), each
--    with the two ends of the range and zero: the rows are delta rows.
-- 2. Count the rows each table gives for a strict bound past each end.
--    Each count must be 3.
create temp table cd_r (d numeric(6,2));
create temp table cd_t (d numeric(6,2)) with (storage = columnar);
insert into cd_r values (-9999.99), (0), (9999.99);
insert into cd_t values (-9999.99), (0), (9999.99);
select 'd > -10000' as qual, (select count(*) from cd_r where d > '-10000.00'::numeric(7,2)) as row_rows,
  (select count(*) from cd_t where d > '-10000.00'::numeric(7,2)) as col_rows;
select 'd < 10000' as qual, (select count(*) from cd_r where d < '10000.00'::numeric(7,2)) as row_rows,
  (select count(*) from cd_t where d < '10000.00'::numeric(7,2)) as col_rows;

-- Verify a column store scan accepts a conjunction of 300 quals, as a
-- row store scan does.
-- 1. Make a row store and a column store table of an int column, each
--    with three rows that meet the quals.
-- 2. Build a qual of 300 clauses joined by AND, "x >= 0 AND x >= 1 ...".
-- 3. Count the rows each table gives for it. Each count must be 3.
create temp table cc_r (x int);
create temp table cc_t (x int) with (storage = columnar);
insert into cc_r values (400), (401), (402);
insert into cc_t values (400), (401), (402);
select format('select ''300 quals'' as qual, (select count(*) from cc_r where %1$s) as row_rows, (select count(*) from cc_t where %1$s) as col_rows',
              string_agg(format('x >= %s', i), ' and ' order by i)) as q
  from generate_series(0, 299) i \gset
:q;
