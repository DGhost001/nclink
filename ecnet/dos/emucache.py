#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Falk Ahlendorf
"""emucache.py [--kill SECONDS] [EMUTEST OPTIONS]

Does the cache of ECNET.EXE ever give wrong data?  Fills it in an emulated
EC 1834, changes the served files while that is off, compares, changes them
back and compares again.  With --kill the power fails while it is filled."""
import argparse, os, random, re, shutil, subprocess, sys, tempfile
HERE = os.path.dirname(os.path.realpath(__file__))
ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument('--kill', type=float, default=0)
a, more = ap.parse_known_args()
top = tempfile.mkdtemp(prefix='ecnet-')
served, hd = top + '/files', top + '/hd.img'


def run(name, *args):
    batch = f'{top}/batch'
    with open(batch, 'w') as f:
        f.write('ecnet n: ADDRESS >ectest.log\necdtest N: C:\\REF >>ectest.log\necnet >>ectest.log\necho BATCH OVER\n')
    r = subprocess.run([sys.executable, HERE + '/emutest.py', '--drive', '--show', '--batch', batch, '--hd', hd,
                        '--served', served, *more, *args], capture_output=True, text=True)
    lines = [l for l in r.stdout.split('\n') if re.match(r'\*\*\*|All right|Cache|killed|---', l)]
    print(f'{name}: exit {r.returncode}: ' + '; '.join(lines), flush=True)
    if r.returncode:
        print(r.stdout[-3000:] + r.stderr[-2000:])
    return r.returncode


def change(name, f):
    p = f'{served}/{name}'
    t = os.stat(p).st_mtime
    data = f(bytearray(open(p, 'rb').read()))
    open(p, 'wb').write(data)
    if name == 'SIZES/S512.BIN':
        os.utime(p, (t, t))                  # the same size and time, other contents


try:
    bad = run('fill', *(['--kill', str(a.kill)] if a.kill else []))
    shutil.copytree(served, top + '/first', copy_function=shutil.copy2)
    rnd = random.Random(2)
    change('BIG.BIN', lambda d: d[:20000] + b'changed' + d[20007:])
    change('SIZES/S512.BIN', lambda d: rnd.randbytes(512))
    change('SIZES/S4096.BIN', lambda d: d + b'more')
    change('SIZES/S8193.BIN', lambda d: d[:1000])
    change('SUB/DATA.BIN', lambda d: b'x' * 512 + d)
    os.unlink(served + '/SUB/A/MANY/F003.X')
    open(served + '/ADDED.TXT', 'w').write('new\n')
    bad |= run('changed')
    shutil.rmtree(served)
    shutil.copytree(top + '/first', served, copy_function=shutil.copy2)
    bad |= run('changed back')
    sys.exit(bad)
finally:
    shutil.rmtree(top, ignore_errors=True)
