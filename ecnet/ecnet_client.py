#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Falk Ahlendorf
"""ecnet_client.py - test client for ecnetd.py; does what the DOS driver will do.

    ecnet_client.py [--password WORD] HOST[:PORT] dir [DIR]
                                                  get FILE [HOSTFILE]
                                                  put HOSTFILE [FILE]
                                                  del|md|rd NAME    ren OLD NEW
                                                  df
"""
import argparse, collections, os, select, socket, struct, sys, time
from ecnet_link import Link, F_RETRY, F_ERROR
from ecnet_proto import *

Opened = collections.namedtuple('Opened', 'handle result id attr time date size md5')
Entry = collections.namedtuple('Entry', 'name attr time date size')
Stat = collections.namedtuple('Stat', 'id attr time date size')


class LinkLost(Exception):
    pass


class SocketLine:
    """a TCP connection in place of the modem"""
    def __init__(s, address):
        s.address = address
        s.connect()

    def connect(s):
        s.sock = socket.create_connection(s.address, 10)
        s.sock.setblocking(False)

    def hangup(s):
        s.sock.close()

    now = staticmethod(time.monotonic)

    def step(s, link):
        s.sock.setblocking(True)
        s.sock.sendall(link.poll(s.now()))
        s.sock.setblocking(False)
        if select.select([s.sock], [], [], 0.05)[0]:
            data = s.sock.recv(4096)
            if not data:
                raise LinkLost('the server hung up')
            return link.feed(data, s.now())
        return []


