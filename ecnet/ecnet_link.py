# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Falk Ahlendorf
"""ecnet_link.py - ECNET's frames and reliable link, see PROTOCOL.md.

No I/O and no clock in here: feed() takes received bytes, poll() returns the
bytes to send, and both are told the time.  The server, the test client and
the simulated line in the tests all use the same code.
"""
from collections import deque, namedtuple

FEND, ESC, PLUS, IAC = 0xC0, 0xDB, 0x2B, 0xFF
STUFF = {FEND: 0xDC, ESC: 0xDD, PLUS: 0xDE, IAC: 0xDF}
UNSTUFF = {v: k for k, v in STUFF.items()}
MAXDATA = 132                    # 4 frames carry a 512-byte page and its header
WINDOW = 4                       # frames sent but not acknowledged
MAXMSG = 4096 + 64
RTO, RTO_MAX, DEAD = 2.0, 8.0, 30.0      # seconds

# frame types of the link itself; everything from 10h up is a message
SYN, ACK, SYNACK = 0x01, 0x02, 0x03
F_NAK, F_MORE, F_RETRY, F_ERROR = 0x01, 0x02, 0x04, 0x08

Frame = namedtuple('Frame', 'type seq ack req flags data')
Message = namedtuple('Message', 'type req flags data')


def _crc_table():
    out = []
    for i in range(256):
        c = i << 8
        for _ in range(8):
            c = (c << 1 ^ 0x1021 if c & 0x8000 else c << 1) & 0xFFFF
        out.append(c)
    return out


CRC_TABLE = _crc_table()


def crc16(data):
    """CRC-16/CCITT-FALSE, as in xfer3"""
    c = 0xFFFF
    for b in data:
        c = (c << 8 & 0xFFFF) ^ CRC_TABLE[c >> 8 ^ b]
    return c


def encode(f):
    raw = bytes((f.type, f.seq, f.ack, f.req, f.flags, len(f.data))) + f.data
    raw += crc16(raw).to_bytes(2, 'little')
    out = bytearray((FEND,))
    for b in raw:
        if b in STUFF:
            out += bytes((ESC, STUFF[b]))
        else:
            out.append(b)
    out.append(FEND)
    return bytes(out)


class FrameReader:
    """bytes in, good frames out; counts the bad ones"""
    def __init__(s):
        s.buf, s.inside, s.esc, s.bad = bytearray(), False, False, 0

    def feed(s, data):
        """list of Frame, or None in place of a damaged one"""
        out = []
        for b in data:
            if b == FEND:
                if s.inside and s.buf:
                    out.append(s.decode(bytes(s.buf)))
                s.inside, s.esc = True, False
                s.buf.clear()
            elif not s.inside:
                pass                         # modem messages before the first frame
            elif s.esc:
                s.buf.append(UNSTUFF.get(b, b)); s.esc = False
            elif b == ESC:
                s.esc = True
            elif len(s.buf) <= MAXDATA + 8:
                s.buf.append(b)
        return out

    def decode(s, raw):
        if (len(raw) < 8 or len(raw) != raw[5] + 8 or raw[5] > MAXDATA
                or crc16(raw[:-2]) != int.from_bytes(raw[-2:], 'little')):
            s.bad += 1
            return None
        return Frame(raw[0], raw[1], raw[2], raw[3], raw[4], raw[6:-2])


