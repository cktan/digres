-- read-sk.sql -- fetch one row by a unique secondary key.
\set v random(1, :rows)
select id, k1, k2, k3, n, filler from t where k1 = :v;
