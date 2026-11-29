---
title: Resident (TSR) mode — design, experiments and verdict
type: decision
sources:
  - xc_tsr.c
  - xc.c
  - docs/outputs/xc-tsr-2026-11-29.txt
related:
  - "[[xc-agent]]"
  - "[[wire-protocol]]"
created: 2026-11-29
updated: 2026-11-29
confidence: high
---

# Resident (TSR) mode — design, experiments and verdict

**Verdict: NOT SUPPORTED in v1.** The foreground agent (`XC.COM`) is the
supported mode. This page records the design that was implemented, what was
measured, and exactly where it failed, so nobody repeats the dead ends.

## What was designed

The intent was the standard DOS TSR shape:

- the whole tiny-model image stays resident (`INT 21h AH=31h`, i.e.
  `_dos_keep`), keeping PSP + one 64 KB program segment;
- INT 1Ch (BIOS timer tick, 18.2 Hz) and INT 28h (DOS idle) poll the UART and
  handle **one packet per tick**;
- the UART stays **polled** — no IRQ handler — because file I/O inside an ISR
  fights DOS's InDOS critical sections;
- the poll only runs when `0040:0000` (InDOS) and `0040:0019` (critical error)
  are both zero;
- presence/unload is negotiated over multiplex INT 2Fh, id `0x00C7`;
- frames are assembled **incrementally** across ticks (never blocking), and only
  packet types that are one-packet-in/one-packet-out are served resident
  (`VERSION`, `MSG`, `RAW`, `MKDIR`, `DEL`, `RMD`, `REN`). Everything else is
  NAK'd so the host reports "needs the foreground agent" instead of hanging.

The parts that do not depend on the hook all work: `XC /S` (status), `XC /U`
(unload), the multiplex protocol, and the non-blocking frame assembler.
`XC /R` installs the hooks and goes resident; DOS keeps running.

## Where it failed

With `XC /R` loaded and **no host connected and no serial traffic at all**,
DOSBox-X logs millions of `Illegal Unhandled Interrupt Called 6` entries and the
machine is wedged. So the resident copy dies on its own timer tick, not because
of anything the host sends.

Bisection performed (each build tested the same way — boot, `XC /R`, `PAUSE`,
count `Illegal Unhandled` lines in the DOSBox-X log):

| Variant | Result |
|---|---|
| full dispatcher from the tick | crash |
| echo-only reply (no `handle_packet`) | crash |
| no serial traffic at all | crash |

Root cause found in the generated code: Watcom's `_interrupt` prologue for a
tiny-model `.COM` emits

```
mov ax, DGROUP:CONST     ; the linker resolves this fixup to 0
mov ds, ax               ; DS := interrupt vector table
```

i.e. the handler body starts with **DS pointing at the IVT**, and the very first
memory access destroys/reads the wrong thing. Reloading DS from CS at the start
of the body (`push cs / pop ds`) does not help, because the `mov ds,0` is
emitted *before* the body and the return path also depends on the damaged
state. Making the hooks plain far functions (own push/pop + `iretd`) was also
tried; the crash persisted in the same place.

## What it would take

1. Hand-written assembly hooks (a small `.asm` module) with a correct
   DS/ES setup and `iretd`, instead of Watcom's `_interrupt` code generation —
   this is the credible fix, and is a self-contained change.
2. Alternatively: build the C agent in small model as a `.EXE` so `DGROUP` has
   its own segment and the `_interrupt` prologue's fixup is meaningful. That
   costs the `.COM` packaging and needs its own resident-size math.
3. Then re-run the same bisection: no-traffic stability first, then one packet
   per tick, then `XC /U` restoring INT 1Ch/28h/2Fh and the memory block.

## Why the foreground agent is fine

The serial link is a single point-to-point cable, and the host drives the
conversation. In practice "resident" would buy running DOS commands *while* the
link is idle — which `exec` already does from the foreground agent (it runs the
child command and streams its output). The foreground agent therefore covers
the stated use cases (read/write/transfer files, list directories, run commands)
without the re-entrancy risk.

## Consequences

- `docs/improvements.md` carries the outstanding work item.
- `tests/xc_tsr.py` verifies what does work (install/status/unload, frontend
  behaviour) and asserts the documented refusal for the rest; it does not claim
  a working resident data path.
- Host side: `host.py tsr --status` reports the resident copy; `tsr --install`
  explains that `XC /R` must be run at the DOS prompt.
