-- Verify the dates, times, timestamps and intervals at the edges of their
-- ranges and of the calendar: text, arithmetic, units, zones, aggregates,
-- series, and the order and the filters of stored values.
-- ty/test/test_datetime_edge.cc has the first seven steps' rows.
-- 1. The text of dates and times.
-- 2. The text of intervals.
-- 3. The arithmetic of intervals.
-- 4. Timestamps, dates and times that move.
-- 5. date_trunc, date_part and date_bin.
-- 6. timestamptz at the changes of New York's offset.
-- 7. in_range() of time.
-- 8. sum() and avg() of intervals: infinities, and an overflow.
-- 9. A series that ends at the end of the range, and one over a gap.
-- 10. The order, the groups and the filters of stored edges, in a row
--    table, through an index, and in a column store table.
-- 11. A year and a day of the year, up to the end of the ranges.
\set ON_ERROR_STOP off
SET datestyle = 'ISO, MDY';
SET timezone = 'America/New_York';

-- 1. The text of dates and times.
SELECT * FROM (VALUES
  (1, ('4714-11-24 BC'::date)::text),
  (2, ('5874897-12-31'::date)::text),
  (3, ('0001-12-31 BC'::date)::text),
  (4, ('0001-02-29 BC'::date)::text),
  (5, ('0005-02-29 BC'::date)::text),
  (6, ('2000-02-29'::date)::text),
  (7, ('J0'::date)::text),
  (8, ('2024.366'::date)::text),
  (9, ('2023.366'::date)::text),
  (10, ('infinity'::date)::text),
  (11, ('-infinity'::date)::text),
  (12, ('4714-11-24 00:00:00 BC'::timestamp)::text),
  (13, ('4714-11-23 23:59:59.9999999 BC'::timestamp)::text),
  (14, ('294276-12-31 23:59:59.999999'::timestamp)::text),
  (15, ('2024-12-31 24:00:00'::timestamp)::text),
  (16, ('2024-12-31 23:59:60'::timestamp)::text),
  (17, ('2024-02-28 23:59:59.9999995'::timestamp)::text),
  (18, ('2024-01-01 12:00 am'::timestamp)::text),
  (19, ('2024-01-01 12:00 pm'::timestamp)::text),
  (20, ('2024-01-01 0:30 am'::timestamp)::text),
  (21, ('20240229T235959'::timestamp)::text),
  (22, ('epoch'::timestamp)::text),
  (23, ('infinity'::timestamp)::text),
  (24, ('24:00:00'::time)::text),
  (25, ('23:59:59.9999999'::time)::text),
  (26, ('23:59:60'::time)::text),
  (27, ('00:00:60'::time)::text),
  (28, ('12:00 am'::time)::text),
  (29, ('12:59:59.5 am'::time)::text),
  (30, ('allballs'::time)::text),
  (31, ('1:2:3'::time)::text),
  (32, ('0102'::time)::text),
  (33, ('00:00+15:59:59'::timetz)::text),
  (34, ('00:00-15:59:59'::timetz)::text),
  (35, ('24:00:00+00'::timetz)::text),
  (36, ('23:59:60-08'::timetz)::text),
  (37, ('01:02:03.000001+05:30'::timetz)::text)
) v(n, result) ORDER BY n;
SELECT '4714-11-23 BC'::date;
SELECT '5874898-01-01'::date;
SELECT '0000-01-01'::date;
SELECT '0004-02-29 BC'::date;
SELECT '1900-02-29'::date;
SELECT '2023-02-29'::date;
SELECT '2024-02-30'::date;
SELECT '2024-04-31'::date;
SELECT '69-01-01'::date;
SELECT '70-01-01'::date;
SELECT 'J2147483647'::date;
SELECT 'J2147483648'::date;
SELECT 'J2147483494'::date;
SELECT '2024.000'::date;
SELECT '2024.367'::date;
SELECT ''::date;
SELECT '4714-11-23 23:59:59.999999 BC'::timestamp;
SELECT '294276-12-31 23:59:59.9999999'::timestamp;
SELECT '294277-01-01 00:00:00'::timestamp;
SELECT '2024-12-31 24:00:01'::timestamp;
SELECT '2024-12-31 23:59:60.5'::timestamp;
SELECT '2024-12-31 23:59:61'::timestamp;
SELECT '2024-01-01 13:00 pm'::timestamp;
SELECT '2024-01-01 25:00'::timestamp;
SELECT '24:00:00.000001'::time;
SELECT '23:59:60.5'::time;
SELECT '-00:01'::time;
SELECT '00:00+16'::timetz;
SELECT '00:00-16'::timetz;

-- 2. The text of intervals.
SELECT * FROM (VALUES
  (1, ('2147483647 mons'::interval)::text),
  (2, ('-2147483648 mons'::interval)::text),
  (3, ('178956970 years 7 mons'::interval)::text),
  (4, ('-178956970 years -8 mons'::interval)::text),
  (5, ('2147483647 days'::interval)::text),
  (6, ('-2147483648 days'::interval)::text),
  (7, ('306783378 weeks 1 day'::interval)::text),
  (8, ('9223372036854775807 microseconds'::interval)::text),
  (9, ('-9223372036854775808 microseconds'::interval)::text),
  (10, ('2562047788:00:54.775807'::interval)::text),
  (11, ('2147483647 mons 2147483647 days 9223372036854775807 usecs'::interval)::text),
  (12, ('-2147483648 mons -2147483648 days -9223372036854775808 usecs'::interval)::text),
  (13, ('infinity'::interval)::text),
  (14, ('-infinity'::interval)::text),
  (15, ('1.5 years'::interval)::text),
  (16, ('1.99999 years'::interval)::text),
  (17, ('0.5 mons'::interval)::text),
  (18, ('-0.5 mons'::interval)::text),
  (19, ('1.5 mons'::interval)::text),
  (20, ('0.5 weeks'::interval)::text),
  (21, ('1.5 days'::interval)::text),
  (22, ('0.1 days'::interval)::text),
  (23, ('-1.5 days ago'::interval)::text),
  (24, ('1 day -00:00:01'::interval)::text),
  (25, ('-1 day 00:00:01'::interval)::text),
  (26, ('-1 12:00:00'::interval)::text),
  (27, ('1-2'::interval)::text),
  (28, ('-1-2'::interval)::text),
  (29, ('.5 secs'::interval)::text),
  (30, ('0.0000005 secs'::interval)::text),
  (31, ('0.0000015 secs'::interval)::text),
  (32, ('100:59:60'::interval)::text),
  (33, ('1:2:3.9999995'::interval)::text),
  (34, ('1'::interval)::text),
  (35, ('1 century 1 decade'::interval)::text),
  (36, ('0.1 millennium'::interval)::text),
  (37, ('PT'::interval)::text),
  (38, ('P0D'::interval)::text),
  (39, ('P1Y2M3DT4H5M6.789S'::interval)::text),
  (40, ('P-1Y-2M'::interval)::text),
  (41, ('P1.5Y'::interval)::text),
  (42, ('P0.5M'::interval)::text),
  (43, ('P1W'::interval)::text),
  (44, ('P1W1D'::interval)::text),
  (45, ('PT2562047788H54.775807S'::interval)::text),
  (46, ('P2147483647D'::interval)::text),
  (47, ('P0001-02-03T04:05:06'::interval)::text),
  (48, ('P00010203T040506'::interval)::text),
  (49, ('PT-0.000001S'::interval)::text),
  (50, ('P1Y1Y'::interval)::text)
) v(n, result) ORDER BY n;
SELECT '2147483648 mons'::interval;
SELECT '-2147483649 mons'::interval;
SELECT '178956970 years 8 mons'::interval;
SELECT '178956971 years'::interval;
SELECT '2147483648 days'::interval;
SELECT '306783378 weeks 2 days'::interval;
SELECT '9223372036854775808 microseconds'::interval;
SELECT '-9223372036854775809 microseconds'::interval;
SELECT '2562047788:00:54.775808'::interval;
SELECT '-2562047788:00:54.775808'::interval;
SELECT '-2562047788:00:54.775809'::interval;
SELECT 'infinity ago'::interval;
SELECT '-2147483648 mons ago'::interval;
SELECT '-9223372036854775808 usecs ago'::interval;
SELECT '1-12'::interval;
SELECT '1 2'::interval;
SELECT '1e3 secs'::interval;
SELECT '-.5 secs'::interval;
SELECT '00:60:00'::interval;
SELECT '1 day 1 day'::interval;
SELECT ''::interval;
SELECT '1 dayz'::interval;
SELECT 'P'::interval;
SELECT '-P1D'::interval;
SELECT 'PT2562047789H'::interval;
SELECT 'P2147483648D'::interval;
SELECT 'PT1S2'::interval;

