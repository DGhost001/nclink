/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Falk Ahlendorf
 *
 * eclink.c - ECNET for DOS: the reliable link and the requests, PROTOCOL.md
 * sections 2 and 3. pump() does all the work and runs from the interrupts, so
 * nothing here may call DOS or the C library. */
#include <i86.h>
#include "eclink.h"

#define SYN    0x01
#define ACK    0x02
#define SYNACK 0x03
#define F_NAK   1
#define F_MORE  2
#define F_ERROR 8

#define WINDOW  4
#define TPS     18                  /* ticks per second, rounded down */
#define RTO     (2 * TPS)
#define RTO_MAX (8 * TPS)
#define DEAD    (30 * TPS)
#define QUIET   (60 * TPS)          /* PING if nothing was heard for so long, */
#define WAITING (10 * TPS)          /* and with a request open, so that a lost line is noticed */
#define TXROOM  (511 - 282)         /* the ring holds one more frame of any kind */

struct head { byte type, seq, ack, req, flags; };

/* A numbered frame. Its data stays where the request has it. */
struct slot {
    struct head h;
    byte na, nb;
    const void __far *a;
    const void __far *b;
    byte own[6];
};

struct link_stat link_stat;
volatile byte    link_state;
void           (*link_changed)(dword id);

static dword nonce;
static struct slot win[WINDOW];     /* number & 3 */
static byte  una, next, fresh, end; /* first unacknowledged; next to send; first never sent; next free */
static byte  rxseq;
static byte  need_ack;              /* frames received since our last acknowledgement */
static byte  send_nak, naked;
static word  rto, timer, progress, syn_at;

static struct request *open_[MAXPENDING];
static struct request *queue[MAXPENDING];   /* not completely in the window yet */
static byte  qfirst, qcount;
static word  qpos;                  /* bytes of queue[qfirst] that are */
static byte  number;

static word  heard;
static struct request ping;

static byte  notes[MAXPENDING][6];  /* INVALIDATE to be answered */
static byte  nfirst, ncount;

void link_init(void)
{
    word i, c;
    byte k;

    for (i = 0; i < 256; i++) {
        c = i << 8;
        for (k = 0; k < 8; k++)
            c = (c & 0x8000) ? (c << 1) ^ 0x1021 : c << 1;
        crc_hi[i] = c >> 8;
        crc_lo[i] = (byte) c;
        stuff[i]  = 0;
    }
    stuff[0xC0] = 0xDC;
    stuff[0xDB] = 0xDD;
    stuff[0x2B] = 0xDE;
    stuff[0xFF] = 0xDF;
}

/* ---- receiving */
static void want_resend(void)
{
    if (link_state == LINK_UP && !naked)
        naked = send_nak = 1;
}

static void acked(void)
{
    const byte n = fbuf[2] - una;

    if (n > (byte) (fresh - una))
        return;                     /* old news */
    if (n) {
        una      = fbuf[2];
        rto      = RTO;
        timer    = progress = ticks;
        if ((byte) (next - una) > WINDOW)
            next = una;             /* we were repeating what has arrived after all */
    }
    if (fbuf[0] == ACK && (fbuf[4] & F_NAK))
        next = una;
}

static void message(void)
{
    const byte type = fbuf[0], flags = fbuf[4], len = fbuf[5];
    struct request *r;
    word room;
    byte i;

    for (i = 0; i < MAXPENDING; i++) {
        r = open_[i];
        if (r && r->number == fbuf[3] && type == (r->type | 0x80))
            break;
    }
    if (i == MAXPENDING)
        return;
    if ((flags & F_ERROR) && !r->got)
        r->error = len ? fbuf[6] : 0x1F;
    if (r->got < r->max) {
        room = r->max - r->got;
        far_copy((byte __far *) r->answer + r->got, fbuf + 6, len < room ? len : room);
    }
    r->got += len;
    if (!(flags & F_MORE)) {
        open_[i] = 0;
        r->state = R_DONE;
    }
}

static void frame_in(void)
{
    byte type = fbuf[0], behind;

    heard = ticks;
    if (type == SYNACK) {
        if (link_state == LINK_CALL && fbuf[5] == 4 && *(dword *) (fbuf + 6) == nonce) {
            link_state = LINK_UP;
            progress = timer = ticks;
        }
        return;
    }
    if (link_state != LINK_UP || type == SYN)
        return;
    acked();
    if (type < 0x10)
        return;
    behind = rxseq - fbuf[1];
    if (behind) {
        if (behind <= WINDOW)
            need_ack = 2;           /* a repeat: our acknowledgement was lost */
        else
            want_resend();
        return;
    }
    if (type == INVALIDATE) {
        if (ncount == MAXPENDING)
            return;                 /* no room, the server will repeat it */
        if (fbuf[5] == 6) {
            far_copy(notes[(nfirst + ncount) % MAXPENDING], fbuf + 6, 6);
            ncount++;
            if (link_changed)
                link_changed(*(dword *) (fbuf + 6));
        }
    } else
        message();
    rxseq++;
    naked = 0;
    need_ack = (fbuf[4] & F_MORE) ? need_ack + 1 : 2;
    link_stat.received++;
}

