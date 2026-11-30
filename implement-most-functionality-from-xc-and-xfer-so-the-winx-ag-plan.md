# Plan: Give WINX the file API so a modern computer can browse, edit and mount a Windows 3.x machine

## Context

`WINX.EXE` (the Win16 agent) currently implements only four packet types:
`T_VERSION` (16), `T_INFO` (17), `T_SCREEN` (21) and `T_QUIT` (4). Everything else
falls through `handle_packet()`'s `default:` branch to a `T_NAK`. Verified on the
real Pocket8086 (Windows 3.00 real mode) and on both benches.

That means the Windows agent can be *seen* but not *used*: no `dir`, no upload, no
download, no ranged I/O — and therefore no `mountfs.py`, because `RemoteFS` is
built entirely on `list_dir` / `pread` / `pwrite` / `truncate` / `mkdir` /
`rmdir` / `rename` / `delete`.

The goal is to make the Windows agent as useful as `XC.COM` for everyday work
(copy files in and out, edit in place, eventually mount as a normal directory),
while keeping the one property WINX has that `XC.COM` lacks: it keeps answering
while Windows owns the CPU.

The blocker to fix first is a real, measured bug: WINX goes **deaf** after any
`T_SCREEN mode 0` capture. `keepalive()` increments `ka_pending`; `wire_ack()`
only decrements it on an *empty* `0x10`, so a genuine `T_VERSION` request (also
`0x10`, but with a 1-byte payload) is swallowed. Measured on hardware: 200
consecutive version queries ignored, recovery only after ~111 empty ACKs were
pushed at it. Every phase below depends on the ACK path being correct, so it is
Phase 1.

Intended outcome: `host.py upload/download/dir`, and `mountfs.py` with a real
editor behind it, work unchanged against `WINX.EXE` — the host protocol stays
byte-identical, only the agent grows.

## Goal / Success Criteria

- `host.py --port … --baud 57600 upload` of a 12 KB file to a WINX agent succeeds
  with whole-file CRC-32 verified, and the bytes on the target's disk are
  byte-identical (verified by downloading it back and comparing sha256).
- `host.py dir` prints a DOS-style listing with correct sizes and dates from a
  WINX agent.
- `mountfs.py` mounts the remote tree, and `cp` in, `cp` out, `cat`, `touch`
  (create), `mv`, `rm`, `mkdir` all work through the mount.
- `tools/winx32_wine.py check` and `tools/winx_bench.py check` both pass with the
  new file checks added, on the freshly built binaries.
- The same WINX.EXE, uploaded to the Pocket8086, passes a manual upload/download
  round trip from that machine (user must power it on).
- `WINX.EXE` still builds warning-free with Open Watcom, `WINX32.EXE` warning-free
  with MinGW, and `XFER.COM`'s sha256 is unchanged
  (`9488ec340355aff3064284f70dd5b14734ba8186b3e5e3831cfd0a23ef38b79c`).

## Assumptions & Open Questions

- **Assumption:** `WINX_VERSION` stays at `3`. No wire change is needed (all types
  already exist and are frozen), and the host's gates are `>= 1` / `>= 2` / `>= 3`,
  so a v3 WINX immediately unlocks `list_dir`, `pread`, `pwrite`, `exec`, `info`,
  `screen`. Which types WINX actually answers is documented in `T_INFO` instead of
  encoded in the version number.
- **Assumption:** WINX will keep NAKing `T_SECTOR` (24), `T_TSR` (23) and
  `T_REBOOT` (25) — raw sectors and a resident mode make no sense for a Windows
  application, and rebooting the host's Windows box mid-session is a footgun.
- **Assumption:** `T_EXEC` may block the agent's message loop for the duration of
  the command (Win16 has no non-blocking spawn-with-stdout). Documented, and the
  host's `exec --timeout` covers it.
- **Assumption:** relative paths (no drive letter) resolve against the directory
  `WINX.EXE` was started from, obtained with `GetModuleFileName()`. This is what
  makes `host.py upload WINX.EXE` land next to the agent instead of in
  `C:\WINDOWS`.
- **Assumption:** Win16's `_dos_open/_dos_read/_dos_findfirst/...` reach DOS through
  Windows' DOS box in real mode *and* in 386 enhanced mode. Verified only that
  they compile and link into a Win16 NE binary here (a throwaway `wcl -bt=windows`
  build resolved all of them); the runtime proof is Phase 10 on the Pocket.
- **Assumption:** the Win32 build uses `CreateFileA`/`ReadFile`/`WriteFile`/
  `FindFirstFileA` rather than `_lopen`-style calls, because MinGW's import
  libraries are certain to carry the former.
