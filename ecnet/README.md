# ECNET

A network drive for DOS over a serial line and a modem that dials IP addresses
([Zimodem](https://github.com/bozimmerman/Zimodem), or the modem of
[86Box](https://86box.net)), made for the Robotron EC 1834 at 19200 baud.

So far: the server, a test client, and for DOS a drive with a local cache that can be read and
written and dials again by itself. Other
programs can ask it what is still to be sent.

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

The port is 1834. The password can have up to 31 characters. It and all data go over the
network unencrypted, so use it in your own network only.

- Long names appear as `LONGNA~1.TXT`. Files starting with a dot and links that lead
  out of the folder are not served.
- The attributes hidden and system are kept in the extended attribute
  `user.ecnet.attr`, read-only is the host's write permission.
- Programs on the host do not know about DOS locks. If a file is changed on the host
  while a DOS program has it open and writes to it, both versions are kept: the
  DOS one as `NAME.C01`. That needs the old contents. If the server has no copy of them (files over
  64 MB, unless the file system can share contents as btrfs and XFS do; or a change on the host just before the first write), the DOS program gets an error
  instead and its changes are lost. A program that reads a file, closes it and writes it anew later
  overwrites changes made in between, as on any network drive.
- Saving replaces the file, so hard links to it keep the old contents.

## DOS

`dos/` needs Open Watcom, nasm and Python; `make` builds the programs.

```
ECNET 192.168.1.10:1834 [/Ppassword]       dials and adds the next free drive letter
ECNET N: 192.168.1.10:1834                 the same with a chosen letter
ECNET                                      shows the state
ECNET /U                                   sends what is left, hangs up and removes the drive
ECNET /W                                   waits until everything is on the server; Esc stops waiting
ECNET /H                                   hangs up; the drive stays, with what is in the cache
ECNET /R                                   calls again
ECNET /E                                   empties the cache, but for open and unsent files
ECNET /D                                   deletes the cache file, when ECNET is not loaded
```

`/B9600` sets another speed, `/N` is for a cable without CTS, `/CD:\MY.CAC` puts the cache
elsewhere, `/C-` does without. With `/F`, `/U`, `/D` and `/H` also work if files are not completely on the server, `/H` also if
files are open. The errorlevel is 0 if all is well: `ECNET` connected, `/W` everything sent.
The drive takes 48 KB of memory, 36 KB without cache, and needs DOS or DCP 3.10 to 3.31 and a
`LASTDRIVE` in CONFIG.SYS that has room for the letter. Only DCP 3.30 has been tested.

- It works like a local drive, also for programs that are started from it, that lock parts of
  files, or that use FCBs.
- If the line is lost, ECNET dials again by itself, first after 4 seconds, later once a minute.
  A program that needs the drive meanwhile gets "drive not ready" from DOS after a while; Retry
  dials at once.

### Writing

- What a program writes goes to the cache and is sent in the background, by the timer and
  while DOS waits for a key. The program only waits if the cache is full.
- **Closing a file, flushing it (INT 21h/68h) and unlocking wait** until the server has everything
  on its disk. Until then nobody else sees any of the changes; then they see all of them.
- Files that were closed but not completely sent when the line or the power failed are sent when
  the line is back or ECNET is loaded again with the same server and cache. A file that a program
  had still open when the power failed keeps its old contents.
- If somebody else changed the file on the host in the meantime, that version stays and ours is
  stored beside it as `NAME.C01`. The program gets an error, and `ECNET` shows the name.
  If the power failed or the server was started anew in between, nobody has the old contents any more:
  then `NAME.C01` is the version of the host with the bytes that the DOS program had written.
- DOS turns every error of "close" into 6 (invalid handle). INT 21h/59h has the real one.
- After the server was started anew, or the line was dead for more than two minutes, open files are
  opened again and sent once more. Files with locks get an error, because others may
  have changed them.
- Without a cache an open file does not survive that either.

### For other programs

`dos/ecnet.h` describes the interface, `dos/ecatest.c` shows its use. INT 2Fh with AH = ECh and
AL = the function; AL returns the result.

| AL | | |
| --- | --- | --- |
| 00 | info | AL = FFh, BX = 4345h, ES:DI = state of the line, open and unsent files, numbers |
| 12 | state | is it on the server? |
| 13 | flush | sends it in the background |
| 14 | wait | sends it and waits |
| 15 | empty the cache | CX = pages that had to stay |
| 16 | hang up | BX = 1: also with open files. AL = 0 done, 2 files are open, 3 data would be lost |
| 17 | dial | does not wait |

12 to 14 take a DOS handle of the calling program in BX, or FFFFh for all files. They return
AL = 0 it is on the server's disk, 1 not yet, 2 not yet and there is no line, 3 the server does not take
it (CX = DOS error), 4 no open file on this drive. Flushing makes the changes so far visible to others,
as INT 21h/68h does; with FFFFh also those of other programs. Unlike DOS functions, none of these asks
"Abort, Retry, Fail". Call all but 00 and 12 only when DOS could be called.

If files are open when the line is hung up, the server keeps them for two minutes.

### The cache

`C:\ECNET.CAC` has 1 MB and is made the first time. It keeps 1856 pages of 512 bytes of up to
240 files and directories; what was not used for longest goes first. It outlives
switching the computer off.

- Each time a file or directory is opened the server is asked for its MD5. If that is the
  same, nothing more is transferred; if not, the MD5s of the pages show which ones are still right.
- Without a connection, files and directories in the cache can still be read.
- A file that is changed on the server while it is open here is read past the cache.
- ECNET writes to the sectors of this file directly, without DOS. It therefore has the
  attributes read-only, hidden and system: do not remove them, and do not run a
  program that rearranges the disk, **while ECNET is loaded**. When loading, ECNET checks
  that the sectors are where it expects them, and does without the cache if not.
- The cache must be on a local disk with 512-byte sectors, and works with DOS or DCP up
  to 3.30.

| File | |
| --- | --- |
| `ecnet.c` | command line, loading and unloading; not resident |
| `ecredir.c` | the drive: DOS's network redirector, INT 2Fh AH=11h |
| `ecwrite.c`, `ecfile.h` | open files, sending in the background |
| `eccache.c` | the cache |
| `i_cache.c` | makes or finds the cache file; not resident |
| `ecres.asm` | the INT 2Fh handler, "not ready", the layout in memory |
| `omfinit.py` | puts object files into the part that does not stay resident |
| `ecask.asm` | the ASK by interrupt, ring buffers, frames |
| `eclink.c` | link and requests, runs in the background |
| `ecmodem.c` | dialing and hanging up |
| `ectest.c` | `ECTEST`: test of the line: speed, errors, CPU load |
| `ecdtest.c` | `ECDTEST N: C:\REF`: compares the drive with a copy of the served folder |
| `ecwtest.c` | `ECWTEST N:\W C:\W`: writes, renames, locks... on the drive and on a local one and compares |
| `ectests.h` | what the test programs share |
| `emutest.py` | runs these in the emulated EC 1834, also with a bad or slow line |
| `ecatest.c` | `ECATEST N:\`: the interface for programs; `ECATEST N:\ A` and `B` on two computers |
| `emuwrite.py` | what becomes of files when the power, the line or the server's disk fails, or others change them; `ECATEST` |
| `emucache.py` | looks for wrong data from the cache: files changed meanwhile, power failure |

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
