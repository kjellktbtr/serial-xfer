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
- [ ] Then run `host.py` against it under Wine and compare with the QEMU bench.