-- 3. The arithmetic of intervals.
SELECT * FROM (VALUES
  (1, ('2147483647 days'::interval + '24:00:00'::interval)::text),
  (2, ('infinity'::interval + 'infinity'::interval)::text),
  (3, ('-infinity'::interval + '1 day'::interval)::text),
  (4, ('2147483647 mons 2147483647 days'::interval + '9223372036854775806 usecs'::interval)::text),
  (5, ('-1 mon'::interval - '-2147483648 mons'::interval)::text),
  (6, ('infinity'::interval - '-infinity'::interval)::text),
  (7, ('1 day'::interval - 'infinity'::interval)::text),
  (8, (- '2147483647 mons'::interval)::text),
  (9, (- 'infinity'::interval)::text),
  (10, (- '1 mon -1 day 00:00:01'::interval)::text),
  (11, ('1 mon'::interval * '0.5'::float8)::text),
  (12, ('1 mon'::interval * '1.5'::float8)::text),
  (13, ('1 mon'::interval * '-0.5'::float8)::text),
  (14, ('1 day'::interval * '0.5'::float8)::text),
  (15, ('1 day'::interval * '-0.1'::float8)::text),
  (16, ('1 year 1 mon 1 day 01:01:01'::interval * '0.25'::float8)::text),
  (17, ('2147483647 mons'::interval * '1'::float8)::text),
  (18, ('-2147483648 mons'::interval * '1'::float8)::text),
  (19, ('9223372036854775807 usecs'::interval * '-1'::float8)::text),
  (20, ('1 usec'::interval * '0.5'::float8)::text),
  (21, ('1 usec'::interval * '1.5'::float8)::text),
  (22, ('3 usecs'::interval * '0.5'::float8)::text),
  (23, ('1 mon'::interval * 'Infinity'::float8)::text),
  (24, ('-1 mon'::interval * 'Infinity'::float8)::text),
  (25, ('infinity'::interval * '-2'::float8)::text),
  (26, ('1 mon'::interval * '0'::float8)::text),
  (27, ('1 mon'::interval / '2'::float8)::text),
  (28, ('1 mon'::interval / '3'::float8)::text),
  (29, ('1 year'::interval / '7'::float8)::text),
  (30, ('1 day'::interval / '7'::float8)::text),
  (31, ('infinity'::interval / '-1'::float8)::text),
  (32, ('1 day'::interval / 'Infinity'::float8)::text),
  (33, (sign(interval_cmp('1 mon'::interval, '30 days'::interval)))::text),
  (34, (sign(interval_cmp('1 mon'::interval, '720:00:00'::interval)))::text),
  (35, (sign(interval_cmp('1 mon'::interval, '29 days 23:59:59.999999'::interval)))::text),
  (36, (sign(interval_cmp('1 year'::interval, '360 days'::interval)))::text),
  (37, (sign(interval_cmp('1 year'::interval, '365 days'::interval)))::text),
  (38, (sign(interval_cmp('infinity'::interval, '2147483647 mons 2147483647 days 9223372036854775806 usecs'::interval)))::text),
  (39, (sign(interval_cmp('-infinity'::interval, '-2147483648 mons -2147483648 days -9223372036854775807 usecs'::interval)))::text),
  (40, (sign(interval_cmp('infinity'::interval, 'infinity'::interval)))::text),
  (41, (sign(interval_cmp('-1 day'::interval, '-24:00:00'::interval)))::text),
  (42, (sign(interval_cmp('2147483647 mons'::interval, '-2147483648 mons'::interval)))::text),
  (43, (justify_hours('24:00:00'::interval))::text),
  (44, (justify_hours('-24:00:00'::interval))::text),
  (45, (justify_hours('1 day -00:00:01'::interval))::text),
  (46, (justify_hours('-1 day 00:00:01'::interval))::text),
  (47, (justify_hours('23:59:59.999999'::interval))::text),
  (48, (justify_hours('2147483647 days 23:59:59'::interval))::text),
  (49, (justify_hours('infinity'::interval))::text),
  (50, (justify_days('30 days'::interval))::text),
  (51, (justify_days('29 days'::interval))::text),
  (52, (justify_days('-30 days'::interval))::text),
  (53, (justify_days('1 mon -1 day'::interval))::text),
  (54, (justify_days('-1 mon 1 day'::interval))::text),
  (55, (justify_days('2147483647 days'::interval))::text),
  (56, (justify_interval('1 mon -1 usec'::interval))::text),
  (57, (justify_interval('-1 mon 1 usec'::interval))::text),
  (58, (justify_interval('29 days 24:00:00'::interval))::text),
  (59, (justify_interval('1 mon -30 days 1 usec'::interval))::text),
  (60, (justify_interval('2147483647 days 24:00:00'::interval))::text),
  (61, (justify_interval('infinity'::interval))::text),
  (62, ('0.5 secs'::interval(0))::text),
  (63, ('1.5 secs'::interval(0))::text),
  (64, ('-0.5 secs'::interval(0))::text),
  (65, ('0.9999995 secs'::interval(6))::text),
  (66, ('23:59:59.9999'::interval(3))::text),
  (67, ('-00:00:00.0005'::interval(3))::text),
  (68, ('infinity'::interval(0))::text)
) v(n, result) ORDER BY n;
SELECT '2147483647 mons'::interval + '1 mon'::interval;
SELECT '-2147483648 mons'::interval + '-1 mon'::interval;
SELECT '2147483647 days'::interval + '1 day'::interval;
SELECT '9223372036854775807 usecs'::interval + '1 usec'::interval;
SELECT 'infinity'::interval + '-infinity'::interval;
SELECT '2147483647 mons 2147483647 days'::interval + '9223372036854775807 usecs'::interval;
SELECT '0'::interval - '-2147483648 mons'::interval;
SELECT '-2147483648 days'::interval - '1 day'::interval;
SELECT 'infinity'::interval - 'infinity'::interval;
SELECT '0'::interval - '-9223372036854775808 usecs'::interval;
SELECT - '-2147483648 mons'::interval;
SELECT - '-2147483648 days'::interval;
SELECT - '-9223372036854775808 usecs'::interval;
SELECT '2147483647 mons'::interval * '2'::float8;
SELECT '-2147483648 mons'::interval * '-1'::float8;
SELECT '2147483647 days'::interval * '1.0000000005'::float8;
SELECT '9223372036854775807 usecs'::interval * '1'::float8;
SELECT '1 mon'::interval * 'NaN'::float8;
SELECT '0'::interval * 'Infinity'::float8;
SELECT 'infinity'::interval * '0'::float8;
SELECT '1 mon -30 days'::interval * 'Infinity'::float8;
SELECT '30 days'::interval * '1e300'::float8;
SELECT '1 day'::interval / '0'::float8;
SELECT '1 day'::interval / '-0'::float8;
SELECT 'infinity'::interval / '0'::float8;
SELECT 'infinity'::interval / 'Infinity'::float8;
SELECT '1 day'::interval / 'NaN'::float8;
SELECT '2147483647 mons'::interval / '0.5'::float8;
SELECT '-2147483648 mons'::interval / '-1'::float8;
SELECT justify_hours('2147483647 days 24:00:00'::interval);
SELECT justify_hours('-2147483648 days -24:00:00'::interval);
SELECT justify_days('2147483647 mons 30 days'::interval);
SELECT justify_days('-2147483648 mons -30 days'::interval);
SELECT justify_interval('2147483647 mons 29 days 24:00:00'::interval);
SELECT justify_interval('-2147483648 mons -30 days'::interval);
SELECT '9223372036854775807 usecs'::interval(5);

