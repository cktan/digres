-- Verify that an index-only scan gives -0 back for a stored -0, as PostgreSQL
-- does: an index's key is the same for -0 and 0 (../ISSUE.md, 1.56).
-- 1. A float8 and a float4 column, each with a -0, a 0 and a 1, under a
--    B-tree, an LSM index, an expression index, a two-column index and a
--    primary key.
-- 2. Each index-only scan after VACUUM gives both zeros as stored.
-- 3. An UPDATE from 0 to -0, and back, shows in every index.
-- 4. An index built over rows that hold -0 already gives it back.
-- 5. A unique index still refuses 0 beside -0.
-- The tables are temporary, as run.sh runs 8 sessions on one database.
CREATE TEMP TABLE nz (id int PRIMARY KEY, b float8, l float8, m float4);
CREATE INDEX nz_b ON nz (b);
CREATE INDEX nz_l ON nz USING lsm (l);
CREATE INDEX nz_m ON nz (m, id);
CREATE INDEX nz_x ON nz ((b + 0), b);
CREATE TEMP TABLE nzp (f float8 PRIMARY KEY);
CREATE TEMP TABLE nzu (f float8);
CREATE UNIQUE INDEX nzu_f ON nzu USING lsm (f);
INSERT INTO nz VALUES (1, '-0', '-0', '-0'), (2, '0', '0', '0'), (3, 1, 1, 1);
INSERT INTO nzp VALUES ('-0'), (1);
INSERT INTO nzu VALUES ('-0'), (1);
VACUUM nz;
VACUUM nzp;
VACUUM nzu;
SET enable_seqscan = off;
SET enable_bitmapscan = off;
EXPLAIN (COSTS OFF) SELECT b FROM nz WHERE b < 0.5;
SELECT b FROM nz WHERE b < 0.5 ORDER BY b;
SELECT l FROM nz WHERE l < 0.5 ORDER BY l;
SELECT m, id FROM nz WHERE m < 0.5 ORDER BY m, id;
SELECT b FROM nz WHERE b + 0 < 0.5 ORDER BY b + 0, b;
SELECT f FROM nzp WHERE f < 0.5;
SELECT f FROM nzu WHERE f < 0.5;
-- The zeros change places.
UPDATE nz SET b = -b, l = -l, m = -m WHERE id < 3;
UPDATE nzp SET f = 0 WHERE f = 0;
UPDATE nzu SET f = 0 WHERE f = 0;
SELECT id, b FROM nz WHERE b < 0.5 ORDER BY b, id;
SELECT b FROM nz WHERE b < 0.5 ORDER BY b;
SELECT l FROM nz WHERE l < 0.5 ORDER BY l;
SELECT m, id FROM nz WHERE m < 0.5 ORDER BY m, id;
SELECT f FROM nzp WHERE f < 0.5;
SELECT f FROM nzu WHERE f < 0.5;
UPDATE nzp SET f = '-0' WHERE f = 0;
UPDATE nzu SET f = '-0' WHERE f = 0;
VACUUM nz;
VACUUM nzp;
VACUUM nzu;
SELECT b FROM nz WHERE b < 0.5 ORDER BY b;
SELECT l FROM nz WHERE l < 0.5 ORDER BY l;
SELECT m, id FROM nz WHERE m < 0.5 ORDER BY m, id;
SELECT f FROM nzp WHERE f < 0.5;
SELECT f FROM nzu WHERE f < 0.5;
-- Built over the rows as they are.
CREATE TEMP TABLE nzc (b float8, l float4);
INSERT INTO nzc VALUES ('-0', '-0'), (1, 1);
CREATE INDEX nzc_b ON nzc (b);
CREATE INDEX nzc_l ON nzc USING lsm (l);
VACUUM nzc;
SELECT b FROM nzc WHERE b < 0.5;
SELECT l FROM nzc WHERE l < 0.5;
INSERT INTO nzu VALUES ('0');
