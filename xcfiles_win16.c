/* xcfiles_win16.c — the file seam for Windows 3.x, on DOS INT 21h.
 *
 * Every call here is a DOS interrupt routed through Windows' DOS box, exactly
 * as XC.COM does it (see xc_fs.c).  That is the only file API a Win16 program
 * has: there is no CreateFile in Win16, and the Win16 "file" functions in
 * KERNEL are a thin layer over these same DOS calls.
 *
 * The open mode matters.  0x8000 is Watcom's "honour=1" flag, which makes DOS
 * treat the handle as binary (no CRLF translation, no Ctrl-Z EOF); the low
 * nibble is the sharing/access code, 0x42 = read/write deny-none.  Without the
 * binary bit every text file downloaded through this agent would come back with
 * its CRs stripped -- that bug is documented in xc_exec.c.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <dos.h>
#include <direct.h>
#include <io.h>
#include <stdio.h>
#include <string.h>
#include "xcfiles.h"

#define DOS_BIN 0x8000              /* binary, no Ctrl-Z translation          */
#define MODE_RD 0x40                /* read only, deny none                   */
#define MODE_RW 0x42                /* read/write, deny none                  */

/* One directory cursor.  DOS has exactly one search state per process, so a
 * single static is honest as well as sufficient: the agent lists one directory
 * at a time (the listing state machine in winx.c guarantees it). */
static struct find_t v_find;
static int           v_dir_open;
static char          v_spec[80];

/* --- handles ------------------------------------------------------------ */

int fx_open_read(const char *name)
{
    int h = -1;

    if (_dos_open(name, DOS_BIN | MODE_RD, &h) != 0)
        return -1;
    return h;
}

int fx_open_write(const char *name)
{
    int h = -1;

    if (_dos_open(name, DOS_BIN | MODE_RW, &h) != 0) {
        if (_dos_creat(name, _A_NORMAL, &h) != 0)
            return -1;
        _dos_close(h);
        if (_dos_open(name, DOS_BIN | MODE_RW, &h) != 0)
            return -1;
    } else {
        /* the file existed: empty it */
        fx_truncate(h, 0);
    }
    return h;
}

int fx_open_rw(const char *name, int create)
{
    int h = -1;

    if (_dos_open(name, DOS_BIN | MODE_RW, &h) != 0) {
        if (!create)
            return -1;
        if (_dos_creat(name, _A_NORMAL, &h) != 0)
            return -1;
        _dos_close(h);
        if (_dos_open(name, DOS_BIN | MODE_RW, &h) != 0)
            return -1;
    }
    return h;
}

unsigned fx_read(int h, void *buf, unsigned n)
{
    unsigned got = 0;

    if (h < 0 || n == 0)
        return 0;
    if (_dos_read(h, buf, n, &got) != 0)
        return 0;
    return got;
}

unsigned fx_write(int h, const void *buf, unsigned n)
{
    unsigned put = 0;

    if (h < 0)
        return 0;
    if (_dos_write(h, buf, n, &put) != 0)
        return 0;
    return put;
}

long fx_seek(int h, unsigned long off)
{
    if (h < 0)
        return -1L;
    if (_lseek(h, (long)off, SEEK_SET) == -1L)
        return -1L;
    return (long)off;
}

void fx_close(int h)
{
    if (h >= 0)
        _dos_close(h);
}

int fx_truncate(int h, unsigned long off)
{
    static char dummy;

    if (h < 0)
        return -1;
    if (fx_seek(h, off) < 0)
        return -1;
    /* A zero-length write at the current position sets EOF there.  This is the
     * DOS idiom (and the reason host.py's create_empty() sends an empty
     * T_PWRITE): INT 21h AH=40h with CX=0 truncates at the file pointer. */
    if (fx_write(h, &dummy, 0) != 0)
        return -1;
    return 0;
}

/* --- directories and names ---------------------------------------------- */