-- 4. Timestamps, dates and times that move.
SELECT * FROM (VALUES
  (1, ('294276-12-31 23:59:59.999999'::timestamp + '0'::interval)::text),
  (2, ('4714-11-25 00:00:00 BC'::timestamp + '-1 day'::interval)::text),
  (3, ('294276-11-30 12:00:00'::timestamp + '1 mon'::interval)::text),
  (4, ('4714-12-24 00:00:00 BC'::timestamp + '-1 mon'::interval)::text),
  (5, ('2024-01-31'::timestamp + '1 mon'::interval)::text),
  (6, ('2023-01-31'::timestamp + '1 mon'::interval)::text),
  (7, ('2024-02-29'::timestamp + '1 year'::interval)::text),
  (8, ('2024-02-29'::timestamp + '4 years'::interval)::text),
  (9, ('2024-02-29'::timestamp + '-1 year'::interval)::text),
  (10, ('2024-03-31'::timestamp + '-1 mon'::interval)::text),
  (11, ('0001-12-31 23:59:59.999999 BC'::timestamp + '1 usec'::interval)::text),
  (12, ('0001-01-01'::timestamp + '-1 usec'::interval)::text),
  (13, ('0001-12-31 BC'::timestamp + '1 day'::interval)::text),
  (14, ('0001-01-31'::timestamp + '-1 mon'::interval)::text),
  (15, ('0005-02-29 BC'::timestamp + '4 years'::interval)::text),
  (16, ('2024-01-31'::timestamp + '1 mon 1 day -24:00:00'::interval)::text),
  (17, ('infinity'::timestamp + '-1 day'::interval)::text),
  (18, ('infinity'::timestamp + 'infinity'::interval)::text),
  (19, ('2000-01-01'::timestamp + 'infinity'::interval)::text),
  (20, ('-infinity'::timestamp + '1 mon'::interval)::text),
  (21, ('2024-03-31'::timestamp - '1 mon'::interval)::text),
  (22, ('2000-01-01'::timestamp - 'infinity'::interval)::text),
  (23, ('infinity'::timestamp - '-infinity'::interval)::text),
  (24, ('294276-12-31 23:59:59.999999'::timestamp - '2000-01-01'::timestamp)::text),
  (25, ('294247-01-10 04:00:54.775807'::timestamp - '2000-01-01'::timestamp)::text),
  (26, ('2000-01-01 00:00:00'::timestamp - '2000-01-01 23:59:59.999999'::timestamp)::text),
  (27, ('infinity'::timestamp - '-infinity'::timestamp)::text),
  (28, ('2000-01-01'::timestamp - 'infinity'::timestamp)::text),
  (29, (age('2024-03-31'::timestamp, '2024-02-29'::timestamp))::text),
  (30, (age('2024-02-29'::timestamp, '2024-03-31'::timestamp))::text),
  (31, (age('2024-02-29'::timestamp, '2023-02-28'::timestamp))::text),
  (32, (age('2023-02-28'::timestamp, '2024-02-29'::timestamp))::text),
  (33, (age('2024-03-01'::timestamp, '2024-01-31'::timestamp))::text),
  (34, (age('2023-03-01'::timestamp, '2023-01-31'::timestamp))::text),
  (35, (age('2024-01-01 00:00:00'::timestamp, '2023-12-31 23:59:59.999999'::timestamp))::text),
  (36, (age('2023-12-31 23:59:59.999999'::timestamp, '2024-01-01'::timestamp))::text),
  (37, (age('294276-12-31 23:59:59.999999'::timestamp, '4714-11-24 00:00:00 BC'::timestamp))::text),
  (38, (age('4714-11-24 00:00:00 BC'::timestamp, '294276-12-31 23:59:59.999999'::timestamp))::text),
  (39, (age('0001-01-01'::timestamp, '0001-12-31 BC'::timestamp))::text),
  (40, (age('infinity'::timestamp, '2000-01-01'::timestamp))::text),
  (41, ('5874897-12-31'::date + (0))::text),
  (42, ('infinity'::date + (-1))::text),
  (43, ('0001-12-31 BC'::date + (1))::text),
  (44, ('5874897-12-31'::date - '4714-11-24 BC'::date)::text),
  (45, ('294276-12-31'::date::timestamp)::text),
  (46, ('4714-11-24 BC'::date::timestamp)::text),
  (47, ('infinity'::date::timestamp)::text),
  (48, ('-infinity'::date::timestamp)::text),
  (49, ('294276-12-31 23:59:59.999999'::timestamp::date)::text),
  (50, ('4714-11-24 00:00:00 BC'::timestamp::date)::text),
  (51, ('1999-12-31 23:59:59.999999'::timestamp::date)::text),
  (52, ('2000-01-01'::timestamp::date)::text),
  (53, ('infinity'::timestamp::date)::text),
  (54, ('-infinity'::timestamp::date)::text),
  (55, ('294276-12-31 23:59:59.999999'::timestamp(0))::text),
  (56, ('294276-12-31 23:59:59.999999'::timestamp(5))::text),
  (57, ('1999-12-31 23:59:59.5'::timestamp(0))::text),
  (58, ('1999-12-31 23:59:58.5'::timestamp(0))::text),
  (59, ('2000-01-01 00:00:00.5'::timestamp(0))::text),
  (60, ('2024-02-29 23:59:59.9995'::timestamp(3))::text),
  (61, ('infinity'::timestamp(0))::text),
  (62, ('23:59:59.999999'::time + '1 usec'::interval)::text),
  (63, ('24:00:00'::time + '0'::interval)::text),
  (64, ('24:00:00'::time + '1 usec'::interval)::text),
  (65, ('12:00:00'::time + '1 mon 5 days'::interval)::text),
  (66, ('00:00:00'::time + '-1 usec'::interval)::text),
  (67, ('00:00:00'::time + '9223372036854775807 usecs'::interval)::text),
  (68, ('00:00:00'::time - '1 usec'::interval)::text),
  (69, ('00:00:00'::time - '-9223372036854775808 usecs'::interval)::text),
  (70, ('24:00:00'::time - '24:00:00'::interval)::text),
  (71, ('24:00:00'::interval::time)::text),
  (72, ('-00:00:00.000001'::interval::time)::text),
  (73, ('1 mon 25:00:00'::interval::time)::text),
  (74, ('-9223372036854775808 usecs'::interval::time)::text),
  (75, ('23:59:59.999999'::time(0))::text),
  (76, ('23:59:59.999999'::time(5))::text),
  (77, ('00:00:00.5'::time(0))::text),
  (78, ('24:00:00'::time(0))::text),
  (79, (make_date(-4714, 11, 24))::text),
  (80, (make_date(5874897, 12, 31))::text),
  (81, (make_date(-1, 2, 29))::text),
  (82, (make_date(-5, 2, 29))::text),
  (83, (make_date(2000, 2, 29))::text),
  (84, (make_time(24, 0, 0))::text),
  (85, (make_time(23, 59, 60))::text),
  (86, (make_time(23, 59, 60.0000001))::text),
  (87, (make_time(23, 59, 59.9999999))::text),
  (88, (to_timestamp('-210866803200'::float8) at time zone 'UTC')::text),
  (89, (to_timestamp('9224318015999.999'::float8) at time zone 'UTC')::text),
  (90, (to_timestamp('Infinity'::float8) at time zone 'UTC')::text),
  (91, (to_timestamp('-Infinity'::float8) at time zone 'UTC')::text),
  (92, (to_timestamp('0.0000005'::float8) at time zone 'UTC')::text)
) v(n, result) ORDER BY n;
SELECT '294276-12-31 23:59:59.999999'::timestamp + '1 usec'::interval;
SELECT '4714-11-24 00:00:00 BC'::timestamp + '-1 usec'::interval;
SELECT '4714-11-24 00:00:00 BC'::timestamp + '-1 day'::interval;
SELECT '294276-12-01 00:00:00'::timestamp + '1 mon'::interval;
SELECT '4714-12-23 00:00:00 BC'::timestamp + '-1 mon'::interval;
SELECT '2000-01-01'::timestamp + '2147483647 mons'::interval;
SELECT '2000-01-01'::timestamp + '2147483647 days'::interval;
SELECT '2000-01-01'::timestamp + '-2147483648 days'::interval;
SELECT '2000-01-01'::timestamp + '9223372036854775807 usecs'::interval;
SELECT 'infinity'::timestamp + '-infinity'::interval;
SELECT '2024-03-31'::timestamp - '-2147483648 mons'::interval;
SELECT '2000-01-01'::timestamp - '-2147483648 days'::interval;
SELECT 'infinity'::timestamp - 'infinity'::interval;
SELECT '4714-11-24 00:00:00 BC'::timestamp - '1 usec'::interval;
SELECT '294276-12-31 23:59:59.999999'::timestamp - '4714-11-24 00:00:00 BC'::timestamp;
SELECT '4714-11-24 00:00:00 BC'::timestamp - '294276-12-31 23:59:59.999999'::timestamp;
SELECT 'infinity'::timestamp - 'infinity'::timestamp;
SELECT age('infinity'::timestamp, 'infinity'::timestamp);
SELECT '5874897-12-31'::date + (1);
SELECT '4714-11-24 BC'::date + (-1);
SELECT '2000-01-01'::date + (2147483647);
SELECT '2000-01-01'::date + (-2147483648);
SELECT 'infinity'::date - '2000-01-01'::date;
SELECT 'infinity'::date - 'infinity'::date;
SELECT '294277-01-01'::date::timestamp;
SELECT '5874897-12-31'::date::timestamp;
SELECT '12:00:00'::time + 'infinity'::interval;
SELECT '12:00:00'::time - '-infinity'::interval;
SELECT 'infinity'::interval::time;
SELECT make_date(-4714, 11, 23);
SELECT make_date(5874898, 1, 1);
SELECT make_date(0, 1, 1);
SELECT make_date(1900, 2, 29);
SELECT make_date(-2147483648, 1, 1);
SELECT make_date(2147483647, 12, 31);
SELECT make_time(24, 0, 0.000001);
SELECT make_time(0, 0, -0.1);
SELECT make_time(23, 59, 'NaN');
SELECT to_timestamp('-210866803201'::float8) at time zone 'UTC';
SELECT to_timestamp('9224318016000'::float8) at time zone 'UTC';
SELECT to_timestamp('NaN'::float8) at time zone 'UTC';
SELECT to_timestamp('1e300'::float8) at time zone 'UTC';

