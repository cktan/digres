-- read-ionly.sql -- count 100 keys from the index alone.
\set lo random(1, :rows - 99)
\set hi :lo + 99
select count(*) from t where k1 between :lo and :hi;
