/* xcserial.h — the serial seam between the agent and the machine it runs on.
 *
 * WINX.EXE talks to a 16550 with two instructions, `in` and `out`.  Everything
 * above those two instructions -- COBS/CRC framing, packet numbers 1..25, the
 * stream pacing, the counters, the status window, the screen capture -- is
 * portable C that does not care how a byte reaches the wire.  So the whole
 * platform dependency of the agent is this header: four functions.
 *
 * There are two implementations, and each executable links exactly one:
 *
 *   xcserial_native.c   `in al, dx` / `out dx, al` on a real 16550.
 *                       -> WINX.EXE, for Windows 3.x on real hardware.
 *
 *   xcserial_win32.c    CreateFile("COM1") + COMMTIMEOUTS, presenting the same
 *                       four functions and a 16550-shaped register view.
 *                       -> WINX32.EXE, for Wine (and Win32s / NT / 9x).
 *
 * They cannot be one executable: CreateFile, SetCommTimeouts and ReadFile do
 * not exist in the Win16 API.  the Win16 headers in /opt/watcom/h/win contain no
 * CreateFile at all (only CreateFileMoniker), and the 16-bit COMM API that does exist is
 * unusable for this agent -- see "WHY NOT OpenComm" below.
 *
 * WHY NOT OpenComm
 * ----------------
 * Measured under Wine 11.22 with COM1 mapped to a pty:
 *
 *     OpenComm("COM1")       -> 0     valid id
 *     WriteComm(id, s, 16)   -> 16    the bytes do reach the host
 *     ReadComm(id, buf, 32)  -> BLOCKS until all 32 bytes arrive
 *     GetCommError(id, &cs)  -> BLOCKS whenever the receive queue is empty
 *
 * A cooperative Win16 agent must never wait on the line: it polls from the
 * Windows message loop so the rest of the system keeps running.  The 16-bit
 * API offers no non-blocking read and no safe "how many bytes are queued?"
 * query, so it cannot drive this agent under Wine.  The DOS route fails the
 * same way: INT 21h AX=4406h ("is a character ready?") answers 6 = ready even
 * with an empty queue, and the following AH=3Fh read then blocks for the full
 * count.
 *
 * CreateFile("COM1") under the same Wine gives a non-blocking read (0 bytes at
 * once when the queue is empty) and carries data both ways.  That is the whole
 * reason for the second executable.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef XCSERIAL_H
#define XCSERIAL_H

/* One byte from an I/O port.  Native: the instruction.  32-bit: read from the
 * emulated 16550 view described in xcserial_win32.c.
 *
 * The pragmas have to live here, not in xcserial_native.c: a #pragma aux only
 * turns calls in the SAME translation unit into instructions.  Declared in the
 * platform file, winx.c would emit an external reference to a function that has
 * no body (measured: "inport_ is an undefined reference").  So the native build
 * defines XC_UART_NATIVE and gets the two instructions inline everywhere. */
#if defined(XC_UART_NATIVE)
unsigned char inport(unsigned port);
#pragma aux inport = "in al, dx" parm [dx] value [al] modify [ax];

void outport(unsigned port, unsigned char val);
#pragma aux outport = "out dx, al" parm [dx] [al] modify [];
#else
unsigned char inport(unsigned port);
void outport(unsigned port, unsigned char val);
#endif

/* Bring the port up: line speed, 8N1, FIFO, no interrupts.  Called once.
 * Returns 0 on success, or one of the XC_PORT_ERR_* values below. */
int port_open(void);

/* Selective open, so a different port can be chosen on a machine where COM1 is
 * taken: `name` is "COM1".."COM4" (0 keeps the default).  `baud` is the line
 * speed (0 keeps the default). */
int port_open_named(const char *name, long baud);

/* Describe the port for the status window: "COM1 0x3F8 @ 57600 (in/out)" or
 * "COM1 @ 57600 (CreateFile)".  Never fails; fills `out`. */
const char *port_describe(char *out, int max);

/* Push queued bytes out.  On the native build the write is done inline by
 * outport(); this is where the 32-bit build flushes its own queue.  Call it
 * from the message loop. */
void port_flush(void);

/* The local date and time, for the status window's clock.  Win16 reads the DOS
 * clock (_dos_getdate/_dos_gettime); Win32 has no such call and uses
 * GetLocalTime.  Both write "really the machine's clock" -- the whole point of
 * showing it on a box that may have been off for a month. */
void port_now(int *year, int *month, int *day, int *hour, int *minute);

/* A short reason string when port_open() failed, else 0. */
const char *port_error_text(void);

#define XC_PORT_OK       0
#define XC_PORT_ERR_NAME 1      /* unknown COM name                          */
#define XC_PORT_ERR_OPEN 2      /* the port would not open                   */
#define XC_PORT_ERR_SETUP 3     /* opened, but line settings were refused    */

#endif /* XCSERIAL_H */