-- 5. date_trunc, date_part and date_bin.
SELECT * FROM (VALUES
  (1, (date_trunc('week', '4714-11-24 00:00:00 BC'::timestamp))::text),
  (2, (date_trunc('week', '0001-01-01'::timestamp))::text),
  (3, (date_trunc('week', '0001-12-31 BC'::timestamp))::text),
  (4, (date_trunc('week', '2000-12-31 23:59:59.999999'::timestamp))::text),
  (5, (date_trunc('week', '2001-01-01'::timestamp))::text),
  (6, (date_trunc('week', '2021-01-03'::timestamp))::text),
  (7, (date_trunc('quarter', '0001-01-01'::timestamp))::text),
  (8, (date_trunc('quarter', '0001-12-31 BC'::timestamp))::text),
  (9, (date_trunc('quarter', '2000-12-31 23:59:59.999999'::timestamp))::text),
  (10, (date_trunc('quarter', '2001-01-01'::timestamp))::text),
  (11, (date_trunc('quarter', '2021-01-03'::timestamp))::text),
  (12, (date_trunc('decade', '0001-01-01'::timestamp))::text),
  (13, (date_trunc('decade', '0001-12-31 BC'::timestamp))::text),
  (14, (date_trunc('decade', '2000-12-31 23:59:59.999999'::timestamp))::text),
  (15, (date_trunc('decade', '2001-01-01'::timestamp))::text),
  (16, (date_trunc('decade', '2021-01-03'::timestamp))::text),
  (17, (date_trunc('century', '0001-01-01'::timestamp))::text),
  (18, (date_trunc('century', '0001-12-31 BC'::timestamp))::text),
  (19, (date_trunc('century', '2000-12-31 23:59:59.999999'::timestamp))::text),
  (20, (date_trunc('century', '2001-01-01'::timestamp))::text),
  (21, (date_trunc('century', '2021-01-03'::timestamp))::text),
  (22, (date_trunc('millennium', '0001-01-01'::timestamp))::text),
  (23, (date_trunc('millennium', '0001-12-31 BC'::timestamp))::text),
  (24, (date_trunc('millennium', '2000-12-31 23:59:59.999999'::timestamp))::text),
  (25, (date_trunc('millennium', '2001-01-01'::timestamp))::text),
  (26, (date_trunc('millennium', '2021-01-03'::timestamp))::text),
  (27, (date_trunc('year', '294276-12-31 23:59:59.999999'::timestamp))::text),
  (28, (date_trunc('microseconds', '294276-12-31 23:59:59.999999'::timestamp))::text),
  (29, (date_trunc('milliseconds', '1999-12-31 23:59:59.999999'::timestamp))::text),
  (30, (date_trunc('day', '294276-12-31 23:59:59.999999'::timestamp))::text),
  (31, (date_trunc('month', '2024-02-29 12:00:00'::timestamp))::text),
  (32, (date_trunc('century', 'infinity'::timestamp))::text),
  (33, (date_trunc('millennium', '-178956970 years -8 mons'::interval))::text),
  (34, (date_trunc('year', '-13 mons'::interval))::text),
  (35, (date_trunc('quarter', '-4 mons'::interval))::text),
  (36, (date_trunc('quarter', '2147483647 mons'::interval))::text),
  (37, (date_trunc('month', '1 mon -1 day'::interval))::text),
  (38, (date_trunc('day', '-1 day -23:59:59'::interval))::text),
  (39, (date_trunc('hour', '-01:59:59'::interval))::text),
  (40, (date_trunc('hour', '9223372036854775807 usecs'::interval))::text),
  (41, (date_trunc('milliseconds', '-0.0019 secs'::interval))::text),
  (42, (date_trunc('day', 'infinity'::interval))::text),
  (43, (date_part('week', '4714-11-24 00:00:00 BC'::timestamp))::text),
  (44, (date_part('week', '0001-12-31 BC'::timestamp))::text),
  (45, (date_part('week', '0001-01-01'::timestamp))::text),
  (46, (date_part('week', '2000-01-02'::timestamp))::text),
  (47, (date_part('week', '2020-12-31 23:59:59.999999'::timestamp))::text),
  (48, (date_part('week', '2021-01-03'::timestamp))::text),
  (49, (date_part('week', '294276-12-31 23:59:59.999999'::timestamp))::text),
  (50, (date_part('isoyear', '4714-11-24 00:00:00 BC'::timestamp))::text),
  (51, (date_part('isoyear', '0001-12-31 BC'::timestamp))::text),
  (52, (date_part('isoyear', '0001-01-01'::timestamp))::text),
  (53, (date_part('isoyear', '2000-01-02'::timestamp))::text),
  (54, (date_part('isoyear', '2020-12-31 23:59:59.999999'::timestamp))::text),
  (55, (date_part('isoyear', '2021-01-03'::timestamp))::text),
  (56, (date_part('isoyear', '294276-12-31 23:59:59.999999'::timestamp))::text),
  (57, (date_part('isodow', '4714-11-24 00:00:00 BC'::timestamp))::text),
  (58, (date_part('isodow', '0001-12-31 BC'::timestamp))::text),
  (59, (date_part('isodow', '0001-01-01'::timestamp))::text),
  (60, (date_part('isodow', '2000-01-02'::timestamp))::text),
  (61, (date_part('isodow', '2020-12-31 23:59:59.999999'::timestamp))::text),
  (62, (date_part('isodow', '2021-01-03'::timestamp))::text),
  (63, (date_part('isodow', '294276-12-31 23:59:59.999999'::timestamp))::text),
  (64, (date_part('dow', '4714-11-24 00:00:00 BC'::timestamp))::text),
  (65, (date_part('dow', '0001-12-31 BC'::timestamp))::text),
  (66, (date_part('dow', '0001-01-01'::timestamp))::text),
  (67, (date_part('dow', '2000-01-02'::timestamp))::text),
  (68, (date_part('dow', '2020-12-31 23:59:59.999999'::timestamp))::text),
  (69, (date_part('dow', '2021-01-03'::timestamp))::text),
  (70, (date_part('dow', '294276-12-31 23:59:59.999999'::timestamp))::text),
  (71, (date_part('doy', '4714-11-24 00:00:00 BC'::timestamp))::text),
  (72, (date_part('doy', '0001-12-31 BC'::timestamp))::text),
  (73, (date_part('doy', '0001-01-01'::timestamp))::text),
  (74, (date_part('doy', '2000-01-02'::timestamp))::text),
  (75, (date_part('doy', '2020-12-31 23:59:59.999999'::timestamp))::text),
  (76, (date_part('doy', '2021-01-03'::timestamp))::text),
  (77, (date_part('doy', '294276-12-31 23:59:59.999999'::timestamp))::text),
  (78, (date_part('julian', '4714-11-24 00:00:00 BC'::timestamp))::text),
  (79, (date_part('julian', '0001-12-31 BC'::timestamp))::text),
  (80, (date_part('julian', '0001-01-01'::timestamp))::text),
  (81, (date_part('julian', '2000-01-02'::timestamp))::text),
  (82, (date_part('julian', '2020-12-31 23:59:59.999999'::timestamp))::text),
  (83, (date_part('julian', '2021-01-03'::timestamp))::text),
  (84, (date_part('julian', '294276-12-31 23:59:59.999999'::timestamp))::text),
  (85, (date_part('century', '4714-11-24 00:00:00 BC'::timestamp))::text),
  (86, (date_part('century', '0001-12-31 BC'::timestamp))::text),
  (87, (date_part('century', '0001-01-01'::timestamp))::text),
  (88, (date_part('century', '2000-01-02'::timestamp))::text),
  (89, (date_part('century', '2020-12-31 23:59:59.999999'::timestamp))::text),
  (90, (date_part('century', '2021-01-03'::timestamp))::text),
  (91, (date_part('century', '294276-12-31 23:59:59.999999'::timestamp))::text),
  (92, (date_part('decade', '4714-11-24 00:00:00 BC'::timestamp))::text),
  (93, (date_part('decade', '0001-12-31 BC'::timestamp))::text),
  (94, (date_part('decade', '0001-01-01'::timestamp))::text),
  (95, (date_part('decade', '2000-01-02'::timestamp))::text),
  (96, (date_part('decade', '2020-12-31 23:59:59.999999'::timestamp))::text),
  (97, (date_part('decade', '2021-01-03'::timestamp))::text),
  (98, (date_part('decade', '294276-12-31 23:59:59.999999'::timestamp))::text),
  (99, (date_part('millennium', '4714-11-24 00:00:00 BC'::timestamp))::text),
  (100, (date_part('millennium', '0001-12-31 BC'::timestamp))::text),
  (101, (date_part('millennium', '0001-01-01'::timestamp))::text),
  (102, (date_part('millennium', '2000-01-02'::timestamp))::text),
  (103, (date_part('millennium', '2020-12-31 23:59:59.999999'::timestamp))::text),
  (104, (date_part('millennium', '2021-01-03'::timestamp))::text),
  (105, (date_part('millennium', '294276-12-31 23:59:59.999999'::timestamp))::text),
  (106, (date_part('epoch', '4714-11-24 00:00:00 BC'::timestamp))::text),
  (107, (date_part('epoch', '0001-12-31 BC'::timestamp))::text),
  (108, (date_part('epoch', '0001-01-01'::timestamp))::text),
  (109, (date_part('epoch', '2000-01-02'::timestamp))::text),
  (110, (date_part('epoch', '2020-12-31 23:59:59.999999'::timestamp))::text),
  (111, (date_part('epoch', '2021-01-03'::timestamp))::text),
  (112, (date_part('epoch', '294276-12-31 23:59:59.999999'::timestamp))::text),
  (113, (date_part('year', '0001-12-31 BC'::timestamp))::text),
  (114, (date_part('second', '2000-01-01 23:59:59.999999'::timestamp))::text),
  (115, (date_part('milliseconds', '2000-01-01 23:59:59.999999'::timestamp))::text),
  (116, (date_part('microseconds', '2000-01-01 23:59:59.999999'::timestamp))::text),
  (117, (date_part('quarter', '2024-12-31'::timestamp))::text),
  (118, (date_part('quarter', '11 mons'::interval))::text),
  (119, (date_part('quarter', '-1 mon'::interval))::text),
  (120, (date_part('quarter', '-11 mons'::interval))::text),
  (121, (date_part('quarter', '2147483647 mons'::interval))::text),
  (122, (date_part('month', '-13 mons'::interval))::text),
  (123, (date_part('year', '-13 mons'::interval))::text),
  (124, (date_part('decade', '-19 years'::interval))::text),
  (125, (date_part('century', '-199 years'::interval))::text),
  (126, (date_part('millennium', '-1999 years'::interval))::text),
  (127, (date_part('week', '-13 days'::interval))::text),
  (128, (date_part('epoch', '-2147483648 mons'::interval))::text),
  (129, (date_part('epoch', '2147483647 mons'::interval))::text),
  (130, (date_part('epoch', '1 year 1 mon'::interval))::text),
  (131, (date_part('hour', '-9223372036854775808 usecs'::interval))::text),
  (132, (date_part('second', '-00:00:59.999999'::interval))::text),
  (133, (date_bin('15 mins'::interval, '2000-01-01 00:14:59.999999'::timestamp, '2000-01-01'::timestamp))::text),
  (134, (date_bin('15 mins'::interval, '1999-12-31 23:59:59.999999'::timestamp, '2000-01-01'::timestamp))::text),
  (135, (date_bin('15 mins'::interval, '2000-01-01'::timestamp, '2000-01-01'::timestamp))::text),
  (136, (date_bin('7 days'::interval, '1999-12-31'::timestamp, '2000-01-03'::timestamp))::text),
  (137, (date_bin('1 day'::interval, '294276-12-31 23:59:59.999999'::timestamp, '2000-01-01'::timestamp))::text),
  (138, (date_bin('1 day'::interval, '4714-11-24 00:00:00 BC'::timestamp, '2000-01-01'::timestamp))::text),
  (139, (date_bin('1 day'::interval, 'infinity'::timestamp, '2000-01-01'::timestamp))::text)
) v(n, result) ORDER BY n;
SELECT date_trunc('quarter', '4714-11-24 00:00:00 BC'::timestamp);
SELECT date_trunc('decade', '4714-11-24 00:00:00 BC'::timestamp);
SELECT date_trunc('century', '4714-11-24 00:00:00 BC'::timestamp);
SELECT date_trunc('millennium', '4714-11-24 00:00:00 BC'::timestamp);
SELECT date_trunc('year', '4714-11-24 00:00:00 BC'::timestamp);
SELECT date_trunc('bogus', '2000-01-01'::timestamp);
SELECT date_trunc('timezone', '2000-01-01'::timestamp);
SELECT date_trunc('epoch', '2000-01-01'::timestamp);
SELECT date_trunc('week', '1 mon'::interval);
SELECT date_trunc('bogus', '1 mon'::interval);
SELECT date_trunc('week', 'infinity'::interval);
SELECT date_part('timezone', '2000-01-01'::timestamp);
SELECT date_part('bogus', '2000-01-01'::timestamp);
SELECT date_part('dow', '1 day'::interval);
SELECT date_part('timezone', '1 day'::interval);
SELECT date_bin('1 usec'::interval, '294276-12-31 23:59:59.999999'::timestamp, '4714-11-24 00:00:00 BC'::timestamp);
SELECT date_bin('1 day'::interval, '4714-11-24 00:00:00 BC'::timestamp, '2000-01-01 12:00:00'::timestamp);
SELECT date_bin('9223372036854775807 usecs'::interval, '1999-12-31'::timestamp, '2000-01-01'::timestamp);
SELECT date_bin('1 mon'::interval, '2000-01-01'::timestamp, '2000-01-01'::timestamp);
SELECT date_bin('0'::interval, '2000-01-01'::timestamp, '2000-01-01'::timestamp);
SELECT date_bin('-1 day'::interval, '2000-01-01'::timestamp, '2000-01-01'::timestamp);
SELECT date_bin('infinity'::interval, '2000-01-01'::timestamp, '2000-01-01'::timestamp);
SELECT date_bin('1 day'::interval, '2000-01-01'::timestamp, 'infinity'::timestamp);
SELECT date_bin('2147483647 days'::interval, '2000-01-01'::timestamp, '2000-01-01'::timestamp);

