#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Falk Ahlendorf
"""Tests for the ECNET server and link: python3 test_ecnet.py [-v]

Most of them run on a simulated serial line with its own clock, so they are
fast, repeatable and can lose and damage bytes."""
import hashlib, os, random, shutil, struct, subprocess, sys, tempfile, time, unittest
from unittest import mock
sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.realpath(__file__))
sys.path.insert(0, HERE)
import ecnetd
from ecnet_link import *
from ecnet_link import F_NAK
from ecnet_client import Client, SocketLine, LinkLost
from ecnet_proto import *


class World:
    """a server and its simulated clock"""
    def __init__(s, root, **k):
        s.time = 1000.0
        s.server = ecnetd.Server(root, clock=lambda: s.time, **k)
        s.lines = []

    def tick(s, dt):
        s.time += dt
        s.server.scan(s.time)
        for l in s.lines:
            l.move(dt)


class SimLine:
    """19200 baud each way, a delay for modem and network, and line errors"""
    def __init__(s, world, errors=0.0, seed=1, baud=19200, delay=0.02):
        s.world, s.errors, s.rnd = world, errors, random.Random(seed)
        s.rate, s.delay = baud / 10, delay
        s.sent = [0, 0]
        s.connect()
        world.lines.append(s)

    def connect(s):
        s.peer = ecnetd.Peer(s.world.server, 'sim')
        s.wires = [[bytearray(), [], 0.0], [bytearray(), [], 0.0]]    # queue, travelling, credit
        s.inbox, s.cut = bytearray(), False

    def hangup(s):
        s.peer.detach(); s.cut = True

    def now(s):
        return s.world.time

    def carry(s, i, dt):
        """bytes that arrive now at the other end of wire i"""
        w = s.wires[i]
        w[2] = min(w[2] + dt * s.rate, max(1.0, dt * s.rate + 1)) if w[0] else 0.0
        n = min(int(w[2]), len(w[0]))
        w[2] -= n
        s.sent[i] += n
        if n:
            data = bytearray()
            for b in w[0][:n]:
                r = s.rnd.random()
                if r < s.errors:
                    if r < s.errors / 3:
                        continue                              # lost
                    if r < s.errors * 2 / 3:
                        data.append(s.rnd.randrange(256))     # one too many
                    else:
                        b ^= 1 << s.rnd.randrange(8)
                data.append(b)
            del w[0][:n]
            w[1].append((s.now() + s.delay, data))
        out = b''
        while w[1] and w[1][0][0] <= s.now():
            out += w[1].pop(0)[1]
        return out

    def move(s, dt):
        if s.cut:
            return
        up = s.carry(0, dt)
        if up:
            s.peer.feed(up)
        if len(s.wires[1][0]) < 2048:
            more = s.peer.poll()
            if more is None:
                s.hangup()
                return
            s.wires[1][0] += more
        s.inbox += s.carry(1, dt)

    def step(s, link):
        if s.cut:
            raise LinkLost('cut')
        s.wires[0][0] += link.poll(s.now())
        s.world.tick(0.005)
        data = bytes(s.inbox); s.inbox.clear()
        return link.feed(data, s.now())


class Base(unittest.TestCase):
    def setUp(s):
        s.root = tempfile.mkdtemp(prefix='ecnet-test-')
        s.addCleanup(shutil.rmtree, s.root)
        s.world = World(s.root)

    def client(s, n=1, **k):
        return Client(SimLine(s.world, **k), client=n)

    def host(s, name, data=None):
        p = os.path.join(s.root, name)
        if data is None:
            with open(p, 'rb') as f:
                return f.read()
        with open(p, 'wb') as f:
            f.write(data)
        s.assertFalse(s.leftovers())

    def leftovers(s):
        return [n for _, _, f in os.walk(s.root) for n in f if n.startswith('.ecnet')]

    def error(s, code, f, *a, **k):
        with s.assertRaises(DosError) as e:
            f(*a, **k)
        s.assertEqual(hex(e.exception.code), hex(code))
        return e.exception.detail

    def wait(s, c, seconds):
        end = s.world.time + seconds
        while s.world.time < end:
            c.step()


