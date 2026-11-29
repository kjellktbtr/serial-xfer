---
title: exec — running commands on the target
type: concept
sources: [xc_exec.c, host.py]
related: ["[[xc-agent]]", "[[wire-protocol]]"]
created: 2026-11-29
updated: 2026-11-29
confidence: high
---

# exec — running commands on the target

`T_EXEC` (20) runs `<cmdline>` through `COMSPEC /C` and streams the captured
stdout back as `DATA` packets terminated by `T_EOF(total, exit_code)`.

## Why a scratch file

DOS has no pipes. The child's stdout is redirected onto `XC$$.TMP` in the
current directory:

- `open("XC$$.TMP", O_RDWR|O_CREAT|O_TRUNC|O_BINARY)` gets a handle;
- it must be **`dup2`'d onto DOS handle 1**, because the child only inherits
  handles 0–4 — a higher handle number is invisible to it;
- the previous stdout is saved with `dup(1)` and restored afterwards;
- the file is streamed back in 128-byte `DATA` packets and then deleted, on
  every path including an aborted stream.

## Consequences worth knowing

- **Not interactive.** The command runs to completion before any byte reaches
  the host, so full-screen or prompt-driven DOS programs cannot be driven this
  way. Use the DOS keyboard for those.
- **Exit codes.** `system()` returns the child's exit code (ERRORLEVEL), which
  the agent passes in `T_EOF`. DOS's own shell returns **0** for an unknown
  command — the failure shows up as text ("Bad command or filename"), not as a
  non-zero code.
- **Truncation.** Captured output is capped at 256 KB; `T_EOF.status` bit 15 is
  set when the cap was hit.
- **Screen mirroring.** `host.py exec --echo` sets the flag byte's bit 0 and the
  agent prints the bytes on the DOS screen as it streams them. That is the only
  way to get the output onto the screen, because `exec` has stdout redirected.
  Note that console output uses **INT 29h** (`con_putc`) rather than DOS handle
  1, precisely so it is not swallowed by the redirect.
- **`XC$$.TMP` in the current directory.** The current directory must be
  writable (a write-protected floppy makes `exec` fail). The host's
  `exec` output therefore always ends up in a file, never in `/dev/null` on the
  DOS side.
