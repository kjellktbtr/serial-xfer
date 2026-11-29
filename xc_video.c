/* xc_video.c — console output, screen/memory capture and generic streams.
 *
 * "Text screenshot" = the raw bytes of the current text-mode page (character
 * + attribute pairs), streamed to the host which renders it.  A raw
 * segment:offset memory dump covers graphics modes and DOS structures.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include <i86.h>
#include <dos.h>
#include "xc.h"

/* Near buffer -> far pointer into OUR data segment.  In the tiny model a plain
 * cast would use segment 0, which is why every near buffer goes through this. */
unsigned char far *near_far(void *p)
{
    struct SREGS s;

    segread(&s);
    return MK_FP(s.ds, (unsigned)p);
}

/* Console output goes to the screen through the BIOS teletype write (INT 10h
 * AH=0Eh).  INT 29h looked attractive (it is the "fast console" vector) but it
 * does not honour CR/LF the way the DOS console does, so echoing captured
 * command output with it left the screen progressively shifted and printed
 * escape bytes such as "[2J" literally.  Teletype handles CR, LF, BS and BEL
 * the same way the DOS console does, and it is unaffected by redirected
 * handles -- which is exactly what `exec` needs. */
void con_putc(int c)
{
    union REGS r;

    r.h.ah = 0x0E;
    r.h.al = (unsigned char)c;
    r.h.bh = 0;                          /* page 0 */
    r.h.bl = 0x07;                       /* attribute for graphics modes */
    int86(0x10, &r, &r);
}

/* Program output on DOS handle 1 (stdout), so "XC /S > STATUS.TXT" works.
 * con_putc()/INT 10h AH=0Eh is the screen-only path used by the serial commands. */
void out_putc(int c)
{
    union REGS r;

    r.h.ah = 0x02;
    r.h.dl = (char)c;
    r.x.bx = 1;
    int86(0x21, &r, &r);
}

void out_puts(const char *s)
{
    while (*s)
        out_putc(*s++);
}

/* Diagnostics on DOS handle 2 (stderr). */
void err_putc(int c)
{
    union REGS r;

    r.h.ah = 0x02;
    r.h.dl = (char)c;
    r.x.bx = 2;                 /* handle 2 = stderr                        */
    int86(0x21, &r, &r);
}

void err_puts(const char *s)
{
    while (*s)
        err_putc(*s++);
}

void con_puts(const char *s)
{
    while (*s)
        con_putc(*s++);
}

/* Current text page geometry and its base address.
 * 0040:0049 video mode, 0040:004A columns, 0040:004E page offset,
 * 0040:0084 rows-1 (EGA+; absent on very old BIOSes -> 25 rows).
 * Returns a FAR pointer to the page (a near return would lose the segment in
 * the tiny model).  All out-params are near pointers. */
unsigned char far *screen_text_page(unsigned *off_out, unsigned *bytes_out,
                                    unsigned char *cols, unsigned char *rows)
{
    unsigned char far *seg;
    unsigned char mode = *(unsigned char far *)MK_FP(0x40, 0x49);
    unsigned char page_off = *(unsigned char far *)MK_FP(0x40, 0x4E);
    unsigned c = *(unsigned char far *)MK_FP(0x40, 0x4A);
    unsigned r = 25;
    unsigned char rlast = *(unsigned char far *)MK_FP(0x40, 0x84);

    if (c < 20 || c > 132)
        c = 80;
    if (rlast >= 24 && rlast < 100)
        r = rlast + 1;
    seg = (mode == 0x07) ? (unsigned char far *)0xB0000000L
                         : (unsigned char far *)0xB8000000L;
    if (off_out)
        *off_out = (unsigned)page_off;
    if (bytes_out)
        *bytes_out = c * r * 2;
    if (cols)
        *cols = (unsigned char)c;
    if (rows)
        *rows = (unsigned char)r;
    return seg;
}

/* --- stream helper: N bytes as DATA packets, terminated by T_EOF -------- */

int send_stream(unsigned char far *data, unsigned long n, unsigned char *seqp)
{
    unsigned char far *p = data;
    unsigned long done = 0;
    unsigned chunk;

    while (done < n) {
        chunk = (unsigned)((n - done > (unsigned long)CHUNK)
                           ? CHUNK : (n - done));
        if (send_packet_wait_far(T_DATA, (*seqp)++, p, chunk) != 0)
            return -1;
        p += chunk;
        done += chunk;
    }
    return 0;
}

