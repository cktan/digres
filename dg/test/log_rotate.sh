# log_rotate.sh -- a part of server.sh, which sources it with its server
# stopped: a log file that stderr cannot be pointed at.

# Verify that a rotation that opens the next file and cannot point stderr at
# it fails, and keeps the state of the file in use (dg issue 135). No setting
# makes dup2() fail, so a library loaded before libc does.
# 1. Build the library: dup2() onto stderr fails while a file exists.
# 2. Start the server with a log file rot-a.log and a 64 kB rotation size.
# 3. Make dup2() fail, change log_filename to rot-b.log, and reload.
#    rot-a.log says why, and still gets the messages.
# 4. pg_rotate_logfile() returns false.
# 5. Log more than 64 kB: there is no automatic rotation after a failure, so
#    rot-a.log has the two failures above, and no other.
# 6. Let dup2() work, and reload. rot-a.log's size was kept, and is over the
#    limit, so the log goes on in rot-b.log.
# 7. pg_rotate_logfile() returns true. Stop the server.
# 8. Make dup2() fail again. The server does not start, and says why.
cat > "$work/dup2.c" <<'C'
#define _GNU_SOURCE
#include <errno.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>

/* dup2(), which fails onto stderr while the file $DUP2_FAILS exists. */
int dup2(int from, int to) {
  const char *path = getenv("DUP2_FAILS");

  if (2 == to && NULL != path && 0 == access(path, F_OK)) {
    errno = EBUSY;
    return -1;
  }
  return from == to ? to : (int)syscall(SYS_dup3, from, to, 0);
}
C
# 1.
cc -shared -fPIC -o "$work/dup2.so" "$work/dup2.c" ||
  fail "log rotation: the library builds"
lr_a=$work/data/log/rot-a.log
lr_b=$work/data/log/rot-b.log

# Start the server with the library, its stderr in $work/log_rotate.err.
lr_start() {
  DUP2_FAILS=$work/dup2_fails LD_PRELOAD=$work/dup2.so \
    $digres -D "$work/data" -k "$work" -p "$port" -c logging_collector=on \
    -c log_rotation_size=64 > "$work/log_rotate.err" 2>&1 &
  server=$!
}

# Wait, 10 s at most, until file $1 has $2.
lr_wait() {
  for _ in $(seq 100); do
    grep -q "$2" "$1" 2> /dev/null && return 0
    sleep 0.1
  done
  return 1
}

# 2.
echo "log_filename = 'rot-a.log'" > "$work/data/postgresql.conf"
lr_start
lr_wait "$lr_a" "ready to accept connections" ||
  fail "log rotation: the server starts"
# 3.
touch "$work/dup2_fails"
echo "log_filename = 'rot-b.log'" > "$work/data/postgresql.conf"
local_psql -c 'select pg_reload_conf()' > /dev/null
lr_wait "$lr_a" 'could not redirect stderr to "log/rot-b.log"' ||
  fail "log rotation: the old file says that the switch failed"
local_psql -c "set log_statement = 'all'" -c "select 'lr_probe1'" > /dev/null
grep -q lr_probe1 "$lr_a" || fail "log rotation: the old file is in use"
# 4.
[ "$(local_psql -c 'select pg_rotate_logfile()')" = f ] ||
  fail "log rotation: pg_rotate_logfile() reports the failure"
# 5.
{ echo "set log_statement = 'all';"
  echo "select length('$(printf '%070000d' 0)');"
  echo "select 'lr_probe2';"
} | local_psql > /dev/null
grep -q lr_probe2 "$lr_a" || fail "log rotation: the old file is still in use"
[ "$(grep -c 'could not redirect stderr' "$lr_a")" = 2 ] ||
  fail "log rotation: no automatic one after a failure"
# 6.
rm "$work/dup2_fails"
local_psql -c 'select pg_reload_conf()' > /dev/null
for _ in $(seq 100); do
  local_psql -c "set log_statement = 'all'" -c "select 'lr_probe3'" > /dev/null
  grep -q lr_probe3 "$lr_b" && break
  sleep 0.1
done
grep -q lr_probe3 "$lr_b" || fail "log rotation: the size of the old file is kept"
# 7.
[ "$(local_psql -c 'select pg_rotate_logfile()')" = t ] ||
  fail "log rotation: pg_rotate_logfile() works again"
kill $server
wait $server || fail "log rotation: status"
# 8.
touch "$work/dup2_fails"
lr_start
for _ in $(seq 100); do
  kill -0 $server 2> /dev/null || break
  sleep 0.1
done
if kill -0 $server 2> /dev/null; then
  fail "log rotation: a start that cannot switch stderr stops"
  kill $server
fi
wait $server && fail "log rotation: the status of a start that failed"
grep -q 'could not redirect stderr to "log/rot-b.log"' "$work/log_rotate.err" ||
  fail "log rotation: a start says why it failed"
rm -f "$work/dup2_fails" "$work/data/postgresql.conf"
