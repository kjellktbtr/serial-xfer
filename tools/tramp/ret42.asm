; ret42.asm — the smallest possible trampoline block: return immediately.
;
; A diagnostic, not a tool.  If this does not come back, the fault is in the
; call/return machinery (winx.c: tramp_call_far, tramp_cs) and has nothing to do
; with the UART code in rxone.asm.
;
; It is 6 bytes, and it proved two things the hard way on the WfWg 3.11 bench:
;
;   1. Calling a DATA selector faults.  The first run of this exact block gave
;      "WINX caused a General Protection Fault in module WINX.EXE at
;      0001:15B3" -- the call instruction -- because GlobalLock() hands back a
;      read/write data selector and 80286+ will not execute those.  The fix is
;      AllocDStoCSAlias() in winx.c, which is why the entry selector is now a
;      code alias.
;   2. The old convention had the block store its result at ES:BX.  With the
;      entry selector a code alias, the block can no longer write through ES,
;      and it does not need to: AX is the return value.
;
; SPDX-License-Identifier: GPL-2.0-only

        cpu     8086
        org     0

start:
        mov     ax, 42
        retf
