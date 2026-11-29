---
title: Sector imaging over the serial link
type: concept
sources: [xc_sector.c, host.py, PROTOCOL.md]
related: ["[[xc-agent]]", "[[wire-protocol]]"]
created: 2026-11-29
updated: 2026-11-29
confidence: high
---

# Sector imaging over the serial link

`T_SECTOR` (24) reads absolute sectors with DOS **INT 25h**, so a machine with
no other link can hand over a complete disk image (`host.py image A: out.img
--sectors 2880`).

## The INT 25h contract

- `AL` = drive (`0` = A:, `0x80` bit = "do not update the FAT"),
  `CX` = sector count, `DX` = first logical sector, `DS:BX` = buffer.
- It **returns with the caller's flags still on the stack** and interrupts
  disabled — a normal C library call leaves SP two bytes off, so it must be
  called from hand-written code. `xc_sector.c` uses a `#pragma aux` blob that
  ends with `pop cx` (not `pop ax`: AX carries the error code).
- The disk system is reset afterwards (`INT 13h AH=00`).

## DOSBox-X quirk

DOSBox-X rejects the `AL & 0x80` form with "general failure" (error `0x8002`),
so the agent tries it first and falls back to the plain drive number. On real
DOS the bit works as documented. The "don't update the FAT" protection only
matters for operations that would change it (sector-count/media changes), which
a plain read of an imaged disk never does.

## Speed

One sector per request in v2.0 = `ACK + 4×DATA` round trips, i.e. ~4 KB of wire
traffic per 512 bytes of image (COBS/CRC/packet overhead). At 9600 baud expect
**45–60 minutes for a 1.44 MB floppy**; at 57600 roughly 8 minutes, if the
machine can keep up. `host.py image` prints sectors done, KB/s and an ETA.

## Verification

`tests/xc_e2e.py` compares the first 8 and the last 10 sectors of a mounted
FAT12 floppy with the source image byte for byte, and checks the `55 AA` boot
signature. For a full-image check, pull all 2880 sectors and `cmp` against the
source; the boot sector is the only part DOS may normalise.
