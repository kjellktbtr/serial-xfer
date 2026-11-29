/* xc_fs.c — DOS file/directory services for XC.COM.
 *
 * Everything here maps onto INT 21h through the Watcom DOS library, and keeps
 * the payload semantics of xfercom.asm so host.py sees no difference.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include <dos.h>
#include <i86.h>
#include "xc.h"

rec_t recs[MAX_REC];

/* DOS open modes.  Old-fashioned Watcom constants: a _dos_open() access code
 * has the "sharing" bit (0x80) clear, so sharing mode 0b111 (deny none) is
 * the low nibble 0x2, plus 0x40 for "don't inherit" — 0x42 for read/write,
 * 0x40 for read-only.  A subset of the <fcntl.h> bits also honours the
 * honour=0x8000 binary flag. */
#define DOS_BIN     0x8000      /* honour=1: binary, no Ctrl-Z translation   */
#define MODE_RD     0x40        /* read only, deny none                      */
#define MODE_RW     0x42        /* read/write, deny none                     */

/* --- handle helpers ----------------------------------------------------- */

int fs_open_write(const char *name)
{
    int h = -1;

    if (_dos_open(name, (unsigned)(DOS_BIN | MODE_RW), &h) != 0) {
        /* create + truncate, then reopen for read/write */
        if (_dos_creat(name, _A_NORMAL, &h) != 0)
            return -1;
        _dos_close(h);
        if (_dos_open(name, (unsigned)(DOS_BIN | MODE_RW), &h) != 0)
            return -1;
    }
    return h;
}

int fs_open_read(const char *name)
{
    int h = -1;

    if (_dos_open(name, (unsigned)(DOS_BIN | MODE_RD), &h) != 0)
        return -1;
    return h;
}

int fs_open_rw(const char *name, int create)
{
    int h = -1;

    if (_dos_open(name, (unsigned)(DOS_BIN | MODE_RW), &h) != 0) {
        if (!create)
            return -1;
        if (_dos_creat(name, _A_NORMAL, &h) != 0)
            return -1;
        _dos_close(h);
        if (_dos_open(name, (unsigned)(DOS_BIN | MODE_RW), &h) != 0)
            return -1;
    }
    return h;
}

unsigned fs_read(int h, void *buf, unsigned n)
{
    unsigned got = 0;

    if (n == 0)
        return 0;
    if (_dos_read(h, buf, n, &got) != 0)
        return 0;
    return got;
}

unsigned fs_write(int h, const void *buf, unsigned n)
{
    unsigned put = 0;

    if (n == 0) {
        if (_dos_write(h, buf, 0, &put) != 0)   /* 0-byte write sets EOF      */
            return 0;
        return 0;
    }
    if (_dos_write(h, buf, n, &put) != 0)
        return 0;
    return put;
}

long fs_seek(int h, unsigned long off)
{
    union REGS r;

    r.h.ah = 0x42;
    r.h.al = 0x00;              /* SEEK_SET                                  */
    r.x.bx = h;
    r.x.cx = (unsigned)(off >> 16);
    r.x.dx = (unsigned)(off & 0xFFFFL);
    int86(0x21, &r, &r);
    if (r.x.cflag)
        return -1L;
    return (long)off;
}

void fs_close(int h)
{
    if (h >= 0)
        _dos_close(h);
}

/* --- metadata ----------------------------------------------------------- */

int fs_getftime(int h, unsigned *date, unsigned *time)
{
    return _dos_getftime(h, date, time) == 0 ? 0 : -1;
}

int fs_setftime(int h, unsigned date, unsigned time)
{
    return _dos_setftime(h, date, time) == 0 ? 0 : -1;
}

/* --- directory operations ----------------------------------------------- */

int fs_mkdir(const char *path)
{
    union REGS r;

    r.h.ah = 0x39;
    r.x.dx = (unsigned)path;
    int86(0x21, &r, &r);
    if (!r.x.cflag)
        return 0;
    if (r.x.ax == 5)            /* access denied == already exists           */
        return 0;
    return -1;
}

int fs_rmdir(const char *path)
{
    union REGS r;

    r.h.ah = 0x3A;
    r.x.dx = (unsigned)path;
    int86(0x21, &r, &r);
    return r.x.cflag ? -1 : 0;
}

int fs_delete(const char *path)
{
    union REGS r;

    r.h.ah = 0x41;
    r.x.dx = (unsigned)path;
    int86(0x21, &r, &r);
    return r.x.cflag ? -1 : 0;
}

