-- read-range.sql -- fetch 100 rows by a secondary key range.
\set lo random(1, :rows - 99)
\set hi :lo + 99
select count(*), sum(n), sum(length(filler)) from t
where k1 between :lo and :hi;