- [ ] **Open question:** is installing `libfuse2` + `fusepy` acceptable on this host
  (needs `sudo`)? `ldconfig -p | grep fuse` finds no `libfuse.so.2` and the venv has
  no `fuse` module, so mounting cannot work until both exist. If the answer is no,
  the fallback is `host.py upload/download` plus a future "cached tree" CLI; note
  the decision in `docs/wiki/mount-fs.md`.
- [ ] **Open question:** should `T_EXEC` be included at all in this pass, or is
  upload/download/mount enough? (It is Phase 7 and can be dropped without
  affecting Phases 2–6.)

## Phase 1 — Fix the keepalive deafness (prerequisite)

- [ ] In `winx.c`, replace the `ka_pending` counter with a keepalive *sequence
      record*: add `static unsigned char ka_last[8]; static unsigned ka_n;` (ring of
      the last 8 keepalive DATA sequence numbers) and have `keepalive()` record the
      seq it used.
- [ ] Rewrite `wire_ack()`: treat an incoming packet as a keepalive ACK only when
      `!st_active && type == T_ACK && payload is empty && seq` matches one of the
      recorded keepalive seqs (and remove it from the ring). Any other `0x10`
      falls through to normal request dispatch, so a real `T_VERSION` is never
      swallowed.
- [ ] Clear the keepalive ring in `stream_start()` and in the `default:` NAK path
      so a stale entry cannot outlive the operation that created it.
- [ ] While there: only send a keepalive from the capture loop when >1 s has
      elapsed since the last wire activity (`GetTickCount()`), so a fast capture
      produces none at all.
- [ ] Verify: `make WINX.EXE` is warning-free; `python3 tools/winx_bench.py check`
      passes; then run `screen 0` three times in a row against the QEMU bench and
      confirm `query_version()` still returns 3 after each (this is the exact
      sequence that used to deafen it).
- [ ] Housekeeping: `ruff check .`, no changes to tracked `XFER.COM`/`XC.COM`.

## Phase 2 — The file seam: one header, two implementations

- [ ] Create `xcfiles.h` (mirroring `xcserial.h`'s style and comments) declaring a
      neutral API so `winx.c` contains no platform file code:
      `fx_open_write(name)`, `fx_open_read(name)`, `fx_open_rw(name, create)`,
      `fx_read(h, buf, n)`, `fx_write(h, buf, n)`, `fx_seek(h, off)`,
      `fx_close(h)`, `fx_mkdir/fx_rmdir/fx_delete/fx_rename`,
      `fx_getftime(h, &date, &time)`, `fx_setftime(h, date, time)`,
      `fx_truncate(h, off)`, and a directory cursor:
      `fx_dir_open(spec)` / `fx_dir_next(&ent)` / `fx_dir_close()`, where
      `ent` is `{unsigned char attr; unsigned long size; unsigned dtime, ddate;
      char name[13];}`.
- [ ] Create `xcfiles_win16.c` implementing it with `_dos_open`, `_dos_creat`,
      `_dos_read`, `_dos_write`, `_dos_close`, `_dos_findfirst/_dos_findnext/
      _dos_findclose`, `_dos_getftime/_dos_setftime`, `mkdir/rmdir/remove/rename`
      from `<direct.h>`/`<stdio.h>`, and open mode `0x8000 | 0x42` (binary,
      read/write) exactly as `xc_fs.c` does — binary mode matters or DOS eats CRs.
- [ ] Create `xcfiles_win32.c` implementing the same API with
      `CreateFileA/ReadFile/WriteFile/SetFilePointer/CloseHandle`,
      `CreateDirectoryA/RemoveDirectoryA/DeleteFileA/MoveFileA`,
      `FindFirstFileA/FindNextFileA/FindClose`, and
      `GetFileTime/SetFileTime` + `FileTimeToDosDateTime`/`DosDateTimeToFileTime`
      for the FAT timestamps. Include a short `#define`/comment block explaining why
      `_lopen` is *not* used.
- [ ] Extend `Makefile`: add `xcfiles_win16.c` to the `WINX.EXE` `wcl` line and
      `xcfiles_win32.c` to the `WINX32.EXE` MinGW line; add both to `clean`.
- [ ] Verify: both builds compile with **zero** warnings (`make WINX.EXE 2>&1 |
      grep -i warn`, `make winx32 2>&1 | grep -i warn`), and `file WINX.EXE` still
      says NE / `file WINX32.EXE` says PE32 GUI.
- [ ] Housekeeping: update the file-map comment at the top of `winx.c` and the
      `xcserial.h`-vs-`xcfiles.h` explanation there.

## Phase 3 — Upload (T_OPEN / T_DATA / T_CLOSE)

- [ ] In `winx.c`, add the packet constants `T_GET 5`, `T_MKDIR 6`, `T_LIST 7`,
      `T_ENTRY 8`, `T_MSG 9`, `T_DEL 10`, `T_RMD 11`, `T_REN 12`, `T_PREAD 13`,
      `T_PWRITE 14`, `T_RAW 15` next to the existing ones.
- [ ] Add a `crc32` function (same polynomial/reflection as `xc_proto.c`'s
      `crc32_upd`, i.e. zlib-compatible) plus `rec_t recs[MAX_REC]` (MAX_REC 4) and
      `cur_rec()`/`rec_release()` mirroring `xc.c`.
- [ ] Add a path helper: if the payload has no `:` in the first two characters,
      prefix the agent's own directory (from `GetModuleFileName()`, cached at
      startup); otherwise use the payload verbatim. Copy into a static
      `char namebuf[80]` (never point into `pk[]`, which the next frame reuses).
