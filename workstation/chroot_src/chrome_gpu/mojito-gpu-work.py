#!/usr/bin/python3 -I
# SPDX-License-Identifier: Apache-2.0
"""React to cgroup freezer events. Never inspect Android processes."""
import fcntl
import json
import os
import select
import struct
import subprocess
import sys
import time
from collections import defaultdict
from pathlib import Path

CG = Path('/sys/fs/cgroup')
GUI = CG / 'mojito_linux_gui'
WORK = CG / 'mojito_linux_work'
DEVICES = {'/dev/kgsl-3d0', '/dev/dri/renderD129', '/dev/video32', '/dev/video33'}


def members(group):
    return {int(p) for p in (group / 'cgroup.procs').read_text().split() if p.isdecimal() and int(p) > 1}


def identity(pid):
    fields = Path(f'/proc/{pid}/stat').read_bytes().rsplit(b') ', 1)[1].split()
    return int(fields[2]), int(fields[19])  # process group and starttime


PEER_TABLE = struct.Struct('=4097i')
REQUIRED_SEALS = (fcntl.F_SEAL_SEAL | fcntl.F_SEAL_GROW | fcntl.F_SEAL_SHRINK |
                  getattr(fcntl, 'F_SEAL_FUTURE_WRITE', 0x10))
SERVERS = {
    '/usr/local/bin/kwin_wayland_mojito': 'wayland',
    '/usr/local/lib/mojito-gpu/active/Xwayland': 'x11',
}


def read_peers(pid, protocol):
    marker = f'/memfd:mojito-display-v1-{protocol} (deleted)'
    for link in Path(f'/proc/{pid}/fd').iterdir():
        if os.readlink(link) != marker:
            continue
        # Never accept a pathname or read a variable amount of untrusted data.
        fd = os.open(link, os.O_RDONLY | os.O_NONBLOCK | os.O_CLOEXEC)
        try:
            if (fcntl.fcntl(fd, fcntl.F_GET_SEALS) & REQUIRED_SEALS) != REQUIRED_SEALS:
                break
            if os.fstat(fd).st_size != PEER_TABLE.size:
                break
            magic, *clients = PEER_TABLE.unpack(os.pread(fd, PEER_TABLE.size, 0))
            if magic != 0x4d4a5001 or min(clients) < 0:
                break
            return set(clients) - {0}
        finally:
            os.close(fd)
    raise ValueError('Missing or invalid display table')


def display_clients(pids):
    # Only the frozen, root-installed server binaries can supply a snapshot.
    # Keep the conservative stream veto for older or restarted servers.
    expected = {os.path.realpath(path): name for path, name in SERVERS.items()}
    servers = {}
    clients = set()
    for pid in pids:
        try:
            path = os.readlink(f'/proc/{pid}/exe')
        except OSError:
            continue
        if path not in expected:
            continue
        kind = expected[path]
        if kind in servers:
            return None
        try:
            clients.update(read_peers(pid, kind))
        except (OSError, ValueError, struct.error):
            return None
        servers[kind] = pid
    if set(servers) != {'wayland', 'x11'}:
        return None
    return clients.union(servers.values())


# Installed terminal entry. Only this unprivileged byte relay may keep
# draining a matching terminal. Never resume its emulator or an idle shell.
PTY_RELAY = '/usr/local/bin/mojito-pty'


def relay_terminal(pid, number):
    try:
        if os.readlink(f'/proc/{pid}/exe') == PTY_RELAY:
            lines = Path(f'/proc/{pid}/fdinfo/{number}').read_text().splitlines()
            for line in lines:
                key, _, value = line.partition(':')
                if key == 'tty-index' and value.strip().isdecimal():
                    return '/dev/pts/' + value.strip()
    except OSError:
        pass
    return None


def classify(pid, local):
    device = gui = False
    outputs = set()
    master = None
    pipes = defaultdict(set)
    streams = set()
    for fd in Path(f'/proc/{pid}/fd').iterdir():
        try:
            target = os.readlink(fd)
        except FileNotFoundError:
            # The process may close an ordinary file between readdir and
            # readlink. Keep scanning for devices and display connections.
            continue
        if target in local:
            streams.add(target)
        if target.startswith('/dev/dri/') and target != '/dev/dri/renderD129':
            gui = True
        if target in ('/dev/ptmx', '/dev/pts/ptmx'):
            master = relay_terminal(pid, fd.name)
        elif fd.name in ('1', '2') and target.startswith('/dev/pts/'):
            outputs.add(target)
        if target.startswith('pipe:['):
            pipes[target].add(int(fd.name))
        device |= target in DEVICES
    return device, gui, pipes, streams, outputs, master