class LinkTest(unittest.TestCase):
    def test_crc_as_xfer3(s):
        s.assertEqual(crc16(b'123456789'), 0x29B1)

    def test_xfer3_layout(s):
        # the READY frame recorded from XFER3 on the real machine
        f = FrameReader().feed(bytes.fromhex('C0070000000000 51C6C0'))
        s.assertEqual(f, [Frame(7, 0, 0, 0, 0, b'')])

    def test_all_bytes_and_no_plus(s):
        for i in range(0, 256, 128):
            f = Frame(0x22, 0x2B, 0xC0, 0xDB, 0, bytes(range(i, i + 128)))
            wire = encode(f)
            s.assertNotIn(b'+', wire)
            s.assertNotIn(0xFF, wire)
            s.assertNotIn(0xC0, wire[1:-1])
            s.assertEqual(FrameReader().feed(b'\r\nCONNECT 19200\r\n' + wire), [f])

    def test_damaged_and_endless(s):
        r = FrameReader()
        wire = bytearray(encode(Frame(0x22, 1, 2, 3, 0, b'hello')))
        wire[5] ^= 1
        s.assertEqual(r.feed(wire), [None])
        s.assertEqual(r.feed(b'x' * 100000), [])
        s.assertLess(len(r.buf), 200)
        s.assertEqual(r.feed(bytes([FEND]) + encode(Frame(0x22, 1, 2, 3, 0, b'')))[-1], Frame(0x22, 1, 2, 3, 0, b''))

    def pair(s):
        a, b = Link(nonce=b'abcd'), Link()
        for _ in range(2):
            b.feed(a.poll(0), 0); a.feed(b.poll(0), 0)
        s.assertTrue(a.up and b.up)
        return a, b

    def test_lost_frame_is_asked_for(s):
        a, b = s.pair()
        for i in range(3):
            a.send(0x24, i, b'%d' % i)
        frames = [encode(f) for f in FrameReader().feed(a.poll(0))]
        s.assertEqual([m.req for m in b.feed(frames[0] + frames[2], 0)], [0])
        a.feed(b.poll(0), 0)                                  # NAK, long before the timeout
        s.assertEqual([m.req for m in b.feed(a.poll(0.1), 0.1)], [1, 2])
        s.assertEqual(a.stats['timeouts'], 0)

    def test_answer_between_the_frames_of_a_request(s):
        a, b = s.pair()
        parts = [Frame(0x24, 0, 0, 7, F_MORE, b'x' * 132), Frame(0xC0, 1, 0, 0, 0, b'invali'), Frame(0x24, 2, 0, 7, 0, b'y')]
        got = b.feed(b''.join(map(encode, parts)), 0)
        s.assertEqual([(m.type, m.data) for m in got], [(0xC0, b'invali'), (0x24, b'x' * 132 + b'y')])

    def test_window_and_wrap(s):
        a, b = s.pair()
        got = []
        for i in range(700):
            a.send(0x24, i & 0xFF, b'%d' % i)
        t = 0.0
        while len(got) < 700:
            t += 0.01
            out = a.poll(t)
            s.assertLessEqual(len(FrameReader().feed(out)), WINDOW)
            got += b.feed(out, t); a.feed(b.poll(t), t)
        s.assertEqual([int(m.data) for m in got], list(range(700)))

    def test_repeat_is_not_delivered_twice(s):
        a, b = s.pair()
        a.send(0x24, 1, b'x')
        wire = a.poll(0)
        s.assertEqual(len(b.feed(wire, 0)), 1)
        b.poll(0)                                             # this acknowledgement gets lost
        s.assertEqual(b.feed(a.poll(RTO + .1), RTO), [])
        a.feed(b.poll(RTO), RTO)
        s.assertFalse(a.unacked)

    def test_dead(s):
        a, _ = s.pair()
        a.send(0x24, 1, b'x')
        for t in range(40):
            a.poll(t)
        s.assertTrue(a.dead)


