#!/usr/bin/env python3
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

"""graph.py -- draw samples.csv of a memory/run.sh run: memory.svg, and
counts.svg, the open file descriptors and the threads.

    memory/graph.py DIR TITLE

1. Read the samples.
2. Print the memory and the counts at each tenth of the run, and the
   memory's slope in the second half, by least squares.
3. Add the memory at the start, the middle and the end, the slope, and the
   least descriptors and threads of the first and the last quarter to
   DIR/line. The least, as RocksDB opens and closes files all the time.
4. Draw the memory: all of it (PSS), and its anonymous part. Their
   distance is the program file and its libraries.
5. Draw the counts.
"""
import csv
import os
import sys

W, H = 760, 380
LEFT, RIGHT, TOP, BOTTOM = 64, 24, 64, 44
INK, MUTED, GRID = "#191919", "#666666", "#e6e6e6"
# Each graph: its lines (column, name, color), and the unit of a column.
MEMORY = [("pss_kb", "all memory (PSS)", "#257de0"),
          ("anon_kb", "anonymous: heap, buffer pool, stacks", "#f47230")]
COUNTS = [("fds", "open file descriptors", "#257de0"),
          ("threads", "threads", "#f47230")]


def slope(xs, ys):
    """Least-squares slope of ys over xs."""
    mx, my = sum(xs) / len(xs), sum(ys) / len(ys)
    den = sum((x - mx) ** 2 for x in xs)
    return sum((x - mx) * (y - my) for x, y in zip(xs, ys)) / den


def step(top):
    """A round distance between about five ticks up to top."""
    s = 1
    while True:
        for k in (1, 2, 5):
            if s * k * 5 >= top:
                return s * k
        s *= 10


def draw(rows, title, series, unit, label):
    """A graph of series, each value over unit, as the text of an SVG file."""
    tmax = rows[-1]["t"] / 60
    top = max(r[s[0]] for r in rows for s in series) / unit
    ys = step(top)
    ymax = ys * (int(top / ys) + 1)

    def x(minute):
        return LEFT + minute / tmax * (W - LEFT - RIGHT)

    def y(mb):
        return H - BOTTOM - mb / ymax * (H - TOP - BOTTOM)

    out = [f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {W} {H}" '
           f'font-family="sans-serif" font-size="12" fill="{MUTED}">',
           f'<rect width="{W}" height="{H}" fill="#ffffff"/>',
           f'<text x="{LEFT}" y="22" font-size="15" fill="{INK}">'
           f'{title}</text>']
    for i, (_, name, color) in enumerate(series):
        lx = LEFT + i * 170
        out.append(f'<path d="M{lx} 42h18" stroke="{color}" '
                   f'stroke-width="2"/><text x="{lx + 24}" y="46">'
                   f'{name}</text>')
    v = 0
    while v <= ymax:
        out.append(f'<path d="M{LEFT} {y(v):.1f}H{W - RIGHT}" '
                   f'stroke="{GRID}"/><text x="{LEFT - 8}" '
                   f'y="{y(v) + 4:.1f}" text-anchor="end">{v:,}</text>')
        v += ys
    out.append(f'<text x="{LEFT - 8}" y="{TOP - 10}" '
               f'text-anchor="end">{label}</text>')
    m = 0
    while m <= tmax:
        out.append(f'<text x="{x(m):.1f}" y="{H - BOTTOM + 18}" '
                   f'text-anchor="middle">{m:g}</text>')
        m += max(1, step(tmax) if tmax > 12 else 1) if tmax > 2 else 0.5
    out.append(f'<text x="{(LEFT + W - RIGHT) / 2}" y="{H - 8}" '
               f'text-anchor="middle">minutes</text>')
    for key, _, color in series:
        pts = " ".join(f'{x(r["t"] / 60):.1f},{y(r[key] / unit):.1f}'
                       for r in rows)
        out.append(f'<polyline points="{pts}" fill="none" stroke="{color}" '
                   f'stroke-width="2" stroke-linejoin="round" '
                   f'stroke-linecap="round"/>')
    return "\n".join(out + ["</svg>", ""])


def main():
    """Print the figures, and write the graph."""
    work, title = sys.argv[1], sys.argv[2]
    with open(os.path.join(work, "samples.csv")) as f:
        rows = [{k: float(v) for k, v in r.items()}
                for r in csv.DictReader(f)]
    print("| minute | PSS MB | anonymous MB | threads | files |")
    print("|--:|--:|--:|--:|--:|")
    for i in range(11):
        r = rows[min(len(rows) - 1, i * len(rows) // 10)]
        print(f'| {r["t"] / 60:.1f} | {r["pss_kb"] / 1024:.1f} | '
              f'{r["anon_kb"] / 1024:.1f} | {r["threads"]:.0f} | '
              f'{r["fds"]:.0f} |')
    half = rows[len(rows) // 2:]
    k = slope([r["t"] / 60 for r in half], [r["anon_kb"] for r in half])
    print(f"slope of the second half, anonymous: {k:+.1f} KB a minute")
    # The end of run.sh's line for history.tsv.
    mb = [rows[i]["pss_kb"] / 1024 for i in (0, len(rows) // 2, -1)]
    n = max(1, len(rows) // 4)
    low = [min(r[c] for r in part) for c in ("fds", "threads")
           for part in (rows[:n], rows[-n:])]
    with open(os.path.join(work, "line"), "a") as f:
        f.write("\t".join([f"{v:.1f}" for v in mb + [k]] +
                          [f"{v:.0f}" for v in low]) + "\n")
    for name, args in (("memory", (MEMORY, 1024, "MB")),
                       ("counts", (COUNTS, 1, "count"))):
        with open(os.path.join(work, name + ".svg"), "w") as f:
            f.write(draw(rows, title, *args))


if __name__ == "__main__":
    main()
