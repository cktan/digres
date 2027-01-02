#!/usr/bin/env python3
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

"""sqldiff.py -- compare random queries on PostgreSQL 18, on a row store table
of digres, and on a column store table of digres (../ISSUE.md, issue 8.10).

  sqldiff.py [--seed S] [--count N] [--only K]

One table, of a column or more for each type that digres stores, has the same
rows on all three. Each query is an expression over it at random: constants,
CASE, nulls, filters, aggregates and errors. Two comparisons are made:
  pg    PostgreSQL's answer with that of digres's row store table
  store the row store table's with the column store table's

1. Make a data directory and start a server of each, and load the tables.
2. Make query K from the seed and K alone, so that --only K makes it again.
3. Run it on all three, and compare the types, the rows and the SQLSTATE.
4. If it is an error on all three, run it for a few rows, one at a time: on
   many rows, which row is met first is not the same in each store. If
   PostgreSQL says that it is no valid query, that is a fault of this script,
   and is reported as a difference.
5. Look a difference up in those that are by design (expected_cell() and
   expected_error()).
6. Fail if one is not.

S is the day's date as YYYYMMDD if it is not given, so each night has its own.
What is left is in SQLDIFF_WORK, build/test/sqldiff if that is not set:
  seed          the seed and the count
  setup.sql     what made the tables on PostgreSQL; digres.sql on digres
  queries.sql   each query, after its number
  differences   those that are not expected, with each answer
  expected      those that are, each with its reason
DIGRES names the server, build/digres if it is not set; PG18 the installation
of PostgreSQL 18, ../ext/pg18.6/install if it is not set.
"""

import argparse
import collections
import ctypes
import datetime
import decimal
import math
import os
import random
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time

ROWS = 5000        # more than a row group of a debug build, and some beside
SINGLE_ROWS = 4    # how many rows step 4 asks for
TIMEOUT = '60s'    # of a statement

# ---- libpq ----

class Gone(Exception):
    """A server closed the connection."""


class Connection:
    """A session, through the libpq of ../ext's PostgreSQL."""

    def __init__(self, libpq, conninfo):
        """Connect, or raise what libpq says."""
        self.pq = libpq
        self.conn = ctypes.c_void_p(libpq.PQconnectdb(conninfo.encode()))
        if libpq.PQstatus(self.conn) != 0:
            raise RuntimeError(libpq.PQerrorMessage(self.conn).decode())

    def run(self, sql):
        """What sql answers: ('rows', types, rows), a null as None, or
        ('error', SQLSTATE, message)."""
        pq = self.pq
        res = ctypes.c_void_p(pq.PQexec(self.conn, sql.encode()))
        status = pq.PQresultStatus(res)
        if status not in (1, 2):  # PGRES_COMMAND_OK, PGRES_TUPLES_OK
            code = pq.PQresultErrorField(res, ord('C'))
            text = pq.PQresultErrorMessage(res).decode(errors='replace')
            pq.PQclear(res)
            if pq.PQstatus(self.conn) != 0 or code is None:
                raise Gone(text)
            return 'error', code.decode(), text.strip()
        n, width = pq.PQntuples(res), pq.PQnfields(res)
        types = [pq.PQftype(res, c) for c in range(width)]
        rows = [tuple(None if pq.PQgetisnull(res, r, c)
                      else pq.PQgetvalue(res, r, c).decode()
                      for c in range(width)) for r in range(n)]
        pq.PQclear(res)
        return 'rows', types, rows

    def must(self, sql):
        """Run sql, which may not fail."""
        answer = self.run(sql)
        if answer[0] == 'error':
            raise RuntimeError(f'{answer[2]}\n{sql[:400]}')
        return answer


def load_libpq(path):
    """libpq, with the types of what this script calls."""
    pq = ctypes.CDLL(path)
    void, text, num = ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int
    for name, result, args in (
            ('PQconnectdb', void, [text]), ('PQstatus', num, [void]),
            ('PQerrorMessage', text, [void]), ('PQexec', void, [void, text]),
            ('PQresultStatus', num, [void]), ('PQclear', None, [void]),
            ('PQresultErrorField', text, [void, num]),
            ('PQresultErrorMessage', text, [void]),
            ('PQntuples', num, [void]), ('PQnfields', num, [void]),
            ('PQftype', ctypes.c_uint, [void, num]),
            ('PQgetisnull', num, [void, num, num]),
            ('PQgetvalue', text, [void, num, num])):
        fn = getattr(pq, name)
        fn.restype, fn.argtypes = result, args
    return pq


class Server:
    """A server on a new data directory."""

    def __init__(self, name, initdb, command, work, socket_dir, port, libpq):
        """Make a data directory in work, and start a server of it."""
        self.log = f'{work}/{name}.log'
        data = f'{work}/{name}'
        with open(self.log, 'w') as log:
            subprocess.run(initdb + [data], stdout=log, stderr=log, check=True)
            self.process = subprocess.Popen(
                command + ['-D', data, '-k', socket_dir, '-p', str(port)],
                stdout=log, stderr=log, stdin=subprocess.DEVNULL)
        for _ in range(300):
            with open(self.log, errors='replace') as log:
                if 'ready to accept connections' in log.read():
                    break
            if self.process.poll() is not None:
                break
            time.sleep(0.1)
        self.session = Connection(
            libpq, f'host={socket_dir} port={port} dbname=postgres')
        for setting in (f"statement_timeout = '{TIMEOUT}'",
                        "timezone = 'America/New_York'",
                        "datestyle = 'ISO, MDY'", 'client_min_messages = error'):
            self.session.must(f'set {setting}')

    def stop(self):
        """End the server; false if it did not end well."""
        self.process.send_signal(signal.SIGINT)
        try:
            self.process.wait(60)
        except subprocess.TimeoutExpired:
            self.process.kill()
            return False
        with open(self.log, errors='replace') as log:
            return not re.search('TRAP:|terminated by signal|Sanitizer', log.read())


