/* winx.c — a Windows 3.0 (real-mode) serial agent speaking the serial-xfer
 * protocol.
 *
 * WHY THIS EXISTS
 * ---------------
 * XC.COM (the DOS agent) is a plain DOS program.  Under Windows in real mode
 * Windows is not a multitasking kernel: when you switch away from the DOS box,
 * Windows owns the CPU and the agent simply stops executing -- it sits inside
 * an `in` instruction polling the UART and answers nothing (measured: 0 of 8
 * version queries replied while the DOS box was in the background).
 *
 * A WINDOWS agent has the opposite arrangement: it is a normal Windows
 * application, so it gets CPU time whenever Windows runs either of its own
 * message loops.  It never blocks: the main loop empties the UART through a
 * non-blocking poll and drains a queue of already-transmitted bytes, then goes
 * back to Windows with PeekMessage() so the rest of the system keeps running.
 * That is the whole trick -- cooperative pumping instead of a blocking read.
 *
 * PROTOCOL
 * --------
 * Identical framing to XFER.COM / XC.COM, so host.py drives it unchanged:
 *
 *   frame  = COBS(packet) + 0x00
 *   packet = TYPE(1) SEQ(1) DATA(..) CRC16(2, big-endian over TYPE+SEQ+DATA)
 *
 * Same CRC-16/CCITT, same COBS, same packet numbers 1..16, same T_VERSION /
 * T_INFO / T_SCREEN / T_EOF / T_QUIT.  Only the platform layer is new.
 *
 * What differs is *when* things happen.  A DOS agent answers every packet
 * immediately; this one answers when Windows next gives it time.  So replies
 * are sent from a small transmit queue that the main loop drains, and the
 * receive side never waits for the rest of a frame: partial frames are
 * accumulated across calls.  Nothing in this file blocks on the UART.
 *
 * SCREEN CAPTURE
 * --------------
 * The interesting part.  A DOS agent reads B800:0000 and gets text.  This agent
 * asks Windows for the actual screen through GDI (CreateDC("DISPLAY") +
 * GetDIBits), so it can capture whatever is on screen -- Program Manager,
 * overlapping windows, a DOS box -- not just a text buffer.  mode 0 = a
 * Windows screenshot as a DIB; mode 9 = the old B800 text page, kept so the
 * two agents can be compared.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <windows.h>
#include <io.h>
#include <dos.h>
#include <string.h>
#include <stdlib.h>
#include <fcntl.h>
#include "pbpack.h"

#define CHUNK       128
#define FRAME_MAX   600
#define PKT_MAX     600

/* Packet types.  1..16 are the frozen base protocol plus the v1/v2 numbers
 * from XFER.COM/XC.COM, so host.py drives all three agents with one code path.
 * Numbers 23..25 (TSR, sector imaging, reboot) stay unimplemented on purpose:
 * a resident mode and "reset the machine" make no sense for a Windows
 * application, and raw sectors are XC.COM's job. */
#define T_OPEN    1
#define T_DATA    2
#define T_CLOSE   3
#define T_QUIT    4
#define T_GET     5
#define T_MKDIR   6
#define T_LIST    7
#define T_ENTRY   8
#define T_MSG     9
#define T_DEL     10
#define T_RMD     11
#define T_REN     12
#define T_PREAD   13
#define T_PWRITE  14
#define T_RAW     15
#define T_VERSION 16
#define T_INFO    17
#define T_EXEC    20
#define T_SCREEN  21
#define T_EOF     22
/* Set the DOS clock.  A normal broker request/ACK, NOT a stream: it needs no
 * payload back, so it lives beside the other small operations.  26 was the next
 * free number (23/24/25 are TSR, sector imaging and reboot, which this agent
 * deliberately does not implement).  An older agent NAKs it, which is exactly
 * what a version check should look like. */
#define T_SETTIME 26
/* Replace this agent with a file already on disk: name(<=12) NUL -> ACK(status).
 *
 * WHY IT IS A PACKET AND NOT `exec`
 * ---------------------------------
 * Windows will not let a program overwrite the EXE it is running, and Win16 has
 * no "restart me".  The usual trick is a small batch file: it outlives its
 * parent, so it can wait for this process to be gone, rename the new build over
 * the old one and start it.  That needs a hidden WinExec of a batch file -- the
 * one path that has already wedged this agent on real-mode Windows 3.0 -- so it
 * has to be started BEFORE any blocking work, and the whole sequence stays
 * explicit here rather than being hidden inside T_EXEC. */
#define T_REEXEC  27
/* The machine-code trampoline: T_LOAD replaces the block, T_CALL runs it.
 * Both are experiments in a different way of reading the UART -- see the note
 * at tramp_buf and docs/wiki/winx-trampoline.md. */
#define T_LOAD    28
#define T_CALL    29
#define T_ACK     0x10
#define T_NAK     0x11

#define ACT_NONE  0xFFFFUL          /* status window: "no progress bar"       */

#define MAX_REC   4                 /* open uploads at once (as XC.COM)       */
#define EXEC_MAX  8192UL            /* captured command output cap            */
/* T_EXEC scratch files, beside the agent.  They are removed on every path; a
 * machine that lost power mid-command may leave one, and the next command
 * overwrites it. */
/* Scratch file names, built per command from a counter.
 *
 * THEY MUST BE UNIQUE PER COMMAND.  They used to be the constants
 * WINX$$.BAT/.TMP/.RC, and a timed-out command keeps running: its COMMAND.COM
 * still exists and finishes later, writing its own WINX$$.RC.  The NEXT exec
 * then saw that stale RC immediately, concluded "the child finished", and read
 * whichever WINX$$.TMP happened to be on disk.
 *
 * Measured on the WfWg 3.11 bench with the fixed names: `exec VER` returned
 * DATE's output from the previous run, `exec ECHO HI` timed out, and the agent
 * then answered protocol v0 to everything, with COMMAND.COMs left behind --
 * exactly the orphaned-command symptom seen on the Pocket8086.
 *
 * The counter makes the three names per-command (WXn0.BAT, WXn0.TMP, WXn0.RC),
 * so a late child writes a file nobody is waiting for.  Hexadecimal, so a slot
 * is reused only after 256 commands.
 */
static char exec_bat[13];
static char exec_tmp[13];
static char exec_rc[13];

static void exec_names(void)
{
    static unsigned exec_gen;
    static const char hex[] = "0123456789ABCDEF";
    char stem[4];
    unsigned i;

    stem[0] = 'W';
    stem[1] = 'X';
    stem[2] = hex[(exec_gen >> 4) & 0xF];
    stem[3] = hex[exec_gen & 0xF];
    exec_gen++;

    for (i = 0; i < 3; i++) {
        exec_bat[i] = stem[i];
        exec_tmp[i] = stem[i];
        exec_rc[i]  = stem[i];
    }
    for (i = 0; i < 4; i++) {
        exec_bat[3 + i] = ".BAT"[i];
        exec_tmp[3 + i] = ".TMP"[i];
        exec_rc[3 + i]  = ".RC\0"[i];
    }
}

/* How long a T_EXEC may run before the agent gives up on it.
 *
 * This is also the worst case a *host* has to wait: host.py's stream deadline is
 * ~8 s, and an interactive command (DATE, TIME, anything that ends in "Enter
 * new ...:") never finishes, so a 60 s timeout meant every such command cost the
 * host a timeout error AND left a COMMAND.COM waiting for a keystroke forever.
 * Measured on the WfWg 3.11 bench: `exec DATE` -> "timeout/garbage while reading
 * an agent stream" after 8 s, and the orphan outlived it.
 *
 * Two changes kill that class of stuck process: the child now reads its stdin
 * from NUL (see below), so an interactive command sees EOF and exits instead of
 * waiting, and the timeout is short enough to fail fast if it somehow does not. */
/* How long an upload record may sit without DATA before T_OPEN reclaims it.
 * Every DATA is ACKed, so a live host never leaves this much gap -- while
 * host.py's own retry back-off after a lost ACK is a couple of seconds. */
#define UPLOAD_IDLE_MS 15000UL

#define EXEC_TIMEOUT_MS 20000UL

/* GetWinFlags()/WF_PMODE are Win16 calls: they say whether the Windows we are
 * running under is in protected mode, which decides whether the B800 text page
 * can be read at all.  In the Win32 build the question answers itself (a Win32
 * program is always in protected mode), and the symbols do not exist, so both
 * the call and the constants are wrapped here. */
#ifdef WINX_WIN32
#define WINX_PMODE 1
/* A Win32 window procedure is a plain __stdcall function; `_export` (the Win16
 * export attribute), FAR and PASCAL all come from the Win16 headers, where they
 * mean "make this a far exported function with 16-bit arguments".  The window
 * only uses WM_PAINT/WM_TIMER/WM_SIZE, so a 32-bit WndProc with the 32-bit
 * argument types is all it needs. */
#define WINX_WNDPROC long WINAPI
#else
#define WINX_PMODE ((GetWinFlags() & WF_PMODE) ? 1 : 0)
#define WINX_WNDPROC long FAR PASCAL _export
#endif

#define WINX_VERSION 3
#define EXE_NAME     "WINX"
#define WINX_COPYRIGHT "GPL-2.0-only"

/* Which binary this is, stamped at build time by the Makefile (winx_build.h),
 * so the window and T_INFO can say it without a runtime date lookup. */
#include "winx_build.h"

/* ------------------------------------------------------------------------- */
/* Serial port.                                                              */
/*                                                                           */
/* This file is built twice: as WINX.EXE (Win16, real hardware, `in`/`out` on */
/* the 16550) and as WINX32.EXE (Win32, under Wine, CreateFile("COM1")).  The */
/* only platform-specific part is xcserial.h, which each build satisfies with  */
/* its own file; see that header for why one executable cannot do both.      */
/*                                                                           */
/* The agent addresses the UART by register offset from v_base, exactly as    */
/* the hardware wants (base+5 is the line status register, base+0 the data    */
/* register).  The Win32 build keeps that shape over a CreateFile handle.    */
/* ------------------------------------------------------------------------- */

#include "xcserial.h"

/* The disk is the second platform seam, for the same reason the UART is the
 * first: Win16 reaches DOS through _dos_open()/_dos_findfirst(), Win32 has no
 * such calls at all.  xcfiles.h declares the neutral surface, one .c per
 * build implements it, and none of the protocol code below knows which is
 * linked.  See xcfiles.h. */
#include "xcfiles.h"

static unsigned      v_base = 0x3F8;     /* COM1                              */
static char          v_baud[8] = "57600";
static long          v_baud_wanted;      /* 0 = the build default (57600)      */

/* ------------------------------------------------------------------------- */
/* Buffers.  Small model: all near, in DGROUP.                               */
/* ------------------------------------------------------------------------- */

static unsigned char rxf[FRAME_MAX];     /* partial COBS frame being filled   */
static unsigned      rxn;                /* bytes in rxf[]                    */
static unsigned char pk[PKT_MAX];        /* decoded packet                    */
static unsigned char txq[FRAME_MAX + 32];/* pending transmit bytes            */
static unsigned      txn, txr;           /* write/read positions in txq       */
static unsigned char op[PKT_MAX];        /* packet under construction         */
static unsigned char enc[FRAME_MAX + 32];

/* Counters the status window shows.  Declared here (not with the window code)
 * because the packet paths update them. */
static unsigned long st_rx_packets;      /* packets received from the host   */
static unsigned long st_tx_packets;      /* packets sent to the host         */
static unsigned long st_rx_bytes;        /* payload bytes received           */
static unsigned long st_tx_bytes;        /* payload bytes sent               */
static unsigned long st_crc_errors;      /* frames that failed the CRC       */
static unsigned long st_naks;            /* T_NAK sent (bad CRC)             */
static unsigned long st_peak_bps;        /* best rate seen, bytes/second     */
static unsigned long st_uptime_ms;       /* our own clock; see status_line   */
static unsigned long st_polls;           /* main-loop iterations             */
static unsigned long st_rx_raw;          /* raw bytes taken off the UART     */
static unsigned long st_last_rx;         /* GetTickCount() of the last frame */

/* ------------------------------------------------------------------------- */
/* Codecs — byte-for-byte the same as xc_proto.c                             */
/* ------------------------------------------------------------------------- */

static unsigned crc16(unsigned char *d, unsigned n)
{
    unsigned crc = 0xFFFF, i;
    int b;

    for (i = 0; i < n; i++) {
        crc ^= (unsigned)d[i] << 8;
        for (b = 0; b < 8; b++)
            crc = (crc & 0x8000) ? (unsigned)((crc << 1) ^ 0x1021)
                                 : (unsigned)(crc << 1);
    }
    return crc & 0xFFFF;
}

static int cobs_encode(unsigned char *in, int n, unsigned char *out)
{
    int codep = 0, wp = 1, i;
    unsigned char code = 1;

    for (i = 0; i < n; i++) {
        if (in[i] == 0) {
            out[codep] = code;
            codep = wp++;
            code = 1;
        } else {
            out[wp++] = in[i];
            if (++code == 0xFF) {
                out[codep] = code;
                codep = wp++;
                code = 1;
            }
        }
    }
    out[codep] = code;
    return wp;
}

static int cobs_decode(unsigned char *in, int n, unsigned char *out)
{
    int i = 0, w = 0, code, k;

    while (i < n) {
        code = in[i++];
        for (k = 1; k < code && i < n; k++)
            out[w++] = in[i++];
        if (code != 0xFF && i < n)
            out[w++] = 0;
    }
    return w;
}

/* ------------------------------------------------------------------------- */
/* Status reporting, forward-declared because the packet paths update it.    */
/* ------------------------------------------------------------------------- */

#define STATUS_LINES 7                   /* lines the window shows           */

static HWND v_hwnd;                      /* the status window, 0 until created */
static void status_start(const char *what, unsigned long total);
static void status_step(unsigned long done, unsigned long total);
static void status_done(const char *what);
static int status_line(unsigned which, char *out);
#define STATUS_LINE_MAX 160              /* room for the longest line        */
static char *put_ul(char *p, unsigned long v, unsigned width, char pad);

/* ------------------------------------------------------------------------- */
/* UART — non-blocking in both directions.                                   */
/* ------------------------------------------------------------------------- */

/* Bring the port up.  The register sequence lives in the platform file: the
 * native build writes it to the chip, the Win32 build turns it into
 * SetCommState/SetCommTimeouts.  The status of the open is kept so the window
 * can say why it failed instead of just sitting there. */
static int v_port_status = XC_PORT_OK;

/* Parse the command line for a baud rate: `WIN WINX.EXE 9600`.
 *
 * WHY THIS MATTERS ON REAL HARDWARE
 * ---------------------------------
 * At 57600 a byte arrives every 174 us, so the 16550's 16-byte FIFO holds only
 * 2.8 ms of slack.  This agent can only poll when Windows schedules it, and a
 * single disk write or window paint takes longer than that on an 8086 -- so the
 * FIFO overruns and the host sees bad-CRC frames (measured on the Pocket8086:
 * 82 bad frames and a stalled upload).  XC.COM does not have this problem
 * because a DOS program can poll in a tight loop.
 *
 * The cure is the line speed: at 9600 a byte takes 1.04 ms, so the FIFO holds
 * ~16 ms -- comfortably more than any Windows interruption on this class of
 * machine.  Running slower is faster than dropping frames.
 *
 * A number on the command line selects it; no argument keeps 57600, so an
 * existing shortcut behaves exactly as before.
 */