void send_eof(unsigned long total, unsigned status, unsigned char *seqp)
{
    unsigned char b[6];

    b[0] = (unsigned char)(total & 0xFF);
    b[1] = (unsigned char)((total >> 8) & 0xFF);
    b[2] = (unsigned char)((total >> 16) & 0xFF);
    b[3] = (unsigned char)((total >> 24) & 0xFF);
    b[4] = (unsigned char)(status & 0xFF);
    b[5] = (unsigned char)((status >> 8) & 0xFF);
    send_packet_wait(T_EOF, (*seqp)++, b, 6);
}

/* --- T_SCREEN ----------------------------------------------------------- */
/* DATA = mode(1) arg0(2 LE) arg1(2 LE) arg2(2 LE)
 *   mode 0: current text page (rows*cols*2 bytes of char/attr pairs)
 *   mode 1: raw memory dump, arg0=segment arg1=offset arg2=length
 *   mode 2: geometry report only (text)                                  */
void do_screen(const unsigned char *data, unsigned n, unsigned char seq)
{
    unsigned char mode;
    unsigned a0, a1, a2, len = 0;
    unsigned char far *sp;
    unsigned off = 0, bytes = 0;
    unsigned char cols = 80, rows = 25, dseq = 0;
    char rep[32];
    unsigned k;

    send_ack(seq, 0, 0);
    if (n < 7)
        return;
    mode = data[0];
    a0 = (unsigned)data[1] | ((unsigned)data[2] << 8);
    a1 = (unsigned)data[3] | ((unsigned)data[4] << 8);
    a2 = (unsigned)data[5] | ((unsigned)data[6] << 8);

    if (mode == 0) {
        sp = screen_text_page(&off, &bytes, &cols, &rows);
        if (send_stream(sp + off, bytes, &dseq) == 0)
            send_eof(bytes, 0, &dseq);
        return;
    }
    if (mode == 1) {
        len = a2;
        if (len == 0)
            len = 0xFFFF;
        if ((unsigned long)a1 + len > 0x10000UL)
            len = 0x10000U - a1;
        if (send_stream((unsigned char far *)MK_FP(a0, a1), len, &dseq) == 0)
            send_eof(len, 0, &dseq);
        return;
    }
    if (mode == 4) {
        /* Characters only: one byte per cell (the even bytes of the page), so a
         * "did the text land on screen" check costs half the transfer.
         * NOTE: the payload lives in its own buffer -- op[] is the frame
         * builder's workspace inside send_packet_wait(), and aliasing the two
         * corrupts the packet. */
        static unsigned char scr[CHUNK];
        unsigned cells, i;

        sp = screen_text_page(&off, &bytes, &cols, &rows);
        cells = bytes / 2;
        while (cells) {
            unsigned chunk = (cells > (unsigned)CHUNK) ? (unsigned)CHUNK : cells;
            unsigned char far *row = sp + off + ((bytes / 2 - cells) * 2);

            for (i = 0; i < chunk; i++)
                scr[i] = row[i * 2];
            if (send_packet_wait(T_DATA, dseq++, scr, chunk) != 0)
                return;
            cells -= chunk;
            len += chunk;
        }
        send_eof(len, 0, &dseq);
        return;
    }
    /* mode 2: geometry report as text, e.g. "mode 3 80x25" */
    sp = screen_text_page(&off, &bytes, &cols, &rows);
    k = 0;
    rep[k++] = 'm';
    rep[k++] = (char)('0' + (char)(*(unsigned char far *)MK_FP(0x40, 0x49) / 10));
    rep[k++] = (char)('0' + (char)(*(unsigned char far *)MK_FP(0x40, 0x49) % 10));
    rep[k++] = ' ';
    if (cols >= 100) {
        rep[k++] = '1';
        rep[k++] = (char)('0' + (char)((cols - 100) / 10));
        rep[k++] = (char)('0' + (char)((cols - 100) % 10));
    } else {
        rep[k++] = (char)('0' + (char)(cols / 10));
        rep[k++] = (char)('0' + (char)(cols % 10));
    }
    rep[k++] = 'x';
    rep[k++] = (char)('0' + (char)(rows / 10));
    rep[k++] = (char)('0' + (char)(rows % 10));
    send_stream(near_far(rep), k, &dseq);
    send_eof(k, 0, &dseq);
}
