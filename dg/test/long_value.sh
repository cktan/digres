# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that a catalog value longer than a tuple, 65535 bytes, is kept
# (ISSUE 1.90).
# 1. Make lv with a CHECK and a generated column over a list of 1,000
#    numbers, a default of 70,000 characters, and a row.
# 2. Add an index on such an expression, a partial index, a view of such a
#    query, and a column with a default of 100,000 characters.
# 3. Restart the server, which loads the catalog from the store.
# 4. The old row reads the added column, and takes an UPDATE.
# 5. A new row takes both defaults and the generated value.
# 6. The CHECK refuses a number out of its list, and the view reads.
# 7. Drop the view and the table.
# Sourced by server.sh, which holds $server.

lv_list=$(seq -s, 1 1000)
lv_d=$(head -c 70000 /dev/zero | tr '\0' d)
lv_late=$(head -c 100000 /dev/zero | tr '\0' l)
cat > "$work/long-value.sql" <<EOF
create table lv(x int check (x in ($lv_list)), d text default '$lv_d',
  g boolean generated always as (x in ($lv_list)) stored);
insert into lv(x) values (1);
create index lv_expr on lv ((x in ($lv_list)));
create index lv_part on lv (x) where x in ($lv_list);
create view lv_view as select x from lv where x in ($lv_list);
alter table lv add column late text default '$lv_late';
EOF
local_psql -v ON_ERROR_STOP=1 -f "$work/long-value.sql" \
  > "$work/long-value.log" 2>&1 || fail "long catalog value: setup"

kill -INT $server
wait $server || fail "long catalog value: shutdown status"
$digres -D "$work/data" -k "$work" -p "$port" > "$work/log-long" 2>&1 &
server=$!
server_ready $server "$work/log-long" || fail "long catalog value: restart"

local_psql -v ON_ERROR_STOP=1 -c "update lv set x = 2 where x = 1" \
  >> "$work/long-value.log" 2>&1 || fail "long catalog value: update"
local_psql -v ON_ERROR_STOP=1 -c "insert into lv(x) values (3)" \
  >> "$work/long-value.log" 2>&1 || fail "long catalog value: insert"
[ "$(local_psql -c "select string_agg(x || ':' || g || ':' || length(d) ||
  ':' || length(late), ',' order by x) from lv")" = \
  '2:true:70000:100000,3:true:70000:100000' ] ||
  fail "long catalog value: the rows"
local_psql -c "insert into lv(x) values (1001)" 2>&1 |
  grep -q 'violates check constraint' || fail "long catalog value: CHECK"
[ "$(local_psql -c "select count(*) from lv_view")" = 2 ] ||
  fail "long catalog value: the view"
local_psql -c 'drop view lv_view; drop table lv' \
  >> "$work/long-value.log" 2>&1