- [ ] `handle_packet()`: `case T_OPEN` → `fx_open_write(namebuf)`, register the
      record, empty ACK. `case T_DATA` → write to the newest open record, update
      its CRC-32, empty ACK (NAK on write failure). `case T_CLOSE` → compare the
      4-byte big-endian CRC, apply the v1 time/date from bytes 4..7 with
      `fx_setftime`, close, release, ACK with a 1-byte status (0 = OK, 1 = CRC
      mismatch), exactly like `xc.c`.
- [ ] Verify: against the Wine bench, `host.py upload` a 12 KB file, then
      `download` it back and compare sha256; then against the QEMU bench with the
      Win16 build. Add both checks to `tools/winx_bench.py check()` and
      `tools/winx32_wine.py check()`.
- [ ] Housekeeping: `make WINX.EXE` and `make winx32` warning-free; update the
      Bench docstrings' pass counts.

## Phase 4 — Directory listing (T_LIST / T_ENTRY)

- [ ] In `winx.c`, add a suspending listing state: `ls_active`, `ls_seq`,
      plus `fx_dir_open(spec)` returning 0 on success. On `T_LIST`: ACK, open the
      cursor, and send the first `T_ENTRY`; then advance **one entry per incoming
      ACK** in `wire_ack()` — this is the same pacing pattern as the existing
      stream state machine, and the whole reason a listing cannot be a `while`
      loop in a cooperative agent.
- [ ] Build each `T_ENTRY` payload as `attr(1) size(4 LE) time(2 LE) date(2 LE)
      name` (the v1 layout `host.Link.list_dir` already parses), no NUL terminator
      — byte-for-byte the same as `xc_fs.c`'s `serve_list()`.
- [ ] Terminate with a `T_CLOSE` (as `serve_list()` does), which
      `host.Link.list_dir` treats as end-of-listing.
- [ ] Add a 10 s stall timeout in `stream_poll()` that closes the cursor and
      resets, so an abandoned listing cannot wedge the agent.
- [ ] Verify: `host.py dir` against the Wine bench lists the agent's own
      directory, with sizes matching `ls -l` in the guest; `host.py dir -r 'C:\'`
      recurses. Compare WINX's listing of the same directory against the QEMU
      guest's on-disk listing — names, sizes and dates must match exactly,
      ignoring `.`/`..`.
- [ ] Housekeeping: extend both benches' `check()` with a "listing has entries"
      and "listing carries dates" assertion (`all(mt is not None …)`), as
      `tests/xc_e2e.py` already does.

## Phase 5 — Download (T_GET) as a paced state machine

- [ ] In `winx.c`, add `dl_active`, `dl_handle`, `dl_seq`, `dl_total`,
      `dl_crc`, `dl_date`, `dl_time`, and a `dl_next()` that reads up to `CHUNK`
      bytes with `fx_read` and sends one `T_DATA`; at EOF it sends `T_CLOSE` with
      `crc(4 BE) time(2 LE) date(2 LE)` and closes the file.
- [ ] On `T_GET`: ACK, `fx_open_read(namebuf)`; if the file is missing, send
      `T_CLOSE` with a 4-byte zero CRC (host treats that as empty, per
      `serve_get()`); otherwise send the first DATA immediately.
- [ ] Hook `wire_ack()` so an ACK for a DATA in flight calls `dl_next()`; call the
      same timeout/reset path from `stream_poll()`. Do **not** reuse
      `st_*`/`stream_start()`: their buffer must stay valid and a file read is
      incremental, so a second, handle-backed state machine is simpler and
      leaves the capture/info paths untouched.
