/* xc.c — XC.COM main program: CLI, packet dispatch, banner.
 *
 * The wire protocol and every payload layout are identical to XFER.COM
 * (xfercom.asm) for types 1..16; this agent reports protocol version 2 and
 * adds T_INFO(17), T_EXEC(20), T_SCREEN(21), T_EOF(22), T_TSR(23) and
 * T_SECTOR(24).  See PROTOCOL.md.
 *
 * Usage:  XC [baud [com]]     foreground agent (default COM1 @ 9600 8N1)
 *         XC /R               install resident (driven from INT 1Ch/INT 28h)
 *         XC /U               unload the resident copy
 *         XC /S               report resident status
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include <dos.h>
#include <i86.h>
#include <string.h>
#include <stdlib.h>
#include "xc.h"

#define AGENT_NAME "XC"
#define AGENT_REL  "1.0"

static char namebuf[80];
static char banbuf[96];

/* --- tiny formatting (printf costs ~5 KB of resident code) -------------- */
static char *f_str(char *p, const char *s)
{
    while (*s)
        *p++ = *s++;
    return p;
}

static char *f_uint(char *p, unsigned v)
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

/* copy an ASCIIZ payload out of pk[] into a near buffer */
static char *payload_str(unsigned char *dst, const unsigned char *src, unsigned n)
{
    unsigned i = 0;

    while (i < n && src[i])
        dst[i] = (char)src[i], i++;
    dst[i] = 0;
    return dst;
}

/* --- T_INFO ------------------------------------------------------------- */
void do_info(unsigned char seq)
{
    char *p = banbuf;
    unsigned char dseq = 0;
    static const char lvl[] = "\xFA" "2.1";     /* overwritten below */

    (void)lvl;
    p = f_str(p, AGENT_NAME " " AGENT_REL " COM");
    p = f_uint(p, (unsigned)v_com);
    *p++ = ' ';
    p = f_str(p, v_baudstr);
    p = f_str(p, " baud proto ");
    p = f_uint(p, (unsigned)XC_VERSION);
    p = f_str(p, " DOS ");
    p = f_uint(p, (unsigned)_osmajor);
    *p++ = '.';
    p = f_uint(p, (unsigned)_osminor);
    p = f_str(p, " rc=");
    p = f_str(p, g_resident ? "res" : "fg");
    send_ack(seq, 0, 0);
    if (send_stream(near_far(banbuf), (unsigned long)(p - banbuf), &dseq) == 0)
        send_eof((unsigned long)(p - banbuf), 0, &dseq);
}

/* --- T_TSR --------------------------------------------------------------- */
/* The resident copy must be loaded from the DOS prompt (XC /R); an agent that
 * is already running cannot make itself resident because the host is holding
 * its serial line open, and going resident from inside a dispatch would leave
 * the caller's ACK unsent.  This handler therefore only reports status and can
 * unload a *different* resident copy. */
void do_tsr(const unsigned char *data, unsigned n, unsigned char seq)
{
    unsigned char action = (n >= 1) ? data[0] : 0;
    unsigned char st = 0;
    char buf[96];
    int len;
    unsigned char dseq = 0;
    int rc;

    switch (action) {
    case 1:                                     /* install                  */
        st = 2;                                 /* "run XC /R at the prompt" */
        break;
    case 2:                                     /* uninstall                */
        rc = tsr_remove();
        st = (rc == 0) ? 0 : (unsigned char)(rc == -1 ? 1 : 3);
        break;
    default:                                    /* status                   */
        st = 0;
        break;
    }
    if (action == 0)
        len = tsr_status(buf);
    else if (action == 1)
        len = (int)(f_str(buf, "start XC /R from the DOS prompt to install") - buf);
    else
        len = (int)(f_str(buf, st == 0 ? "unloaded" : "not resident or busy") - buf);
    send_ack(seq, &st, 1);
    if (send_stream(near_far(buf), (unsigned long)len, &dseq) == 0)
        send_eof((unsigned long)len, 0, &dseq);
}

/* --- T_REBOOT ------------------------------------------------------------ */
/* Warm (0) or cold (1) reset on the host's request.  The ACK is sent, the
 * transmitter is drained so it is really gone, and only then does the machine
 * reset -- otherwise the host would see a timeout instead of a clean goodbye. */
