/* xcfiles_win32.c — the file seam for the Win32 build (Wine, Win32s, NT, 9x).
 *
 * The same surface as xcfiles_win16.c, implemented with the Win32 handle API:
 * CreateFileA/ReadFile/WriteFile/SetFilePointer/SetEndOfFile/CloseHandle,
 * CreateDirectoryA/RemoveDirectoryA/DeleteFileA/MoveFileA and
 * FindFirstFileA/FindNextFileA/FindClose.
 *
 * WHY NOT `_lopen`/`_lwrite`
 * -------------------------
 * MinGW does declare the old Win16-era file calls (_lopen, _lcreat, _lread,
 * _lwrite, _llseek in winbase.h) and they would map almost one-to-one onto
 * xcfiles_win16.c.  They are avoided on purpose: they are 16-bit heritage
 * calls with a 16-bit read/write limit and an HFILE (not a HANDLE) type, and
 * under Wine they go through a different code path than CreateFile.  The plain
 * Win32 calls are what Wine's own tests exercise, so that is what this build
 * uses -- and, being 32-bit, they have no size ceiling worth worrying about.
 *
 * HANDLES
 * -------
 * The shared code (winx.c) speaks `int` handles, because that is what DOS uses.
 * A Windows HANDLE is a pointer, so this file keeps a small fixed table and
 * hands out indices.  Eight open files is far more than the agent needs (it
 * holds at most MAX_REC=4 uploads, one download and one listing at a time);
 * running out returns -1, which every caller already treats as "open failed".
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <windows.h>
#include "xcfiles.h"

#define FX_MAX 8

static HANDLE v_h[FX_MAX];
static int    v_used[FX_MAX];

/* One directory search.  Like the DOS build, a single cursor is enough: the
 * listing state machine lists one directory at a time. */
static HANDLE         v_find = INVALID_HANDLE_VALUE;
static WIN32_FIND_DATAA v_fd;
static int            v_find_pending;

/* --- handle table -------------------------------------------------------- */

static int slot_for(HANDLE h)
{
    int i;

    for (i = 0; i < FX_MAX; i++) {
        if (!v_used[i]) {
            v_used[i] = 1;
            v_h[i] = h;
            return i;
        }
    }
    CloseHandle(h);
    return -1;
}

static HANDLE handle_of(int h)
{
    if (h < 0 || h >= FX_MAX || !v_used[h])
        return INVALID_HANDLE_VALUE;
    return v_h[h];
}

/* --- opens --------------------------------------------------------------- */

int fx_open_read(const char *name)
{
    HANDLE h = CreateFileA(name, GENERIC_READ, FILE_SHARE_READ |
                           FILE_SHARE_WRITE, 0, OPEN_EXISTING, 0, 0);

    if (h == INVALID_HANDLE_VALUE)
        return -1;
    return slot_for(h);
}

int fx_open_write(const char *name)
{
    /* CREATE_ALWAYS truncates an existing file, which is exactly T_OPEN. */
    HANDLE h = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, 0,
                           CREATE_ALWAYS, 0, 0);

    if (h == INVALID_HANDLE_VALUE)
        return -1;
    return slot_for(h);
}

int fx_open_rw(const char *name, int create)
{
    HANDLE h = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, 0,
                           create ? OPEN_ALWAYS : OPEN_EXISTING, 0, 0);

    if (h == INVALID_HANDLE_VALUE)
        return -1;
    return slot_for(h);
}

/* --- I/O ----------------------------------------------------------------- */

unsigned fx_read(int h, void *buf, unsigned n)
{
    HANDLE f = handle_of(h);
    DWORD  got = 0;

    if (f == INVALID_HANDLE_VALUE || n == 0)
        return 0;
    if (!ReadFile(f, buf, (DWORD)n, &got, 0))
        return 0;
    return (unsigned)got;
}

unsigned fx_write(int h, const void *buf, unsigned n)
{
    HANDLE f = handle_of(h);
    DWORD  put = 0;

    if (f == INVALID_HANDLE_VALUE)
        return 0;
    if (n == 0)
        return 0;
    if (!WriteFile(f, buf, (DWORD)n, &put, 0))
        return 0;
    return (unsigned)put;
}

long fx_seek(int h, unsigned long off)
{
    HANDLE f = handle_of(h);
    DWORD  r;

    if (f == INVALID_HANDLE_VALUE)
        return -1L;
    r = SetFilePointer(f, (LONG)off, 0, FILE_BEGIN);
    if (r == INVALID_SET_FILE_POINTER && GetLastError() != 0)
        return -1L;
    return (long)off;
}

void fx_close(int h)
{
    if (h >= 0 && h < FX_MAX && v_used[h]) {
        CloseHandle(v_h[h]);
        v_h[h] = INVALID_HANDLE_VALUE;
        v_used[h] = 0;
    }
}

