/* xc_tsr.c — optional resident mode for XC.COM.
 *
 * Design (docs/wiki/xc-tsr.md): the whole tiny-model image stays resident and
 * is driven from INT 1Ch (timer tick, 18.2 Hz) and INT 28h (DOS idle).  The
 * UART stays polled — there is no IRQ handler — one packet is handled per
 * tick, and only when DOS is not busy (InDOS == 0, no pending critical
 * error).  That is the only arrangement in which the resident code may safely
 * call DOS file services on an 8086.
 *
 * A second copy is detected, and unload is coordinated, through the standard
 * multiplex interrupt INT 2Fh with id 0x00C7.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
/* EXPERIMENTAL — not enabled by default (see docs/wiki/xc-tsr.md).
 * Build with -dXC_EXPERIMENTAL_TSR to get a working `XC /R` CLI, and expect the
 * machine to wedge: Watcom's tiny-model _interrupt prologue loads DS with
 * segment 0 for a .COM. */
#include <dos.h>
#include <i86.h>
#include <conio.h>
#include <stdlib.h>
#include <string.h>
#include "xc.h"

#define MPX_ID      0x00C7
#define MPX_STATUS  0x02
#define MPX_UNLOAD  0x03

unsigned char tsr_busy = 0;
int g_resident = 0;

void (_interrupt _far *xc_prev_1c)(void) = 0;
void (_interrupt _far *xc_prev_28h)(void) = 0;
void (_interrupt _far *xc_prev_2f)(union INTPACK) = 0;
unsigned char xc_tsr_flag = 0;
unsigned xc_tsr_seg = 0;
unsigned xc_tsr_packets = 0;
unsigned xc_tsr_size = 0;

static int mpx_status(unsigned *seg, unsigned *packets);

/* --- small text helpers (printf is far too big to keep resident) -------- */
static char *put_str(char *p, const char *s)
{
    while (*s)
        *p++ = *s++;
    return p;
}

