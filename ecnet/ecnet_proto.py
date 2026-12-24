# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Falk Ahlendorf
"""ecnet_proto.py - message numbers and error codes, see PROTOCOL.md"""
VERSION = 1
PORT = 1834
PAGE = 512
MAXPENDING = 8                   # requests a client may have open at a time
REPLY = 0x80

HELLO, PING, BYE = 0x10, 0x11, 0x12
STAT, DISKSPACE = 0x18, 0x19
OPEN, OPENDIR, READ, MD5, WRITE, TRUNC, COMMIT, CLOSE = range(0x20, 0x28)
LOCK, UNLOCK = 0x28, 0x29
MKDIR, RMDIR, DELETE, RENAME, SETATTR = range(0x30, 0x35)
INVALIDATE = 0x40                # server to client

# OPEN actions
EXISTING, REPLACE, NEW = 1, 2, 3
# COMMIT and CLOSE flags
C_TIME, C_BASE, C_ABORT = 1, 2, 4

# DOS error codes
E_NOFILE, E_NOPATH, E_DENIED, E_HANDLE = 0x02, 0x03, 0x05, 0x06
E_FUNCTION, E_GENERAL, E_SHARE, E_LOCK = 0x01, 0x1F, 0x20, 0x21
E_FULL, E_EXISTS, E_PASSWORD, E_PARAM = 0x27, 0x50, 0x56, 0x57
# ECNET's own
E_CONFLICT, E_LOGIN = 0xC0, 0xC1


class DosError(Exception):
    def __init__(s, code, detail=b''):
        super().__init__(f'error {code:02X}h {detail.decode("cp437")}'.strip())
        s.code, s.detail = code, detail
