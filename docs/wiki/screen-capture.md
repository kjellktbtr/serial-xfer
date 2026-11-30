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

## The Windows agent's capture (`WXR2`)

`WINX.EXE` cannot read video memory in protected mode (see the bench page), so
it captures through GDI instead.  Three rules came out of measuring it:

1. **Never ask GDI for a depth the device does not use.**  Forcing 8 bpp with a
   supplied colour table gave the right shapes in nonsense colours (GDI maps
   through its own table, not the one passed in); asking for 16 bpp made
   `GetDIBits` fail outright.
2. **A deep display is quantised, not converted.**  Above 8 bpp the agent
   captures at the device's real depth (24 bpp) and maps each pixel to a 3-3-2
   index against its own 256-entry palette.  Converting to 16 bpp RGB555 instead
   preserved every pixel's noise and the file grew to 2 MB; the quantised index
   makes a flat desktop one repeated byte, so PackBits still wins
   (150,080 raw → 23,395 B, 43.8:1, verified pixel-for-pixel against the QEMU
   screen).
3. **Bands, not frames.**  `GetDIBits` converts `SHOT_BAND_ROWS` scan lines at a
   time into a small static buffer and each band is PackBits-encoded straight to
   the file, so a 900 KB frame never exists in memory.  `biHeight` must still
   describe the whole bitmap or `GetDIBits` fails.

File layout (`SHOT.RLE`, little-endian):

```text
"WXR2"  width(2) height(2) bpp(2) rows(2) raw_bytes(4) ncol(2) pad(2)   = 20 B
ncol*3 bytes of RGB palette   (4 bpp: VGA hardware table, 8 bpp: GDI's,
                               >8 bpp: our 3-3-2 table)
rows blocks of: compressed_len(2) + PackBits data, bottom-up, one block per row
```

`winx_screen.py` decodes all of 4, 8 and 16 bpp and takes the palette from the
file.  `"WXR1"` (the first build: no palette, one luma triple) is still read.

## Gotchas

- The capture is **raw video memory**, so a graphics mode returns pixels, not
  text. Rendering mode 13h is out of scope; `--mode memory --seg A000 --off 0
  --len 64000` gives you the bytes to draw yourself.
- DOSBox's `exec` output goes to a file, so nothing appears on the screen unless
  `exec --echo` is used; a screen capture taken after a plain `exec` shows the
  previous screen.
- Scrolling is real: a `DIR` with more than 25 lines scrolls its first lines away
  before you can capture them.
