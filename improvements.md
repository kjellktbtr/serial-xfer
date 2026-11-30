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

## Idea: let the agent replace itself (WinExec + WM_QUIT)

Today every WINX change costs a human standing at the machine: the running EXE
cannot be overwritten safely, and once it quits nothing restarts it.

Win16 **can** do this. `WinExec` starts a new program, and `PostQuitMessage`
leaves ours cleanly; the catch is ordering, because Windows will not let you
overwrite the EXE that is executing.

Safe sequence, when the host pushes a new build under a temporary name:

1. `PostQuitMessage(0)` and return from `WinMain`, so the EXE on disk is no
   longer in use.           Mechanisms: a small `WINX$$.BAT` written by the agent
   and launched with `WinExec(cmd, SW_HIDE)` **before** quitting, containing
   `:loop` / `DEL WINX.EXE` / `IF EXIST WINX.EXE GOTO loop` / `REN NEW WINX.EXE`
   / `WIN WINX.EXE 9600`.  A batch file survives its parent, which is the whole
   trick, and the retry loop covers the moment between "WinMain returned" and
   "Windows has released the image".
2. Decide who owns the file: the batch does the rename, so the agent only has
   to quit.

- [ ] Not implemented.  It needs the self-update path above plus a way for the
      host to know the agent came back (the agent already sends a lone ACK at
      start-up, so `host.py` can simply wait for one).
- [ ] Careful with `T_EXEC`'s scratch files: WinExec of a batch is the one path
      that has wedged this agent on real-mode 3.0 before.  Test on the bench
      first, then on the Pocket.

## Idea: a RAM trampoline for machine code (512 bytes uploaded and executed)

This is the strongest idea for this project, because it removes the constraint
that caused today's problems: **the polled receive loop**.

The agent currently loses bytes because it can only read the UART when Windows
schedules it.  A small resident block that the host uploads over the wire and
then calls would not have that problem -- it could hold the CPU in a tight
`in`/`out` loop for exactly as long as one frame needs, ACK it, and return.
That is how XC.COM behaves and why it never overruns.

Feasibility, concretely for this machine:

- **Position independence**: not needed if the block is entered with a known
  base. `GlobalAlloc` gives a segment, so segment-relative addressing works:
  `call far ptr buffer:0` and code that uses `cs:`-relative data.  With
  `cpu 8086` there is no `EIP`-relative addressing, so either (a) load DS/ES
  from CS at entry (two instructions, and 8086 has `mov ax, cs`), or (b) keep
  the whole block in one segment and address locals from BP.  (b) is simplest.
- **Size**: 512 bytes is generous for one job. A poll-and-ACK loop for one
  frame is tens of bytes; a PackBits row compressor is a few hundred.
- **Cost**: the block has to be uploaded, so it has to arrive over the very
  link that is unreliable.  It should therefore be sent with `--chunked` (which
  cannot latch a record) and be small -- which argues for *several* small
  primitives rather than one big program.
- **Risk**: this is executing arbitrary bytes on a machine with no memory
  protection and no way to recover without a human. A bad block hangs the
  agent.  It needs a strict convention: one entry point, fixed maximum run
  time, always returns, never touches DOS or GDI.

- [ ] Start with one primitive only: `RX_ONE_FRAME` -- poll the UART for one
      COBS frame, ACK it, return.  If that removes the CRC errors at 9600, the
      idea is proven and the rest (compression, capture assist) follows.
- [ ] Note the 8086 part is not the constraint here; the *scheduling* is.
      A block running inside Windows 3.0 real mode is still pre-empted by
      Windows' own timer, so the tight loop must be short enough to finish
      inside one scheduler slice (~55 ms) -- one frame at 9600 takes 13 ms.

## T_REEXEC and the trampoline: what is still unproven

- [x] Self-replacement (`T_REEXEC`, 27): agent `WinExec`s the new build, waits,
      then quits.  PASS on the WfWg 3.11 bench (fresh window, `Packets in 0`).
- [x] Trampoline (`T_LOAD`/`T_CALL`, 28/29): refuses cleanly (status 2) on
      protected mode instead of faulting, and the agent survives the refusal.
- [ ] **Neither has been tried on the Pocket8086.**  That is the machine both
      were written for.  `WinExec` is the specific risk: one of the two paths
      that have wedged this agent on real-mode 3.0 was a `WinExec`'d batch.
      Do the first `T_REEXEC` with the machine powered on and a human nearby.
- [ ] The trampoline has never actually run.  `rxone.asm` (59 B) is the first
      experiment and the idea stands or falls on it: if a tight poll loop does
      not read a frame the polling path loses, drop the feature rather than
      extend it.
- [ ] `T_CALL` has no watchdog — it cannot have one on an 8086 — so a bad block
      costs a power cycle.  Only ship blocks that are bounded.
- [ ] `T_REEXEC` leaves the old EXE on disk under its old name, so `WINX.EXE`
      can be stale while `NEW.EXE` is live.  A rotation scheme would need a
      rename between "quit" and "start", which nothing can do.  The build stamp
      in the window title / `host.py info` is the truth.
- [ ] `reexec` waits 1.5 s for the new task to reach `port_open` before quitting.
      That was chosen, not measured — two agents polling one UART steal each
      other's bytes, so it is worth finding the real margin.

## The receive path is not re-entrant (and must not be made so by accident)

`pk` is one buffer: the decoded packet under handling, and the target of every
`cobs_decode()` in `dispatch_frame()`.  Anything that pumps the UART from inside
a handler corrupts the packet that handler is reading — measured as an upload
that never acknowledged while `host.py` retried `T_OPEN` until it timed out.

- [ ] If reading between frames ever matters again, add a small packet QUEUE
      (one slot to receive into, one for the handler), not a re-entrant poll.
