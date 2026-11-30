# Improvements

## WINX under Wine: done, with a second executable

Wine traps privileged `in`/`out` (so the agent does not fault) but the emulated
16550 is not connected to whatever `HKLM\Software\Wine\Ports` says.  Every
register read returns `0xFF`, `DR` is permanently set, and the agent consumed
~31 000 bytes/s of garbage on an idle line — so the raw-UART agent cannot speak
the protocol under Wine.

Resolved by building the agent **twice from one source**, differing only in the
serial seam (`xcserial.h`):

| Build | Port | Target |
|---|---|---|
| `WINX.EXE` | `in`/`out` on the 16550 | Windows 3.x on real hardware |
| `WINX32.EXE` | `CreateFile("COM1")` + `COMMTIMEOUTS` | Wine, Win32s, NT, 9x |

`xcserial_win32.c` presents the same `inport()`/`outport()` calls and a
16550-shaped register view over the handle, so `winx.c` has no `#ifdef` around
its UART code.  Verified: `tools/winx32_wine.py check` — all 11 checks pass
under Wine 11.22, including the v3 handshake, T_INFO, a 27 KB screen capture
decoded to PNG, and a NAK for an unsupported type.

- [x] Add the Win32/Wine build that reaches COM1 through `CreateFile`.
- [x] Run `host.py` against it under Wine and compare with the QEMU bench
      (`tools/winx32_wine.py check` vs `tools/winx_bench.py check`).
- [x] Teach WINX a file API so it can download `SHOT.RLE` itself, instead of
      writing it in the guest directory and leaving the fetch to the filesystem
      (XC.COM has one; the Win16 agent has only `_lcreat`/`_lwrite`).
      Done: `xcfiles.h` seam + `T_LIST`/`T_GET`/`T_PREAD`/`T_PWRITE`, so
      `host.py download SHOT.RLE` now fetches a capture with no filesystem
      access at all, and `tools/winx_mount.py` mounts the machine.
- [ ] Exercise the 4 bpp palettised capture branch: both benches are 24/32 bpp,
      so the path the Pocket8086's VGA takes is still untested.

### Measured: the Win16 serial APIs do not reach a COM port

Before planning the `winapi` switch as anything more than a Wine-only build, a
Win16 program was run under WfWg 3.11 (QEMU) asking the two APIs Windows 3.x
actually offers — there is no `CreateFile` and no `WRITE_PORT_UCHAR` in Win16,
both are Win32:

```text
OpenFile COM1 -> -1        (HFILE_ERROR)
HFILE_ERROR   -> -1
OpenComm COM1 -> -4        (negative: IE_OPEN / device not present)
done
```

So neither `OpenFile("COM1")` nor `OpenComm("COM1")` opens the port on this
system, which is exactly why `winx.c` uses raw `in`/`out` in the first place.
A `winapi` build would therefore be a *Wine-only* convenience, not a portable
improvement, and `WINX.EXE` for the 8086 must keep the raw path regardless.
Not worth doing unless Wine is wanted as a protocol bench for its own sake.

## WINX: what is still missing after the file API

The agent now answers every frozen-protocol type except `T_TSR` (23),
`T_SECTOR` (24) and `T_REBOOT` (25), which are deliberately absent: a resident
mode and "reset this machine" make no sense for a Windows application, and raw
sector imaging is `XC.COM`'s job.

- [ ] `T_EXEC` blocks the message loop for the command's run time.  It has to:
      Win16 has no non-blocking spawn-with-stdout, and `WinExec` cannot wait.
      A long command therefore makes the agent look dead to the host until it
      finishes (60 s hard cap).  A future version could spawn the batch, return
      immediately and stream the capture on the *next* request, but then the
      exit code arrives out of band and `host.py exec` would need a second
      round trip.  Not worth it until someone actually runs long commands.
- [ ] `T_EXEC`'s captured output is capped at 8 KB (`EXEC_MAX`), versus XC.COM's
      256 KB.  A Win16 small-model build has to keep it in one static buffer
      (the stream needs the bytes valid until the host ACKs the `T_EOF`), and
      1 MB of RAM is the real limit.  8 KB is a directory listing and change;
      `TYPE BIG.TXT` truncates, and says so via `T_EOF` status bit 15.
- [ ] The listing cursor is a single static in each backend (`fx_dir_open`), so
      a second `T_LIST` while one is running is NAKed rather than interleaved.
      `host.py` never does that, but a future concurrent host should not assume
      it can.
- [ ] `fx_rename` is `rename()` on Win16 and `MoveFileA` on Win32, so it will
      refuse a cross-directory move that the other allows (DOS `INT 21h AH=56h`
      is same-directory only).  Both fail the same way for the caller, which is
      what matters, but the asymmetry is worth knowing.
- [ ] The 4 bpp palettised capture branch is still untested in the sense that
      matters: it has never produced a *decoded* image on the Pocket8086, only
      the report that a file was written.  Uploading the new WINX.EXE and
      running `host.py screen` + `download SHOT.RLE` there will settle it.
- [ ] `mountfs.py`'s crawler is depth-first through a queue with one round trip
      per directory; at 2.5 KB/s a deep `WINDOWS` tree is minutes.  A bulk
      "list N directories per request" packet would help, but it is a protocol
      change and the frozen types are full.

