-- read-pk.sql -- fetch one row by primary key.
\set id random(1, :rows)
select id, k1, k2, k3, n, filler from t where id = :id;