void do_reboot(const unsigned char *data, unsigned n, unsigned char seq)
{
    unsigned mode = (n >= 1) ? (data[0] & 1) : 0;

    send_ack(seq, 0, 0);
    uart_flush();
    con_puts(mode ? "XC: cold reboot requested\r\n"
                  : "XC: warm reboot requested\r\n");
    dos_reboot(mode ? 0x0000 : 0x1234);
}

/* --- record table for T_OPEN / T_DATA / T_CLOSE ------------------------- */
static rec_t *cur_rec(void)
{
    int i;

    for (i = MAX_REC - 1; i >= 0; i--)
        if (recs[i].used)
            return &recs[i];
    return 0;
}

static void rec_release(rec_t *r)
{
    if (r) {
        fs_close(r->handle);
        r->used = 0;
    }
}

/* --- packet dispatch ---------------------------------------------------- */
/* Returns 0 to continue, 1 to exit.  pk[] holds the decoded packet. */
int handle_packet(void)
{
    unsigned char type = pk[0];
    unsigned char seq = pk[1];
    unsigned n = v_dlen;
    unsigned char *d = pk + 2;

    switch (type) {
    case T_OPEN: {
        rec_t *r;
        int i;

        payload_str(namebuf, d, n);
        for (i = 0; i < MAX_REC; i++)
            if (!recs[i].used)
                break;
        if (i == MAX_REC) {
            send_ack(seq, 0, 0);
            break;
        }
        r = &recs[i];
        r->handle = fs_open_write(namebuf);
        r->crc = 0;
        r->used = 1;
        send_ack(seq, 0, 0);
        break;
    }
    case T_DATA: {
        rec_t *r = cur_rec();
        unsigned char none = 0;

        if (r && r->handle >= 0) {
            fs_write(r->handle, d, n);
            r->crc = crc32_upd(r->crc, d, n);
            send_ack(seq, 0, 0);
        } else {
            send_ack(seq, &none, 1);
        }
        break;
    }
    case T_CLOSE: {
        rec_t *r = cur_rec();
        unsigned char st = 1;

        if (r) {
            if (n >= 4) {
                unsigned long want = ((unsigned long)d[0] << 24)
                                   | ((unsigned long)d[1] << 16)
                                   | ((unsigned long)d[2] << 8)
                                   | (unsigned long)d[3];
                st = (want == r->crc) ? 0 : 1;
            } else {
                st = 0;
            }
            if (n >= 8 && r->handle >= 0) {
                unsigned t = (unsigned)d[4] | ((unsigned)d[5] << 8);
                unsigned dt = (unsigned)d[6] | ((unsigned)d[7] << 8);
                fs_setftime(r->handle, dt, t);
            }
            rec_release(r);
        }
        send_ack(seq, &st, 1);
        break;
    }
    case T_GET:
        payload_str(namebuf, d, n);
        serve_get(namebuf, seq);
        break;
    case T_LIST:
        payload_str(namebuf, d, n);
        serve_list(namebuf, seq);
        break;
    case T_MKDIR: {
        unsigned char st;

        payload_str(namebuf, d, n);
        st = (unsigned char)(fs_mkdir(namebuf) == 0 ? 0 : 1);
        send_ack(seq, &st, 1);
        break;
    }
    case T_MSG: {
        payload_str(namebuf, d, n);
        con_puts(namebuf);
        con_putc('\r');
        con_putc('\n');
        send_ack(seq, 0, 0);
        break;
    }
    case T_RAW: {
        unsigned i;

        for (i = 0; i < n; i++)
            con_putc(d[i]);
        send_ack(seq, 0, 0);
        break;
    }
    case T_DEL: {
        unsigned char st;

        payload_str(namebuf, d, n);
        st = (unsigned char)(fs_delete(namebuf) == 0 ? 0 : 1);
        send_ack(seq, &st, 1);
        break;
    }
    case T_RMD: {
        unsigned char st;

        payload_str(namebuf, d, n);
        st = (unsigned char)(fs_rmdir(namebuf) == 0 ? 0 : 1);
        send_ack(seq, &st, 1);
        break;
    }
    case T_REN: {
        unsigned char st;
        unsigned i = 0, j;
        char oldname[80];

        payload_str(oldname, d, n);
        while (i < n && d[i])
            i++;
        j = (i < n) ? i + 1 : n;
        payload_str(namebuf, d + j, n - j);
        st = (unsigned char)(fs_rename(oldname, namebuf) == 0 ? 0 : 1);
        send_ack(seq, &st, 1);
        break;
    }
    case T_PREAD: {
        unsigned long off;
        unsigned want, got;
        int h;

        if (n < 6) {
            send_ack(seq, 0, 0);
            break;
        }
        off = (unsigned long)d[0] | ((unsigned long)d[1] << 8)
            | ((unsigned long)d[2] << 16) | ((unsigned long)d[3] << 24);
        want = (unsigned)d[4] | ((unsigned)d[5] << 8);
        payload_str(namebuf, d + 6, n - 6);
        if (want > CHUNK)
            want = CHUNK;
        h = fs_open_read(namebuf);
        if (h < 0) {
            send_ack(seq, 0, 0);
            break;
        }
        fs_seek(h, off);
        got = fs_read(h, fbuf, want);
        fs_close(h);
        send_ack(seq, fbuf, got);
        break;
    }
    case T_PWRITE: {
        unsigned long off;
        unsigned i, bn;
        unsigned char *bytes;
        int h;
        unsigned char st = 1;

        if (n < 6) {
            send_ack(seq, 0, 0);
            break;
        }
        off = (unsigned long)d[0] | ((unsigned long)d[1] << 8)
            | ((unsigned long)d[2] << 16) | ((unsigned long)d[3] << 24);
        i = 4;
        while (i < n && d[i])
            i++;
        payload_str(namebuf, d + 4, n - 4);
        bn = (i < n) ? n - (i + 1) : 0;
        bytes = d + ((i < n) ? i + 1 : n);
        h = fs_open_rw(namebuf, 1);
        if (h >= 0) {
            fs_seek(h, off);
            if (bn == 0)
                fs_write(h, fbuf, 0);           /* truncate at `off`         */
            else
                fs_write(h, bytes, bn);
            fs_close(h);
            st = 0;
        }
        send_ack(seq, &st, 1);
        break;
    }
    case T_VERSION: {
        unsigned char ver = XC_VERSION;

        send_ack(seq, &ver, 1);
        break;
    }
    case T_INFO:
        do_info(seq);
        break;
    case T_EXEC:
        do_exec(d, n, seq);
        break;
    case T_SCREEN:
        do_screen(d, n, seq);
        break;
    case T_SECTOR:
        do_sector(d, n, seq);
        break;
    case T_TSR:
        do_tsr(d, n, seq);
        break;
    case T_REBOOT:
        do_reboot(d, n, seq);
        break;
    case T_QUIT: {
        int i;

        send_ack(seq, 0, 0);
        for (i = 0; i < MAX_REC; i++)
            if (recs[i].used)
                rec_release(&recs[i]);
        return 1;
    }
    default:
        send_ack(seq, 0, 0);
        break;
    }
    return 0;
}