def pipe_mode(pid, number, pipe):
    # Read the descriptor metadata, never the pipe itself. Check its inode
    # again because a running controller may have reused the descriptor.
    try:
        with Path(f'/proc/{pid}/fdinfo/{number}').open('rb') as info:
            fields = dict(line.split(b':', 1) for line in info.read(512).splitlines() if b':' in line)
        flags = int(fields[b'flags'], 8)
        if flags & os.O_PATH or f"pipe:[{int(fields[b'ino'])}]" != pipe:
            return None
        return flags & os.O_ACCMODE
    except (OSError, KeyError, ValueError):
        return None


def pipe_peers(pipe, owners):
    """Link shell pipelines and the private pipes of a subprocess controller."""
    peers = {pid for pid, fds in owners.items() if 0 in fds or 1 in fds}
    if len(owners) != 2 or len(peers) == 2:
        return peers
    # subprocess.Popen and similar APIs keep the other end of stdin,
    # stdout or stderr above fd 2 in the parent. Do not follow arbitrary
    # control pipes, inherited same-end aliases or shared log collectors.
    for child, fds in owners.items():
        standard = fds.intersection((0, 1, 2))
        if not standard:
            continue
        try:
            parent = int(Path(f'/proc/{child}/stat').read_bytes().rsplit(b') ', 1)[1].split()[1])
        except (OSError, IndexError, ValueError):
            continue
        other = owners.get(parent, set()).difference((0, 1, 2))
        if not other or parent == child:
            continue
        for fd in standard:
            mode = os.O_WRONLY if fd == 0 else os.O_RDONLY
            if (pipe_mode(child, fd, pipe) == (os.O_RDONLY if fd == 0 else os.O_WRONLY)
                    and any(pipe_mode(parent, n, pipe) == mode for n in other)):
                return {parent, child}
    return peers


def inspect(pids, previous=None):
    pids = set(pids)
    local = set()
    for line in Path('/proc/net/unix').read_text(errors='replace').splitlines()[1:]:
        fields = line.split()
        if len(fields) >= 7 and fields[4] == '0001':
            local.add('socket:[' + fields[6] + ']')
    if not local:
        return {}
    # previous=None only on the transition to frozen. New streams opened by
    # a resumed worker have not been cleared by the display servers.
    clients = display_clients(pids) if previous is None else None
    jobs = {}
    links = defaultdict(dict)
    relays = defaultdict(list)
    selected = set()
    blocked = set()
    display_streams = set()
    for pid in pids:
        try:
            group, start = identity(pid)
        except (OSError, IndexError, ValueError):
            continue
        try:
            device, gui, pipes, streams, outputs, master = classify(pid, local)
            if clients is None:
                birth, allowed = (previous or {}).get(pid, (0, []))
                if streams and (birth != start or not streams.issubset(allowed)):
                    gui = True
            elif pid in clients:
                gui = True
                display_streams.update(streams)
            if gui:
                blocked.add(group)
            if master and not (gui or streams or device):
                if identity(pid) == (group, start):
                    relays[master].append((pid, group, start))
            elif (device or pipes) and identity(pid) == (group, start):
                jobs[pid] = (group, start, pipes, streams, outputs)
                if device:
                    selected.add(pid)
                for pipe in pipes:
                    links[pipe][pid] = pipes[pipe]
        except (FileNotFoundError, ProcessLookupError):
            # An exiting pipeline helper no longer owns a live stream.
            # If it still exists, keep the veto for incomplete visibility.
            try:
                if identity(pid) == (group, start):
                    blocked.add(group)
            except (FileNotFoundError, ProcessLookupError):
                pass
            except (OSError, IndexError, ValueError):
                blocked.add(group)
        except (OSError, IndexError, ValueError):
            blocked.add(group)
    # Catch inherited connections even if a child created a new process group.
    for group, _, _, streams, _ in jobs.values():
        if display_streams.intersection(streams):
            blocked.add(group)
    pending = list(selected)
    keep = {}
    active_outputs = set()
    while pending:
        pid = pending.pop()
        group, start, pipes, streams, outputs = jobs[pid]
        if group in blocked:
            continue
        keep[pid] = (start, sorted(streams))
        active_outputs.update(outputs)
        for pipe in pipes:
            if pipe not in links:
                continue
            peers = pipe_peers(pipe, links[pipe])
            if pid not in peers:
                continue
            del links[pipe]
            for peer in peers:
                if peer not in selected:
                    selected.add(peer)
                    pending.append(peer)
    # Add the drain after the pipe walk. Its parent terminal and any
    # inherited pipes must not expand a running job to a GUI process.
    for terminal in active_outputs:
        if len(relays[terminal]) == 1:
            pid, group, start = relays[terminal][0]
            if group not in blocked:
                keep[pid] = (start, [])
    return keep


# One unprivileged inspector per background interval. The privileged
# supervisor never receives file descriptors, only bounded JSON records.
# Keep the two-second deadline even if the inspector stops reading input.
MAX_RECORD = 1 << 20