class FileTest(Base):
    def test_dir(s):
        s.host('readme.txt', b'hi'); s.host('A long name.html', b''); s.host('.hidden', b'')
        s.host('grün.txt', b''); s.host('con.txt', b''); s.host('日本.txt', b'')
        os.mkdir(s.root + '/sub'); s.host('sub/x', b'123')
        os.symlink('/etc', s.root + '/etc')
        c = s.client()
        names = {e.name: e for e in c.dir()}
        s.assertEqual(set(names), {'ECNET', 'README.TXT', 'ALONGN~1.HTM', 'GRÜN.TXT', 'CON~1.TXT',
                                   'FILE~1.TXT', 'SUB'})
        s.assertEqual((names['README.TXT'].size, names['SUB'].attr), (2, 0x10))
        s.assertEqual([e.name for e in c.dir('\\SUB')], ['.', '..', 'X'])
        s.assertEqual(c.get('\\sub\\x'), b'123')
        s.error(E_NOPATH, c.dir, '\\NOPE\\X')
        s.error(E_NOPATH, c.stat, '\\..\\X')
        s.error(E_DENIED, c.stat, '\\ETC')                     # leads out of the folder
        s.error(E_DENIED, c.stat, '\\ETC\\PASSWD')

    def test_aliases_stay(s):
        s.host('longname two.txt', b'2')
        c = s.client()
        s.assertEqual(c.get('LONGNA~1.TXT'), b'2')
        s.host('longname a.txt', b'a')
        s.assertEqual(c.get('LONGNA~1.TXT'), b'2')
        s.assertEqual(c.get('LONGNA~2.TXT'), b'a')

    def test_round_trip(s):
        c = s.client()
        for n in (0, 1, 511, 512, 513, 20000):
            data = random.Random(n).randbytes(n)
            size, _, _, md5 = c.put('T.BIN', data, when=(0x6000, 0x2D98))
            s.assertEqual((size, md5), (n, hashlib.md5(data).digest()))
            s.assertEqual(s.host('T.BIN'), data)
            s.assertEqual(c.get('T.BIN'), data)
            st = c.stat('T.BIN')
            s.assertEqual((st.time, st.date, st.size), (0x6000, 0x2D98, n))
        s.assertFalse(s.leftovers())

    def test_md5(s):
        data = random.Random(5).randbytes(3000)
        s.host('F', data)
        c = s.client()
        o = c.open('F')
        s.assertEqual(o.md5, hashlib.md5(data).digest())
        s.assertEqual(c.md5(o.handle, 0, 32), [hashlib.md5(data[i:i + 512]).digest() for i in range(0, 3000, 512)])
        h, _, size, md5 = c.opendir()
        s.assertEqual(md5, hashlib.md5(c.read_all(h, size)).digest())
        s.assertEqual(c.opendir()[3], md5)
        s.host('G', b'')
        s.assertNotEqual(c.opendir()[3], md5)

    def test_random_edits_match_a_local_file(s):
        for seed in range(12):
            rnd = random.Random(seed)
            model = bytearray(rnd.randbytes(rnd.randrange(4000)))
            s.host('E', model)
            c = s.client(seed + 1, baud=10**6, delay=0)
            h = c.open('E', 2).handle
            for _ in range(60):
                op, off = rnd.random(), rnd.randrange(5000)
                if op < .6:
                    d = rnd.randbytes(rnd.randrange(1, 900))
                    c.write(h, off, d)
                    model.extend(bytes(max(0, off + len(d) - len(model))))
                    model[off:off + len(d)] = d
                elif op < .75:
                    c.trunc(h, off)
                    del model[off:]
                    model.extend(bytes(off - len(model)))
                elif op < .85:
                    c.commit(h)
                    s.assertEqual(s.host('E'), model)
                else:
                    s.assertEqual(c.read_all(h, len(model) + 1), model)
                    s.assertEqual(c.md5(h, 0, 32), [hashlib.md5(model[i:i + 512]).digest()
                                                    for i in range(0, len(model), 512)])
            c.close(h)
            s.assertEqual(s.host('E'), model)

    def test_nothing_visible_before_commit(s):
        s.host('F', b'old')
        a, b = s.client(1), s.client(2)
        h = a.open('F', 0x41, REPLACE).handle
        a.write(h, 0, b'new contents')
        s.assertEqual(s.host('F'), b'old')
        s.assertEqual(b.read(b.open('F', 0x40).handle, 0), b'old')
        a.close(h)
        s.assertEqual(s.host('F'), b'new contents')

    def test_open_errors(s):
        s.host('F', b''); s.host('RO', b'x'); os.chmod(s.root + '/RO', 0o444); os.mkdir(s.root + '/D')
        c = s.client()
        s.error(E_NOFILE, c.open, 'NO')
        s.error(E_NOPATH, c.open, 'NO\\NO')
        s.error(E_EXISTS, c.open, 'F', 2, NEW)
        s.error(E_DENIED, c.open, 'RO', 2)
        s.error(E_DENIED, c.open, 'RO', 1, REPLACE)
        s.error(E_DENIED, c.open, 'D')
        s.error(E_DENIED, c.open, 'NUL', 1, REPLACE)
        s.error(E_HANDLE, c.read, 99, 0)
        s.error(E_DENIED, c.write, c.open('F').handle, 0, b'x')
        s.assertEqual(c.read(c.open('F', 1).handle, 0), b'')   # to fill up pages
        s.error(E_FUNCTION, c.call, 0x7F)
        s.error(E_PARAM, c.call, READ, b'x')

    def test_abort_and_vanishing_client(s):
        s.host('F', b'old')
        c = s.client()
        o = c.open('F', 1, REPLACE)
        s.assertEqual((o.size, o.md5), (3, hashlib.md5(b'old').digest()))       # as it was
        h = o.handle; c.write(h, 0, b'x'); c.close(h, abort=True)
        h = c.open('N', 1, NEW).handle; c.write(h, 0, b'x'); c.close(h, abort=True)
        s.assertEqual((s.host('F'), os.listdir(s.root)), (b'old', ['F']))
        h = c.open('F', 1, REPLACE).handle; c.write(h, 0, b'x')
        c.line.hangup()
        d = s.client(2)
        s.error(E_SHARE, d.open, 'F')
        s.wait(d, 125)
        s.assertEqual(d.get('F'), b'old')

    def test_names(s):
        c = s.client()
        c.path_op(MKDIR, 'D'); s.error(E_DENIED, c.path_op, MKDIR, 'D')
        c.put('D\\F', b'x')
        s.error(E_DENIED, c.path_op, RMDIR, 'D')
        c.path_op(RENAME, 'D\\F', 'G')
        c.path_op(RMDIR, 'D')
        s.error(E_NOFILE, c.path_op, RENAME, 'NO', 'H')
        c.put('H', b'')
        s.error(E_DENIED, c.path_op, RENAME, 'G', 'H')
        h = c.open('G').handle
        s.error(E_SHARE, c.path_op, DELETE, 'G')
        c.close(h)
        c.path_op(SETATTR, 'G', attr=0x23)
        s.assertEqual(c.stat('G').attr, 0x23)
        s.error(E_DENIED, c.path_op, DELETE, 'G')
        c.path_op(SETATTR, 'G', attr=0x20)
        s.assertEqual(c.stat('G').attr, 0x20)
        c.path_op(DELETE, 'G')
        s.assertEqual(os.listdir(s.root), ['H'])
        s.error(E_DENIED, c.path_op, RMDIR, '')
        spc, free, size, total = c.diskspace()
        s.assertTrue(0 < free <= total and spc * size == 32768)

    def test_left_over_files(s):
        name = os.path.join(s.root, '.ecnet-abcd1234')
        keep = os.path.join(s.root, '.ecnet-notes')
        for n in (name, keep):
            open(n, 'w').close()
        ecnetd.remove_old(s.root, lambda m: None)
        s.assertTrue(os.path.exists(name))                    # may be of another server
        real, ecnetd.time.time = ecnetd.time.time, lambda: real() + 90000
        try:
            ecnetd.remove_old(s.root, lambda m: None)
        finally:
            ecnetd.time.time = real
        s.assertFalse(os.path.exists(name))
        s.assertTrue(os.path.exists(keep))
        os.unlink(keep)

    def test_full_disk(s):
        s.host('F', b'old')
        c = s.client()
        h = c.open('F', 1, REPLACE).handle
        c.write(h, 0, b'new')
        real = s.world.server.build

        def full(*a):
            raise OSError(28, 'full')
        s.world.server.build = full
        s.error(E_FULL, c.close, h)
        s.assertEqual(s.host('F'), b'old')
        s.world.server.build = real                           # room again: the data is still there
        c.close(h)
        s.assertEqual(s.host('F'), b'new')


