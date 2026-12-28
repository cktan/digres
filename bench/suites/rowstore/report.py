#!/usr/bin/env python3
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT
"""Print the median of the rounds of each case in results.tsv."""
import collections
import statistics
import sys


def main(path):
    """Read the runs of path and print one Markdown row per case."""
    runs = collections.defaultdict(list)
    for line in open(path):
        f = line.split('\t')
        group, work, clients, system = f[0], f[1], int(f[2]), f[3]
        runs[(group, work, clients), system].append(
            [float(x) for x in f[5:9]])
    print('| group | workload | clients | dg tps | pg tps | dg/pg '
          '| dg p50/p99 ms | pg p50/p99 ms | dg KB/txn | pg KB/txn |')
    print('| --- | --- | --: | --: | --: | --: | --: | --: | --: | --: |')
    for case in dict.fromkeys(k for k, _ in runs):
        med = {}
        for system in ('dg', 'pg'):
            rows = runs.get((case, system))
            if rows:
                med[system] = [statistics.median(c) for c in zip(*rows)]
        cell = {s: ('%.0f' % m[0], '%.2f / %.2f' % (m[1], m[2]),
                    '%.1f' % m[3]) for s, m in med.items()}
        none = ('-', '-', '-')
        dg, pg = cell.get('dg', none), cell.get('pg', none)
        ratio = ('%.2f' % (med['dg'][0] / med['pg'][0])
                 if len(med) == 2 else '-')
        print('| %s | %s | %d | %s | %s | %s | %s | %s | %s | %s |'
              % (*case, dg[0], pg[0], ratio, dg[1], pg[1], dg[2], pg[2]))


if __name__ == '__main__':
    main(sys.argv[1])
