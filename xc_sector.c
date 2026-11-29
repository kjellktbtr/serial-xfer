/* xc_sector.c — absolute disk reads for imaging a floppy over the cable.
 *
 * One request = one 512-byte sector: ACK(status), the 512 bytes as DATA
 * packets, terminated by T_EOF.  INT 25h is used with the "do not update the
 * FAT" bit (AL bit 7) so imaging a live disk is safe.
 *
 * INT 25h cannot be called through int86()/int86x(): it returns with the
 * caller's flags still on the stack (DOS's handler ends in RETF), so a C
 * library call leaves SP 2 bytes off and every later call misbehaves.  The
 * call is therefore made from a #pragma aux blob that pops that word, and the
 * disk system is reset (INT 13h AH=00) afterwards because INT 25h also
 * returns with interrupts disabled.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include <dos.h>
#include <i86.h>
#include "xc.h"

static unsigned char secbuf[512];
static unsigned char far *secfar;

/* DOS absolute disk read.  drive|0x80 in AL, DS:BX = buffer, CX = sector
 * count, DX = first logical sector.  Returns the error code (0 = OK). */
unsigned abs_read(unsigned char drive, unsigned buf, unsigned count,
                  unsigned first);
#pragma aux abs_read = \
    "int 0x25"                  \
    "pop cx"     /* discard the FLAGS word DOS leaves on the stack -- */ \
                 /* into CX, never AX: AX carries the error code      */ \
    parm [al] [bx] [cx] [dx]    \
    value [ax]                  \
    modify [bx cx];

static void disk_reset(unsigned char drive)
{
    union REGS r;

    r.h.ah = 0x00;                      /* INT 13h: reset disk system       */
    r.h.dl = drive;
    int86(0x13, &r, &r);
}

void do_sector(const unsigned char *data, unsigned n, unsigned char seq)
{
    unsigned drive;
    unsigned long first;
    unsigned count;
    unsigned status;
    unsigned char dseq = 0;
    unsigned char st[1];
    struct SREGS s;

    if (n < 7) {
        send_ack(seq, 0, 0);
        return;
    }
    drive = data[0] & 0x03;             /* 0 = A:                           */
    first = (unsigned long)data[2]
          | ((unsigned long)data[3] << 8)
          | ((unsigned long)data[4] << 16)
          | ((unsigned long)data[5] << 24);
    count = data[6];
    if (count == 0)
        count = 1;
    if (count > 1)
        count = 1;                      /* one sector per request in v2.0   */

    segread(&s);
    secfar = MK_FP(s.ds, (unsigned)secbuf);
    /* AL bit 7 asks DOS not to update the FAT for this read.  DOSBox-X's DOS
     * rejects that form ("general failure"), so try it first and fall back to
     * the plain drive number -- the FAT is only modified for sector-count or
     * media changes, which a plain read of an imaged disk never does. */
    status = abs_read((unsigned char)(drive | 0x80), (unsigned)secbuf,
                      count, (unsigned)(first & 0xFFFFUL));
    if (status != 0)
        status = abs_read((unsigned char)drive, (unsigned)secbuf,
                          count, (unsigned)(first & 0xFFFFUL));
    disk_reset((unsigned char)drive);

    st[0] = (unsigned char)(status & 0xFF);
    send_ack(seq, st, 1);
    if (status != 0)
        return;

    if (send_stream(secfar, 512UL, &dseq) != 0)
        return;
    send_eof(512, 0, &dseq);
}