class SharingTest(Base):
    def test_share_modes(s):
        s.host('F', b'x' * 1000)
        a, b = s.client(1), s.client(2)
        r, w, rw = 0, 1, 2
        COMPAT, ALL, WRITE_, READ_, NONE = 0, 0x10, 0x20, 0x30, 0x40
        for first, second, ok in (
                (COMPAT | r, COMPAT | r, 1), (COMPAT | r, COMPAT | rw, 0), (COMPAT | rw, COMPAT | r, 0),
                (ALL | r, NONE | r, 0), (WRITE_ | r, NONE | r, 1), (WRITE_ | r, NONE | w, 0),
                (READ_ | w, NONE | r, 0), (READ_ | w, NONE | w, 1), (NONE | rw, NONE | rw, 1),
                (NONE | w, WRITE_ | r, 0), (COMPAT | r, WRITE_ | r, 1)):
            h = a.open('F', first).handle
            if ok:
                b.close(b.open('F', second).handle)
            else:
                s.error(E_SHARE, b.open, 'F', second)
            a.close(h)
        h = [a.open('F', 2).handle, a.open('F', 0).handle]    # one computer may, as without SHARE
        for x in h:
            a.close(x)

    def test_locks(s):
        s.host('F', b'0' * 1000)
        a, b = s.client(1), s.client(2)
        x, y = a.open('F', 0x42).handle, b.open('F', 0x42).handle
        a.lock(x, 100, 50)
        s.error(E_LOCK, b.lock, y, 149, 10)
        s.error(E_LOCK, b.write, y, 140, b'x')
        s.error(E_LOCK, b.read, y, 0)
        s.assertEqual(len(b.call(READ, struct.pack('<HIBII', y, 0, 1, 150, 50))), 512)   # only these are wanted
        s.error(E_LOCK, b.call, READ, struct.pack('<HIBII', y, 0, 1, 149, 2))
        b.lock(y, 150, 10)
        s.error(E_LOCK, a.unlock, x, 100, 49)
        a.write(x, 100, b'A' * 50)
        s.assertEqual(s.host('F'), b'0' * 1000)
        out = a.call(UNLOCK, struct.pack('<HII', x, 100, 50)) # commits
        s.assertEqual(out[-16:], hashlib.md5(s.host('F')).digest())
        s.assertEqual(s.host('F'), b'0' * 100 + b'A' * 50 + b'0' * 850)
        b.lock(y, 100, 50)
        s.assertEqual(b.changed, [s.world.server.file_id(s.root + '/F')])   # known before the lock is granted
        s.assertEqual(b.read(y, 0)[100:150], b'A' * 50)
        b.close(y)
        a.lock(x, 100, 60)                                    # closing removed b's locks

    def test_two_writers_are_merged(s):
        s.host('F', b'0' * 2000)
        a, b = s.client(1), s.client(2)
        x, y = a.open('F', 0x42).handle, b.open('F', 0x42).handle
        a.write(x, 0, b'A' * 700); b.write(y, 700, b'B' * 700)
        a.close(x); b.close(y)
        s.assertEqual(s.host('F'), b'A' * 700 + b'B' * 700 + b'0' * 600)
        s.assertEqual(os.listdir(s.root), ['F'])

    def test_counter(s):
        """two computers count up in the same file, with locks"""
        s.host('N', b'000000')
        cs = [s.client(1), s.client(2, seed=2)]
        hs = [c.open('N', 0x42).handle for c in cs]
        rnd, done = random.Random(3), 0
        while done < 30:
            i = rnd.randrange(2)
            c, h = cs[i], hs[i]
            c.lock(h, 0, 6)
            s.error(E_LOCK, cs[1 - i].lock, hs[1 - i], 0, 6)
            c.write(h, 0, b'%06d' % (int(c.read(h, 0)) + 1))
            c.unlock(h, 0, 6)
            done += 1
        s.assertEqual(s.host('N'), b'000030')