static void baud_from_cmdline(const char *cmd)
{
    const char *p = cmd;
    unsigned long v = 0;
    int digits = 0;

    if (p == 0)
        return;
    while (*p == ' ' || *p == '\t')
        p++;
    while (*p >= '0' && *p <= '9') {
        v = v * 10UL + (unsigned long)(*p - '0');
        p++;
        digits++;
        if (digits > 6)
            return;
    }
    if (digits == 0 || v < 300UL || v > 115200UL)
        return;
    /* store it as the printable baud, which is what the window and T_INFO show */
    {
        char tmp[8];
        unsigned n = 0, i;

        do {
            tmp[n++] = (char)('0' + (v % 10UL));
            v /= 10UL;
        } while (v && n < sizeof tmp);
        for (i = 0; i < n; i++)
            v_baud[i] = tmp[n - 1 - i];
        v_baud[n] = 0;
    }
    v_baud_wanted = (long)atol(v_baud);
}

static void uart_init(void)
{
    v_port_status = port_open_named(0, v_baud_wanted);
}

/* Queue one byte for transmission.  Never waits: if the queue is full the byte
 * is dropped, which the caller never notices because the queue is drained on
 * every message-loop iteration and is far larger than one frame. */
static void tx_byte(unsigned char c)
{
    if (txn < sizeof(txq))
        txq[txn++] = c;
}

/* Push as much of the queue into the UART as the transmitter will take. */
static void tx_drain(void)
{
    unsigned tries = 0;

    while (txr < txn) {
        if (!(inport(v_base + 5) & 0x20))       /* THRE clear: FIFO full   */
            break;
        outport(v_base, txq[txr++]);
        if (++tries > 64)                       /* stay responsive          */
            break;
    }
    if (txr >= txn && txn != 0) {               /* queue emptied: reset     */
        txn = 0;
        txr = 0;
    }
}

/* Build a packet into the transmit queue.  No I/O happens here beyond the
 * drain attempt at the end, so this is safe to call from anywhere. */
static void send_packet(unsigned char type, unsigned char seq,
                        unsigned char *data, unsigned n)
{
    unsigned i, plen, crc;
    int enclen;

    if (type == T_NAK)
        st_naks++;
    else if (type != T_ACK && type != T_DATA && type != T_EOF) {
        st_tx_packets++;
        st_tx_bytes += n;
    }
    if (n > PKT_MAX - 4)
        n = PKT_MAX - 4;
    op[0] = type;
    op[1] = seq;
    for (i = 0; i < n; i++)
        op[2 + i] = data[i];
    plen = 2 + n;
    crc = crc16(op, plen);
    op[plen] = (unsigned char)(crc >> 8);
    op[plen + 1] = (unsigned char)(crc & 0xFF);
    enclen = cobs_encode(op, (int)(plen + 2), enc);
    enc[enclen] = 0;

    for (i = 0; i < (unsigned)enclen + 1; i++)
        tx_byte(enc[i]);
    tx_drain();
}

static void send_ack(unsigned char seq, unsigned char *data, unsigned n)
{
    if (data == 0 || n == 0) {
        static unsigned char dummy;
        send_packet(T_ACK, seq, &dummy, 0);
    } else {
        send_packet(T_ACK, seq, data, n);
    }
}

/* ------------------------------------------------------------------------- */
/* Outgoing streams, paced by the host.                                      */
/* ------------------------------------------------------------------------- */

/* WHY THIS IS A STATE MACHINE AND NOT A LOOP
 * ------------------------------------------
 * XC.COM streams with send_packet_wait_far(): it sends one DATA packet and
 * blocks until the host ACKs it, so the host's ACK never reaches the request
 * dispatcher.  Under Windows we must not block, so the same pacing has to be
 * expressed as state: `stream_start()` sends the first packet and remembers
 * where it got to, the dispatcher consumes each host ACK and sends the next
 * one, and the message loop keeps running in between.
 *
 * Two bugs came from doing it the simple way instead:
 *
 *  - ACK/request type collision.  T_ACK is 0x10 (16) and T_VERSION is 16,
 *    T_NAK is 0x11 (17) and T_INFO is 17.  A host ACK for a DATA packet
 *    therefore *looks exactly like a T_VERSION request*, and the old code
 *    answered it with an ACK carrying a version byte -- which the host then
 *    read as the ACK for its NEXT request, shifting every seq by one so that
 *    the agent stopped matching.  `wire_ack()` below resolves the collision by
 *    direction: while a stream is awaiting an ACK, an empty 0x10 packet is a
 *    reply to us, not a request from the host.
 *  - Silent truncation.  The old send_stream() pushed every packet into the
 *    632-byte transmit queue at once; tx_byte() drops bytes when the queue is
 *    full, so any stream longer than that lost its tail.  Every existing
 *    stream was under 50 bytes, so this only showed up the moment a real 4000
 *    byte text page was sent.
 */

static unsigned char far *st_ptr;          /* next byte to send              */
static unsigned long      st_left;         /* bytes remaining                */
static unsigned char      st_seq;          /* DATA sequence number           */
static unsigned long      st_total;        /* total length, for T_EOF        */
static unsigned           st_status;       /* T_EOF status (T_EXEC exit code)*/
static unsigned char      st_eof_sent;     /* T_EOF out, waiting for its ACK */
static unsigned char      st_active;       /* 1 while the host owes us an ACK */
static unsigned long      st_ms;           /* GetTickCount() of the last send */
#define ST_TIMEOUT_MS 3000UL

/* The two handle-backed paced transfers: a file download and a directory
 * listing.  Declared here, far from their machinery, because wire_ack() and
 * paced_poll() step them.  Only one of the three paced things -- these or an
 * in-memory stream -- can be running at a time, which is why they share the
 * st_ms watchdog clock. */
static unsigned char  dl_active;
static unsigned char  ls_active;
static unsigned char  dl_wait;          /* an ACK is owed for the last frame  */
static unsigned char  ls_wait;
static int            dl_handle;
static void           paced_poll(void);

static void ka_forget(void);

static void stream_send_next(void)
{
    unsigned chunk;
    unsigned char b[6];

    if (!st_active || st_eof_sent)
        return;
    if (st_left) {
        chunk = (unsigned)((st_left > CHUNK) ? CHUNK : st_left);
        send_packet(T_DATA, st_seq++, st_ptr, chunk);
        st_ptr  += chunk;
        st_left -= chunk;
        status_step(st_total - st_left, st_total);
    } else {
        b[0] = (unsigned char)(st_total & 0xFF);
        b[1] = (unsigned char)((st_total >> 8) & 0xFF);
        b[2] = (unsigned char)((st_total >> 16) & 0xFF);
        b[3] = (unsigned char)((st_total >> 24) & 0xFF);
        b[4] = (unsigned char)(st_status & 0xFF);
        b[5] = (unsigned char)((st_status >> 8) & 0xFF);
        send_packet(T_EOF, st_seq, b, 6);
        st_eof_sent = 1;
    }
    st_ms = GetTickCount();
}

/* Start streaming `n` bytes.  The buffer must stay valid until the host has
 * ACKed the T_EOF, so every caller passes a static buffer. */
static void stream_start(unsigned char far *data, unsigned long n)
{
    if (st_active)                              /* one stream at a time     */
        return;
    st_ptr      = data;
    st_left     = n;
    st_total    = n;
    st_seq      = 0;
    st_status   = 0;
    st_eof_sent = 0;
    st_active   = 1;
    ka_forget();                /* a stale keepalive may not outlive this   */
    status_start("sending to the host", n);
    stream_send_next();
}

/* Called from the message loop: if the host went away mid-stream, release the
 * stream rather than staying latched forever. */
static void stream_poll(void)
{
    if (st_active && (unsigned long)(GetTickCount() - st_ms) > ST_TIMEOUT_MS)
        st_active = 0, st_eof_sent = 0;
}

/* Same watchdog for the two handle-backed state machines.  An abandoned
 * download or listing -- the host closed the port mid-transfer, or a request
 * was answered and then ignored -- must not stay latched forever, or the agent
 * would refuse the next T_GET/T_LIST.  st_ms is shared because only one of the
 * three can be running at a time. */
static void paced_poll(void)
{
    unsigned long idle;

    if (dl_active) {
        idle = (unsigned long)(GetTickCount() - st_ms);
        if (idle > ST_TIMEOUT_MS) {
            if (dl_handle >= 0)
                fx_close(dl_handle);
            dl_handle = -1;
            dl_active = 0;
            dl_wait = 0;
            status_done("download abandoned");
        }
    }
    if (ls_active) {
        idle = (unsigned long)(GetTickCount() - st_ms);
        if (idle > ST_TIMEOUT_MS) {
            fx_dir_close();
            ls_active = 0;
            ls_wait = 0;
            status_done("listing abandoned");
        }
    }
}

/* Zero-length DATA packets sent while a long operation runs.
 *
 * A GDI capture of a 1280x800 screen takes several seconds, and host.py gives
 * every frame an ~8 s deadline: with nothing on the wire in between, the host
 * decided the link was dead (measured: "timeout/garbage while reading an agent
 * stream").  A DATA packet with no payload is the cheapest cure -- the host
 * ACKs it, adds zero bytes to the payload and restarts its read deadline -- and
 * it doubles as a progress tick. */
/* WHICH KEEPALIVES DO WE STILL OWE?  (a measured bug lived here)
 * -----------------------------------------------------------------
 * The first version kept a *count* of outstanding keepalives and recognised an
 * ACK by "type is 0x10, no stream is running, the count is non-zero".  That is
 * wrong, because T_ACK is 0x10 and T_VERSION is also 16: a genuine version
 * query is a 0x10 packet as well.  `host.py` sends it with a 1-byte payload,
 * and the old check only consumed an *empty* one -- so once the count went
 * positive, every real T_VERSION was swallowed by the keepalive branch and
 * never dispatched.
 *
 * Measured on the Pocket8086 (Windows 3.0 real mode) after one T_SCREEN mode 0:
 * 200 consecutive version queries ignored; the agent only answered again after
 * ~111 empty ACKs had been pushed at it to drain the count.  The host reads
 * silence as "protocol v0", so every later command failed with "needs agent
 * protocol v2".
 *
 * So record the *sequence numbers* instead: a keepalive ACK is only consumed
 * when it matches a sequence number we actually used, and it is consumed
 * exactly once.  Anything else falls through to normal dispatch and a real
 * T_VERSION is never mistaken for one.
 */
#define KA_RING 32
static unsigned char ka_seq_ring[KA_RING];
static unsigned       ka_n;                  /* entries in use               */

static void ka_forget(void)
{
    ka_n = 0;
}

static void keepalive(void)
{
    static unsigned char dummy;
    static unsigned char ka_seq;

    /* NEVER queue more pings than the ring can name.  A 640x480 capture on an
     * 8086 sends one ping per band (120 of them) and each ACK must find its
     * own sequence number in the ring; when the ring overflowed, the extra ACKs
     * matched nothing and were dispatched as T_VERSION requests, putting
     * unsolicited replies in front of the stream the host was reading.
     * Measured on the Pocket8086: `screen` timed out with
     * "timeout/garbage while reading an agent stream" while the agent itself
     * stayed healthy.  Bounding the pings to the ring also self-limits: if the
     * host is not ACKing, stop pinging instead of flooding. */
    if (ka_n >= KA_RING)
        return;
    ka_seq_ring[ka_n++] = ka_seq;
    send_packet(T_DATA, ka_seq++, &dummy, 0);
    st_ms = GetTickCount();     /* so the >1 s test in the capture loop works */
}

/* Consume one matching entry; returns 1 when `seq` was an owed keepalive. */
static int ka_take(unsigned char seq)
{
    unsigned i;

    for (i = 0; i < ka_n; i++) {
        if (ka_seq_ring[i] == seq) {
            unsigned j;
            for (j = i + 1; j < ka_n; j++)
                ka_seq_ring[j - 1] = ka_seq_ring[j];
            ka_n--;
            return 1;
        }
    }
    return 0;
}

/* Outgoing work that the host paces: an in-memory stream (T_INFO, T_SCREEN),
 * a file download (T_GET) and a directory listing (T_LIST) all advance by one
 * packet per incoming ACK.  They are mutually exclusive -- the agent serves one
 * request at a time -- and `wire_ack()` only has to know that *something* is
 * running. */
static void dl_next(void);
static void ls_next(void);

/* Is this incoming packet the host's ACK, or a request from it?
 *
 * T_ACK is 0x10 = 16, which is also T_VERSION, and T_NAK is 0x11 = 17, which is
 * also T_INFO.  The type byte alone cannot tell the ACK apart from a request --
 * and an *empty* 0x10 is exactly what both look like, so "empty" does not
 * settle it either.
 *
 * THE TWO BUGS THIS RULE FIXES
 * ----------------------------
 * 1. Deafness.  The first version kept a *count* of outstanding keepalives and
 *    consumed an ACK whenever type was 0x10 and the count was non-zero.  A
 *    genuine T_VERSION (also 0x10, also empty) was then swallowed and never
 *    dispatched.  Measured on the Pocket8086 after one T_SCREEN mode 0: 200
 *    consecutive version queries ignored, answering only after ~111 empty ACKs
 *    had been pushed at it to drain the count.  Keepalives now carry a sequence
 *    number we choose, and only an ACK echoing one of those is consumed.
 * 2. Upload corruption.  The host ACKs the *terminal* CLOSE of a listing or a
 *    download too, and that ACK arrives after the exchange has already been
 *    marked done -- so it used to be dispatched as a T_VERSION request.  The
 *    agent then sent a one-byte version ACK the host was not waiting for, which
 *    sat in front of the ACK for the next T_OPEN: the host retried T_OPEN, the
 *    agent truncated and re-opened the file under two records, and a 12,036-byte
 *    upload landed on disk as 24,072 bytes.  `dl_wait`/`ls_wait` record "we
 *    sent a frame and its ACK is still owed", so the terminal ACK is consumed
 *    as an ACK, exactly once.
 */
