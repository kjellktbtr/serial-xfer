# Improvements

## WINX.EXE under Wine: make the UART work

Wine traps privileged `in`/`out` (so the agent does not fault) but the emulated
16550 is not connected to the device configured in
`HKLM\Software\Wine\Ports`. Every register read returns `0xFF`, `DR` is
permanently set, and the agent consumes ~31 000 bytes/s of garbage while the
line is idle — so the protocol cannot be tested under Wine today.

Possible fix, not attempted: Windows' own port API
(`CreateFile("COM1")` + `WriteFile`/`ReadFile`, or `WRITE_PORT_UCHAR`) *is*
routed through Wine's serial layer. A small compile-time switch
(`WINX_PORT=winapi`) that replaces `inport()`/`outport()` with the Win32 calls
would let the whole protocol run under Wine, at the cost of not using the raw
UART path the 8086 target needs. Worth doing only if Wine is wanted as a
protocol bench; the QEMU bench already covers that.

- [ ] Add a `WINX_PORT=winapi` build that uses COM1 via the Win32 port API.
      Only for the Wine bench: that path cannot replace the raw in/out code,
      because it does not exist on the real target (see below).
- [ ] Then run `host.py` against it under Wine and compare with the QEMU bench.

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
