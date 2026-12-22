# nclink

Serve a folder of your computer to **Norton Commander 4 "Commander Link"**
over a serial line. NC — on a real DOS machine or in an emulator such as
[86Box](https://86box.net) — connects as the master and sees the folder as
drive C: of the "other computer". Copying files both ways, copying whole
directory trees, making, renaming and deleting directories and deleting
files all work from NC's panels.

No second DOS machine and no NC on the host are needed: `nclink.py` speaks
the slave side of the Link protocol itself. It is a single Python 3 file
without dependencies (Linux and other Unix-like systems).

## Use

```
python3 nclink.py [-v] (--pipe PATH | --tty DEVICE | --automation SOCKET) FOLDER
```

| Option | Meaning |
| --- | --- |
| `--pipe PATH` | client of 86Box's *Named Pipe (COM)* device (FIFOs `PATH.in`, `PATH.out`) |
| `--tty DEVICE` | a terminal device: the pty 86Box passes in `$PTY`, or a real serial port |
| `--automation SOCKET` | an 86Box automation socket whose COM port device is *automation* (`--port N`, default 1) |
| `--baud N` | set the speed of a real serial port (`--tty`) |
| `--rate N` | send at most N bytes per second |
| `-v` | log every request |
| `--trace FILE` | log every byte |

Then in NC: **F9 → Left** (or Right) **→ Link**, choose the COM port and
**Master**, and press **[ Link ]**. In that dialog Enter moves on to the next
field, so press it until the **[ Link ]** button is reached.

### 86Box

Pick one of two ways to connect the guest's COM port:

* **86Box starts nclink with the machine.** Settings → Ports → COM1
  device *Virtual Console*, configure: mode *Run custom command*, command

  ```
  python3 /path/to/nclink.py --tty "$PTY" /path/to/folder
  ```

  nclink ends when the machine is closed.

* **nclink runs in a terminal of its own** (shows its log). COM1 device
  *Named Pipe*, configure: mode *Server*, path e.g. `/home/me/86box/nclink`, then

  ```
  python3 nclink.py -v --pipe /home/me/86box/nclink /path/to/folder
  ```

  It does not matter which one is started first, and nclink can be
  restarted while NC stays linked.

### A real machine

Connect the host's serial port with a null-modem cable (three wires are
enough) and give the speed NC's port actually runs at:

```
python3 nclink.py -v --tty /dev/ttyUSB0 --baud 19200 /path/to/folder
```

NC 4 has no speed setting for Link: it always programs the port for 115200
baud. A PC's 8250/16550 can do that (`--baud 115200`); slower serial
hardware may not.

#### Robotron EC 1834

The EC 1834's serial adapter (ASK, a Z80 SIO clocked by an 8253) works from
50 to 19200 baud, and programs that expect a PC's 8250 reach it through
DCP's `ASKORG`. ASKORG passes NC's 115200-baud divisor straight to the
adapter, which then does not send at all. `askorg/ASKORG19.COM` is ASKORG
with the speed limited to 19200 baud: load it instead of ASKORG
(`askorg19 com1:p com2:p` in AUTOEXEC.BAT) and run nclink with
`--baud 19200`. `askorg/patch_askorg.py` makes the same file from an
original ASKORG.COM and describes the 17 changed bytes. Tested on a real
EC 1834: 30 KB take about 25 s each way.

## Files and names

* Host files appear under their DOS name when they have one; longer names get
  an alias such as `ALONGP~1.PY`. Hidden files (dot files) are not shown.
* New files and directories are created under the name NC sends (NC uses
  lower case for files).
* Everything stays inside the served folder.
* NC's **F3/F4** (view, edit) do not work on a link panel; NC itself does not
  offer them there.

## The protocol

NC's Link protocol is not documented. It was worked out from recordings of
two NC 4.0 instances linked through emulated serial ports; the notes at the
end of `nclink.py` describe it. In short: every frame is announced with
`A5`, accepted with `F0`, sent with an 8-bit sum and acknowledged with
`10`; data blocks go in frames of at most 256 bytes. Over that, the master
sends commands that stand for DOS calls (find first/next, open, read,
write, close, mkdir, rename, …) and the slave answers with the DOS error
code and the result.

Only NC 4.0 was tested. A few commands are only partly understood (see
`CMDS` in the source); the script answers them as NC's own slave does.

## License

`nclink.py`, `patch_askorg.py` and this README are under the MIT license,
see [LICENSE](LICENSE).

`askorg/ASKORG19.COM` is a modified copy of `ASKORG.COM` from the DCP
operating system (VEB Robotron) and is **not** covered by that license; it is
included for owners of EC 1834 machines. Norton Commander is a product of
Symantec/Peter Norton Computing and is not part of this project.
