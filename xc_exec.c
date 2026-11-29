/* xc_exec.c — run a DOS command on the target and stream its output back.
 *
 * DOS has no pipes, so the child's stdout is redirected onto a scratch file
 * (XC$$.TMP in the current directory).  When the child exits the file is
 * streamed to the host as DATA packets and terminated by T_EOF carrying the
 * total length and the child's exit code.  The scratch file is removed on
 * every path, including an aborted stream.
 *
 * Everything goes through the _dos_* wrappers from xc_fs.c, NOT through
 * open()/read() from <io.h>.  That matters: DOS's text mode silently converts
 * CRLF to LF on read, so a redirected command's output arrived with every CR
 * stripped and the echoed screen drifted further right on each line.  The
 * _dos_* calls here pass 0x8000 (binary), the same mode the binary-safe file
 * transfer uses.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include <dos.h>
#include <i86.h>
#include <io.h>
#include <stdlib.h>
#include "xc.h"

#define TMPNAME    "XC$$.TMP"
#define OUT_HANDLE 1            /* DOS standard output                      */

/* Redirect handles 0..4 onto `to`, remembering the old value of handle 1. */
static int redirect_out(int to)
{
    union REGS r;
    int saved;

    r.h.ah = 0x45;                      /* dup(1) -> save current stdout     */
    r.x.bx = OUT_HANDLE;
    int86(0x21, &r, &r);
    saved = r.x.cflag ? -1 : (int)r.x.ax;

    r.h.ah = 0x46;                      /* dup2(to, 1)                       */
    r.x.bx = to;
    r.x.cx = OUT_HANDLE;
    int86(0x21, &r, &r);
    return saved;
}

static void restore_out(int saved)
{
    union REGS r;

    if (saved < 0)
        return;
    r.h.ah = 0x46;                      /* dup2(saved, 1)                    */
    r.x.bx = saved;
    r.x.cx = OUT_HANDLE;
    int86(0x21, &r, &r);

    r.h.ah = 0x3E;                      /* close(saved)                      */
    r.x.bx = saved;
    int86(0x21, &r, &r);
}

void do_exec(const unsigned char *data, unsigned n, unsigned char seq)
{
    char cmd[136];
    int h, saved, rc = 0;
    unsigned char dseq = 0;
    unsigned long total = 0;
    unsigned got, i;
    unsigned status = 0;
    unsigned char trunc = 0;
    unsigned char flags = 0;

    send_ack(seq, 0, 0);
    if (n < 3)
        return;

    /* payload = cmdline NUL flags : the command text ends at the NUL */
    for (i = 0; i < n && i < sizeof(cmd) - 1 && data[i] != 0; i++)
        cmd[i] = (char)data[i];
    cmd[i] = 0;
    flags = data[n - 1];
    flags &= (unsigned char)~EXFL_KEEP;         /* foreground only in v2.0 */
    if (cmd[0] == 0)
        return;

    /* the shell inherits handles 0..4 only, so borrow stdout (handle 1) for
     * the scratch file and hand the shell a private handle for it. */
    h = fs_open_write(TMPNAME);
    if (h < 0) {
        send_eof(0, 1, &dseq);
        return;
    }
    saved = redirect_out(h);
    if (saved < 0)
        rc = 1;

    if (rc == 0) {
        /* system() loads COMSPEC with "/C <cmd>", exactly like the DOS shell */
        rc = system(cmd);
        if (rc == -1)
            rc = 1;
    }
    restore_out(saved);
    fs_close(h);
    status = (unsigned)rc;

    /* stream the captured output */
    h = fs_open_read(TMPNAME);
    if (h >= 0) {
        for (;;) {
            got = fs_read(h, fbuf, CHUNK);
            if (got == 0)
                break;
            if (total + got > XC_EXEC_MAX) {
                trunc = 1;
                break;
            }
            if (send_packet_wait(T_DATA, dseq++, fbuf, got) != 0)
                break;                    /* host gone; stop streaming        */
            total += got;
            if (flags & EXFL_ECHO) {
                unsigned j;

                for (j = 0; j < got; j++)
                    con_putc(fbuf[j]);
            }
        }
        fs_close(h);
    }
    send_eof(total, trunc ? (unsigned)(status | EOF_TRUNC) : status, &dseq);
    fs_delete(TMPNAME);
}