class HostChangeTest(Base):
    def test_reader_is_told(s):
        s.host('F', b'one')
        c = s.client()
        o = c.open('F')
        s.host('F', b'two!')
        s.wait(c, 2)
        s.assertEqual(c.changed, [o.id])
        s.assertEqual(c.read(o.handle, 0), b'two!')
        s.assertFalse(next(iter(s.world.server.sessions.values())).pending)

    def test_write_after_being_told_is_no_conflict(s):
        s.host('F', b'one')
        c = s.client()
        h = c.open('F', 2).handle
        s.host('F', b'two!')
        s.wait(c, 2)
        c.write(h, 0, b'T'); c.close(h)
        s.assertEqual((s.host('F'), os.listdir(s.root)), (b'Two!', ['F']))

    def conflict(s, close):
        s.host('F.TXT', b'one' * 300); s.host('F.C01', b'taken')
        c = s.client()
        h = c.open('F.TXT', 2).handle
        c.write(h, 0, b'PC')
        s.host('F.TXT', b'HOST')
        s.assertEqual(s.error(E_CONFLICT, close(c), h), b'F.C02')
        s.assertEqual(s.host('F.TXT'), b'HOST')
        s.assertEqual(s.host('F.C02'), b'PCe' + b'one' * 299)
        s.assertEqual(s.host('F.C01'), b'taken')
        return c, h

    def test_conflict_at_close(s):
        c, h = s.conflict(lambda c: c.close)
        s.error(E_HANDLE, c.close, h)

    def test_conflict_at_commit(s):
        c, h = s.conflict(lambda c: c.commit)
        c.write(h, 0, b'P'); c.close(h)
        s.assertEqual(s.host('F.TXT'), b'POST')

    def test_same_change_is_no_conflict(s):
        s.host('F', b'one')
        c = s.client()
        h = c.open('F', 1, REPLACE).handle
        c.write(h, 0, b'same'); s.host('F', b'same')
        c.close(h)
        s.assertEqual(os.listdir(s.root), ['F'])

    def test_deleted_on_the_host(s):
        s.host('F', b'0123456789')
        c = s.client()
        h = c.open('F', 2).handle
        c.write(h, 2, b'xx')
        os.unlink(s.root + '/F')
        c.close(h)
        s.assertEqual(s.host('F'), b'01xx456789')

    def test_snapshot_that_failed_is_not_used(s):
        s.host('F', b'one' * 1000)
        c = s.client()
        h = c.open('F', 2).handle

        def full(src, dst, size):
            dst.write(src.read(1000))
            raise OSError(28, 'full')
        with mock.patch('ecnetd.shutil.copyfileobj', full), mock.patch('ecnetd.clone', lambda *a: False):
            s.error(E_FULL, c.write, h, 0, b'PC')
        c.write(h, 0, b'PC')
        s.host('F', b'HOST')
        s.assertEqual(s.error(E_CONFLICT, c.close, h), b'F.C01')
        s.assertEqual(s.host('F.C01'), b'PCe' + b'one' * 999)

    def without_snapshot(s, change, code):
        """the old contents are needed and gone: an error, and nothing is made up"""
        with mock.patch.multiple(ecnetd, SNAPSHOT_MAX=5, clone=lambda *a: False):
            s.host('F', b'0123456789')
            c = s.client()
            h = c.open('F', 2).handle
            c.write(h, 5, b'PC')
            change()
            before = {n: s.host(n) for n in os.listdir(s.root)}
            s.error(code, c.commit, h)
            s.error(code, c.close, h)
            c.close(h, abort=True)
            s.assertEqual({n: s.host(n) for n in os.listdir(s.root)}, before)
            s.assertFalse(s.leftovers())

    def test_deleted_without_snapshot(s):
        s.without_snapshot(lambda: os.unlink(s.root + '/F'), E_NOFILE)

    def test_changed_without_snapshot(s):
        s.without_snapshot(lambda: s.host('F', b'something else'), E_GENERAL)

    def test_changed_before_the_first_write(s):
        """the client writes before it has heard of the change"""
        for change, code in ((lambda: s.host('F', b'something else'), E_GENERAL),
                             (lambda: os.unlink(s.root + '/F'), E_NOFILE)):
            s.host('F', b'0123456789')
            c = s.client()
            h = c.open('F', 2).handle
            change()
            c.write(h, 5, b'PC')
            s.error(code, c.close, h)
            c.close(h, abort=True)
            s.assertFalse(os.path.exists(s.root + '/F.C01'))

    def test_without_snapshot_but_not_needed(s):
        """nothing of the old contents is left: all is as usual"""
        with mock.patch.multiple(ecnetd, SNAPSHOT_MAX=5, clone=lambda *a: False):
            for old, cut in ((b'0123456789', True), (b'', False)):
                s.host('F', old)
                c = s.client()
                h = c.open('F', 2).handle
                if cut:
                    c.trunc(h, 0)
                c.write(h, 0, b'new')
                os.unlink(s.root + '/F')
                c.close(h)
                s.assertEqual(s.host('F'), b'new')
            s.host('E', b'')
            c = s.client()
            h = c.open('E', 2).handle
            c.write(h, 3, b'new'); s.host('E', b'HOST')
            s.assertEqual(s.error(E_CONFLICT, c.close, h), b'E.C01')
            s.assertEqual(s.host('E.C01'), b'\0\0\0new')
            c = s.client()
            s.host('F', b'0123456789')
            h = c.open('F', 1, REPLACE).handle
            c.write(h, 0, b'new'); s.host('F', b'HOST')
            s.assertEqual(s.error(E_CONFLICT, c.close, h), b'F.C01')
            s.assertEqual(s.host('F.C01'), b'new')

    def test_changed_while_it_is_stored(s):
        """the host is faster than COMMIT: the second attempt sees the conflict"""
        for gone in (False, True):
            s.host('F', b'one' * 1000)
            c = s.client()
            h = c.open('F', 2).handle
            c.write(h, 700, b'PC')
            real, n = s.world.server.build, []

            def build(*a, **k):
                out = real(*a, **k)
                if not n:
                    n.append(1)
                    os.unlink(s.root + '/F')
                    if not gone:
                        with open(s.root + '/F', 'wb') as f:
                            f.write(b'HOST')
                return out
            with mock.patch.object(s.world.server, 'build', build):
                if gone:
                    c.close(h)
                else:
                    s.assertEqual(s.error(E_CONFLICT, c.close, h), b'F.C01')
                    s.assertEqual(s.host('F'), b'HOST')
            want = bytearray(b'one' * 1000); want[700:702] = b'PC'
            s.assertEqual(s.host('F' if gone else 'F.C01'), want)
            s.assertFalse(s.leftovers())

    def test_changed_without_a_trace(s):
        """same size and time, so the kept MD5s are wrong: the file is read again"""
        s.host('F', b'one' * 1000)
        t = os.stat(s.root + '/F').st_mtime_ns
        c = s.client()
        h = c.open('F', 2).handle
        with open(s.root + '/F', 'r+b') as f:
            f.write(b'two' * 1000)
        os.utime(s.root + '/F', ns=(t, t))
        c.write(h, 0, b'PC'); c.close(h)
        s.assertEqual(s.host('F'), b'PCo' + b'two' * 999)

    def test_only_the_time(s):
        """the MD5s are kept, and are right"""
        s.host('F', b'one' * 1000)
        c = s.client()
        h = c.open('F', 2).handle
        with mock.patch('ecnetd.pages_of', side_effect=AssertionError):
            c.commit(h, when=(0x1234, 0x5678))
        s.host('F', b'two!')
        s.assertEqual(c.commit(h)[3], hashlib.md5(b'two!').digest())

    def test_closed_handle_leaves_nothing_pending(s):
        s.host('F', b'one')
        a, b = s.client(1), s.client(2)
        h, k = a.open('F').handle, b.open('F').handle
        ses, other = s.world.server.sessions.values()
        node = ses.handles[h].node
        s.host('F', b'two!')
        s.world.server.refresh(node)
        s.world.server.drop(ses, h)
        s.assertEqual((ses.pending, list(other.pending)), ({}, [node.id]))

    def test_known_base(s):
        """what the driver does with unsent pages after a power failure"""
        s.host('F', b'one')
        c = s.client()
        base = c.open('F').md5
        s.world.server.end_session(next(iter(s.world.server.sessions.values())))
        c = s.client(1)
        h = c.open('F', 2).handle; c.write(h, 0, b'X'); c.close(h, base=base)
        s.assertEqual(s.host('F'), b'Xne')
        h = c.open('F', 2).handle; c.write(h, 0, b'Y')
        s.assertEqual(s.error(E_CONFLICT, c.close, h, base=base), b'F.C01')
        s.assertEqual((s.host('F'), s.host('F.C01')), (b'Xne', b'Yne'))


