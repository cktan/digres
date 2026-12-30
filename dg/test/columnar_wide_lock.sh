# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that two sessions that write and lock one column store row wait for
# each other, and see what the other left, for rows longer than a tuple of
# sm's, 65,535 bytes, in a row group (dg issue 114). B is at READ COMMITTED.
# 1. Load 60 rows of 40 texts of 1,984 bytes. A, in a transaction, writes a
#    row, or locks it, for each case below; B's statement on each waits.
# 2. A commits. B's FOR UPDATE of row 3 gives the row A updated, and that of
#    row 4, whose id A changed, no row: B tests its WHERE again.
# 3. B's DELETE of row 6, which A deleted, finds none. No statement of B's
#    reads or writes a long value that A wrote: that fails, in a row store
#    table too (dg issue 121).
# 4. A rolls back. B's UPDATE of row 5, its FOR UPDATE of row 7, and its
#    DELETE of row 8, which A held FOR UPDATE, give the rows as loaded.
# Sourced by server.sh, using its server, held and background sessions.

local_psql -v ON_ERROR_STOP=1 > "$work/cwl.log" 2>&1 <<'EOF' ||
select 'create table cwl (id int, '
    || string_agg('c' || i || ' text', ', ' order by i)
    || ') with (storage = columnar)' from generate_series(1, 40) i \gexec
select 'insert into cwl select g, '
    || string_agg('rpad(g || ''.' || i || '.'', 1984, md5((g * 100 + '
         || i || ')::text))', ', ' order by i)
    || ' from generate_series(1, 60) g'
  from generate_series(1, 40) i \gexec
EOF
  fail "wide columnar rows: setup: $(tail -1 "$work/cwl.log")"

# A runs $1 in a transaction; B's statements, the arguments past $2, each in a
# session of its own, wait for it; A ends by $2. What the B's print, in order,
# is in $got.
got=
cwl_case() {
  local a=$1 end=$2 i=0 s
  shift 2
  held_start cwl_a
  held_send cwl_a "begin; $a; select 'written';"
  held_wait cwl_a written || fail "wide columnar rows: $a"
  for s in "$@"; do
    i=$((i + 1))
    bg_start "cwl_b$i" -q -c "$s"
  done
  got=
  for i in $(seq $#); do
    bg_waiting "cwl_b$i" || fail "wide columnar rows: no wait: ${!i}"
  done
  held_send cwl_a "$end;"
  for i in $(seq $#); do
    bg_end "cwl_b$i" || fail "wide columnar rows: after the $end: ${!i}"
    got+="$(cat "$work/cwl_b$i.out");"
  done
  held_end cwl_a
  rm -f "$work/cwl_a.in"
}
cwl_case "update cwl set c1 = 'a' where id = 3;
    update cwl set id = 104 where id = 4;
    delete from cwl where id = 6" \
  commit \
  'select id, c1 from cwl where id = 3 for update' \
  'select id, c1 from cwl where id = 4 for update' \
  'delete from cwl where id = 6 returning id'
[ "$got" = '3|a;;;' ] ||
  fail "wide columnar rows: after a commit: $got"
cwl_case "update cwl set c1 = 'a' where id in (5, 7);
    select id from cwl where id = 8 for update" rollback \
  "update cwl set c2 = left(c1, 4) || 'b' where id = 5
     returning id, c2, left(c40, 5)" \
  'select id, left(c1, 4), length(c40) from cwl where id = 7 for update' \
  'delete from cwl where id = 8 returning id, left(c40, 5)'
[ "$got" = '5|5.1.b|5.40.;7|7.1.|1984;8|8.40.;' ] ||
  fail "wide columnar rows: after a rollback: $got"
[ "$(local_psql -c 'select count(*), sum(id) from cwl')" = '58|1916' ] ||
  fail "wide columnar rows: the rows left"
local_psql -c 'drop table cwl' >> "$work/cwl.log" 2>&1 ||
  fail "wide columnar rows: the drop"
