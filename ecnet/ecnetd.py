#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Falk Ahlendorf
"""ecnetd.py - serve a folder as a network drive to ECNET, the DOS client.

    ecnetd.py [--listen ADDRESS[:PORT]] [--password WORD] FOLDER

The client dials in with a modem that takes an IP address as the number
(Zimodem, 86Box's modem): ATDT address:1834.  See README.md and PROTOCOL.md.
"""
import argparse, collections, errno, fcntl, hashlib, hmac, os, random, re, select, shutil, signal, socket, stat, struct
import sys, tempfile, threading, time
from ecnet_link import Link, SYN, F_RETRY, F_ERROR
from ecnet_proto import *

MAXDIRS = 500                               # directory searches kept per client
SESSION_KEEP = 120.0             # seconds a session survives without its link
IDLE_DROP = 180.0                # a link without any traffic is given up
SCAN_EVERY = 1.0                 # look for changes to open files on the host
SNAPSHOT_MAX = 64 << 20          # larger files are only kept if the file system can share the contents
DIGESTS_MAX = 8 << 20            # bytes of page MD5s that are kept, for 256 MB of files
FICLONE = 0x40049409
ALL = (1 << PAGE) - 1            # mask of a page of which all bytes were written
ATTR_XATTR = 'user.ecnet.attr'
A_RO, A_HIDDEN, A_SYSTEM, A_LABEL, A_DIR, A_ARCHIVE = 1, 2, 4, 8, 16, 32
TEMP = '.ecnet-'


# ------------------------------------------------------------ DOS conventions
SPECIAL = set('_^$~!#%&-{}@\'`()')
DEVICES = {'CON', 'PRN', 'AUX', 'NUL', 'CLOCK$', *(f'{d}{n}' for d in ('COM', 'LPT') for n in range(1, 10))}


def dos_upper(name):
    return ''.join(c.upper() if len(c.upper()) == 1 else c for c in name)


def valid_char(c):
    if c.isascii():
        return c.isalnum() or c in SPECIAL
    try:
        return c.encode('cp437')[0] >= 0x80
    except UnicodeEncodeError:
        return False


def is_83(name):
    base, dot, ext = dos_upper(name).partition('.')
    return (1 <= len(base) <= 8 and len(ext) <= 3 and bool(ext) == bool(dot)
            and all(map(valid_char, base + ext)) and base not in DEVICES)


def dos_time(t):
    """(time, date) words"""
    lt = time.localtime(t)
    if lt.tm_year < 1980:
        return 0, 0x21
    return (lt.tm_hour << 11 | lt.tm_min << 5 | min(lt.tm_sec, 59) // 2,
            min(lt.tm_year, 2107) - 1980 << 9 | lt.tm_mon << 5 | lt.tm_mday)


def unix_time(t, d):
    try:
        return time.mktime(((d >> 9) + 1980, d >> 5 & 15, d & 31, t >> 11, t >> 5 & 63, (t & 31) * 2, 0, 0, -1))
    except (OverflowError, ValueError):
        return None


def dos_error(e):
    """OSError -> DosError"""
    return DosError({errno.ENOENT: E_NOFILE, errno.ENOTDIR: E_NOPATH, errno.EACCES: E_DENIED,
                     errno.EPERM: E_DENIED, errno.EROFS: E_DENIED, errno.EISDIR: E_DENIED,
                     errno.ENOTEMPTY: E_DENIED, errno.EEXIST: E_EXISTS, errno.ENOSPC: E_FULL,
                     errno.EDQUOT: E_FULL, errno.EFBIG: E_FULL}.get(e.errno, E_GENERAL))


def digest_pages(chunks):
    """(MD5 of the whole, MD5s of the pages in one piece) of an iterable of whole pages"""
    whole, pages = hashlib.md5(), bytearray()
    for c in chunks:
        whole.update(c); pages += hashlib.md5(c).digest()
    return whole.digest(), bytes(pages)


def pages_of(f):
    while True:
        c = f.read(PAGE)
        if not c:
            return
        yield c


def clone(src, dst):
    """let dst share the contents of src on the disk; False if the file system cannot do that"""
    try:
        fcntl.ioctl(dst, FICLONE, src.fileno())
        return True
    except OSError:
        return False


def copy(src, dst):
    if not clone(src, dst):
        shutil.copyfileobj(src, dst, 1 << 20)


