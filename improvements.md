# Improvements

## WINX under Wine: done, with a second executable

Wine traps privileged `in`/`out` (so the agent does not fault) but the emulated
16550 is not connected to whatever `HKLM\Software\Wine\Ports` says.  Every
register read returns `0xFF`, `DR` is permanently set, and the agent consumed
~31 000 bytes/s of garbage on an idle line — so the raw-UART agent cannot speak
the protocol under Wine.

Resolved by building the agent **twice from one source**, differing only in the
serial seam (`xcserial.h`):

| Build | Port | Target |
|---|---|---|
| `WINX.EXE` | `in`/`out` on the 16550 | Windows 3.x on real hardware |
| `WINX32.EXE` | `CreateFile("COM1")` + `COMMTIMEOUTS` | Wine, Win32s, NT, 9x |

`xcserial_win32.c` presents the same `inport()`/`outport()` calls and a
16550-shaped register view over the handle, so `winx.c` has no `#ifdef` around
its UART code.  Verified: `tools/winx32_wine.py check` — all 11 checks pass
under Wine 11.22, including the v3 handshake, T_INFO, a 27 KB screen capture
decoded to PNG, and a NAK for an unsupported type.

- [x] Add the Win32/Wine build that reaches COM1 through `CreateFile`.
- [x] Run `host.py` against it under Wine and compare with the QEMU bench
      (`tools/winx32_wine.py check` vs `tools/winx_bench.py check`).
- [ ] Teach WINX a file API so it can download `SHOT.RLE` itself, instead of
      writing it in the guest directory and leaving the fetch to the filesystem
      (XC.COM has one; the Win16 agent has only `_lcreat`/`_lwrite`).
- [ ] Exercise the 4 bpp palettised capture branch: both benches are 24/32 bpp,
      so the path the Pocket8086's VGA takes is still untested.

### Measured: the Win16 serial APIs do not reach a COM port

Before planning the `winapi` switch as anything more than a Wine-only build, a
Win16 program was run under WfWg 3.11 (QEMU) asking the two APIs Windows 3.x
actually offers — there is no `CreateFile` and no `WRITE_PORT_UCHAR` in Win16,
both are Win32:

```text
OpenFile COM1 -> -1        (HFILE_ERROR)
HFILE_ERROR   -> -1
OpenComm COM1 -> -4        (negative: IE_OPEN / device not present)
done
```

So neither `OpenFile("COM1")` nor `OpenComm("COM1")` opens the port on this
system, which is exactly why `winx.c` uses raw `in`/`out` in the first place.
A `winapi` build would therefore be a *Wine-only* convenience, not a portable
improvement, and `WINX.EXE` for the 8086 must keep the raw path regardless.
Not worth doing unless Wine is wanted as a protocol bench for its own sake.
