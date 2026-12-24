#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Falk Ahlendorf
"""emuwrite.py [--exe ECNET.EXE] [--tree 86BOX] [NAMES]

What becomes of files when something goes wrong while ECNET.EXE writes them: the power
fails, others change them, the line dies, the server's disk is full.  Also the interface for
programs, the commands of ECNET.EXE, and two computers at once (ecatest.c).  Each test has
its own emulated EC 1834 (emutest.py); all run at the same time."""
import argparse, os, re, shutil, subprocess, sys, tempfile, threading, time
HERE = os.path.dirname(os.path.realpath(__file__))
ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument('--tree'); ap.add_argument('--exe'); ap.add_argument('--show', action='store_true')
ap.add_argument('names', nargs='*')
a = ap.parse_args()
OLD = bytes((i * 31 + (i >> 8)) & 255 for i in range(12000))
EDITED = OLD[:100] + b'EDIT1' + OLD[105:5000] + b'E' * 4000 + OLD[9000:] + b'at the end'
LOAD, RELOAD = 'ecnet n: ADDRESS >>ectest.log', ['ecnet n: ADDRESS >>ectest.log', 'ecnet /u >>ectest.log', 'ecdtest /M >>ectest.log']


def big(kb):
    one = bytes((k * 7 + (k >> 8)) & 255 for k in range(1024))
    return b''.join(i.to_bytes(2, 'little') + one[2:] for i in range(kb))


class Machine:
    def __init__(s, name):
        s.top = tempfile.mkdtemp(prefix=f'ecnet-{name}-')
        s.served, s.bad, s.out = s.top + '/files', [], ''
        os.mkdir(s.served)
        open(s.served + '/OLD.DAT', 'wb').write(OLD)

    def run(s, lines, *args):
        batch = s.top + '/batch'
        open(batch, 'w').write('\n'.join(['ecdtest /M >ectest.log', *lines, 'echo BATCH OVER', '']))
        r = subprocess.run([sys.executable, HERE + '/emutest.py', '--drive', '--show', '--batch', batch, '--hd', s.top + '/hd.img',
                            '--served', s.served, '--limit', '90', *(['--tree', a.tree] if a.tree else []),
                            *(['--exe', a.exe] if a.exe else []), *args], capture_output=True, text=True, errors='replace')
        s.out += f'--- {lines}\n{r.stdout}{r.stderr}'
        if r.returncode or 'STOPPED' in r.stdout:
            s.bad.append(f'exit {r.returncode}' + ', stopped' * ('STOPPED' in r.stdout))
        return r.stdout

    def file(s, name, wanted):
        try:
            got = open(f'{s.served}/{name}', 'rb').read()
        except FileNotFoundError:
            got = None
        if got != wanted:
            s.bad.append(f'{name}: {None if got is None else len(got)} bytes, wanted {None if wanted is None else len(wanted)}')

    def says(s, text, *wanted):
        s.bad += [f'missing: {w}' for w in wanted if w not in text]

    def memory(s, text):
        free = re.findall(r'^free .*', text, re.M)
        if len(free) != 2 or free[0] != free[1]:
            s.bad.append(f'memory: {free}')


AGAIN = 'not sent completely before'


def power_new(m):
    """the power fails when a new file is closed, but not completely sent"""
    m.run([LOAD, r'ecwtest /F n:\new.dat 20 >>ectest.log'], '--kill-at', ': WRITE :25')
    if os.path.exists(m.served + '/NEW.DAT') and os.path.getsize(m.served + '/NEW.DAT'):
        m.bad.append('it was sent before the power failed')
    out = m.run(['ecnet /d >>ectest.log', *RELOAD])
    m.says(out, AGAIN, 'were not sent to the server yet', 'is unloaded')
    m.file('NEW.DAT', big(20)); m.memory(out)


def power_open(m):
    """the power fails while a file is written: the old one stays"""
    m.run([LOAD, r'ecwtest /T n:\old.dat >>ectest.log'], '--kill-at', ': WRITE :10')
    out = m.run(RELOAD)
    if AGAIN in out:
        m.bad.append('sent half a file')
    m.file('OLD.DAT', OLD); m.memory(out)


def power_edit(m):
    """the power fails after a close; the file was changed in some places"""
    m.run([LOAD, r'ecwtest /E n:\old.dat >>ectest.log'], '--kill-at', ': WRITE :6')
    out = m.run(RELOAD)
    m.file('OLD.DAT', EDITED); m.file('OLD.C01', None); m.memory(out)


