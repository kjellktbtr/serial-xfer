# Running XC.COM on a real 8086 with a serial port

Everything here was exercised in an emulator that emulates an 8088/8086; the
parts marked **(verify on hardware)** are the ones only a real machine can
confirm. See also `README.md` for the host commands.

## 1. What you need

- An 8088/8086-class PC with a serial port (the IBM Asynchronous Communications
  Adapter or a compatible 8250/16550 card) and DOS 3.x or later.
  `XC.COM` is compiled with Open Watcom `-0` (8086 instructions only) and the
  DOS library, so it needs DOS 3.0+ (`XFER.COM` still works on DOS 2.x).
- A **null-modem** cable. Three wires are enough — the agent never waits on
  CTS/DSR, it paces the link with software ACKs:

  ```
     DB-9 (modern)              DB-25 (IBM PC)
     2  RxD  <───────────────  2  TxD
     3  TxD  ───────────────>  3  RxD
     5  GND  <──────────────>  7  GND
  ```

- On the modern side: a USB-serial adapter (or a built-in port).

## 2. Get `XC.COM` onto the machine

Three ways, in order of convenience:

1. **Toolkit floppy** (recommended): build one and write it with your usual
   floppy tool:

   ```
   python3 tools/make_toolkit_disk.py -o toolkit.img
   ```

   The image is a copy of a bootable MS-DOS 6.22 floppy with `XC.COM`,
   `XFER.COM`, `README.TXT` and a plain `AUTOEXEC.BAT` added. Boot it (or just
   `DIR A:`) and copy the agent to where you want it.

2. **From an existing DOS machine** with a floppy or network: just copy it.

3. **Raw serial bootstrap** (no floppy, no other machine): the `COPY COM1:`
   procedure documented in `README.md`. Check `XC.COM` for the `0x1A` byte
   first — DOS's `COPY` stops at it:

   ```
   python3 -c "d=open('XC.COM','rb').read(); print([i for i,b in enumerate(d) if b==0x1a])"
   ```

   If the list is not empty, patch those bytes to `0xFE` on the host, transfer,
   then restore them with `DEBUG` (offsets + 0x100 for a `.COM`), exactly as the
   README describes for `XFER.COM`. `XC.COM` is ~18 KB, so at 9600 baud the raw
   transfer alone takes ~25 seconds; expect to retry on a noisy line.

## 3. Set up the port

```
C:\> MODE COM1:9600,N,8,1
```

`XC.COM` reprograms the UART itself (divisor, 8N1, FIFOs on, DTR/RTS), so the
`MODE` line is mostly for DOS's own idea of COM1. Baud rate and port are
arguments — no recompiling:

```
C:\> XC                 COM1, 9600 baud (defaults)
C:\> XC 38400           COM1, 38400 baud
C:\> XC 19200 2         COM2, 19200 baud
```

The banner echoes what it is using:

```
XC ready on COM1 at 9600 baud - press Q to quit
```

**Speed budget.** 9600 8N1 is ~960 B/s raw and ~800–900 B/s effective with the
ACK pacing — measured in DOSBox-X at `cputype=8086_prefetch`. On a real 4.77 MHz
8088 the safe choices are 9600 (always) and 19200/38400 (usually); 57600 was
already marginal on an IBM 5155 with `XFER.COM`, and `XC.COM` has more CPU work
per packet (a C dispatcher), so try 9600 first and work upwards. **(verify on
hardware)**

## 4. Drive it from the modern machine

```
python3 host.py --port /dev/ttyUSB0 info
python3 host.py --port /dev/ttyUSB0 dir C:\
python3 host.py --port /dev/ttyUSB0 upload ~/src/mydir
python3 host.py --port /dev/ttyUSB0 download C:\AUTOEXEC.BAT ./autoexec.bat
python3 host.py --port /dev/ttyUSB0 exec "DIR"
python3 host.py --port /dev/ttyUSB0 screen screen.png
python3 host.py --port /dev/ttyUSB0 image A: floppy.img --sectors 2880
python3 host.py --port /dev/ttyUSB0 quit
```

Press **Q** on the DOS keyboard to stop the agent at any time, even mid-transfer.

## 5. Acceptance test on the real machine

Run these in order and note the result for each; they are the same checks the
emulator suite makes (`tests/xc_e2e.py`):

1. `info` → banner with the right COM port, baud, `proto 2` and DOS version.
2. `dir C:\` → the same names and sizes as `DIR` on the DOS screen.
3. Upload a binary file (with `0x00` and `0x1A` bytes), download it back, and
   compare the hashes — this proves the framing and the whole-file CRC-32.
4. Upload a directory tree with a subdirectory.
5. `exec "VER"`, `exec "MEM"`, `exec "DIR"`, then `dir` → no `XC$$.TMP` left.
6. `screen --mode text` → the text you see on the DOS screen.
7. `screen --mode memory --seg 40 --off 0 --len 16` → `f8 03 f8 02 …` (the COM1
   base address in the BIOS data area). If this reads differently, the capture
   path is wrong, not the link.
8. `image A: test.img --sectors 2880` on a floppy you can also read on the host,
   then compare the images (`cmp`); docs/wiki/disk-imaging.md explains why the
   FAT-update protection bit may need the documented fallback.
9. `XC /S` at the prompt → `resident=0`; `XC /R` → refuses with a pointer to
   `docs/wiki/xc-tsr.md` (residency is not supported in v1).

## 6. Known limits on old hardware

- `exec` buffers the child's output through a scratch file, so it is not
  interactive; run TUI programs from the DOS keyboard, not over the link.
- 8.3 upper-case names only; the host mangles longer names.
- The agent holds one 64 KB segment (tiny model). On a machine with very little
  free conventional memory, `XFER.COM` (2.6 KB) is the better choice.
- No CRC-protected BIOS bootstrap: getting the first copy of `XC.COM` onto the
  machine is the only manual step (section 2).