# ---- the table ----

# Each column: its name, the type of the expressions that it is, and its SQL
# type. The columns named x* have the ends of a type's range, so that what is
# computed of them often fails; the others have small values. Those named c*
# follow the order of the rows (clustered()): a row group of the column store has
# a narrow range of each, and a filter can drop it.
COLUMNS = [
    ('ci', 'int4', 'int4'), ('cd', 'date', 'date'), ('ct', 'text', 'text'),
    ('cf', 'float8', 'float8'),
    ('k', 'int4', 'int4'), ('a', 'int4', 'int4'), ('xa', 'int4', 'int4'),
    ('s', 'int2', 'int2'), ('xs', 'int2', 'int2'),
    ('b', 'int8', 'int8'), ('xb', 'int8', 'int8'),
    ('f', 'float8', 'float8'), ('xf', 'float8', 'float8'),
    ('r', 'float4', 'float4'), ('xr', 'float4', 'float4'),
    ('n', 'numeric', 'numeric(12,3)'), ('m', 'numeric', 'numeric(30,6)'),
    ('o', 'bool', 'bool'), ('g', 'text', 'text'), ('t', 'text', 'text'),
    ('v', 'text', 'varchar(20)'), ('y', 'bytea', 'bytea'),
    ('d', 'date', 'date'), ('xd', 'date', 'date'), ('h', 'time', 'time'),
    ('p', 'timestamp', 'timestamp'), ('xp', 'timestamp', 'timestamp'),
    ('z', 'timestamptz', 'timestamptz'), ('i', 'interval', 'interval'),
    ('u', 'uuid', 'uuid'),
]
SQL_TYPE = {name: sql for name, _, sql in COLUMNS}

# Texts of the column t: numbers, words, blanks, quotes, wildcards and
# characters of 2, 3 and 4 bytes.
TEXTS = ['', ' ', 'a', 'abc', 'ABC', 'aBc def', '12', '-7', '3.50', '1e3', 'x%y_z',
         "it's", 'a\\b', '  pad  ', 'true', 'été', 'ÀÉ', '日本語', 'a😀b',
         '2024-02-29', 'NaN', 'zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz']


