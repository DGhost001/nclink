#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Falk Ahlendorf
"""emutest.py [OPTIONS] [ECTEST ARGUMENTS]

Runs ECTEST.EXE in a headless emulated EC 1834 (../../../harness) whose modem
dials an ecnetd.py started here.  With /T the modem is not used.
With --drive it loads ECNET.EXE instead, compares the network drive with a copy on
C: (ecdtest.c), uses it with COMMAND.COM and unloads it.  With --part 5 it writes
(ecwtest.c) and compares the server's files with those on the hard disk."""
import argparse, json, os, random, resource, shutil, signal, socket, subprocess, sys, tempfile, threading, time
HERE = os.path.dirname(os.path.realpath(__file__))
ROOT = os.path.realpath(HERE + '/../../..')
ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument('--tree', default=ROOT + '/86Box', help='86Box source tree with a build')
ap.add_argument('--askorg', action='store_true', help='leave ASKORG in AUTOEXEC.BAT')
ap.add_argument('--errors', type=float, default=0, help='part of the bytes that is damaged, lost or added')
ap.add_argument('--delay', type=float, default=0, help='seconds each way')
ap.add_argument('--telnet', action='store_true', help='change FF as a modem in telnet mode does')
ap.add_argument('--cut', type=int, default=0, help='nothing gets through after so many bytes')
ap.add_argument('--log', action='store_true', help="show the server's log")
ap.add_argument('--realtime', action='store_true',
                help='not faster than a real machine; without it --delay and the timeouts of the server '
                     'are several times longer for the guest')
ap.add_argument('--touch', action='store_true', help='another program appends to the file while it is read')
ap.add_argument('--seed', type=int, default=1, help='for ECWTEST')
ap.add_argument('--parts', default='nsml', help='for ECWTEST')
ap.add_argument('--drop', type=int, default=0, help='the connection breaks each time about so many bytes went through')
ap.add_argument('--silent', action='store_true', help='--drop: without the modem noticing')
ap.add_argument('--restart', type=int, default=0, metavar='N', help='the server is started anew after every N WRITEs')
ap.add_argument('--drive', action='store_true', help='test the network drive')
ap.add_argument('--part', type=int, default=0, help='1: only ECDTEST, 2: only COMMAND.COM, 3: the line dies during COPY, '
                     '4: refusals while loading, a file that grows, 5: ECWTEST')
ap.add_argument('--answers', default='wua', help='keys for "Abort, retry, fail"; then always a')
ap.add_argument('--no-cache', action='store_true', help='load with /C-')
ap.add_argument('--server', type=int, default=0, metavar='PORT', help='use this server instead of a new one')
ap.add_argument('--full', type=int, default=0, metavar='BYTES', help='no file of the server gets longer')
ap.add_argument('--kill-at', metavar='TEXT:N', help="pull the plug when TEXT is N times in the server's log")
ap.add_argument('--change-at', metavar='TEXT:N:FILE', help='append to a served file at that moment')
ap.add_argument('--delete-at', metavar='TEXT:N:FILE', help='delete a served file at that moment')
ap.add_argument('--no-snapshots', action='store_true', help='the server keeps no copy of the old contents of a file')
ap.add_argument('--limit', type=float, default=100, help='seconds until it is stopped')
ap.add_argument('--batch', help='run this batch file instead; ADDRESS is replaced')
ap.add_argument('--exe', default=HERE + '/ECNET.EXE', help='another ECNET.EXE')
ap.add_argument('--hd', help='use this hard disk image and keep the changes; made if it does not exist')
ap.add_argument('--served', help='serve this folder; filled if it does not exist')
ap.add_argument('--kill', type=float, default=0, help='pull the plug so many seconds after the start of the batch file')
ap.add_argument('--show', action='store_true', help='show the whole output of --drive')
a, args = ap.parse_known_args()
if a.part == 3 and not a.cut:
    a.cut = 6000