class SessionTest(Base):
    def test_password(s):
        s.world.server.password = 'geheim'
        s.error(E_PASSWORD, s.client)
        c = Client(SimLine(s.world), password='geheim')
        s.assertEqual(len(c.dir()), 1)

    def test_no_request_before_hello(s):
        line = SimLine(s.world)
        l = Link(nonce=b'1234')
        l.send(STAT, 1, b'')
        got = []
        while not got:
            got = line.step(l)
        s.assertEqual((got[0].flags, got[0].data), (F_ERROR, bytes([E_LOGIN])))

    def test_resume(s):
        """cut the line at every possible moment of a rename and a commit"""
        for cut in range(0, 60, 3):
            s.host('A', b'old')
            c = s.client(1)
            h = c.open('A', 0x42).handle
            c.lock(h, 0, 10)
            c.put('T%d' % cut, b'')
            c.write(h, 0, b'new')
            a = c.ask(COMMIT, struct.pack('<HBHH', h, 0, 0, 0))
            b = c.ask(RENAME, b'T%d\0U%d' % (cut, cut))
            for _ in range(cut):
                c.step()
            c.line.hangup()
            s.world.tick(20)
            c.reconnect()
            s.assertTrue(c.resumed)
            c.wait(a); c.wait(b)                              # no error although it may have been done before
            s.assertEqual(s.host('A'), b'new')
            c.unlock(h, 0, 10)
            c.close(h)
            s.assertTrue(os.path.exists(s.root + '/U%d' % cut))

    def test_restarted_computer(s):
        s.host('F', b'old')
        c = s.client(1)
        c.open('F', 0x12)
        c.line.hangup()
        d = s.client(1)                                       # same computer, new boot number
        s.assertFalse(d.resumed)
        d.close(d.open('F', 0x12).handle)

    def test_two_computers_with_one_number(s):
        s.host('F', b'old')
        c, d = s.client(1), s.client(1)                       # one disk is a copy of the other
        h = c.open('F', 0x42).handle
        c.write(h, 0, b'new'); d.call(PING); c.close(h)
        s.assertEqual(s.host('F'), b'new')

    def test_told_after_reconnect(s):
        s.host('F', b'one')
        c = s.client()
        o = c.open('F')
        c.line.hangup()
        s.host('F', b'two!')
        s.world.tick(2)
        c.reconnect()
        s.wait(c, 1)
        s.assertEqual(c.changed, [o.id])