static int wire_ack(unsigned char type, unsigned char seq, unsigned dlen)
{
    if (type == T_ACK && dlen == 0) {
        if (ka_take(seq))                       /* our own keepalive        */
            return 1;
        if (dl_wait) {
            dl_wait = 0;
            if (dl_active)
                dl_next();
            return 1;
        }
        if (ls_wait) {
            ls_wait = 0;
            if (ls_active)
                ls_next();
            return 1;
        }
        if (st_active) {
            if (st_eof_sent) {                  /* the whole stream is done */
                st_active = 0;
                st_eof_sent = 0;
                status_done("sent, waiting");
            } else {
                stream_send_next();             /* next DATA, or the T_EOF  */
            }
            return 1;
        }
    }
    if (type == T_NAK) {
        /* The host refused a frame we sent: give up on that exchange rather
         * than retrying forever. */
        if (dl_active || dl_wait) {
            if (dl_handle >= 0)
                fx_close(dl_handle);
            dl_handle = -1;
            dl_active = 0;
            dl_wait = 0;
            status_done("download refused");
            return 1;
        }
        if (ls_active || ls_wait) {
            fx_dir_close();
            ls_active = 0;
            ls_wait = 0;
            status_done("listing refused");
            return 1;
        }
        if (st_active) {
            st_active = 0;
            st_eof_sent = 0;
            return 1;
        }
    }
    return 0;                                   /* an ordinary request      */
}

/* ------------------------------------------------------------------------- */
/* Receive: accumulate bytes into rxf[] and dispatch whole frames.           */
/* ------------------------------------------------------------------------- */

static void handle_packet(unsigned n);
static void dispatch_frame(void)
{
    int len;

    len = cobs_decode(rxf, (int)rxn, pk);
    rxn = 0;
    if (len >= 4) {
        unsigned got = ((unsigned)pk[len - 2] << 8) | pk[len - 1];
        if (got == crc16(pk, (unsigned)len - 2)) {
            /* A host frame arrived: this is what "connected" means, and it is
             * also where the throughput counter is fed. */
            {
                unsigned long now = GetTickCount();
                unsigned long gap = now - st_last_rx;

                st_last_rx = now;
                if (gap > 250UL && gap < 5000UL) {
                    /* packets are paced by this host, so ~4 per second at best
                     * on a slow line: only a real gap gives a useful rate */
                    unsigned long bps = ((unsigned long)len * 1000UL) / gap;
                    if (bps > st_peak_bps && bps < 100000UL)
                        st_peak_bps = bps;
                }
            }
            /* T_ACK (0x10 = T_VERSION) and T_NAK (0x11 = T_INFO) are told
             * apart from real requests by direction, before dispatch. */
            if (!wire_ack(pk[0], pk[1], (unsigned)(len - 4))) {
                st_rx_packets++;
                st_rx_bytes += (len >= 6) ? (len - 6) : 0;
                handle_packet((unsigned)len);
            }
        } else {
            st_crc_errors++;
            send_packet(T_NAK, pk[1], 0, 0);
        }
    }
}

