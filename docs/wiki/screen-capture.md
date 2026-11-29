---
title: Screen capture and memory dumps ("text screenshot")
type: concept
sources: [xc_video.c, screen.py, host.py]
related: ["[[xc-agent]]", "[[xc-tsr]]"]
created: 2026-11-29
updated: 2026-11-29
confidence: high
---

# Screen capture and memory dumps

`T_SCREEN` (21) has three modes:

| mode | args | payload |
|---|---|---|
| 0 | — | the active text page, `rows*cols*2` raw bytes (char, attr) |
| 1 | seg, offset, len | raw memory from `seg:offset` |
| 2 | — | a text report, e.g. `m03 80x25` |

The bytes are the real screen, so the host decides how to show them:
`screen.py` renders a plain-text dump, an ANSI frame, or a PNG with a monospace
TTF (Pillow; CP437 table included, 16-colour DOS palette honoured).

## Where the page lives

- mode/columns/page offset from the BIOS data area: `0040:0049` (mode),
  `0040:004A` (columns), `0040:004E` (page offset), `0040:0084` (rows−1);
- monochrome text (mode 07) → `B000:0000`, everything else → `B800:0000`;
- default 80×25 when the BIOS does not report geometry.

## Verifying it reads real memory

`screen --mode memory --seg 40 --off 0 --len 16` returns the BIOS data area; the
first four bytes are the COM1 base address (`F8 03`) and COM2 (`F8 02`). If that
does not match the machine, the capture path is at fault, not the link. This is
the cheap sanity check used in `tests/xc_e2e.py`.

## Gotchas

- The capture is **raw video memory**, so a graphics mode returns pixels, not
  text. Rendering mode 13h is out of scope; `--mode memory --seg A000 --off 0
  --len 64000` gives you the bytes to draw yourself.
- DOSBox's `exec` output goes to a file, so nothing appears on the screen unless
  `exec --echo` is used; a screen capture taken after a plain `exec` shows the
  previous screen.
- Scrolling is real: a `DIR` with more than 25 lines scrolls its first lines away
  before you can capture them.
