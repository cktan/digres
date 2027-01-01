-- Verify that numeric, a decimal of at most 36 digits (DECIMAL.md), gives
-- PostgreSQL's results: its text, its scales, its errors.
-- 1. Read literals, text with spaces, base 16 and underscores; a literal
--    past 36 digits is a float8.
-- 2. Add, subtract, multiply and divide, at PostgreSQL's scales.
-- 3. Take remainders and integer quotients, compare across scales, and
--    round, truncate, take ceilings and floors; to the lowest counts of
--    places, a round or a truncation is 0.
-- 4. Take square roots, exponentials, logarithms and powers.
-- 5. Keep 36 digits, round to a typmod, and cast to and from the integers
--    and floats.
-- 6. Take scales, gcd, lcm and a factorial.
-- 7. Sum, average and take deviations of numerics and integers; int8 sums
--    past int8, of nulls, and over a moving window whose frame empties; a
--    variance that is a tie at its scale rounds away from zero.
-- 8. Make a series and find a bucket.
-- 9. Use numeric in jsonb, jsonpath, extract, to_char, money and pg_lsn.
-- 10. Send values in PostgreSQL's binary format.
-- 11. Add, subtract, multiply, divide, take remainders, gcd and lcm of,
--     sum, average, round, truncate, take ceilings, floors and signs of,
--     and format
--     numerics of at most 17 digits by their own paths, and get what
--     decimal128's give, a product past 17 digits and sums across scales
--     and windows among them.
-- (Errors are server.sh's: a run stops at its first.)
SELECT 1.5, -0.001, 1e3, 1.50, '  12.340  '::numeric, '0x1F'::numeric, '1_000.5'::numeric;
SELECT 1e300, 3.4e38, 1e35;
SELECT 1.5 + 2.25, 1.5 - 2.25, 1.5 * 2.25, 10 / 3.0, 1 / 3::numeric, 2.0 / 3;
SELECT 7.5 % 2, -7.5 % 2, div(7.5, 2), 1.5 = 1.50, 1.5 < 1.51, abs(-2.5), -(2.5);
SELECT round(2.5), round(-2.5), round(1.2345, 2), round(1234.5, -2), trunc(1.999, 2), trunc(-1.999), ceil(1.1), floor(-1.1);
SELECT n, round(x, n), trunc(x, n), round(y, n), trunc(y, n) FROM (VALUES (1.5::numeric, 1.5::numeric(30,10))) v(x, y), (VALUES (-2147483648), (-2147483647), (-2147483640), (-100)) w(n);
SELECT sqrt(2::numeric), sqrt(16::numeric), exp(1::numeric), ln(10::numeric), log(100::numeric), log(2, 8::numeric);
SELECT power(2::numeric, 10), power(2::numeric, 0.5), power(2.0, -2), 2::numeric ^ 3;
SELECT 999999999999999999999999999999999999::numeric(36,0) + 0, '1.000000000000000000000000000000000000000000'::numeric(36,35);
SELECT 1.23::numeric(5,1), 123.45::numeric(5,2), 0.1::float8::numeric, 1.5::numeric::float8, 2.5::numeric::int4, 3.5::numeric::int8;
SELECT scale(1.230), min_scale(1.230), trim_scale(1.230), gcd(12.0, 18), lcm(1.5, 2.25), factorial(20);
SELECT sum(x), avg(x), min(x), max(x) FROM (VALUES (1.5), (2.25), (3)) v(x);
SELECT sum(x::int8), avg(x::int4), stddev(x::int4), variance(x::numeric) FROM generate_series(1, 10) x;
SELECT x FROM generate_series(0.5, 2, 0.5) x;
SELECT width_bucket(5.35, 0.024, 10.06, 5), sign(-3.2);
SELECT '{"a": 1.5, "b": [1, 2.25, -3]}'::jsonb, '{"a": 1}'::jsonb = '{"a": 1.0}'::jsonb;
SELECT jsonb_path_query('{"x": 2.5}'::jsonb, '$.x * 2 + 1'::jsonpath, '{}'::jsonb, false);
SELECT extract(epoch FROM timestamp '2024-01-01 00:00:01.5'), to_char(1234.5::numeric, '9999.99'), to_char(0.000123::numeric(17,6), '9.99EEEE'), to_number('1,234.5', '9,999.9');
SELECT 12.34::numeric::money, '0/10'::pg_lsn + 5::numeric, '0/20'::pg_lsn - '0/10'::pg_lsn;
SELECT numeric_send(1.5), numeric_send(-0.0001), numeric_send(0::numeric), numeric_send(12345678.9);
SELECT a::decimal128 * b, a % b, mod(b, a), sign(a), gcd(a, b), lcm(a::decimal128, b::decimal128), bool_and(gcd(a, b)::text = gcd(a::decimal128, b::decimal128)::text AND (-a)::text = (-(a::decimal128))::text AND abs(a)::text = abs(a::decimal128)::text AND (a % b)::text = (a::decimal128 % b::decimal128)::text AND mod(b, a)::text = mod(b::decimal128, a::decimal128)::text AND sign(a)::text = sign(a::decimal128)::text) OVER () FROM (VALUES (1.5, 2.25), (-99999999999999.999, 0.001), (12345678901234567::numeric(17,0), -3), (0.00000000000000001, 7), (99999999999999999::numeric(17,0), 99999999999999999::numeric(17,0))) v(a, b);
-- decimal64 - * / decimal64 are decimal64: - is exact or an error, as +; * and /
-- round places past 17 digits, and the integer part must fit.
SELECT a - b, a * b, a / b, pg_typeof(a - b)::oid, pg_typeof(a * b)::oid, pg_typeof(a / b)::oid FROM (VALUES (1.5, 2.25), (-99999999999999.998, 0.001), (12345678901234567::numeric(17,0), -3)) v(a, b);
-- decimal64 + decimal64 is a decimal64; with one side cast to decimal128 it is
-- a decimal128, and the two agree where the sum has at most 17 digits.
-- 1. Add pairs of decimal64, and the same with the left side cast.
-- 2. Add two of 17 digits as decimal128: the sum has 18.
SELECT a + b, pg_typeof(a + b)::oid, (a::decimal128 + b)::text = (a + b)::text FROM (VALUES (1.5, 2.25), (-99999999999999.999, 0.001), (12345678901234567::numeric(17,0), -3), (99999999999999998::numeric(17,0), 1)) v(a, b);
SELECT x::decimal128 + x, pg_typeof(x::decimal128 + x)::oid FROM (VALUES (99999999999999999::numeric(17,0))) v(x);
SELECT sum(x), avg(x), sum(x)::text = sum(x::decimal128)::text, avg(x)::text = avg(x::decimal128)::text FROM (VALUES (1.5), (2.25), (-3), (0.001), (99999999999999999::numeric(17,0))) v(x);
SELECT i, sum(x) OVER w, avg(x) OVER w FROM (VALUES (1, 1.5), (2, 2.25), (3, -3), (4, 0.001)) v(i, x) WINDOW w AS (ORDER BY i ROWS BETWEEN 1 PRECEDING AND CURRENT ROW);
SELECT sum(x), avg(x), count(x) FROM (VALUES (9223372036854775807::int8), (9223372036854775807), (NULL), (-1)) v(x);
SELECT sum(x), avg(x) FROM (VALUES (NULL::int8), (NULL)) v(x);
SELECT var_pop(x) FROM (VALUES (1.97265625), (1.875), (3.44921875), (3.43359375), (0.61328125), (0.40234375), (2.00390625), (3.109375)) v(x);
SELECT i, sum(x) OVER w, avg(x) OVER w FROM (VALUES (1, 9223372036854775807::int8), (2, 5), (3, NULL), (4, NULL), (5, -7), (6, -9223372036854775808)) v(i, x) WINDOW w AS (ORDER BY i ROWS BETWEEN 1 PRECEDING AND CURRENT ROW);
SELECT x, round(x, 1), round(x), round(x, -2), trunc(x, 1), trunc(x), trunc(x, -2), ceil(x), floor(x), to_char(x, '999,999.99'), bool_and(ceil(x)::text = ceil(x::decimal128)::text AND ceiling(x)::text = ceiling(x::decimal128)::text AND floor(x)::text = floor(x::decimal128)::text AND round(x, 1)::text = round(x::decimal128, 1)::text AND round(x)::text = round(x::decimal128)::text AND round(x, -2)::text = round(x::decimal128, -2)::text AND trunc(x, 1)::text = trunc(x::decimal128, 1)::text AND trunc(x)::text = trunc(x::decimal128)::text AND trunc(x, -2)::text = trunc(x::decimal128, -2)::text AND to_char(x, '999,999.99') = to_char(x::decimal128, '999,999.99')) OVER () FROM (VALUES (1234.567), (-0.05), (99.95), (-151.25), (-149.5), (149.5), (-7), (9999999999999999.9)) v(x);

-- Verify width_bucket() is right where the bounds, at the operand's
-- scale, are just below 2^128 (issue 1.61).
-- 1. Take a range of 3.3 * 10^20 and an operand of 18 places.
SELECT width_bucket(999999999999999999.000000000000000000, 0, 330000000000000000000, 1000);

-- Verify a power whose exponent has many places gives as many places as
-- fit 36 digits, and is no error (issue 1.62).
-- 1. Raise to a whole number, to zero, and to a negative number.
SELECT 1000000 ^ 2.000000000000000000000000000000 AS a, 7 ^ 0.000000000000000000000000000000000000 AS b,
  0 ^ 0.000000000000000000000000000000000000 AS c, 0.001 ^ -4.000000000000000000000000000000 AS d;

-- Verify a value is rounded once as it becomes a numeric of 17 digits or
-- fewer: not to 17 digits, and then to the typmod (issue 1.64).
-- 1. Cast values just below a half of the last place, of a decimal128, a
--    float4, a float8, a jsonb and an array.
-- 2. Cast one just at the half.
-- 3. Cast with no typmod: 17 digits.
-- 4. Insert, update and alter a column to such a type.
-- 5. Call the cast's function of one argument, which an expression
--    stored by an older digres does: it is still there.
SELECT 2.1255536701376997450::numeric(36,19)::numeric(17,16) AS a, 1.0000049999999999999::numeric(17,5) AS b,
  -0.4999999999999999999::numeric(17,0) AS c, 4.99999e-16::float4::numeric(17,15) AS d,
  4.99999999999e-16::float8::numeric(17,15) AS e, '1.0000049999999999999'::jsonb::numeric(17,5) AS f,
  ARRAY[1.0000049999999999999, 1.000005]::numeric(17,5)[] AS g;
SELECT 1.0000050000000000000::numeric(36,19)::numeric(17,5) AS a, -0.5000000000000000000::numeric(17,0) AS b;
SELECT 2.1255536701376997450::numeric(36,19)::numeric AS a;
CREATE TEMP TABLE round_once (id int, a numeric(17,5), w numeric(36,19));
INSERT INTO round_once VALUES (1, 1.0000049999999999999, 1.0000049999999999999), (2, 0, 2.0000049999999999999);
UPDATE round_once SET a = w WHERE id = 2;
ALTER TABLE round_once ALTER COLUMN w TYPE numeric(17,5);
SELECT * FROM round_once ORDER BY id;
DROP TABLE round_once;
SELECT decimal64(1.0000049999999999999::decimal128) AS a;

-- A quotient of two decimal64 is rounded once (issue 1.126): a / b ends in
-- 843, 159 and 126, where rounding it at numeric's scale first, as the
-- quotient of a decimal128 is, and then to 17 digits gives 844, 160 and 127.
SELECT a / b AS once, a::decimal128 / b AS wide, -a / b AS minus FROM (VALUES (894738::numeric(6,0), 36203::numeric(6,0)), (825245, 47975), (737068, 52462)) v(a, b);

-- decimal64 + decimal64 past 17 digits is an error: the last statement, as
-- psql stops at a file's first error.
SELECT 99999999999999999::numeric(17,0) + 99999999999999999::numeric(17,0);