a.tree = os.path.realpath(a.tree)


def relay(src, dst, rnd, up, total):
    """a bad line between the modem and the server"""
    queue, cond = [], threading.Condition()

    def sender():
        while True:
            with cond:
                while not queue:
                    cond.wait()
                when, data = queue.pop(0)
            time.sleep(max(0, when - time.monotonic()))
            try:
                if data is None:
                    dst.shutdown(socket.SHUT_WR)
                    return
                dst.sendall(data)
            except OSError:
                return
    threading.Thread(target=sender, daemon=True).start()
    limit = a.drop and rnd.randrange(a.drop // 2, a.drop * 3 // 2)
    while True:
        try:
            data = src.recv(4096)
        except OSError:
            data = b''
        out = bytearray()
        for b in data:
            total[0] += 1
            limit -= 1
            if a.cut and total[0] > a.cut or a.drop and limit <= 0:
                break
            if rnd.random() < a.errors:
                kind = rnd.randrange(3)
                if kind == 0:
                    continue
                if kind == 1:
                    b ^= 1 << rnd.randrange(8)
                else:
                    out.append(rnd.randrange(256))
            if a.telnet and b == 0xFF:
                if up:
                    out.append(b)
                else:
                    continue
            out.append(b)
        if a.drop and limit <= 0 and data:
            if not a.silent:
                print('line dropped', file=sys.stderr)
                for x in (src, dst):
                    try:
                        x.shutdown(socket.SHUT_RDWR)
                    except OSError:
                        pass
                return
            continue
        with cond:
            queue.append((time.monotonic() + a.delay, bytes(out) if data else None))
            cond.notify()
        if not data:
            return


def bad_line(port):
    ls = socket.create_server(('127.0.0.1', 0))

    def run():
        rnd, total = random.Random(1), [0]
        while True:
            c, _ = ls.accept()
            try:
                d = socket.create_connection(('127.0.0.1', port))
            except OSError:
                c.close()
                continue
            for x in (c, d):
                x.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            threading.Thread(target=relay, args=(c, d, rnd, True, total), daemon=True).start()
            threading.Thread(target=relay, args=(d, c, rnd, False, total), daemon=True).start()
    threading.Thread(target=run, daemon=True).start()
    return ls.getsockname()[1]


def watch(path):
    """lets the machine run until the batch file is over; returns the last screen"""
    with socket.socket(socket.AF_UNIX) as sock:
        sock.connect(path)
        f = sock.makefile('rwb')

        def ask(c):
            f.write(c.encode() + b'\n'); f.flush()
            return json.loads(f.readline())
        t0 = time.monotonic()
        screen, i, keys = '', 0, iter(a.answers)     # retry, fail, abort
        while 'BATCH OVER' not in screen and time.monotonic() - t0 < a.limit:
            i += 1
            ask('step 20' if a.realtime else 'step 1000')
            if a.realtime:
                time.sleep(max(0, t0 + i * 0.02 - time.monotonic()))
            if i % 50 == 0 or not a.realtime:
                screen = '\n'.join(bytes.fromhex(x).decode('cp437').rstrip('\0 ') for x in ask('text')['chars'])
                last = [x for x in screen.split('\n') if x][-1:]
                if last and last[0].startswith('A(bbruch)') and last[0].endswith('?'):
                    asked.append(next(keys, 'a'))
                    code = {'w': 17, 'u': 22, 'a': 30}[asked[-1]]
                    ask(f'key down {code}'); ask('step 60'); ask(f'key up {code}'); ask('step 300')
        if 'BATCH OVER' not in screen:
            print('--- STOPPED, screen:\n' + screen + '\n' + json.dumps(ask('regs')))
        ask('step 2000')
        f.write(b'quit\n'); f.flush()
        f.readline()
    time.sleep(1)


def touch(name):
    while not os.path.exists(name) or not os.path.getsize(name):
        time.sleep(0.05)
    for _ in range(3):
        time.sleep(1.2)                      # the server looks once a second
        if os.path.exists(name):
            open(name, 'ab').write(b'x')


def run(cmd):
    """like subprocess.run, but the emulator it starts ends with this program"""
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, start_new_session=True,
                         env=dict(os.environ, TMPDIR=work))
    groups.append(p.pid)
    out, err = p.communicate()
    return subprocess.CompletedProcess(cmd, p.returncode, out, err)