# --------------------------------------------------------------- the folder
class Volume:
    """the served folder as a DOS drive with 8.3 names"""
    def __init__(s, root, label):
        s.root, s.label = os.path.realpath(root), label
        s.aliases = {}                       # directory -> {DOS name: host name}, kept while serving

    def inside(s, path):
        return path == s.root or path.startswith(s.root.rstrip('/') + '/')

    def listing(s, d):
        """{DOS name: host name}; long names get an alias that stays the same"""
        names = {n for n in os.listdir(d) if not n.startswith('.')}
        known = {dn: hn for dn, hn in s.aliases.get(d, {}).items() if hn in names}
        out, rest = {}, {}                   # rest: only its keys, in this order
        for n in sorted(names):
            up = dos_upper(n)
            if is_83(n) and up not in out and known.get(up, n) == n:
                out[up] = n
            else:
                rest[n] = True
        for dn, hn in known.items():
            if hn in rest and dn not in out:
                out[dn] = hn; del rest[hn]
        numbers = {}                         # start of the alias -> the first number that may be free
        for n in rest:
            stem, dot, ext = dos_upper(n).rpartition('.')
            if not dot:
                stem, ext = ext, ''
            stem, ext = (''.join(filter(valid_char, x)) for x in (stem, ext))
            stem, ext = (stem or 'FILE')[:6], ext[:3]
            for i in range(numbers.get((stem, ext), 1), 100000):
                tail = f'~{i}'
                dn = stem[:8 - len(tail)] + tail + ('.' + ext if ext else '')
                if dn not in out and dn not in known:
                    out[dn] = n
                    s.aliases.setdefault(d, {})[dn] = n
                    numbers[stem, ext] = i + 1
                    break
        return out

    def find(s, raw, new=False):
        r"""b'\DIR\FILE.EXT' -> real host path.  With new, the file itself may be missing."""
        parts = [p for p in raw.decode('cp437').replace('/', '\\').split('\\') if p]
        path = s.root
        for i, p in enumerate(parts):
            last = i == len(parts) - 1
            try:
                hn = s.listing(path).get(dos_upper(p))
            except OSError:
                raise DosError(E_NOPATH)
            if hn is None:
                if not last:
                    raise DosError(E_NOPATH)
                if not new:
                    raise DosError(E_NOFILE)
                if not is_83(p):
                    raise DosError(E_DENIED)
                return os.path.join(path, p)
            path = os.path.realpath(os.path.join(path, hn))
            if not s.inside(path):
                raise DosError(E_DENIED)     # a link that leads out of the folder
        return path

    def attr(s, path, st=None):
        st = st or os.stat(path)
        a = A_DIR if stat.S_ISDIR(st.st_mode) else A_ARCHIVE
        try:
            x = int(os.getxattr(path, ATTR_XATTR), 16) & (A_HIDDEN | A_SYSTEM | A_ARCHIVE)
            a = x | a & A_DIR
        except (OSError, ValueError):
            pass
        if not a & A_DIR and not (st.st_mode & 0o200 and os.access(path, os.W_OK)):
            a |= A_RO
        return a

    def set_attr(s, path, a):
        st = os.stat(path)
        if not stat.S_ISDIR(st.st_mode):
            os.chmod(path, st.st_mode & 0o555 if a & A_RO else st.st_mode & 0o7777 | 0o200)
        keep = a & (A_HIDDEN | A_SYSTEM | A_ARCHIVE)
        ro = a & A_RO and not stat.S_ISDIR(st.st_mode)
        try:
            if ro:                           # attributes can only be stored while writable
                os.chmod(path, st.st_mode & 0o7777 | 0o200)
            os.setxattr(path, ATTR_XATTR, b'%02x' % keep)
        except OSError:
            pass                             # a file system without them
        finally:
            if ro:
                os.chmod(path, st.st_mode & 0o555)

    def entry(s, name, a, mtime, size):
        """a 32-byte DOS directory entry"""
        if name in ('.', '..'):
            n = name.encode().ljust(11)
        else:
            base, _, ext = name.partition('.')
            n = base.encode('cp437').ljust(8) + ext.encode('cp437').ljust(3)
        return struct.pack('<11sB10xHHHI', n, a, *dos_time(mtime), 0, min(size, 0xFFFFFFFF))

    def directory(s, path):
        """the directory as a sequence of DOS entries, sorted so that it only changes with its contents"""
        st = os.stat(path)
        if not stat.S_ISDIR(st.st_mode):
            raise DosError(E_NOPATH)
        if path == s.root:
            out = [struct.pack('<11sB10xHHHI', s.label.encode('cp437').ljust(11), A_LABEL, 0, 0x21, 0, 0)]
        else:
            out = [s.entry('.', A_DIR, st.st_mtime, 0), s.entry('..', A_DIR, st.st_mtime, 0)]
        for dn, hn in sorted(s.listing(path).items()):
            p = os.path.join(path, hn)
            try:
                if not s.inside(os.path.realpath(p)):
                    continue
                st = os.stat(p)
            except OSError:
                continue
            if stat.S_ISDIR(st.st_mode) or stat.S_ISREG(st.st_mode):
                size = 0 if stat.S_ISDIR(st.st_mode) else st.st_size
                out.append(s.entry(dn, s.attr(p, st), st.st_mtime, size))
        return b''.join(out)


# ------------------------------------------------------- open files
def signature(path):
    try:
        st = os.stat(path)
    except OSError:
        return None
    return st.st_ino, st.st_size, st.st_mtime_ns


class Node:
    """a host file that at least one client has open"""
    def __init__(s, path, id):
        s.path, s.id = path, id
        s.handles = []
        s.locks = []                         # (handle, first, end)
        s.sig = signature(path)
        s.ext = 0                            # counts changes made on the host

    @property
    def size(s):
        return s.sig[1] if s.sig else 0


