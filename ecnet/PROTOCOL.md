# ECNET protocol, version 1

Client: the DOS driver (or `ecnet_client.py`). Server: `ecnetd.py`. The client
dials the server; one connection carries one client. All numbers are
little-endian. "Page" is 512 bytes.

## 1. Frames

The layout and CRC are those of xfer3; its four position bytes have a new meaning.

| Byte | Field | |
| --- | --- | --- |
| 0 | type | 01–03 link, 10h and up messages |
| 1 | seq | number of this frame, 0–255 and round again |
| 2 | ack | number of the next frame expected from the other side |
| 3 | req | request number |
| 4 | flags | 1 NAK, 2 MORE, 4 RETRY, 8 ERROR |
| 5 | length | 0–132 |
| 6 | data | |
| 6+length | CRC | CRC-16/CCITT-FALSE (polynomial 1021h, start FFFFh) of all bytes before it |

A frame is sent between two `C0` bytes. Inside, `C0` is sent as `DB DC`, `DB`
as `DB DD`, `+` (2Bh) as `DB DE` and `FF` as `DB DF`. So data can never contain the
modem's `+++`, and a modem in telnet mode, which `ATDT` turns on in a Zimodem,
finds no `FF` to change. Anything before the first `C0`, such as `CONNECT 19200`, is ignored.

## 2. Link

| Type | | Data |
| --- | --- | --- |
| 01 SYN | client: start | 4 random bytes |
| 03 SYNACK | server's answer | the same 4 bytes |
| 02 ACK | only acknowledges; not numbered itself | |

- The client repeats SYN every second until SYNACK comes. Both then count from 0.
  A repeated SYN with the same bytes changes nothing.
- At most **4 frames** may be unacknowledged. The receiver takes frames only in
  order. Every frame acknowledges through `ack`; ACK is for when there is nothing to send.
- A damaged or missing frame is answered once with ACK + NAK. The sender then
  repeats everything from `ack` on.
- Without an acknowledgement the sender repeats after 2 s, then 4 s, then every
  8 s. After 30 s without progress the link is dead: hang up and dial again.
- A message longer than 132 bytes is sent in consecutive frames, all but the last with MORE;
  nothing else, not even an answer to INVALIDATE, goes between them.

## 3. Requests

The client numbers its requests 1–255 in turn (`req`) and may have **8** open at a
time. The answer has the same `req` and the type + 80h. With ERROR its data is an
error code (1 byte) and details, otherwise the answer below.

Paths are absolute, `\DIR\NAME.EXT` in code page 437, without drive, `.`, `..` or
terminator; the length of the message ends them.

| Type | Data | Answer |
| --- | --- | --- |
| 10 HELLO | version b, client d, boot d, password | version b, resumed b, server d, time w, date w |
| 11 PING | any | the same |
| 12 BYE | | ends the session; the server hangs up |
| 18 STAT | path | id d, attr b, time w, date w, size d |
| 19 DISKSPACE | | sectors per cluster w, free clusters w, bytes per sector w, clusters w |
| 20 OPEN | mode b, action b, attr b, path | handle w, result b, id d, attr b, time w, date w, size d, MD5 |
| 21 OPENDIR | path | handle w, id d, size d, MD5 |
| 22 READ | handle w, page d, count b (1–8), [offset d, length d] | the data, shorter at the end of the file |
| 23 MD5 | handle w, page d, count b (1–32) | 16 bytes for each page that exists |
| 24 WRITE | handle w, offset d, data | |
| 25 TRUNC | handle w, size d | |
| 26 COMMIT | handle w, flags b, time w, date w, [MD5] | size d, time w, date w, MD5 |
| 27 CLOSE | as COMMIT | as COMMIT; empty for directories and with flag 4 |
| 28 LOCK | handle w, offset d, length d | |
| 29 UNLOCK | handle w, offset d, length d | as COMMIT |
| 30 MKDIR, 31 RMDIR, 32 DELETE | path | |
| 33 RENAME | old path, 00, new path | |
| 34 SETATTR | attr b, path | |

