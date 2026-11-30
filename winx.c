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
#include <fcntl.h>
#include "pbpack.h"

#define CHUNK       128
#define FRAME_MAX   600
#define PKT_MAX     600

#define T_OPEN    1
#define T_DATA    2
#define T_CLOSE   3
#define T_QUIT    4
#define T_VERSION 16
#define T_INFO    17
#define T_SCREEN  21
#define T_EOF     22
#define T_ACK     0x10
#define T_NAK     0x11

#define WINX_VERSION 3
#define EXE_NAME     "WINX"

/* ------------------------------------------------------------------------- */
/* Port I/O — #pragma aux so that none of this needs the C runtime.          */
/* ------------------------------------------------------------------------- */

static unsigned char inport(unsigned port);
#pragma aux inport = "in al, dx" parm [dx] value [al] modify [ax];

static void outport(unsigned port, unsigned char val);
#pragma aux outport = "out dx, al" parm [dx] [al] modify [];

static unsigned      v_base = 0x3F8;     /* COM1                              */
static unsigned      v_div  = 2;         /* 115200/57600                      */
static char          v_baud[8] = "57600";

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
/* UART — non-blocking in both directions.                                   */
/* ------------------------------------------------------------------------- */

static void uart_init(void)
{
    unsigned b = v_base;

    outport(b + 1, 0x00);                 /* IER: no interrupts              */
    outport(b + 3, 0x80);                 /* LCR: DLAB on                    */
    outport(b + 0, (unsigned char)(v_div & 0xFF));        /* DLL              */
    outport(b + 1, (unsigned char)((v_div >> 8) & 0xFF)); /* DLM              */
    outport(b + 3, 0x03);                 /* 8N1                             */
    outport(b + 2, 0xC7);                 /* FCR: FIFO on, cleared           */
    outport(b + 4, 0x0B);                 /* DTR, RTS, OUT2                  */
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
static unsigned char      st_eof_sent;     /* T_EOF out, waiting for its ACK */
static unsigned char      st_active;       /* 1 while the host owes us an ACK */
static unsigned long      st_ms;           /* GetTickCount() of the last send */
#define ST_TIMEOUT_MS 3000UL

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
    } else {
        b[0] = (unsigned char)(st_total & 0xFF);
        b[1] = (unsigned char)((st_total >> 8) & 0xFF);
        b[2] = (unsigned char)((st_total >> 16) & 0xFF);
        b[3] = (unsigned char)((st_total >> 24) & 0xFF);
        b[4] = 0;                               /* status: 0 = complete     */
        b[5] = 0;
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
    st_eof_sent = 0;
    st_active   = 1;
    stream_send_next();
}

/* Called from the message loop: if the host went away mid-stream, release the
 * stream rather than staying latched forever. */
static void stream_poll(void)
{
    if (st_active && (unsigned long)(GetTickCount() - st_ms) > ST_TIMEOUT_MS)
        st_active = 0, st_eof_sent = 0;
}

/* Zero-length DATA packets sent while a long operation runs.
 *
 * A GDI capture of a 1280x800 screen takes several seconds, and host.py gives
 * every frame an ~8 s deadline: with nothing on the wire in between, the host
 * decided the link was dead (measured: "timeout/garbage while reading an agent
 * stream").  A DATA packet with no payload is the cheapest cure -- the host
 * ACKs it, adds zero bytes to the payload and restarts its read deadline -- and
 * it doubles as a progress tick. */
static unsigned ka_pending;

static void keepalive(void)
{
    static unsigned char dummy;
    static unsigned char ka_seq;

    send_packet(T_DATA, ka_seq++, &dummy, 0);
    ka_pending++;
}

/* Is this incoming packet the host's ACK for our last packet?
 *
 * T_ACK is 0x10 = 16, which is also T_VERSION, and T_NAK is 0x11 = 17, which is
 * also T_INFO.  The type byte alone cannot tell them apart; direction can.  The
 * protocol is stop-and-wait, so while a stream is in flight the host has no
 * request outstanding: an empty 0x10/0x11 packet can only be our ACK.  When no
 * stream is in flight, 0x10 and 0x11 are ordinary requests.
 */
static int wire_ack(unsigned char type)
{
    if (type == T_ACK && !st_active && ka_pending) {
        ka_pending--;                           /* ACK for a keepalive      */
        return 1;
    }
    if (!st_active || (type != T_ACK && type != T_NAK))
        return 0;
    if (st_eof_sent) {                          /* the whole stream is done */
        st_active = 0;
        st_eof_sent = 0;
        return 1;
    }
    stream_send_next();                         /* next DATA, or the T_EOF  */
    return 1;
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
            /* T_ACK (0x10 = T_VERSION) and T_NAK (0x11 = T_INFO) are told
             * apart from real requests by direction, before dispatch. */
            if (!wire_ack(pk[0]))
                handle_packet((unsigned)len);
        } else {
            send_packet(T_NAK, pk[1], 0, 0);
        }
    }
}

