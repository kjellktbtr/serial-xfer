/* XC.COM — serial agent for vintage DOS, written in C (Open Watcom, tiny model,
 * 8086 code).  Speaks the same wire protocol as XFER.COM (see PROTOCOL.md),
 * and adds protocol-v2 features: command execution, screen/memory capture,
 * sector imaging and an optional resident (TSR) mode.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef XC_H
#define XC_H

#define CHUNK       128         /* file/stream bytes per DATA packet           */
#define FRAME_MAX   600         /* largest COBS frame we accept                */
#define PKT_MAX     600         /* largest decoded packet                      */
#define XC_VERSION  3           /* protocol version: 3 adds T_REBOOT(25)       */

/* --- packet types (1..16 are the frozen base + v1/v2 numbers from XFER.COM) */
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
/* --- protocol v2 additions (this agent only) ---------------------------- */
#define T_INFO    17
#define T_EXEC    20
#define T_SCREEN  21
#define T_EOF     22
#define T_TSR     23
#define T_SECTOR  24
#define T_REBOOT  25            /* v2.1: reset the machine (0 warm, 1 cold)   */

#define T_ACK     0x10
#define T_NAK     0x11

/* EXEC flags */
#define EXFL_ECHO   0x01        /* also mirror the output on the DOS screen    */
#define EXFL_KEEP   0x02        /* keep running after host disconnect (no-op)  */

/* T_EOF status bits */
#define EOF_TRUNC   0x8000      /* output was truncated at XC_EXEC_MAX         */
#define XC_EXEC_MAX 262144UL    /* 256 KB capture cap                          */

/* --- file handles we keep open across packets (T_OPEN / T_GET) ----------- */
#define MAX_REC 4
typedef struct {
    int           used;
    int           handle;
    unsigned long crc;
} rec_t;
extern rec_t recs[MAX_REC];

/* --- shared buffers (kept small: tiny model, everything in one segment) -- */
extern unsigned char rxf[FRAME_MAX];
extern unsigned char pk[PKT_MAX];
extern unsigned char tx[FRAME_MAX + 16];
extern unsigned char op[PKT_MAX];
extern unsigned char fbuf[CHUNK];
extern unsigned char ob[16];
extern unsigned char dta[128];

/* --- runtime configuration (set by xc_parse_args) ----------------------- */
extern unsigned      v_base;    /* UART I/O base port                          */
extern unsigned      v_div;     /* 115200 / baud                               */
extern int           v_com;     /* COM number 1..4 (banner only)               */
extern const char   *v_baudstr; /* baud digits, for the banner                 */
extern unsigned char v_seq;     /* last packet sequence number                 */
extern unsigned char v_type;
extern unsigned      v_dlen;
extern int           g_resident;/* 1 when running from the resident hook       */
extern unsigned char g_quit;    /* 1 when the operator pressed Q              */

/* --- protocol (xc_proto.c) ---------------------------------------------- */
unsigned      crc16(const unsigned char *d, unsigned n);
unsigned long crc32_upd(unsigned long crc, const unsigned char *d, unsigned n);
int  cobs_decode(const unsigned char *in, int n, unsigned char *out);
int  cobs_encode(const unsigned char *in, int n, unsigned char *out);
int  read_frame(void);          /* -> decoded length in pk[] (0 = drop)        */
int  send_packet_far(unsigned char type, unsigned char seq,
                     unsigned char far *data, unsigned n);
int  send_packet_wait_far(unsigned char type, unsigned char seq,
                          unsigned char far *data, unsigned n);
#define send_packet(t, s, d, n)      send_packet_far((t), (s), near_far((void *)(d)), (n))
#define send_packet_wait(t, s, d, n) send_packet_wait_far((t), (s), near_far((void *)(d)), (n))
void send_ack(unsigned char seq, const unsigned char *data, unsigned n);
void send_nak(unsigned char seq);

/* --- serial port (xc_uart.c) -------------------------------------------- */
void uart_init(void);
int  uart_getc(void);           /* -1 on operator abort (exits)                */
void uart_putc(int c);
void uart_puts(const char *s);
void uart_flush(void);          /* wait until the TX shift register drains     */
int  kbd_quit_pressed(void);    /* 1 when Q was pressed (and sets g_quit)      */

/* --- screen / console (xc_video.c) -------------------------------------- */
void con_puts(const char *s);
void err_puts(const char *s);
void out_puts(const char *s);
void out_putc(int c);
void err_putc(int c);
void con_putc(int c);
unsigned char far *screen_text_page(unsigned *off_out, unsigned *bytes_out,
                                    unsigned char *cols, unsigned char *rows);
void screen_mem(unsigned *seg, unsigned *off, unsigned *len);

/* --- file system helpers (xc_fs.c) -------------------------------------- */
int  fs_open_write(const char *name);            /* create+truncate, -1 = err */
int  fs_open_read(const char *name);             /* -1 = err                  */
int  fs_open_rw(const char *name, int create);   /* -1 = err                  */
unsigned fs_read(int h, void *buf, unsigned n);
unsigned fs_write(int h, const void *buf, unsigned n);
long fs_seek(int h, unsigned long off);
void fs_close(int h);
int  fs_mkdir(const char *path);
int  fs_rmdir(const char *path);
int  fs_delete(const char *path);
int  fs_rename(const char *oldname, const char *newname);
int  fs_getftime(int h, unsigned *date, unsigned *time);
int  fs_setftime(int h, unsigned date, unsigned time);
void dos_reset_disk(void);
void dos_reboot(unsigned mode);  /* never returns: 0 = warm, 1 = cold boot      */

/* --- directory listing (xc_fs.c) ---------------------------------------- */
void serve_list(const char *spec, unsigned char seq);

/* --- download (xc_fs.c) ------------------------------------------------- */
void serve_get(const char *name, unsigned char seq);

/* --- v2: exec / screen / sector / tsr ----------------------------------- */
void do_exec(const unsigned char *data, unsigned n, unsigned char seq);
void do_screen(const unsigned char *data, unsigned n, unsigned char seq);
void do_sector(const unsigned char *data, unsigned n, unsigned char seq);
void do_tsr(const unsigned char *data, unsigned n, unsigned char seq);
void do_info(unsigned char seq);

/* --- stream helpers (xc_video.c) ---------------------------------------- */
/* Send `n` bytes as DATA packets; returns 0 on success, -1 if the host
 * stopped ACKing. */
int send_stream(unsigned char far *data, unsigned long n, unsigned char *seqp);
unsigned char far *near_far(void *p);
void send_eof(unsigned long total, unsigned status, unsigned char *seqp);

/* --- resident mode (xc_tsr.c) ------------------------------------------- */
int  tsr_status(char *buf);     /* -> length; 0 = not resident               */
int  tsr_install(void);
int  tsr_remove(void);
void tsr_go_resident(void);
void tsr_poll(void);            /* called from INT 1Ch / INT 28h             */
extern unsigned char tsr_busy;  /* 1 while a resident transfer is active     */

/* --- packet dispatch (xc.c) --------------------------------------------- */
int  handle_packet(void);       /* 0 = continue, 1 = quit                    */
void xc_banner(void);

#endif /* XC_H */
