/* xcserial_win32.c — the serial seam for Wine, built on CreateFile("COM1").
 *
 * The agent above this file calls inport()/outport() with 16550 register
 * offsets, because that is what a real UART needs.  This file provides those
 * same two functions over a Win32 serial handle, backed by a small buffer, so
 * the agent needs no #ifdef and no second copy of its logic:
 *
 *   outport(0x3F8 + 0, byte)  -> queue the byte for WriteFile
 *   outport(0x3F8 + 5, ...)   -> ignored; the "THRE" answer comes from the queue
 *   inport(0x3F8 + 5)         -> LSR: bit 5 set while there is queue room,
 *                                     bit 0 set while a received byte is pending
 *   inport(0x3F8 + 0)         -> the next received byte
 *
 * Every other port offset the agent touches at start-up (divisor, LCR, FCR,
 * MCR, IER) is accepted and ignored: the line settings are real Win32 calls in
 * port_open(), so a write to the divisor latch has nothing left to do.  That is
 * the honest mapping -- a register view that answers what the caller needs to
 * know instead of pretending to be a chip.
 *
 * NON-BLOCKING, WHICH IS THE POINT
 * --------------------------------
 * COMMTIMEOUTS is set so a read returns immediately: with ReadIntervalTimeout =
 * MAXDWORD and both total timeouts 0, ReadFile returns as soon as one byte is
 * there, and with 0 bytes when the queue is empty.  Measured under Wine 11.22
 * with COM1 mapped to a pty: 0 bytes at once when idle, the data as soon as the
 * host wrote it, both directions.  The 16-bit COMM API cannot do this (see
 * xcserial.h).
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <windows.h>
#include <string.h>
#include "xcserial.h"

#define RXBUF 4096
#define TXQ   16384

static HANDLE v_h = INVALID_HANDLE_VALUE;
static char   v_name[8] = "COM1";
static long   v_baud    = 57600;
static int    v_err     = XC_PORT_OK;

static unsigned char v_rx[RXBUF];        /* bytes read from the port, not yet
                                          * handed out through inport()      */
static int    v_rxn, v_rxr;

static unsigned char v_txq[TXQ];         /* bytes queued for the port        */
static int    v_txn, v_txr;

static unsigned v_base = 0x3F8;
static char    v_errtext[64];

/* ------------------------------------------------------------------------- */
/* The port itself                                                           */
/* ------------------------------------------------------------------------- */

static int name_ok(const char *in, char *out)
{
    int i;

    if (in == 0) {
        for (i = 0; i < 5; i++) out[i] = "COM1"[i];
        return 1;
    }
    for (i = 0; i < 3; i++)
        if ((in[i] | 0x20) != ("com"[i] | 0x20))
            return 0;
    if (in[3] < '1' || in[3] > '9' || in[4] != 0)
        return 0;
    for (i = 0; i < 5; i++) out[i] = in[i];
    return 1;
}

static void set_err(int code, const char *what, DWORD e)
{
    static const char hex[] = "0123456789ABCDEF";
    char *p = v_errtext;
    const char *s;
    int k;

    v_err = code;
    for (s = what; *s; ) *p++ = *s++;
    *p++ = ' ';
    for (k = 28; k >= 0; k -= 4)
        *p++ = hex[(e >> k) & 0xF];
    *p = 0;
}

int port_open_named(const char *name, long baud)
{
    DCB     dcb;
    COMMTIMEOUTS to;
    char    path[8];
    int     i;

    if (v_h != INVALID_HANDLE_VALUE) {
        CloseHandle(v_h);
        v_h = INVALID_HANDLE_VALUE;
    }
    v_err = XC_PORT_OK;
    v_errtext[0] = 0;
    v_txn = v_txr = v_rxn = v_rxr = 0;

    if (baud > 0)
        v_baud = baud;
    if (!name_ok(name, path)) {
        v_err = XC_PORT_ERR_NAME;
        return v_err;
    }
    for (i = 0; i < 8; i++) v_name[i] = path[i];

    /* Wine maps this name to a host device through dosdevices/com1.  The plain
     * name is what it accepts; the \\.\COM1 form is a port-monitor path, which
     * under Wine is a different (and wrong) thing. */
    v_h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, 0,
                      OPEN_EXISTING, 0, 0);
    if (v_h == INVALID_HANDLE_VALUE) {
        set_err(XC_PORT_ERR_OPEN, "CreateFile failed, err", GetLastError());
        return v_err;
    }

    for (i = 0; i < (int)sizeof dcb; i++) ((char *)&dcb)[i] = 0;
    dcb.DCBlength = sizeof dcb;
    GetCommState(v_h, &dcb);                 /* a pty may report nothing sane */
    dcb.BaudRate = (DWORD)v_baud;
    dcb.ByteSize = 8;
    dcb.Parity   = NOPARITY;
    dcb.StopBits = ONESTOPBIT;
    dcb.fBinary  = TRUE;
    dcb.fParity  = FALSE;
    dcb.fOutxCtsFlow = FALSE;                /* the protocol paces itself   */
    dcb.fOutxDsrFlow = FALSE;
    dcb.fDtrControl  = DTR_CONTROL_ENABLE;
    dcb.fOutX = FALSE;
    dcb.fInX  = FALSE;
    dcb.fRtsControl = RTS_CONTROL_ENABLE;
    if (!SetCommState(v_h, &dcb)) {
        set_err(XC_PORT_ERR_SETUP, "SetCommState failed, err", GetLastError());
        CloseHandle(v_h);
        v_h = INVALID_HANDLE_VALUE;
        return v_err;
    }

    SetupComm(v_h, 4096, 4096);

    /* reads never wait; a write gives up after 100 ms rather than stalling */
    to.ReadIntervalTimeout         = MAXDWORD;
    to.ReadTotalTimeoutMultiplier  = 0;
    to.ReadTotalTimeoutConstant    = 0;
    to.WriteTotalTimeoutMultiplier = 0;
    to.WriteTotalTimeoutConstant   = 100;
    if (!SetCommTimeouts(v_h, &to)) {
        set_err(XC_PORT_ERR_SETUP, "SetCommTimeouts failed, err",
                GetLastError());
        CloseHandle(v_h);
        v_h = INVALID_HANDLE_VALUE;
        return v_err;
    }

    if (path[3] >= '1' && path[3] <= '4')
        v_base = 0x3F8 - 0x100 * 0;          /* base only selects the name  */
    return XC_PORT_OK;
}

