-- Verify that an index-only scan of an expression index reads its row right
-- where the entries do not give the columns back (../ISSUE.md, dg issue 133).
-- 1. Make a table with a short and a long text, and a float -0.
-- 2. Index it by a B-tree and an LSM index whose first column is an
--    expression, so the long key is cut.
-- 3. An index with an INCLUDE column reads every row.
-- 4. A qual on an expression past the first column is checked on the row.
-- 5. A float expression of -0 reads its row, and prints no error.
-- The tables are temporary, as run.sh runs 8 sessions on one database.
CREATE TEMP TABLE ex (id int, t text, f float8);
CREATE INDEX ex_t ON ex ((t || ''), t);
CREATE TEMP TABLE el (id int, t text);
CREATE INDEX el_t ON el USING lsm ((t || ''), t);
CREATE TEMP TABLE ei (id int, t text);
CREATE INDEX ei_i ON ei ((id + 1), id) INCLUDE (t);
CREATE TEMP TABLE ef (id int, f float8);
CREATE INDEX ef_f ON ef ((f + 0), f, id);
INSERT INTO ex VALUES (1, repeat('a', 3500), 1), (2, 'ab', 2), (3, 'c', 3);
INSERT INTO el SELECT id, t FROM ex;
INSERT INTO ei SELECT id, t FROM ex WHERE id > 1;
INSERT INTO ef VALUES (1, '-0'), (2, 0), (3, 1);
VACUUM ex;
VACUUM el;
VACUUM ei;
VACUUM ef;
SET enable_seqscan = off;
SET enable_bitmapscan = off;
EXPLAIN (COSTS OFF) SELECT length(t) FROM ex WHERE t || '' < 'b';
SELECT length(t) FROM ex WHERE t || '' < 'b';
SELECT length(t) FROM el WHERE t || '' < 'b';
EXPLAIN (COSTS OFF) SELECT id, t FROM ei WHERE id + 1 > 0;
SELECT id, t FROM ei WHERE id + 1 > 0;
SELECT id, t FROM ei WHERE id + 1 > 0 AND id <> 0 AND id + 1 <> 3;
SELECT f, id FROM ef WHERE f + 0 < 0.5 ORDER BY f + 0, f, id;
SELECT f, id FROM ef WHERE f + 0 < 0.5 AND f < 0.5;