def tree(top):
    """something to look at on the network drive; returns the listing ECDTEST must print"""
    rnd, out = random.Random(1), []
    files = {'HELLO.TXT': b'Hello from the server\r\n', 'BIG.BIN': rnd.randbytes(40000),
             'SUB/DATA.BIN': rnd.randbytes(3000), 'SUB/ECDTEST.EXE': open(HERE + '/ECDTEST.EXE', 'rb').read(),
             'SUB/T.BAT': b'echo batch file on the network\r\n', 'NOEXT': b'x', 'SUB/A/B/C/D/DEEP.TXT': b'deep'}
    files |= {f'SIZES/S{n}.BIN': rnd.randbytes(n) for n in (0, 1, 511, 512, 513, 4096, 8193)}
    files |= {f'SUB/A/MANY/F{n:03}.X': b'' for n in range(20)}
    for name, data in files.items():
        p = f'{top}/{name}'
        os.makedirs(os.path.dirname(p), exist_ok=True)
        open(p, 'wb').write(data)
    os.chmod(top + '/SIZES/S513.BIN', 0o444)
    os.mkdir(top + '/EMPTY')
    for d, ds, fs in os.walk(top):
        for n in ds + fs:
            p = os.path.join(d, n)
            when = time.mktime((2025, 3, rnd.randint(1, 28), rnd.randint(4, 23), rnd.randint(0, 59), 2 * rnd.randint(0, 29), 0, 0, -1))
            attr = 0x10 if n in ds else 0x21 if n == 'S513.BIN' else 0x20
            t = time.localtime(when)
            out.append((p, when, f'= {p[len(top):]} {attr:02X} {0 if n in ds else os.path.getsize(p)} '.replace('/', '\\')
                        + f'{(t[0] - 1980) << 9 | t[1] << 5 | t[2]:04X} {t[3] << 11 | t[4] << 5 | t[5] // 2:04X}'))
    for p, when, _ in out:
        os.utime(p, (when, when))
    return sorted(x[2] for x in out)


DRIVE_TEST = r"""ecdtest /M >ectest.log
ecnet /u >>ectest.log
ecnet n: ADDRESS >>ectest.log
ecnet n: ADDRESS >>ectest.log
ecdtest N: C:\REF >>ectest.log
dir n: >>ectest.log
dir n:\sub\a\many\*.x /w >>ectest.log
copy n:\big.bin c:\copy.bin >>ectest.log
copy n:\sizes\*.* c:\copies >>ectest.log
copy c:\config.sys n:\ >>ectest.log
copy n:\hello.txt+n:\noext c:\both.txt >>ectest.log
type n:\hello.txt >>ectest.log
del n:\hello.txt >>ectest.log
n:
cd sub
cd >>c:\ectest.log
dir *.exe >>c:\ectest.log
ecdtest /x >>c:\ectest.log
command /c t >>c:\ectest.log
c:\ecnet /u >>c:\ectest.log
c:
ecnet >>ectest.log
ecnet /u >>ectest.log
ecnet >>ectest.log
dir n: >>ectest.log
ecdtest /M >>ectest.log
echo BATCH OVER
"""


