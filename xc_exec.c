/* xc_exec.c — run a DOS command on the target and stream its output back.
 *
 * DOS has no pipes, so the child's stdout is redirected onto a scratch file
 * (XC$$.TMP in the current directory).  When the child exits the file is
 * streamed to the host as DATA packets and terminated by T_EOF carrying the
 * total length and the child's exit code.  The scratch file is removed on
 * every path, including an aborted stream.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include <dos.h>
#include <io.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "xc.h"

#define TMPNAME    "XC$$.TMP"
#define OUT_HANDLE 1            /* DOS standard output                      */
#define O_BINARY_  0x8000

void do_exec(const unsigned char *data, unsigned n, unsigned char seq)
{
    char cmd[136];
    int h, save_out, rc = 0;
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
    h = open(TMPNAME, O_RDWR | O_CREAT | O_TRUNC | O_BINARY_, S_IREAD | S_IWRITE);
    if (h < 0) {
        send_eof(0, 1, &dseq);
        return;
    }
    save_out = dup(OUT_HANDLE);
    if (save_out >= 0 && dup2(h, OUT_HANDLE) < 0)
        rc = 1;
    if (h != OUT_HANDLE)
        close(h);

    if (rc == 0) {
        /* system() loads COMSPEC with "/C <cmd>", exactly like the DOS shell */
        rc = system(cmd);
        if (rc == -1)
            rc = 1;
    }

    if (save_out >= 0) {
        dup2(save_out, OUT_HANDLE);
        close(save_out);
        save_out = -1;
    }
    status = (unsigned)rc;

    /* stream the captured output */
    h = open(TMPNAME, O_RDONLY | O_BINARY_);
    if (h >= 0) {
        for (;;) {
            got = read(h, fbuf, CHUNK);
            if (got == 0 || got == (unsigned)-1)
                break;
            if (total + got > XC_EXEC_MAX) {
                trunc = 1;
                break;
            }
            if (send_packet_wait(T_DATA, dseq++, fbuf, got) != 0) {
                trunc = 0;                  /* stream aborted; host gone    */
                break;
            }
            total += got;
            if (flags & EXFL_ECHO) {
                unsigned j;
                for (j = 0; j < got; j++)
                    con_putc(fbuf[j]);
            }
        }
        close(h);
    }
    send_eof(total, trunc ? (unsigned)(status | EOF_TRUNC) : status, &dseq);
    remove(TMPNAME);
}
