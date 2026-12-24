/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Falk Ahlendorf
 *
 * eclink.h - ECNET for DOS: serial line, reliable link and requests.
 * PROTOCOL.md is the specification. */
#ifndef ECLINK_H
#define ECLINK_H

typedef unsigned char  byte;
typedef unsigned short word;
typedef unsigned long  dword;

/* The part of ECNET.EXE that is only there while loading (compiled with -dINIT)
   lies in another segment and calls through the gates in ecres.asm. */
#ifdef INIT
#define GATE __far
#define ask_on          g_ask_on
#define ask_off         g_ask_off
#define ask_lines       g_ask_lines
#define ask_find_askorg g_ask_find_askorg
#define rx_getc         g_rx_getc
#define rx_flush        g_rx_flush
#define tx_putc         g_tx_putc
#define far_copy        g_far_copy
#define link_init       g_link_init
#define link_start      g_link_start
#define link_stop       g_link_stop
#define link_send       g_link_send
#else
#define GATE
#endif

/* ---- ecask.asm: channel A of the ASK */
#define L_CTS 1
#define L_DSR 2
#define L_DCD 4
#define L_RI  8

struct ask_stat {
    word overruns;      /* characters the SIO lost */
    word ring_full;     /* characters the ring had no room for */
    word depth[5];      /* interrupts that found 0, 1, 2, 3, more characters */
    word stalls;        /* stopped by CTS */
};

extern struct ask_stat ask_stat;
extern int             ask_flow;    /* 1 = CTS stops us (default) */
extern volatile word   ticks;       /* 18.2 per second, only between ask_on and ask_off */
#define TPS 18                      /* the same, rounded down */
extern byte            fbuf[];
extern byte            crc_hi[256], crc_lo[256], stuff[256];
#pragma aux ask_stat "_*"
#pragma aux ask_flow "_*"
#pragma aux ticks "_*"
#pragma aux fbuf "_*"
#pragma aux crc_hi "_*"
#pragma aux crc_lo "_*"
#pragma aux stuff "_*"

void     GATE __cdecl ask_on(unsigned divisor, int loop);
void     GATE __cdecl ask_off(void);
void     __cdecl ask_pump(void);    /* runs pump() now, not at the next interrupt */
int      GATE __cdecl ask_lines(void);
int      GATE __cdecl ask_find_askorg(void);
int      GATE __cdecl rx_getc(void);
void     GATE __cdecl rx_flush(void);
int      __cdecl rx_frame(void);
void     GATE __cdecl tx_putc(int c);
unsigned __cdecl tx_used(void);
void     __cdecl tx_flush(void);
void     __cdecl tx_frame(void *head, const void __far *a, unsigned na, const void __far *b, unsigned nb);
void     GATE __cdecl far_copy(void __far *to, const void __far *from, unsigned n);

/* ---- eclink.c */
enum { HELLO = 0x10, PING, BYE, STAT = 0x18, DISKSPACE,
       OPEN = 0x20, OPENDIR, READ, MD5, WRITE, TRUNC, COMMIT, CLOSE, LOCK, UNLOCK,
       MKDIR = 0x30, RMDIR, DELETE, RENAME, SETATTR, INVALIDATE = 0x40 };

#define MAXDATA    132
#define MAXPENDING 8                /* and PING, HELLO */

/* A request. The caller fills in the first part and leaves everything, also
   the memory it points to, alone until state is R_DONE. */
#define R_IDLE 0
#define R_WAIT 1
#define R_DONE 2
struct request {
    byte             type;
    byte             head[16];      /* parameters */
    byte             nhead;
    const void __far *data;         /* what follows them, may be NULL */
    word             ndata;
    void __far      *answer;
    word             max;           /* room for the answer */

    volatile byte    state;
    byte             error;         /* code from the server, 0 = none */
    word             got;           /* length of the answer, also if it is longer than max */
    byte             number, retry;
    word             order;
};
#define E_GONE 0xFD                 /* our own error: the server has forgotten the handles */


/* link_state */
#define LINK_OFF  0                 /* the program talks to the modem itself */
#define LINK_CALL 1                 /* SYN sent */
#define LINK_UP   2
#define LINK_DEAD 3                 /* no acknowledgement for 30 seconds; the next call comes later */
#define LINK_DIAL 4                 /* calling again */
#define LINK_HELLO 5
extern volatile byte link_state;

struct link_stat {
    dword sent, received;           /* frames */
    word  resent, bad, timeouts, naks;
};
extern struct link_stat link_stat;

void GATE link_init(void);               /* once, before ask_on */
void GATE link_start(dword nonce);
void GATE link_stop(void);
int GATE link_send(struct request *r);  /* 0 = 8 are open already */

/* Calling again after the line was lost, by the interrupt part.  After it, all
   requests without an answer are repeated, or get E_GONE. */
extern const char    *link_address;     /* 0 = do not */
extern struct request link_hello;       /* filled in and sent once by the loader */
extern byte           link_welcome[12]; /* its answer */
extern char           link_password[32];
extern volatile byte  link_hurry;       /* call now, if the line is dead */
extern volatile byte  link_hold;        /* the user has hung up: only link_hurry dials again */
void link_hangup(void);
extern volatile byte  link_lost;        /* the server has forgotten the handles */
int  link_cancel(struct request *r);    /* only while the line is dead; 0 = it is not */

/* called by the interrupt part, must be short and without DOS */
extern void (*link_changed)(dword id);

/* ---- ecmodem.c */
#define M_OK      0
#define M_NOMODEM 1                 /* does not answer AT */
#define M_FAILED  2                 /* the modem's text is in modem_text */
#define M_TIMEOUT 3
#define M_BREAK   4
extern char modem_text[64];
int  modem_dial(const char *address, unsigned seconds, int (*stop)(void));
void modem_hangup(void);
void wait_ticks(word n);

#endif
