-- Verify that TABLESAMPLE SYSTEM cuts a small table whose rows compress well
-- into slots, and not into one slot of every row (ISSUE.md 1.111).
-- It also cuts each tenant of a composite key into slots (ISSUE.md 1.116).
-- 1. Make two tables with a primary key, of an integer and of a text, in a
--    schema of this session's own, and a third with TOAST data that does not
--    compress: its blocks are some 8 times the rows'. VACUUM writes each to
--    files, the rows in no more than 20 KB, in blocks of some 2 KB.
-- 2. Sample half of each with 40 seeds. A slot is 8 KB, so a table has two
--    or more: some sample has a part of the rows. With the fault, each of
--    the first two had none or all. So had the third where the search took a
--    block's size from the store's average.
-- 3. Make two tables of two tenants, 600 rows each, the second column of the
--    key a bigint and a text. Some sample has a part of a tenant, so its
--    count is no multiple of 600.
select 'tablesample_system_' || pg_backend_pid() as sch \gset
create schema :sch;
set search_path = :sch;
create table ts_int (a int primary key, b text);
create table ts_text (a text primary key, b text);
insert into ts_int select i, repeat('x', 100) from generate_series(1, 700) i;
insert into ts_text select (1000000000 + i)::text, repeat('x', 100) from generate_series(1, 700) i;
create table ts_toast (a int primary key, b text, c text);
insert into ts_toast select i, repeat('x', 100), case when i % 30 = 0 then (select string_agg(md5((i * 1000 + j)::text), '') from generate_series(1, 700) j) end from generate_series(1, 600) i;
vacuum ts_int, ts_text, ts_toast;
select count(*) > 0 as part_of_ts_int from generate_series(1, 40) s, lateral (select count(*) as n from ts_int tablesample system (50) repeatable (s)) t where n between 1 and 699;
select count(*) > 0 as part_of_ts_text from generate_series(1, 40) s, lateral (select count(*) as n from ts_text tablesample system (50) repeatable (s)) t where n between 1 and 699;
select count(*) > 0 as part_of_ts_toast from generate_series(1, 40) s, lateral (select count(*) as n from ts_toast tablesample system (50) repeatable (s)) t where n between 1 and 599;
create table ts_tenant (tenant int, id bigint, b text, primary key (tenant, id));
create table ts_tenant_text (tenant int, id text, b text, primary key (tenant, id));
insert into ts_tenant select g, i, repeat('x', 100) from generate_series(1, 2) g, generate_series(1, 600) i;
insert into ts_tenant_text select g, 'order-' || (1000000000 + i), repeat('x', 100) from generate_series(1, 2) g, generate_series(1, 600) i;
vacuum ts_tenant, ts_tenant_text;
select count(*) > 0 as part_of_a_tenant from generate_series(1, 40) s, lateral (select count(*) as n from ts_tenant tablesample system (50) repeatable (s)) t where n % 600 <> 0;
select count(*) > 0 as part_of_a_text_tenant from generate_series(1, 40) s, lateral (select count(*) as n from ts_tenant_text tablesample system (50) repeatable (s)) t where n % 600 <> 0;
set client_min_messages = warning;
drop schema :sch cascade;