int fs_rename(const char *oldname, const char *newname)
{
    union REGS r;
    struct SREGS s;

    segread(&s);
    r.h.ah = 0x56;
    r.x.dx = (unsigned)oldname;
    s.es = s.ds;
    r.x.di = (unsigned)newname;
    int86x(0x21, &r, &r, &s);
    return r.x.cflag ? -1 : 0;
}

/* Reset the machine.  The BIOS checks the word at 0040:0072 during POST:
 * 0x1234 means "warm start" (Ctrl-Alt-Del), anything else is a cold start.
 * Setting that word from C and then jumping to the reset vector is exactly what
 * the ROM keyboard handler does.  Never returns. */
/* Far jump to the reset vector.  Watcom's inline assembler rejects a numeric
 * far target, so emit the opcode bytes: EA = JMP far, offset 0, segment FFFF. */
void bios_reset(void);
#pragma aux bios_reset = "db 0xea" "dw 0x0000" "dw 0xffff" modify [ax];

void dos_reboot(unsigned mode)
{
    *(unsigned far *)MK_FP(0x40, 0x72) = (unsigned)mode;
    bios_reset();
}

void dos_reset_disk(void)
{
    union REGS r;

    r.h.ah = 0x0D;
    int86(0x21, &r, &r);
}

/* --- T_LIST: stream ENTRY packets (attr, size, time, date, name) -------- */

void serve_list(const char *spec, unsigned char seq)
{
    struct find_t f;
    unsigned char buf[32];
    unsigned i, n;
    int rc;
    unsigned char *p;

    send_ack(seq, 0, 0);
    /* attr 0x10: include directories.  DOS also reports . and .. for this
     * attribute; host.py skips them, exactly as with XFER.COM. */
    rc = _dos_findfirst(spec, _A_SUBDIR, &f);
    while (rc == 0) {
        p = buf;
        *p++ = (unsigned char)f.attrib;
        *p++ = (unsigned char)(f.size & 0xFF);
        *p++ = (unsigned char)((f.size >> 8) & 0xFF);
        *p++ = (unsigned char)((f.size >> 16) & 0xFF);
        *p++ = (unsigned char)((f.size >> 24) & 0xFF);
        *p++ = (unsigned char)(f.wr_time & 0xFF);
        *p++ = (unsigned char)((f.wr_time >> 8) & 0xFF);
        *p++ = (unsigned char)(f.wr_date & 0xFF);
        *p++ = (unsigned char)((f.wr_date >> 8) & 0xFF);
        for (i = 0; i < 14 && f.name[i]; i++)
            *p++ = (unsigned char)f.name[i];
        n = (unsigned)(p - buf);         /* 9 + name length, no terminator    */
        send_packet_wait(T_ENTRY, 0, buf, n);
        rc = _dos_findnext(&f);
    }
    send_packet_wait(T_CLOSE, 0, 0, 0);
}

/* --- T_GET: stream a file as DATA packets, then CLOSE + CRC-32 ---------- */

void serve_get(const char *name, unsigned char seq)
{
    int h;
    unsigned got, ft_date = 0, ft_time = 0;
    unsigned long crc = 0;
    unsigned char tail[8], dseq = 0;

    send_ack(seq, 0, 0);
    h = fs_open_read(name);
    if (h < 0) {
        /* missing file: CLOSE with crc 0 (host treats it as empty) */
        tail[0] = tail[1] = tail[2] = tail[3] = 0;
        send_packet_wait(T_CLOSE, 0, tail, 4);
        return;
    }
    fs_getftime(h, &ft_date, &ft_time);
    for (;;) {
        got = fs_read(h, fbuf, CHUNK);
        if (got == 0)
            break;
        crc = crc32_upd(crc, fbuf, got);
        if (send_packet_wait(T_DATA, dseq++, fbuf, got) != 0)
            break;              /* host gone: abandon, close file             */
    }
    fs_close(h);
    tail[0] = (unsigned char)(crc >> 24);
    tail[1] = (unsigned char)((crc >> 16) & 0xFF);
    tail[2] = (unsigned char)((crc >> 8) & 0xFF);
    tail[3] = (unsigned char)(crc & 0xFF);
    tail[4] = (unsigned char)(ft_time & 0xFF);
    tail[5] = (unsigned char)((ft_time >> 8) & 0xFF);
    tail[6] = (unsigned char)(ft_date & 0xFF);
    tail[7] = (unsigned char)((ft_date >> 8) & 0xFF);
    send_packet_wait(T_CLOSE, 0, tail, 8);
}