class Handle:
    """An open file.  Writes are kept here until they are committed: whole
    512-byte pages with a mask of the bytes that were written."""
    snapshot = None                          # open file with the contents before the first change
    def __init__(s, session, node, mode):
        s.session, s.node = session, node
        s.write = mode & 3 in (1, 2)
        s.read = mode & 3 in (0, 2)
        s.share = mode >> 4 & 7
        s.created = False                    # made by this open, nothing committed yet
        s.clear()

    def clear(s):
        if s.snapshot:
            s.snapshot.close()
        s.pages = {}                         # page -> [data, mask]; bit n is for byte n
        s.limit = None                       # contents of the host file count up to here
        s.newsize, s.dirty_end = None, 0
        s.modified, s.snapshot = False, None
        s.lost = False                       # the old contents could not be kept, see Server.snapshot
        s.base_ext = s.node.ext

    def size(s, base):
        return max(base if s.newsize is None else s.newsize, s.dirty_end)

    def put(s, off, data):
        i = 0
        while i < len(data):
            page, at = divmod(off + i, PAGE)
            n = min(PAGE - at, len(data) - i)
            kept = s.pages.setdefault(page, [bytearray(PAGE), 0])
            kept[0][at:at + n] = data[i:i + n]
            kept[1] |= (1 << n) - 1 << at
            i += n
        s.dirty_end = max(s.dirty_end, off + len(data))
        s.modified = True

    def truncate(s, n, base):
        if n < s.size(base):
            s.limit = n if s.limit is None else min(n, s.limit)
            s.newsize, s.dirty_end = n, min(s.dirty_end, n)
            for p in [p for p in s.pages if (p + 1) * PAGE > n]:
                if p * PAGE >= n:
                    del s.pages[p]
                else:
                    s.pages[p][1] &= (1 << n - p * PAGE) - 1
        else:
            s.dirty_end = max(s.dirty_end, n)
        s.modified = True

    def page(s, f, p, base):
        """page p as this handle sees it; f is the host file"""
        n = min(PAGE, s.size(base) - p * PAGE)
        if n <= 0:
            return b''
        buf, mask = s.pages.get(p, (b'', 0))
        if mask == ALL:
            return bytes(buf[:n])
        limit = base if s.limit is None else min(base, s.limit)
        data = b''
        if f and p * PAGE < limit:
            f.seek(p * PAGE)
            data = f.read(min(PAGE, limit - p * PAGE))
        data = bytearray(data.ljust(n, b'\0'))
        at = 0
        while mask:                          # one run of written bytes after the other
            skip = (mask & -mask).bit_length() - 1
            at += skip; mask >>= skip
            run = (~mask & mask + 1).bit_length() - 1
            data[at:at + run] = buf[at:at + run]
            at += run; mask >>= run
        return bytes(data[:n])

    def old(s):
        """the snapshot, to be closed after use"""
        f = open(os.dup(s.snapshot.fileno()), 'rb')
        f.seek(0)                            # the position is shared, too
        return f


class DirHandle:
    def __init__(s, data):
        s.data = data


# ------------------------------------------------------------------ sessions
class Session:
    """a client computer: its handles, locks and last answers outlive a lost link"""
    def __init__(s, client, boot, name):
        s.client, s.boot, s.name = client, boot, name
        s.peer, s.lost_at = None, 0.0
        s.handles = {}
        s.last = random.randrange(0xFFFE)        # a handle from an earlier session must not fit by chance
        s.replies = collections.OrderedDict()    # request -> (type, flags, data)
        s.pending = {}                           # file -> (serial, node, ext) not confirmed yet
        s.serial = 0

    def add(s, h):
        for _ in range(0xFFFE):                  # FFFF is never used, the client needs it
            s.last = s.last % 0xFFFE + 1
            if s.last not in s.handles:
                s.handles[s.last] = h
                return s.last
        raise DosError(0x04)