class ErrorTest(Base):
    def test_bad_line(s):
        """1 of 1000 bytes lost, added or changed"""
        for seed in range(6):
            c = s.client(seed + 1, errors=0.001, seed=seed)
            data = random.Random(seed).randbytes(30000)
            c.put('T.BIN', data)
            s.assertEqual(s.host('T.BIN'), data)
            s.assertEqual(c.get('T.BIN'), data)
            s.assertGreater(c.link.reader.bad + c.line.peer.link.reader.bad, 0)

    def test_speed(s):
        """at 19200 baud, with the delay of a modem on a WLAN"""
        out = []
        for delay in (0.0, 0.02, 0.05, 0.1):
            c = s.client(1, delay=delay)
            data = random.Random(1).randbytes(65536)
            t = s.world.time; c.put('T.BIN', data); up = 65536 / (s.world.time - t)
            t = s.world.time; c.get('T.BIN'); down = 65536 / (s.world.time - t)
            t = s.world.time; o = c.open('T.BIN'); check = s.world.time - t
            c.close(o.handle)
            out.append(f'{delay * 1000:3.0f} ms each way: put {up:.0f}, get {down:.0f} bytes/s, open with MD5 {check * 1000:.0f} ms')
            if delay <= 0.05:
                s.assertGreater(min(up, down), 1500)
        if '-v' in sys.argv:
            print('\n' + '\n'.join(out), file=sys.stderr)


