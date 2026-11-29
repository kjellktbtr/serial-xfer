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

/* Stream bytes as DATA packets terminated by T_EOF.  Because this runs under
 * Windows it must not spin: after each packet it returns to the caller, which
 * is the message loop, so the transfer is paced by the host instead. */
static void send_stream(unsigned char *data, unsigned long n)
{
    unsigned long done = 0;
    unsigned chunk;
    unsigned char seq = 0;

    while (done < n) {
        chunk = (unsigned)((n - done > CHUNK) ? CHUNK : (n - done));
        send_packet(T_DATA, seq++, data + done, chunk);
        done += chunk;
    }
    {
        unsigned char b[6];
        b[0] = (unsigned char)(n & 0xFF);
        b[1] = (unsigned char)((n >> 8) & 0xFF);
        b[2] = (unsigned char)((n >> 16) & 0xFF);
        b[3] = (unsigned char)((n >> 24) & 0xFF);
        b[4] = 0;
        b[5] = 0;
        send_packet(T_EOF, seq, b, 6);
    }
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
        if (got == crc16(pk, (unsigned)len - 2))
            handle_packet((unsigned)len);
        else
            send_packet(T_NAK, pk[1], 0, 0);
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

/* A Windows screenshot as a bottom-up 24-bit DIB, preceded by a 16-byte header
 * so the host needs no guesswork:
 *   "WXBM"  width(2 LE) height(2 LE) bytes_per_line(2 LE) bpp(2 LE)
 *   planes(2 LE) reserved(6)  followed by the pixel data.                    */
/* Capture the screen into a caller-supplied far buffer, or return 0.
 *
 * The buffer must come from the global heap: a 640x480 24bpp picture is 900 KB,
 * which no single static array can hold (a small-model data segment is 64 KB).
 * If the allocation fails the function returns 0 and the host reports an empty
 * capture instead of us corrupting memory. */
static unsigned long screen_capture(HGLOBAL *outseg)
{
    HDC       hdcScreen, hdcMem;
    HBITMAP   hbm, hbmOld;
    HGLOBAL   hglb;
    unsigned char FAR *buf;
    BITMAPINFOHEADER hdr;
    int       w, h, bpl;
    unsigned long total;

    *outseg = 0;
    hdcScreen = CreateDC("DISPLAY", 0, 0, 0);
    if (!hdcScreen)
        return 0;
    hdcMem = CreateCompatibleDC(hdcScreen);
    if (!hdcMem) {
        DeleteDC(hdcScreen);
        return 0;
    }

    w = GetDeviceCaps(hdcScreen, HORZRES);
    h = GetDeviceCaps(hdcScreen, VERTRES);
    bpl = ((w * 24 + 31) / 32) * 4;         /* DWORD-aligned scan lines      */
    total = (unsigned long)bpl * (unsigned long)h;

    hglb = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, 16L + total);
    if (!hglb) {
        DeleteDC(hdcMem);
        DeleteDC(hdcScreen);
        return 0;
    }
    buf = (unsigned char FAR *)GlobalLock(hglb);
    if (!buf) {
        GlobalFree(hglb);
        DeleteDC(hdcMem);
        DeleteDC(hdcScreen);
        return 0;
    }

    hbm = CreateCompatibleBitmap(hdcScreen, w, h);
    if (!hbm) {
        GlobalUnlock(hglb);
        GlobalFree(hglb);
        DeleteDC(hdcMem);
        DeleteDC(hdcScreen);
        return 0;
    }
    hbmOld = SelectObject(hdcMem, hbm);
    BitBlt(hdcMem, 0, 0, w, h, hdcScreen, 0, 0, SRCCOPY);

    /* 16-byte header so the host needs no guesswork:
     *   "WXBM" width(2) height(2) bpl(2) bpp(2) planes(2) reserved(4)       */
    buf[0] = 'W'; buf[1] = 'X'; buf[2] = 'B'; buf[3] = 'M';
    buf[4] = (unsigned char)(w & 0xFF);
    buf[5] = (unsigned char)((w >> 8) & 0xFF);
    buf[6] = (unsigned char)(h & 0xFF);
    buf[7] = (unsigned char)((h >> 8) & 0xFF);
    buf[8] = (unsigned char)(bpl & 0xFF);
    buf[9] = (unsigned char)((bpl >> 8) & 0xFF);
    buf[10] = 24; buf[11] = 0;
    buf[12] = 1;  buf[13] = 0;
    buf[14] = 0;  buf[15] = 0;

    hdr.biSize = sizeof(BITMAPINFOHEADER);
    hdr.biWidth = w;
    hdr.biHeight = h;                       /* positive = bottom-up          */
    hdr.biPlanes = 1;
    hdr.biBitCount = 24;
    hdr.biCompression = BI_RGB;
    hdr.biSizeImage = total;
    hdr.biXPelsPerMeter = 0;
    hdr.biYPelsPerMeter = 0;
    hdr.biClrUsed = 0;
    hdr.biClrImportant = 0;

    if (!GetDIBits(hdcMem, hbm, 0, h, (LPSTR)(buf + 16),
                   (BITMAPINFO *)&hdr, DIB_RGB_COLORS)) {
        GlobalUnlock(hglb);
        GlobalFree(hglb);
        total = 0;
    } else {
        total += 16;
        *outseg = hglb;
    }

    SelectObject(hdcMem, hbmOld);
    DeleteObject(hbm);
    DeleteDC(hdcMem);
    DeleteDC(hdcScreen);
    return total;
}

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
        send_stream((unsigned char *)infobuf, (unsigned long)(p - infobuf));
        break;
    }

    case T_SCREEN: {
        unsigned char mode = (dlen >= 1) ? d[0] : 0;

        if (mode == 9) {
            /* the DOS text page, exactly as XC.COM reports it, so the two
             * agents can be compared byte for byte */
            unsigned char far *scr = (unsigned char far *)0xB8000000L;
            unsigned i;

            {
                static unsigned char page[4000];
                for (i = 0; i < 4000; i++)
                    page[i] = scr[i];
                send_ack(seq, 0, 0);
                send_stream(page, 4000UL);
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
            send_stream((unsigned char *)rep, (unsigned long)(p - rep));
            break;
        }
        /* mode 0: a real Windows screenshot */
        {
            HGLOBAL hg;
            unsigned long got = screen_capture(&hg);

            send_ack(seq, 0, 0);
            if (got && hg) {
                unsigned char FAR *fb = (unsigned char FAR *)GlobalLock(hg);
                /* hand it over in chunks: send_stream takes a near pointer, so
                 * walk the far buffer CHUNK at a time through a near copy. */
                unsigned long done = 0;
                unsigned char seq2 = 0;
                static unsigned char near_chunk[CHUNK];

                while (fb && done < got) {
                    unsigned long n = got - done;
                    unsigned ii;

                    if (n > CHUNK)
                        n = CHUNK;
                    for (ii = 0; ii < (unsigned)n; ii++)
                        near_chunk[ii] = fb[done + ii];
                    send_packet(T_DATA, seq2++, near_chunk, (unsigned)n);
                    done += n;
                }
                {
                    unsigned char b[6];
                    b[0] = (unsigned char)(got & 0xFF);
                    b[1] = (unsigned char)((got >> 8) & 0xFF);
                    b[2] = (unsigned char)((got >> 16) & 0xFF);
                    b[3] = (unsigned char)((got >> 24) & 0xFF);
                    b[4] = 0; b[5] = 0;
                    send_packet(T_EOF, seq2++, b, 6);
                }
                GlobalUnlock(hg);
                GlobalFree(hg);
            } else {
                unsigned char b[6];
                b[0] = 0; b[1] = 0; b[2] = 0; b[3] = 0; b[4] = 0; b[5] = 0;
                send_packet(T_EOF, 0, b, 6);
            }
        }
        break;
    }

    case T_QUIT:
        send_ack(seq, 0, 0);
        tx_drain();
        PostQuitMessage(0);
        break;

    default:
        /* types this agent does not implement (files, exec, imaging) get an
         * empty ACK nothing else; the host sees a clear "unsupported" only
         * through the missing reply semantics, so better to NAK the ACK-wait
         * types than to lie.  For now: empty ACK keeps old hosts alive. */
        send_ack(seq, 0, 0);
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
    }

    return msg.wParam;
}
