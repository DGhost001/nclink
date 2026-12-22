#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Falk Ahlendorf
"""patch_askorg.py ASKORG.COM ASKORG19.COM - limit ASKORG's 8250 imitation to 19200 baud.

ASKORG (DCP, "ASKORG.COM - RED/E21 - 4/88", V 2.0) lets programs that
program the 8250 of a PC use the EC 1834's ASK adapter.  It passes the 8250
divisor unchanged to the ASK's 8253, which clocks the Z80 SIO; the ASK only
works up to 19200 baud (divisor 6).  Norton Commander's Link asks for
115200 (divisor 1) and then gets no working line at all.

The patch raises divisors 1..5 to 6 for the 8253 only; programs still read
back the divisor they wrote.  It replaces the load of the divisor at 0A18h
with a call to a 14-byte routine that takes the place of the unused text
"RED/E21 - 4/88" at 0110h:

    0110  mov ax,[cs:di]    ; divisor, as before
          dec ax            ; 1..5 -> 0..4; 0 (= 65536) stays large
          cmp ax,5
          jae 011C
          mov ax,5
    011C  inc ax
          ret
"""
import hashlib, sys

ORIGINAL_SHA1 = 'b418d2778b8bc4db6c63bc2595e0583535b82cb6'   # 4278 bytes, 28.04.89
ROUTINE = bytes.fromhex('2e8b05' '48' '3d0500' '7303' 'b80500' '40' 'c3')
CALL_AT, ROUTINE_AT = 0x0A18, 0x0110


def patch(data):
    d = bytearray(data)
    o = lambda addr: addr - 0x100                        # .COM files start at 100h
    assert d[o(CALL_AT):o(CALL_AT) + 3] == bytes.fromhex('2e8b05')
    assert d[o(ROUTINE_AT):o(ROUTINE_AT) + 14] == b'RED/E21 - 4/88'
    d[o(ROUTINE_AT):o(ROUTINE_AT) + 14] = ROUTINE
    rel = (ROUTINE_AT - (CALL_AT + 3)) & 0xFFFF
    d[o(CALL_AT):o(CALL_AT) + 3] = b'\xe8' + rel.to_bytes(2, 'little')
    return bytes(d)


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__.split('\n')[0])
    data = open(sys.argv[1], 'rb').read()
    if hashlib.sha1(data).hexdigest() != ORIGINAL_SHA1:
        sys.exit(f'{sys.argv[1]} is not the ASKORG.COM this patch is for')
    open(sys.argv[2], 'wb').write(patch(data))
    print(f'{sys.argv[2]} written')


if __name__ == '__main__':
    main()