/* Drain whatever the UART has.  Bounded so one call cannot monopolise time. */
static void rx_poll(void)
{
    unsigned guard;

    /* 512, not 128: at 57600 the 16550 FIFO is full again in 2.8 ms, and this
     * agent only gets to run when Windows schedules it.  Draining as much as
     * possible per call is the difference between an occasional dropped byte
     * and a clean stream on a real 8086. */
    for (guard = 0; guard < 512; guard++) {
        if (!(inport(v_base + 5) & 0x01))       /* no data ready            */
            break;
        {
            unsigned char c = inport(v_base);
            st_rx_raw++;
            if (c == 0) {                       /* frame delimiter          */
                if (rxn > 0)
                    dispatch_frame();
            } else if (rxn < FRAME_MAX) {
                rxf[rxn++] = c;
            } else {
                rxn = 0;                        /* overlong: resync on 0x00 */
            }
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Screen capture through GDI.                                               */
/* ------------------------------------------------------------------------- */

/* ---------------------------------------------------------------------------
 * Screen capture -> PackBits file.
 *
 * Three constraints drove this design, each learned the hard way:
 *
 * 1. MEMORY.  The Pocket8086 has 1 MB and roughly 576 KB free, so a 24 bpp
 *    640x480 frame (900 KB) cannot exist there at all.  The frame is therefore
 *    never held: GetDIBits() converts BAND_ROWS scan lines at a time and each
 *    band is PackBits-encoded straight to the file.
 *
 * 2. COLOUR.  Forcing 8 bpp on a 24 bpp display and letting GDI pick the
 *    palette produced a completely black capture (verified on the QEMU bench):
 *    without a colour table to map into, every pixel came back as index 0.  So
 *    a >8 bpp device gets an explicit 6x6x6 colour cube, and the table that was
 *    actually used is written into the file for the host to render with.
 *
 * 3. RESPONSIVENESS.  The first version streamed the whole frame from inside
 *    the message loop; Windows then stopped scheduling the agent entirely
 *    (version queries went from 40 ms to no answer).  The capture writes a file
 *    and returns, and the host fetches it with the normal paced download.
 *
 * Output file layout ("WXR2"), little-endian:
 *    "WXR2"  width(2) height(2) bpp(2) rows(2) raw_bytes(4) ncol(2) pad(2)
 *    ncol * 3 bytes of RGB palette (empty when bpp > 8)
 *    `rows` PackBits blocks, each preceded by a 2-byte compressed length.
 * Rows are in DIB order (bottom-up) and never share a PackBits run with the
 * next row, so one damaged block cannot desynchronise the rest of the image.
 * ------------------------------------------------------------------------- */

#define SHOT_FILE "SHOT.RLE"
#define SHOT_BAND_ROWS 4         /* scan lines converted per GetDIBits call   */
#define SHOT_MAX_BPL   2048      /* widest converted row (8 bpp x 2048)       */
#define SHOT_SRC_MAX   4096      /* widest row GDI hands us (24 bpp source)   */
#define SHOT_HDR       20

static unsigned char near rowbuf[SHOT_MAX_BPL];
static unsigned char near pbbuf[SHOT_MAX_BPL + 64];   /* PackBits worst +1/128 */
static unsigned char near palbuf[256 * 3];

/* THE BAND BUFFER DOES NOT LIVE IN DGROUP.  (this is what "Insufficient memory
 * to run this application" was about)
 * ---------------------------------------------------------------------------
 * A Win16 program's near data is one segment (DGROUP), and the loader refuses
 * to start the application at all -- with that exact dialog, before any of our
 * code runs -- when it cannot allocate that segment plus the stack.
 *
 * The linker says how much is needed, and it is the number that matters here:
 *
 *   WINX.EXE of 50f66e4 (runs on the Pocket8086)     50,021 bytes
 *   WINX.EXE of a7dc395 (dialog instead of a window) 69,707 bytes
 *
 * The growth is this file's file API, and 17,428 bytes of it were this one
 * buffer, sized for the widest 24 bpp row any bench produces -- while on the
 * Pocket (640x480, 4 bpp) a band needs a few hundred.  So it goes to the global
 * heap, allocated only while a capture runs: far memory, outside DGROUP, and
 * nothing is held between captures.  GetDIBits() already wants a far pointer,
 * so no other code changes shape. */
static unsigned char FAR *bandbuf;       /* from the global heap, per capture  */
static HGLOBAL            bandmem;

static const char *shot_error;   /* why the last capture failed, for T_INFO   */

static void rx_poll(void);       /* the capture loop services the line itself */

/* Returns the number of bytes written to SHOT_FILE, or 0 on failure. */
static unsigned long capture_to_file(void)
{
    HDC          hdcScreen, hdcMem;
    HBITMAP      hbm, hbmOld;
    BITMAPINFO FAR *bi;
    unsigned char FAR *bits;
    unsigned     w, h, bpp, sbpp, file_bpp, bpl, src_bpl, ncol, y, n, i;
    unsigned long raw_bytes, total = 0;
    unsigned char hdr[SHOT_HDR];
    int          fh, ok = 1;

    shot_error = 0;
    hdcScreen = CreateDC("DISPLAY", 0, 0, 0);
    if (!hdcScreen) { shot_error = "CreateDC failed"; return 0; }
    w   = GetDeviceCaps(hdcScreen, HORZRES);
    h   = GetDeviceCaps(hdcScreen, VERTRES);
    bpp = GetDeviceCaps(hdcScreen, BITSPIXEL) * GetDeviceCaps(hdcScreen, PLANES);

    /* Depth.  A palettised device (the 4 bpp VGA on the Pocket8086) must be
     * captured at its own depth: GDI then returns the real hardware palette and
     * the indices mean something.  A deeper device (a 24 bpp SVGA under QEMU)
     * must NOT be forced to 8 bpp with a palette of our own -- measured on the
     * bench, GDI ignores the supplied table, maps colours through its own, and
     * the capture comes back with the right shapes in nonsense colours.  So use
     * 16 bpp RGB555 there: no palette to get wrong, and each pixel is 2 bytes
     * of plain colour. */
    if (bpp < 4) bpp = 4;
    if (w == 0 || h == 0 || h > 2048) {
        shot_error = "bad geometry"; DeleteDC(hdcScreen); return 0;
    }

    /* Two paths, chosen by the display's own depth.  Asking GDI for a depth the
     * device does not use is what produced both failures measured on the bench:
     * 8 bpp with our own colour table came back with the right shapes in
     * nonsense colours (GDI maps through its own table, not the one supplied),
     * and 16 bpp made GetDIBits fail outright.  So: never convert, only repack. */
    if (bpp <= 8) {
        sbpp = bpp;                          /* GDI hands back real indices   */
        file_bpp = bpp;
        ncol = (bpp == 4) ? 16 : 256;
    } else {
        /* Whatever the device really is: 24 bpp on the QEMU bench, 32 bpp on a
         * Wine (X11) screen.  Asking for a depth the device does not use is
         * exactly what made GetDIBits fail here -- the first Wine capture came
         * back as a bare 20-byte header because a 32 bpp screen was asked for
         * 24 bpp.  So take the device's own depth and repack from there. */
        sbpp = bpp;
        file_bpp = 8;                        /* we quantise to our own 332
                                              * palette below, so the indices
                                              * still repeat across a desktop */
        ncol = 256;
    }
    src_bpl = ((w * sbpp + 31) / 32) * 4;
    bpl     = ((w * file_bpp + 31) / 32) * 4;
    if (src_bpl > SHOT_SRC_MAX || bpl > SHOT_MAX_BPL) {
        shot_error = "row too wide"; DeleteDC(hdcScreen); return 0;
    }
    raw_bytes = (unsigned long)bpl * h;

    hdcMem = CreateCompatibleDC(hdcScreen);
    if (!hdcMem) { shot_error = "CreateCompatibleDC"; DeleteDC(hdcScreen); return 0; }
    hbm = CreateCompatibleBitmap(hdcScreen, w, h);
    if (!hbm) { shot_error = "CreateCompatibleBitmap"; DeleteDC(hdcMem);
                DeleteDC(hdcScreen); return 0; }
    hbmOld = SelectObject(hdcMem, hbm);
    BitBlt(hdcMem, 0, 0, w, h, hdcScreen, 0, 0, SRCCOPY);

    /* The band buffer comes from the global heap, not DGROUP (see the comment
     * at its declaration): the widest buffer any of our targets needs is
     * 17 KB, and that is more than this application can afford in its own
     * data segment on the machine with the least memory.  From here on every
     * exit goes through the cleanup at the end of the function, which frees
     * it. */
    bandmem = GlobalAlloc(GMEM_MOVEABLE, SHOT_HDR
                          + (unsigned long)(ncol ? ncol * 4 : 0)
                          + (unsigned long)SHOT_SRC_MAX * SHOT_BAND_ROWS + 1024);
    bandbuf = bandmem ? (unsigned char FAR *)GlobalLock(bandmem) : 0;
    if (!bandbuf) {
        shot_error = "out of memory";
        SelectObject(hdcMem, hbmOld);
        DeleteObject(hbm);
        DeleteDC(hdcMem);
        DeleteDC(hdcScreen);
        if (bandmem) { GlobalFree(bandmem); bandmem = 0; }
        return 0;
    }

    /* header and colour table live in front of the pixels in the band buffer,
     * so a band costs one GetDIBits call and no extra buffer */
    bi = (BITMAPINFO FAR *)bandbuf;
    bits = bandbuf + sizeof(BITMAPINFOHEADER) + (ncol ? ncol * 4 : 0);
    bi->bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi->bmiHeader.biWidth = w;
    bi->bmiHeader.biHeight = (int)h;        /* whole bitmap, bottom-up         */
    bi->bmiHeader.biPlanes = 1;
    bi->bmiHeader.biBitCount = sbpp;
    bi->bmiHeader.biCompression = BI_RGB;
    bi->bmiHeader.biClrUsed = ncol;
    bi->bmiHeader.biClrImportant = 0;
    bi->bmiHeader.biXPelsPerMeter = 0;
    bi->bmiHeader.biYPelsPerMeter = 0;
    bi->bmiHeader.biSizeImage = 0;

    status_start("capturing the screen", h);
    fh = _lcreat(SHOT_FILE, 0);
    if (fh < 0) { shot_error = "cannot create SHOT.RLE"; ok = 0; }

    if (ok) {
        for (i = 0; i < 4; i++) hdr[i] = "WXR2"[i];
        hdr[4] = (unsigned char)(w & 0xFF);       hdr[5] = (unsigned char)(w >> 8);
        hdr[6] = (unsigned char)(h & 0xFF);       hdr[7] = (unsigned char)(h >> 8);
        hdr[8] = (unsigned char)file_bpp;         hdr[9] = 0;
        hdr[10] = (unsigned char)(h & 0xFF);      hdr[11] = (unsigned char)(h >> 8);
        hdr[12] = (unsigned char)(raw_bytes & 0xFF);
        hdr[13] = (unsigned char)((raw_bytes >> 8) & 0xFF);
        hdr[14] = (unsigned char)((raw_bytes >> 16) & 0xFF);
        hdr[15] = (unsigned char)((raw_bytes >> 24) & 0xFF);
        hdr[16] = (unsigned char)(ncol & 0xFF);
        hdr[17] = (unsigned char)(ncol >> 8);
        hdr[18] = 0; hdr[19] = 0;
        _lwrite(fh, (LPSTR)hdr, SHOT_HDR);
    }

    for (y = 0; y < h && ok; y += n) {
        unsigned char FAR *src, *dst;

        n = (h - y < SHOT_BAND_ROWS) ? (h - y) : SHOT_BAND_ROWS;
        bi->bmiHeader.biSizeImage = (DWORD)src_bpl * n;
        if (!GetDIBits(hdcMem, hbm, y, n, bits, bi, DIB_RGB_COLORS)) {
            shot_error = "GetDIBits failed"; ok = 0; break;
        }
        if (y == 0 && ncol && sbpp > 8) {
            /* the palette that matches the 3-3-2 quantisation above */
            static const unsigned char steps[8] = {
                0, 36, 73, 109, 146, 182, 219, 255 };
            for (i = 0; i < 256; i++) {
                palbuf[i * 3 + 0] = steps[(i >> 5) & 7];
                palbuf[i * 3 + 1] = steps[(i >> 2) & 7];
                palbuf[i * 3 + 2] = (unsigned char)((i & 3) * 85);
            }
            _lwrite(fh, (LPSTR)palbuf, (LONG)(ncol * 3));
        } else if (y == 0 && ncol) {
            /* GDI filled in the table it actually used: write it out, in the
             * file's R,G,B order */
            unsigned char FAR *p = (unsigned char FAR *)bi->bmiColors;
            for (i = 0; i < ncol; i++) {
                palbuf[i * 3 + 0] = p[i * 4 + 2];
                palbuf[i * 3 + 1] = p[i * 4 + 1];
                palbuf[i * 3 + 2] = p[i * 4 + 0];
            }
            _lwrite(fh, (LPSTR)palbuf, (LONG)(ncol * 3));
        }

        for (i = 0; i < n && ok; i++) {
            unsigned long plen;
            unsigned char lb[2];

            src = bits + (unsigned long)i * src_bpl;
            if (file_bpp == 8 && sbpp > 8) {
                /* BGR (the DIB byte order, 3 or 4 bytes per pixel depending on
                 * the device) -> 3-3-2 index.  Quantising to our own palette
                 * keeps a flat desktop a single index, so PackBits still wins;
                 * converting to 16 bpp instead preserved every pixel's noise
                 * and the file grew to 2 MB. */
                unsigned char *o = rowbuf;
                unsigned step = sbpp / 8;

                for (dst = src; dst < src + (unsigned long)w * step;
                     dst += step) {
                    *o++ = (unsigned char)((dst[2] & 0xE0)
                                         | ((dst[1] >> 3) & 0x1C)
                                         | (dst[0] >> 6));
                }
                while (o < rowbuf + bpl) *o++ = 0;     /* row padding        */
            } else {
                for (dst = rowbuf; dst < rowbuf + bpl; ) *dst++ = *src++;
            }
            plen = pb_pack(rowbuf, bpl, pbbuf, sizeof pbbuf);
            if (plen == 0) { shot_error = "RLE overflow"; ok = 0; break; }
            lb[0] = (unsigned char)(plen & 0xFF);
            lb[1] = (unsigned char)(plen >> 8);
            _lwrite(fh, (LPSTR)lb, 2);
            _lwrite(fh, (LPSTR)pbbuf, (LONG)plen);
            total += plen + 2;
        }

        status_step(y + n, h);

        /* One ping per band, only when the wire has been quiet for a while: it
         * keeps the host's read deadline alive and tells it the capture is
         * still progressing.  A fast capture (the whole QEMU screen in well
         * under a second) produces none at all, which is the point -- every
         * ping costs a packet and a round trip. */
        if ((unsigned long)(GetTickCount() - st_ms) > 1000UL)
            keepalive();

        /* SERVICE THE LINE WHILE CAPTURING.  Without this the ACKs for the
         * pings above queue up in the UART until the capture returns, and any
         * that no longer matches a ring entry is then dispatched as a real
         * request (T_ACK is 0x10 and so is T_VERSION), which put an unsolicited
         * version ACK in front of the host's next reply and desynchronised the
         * session.  Measured: the agent answered a second capture and was deaf
         * to everything after it.  Pumping here consumes each ping ACK while
         * its sequence number is still recorded. */
        tx_drain();
        rx_poll();

        /* let Windows breathe once per band */
        {
            MSG m;
            while (PeekMessage(&m, 0, 0, 0, PM_REMOVE)) {
                TranslateMessage(&m);
                DispatchMessage(&m);
            }
        }
    }

    if (fh >= 0) _lclose(fh);
    if (ok) total += SHOT_HDR + (unsigned long)ncol * 3;

    SelectObject(hdcMem, hbmOld);
    DeleteObject(hbm);
    DeleteDC(hdcMem);
    DeleteDC(hdcScreen);
    GlobalUnlock(bandmem);
    GlobalFree(bandmem);
    bandmem = 0;
    bandbuf = 0;
    if (ok) {
        char msg[40];
        char *d = msg;
        const char *s = "captured ";
        while (*s) *d++ = *s++;
        d = put_ul(d, total, 1, '0');
        for (s = " bytes"; *s; ) *d++ = *s++;
        *d = 0;
        status_done(msg);
    } else {
        status_done(shot_error ? shot_error : "capture failed");
    }
    return ok ? total : 0;
}

/* ------------------------------------------------------------------------- */
/* Files: paths, CRC-32, upload records, downloads and listings.             */
/*                                                                           */
/* Everything here speaks the payload layouts of PROTOCOL.md unchanged, so    */
/* host.py (and mountfs.py on top of it) drives this agent exactly as it      */
/* drives XC.COM.  What differs is *when*: a DOS agent loops and blocks until */
/* the host ACKs, this one advances one packet per incoming ACK from the      */
/* message loop.  download and listing are therefore state machines, not      */
/* loops -- see wire_ack() for where they are stepped.                       */
/* ------------------------------------------------------------------------- */

/* The whole-file CRC-32 (zlib polynomial, reflected), byte for byte the same
 * as xc_proto.c's crc32_upd(), so host.py's zlib.crc32 matches it. */
static unsigned long crc32_upd(unsigned long crc, const unsigned char *d,
                               unsigned n)
{
    unsigned i;
    int b;

    crc ^= 0xFFFFFFFFUL;
    for (i = 0; i < n; i++) {
        crc ^= (unsigned long)d[i];
        for (b = 0; b < 8; b++)
            crc = (crc & 1UL) ? ((crc >> 1) ^ 0xEDB88320UL) : (crc >> 1);
    }
    return crc ^ 0xFFFFFFFFUL;
}

/* Open uploads (T_OPEN / T_DATA / T_CLOSE), same table and semantics as XC.COM:
 * the newest open record is the one that receives DATA. */
typedef struct {
    int           used;
    int           handle;
    unsigned long crc;
    unsigned long bytes;
    unsigned long last_ms;      /* GetTickCount() of the last DATA accepted   */
} rec_t;


static rec_t recs[MAX_REC];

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
        fx_close(r->handle);
        r->used = 0;
    }
}

/* Is an upload in progress?  The status window asks, because this is the one
 * kind of transfer that must keep the CPU to itself.  See the WM_TIMER code:
 * it used to test only dl_active/ls_active, so during an UPLOAD -- the case
 * where the host is pushing bytes at us -- the once-a-second WINX.DAT write and
 * the GDI repaint both still ran. */
static int upload_active(void)
{
    int i;

    for (i = 0; i < MAX_REC; i++)
        if (recs[i].used)
            return 1;
    return 0;
}

/* PATH RESOLUTION
 * ---------------
 * The host sends the path it was given, which is usually relative ("README.TXT").
 * It must not land in whatever directory Windows happens to consider current
 * (that is C:\WINDOWS for a program started from Program Manager), it must land
 * next to the agent -- that is what makes `host.py upload WINX.EXE` predictable.
 *
 * The first attempt prefixed the agent's own directory onto every relative
 * path.  That worked on DOS paths and failed the moment the module path was a
 * long one: under Wine the EXE lives at "Z:\home\...\winx32\WINX32.EXE", and an
 * 80-byte buffer truncated it into a path that did not exist, so every open and
 * every FindFirstFile failed.  So instead of prefixing, the agent simply
 * *changes to* its own directory once at start-up and passes relative paths
 * through untouched.  No buffer, no truncation, and `T_EXEC`'s commands then
 * run there too, which is the directory an operator would expect.
 */
static char v_agentdir[260] = "";       /* where the agent was started from   */
static char namebuf[144];               /* one resolved payload path          */

static void agent_dir_init(void)
{
#ifdef WINX_WIN32
    char exe[MAX_PATH];
#else
    char exe[144];
#endif
    unsigned i, last = 0;
    int have;

#ifdef WINX_WIN32
    have = GetModuleFileNameA(0, exe, sizeof exe) != 0;
#else
    have = GetModuleFileName(0, exe, sizeof exe) != 0;
#endif
    if (!have)
        return;
    for (i = 0; exe[i]; i++)
        if (exe[i] == '\\' || exe[i] == '/')
            last = i;
    if (last == 0)                      /* no directory part: nothing to do  */
        return;
    for (i = 0; i < last && i + 1 < sizeof v_agentdir; i++)
        v_agentdir[i] = exe[i];
    v_agentdir[i] = 0;
    if (v_agentdir[0])
        (void)fx_chdir(v_agentdir);     /* best effort: keep going either way */
}

/* Copy a payload path into namebuf, so the caller has a NUL-terminated string
 * that survives past the next frame (pk[] is reused). */
static char *path_resolve(const unsigned char *d, unsigned n)
{
    unsigned i = 0;

    while (i < n && i + 1 < sizeof namebuf) {
        namebuf[i] = (char)d[i];
        i++;
    }
    namebuf[i] = 0;
    return namebuf;
}

/* --- T_GET: download, one DATA packet per incoming ACK ------------------
 *
 * WHY NOT REUSE stream_start()/st_*
 * ---------------------------------
 * The in-memory stream (T_INFO, T_SCREEN) owns a pointer that must stay valid
 * until the host has ACKed the T_EOF, so every caller hands it a static buffer.
 * A file cannot be held in memory here (a 640 KB file on a 1 MB machine), so a
 * download reads the next chunk from the handle as it goes.  Two state
 * machines, one per need, and the capture/info path stays untouched.
 */

static unsigned char  dl_seq;
static unsigned long  dl_total;
static unsigned long  dl_crc;
static unsigned       dl_time, dl_date;
static unsigned char  fbuf[CHUNK];          /* one DATA payload at a time   */

static void dl_finish(void)
{
    unsigned char tail[8];

    tail[0] = (unsigned char)(dl_crc >> 24);
    tail[1] = (unsigned char)((dl_crc >> 16) & 0xFF);
    tail[2] = (unsigned char)((dl_crc >> 8) & 0xFF);
    tail[3] = (unsigned char)(dl_crc & 0xFF);
    tail[4] = (unsigned char)(dl_time & 0xFF);
    tail[5] = (unsigned char)((dl_time >> 8) & 0xFF);
    tail[6] = (unsigned char)(dl_date & 0xFF);
    tail[7] = (unsigned char)((dl_date >> 8) & 0xFF);
    send_packet(T_CLOSE, 0, tail, 8);
    if (dl_handle >= 0)
        fx_close(dl_handle);
    dl_handle = -1;
    dl_active = 0;
    dl_wait = 1;                            /* its ACK is still to come      */
    status_done("sent a file");
}

static void dl_next(void)
{
    unsigned got;

    if (!dl_active)
        return;
    if (dl_handle < 0) {
        dl_finish();                            /* missing/unopenable file  */
        return;
    }
    got = fx_read(dl_handle, fbuf, CHUNK);
    if (got == 0) {
        dl_finish();
        return;
    }
    dl_crc = crc32_upd(dl_crc, fbuf, got);
    dl_total += got;
    send_packet(T_DATA, dl_seq++, fbuf, got);
    dl_wait = 1;                            /* one ACK per DATA             */
    st_ms = GetTickCount();
    status_step(dl_total, 0);                   /* count up: size unknown   */
}

/* Start a download: ACK, open, and send the first packet.  A file that cannot
 * be opened still ends with a CLOSE carrying a zero CRC, which host.py reads as
 * an empty file -- exactly what XC.COM's serve_get() does for a missing one. */
static void dl_start(const char *name, unsigned char seq)
{
    unsigned dummy_date = 0, dummy_time = 0;

    if (dl_active)                              /* one transfer at a time   */
        return;
    dl_seq = 0;
    dl_wait = 0;
    dl_total = 0;
    dl_crc = 0;
    dl_time = dl_date = 0;
    dl_handle = fx_open_read(name);
    if (dl_handle >= 0) {
        fx_getftime(dl_handle, &dummy_date, &dummy_time);
        dl_date = dummy_date;
        dl_time = dummy_time;
    }
    send_ack(seq, 0, 0);
    dl_active = 1;
    st_ms = GetTickCount();
    status_start("sending a file", 0);
    dl_next();
}

/* --- T_LIST: one ENTRY packet per incoming ACK --------------------------
 *
 * A directory listing cannot be a `while` loop here either: each ENTRY is an
 * ACKed packet, and blocking until the host answers would stop Windows from
 * scheduling anything else.  So the cursor stays open across returns and one
 * step is taken per ACK -- the same shape as the download above.
 */

static void ls_next(void)
{
    fxent_t ent;
    unsigned char buf[32];
    unsigned char *p;
    unsigned i, n;

    if (!ls_active)
        return;
    if (!fx_dir_next(&ent)) {
        /* end of listing: CLOSE is the terminator host.Link.list_dir expects */
        send_packet(T_CLOSE, 0, 0, 0);
        fx_dir_close();
        ls_active = 0;
        ls_wait = 1;                        /* its ACK is still to come      */
        status_done("listed a directory");
        return;
    }
    p = buf;
    *p++ = ent.attr;
    *p++ = (unsigned char)(ent.size & 0xFF);
    *p++ = (unsigned char)((ent.size >> 8) & 0xFF);
    *p++ = (unsigned char)((ent.size >> 16) & 0xFF);
    *p++ = (unsigned char)((ent.size >> 24) & 0xFF);
    *p++ = (unsigned char)(ent.dtime & 0xFF);
    *p++ = (unsigned char)((ent.dtime >> 8) & 0xFF);
    *p++ = (unsigned char)(ent.ddate & 0xFF);
    *p++ = (unsigned char)((ent.ddate >> 8) & 0xFF);
    for (i = 0; i < 12 && ent.name[i]; i++)
        *p++ = (unsigned char)ent.name[i];
    n = (unsigned)(p - buf);            /* 9 + name length, no terminator    */
    send_packet(T_ENTRY, 0, buf, n);
    ls_wait = 1;                            /* one ACK per ENTRY            */
    st_ms = GetTickCount();
}

/* ------------------------------------------------------------------------- */

/* ------------------------------------------------------------------------- */
/* Packet dispatch — same numbers, same payloads.                            */
/* ------------------------------------------------------------------------- */

static char infobuf[STATUS_LINES * STATUS_LINE_MAX + 128];

/* T_EXEC capture buffer.  stream_start() needs the bytes to stay valid until
 * the host ACKs the T_EOF, so it is allocated once and kept -- freeing it when
 * the stream ends would have to know which stream ended.  8 KB, and it lives on
 * the global heap rather than in DGROUP: on the machine this has to run on,
 * 8 KB of near data is the difference between a window and "Insufficient memory
 * to run this application".  It is 8 KB of far memory, once. */
static unsigned char FAR *execbuf;
static HGLOBAL            execmem;

/* The trampoline: a small block of machine code the HOST uploads and this agent
 * calls (T_LOAD/T_CALL).  It exists because of the one thing this agent cannot
 * do well: read the UART.  It only gets the CPU when Windows schedules it, and
 * on an 8086 a single GDI repaint or disk write is longer than the 16550's FIFO
 * at any useful speed.  Code running from here can hold the CPU in a tight
 * `in`/`out` loop for as long as one frame needs -- which is exactly what
 * XC.COM does and why it never overruns.
 *
 * A block, not a driver: max 512 bytes, one entry point at offset 0, must
 * return, must not touch DOS or GDI.  See docs/wiki/winx-trampoline.md for the
 * calling convention, and tools/tramp/ for the shipped blocks. */
#define TRAMP_MAX 512
static unsigned char FAR *tramp_buf;
static HGLOBAL            tramp_mem;
/* WHY THERE IS NO CODE ALIAS HERE (a measured dead end)
 * ----------------------------------------------------
 * GlobalLock() returns a DATA selector, and since the 80286 a read/write data
 * segment is not executable, so `call far` into one raises a general protection
 * fault.  The obvious cure is AllocDStoCSAlias(), the documented Win16 way to
 * run bytes out of a heap block -- and it does NOT work here either: with the
 * alias the fault simply moved one instruction, from the `mov es,si` on the
 * data selector (0001:15B3) to the `call word far [es:si]` on the code alias
 * (0001:15B7), i.e. Windows refused to transfer control to memory it did not
 * load as an executable segment.
 *
 * Conclusion: on a PROTECTED-MODE Windows there is no supported way to execute
 * a block we allocated, so T_LOAD/T_CALL refuse instead of faulting (see
 * tramp_settable).  On a REAL-MODE Windows (3.0 on the 8086 -- the machine this
 * was written for) segments carry no protection at all and the same call is
 * simply correct.
 */
#ifdef WINX_WIN32_TRAMP
static int                tramp_fixed;   /* GlobalFix()'d, so it cannot move */
#endif
static unsigned           tramp_len;
/* Frame count of the last T_CALL: the block reports a failure by leaving its
 * count at zero, which is something a host can check without another packet. */
static unsigned           tramp_frames;

/* Is executing an uploaded block possible at all on this Windows?
 *
 * PROTECTED MODE: no.  Measured both ways on the WfWg 3.11 bench with a 4-byte
 * block that only does `mov ax,42 / retf`:
 *   - calling the heap block's own data selector   -> #GP at the `mov es,si`
 *   - calling an AllocDStoCSAlias() code alias     -> #GP at the far `call`
 * Windows will not transfer control into memory it did not load as an
 * executable segment, and Win16 offers no API that changes that.  Rather than
 * fault (which kills the agent and needs a human), T_LOAD/T_CALL report
 * "unsupported" through a status byte.
 *
 * REAL MODE (Windows 3.0 on the 8086, i.e. the Pocket8086): segments carry no
 * protection, every selector is the same flat 1 MB, and the call is correct.
 * That machine is the reason this feature exists. */
static int tramp_usable(void)
{
#ifdef WINX_WIN32
    return 0;
#else
    return !WINX_PMODE;
#endif
}

/* The trampoline's far buffer: one TRAMP_MAX segment, allocated on first use.
 * It lives outside DGROUP for the same reason the capture buffers do -- see
 * the note at bandbuf -- because 512 bytes of near data is not something this
 * application can afford on the machine with the least memory. */
static unsigned char FAR *tramp_get(void)
{
    if (!tramp_buf) {
        tramp_mem = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, TRAMP_MAX);
        if (tramp_mem)
            tramp_buf = (unsigned char FAR *)GlobalLock(tramp_mem);
    }
#ifdef WINX_WIN32_TRAMP
    if (tramp_buf && !tramp_fixed) {
        /* GlobalFix so GlobalCompact cannot move the block out from under the
         * segment that is about to be called. */
        GlobalFix(tramp_mem);
        tramp_fixed = 1;
    }
#endif /* WINX_WIN32_TRAMP */
    return tramp_buf;
}

