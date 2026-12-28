#!/usr/bin/env python3
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

"""judge.py -- say whether a gate run is a slowdown.

    judge.py RUNS LIMITS [HISTORY DATE COMMIT MACHINE]
    judge.py --pg RUNS [HISTORY DATE COMMIT MACHINE]

RUNS has a line a measurement: round, side (base or new), case,
clients, tps. LIMITS has case, clients and the largest drop allowed,
as a fraction. The exit status is 0 if no case is slower than its
limit allows, 1 if one is, and 2 if RUNS is not whole. With --pg, the
sides are pg and new, and no case fails.
"""

import collections
import statistics
import sys

DEFAULT_LIMIT = 0.07


def read_runs(path):
    """{(case, clients): {round: {side: tps}}}, in the file's order."""
    runs = collections.OrderedDict()
    with open(path) as f:
        for line in f:
            rnd, side, case, clients, tps = line.split()
            runs.setdefault((case, clients), {}).setdefault(
                rnd, {})[side] = float(tps)
    return runs


def against_pg(runs):
    """A row a case: case, clients, PostgreSQL's and digres's median
    tps, and the median of each round's digres/PostgreSQL."""
    rows = []
    for key, rounds in runs.items():
        if any(set(r) != {'pg', 'new'} for r in rounds.values()):
            raise ValueError('%s %s: a round lacks a side' % key)
        rows.append((*key,
                     statistics.median(r['pg'] for r in rounds.values()),
                     statistics.median(r['new'] for r in rounds.values()),
                     statistics.median(r['new'] / r['pg']
                                       for r in rounds.values())))
    return rows


def main_pg(argv):
    """Print digres against PostgreSQL, and append both to the history."""
    try:
        rows = against_pg(read_runs(argv[0]))
        if not rows:
            raise ValueError('no measurement')
    except (OSError, ValueError, ZeroDivisionError) as e:
        print('judge: %s' % e, file=sys.stderr)
        return 2
    print('%-8s %7s %9s %9s %7s' %
          ('case', 'clients', 'pg', 'digres', 'dg/pg'))
    for case, clients, pg, new, ratio in rows:
        print('%-8s %7s %9.0f %9.0f %6.0f%%' %
              (case, clients, pg, new, ratio * 100))
    if len(argv) > 1:
        history, date, commit, machine = argv[1:5]
        with open(history, 'a') as f:
            for case, clients, pg, new, ratio in rows:
                for suite, tps, note in (('full', new, '%.0f%% of pg' %
                                          (ratio * 100)),
                                         ('full-pg', pg, '-')):
                    f.write('\t'.join([date, commit, machine, suite, case,
                                       clients, '%.0f' % tps, note]) + '\n')
    return 0


def read_limits(path):
    """{(case, clients): fraction}."""
    limits = {}
    with open(path) as f:
        for line in f:
            if line.strip() and not line.startswith('#'):
                case, clients, limit = line.split()
                limits[case, clients] = float(limit)
    return limits


def judge(runs, limits):
    """A row a case: case, clients, base and new median tps, the median
    of each round's new/base, the limit, and whether it is slower.

    The ratio is taken within a round, so a change of the machine
    between rounds cancels."""
    rows = []
    for key, rounds in runs.items():
        if any(set(r) != {'base', 'new'} for r in rounds.values()):
            raise ValueError('%s %s: a round lacks a side' % key)
        base = statistics.median(r['base'] for r in rounds.values())
        new = statistics.median(r['new'] for r in rounds.values())
        ratio = statistics.median(r['new'] / r['base']
                                  for r in rounds.values())
        limit = limits.get(key, DEFAULT_LIMIT)
        rows.append((*key, base, new, ratio, limit, ratio < 1 - limit))
    return rows


def main(argv):
    """Print the table, append to the history, and give the status."""
    if argv[1:2] == ['--pg']:
        return main_pg(argv[2:])
    try:
        rows = judge(read_runs(argv[1]), read_limits(argv[2]))
        if not rows:
            raise ValueError('no measurement')
    except (OSError, ValueError, ZeroDivisionError) as e:
        print('judge: %s' % e, file=sys.stderr)
        return 2
    print('%-8s %7s %9s %9s %8s %7s' %
          ('case', 'clients', 'base', 'new', 'change', 'limit'))
    for case, clients, base, new, ratio, limit, slow in rows:
        print('%-8s %7s %9.0f %9.0f %+7.1f%% %6.0f%%%s' %
              (case, clients, base, new, (ratio - 1) * 100, -limit * 100,
               '  SLOWER' if slow else ''))
    failed = any(r[-1] for r in rows)
    if len(argv) > 3:
        history, date, commit, machine = argv[3:7]
        with open(history, 'a') as f:
            for case, clients, _, new, _, _, slow in rows:
                f.write('\t'.join([date, commit, machine, 'gate', case,
                                   clients, '%.0f' % new,
                                   'slower' if slow else 'ok']) + '\n')
    print('gate: %s' % ('FAILED' if failed else 'PASSED'))
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