int fx_truncate(int h, unsigned long off)
{
    HANDLE f = handle_of(h);

    if (f == INVALID_HANDLE_VALUE)
        return -1;
    if (fx_seek(h, off) < 0)
        return -1;
    /* DOS truncates with a zero-length write at the file pointer; Win32 has a
     * call for it, so the emulation is explicit rather than a shared trick. */
    if (!SetEndOfFile(f))
        return -1;
    return 0;
}

/* --- names and directories ---------------------------------------------- */

int fx_chdir(const char *path)
{
    return SetCurrentDirectoryA(path) ? 0 : -1;
}

int fx_mkdir(const char *path)
{
    return CreateDirectoryA(path, 0) ? 0 : -1;
}

int fx_rmdir(const char *path)
{
    return RemoveDirectoryA(path) ? 0 : -1;
}

int fx_delete(const char *path)
{
    return DeleteFileA(path) ? 0 : -1;
}

int fx_rename(const char *oldname, const char *newname)
{
    return MoveFileA(oldname, newname) ? 0 : -1;
}

/* --- timestamps ---------------------------------------------------------- */

/* The protocol carries DOS packed date/time, on purpose: it is what XC.COM and
 * XFER.COM send and what host.py converts.  Win32 file times are FILETIME, so
 * both directions go through the documented conversion pair. */
int fx_getftime(int h, unsigned *date, unsigned *time)
{
    HANDLE   f = handle_of(h);
    FILETIME ft, ftl;
    WORD     d = 0, t = 0;

    if (f == INVALID_HANDLE_VALUE)
        return -1;
    if (!GetFileTime(f, 0, 0, &ft))
        return -1;
    if (!FileTimeToLocalFileTime(&ft, &ftl))
        return -1;
    if (!FileTimeToDosDateTime(&ftl, &d, &t))
        return -1;
    *date = (unsigned)d;
    *time = (unsigned)t;
    return 0;
}

int fx_setftime(int h, unsigned date, unsigned time)
{
    HANDLE   f = handle_of(h);
    FILETIME ft, ftl;
    WORD     d = (WORD)date, t = (WORD)time;

    if (f == INVALID_HANDLE_VALUE)
        return -1;
    if (d == 0)                     /* a host with no timestamp sends 0     */
        return 0;
    if (!DosDateTimeToFileTime(d, t, &ft))
        return -1;
    if (!LocalFileTimeToFileTime(&ft, &ftl))
        return -1;
    if (!SetFileTime(f, 0, 0, &ftl))
        return -1;
    return 0;
}

/* --- directory cursor ---------------------------------------------------- */

int fx_dir_open(const char *spec)
{
    fx_dir_close();
    v_find = FindFirstFileA(spec, &v_fd);
    if (v_find == INVALID_HANDLE_VALUE)
        return -1;
    v_find_pending = 1;
    return 0;
}

int fx_dir_next(fxent_t *ent)
{
    unsigned i;
    FILETIME ftl;
    WORD     d = 0, t = 0;

    if (!v_find_pending)
        return 0;
    ent->attr = (unsigned char)(v_fd.dwFileAttributes & 0xFF);
    ent->size = (unsigned long)v_fd.nFileSizeLow;
    ent->dtime = 0;
    ent->ddate = 0;
    if (FileTimeToLocalFileTime(&v_fd.ftLastWriteTime, &ftl) &&
        FileTimeToDosDateTime(&ftl, &d, &t)) {
        ent->ddate = (unsigned)d;
        ent->dtime = (unsigned)t;
    }
    for (i = 0; i < 12 && v_fd.cFileName[i]; i++)
        ent->name[i] = v_fd.cFileName[i];
    ent->name[i] = 0;

    if (!FindNextFileA(v_find, &v_fd))
        fx_dir_close();             /* no more: release immediately         */
    return 1;
}

void fx_dir_close(void)
{
    if (v_find != INVALID_HANDLE_VALUE) {
        FindClose(v_find);
        v_find = INVALID_HANDLE_VALUE;
    }
    v_find_pending = 0;
}

/* --- the machine's clock -------------------------------------------------
 *
 * The Win32 build runs under Wine (and on NT/9x), where the clock is the
 * host's: SetLocalTime() is the call, and it takes a SYSTEMTIME in local time.
 * Same contract as the Win16 backend, including letting the platform refuse an
 * impossible date rather than clamping it.
 */
int fx_setclock(unsigned year, unsigned month, unsigned day,
                unsigned hour, unsigned minute, unsigned second)
{
    SYSTEMTIME st;
    int st_status = 0;

    ZeroMemory(&st, sizeof st);
    st.wYear   = (WORD)year;
    st.wMonth  = (WORD)month;
    st.wDay    = (WORD)day;
    st.wHour   = (WORD)hour;
    st.wMinute = (WORD)minute;
    st.wSecond = (WORD)second;

    /* A date Wine/NT refuses comes back FALSE; nothing is stored.  The two
     * halves go together here because the API takes one SYSTEMTIME, so a
     * refusal is reported as "both fields" (3) rather than guessing which. */
    if (!SetLocalTime(&st))
        st_status = 3;
    return st_status;
}
