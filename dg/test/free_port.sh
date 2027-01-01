#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# free_port.sh -- test free_port.py, which gives each test's server its port.
# Verify that no port is given twice, nor one the kernel can give to another
# program before the server binds it (dg issue 148).
# 1. Take 200 ports, 20 calls at a time.
# 2. Confirm that there are 200 different ones.
# 3. Confirm that each is below the range of the kernel's own.
# 4. Listen on the port after the last one given: the next call passes over
#    it.
cd "$(dirname "$0")" || exit 1
failed=0
fail() {
  echo "free_port: FAILED ($1)"
  failed=1
}

# 1. The ports.
ports=$(seq 200 | xargs -P 20 -I{} python3 free_port.py)
# 2. All different.
[ "$(sort -un <<< "$ports" | wc -l)" = 200 ] || fail "a port given twice"
# 3. Below the kernel's.
read -r first _ < /proc/sys/net/ipv4/ip_local_port_range
[ "$(sort -n <<< "$ports" | tail -1)" -lt "$first" ] ||
  fail "a port of the kernel's range"
# 4. A port that is taken. Another test can take a port between two calls,
#    so it is enough that no call of ten gives a port that is listened on.
python3 - << 'EOF' || fail "a port in use given"
import socket
from free_port import free_port
held = []
for _ in range(10):
    port = free_port()
    s = socket.socket()
    try:
        s.bind(('127.0.0.1', port + 1))
        s.listen()
        held.append(s)
    except OSError:
        s.close()
    if free_port() in [h.getsockname()[1] for h in held]:
        raise SystemExit(1)
EOF
[ $failed = 0 ] && echo "free_port: PASSED"
exit $failed