int port_open(void)
{
    return port_open_named(0, 0);
}

/* ------------------------------------------------------------------------- */
/* Transmit                                                                  */
/* ------------------------------------------------------------------------- */

/* Push what the port will take, bounded so one call cannot stall the message
 * loop.  A serial handle can block in WriteFile even with a timeout, so only a
 * bounded chunk is offered each time. */
void port_flush(void)
{
    int chunk;
    DWORD wrote;

    if (v_h == INVALID_HANDLE_VALUE)
        return;
    while (v_txr < v_txn) {
        chunk = v_txn - v_txr;
        if (chunk > 256)
            chunk = 256;
        wrote = 0;
        if (!WriteFile(v_h, v_txq + v_txr, (DWORD)chunk, &wrote, 0) || wrote == 0)
            return;                          /* keep the rest for next time */
        v_txr += (int)wrote;
        if ((int)wrote < chunk)
            return;
    }
    v_txn = v_txr = 0;
}

/* Received bytes still waiting in our own buffer? */
static int rx_avail(void)
{
    return v_rxn - v_rxr;
}

/* Refill from the port: never blocks, so one call is cheap. */
static void rx_fill(void)
{
    DWORD got = 0;

    if (v_h == INVALID_HANDLE_VALUE)
        return;
    if (v_rxr == v_rxn)
        v_rxn = v_rxr = 0;
    if (v_rxn >= RXBUF)
        return;
    if (!ReadFile(v_h, v_rx + v_rxn, (DWORD)(RXBUF - v_rxn), &got, 0))
        return;
    v_rxn += (int)got;
}

/* ------------------------------------------------------------------------- */
/* The 16550-shaped view                                                     */
/* ------------------------------------------------------------------------- */

#define R_RBR 0
#define R_THR 0
#define R_IER 1
#define R_FCR 2
#define R_LCR 3
#define R_MCR 4
#define R_LSR 5
#define R_MSR 6

unsigned char inport(unsigned port)
{
    unsigned off = port - v_base;
    unsigned char c;

    switch (off) {
    case R_RBR:
        if (rx_avail() == 0)
            rx_fill();
        if (rx_avail() > 0)
            return v_rx[v_rxr++];
        return 0;                            /* nothing there: NUL           */

    case R_LSR: {
        unsigned char lsr = 0x60;            /* THRE | TEMT: always ready    */
        if (rx_avail() == 0)
            rx_fill();
        if (rx_avail() > 0)
            lsr |= 0x01;                     /* DR                           */
        if (v_txn >= TXQ)
            lsr &= (unsigned char)~0x20;
        return lsr;
    }

    case R_MSR:
        /* Wine and ptys carry no modem lines, so report the ones a live cable
         * would have: CTS | DSR | DCD.  Anything reading this wants "ok". */
        return 0xB0;

    case R_IER:
    case R_FCR:
    case R_LCR:
    case R_MCR:
        break;
    }
    c = 0;
    return c;
}

void outport(unsigned port, unsigned char val)
{
    unsigned off = port - v_base;

    switch (off) {
    case R_THR:
        if (v_txn < TXQ)
            v_txq[v_txn++] = val;
        port_flush();
        break;

    case R_IER:
    case R_FCR:
    case R_LCR:
    case R_MCR:
    default:
        /* divisor latches, frame format, FIFO and modem control are real Win32
         * calls in port_open(); a write here has nothing left to do. */
        break;
    }
}

/* ------------------------------------------------------------------------- */
/* Reporting                                                                 */
/* ------------------------------------------------------------------------- */

const char *port_describe(char *out, int max)
{
    char *p = out;
    const char *s;
    int room = max - 1;

    if (room <= 0) {
        if (max > 0) out[0] = 0;
        return out;
    }
    for (s = v_name; *s && p - out < room; ) *p++ = *s++;
    for (s = " CreateFile"; *s && p - out < room; ) *p++ = *s++;
    *p = 0;
    return out;
}

void port_now(int *year, int *month, int *day, int *hour, int *minute)
{
    SYSTEMTIME st;

    GetLocalTime(&st);
    *year   = (int)st.wYear;
    *month  = (int)st.wMonth;
    *day    = (int)st.wDay;
    *hour   = (int)st.wHour;
    *minute = (int)st.wMinute;
}

const char *port_error_text(void)
{
    if (v_err == XC_PORT_OK)
        return 0;
    if (v_err == XC_PORT_ERR_NAME)
        return "bad port name";
    return v_errtext;
}
