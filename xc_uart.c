/* xc_uart.c — polled 8250/16550 UART for XC.COM.
 *
 * No interrupts: the agent polls LSR for RX data and also peeks the BIOS
 * keyboard while waiting, so the operator can always abort with Q (same
 * contract as xfercom.asm).  Works on an 8086 at 4.77 MHz.
 *
 * PERFORMANCE NOTE — why this is hand-written here.
 * The first version called Watcom's _bios_keybrd() (a C function doing
 * int86(0x16)) for every byte read, and also checked the keyboard on every
 * poll iteration.  On a real 8086 at 57600 baud that is far too slow: the
 * UART must be serviced every ~173 us and the call took longer than that, so
 * received bytes were lost.  The symptom was unmistakable on the wire -- the
 * agent missed the host's ACKs, retransmitted each DATA packet twice, and the
 * link desynchronised on any reply longer than a couple of hundred bytes.
 * The keyboard poll is therefore two inline-port words here, and the BIOS
 * peek is done once per byte with a lean `#pragma aux` stub.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include <i86.h>
#include "xc.h"

unsigned v_base = 0x3F8;
unsigned v_div = 12;             /* 115200 / 9600                            */
int      v_com = 1;

/* Port I/O by hand: Watcom's inp()/outp() are library calls with extra
 * checks, and this loop runs several times per byte on an 8086. */
unsigned port_in(unsigned port);
#pragma aux port_in = "in al, dx" "xor ah, ah" parm [dx] value [ax];

void port_out(unsigned port, unsigned val);
#pragma aux port_out = "out dx, al" parm [dx] [al] modify [ax];

/* INT 16h AH=01h peek: AX != 0 when a key is waiting (AX = ASCII | scancode
 * << 8), AX == 0 when the buffer is empty.  Does not consume the key. */
unsigned kbd_peek(void);
#pragma aux kbd_peek =                    \
    "mov ah, 1"                           \
    "int 0x16"                            \
    "jnz kbd_peek_have"                   \
    "xor ax, ax"                          \
    "jmp kbd_peek_done"                   \
    "kbd_peek_have:"                      \
    "mov ah, 0"                           \
    "kbd_peek_done:"                      \
    parm [] value [ax] modify [ah];

/* INT 16h AH=00h: consume and return the pending key (AX). */
unsigned kbd_read(void);
#pragma aux kbd_read = "mov ah, 0" "int 0x16" parm [] value [ax];

void uart_init(void)
{
    unsigned b = v_base;

    port_out(b + 1, 0x00);       /* IER: interrupts off                       */
    port_out(b + 3, 0x80);       /* LCR: DLAB on (divisor latch access)       */
    port_out(b + 0, v_div & 0xFF);     /* DLL                                 */
    port_out(b + 1, (v_div >> 8) & 0xFF);  /* DLM                             */
    port_out(b + 3, 0x03);       /* LCR: 8N1, DLAB off                        */
    port_out(b + 2, 0xC7);       /* FCR: enable + clear both FIFOs            */
    port_out(b + 4, 0x0B);       /* MCR: DTR, RTS, OUT2                       */
}

void uart_putc(int c)
{
    unsigned b = v_base;
    unsigned tries = 0;

    while (!(port_in(b + 5) & 0x20) && ++tries != 0)   /* wait for THRE      */
        ;
    port_out(b, c & 0xFF);
}

/* Wait for the transmitter to drain (LSR bit 6 = TEMT, shift register empty),
 * so a final ACK is really on the wire before we reset the machine. */
void uart_flush(void)
{
    unsigned b = v_base;
    unsigned tries = 0;

    while (!(port_in(b + 5) & 0x40) && ++tries != 0)
        ;
}

void uart_puts(const char *s)
{
    while (*s)
        uart_putc(*s++);
}

/* Set when the operator presses Q; read_frame() and the main loop poll it. */
unsigned char g_quit = 0;

/* Non-blocking keyboard check used by the frame reader. */
int kbd_quit_pressed(void)
{
    unsigned k;

    k = kbd_peek();
    if (k == 0)
        return 0;
    k = kbd_read();
    if ((k & 0xFF) == 'q' || (k & 0xFF) == 'Q') {
        g_quit = 1;
        return 1;
    }
    return 0;
}

/* Blocking read.  Returns the byte; when the operator presses Q it sets
 * g_quit and returns 0 so the current frame ends immediately. */
int uart_getc(void)
{
    unsigned b = v_base;
    unsigned k;

    for (;;) {
        if (port_in(b + 5) & 0x01)
            return port_in(b) & 0xFF;
        k = kbd_peek();
        if (k != 0) {
            k = kbd_read();
            if ((k & 0xFF) == 'q' || (k & 0xFF) == 'Q') {
                g_quit = 1;
                return 0;
            }
        }
    }
}