class TcpTest(unittest.TestCase):
    def test_programs(s):
        with tempfile.TemporaryDirectory() as root:
            p = subprocess.Popen([sys.executable, '-B', HERE + '/ecnetd.py', '-v', '--listen', '127.0.0.1:0', root],
                                 stdout=subprocess.PIPE, text=True)
            try:
                port = int(p.stdout.readline().rsplit(':', 1)[1])
                a, b = (Client(SocketLine(('127.0.0.1', port))) for _ in range(2))
                data = random.Random(1).randbytes(100000)
                a.put('X.BIN', data)
                s.assertEqual(b.get('X.BIN'), data)
                a.line.hangup(); a.reconnect()
                s.assertTrue(a.resumed)
                o = b.open('X.BIN')
                with open(root + '/X.BIN', 'ab') as f:
                    f.write(b'!')
                end = time.time() + 5
                while not b.changed and time.time() < end:
                    b.step()
                s.assertEqual(b.changed, [o.id])
                r = subprocess.run([sys.executable, '-B', HERE + '/ecnet_client.py', f'127.0.0.1:{port}', 'dir'],
                                   capture_output=True, text=True, timeout=10)
                s.assertIn('X.BIN            100001', r.stdout)
                a.line.hangup(); b.line.hangup()
            finally:
                p.terminate(); p.wait(); p.stdout.close()
            s.assertEqual(p.returncode, 0)

    def test_name_that_is_not_utf8(s):
        """the log must not stop the server"""
        with tempfile.TemporaryDirectory() as root:
            name = os.fsencode(root) + b'/M\xfcller.txt'
            with open(name, 'wb') as f:
                f.write(b'one')
            p = subprocess.Popen([sys.executable, '-B', HERE + '/ecnetd.py', '-v', '--listen', '127.0.0.1:0', root],
                                 stdout=subprocess.PIPE, env={**os.environ, 'PYTHONIOENCODING': 'utf-8:strict'})
            try:
                c = Client(SocketLine(('127.0.0.1', int(p.stdout.readline().rsplit(b':', 1)[1]))))
                o = c.open('MLLER~1.TXT')
                with open(name, 'ab') as f:
                    f.write(b'!')
                end = time.time() + 5
                while not c.changed and time.time() < end:
                    c.step()
                s.assertEqual(c.changed, [o.id])
                s.assertEqual(c.read(o.handle, 0), b'one!')
                c.line.hangup()
            finally:
                p.terminate(); p.wait(); p.stdout.close()
            s.assertEqual(p.returncode, 0)


if __name__ == '__main__':
    unittest.main()
