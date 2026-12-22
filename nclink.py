#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Falk Ahlendorf
"""nclink.py - serve a host folder to Norton Commander 4 "Commander Link".

NC (in an emulator or on a real machine) is the master, this script is the slave.  NC sees the
folder as drive C: of the other computer and can browse, copy both ways,
make/rename/delete directories and delete files.

Connection to 86Box (COM port device):
  Named Pipe (COM), mode Server, path P   ->  nclink.py --pipe P DIR
     (86Box uses the FIFOs P.in and P.out; start order does not matter)
  Virtual Console (COM), Run custom command, command
                         python3 .../nclink.py --tty "$PTY" DIR
     (86Box starts the script with the virtual machine)
  86Box automation socket, COM port device "automation":
                                              nclink.py --automation SOCK DIR
  real serial port:  nclink.py --tty /dev/ttyUSB0 --baud 19200 DIR

In NC: F9, Left (or Right), Link, choose the COM port, Master, Link.

The protocol was worked out from recordings of two NC 4 instances; see
the notes at the end of this file.
"""
import argparse, errno, os, select, socket, stat, sys, time, json

# ----------------------------------------------------------------- transports
class Transport:
    """byte pipe with a receive buffer; subclasses provide fill and send"""
    trace = None                 # file for a byte log (--trace)

    def __init__(s):
        s.buf = bytearray()
    def log_bytes(s, d, data):
        if s.trace and data:
            more = f' ..{len(data)}' if len(data) > 24 else ''
            s.trace.write(f'{time.monotonic():.3f} {d} {data[:24].hex(" ")}{more}\n'); s.trace.flush()
    def got(s, data):
        s.log_bytes('<', data); s.buf += data
    def write(s, data):
        s.log_bytes('>', data); s.send(data)
    def get(s, timeout):
        """one byte or None after timeout seconds"""
        end = time.monotonic() + timeout
        while not s.buf:
            left = end - time.monotonic()
            if left <= 0:
                return None
            s.fill(min(left, 0.5))
        b = s.buf[0]; del s.buf[0]
        return b
    def read(s, n, timeout):
        out = bytearray()
        for _ in range(n):
            b = s.get(timeout)
            if b is None:
                return None
            out.append(b)
        return bytes(out)
    def flush_input(s):
        s.fill(0); s.buf.clear()


class FdTransport(Transport):
    def __init__(s, rfd, wfd):
        super().__init__(); s.rfd, s.wfd = rfd, wfd
    def fill(s, timeout):
        r, _, _ = select.select([s.rfd], [], [], timeout)
        if r:
            d = os.read(s.rfd, 4096)
            if not d:
                raise EOFError
            s.got(d)
    def send(s, d):
        while d:
            n = os.write(s.wfd, d); d = d[n:]


class TtyTransport(FdTransport):
    """a terminal device: the pty 86Box made ($PTY) or a real serial port"""
    def __init__(s, path, baud=None):
        import termios, tty
        fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
        tty.setraw(fd)
        if baud:
            a = termios.tcgetattr(fd)
            a[4] = a[5] = getattr(termios, f'B{baud}')
            a[2] = (a[2] & ~(termios.CRTSCTS | termios.PARENB | termios.CSTOPB)) | termios.CLOCAL | termios.CREAD
            termios.tcsetattr(fd, termios.TCSANOW, a)
        super().__init__(fd, fd)