int fx_chdir(const char *path)
{
    return (chdir(path) == 0) ? 0 : -1;
}

int fx_mkdir(const char *path)
{
    return (mkdir(path) == 0) ? 0 : -1;
}

int fx_rmdir(const char *path)
{
    return (rmdir(path) == 0) ? 0 : -1;
}

int fx_delete(const char *path)
{
    return (remove(path) == 0) ? 0 : -1;
}

int fx_rename(const char *oldname, const char *newname)
{
    return (rename(oldname, newname) == 0) ? 0 : -1;
}

/* --- timestamps --------------------------------------------------------- */

int fx_getftime(int h, unsigned *date, unsigned *time)
{
    if (h < 0)
        return -1;
    return (_dos_getftime(h, date, time) == 0) ? 0 : -1;
}

int fx_setftime(int h, unsigned date, unsigned time)
{
    if (h < 0)
        return -1;
    return (_dos_setftime(h, date, time) == 0) ? 0 : -1;
}

/* --- directory cursor ---------------------------------------------------- */

int fx_dir_open(const char *spec)
{
    unsigned i;

    fx_dir_close();
    for (i = 0; i + 1 < sizeof v_spec && spec[i]; i++)
        v_spec[i] = spec[i];
    v_spec[i] = 0;
    if (_dos_findfirst(v_spec, _A_SUBDIR, &v_find) != 0)
        return -1;
    v_dir_open = 1;
    return 0;
}

int fx_dir_next(fxent_t *ent)
{
    unsigned i;

    if (!v_dir_open)
        return 0;
    ent->attr  = (unsigned char)v_find.attrib;
    ent->size  = (unsigned long)v_find.size;
    ent->dtime = (unsigned)v_find.wr_time;
    ent->ddate = (unsigned)v_find.wr_date;
    for (i = 0; i < 12 && v_find.name[i]; i++)
        ent->name[i] = v_find.name[i];
    ent->name[i] = 0;
    if (_dos_findnext(&v_find) != 0)
        fx_dir_close();                     /* no more: release immediately  */
    return 1;
}

void fx_dir_close(void)
{
    if (v_dir_open) {
        _dos_findclose(&v_find);
        v_dir_open = 0;
    }
}

/* --- the machine's clock -------------------------------------------------
 *
 * Win16 has no SetCurrentTime(): win16.h declares GetCurrentTime() and nothing
 * that sets it.  DOS has both, and this file already talks to DOS for every
 * file call, so the clock uses the same door:
 *
 *   INT 21h AH=2Bh  set date   CX=year  DH=month  DL=day   -> AL=0 ok, 0FFh bad
 *   INT 21h AH=2Dh  set time   CH=hour  CL=min   DH=sec   -> AL=0 ok, 0FFh bad
 *
 * Watcom's _dos_setdate()/_dos_settime() wrap those and return the DOS error
 * code, and their structs take the fields in decimal (year 1980..2099), so the
 * translation from the wire's decimal bytes is direct.  DOS rejects an
 * impossible date (02-30) and leaves the clock alone, which is the behaviour a
 * caller wants -- the agent passes the refusal back instead of pretending.
 */
int fx_setclock(unsigned year, unsigned month, unsigned day,
                unsigned hour, unsigned minute, unsigned second)
{
    struct dosdate_t d;
    struct dostime_t t;
    int st = 0;

    d.year      = (unsigned short)year;     /* a 16-bit field, 1980..2099     */
    d.month     = (unsigned char)month;
    d.day       = (unsigned char)day;
    d.dayofweek = 0;                        /* DOS recomputes this            */
    if (year < 1980 || year > 2099 || _dos_setdate(&d) != 0)
        st |= 1;

    t.hour = (unsigned char)hour;
    t.minute = (unsigned char)minute;
    t.second = (unsigned char)second;
    t.hsecond = 0;
    if (_dos_settime(&t) != 0)
        st |= 2;
    return st;
}