/* Call the uploaded block and return the frame count it reports.
 *
 * THE CALLING CONVENTION (also in docs/wiki/winx-trampoline.md):
 *
 *   entry:  far call to codealias:0000; `retf` returns
 *   CX      = maximum frames to handle (0 = as many as it can)
 *   DX      = the UART base (0x3F8), so the block need not hard-code it
 *   returns AX = frames handled
 *   must preserve DS, SS, BP, SP.  ES, SI, DI, BX are free.
 *
 * There is deliberately NO scratch word.  The first version handed the block
 * "ES:BX = agent DGROUP:counter" to write its result into, which silently
 * depended on ES being the agent's data selector -- and the moment the call
 * target became a CODE alias (see tramp_cs) that was no longer true.  AX is
 * enough, and the pragma's `value [ax]` hands it straight back.
 *
 * Inline assembly because Win16 has no such API, and Watcom's `:>` far-pointer
 * operator cannot express "far call through a computed pointer".  The pragma
 * sits on the declaration, which is how xcserial.h does inport()/outport() and
 * what this compiler requires -- a pragma after the definition is a duplicate
 * symbol error, not a hint.
 */
#ifndef WINX_WIN32
/* Argument -> register mapping, in parameter order.  Getting this list wrong
 * is not a type error and not a warning: the first version put `frames` into
 * AX, which is the OFFSET, so the block was entered at offset 1 instead of 0 --
 * past its `push bp` -- and the stray `retf` hung the agent on the bench.
 *
 * NOTE the asm form: `call far ptr [es:si]` (26 FF 1C).  Two earlier spellings
 * failed in instructive ways:
 *   `call far ptr es:[si]`  is what you get when the selector is written before
 *                           the brackets; the assembler builds a different
 *                           memory operand and it faults.
 *   `call far es:si`        is rejected: "Missing 'PTR' operator"
 *
 *   seg       -> SI   (the block's CODE alias, not its data selector)
 *   off       -> AX   (the block's entry offset, 0)
 *   frames    -> CX   (max frames it may handle)
 *   base      -> DX   (UART base)
 */
unsigned tramp_call_far(unsigned seg, unsigned off, unsigned frames,
                        unsigned base);
#pragma aux tramp_call_far = \
    "push es"              \
    "mov  es, si"          \
    "mov  si, ax"          \
    "call far ptr [es:si]" \
    "pop  es"              \
    parm [si] [ax] [cx] [dx] value [ax] modify [si cx dx];
#endif

/* Run the block.  Kept separate from the packet handler so the contract above
 * is in one place. */
static unsigned tramp_run(unsigned max_frames)
{
#ifdef WINX_WIN32
    /* The trampoline is a Win16 idea: it exists because a Win16 agent only gets
     * the CPU when Windows schedules it, and because `in`/`out` reach the real
     * UART there.  A Win32 build has no segmented far call to make (FP_SEG and
     * the `far` keyword mean nothing), and its port is a CreateFile handle, not
     * a chip a block could poke.  So the feature is absent by construction, and
     * T_LOAD/T_CALL answer "unsupported" through the normal NAK path. */
    (void)max_frames;
    return 0;
#else
    if (!tramp_buf || tramp_len == 0)
        return 0;
    tramp_frames = 0;
    tramp_frames = tramp_call_far(
        (unsigned)FP_SEG((void FAR *)tramp_buf),  /* seg     -> SI            */
        0,                                        /* off     -> AX: entry is 0 */
        (unsigned)(max_frames & 0xFF),            /* frames  -> CX            */
        (unsigned)v_base);                        /* UART    -> DX            */
    return tramp_frames & 0xFFFF;
#endif
}

/* Returns the T_EXEC buffer, or 0 if the machine has no 8 KB to spare. */
static unsigned char FAR *execbuf_get(void)
{
    if (!execbuf) {
        execmem = GlobalAlloc(GMEM_MOVEABLE, EXEC_MAX);
        if (execmem)
            execbuf = (unsigned char FAR *)GlobalLock(execmem);
    }
    return execbuf;
}