/* --- banner ------------------------------------------------------------- */
void xc_banner(void)
{
    char *p = banbuf;

    p = f_str(p, AGENT_NAME " ready on COM");
    p = f_uint(p, (unsigned)v_com);
    p = f_str(p, " at ");
    p = f_str(p, v_baudstr);
    p = f_str(p, " baud - press Q to quit\r\n");
    *p = 0;
    /* The banner belongs on the DOS screen.  Sending it out COM1 looked like
     * a hang: the operator saw nothing, because the host only ever reads
     * frames and silently discards the stray bytes. */
    con_puts(banbuf);
}

/* --- CLI ---------------------------------------------------------------- */
static char baudstr[8];
const char *v_baudstr = baudstr;

/* Parse "XC [baud [com]]" and the /R /U /S switches.  Returns:
 *   0 = run foreground, 1 = install resident, 2 = unload, 3 = status */
static int parse_args(void)
{
    unsigned char far *tail = MK_FP(_psp, 0x80);
    unsigned char len = *tail;
    int argc = 0;
    char *argv[3];
    unsigned i = 1, a;

    /* split the command tail into at most three words */
    while (i <= len && argc < 3) {
        while (i <= len && (tail[i] == ' ' || tail[i] == 9))
            i++;
        if (i > len)
            break;
        argv[argc++] = (char *)&tail[i];
        while (i <= len && tail[i] != ' ' && tail[i] != 9 && tail[i] != '\r')
            i++;
        tail[i] = 0;
        i++;
    }
    if (argc == 0)
        return 0;

    if (argv[0][0] == '/' || argv[0][0] == '-') {
        char c = argv[0][1];
        if (c == 'r' || c == 'R')
            return 1;
        if (c == 'u' || c == 'U')
            return 2;
        if (c == 's' || c == 'S')
            return 3;
        return 0;
    }

    /* baud rate: any N with 115200 % N == 0, 2..115200 */
    {
        unsigned long baud = 0;
        for (i = 0; argv[0][i] >= '0' && argv[0][i] <= '9'; i++)
            baud = baud * 10 + (unsigned long)(argv[0][i] - '0');
        if (baud >= 2 && baud <= 115200 && (115200UL % baud) == 0) {
            /* keep the digits for the banner */
            for (a = 0; argv[0][a] && a < 7; a++)
                baudstr[a] = argv[0][a];
            baudstr[a] = 0;
            v_div = (unsigned)(115200UL / baud);
        }
    }
    if (argc >= 2) {
        unsigned c = 0;
        for (i = 0; argv[1][i] >= '0' && argv[1][i] <= '9'; i++)
            c = c * 10 + (unsigned)(argv[1][i] - '0');
        if (c >= 1 && c <= 4) {
            static const unsigned tbl[4] = { 0x3F8, 0x2F8, 0x3E8, 0x2E8 };
            v_com = (int)c;
            v_base = tbl[c - 1];
        }
    }
    return 0;
}

