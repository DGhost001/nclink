# ECNET

A network drive for DOS over a serial line and a modem that dials IP addresses
([Zimodem](https://github.com/bozimmerman/Zimodem), or the modem of
[86Box](https://86box.net)), made for the Robotron EC 1834 at 19200 baud.

So far: the server, a test client, and for DOS a drive that can only be read. Writing,
the local cache and dialing again after a lost connection do not exist yet.

| File | |
| --- | --- |
| `ecnetd.py` | the server: serves a folder |
| `ecnet_client.py` | test client: `dir`, `get`, `put`, `del`, `md`, `rd`, `ren`, `df` |
| `ecnet_link.py`, `ecnet_proto.py` | frames and link, message numbers |
| `PROTOCOL.md` | the protocol |
| `test_ecnet.py` | tests, on a simulated 19200-baud line with errors |
| `dos/` | DOS part, see below |

Python 3 on Linux, no other packages.

```
./ecnetd.py -v ~/dosfiles                                    # this computer only (86Box)
./ecnetd.py --listen 0.0.0.0 --password WORD ~/dosfiles      # for a real modem
./ecnet_client.py 127.0.0.1 dir
./test_ecnet.py -v
```

The port is 1834. The password and all data go over the network unencrypted, so
use it in your own network only.

- Long names appear as `LONGNA~1.TXT`. Files starting with a dot and links that lead
  out of the folder are not served.
- The attributes hidden and system are kept in the extended attribute
  `user.ecnet.attr`, read-only is the host's write permission.
- Programs on the host do not know about DOS locks. If a file is changed on the host
  while a DOS program has it open and writes to it, both versions are kept: the
  DOS one as `NAME.C01`. A program that reads a file, closes it and writes it anew later
  overwrites changes made in between, as on any network drive.
- Saving replaces the file, so hard links to it keep the old contents.

## DOS

`dos/` needs Open Watcom, nasm and Python; `make` builds the programs.

```
ECNET 192.168.1.10:1834 [/Ppassword]       dials and adds the next free drive letter
ECNET N: 192.168.1.10:1834                 the same with a chosen letter
ECNET                                      shows the state
ECNET /U                                   hangs up and removes the drive
```

`/B9600` sets another speed, `/N` is for a cable without CTS. The drive takes 14 KB of
memory and needs DOS or DCP 3.10 to 3.31 and a `LASTDRIVE` in CONFIG.SYS that has room
for the letter. Only DCP 3.30 has been tested.

- Everything that reads works: `DIR`, `CD`, `COPY` from it, programs and batch files
  started from it, also old programs that use FCBs. Whatever writes gets "access denied".
- Nothing is cached, except one page of 512 bytes: starting a program of 40 KB takes
  about 25 seconds each time.
- If the line is lost, DOS reports after 30 to 40 seconds that the drive is not ready.
  Retry does not help yet: `ECNET /U`, then load it again.

| File | |
| --- | --- |
| `ecnet.c` | command line, loading and unloading; not resident |
| `ecredir.c` | the drive: DOS's network redirector, INT 2Fh AH=11h |
| `ecres.asm` | the INT 2Fh handler, "not ready", the layout in memory |
| `omfinit.py` | puts object files into the part that does not stay resident |
| `ecask.asm` | the ASK by interrupt, ring buffers, frames |
| `eclink.c` | link and requests, runs in the background |
| `ecmodem.c` | dialing and hanging up |
| `ectest.c` | `ECTEST`: test of the line: speed, errors, CPU load |
| `ecdtest.c` | `ECDTEST N: C:\REF`: compares the drive with a copy of the served folder |
| `emutest.py` | runs both in the emulated EC 1834, also with a bad or slow line |

**ASKORG must not be loaded**: the program works with the ASK itself, and only with
the modem at COM1. The modem must be set to 19200 baud, 8N1, no or RTS/CTS flow control.

```
ECTEST /T                          the ASK alone, without modem
ECTEST 192.168.1.10:1834           dials the server and measures; Esc stops
ECTEST 192.168.1.10:1834 /N        the same if the cable has no CTS
```

`/K32` moves 32 KB, `/B9600` sets another speed, `/PWORD` is the password. The program
writes `\ECTEST.$$$` on the server and `ECTEST.TMP` in the current directory, and
deletes both at the end.

At 19200, with 4 requests open:

| | Write | Read | |
| --- | --- | --- | --- |
| emulator with the timing of the real machine | 1680 bytes/s | 1670 bytes/s | 50 % CPU load |
| real EC 1834, Zimodem on Wi-Fi | 700 bytes/s | 1285 bytes/s | no errors, CTS never off |