## WINX.EXE must fit in one DGROUP segment (the "Insufficient memory" dialog)

A Win16 application's near data is a single segment that Windows must allocate
*whole*, plus the stack, or the application is refused before it runs — the
dialog is "Insufficient memory to run this application", which looks like the
machine is out of RAM but is really "this EXE wants more contiguous near data
than is free".  The Pocket8086 build (a7dc395) needed 69,707 bytes and would not
start; 50f66e4 needed 50,021 and did.

`wlink -fm=<map>` prints it as **`Memory size:`**.  Check it after any change
that adds a static array:

```
wcl ... -fm=winx.map ... && grep "Memory size" winx.map
```

- [x] Move the two large statics out of DGROUP: the capture band buffer
      (17,428 B) and `execbuf` (8 KB) now come from the global heap, and the
      band buffer only exists while a capture runs.  69,707 → 44,427 B.
- [ ] Keep `rowbuf`/`pbbuf`/`palbuf` near: `pb_pack()` takes near pointers, and
      a far pointer passed into a near parameter compiles **without a warning**
      in Watcom and then reads the wrong segment at run time.  Any further
      moving of buffers must change the signature, not just the declaration.
- [ ] Add a `Memory size` ceiling to the build so this cannot regress silently.
      Nothing in the build notices today; the first symptom is an operator
      looking at a dialog on a machine with no monitor.
- [ ] `execbuf` is 8 KB of far memory held for the life of the process.  It
      could be freed at the end of the T_EOF ACK, which needs the stream state
      to know *which* buffer ended.

## T_EXEC is unreliable on Windows 3.00 real mode

Measured on the Pocket8086: `exec SETCLK ...` left the agent latched emitting
one empty DATA keepalive per second forever, and it never answered again.  The
same command works on the WfWg 3.11 bench in 1.2 s.  `WinExec` + a batch file +
polling for a result file is a pile of assumptions that a real-mode 3.0 kernel
does not honour the same way.

- [ ] Find out *where* it wedges: does `WinExec` return, does the child run, is
      it the `fx_open_read(exec_rc)` poll, or the `PeekMessage` pump inside it?
      A version of the handler that writes a progress letter to `WINX.DAT`
      around each step would answer it — the window is the only console there.
- [ ] Consider not implementing `T_EXEC` at all on Win16 and NAKing it, so a
      host gets a clear "unsupported" instead of a wedged agent.  A dedicated
      command packet (like `T_SETTIME`) is reliable where `T_EXEC` is not.
- [ ] The keepalive storm is a symptom worth guarding: an exec that hangs still
      pings once a second, which looks like a *live* agent to any watchdog.  A
      bounded ping count for one operation would make a wedge visible.
- [ ] An interrupted upload truncates the target file, because `T_OPEN`
      creates/truncates before the first byte arrives (this left `WINX.EXE` as
      a 512-byte stub on the Pocket).  A host-side guard — upload to a temp
      name and rename on success — would make `host.py upload` safe to
      interrupt.  The agent cannot do it alone: it does not know a rename is
      coming.
- [ ] `T_SETTIME` returns one aggregate status; the Win32 backend can only say
      "both refused" because `SetLocalTime` takes a single SYSTEMTIME.  Fine for
      a clock, but the asymmetry is worth knowing.

## SETCLK.COM covers what T_EXEC cannot

347 bytes, `INT 21h` AH=2Bh/2Dh, one argument, real exit code.  On the Pocket it
is the only way to set the clock.

- [x] Write it and verify it on the bench (sets, and refuses an impossible date).
- [ ] Not yet proven on the Pocket8086 — the agent wedged before it could run.
      It is on the machine as `C:\SETCLK.COM`, byte-identical to the built one.

## The positional upload path is still not reliable on an 8086

Pacing at 20 ms and a resumable `--chunked` upload both work, but plain
`upload` (T_OPEN/T_DATA) still loses frames on the Pocket8086 at 9600 and then
restarts forever.  Measured: one frame in eleven corrupt even paced.

- [ ] Find the real floor: try 30/50/100 ms pacing and see where `bad CRC`
      reaches 0.  The current 20 ms was picked from arithmetic, not measured.
- [ ] `T_OPEN` is the slow step (it truncates an existing file through
      `fx_open_write`), and it sits in the window where the host is already
      sending.  A host side that waits proportionally longer after T_OPEN would
      be a cheap fix.
- [ ] Consider making `--chunked` the default for a real port.  It is slower on a
      clean link but it is the only path that has ever completed a 23 KB upload
      to this machine.
- [ ] The agent could raise its own receiving tolerance: `MAX_REC` is 4 and a
      slot is held by one file, but the deeper issue is that a busy 8086 drops
      bytes.  A larger UART-FIFO trigger level (14 instead of 1) would let it
      batch reads instead of polling per byte — untested, but it is what the
      16550 FIFO is for.
- [ ] `host.py upload` writes to the final name, so an interrupted upload
      truncates the target (this left `WINX.EXE` as a 512-byte stub).  Upload to
      a temp name and rename on success.

## T_EXEC on Windows 3.00 real mode

Already listed above; the Pocket8086 wedged inside `T_EXEC` once and had to be
restarted by hand.  Until that is understood, treat `T_EXEC` as unsafe there and
use dedicated packets (`T_SETTIME`) or `SETCLK.COM` instead.