class Inspector:
    def __init__(self):
        self.proc = None

    def close(self):
        if self.proc is None:
            return
        proc, self.proc = self.proc, None
        proc.stdin.close()
        proc.stdout.close()
        try:
            proc.wait(timeout=.1)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()

    def request(self, data):
        if len(data) > MAX_RECORD:
            raise ValueError('Too many workers')
        if self.proc is None:
            cmd = ['/usr/bin/setpriv', '--reuid=droid', '--regid=users', '--init-groups',
                   '/usr/bin/python3', '-I', __file__, '--inspect']
            self.proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                         bufsize=0, close_fds=True)
        deadline = time.monotonic() + 2
        reader, writer = self.proc.stdout, self.proc.stdin
        pending = memoryview(data)
        while pending:
            left = deadline - time.monotonic()
            if left <= 0 or not select.select([], [writer], [], left)[1]:
                raise TimeoutError
            # A writable pipe guarantees room for this many bytes.
            n = writer.write(pending[:select.PIPE_BUF])
            if not n:
                raise BrokenPipeError
            pending = pending[n:]
        reply = bytearray()
        while not reply.endswith(b'\n'):
            left = deadline - time.monotonic()
            if left <= 0 or not select.select([reader], [], [], left)[0]:
                raise TimeoutError
            block = reader.read(65536)
            if not block:
                raise BrokenPipeError
            reply.extend(block)
            if len(reply) > MAX_RECORD:
                raise ValueError('Too many descriptors')
        return json.loads(reply)

    def scan(self, pids, previous=None):
        if not pids:
            return {}
        try:
            data = json.dumps([sorted(pids), previous]).encode() + b'\n'
            records = self.request(data)
            keep = {}
            for key, (birth, streams) in records.items():
                pid = int(key)
                if (pid not in pids or not isinstance(birth, int) or
                        not isinstance(streams, list) or not all(isinstance(s, str) for s in streams)):
                    raise ValueError('Invalid worker')
                keep[pid] = birth, streams
            return keep
        except (OSError, ValueError, TypeError, AttributeError, RecursionError):
            self.close()
            return {}


def move(src, dst, targets):
    if not targets:
        return
    for pid in members(src) & targets.keys():
        try:
            fd = os.pidfd_open(pid)
            try:
                if identity(pid)[1] != targets[pid] or pid not in members(src):
                    continue
                if not select.select([fd], [], [], 0)[0]:
                    (dst / 'cgroup.procs').write_text(str(pid))
            finally:
                os.close(fd)
        except (OSError, ValueError, IndexError):
            continue


def reconcile(inspector, hidden, entering, previous):
    stay = {}
    workers = members(WORK)
    if workers:
        stay = inspector.scan(workers, previous) if hidden else {}
        back = {}
        for pid in workers - stay.keys():
            try:
                back[pid] = identity(pid)[1]
            except (OSError, ValueError, IndexError):
                continue
        move(WORK, GUI, back)
    if entering:
        keep = inspector.scan(members(GUI))
        if (GUI / 'cgroup.freeze').read_text().strip() == '1':
            move(GUI, WORK, {pid: data[0] for pid, data in keep.items()})
            stay.update(keep)
    return stay


def watch():
    with (GUI / 'cgroup.events').open() as events:
        poll = select.poll()
        poll.register(events, select.POLLPRI)
        previous = False
        allowed = {}
        inspector = Inspector()
        try:
            while True:
                events.seek(0)
                frozen = 'frozen 1' in events.read().splitlines()
                # Moving a running task back into GUI can clear the kernel's
                # completion bit until that task stops. The display servers
                # are still frozen, so their peer tables cannot acknowledge a
                # new connection. Keep the original snapshot until a thaw.
                pending = previous and not frozen and (GUI / 'cgroup.freeze').read_text().strip() == '1'
                hidden = frozen or pending
                allowed = reconcile(inspector, hidden, frozen and not previous, allowed)
                previous = hidden
                busy = bool(members(WORK))
                if not hidden or not busy:
                    inspector.close()
                # A thaw before the last revoked task stops may leave the
                # completion bit at zero without a second event.
                poll.poll(1000 if busy or pending else None)
        finally:
            inspector.close()


if __name__ == '__main__':
    if sys.argv[1:] == ['--inspect'] and os.getuid() == 1000:
        for line in sys.stdin.buffer:
            pids, allowed = json.loads(line)
            if allowed is not None:
                allowed = {int(p): v for p, v in allowed.items()}
            print(json.dumps(inspect(pids, allowed)), flush=True)
    elif os.getuid() == 0 and len(sys.argv) == 1:
        with Path(__file__).open() as lock:
            try:
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError:
                sys.exit(0)
            watch()