class Link:
    """Both ends of the reliable link; the client has a nonce and calls first."""
    def __init__(s, nonce=None):
        s.reader = FrameReader()
        s.client = nonce is not None
        s.nonce = nonce
        s.dead = False
        s.stats = dict(sent=0, resent=0, received=0, timeouts=0, naks=0)
        s.syn_at = 0.0
        s.reset()

    def reset(s):
        s.up = False
        s.txseq = s.rxseq = 0                # next to send, next expected
        s.queue, s.unacked = deque(), deque()
        s.partial = {}                           # (type, request) -> its frames so far
        s.need_ack = s.send_nak = s.naked = s.resend = s.send_synack = False
        s.rto, s.timer, s.progress = RTO, None, None

    # ---- sending
    def send(s, type, req=0, data=b'', flags=0):
        parts = [data[i:i + MAXDATA] for i in range(0, len(data), MAXDATA)] or [b'']
        for i, p in enumerate(parts):
            more = F_MORE if i < len(parts) - 1 else 0
            s.queue.append((type, req, flags | more, bytes(p)))

    def idle(s):
        return not (s.queue or s.unacked or s.need_ack)

    def due(s):
        """time at which poll() must be called even without input, or None"""
        return s.timer

    def poll(s, now):
        out = bytearray()
        if s.send_synack:
            s.send_synack = False
            out += encode(Frame(SYNACK, 0, 0, 0, 0, s.nonce))
        if not s.up:
            if s.client and now >= s.syn_at:
                s.syn_at = now + 1.0
                out += encode(Frame(SYN, 0, 0, 0, 0, s.nonce))
            return bytes(out)
        if s.unacked and now - s.progress > DEAD:
            s.dead = True
            return bytes(out)
        if s.unacked and now >= s.timer:
            s.stats['timeouts'] += 1
            s.rto = min(s.rto * 2, RTO_MAX)
            s.resend = True
        if s.send_nak:
            s.send_nak = s.need_ack = False
            s.stats['naks'] += 1
            out += encode(Frame(ACK, 0, s.rxseq, 0, F_NAK, b''))
        frames = []
        if s.resend:
            s.resend = False
            frames += s.unacked
            s.stats['resent'] += len(frames)
        while s.queue and len(s.unacked) < WINDOW:
            type, req, flags, data = s.queue.popleft()
            f = (s.txseq, type, req, flags, data)
            s.txseq = (s.txseq + 1) & 0xFF
            if not s.unacked:
                s.progress = now
            s.unacked.append(f); frames.append(f)
        for seq, type, req, flags, data in frames:
            out += encode(Frame(type, seq, s.rxseq, req, flags, data))
            s.stats['sent'] += 1
        if frames:
            s.need_ack = False
            s.timer = now + s.rto
        elif s.need_ack:
            s.need_ack = False
            out += encode(Frame(ACK, 0, s.rxseq, 0, 0, b''))
        return bytes(out)

    # ---- receiving
    def feed(s, data, now):
        """list of complete messages"""
        out = []
        for f in s.reader.feed(data):
            if f is None:
                s.want_resend()
            elif f.type == SYN:
                if not s.client and len(f.data) == 4:
                    if not s.up or f.data != s.nonce:
                        s.reset()
                        s.nonce, s.up = f.data, True
                        out.append(Message(SYN, 0, 0, b''))
                    s.send_synack = True
            elif f.type == SYNACK:
                if s.client and f.data == s.nonce:
                    s.up = True
            elif s.up:
                s.acked(f, now)
                if f.type >= 0x10:
                    s.sequenced(f, out)
        return out

    def want_resend(s):
        if s.up and not s.naked:
            s.naked = s.send_nak = True

    def acked(s, f, now):
        n = (f.ack - (s.txseq - len(s.unacked))) & 0xFF
        if n > len(s.unacked):
            return                           # old news
        for _ in range(n):
            s.unacked.popleft()
        if n:
            s.rto, s.progress = RTO, now
            s.timer = now + s.rto if s.unacked else None
        if f.type == ACK and f.flags & F_NAK and s.unacked:
            s.resend = True

    def sequenced(s, f, out):
        if f.seq != s.rxseq:
            if (s.rxseq - f.seq) & 0xFF <= WINDOW:
                s.need_ack = True            # a repeat: our acknowledgement was lost
            else:
                s.want_resend()
            return
        s.rxseq = (s.rxseq + 1) & 0xFF
        s.naked = False
        s.need_ack = True
        s.stats['received'] += 1
        data = s.partial.pop((f.type, f.req), b'') + f.data
        if len(data) > MAXMSG or len(s.partial) > 16:
            s.dead = True
        elif f.flags & F_MORE:
            s.partial[f.type, f.req] = data
        else:
            out.append(Message(f.type, f.req, f.flags, data))