def power_conflict(m):
    """the same, and the file is changed on the host before the computer is on again"""
    m.run([LOAD, r'ecwtest /E n:\old.dat >>ectest.log'], '--kill-at', ': WRITE :6')
    new = b'NEW' + OLD[3:]
    open(m.served + '/OLD.DAT', 'wb').write(new)
    out = m.run([LOAD, r'dir n:\old.* >>ectest.log', 'ecnet >>ectest.log', *RELOAD[1:]])
    m.says(out, AGAIN, 'Stored beside', 'OLD.C01')
    m.file('OLD.DAT', new); m.file('OLD.C01', b'NEW' + EDITED[3:]); m.memory(out)


def power_done(m):
    """the power fails when the server has the file, before the computer knows"""
    m.run([LOAD, r'ecwtest /E n:\old.dat >>ectest.log'], '--kill-at', ': CLOSE :1')
    out = m.run(RELOAD)
    m.file('OLD.DAT', EDITED); m.file('OLD.C01', None); m.memory(out)


def conflict(m):
    """the file is changed on the host while it is written"""
    out = m.run([LOAD, r'ecwtest /F n:\old.dat 20 >>ectest.log', 'ecnet >>ectest.log', *RELOAD[1:]],
                '--change-at', ': WRITE :10:OLD.DAT')
    m.says(out, 'OLD.C01', 'result 6')
    m.file('OLD.DAT', OLD + b'changed on the host'); m.file('OLD.C01', big(20)); m.memory(out)


def no_copy(m, *options):
    """as conflict, but the server has no copy of the old contents: an error, and nothing is made up"""
    out = m.run([LOAD, r'ecwtest /E n:\old.dat >>ectest.log', 'ecnet >>ectest.log', *RELOAD[1:]], '--no-snapshots', *options)
    m.says(out, 'edited, result 6', 'Files that could not be saved:', 'OLD.DAT', 'is unloaded'); m.memory(out)
    m.file('OLD.C01', None)


def no_copy_changed(m):
    """the file is changed on the host while it is edited"""
    no_copy(m, '--change-at', ': WRITE :3:OLD.DAT')
    m.file('OLD.DAT', OLD + b'changed on the host')


def no_copy_deleted(m):
    """the file is deleted on the host while it is edited"""
    no_copy(m, '--delete-at', ': WRITE :3:OLD.DAT')
    m.file('OLD.DAT', None)


def many_locks(m):
    """the server is started anew while 256 places are locked: others may have changed them"""
    out = m.run([LOAD, r'ecwtest /K n:\old.dat >>ectest.log', 'ecnet >>ectest.log', *RELOAD[1:]], '--restart', '1')
    m.says(out, 'locked, result 6', 'could not be saved: 1', 'is unloaded'); m.memory(out)
    m.file('OLD.DAT', OLD)


def too_long(m):
    """arguments that do not fit are refused, not cut"""
    out = m.run([f'ecnet n: ADDRESS /P{"x" * 32} >>ectest.log', f'ecnet n: ADDRESS /Cc:\\{"x" * 70} >>ectest.log',
                 'ecnet >>ectest.log', 'ecdtest /M >>ectest.log'])
    m.says(out, 'at most 31 characters', 'An argument is too long', 'is not loaded'); m.memory(out)


def full(m):
    """the server's disk is full"""
    out = m.run([LOAD, r'ecwtest /F n:\new.dat 30 >>ectest.log', r'ecwtest /E n:\old.dat >>ectest.log', 'ecnet >>ectest.log',
                 *RELOAD[1:]], '--full', '16000')
    if out.count('result 0') != 1 or 'result 6' not in out:      # DOS makes 6 of any error of a close
        m.bad.append('no error, or too many')
    m.file('OLD.DAT', EDITED); m.file('NEW.DAT', None); m.memory(out)


def dead(m):
    """the line dies during COPY: retry, fail; later the rest arrives"""
    open(m.served + '/BIG.BIN', 'wb').write(big(20))
    out = m.run([LOAD, r'copy c:\ref\big.bin n:\big2.bin >>ectest.log', 'ecnet >>ectest.log', 'ecnet /u >>ectest.log',
                 'ecnet /u /f >>ectest.log', 'ecdtest /M >>ectest.log'], '--cut', '15000', '--answers', 'wuuuu')
    m.says(out, 'is unloaded'); m.memory(out)
    out = m.run(RELOAD)
    m.says(out, 'is unloaded'); m.memory(out)
    if os.path.exists(m.served + '/BIG2.BIN'):
        m.file('BIG2.BIN', big(20))


