-- update.sql -- update an unindexed column of one random row.
\set id random(1, :rows)
update t set n = n + 1 where id = :id;