/* Drain whatever the UART has.  Bounded so one call cannot monopolise time. */
static void rx_poll(void)
{
    unsigned guard;

    for (guard = 0; guard < 128; guard++) {
        if (!(inport(v_base + 5) & 0x01))       /* no data ready            */
            break;
        {
            unsigned char c = inport(v_base);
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
static unsigned char near bandbuf[SHOT_HDR + SHOT_SRC_MAX * SHOT_BAND_ROWS + 1024];
static unsigned char near palbuf[256 * 3];

static const char *shot_error;   /* why the last capture failed, for T_INFO   */

/* Returns the number of bytes written to SHOT_FILE, or 0 on failure. */
static unsigned long capture_to_file(void)
{
    HDC          hdcScreen, hdcMem;
    HBITMAP      hbm, hbmOld;
    BITMAPINFO  *bi;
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
        sbpp = 24;                           /* the device's own depth        */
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

    /* header and colour table live in front of the pixels in the band buffer,
     * so a band costs one GetDIBits call and no allocation */
    bi = (BITMAPINFO *)bandbuf;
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
        if (y == 0 && ncol && sbpp == 24) {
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
            unsigned char *p = (unsigned char *)bi->bmiColors;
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
            if (file_bpp == 8 && sbpp == 24) {
                /* 24-bit BGR (the DIB byte order) -> 3-3-2 index.  Quantising
                 * to our own palette keeps a flat desktop a single index, so
                 * PackBits still wins; converting to 16 bpp instead preserved
                 * every pixel's noise and the file grew to 2 MB. */
                unsigned char *o = rowbuf;
                for (dst = src; dst < src + (unsigned long)w * 3; dst += 3) {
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

        /* one ping per band: keeps the host's read deadline alive and tells
         * it the capture is still progressing */
        keepalive();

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
    return ok ? total : 0;
}

/* ------------------------------------------------------------------------- */

/* ------------------------------------------------------------------------- */
/* Packet dispatch — same numbers, same payloads.                            */
/* ------------------------------------------------------------------------- */

static char infobuf[96];

static void handle_packet(unsigned n)
{
    unsigned char type = pk[0];
    unsigned char seq  = pk[1];
    unsigned dlen      = n - 4;
    unsigned char *d   = pk + 2;
    unsigned char ver;

    switch (type) {
    case T_VERSION:
        ver = WINX_VERSION;
        send_ack(seq, &ver, 1);
        break;

    case T_INFO: {
        char *p = infobuf;
        char *s;
        unsigned v;

        for (s = EXE_NAME " " "1.0 win16 COM1 "; *s; ) *p++ = *s++;
        for (s = v_baud; *s; ) *p++ = *s++;
        for (s = " baud proto "; *s; ) *p++ = *s++;
        v = WINX_VERSION;
        if (v >= 10) *p++ = (char)('0' + v / 10);
        *p++ = (char)('0' + v % 10);
        for (s = " win3.0 pumped"; *s; ) *p++ = *s++;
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
            if (GetWinFlags() & WF_PMODE) {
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
/* Window procedure and main loop.                                           */
/* ------------------------------------------------------------------------- */

static char szClass[] = "WinXAgent";
static char szTitle[] = EXE_NAME " - serial-xfer (Windows)";

long FAR PASCAL _export WndProc(HWND hWnd, unsigned msg,
                                unsigned wParam, LONG lParam)
{
    switch (msg) {
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProc(hWnd, msg, wParam, lParam);
}

int PASCAL WinMain(HINSTANCE hInst, HINSTANCE hPrev,
                   LPSTR lpCmd, int nShow)
{
    WNDCLASS wc;
    HWND     hWnd;
    MSG      msg;
    int      running = 1;

    (void)lpCmd;
    (void)nShow;

    if (!hPrev) {
        wc.style         = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc   = WndProc;
        wc.cbClsExtra    = 0;
        wc.cbWndExtra    = 0;
        wc.hInstance     = hInst;
        wc.hIcon         = LoadIcon(0, IDI_APPLICATION);
        wc.hCursor       = LoadCursor(0, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)GetStockObject(WHITE_BRUSH);
        wc.lpszMenuName  = 0;
        wc.lpszClassName = szClass;
        if (!RegisterClass(&wc))
            return 0;
    }

    hWnd = CreateWindow(szClass, szTitle, WS_OVERLAPPEDWINDOW,
                        CW_USEDEFAULT, CW_USEDEFAULT, 400, 200,
                        0, 0, hInst, 0);
    if (!hWnd)
        return 0;
    ShowWindow(hWnd, nShow);
    UpdateWindow(hWnd);

    uart_init();
    txn = txr = 0;
    rxn = 0;
    send_ack(0, 0, 0);              /* a lone ACK: the host sees us come up   */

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

        tx_drain();
        rx_poll();
        stream_poll();
    }

    return msg.wParam;
}
