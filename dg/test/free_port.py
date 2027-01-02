#!/usr/bin/env python3
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

"""free_port.py -- print a TCP port of 127.0.0.1 for a test's server.

  free_port.py [N]

With DG_TEST_PORT set, it is port DG_TEST_PORT + N: the user, or stages.sh,
gave the test a block of ports, and N, 0 if not given, is the server's place
in it (dg issue 150). Else the test takes what follows.

The server binds the port after its initdb, seconds later. So the port must
not go to another program meanwhile (dg issue 148):
1. It is below the range from which the kernel gives ports to a socket bound
   to port 0, as other tests bind theirs, and to clients.
2. No two calls give the same port, until all of them were given: a file
   that every checkout of the user shares holds the port given last.
"""

import fcntl
import os
import random
import socket
import sys

FIRST = 20000
LAST_GIVEN = f'/tmp/digres-test-port-{os.getuid()}'


def kernel_first():
    """The first port the kernel gives by itself."""
    try:
        with open('/proc/sys/net/ipv4/ip_local_port_range') as f:
            return int(f.read().split()[0])
    except OSError:
        return 32768


def is_free(port):
    """Whether nothing has port now; port 0 is always free."""
    with socket.socket() as s:
        try:
            s.bind(('127.0.0.1', port))
        except OSError:
            return False
        return True


def free_port(n=0):
    """A port for a server, the n-th of its test. With DG_TEST_PORT set, it is
    that one's n-th after it. Else:
    1. Lock the file, so that calls at once take turns.
    2. Start after the port given last, or anywhere if there is none.
    3. Take the next port that is free, and write it to the file.
    """
    base = os.environ.get('DG_TEST_PORT')
    if base:
        return int(base) + n
    end = kernel_first()
    if end <= FIRST:
        raise SystemExit('free_port: the kernel gives every port from '
                         f'{end}; set DG_TEST_PORT')
    # 1. The lock goes when the file closes.
    fd = os.open(LAST_GIVEN, os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW, 0o600)
    with open(fd, 'r+') as f:
        fcntl.flock(f, fcntl.LOCK_EX)
        # 2. The port given last.
        text = f.read().strip()
        last = int(text) if text.isdigit() else random.randrange(FIRST, end)
        # 3. The next one that is free.
        for i in range(1, end - FIRST + 1):
            port = FIRST + (last - FIRST + i) % (end - FIRST)
            if is_free(port):
                f.seek(0)
                f.truncate()
                f.write(f'{port}\n')
                return port
    raise SystemExit(f'free_port: no port from {FIRST} to {end - 1} is free; '
                     'set DG_TEST_PORT')


if __name__ == '__main__':
    print(free_port(*map(int, sys.argv[1:])))