def pair(m, first, second):
    """two computers with one server; returns what each printed"""
    log = open(m.top + '/log', 'w')
    srv = subprocess.Popen([sys.executable, HERE + '/../ecnetd.py', '--listen', '127.0.0.1:0', '-v', m.served], stdout=log, stderr=log)
    try:
        while '127.0.0.1:' not in (text := open(m.top + '/log').read()):
            time.sleep(0.1)
        port = text.split('127.0.0.1:')[1].split()[0].strip('.,')
        other, out = Machine('two2'), []
        shutil.rmtree(other.served); os.symlink(m.served, other.served)
        lines = lambda what: [LOAD, what + ' >>ectest.log', 'ecnet >>ectest.log', *RELOAD[1:]]
        t = threading.Thread(target=lambda: out.append(other.run(['ecdtest /M >>nul'] * 3 + lines(second), '--server', port)))
        t.start()
        out.insert(0, m.run(lines(first), '--server', port))
        t.join()
        m.out += other.out + open(m.top + '/log').read()[-6000:]
        m.bad += other.bad
        shutil.rmtree(other.top, ignore_errors=True)
    finally:
        srv.terminate(); srv.wait()
    for x in out:
        m.memory(x)
        if 'WRONG' in x:
            m.bad.append('WRONG')
    return out


def two(m):
    """two computers count in the same file"""
    open(m.served + '/COUNT.DAT', 'wb').write(b'000000')
    for x in pair(m, *[r'ecwtest /L n:\count.dat 6'] * 2):
        m.says(x, 'counted 30 times')
    m.file('COUNT.DAT', b'000060')


def turns(m):
    """two computers: sharing, locks, who sees what when"""
    for x in pair(m, 'ecatest n:\\ A', 'ecatest n:\\ B'):
        m.says(x, 'All right.')
    m.file('SHARED.DAT', b'5' + b'1' * 999 + b'2' * 50 + b'4' + b'3' * 9 + b'2' * 40 + b'1' * 1400 + b'2' + b'1' * 499)


def api(m, *options):
    """the interface for programs"""
    out = m.run([LOAD, 'ecatest n:\\ >>ectest.log', *RELOAD[1:]], *options)
    m.says(out, 'All right.', 'is unloaded'); m.memory(out)
    want = bytearray(b'a' * 8000)
    for t in range(12):
        want[t * 600:t * 600 + 700] = bytes([98 + t]) * 700
        want[t * 600 + 300:t * 600 + 320] = bytes([66 + t]) * 20
        if t & 1:
            want = want.ljust(8000 + t * 50, b'\0') + bytes([66 + t]) * 50
    m.file('RACE.DAT', (b'r' * 10 + bytes(502) + b's' * 512) * 60)
    m.file('API.DAT', bytes(want)); m.file('OTHER.DAT', b'x' * 3000)


def api_no_cache(m):
    """the same without a cache"""
    api(m, '--no-cache')


def commands(m):
    """ECNET /W /H /R /E"""
    out = m.run([LOAD, r'type n:\old.dat >nul', 'ecnet /w >>ectest.log', 'ecnet /h >>ectest.log', 'ecnet >>ectest.log', r'copy n:\old.dat c:\copy.bin >>ectest.log',
                 'ecnet /r >>ectest.log', 'ecnet /e >>ectest.log', 'ecnet >>ectest.log', r'copy c:\copy.bin n:\new.dat >>ectest.log',
                 'ecnet /h >>ectest.log', 'ecnet /u >>ectest.log', 'ecdtest /M >>ectest.log'])
    m.says(out, 'Everything is on the server.', 'Hung up. ECNET /R calls again.', 'hung up\n', 'Connected.', 'The cache is empty.',
           'Cache: 0 of', 'is unloaded')
    m.file('NEW.DAT', OLD); m.memory(out)


TESTS = [power_new, power_open, power_edit, power_conflict, power_done, conflict, no_copy_changed, no_copy_deleted, many_locks, too_long, full, dead, two, turns, api, api_no_cache, commands]
failed = []


def one(f):
    t, m = time.monotonic(), Machine(f.__name__)
    try:
        f(m)
    except Exception as e:
        m.bad.append(repr(e))
    print(f'{f.__name__}: {"; ".join(m.bad) or "right"} ({time.monotonic() - t:.0f} s)\n' + (m.out[-9000:] if m.bad or a.show else ''), end='', flush=True)
    failed.extend(m.bad)
    shutil.rmtree(m.top, ignore_errors=True)


threads = [threading.Thread(target=one, args=(f,)) for f in TESTS if not a.names or f.__name__ in a.names]
for t in threads:
    t.start()
for t in threads:
    t.join()
sys.exit(bool(failed))