- [ ] Verify: download `AUTOEXEC.BAT` and a 12 KB binary twice in a row on each
      bench; sha256 must match the guest's copy, and `query_version()` must still
      return 3 immediately afterwards (no deafness, no leaked state).
- [ ] Verify (new capability this unlocks): `host.py screen shot.rle` then
      `host.py download SHOT.RLE` now fetches the capture with no filesystem
      access at all — decode it with `winx_screen.py` and compare against the
      QEMU monitor screendump.
- [ ] Housekeeping: tick the "teach WINX a file API so it can download SHOT.RLE"
      item in `improvements.md`.

## Phase 6 — Ranged I/O and the remaining small commands

- [ ] `case T_PREAD`: payload `offset(4 LE) length(2 LE) name` → open read, seek,
      read ≤128 bytes, return them in the ACK. Keep it allocation-free: reuse a
      static 128-byte buffer.
- [ ] `case T_PWRITE`: payload `offset(4 LE) name NUL bytes` → open rw (create if
      missing), seek, write; a **zero-length** write must set EOF at `offset`
      (`fx_truncate`) so `host.py truncate`/`create_empty` behave as on DOS. ACK
      with a 1-byte status.
- [ ] `case T_MKDIR`, `T_DEL`, `T_RMD`, `T_REN` (`old NUL new`) → 1-byte status
      ACK, mirroring `xc.c`.
- [ ] `case T_MSG` and `case T_RAW`: no DOS screen exists for a Windows agent, so
      route them to the status window's activity line (`status_start()` /
      `status_done()`) and ACK. This keeps `host.py upload`'s summary and progress
      lines from failing on a WINX agent — today they hit the `default:` NAK and
      are silently swallowed by `_safe_raw()`, which is why the target screen
      stayed blank.
- [ ] Verify: `host.py upload` a small file, `touch` an empty one, `pread` past
      EOF returns nothing, overwrite 5 bytes in place and read them back — the
      exact assertions in `tests/xc_e2e.py` lines ~104–113, run against the Wine
      bench with the same expectations.
- [ ] Housekeeping: add a `xcfiles.h` note that `_dos_write(h,buf,0)` is the DOS
      truncate idiom and that the Win32 build must emulate it explicitly.

## Phase 7 — T_EXEC (optional, drops cleanly if the answer is "not now")

- [ ] `case T_EXEC`: payload `cmdline NUL flags`. Write to a scratch file the
      agent owns (`WINX$$.TMP` beside the agent), run the command with
      `system("<cmdline> > WINX$$.TMP")`, then stream the file out with the
      existing `stream_start()` machinery and finish with `T_EOF(total, exit)`
      (reuse `stream_start()`; the file is small and already in memory by then, so
      read it into a static buffer first and delete the scratch file).
- [ ] Document in the code comment and in `PROTOCOL.md` that this call blocks the
      message loop for the command's duration (Win16 has no non-blocking
      spawn-with-stdout), so the host must not expect ACKs meanwhile.
- [ ] Verify: `host.py exec "VER"` returns text containing the DOS/Win version,
      exit code 0; `host.py exec "ECHO HI"` returns `HI`; `host.py exec "DIR C:\\"`
      returns a directory listing. On the real-modem path, `host.py exec "DATE
      11-30-2026"` and `exec "TIME 13:45"` set the clock — the thing the user
      actually asked about originally.
- [ ] Housekeeping: note in `improvements.md` that WINX's clock is settable via
      `T_EXEC` + `DATE`/`TIME` (survives only if the machine has a live CMOS RTC).

## Phase 8 — Make the new capability visible

- [ ] Add one line to `status_line()`/`T_INFO` listing the implemented packet
      types (e.g. `Files: 1-15,17,20,21  (no 23/24/25)`), so an operator can tell a
      new WINX from the old one by reading `host.py info` — the same reason the
      build stamp exists.
- [ ] Keep `STATUS_LINES` at 7 by folding this into the existing "identity" or
      "counters" line rather than adding an eighth.
- [ ] Verify: `host.py info` on both benches shows the capability line, and the
      status window still renders cleanly (screenshot, as in `winx-bench.md`).
- [ ] Housekeeping: bump `improvements.md`/`log.md` and the wiki page (below).

## Phase 9 — Host side: mounting what WINX can now serve

- [ ] Confirm `mountfs.py` needs no protocol changes: it uses only `list_dir`,
      `pread`, `pwrite`, `truncate`, `create_empty`, `delete`, `mkdir`, `rmdir`,
      `rename`, `query_version` and `quit` — all of which Phases 3–6 provide.
      Adjust only if a real run shows a gap (e.g. `resolve()` uppercases names,
      which is correct for 8.3).
