# AA_REPORT: review of `aa/`

This is what is left of a review of the roles and privileges
library. The review was made at `aa62cf48`, on 2026-12-31. It was
checked again at `0cae2f5b`, on 2027-01-01.

Its bugs are fixed or settled, and are no longer listed here:
issues 1.87, 1.96, 1.112, 1.118 and 2.31 in
[`ISSUE.md`](ISSUE.md). The whole review is this file at
`ac81788c`.

## 1. Result

The library is in good condition. The checks of the privileges
follow PostgreSQL's, and the commit protocol fails towards fewer
privileges. The tests cover a crash between the two commits. No
wrong grant was found.

## 2. What is open

[`ISSUE.md`](ISSUE.md) has the details, and what closes each.

| Finding | Severity | Issue |
|---|---|---|
| No test has many sessions that write at once, and only one call of sm can be made to fail | P3 | 8.15 |
| The interface is easy to misuse in seven places | P3 | 7.21 |
| A `CREATE TABLE` empties every session's caches, and two lookups walk every role or membership | P3 | 2.49 |
| `aa.h` does not say what must follow `aa_commit()`, nor what a host does after a conflict | P3 | 6.10 |

## 3. What to do first

1. Add the test of many sessions that write at once (8.15). The
   commit order, the epochs and the conflicts are the hard part
   of aa.
2. Write the two comments in `aa.h` (6.10).
3. Leave the interface (7.21) until a change needs it.