class Client:
    def __init__(s, line, client=None, password=''):
        s.line, s.password = line, password.encode('cp437')
        s.client = client or int.from_bytes(os.urandom(4), 'little')
        s.boot = int.from_bytes(os.urandom(4), 'little')
        s.req, s.waiting, s.answers = 0, collections.OrderedDict(), {}
        s.changed = []                           # numbers of files changed by others
        s.hello()

    def hello(s):
        s.link = Link(nonce=os.urandom(4))
        s.link.send(HELLO, s.number(), struct.pack('<BII', VERSION, s.client, s.boot) + s.password)
        s.answers.pop(s.req, None)
        d = s.wait(s.req, HELLO)
        _, s.resumed, s.server, *_ = struct.unpack('<BBIHH', d)

    def reconnect(s):
        """dial again after the link broke; repeats the requests without an answer"""
        s.line.connect()
        s.hello()
        for req, (type, data) in s.waiting.items():
            s.link.send(type, req, data, F_RETRY)

    def number(s):
        s.req = s.req % 255 + 1
        return s.req

    def step(s):
        for m in s.line.step(s.link):
            if m.type == INVALIDATE:
                s.changed.append(struct.unpack('<IH', m.data)[0])
                s.link.send(INVALIDATE | REPLY, 0, m.data)
            else:
                s.answers[m.req] = m
        if s.link.dead:
            raise LinkLost('no answer')

    def ask(s, type, data=b''):
        """send a request without waiting for its answer"""
        while len(s.waiting) >= MAXPENDING and not s.waiting.keys() & s.answers.keys():
            s.step()
        req = s.number()
        s.waiting[req] = type, data
        s.link.send(type, req, data)
        return req

    def wait(s, req, type=None):
        while req not in s.answers:
            s.step()
        m = s.answers.pop(req)
        want = type or s.waiting.pop(req)[0]
        assert m.type == want | REPLY, m
        if m.flags & F_ERROR:
            raise DosError(m.data[0], m.data[1:])
        return m.data

    def call(s, type, data=b''):
        return s.wait(s.ask(type, data))

    # ---- the commands
    @staticmethod
    def name(n):
        return n.encode('cp437')

    def stat(s, name):
        return Stat(*struct.unpack('<IBHHI', s.call(STAT, s.name(name))))

    def diskspace(s):
        return struct.unpack('<HHHH', s.call(DISKSPACE))

    def open(s, name, mode=0, action=EXISTING, attr=0):
        return Opened(*struct.unpack('<HBIBHHI16s', s.call(OPEN, bytes((mode, action, attr)) + s.name(name))))

    def many(s, requests):
        """answers of several requests, sent without waiting in between"""
        reqs = collections.deque()
        for r in requests:
            if len(reqs) == MAXPENDING:
                yield s.wait(reqs.popleft())
            reqs.append(s.ask(*r))
        while reqs:
            yield s.wait(reqs.popleft())

    def read(s, h, page, count=1):
        return s.call(READ, struct.pack('<HIB', h, page, count))

    def read_all(s, h, size):
        return b''.join(s.many((READ, struct.pack('<HIB', h, p, 1)) for p in range((size + PAGE - 1) // PAGE)))

    def md5(s, h, page, count=1):
        d = s.call(MD5, struct.pack('<HIB', h, page, count))
        return [d[i:i + 16] for i in range(0, len(d), 16)]

    def write(s, h, off, data):
        for _ in s.many((WRITE, struct.pack('<HI', h, off + i) + data[i:i + PAGE]) for i in range(0, len(data), PAGE)):
            pass

    def trunc(s, h, size):
        s.call(TRUNC, struct.pack('<HI', h, size))

    def commit(s, h, op=COMMIT, when=None, base=None, abort=False):
        flags = (C_TIME if when else 0) | (C_BASE if base else 0) | (C_ABORT if abort else 0)
        d = s.call(op, struct.pack('<HBHH', h, flags, *(when or (0, 0))) + (base or b''))
        return struct.unpack('<IHH16s', d) if d else None

    def close(s, h, **k):
        return s.commit(h, CLOSE, **k)

    def lock(s, h, off, n):
        s.call(LOCK, struct.pack('<HII', h, off, n))

    def unlock(s, h, off, n):
        s.call(UNLOCK, struct.pack('<HII', h, off, n))

    def opendir(s, name=''):
        return struct.unpack('<HII16s', s.call(OPENDIR, s.name(name)))

    def dir(s, name=''):
        h, _, size, _ = s.opendir(name)
        d, out = s.read_all(h, size), []
        for i in range(0, len(d), 32):
            n, a, t, date, _, sz = struct.unpack_from('<11sB10xHHHI', d, i)
            n = n.decode('cp437')
            base, ext = n[:8].rstrip(), n[8:].rstrip()
            out.append(Entry(n.rstrip() if a & 8 else base + ('.' + ext if ext else ''), a, t, date, sz))
        return out

    def path_op(s, type, *names, attr=None):
        s.call(type, (b'' if attr is None else bytes((attr,))) + b'\0'.join(map(s.name, names)))

    def get(s, name):
        o = s.open(name)
        try:
            return s.read_all(o.handle, o.size)
        finally:
            s.close(o.handle)

    def put(s, name, data, **k):
        o = s.open(name, 1, REPLACE)
        s.write(o.handle, 0, data)
        return s.close(o.handle, **k)


def main():
    ap = argparse.ArgumentParser(description='Test client for ecnetd.py')
    ap.add_argument('--password', default='')
    ap.add_argument('server', metavar='HOST[:PORT]')
    ap.add_argument('command', choices='dir get put del md rd ren df'.split())
    ap.add_argument('names', nargs='*')
    a = ap.parse_args()
    host, _, port = a.server.partition(':')
    if len(a.names) < {'dir': 0, 'df': 0, 'ren': 2}.get(a.command, 1):
        ap.error('name missing')
    try:
        c = Client(SocketLine((host, int(port or PORT))), password=a.password)
        if a.command == 'dir':
            for e in c.dir(*a.names[:1]):
                kind = '<LABEL>' if e.attr & 8 else '<DIR>' if e.attr & 16 else e.size
                print(f'{e.name:12} {kind:>10}  {(e.date >> 9) + 1980}-{e.date >> 5 & 15:02}-{e.date & 31:02} '
                      f'{e.time >> 11:02}:{e.time >> 5 & 63:02}')
        elif a.command == 'get':
            data = c.get(a.names[0])
            with open((a.names[1:] or [a.names[0].replace('\\', '/').rpartition('/')[2]])[0], 'wb') as f:
                f.write(data)
        elif a.command == 'put':
            with open(a.names[0], 'rb') as f:
                c.put((a.names[1:] or [os.path.basename(a.names[0])])[0], f.read())
        elif a.command == 'df':
            spc, free, size, total = c.diskspace()
            print(f'{free * spc * size} of {total * spc * size} bytes free')
        else:
            c.path_op({'del': DELETE, 'md': MKDIR, 'rd': RMDIR, 'ren': RENAME}[a.command], *a.names)
        c.call(BYE)
    except (DosError, LinkLost, OSError) as e:
        sys.exit(f'{a.command}: {e}')


if __name__ == '__main__':
    main()