-- 6. timestamptz at the changes of New York's offset.
SELECT * FROM (VALUES
  (1, (('2024-03-10 01:59:59.999999'::timestamp at time zone 'America/New_York') at time zone 'UTC')::text),
  (2, (('2024-03-10 02:00:00'::timestamp at time zone 'America/New_York') at time zone 'UTC')::text),
  (3, (('2024-03-10 02:30:00'::timestamp at time zone 'America/New_York') at time zone 'UTC')::text),
  (4, (('2024-03-10 02:59:59.999999'::timestamp at time zone 'America/New_York') at time zone 'UTC')::text),
  (5, (('2024-03-10 03:00:00'::timestamp at time zone 'America/New_York') at time zone 'UTC')::text),
  (6, (('2024-11-03 00:59:59'::timestamp at time zone 'America/New_York') at time zone 'UTC')::text),
  (7, (('2024-11-03 01:00:00'::timestamp at time zone 'America/New_York') at time zone 'UTC')::text),
  (8, (('2024-11-03 01:59:59.999999'::timestamp at time zone 'America/New_York') at time zone 'UTC')::text),
  (9, (('2024-11-03 02:00:00'::timestamp at time zone 'America/New_York') at time zone 'UTC')::text),
  (10, (('1883-11-18 12:03:57'::timestamp at time zone 'America/New_York') at time zone 'UTC')::text),
  (11, (('1883-11-18 12:03:58'::timestamp at time zone 'America/New_York') at time zone 'UTC')::text),
  (12, (('1883-11-18 11:59:59'::timestamp at time zone 'America/New_York') at time zone 'UTC')::text),
  (13, (('2037-11-01 01:30:00'::timestamp at time zone 'America/New_York') at time zone 'UTC')::text),
  (14, (('2100-03-14 02:30:00'::timestamp at time zone 'America/New_York') at time zone 'UTC')::text),
  (15, (('4714-11-24 00:00:00 BC'::timestamp at time zone 'America/New_York') at time zone 'UTC')::text),
  (16, (('294276-12-31 18:59:59.999999'::timestamp at time zone 'America/New_York') at time zone 'UTC')::text),
  (17, (('infinity'::timestamp at time zone 'America/New_York') at time zone 'UTC')::text),
  (18, (('2024-03-10 06:59:59.999999'::timestamp at time zone 'UTC') at time zone 'America/New_York')::text),
  (19, (('2024-03-10 07:00:00'::timestamp at time zone 'UTC') at time zone 'America/New_York')::text),
  (20, (('2024-11-03 05:59:59'::timestamp at time zone 'UTC') at time zone 'America/New_York')::text),
  (21, (('2024-11-03 06:00:00'::timestamp at time zone 'UTC') at time zone 'America/New_York')::text),
  (22, (('1883-11-18 17:00:00'::timestamp at time zone 'UTC') at time zone 'America/New_York')::text),
  (23, (('1883-11-18 16:59:59'::timestamp at time zone 'UTC') at time zone 'America/New_York')::text),
  (24, (('4714-11-24 04:56:02 BC'::timestamp at time zone 'UTC') at time zone 'America/New_York')::text),
  (25, (('294276-12-31 23:59:59.999999'::timestamp at time zone 'UTC') at time zone 'America/New_York')::text),
  (26, (('-infinity'::timestamp at time zone 'UTC') at time zone 'America/New_York')::text),
  (27, ((('2024-03-09 07:30:00'::timestamp at time zone 'UTC') + '1 day'::interval) at time zone 'UTC')::text),
  (28, ((('2024-03-09 07:30:00'::timestamp at time zone 'UTC') + '24:00:00'::interval) at time zone 'UTC')::text),
  (29, ((('2024-02-10 07:30:00'::timestamp at time zone 'UTC') + '1 mon'::interval) at time zone 'UTC')::text),
  (30, ((('2024-03-10 06:30:00'::timestamp at time zone 'UTC') + '1 usec'::interval) at time zone 'UTC')::text),
  (31, ((('2024-11-02 05:30:00'::timestamp at time zone 'UTC') + '1 day'::interval) at time zone 'UTC')::text),
  (32, ((('2024-11-02 05:30:00'::timestamp at time zone 'UTC') + '24:00:00'::interval) at time zone 'UTC')::text),
  (33, ((('2024-11-03 05:30:00'::timestamp at time zone 'UTC') + '1 day'::interval) at time zone 'UTC')::text),
  (34, ((('2024-11-03 06:30:00'::timestamp at time zone 'UTC') + '0'::interval) at time zone 'UTC')::text),
  (35, ((('2024-11-03 06:30:00'::timestamp at time zone 'UTC') + '1 day -24:00:00'::interval) at time zone 'UTC')::text),
  (36, ((('2024-02-01 04:59:59'::timestamp at time zone 'UTC') + '1 mon'::interval) at time zone 'UTC')::text),
  (37, ((('4714-11-24 00:00:00 BC'::timestamp at time zone 'UTC') + '1 day'::interval) at time zone 'UTC')::text),
  (38, ((('4714-11-25 05:00:00 BC'::timestamp at time zone 'UTC') + '-1 day'::interval) at time zone 'UTC')::text),
  (39, ((('infinity'::timestamp at time zone 'UTC') + '1 day'::interval) at time zone 'UTC')::text),
  (40, ((('2024-03-11 06:30:00'::timestamp at time zone 'UTC') - '1 day'::interval) at time zone 'UTC')::text),
  (41, ((('2024-03-11 06:30:00'::timestamp at time zone 'UTC') - '24:00:00'::interval) at time zone 'UTC')::text),
  (42, ((('2024-11-04 06:30:00'::timestamp at time zone 'UTC') - '1 day'::interval) at time zone 'UTC')::text),
  (43, ((('2024-04-10 06:30:00'::timestamp at time zone 'UTC') - '1 mon'::interval) at time zone 'UTC')::text),
  (44, (date_trunc('day', ('2024-03-10 07:30:00'::timestamp at time zone 'UTC')) at time zone 'UTC')::text),
  (45, (date_trunc('hour', ('2024-03-10 07:30:00'::timestamp at time zone 'UTC')) at time zone 'UTC')::text),
  (46, (date_trunc('day', ('2024-11-03 06:30:00'::timestamp at time zone 'UTC')) at time zone 'UTC')::text),
  (47, (date_trunc('hour', ('2024-11-03 05:30:00'::timestamp at time zone 'UTC')) at time zone 'UTC')::text),
  (48, (date_trunc('hour', ('2024-11-03 06:30:00'::timestamp at time zone 'UTC')) at time zone 'UTC')::text),
  (49, (date_trunc('week', ('2024-03-11 03:00:00'::timestamp at time zone 'UTC')) at time zone 'UTC')::text),
  (50, (date_trunc('month', ('2024-11-30 12:00:00'::timestamp at time zone 'UTC')) at time zone 'UTC')::text),
  (51, (date_trunc('year', ('2024-01-01 04:59:59'::timestamp at time zone 'UTC')) at time zone 'UTC')::text),
  (52, (date_trunc('century', ('2001-01-01 04:59:59'::timestamp at time zone 'UTC')) at time zone 'UTC')::text),
  (53, (date_trunc('hour', ('1883-11-18 16:59:59'::timestamp at time zone 'UTC')) at time zone 'UTC')::text),
  (54, (date_part('timezone', ('2024-03-10 06:59:59'::timestamp at time zone 'UTC')))::text),
  (55, (date_part('timezone', ('2024-03-10 07:00:00'::timestamp at time zone 'UTC')))::text),
  (56, (date_part('timezone', ('1883-11-18 16:59:59'::timestamp at time zone 'UTC')))::text),
  (57, (date_part('timezone_hour', ('1883-11-18 16:59:59'::timestamp at time zone 'UTC')))::text),
  (58, (date_part('timezone_minute', ('1883-11-18 16:59:59'::timestamp at time zone 'UTC')))::text),
  (59, (date_part('hour', ('2024-11-03 05:30:00'::timestamp at time zone 'UTC')))::text),
  (60, (date_part('hour', ('2024-11-03 06:30:00'::timestamp at time zone 'UTC')))::text),
  (61, (date_part('dow', ('2024-03-10 04:59:59'::timestamp at time zone 'UTC')))::text),
  (62, (date_part('doy', ('2024-01-01 04:59:59'::timestamp at time zone 'UTC')))::text),
  (63, (date_part('epoch', ('2024-03-10 07:00:00'::timestamp at time zone 'UTC')))::text),
  (64, (age(('2024-03-11 04:00:00'::timestamp at time zone 'UTC'), ('2024-03-10 05:00:00'::timestamp at time zone 'UTC')))::text),
  (65, (age(('2024-11-04 05:00:00'::timestamp at time zone 'UTC'), ('2024-11-03 04:00:00'::timestamp at time zone 'UTC')))::text),
  (66, (age(('2024-11-03 06:30:00'::timestamp at time zone 'UTC'), ('2024-11-03 05:30:00'::timestamp at time zone 'UTC')))::text)
) v(n, result) ORDER BY n;
SELECT ('294276-12-31 23:59:59.999999'::timestamp at time zone 'America/New_York') at time zone 'UTC';
SELECT ('294276-12-31 19:00:00'::timestamp at time zone 'America/New_York') at time zone 'UTC';
SELECT ('4714-11-24 00:00:00 BC'::timestamp at time zone 'UTC') at time zone 'America/New_York';
SELECT (('294276-12-31 23:59:59.999999'::timestamp at time zone 'UTC') + '1 usec'::interval) at time zone 'UTC';
SELECT (('294276-12-31 23:59:59.999999'::timestamp at time zone 'UTC') + '1 mon'::interval) at time zone 'UTC';
SELECT (('4714-11-24 00:00:00 BC'::timestamp at time zone 'UTC') + '-1 day'::interval) at time zone 'UTC';
SELECT (('infinity'::timestamp at time zone 'UTC') + '-infinity'::interval) at time zone 'UTC';
SELECT (('4714-11-24 00:00:00 BC'::timestamp at time zone 'UTC') - '1 usec'::interval) at time zone 'UTC';
SELECT (('2000-01-01'::timestamp at time zone 'UTC') - '-2147483648 mons'::interval) at time zone 'UTC';
SELECT date_trunc('day', ('4714-11-24 00:00:00 BC'::timestamp at time zone 'UTC')) at time zone 'UTC';