DEAD_TEST = r"""ecdtest /M >ectest.log
ecnet n: ADDRESS >>ectest.log
copy n:\hello.txt c:\copy.bin >>ectest.log
dir n:\ >>ectest.log
copy n:\big.bin c:\big.bin >>ectest.log
ecdtest N: C:\REF >>ectest.log
copy n:\hello.txt c:\copies >>ectest.log
dir n:\hello.* >>ectest.log
type n:\nofile.txt >>ectest.log
ecnet >>ectest.log
ecnet /u >>ectest.log
ecdtest /M >>ectest.log
echo BATCH OVER
"""
LOAD_TEST = r"""ecdtest /M >ectest.log
ecnet n: ADDRESS /pwrong >>ectest.log
ecnet c: ADDRESS /psecret >>ectest.log
ecnet n: 127.0.0.1:1 >>ectest.log
ecnet >>ectest.log
ecnet ADDRESS /psecret >>ectest.log
ecdtest /w g:\hello.txt >>ectest.log
ecnet /u >>ectest.log
ecdtest /M >>ectest.log
echo BATCH OVER
"""
WRITE_TEST = r"""ecdtest /M >ectest.log
ecnet n: ADDRESS >>ectest.log
ecwtest N:\W C:\W SEED PARTS >>ectest.log
ecnet >>ectest.log
md n:\w\cmd
copy c:\ref\sizes\*.* n:\w\cmd >>ectest.log
ren n:\w\cmd\s5*.bin t*.dat
del n:\w\cmd\*3.bin
copy n:\w\cmd\t511.dat+n:\w\cmd\t512.dat n:\w\cmd\both.txt >>ectest.log
echo one >n:\w\cmd\echo.txt
echo two >>n:\w\cmd\echo.txt
md c:\w\cmd
copy c:\ref\sizes\*.* c:\w\cmd >>ectest.log
ren c:\w\cmd\s5*.bin t*.dat
del c:\w\cmd\*3.bin
copy c:\w\cmd\t511.dat+c:\w\cmd\t512.dat c:\w\cmd\both.txt >>ectest.log
echo one >c:\w\cmd\echo.txt
echo two >>c:\w\cmd\echo.txt
ecwtest /B n:\big.dat 40 >>ectest.log
ecnet /u >>ectest.log
ecdtest /M >>ectest.log
echo BATCH OVER
"""
asked = []


def serve(port):
    program = [HERE + '/../ecnetd.py']
    if a.no_snapshots:
        program = ['-c', 'import sys; sys.path.insert(0, sys.argv.pop(1)); import ecnetd; '
                   'ecnetd.SNAPSHOT_MAX = 0; ecnetd.clone = lambda *a: False; ecnetd.main()',
                   HERE + '/..']
    return subprocess.Popen([sys.executable, *program, '--listen', f'127.0.0.1:{port}', '-v', work + '/served']
                            + (['--password', 'secret'] if a.part == 4 else []),
                            preexec_fn=(lambda: resource.setrlimit(resource.RLIMIT_FSIZE, (a.full, a.full))) if a.full else None,
                            stdout=open(work + '/server.log', 'a'), stderr=subprocess.STDOUT)


def logged(what):
    text, n = what.rsplit(':', 1)
    return open(work + '/server.log').read().count(text) >= int(n)


def change_at():
    what, name = (a.change_at or a.delete_at).rsplit(':', 1)
    while not logged(what):
        time.sleep(0.01)
    if a.delete_at:
        os.unlink(f'{work}/served/{name}')
        return
    with open(f'{work}/served/{name}', 'ab') as f:
        f.write(b'changed on the host')


def restarts(port):
    global srv
    n = 0
    while True:
        time.sleep(0.05)
        now = open(work + '/server.log').read().count(': WRITE ')
        if now - n >= a.restart:
            srv.kill(); srv.wait()               # as with a power failure: nothing is put in order
            print('server started anew', file=sys.stderr)
            srv = serve(port)
            n = now


def grow():
    while f'OPEN 000100 \\HELLO.TXT -> 32' not in open(work + '/server.log').read():
        time.sleep(0.1)
    for c in b'abcd':
        time.sleep(1.2)
        with open(work + '/served/HELLO.TXT', 'ab') as f:
            f.write(bytes((c,)))


