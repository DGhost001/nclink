#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Falk Ahlendorf
"""emutest.py [OPTIONS] [ECTEST ARGUMENTS]

Runs ECTEST.EXE in a headless emulated EC 1834 (../../../harness) whose modem
dials an ecnetd.py started here.  With /T the modem is not used."""
import argparse, json, os, random, shutil, signal, socket, subprocess, sys, tempfile, threading, time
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
a, args = ap.parse_known_args()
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
    while True:
        try:
            data = src.recv(4096)
        except OSError:
            data = b''
        out = bytearray()
        for b in data:
            total[0] += 1
            if a.cut and total[0] > a.cut:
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
            d = socket.create_connection(('127.0.0.1', port))
            for x in (c, d):
                x.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            threading.Thread(target=relay, args=(c, d, rnd, True, total), daemon=True).start()
            threading.Thread(target=relay, args=(d, c, rnd, False, total), daemon=True).start()
    threading.Thread(target=run, daemon=True).start()
    return ls.getsockname()[1]


def paced(path):
    """lets the machine run at its real speed until the batch file is over"""
    with socket.socket(socket.AF_UNIX) as sock:
        sock.connect(path)
        f = sock.makefile('rwb')

        def ask(c):
            f.write(c.encode() + b'\n'); f.flush()
            return json.loads(f.readline())
        t0 = time.monotonic()
        for i in range(1, 900 * 50):
            ask('step 20')
            time.sleep(max(0, t0 + i * 0.02 - time.monotonic()))
            if i % 50 == 0 and any(b'BATCH OVER' in bytes.fromhex(x) for x in ask('text')['chars']):
                break
        ask('step 1000')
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


groups = []
signal.signal(signal.SIGTERM, lambda *_: sys.exit(1))
work = tempfile.mkdtemp(prefix='ecnet-')
srv = None
try:
    img = work + '/hd.img'
    shutil.copy(ROOT + '/disks/dcp-hd.img', img)
    os.mkdir(work + '/served')
    srv = subprocess.Popen([sys.executable, HERE + '/../ecnetd.py', '--listen', '127.0.0.1:0', '-v', work + '/served'],
                           stdout=open(work + '/server.log', 'w'), stderr=subprocess.STDOUT)
    for _ in range(50):
        time.sleep(0.1)
        log = open(work + '/server.log').read()
        if '127.0.0.1:' in log:
            break
    port = log.split('127.0.0.1:')[1].split()[0].strip('.,')
    if a.errors or a.delay or a.telnet or a.cut:
        port = bad_line(int(port))
    if a.touch:
        threading.Thread(target=touch, args=(work + '/served/ECTEST.$$$',), daemon=True).start()
    auto = subprocess.run(['mtype', '-i', img + '@@8704', '::AUTOEXEC.BAT'], capture_output=True).stdout
    if not a.askorg:
        auto = b''.join(l for l in auto.splitlines(True) if not l.lower().startswith(b'askorg'))
    open(work + '/AUTOEXEC.BAT', 'wb').write(auto)
    cmd = ' '.join(args if any(x.upper() == '/T' for x in args) else [f'127.0.0.1:{port}'] + args)
    open(work + '/T.BAT', 'w', newline='').write(f'ectest {cmd} >ectest.log\r\necho BATCH OVER\r\n')
    for f in (work + '/AUTOEXEC.BAT', work + '/T.BAT', HERE + '/ECTEST.EXE'):
        subprocess.run(['mcopy', '-o', '-i', img + '@@8704', f, '::'], check=True)
    cfg = [l for f in ('ask.args', 'hd.args') for l in open(f'{ROOT}/harness/{f}').read().split('\n') if l]
    cfg = [l.replace('serial1_device=automation', 'serial1_device=char_modem') for l in cfg]
    ecrun = [sys.executable, ROOT + '/harness/ecrun.py', '--tree', a.tree, *cfg, '--cfg', f'Hard disks|hdd_01_fn={img}']
    start = ['wait text 100000 C:\\>', 'step 1500', 'type t\\n']
    if a.realtime:
        r = run([*ecrun, '--serve', work + '/vm', *start])
        paced(work + '/vm/s')
    else:
        r = run([*ecrun, *start, 'wait text 900000 BATCH OVER', 'step 2000', 'text'])
    log = subprocess.run(['mtype', '-i', img + '@@8704', '::ECTEST.LOG'], capture_output=True).stdout.decode('cp437')
    print(log.replace('\r', ''), end='')
    ok = 'Done.' in log and 'WRONG' not in log or '0 wrong' in log
    if not ok:
        print('--- emulator\n' + r.stdout[-2500:] + r.stderr[-1500:])
        print('--- server\n' + open(work + '/server.log').read()[-2500:])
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
    shutil.rmtree(work, ignore_errors=True)
