---
title: WINX self-replacement — T_REEXEC
type: decision
sources:
  - winx.c
  - host.py
related:
  - "[[winx-two-builds]]"
  - "[[winx-bench]]"
  - "[[winx-trampoline]]"
created: 2026-11-30
updated: 2026-11-30
confidence: high
---

# Handing over to a new build (`T_REEXEC`, 27)

The point: a WINX change should not need a human standing at the machine. The
running EXE cannot be overwritten from outside (Windows has it open), and once
the agent quits nothing restarts it.

```bash
host.py --port /dev/ttyS0 --baud 9600 upload --chunked WINX.EXE   # -> WINX.EXE
# upload the new build under a DIFFERENT name, never over the running file
host.py --port /dev/ttyS0 --baud 9600 upload --chunked new.exe    # -> NEW.EXE
host.py --port /dev/ttyS0 --baud 9600 reexec NEW.EXE
```

The agent `WinExec`s the new file (with its own baud rate as the argument), waits
1.5 s while still servicing the UART, then `PostQuitMessage`s. Exit status 0
means the hand-over was started; the host then waits for the fresh agent.

## Why it works this way (three designs, two rejected by measurement)

**Quit first, let a batch rename and relaunch** — the obvious design. Rejected,
after each theory was tested separately on the WfWg 3.11 bench:

- *"a `WinExec`'d batch does not outlive its parent"* — **false.** A heartbeat
  batch kept appending to `BEAT.LOG` long after `T_QUIT`; 14,394 lines were
  still there when the image was read back. A batch *does* survive.
- *"the batch can relaunch a Win16 app"* — **false, and fatal.** From a DOS box
  inside Windows, neither spelling works:

  | Command | Result |
  |---|---|
  | `WINXTEST.EXE` | `This is a Windows 16-bit executable` — the NE DOS stub; a bare Win16 EXE cannot run under DOS |
  | `WIN WINXTEST.EXE` | `You are already running Enhanced mode Windows.` — `WIN.COM` refuses to start Windows inside Windows |

  So the only thing that can launch a Win16 application is a Windows API, which
  means it has to happen **before** the agent quits — from the agent itself.

Two further bugs were found in the same area, both by reading files back from the
guest disk instead of trusting the console:

- The rename line came out as `WNXNEW.EXE WINX.EXE` — the **`REN` keyword was
  missing**, so nothing was renamed, `WINX.EXE` stayed deleted, and the machine
  was left with no agent at all.
- `SET /A` was used to bound the retry loop. It does not exist in DOS 6.22's
  `COMMAND.COM`.

Neither matters any more (no batch is written), but they are the reason the
current design is API-based: a batch file is a system with no error reporting.

## What it deliberately does NOT do

**It does not rename.** Rotation ("rename the old EXE, rename the new one in")
is impossible here: neither file can be renamed while it is the running image,
and the window between quitting and renaming has nobody to do the rename. So the
old EXE simply stays on disk under its old name, and the new one is what runs.
`WINX.EXE` may therefore be stale while `NEW.EXE` is live -- check the build
stamp in the window title or `host.py info`, not the filename.

**It does not quit if `WinExec` fails.** An agent that quits without a successor
leaves the machine with nobody listening, which needs a human at the keyboard.
It stays up and reports instead.

## Verified

On the QEMU/WfWg 3.11 bench: upload 24,904 B as `WNXNEW.EXE`, `T_REEXEC`, and the
screenshot 8 s later shows a **fresh** window -- `Up 0:00:14`, `Packets in 0` --
i.e. a new instance rather than the old one still answering.

Not yet tried on the Pocket8086. The risk there is `WinExec` itself: of the two
paths that have wedged this agent on real-mode 3.0, one was a `WinExec`'d batch
(see `T_EXEC`), so the first attempt should be made with the machine powered on
and a human nearby.