def from_disk(name):
    return subprocess.run(['mtype', '-i', img + '@@8704', name], capture_output=True).stdout


def same_trees(name):
    """the directory on the hard disk and the one on the server"""
    os.makedirs(work + '/disk')
    subprocess.run(['mcopy', '-s', '-m', '-i', img + '@@8704', '::' + name, work + '/disk'])
    out = []
    trees = [{os.path.relpath(os.path.join(d, f), top): os.path.join(d, f) for d, ds, fs in os.walk(top) for f in ds + fs
              if not f.startswith('.ecnet-')}         # of a server that was killed
             for top in (f'{work}/served/{name}', f'{work}/disk/{name}')]
    if trees[0].keys() != trees[1].keys() or not trees[0]:
        out.append(f'only on one side: {trees[0].keys() ^ trees[1].keys()}')
    for f in trees[0].keys() & trees[1].keys():
        p, q = trees[0][f], trees[1][f]
        if os.path.isfile(p):
            x, y = open(p, 'rb').read(), open(q, 'rb').read()
            if x != y:
                at = next((i for i, (c, d) in enumerate(zip(x, y)) if c != d), min(len(x), len(y)))
                out.append(f'server and hard disk differ: {f}, {len(x)} and {len(y)} bytes, first at {at}')
            if f.startswith('cmd/s') and int(os.path.getmtime(p)) != int(os.path.getmtime(q)):
                out.append(f'time: {f}')
    return out


def check_drive(log, listing):
    """what is wrong in the output of the batch file"""
    log = log.replace('\r', '')
    if a.part == 5:
        bad = [l for l in log.split('\n') if 'WRONG' in l] + [w for w in ('All right.', 'ECNET is unloaded', 'result 0') if w not in log]
        free = [l for l in log.split('\n') if l.startswith('free ')]
        return bad + (['memory'] if len(free) != 2 or free[0] != free[1] else []) + same_trees('W')
    if a.part == 4:
        free = [l for l in log.split('\n') if l.startswith('free ')]
        return [w for w in ('wants another password', 'This drive letter is in use', 'No connection', 'ECNET is not loaded',
                            'Drive G: is connected', 'grown by a\ngrown by b\ngrown by c\ngrown by d\nnow 27\n', 'ECNET is unloaded')
                if w not in log] + (['memory'] if len(free) != 2 or free[0] != free[1] else [])
    if a.part == 3:
        free = [l for l in log.split('\n') if l.startswith('free ')]
        return [w for w, ok in (('questions: ' + ''.join(asked), asked == list('wua')), ('state', 'connection lost' in log),
                                ('a cached file', from_disk('::COPIES/HELLO.TXT') == from_disk('::REF/HELLO.TXT') != b''),
                                ('the cached directory', log.count('HELLO    TXT') == 2),
                                ('unloading', 'ECNET is unloaded' in log), ('memory', len(free) == 2 and free[0] == free[1]),
                                ('ECDTEST was not ended', 'files,' not in log)) if not ok]
    bad = [l for l in log.split('\n') if 'WRONG' in l]
    if a.batch:
        return [] if 'ecdtest N:' not in open(a.batch).read() or 'All right.' in log and not bad else bad or ['ECDTEST']
    if a.part != 2 and sorted(l for l in log.split('\n') if l.startswith('= ')) != listing:
        bad.append('the listing differs: ' + str(set(listing) ^ {l for l in log.split('\n') if l.startswith('= ')}))
    if a.part != 2 and 'All right.' not in log:
        bad.append('ECDTEST did not end well')
    free = [l for l in log.split('\n') if l.startswith('free ')]
    if len(free) != 2 or free[0] != free[1]:
        bad.append(f'memory before and after: {free}')
    wanted = ['ECNET is not loaded', 'Drive N: is connected', 'already loaded', 'ECNET is unloaded']
    if a.part == 1:
        return bad + ['missing: ' + w for w in wanted if w not in log]
    for want in (*wanted, 'N:\\SUB\n', 'running N:\\SUB\\ECDTEST.EXE',
                 '> echo batch file on the network', 'Change to another drive first', 'connected\nOpen files: 0\n',
                 'ECNET is unloaded', 'Hello from the server\n'):
        if want not in log:
            bad.append('missing: ' + repr(want))
    if log.count('Hello from the server') != 1:
        bad.append('TYPE')
    os.mkdir(work + '/back')
    subprocess.run(['mcopy', '-s', '-i', img + '@@8704', '::COPY.BIN', '::COPIES', '::BOTH.TXT', work + '/back'])
    served, back = work + '/served/', work + '/back/'
    pairs = [('BIG.BIN', 'COPY.BIN')] + [(f'SIZES/{n}', f'COPIES/{n}') for n in os.listdir(served + 'SIZES')]
    for s, d in pairs:
        try:
            if open(served + s, 'rb').read() != open(back + d, 'rb').read():
                bad.append('COPY: ' + s)
        except OSError as e:
            if os.path.getsize(served + s):          # COMMAND.COM does not copy empty files
                bad.append(f'COPY: {e}')
    return bad


