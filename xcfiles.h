/* xcfiles.h — the file-system seam, implemented once per target build.
 *
 * WHY THIS FILE EXISTS
 * --------------------
 * The serial port is not the only thing that differs between the two WINX
 * executables.  A Win16 program reaches the disk with `_dos_open`/`_dos_read`/
 * `_dos_findfirst` (DOS INT 21h through Windows' DOS box); a Win32 program has
 * no `_dos_*` calls at all and uses `CreateFileA`/`ReadFile`/`FindFirstFileA`.
 * Everything above that -- the packet numbers, the payload layouts, the paced
 * listing/download state machines, the CRC -- is identical, so the disk is
 * isolated behind this header exactly like the UART is behind xcserial.h.
 *
 *   xcfiles_win16.c   `_dos_*` + <direct.h>/<stdio.h>.   -> WINX.EXE
 *   xcfiles_win32.c   Win32 handle API.                  -> WINX32.EXE
 *
 * HANDLES
 * -------
 * `int` everywhere, which is what DOS uses.  The 32-bit build keeps a small
 * table of HANDLEs and hands out indices, because a HANDLE is 32 bits and an
 * `int` in this shared code has to mean the same thing in both builds.
 *
 * BINARY MODE IS NOT OPTIONAL
 * ---------------------------
 * DOS text mode translates CRLF on read and treats Ctrl-Z as EOF.  Both
 * backends therefore open in binary mode; the 16-bit one passes 0x8000 (the
 * Watcom "honour=1" binary flag) exactly as xc_fs.c does.  Without it every
 * downloaded text file loses its CRs.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef XCFILES_H
#define XCFILES_H

typedef struct {
    unsigned char attr;
    unsigned long size;
    unsigned      dtime;            /* FAT packed time, as DOS returns it     */
    unsigned      ddate;            /* FAT packed date                        */
    char          name[13];         /* 8.3 + NUL                              */
} fxent_t;

/* Open/create.  Return a handle >= 0, or -1 on error (the DOS convention
 * `xc_fs.c` uses: `_dos_open` returns the DOS error code, we return -1). */
int  fx_open_write(const char *name);          /* create + truncate          */
int  fx_open_read(const char *name);
int  fx_open_rw(const char *name, int create); /* create when `create` != 0  */

unsigned fx_read(int h, void *buf, unsigned n);
unsigned fx_write(int h, const void *buf, unsigned n);
long     fx_seek(int h, unsigned long off);
void     fx_close(int h);

/* Truncate the file so that `off` becomes its length.  On DOS this is a
 * zero-length write at that position (`_dos_write(h, buf, 0)`), which is the
 * only portable way to shorten a file with INT 21h; the Win32 backend has to
 * emulate it with SetEndOfFile(). */
int  fx_truncate(int h, unsigned long off);

int  fx_mkdir(const char *path);
int  fx_rmdir(const char *path);
int  fx_delete(const char *path);
int  fx_rename(const char *oldname, const char *newname);

/* Change the working directory, so relative paths sent by the host resolve
 * next to the agent rather than wherever Windows happened to be. */
int  fx_chdir(const char *path);

int  fx_getftime(int h, unsigned *date, unsigned *time);
int  fx_setftime(int h, unsigned date, unsigned time);

/* Set the machine's clock.  Returns 0 when both were stored, 1 when the date
 * was refused, 2 when the time was, 3 when both.  DOS validates the fields, so
 * 02-30-2026 fails and 02-28-2026 succeeds -- that is the platform's answer and
 * it is passed through unchanged. */
int  fx_setclock(unsigned year, unsigned month, unsigned day,
                 unsigned hour, unsigned minute, unsigned second);

/* Directory cursor.  fx_dir_open() takes a DOS wildcard spec ("C:\DIR\*.*")
 * and returns 0 on success; fx_dir_next() returns 1 when it filled `ent`, 0 at
 * the end, -1 on error.  fx_dir_close() is safe to call at any time. */
int  fx_dir_open(const char *spec);
int  fx_dir_next(fxent_t *ent);
void fx_dir_close(void);

#endif /* XCFILES_H */
