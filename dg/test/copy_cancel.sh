# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that an interrupt which comes while COPY reads from its client, when
# a cancel is held off, still ends the wait for another transaction that comes
# next (../ISSUE.md 1.46).
# 1. Session A inserts key 1, takes advisory lock 146, and holds both.
# 2. Session B copies: it sends a row, and the server waits for more. B then
#    gets a statement_timeout or a cancel. (An end is not held off.)
# 3. B sends a message with which COPY waits for A before its loop looks for
#    interrupts: the end of the data, whose flush waits for key 1; or a row
#    whose column default takes the advisory lock.
# 4. Each B ends within five seconds with 57014, while A still holds.
# Sourced by server.sh, using its server and held sessions.

# Run B, over the wire: HOW it is interrupted, the TABLE, and the last message:
# "end", or a row. Prints the SQLSTATE of the error it gets, or what else.
# psql cannot send a row and wait: it keeps rows until it has 8 kB.
copy_interrupted() {
  python3 - "$work/.s.PGSQL.$port" "$(id -un)" "$@" <<'PY'
import socket, struct, subprocess, sys, time
path, user, how, table, last = sys.argv[1:]
s = socket.socket(socket.AF_UNIX)
s.settimeout(5)
s.connect(path)
f = s.makefile("rb")

def send(kind, body):
    s.sendall(kind + struct.pack("!i", len(body) + 4) + body)

def until(kind):
    """The body of the next message of a kind; exits at an error."""
    while True:
        k = f.read(1)
        if not k:
            sys.exit("the server closed the connection")
        body = f.read(struct.unpack("!i", f.read(4))[0] - 4)
        if k == b"E":
            print([x[1:].decode() for x in body.split(b"\0") if x[:1] == b"C"][0])
            sys.exit()
        if k == b"D" and kind == b"D" or k == kind:
            return body

b = b"user\0" + user.encode() + b"\0database\0postgres\0\0"
s.sendall(struct.pack("!ii", len(b) + 8, 196608) + b)
until(b"Z")
send(b"Q", b"select pg_backend_pid()\0")
pid = until(b"D")[6:].decode()
until(b"Z")
if how == "timeout":
    send(b"Q", b"set statement_timeout = '500ms'\0")
    until(b"Z")
send(b"Q", b"copy %s from stdin\0" % table.encode())
until(b"G")
if last == "end":
    send(b"d", b"1\n")
time.sleep(0.3)
if how != "timeout":
    subprocess.run(["psql", "-XAtq", "-h", path.rsplit("/", 1)[0], "-p",
                    path.rsplit(".", 1)[1], "-d", "postgres", "-c",
                    "select pg_cancel_backend(%s)" % pid],
                   stdout=subprocess.DEVNULL)
time.sleep(0.5)
try:
    if last == "end":
        send(b"c", b"")
    else:
        send(b"d", last.encode() + b"\n")
    until(b"C")
    print("copied")
except TimeoutError:
    print("still waiting")
PY
}

local_psql -c 'create table cc_key (a int primary key)' \
  -c "create table cc_lock (a int, b text default pg_advisory_lock(146)::text)" \
  > "$work/copy_cancel.log" 2>&1 || fail "copy cancel: the tables"
held_start cc_a
held_send cc_a "begin; insert into cc_key values (1);
  select pg_advisory_lock(146); select 'held';"
held_wait cc_a held || fail "copy cancel: A"
pids=()
for how in timeout cancel; do
  copy_interrupted "$how" cc_key end > "$work/cc_$how.key" 2>&1 &
  pids+=($!)
  copy_interrupted "$how" 'cc_lock (a)' 7 > "$work/cc_$how.lock" 2>&1 &
  pids+=($!)
done
wait "${pids[@]}"
for how in timeout cancel; do
  for on in key lock; do
    got=$(cat "$work/cc_$how.$on")
    echo "$how $on: $got" >> "$work/copy_cancel.log"
    [ "$got" = 57014 ] || fail "copy cancel: $how, waiting for the $on: $got"
  done
done
held_send cc_a 'rollback;'
held_end cc_a
