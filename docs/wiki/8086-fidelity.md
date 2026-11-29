---
title: 8086 fidelity — what the emulator settings actually prove
type: concept
sources: [XCO.COM, Makefile, tests/xc_harness.py, run_dosbox_x.sh]
related: ["[[xc-agent]]", "[[8086-instruction-set]]"]
created: 2026-11-29
updated: 2026-11-29
confidence: high
---

# 8086 fidelity — what the emulator settings prove

## Code generation

`make xc` compiles with Open Watcom `-0` (8086 instructions only). Checking
that is not guesswork:

```bash
wcl ... -fm=xc.map                 # keep the segment map
python3 - <<'EOF'
import re, subprocess
size = int(re.search(r'_TEXT\s+CODE\s+DGROUP\s+0000:0000\s+([0-9a-f]+)',
                     open('xc.map').read()).group(1), 16)
d = open('XC.COM','rb').read()[:size]
dis = subprocess.run(['ndisasm','-b16','-o','0x100','-'], input=d,
                     capture_output=True).stdout.decode()
print([l for l in dis.splitlines()
       if re.search(r'\b(pusha|popa|enter |leave\b)', l)])
EOF
```

Scanning the raw file for `0x60`–`0x6F` is **meaningless** — those bytes appear
inside strings and data. Only disassembling the `_TEXT` range from the map is
evidence; the four "hits" there are string data misread as instructions.

## Emulator settings

- **DOSBox-X** with `cputype=8086_prefetch` refuses to execute 186+ opcodes, so
  a stray `PUSHA`/`ENTER`/`shift-by-imm` faults loudly instead of working by
  accident on a newer CPU. `cycles=max` keeps runs short; it does not model
  4.77 MHz timing.
- **86Box** with an `ibm5155` machine is the timing-accurate option (8088 at
  4.77 MHz), but its serial devices are `none/modem/mouse/stdio/file/pipe` —
  **no TCP** — so the Python harness cannot attach to it directly. Use the
  `stdio` or `pipe` device plus a FIFO bridge, or drive it by hand.
- DOSBox's `pty`, `nullmodem` and `file` serial modes all behave differently with
  binary data; `nullmodem ... transparent:1` is required for a raw byte pipe.

## What is proven, and what is not

Proven: no 186+ instruction executes on the tested paths (DOSBox-X would fault),
and the agent is a flat `.COM` needing nothing but DOS 3.0+.

Not proven: real 4.77 MHz timing and a real 8250 UART. `docs/HARDWARE-8086.md`
lists the on-hardware acceptance test. The safe starting point is 9600 baud.
