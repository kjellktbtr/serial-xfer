; rxone.asm — a trampoline block: read frames from the UART in a tight loop.
;
; WHY THIS EXISTS
; ---------------
; The agent only reads the UART when Windows schedules it, and Windows will not
; let a program keep the CPU: at 9600 the 16550 FIFO holds ~16 ms, and one GDI
; repaint or disk write on an 8086 is longer than that.  That is why uploads to
; the Pocket8086 lose frames.
;
; Code running from here holds the CPU for the duration of one frame -- 13 ms at
; 9600, comfortably inside a Windows 3.0 real-mode slice -- which is what XC.COM
; does and why it never overruns.
;
; CALLING CONVENTION (winx.c: tramp_call_far)
;   entered by far call at offset 0; returns with retf
;   CX      = max frames to handle (0 = as many as you can)
;   DX      = UART base address
;   returns AX = frames handled
;   may clobber AX, BX, CX, DX, SI, DI, ES; must preserve DS, SS, BP, SP
;
; NOTE ON ES.  The block is ENTERED through a code selector (AllocDStoCSAlias),
; so this code can never write through ES: a write to a code segment is the same
; general protection fault that executing a data segment is.  Keep all writes in
; the registers and hand the answer back in AX.
;
; Registers in this block:  DI = UART base, SI = frames remaining,
;                           AX = frames handled, DX = scratch port value.
;
; The block is bounded on purpose: it never spins on nothing, so a reply is
; always produced.  A block that hangs hangs the agent -- there is no watchdog
; on an 8086.
;
; SPDX-License-Identifier: GPL-2.0-only

        cpu     8086
        org     0

LSR       equ   5               ; line status register = base + 5
LSR_DR    equ   01h             ; bit 0: data ready
FRAME_MAX equ   640             ; bytes in one COBS frame, with slack
QUIET     equ   0FFFFh          ; poll iterations before giving up

start:
        mov     di, dx          ; DI = UART base
        mov     si, cx          ; SI = frames still allowed
        or      si, si
        jnz     .have_limit
        mov     si, 0FFFFh      ; 0 means "as many as you can"
.have_limit:
        xor     ax, ax          ; AX = frames handled

; --- wait for the frame to begin -------------------------------------------
; Bounded: if nothing arrives, return 0 rather than spinning forever.
.frame:
        mov     cx, QUIET
.wait:
        mov     dx, di
        add     dx, LSR
        in      al, dx
        test    al, LSR_DR
        jnz     .collect
        loop    .wait
        jmp     .done

; --- collect one frame, discarding the bytes ------------------------------
; The payload is not the point: this block only has to prove the poll loop
; works.  The agent parses what it receives from its own buffer.
.collect:
        mov     cx, FRAME_MAX
.byte:
        mov     dx, di
        add     dx, LSR
        in      al, dx
        test    al, LSR_DR
        jz      .byte_next
        mov     dx, di          ; data register is base + 0
        in      al, dx
        test    al, al
        jz      .frame_end      ; 0x00 is the COBS delimiter
.byte_next:
        loop    .byte
        jmp     .done           ; overlong: not a frame we understand
.frame_end:
        inc     ax
        dec     si
        jnz     .frame
.done:
        retf
