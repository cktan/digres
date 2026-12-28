-- insert.sql -- insert one row and commit.
\set a random(1, :rows)
\set b random(1, :rows)
\set c random(1, :rows)
insert into t (id, k1, k2, k3, n, filler)
values (nextval('t_id'), :a, :b, :c, 0,
        left(md5(:a || 'a') || md5(:b || 'b') || md5(:c || 'c') ||
             md5(:a || 'd'), 100));