static void handle_packet(unsigned n)
{
    unsigned char type = pk[0];
    unsigned char seq  = pk[1];
    unsigned dlen      = n - 4;
    unsigned char *d   = pk + 2;
    unsigned char ver;

    switch (type) {
    /* ---------------------------------------------------------------- */
    /* Upload: T_OPEN creates and registers, T_DATA appends, T_CLOSE      */
    /* verifies the whole-file CRC-32 and applies the v1 timestamp.       */
    /* Same payloads and same status bytes as XC.COM's handler so host.py */
    /* cannot tell the two agents apart.                                 */
    /* ---------------------------------------------------------------- */
    case T_OPEN: {
        rec_t *r;
        int i;

        path_resolve(d, dlen);

        /* RECLAIM A STALE RECORD BEFORE REFUSING.
         *
         * MAX_REC is 4 and a record is only released by T_CLOSE, so an upload
         * whose host died -- or whose operator pressed Ctrl-C, which is the same
         * thing from here -- leaves its record latched and its file handle open.
         * Four of those and every later T_OPEN is NAKed, and since host.py
         * retries T_OPEN forever the link is wedged: measured on the Pocket8086,
         * two interrupted uploads were enough to make a 23 KB upload impossible
         * ("no ACK for packet type 1", 4000 retries).  The agent still answered
         * T_INFO the whole time, so it was not deaf -- just full.
         *
         * A record that has seen no DATA for UPLOAD_IDLE_MS is dead: its host
         * cannot still be sending, because every DATA is ACKed.  Reclaiming it
         * costs a partially written file, which is what the abandoned upload
         * left on disk anyway.  Same idea as paced_poll()'s watchdog, and it
         * keeps the table from being a one-shot resource. */
        for (i = 0; i < MAX_REC; i++) {
            if (recs[i].used
                && (unsigned long)(GetTickCount() - recs[i].last_ms)
                   > UPLOAD_IDLE_MS) {
                fx_close(recs[i].handle);
                recs[i].used = 0;
            }
        }

        for (i = 0; i < MAX_REC; i++)
            if (!recs[i].used)
                break;
        if (i == MAX_REC) {                 /* table full: refuse loudly     */
            send_packet(T_NAK, seq, 0, 0);
            break;
        }
        r = &recs[i];
        r->handle = fx_open_write(namebuf);
        r->crc = 0;
        r->bytes = 0;
        r->last_ms = GetTickCount();
        r->used = 1;
        if (r->handle < 0) {
            r->used = 0;
            send_packet(T_NAK, seq, 0, 0);
            break;
        }
        status_start("receiving a file", 0);
        send_ack(seq, 0, 0);
        break;
    }

    case T_DATA: {
        rec_t *r = cur_rec();
        unsigned put;

        if (!r) {
            send_packet(T_NAK, seq, 0, 0);
            break;
        }
        put = fx_write(r->handle, d, dlen);
        if (put != dlen) {
            send_packet(T_NAK, seq, 0, 0);
            break;
        }
        r->crc = crc32_upd(r->crc, d, dlen);
        r->bytes += dlen;
        r->last_ms = GetTickCount();
        status_step(r->bytes, 0);       /* count up; the size is unknown     */
        send_ack(seq, 0, 0);
        /* DO NOT PUMP THE UART FROM INSIDE THIS HANDLER.
         *
         * The idea is tempting: the host is stop-and-wait, so the next DATA is
         * already leaving while this ACK goes back, and reading it now would
         * avoid the round trip through the message loop where bytes get lost.
         *
         * It is wrong, and it corrupts the transfer.  `pk` is the decoded
         * packet buffer and this handler is still reading `d`/`dlen` out of it;
         * pumping calls dispatch_frame() -> cobs_decode(..., pk) -> the buffer
         * now holds a DIFFERENT packet.  Measured on the WfWg 3.11 bench: the
         * very next frame was processed with the wrong crc/length fields, the
         * upload never acknowledged, and host.py retried T_OPEN until it timed
         * out.  The receive path is not re-entrant and making it so would mean
         * a packet queue.
         *
         * The real cure for upload pacing is the one that is already there:
         * don't do slow work between frames (see the WM_TIMER note), and let
         * the host pace itself. */
        break;
    }

    case T_CLOSE: {
        rec_t *r = cur_rec();
        unsigned char st = 1;

        if (r) {
            if (dlen >= 4) {
                unsigned long want = ((unsigned long)d[0] << 24)
                                   | ((unsigned long)d[1] << 16)
                                   | ((unsigned long)d[2] << 8)
                                   | (unsigned long)d[3];
                st = (want == r->crc) ? 0 : 1;
            } else {
                st = 0;
            }
            if (dlen >= 8 && r->handle >= 0) {
                /* v1 extended CLOSE: time(2 LE) date(2 LE) after the CRC, so
                 * an uploaded file keeps the host's timestamp on the target. */
                unsigned t  = (unsigned)d[4] | ((unsigned)d[5] << 8);
                unsigned dt = (unsigned)d[6] | ((unsigned)d[7] << 8);
                fx_setftime(r->handle, dt, t);
            }
            rec_release(r);
        }
        status_done(st ? "upload CRC mismatch" : "received a file");
        send_ack(seq, &st, 1);
        break;
    }

    /* ---------------------------------------------------------------- */
    /* Download and listing: both ACK first and then advance one packet   */
    /* per incoming ACK (see wire_ack()).                                 */
    /* ---------------------------------------------------------------- */
    case T_GET:
        dl_start(path_resolve(d, dlen), seq);
        break;

    case T_LIST:
        if (ls_active) {                    /* one listing at a time         */
            send_packet(T_NAK, seq, 0, 0);
            break;
        }
        send_ack(seq, 0, 0);
        if (fx_dir_open(path_resolve(d, dlen)) < 0) {
            /* A directory DOS cannot open still gets a proper terminator, so
             * the host sees "empty" rather than a timeout. */
            send_packet(T_CLOSE, 0, 0, 0);
            break;
        }
        ls_active = 1;
        ls_wait = 0;
        st_ms = GetTickCount();
        status_start("listing a directory", ACT_NONE);
        ls_next();
        break;

    /* ---------------------------------------------------------------- */
    /* Ranged I/O: the pair mountfs.py is built on.                       */
    /* ---------------------------------------------------------------- */
    case T_PREAD: {
        unsigned long off;
        unsigned want, got;
        int h;

        if (dlen < 6) {
            send_ack(seq, 0, 0);
            break;
        }
        off  = (unsigned long)d[0] | ((unsigned long)d[1] << 8)
             | ((unsigned long)d[2] << 16) | ((unsigned long)d[3] << 24);
        want = (unsigned)d[4] | ((unsigned)d[5] << 8);
        if (want > CHUNK)
            want = CHUNK;
        h = fx_open_read(path_resolve(d + 6, dlen - 6));
        if (h < 0) {                        /* missing file reads as empty   */
            send_ack(seq, 0, 0);
            break;
        }
        if (fx_seek(h, off) < 0) {
            fx_close(h);
            send_ack(seq, 0, 0);
            break;
        }
        got = fx_read(h, fbuf, want);
        fx_close(h);
        send_ack(seq, fbuf, got);
        break;
    }

    case T_PWRITE: {
        unsigned long off;
        unsigned i = 4, bn;
        const unsigned char *bytes;
        unsigned char st = 1;
        int h;

        if (dlen < 6) {
            send_ack(seq, 0, 0);
            break;
        }
        off = (unsigned long)d[0] | ((unsigned long)d[1] << 8)
            | ((unsigned long)d[2] << 16) | ((unsigned long)d[3] << 24);
        while (i < dlen && d[i])            /* the name ends at the NUL      */
            i++;
        path_resolve(d + 4, i - 4);
        bn = (i < dlen) ? (dlen - (i + 1)) : 0;
        bytes = d + ((i < dlen) ? i + 1 : dlen);
        h = fx_open_rw(namebuf, 1);         /* create when missing           */
        if (h >= 0) {
            if (fx_seek(h, off) >= 0) {
                if (bn == 0) {
                    /* zero-length write: truncate here (host.py's
                     * truncate()/create_empty() rely on it) */
                    if (fx_truncate(h, off) == 0)
                        st = 0;
                } else if (fx_write(h, bytes, bn) == bn) {
                    st = 0;
                }
            }
            fx_close(h);
        }
        send_ack(seq, &st, 1);
        break;
    }

    /* ---------------------------------------------------------------- */
    /* Small name operations: 1-byte status, like xc.c.                   */
    /* ---------------------------------------------------------------- */
    case T_MKDIR: {
        unsigned char st = (unsigned char)(fx_mkdir(path_resolve(d, dlen)) == 0
                                           ? 0 : 1);
        send_ack(seq, &st, 1);
        break;
    }
    case T_RMD: {
        unsigned char st = (unsigned char)(fx_rmdir(path_resolve(d, dlen)) == 0
                                           ? 0 : 1);
        send_ack(seq, &st, 1);
        break;
    }
    case T_DEL: {
        unsigned char st = (unsigned char)(fx_delete(path_resolve(d, dlen)) == 0
                                           ? 0 : 1);
        send_ack(seq, &st, 1);
        break;
    }
    case T_REN: {
        char oldbuf[80];
        unsigned i = 0, k = 0;
        unsigned char st = 1;

        while (i < dlen && d[i])            /* payload: old NUL new          */
            i++;
        if (i < dlen) {
            /* Both names need resolving, but path_resolve() returns one shared
             * buffer, so the first result is copied out before the second. */
            const char *first = path_resolve(d, i);
            while (first[k] && k + 1 < sizeof oldbuf) {
                oldbuf[k] = first[k];
                k++;
            }
            oldbuf[k] = 0;
            path_resolve(d + i + 1, dlen - (i + 1));
            if (fx_rename(oldbuf, namebuf) == 0)
                st = 0;
        }
        send_ack(seq, &st, 1);
        break;
    }

    /* ---------------------------------------------------------------- */
    /* T_MSG / T_RAW: there is no DOS screen under Windows, so the text    */
    /* goes to the status window's activity line.  ACKing (rather than     */
    /* NAKing) is what makes host.py's transfer summary quiet instead of   */
    /* silently swallowed.                                                 */
    /* ---------------------------------------------------------------- */
    case T_MSG:
    case T_RAW: {
        char msg[STATUS_LINE_MAX];
        unsigned i, n = dlen;

        if (n > sizeof msg - 1)
            n = (unsigned)sizeof msg - 1;
        for (i = 0; i < n; i++) {
            unsigned char c = d[i];
            msg[i] = (c == '\r' || c == '\n' || c < 32) ? ' ' : (char)c;
        }
        while (n > 0 && msg[n - 1] == ' ')
            n--;
        msg[n] = 0;
        if (n) {
            status_start(msg, ACT_NONE);
            status_done(msg);
        }
        send_ack(seq, 0, 0);
        break;
    }

    case T_VERSION:
        ver = WINX_VERSION;
        send_ack(seq, &ver, 1);
        break;

    case T_INFO: {
        char *p = infobuf;
        char *s = EXE_NAME " " "1.0 win16 COM1 ";
        int   i;

        for (; *s; ) *p++ = *s++;
        for (s = v_baud; *s; ) *p++ = *s++;
        for (s = " baud proto "; *s; ) *p++ = *s++;
        *p++ = (char)('0' + WINX_VERSION % 10);
        for (s = " win3.0 pumped" "\r\n"; *s; ) *p++ = *s++;

        /* The rest is the same text the window shows, so a host can read the
         * build, the connection state and what the agent is doing without a
         * human looking at the screen.  CRLF-separated for terminals. */
        for (i = 0; i < STATUS_LINES; i++) {
            status_line((unsigned)i, p);
            while (*p) p++;
            *p++ = '\r';
            *p++ = '\n';
        }
        *p = 0;
        send_ack(seq, 0, 0);
        stream_start((unsigned char *)infobuf, (unsigned long)(p - infobuf));
        break;
    }

    case T_SCREEN: {
        unsigned char mode = (dlen >= 1) ? d[0] : 0;

        if (mode == 9) {
            /* Mode 9 asks for the B800 text page that XC.COM reports, so the
             * two agents can be compared byte for byte.  Windows protects that
             * memory, though: 0xB8000000 is a real-mode far pointer and the
             * selector is not valid in protected mode, so dereferencing it is a
             * general-protection fault -- which Windows presents as "An error
             * has occurred in your application".  Only a real-mode Windows
             * (3.0 on the 8086) can do it; a protected-mode one must refuse. */
            if (WINX_PMODE) {
                static char msg[] = "ERR mode 9 needs real-mode Windows";
                send_ack(seq, 0, 0);
                stream_start((unsigned char *)msg,
                         (unsigned long)sizeof msg - 1);
                break;
            }
            {
                unsigned char far *scr = (unsigned char far *)0xB8000000L;
                unsigned i;
                static unsigned char page[4000];

                for (i = 0; i < 4000; i++)
                    page[i] = scr[i];
                send_ack(seq, 0, 0);
                stream_start(page, 4000UL);
            }
            break;
        }
        if (mode == 2) {
            char rep[32], *p = rep, *s;
            int w, h, bpp;

            {
                HDC hdc = CreateDC("DISPLAY", 0, 0, 0);
                w = hdc ? GetDeviceCaps(hdc, HORZRES) : 0;
                h = hdc ? GetDeviceCaps(hdc, VERTRES) : 0;
                bpp = hdc ? GetDeviceCaps(hdc, BITSPIXEL) *
                            GetDeviceCaps(hdc, PLANES) : 0;
                if (hdc) DeleteDC(hdc);
            }
            for (s = "win "; *s; ) *p++ = *s++;
            if (w >= 1000) *p++ = (char)('0' + w / 1000);
            if (w >= 100)  *p++ = (char)('0' + (w / 100) % 10);
            if (w >= 10)   *p++ = (char)('0' + (w / 10) % 10);
            *p++ = (char)('0' + w % 10);
            *p++ = 'x';
            if (h >= 100)  *p++ = (char)('0' + h / 100);
            if (h >= 10)   *p++ = (char)('0' + (h / 10) % 10);
            *p++ = (char)('0' + h % 10);
            *p++ = ' ';
            *p++ = (char)('0' + bpp / 10);
            *p++ = (char)('0' + bpp % 10);
            *p++ = 'b';
            *p++ = 'p';
            send_ack(seq, 0, 0);
            stream_start((unsigned char *)rep, (unsigned long)(p - rep));
            break;
        }
        /* mode 0: capture to SHOT.RLE and report; the host fetches the file
         * with a normal paced download, which keeps the agent responsive. */
        {
            unsigned long wrote;
            char rep[48];
            char *p2 = rep;

            send_ack(seq, 0, 0);          /* say "starting" before the work   */
            tx_drain();
            wrote = capture_to_file();
            if (wrote) {
                char *t = "WXR2 SHOT.RLE ";
                while (*t) *p2++ = *t++;
                {
                    unsigned long v = wrote, div = 1000000000UL;
                    int started = 0;
                    while (div) {
                        unsigned d = (unsigned)(v / div);
                        if (d || started || div == 1) {
                            *p2++ = (char)('0' + d);
                            started = 1;
                        }
                        v %= div;
                        div /= 10;
                    }
                }
                *p2++ = 'B';
            } else {
                char *t = "ERR ";
                while (*t) *p2++ = *t++;
                if (shot_error) { char *e = (char *)shot_error;
                                  while (*e) *p2++ = *e++; }
            }
            stream_start((unsigned char *)rep, (unsigned long)(p2 - rep));
        }
        break;
    }

    /* ---------------------------------------------------------------- */
    /* T_EXEC: run a command and stream its output.                       */
    /*                                                                    */
    /* WHY THIS IS NOT `system()`                                         */
    /* --------------------------                                         */
    /* It was, and it returned -1 every time with a valid COMSPEC in the   */
    /* environment -- measured on the QEMU bench with a six-line probe     */
    /* program: `system_rc=-1`, `sys1_open=-1` (the redirect never ran).    */
    /* Win16 has no spawn at all; Watcom's `system()` is a stub there.     */
    /* WinExec() is the real Win16 call (win16.h:772) and returns an        */
    /* instance handle -- 8030 on the bench, i.e. success.                  */
    /*                                                                    */
    /* WinExec cannot wait, and it gives no exit code, so the work is       */
    /* handed to a two-line batch file:                                    */
    /*                                                                    */
    /*     @ECHO OFF                                                       */
    /*     <command> > WINX$$.TMP                                          */
    /*     ECHO %ERRORLEVEL%> WINX$$.RC                                    */
    /*                                                                    */
    /* COMMAND.COM expands %ERRORLEVEL% when it reads the NEXT line, so the */
    /* exit code is the one the command above just set (putting both on one */
    /* line with `&` would expand it too early).  The agent then polls for  */
    /* WINX$$.RC -- that file *is* "the child finished" -- while pumping the */
    /* message loop and the serial line, so the host keeps getting ACKs and  */
    /* Windows keeps running.  A command that never returns is bounded by a  */
    /* timeout and reported as exit code 1 with whatever output exists.      */
    /*                                                                    */
    /* The capture is copied into one static buffer (EXEC_MAX) so it stays   */
    /* valid until the host ACKs the T_EOF, and so the scratch files can be  */
    /* deleted before the transfer starts.                                   */
    /* ---------------------------------------------------------------- */
    case T_EXEC: {
        char cmd[128];
        char full[300];
        char *p = full;
        const char *s;
        char *cs;
        unsigned i, got;
        unsigned long total = 0, deadline;
        int rc = 1, h, done;

        for (i = 0; i < dlen && i + 1 < sizeof cmd && d[i] != 0; i++)
            cmd[i] = (char)d[i];
        cmd[i] = 0;
        if (cmd[0] == 0) {
            send_packet(T_NAK, seq, 0, 0);
            break;
        }
        send_ack(seq, 0, 0);            /* accepted, before the blocking work */
        tx_drain();

        if (!execbuf_get()) {           /* no 8 KB of far memory to spare    */
            st_status = 1;
            stream_start(execbuf, 0);
            break;
        }
        exec_names();                   /* this command's own BAT/TMP/RC     */

        /* Write the batch file.  CRLF: COMMAND.COM needs them. */
        h = fx_open_write(exec_bat);
        if (h < 0) {
            st_status = (unsigned)(rc & 0x7FFF);
            stream_start(execbuf, 0);
            break;
        }
        for (s = "@ECHO OFF\r\n"; *s; )
            fx_write(h, s, 1), s++;
        /* FEED THE COMMAND AN EMPTY LINE, THEN EOF.
         *
         * A command that prompts -- DATE and TIME both do -- otherwise blocks on
         * a keystroke that can never arrive, because WinExec gives the child an
         * inherited console and Windows owns the keyboard.  The child then
         * outlives the agent's timeout and its output lands in the wrong place:
         * measured on the WfWg 3.11 bench, `exec DATE` hung and the next
         * command's capture came back with DATE's text.
         *
         * `ECHO.|` is the DOS idiom for that: the pipe supplies one newline and
         * then end-of-input, so the prompt is answered (with an empty line, so
         * nothing is changed) and the command exits.  `< NUL` alone was tried
         * first and did NOT terminate DATE under WinExec. */
        for (s = "ECHO.|"; *s; )
            fx_write(h, s, 1), s++;
        for (s = cmd; *s; )
            fx_write(h, s, 1), s++;
        for (s = " > "; *s; )
            fx_write(h, s, 1), s++;
        for (s = exec_tmp; *s; )
            fx_write(h, s, 1), s++;
        for (s = "\r\nECHO %ERRORLEVEL%>"; *s; )
            fx_write(h, s, 1), s++;
        for (s = exec_rc; *s; )
            fx_write(h, s, 1), s++;
        for (s = "\r\n"; *s; )
            fx_write(h, s, 1), s++;
        fx_close(h);
        fx_delete(exec_rc);

        /* Run it: "<COMSPEC> /C WINX$$.BAT".  COMSPEC is what Windows itself
         * uses; falling back to COMMAND.COM keeps a bare DOS box working. */
        cs = getenv("COMSPEC");
        if (cs == 0 || cs[0] == 0)
            cs = "COMMAND.COM";
        for (s = cs; *s && p - full < (int)sizeof full - 40; )
            *p++ = *s++;
        for (s = " /C "; *s && p - full < (int)sizeof full - 24; )
            *p++ = *s++;
        for (s = exec_bat; *s && p - full < (int)sizeof full - 1; )
            *p++ = *s++;
        *p = 0;

        status_start("running a command", ACT_NONE);
        /* SW_HIDE is not optional: SW_SHOWNORMAL minimises us to an icon (this
         * agent is not the foreground task) and leaves the DOS box in front, so
         * a capture taken during a command shows the command, not the desktop. */
        if (WinExec(full, SW_HIDE) < 32) {
            rc = 1;                             /* could not even start it   */
        } else {
            rc = 0;
            deadline = GetTickCount() + EXEC_TIMEOUT_MS;
            for (;;) {
                h = fx_open_read(exec_rc);
                if (h >= 0) {
                    /* the child finished and left its exit code */
                    char b[12];
                    unsigned k = 0, v = 0;

                    got = fx_read(h, b, sizeof b - 1);
                    fx_close(h);
                    b[got < sizeof b ? got : 0] = 0;
                    while (k < got && b[k] >= '0' && b[k] <= '9')
                        v = v * 10 + (unsigned)(b[k++] - '0');
                    rc = (int)v;
                    break;
                }
                if ((long)(GetTickCount() - deadline) >= 0) {
                    rc = 1;                     /* timed out: report failure */
                    break;
                }
                /* Keep Windows and the host alive while the child runs. */
                if ((unsigned long)(GetTickCount() - st_ms) > 1000UL)
                    keepalive();
                tx_drain();
                rx_poll();
                {
                    MSG m;
                    while (PeekMessage(&m, 0, 0, 0, PM_REMOVE)) {
                        TranslateMessage(&m);
                        DispatchMessage(&m);
                    }
                }
            }
        }

        /* Read the capture back, bounded by EXEC_MAX. */
        done = 0;
        h = fx_open_read(exec_tmp);
        if (h >= 0) {
            while (total < EXEC_MAX) {
                unsigned want = (unsigned)(EXEC_MAX - total);
                unsigned k;

                if (want > CHUNK)
                    want = CHUNK;
                /* fx_read() takes a near pointer (this is a small-model build),
                 * so the bytes land in fbuf and are copied out to the far
                 * capture buffer.  fbuf is free here: a download and an exec
                 * cannot be in flight at the same time. */
                got = fx_read(h, fbuf, want);
                if (got == 0)
                    break;
                for (k = 0; k < got; k++)
                    execbuf[total + k] = fbuf[k];
                total += got;
            }
            fx_close(h);
            if (total >= EXEC_MAX)
                done = 1;
        }
        fx_delete(exec_tmp);
        fx_delete(exec_bat);
        fx_delete(exec_rc);
        status_done("ran a command");

        st_status = (unsigned)(rc & 0x7FFF);    /* bit 15 = "truncated"      */
        if (done)
            st_status |= 0x8000;
        stream_start(execbuf, total);
        break;
    }

    /* ---------------------------------------------------------------- */
    /* T_SETTIME: set the machine's clock.                               */
    /*                                                                    */
    /* WHY THIS IS A PACKET AND NOT `exec "DATE ..."`                     */
    /* ---------------------------------------------                      */
    /* DATE and TIME are interactive: they print "Enter new date" and read */
    /* the answer from the console.  WinExec gives the child a console it  */
    /* can never read (the DOS box is in the background), so the command   */
    /* hangs, the agent times out, and a COMMAND.COM is left waiting for a */
    /* keystroke.  Measured on the Pocket8086: several accumulated.        */
    /*                                                                    */
    /* Win16 has no SetCurrentTime() -- win16.h only declares the *getter* */
    /* GetCurrentTime() -- but DOS has the setters, and this file already  */
    /* reaches DOS for every file operation, so the clock goes through the */
    /* same door: INT 21h AH=2Bh (set date) and AH=2Dh (set time).         */
    /*                                                                    */
    /* Payload: year(2 LE) month(1) day(1) hour(1) minute(1) second(1)      */
    /* Reply:   1 byte status -- 0 both set, 1 date failed, 2 time failed, */
    /*          3 both failed (bit 0 = date, bit 1 = time).                 */
    /*                                                                    */
    /* DOS validates: a date that does not exist returns an error and is   */
    /* not stored, which is the right behaviour for a clock.               */
    /* ---------------------------------------------------------------- */
    case T_SETTIME: {
        unsigned char st = 0;

        if (dlen < 7) {
            send_packet(T_NAK, seq, 0, 0);
            break;
        }
        /* fx_setclock() returns 0 on success, so a non-zero value is the
         * failure -- the first version of this line had the test inverted and
         * reported "date refused" after storing the date successfully. */
        st = (unsigned char)fx_setclock((unsigned)d[0] | ((unsigned)d[1] << 8),
                                        (unsigned)d[2], (unsigned)d[3],
                                        (unsigned)d[4], (unsigned)d[5],
                                        (unsigned)d[6]);
        /* the window shows the clock, and a capture taken right after this
         * should show the new one: refresh the cached text now rather than
         * waiting for the timer, which may be skipped during a transfer */
        if (v_hwnd)
            InvalidateRect(v_hwnd, 0, FALSE);
        send_ack(seq, &st, 1);
        break;
    }

    /* ---------------------------------------------------------------- */
    /* T_REEXEC: hand over to a new build.                               */
    /*                                                                    */
    /* Three steps, in this order, and the order is the whole point:      */
    /*   1. write WINX$$.BAT -- it waits for our EXE to be released,       */
    /*      renames the new file over it, and starts it;                   */
    /*   2. WinExec it (hidden).  A batch file outlives its parent, so it  */
    /*      keeps running after step 3;                                    */
    /*   3. PostQuitMessage, which returns us from WinMain and lets        */
    /*      Windows release the image the batch is about to replace.       */
    /*                                                                    */
    /* NOTE: WinExec of a batch file is the one call that has wedged this  */
    /* agent on real-mode 3.0 before (see T_EXEC).  That is why this is a  */
    /* separate packet with its own tiny batch, and why the batch is       */
    /* started before anything that could block.                           */
    /* ---------------------------------------------------------------- */
    case T_REEXEC: {
        char cmd[64];
        char newname[24];
        char *q = cmd;
        const char *t;
        unsigned i;

        for (i = 0; i < dlen && i + 1 < sizeof newname && d[i]; i++)
            newname[i] = (char)d[i];
        newname[i] = 0;
        if (newname[0] == 0 || newname[0] == ' ' || strchr(newname, '\\')) {
            send_packet(T_NAK, seq, 0, 0);
            break;
        }
        send_ack(seq, 0, 0);            /* accepted, before the point of no return */
        tx_drain();

        /* THE NEW BUILD IS STARTED BY *US*, WITH WinExec, AND THEN WE QUIT.
         *
         * The obvious design -- quit, and let a batch file rename and relaunch --
         * does not work, and it took three bench runs to establish why, each
         * ruling out one theory:
         *
         *   "a WinExec'd batch does not outlive its parent"
         *       FALSE.  A heartbeat batch kept appending to a file long after
         *       the agent had quit; measured by reading BEAT.LOG back from the
         *       guest disk (14,394 lines).
         *
         *   "the batch cannot relaunch a Win16 app"
         *       TRUE AND FATAL, and not fixable in the batch.  From a DOS box
         *       inside Windows:
         *         WINXTEST.EXE          -> "This is a Windows 16-bit executable"
         *                                  (the NE DOS stub: a bare Win16 EXE
         *                                  cannot run under DOS)
         *         WIN WINXTEST.EXE      -> "You are already running Enhanced
         *                                  mode Windows."  (WIN.COM refuses to
         *                                  start Windows inside Windows)
         *       So the only way to start a Win16 application is a Windows API,
         *       which means it has to happen BEFORE we quit -- from here.
         *
         * Hence: WinExec the new file (a different name, so it is a separate
         * task and Windows is happy), then quit.  The old EXE is left on disk
         * under its old name; the new one is what is running.  Renaming is
         * cosmetic and is deliberately NOT attempted: neither file can be
         * renamed while it is the running image, and a rotation scheme that
         * depends on that would fail exactly when it is needed. */
        for (t = newname; *t; ) *q++ = *t++;
        *q++ = ' ';
        for (t = v_baud; *t; ) *q++ = *t++;
        *q = 0;

        status_start("starting the new build", ACT_NONE);
        if (WinExec(cmd, SW_SHOWNORMAL) < 32) {
            /* Do NOT quit: an agent that quits without a successor leaves the
             * machine with nobody listening, which needs a human at the
             * keyboard.  Staying up and reporting is strictly better. */
            status_done("could not start the new build -- still running");
            break;
        }
        /* Give the new task a moment to get as far as opening the port before
         * we let go of it.  If both poll the UART for even a few milliseconds
         * they steal each other's bytes, and the new agent then looks dead. */
        {
            unsigned long until = GetTickCount() + 1500UL;

            while ((long)(GetTickCount() - until) < 0)
                rx_poll();
        }
        status_done("started the new build, quitting");
        PostQuitMessage(0);
        break;
    }

    /* ---------------------------------------------------------------- */
    /* T_LOAD / T_CALL: the machine-code trampoline.                     */
    /*                                                                    */
    /* T_LOAD data: up to TRAMP_MAX bytes, replacing whatever was there.  */
    /* T_CALL {frames(1)}: call offset 0 of the block and report how many */
    /* frames it said it handled.                                        */
    /*                                                                    */
    /* The block runs with the CPU to itself, so this handler must not    */
    /* hold any state that a long block could invalidate: the block is    */
    /* fed the agent's own constants (bases, buffers) at entry, and it    */
    /* must return.  A block that loops forever hangs the agent -- there  */
    /* is no timer to rescue it on an 8086 -- so the shipped blocks are   */
    /* written with a bounded run, and the host must treat a missing      */
    /* reply as "power-cycle required".                                   */
    /* ---------------------------------------------------------------- */
    case T_LOAD: {
        unsigned char st = 0;

        if (dlen == 0 || dlen > TRAMP_MAX) {
            send_packet(T_NAK, seq, 0, 0);
            break;
        }
        /* Status 2 = "this Windows cannot run uploaded code" (see
         * tramp_usable).  A separate value from 1 ("no memory") because the
         * two need different things from the operator: one is a machine
         * property, the other a transient allocation failure. */
        if (!tramp_usable()) {
            unsigned char st2 = 2;

            send_ack(seq, &st2, 1);
            break;
        }
        /* The buffer is a fixed TRAMP_MAX segment, so any block up to that size
         * fits, in either direction -- replacing a bigger block with a smaller
         * one just leaves a shorter `tramp_len` behind.  (The first version
         * refused dlen > tramp_len, which on the very first load meant
         * "anything bigger than nothing" and rejected every block.) */
        if (!tramp_get()) {
            st = 1;                     /* no far memory                  */
        } else {
            unsigned k;

            for (k = 0; k < dlen; k++)
                tramp_buf[k] = d[k];
            tramp_len = dlen;
            st = 0;
        }
        send_ack(seq, &st, 1);
        break;
    }

    case T_CALL: {
        unsigned char rep[6];
        unsigned max_frames = (dlen >= 1 && d[0]) ? d[0] : 1;

        if (tramp_len == 0 || !tramp_usable()) {
            send_packet(T_NAK, seq, 0, 0);
            break;
        }
        send_ack(seq, 0, 0);            /* the block may hold the CPU       */
        tx_drain();
        tramp_frames = tramp_run(max_frames);
        rep[0] = (unsigned char)(tramp_frames & 0xFF);
        rep[1] = (unsigned char)((tramp_frames >> 8) & 0xFF);
        rep[2] = (unsigned char)(tramp_len & 0xFF);
        rep[3] = (unsigned char)((tramp_len >> 8) & 0xFF);
        send_packet(T_MSG, seq, rep, 4);   /* T_MSG is ACKed by the host    */
        break;
    }

    case T_QUIT:
        send_ack(seq, 0, 0);
        tx_drain();
        PostQuitMessage(0);
        break;

    default:
        /* Types this agent does not implement (files, exec, imaging) are NAKed
         * rather than ACKed: an empty ACK tells the host "done, zero bytes",
         * which is indistinguishable from a successful no-op and made an
         * upload look like a CRC failure.  A NAK makes Link.xact() say plainly
         * that the type is unsupported. */
        send_packet(T_NAK, seq, 0, 0);
        break;
    }
}