Handles are 1 to FFFEh. (b = 1, w = 2, d = 4 bytes; MD5 = 16 bytes; types in hex)

- **OPEN** `mode` is the DOS open mode: access in bits 0–2, share mode in bits 4–6.
  `action` 1 opens an existing file, 2 creates or empties, 3 only creates.
  `result` 1 opened, 2 emptied, 3 created. The MD5 is that of the whole file. With result 2,
  size and MD5 are those from before it was emptied.
- **READ** also works on a file that is open for writing only, because the client needs
  the rest of a page. With `offset` and `length` only these bytes must not be locked.
- **OPENDIR** gives a directory as if it were a file of 32-byte DOS directory
  entries, sorted, with the volume label in the root. The server keeps the 500
  newest per client, so CLOSE is not necessary; error 6 means: open it again.
- `id` stands for the same path also after a restart of the server. Two paths
  could share one, so cached pages are only valid if their MD5 is right.
- **COMMIT** with flags 0 changes nothing if nothing was written, and tells the current state.
- **COMMIT, CLOSE** flags: 1 = set time and date, 2 = the MD5 of the file the
  changes are based on follows, 4 = CLOSE without the changes.

### Errors

DOS codes: 01 unknown request (HELLO: other version), 02 file, 03 path not found,
04 too many handles, 05 access denied, 06 handle, 1F general, 20 sharing, 21 lock
violation, 27 disk full, 50 exists, 56 password, 57 bad parameter. Own codes:
**C0** conflict, details = name of the second file; **C1** no HELLO yet.

## 4. Writing

WRITE and TRUNC only change the server's copy for that handle; other programs
and clients do not see them. **COMMIT**, **CLOSE** and **UNLOCK** put them into the
file: the server writes a new file, waits until it is on the disk, reads it back and
puts it in place of the old one in one step. The answer means that this is done.

- Changes that other *clients* committed in the meantime stay; only the bytes
  written through this handle are changed.
- If the file was changed *on the host* since it was opened, or does not have the
  MD5 given with flag 2, the host's version stays. The client's version is stored
  beside it as `NAME.C01` (to `.C99`) and the answer is error C0. After CLOSE the handle is gone.
- The client's version needs the old contents of the file. The server keeps a copy of them from the
  first change on, but not of files over 64 MB
  (unless the file system can share contents), nor if the host was faster than the first change. If the
  host then changed or deleted the file, nothing is stored, and the answer is error 1F (changed) or 02 (deleted).
- After any other error the handle and its changes are still there: try again, or CLOSE with flag 4.

## 5. Sharing and locks

The server applies the DOS share modes between all handles. Compatibility mode (0)
means one writer or any number of readers, except that one client may open a
file several times. LOCK fails at once if any part is locked. READ and WRITE of
a range that another handle has locked fail with 21h (the client may have the page already). CLOSE removes the locks.

**40 INVALIDATE**, server to client: id d, serial w. The contents of a file that the
client has open were changed by another client or on the host (noticed within about
a second). The client discards what it knows about it and answers C0h with the
same 6 bytes. The message comes before any answer to READ or MD5 that has the new
contents, so data and MD5 belong together if none came in between. A change committed by another client is always reported before a
LOCK that follows it is granted.

## 6. Lost connections

`client` is a fixed number of the computer, `boot` a new one each time the driver
is loaded. After a lost connection the server keeps handles, locks and changes for
**120 s**. If the client dials again and HELLO has the same two numbers, `resumed` is
1; the client repeats all requests without an answer, with their old numbers and RETRY. The
server does not execute one again whose answer it has already sent.

A `client` with a new `boot` ends its old session, unless that still has a connection: then
it is another computer with a copy of the disk.

With `resumed` 0, or a different `boot`, handles, locks and uncommitted changes are gone.
The server drops a connection that was silent for 180 s; send PING when idle.
