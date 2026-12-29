#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Run synthetic shell and transfer checks against a local PTY helper."""
import contextlib
import fcntl
import os
import pty
import select
import signal
import statistics
import struct
import subprocess
import sys
import tempfile
import termios
import time
from pathlib import Path

PROGRAM = str(Path(sys.argv[1]).resolve())
PYTHON = sys.executable


def send(fd, data):
    while data:
        n = os.write(fd, data)
        data = data[n:]


def receive(fd, count, timeout=6):
    end = time.monotonic() + timeout
    data = bytearray()
    while len(data) < count:
        left = end - time.monotonic()
        if left <= 0 or not select.select([fd], [], [], left)[0]:
            raise TimeoutError(f'{len(data)}/{count} bytes')
        part = os.read(fd, min(65536, count-len(data)))
        if not part:
            raise EOFError
        data.extend(part)
    return data


def expect(fd, wanted):
    got = receive(fd, len(wanted))
    assert got == wanted, (got[:40], wanted[:40])


@contextlib.contextmanager
def child(*args, status=0):
    pid, fd = pty.fork()
    if not pid:
        os.execv(args[0], args)
    reaped = False
    try:
        yield fd
        for _ in range(300):
            ret, st = os.waitpid(pid, os.WNOHANG)
            if ret:
                reaped = True
                code = os.waitstatus_to_exitcode(st)
                assert code == status, (code, status)
                break
            time.sleep(.01)
        else:
            raise TimeoutError("child still running")
    finally:
        if not reaped:
            os.kill(pid, signal.SIGKILL)
            os.waitpid(pid, 0)
        os.close(fd)


def check_interactive():
    code = """
import os, signal
def resize(*_):
    width, height = os.get_terminal_size()
    os.write(1, ('%dx%d' % (width, height)).encode())
def interrupt(*_):
    os.write(1, b'INT')
signal.signal(signal.SIGWINCH, resize)
signal.signal(signal.SIGINT, interrupt)
assert os.isatty(0) and os.isatty(1) and os.isatty(2)
assert os.getpgrp() == os.tcgetpgrp(0) == os.getsid(0)
os.write(1,b'OK')
while True:
    s = os.read(0, 64)
    if not s: break
    os.write(1, s.upper())
os.write(1,b'EOF')
raise SystemExit(23)
"""
    with child(PROGRAM, PYTHON, '-I', '-c', code, status=23) as fd:
        expect(fd, b'OK')
        fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack('HHHH', 35, 110, 0, 0))
        expect(fd, b'110x35')
        send(fd, b'hi\r')
        expect(fd, b'hi\r\nHI\r\n')
        echoctl = termios.tcgetattr(fd)[3] & getattr(termios, 'ECHOCTL', 0)
        send(fd, b'\x03')
        expect(fd, b'^CINT' if echoctl else b'INT')
        send(fd, b'\x04')
        expect(fd, b'EOF')
    print("PASS foreground, resize, canonical echo, interrupt, EOF, exit status")


def check_pressure(root, mb, blocked):
    end = root / f'end-{mb}'
    code = """
import os, sys, tty
tty.setraw(0)
data = bytes(range(256)) * 256
for i in range(int(sys.argv[1]) * 16):
    part = data
    while part: part = part[os.write(1, part):]
open(sys.argv[2], 'xb').close()
"""
    with child(PROGRAM, PYTHON, '-I', '-c', code, str(mb), str(end)) as fd:
        for _ in range(100):
            if end.exists():
                break
            time.sleep(.01)
        assert end.exists() != blocked, (mb, blocked)
        pattern = bytes(range(256)) * 256
        for _ in range(mb * 16):
            expect(fd, pattern)
    assert end.exists()
    print('PASS delayed terminal', mb, 'MiB, exact content, backpressure', blocked)


def check_shell(root):
    launcher = root / 'bash'
    launcher.symlink_to(PROGRAM)
    # Ignore extra flags in a pipe without changing Bash command semantics.
    out = subprocess.check_output([str(launcher), '--norc', '-c', 'printf "%s" "$0"'])
    assert out == b'/bin/bash'
    with child(str(launcher), '--norc', '-ic', 'echo shell; exit 17', status=17) as fd:
        expect(fd, b'shell\r\n')
    print('PASS shell integration entry and non-terminal fallback')


def latency(prefix):
    code = """
import os, tty
tty.setraw(0)
os.write(1, b'!')
for i in range(1100):
    os.write(1, os.read(0, 1))
"""
    samples = []
    with child(*prefix, PYTHON, '-I', '-c', code) as fd:
        expect(fd, b'!')
        for i in range(1100):
            start = time.monotonic_ns()
            send(fd, b'x')
            expect(fd, b'x')
            if i >= 100:
                samples.append((time.monotonic_ns()-start)/1000)
    return samples


def main():
    signal.alarm(70)
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        check_interactive()
        check_pressure(root, 4, False)
        check_pressure(root, 12, True)
        check_shell(root)
    for relay in (False, True, True, False):
        samples = latency([PROGRAM] if relay else [])
        print('Round trip us', 'relay' if relay else 'direct', len(samples),
              'median', round(statistics.median(samples), 1),
              'p95', round(sorted(samples)[949], 1))


if __name__ == '__main__':
    main()
