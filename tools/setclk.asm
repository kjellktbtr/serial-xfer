; setclk.asm — set the DOS clock from the command line, non-interactively.
;
; WHY THIS EXISTS
; ---------------
; DATE and TIME prompt for input, and a prompt in a window nobody is looking at
; is a hang: under WinExec the child gets a console it can never read.  What a
; remote host needs is a command that takes the values as arguments and returns,
; which is all this is.
;
;   SETCLK YYYYMMDDHHMMSS        (14 digits, e.g. 20261130180000)
;
; Exit code (so T_EXEC's status word says what happened):
;   0  date and time set
;   1  date refused, 2 time refused, 3 both refused
;   9  bad command line
;
; Calls the same DOS services the Windows agent's T_SETTIME uses, so testing
; this program also tests that path:
;   INT 21h AH=2Bh  CX=year, DH=month, DL=day   -> AL=0 ok, 0FFh error
;   INT 21h AH=2Dh  CH=hour, CL=minute, DH=sec  -> AL=0 ok, 0FFh error
;
; SPDX-License-Identifier: GPL-2.0-only

        cpu     8086
        org     0x100

start:
        mov     si, 0x81                ; command tail (after the length byte)
        xor     ch, ch
        mov     cl, [0x80]
        add     cx, si                  ; cx = one past the end
.skip:
        cmp     si, cx
        jae     usage
        lodsb
        cmp     al, ' '
        je      .skip
        cmp     al, 0x0D                ; CR = empty tail
        je      usage
        dec     si                      ; si -> first digit
        mov     bx, si
        add     bx, 14
        cmp     bx, cx
        ja      usage                   ; fewer than 14 characters

        ; FOURTEEN characters exactly: 4 + 5 x 2.  An earlier version had one
        ; parse2 too many and read the trailing space as a digit, so every
        ; invocation printed "usage" -- DOS supplies the tail as " 20261130180000 "
        ; (a leading and a trailing space).
        call    parse4                  ; ax = year
        mov     [year], ax
        call    parse2
        mov     [month], al
        call    parse2
        mov     [day], al
        call    parse2
        mov     [hour], al
        call    parse2
        mov     [minute], al
        call    parse2
        mov     [second], al
        cmp     byte [bad], 0
        jne     usage

        ; --- set the date -------------------------------------------------
        mov     cx, [year]
        mov     dh, [month]
        mov     dl, [day]
        mov     ah, 0x2B
        int     0x21
        mov     [dstat], al

        ; --- set the time -------------------------------------------------
        mov     ch, [hour]
        mov     cl, [minute]
        mov     dh, [second]
        mov     ah, 0x2D
        int     0x21
        mov     [tstat], al

        ; --- report -------------------------------------------------------
        mov     dx, msg_date
        cmp     byte [dstat], 0
        je      .dok
        mov     dx, msg_dbad
.dok:
        mov     ah, 0x09
        int     0x21

        mov     dx, msg_time
        cmp     byte [tstat], 0
        je      .tok
        mov     dx, msg_tbad
.tok:
        mov     ah, 0x09
        int     0x21

        xor     al, al
        cmp     byte [dstat], 0
        je      .n1
        or      al, 1
.n1:
        cmp     byte [tstat], 0
        je      .n2
        or      al, 2
.n2:
        mov     ah, 0x4C
        int     0x21

usage:
        mov     dx, msg_usage
        mov     ah, 0x09
        int     0x21
        mov     ax, 0x4C09
        int     0x21

; ---------------------------------------------------------------------------
; parse2: six digits -> three bytes.  Reads two digits at [si], advances si.
; Returns the value in AL; sets [bad] when either character is not a digit.
; ---------------------------------------------------------------------------
parse2:
        mov     al, [si]
        inc     si
        sub     al, '0'
        cmp     al, 9
        jbe     .a_ok
        mov     byte [bad], 1
        xor     al, al
.a_ok:
        mov     bl, al
        add     bl, bl                  ; bl = 2*n
        mov     bh, bl
        add     bh, bh                  ; bh = 4*n
        add     bh, bh                  ; bh = 8*n
        add     bl, bh                  ; bl = 10*n
        mov     al, [si]
        inc     si
        sub     al, '0'
        cmp     al, 9
        jbe     .b_ok
        mov     byte [bad], 1
        xor     al, al
.b_ok:
        add     al, bl
        ret

; parse4: four digits -> AX (e.g. "2026" -> 2026).  Clobbers BX, BP.
parse4:
        call    parse2
        mov     bl, al
        xor     bh, bh
        mov     ax, 100
        mul     bx                      ; dx:ax = ax * bx, small values only
        mov     bp, ax
        call    parse2
        xor     ah, ah
        add     ax, bp
        ret

; ---------------------------------------------------------------------------
        section .data
year    dw      0
month   db      0
day     db      0
hour    db      0
minute  db      0
second  db      0
dstat   db      0
tstat   db      0
bad     db      0

msg_date    db 'DATE ', '$'
msg_dbad    db 'DATE refused', 13, 10, '$'
msg_time    db 'TIME ', '$'
msg_tbad    db 'TIME refused', 13, 10, '$'
msg_usage   db 'usage: SETCLK YYYYMMDDHHMMSS', 13, 10, '$'