class PipeTransport(Transport):
    """client end of 86Box's 'Named Pipe (COM)': reads P.out, writes P.in"""
    def __init__(s, path, log):
        super().__init__(); s.path, s.log = path, log; s.rfd = s.wfd = None
        for suffix in ('.in', '.out'):
            p = path + suffix
            if not os.path.exists(p):
                os.mkfifo(p, 0o600)
            elif not stat.S_ISFIFO(os.stat(p).st_mode):
                sys.exit(f'{p} exists and is not a FIFO')
        s.open()
    def open(s):
        s.close()
        s.rfd = os.open(s.path + '.out', os.O_RDONLY | os.O_NONBLOCK)
        s.log(f'waiting for 86Box on {s.path}.in/.out')
    def close(s):
        for fd in (s.rfd, s.wfd):
            if fd is not None:
                os.close(fd)
        s.rfd = s.wfd = None
    def connect_out(s):
        if s.wfd is None:
            try:
                s.wfd = os.open(s.path + '.in', os.O_WRONLY | os.O_NONBLOCK)
                s.log('86Box connected')
            except OSError as e:
                if e.errno != errno.ENXIO:
                    raise
    def fill(s, timeout):
        s.connect_out()
        r, _, _ = select.select([s.rfd], [], [], timeout)
        if r:
            d = os.read(s.rfd, 4096)
            if not d:            # writer went away (86Box closed): wait again
                s.log('86Box disconnected')
                if s.wfd is not None:
                    os.close(s.wfd); s.wfd = None
                time.sleep(0.2)
                raise EOFError
            s.got(d)
    def send(s, d):
        s.connect_out()
        if s.wfd is None:
            return               # nobody listening: bytes are lost like on a cable
        while d:
            try:
                n = os.write(s.wfd, d); d = d[n:]
            except BlockingIOError:
                select.select([], [s.wfd], [], 1)
            except BrokenPipeError:
                os.close(s.wfd); s.wfd = None; return


class AutomationTransport(Transport):
    """COM port of an 86Box automation socket (serial1_device=automation)"""
    def __init__(s, path, port=1):
        super().__init__(); s.port = port
        s.k = socket.socket(socket.AF_UNIX); s.k.connect(path); s.f = s.k.makefile('rwb')
        s.pos = s.cmd(f'serial read {port}')['pos']
    def cmd(s, line):
        s.f.write(line.encode() + b'\n'); s.f.flush()
        r = json.loads(s.f.readline())
        if not r.get('ok'):
            raise OSError(line, r)
        return r
    def fill(s, timeout):
        end = time.monotonic() + timeout
        while True:
            r = s.cmd(f'serial read {s.port} {s.pos}'); s.pos = r['next']
            if r['data']:
                s.got(bytes.fromhex(r['data'])); return
            if time.monotonic() >= end:
                return
            time.sleep(0.003)
    def send(s, d):
        for i in range(0, len(d), 256):      # the socket limits the line length
            s.cmd(f'serial write {s.port} {d[i:i + 256].hex()}')


# ----------------------------------------------------------------- link layer
SOH, ACK, ACKN = 0xA5, 0xF0, 0x10   # "may I send", "go ahead", "frame ok"
BLOCK = 256
SYNC = b'\xff\xff'


class LinkError(Exception):
    pass


class Link:
    """Frames: sender A5, receiver F0, sender data + 8-bit sum, receiver 10."""
    def __init__(s, t, log, rate):
        s.t, s.log, s.rate = t, log, rate

    def paced(s, frame):
        """86Box hands the guest the bytes at the speed of its UART; a real
        8086 at the other end of a cable may need them slower (--rate)"""
        if not s.rate:
            s.t.write(frame)
            return
        step = 16
        t = time.monotonic()
        for i in range(0, len(frame), step):
            s.t.write(frame[i:i + step])
            t += step / s.rate
            d = t - time.monotonic()
            if d > 0:
                time.sleep(d)

    def send(s, data, tries=8):
        frame = bytes(data) + bytes([sum(data) & 0xFF])
        for _ in range(tries):
            s.t.write(bytes([SOH]))
            b = s.t.get(1.0)
            while b is not None and b != ACK:
                b = s.t.get(0.2)
            if b is None:
                continue
            s.paced(frame)
            b = s.t.get(3.0)   # 2 KB take about a second
            if b == ACKN:
                return
        raise LinkError('peer does not answer')

    def recv_body(s, n):
        """after the peer's A5: answer F0, read n bytes + sum, acknowledge"""
        s.t.write(bytes([ACK]))
        d = s.t.read(n + 1, 2.0)
        if d is None:
            raise LinkError('frame timeout')
        if sum(d[:-1]) & 0xFF != d[-1]:
            raise LinkError(f'checksum error {d.hex(" ")}')
        s.t.write(bytes([ACKN]))
        return d[:-1]

    def recv_header(s):
        """after A5: a 4-byte header or the 2-byte sync frame (FF FF + FE)"""
        s.t.write(bytes([ACK]))
        b = s.t.get(2.0)
        while b == SOH:          # the peer repeated A5 before our F0 arrived
            b = s.t.get(2.0)
        r = s.t.read(2, 2.0)
        if b is None or r is None:
            raise LinkError('frame timeout')
        d = bytes([b]) + r
        if d == b'\xff\xff\xfe':
            s.t.write(bytes([ACKN]))
            return None
        r = s.t.read(2, 2.0)
        if r is None:
            raise LinkError('frame timeout')
        d += r
        if sum(d[:4]) & 0xFF != d[4]:
            raise LinkError(f'checksum error {d.hex(" ")}')
        s.t.write(bytes([ACKN]))
        return d[:4]

    def send_block(s, data):
        """a data block goes in frames of at most 256 bytes"""
        for i in range(0, len(data), BLOCK):
            s.send(data[i:i + BLOCK])

    def recv_block(s, n):
        out = bytearray()
        while len(out) < n:
            if s.wait_soh(3.0) is None:
                raise LinkError('data block missing')
            out += s.recv_body(min(BLOCK, n - len(out)))
        return bytes(out)

    def wait_soh(s, timeout):
        while True:
            b = s.t.get(timeout)
            if b is None or b == SOH:
                return b


