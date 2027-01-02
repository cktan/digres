-- Verify that a grouped aggregate of a column store table can give one
-- expression more than once: fx gives each once, and the plan's projection
-- makes the rows (../ISSUE.md, issue 1.138).
-- 1. Make a column store table of 5,000 rows in 3 groups, and one with a
--    name for each group.
-- 2. Give an aggregate twice, a key twice, and a text key twice: each is
--    the same both times.
-- 3. Do it with no keys, and above a join.
\set ON_ERROR_STOP on
create temp table cso (id int, k int, s text) with (storage = columnar);
insert into cso select g, g % 3, 's' || g % 3 from generate_series(1, 5000) g;
create temp table cso_names (k int, name text) with (storage = columnar);
insert into cso_names select g, 'n' || g from generate_series(0, 2) g;

select k, count(*), count(*) from cso group by 1 order by 1;
select k, sum(id), k, sum(id), min(id) from cso group by 1 order by 1;
select s, s, count(*) from cso group by 1 order by 1;
select count(*), sum(id), count(*) from cso;
select n.k, count(*), n.k, count(*) from cso c join cso_names n on c.k = n.k
  group by n.k order by 1;
