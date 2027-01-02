#!/usr/bin/env python3
# Copyright (c) 2027 CK Tan
# SPDX-License-Identifier: MIT

"""sqldiff_test.py -- check that sqldiff.py finds what it is to find. It starts
no server: a test gives the answers that the three tables would.
"""

import contextlib
import io
import os
import re
import sys
import tempfile
import types
import unittest

sys.dont_write_bytecode = True
import sqldiff  # noqa: E402  (after the line above)

SEED = '20270102'
COUNT = 3000  # queries; the faults that these tests are for were in 1 of 150


class Session:
    """A session that answers a query with what a function of its SQL says."""

    def __init__(self, answer):
        """Answer with answer(sql)."""
        self.run = answer


def differences(queries, pg, row, col):
    """How many differences a run of queries finds, if PostgreSQL, the row
    store and the column store answer with pg, row and col, each a function of
    the SQL."""
    def dg(sql):
        """digres's answer, of the table that sql names."""
        return (col if 't_col' in sql else row)(sql)

    args = types.SimpleNamespace(seed=SEED, only=None, count=len(queries))
    with tempfile.TemporaryDirectory() as work, \
            contextlib.redirect_stdout(io.StringIO()):
        run = sqldiff.Run(args, Session(pg), Session(dg), work)
        run.queries = types.SimpleNamespace(query=lambda number: queries[number])
        run.all()
    return run.unexpected


def one_row(types_, *values):
    """The function that answers each query with one row of values."""
    return lambda sql: ('rows', list(types_), [values])


class SqldiffTest(unittest.TestCase):
    """The tests."""

    def found(self, columns, types_, want, got):
        """Whether the run finds a difference if the column store has the row
        got where the others have want, of a query of columns."""
        query = sqldiff.select([sqldiff.Item(c, None) for c in columns],
                               ' from {t}{one}')
        same, other = one_row(types_, *want), one_row(types_, *got)
        self.assertEqual(differences([query], same, same, same), 0)
        return differences([query], same, same, other) > 0

    def test_tolerance_of_one_column(self):
        """A column's tolerance hides no wrong value of the column beside it
        (issue 8.20).
        1. Give a deviation and a sum of floats other last digits: expected.
        2. Give the maximum beside each a wrong sign, or a wrong digit.
        3. Give the deviation itself a wrong sign, one near 0 too."""
        numeric, float8 = sqldiff.NUMERIC, sqldiff.FLOAT8
        pair = ['max(n)', 'stddev(n) filter (where (a < 3))'], [numeric, numeric]
        want = '9946.640', '5012.25'
        # 1.
        self.assertFalse(self.found(*pair, want, ('9946.640', '5012.2500000001')))
        floats = ['max(f)', 'sum(f)'], [float8, float8]
        self.assertFalse(self.found(*floats, ('1.5', '2.5'), ('1.5', '2.50000005')))
        # 2.
        self.assertTrue(self.found(*pair, want, ('-9946.640', '5012.25')))
        self.assertTrue(self.found(*pair, want, ('9946.6400001', '5012.25')))
        self.assertTrue(self.found(*floats, ('1.5', '2.5'), ('1.50000005', '2.5')))
        self.assertTrue(self.found(['sum(n) filter (where (stddev(a) > 0))'], [numeric],
                                   ['5.0'], ['-5.0']))
        # 3.
        self.assertTrue(self.found(*pair, want, ('9946.640', '-5012.25')))
        self.assertTrue(self.found(*pair, ('1', '0'), ('1', '-0.0000000001')))
        self.assertTrue(self.found(['var_pop(f)'], [float8], ['0'], ['-1e-12']))

    def test_sqlstate_of_every_shape(self):
        """An SQLSTATE that only the column store has is found in a query of
        any shape (issue 8.21).
        1. Let each query fail on all three, with one SQLSTATE: no difference.
        2. Let the column store give another: each query of a table finds it."""
        queries = sqldiff.Queries(SEED)
        shapes = [q for q in map(queries.query, range(COUNT)) if '{t}' in q.sql]
        for word in ('select distinct ', 'select count(*)', ' group by 1 ', 'select id, '):
            self.assertTrue(any(word in q.sql for q in shapes), word)

        def error(code):
            """The function that answers each query with the SQLSTATE code."""
            return lambda sql: ('error', code, 'ERROR:  no')

        # 1.
        self.assertEqual(differences(shapes, *[error('22023')] * 3), 0)
        # 2.
        for query in shapes:
            self.assertGreater(
                differences([query], error('22023'), error('22023'), error('22012')),
                0, query.sql)

    def test_row_condition(self):
        """The condition that names a row is in the WHERE clause.
        1. Let a query with a WHERE clause, and one with none, fail.
        2. Look at the SQL of the runs that name a row."""
        item = [sqldiff.Item("count(*) filter (where o)", None)]
        for where, word in (('', 'where'), (' where (a < 3)', 'and')):
            seen = []
            query = sqldiff.select(item, f' from {{t}}{where}{{one}} group by 1')
            fail = lambda sql: seen.append(sql) or ('error', '22012', 'ERROR:  no')
            self.assertEqual(differences([query], fail, fail, fail), 0)
            named = [s for s in seen if re.search(
                rf'from t_(row|col){re.escape(where)} {word} id = \d+ group by 1$', s)]
            self.assertEqual(len(named), 3 * sqldiff.SINGLE_ROWS)

    def test_choices_are_made(self):
        """No query keeps a choice [a|b] or lacks an operand (issue 8.22).
        1. Look at what is outside the quotes of each query: a bracket is one
           of array[], and a pattern follows each LIKE.
        2. Look for each pattern with a bracket in it, and the empty one."""
        queries = sqldiff.Queries(SEED)
        every = [queries.query(n).sql for n in range(COUNT)]
        # 1.
        for sql in every:
            bare = re.sub(r"'(?:[^']|'')*'", "''", sql)
            self.assertIsNone(re.search(r'(?<!array)\[', bare), sql)
            self.assertIsNone(re.search(r'like +\)', bare), sql)
        # 2.
        for part in ("'[a-c]+', ", "'^.', ", "'[0-9]+')", "like '')"):
            self.assertTrue(any(part in sql for sql in every), part)

    def test_invalid_query(self):
        """A query that PostgreSQL cannot parse fails the run (issue 8.22), also
        if digres refuses it in the same way."""
        query = sqldiff.select([sqldiff.Item('a ilike ', None)], ' from {t}{one}')
        bad = lambda sql: ('error', '42601', 'ERROR:  syntax error')
        self.assertGreater(differences([query], bad, bad, bad), 0)


if __name__ == '__main__':
    os.chdir(os.path.dirname(os.path.abspath(__file__)))
    unittest.main()
