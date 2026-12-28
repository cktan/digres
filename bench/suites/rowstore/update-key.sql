-- update-key.sql -- update an indexed column of one random row.
\set id random(1, :rows)
\set v random(1, :rows)
update t set k1 = :v where id = :id;