/* ------------------------------------------------------------------------- */
/* Status window                                                             */
/* ------------------------------------------------------------------------- */

/* WHAT THE OPERATOR CAN SEE, AND WHY IT MATTERS
 * --------------------------------------------
 * This agent runs on a machine with no monitor in normal use: the whole point
 * of the project is to drive it over the serial line.  When the host cannot
 * reach it, the only way to tell "the agent is alive and nobody has called"
 * from "the agent is stuck" is the screen, and until now the window was an
 * empty white rectangle.  So it now shows the five things you actually need:
 *
 *   - which build this is (so a stale WINX.EXE on a real machine is obvious),
 *   - the port, baud rate and protocol version,
 *   - whether a host is connected (and how long since the last packet),
 *   - what the agent is doing right now (a capture, a transfer, idle),
 *   - counters that prove it is still working.
 *
 * Everything is kept in a handful of statics updated by the protocol code, and
 * redrawn from a timer.  No allocation, no floating point, no sprintf: the same
 * routines build the T_INFO banner and the window text.
 */

static char          st_activity[40];    /* "Capturing the screen (60%)"     */
static unsigned long st_activity_pct;    /* 0..100, or 0xFFFF for no bar     */
static unsigned long st_activity_done;   /* units done (bytes/rows)          */
static unsigned long st_activity_total;  /* units expected                   */
static unsigned long st_activity_ms;     /* when the activity started        */
static unsigned char st_activity_live;   /* 1 while something is running     */

/* A host is "connected" if we heard from it recently.  The host paces every
 * exchange, so silence for a couple of seconds means nobody is driving. */
#define LINK_IDLE_MS 3000UL

static void status_start(const char *what, unsigned long total)
{
    char *d = st_activity;
    const char *s = what;

    while (*s && d < st_activity + sizeof st_activity - 1)
        *d++ = *s++;
    *d = 0;
    st_activity_total = total;
    st_activity_done  = 0;
    st_activity_pct   = total ? 0 : ACT_NONE;
    st_activity_ms    = GetTickCount();
    st_activity_live  = 1;
    if (v_hwnd)
        InvalidateRect(v_hwnd, 0, FALSE);
}

static void status_step(unsigned long done, unsigned long total)
{
    st_activity_done = done;
    if (total && st_activity_pct != ACT_NONE)
        st_activity_pct = (done > total) ? 100 : (done * 100UL) / total;
}

static void status_done(const char *what)
{
    char *d = st_activity;
    const char *s = what;

    while (*s && d < st_activity + sizeof st_activity - 1)
        *d++ = *s++;
    *d = 0;
    st_activity_pct  = ACT_NONE;
    st_activity_live = 0;
    if (v_hwnd)
        InvalidateRect(v_hwnd, 0, FALSE);
}

static int status_link_state(void)
{
    if (st_last_rx == 0)
        return 0;                        /* never heard from a host          */
    return (GetTickCount() - st_last_rx < LINK_IDLE_MS) ? 2 : 1;
}

/* --- tiny formatting helpers (no stdio in a Win16 app) -------------------- */

static char *put_str(char *p, const char *s)
{
    while (*s)
        *p++ = *s++;
    return p;
}

static char *put_ul(char *p, unsigned long v, unsigned width, char pad)
{
    /* 10 digits + padding to `width` can exceed a 12-byte buffer when width is
     * large, and the "while (n < sizeof tmp)" guard then left n at 12 and the
     * loop wrote past the end -- which is how "0:00:?" appeared on screen. */
    char tmp[24];
    unsigned n = 0, i;

    do {
        tmp[n++] = (char)('0' + (unsigned)(v % 10));
        v /= 10;
    } while (v && n < 20);
    while (n < width && n < 20)
        tmp[n++] = pad;
    for (i = n; i; )
        *p++ = tmp[--i];
    *p = 0;
    return p;
}

static char *put_2(char *p, unsigned v)
{
    *p++ = (char)('0' + (v / 10) % 10);
    *p++ = (char)('0' + v % 10);
    return p;
}

/* "2026-11-30 08:41" from the DOS date/time.  The DOS clock is what the machine
 * actually believes, which is what an operator needs when the box has been off
 * for a month -- a Windows SYSTEMTIME under DOS is the same value anyway. */
static char *put_datetime(char *p, int year, int month, int day,
                          int hour, int minute)
{
    p = put_ul(p, (unsigned long)year, 4, '0');
    *p++ = '-';
    p = put_2(p, (unsigned)month);
    *p++ = '-';
    p = put_2(p, (unsigned)day);
    *p++ = ' ';
    p = put_2(p, (unsigned)hour);
    *p++ = ':';
    p = put_2(p, (unsigned)minute);
    *p = 0;
    return p;
}

/* Every line the window shows is built here, so the same text can also go to
 * T_INFO (a host can read what the operator sees). */