def literal(rng, kind, edge=False):
    """A value of kind as the text of a literal, or of its range's edge."""
    def moment():
        """A second of 1995 to 2035."""
        return (datetime.datetime(1995, 1, 1)
                + datetime.timedelta(seconds=rng.randrange(40 * 366 * 86400)))

    ints = {'int2': 2**15, 'int4': 2**31, 'int8': 2**63}
    if kind in ints:
        end = ints[kind]
        if edge:
            return str(rng.choice([-end, -end + 1, end - 1, end - 2, end // 2, 0, -1]))
        return str(rng.randint(-100, 100) if rng.random() < 0.7
                   else rng.randint(-10000, 10000))
    if kind in ('float4', 'float8'):
        if edge:
            big = ['1e38', '-3e38', '1e-38'] if kind == 'float4' \
                else ['1e308', '-1.7e308', '1e-308', '5e-324']
            return rng.choice(big + ['NaN', 'Infinity', '-Infinity', '-0', '0', '0.1'])
        return rng.choice([str(rng.randint(-50, 50)), f'{rng.uniform(-1000, 1000):.3f}',
                           f'{rng.uniform(0, 1):.6f}'])
    if kind == 'numeric':
        return f'{rng.uniform(-9999, 9999):.{rng.randint(0, 3)}f}'
    if kind == 'bool':
        return rng.choice(['t', 'f'])
    if kind == 'text':
        return rng.choice(TEXTS) if rng.random() < 0.6 else \
            ''.join(rng.choice('abcxyz 019') for _ in range(rng.randint(1, 12)))
    if kind == 'bytea':
        return '\\x' + rng.randbytes(rng.choice([0, 1, 3, 8, 20])).hex()
    if kind == 'date':
        if edge:
            return rng.choice(['infinity', '-infinity', '4713-01-01 BC', '5874897-12-31',
                               '0001-01-01', '2000-02-29'])
        return f'{moment():%Y-%m-%d}'
    if kind == 'time':
        return rng.choice(['00:00:00', '24:00:00', f'{moment():%H:%M:%S}',
                           f'{moment():%H:%M:%S}.{rng.randrange(10**6):06}'])
    if kind in ('timestamp', 'timestamptz'):
        if edge:
            return rng.choice(['infinity', '-infinity', '4713-01-01 00:00:00 BC',
                               '294276-12-31 23:59:59.999999', '1999-12-31 23:59:59.5'])
        zone = rng.choice(['', '+00', '-05:30', '+09']) if kind == 'timestamptz' else ''
        return f'{moment():%Y-%m-%d %H:%M:%S}.{rng.randrange(10**6):06}{zone}'
    if kind == 'interval':
        return rng.choice([f'{rng.randint(-40, 40)} days',
                           f'{rng.randint(-30, 30)} mons {rng.randint(-40, 40)} days',
                           f'{rng.randint(-99, 99)}:{rng.randint(0, 59):02}:07.25',
                           '1 year 2 mons 3 days 04:05:06.789', '0'])
    return f'{rng.choice([0, 1, rng.getrandbits(128)]):032x}'  # uuid


def clustered(rng, name, row):
    """The value of the column name, one of the c*, in the row row."""
    if name == 'ci':
        return str(row // 50)
    if name == 'cd':
        return f'{datetime.date(2001, 1, 1) + datetime.timedelta(days=row // 50)}'
    if name == 'ct':
        return f'{row // 100:04}'
    # One kind in each sixth of the rows, so that no row group has all.
    special = ['NaN', 'Infinity', '-Infinity', 'NaN', None, None][6 * row // ROWS]
    if special and rng.random() < 0.02:
        return special
    return str(row / 8)


def quoted(value, sql_type):
    """value as a constant of sql_type: null if it is None."""
    if value is None:
        return f'null::{sql_type}'
    escaped = value.replace("'", "''")
    return f"'{escaped}'::{sql_type}"


def make_tables(rng, sessions):
    """Make t_row in each of sessions, (PostgreSQL, digres), and t_col in the
    second, each of the same rows; return the SQL that each of them ran."""
    ran = ([], [])

    def both(sql, which=(0, 1)):
        """Run sql on the servers of which, and keep it for the record."""
        for w in which:
            sessions[w].must(sql)
            ran[w].append(sql + ';\n')

    columns = ', '.join(f'{name} {sql}' for name, _, sql in COLUMNS)
    both(f'create table t_row (id int4 primary key, {columns})')
    both(f'create table t_col (id int4, {columns}) with (storage = columnar)', (1,))
    lows = [None] + [literal(rng, 'text') for _ in range(7)]
    for first in range(0, ROWS, 500):
        rows = []
        for row in range(first, first + 500):
            values = [str(row)]
            for name, kind, _ in COLUMNS:
                if name == 'k':
                    value = str(rng.randrange(12))
                elif name == 'g':
                    value = rng.choice(lows)
                elif name[0] == 'c':
                    value = clustered(rng, name, row)
                elif rng.random() < 0.06:
                    value = None
                else:
                    value = literal(rng, kind, name[0] == 'x')
                if name == 'm' and value is not None:
                    value += f'{rng.randrange(1000):03}' if '.' in value else ''
                if name == 'v' and value is not None:
                    value = value[:20]
                values.append('null' if value is None
                              else "'" + value.replace("'", "''") + "'")
            rows.append('(' + ', '.join(values) + ')')
        both(f'insert into t_row values {", ".join(rows)}')
    # The column store table has row groups with rows deleted and changed, and
    # rows that are in none yet.
    both('insert into t_col select * from t_row order by id', (1,))
    for table, which in (('t_row', (0, 1)), ('t_col', (1,))):
        both(f'delete from {table} where id % 37 = 5', which)
        both(f'update {table} set a = a + 1, g = null where id % 41 = 7', which)
    for table, which in (('t_row', (0, 1)), ('t_col', (1,))):
        both(f'analyze {table}', which)
    return ran


# ---- the queries ----

# What an expression of each type can be: {type} is an expression of a type,
# {type:c} a constant of it, and [a|b] one of a and b. Those after '!' fail
# for many values, and are in some of the queries only. A numeric is exact, as
# a quotient has other digits in digres, and would change what is made of it;
# a quotient is of the type numericq, which is only ever the whole expression.
# An interval's factors are those whose products are exact: on an ARM machine GCC
# fuses the multiply and the add of PostgreSQL's interval_mul(), and digres's
# build does not, so others differ by a microsecond.
OPERATORS = {
    'bool': '''
        ({int4} [<|<=|=|<>|>|>=] {int4}) ({int8} [<|<=|=|<>|>|>=] {int4})
        ({float8} [<|<=|=|<>|>|>=] {float8}) ({numeric} [<|=|>=] {numeric})
        ({float4} [<|=|>] {float4}) ({int2} [<|=|>] {int8})
        ({text} [<|<=|=|<>|>|>=] {text}) ({date} [<|=|>=] {date})
        ({timestamp} [<|=|>=] {timestamp}) ({timestamptz} [<|>] {timestamptz})
        ({interval} [<|=|>] {interval}) ({time} [<|=|>] {time})
        ({uuid} [<|=|>] {uuid}) ({bytea} [<|=|>] {bytea})
        ({bool} and {bool}) ({bool} or {bool}) (not {bool})
        ({int4} is null) ({text} is not null) ({bool} is not true)
        ({int4} is distinct from {int4}) ({text} is not distinct from {text})
        ({int4} [|not ]in ({int4:c}, {int4:c}, {int4:c}))
        ({int4} in ({int4:c}, null)) ({text} in ({text:c}, {text:c}))
        ({float8} between {float8:c} and {float8:c})
        ({date} [|not ]between {date:c} and {date:c})
        ({text} [like|not like|ilike] [''|'a%'|'%b%'|'_'|'%_c'|'x\\%%'])
        ({text} [~|!~|~*] ['^a'|'[0-9]+'|'b$'|'^.?$'])
        starts_with({text}, ['a'|'12'|''])
        ({date} [<|>] {timestamp})
        ({int4} = any (array[{int4:c}, {int4:c}]))''',
    'int2': '''
        (-{int2}) abs({int2}) ({int2} & {int2}) ({int2} % 7::int2)
        ! ({int2} [+|-|*] {int2}) ({int2} / {int2}) {int4}::int2 {float4}::int2''',
    'int4': '''
        ({int4} [+|-] {int4}) ({int2} [+|-|*] {int2}) ({int4} * [2|3|-1])
        ({int4} [/|%] [3|7|-5]) (-{int4}) abs({int4}) ({int4} [&|#] {int4})
        (~{int4}) ({int4} [<<|>>] [1|3]) length({text}) octet_length({text})
        ascii({text}) strpos({text}, ['a'|''|'b']) {bool}::int4 {int2}::int4
        sign({float8})::int4 length({bytea}) ({date} - {date})
        ! ({int4} [+|-|*] {int4}) ({int4} [/|%] {int4}) {int8}::int4
        {float8}::int4 {text}::int4 {numeric}::int4 get_byte({bytea}, [0|2])''',
    'int8': '''
        ({int8} [+|-] {int4}) ({int4}::int8 * {int4}) {int4}::int8 abs({int8})
        ({int8} [/|%] [3|-7]) ({int8} # {int8}) (-{int8})
        ! ({int8} [+|-|*] {int8}) ({int8} [/|%] {int8}) {float8}::int8
        {text}::int8 ''',
    'float4': '''
        {int4}::float4 (-{float4}) abs({float4}) {int2}::float4
        ! ({float4} [+|-|*|/] {float4}) {float8}::float4 {text}::float4''',
    'float8': '''
        ({float8} [+|-] {float8}) ({float8} * [2|0.5]::float8) {int4}::float8
        (-{float8}) abs({float8}) [floor|ceil|trunc|round|sign]({float8})
        {float4}::float8 ({float8} / 3) cbrt({float8}) atan({float8})
        date_part(['year'|'month'|'dow'|'epoch'|'week'], {timestamp})
        date_part(['hour'|'second'|'day'], {interval})
        degrees({float8}) {numeric}::float8 sqrt(abs({float8}))
        ! ({float8} [*|/] {float8}) [sqrt|ln|log|exp]({float8})
        power({float8}, [2|0.5|-1]) {text}::float8 [sin|cos|asin]({float8})''',
    'numeric': '''
        ({numeric} [+|-] {numeric}) (-{numeric}) abs({numeric})
        [floor|ceil|sign|trunc]({numeric}) round({numeric}, [0|1|2|-1])
        trunc({numeric}, [0|1|-2]) {int4}::numeric(14,2) ({numeric} * 2)
        ({numeric} % 7)
        ! ({numeric} % {numeric}) {text}::numeric(12,3) {float8}::numeric(12,3)
        {numeric}::numeric(6,2)''',
    'numericq': '''
        ({numeric} / [3|7|-0.9]) ({numeric} / {numeric}) ({int4}::numeric / 7)
        extract([year|month|epoch|second|julian] from {timestamp})
        extract([hour|epoch] from {interval})''',
    'text': '''
        ({text} || {text}) [upper|lower|initcap|reverse|md5]({text})
        [btrim|ltrim|rtrim]({text}) [left|right]({text}, [0|1|3|-2])
        substr({text}, [1|2|-1|40], [0|1|3]) substring({text} from [1|3])
        replace({text}, 'a', ['bb'|'']) [lpad|rpad]({text}, [0|5|9], ['*'|'ab'])
        repeat({text}, [0|2|-1]) translate({text}, 'abc', 'xy')
        split_part({text}, ['a'|' '], [1|2|-1]) {int4}::text {int8}::text
        {float8}::text {float4}::text {bool}::text {numeric}::text {date}::text
        {timestamp}::text {timestamptz}::text {interval}::text {time}::text
        {uuid}::text {bytea}::text {text}::varchar(3) {text}::char(4)
        concat({text}, {int4}, {bool}) concat_ws('-', {text}, {text})
        quote_literal({text}) to_hex({int4}) encode({bytea}, ['hex'|'base64'])
        to_char({timestamp}, ['YYYY-MM-DD HH24:MI:SS.US'|'Dy, DD Mon YY'|'IYYY-IW Q J'])
        to_char({int4}, ['999,999'|'S0000'|'FM9999PR'|'RN'])
        to_char({float8}, ['9999.99'|'FM0.000'])
        regexp_replace({text}, ['[a-c]+'|'^.'], ['<\\&>'|''][|, 'g'])
        ! substr({text}, [1|3], {int4}) chr({int4}) split_part({text}, 'a', {int4})
        split_part({text}, 'a', 0)''',
    'bytea': '''
        ({bytea} || {bytea}) substr({bytea}, [1|2], [0|3]) {text}::text::bytea
        sha256({bytea}) ! set_byte({bytea}, [0|1], 255) decode({text}, 'hex')''',
    'date': '''
        ({date} [+|-] [1|30|-7]) {timestamp}::date {timestamptz}::date
        ! ({date} + {int4}) {text}::date make_date(2000 + {int2}, [2|13], 29)''',
    'time': '''
        ({time} + {interval}) {timestamp}::time {interval}::time
        ! {text}::time''',
    'timestamp': '''
        ({timestamp} [+|-] {interval}) {date}::timestamp ({date} + {time})
        date_trunc(['hour'|'day'|'week'|'month'|'quarter'|'century'], {timestamp})
        ({timestamptz} at time zone ['UTC'|'Asia/Tokyo'|'America/New_York'])
        date_bin('15 minutes', {timestamp}, timestamp '2001-01-01')
        ! {text}::timestamp''',
    'timestamptz': '''
        ({timestamptz} [+|-] {interval}) {timestamp}::timestamptz
        ({timestamp} at time zone ['UTC'|'Europe/Paris'])
        date_trunc(['day'|'month'], {timestamptz})
        to_timestamp({int4}) ! {text}::timestamptz''',
    'interval': '''
        ({interval} [+|-] {interval}) (-{interval}) ({interval} * [2|0.5|-1.375])
        ({interval} / [3|7]) ({timestamp} - {timestamp}) {time}::interval
        [justify_hours|justify_days|justify_interval]({interval})
        age({timestamp}, {timestamp})
        ! ({interval} * ['NaN'|'Infinity'|'0'|'1e300'|'64.25']::float8)
        {text}::interval''',
    'uuid': '''{text}::uuid md5({text})::uuid''',
}
FUNCTIONS_OF_ALL = '''
    (case when {bool} then {T} else {T} end) (case when {bool} then {T} end)
    (case when {bool} then {T} when {bool} then {T} else {T} end)
    (case {int4} when {int4:c} then {T} when {int4:c} then {T} else {T} end)
    coalesce({T}, {T}) nullif({T}, {T}) [greatest|least]({T}, {T})'''


def split_forms(text):
    """The forms of text, which are apart by blanks outside brackets and
    quotes."""
    forms, depth, quote, form = [], 0, False, ''
    for c in text:
        if c == "'":
            quote = not quote
        depth += 0 if quote else (c in '([{') - (c in ')]}')
        if c.isspace() and depth == 0 and not quote:
            if form:
                forms.append(form)
            form = ''
        else:
            form += c
    return forms + [form] if form else forms


def parse_operators():
    """OPERATORS as a list of (form, whether it fails for many values) for
    each type."""
    out = {}
    for kind, text in OPERATORS.items():
        safe, _, failing = text.partition(' ! ')
        out[kind] = [(f, False) for f in split_forms(safe)]
        out[kind] += [(f, True) for f in split_forms(failing)]
        if kind != 'numericq':
            out[kind] += [(f.replace('{T}', f'{{{kind}}}'), False)
                          for f in split_forms(FUNCTIONS_OF_ALL)]
    return out


# A choice [a|b]. A bracket of SQL's own, as array[...] and '[0-9]', has no bar
# in it, and can be within an alternative.
CHOICE = re.compile(r'\[((?:[^][|]|\[[^][]*\])*\|(?:[^][]|\[[^][]*\])*)\]')

# A column of a query: its SQL, and what it is, for expected_cell(): 'quotient'
# if it is a numericq, 'key' if DISTINCT or GROUP BY made one of some rows, or
# None.
Item = collections.namedtuple('Item', 'sql role')
# A query: its SQL, with {t} in place of the table and, if it has one, {one}
# where a condition that names a row can be; and the Item of each column.
Query = collections.namedtuple('Query', 'sql items')


def select(items, rest, distinct=''):
    """The query of items, whose SQL after the select list is rest."""
    return Query(f'select {distinct}{", ".join(i.sql for i in items)}{rest}', items)


class Queries:
    """The queries of a seed."""

    def __init__(self, seed):
        """The queries of a seed."""
        self.seed = seed
        self.operators = parse_operators()

    def constant(self, kind):
        """A constant of the type kind."""
        rng = self.rng
        if rng.random() < 0.05:
            return f'null::{kind}'
        # The ends of numbers' ranges are for the queries that may fail.
        edge = self.failing and rng.random() < 0.2
        return quoted(literal(rng, kind, edge), kind)

    def expression(self, kind, depth):
        """An expression of the type kind, of at most depth operators within
        one another."""
        rng = self.rng
        leaf = depth <= 0 or rng.random() < 0.15
        if leaf and kind != 'numericq':
            columns = [] if self.constants else \
                [n for n, k, _ in COLUMNS if k == kind and (self.failing or n[0] != 'x')]
            if not columns or rng.random() < 0.2:
                return self.constant(kind)
            name = rng.choice(columns)
            return f'{name}::text' if SQL_TYPE[name].startswith('varchar') else name
        forms = [f for f, failing in self.operators[kind] if self.failing or not failing]
        return self.fill(rng.choice(forms), depth - 1)

    def fill(self, form, depth):
        """form with a choice made for each [a|b], and an expression for each
        {type}."""
        def choose(match):
            """One of the alternatives of a bracket."""
            return self.rng.choice(match[1].split('|'))

        def operand(match):
            """An expression, or a constant, of the type a brace names."""
            kind, _, constant = match[1].partition(':')
            return self.constant(kind) if constant else self.expression(kind, depth)

        form = CHOICE.sub(choose, form)
        return re.sub(r'\{([^}]*)\}', operand, form)

    def item(self, kinds, depth):
        """An expression of one of the types kinds as a column of a query."""
        kind = self.rng.choice(kinds)
        return Item(self.expression(kind, depth),
                    'quotient' if kind == 'numericq' else None)

    def guarded(self):
        """A CASE whose condition keeps its division from failing."""
        kind = self.rng.choice(['int4', 'int8', 'float8'])
        by = self.expression(kind, 1)
        return (f'(case when {by} <> 0 then {self.expression(kind, 1)} / {by} '
                f'else {self.constant(kind)} end)')

    def aggregate(self):
        """An aggregate. The sums of floats are of a column of small values, as
        rows that are added in another order give other digits."""
        rng = self.rng
        kind = rng.choice([k for k in OPERATORS if k != 'numericq'])
        # No interval: 1 month and 30 days are equal, and not alike.
        ordered = rng.choice(['int4', 'int8', 'float8', 'numeric', 'text', 'date',
                              'timestamp', 'time', 'timestamptz'])
        form = rng.choice([
            'count(*)', f'count({self.expression(kind, 2)})',
            f'count(distinct {self.expression(ordered, 1)})',
            f'min({self.expression(ordered, 2)})', f'max({self.expression(ordered, 2)})',
            f'sum({self.expression("int4", 2)})', f'sum({self.expression("int2", 1)})',
            f'sum({self.expression("int8", 1)})', f'sum({self.expression("numeric", 1)})',
            f'avg({self.expression("int4", 1)})', f'avg({self.expression("numeric", 1)})',
            '[sum|avg|stddev|var_pop]([f|r])', '[stddev|variance]([a|s|n])',
            f'[bool_and|bool_or]({self.expression("bool", 2)})',
            f'[bit_and|bit_or|bit_xor]({self.expression("int4", 1)})',
            f"string_agg({self.expression('text', 1)}, ',' order by id)"])
        if rng.random() < 0.15:
            form += f' filter (where {self.expression("bool", 1)})'
        return self.fill(form, 0) if form.startswith('[') else form

    def filter(self):
        """A filter that a scan can test on its own: a column with a constant,
        often one that the column has."""
        rng = self.rng

        def value(name, kind, sql):
            """A constant to compare the column name with."""
            if name[0] == 'c' and rng.random() < 0.9:
                return quoted(clustered(rng, name, rng.randrange(ROWS)), sql)
            return quoted(literal(rng, kind, name[0] == 'x'), sql)

        columns = [c for c in COLUMNS if c[0][0] == 'c' or rng.random() < 0.2]
        column = name, kind, sql = rng.choice(columns)
        if kind == 'bool':
            return rng.choice([name, f'not {name}', f'{name} is null'])
        form = rng.randrange(10)
        if form == 0:
            return f'{name} is {rng.choice(["", "not "])}null'
        if form == 1:
            values = ', '.join(value(*column) for _ in range(rng.randint(2, 6)))
            return f'{name} {rng.choice(["", "not "])}in ({values})'
        if form == 2:
            return f'{name} between {value(*column)} and {value(*column)}'
        return f'{name} {rng.choice(["<", "<=", "=", "=", "<>", ">", ">="])} {value(*column)}'

    def plain(self):
        """A query of the shape that fx runs on a column store table: filters,
        and aggregates of columns, by columns or not. An aggregate or a key can
        be there twice."""
        rng = self.rng
        where = ' and '.join(self.filter() for _ in range(rng.choice([1, 1, 2, 3])))
        where = f' where {where}' if rng.random() < 0.85 else ''
        columns = ['a', 's', 'k', 'ci', 'n', 'm', 'b', 'id']
        aggregates = ['count(*)'] + [
            f'{rng.choice(["sum", "min", "max", "avg", "count"])}({rng.choice(columns)})'
            for _ in range(2)]
        chosen = [Item(rng.choice(aggregates), None) for _ in range(rng.randint(1, 4))]
        if rng.random() < 0.4:
            return select(chosen, f' from {{t}}{where}{{one}}')
        keys = rng.choice([['k'], ['g'], ['ci'], ['cd'], ['ct'], ['k', 'g'], ['k', 'k']])
        return select([Item(key, 'key') for key in keys] + chosen,
                      f' from {{t}}{where}{{one}} group by {", ".join(sorted(set(keys)))} '
                      f'order by {", ".join(keys)}')

    def query(self, number):
        """Query number, as a Query."""
        rng = self.rng = random.Random(f'{self.seed}:{number}')
        self.failing = rng.random() < 0.35
        self.constants = False
        kinds = list(OPERATORS)
        where = ''
        if rng.random() < 0.5:
            where = f' where {self.expression("bool", rng.choice([1, 1, 2]))}'
        table = f' from {{t}}{where}{{one}}'
        shape = rng.randrange(26)
        if shape > 22:
            return self.plain()
        if shape > 19:
            return select([Item(name, None) for name in ('id', 'ci', 'cf')],
                          f' from {{t}} where {self.filter()}{{one}} order by id')
        if shape == 0:
            self.constants = True
            return select([self.item(kinds, 2)], '')
        if shape < 11:
            items = [Item(self.guarded(), None) if rng.random() < 0.08 else
                     self.item(kinds, rng.choice([1, 2, 2, 3]))
                     for _ in range(rng.choice([1, 1, 2]))]
            return select([Item('id', None)] + items, f'{table} order by id')
        if shape < 13:
            kind = rng.choice([k for k in kinds if k not in ('numericq', 'interval')])
            return select([Item(self.expression(kind, 2), 'key')], f'{table} order by 1',
                          'distinct ')
        aggregates = [Item(self.aggregate(), None) for _ in range(rng.choice([1, 2]))]
        if shape < 16:
            return select(aggregates, table)
        key = rng.choice(['k', 'g', 'o', 'k % 3', 'lower(g)', 'date_trunc(\'year\', p)',
                          'a / 20', self.expression(rng.choice(['bool', 'int2']), 1)])
        return select([Item(key, 'key')] + aggregates, f'{table} group by 1 order by 1')


# ---- the comparison ----

NUMERIC, FLOAT4, FLOAT8 = 1700, 700, 701

# The aggregates of which digres computes other digits. An aggregate is the
# whole of its column, so each of these is matched at the column's start.
DEVIATION = re.compile(r'(stddev|variance|var_pop)\(')
FLOAT_SUM = re.compile(r'(sum|avg|stddev|var_pop)\([fr]\)')


def expected_cell(name, kind, item, want, got):
    """Why the values want and got of the column item, of the type whose oid is
    kind, may differ in the comparison name, or None."""
    if want is None or got is None:
        return None
    # One of some values that are equal, and may not be alike: 0 and -0, or 1.5
    # and 1.50.
    one_of_equal = item.role == 'key' or item.sql.startswith(('min(', 'max('))
    deviation = DEVIATION.match(item.sql)
    if deviation and (want[0] == '-' or got[0] == '-'):
        return None
    if kind == NUMERIC:
        try:
            w, g = decimal.Decimal(want), decimal.Decimal(got)
        except decimal.InvalidOperation:
            return None
        if not (w.is_finite() and g.is_finite()):
            return None
        if w == g and one_of_equal:
            return 'one of some equal values'
        # The square of a value of the column n is at most 1e8, of whose sum a
        # double loses some 1e-8: of a variance, or of the square of a stddev.
        if deviation and (
                abs(w - g) <= max(abs(w) * decimal.Decimal('1e-9'), decimal.Decimal('1e-6'))
                or deviation[1] == 'stddev'
                and abs(w * w - g * g) <= decimal.Decimal('1e-6')):
            return 'a deviation of numerics is computed in double (DECIMAL.md section 2.6)'
        # At most 17 digits, and 17 places.
        quotient = item.role == 'quotient' or item.sql.startswith('avg(')
        if name == 'pg' and quotient and abs(w - g) <= max(
                abs(w) * decimal.Decimal('1e-15'), decimal.Decimal('1e-17')):
            return 'a quotient of numerics has other digits (DECIMAL.md section 2.5)'
    if kind in (FLOAT4, FLOAT8):
        if float(want) == float(got) and one_of_equal:
            return 'one of some equal values'
        # Of at most ROWS values of less than 1,000, which can cancel out.
        relative, absolute = (1e-5, 0.1) if kind == FLOAT4 else (1e-11, 1e-7)
        if FLOAT_SUM.match(item.sql) and math.isclose(
                float(want), float(got), rel_tol=relative, abs_tol=absolute):
            return 'a sum of floats is rounded at other places'
    return None


def expected_error(want, got):
    """Why got, digres's answer, may be an error where want, PostgreSQL's, is
    none or another, or None."""
    if got[0] != 'error':
        return None
    _, code, message = got
    if code == '0A000' and re.search('cannot convert (NaN|infinity) to numeric', message) \
            or code == '22P02' and re.search(r'type numeric: "\s*[-+]?(NaN|inf)', message, re.I):
        return 'a numeric has no NaN and no infinity (UNSUPPORTED.md section 5)'
    if code == '22003' and 'numeric field overflow' in message and want[0] == 'rows':
        return 'a numeric has at most 17 or 36 digits (UNSUPPORTED.md section 5)'
    return None


def compare(name, items, want, got):
    """How the answers want and got of a query of items differ: None if they do
    not, else (what, the reason if it is by design, or None). name is pg or
    store: of two stores no error is expected to differ."""
    if want[0] != got[0] or want[0] == 'error':
        if want[:2] == got[:2]:
            return None
        names = [f'error {a[1]}' if a[0] == 'error' else 'rows' for a in (want, got)]
        return f'{names[0]} against {names[1]}', \
            expected_error(want, got) if name == 'pg' else None
    if want[1] != got[1]:
        return f'types {want[1]} against {got[1]}', None
    if len(want[2]) != len(got[2]):
        return f'{len(want[2])} rows against {len(got[2])}', None
    found = None
    for w_row, g_row in zip(want[2], got[2]):
        for item, kind, w, g in zip(items, want[1], w_row, g_row):
            if w == g:
                continue
            reason = expected_cell(name, kind, item, w, g)
            if reason is None:
                return f'{w!r} against {g!r}, in the row of {w_row[0]}', None
            found = f'{w!r} against {g!r}', reason
    return found


def brief(answer):
    """An answer as a line or a few."""
    if answer[0] == 'error':
        return f'ERROR {answer[1]} {answer[2].splitlines()[0]}'
    return f'{len(answer[2])} rows: ' + ' '.join(str(r) for r in answer[2][:3])[:600]


class Run:
    """The queries of a run, on three tables, and what was found."""

    def __init__(self, args, pg, dg, work):
        """Open the record of a run in work."""
        self.pg, self.dg = pg, dg
        self.queries = Queries(args.seed)
        self.args = args
        self.expected = collections.Counter()
        self.unexpected = self.errors = self.nonempty = 0
        self.files = {name: open(f'{work}/{name}', 'w')
                      for name in ('queries.sql', 'differences', 'expected')}

    def check(self, number, query, one=''):
        """Compare the answers of query for the rows that one names; return
        whether it is an error on each."""
        sql = query.sql
        row_sql = sql.replace('{t}', 't_row').replace('{one}', one)
        col_sql = sql.replace('{t}', 't_col').replace('{one}', one)
        try:
            pg, row, col = (self.pg.run(row_sql), self.dg.run(row_sql), self.dg.run(col_sql))
        except Gone:
            self.unexpected += 1
            text = f'-- {number}: a server ended, on t_row or t_col\n{row_sql};\n'
            self.files['differences'].write(text)
            print(text, flush=True)
            raise
        errors = [a[0] for a in (pg, row, col)].count('error')
        self.nonempty += pg[0] == 'rows' and len(pg[2]) > 0 and not one
        self.errors += errors == 3 and not one
        for name, want, got in (('pg', pg, row), ('store', row, col)):
            found = compare(name, query.items, want, got)
            # Class 42: a syntax error, or no such column, operator or type.
            # digres says the same, and the query would test nothing.
            if name == 'pg' and pg[0] == 'error' and pg[1].startswith('42'):
                found = 'not a valid query', None
            # Which of two errors a query of many rows meets first is not set.
            elif found is None or (errors == 3 and '{t}' in sql and not one):
                continue
            what, reason = found
            text = (f'-- {number} {name}: {what}\n{row_sql};\n-- PostgreSQL: {brief(pg)}\n'
                    f'-- row store: {brief(row)}\n-- column store: {brief(col)}\n')
            if reason is None:
                self.unexpected += 1
                self.files['differences'].write(text + '\n')
                print(text, flush=True)
            else:
                self.expected[reason] += 1
                self.files['expected'].write(f'-- {reason}\n{text}\n')
        return errors == 3

    def all(self):
        """Run the queries."""
        numbers = [self.args.only] if self.args.only is not None else range(self.args.count)
        for number in numbers:
            query = self.queries.query(number)
            sql = query.sql
            self.files['queries.sql'].write(
                f'-- {number}\n{sql.replace("{t}", "t_row").replace("{one}", "")};\n')
            self.files['queries.sql'].flush()
            if self.check(number, query) and '{one}' in sql:
                rng = random.Random(f'{self.args.seed}:{number}:rows')
                for _ in range(SINGLE_ROWS):
                    word = ' and' if ' where ' in sql.split('{t}')[1] else ' where'
                    self.check(number, query, f'{word} id = {rng.randrange(ROWS)}')
        for f in self.files.values():
            f.close()


def main():
    """Parse the arguments, run, and report."""
    parser = argparse.ArgumentParser(usage=__doc__.split('\n\n')[1])
    parser.add_argument('--seed', default=os.environ.get('SQLDIFF_SEED')
                        or f'{datetime.date.today():%Y%m%d}')
    parser.add_argument('--count', type=int, default=4000)
    parser.add_argument('--only', type=int)
    args = parser.parse_args()
    os.chdir(os.path.dirname(os.path.abspath(__file__)) + '/..')
    work = os.path.abspath(os.environ.get('SQLDIFF_WORK', 'build/test/sqldiff'))
    install = os.path.abspath(os.environ.get('PG18', '../ext/pg18.6/install'))
    if not os.access(f'{install}/bin/postgres', os.X_OK):
        print(f'sqldiff: SKIPPED (no PostgreSQL 18 in {install}; set PG18)')
        return 0
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    print(f'sqldiff: seed {args.seed}, {args.count} queries', flush=True)
    with open(f'{work}/seed', 'w') as f:
        f.write(f'--seed {args.seed} --count {args.count}\n')
    libpq = load_libpq(f'{install}/lib/libpq.so')
    ports = [subprocess.run([sys.executable, 'test/free_port.py', str(n)], check=True,
                            capture_output=True, text=True).stdout.strip() for n in (0, 1)]
    digres = os.environ.get('DIGRES', 'build/digres')
    start = time.time()
    servers = []
    # 1. The sockets are in /tmp, for a short path; the data is not.
    with tempfile.TemporaryDirectory(prefix='sqldiff-', dir='/tmp') as socket_dir:
        try:
            for name, initdb, command, port in (
                    # The locale of digres: the order of bytes, and ASCII's cases.
                    ('postgresql', [f'{install}/bin/initdb', '-A', 'trust', '--no-sync',
                                    '-E', 'UTF8', '--locale=C', '-D'],
                     [f'{install}/bin/postgres', '-c', 'listen_addresses=',
                      '-c', 'fsync=off'], ports[0]),
                    ('digres', ['build/digres', '--init'], [digres], ports[1])):
                servers.append(Server(name, initdb, command, work, socket_dir, port, libpq))
            pg, dg = (s.session for s in servers)
            ran = make_tables(random.Random(f'{args.seed}:tables'), (pg, dg))
            for name, sql in zip(('setup.sql', 'digres.sql'), ran):
                with open(f'{work}/{name}', 'w') as f:
                    f.writelines(sql)
            # 2. to 5.
            run = Run(args, pg, dg, work)
            try:
                run.all()
            except Gone:
                pass  # reported, and the end of the run
        finally:
            well = [s.stop() for s in servers]
    # 6.
    for reason, n in run.expected.most_common():
        print(f'sqldiff: {n} expected: {reason}')
    print(f'sqldiff: {run.nonempty} queries gave rows, {run.errors} the same kind of '
          f'answer, an error, on each; {time.time() - start:.0f} s')
    if run.unexpected == 0 and all(well):
        print(f'sqldiff: PASSED (seed {args.seed})')
        return 0
    why = f'{run.unexpected} differences' if run.unexpected else 'a server did not stop well'
    print(f'sqldiff: FAILED ({why}; see {work})\n'
          f'  again: dg/test/sqldiff.py --seed {args.seed} [--only NUMBER]')
    return 1


if __name__ == '__main__':
    sys.exit(main())
