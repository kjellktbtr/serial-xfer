---
title: XC.COM under Windows 3.0/3.1 — what works and what does not
type: concept
sources: [xc.c, xc_uart.c, xc_proto.c, docs/wiki/xc-tsr.md]
related:
  - "[[xc-agent]]"
  - "[[xc-tsr]]"
  - "[[wire-protocol]]"
created: 2026-11-29
updated: 2026-11-29
confidence: medium
---

# XC.COM under Windows 3.0 / 3.1

Short answer: **launch it from an MS-DOS prompt, not from Program Manager, and you
get one blocking transfer.** Everything interactive — exec, screen capture, sector
imaging, a second command in the same session — needs the agent to return to its
read loop between packets, and while a DOS box holds the machine the agent cannot.

This page separates what is *known from how DOS works* from what was actually
measured, because the measured part was done under MS-DOS 6.22 and not under
Windows.

## Why a Windows DOS box is different from plain DOS

On plain DOS the agent sits in `read_frame()`, polling the UART. DOS is idle while
it does that, so the agent owns the machine and every packet is answered
immediately.

Under Windows 3.x a DOS program is a **virtual machine** that gets the CPU
pre-emptively and only while it is the active VM. While the DOS box is in the
background (or while Windows' own code runs), the DOS virtual machine is frozen:

- the agent is not executing, so it cannot poll the UART — bytes sit in the
  16550 FIFO (16 bytes) and then get dropped;
- when the VM resumes, the agent sees a partial or stale frame and the host has
  long since timed out and retransmitted.

The stop-and-wait protocol is unusually tolerant of this (one packet in flight,
NAKs and retransmission), which is why a **single blocking transfer usually
completes**: for the duration of `host.py upload`/`download` the DOS box is doing
nothing but the transfer, so it stays the active VM and the agent keeps up.

## What that means in practice

| Operation | Under Windows 3.0/3.1 Standard or 386 Enhanced | Why |
|---|---|---|
| `host.py upload` / `download` (one stream) | works while the DOS box is not switched away from | the agent stays in its receive loop |
| `exec` (run a command, capture output) | generally does not | the child owns the machine; the agent is not listening, and the output stream arrives while the child runs |
| `screen`, `image`, `info`, a second command | unreliable | needs the agent back in `read_frame` between streams |
| `dir` (T_LIST, many ENTRY packets) | marginal | many packet round trips, each needing the agent scheduled promptly |

## The three possible fixes, and their state

1. **INT 28h pumping inside the DOS box.** INT 28h is DOS's idle interrupt. A small
   resident helper that polls the UART from INT 28h while a DOS program sits at its
   keyboard prompt would let the agent answer between packets — this is the same
   mechanism described in [[xc-tsr]], and it inherits the same blocker: Watcom's
   tiny-model `_interrupt` prologue loads DS with segment 0 for a `.COM`.
2. **VxD / Windows-side driver.** Cleanest for 386 Enhanced mode, but way out of
   scope for a 2.6–18 KB DOS agent and unavailable in Standard mode.
3. **Do not use Windows as the host.** Boot to DOS, run the agent, do the transfer.
   This is what the acceptance test in `docs/HARDWARE-8086.md` assumes.

## What was measured, and what was not

- Measured (MS-DOS 6.22, Pocket8086): 2.6–2.8 KB/s at 57600, ~2 s recovery from an
  abandoned stream after the v3 receive timeout.
- **Not measured:** anything under Windows 3.0/3.1. Windows 3.0 is installed as
  `C:\\WIN300` and a later install as `C:\\WINDOWS`, but `WIN.COM` was not started
  over the link — the agent cannot drive an interactive Windows session, and
  starting it would leave the machine needing a human at the keyboard.

So: the table above is a reasoned prediction from how Windows 3.x schedules DOS
virtual machines, not a measurement. Treat the "generally does not" cells as the
thing to test first if this matters.