int main(void)
{
    int mode;

    v_baudstr = baudstr;
    baudstr[0] = '9';
    baudstr[1] = '6';
    baudstr[2] = '0';
    baudstr[3] = '0';
    baudstr[4] = 0;

    mode = parse_args();

    if (mode == 3) {                            /* /S: status              */
        char buf[96];
        int len = tsr_status(buf);
        unsigned i;
        for (i = 0; i < (unsigned)len; i++)
            out_putc(buf[i]);
        out_puts("\r\n");
        return 0;
    }
    if (mode == 2) {                            /* /U: unload              */
        int rc = tsr_remove();
        out_puts(rc == 0 ? "XC unloaded\r\n" : "XC not resident (or busy)\r\n");
        return 0;
    }
    if (mode == 1) {                            /* /R: go resident         */
#ifndef XC_EXPERIMENTAL_TSR
        /* Resident mode is not supported in v1: the Watcom tiny-model
         * _interrupt prologue loads DS with segment 0 for a .COM, so a timer
         * hook cannot be written in C with this toolchain.  Refuse instead of
         * wedging the machine.  See docs/wiki/xc-tsr.md. */
        err_puts("XC: resident mode is not supported in this build.\r\n");
        err_puts("    run XC (foreground) from the DOS prompt instead.\r\n");
        err_puts("    see docs/wiki/xc-tsr.md for the reason.\r\n");
        return 1;
#else
        if (tsr_install() != 0) {
            con_puts("XC already resident\r\n");
            return 0;
        }
        uart_init();
        con_puts("XC resident (EXPERIMENTAL - may wedge the machine)\r\n");
        tsr_go_resident();
        return 0;                               /* not reached             */
#endif
    }

    /* foreground agent */
    uart_init();
    memset(recs, 0, sizeof(recs));
    xc_banner();
    for (;;) {
        int len = read_frame();

        if (len < 0)                            /* Q pressed                  */
            break;
        if (len < 4)
            continue;
        v_type = pk[0];
        v_seq = pk[1];
        v_dlen = (unsigned)len - 4;
        {
            unsigned got = ((unsigned)pk[len - 2] << 8) | pk[len - 1];
            unsigned calc = crc16(pk, (unsigned)len - 2);
            if (got != calc) {
                send_nak(v_seq);
                continue;
            }
        }
        if (handle_packet())
            break;
    }
    {
        int i;

        for (i = 0; i < MAX_REC; i++)
            if (recs[i].used)
                rec_release(&recs[i]);
    }
    con_puts("XC: stopped\r\n");
    return 0;
}