/* ---- sending */
static void control(byte type, byte flags, void *data, byte n)
{
    struct head h;

    h.type  = type;
    h.seq   = 0;
    h.ack   = type == ACK ? rxseq : 0;
    h.req   = 0;
    h.flags = flags;
    tx_frame(&h, data, n, 0, 0);
}

/* puts the next frame into the window; 0 = no room or nothing to send */
static int fill(void)
{
    struct slot    *s = &win[end % WINDOW];
    struct request *r;
    word            total, n;

    if ((byte) (end - una) >= WINDOW)
        return 0;
    s->h.flags = 0;
    s->b  = 0;
    s->nb = 0;
    if (ncount) {
        s->h.type = INVALIDATE | 0x80;
        s->h.req  = 0;
        far_copy(s->own, notes[nfirst], 6);
        s->a  = s->own;
        s->na = 6;
        nfirst = (nfirst + 1) % MAXPENDING;
        ncount--;
    } else if (qcount) {
        r     = queue[qfirst];
        total = r->nhead + r->ndata;
        s->h.type = r->type;
        s->h.req  = r->number;
        s->a  = 0;
        s->na = 0;
        if (qpos < r->nhead) {
            s->a  = r->head + qpos;
            s->na = r->nhead - qpos;
        }
        n = total - qpos - s->na;
        if (n > MAXDATA - s->na)
            n = MAXDATA - s->na;
        if (n) {
            s->b  = (const byte __far *) r->data + (qpos + s->na - r->nhead);
            s->nb = n;
        }
        qpos += s->na + s->nb;
        if (qpos < total)
            s->h.flags = F_MORE;
        else {
            qpos   = 0;
            qfirst = (qfirst + 1) % MAXPENDING;
            qcount--;
        }
    } else
        return 0;
    s->h.seq = end;
    if (una == end)
        progress = ticks;
    end++;
    return 1;
}

static void keep_alive(void)
{
    byte i;
    word limit = QUIET;

    if (ping.state == R_WAIT)
        return;
    for (i = 0; i < MAXPENDING; i++)
        if (open_[i])
            limit = WAITING;
    if (ticks - heard < limit)
        return;
    heard     = ticks;              /* once in that time is enough */
    ping.type = PING;
    link_send(&ping);
}

/* called by ecask.asm, never twice at the same time */
void __cdecl pump(void)
{
    struct slot *s;
    int          r;

    if (link_state != LINK_CALL && link_state != LINK_UP)
        return;
    while ((r = rx_frame()) != 0) {
        if (r == 1)
            frame_in();
        else {
            link_stat.bad++;
            want_resend();
        }
    }
    if (link_state == LINK_CALL) {
        if (ticks - syn_at >= TPS && tx_used() <= TXROOM) {
            syn_at = ticks;
            control(SYN, 0, &nonce, 4);
        }
        return;
    }
    keep_alive();
    if (una != next) {
        if (ticks - progress > DEAD) {
            link_state = LINK_DEAD;
            return;
        }
        if (ticks - timer >= rto) {
            link_stat.timeouts++;
            rto   = rto * 2 > RTO_MAX ? RTO_MAX : rto * 2;
            timer = ticks;
            next  = una;
        }
    }
    if (send_nak && tx_used() <= TXROOM) {
        send_nak = need_ack = 0;
        link_stat.naks++;
        control(ACK, F_NAK, 0, 0);
    }
    while (tx_used() <= TXROOM) {
        if (next == end && !fill())
            break;
        s = &win[next % WINDOW];
        s->h.ack = rxseq;
        need_ack = 0;
        tx_frame(&s->h, s->a, s->na, s->b, s->nb);
        timer = ticks;
        if (next == fresh)
            fresh++;
        else
            link_stat.resent++;
        next++;
        link_stat.sent++;
    }
    /* Every second frame and every end of a message is enough. */
    if (need_ack >= 2 && tx_used() <= TXROOM) {
        need_ack = 0;
        control(ACK, 0, 0, 0);
    }
}

/* ---- for the program */
void link_start(dword n)
{
    byte i;

    link_state = LINK_OFF;
    nonce = n;
    una = next = fresh = end = rxseq = 0;
    need_ack = send_nak = naked = 0;
    rto    = RTO;
    syn_at = ticks - TPS;
    qfirst = qcount = nfirst = ncount = 0;
    qpos   = 0;
    for (i = 0; i < MAXPENDING; i++)
        open_[i] = 0;
    ping.state = R_IDLE;
    heard      = ticks;
    link_state = LINK_CALL;
    ask_pump();
}

void link_stop(void)
{
    link_state = LINK_OFF;
}

/* also called by keep_alive() in the interrupt part, hence all of it with interrupts off */
int link_send(struct request *r)
{
    byte i, k;

    _disable();
    for (i = 0; i < MAXPENDING && open_[i]; i++)
        ;
    if (i == MAXPENDING) {
        _enable();
        return 0;
    }
    do {
        if (++number == 0)
            number = 1;
        for (k = 0; k < MAXPENDING && !(open_[k] && open_[k]->number == number); k++)
            ;
    } while (k < MAXPENDING);
    r->number = number;
    r->error  = 0;
    r->got    = 0;
    r->state  = R_WAIT;
    open_[i]  = r;
    queue[(qfirst + qcount) % MAXPENDING] = r;
    qcount++;
    _enable();
    ask_pump();
    return 1;
}
