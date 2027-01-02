#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# free_port.sh -- test free_port.py, which gives each test's server its port.
# Verify that no port is given twice, nor one the kernel can give to another
# program before the server binds it (dg issue 148), and that DG_TEST_PORT
# gives the ports on a machine that has too few (dg issue 150).
# 1. Take 200 ports, 20 calls at a time, from a range of 1,000 that this test
#    sets, so that it does not need as many of the machine's own.
# 2. Confirm that there are 200 different ones, of that range.
# 3. Listen on the port after the last one given: the next call passes over
#    it.
# 4. Take one from the machine's own range: it is below the kernel's. If that
#    begins too low, or has no port free, the call fails, and says to set
#    DG_TEST_PORT. It says so of a range of no port, and of one whose only
#    port is taken (dg issue 151).
# 5. With DG_TEST_PORT set, and either of those two ranges, take the port at
#    place 0 and at place 3: they are that one and the third after it.
# 6. A server of pgregress takes its port so too.
cd "$(dirname "$0")" || exit 1
base=$DG_TEST_PORT
unset DG_TEST_PORT
failed=0
fail() {
  echo "free_port: FAILED ($1)"
  failed=1
}
work=$PWD/../build/test/free_port
rm -rf "$work"
mkdir -p "$work"
# free_port.py, with the range from $FIRST to before $END; with FIRST=busy,
# the range is one port, which the kernel gave and this program holds.
cat > "$work/ranged.py" << 'EOF'
import os
import socket
import sys
sys.path.insert(0, os.getcwd())
import free_port as f
if os.environ['FIRST'] == 'busy':
    held = socket.socket()
    held.bind(('127.0.0.1', 0))
    f.FIRST = held.getsockname()[1]
    f.kernel_first = lambda: f.FIRST + 1
else:
    f.FIRST = int(os.environ['FIRST'])
    f.kernel_first = lambda: int(os.environ['END'])
f.LAST_GIVEN = os.path.join(os.path.dirname(__file__), 'last')
EOF
ranged() {
  FIRST=$1 END=$2 PYTHONPATH=$work python3 -c "from ranged import f
$3"
}
export -f ranged
export work

# 1. The ports.
ports=$(seq 200 | xargs -P 20 -I{} bash -c \
  'ranged 21000 22000 "print(f.free_port())"')
# 2. All different, and of the range.
[ "$(sort -un <<< "$ports" | grep -c '^21[0-9][0-9][0-9]$')" = 200 ] ||
  fail "a port given twice, or out of the range"
# 3. A port that is taken. Another program can have the next port already:
#    then it is not ours to check.
ranged 21000 22000 "
import socket
for _ in range(10):
    port = f.free_port()
    with socket.socket() as s:
        try:
            s.bind(('127.0.0.1', port + 1))
        except OSError:
            continue
        s.listen()
        if f.free_port() == port + 1:
            raise SystemExit(1)
" || fail "a port in use given"
# 4. The machine's own range.
read -r first _ < /proc/sys/net/ipv4/ip_local_port_range
if port=$(python3 free_port.py 2> "$work/err"); then
  [ "$port" -lt "$first" ] || fail "a port of the kernel's range"
else
  grep -q 'set DG_TEST_PORT' "$work/err" || fail "no port, and no advice"
fi
for range in "20000 20000" "busy busy"; do
  # Two arguments of the one string.
  ranged $range "f.free_port()" 2> "$work/err" && fail "a port of $range"
  grep -q 'set DG_TEST_PORT' "$work/err" || fail "no advice for $range"
done
# 5. DG_TEST_PORT.
export DG_TEST_PORT=${base:-15432}
for range in "20000 20000" "busy busy"; do
  [ "$(ranged $range "print(f.free_port(), f.free_port(3))")" = \
    "$DG_TEST_PORT $((DG_TEST_PORT + 3))" ] ||
    fail "DG_TEST_PORT not used with $range"
done
[ "$(python3 free_port.py 3)" = $((DG_TEST_PORT + 3)) ] ||
  fail "DG_TEST_PORT not used by the command"
# 6. A server of pgregress.
ranged 20000 20000 "
import os, sys
sys.path.insert(0, 'pgregress')
import pgregress
s = pgregress.server_t('dg', os.environ['work'], 2)
os.rmdir(s.sock)
raise SystemExit(s.port != int(os.environ['DG_TEST_PORT']) + 2)
" || fail "DG_TEST_PORT not used by pgregress"
[ $failed = 0 ] && echo "free_port: PASSED"
exit $failed
