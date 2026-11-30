/* Do the Win16 serial APIs reach the wire?
 *
 * Run this from Windows (WIN COMTEST.EXE), not from DOS: it is a Windows NE
 * binary, so DOS just prints "This program requires Microsoft Windows".
 * It works from AUTOEXEC.BAT; results land in C:\COMTEST.TXT.
 *
 * Win16 has no CreateFile and no WRITE_PORT_UCHAR (both are Win32), so the
 * candidates a Windows 3.x app actually has are:
 *
 *   OpenFile("COM1") + _lwrite   - the Win16 file API
 *   OpenComm/WriteComm/ReadComm  - the COMM.DRV API
 *
 * Strings are built by hand, not with wsprintf: in this large-model build a
 * near literal handed to a far-pointer API reads the wrong segment, which is
 * how a first version of this test managed to write no file at all.  The idiom
 * below (put_str() into a file-scope buffer, _lcreat/_lwrite) is the one
 * WINX.EXE uses successfully for SHOT.RLE and WINX.DAT.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include <windows.h>
#include <io.h>

static char buf[256];
static char tmp[16];

static char *put_str(char *p, const char *s)
{
    while (*s)
        *p++ = *s++;
    return p;
}

static char *put_dec(char *p, int v)
{
    char *t = tmp;
    unsigned n = 0;

    if (v < 0) { *p++ = '-'; v = -v; }
    do { *t++ = (char)('0' + v % 10); v /= 10; n++; } while (v);
    while (n--)
        *p++ = *--t;
    return p;
}

static char *put_hex4(char *p, unsigned v)
{
    static const char hex[] = "0123456789ABCDEF";
    int i;

    for (i = 12; i >= 0; i -= 4)
        *p++ = hex[(v >> i) & 0xF];
    return p;
}

/* Append one line to COMTEST.TXT, closing it each time so a hang cannot lose
 * evidence. */
static void say(const char *label, int value)
{
    char *p = buf;
    int   fh;

    p = put_str(p, label);
    p = put_dec(p, value);
    p = put_str(p, "\r\n");
    *p = 0;

    fh = _lcreat("C:\\COMTEST.TXT", 0);
    if (fh < 0)
        return;
    _lwrite(fh, buf, (unsigned)(p - buf));
    _lclose(fh);
}

int PASCAL WinMain(HINSTANCE h, HINSTANCE p, LPSTR c, int n)
{
    OFSTRUCT of;
    HFILE    fh;
    int      id, got;

    (void)h; (void)p; (void)c; (void)n;

    say("WinFlags=", (int)GetWinFlags());
    say("WinVer=", (int)GetVersion());

    /* --- 1. OpenFile("COM1") ------------------------------------------- */
    fh = OpenFile("COM1", &of, OF_READWRITE);
    say("OpenFile COM1 ->", (int)fh);
    say("HFILE_ERROR ->", (int)HFILE_ERROR);
    if (fh != HFILE_ERROR) {
        got = _lwrite(fh, "HELLO", 5);
        say("  _lwrite 5 ->", got);
        _lclose(fh);
        say("  closed, no _lread (it blocks)", 0);
    }

    /* --- 2. OpenComm / WriteComm --------------------------------------- */
    id = OpenComm("COM1", 1024, 1024);
    say("OpenComm COM1 ->", id);
    if (id >= 0) {
        got = WriteComm(id, "PING\r\n", 6);
        say("  WriteComm 6 ->", got);
        got = ReadComm(id, buf, 1);
        say("  ReadComm ->", got);
        CloseComm(id);
        say("  CloseComm ok", 0);
    }

    say("done", 0);
    return 0;
}