static int status_line(unsigned which, char *out)
{
    char *p = out;

    switch (which) {
    case 0:                                     /* identity                  */
        p = put_str(p, EXE_NAME " v");
        p = put_ul(p, WINX_VERSION, 1, '0');       /* 3, not 03               */
        p = put_str(p, "  built ");
        p = put_str(p, WINX_BUILD);
        break;

    case 1:                                     /* port                      */
        /* The platform describes its own port: "COM1 0x3F8 in/out" on real
         * hardware, "COM1 CreateFile" under Wine, so a glance at the window
         * says which build is running and how it reaches the line. */
        p = put_str(p, "Port ");
        (void)port_describe(p, STATUS_LINE_MAX - (int)(p - out) - 1);
        while (*p) p++;
        p = put_str(p, " at ");
        p = put_str(p, v_baud);
        p = put_str(p, " baud, protocol ");
        p = put_ul(p, WINX_VERSION, 1, '0');
        if (v_port_status != XC_PORT_OK) {
            const char *e = port_error_text();
            p = put_str(p, "  FAILED: ");
            p = put_str(p, e ? e : "unknown");
        }
        break;

    case 2: {                                   /* connection                */
        int st = status_link_state();
        p = put_str(p, "Host: ");
        p = put_str(p, st == 2 ? "connected" :
                       st == 1 ? "idle (no packets for "
                               : "waiting for a host");
        if (st == 1) {
            unsigned long idle = (GetTickCount() - st_last_rx) / 1000UL;
            p = put_ul(p, idle, 1, '0');
            p = put_str(p, " s)");
        }
        break;
    }

    case 3:                                     /* activity                  */
        p = put_str(p, st_activity_live ? "Doing: " : "Activity: ");
        p = put_str(p, st_activity[0] ? st_activity : "nothing yet");
        if (st_activity_live && st_activity_total) {
            p = put_str(p, " ");
            p = put_ul(p, st_activity_done, 1, '0');
            p = put_str(p, "/");
            p = put_ul(p, st_activity_total, 1, '0');
        }
        break;

    case 4:                                     /* counters + capabilities   */
        p = put_str(p, "Packets in ");
        p = put_ul(p, st_rx_packets, 1, '0');
        p = put_str(p, "  out ");
        p = put_ul(p, st_tx_packets, 1, '0');
        p = put_str(p, "  bad CRC ");
        p = put_ul(p, st_crc_errors, 1, '0');
        /* Which request types this build answers, so a host (or an operator
         * reading `host.py info`) can tell a file-capable WINX from the old
         * four-type one without probing it.  23/24/25 are deliberately not
         * implemented -- TSR, raw sectors and reboot belong to XC.COM. */
        p = put_str(p, "  caps ");
        p = put_str(p, "1-17,20-22");
        /* Say whether uploaded machine code can run here.  Without this a host
         * only finds out by trying, and on a protected-mode Windows trying
         * used to kill the agent. */
        if (tramp_usable())
            p = put_str(p, ",28-29");
        break;

    case 5:                                     /* volume                    */
        p = put_str(p, "Received ");
        p = put_ul(p, st_rx_bytes, 1, '0');
        p = put_str(p, " B, sent ");
        p = put_ul(p, st_tx_bytes, 1, '0');
        p = put_str(p, " B, peak ");
        p = put_ul(p, st_peak_bps, 1, '0');
        p = put_str(p, " B/s");
        break;

    default: {                                  /* this machine             */
        /* Uptime comes from our own millisecond count, not GetTickCount():
         * under Wine GetTickCount() returns a hosted value with a different
         * base and the first version of this line printed "116:27:??" on a
         * machine that had been up for twenty seconds. */
        unsigned long up = st_uptime_ms / 1000UL;
        unsigned ver = GetVersion();            /* 3.10 = 0x0A03             */
        int dy, dm, dd, th, tm;

        port_now(&dy, &dm, &dd, &th, &tm);
        p = put_str(p, "Up ");
        p = put_ul(p, up / 3600UL, 1, '0');
        *p++ = ':';
        p = put_2(p, (unsigned)((up / 60UL) % 60UL));
        *p++ = ':';
        p = put_2(p, (unsigned)(up % 60UL));
        p = put_str(p, "  loop ");
        p = put_ul(p, st_polls, 1, '0');
        p = put_str(p, "  raw ");
        p = put_ul(p, st_rx_raw, 1, '0');
        p = put_str(p, " B  clock ");
        p = put_datetime(p, dy, dm, dd, th, tm);
        p = put_str(p, "  Win ");
        p = put_ul(p, (unsigned char)(ver & 0xFF), 1, '0');   /* 3 in 0x0A03 */
        *p++ = '.';
        p = put_2(p, (unsigned char)(ver >> 8));
        p = put_str(p, WINX_PMODE ? " protected mode" : " real mode");
        break;
    }
    }
    if (p > out + STATUS_LINE_MAX - 1)      /* never overrun the caller      */
        p = out + STATUS_LINE_MAX - 1;
    *p = 0;
    /* the length is returned rather than measured with strlen(): this is a
     * large-model build, and a near strlen() applied to a far pointer reads the
     * wrong segment, which showed up as junk glyphs after the end of the
     * longest lines. */
    return (int)(p - out);
}

/* --- window ------------------------------------------------------------- */

/* File scope on purpose: a function-static string handed to TextOut() as a
 * near LPSTR was rendered from the wrong segment (a black smear on line 4 and
 * garbage tails on the longest lines), while the same string from a file-scope
 * buffer drew correctly.  This is the one buffer the paint code hands to GDI. */
static char paint_line[STATUS_LINE_MAX];
static char paint_title[96];

#define STATUS_CLASS "WinXStatus"
#define ID_TIMER     1

static void status_paint(HWND hWnd)
{
    PAINTSTRUCT ps;
    HDC         hdc = BeginPaint(hWnd, &ps);

    RECT        rc;
    char *line = paint_line;
    TEXTMETRIC  tm;
    int         y, lh, i;

    /* WHILE AN UPLOAD IS RUNNING, PAINT ONE SHORT LINE AND NOTHING ELSE.
     *
     * The host is stop-and-wait: it sends one frame and blocks until we ACK, so
     * there is never a backlog to drain -- at 9600 the 16550 needs only ~15 ms
     * of slack, which stop-and-wait supplies.  What breaks it is the agent
     * being away from the UART for longer than that DURING an exchange, and a
     * window repaint on an 8086 is exactly that: seven lines of measured text,
     * FillRect and a progress bar take tens of milliseconds.
     *
     * WM_TIMER no longer invalidates during a transfer (it used to test only
     * dl_active/ls_active, so it ignored uploads), but WM_PAINT can still
     * arrive: the client area was invalidated when the transfer started, and
     * Windows does not drop a pending paint -- it delivers it at the next
     * PeekMessage.  So keep the window alive but cheap. */
    if (dl_active || ls_active || upload_active()) {
        static char busy_line[] = "transfer in progress";

        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, RGB(0, 0, 0));
        TextOut(hdc, 8, 6, busy_line, (int)sizeof busy_line - 1);
        EndPaint(hWnd, &ps);
        return;
    }

    GetClientRect(hWnd, &rc);

    /* Use the DC's own font; do NOT select SYSTEM_FIXED_FONT.
     *
     * Measured on this WfWg 3.11 and under Wine with a two-line test program:
     * with the default DC font GetTextMetrics reports a height of 16 and
     * TextOut renders correctly, but after
     *   SelectObject(hdc, GetStockObject(SYSTEM_FIXED_FONT))
     * the metrics come back NEGATIVE (h = -23) and every string -- even a plain
     * literal -- is drawn as unrelated glyphs.  The stock font handle is not
     * valid in this environment, so the proportional system font is used and
     * the layout is derived from its measured width instead. */
    GetTextMetrics(hdc, &tm);
    if (tm.tmHeight <= 0 || tm.tmHeight > 64)   /* never trust nonsense      */
        tm.tmHeight = 16;
    if (tm.tmAveCharWidth <= 0 || tm.tmAveCharWidth > 64)
        tm.tmAveCharWidth = 8;
    lh = tm.tmHeight + 2;

    /* Erase first.  WM_ERASEBKGND was suppressed on the assumption that the
     * paint code covers every pixel; it does not, so a line that got shorter
     * left the remains of the longer previous text behind -- the black smear on
     * the activity line and the stray glyphs at the end of the long ones. */
    FillRect(hdc, &rc, (HBRUSH)GetStockObject(WHITE_BRUSH));
    SetBkMode(hdc, TRANSPARENT);

    for (i = 0; i < STATUS_LINES; i++) {
        int len = status_line((unsigned)i, line);

        y = 6 + i * lh;
        /* the connection line is the one that matters at a glance */
        if (i == 2 && status_link_state() == 0)
            SetTextColor(hdc, RGB(160, 0, 0));
        else
            SetTextColor(hdc, RGB(0, 0, 0));
        TextOut(hdc, 8, y, line, len);
    }

    /* progress bar for a running capture or transfer */
    if (st_activity_live && st_activity_pct != ACT_NONE) {
        int bx = 8, by = 6 + STATUS_LINES * lh + 4;
        int bw = (rc.right - 16) > 40 ? (rc.right - 16) : 40;
        RECT bar;

        bar.left = bx; bar.top = by;
        bar.right = bx + bw; bar.bottom = by + 14;
        FrameRect(hdc, &bar, GetStockObject(BLACK_BRUSH));
        bar.left++; bar.top++; bar.bottom--;
        bar.right = bx + 1 + (int)((bw - 2) * st_activity_pct / 100);
        FillRect(hdc, &bar, GetStockObject(BLACK_BRUSH));
    }

    EndPaint(hWnd, &ps);
}

WINX_WNDPROC StatusProc(HWND hWnd, unsigned msg,
                        unsigned wParam, LONG lParam)
{
    (void)lParam;
    switch (msg) {
    case WM_PAINT:
        status_paint(hWnd);
        return 0;
    case WM_TIMER: {
        /* The same text the window shows goes to WINX.DAT: on a machine with no
         * monitor that is the only way to get it, and during development it is
         * an exact oracle for what the window is asked to draw.
         *
         * BUT NOT WHILE BYTES ARE STREAMING.  This is a polling agent on a real
         * 8086: a disk write takes milliseconds, the 16550 holds 16 bytes
         * (~2.8 ms at 57600), and anything Windows does between two polls
         * overruns the FIFO.  Measured on the Pocket8086: an upload at 57600
         * accumulated 82 bad-CRC frames and stalled, because the timer wrote
         * this file once a second for the whole transfer.  So the file is
         * skipped while an upload/download/listing is running and refreshed as
         * soon as it finishes. */
        int busy = (dl_active || ls_active || upload_active());
        int fh = busy ? -1 : _lcreat("WINX.DAT", 0);
        if (fh >= 0) {
            char line[STATUS_LINE_MAX];
            int  i;
            for (i = 0; i < STATUS_LINES; i++) {
                _lwrite(fh, line,
                        (unsigned)status_line((unsigned)i, line));
                _lwrite(fh, "\r\n", 2);
            }
            _lclose(fh);
        }
        st_uptime_ms += 1000UL;          /* the timer is set to one second    */
        /* Skip the repaint while bytes are streaming, for the same reason as
         * the WINX.DAT write above: GDI text drawing on an 8086 takes far
         * longer than the 16-byte UART FIFO can hold, and the receive side then
         * overruns.  The window is refreshed the moment the transfer ends. */
        if (v_hwnd && !busy)
            InvalidateRect(hWnd, 0, FALSE);
        return 0;
    }
    case WM_ERASEBKGND:
        return 0;                        /* let Windows erase properly         */
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    case WM_CLOSE:
        DestroyWindow(hWnd);
        return 0;
    case WM_SIZE:
        InvalidateRect(hWnd, 0, TRUE);
        return 0;
    }
    return DefWindowProc(hWnd, msg, wParam, lParam);
}

/* ------------------------------------------------------------------------- */
/* Entry point and message loop.                                             */
/* ------------------------------------------------------------------------- */

int PASCAL WinMain(HINSTANCE hInst, HINSTANCE hPrev,
                   LPSTR lpCmd, int nShow)
{
    WNDCLASS wc;
    MSG      msg;
    int      running = 1;
    /* Win16's SetTimer returns HANDLE; Win32's returns UINT_PTR (an integer).
     * One declaration has to serve both, and the Win16 headers have no
     * UINT_PTR, so the build selects the type. */
#ifdef WINX_WIN32
    UINT_PTR timer;
#else
    HANDLE   timer;
#endif
    char     line[STATUS_LINE_MAX];     /* only fed to status_line(), never
                                         * handed to GDI                       */

    (void)hPrev;

    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = StatusProc;
    wc.cbClsExtra    = 0;
    wc.cbWndExtra    = 0;
    wc.hInstance     = hInst;
    wc.hIcon         = LoadIcon(0, IDI_APPLICATION);
    wc.hCursor       = LoadCursor(0, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(WHITE_BRUSH);
    wc.lpszMenuName  = 0;
    wc.lpszClassName = STATUS_CLASS;
    if (!RegisterClass(&wc))
        return 0;

    /* the title carries the build, so a window found on a real machine says
     * which binary it is without clicking anything */
    status_line(0, line);
    {
        char *d = paint_title;          /* CreateWindow keeps the pointer    */
        const char *s = EXE_NAME " - serial-xfer  (";
        while (*s) *d++ = *s++;
        s = line;
        while (*s) *d++ = *s++;
        *d++ = ')';
        *d = 0;
    }

    v_hwnd = CreateWindow(STATUS_CLASS, paint_title, WS_OVERLAPPEDWINDOW,
                          CW_USEDEFAULT, CW_USEDEFAULT, 560, 210,
                          0, 0, hInst, 0);
    if (!v_hwnd)
        return 0;
    ShowWindow(v_hwnd, nShow == SW_SHOWMINNOACTIVE ? nShow : SW_SHOWNORMAL);
    UpdateWindow(v_hwnd);

    baud_from_cmdline(lpCmd);       /* `WIN WINX.EXE 9600`                 */
    agent_dir_init();               /* relative paths resolve next to us  */
    uart_init();
    txn = txr = 0;
    rxn = 0;
    send_ack(0, 0, 0);              /* a lone ACK: the host sees us come up   */
    status_done("waiting for the host");

    /* one timer drives the whole display: the agent polls the UART thousands
     * of times a second, and repainting that often would eat the CPU it needs
     * to answer the host */
    timer = SetTimer(v_hwnd, ID_TIMER, 1000, 0);

    while (running) {
        /* the cooperative part: handle every pending Windows message, then
         * service the serial line, then hand the CPU back.  PeekMessage()
         * returns immediately whether or not a message arrived, so the loop
         * never blocks and the rest of Windows keeps running. */
        while (PeekMessage(&msg, 0, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                running = 0;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessage(&msg);
        }
        if (!running)
            break;

        st_polls++;
        tx_drain();
        port_flush();           /* Win32 build: push queued bytes to the port */
        rx_poll();
        stream_poll();
        paced_poll();
    }

    if (timer)
        KillTimer(v_hwnd, ID_TIMER);
    v_hwnd = 0;
    return msg.wParam;
}
