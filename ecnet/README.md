# ECNET

A network drive for DOS over a serial line and a modem that dials IP addresses
([Zimodem](https://github.com/bozimmerman/Zimodem), or the modem of
[86Box](https://86box.net)), made for the Robotron EC 1834 at 19200 baud.

So far: the server and a test client. The DOS driver does not exist yet.

| File | |
| --- | --- |
| `ecnetd.py` | the server: serves a folder |
| `ecnet_client.py` | test client: `dir`, `get`, `put`, `del`, `md`, `rd`, `ren`, `df` |
| `ecnet_link.py`, `ecnet_proto.py` | frames and link, message numbers |
| `PROTOCOL.md` | the protocol |
| `test_ecnet.py` | tests, on a simulated 19200-baud line with errors |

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