# ------------------------------------------------------------ DOS file system
def fcb(name):
    """'NAME.EXT' or pattern -> 11-char FCB form ('*' expanded to '?')"""
    if name in ('.', '..'):
        return name.ljust(11)
    base, _, ext = name.partition('.')
    def part(p, n):
        out = ''
        for c in p:
            if c == '*':
                return (out + '?' * n)[:n]
            out += c
        return out[:n].ljust(n)
    return part(base, 8) + part(ext, 3)


def fcb_match(pat, name):
    return all(p == '?' or p == c for p, c in zip(pat, name))


VALID = set('ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_^$~!#%&-{}@\'`()')


def is_83(name):
    if name in ('.', '..') or name.count('.') > 1:
        return False
    base, _, ext = name.upper().partition('.')
    return 1 <= len(base) <= 8 and len(ext) <= 3 and set(base + ext) <= VALID


def dos_time(t):
    lt = time.localtime(t)
    if lt.tm_year < 1980:
        return 0, 0x21
    return ((lt.tm_hour << 11) | (lt.tm_min << 5) | (lt.tm_sec // 2),
            ((min(lt.tm_year, 2107) - 1980) << 9) | (lt.tm_mon << 5) | lt.tm_mday)


def unix_time(t, d):
    try:
        return time.mktime(((d >> 9) + 1980, (d >> 5) & 15, d & 31,
                            t >> 11, (t >> 5) & 63, (t & 31) * 2, 0, 0, -1))
    except (OverflowError, ValueError):
        return None


class DosError(Exception):
    def __init__(s, code):
        s.code = code


class Volume:
    """the served folder as a DOS drive with 8.3 names"""
    def __init__(s, root):
        s.root = os.path.realpath(root)
        s.cwd = []                     # host names below root

    def host(s, comps):
        return os.path.join(s.root, *comps)

    def listing(s, comps):
        """{DOS name: host name} of a host directory, aliases for long names"""
        try:
            names = sorted(n for n in os.listdir(s.host(comps)) if not n.startswith('.'))
        except OSError:
            raise DosError(3)
        out, longs = {}, []
        for n in names:
            if is_83(n) and n.upper() not in out:
                out[n.upper()] = n
            else:
                longs.append(n)
        for n in longs:
            stem, _, ext = n.rpartition('.') if '.' in n.lstrip('.') else (n, '', '')
            clean = lambda x: ''.join(c for c in x.upper() if c in VALID)
            stem, ext = clean(stem) or 'FILE', clean(ext)[:3]
            for i in range(1, 10000):
                tail = f'~{i}'
                alias = stem[:8 - len(tail)] + tail + ('.' + ext if ext else '')
                if alias not in out:
                    out[alias] = n
                    break
        return out

    def dos_name_of(s, comps, hostname):
        for dn, hn in s.listing(comps).items():
            if hn == hostname:
                return dn
        return hostname.upper()

    def split(s, path):
        path = path.replace('/', '\\')
        if len(path) >= 2 and path[1] == ':':
            path = path[2:]
        comps = [] if path.startswith('\\') else list(s.cwd)
        return comps, [c for c in path.split('\\') if c not in ('', '.')]

    def resolve(s, path, last_may_be_new=False):
        """DOS path -> list of host components; error 3/2 if missing"""
        comps, parts = s.split(path)
        for i, p in enumerate(parts):
            if p == '..':
                if comps:
                    comps.pop()
                continue
            lst = s.listing(comps)
            hn = lst.get(p.upper())
            if hn is None:
                if i == len(parts) - 1:
                    if last_may_be_new and is_83(p):
                        hn = p
                    else:
                        raise DosError(2)
                else:
                    raise DosError(3)
            elif i < len(parts) - 1 and not os.path.isdir(s.host(comps + [hn])):
                raise DosError(3)
            comps = comps + [hn]
        return comps

    def entries(s, comps, attr, pattern):
        """find results [(attr, time, date, size, DOS name)]"""
        pat = fcb(pattern.upper())
        out = []
        if comps and attr & 0x10:
            st = os.stat(s.host(comps))
            for dn in ('.', '..'):
                if fcb_match(pat, fcb(dn)):
                    out.append((0x10, *dos_time(st.st_mtime), 0, dn))
        for dn, hn in s.listing(comps).items():
            p = s.host(comps + [hn])
            try:
                st = os.stat(p)
            except OSError:
                continue
            isdir = stat.S_ISDIR(st.st_mode)
            if isdir and not attr & 0x10:
                continue
            if not isdir and not stat.S_ISREG(st.st_mode):
                continue
            if not fcb_match(pat, fcb(dn)):
                continue
            a = 0x10 if isdir else 0x20
            if not os.access(p, os.W_OK):
                a |= 0x01
            out.append((a, *dos_time(st.st_mtime), 0 if isdir else min(st.st_size, 0xFFFFFFFF), dn))
        return out


def entry_bytes(e):
    a, t, d, size, name = e
    return (bytes([a]) + t.to_bytes(2, 'little') + d.to_bytes(2, 'little')
            + size.to_bytes(4, 'little') + name.encode('ascii').ljust(13, b'\0'))


def asciiz(b):
    return b.split(b'\0', 1)[0].decode('cp437')


def w(b, i=0):
    return int.from_bytes(b[i:i + 2], 'little')


# --------------------------------------------------------------------- server
DRIVE = 2          # the folder appears as C:
REPLY, HELLO, ARG = 0x32, 0x33, 0x01
NOREPLY = {0x02, 0x03, 0x28, 0x29}   # 02: the greeting is its own answer
NARGS = {0x02: 0, 0x03: 0, 0x0a: 1, 0x0b: 2, 0x0c: 1, 0x0d: 1, 0x0e: 1, 0x0f: 1,
         0x10: 1, 0x11: 1, 0x12: 1, 0x13: 1, 0x14: 1, 0x15: 1, 0x16: 0, 0x18: 1,
         0x19: 1, 0x1a: 1, 0x1b: 0, 0x1c: 1, 0x1e: 1, 0x1f: 1, 0x20: 1, 0x21: 1,
         0x22: 1, 0x23: 1, 0x24: 2, 0x25: 2, 0x28: 0, 0x29: 0}


class Server:
    def __init__(s, link, vol, log, verbose):
        s.link, s.vol, s.log, s.v = link, vol, log, verbose
        s.err = 0                  # sticky DOS error, reported in every status
        s.files = {}               # handle -> [file, host path, mtime to set]
        s.find = []                # results of the last 1A
        s.finds = {}               # 18/19 searches: id -> results
        s.nsync = 0

    # -- reception
    def recv_arg(s):
        if s.link.wait_soh(3.0) is None:
            raise LinkError('argument missing')
        h = s.link.recv_header()
        if h is None or h[0] != ARG:
            raise LinkError(f'expected argument, got {h and h.hex(" ")}')
        n = w(h, 2)
        return s.link.recv_block(n)

    def serve(s):
        while True:
            b = s.link.wait_soh(3600)
            if b is None:
                continue
            h = s.link.recv_header()
            if h is None:                      # sync frame from the master
                s.nsync += 1
                if s.v:
                    s.log(f'sync {s.nsync}')
                if s.nsync >= 2:
                    s.link.send(SYNC)
                    s.log('linked')
                    s.nsync = 0
                continue
            cmd = h[0]
            if cmd not in NARGS:
                args = []
                while s.link.wait_soh(0.3) is not None:     # unknown: take what comes
                    h2 = s.link.recv_header()
                    n = w(h2, 2) if h2 else 0
                    args.append(s.link.recv_block(n))
                s.log(f'unknown command {cmd:02x} args {[a.hex(" ") for a in args]}')
                s.reply(1, -1)
                continue
            args = [s.recv_arg() for _ in range(NARGS[cmd])]
            s.dispatch(cmd, args)

    # -- transmission
    def reply(s, err, val, data=None):
        if err:
            s.err = err
        s.link.send(bytes([REPLY, 0, 4, 0]))
        s.link.send(s.err.to_bytes(2, 'little') + (val & 0xFFFF).to_bytes(2, 'little'))
        if data is not None and not err:
            s.link.send(bytes([ARG, 0]) + len(data).to_bytes(2, 'little'))
            s.link.send_block(data)

    # -- commands
    def dispatch(s, cmd, a):
        name = CMDS.get(cmd, f'cmd{cmd:02x}')
        try:
            r = getattr(s, 'c_' + name)(*a)
        except DosError as e:
            if s.v:
                s.log(f'{name} {s.show(a)} -> error {e.code}')
            if cmd not in NOREPLY:
                s.reply(e.code, -1)
            return
        except OSError as e:
            code = {errno.ENOENT: 2, errno.ENOTDIR: 3, errno.EACCES: 5, errno.EPERM: 5,
                    errno.EEXIST: 5, errno.ENOTEMPTY: 5, errno.ENOSPC: 39}.get(e.errno, 5)
            s.log(f'{name} {s.show(a)}: {e.strerror}')
            if cmd not in NOREPLY:
                s.reply(code, -1)
            return
        if s.v:
            s.log(f'{name} {s.show(a)} -> {r if not isinstance(r, tuple) else r[0]}')
        if cmd in NOREPLY:
            return
        if isinstance(r, tuple):
            s.reply(0, r[0], r[1])
        else:
            s.reply(0, r)

    @staticmethod
    def show(a):
        out = []
        for x in a:
            if len(x) > 2 and x[-1:] == b'\0' and all(32 <= c < 127 for c in x[:-1].lstrip(b'\0\x10\x16\x20')):
                out.append(repr(x.decode('cp437').rstrip('\0')))
            else:
                out.append(x[:8].hex() + ('..' if len(x) > 8 else ''))
        return ' '.join(out)

    def handle(s, a):
        h = w(a)
        if h not in s.files:
            raise DosError(6)
        return h, s.files[h]

    def new_handle(s, f, path):
        h = 5
        while h in s.files:
            h += 1
        s.files[h] = [f, path, None]
        return h

    def c_hello(s):
        s.link.send(bytes([HELLO, 0, 8, 0]))
        s.link.send(b'Socha\0Z\0')
        s.log('master connected')
        return 0

    def c_start(s):        # 03, sent once after the greeting
        return 0

    def c_begin(s):        # 28/29 bracket each operation, no answer
        return 0
    c_end = c_begin

    def c_read(s, a):
        h, f = s.handle(a)
        d = f[0].read(w(a, 2))
        return len(d), d

    def c_write(s, a, data):
        h, f = s.handle(a)
        if not data:
            f[0].truncate()
            return 0
        f[0].write(data)
        return len(data)

    def c_open(s, a):
        mode = w(a) & 3
        comps = s.vol.resolve(asciiz(a[2:]))
        p = s.vol.host(comps)
        if os.path.isdir(p):
            raise DosError(5)
        return s.new_handle(open(p, ('rb', 'r+b', 'r+b')[min(mode, 2)]), p)

    def c_create(s, a):
        comps = s.vol.resolve(asciiz(a[2:]), last_may_be_new=True)
        p = s.vol.host(comps)
        if os.path.isdir(p):
            raise DosError(5)
        return s.new_handle(open(p, 'w+b'), p)

    def c_close(s, a):
        h, f = s.handle(a)
        f[0].close()
        if f[2] is not None:
            os.utime(f[1], (f[2], f[2]))
        del s.files[h]
        return 0

    def c_getftime(s, a):
        h, f = s.handle(a)
        t, d = dos_time(os.fstat(f[0].fileno()).st_mtime)
        return 0, b'\0\0' + d.to_bytes(2, 'little') + t.to_bytes(2, 'little')

    def c_setftime(s, a):
        h, f = s.handle(a)
        f[2] = unix_time(w(a, 4), w(a, 2))      # arguments: handle, date, time
        return 0

    def c_filelength(s, a):
        h, f = s.handle(a)
        return 1, os.fstat(f[0].fileno()).st_size.to_bytes(4, 'little')

    def c_mkdir(s, a):
        comps = s.vol.resolve(asciiz(a), last_may_be_new=True)
        os.mkdir(s.vol.host(comps))
        return 0

    def c_rmdir(s, a):
        comps = s.vol.resolve(asciiz(a))
        if comps == s.vol.cwd[:len(comps)]:
            raise DosError(16)
        os.rmdir(s.vol.host(comps))
        return 0

    def c_unlink(s, a):
        p = s.vol.host(s.vol.resolve(asciiz(a)))
        if os.path.isdir(p):
            raise DosError(5)
        os.unlink(p)
        return 0

    def c_rename(s, new, old):
        src = s.vol.host(s.vol.resolve(asciiz(old)))
        dst_comps = s.vol.resolve(asciiz(new), last_may_be_new=True)
        dst = s.vol.host(dst_comps)
        if os.path.exists(dst):
            raise DosError(5)
        os.rename(src, dst)
        return 0

    def c_tree(s, *a):
        # 10, 11 and 25 follow mkdir, rmdir and rename (also of the master's
        # own directories): apparently notes for NC's directory tree file.
        # NC's own slave answers them with "path not found"; so do we.
        raise DosError(3)

    def c_chdir(s, a):
        comps = s.vol.resolve(asciiz(a))
        if not os.path.isdir(s.vol.host(comps)):
            raise DosError(3)
        s.vol.cwd = comps
        return 0

    def c_setdrive(s, a):
        return 0

    def c_getdrive(s):
        return DRIVE

    def c_getcwd(s, a):
        names, comps = [], []
        for c in s.vol.cwd:
            names.append(s.vol.dos_name_of(comps, c)); comps.append(c)
        return 0, '\\'.join(names).encode('cp437') + b'\0'

    def c_getattr(s, a):
        p = s.vol.host(s.vol.resolve(asciiz(a)))
        a = 0x10 if os.path.isdir(p) else 0x20
        return a | (0 if os.access(p, os.W_OK) else 1)

    def c_isdir(s, a):
        try:
            return int(os.path.isdir(s.vol.host(s.vol.resolve(asciiz(a)))))
        except DosError:
            return 0

    def c_exists(s, a):
        try:
            return int(os.path.exists(s.vol.host(s.vol.resolve(asciiz(a)))))
        except DosError:
            return 0

    def search(s, a):
        attr, spec = w(a), asciiz(a[2:])
        spec = spec.replace('/', '\\')
        d, _, pat = spec.rpartition('\\')
        if len(spec) >= 2 and spec[1] == ':' and not d:
            d, pat = spec[:2], spec[2:]
        if d.endswith(':') or (not d and spec.startswith('\\')):
            d += '\\'
        comps = s.vol.resolve(d) if d else list(s.vol.cwd)
        res = s.vol.entries(comps, attr, pat or '*.*')
        if not res:
            raise DosError(18)
        return attr, pat, res

    def c_findfirst(s, a):
        _, _, s.find = s.search(a)
        return 0, entry_bytes(s.find.pop(0))

    def c_findnext(s):
        if not s.find:
            raise DosError(18)
        return 0, entry_bytes(s.find.pop(0))

    def dta(s, sid, idx, attr, pat, e):
        return (bytes([DRIVE + 1]) + fcb(pat.upper()).encode('ascii', 'replace') + bytes([attr])
                + idx.to_bytes(2, 'little') + sid.to_bytes(2, 'little') + b'\0' * 4
                + entry_bytes(e) + b'\0')

    def c_findfirst_dta(s, a):
        attr, pat, res = s.search(a)
        sid = (max(s.finds) + 1) & 0xFFFF if s.finds else 1
        s.finds[sid] = (attr, pat, res)
        while len(s.finds) > 32:
            del s.finds[min(s.finds)]
        return 0, s.dta(sid, 0, attr, pat, res[0])

    def c_findnext_dta(s, a):
        idx, sid = w(a, 13) + 1, w(a, 15)
        if sid not in s.finds or idx >= len(s.finds[sid][2]):
            s.finds.pop(sid, None)
            raise DosError(18)
        attr, pat, res = s.finds[sid]
        return 0, s.dta(sid, idx, attr, pat, res[idx])


CMDS = {0x02: 'hello', 0x03: 'start', 0x0a: 'read', 0x0b: 'write', 0x0c: 'open',
        0x0d: 'close', 0x0e: 'mkdir', 0x0f: 'rmdir', 0x10: 'tree',
        0x11: 'tree', 0x12: 'chdir', 0x13: 'unlink', 0x14: 'create',
        0x15: 'setdrive', 0x16: 'getdrive', 0x18: 'findfirst_dta', 0x19: 'findnext_dta',
        0x1a: 'findfirst', 0x1b: 'findnext', 0x1c: 'getattr', 0x1e: 'filelength',
        0x1f: 'getftime', 0x20: 'setftime', 0x21: 'getcwd', 0x22: 'isdir',
        0x23: 'exists', 0x24: 'rename', 0x25: 'tree', 0x28: 'begin',
        0x29: 'end'}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument('--pipe', metavar='PATH', help="86Box 'Named Pipe (COM)' path (uses PATH.in and PATH.out)")
    g.add_argument('--tty', metavar='DEVICE', help='terminal device: $PTY of 86Box or a serial port')
    g.add_argument('--automation', metavar='SOCKET', help='86Box automation socket (COM1 = automation)')
    ap.add_argument('--port', type=int, default=1, help='COM port for --automation')
    ap.add_argument('--trace', metavar='FILE', help='log every byte to FILE')
    ap.add_argument('-v', '--verbose', action='store_true', help='log every command')
    ap.add_argument('--rate', type=int, default=0, help='limit what is sent to RATE bytes per second')
    ap.add_argument('--baud', type=int, help='set the serial port speed (--tty)')
    ap.add_argument('folder')
    o = ap.parse_args()
    if not os.path.isdir(o.folder):
        sys.exit(f'{o.folder}: not a directory')

    def log(m):
        print(time.strftime('%H:%M:%S'), m, file=sys.stderr, flush=True)

    if o.pipe:
        t = PipeTransport(o.pipe, log)
    elif o.tty:
        t = TtyTransport(o.tty, o.baud)
    else:
        t = AutomationTransport(o.automation, o.port)
    if o.trace:
        Transport.trace = open(o.trace, 'w')
    log(f'serving {os.path.realpath(o.folder)} as C:')
    vol = Volume(o.folder)
    while True:
        srv = Server(Link(t, log, o.rate), vol, log, o.verbose)
        try:
            srv.serve()
        except LinkError as e:
            log(f'link error: {e}')
            t.flush_input()
        except EOFError:
            if not o.pipe:
                return
            t.open()
        except OSError as e:
            if o.tty and e.errno == errno.EIO:      # 86Box closed its pty
                log('terminal closed')
                return
            raise
        except KeyboardInterrupt:
            return
        finally:
            for f in srv.files.values():
                f[0].close()


if __name__ == '__main__':
    main()

# Protocol notes (NC 4.0 Commander Link over a serial line)
#
# Link layer, both directions: the sender sends A5, the receiver answers F0,
# the sender sends the frame and its 8-bit byte sum, the receiver answers 10
# (or F0 again: send it again).  A frame is a 4-byte header (type, 0,
# length lo, length hi), up to 256 bytes of a data block (longer blocks go
# in several frames) or the sync frame FF FF.  Connecting: the master sends
# sync frames, the slave answers the second with its own.
#
# Master -> slave: a command header (cmd, 0, 0, 0), then per argument a
# header of type 01 with the length and the data.  Slave -> master: header
# 32 with 4 bytes status (sticky DOS error code, return value; -1 =
# failed), then for commands that return data and succeeded a type 01
# header and the data.  Command 02 is answered with header 33 and
# "Socha\0Z\0"; 03, 28 and 29 get no answer.  The commands are in CMDS;
# their arguments are words and ASCIIZ strings much like the C library
# calls they stand for.  File times go as date, time (setftime: handle,
# date, time; getftime returns a word NC ignores, date, time); find
# results are the DOS DTA from offset 15h (1A/1B) or the whole DTA (18/19).
