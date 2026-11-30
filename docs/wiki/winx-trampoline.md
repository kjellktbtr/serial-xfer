---
title: WINX trampoline — hosting uploaded machine code
type: decision
sources:
  - winx.c
  - host.py
  - tools/tramp/rxone.asm
  - tools/tramp/ret42.asm
related:
  - "[[winx-two-builds]]"
  - "[[winx-bench]]"
  - "[[winx-file-api]]"
created: 2026-11-30
updated: 2026-11-30
confidence: high
---

# The trampoline: running machine code the host uploads

`T_LOAD` (28) uploads up to 512 bytes of machine code into a heap block;
`T_CALL` (29) far-calls offset 0 of it. The block returns a count in `AX`.

It exists to attack the one thing this agent does badly: **reading the UART**.
A Win16 program only gets the CPU when Windows schedules it, and on an 8086 one
GDI repaint or disk write is longer than the 16550's FIFO at any useful speed.
Code running from the block can hold the CPU in a tight `in`/`out` loop for as
long as one frame needs -- which is what `XC.COM` does and why it never overruns.

## Status: works on real mode only, refused on protected mode

| Windows | `T_LOAD` | Why |
|---|---|---|
| 3.0 real mode (Pocket8086, 8086) | status 0 | segments carry no protection; every selector is the same flat 1 MB |
| 3.1x protected mode (WfWg 3.11) | **status 2** | no supported way to execute an allocated block |
| Win32 / Wine | **status 2** (`#ifdef WINX_WIN32`) | no selectors, and the port is a `CreateFile` handle |

The refusal is deliberate: on protected mode the call *faults*, and the fault
kills the agent and needs a human at the machine. `T_INFO`'s caps line says
`,28-29` when the feature is usable, so a host can tell without probing.

## The two faults, measured

Both were reproduced on the WfWg 3.11 bench with `tools/tramp/ret42.asm` — four
bytes, `mov ax,42` / `retf`. Nothing else was involved.

**1. Executing a data selector is a #GP.**
`GlobalLock()` returns a read/write **data** selector. Since the 80286 that is
not executable, so `call far` into it faults:

```
WINX caused a General Protection Fault in module WINX.EXE at 0001:15B3
```

Disassembling the NE at that offset shows the fault on `mov es,si` — loading the
data selector into a segment register to make the call through it.

**2. `AllocDStoCSAlias()` does not rescue it.**
That is the documented Win16 way to get a code selector over a heap block, and
with it the fault simply moved one instruction:

```
WINX caused a General Protection Fault in module WINX.EXE at 0001:15B7
```

which is the far `call word far [es:si]` itself. Windows will not transfer
control into memory it did not load as an executable segment, and Win16 has no
API that changes that. (`AllocSelector`/`SetSelectorBase`/`PrestoChangoSelector`
exist but cannot grant execute to a data page under Windows 3.1's memory model.)

## Calling convention

```
entry:  far call to block:0000; `retf` returns
        CX = max frames to handle (0 = as many as it can)
        DX = UART base (0x3F8), so the block need not hard-code it
        AX = frames handled  (return value)
        ES, SI, DI, BX may be clobbered; DS, SS, BP, SP must be preserved
```

Notes that cost a run each:

- **No scratch word.** An earlier version passed `ES:BX = agent DGROUP:counter`
  for the block to write its result into. That silently assumed ES was the
  agent's data selector, which stopped being true the moment the entry selector
  became a code alias. `AX` is enough.
- **Argument order is the entry offset.** The first version passed
  `max_frames` first, so it landed in `AX` -- the *offset* -- and the block was
  entered at offset 1, past its `push bp`. The stray `retf` hung the agent.
  Watcom's `parm [si] [ax] [cx] [dx]` maps parameters to registers in order;
  `0` must be second.
- **`call far ptr [es:si]`, not `es:[si]`.** Writing the selector before the
  brackets builds a different memory operand. `call far es:si` is rejected
  outright ("Missing 'PTR' operator").

The block runs with the CPU to itself and there is no watchdog on an 8086, so
every shipped block is written to be **bounded**: it gives up rather than
spinning. A block that never returns needs a power cycle.

## Shipped blocks

| File | Bytes | What |
|---|---|---|
| `tools/tramp/ret42.asm` | 4 | `mov ax,42` / `retf`. The diagnostic: proves the call/return machinery. |
| `tools/tramp/rxone.asm` | 59 | Polls the UART for one COBS frame and returns the count. |

```bash
nasm -f bin tools/tramp/rxone.asm -o /tmp/RXONE.BIN
host.py --port /dev/ttyS0 --baud 9600 tramp load /tmp/RXONE.BIN
host.py --port /dev/ttyS0 --baud 9600 tramp call --frames 1
```

## Not yet measured on real hardware

`rxone.asm` has only been exercised as far as "the call is refused on the
bench" -- the Pocket8086 run is the one that matters, and it has not happened
yet. What it has to show is that the block reads a frame the polling path
loses; if it does not, the whole idea is unproven and should be dropped rather
than extended.
