# log_rotate.sh -- a part of server.sh, which sources it with its server
# stopped: a rotation that fails, and the reload after it.

# Verify that a rotation that opens the next file and cannot point stderr at
# it fails, and keeps the state of the file in use (dg issue 135). No setting
# makes dup2() fail, so a library loaded before libc does.
# 1. Build the library: dup2() onto stderr fails while a file exists. The
#    next test uses its open().
# 2. Start the server with a log file rot-a.log and a 64 kB rotation size.
# 3. Make dup2() fail, change log_filename to rot-b.log, and reload.
#    rot-a.log says why, and still gets the messages.
# 4. pg_rotate_logfile() returns false.
# 5. Log more than 64 kB: there is no automatic rotation after a failure, so
#    rot-a.log has the two failures above, and no other.
# 6. Let dup2() work, and reload. The log goes on in rot-b.log.
# 7. pg_rotate_logfile() returns true. Stop the server.
# 8. Make dup2() fail again. The server does not start, and says why.
cat > "$work/dup2.c" <<'C'
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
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

/* open(), out of descriptors for rot-e.log while $OPEN_FAILS exists. */
int open(const char *name, int flags, ...) {
  const char *path = getenv("OPEN_FAILS");
  va_list ap;
  mode_t mode;

  va_start(ap, flags);
  mode = 0 != (flags & (O_CREAT | O_TMPFILE)) ? va_arg(ap, mode_t) : 0;
  va_end(ap);
  if (NULL != strstr(name, "rot-e.log") && NULL != path &&
      0 == access(path, F_OK)) {
    errno = EMFILE;
    return -1;
  }
  return (int)syscall(SYS_openat, AT_FDCWD, name, flags, mode);
}

/* open64(), the same: a build may call either. */
int open64(const char *, int, ...) __attribute__((alias("open")));
C
# 1.
cc -shared -fPIC -o "$work/dup2.so" "$work/dup2.c" ||
  fail "log rotation: the library builds"
lr_a=$work/data/log/rot-a.log
lr_b=$work/data/log/rot-b.log

# Start the server with the library, its stderr in $work/log_rotate.err, and
# the arguments given. "make tsan" has a preload of its own in $digres, which
# would replace this one: the library goes in front of it (dg issue 144).
lr_start() {
  DUP2_FAILS=$work/dup2_fails OPEN_FAILS=$work/open_fails \
    LD_PRELOAD=$work/dup2.so \
    ${digres/LD_PRELOAD=/LD_PRELOAD=$work/dup2.so:} \
    -D "$work/data" -k "$work" -p "$port" -c logging_collector=on \
    -c log_rotation_size=64 "$@" > "$work/log_rotate.err" 2>&1 &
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
grep -q lr_probe3 "$lr_b" || fail "log rotation: a reload switches"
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

# Verify that a reload tries a failed switch again until it succeeds, with
# both automatic rotation limits zero (dg issue 134).
# 1. Start the server with a log file rot-d.log and no rotation limit.
# 2. Set log_directory to new/log, with no directory new, and reload. The old
#    file says why the switch failed.
# 3. Reload with nothing changed. The switch is tried, and fails, again.
# 4. Make the directory new, and reload. The log goes on in new/log.
# 5. Rename the file in use, and reload. No switch is pending, so there is no
#    rotation: the file is not made again.
# 6. Make open() run out of descriptors for rot-e.log, set log_filename to it,
#    and reload. The switch fails.
# 7. Let open() work, and reload. The log goes on in rot-e.log. Stop.
lr_reload() { local_psql -c 'select pg_reload_conf()' > /dev/null; }

# Wait, 10 s at most, until file $1 has $3 lines with $2.
lr_wait_count() {
  for _ in $(seq 100); do
    [ "$(grep -c "$2" "$1" 2> /dev/null)" = "$3" ] && return 0
    sleep 0.1
  done
  return 1
}

# Log statements, 10 s at most, until one is in file $1.
lr_wait_use() {
  for _ in $(seq 100); do
    local_psql -c "set log_statement = 'all'" -c "select 'lr_use'" > /dev/null
    grep -q lr_use "$1" 2> /dev/null && return 0
    sleep 0.1
  done
  return 1
}

# 1.
lr_d=$work/data/log/rot-d.log
lr_new=$work/data/new/log
echo "log_filename = 'rot-d.log'" > "$work/data/postgresql.conf"
lr_start -c log_rotation_size=0 -c log_rotation_age=0
lr_wait "$lr_d" "ready to accept connections" ||
  fail "log reload: the server starts"
# 2.
echo "log_directory = 'new/log'" >> "$work/data/postgresql.conf"
lr_reload
lr_wait_count "$lr_d" 'could not open log file "new/log/rot-d.log"' 1 ||
  fail "log reload: the switch fails with no directory"
# 3.
lr_reload
lr_wait_count "$lr_d" 'could not open log file "new/log/rot-d.log"' 2 ||
  fail "log reload: a reload tries again, and fails again"
# 4.
mkdir "$work/data/new"
lr_reload
lr_wait_use "$lr_new/rot-d.log" ||
  fail "log reload: a reload switches to the repaired directory"
# 5.
mv "$lr_new/rot-d.log" "$lr_new/moved.log"
lr_n=$(grep -c 'received SIGHUP' "$lr_new/moved.log")
lr_reload
lr_wait_count "$lr_new/moved.log" 'received SIGHUP' $((lr_n + 1)) ||
  fail "log reload: the renamed file is in use"
local_psql -c "set log_statement = 'all'" -c "select 'lr_moved'" > /dev/null
grep -q lr_moved "$lr_new/moved.log" ||
  fail "log reload: the renamed file is still in use"
[ -e "$lr_new/rot-d.log" ] && fail "log reload: no switch when none is pending"
# 6.
touch "$work/open_fails"
echo "log_filename = 'rot-e.log'" >> "$work/data/postgresql.conf"
lr_reload
lr_wait "$lr_new/moved.log" 'rot-e.log": Too many open files' ||
  fail "log reload: the switch fails with no descriptor"
# 7.
rm "$work/open_fails"
lr_reload
lr_wait_use "$lr_new/rot-e.log" ||
  fail "log reload: a reload switches once there are descriptors"
kill $server
wait $server || fail "log reload: status"
rm -r "$work/data/postgresql.conf" "$work/data/new"
