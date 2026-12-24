#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Falk Ahlendorf
"""omfinit.py FILE.o...  puts the segments of an object file into the part of
ECNET.EXE that is thrown away once it is resident (see ecnet.lnk)"""
import sys
NEW = {b'_TEXT': b'I_TEXT', b'CODE': b'I_CODE', b'CONST': b'I_CONST', b'CONST2': b'I_CONST2',
       b'_DATA': b'I_DATA', b'DATA': b'I_DATA', b'_BSS': b'I_BSS', b'BSS': b'I_BSS'}
for name in sys.argv[1:]:
    d, out, p = open(name, 'rb').read(), bytearray(), 0
    while p < len(d):
        n = int.from_bytes(d[p + 1:p + 3], 'little')
        kind, body = d[p], d[p + 3:p + 2 + n]
        p += 3 + n
        if kind == 0x96:                     # LNAMES
            names, q = [], 0
            while q < len(body):
                names.append(body[q + 1:q + 1 + body[q]])
                q += 1 + body[q]
            body = b''.join(bytes((len(x),)) + x for x in (NEW.get(x, x) for x in names))
        rec = bytes((kind,)) + (len(body) + 1).to_bytes(2, 'little') + body
        out += rec + bytes((-sum(rec) & 0xFF,))
    open(name, 'wb').write(out)
