/* xcserial_native.c — the serial seam for Windows 3.x on real hardware.
 *
 * `in`/`out` on the 16550 at the COM1 base address.  This is the path that has
 * always worked on an 8086/286/386 in real mode, and it stays the default.
 *
 * #pragma aux rather than a runtime helper: the two functions become single
 * instructions, so this file costs nothing and links against nothing.
 *
 * It is also the file that shows why the Wine build needs its own: under Wine
 * these instructions address the HOST's I/O ports.  Measured, on an idle port
 * with nothing attached: LSR, RBR, IIR and MCR all read 0xFF, and the agent's
 * raw-byte counter climbed at ~31,000 B/s because bit 0 of 0xFF always looked
 * like "data ready".  Do not run this build under Wine; run WINX32.EXE.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <string.h>
#include <dos.h>
#include "xcserial.h"

/* inport()/outport() are declared -- with their pragmas -- in xcserial.h, so
 * every translation unit of this build gets the instructions inline. */

/* COM1..COM4 base addresses */
static const unsigned com_base[4] = { 0x3F8, 0x2F8, 0x3E8, 0x2E8 };

static char     v_name[8] = "COM1";
static unsigned v_base    = 0;
static unsigned v_div     = 2;           /* 115200 / 57600                    */
static long     v_baud    = 57600;
static int      v_err     = XC_PORT_OK;

int port_open_named(const char *name, long baud)
{
    unsigned n = 1, base;

    v_err = XC_PORT_OK;
    if (name) {
        if ((name[0] == 'C' || name[0] == 'c') &&
            (name[1] == 'O' || name[1] == 'o') &&
            (name[2] == 'M' || name[2] == 'm') &&
            name[3] >= '1' && name[3] <= '4' && name[4] == 0)
            n = (unsigned)(name[3] - '0');
        else {
            v_err = XC_PORT_ERR_NAME;
            return v_err;
        }
    }
    if (baud > 0)
        v_baud = baud;
    v_div = (unsigned)(115200L / v_baud);
    if (v_div == 0)
        v_div = 1;
    base = com_base[n - 1];

    v_name[0] = 'C'; v_name[1] = 'O'; v_name[2] = 'M';
    v_name[3] = (char)('0' + n);
    v_name[4] = 0;
    v_base = base;

    /* 16550 bring-up, in the order the datasheet wants it: silence the
     * interrupt line first, then load the divisor (which needs DLAB set), then
     * the frame format, then the FIFO, then the modem control lines.  This is
     * the sequence XFER.COM and XC.COM use too. */
    outport(base + 1, 0x00);                      /* IER: no interrupts    */
    outport(base + 3, 0x80);                      /* LCR: DLAB on          */
    outport(base + 0, (unsigned char)(v_div & 0xFF));         /* DLL        */
    outport(base + 1, (unsigned char)((v_div >> 8) & 0xFF));  /* DLM        */
    outport(base + 3, 0x03);                      /* 8N1                   */
    outport(base + 2, 0xC7);                      /* FCR: FIFO on, cleared */
    outport(base + 4, 0x0B);                      /* DTR, RTS, OUT2        */
    return XC_PORT_OK;
}

int port_open(void)
{
    return port_open_named(0, 0);
}

void port_flush(void)
{
    /* nothing to do: outport() writes straight to the chip */
}

const char *port_describe(char *out, int max)
{
    static const char hex[] = "0123456789ABCDEF";
    char *p = out;
    const char *s;
    int room = max - 1;

    if (room <= 0) {
        if (max > 0) out[0] = 0;
        return out;
    }
    for (s = v_name; *s && p - out < room; ) *p++ = *s++;
    for (s = " 0x"; *s && p - out < room; ) *p++ = *s++;
    if (p - out + 4 <= room) {
        *p++ = hex[(v_base >> 12) & 0xF];
        *p++ = hex[(v_base >> 8) & 0xF];
        *p++ = hex[(v_base >> 4) & 0xF];
        *p++ = hex[v_base & 0xF];
    }
    for (s = " in/out"; *s && p - out < room; ) *p++ = *s++;
    *p = 0;
    return out;
}

void port_now(int *year, int *month, int *day, int *hour, int *minute)
{
    struct dosdate_t dd;
    struct dostime_t dt;

    _dos_getdate(&dd);
    _dos_gettime(&dt);
    *year   = (int)dd.year;
    *month  = (int)dd.month;
    *day    = (int)dd.day;
    *hour   = (int)dt.hour;
    *minute = (int)dt.minute;
}

const char *port_error_text(void)
{
    switch (v_err) {
    case XC_PORT_ERR_NAME: return "bad port name";
    case XC_PORT_ERR_OPEN: return "port did not open";
    case XC_PORT_ERR_SETUP: return "line settings refused";
    }
    return 0;
}
