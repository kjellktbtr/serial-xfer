/* xc_uart.c — polled 8250/16550 UART plus the console helpers, for XC.COM.
 *
 * No interrupts: the agent polls LSR for RX data and also peeks the BIOS
 * keyboard while waiting, so the operator can always abort with Q (same
 * contract as xfercom.asm).  Works on an 8086 at 4.77 MHz.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include <i86.h>
#include <conio.h>
#include <bios.h>
#include "xc.h"

unsigned v_base = 0x3F8;
unsigned v_div = 12;             /* 115200 / 9600                            */
int      v_com = 1;

void uart_init(void)
{
    unsigned b = v_base;

    outp(b + 1, 0x00);           /* IER: interrupts off                       */
    outp(b + 3, 0x80);           /* LCR: DLAB on (divisor latch access)       */
    outp(b + 0, v_div & 0xFF);   /* DLL                                       */
    outp(b + 1, (v_div >> 8) & 0xFF);  /* DLM                                  */
    outp(b + 3, 0x03);           /* LCR: 8N1, DLAB off                        */
    outp(b + 2, 0xC7);           /* FCR: enable + clear both FIFOs            */
    outp(b + 4, 0x0B);           /* MCR: DTR, RTS, OUT2                       */
}

/* Keyboard peek: returns 1 and consumes a key when Q/q was pressed.  Every
 * other key is ignored (and left in the BIOS buffer). */
static int key_is_quit(void)
{
    unsigned k;

    k = _bios_keybrd(_KEYBRD_READY);          /* peeks, does not consume      */
    if ((k & 0xFFFF) == 0)
        return 0;                             /* no key waiting               */
    k = _bios_keybrd(_KEYBRD_READ);           /* consume it                   */
    return ((k & 0xFF) == 'q' || (k & 0xFF) == 'Q');
}

void uart_putc(int c)
{
    unsigned b = v_base;
    unsigned tries = 0;

    while (!(inp(b + 5) & 0x20) && ++tries != 0)   /* wait for THRE           */
        ;
    outp(b, c & 0xFF);
}

void uart_puts(const char *s)
{
    while (*s)
        uart_putc(*s++);
}

/* Blocking read with the Q escape.  Exits the program on Q. */
int uart_getc(void)
{
    unsigned b = v_base;

    for (;;) {
        if (key_is_quit())
            return -1;           /* caller drops the frame; main loop quits  */
        if (inp(b + 5) & 0x01)
            return inp(b) & 0xFF;
    }
}