-- 7. in_range() of time.
SELECT * FROM (VALUES
  (1, (in_range('12:00:00'::time, '11:00:00'::time, '01:00:00'::interval, false, true))::text),
  (2, (in_range('12:00:00.000001'::time, '11:00:00'::time, '01:00:00'::interval, false, true))::text),
  (3, (in_range('24:00:00'::time, '23:59:59.999999'::time, '1 usec'::interval, false, true))::text),
  (4, (in_range('24:00:00'::time, '23:59:59'::time, '0'::interval, false, true))::text),
  (5, (in_range('00:00:00'::time, '24:00:00'::time, '9223372036854775807 usecs'::interval, false, true))::text),
  (6, (in_range('00:00:00'::time, '00:00:00'::time, 'infinity'::interval, false, true))::text),
  (7, (in_range('23:00:00'::time, '00:00:00'::time, '1 day'::interval, false, true))::text)
) v(n, result) ORDER BY n;
SELECT in_range('00:00:00'::time, '00:00:00'::time, '-1 usec'::interval, false, true);
SELECT in_range('00:00:00'::time, '00:00:00'::time, '-infinity'::interval, false, true);

-- 8. sum() and avg() of intervals: the infinities, and a sum that overflows.
SELECT sum(v), avg(v) FROM (VALUES ('1 mon'::interval), ('-1 mon'), ('1 day')) t(v);
SELECT sum(v), avg(v) FROM (VALUES ('infinity'::interval), ('1 day'), ('infinity')) t(v);
SELECT sum(v) FROM (VALUES ('infinity'::interval), ('-infinity')) t(v);
SELECT avg(v) FROM (VALUES ('infinity'::interval), ('-infinity')) t(v);
SELECT sum(v) FROM (VALUES ('2147483647 mons'::interval), ('1 mon')) t(v);
SELECT n, sum(v) OVER (ORDER BY n ROWS BETWEEN 1 PRECEDING AND CURRENT ROW), avg(v) OVER (ORDER BY n ROWS BETWEEN 1 PRECEDING AND CURRENT ROW) FROM (VALUES (1, '1 day'::interval), (2, 'infinity'), (3, '2 days'), (4, '-infinity'), (5, '3 days'), (6, NULL), (7, '4 days')) t(n, v) ORDER BY n;