class Server:
    def __init__(s, root, label='ECNET', password='', log=None, clock=time.monotonic):
        s.vol = Volume(root, label)
        s.password, s.clock = password, clock
        s.verbose, s.log = log is not None, log or (lambda m: None)
        s.nodes, s.ids = {}, {}                  # path -> Node, file number -> path
        s.sessions = {}                          # (client, boot) -> Session
        s.digests = collections.OrderedDict()    # path -> (signature, whole, pages)
        s.scanned = 0.0

    # ---- files
    def file_id(s, path):
        """a number that is the same the next time the server runs"""
        n = 0
        while True:
            key = os.path.relpath(path, s.vol.root).encode('utf-8', 'surrogateescape') + b'\0' * n
            i = int.from_bytes(hashlib.md5(key).digest()[:4], 'little')
            if i and s.ids.setdefault(i, path) == path:
                return i
            n += 1

    def digest(s, node):
        """(whole, pages) of the host file, kept until it changes"""
        s.refresh(node)
        d = s.digests.get(node.path)
        if d and d[0] == node.sig:
            s.digests.move_to_end(node.path)
            return d[1:]
        for _ in range(3):
            sig = signature(node.path)
            with open(node.path, 'rb') as f:
                whole, pages = digest_pages(pages_of(f))
            s.refresh(node)
            if node.sig == sig:
                break
        s.keep_digest(node.path, node.sig, whole, pages)
        return whole, pages

    def keep_digest(s, path, sig, whole, pages):
        s.digests[path] = (sig, whole, pages)
        s.digests.move_to_end(path)
        size = sum(len(d[2]) for d in s.digests.values())
        while len(s.digests) > 256 or size > DIGESTS_MAX and len(s.digests) > 1:
            size -= len(s.digests.popitem(last=False)[1][2])

    def refresh(s, node):
        """notice a change made on the host"""
        sig = signature(node.path)
        if sig != node.sig:
            node.sig = sig
            node.ext += 1
            s.log(f'changed on the host: {node.path}')
            s.invalidate(node, None)

    def invalidate(s, node, but):
        for ses in {h.session for h in node.handles}:
            if ses is not but:
                ses.serial = (ses.serial + 1) & 0xFFFF
                ses.pending[node.id] = (ses.serial, node, node.ext)
                s.send_invalidate(ses, node.id)

    def send_invalidate(s, ses, id):
        if ses.peer:
            ses.peer.link.send(INVALIDATE, 0, struct.pack('<IH', id, ses.pending[id][0]))

    def scan(s, now):
        """call about once a second: host changes, sessions that did not come back"""
        if now - s.scanned < SCAN_EVERY:
            return
        s.scanned = now
        for node in list(s.nodes.values()):
            s.refresh(node)
        for ses in list(s.sessions.values()):
            if not ses.peer and now - ses.lost_at > SESSION_KEEP:
                s.log(f'{ses.name}: did not come back, its files are closed')
                s.end_session(ses)

    def end_session(s, ses):
        for n in list(ses.handles):
            s.drop(ses, n)
        s.sessions.pop((ses.client, ses.boot), None)

    def drop(s, ses, n):
        """forget a handle and what was not committed"""
        h = ses.handles.pop(n)
        if isinstance(h, DirHandle):
            return
        node = h.node
        node.handles.remove(h)
        node.locks = [l for l in node.locks if l[0] is not h]
        h.clear()
        if h.created and not node.handles and signature(node.path) == node.sig and not node.size:
            try:
                os.unlink(node.path)             # it never got any contents
            except OSError:
                pass
        if not any(o.session is ses for o in node.handles):
            ses.pending.pop(node.id, None)
        if not node.handles:
            s.nodes.pop(node.path, None)

    def snapshot(s, h):
        """what the client's changes are based on, in case the host changes the file too"""
        node = h.node
        if h.snapshot or h.modified or h.limit == 0:
            return
        h.lost = h.base_ext != node.ext
        if h.lost or not node.size:
            return
        with open(node.path, 'rb') as src:
            h.snapshot = s.keep(src, os.path.dirname(node.path))
        h.lost = not h.snapshot

    @staticmethod
    def keep(src, folder):
        """a file without a name that has the contents of src, or None if it is too large"""
        try:
            dst = tempfile.TemporaryFile(prefix=TEMP, dir=folder)
        except OSError:
            pass
        else:
            if clone(src, dst):
                return dst
            dst.close()
        if os.fstat(src.fileno()).st_size > SNAPSHOT_MAX:
            return None
        dst = tempfile.TemporaryFile()
        try:
            shutil.copyfileobj(src, dst, 1 << 20)
            dst.flush()
        except BaseException:
            dst.close()
            raise
        return dst

    def commit(s, h, mtime=None, client_base=None):
        """Put the handle's changes into the host file in one step.  Returns
        when they are on the disk."""
        node = h.node
        s.refresh(node)
        if not h.modified:
            if mtime is not None and h.write and node.sig:
                s.set_time(h, node, mtime)
            h.created = False
            return
        lost = h.lost and h.limit != 0           # without the old contents there is no version of the client
        folder = os.path.dirname(node.path)
        while True:
            exists = node.sig is not None
            if lost and not exists:
                raise DosError(E_NOFILE)
            conflict = exists and (h.base_ext != node.ext
                                   or client_base is not None and s.digest(node)[0] != client_base)
            tmp, whole, pages = s.build(h, (conflict or not exists) and not lost, folder)
            if conflict or signature(node.path) == node.sig:
                break
            os.unlink(tmp)                       # changed while we were building
            s.refresh(node)
        try:
            if conflict and s.digest(node)[0] == whole:
                conflict = False                 # both sides did the same
            if exists:
                st = os.stat(node.path)
                os.chmod(tmp, stat.S_IMODE(st.st_mode))
                try:
                    os.setxattr(tmp, ATTR_XATTR, b'%02x' % (s.vol.attr(node.path, st) & 0x26 | A_ARCHIVE))
                except OSError:
                    pass
            else:
                os.chmod(tmp, 0o644)
            if mtime is not None:
                os.utime(tmp, (mtime, mtime))
            if conflict and lost:
                raise DosError(E_GENERAL)
            if conflict:
                name = s.keep_both(node.path, tmp)
                h.clear()
                h.created = False
                s.log(f'conflict: {node.path} was changed on both sides, {h.session.name}\'s version is {name}')
                raise DosError(E_CONFLICT, name.encode('cp437'))
            os.replace(tmp, node.path)
        finally:
            if os.path.exists(tmp):
                os.unlink(tmp)
        s.sync_dir(folder)
        h.clear()
        h.created = False
        s.own_change(h, node)
        s.keep_digest(node.path, node.sig, whole, pages)

    def own_change(s, h, node):
        """the host file changed because a client wanted it to"""
        node.sig = signature(node.path)
        for o in node.handles:
            o.created = False
        s.invalidate(node, h.session)

    def set_time(s, h, node, mtime):
        old, d = node.sig, s.digests.get(node.path)
        same = signature(node.path) == old
        os.utime(node.path, (mtime, mtime))
        s.own_change(h, node)
        if same and d and d[0] == old and node.sig and node.sig[:2] == old[:2]:
            s.keep_digest(node.path, node.sig, *d[1:])   # the contents are the same

    def build(s, h, own, folder, trust=True):
        """Write the file with the changes of h to a temporary one and read it back.  They are
        applied to what the client knew (own), or to the host file as it is now."""
        node, known = h.node, None
        if own:
            f = h.snapshot and h.old()
        else:
            f = open(node.path, 'rb')
            d = s.digests.get(node.path)
            if trust and d and d[0] == node.sig:
                known = d[2]
        fd, tmp = tempfile.mkstemp(prefix=TEMP, dir=folder)
        try:
            with open(fd, 'w+b') as out, f or open(os.devnull, 'rb') as f:
                base = os.fstat(f.fileno()).st_size
                size = h.size(base)
                kept = min(base, size) if h.limit is None else min(base, size, h.limit)
                if kept:
                    copy(f, out)
                out.truncate(kept)               # what follows are zeros
                out.truncate(size)
                count = (size + PAGE - 1) // PAGE
                first = kept // PAGE if known else 0
                want = bytearray(known[:first * 16] if known else b'')
                want += b''.join(hashlib.md5(h.page(f, p, base)).digest() for p in range(first, count))
                for p in sorted(h.pages):
                    c = h.page(f, p, base)
                    out.seek(p * PAGE); out.write(c)
                    want[p * 16:p * 16 + 16] = hashlib.md5(c).digest()
                out.flush()
                os.fsync(out.fileno())
                out.seek(0)
                whole, pages = digest_pages(pages_of(out))
            if pages == want or not own and signature(node.path) != node.sig:
                return tmp, whole, pages         # commit() notices the change
            if not known:
                raise DosError(E_GENERAL)
        except BaseException:
            os.unlink(tmp)
            raise
        os.unlink(tmp)                           # is it the copy, or was the file changed without a trace?
        del s.digests[node.path]
        return s.build(h, own, folder, trust=False)

    def keep_both(s, path, tmp):
        """store tmp beside path under a free name NAME.C01 ... and return that"""
        folder = os.path.dirname(path)
        names = s.vol.listing(folder)
        host = os.path.basename(path)
        dn = next((d for d, h in names.items() if h == host), dos_upper(host))
        for i in range(1, 100):
            name = f'{dn.partition(".")[0]}.C{i:02}'
            if name not in names:
                try:
                    os.close(os.open(os.path.join(folder, name), os.O_CREAT | os.O_EXCL | os.O_WRONLY))
                except FileExistsError:
                    continue
                os.replace(tmp, os.path.join(folder, name))
                s.sync_dir(folder)
                return name
        raise DosError(E_DENIED)

    @staticmethod
    def sync_dir(folder):
        fd = os.open(folder, os.O_RDONLY | os.O_DIRECTORY)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)

    # ---- requests; each gets the session and the data and returns the answer
    def file(s, ses, n):
        h = ses.handles.get(n)
        if not isinstance(h, Handle):
            raise DosError(E_HANDLE)
        return h

    def op_ping(s, ses, d):
        return d

    def op_stat(s, ses, d):
        path = s.vol.find(d)
        st = os.stat(path)
        size = 0 if stat.S_ISDIR(st.st_mode) else min(st.st_size, 0xFFFFFFFF)
        return struct.pack('<IBHHI', s.file_id(path), s.vol.attr(path, st), *dos_time(st.st_mtime), size)

    def op_diskspace(s, ses, d):
        """as INT 21h/36h; at most 1 GB, more confuses old programs"""
        v = os.statvfs(s.vol.root)
        unit = 64 * PAGE
        clusters = lambda blocks: min(blocks * v.f_frsize // unit, 0x7FFF)
        return struct.pack('<HHHH', 64, clusters(v.f_bavail), PAGE, clusters(v.f_blocks))

    @staticmethod
    def may_share(a, b):
        """may two opens of one file exist together?"""
        def denies(h):                           # (reading, writing) denied to others
            if h.share == 0:
                return (True, True) if h.write else (False, True)
            return {1: (True, True), 2: (False, True), 3: (True, False)}.get(h.share, (False, False))
        if a.session is b.session and not a.share and not b.share:
            return True                          # as on a local disk without SHARE
        return not any(dr and y.read or dw and y.write
                       for x, y in ((a, b), (b, a)) for dr, dw in (denies(x),))

    def op_open(s, ses, d):
        mode, action, attr = d[:3]
        if mode & 7 > 2 or mode >> 4 & 7 > 4 or not EXISTING <= action <= NEW or attr & (A_LABEL | A_DIR):
            raise DosError(E_PARAM)
        path = s.vol.find(d[3:], new=action != EXISTING)
        there = os.path.exists(path)
        if there:
            if not os.path.isfile(path):
                raise DosError(E_DENIED)
            if action == NEW:
                raise DosError(E_EXISTS)
            if (mode & 3 or action == REPLACE) and s.vol.attr(path) & A_RO:
                raise DosError(E_DENIED)
        node = s.nodes.get(path)
        if node:
            s.refresh(node)
        else:
            node = Node(path, s.file_id(path))
        h = Handle(ses, node, mode)
        if action == REPLACE:
            h.write = True
        if not all(s.may_share(h, o) for o in node.handles):
            raise DosError(E_SHARE)
        if there:
            open(path, 'rb').close()             # may we?
            if action == REPLACE:
                h.truncate(0, node.size)
                h.limit = h.newsize = 0
                h.modified = True
        else:
            os.close(os.open(path, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o666))
            if attr & ~A_ARCHIVE:
                s.vol.set_attr(path, attr)
            node.sig = signature(path)
            h.created = True
        whole = s.digest(node)[0]
        n = ses.add(h)
        h.base_ext = node.ext
        node.handles.append(h)
        s.nodes[path] = node
        st = os.stat(path)
        return struct.pack('<HBIBHHI16s', n, EXISTING if action == EXISTING else REPLACE if there else NEW,
                           node.id, s.vol.attr(path, st), *dos_time(st.st_mtime), node.size, whole)

    def op_opendir(s, ses, d):
        path = s.vol.find(d)
        data = s.vol.directory(path)
        old = [n for n, h in ses.handles.items() if isinstance(h, DirHandle)]
        for n in old[:1 - MAXDIRS]:
            del ses.handles[n]                   # DOS never closes a directory search
        return struct.pack('<HII16s', ses.add(DirHandle(data)), s.file_id(path), len(data),
                           hashlib.md5(data).digest())

    def check_locks(s, h, first, end):
        if any(o is not h and first < e and f < end for o, f, e in h.node.locks):
            raise DosError(E_LOCK)

    def op_read(s, ses, d):
        n, page, count = struct.unpack_from('<HIB', d)
        first, length = struct.unpack('<II', d[7:]) if len(d) > 7 else (page * PAGE, count * PAGE)
        if not 1 <= count <= 8:
            raise DosError(E_PARAM)
        h = ses.handles.get(n)
        if isinstance(h, DirHandle):
            return h.data[page * PAGE:(page + count) * PAGE]
        h = s.file(ses, n)                       # also if it is only open for writing: to fill up pages
        s.refresh(h.node)
        s.check_locks(h, first, first + length)
        for _ in range(3):
            ext = h.node.ext
            with s.base(h) as f:
                size = os.fstat(f.fileno()).st_size
                data = b''.join(h.page(f, p, size) for p in range(page, page + count))
            s.refresh(h.node)
            if h.node.ext == ext:
                break                            # the client hears of a change before it gets new data
        return data

    def base(s, h):
        """the host file as this handle should see it"""
        if h.node.sig is None and not h.snapshot:
            if h.limit == 0:
                return open(os.devnull, 'rb')
            raise DosError(E_NOFILE)
        return h.old() if h.node.sig is None else open(h.node.path, 'rb')

    def op_md5(s, ses, d):
        n, page, count = struct.unpack('<HIB', d)
        if not 1 <= count <= 32:
            raise DosError(E_PARAM)
        h = ses.handles.get(n)
        if isinstance(h, DirHandle):
            return digest_pages(h.data[p * PAGE:(p + 1) * PAGE] for p in range(page, page + count)
                                if p * PAGE < len(h.data))[1]
        h = s.file(ses, n)
        if not h.modified:
            return s.digest(h.node)[1][page * 16:(page + count) * 16]
        with s.base(h) as f:
            size = os.fstat(f.fileno()).st_size
            return b''.join(hashlib.md5(c).digest() for p in range(page, page + count) for c in [h.page(f, p, size)] if c)

    def writable(s, ses, n):
        h = s.file(ses, n)
        if not h.write:
            raise DosError(E_DENIED)
        s.refresh(h.node)
        return h

    def room(s, h, end):
        v = os.statvfs(os.path.dirname(h.node.path))
        if max(end, h.size(h.node.size)) > v.f_bavail * v.f_frsize:
            raise DosError(E_FULL)

    def op_write(s, ses, d):
        n, off = struct.unpack_from('<HI', d)
        data = d[6:]
        h = s.writable(ses, n)
        if not data or off + len(data) > 0xFFFFFFFF:
            raise DosError(E_PARAM)
        s.check_locks(h, off, off + len(data))
        s.room(h, off + len(data))
        s.snapshot(h)
        h.put(off, data)
        return b''

    def op_trunc(s, ses, d):
        n, size = struct.unpack('<HI', d)
        h = s.writable(ses, n)
        now = h.size(h.node.size)
        s.check_locks(h, min(size, now), max(size, now))
        s.room(h, size)
        s.snapshot(h)
        h.truncate(size, h.node.size)
        return b''

    def op_commit(s, ses, d, close=False):
        n, flags, t, date = struct.unpack_from('<HBHH', d)
        base = d[7:23] if flags & C_BASE else None
        if base is not None and len(base) != 16:
            raise DosError(E_PARAM)
        h = s.file(ses, n)
        if close and flags & C_ABORT:
            s.drop(ses, n)
            return b''
        try:
            s.commit(h, unix_time(t, date) if flags & C_TIME else None, base)
        except DosError as e:
            if close and e.code == E_CONFLICT:
                s.drop(ses, n)
            raise
        out = s.state(h.node)
        if close:
            s.drop(ses, n)
        return out

    def state(s, node):
        """the answer to COMMIT, CLOSE and UNLOCK"""
        if node.sig is None:                     # deleted on the host, and we changed nothing
            return struct.pack('<IHH16s', 0, 0, 0x21, hashlib.md5().digest())
        whole = s.digest(node)[0]
        return struct.pack('<IHH16s', node.size, *dos_time(node.sig[2] / 1e9), whole)

    def op_close(s, ses, d):
        n = struct.unpack_from('<H', d)[0]
        if isinstance(ses.handles.get(n), DirHandle):
            s.drop(ses, n)
            return b''
        return s.op_commit(ses, d, close=True)

    def op_lock(s, ses, d):
        n, off, length = struct.unpack('<HII', d)
        h = s.file(ses, n)
        if not length:
            raise DosError(E_PARAM)
        s.refresh(h.node)
        if any(off < e and f < off + length for _, f, e in h.node.locks):
            raise DosError(E_LOCK)
        h.node.locks.append((h, off, off + length))
        return b''

    def op_unlock(s, ses, d):
        n, off, length = struct.unpack('<HII', d)
        h = s.file(ses, n)
        lock = (h, off, off + length)
        if lock not in h.node.locks:
            raise DosError(E_LOCK)
        try:
            s.commit(h)                          # the next one to lock it must see the changes
        except DosError as e:
            if e.code != E_CONFLICT:
                raise
            h.node.locks.remove(lock)
            raise
        h.node.locks.remove(lock)
        return s.state(h.node)

    def closed(s, path):
        """path, unless something in it is open"""
        if path == s.vol.root:
            raise DosError(E_DENIED)
        if any(p == path or p.startswith(path + '/') for p in s.nodes):
            raise DosError(E_SHARE)
        return path

    def op_mkdir(s, ses, d):
        path = s.vol.find(d, new=True)
        if os.path.exists(path):
            raise DosError(E_DENIED)
        os.mkdir(path)
        return b''

    def op_rmdir(s, ses, d):
        path = s.closed(s.vol.find(d))
        if not os.path.isdir(path):
            raise DosError(E_NOPATH)
        os.rmdir(path)
        return b''

    def op_delete(s, ses, d):
        path = s.closed(s.vol.find(d))
        if not os.path.isfile(path) or s.vol.attr(path) & A_RO:
            raise DosError(E_DENIED)
        os.unlink(path)
        return b''

    def op_rename(s, ses, d):
        old, sep, new = d.partition(b'\0')
        if not sep:
            raise DosError(E_PARAM)
        old = s.closed(s.vol.find(old))
        new = s.vol.find(new, new=True)
        if os.path.exists(new) or (new + '/').startswith(old + '/'):
            raise DosError(E_DENIED)
        os.rename(old, new)
        return b''

    def op_setattr(s, ses, d):
        a = d[0]
        path = s.vol.find(d[1:])
        if a & A_LABEL or bool(a & A_DIR) > os.path.isdir(path):
            raise DosError(E_DENIED)
        s.vol.set_attr(path, a)
        return b''

    OPS = {PING: op_ping, STAT: op_stat, DISKSPACE: op_diskspace, OPEN: op_open, OPENDIR: op_opendir,
           READ: op_read, MD5: op_md5, WRITE: op_write, TRUNC: op_trunc, COMMIT: op_commit, CLOSE: op_close,
           LOCK: op_lock, UNLOCK: op_unlock, MKDIR: op_mkdir, RMDIR: op_rmdir, DELETE: op_delete,
           RENAME: op_rename, SETATTR: op_setattr}


NAMES = {v: k for k, v in vars(sys.modules[__name__]).items() if k in (
    'HELLO PING BYE STAT DISKSPACE OPEN OPENDIR READ MD5 WRITE TRUNC COMMIT CLOSE LOCK UNLOCK '
    'MKDIR RMDIR DELETE RENAME SETATTR').split()}


class Peer:
    """one connection"""
    def __init__(s, server, name):
        s.server, s.name = server, name
        s.link, s.session = Link(), None
        s.heard = server.clock()
        s.closing = False

    def feed(s, data):
        now = s.heard = s.server.clock()
        for m in s.link.feed(data, now):
            if m.type == SYN:
                s.detach()
            elif m.type == INVALIDATE | REPLY:
                s.invalidated(m.data)
            else:
                s.request(m)

    def poll(s):
        now = s.server.clock()
        if s.link.dead or now - s.heard > IDLE_DROP or (s.closing and s.link.idle()):
            return None
        return s.link.poll(now)

    def detach(s):
        """the link is gone; the session waits for the client to call again"""
        if s.session:
            s.session.peer, s.session.lost_at = None, s.server.clock()
            s.session = None

    def invalidated(s, data):
        if not s.session or len(data) != 6:
            return
        id, serial = struct.unpack('<IH', data)
        p = s.session.pending.get(id)
        if p and p[0] == serial:
            del s.session.pending[id]
            for h in p[1].handles:
                if h.session is s.session and not h.modified:
                    h.base_ext = p[2]            # what it reads and writes now is based on the new contents

    def request(s, m):
        ses = s.session
        kept = ses.replies.get(m.req) if ses and m.flags & F_RETRY else None
        if kept and kept[0] == m.type | REPLY:
            type, flags, data = kept
        else:
            type, flags = m.type | REPLY, 0
            try:
                data = s.execute(m)
            except DosError as e:
                flags, data = F_ERROR, bytes((e.code,)) + e.detail
            except OSError as e:
                flags, data = F_ERROR, bytes((dos_error(e).code,))
            except (struct.error, IndexError, ValueError):
                flags, data = F_ERROR, bytes((E_PARAM,))
            if s.session:
                s.session.replies[m.req] = (type, flags, data)
                s.session.replies.move_to_end(m.req)
                while len(s.session.replies) > 2 * MAXPENDING:
                    s.session.replies.popitem(last=False)
            if s.server.verbose:
                s.server.log(f'{s.name}: {NAMES.get(m.type, hex(m.type))} {show(m)} -> '
                             + (f'error {data[0]:02X}h {data[1:].decode("cp437")}' if flags else f'{len(data)} bytes'))
        s.link.send(type, m.req, data, flags)
        if m.type == HELLO and not flags:
            for id in s.session.pending:         # changes the client did not hear about
                s.server.send_invalidate(s.session, id)

    def execute(s, m):
        if m.type == HELLO:
            return s.hello(m.data)
        if not s.session:
            raise DosError(E_LOGIN)
        if m.type == BYE:
            s.server.end_session(s.session)
            s.session, s.closing = None, True
            return b''
        op = Server.OPS.get(m.type)
        if not op:
            raise DosError(E_FUNCTION)
        return op(s.server, s.session, m.data)

    def hello(s, d):
        version, client, boot = struct.unpack_from('<BII', d)
        if version != VERSION:
            raise DosError(E_FUNCTION, bytes((VERSION,)))
        if not hmac.compare_digest(d[9:], s.server.password.encode('cp437')):
            s.closing = True
            raise DosError(E_PASSWORD)
        ses = s.server.sessions.get((client, boot))
        if s.session and s.session is not ses:
            s.detach()
        for o in list(s.server.sessions.values()):
            if o.client == client and o.boot != boot and not o.peer:
                s.server.end_session(o)          # the computer was restarted.  With a connection it is another
                                                 # one that has the same number, from a copy of the disk
        resumed = ses is not None
        if not ses:
            ses = s.server.sessions[client, boot] = Session(client, boot, s.name)
        elif ses.peer and ses.peer is not s:
            ses.peer.session = None              # it calls again before we noticed that it was gone
            ses.peer.closing = True
        ses.peer, s.session = s, ses
        return struct.pack('<BBIHH', VERSION, resumed, int.from_bytes(
            hashlib.md5(os.fsencode(s.server.vol.root)).digest()[:4], 'little'), *dos_time(time.time()))


def show(m):
    """the interesting part of a request, for the log"""
    d = m.data
    if m.type in (STAT, OPENDIR, MKDIR, RMDIR, DELETE):
        return d.decode('cp437') or '\\'
    if m.type == RENAME:
        return d.replace(b'\0', b' ').decode('cp437')
    if m.type in (OPEN, SETATTR):
        k = 3 if m.type == OPEN else 1
        return f'{d[:k].hex()} {d[k:].decode("cp437")}'
    if m.type == HELLO:
        return ''                                # has the password in it
    return f'{int.from_bytes(d[:2], "little")} {d[2:7].hex()}' if len(d) >= 2 else ''


# -------------------------------------------------------------- TCP
class Listener:
    def __init__(s, server, address, log):
        s.server, s.log = server, log
        s.sock = socket.create_server(address)
        s.sock.setblocking(False)
        s.address = s.sock.getsockname()
        s.peers = {}                             # socket -> (Peer, bytes to send)

    def step(s, timeout=0.2):
        r, w, _ = select.select([s.sock, *s.peers], [c for c, (_, out) in s.peers.items() if out], [], timeout)
        for c in r:
            if c is s.sock:
                try:
                    n, addr = s.sock.accept()
                except OSError:
                    continue
                n.setblocking(False)
                n.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                n.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
                s.peers[n] = (Peer(s.server, f'{addr[0]}:{addr[1]}'), bytearray())
                s.log(f'{addr[0]}:{addr[1]}: connected')
                continue
            try:
                data = c.recv(4096)
            except BlockingIOError:
                continue
            except OSError:
                data = b''
            if data:
                s.peers[c][0].feed(data)
            else:
                s.close(c)
        s.server.scan(s.server.clock())
        for c, (peer, out) in list(s.peers.items()):
            if len(out) < 2048:
                more = peer.poll()
                if more is None:
                    s.close(c)
                    continue
                out += more
            if out:
                try:
                    del out[:c.send(out)]
                except BlockingIOError:
                    pass
                except OSError:
                    s.close(c)

    def close(s, c):
        peer = s.peers.pop(c)[0]
        peer.detach()
        c.close()
        s.log(f'{peer.name}: disconnected, {peer.link.stats}')


def remove_old(root, log):
    """temporary files of a server that was killed; those of today may belong to another one"""
    for d, _, files in os.walk(root):
        for n in files:
            if re.fullmatch(re.escape(TEMP) + '[a-z0-9_]{8}', n):
                p = os.path.join(d, n)
                try:
                    if time.time() - os.stat(p).st_ctime > 86400:
                        os.unlink(p)
                        log(f'removed {p}, left over from a server that was killed')
                except OSError:
                    pass


def main():
    ap = argparse.ArgumentParser(description='Serve a folder as a network drive to ECNET, the DOS client.')
    ap.add_argument('folder')
    ap.add_argument('--listen', default='127.0.0.1', metavar='ADDRESS[:PORT]',
                    help=f'default 127.0.0.1:{PORT}, this computer only; 0.0.0.0 for the whole network')
    ap.add_argument('--password', default='', help='what the client has to send (goes over the network unencrypted)')
    ap.add_argument('--label', default='ECNET', help='volume label')
    ap.add_argument('-v', '--verbose', action='store_true', help='log every request')
    a = ap.parse_args()
    if not os.path.isdir(a.folder):
        sys.exit(f'{a.folder} is not a folder')
    host, _, port = a.listen.partition(':')
    try:
        label = dos_upper(a.label)[:11]
        label.encode('cp437'); a.password.encode('cp437')
        port = int(port or PORT)
    except ValueError:
        sys.exit('bad port, label or password')

    if len(a.password) > 31:
        sys.exit('ECNET takes at most 31 characters of a password')
    sys.stdout.reconfigure(errors='backslashreplace')    # names on the host need not be valid UTF-8

    def log(m):
        print(time.strftime('%H:%M:%S'), m, flush=True)
    server = Server(a.folder, label, a.password, log if a.verbose else None)
    try:
        l = Listener(server, (host, port), log)
    except OSError as e:
        sys.exit(f'{a.listen}: {e.strerror}')
    threading.Thread(target=remove_old, args=(server.vol.root, log), daemon=True).start()
    log(f'serving {server.vol.root} on {l.address[0]}:{l.address[1]}')
    if not a.password and not host.startswith('127.'):
        log('no password: everyone who can reach this address can read and change the folder')
    signal.signal(signal.SIGTERM, signal.default_int_handler)
    try:
        while True:
            l.step()
    except KeyboardInterrupt:
        pass


if __name__ == '__main__':
    main()
