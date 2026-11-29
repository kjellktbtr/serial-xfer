---
title: XC.COM — the C agent (code map)
type: code-map
sources:
  - xc.c
  - xc.h
  - xc_proto.c
  - xc_uart.c
  - xc_fs.c
  - xc_video.c
  - xc_exec.c
  - xc_sector.c
  - xc_tsr.c
  - Makefile
related:
  - "[[dos-agent]]"
  - "[[wire-protocol]]"
  - "[[xc-exec]]"
  - "[[xc-tsr]]"
  - "[[screen-capture]]"
  - "[[disk-imaging]]"
created: 2026-11-29
updated: 2026-11-29
confidence: high
---

# XC.COM — the C agent (code map)

The second DOS-side agent: same wire protocol as `XFER.COM`, protocol **v2**,
written in C and built with Open Watcom into a flat `.COM`
(`make xc`, ~18 KB, tiny model, `-0` 8086 code).

| File | Role |
|---|---|
| `xc.h` | packet types, buffers, prototypes, `near_far()` |
| `xc.c` | `main`, CLI (`XC [baud [com]]`, `/R` `/U` `/S`), `handle_packet()` dispatch, banner |
| `xc_proto.c` | COBS encode/decode, CRC-16/CCITT, CRC-32, frame build/transmit, ACK-waiting send |
| `xc_uart.c` | polled 8250/16550 (`uart_init/getc/putc`), keyboard Q escape |
| `xc_fs.c` | DOS file/dir helpers, `T_LIST`/`T_ENTRY`, `T_GET` download |
| `xc_video.c` | console output (INT 29h screen path, stdout/stderr helpers), `T_SCREEN`, `send_stream`, `T_EOF` |
| `xc_exec.c` | `T_EXEC`: stdout redirect via `<io.h>` dup/dup2, scratch file, stream back |
| `xc_sector.c` | `T_SECTOR`: INT 25h absolute read via `#pragma aux` |
| `xc_tsr.c` | resident mode (experimental, disabled — see [[xc-tsr]]) |

## Two conventions that cost real debugging time

1. **Far pointers.** In the tiny model a near buffer cannot be converted to a
   far pointer — `(unsigned char far *)near_ptr` yields segment **0**. All
   packet payloads go through `near_far()` (which uses `segread()`'s DS), and
   anything that must accept *either* kind of buffer (video memory, another
   segment) is passed explicitly as `unsigned char far *` (`send_stream`,
   `send_packet_wait_far`).
2. **Who waits for the ACK.** The host paces its requests: it sends one packet
   and waits for the reply. So replies must **not** wait for an ACK
   (`send_packet`, fire-and-forget), while packets in an agent→host *stream*
   must (`send_packet_wait`, which retransmits and gives up after 10 tries).
   Mixing these up desynchronises the link: the agent then reads the host's ACK
   as the next request.

## Dispatch table

`handle_packet()` (in `xc.c`) implements types 1–16 exactly as `xfercom.asm`
does, plus 17/20/21/22/23/24 for protocol v2 (see `PROTOCOL.md`). Records for
`T_OPEN`/`T_DATA`/`T_CLOSE` live in `recs[]` (4 slots, most recent first).

## Size

18 KB, dominated by the Watcom DOS runtime (`printf` alone is ~5 KB — the agent
avoids it and formats numbers by hand). XFER.COM stays the 2.6 KB option.