-- 9. A series that ends at the end of the range, and one over a gap.
SELECT s FROM generate_series('294276-10-31'::timestamp, '294276-12-31', '1 mon') s;
SELECT s FROM generate_series('294276-12-30'::timestamp, '294276-12-31', '1 day') s;
SELECT s FROM generate_series('2024-01-31'::timestamp, '2024-05-31', '1 mon') s;
SELECT s FROM generate_series('2024-03-09 02:30'::timestamptz, '2024-03-12 02:30', '1 day') s;
SELECT s FROM generate_series('2024-11-02 01:30'::timestamptz, '2024-11-04 01:30', '12:00') s;
SELECT s FROM generate_series('2024-01-01'::timestamp, '2024-01-02', '0') s;
SELECT s FROM generate_series('2024-01-01'::timestamp, '2024-01-02', 'infinity') s;

-- 10. The order, the groups and the filters of stored edges, in a row table, through an index, and in a column store table.
CREATE TEMP TABLE edge_r (id int PRIMARY KEY, ts timestamp, d date, iv interval);
CREATE TEMP TABLE edge_c (id int, ts timestamp, d date, iv interval) WITH (storage = columnar);
INSERT INTO edge_r VALUES (1, 'infinity', 'infinity', 'infinity'), (2, '294276-12-31 23:59:59.999999', '5874897-12-31', '2147483647 mons 2147483647 days 9223372036854775806 usecs'), (3, '2000-01-01', '2000-01-01', '1 mon'), (4, '1999-12-31 23:59:59.999999', '1999-12-31', '30 days'), (5, '0001-01-01', '0001-01-01', '720:00:00'), (6, '0001-12-31 23:59:59.999999 BC', '0001-12-31 BC', '29 days 23:59:59.999999'), (7, '4714-11-24 BC', '4714-11-24 BC', '-2147483648 mons -2147483648 days -9223372036854775807 usecs'), (8, '-infinity', '-infinity', '-infinity'), (9, NULL, NULL, NULL), (10, '294276-12-31 23:59:59.999999', '5874897-12-31', '0');
INSERT INTO edge_c SELECT * FROM edge_r;
SELECT string_agg(id::text, ' ' ORDER BY ts, id) AS by_ts, string_agg(id::text, ' ' ORDER BY d DESC, id) AS by_d, string_agg(id::text, ' ' ORDER BY iv, id) AS by_iv FROM edge_r;
SELECT min(ts), max(ts), min(d), max(d), min(iv), max(iv) FROM edge_r WHERE id NOT IN (1, 8);
SELECT count(DISTINCT ts) AS ts, count(DISTINCT d) AS d, count(DISTINCT iv) AS iv FROM edge_r;
SELECT id FROM edge_r WHERE ts >= '294276-12-31 23:59:59.999999' ORDER BY id;
SELECT id FROM edge_r WHERE ts <= '4714-11-24 BC' ORDER BY id;
SELECT id FROM edge_r WHERE ts < 'infinity' AND ts > '-infinity' ORDER BY id;
SELECT id FROM edge_r WHERE d > '294276-12-31 23:59:59.999999'::timestamp ORDER BY id;
SELECT id FROM edge_r WHERE d >= '1999-12-31 00:00:00.000001'::timestamp AND d <= '2000-01-01 00:00:00'::timestamp ORDER BY id;
SELECT id FROM edge_r WHERE iv = '30 days' ORDER BY id;
SELECT id FROM edge_r WHERE iv < '1 mon' ORDER BY id;
SELECT id FROM edge_r WHERE iv >= 'infinity' OR iv <= '-infinity' ORDER BY id;
CREATE INDEX ON edge_r (ts);
CREATE INDEX ON edge_r (d DESC);
SET enable_seqscan = off;
SELECT string_agg(id::text, ' ' ORDER BY ts, id) AS by_ts, string_agg(id::text, ' ' ORDER BY d DESC, id) AS by_d, string_agg(id::text, ' ' ORDER BY iv, id) AS by_iv FROM edge_r;
SELECT min(ts), max(ts), min(d), max(d), min(iv), max(iv) FROM edge_r WHERE id NOT IN (1, 8);
SELECT count(DISTINCT ts) AS ts, count(DISTINCT d) AS d, count(DISTINCT iv) AS iv FROM edge_r;
SELECT id FROM edge_r WHERE ts >= '294276-12-31 23:59:59.999999' ORDER BY id;
SELECT id FROM edge_r WHERE ts <= '4714-11-24 BC' ORDER BY id;
SELECT id FROM edge_r WHERE ts < 'infinity' AND ts > '-infinity' ORDER BY id;
SELECT id FROM edge_r WHERE d > '294276-12-31 23:59:59.999999'::timestamp ORDER BY id;
SELECT id FROM edge_r WHERE d >= '1999-12-31 00:00:00.000001'::timestamp AND d <= '2000-01-01 00:00:00'::timestamp ORDER BY id;
SELECT id FROM edge_r WHERE iv = '30 days' ORDER BY id;
SELECT id FROM edge_r WHERE iv < '1 mon' ORDER BY id;
SELECT id FROM edge_r WHERE iv >= 'infinity' OR iv <= '-infinity' ORDER BY id;
RESET enable_seqscan;
SELECT string_agg(id::text, ' ' ORDER BY ts, id) AS by_ts, string_agg(id::text, ' ' ORDER BY d DESC, id) AS by_d, string_agg(id::text, ' ' ORDER BY iv, id) AS by_iv FROM edge_c;
SELECT min(ts), max(ts), min(d), max(d), min(iv), max(iv) FROM edge_c WHERE id NOT IN (1, 8);
SELECT count(DISTINCT ts) AS ts, count(DISTINCT d) AS d, count(DISTINCT iv) AS iv FROM edge_c;
SELECT id FROM edge_c WHERE ts >= '294276-12-31 23:59:59.999999' ORDER BY id;
SELECT id FROM edge_c WHERE ts <= '4714-11-24 BC' ORDER BY id;
SELECT id FROM edge_c WHERE ts < 'infinity' AND ts > '-infinity' ORDER BY id;
SELECT id FROM edge_c WHERE d > '294276-12-31 23:59:59.999999'::timestamp ORDER BY id;
SELECT id FROM edge_c WHERE d >= '1999-12-31 00:00:00.000001'::timestamp AND d <= '2000-01-01 00:00:00'::timestamp ORDER BY id;
SELECT id FROM edge_c WHERE iv = '30 days' ORDER BY id;
SELECT id FROM edge_c WHERE iv < '1 mon' ORDER BY id;
SELECT id FROM edge_c WHERE iv >= 'infinity' OR iv <= '-infinity' ORDER BY id;
DROP TABLE edge_r, edge_c;

-- 11. A year and a day of the year, up to the end of the ranges.
SELECT '5874897.365'::date AS d, '294276.366'::timestamp AS ts;
SELECT '5874898.153'::date;
SELECT '5874898.154'::date;
SELECT '5874898.366'::date;
SELECT '294277.001'::timestamp;
SELECT '5874898.265'::timestamp;