- [ ] Prerequisite (see open question): install `libfuse2` and `fusepy`
      (`sudo apt install libfuse2` / `uv pip install --extra mount fusepy`), then
      verify `python -c "import fuse; print(fuse.__file__)"` and
      `ldconfig -p | grep libfuse`.
- [ ] Add `tools/winx_mount.sh` (thin wrapper, same style as `tools/winx_wine.sh`
      and `tools/winx32_wine.sh`): pick the port/baud, bring the agent up if a
      bench is in use, `mountfs.py` onto the mountpoint, and print the unmount
      command. Keep it under 60 lines and warn in the header that the crawler is
      slow at 2.5 KB/s.
- [ ] Verify end-to-end against the Wine bench: mount, then from a shell
      `ls`, `cat WINX.DAT`, `cp /etc/hostname ./` (upload through the mount),
      `cp WINX.EXE /tmp/` (download through the mount) and compare sha256, `mv`,
      `rm`, `mkdir rmdir-me && rmdir`. Unmount with `fusermount -u` and confirm the
      agent answered `T_QUIT` and exited.
- [ ] Verify on the real Pocket8086 over `/dev/ttyS0` at 57600: mount, `ls`, and
      `cat` a small file. Note the crawl time in the wiki (the C:\ tree is 18
      files / 18 dirs, so it should be quick; a deep `WINDOWS` tree is the slow
      case).
- [ ] Housekeeping: document the mount recipe in `README.md` under
      "Mount tool — `mountfs.py`" and in `docs/wiki/mount-fs.md`.

## Phase 10 — Verification, documentation, release

- [ ] `make clean && make WINX.EXE && make winx32` — zero warnings; restore
      `XFER.COM`/`XC.COM` with `git checkout --` if `make clean` removed them, and
      re-check `sha256sum XFER.COM`.
- [ ] `python3 tools/winx_bench.py check` (Win16, WfWg 3.11 in QEMU) — all old
      checks plus the new file checks pass.
- [ ] `python3 tools/winx32_wine.py check` (Win32, Wine) — same.
- [ ] `uv run python test_com.py` → ALL TESTS PASS, and `uv run python
      tests/xc_e2e.py` → 31 passed, 0 failed (these prove `XFER.COM`/`XC.COM` were
      not disturbed; the sector step is a known intermittent "DOS error 2" — rerun
      once before treating a failure as real).
- [ ] Cross-check WINX's CRC-32 against a trusted oracle: in the bench, upload a
      file whose `zlib.crc32` the host computes, and assert the agent's CLOSE
      status is 0 for the correct value and 1 for a deliberately corrupted one.
- [ ] Real hardware: upload the new `WINX.EXE` to the Pocket8086
      (`.venv/bin/python host.py --port /dev/ttyS0 --baud 57600 upload WINX.EXE`,
      which now goes via `XC.COM` since the old WINX cannot receive files), start
      `WIN WINX.EXE`, then from the host run `info`, `dir`, upload, download and
      `screen` — and record in the wiki whether the 4 bpp palettised capture
      branch finally produced a decodable image.
- [ ] `PROTOCOL.md`: add a short "WINX.EXE capabilities" subsection stating which
      types it implements, that it reports version 3, the relative-path rule, and
      the `T_EXEC` blocking caveat.
- [ ] `README.md`: update the Windows-agent table (add "files: upload/download/
      dir/edit/mount") and the build/test block.
- [ ] `docs/wiki/`: new page `winx-file-api.md` (the `xcfiles.h` seam, the two
      backends, the paced listing/download state machines, the relocatable-path
      rule, the deafness fix) and link it from `index.md`; append to
      `docs/wiki/log.md`; update `winx-two-builds.md` and `winx-bench.md` where
      they say "WINX has no file API".
- [ ] `log.md`: one dated entry. `improvements.md`: tick the SHOT.RLE item, and
      add any newly noticed issues as `- [ ]`.
- [ ] Commit on `feat/xc-c-agent` and push (`git fetch` first per the repo
      pre-flight; the tree is currently clean and level with
      `origin/feat/xc-c-agent` at `50f66e4`).

## Done when

- [ ] All phases complete and checked off
- [ ] A modern computer can upload, download, list, create, rename and delete files
      on a machine running Windows 3.x with `WINX.EXE`, using the existing
      `host.py` unchanged
- [ ] `mountfs.py` mounts the WINX machine and edits files through the mount
- [ ] Both benches pass, `XFER.COM` and `XC.COM` are untouched, and the result is
      pushed with the wiki and changelog updated