groups = []
signal.signal(signal.SIGTERM, lambda *_: sys.exit(1))
work = tempfile.mkdtemp(prefix='ecnet-')
srv = None
try:
    img = work + '/hd.img'
    shutil.copy(a.hd if a.hd and os.path.exists(a.hd) else ROOT + '/disks/dcp-hd.img', img)
    if a.served:
        fresh = not os.path.exists(a.served)
        os.makedirs(a.served, exist_ok=True)
        os.symlink(os.path.realpath(a.served), work + '/served')
    else:
        fresh = True
        os.mkdir(work + '/served')
    listing = tree(work + '/served') if a.drive and fresh else None
    srv = serve(0) if not a.server else None
    log = f'127.0.0.1:{a.server}'
    for _ in range(50 if srv else 0):
        time.sleep(0.1)
        log = open(work + '/server.log').read()
        if '127.0.0.1:' in log:
            break
    port = log.split('127.0.0.1:')[1].split()[0].strip('.,')
    if a.errors or a.delay or a.telnet or a.cut or a.drop:
        port = bad_line(int(port))
    if a.restart:
        threading.Thread(target=restarts, args=(int(log.split('127.0.0.1:')[1].split()[0].strip('.,')),), daemon=True).start()
    if a.change_at or a.delete_at:
        threading.Thread(target=change_at, daemon=True).start()
    if a.part == 4:
        threading.Thread(target=grow, daemon=True).start()
    if a.touch:
        threading.Thread(target=touch, args=(work + '/served/ECTEST.$$$',), daemon=True).start()
    auto = subprocess.run(['mtype', '-i', img + '@@8704', '::AUTOEXEC.BAT'], capture_output=True).stdout
    if not a.askorg:
        auto = b''.join(l for l in auto.splitlines(True) if not l.lower().startswith(b'askorg'))
    open(work + '/AUTOEXEC.BAT', 'wb').write(auto)
    cmd = ' '.join(args if any(x.upper() == '/T' for x in args) else [f'127.0.0.1:{port}'] + args)
    open(work + '/T.BAT', 'w', newline='').write(f'ectest {cmd} >ectest.log\r\necho BATCH OVER\r\n')
    if a.drive:
        lines = {3: DEAD_TEST, 4: LOAD_TEST, 5: WRITE_TEST.replace('SEED', str(a.seed)).replace('PARTS', a.parts)}.get(a.part, DRIVE_TEST).splitlines(True)
        if a.part == 1:
            lines = [l for l in lines if l.startswith(('ecdtest', 'ecnet', 'echo'))]
        if a.part == 2:
            lines = [l for l in lines if not l.startswith('ecdtest N:')]
        if a.batch:
            lines = open(a.batch).readlines()
        if a.no_cache:
            lines = [l.replace('ADDRESS', 'ADDRESS /C-') for l in lines]
        if a.restart:
            lines = [l.replace('big.dat 40', f'big.dat {a.restart // 3}') for l in lines]    # else it is never done
        open(work + '/T.BAT', 'w', newline='').write(
            ''.join(lines).replace('\\\\', '\\').replace('ADDRESS', f'127.0.0.1:{port}').replace('\n', '\r\n'))
        for d in ('REF', 'COPIES'):
            subprocess.run(['mdeltree', '-i', img + '@@8704', '::' + d], stderr=subprocess.DEVNULL)
        subprocess.run(['mcopy', '-s', '-i', img + '@@8704', os.path.realpath(work + '/served'), '::REF'], check=True)
        subprocess.run(['mmd', '-i', img + '@@8704', '::COPIES'], check=True)
        for f in (a.exe, HERE + '/ECDTEST.EXE', HERE + '/ECWTEST.EXE', HERE + '/ECATEST.EXE'):
            subprocess.run(['mcopy', '-o', '-i', img + '@@8704', f, '::'], check=True)
    for f in (work + '/AUTOEXEC.BAT', work + '/T.BAT', HERE + '/ECTEST.EXE'):
        subprocess.run(['mcopy', '-o', '-i', img + '@@8704', f, '::'], check=True)
    cfg = [l for f in ('ask.args', 'hd.args') for l in open(f'{ROOT}/harness/{f}').read().split('\n') if l]
    cfg = [l.replace('serial1_device=automation', 'serial1_device=char_modem') for l in cfg]
    ecrun = [sys.executable, ROOT + '/harness/ecrun.py', '--tree', a.tree, *cfg, '--cfg', f'Hard disks|hdd_01_fn={img}']
    start = ['wait text 100000 C:\\>', 'step 1500', 'type t\\n']
    r = run([*ecrun, '--serve', work + '/vm', *start])
    if a.kill or a.kill_at:
        with socket.socket(socket.AF_UNIX) as sock:     # leave the emulator running, then kill it
            sock.connect(work + '/vm/s')
            f = sock.makefile('rwb')
            t0 = time.monotonic()
            while not logged(a.kill_at) and time.monotonic() - t0 < a.limit if a.kill_at else time.monotonic() - t0 < a.kill:
                f.write(b'step 50\n'); f.flush(); f.readline()
            for g in groups:
                os.killpg(g, signal.SIGKILL)
            time.sleep(0.5)
        groups.clear()
        print(f'killed after {time.monotonic() - t0:.1f} s')
    else:
        watch(work + '/vm/s')
    log = subprocess.run(['mtype', '-i', img + '@@8704', '::ECTEST.LOG'], capture_output=True).stdout.decode('cp437')
    if a.drive:
        bad = check_drive(log, listing)
        print('\n'.join(l for l in log.replace('\r', '').split('\n') if a.show or bad or l.startswith(('speed', 'space')) or ' KB written' in l)
              + '\n' + ('\n'.join(bad) or 'The network drive is right.'))
        log = '' if bad else 'Done.'
    else:
        print(log.replace('\r', ''), end='')
    if a.kill or a.kill_at:
        sys.exit(0)
    ok = 'Done.' in log and 'WRONG' not in log or '0 wrong' in log
    if not ok:
        print('--- emulator\n' + r.stdout[-2500:] + r.stderr[-1500:])
        print('--- server\n' + (open(work + '/server.log').read()[-2500:] if srv else ''))
    elif a.log:
        print('--- server\n' + open(work + '/server.log').read())
    sys.exit(not ok)
finally:
    for g in groups:
        try:
            os.killpg(g, signal.SIGTERM)
        except ProcessLookupError:
            pass
    if srv:
        srv.terminate(); srv.wait()
    if a.hd:
        shutil.copy(img, a.hd)
    shutil.rmtree(work, ignore_errors=True)
