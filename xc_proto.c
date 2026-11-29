/* xc_proto.c — framing and packet I/O for XC.COM.
 *
 *   frame  = COBS(packet) + 0x00
 *   packet = TYPE(1) SEQ(1) DATA(..) CRC16(2, big-endian over TYPE+SEQ+DATA)
 *
 * CRC-16/CCITT (poly 0x1021, init 0xFFFF) per packet, CRC-32 (0xEDB88320,
 * zlib-compatible) per file.  Ported from xfercom.asm so both agents are
 * byte-compatible with host.py.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include <i86.h>
#include <conio.h>
#include "xc.h"

#define MAX_RETRY 10            /* give up on a dead host after this many    */

unsigned char rxf[FRAME_MAX];
unsigned char pk[PKT_MAX];
unsigned char tx[FRAME_MAX + 16];
unsigned char op[PKT_MAX];
unsigned char fbuf[CHUNK];
unsigned char ob[16];
unsigned char dta[128];

unsigned char v_seq, v_type;
unsigned v_dlen;

unsigned crc16(const unsigned char *d, unsigned n)
{
    unsigned crc = 0xFFFF;
    unsigned i;
    int b;

    for (i = 0; i < n; i++) {
        crc ^= (unsigned)d[i] << 8;
        for (b = 0; b < 8; b++)
            crc = (crc & 0x8000) ? (unsigned)((crc << 1) ^ 0x1021)
                                 : (unsigned)(crc << 1);
    }
    return crc & 0xFFFF;
}

/* Incremental CRC-32, zlib chaining: start with 0, feed chunks, result is the
 * file CRC (same value as Python's zlib.crc32). */
unsigned long crc32_upd(unsigned long crc, const unsigned char *d, unsigned n)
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

int cobs_decode(const unsigned char *in, int n, unsigned char *out)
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

int cobs_encode(const unsigned char *in, int n, unsigned char *out)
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

/* Read one frame, giving up after `ticks` BIOS timer ticks of silence.  The
 * BIOS counter at 0040:006C advances 18.2 times a second, which is the only
 * clock available to a polled agent.  Used while waiting for an ACK: without
 * this, a host that disappears mid-stream left the agent blocked in read_frame
 * forever (the "agent stops answering" failure).  0 = wait forever. */
static int read_frame_to(unsigned ticks)
{
    unsigned long start = *(unsigned long far *)MK_FP(0x40, 0x6C);
    int n = 0, c, len;

    for (;;) {
        if (g_quit)
            return -1;
        if (inp(v_base + 5) & 0x01) {
            c = inp(v_base) & 0xFF;
            if (c == 0)
                break;
            if (n < FRAME_MAX)
                rxf[n++] = (unsigned char)c;
            continue;
        }
        if (ticks && (unsigned long)(*(unsigned long far *)MK_FP(0x40, 0x6C) - start) >= ticks) {
            if (n == 0)
                return 0;               /* nothing arrived: treat as timeout  */
            break;                      /* partial frame: decode what we have */
        }
        if (kbd_quit_pressed())
            return -1;
    }
    if (n == 0)
        return 0;
    len = cobs_decode(rxf, n, pk);
    return (len > PKT_MAX) ? 0 : len;
}

/* Read one frame from the UART into pk[].  Returns the decoded length, or 0
 * when the frame was too long / empty. */
int read_frame(void)
{
    return read_frame_to(20);       /* ~1.1 s: long enough for any frame      */
}

/* Build a packet into tx[]; returns the frame length (delimiter included).
 * The payload is copied out of a FAR pointer byte by byte: in the tiny model a
 * near buffer cannot be converted to a far pointer, so callers say explicitly
 * whether their data lives in our DS (near_far()) or elsewhere (video memory,
 * another segment). */
static int build_frame(unsigned char type, unsigned char seq,
                       unsigned char far *data, unsigned n)
{
    unsigned i, plen, crc;
    int enc;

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
    enc = cobs_encode(op, (int)(plen + 2), tx);
    tx[enc] = 0;
    return enc + 1;
}

static void transmit(int len)
{
    int i;

    for (i = 0; i < len; i++)
        uart_putc(tx[i]);
}

/* Fire-and-forget: replies the host paces by sending its next request (ACKs,
 * NAKs, single-packet responses).  No ACK is expected for those. */
int send_packet_far(unsigned char type, unsigned char seq,
                    unsigned char far *data, unsigned n)
{
    transmit(build_frame(type, seq, data, n));
    return 0;
}

/* Send a packet and wait for ACK<seq>, retransmitting on NAK/timeout.  Only
 * for packets the host acknowledges one by one (DATA/ENTRY/CLOSE/T_EOF while
 * streaming).  Gives up after MAX_RETRY so a dead host cannot wedge the agent. */
int send_packet_wait_far(unsigned char type, unsigned char seq,
                         unsigned char far *data, unsigned n)
{
    int len = build_frame(type, seq, data, n);
    int tries, rlen;

    for (tries = 0; tries < MAX_RETRY; tries++) {
        transmit(len);
        rlen = read_frame_to(4);    /* ~220 ms per attempt, ~2 s in total    */
        if (rlen < 0)
            return -1;              /* operator quit                         */
        if (rlen < 4)
            continue;
        if (pk[1] != seq)
            continue;
        if (pk[0] == T_ACK)
            return 0;
    }
    return -1;
}

void send_ack(unsigned char seq, const unsigned char *data, unsigned n)
{
    send_packet(T_ACK, seq, data, n);
}

void send_nak(unsigned char seq)
{
    /* a NAK is best effort: never recurse into the retry loop */
    unsigned plen, crc;
    int enc, i;

    op[0] = T_NAK;
    op[1] = seq;
    plen = 2;
    crc = crc16(op, plen);
    op[plen] = (unsigned char)(crc >> 8);
    op[plen + 1] = (unsigned char)(crc & 0xFF);
    enc = cobs_encode(op, (int)(plen + 2), tx);
    tx[enc] = 0;
    for (i = 0; i < enc + 1; i++)
        uart_putc(tx[i]);
}
