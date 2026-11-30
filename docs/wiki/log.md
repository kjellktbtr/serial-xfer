# Wiki Operation Log

Append-only.  One line per operation.  Format: `YYYY-MM-DD — <verb> <page>: <brief note>`

---

2026-07-01 — bootstrap wiki: created index.md and log.md
2026-07-01 — create dos-agent.md: xfercom.asm code map (entry point, dispatch, BSS, UART, INT 21h helpers, CLI parsing, test notes)
2026-07-01 — create host-tool.md: host.py code map (Link class, FAT helpers, job queue, CLI)
2026-07-01 — create mount-fs.md: mountfs.py code map (Node, RemoteFS, DosFuse, WinFsp compat, utimens limitation)
2026-07-01 — create wire-protocol.md: full packet type table, ENTRY/CLOSE v0/v1 layouts, framing and CRC notes
2026-07-01 — create cobs-framing.md: COBS concept, encoding/decoding algorithm, why chosen over alternatives
2026-07-01 — create crc-checks.md: CRC-16/CCITT per-packet + CRC-32 whole-file, rationale, implementation notes
2026-07-01 — create dos-datetime-format.md: FAT packed date/time bit layout, INT 21h AH=57h, DTA offsets, Python helpers
2026-07-01 — create protocol-versioning.md: T_VERSION handshake decision — why type 16, backward compat guarantee, version gate table
2026-07-01 — create mountgui.md: Tkinter GUI code-map (LinkStatus, _MonitoredTransport, build_and_run, threading model, Windows limitations)
2026-07-01 — update host-tool.md: added Link observer hook section (event table, mountgui link)
2026-07-01 — update mount-fs.md: noted no-arg GUI launch in main() section
2026-07-01 — ingest docs/raw/1/: create x86-16bit-cpu.md (registers, flags, 8086 vs 8088, addressing modes, I/O ports)
2026-07-01 — ingest docs/raw/1/: create 8086-instruction-set.md (instruction categories + cpu 8086 forbidden-instruction list)
2026-07-01 — ingest docs/raw/1/: create bare-metal-boot.md (BIOS boot sequence, bootsector contract, IVT hooking, no-DOS)
2026-07-01 — ingest docs/raw/1/: create bios-services.md (INT 10h/13h/14h/15h/16h/17h/1Ah tables; notes xfercom.asm bypasses INT 14h)
2026-07-01 — ingest docs/raw/1/: create dos-int21-api.md (INT 21h grouped by category, cross-refed to xfercom.asm's do_* helpers)
2026-07-01 — ingest docs/raw/1/: create debugging-dos-programs.md (qemu/bochs/gdb recipes; flags stale tool paths from source doc)
2026-07-01 — ingest docs/raw/1/: create sources/nasm-manual.md (BITS/CPU directives, .COM production, local labels, EQU/TIMES)
2026-07-01 — ingest docs/raw/1/: create sources/ralf-brown-interrupt-list.md (RBIL file map, entry format, category letters, grep recipes)
2026-07-01 — ingest docs/raw/1/: create sources/programming-8086-8088.md (Sybex book chapter map, OCR quality caveat)
2026-07-01 — ingest docs/raw/1/: create sources/osdev-articles.md (traceability index for 5 absorbed OSDev/Wikipedia articles)
2026-07-01 — update x86-real-mode.md: fixed stale sources: (docs/raw/1/ paths), repaired dangling [[sources/nasmdoc]]/[[sources/bios-and-boot]]/[[sources/msdos-int21]] links, removed pyc/OpenWatcom references (not applicable to this project), added to index.md (was orphaned)
2026-09-19 — update host-tool.md: note print_dir shows mtime per entry (v1); CLI now calls query_version() at session start
2026-11-29 — create xc-agent.md: code map of the C agent (XC.COM), far-pointer + ACK-pacing conventions
2026-11-29 — create xc-exec.md: exec design (scratch file, dup2/handle 1, exit codes, 256 KB cap)
2026-11-29 — create screen-capture.md: T_SCREEN modes, BDA geometry, host rendering, verification trick
2026-11-29 — create disk-imaging.md: INT 25h contract, flag word on the stack, DOSBox-X 0x80 quirk, speed
2026-11-29 — create 8086-fidelity.md: map-based opcode check, emulator settings, what is/isn't proven
2026-11-29 — create xc-tsr.md: resident mode decision — measured failure, verdict "not supported in v1", fix path
2026-11-29 — update PROTOCOL.md (v2 types 17/20-24, EOF, notes), README.md (agents table, new commands), index.md
2026-11-29 — update PROTOCOL.md: protocol v3 (T_REBOOT) + receive-timeout behaviour
2026-11-29 — create xc-windows.md: XC.COM under Windows 3.0/3.1 — reasoning, table, what was not measured
2026-11-30 — create winx-two-builds.md: the xcserial.h seam, in/out vs CreateFile, why Win16 COMM and INT 21h cannot poll, MinGW build, Wine bench gotchas
2026-11-30 — update index.md (Decisions + Tools: the two-build page and tools/winx32_wine.py)
2026-11-30 — create winx-file-api.md: xcfiles.h seam, paced listing/download state machines, the ACK rule (deafness + doubled upload), WinExec-based T_EXEC, the chdir path rule, mounting
2026-11-30 — update index.md (new page); PROTOCOL.md gains a WINX.EXE capabilities section; README agent table + mount recipe; winx-two-builds.md and winx-bench.md refreshed
- 2026-11-30 — winx-two-builds.md: new section on the Win16 DGROUP limit, the `Memory size:` check, and the near-vs-far parameter trap that cost the first attempt.
- 2026-11-30 — winx-two-builds.md: DGROUP limit section (earlier today); no new page for T_SETTIME yet.
- 2026-11-30 — winx-reexec.md: new page (T_REEXEC, the three designs, the measured WIN-vs-bare launch results, no-rename rule).
- 2026-11-30 — winx-trampoline.md: new page (T_LOAD/T_CALL, calling convention, the two #GP faults, real-mode-only status).
- 2026-11-30 — index.md: listed both new pages.