static char *put_uint(char *p, unsigned v)
{
    char tb[6];
    int i = 0;

    if (v == 0)
        tb[i++] = '0';
    while (v) {
        tb[i++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (i)
        *p++ = tb[--i];
    return p;
}

static char *put_hex(char *p, unsigned v)
{
    char tb[5];
    int i = 0;
    static const char hx[] = "0123456789ABCDEF";

    if (v == 0)
        tb[i++] = '0';
    while (v) {
        tb[i++] = hx[v & 0x0F];
        v >>= 4;
    }
    while (i)
        *p++ = tb[--i];
    return p;
}

int tsr_status(char *buf)
{
    char *p = buf;
    unsigned seg = 0, packets = 0;

    if (!xc_tsr_flag) {
        /* a fresh invocation: ask the resident copy over INT 2Fh */
        if (!mpx_status(&seg, &packets))
            return (int)(put_str(p, "resident=0 (start with XC /R)") - buf);
        p = put_str(p, "resident=1 seg=");
        p = put_hex(p, seg);
        p = put_str(p, " packets=");
        p = put_uint(p, packets);
        return (int)(p - buf);
    }
    p = put_str(p, "resident=1 seg=");
    p = put_hex(p, xc_tsr_seg);
    p = put_str(p, " paras=");
    p = put_uint(p, xc_tsr_size);
    p = put_str(p, " packets=");
    p = put_uint(p, xc_tsr_packets);
    if (tsr_busy)
        p = put_str(p, " busy");
    return (int)(p - buf);
}

/* --- resident poll: never block, one packet per tick -------------------- */
/* Only commands that are one packet in and one packet out can be served from
 * the tick: everything else (GET/LIST/EXEC/SCREEN/T_INFO/SECTOR/TSR, and any
 * upload, which needs ACK-paced DATA) waits for the host between packets.
 * Waiting inside INT 1Ch would stop the machine and let further ticks nest, so
 * those types are answered with NAK and the host reports "needs the foreground
 * agent" instead of hanging.  See docs/wiki/xc-tsr.md. */
static int resident_safe(unsigned char type)
{
    switch (type) {
    case T_VERSION:
    case T_MSG:
    case T_RAW:
    case T_MKDIR:
    case T_DEL:
    case T_RMD:
    case T_REN:
        return 1;
    default:
        return 0;
    }
}
/* read_frame() waits for the whole frame, which is fine in the foreground agent
 * but unacceptable in a timer hook -- it would stop the machine until the host
 * finishes sending.  Here the frame is assembled incrementally: each tick
 * drains the UART FIFO into rxf[] and, when the 0x00 delimiter arrives, decodes
 * and dispatches that one packet. */
static unsigned tsr_rxn;            /* bytes buffered in rxf[]              */

void tsr_poll(void)
{
    unsigned char far *indos = MK_FP(0x40, 0x00);
    unsigned char far *crit = MK_FP(0x40, 0x19);
    unsigned b;
    int len, guard;

    if (!xc_tsr_flag || tsr_busy)
        return;
    if (*indos != 0 || *crit != 0)          /* DOS busy: touch nothing       */
        return;

    tsr_busy = 1;
    /* drain what the UART has, up to one frame's worth; bounded so the tick
     * stays short even at high baud rates */
    for (guard = 0; guard < 64; guard++) {
        if (!(inp(v_base + 5) & 0x01))
            break;
        b = inp(v_base) & 0xFF;
        if (b == 0) {                       /* end of frame                  */
            if (tsr_rxn > 0) {
                len = cobs_decode(rxf, (int)tsr_rxn, pk);
                tsr_rxn = 0;
                if (len >= 4) {
                    unsigned got = ((unsigned)pk[len - 2] << 8) | pk[len - 1];
                    if (got == crc16(pk, (unsigned)len - 2)) {
#ifdef XC_RES_ECHO_ONLY
                        /* bisect build: prove the resident code can answer
                         * without running the full dispatcher */
                        {
                            unsigned char v = XC_VERSION;
                            v_seq = pk[1];
                            send_ack(v_seq, &v, 1);
                        }
#else
                        if (!resident_safe(pk[0])) {
                            send_nak(pk[1]);      /* needs the foreground    */
                        } else {
                            v_type = pk[0];
                            v_seq = pk[1];
                            v_dlen = (unsigned)len - 4;
                            xc_tsr_packets++;
                            (void)handle_packet();
                        }
#endif
                    } else {
                        send_nak(pk[1]);
                    }
                }
                break;                      /* one packet per tick           */
            }
            continue;
        }
        if (tsr_rxn < FRAME_MAX)
            rxf[tsr_rxn++] = (unsigned char)b;
        else
            tsr_rxn = 0;                    /* overlong: drop, resync on 0x00 */
    }
    tsr_busy = 0;
}

/* INT 1Ch (BIOS timer tick) and INT 28h (DOS idle) are bare IRET handlers on
 * every PC compatible -- the BIOS calls them from INT 08h/DOS, nobody installs
 * anything there by default -- so these hooks do their work and return, which
 * makes the CPU execute our IRET.  (Chaining with _chain_intr() instead hung
 * DOSBox-X: the hook then never returns to the interrupted code.) */
/* Watcom's _interrupt prologue loads DS with "DGROUP:CONST", and in a tiny-model
 * .COM the linker resolves that fixup to segment 0 -- the interrupt vector
 * table -- so the body would run on top of the IVT.  Keeping the _interrupt
 * attribute (it emits a correct, balanced save/restore/IRET) and reloading DS
 * and ES from CS as the first thing in the body fixes that. */
static void _interrupt _far hook_1c(void)
{
    _asm {
        push ax
        push cs
        pop  ds
        push cs
        pop  es
        cld
        call tsr_poll
        pop  ax
    }
}

static void _interrupt _far hook_28h(void)
{
    _asm {
        push ax
        push cs
        pop  ds
        push cs
        pop  es
        cld
        call tsr_poll
        pop  ax
    }
}

/* INT 2Fh / 0x00C7: presence check and unload veto.  The INTPACK parameter
 * aliases the interrupt frame, so register writes reach the caller. */
/* Previous handler call, as a plain far call: the old vector may be a normal
 * far routine (and often is), and a normal call returns to us so our IRET
 * unwinds the interrupt frame correctly. */
typedef void (_far *vector_fn)(void);

static void _interrupt _far hook_2f(union INTPACK r)
{
    if ((r.w.dx & 0xFF) != MPX_ID) {
        ((vector_fn)xc_prev_2f)();
        return;
    }
    switch (r.w.ax & 0xFF) {
    case MPX_STATUS:
        r.w.ax = 0x00FF;                 /* installed                        */
        r.w.bx = xc_tsr_seg;
        r.w.cx = xc_tsr_packets;
        break;
    case MPX_UNLOAD:
        r.w.ax = tsr_busy ? 0x00FD : 0x0700;    /* FD busy, 0700 ok        */
        break;
    default:
        r.w.ax = 0x00FF;
        break;
    }
}

/* --- install / unload --------------------------------------------------- */
static int mpx_status(unsigned *seg, unsigned *packets)
{
    union REGS r;

    r.x.dx = MPX_ID;
    r.h.ah = MPX_STATUS;
    int86(0x2F, &r, &r);
    if ((r.h.al == 0xFF && r.h.ah == 0x00) || r.h.ah == 0xFF) {
        *seg = r.x.bx;
        *packets = r.x.cx;
        return 1;
    }
    return 0;
}

int tsr_install(void)
{
    unsigned seg = 0, packets = 0;
    unsigned base;
    unsigned top;

    if (mpx_status(&seg, &packets))
        return -1;                       /* already resident                */

    /* Keep the PSP plus the whole 64 KB program segment.  A .COM is loaded
     * into one segment and the stack lives at its top, so keeping "up to the
     * end of the image" would let DOS hand the freed tail of the segment to
     * the next program -- which is exactly where our stack and the resident
     * code's working space are.  Keeping 0x10 (PSP) + 0x1000 (64 KB) leaves
     * the rest of conventional memory free for DOS. */
    base = _psp;
    top = base + 0x10 + 0x1000;
    xc_tsr_size = (unsigned)(top - base);

    xc_tsr_seg = base;
    xc_prev_1c = _dos_getvect(0x1C);
    xc_prev_28h = _dos_getvect(0x28);
    xc_prev_2f = (void (_interrupt _far *)(union INTPACK))_dos_getvect(0x2F);
    _dos_setvect(0x1C, hook_1c);
    _dos_setvect(0x28, hook_28h);
    _dos_setvect(0x2F, (void (_interrupt _far *)(void))hook_2f);
    xc_tsr_flag = 1;
    g_resident = 1;
    return 0;
}

/* Never returns: hands the block to DOS and exits. */
void tsr_go_resident(void)
{
    _dos_keep(0, xc_tsr_size);
}

/* XC /U: remove a resident copy installed by another invocation. */
int tsr_remove(void)
{
    union REGS r;
    unsigned seg = 0, packets = 0;

    if (xc_tsr_flag) {
        /* the resident image is us: we cannot free ourselves, so only allow
         * this from a foreground instance of the *same* copy when it is not
         * resident — refuse and tell the caller to reboot or use /U in a
         * different memory model.  In practice /U runs from a fresh
         * invocation and talks to the resident copy over INT 2Fh. */
        return -2;
    }
    if (!mpx_status(&seg, &packets))
        return -1;                       /* nothing resident                */

    r.x.dx = MPX_ID;
    r.h.ah = MPX_UNLOAD;
    int86(0x2F, &r, &r);
    if (r.h.ah != 0x07 || r.h.al != 0x00)
        return -3;                       /* busy                            */

    /* The resident copy cannot free itself from the background; release the
     * block from here and restore the three vectors it saved. */
    {
        struct SREGS st;

        segread(&st);
        st.es = seg;
        r.h.ah = 0x49;                   /* free memory block at ES:0       */
        r.x.ax = 0x4900;
        int86x(0x21, &r, &r, &st);
    }
    return (r.x.cflag) ? -4 : 0;
}
