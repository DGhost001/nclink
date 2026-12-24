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
#define F_RETRY 4
#define F_ERROR 8

#define WINDOW  4
#define TPS     18                  /* ticks per second, rounded down */
#define RTO     (2 * TPS)
#define RTO_MAX (8 * TPS)
#define DEAD    (30 * TPS)
#define QUIET   (60 * TPS)          /* PING if nothing was heard for so long, */
#define WAITING (10 * TPS)          /* and with a request open, so that a lost line is noticed */
#define TXROOM  (511 - 282)         /* the ring holds one more frame of any kind */
#define OPEN_   (MAXPENDING + 2)
#define FLOWS   (link_state == LINK_UP || link_state == LINK_HELLO)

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

static struct request *open_[OPEN_];
static struct request *queue[OPEN_];   /* not completely in the window yet */
static byte  qfirst, qcount;
static word  qpos;                  /* bytes of queue[qfirst] that are */
static byte  number;
static word  order;

static word  heard;
static struct request ping;

const char      *link_address;
struct request   link_hello;
byte             link_welcome[12];
char             link_password[32];
volatile byte    link_hurry, link_lost, link_hold;
static byte      step, had_dcd;     /* of calling again */
static word      since, rest, dcd_at;
static dword     server;            /* its number; 0 = we have not been connected yet */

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
    if (FLOWS && !naked)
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

    for (i = 0; i < OPEN_; i++) {
        r = open_[i];
        if (r && r->number == fbuf[3] && type == (r->type | 0x80))
            break;
    }
    if (i == OPEN_)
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
            progress = timer = ticks;
            if (server) {
                link_state = LINK_HELLO;
                link_send(&link_hello);
            } else
                link_state = LINK_UP;
        }
        return;
    }
    if (!FLOWS || type == SYN)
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
    if (ncount && !qpos) {             /* never between the frames of a request */
        s->h.type = INVALIDATE | 0x80;
        s->h.req  = 0;
        far_copy(s->own, notes[nfirst], 6);
        s->a  = s->own;
        s->na = 6;
        nfirst = (nfirst + 1) % MAXPENDING;
        ncount--;
    } else if (qcount) {
        r     = queue[qfirst];
        s->h.flags = r->retry;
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
            s->h.flags |= F_MORE;
        else {
            qpos   = 0;
            qfirst = (qfirst + 1) % OPEN_;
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
    for (i = 0; i < OPEN_; i++)
        if (open_[i])
            limit = WAITING;
    if (ticks - heard < limit)
        return;
    heard     = ticks;              /* once in that time is enough */
    ping.type = PING;
    link_send(&ping);
}

/* ---- calling again.  Runs from the interrupts, one step at a time */
enum { D_REST, D_QUIET, D_PLUS, D_HANGUP, D_DIAL };

static void start(void)
{
    byte i;

    una = next = fresh = end = rxseq = 0;
    need_ack = send_nak = naked = 0;
    rto    = RTO;
    syn_at = ticks - TPS;
    qfirst = qcount = nfirst = ncount = 0;
    qpos   = 0;
    for (i = 0; i < OPEN_; i++)
        if (open_[i] == &ping || open_[i] == &link_hello)
            open_[i] = 0;
    ping.state = R_IDLE;
    heard      = since = ticks;
    had_dcd    = 0;
    link_state = LINK_CALL;
}

static void line_lost(byte first)
{
    link_state = LINK_DEAD;
    if (link_address) {
        step       = first;
        since      = ticks;
        link_state = first == D_REST ? LINK_DEAD : LINK_DIAL;
        tx_flush();
        rx_flush();
    }
}

/* this attempt has failed */
static void failed(void)
{
    line_lost(D_REST);
    rest = rest >= 32 * TPS ? 60 * TPS : rest * 2;
}

static void puts_(const char *s)
{
    while (*s)
        tx_putc(*s++);
}

/* looks at what the modem says: 0 nothing yet, else the first letter of a line */
static byte first, second;

static byte modem_line(void)
{
    int         c;
    byte        r;

    while ((c = rx_getc()) >= 0)
        if (c == '\r' || c == '\n') {
            r     = first;
            c     = second;
            first = second = 0;
            if (r && !(r == 'A' && c == 'T'))       /* not the echo */
                return r;
        } else if (!first)
            first = c;
        else if (!second)
            second = c;
    return 0;
}

static void redial(void)
{
    const word time = ticks - since;
    byte       c;

    switch (step) {
    case D_REST:
        if (!link_hurry && (link_hold || time < rest))
            return;
        link_hurry = link_hold = 0;
        line_lost(D_QUIET);
        return;
    case D_QUIET:                       /* the escape sequence needs a second of silence */
        if (time < TPS + 6)
            return;
        puts_("+++");
        break;
    case D_PLUS:
        if (time < TPS + 6)
            return;
        puts_("\rATH\r");
        break;
    case D_HANGUP:
        if (time < 2 * TPS)
            return;
        if (link_hold && !link_hurry) {
            line_lost(D_REST);
            return;
        }
        link_hurry = link_hold = 0;
        rx_flush();
        first = second = 0;
        puts_("ATDT");
        puts_(link_address);
        tx_putc('\r');
        break;
    case D_DIAL:
        c = modem_line();
        if (c == 'C') {                 /* CONNECT */
            nonce += 0x10001UL + ticks;
            start();
        } else if (c == 'N' || c == 'B' || c == 'E' || time > 40 * TPS)
            failed();                   /* NO CARRIER, BUSY, ERROR */
        return;
    }
    since = ticks;
    step++;
}

void link_hangup(void)
{
    _disable();
    link_hold  = 1;
    link_hurry = 0;
    if (FLOWS || link_state == LINK_CALL || (link_state == LINK_DIAL && step == D_DIAL))
        line_lost(D_QUIET);
    _enable();
}

/* The server has answered HELLO: the requests without an answer again, in their
   order, or if it has forgotten us, give them up. */
static void welcome(void)
{
    struct request *r;
    byte            i, k, resumed = link_welcome[1];

    if (link_hello.error || *(dword *) (link_welcome + 2) != server) {
        failed();                       /* another password or another folder */
        return;
    }
    for (i = 0; i < OPEN_; i++) {
        r = open_[i];
        if (!r)
            continue;
        r->got = 0;
        if (!resumed) {
            open_[i] = 0;
            r->error = E_GONE;
            r->state = R_DONE;
        } else {
            r->error = 0;
            r->retry = F_RETRY;
            for (k = qcount; k && (int) (queue[k - 1]->order - r->order) > 0; k--)
                queue[k] = queue[k - 1];
            queue[k] = r;           /* qfirst is 0 */
            qcount++;
        }
    }
    if (!resumed)
        link_lost = 1;
    rest       = 4 * TPS;
    link_state = LINK_UP;
}

/* called by ecask.asm, never twice at the same time */
void __cdecl pump(void)
{
    struct slot *s;
    int          r;

    if (link_state == LINK_DIAL || (link_state == LINK_DEAD && link_address)) {
        redial();
        return;
    }
    if (link_state != LINK_CALL && !FLOWS)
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
        if (link_address && ticks - since > 15 * TPS)
            failed();
        return;
    }
    if (link_state == LINK_HELLO && link_hello.state == R_DONE) {
        qfirst = 0;                     /* nothing else was sent */
        welcome();
        if (link_state != LINK_UP)
            return;
    }
    if (link_state == LINK_HELLO && ticks - since > 15 * TPS) {
        line_lost(D_QUIET);
        return;
    }
    if (link_address) {
        /* the modem hangs up: known at once, if the cable has this line */
        if (ask_lines() & L_DCD) {
            had_dcd = 1;
            dcd_at  = ticks;
        } else if (had_dcd && ticks - dcd_at > TPS / 2) {
            line_lost(D_PLUS);
            return;
        }
        if (!server) {
            server = *(dword *) (link_welcome + 2);
            rest   = 4 * TPS;
        }
    }
    if (link_state == LINK_UP)
        keep_alive();
    if (una != next) {
        if (ticks - progress > DEAD) {
            line_lost(D_QUIET);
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
    for (i = 0; i < OPEN_; i++)
        open_[i] = 0;
    start();
    ask_pump();
}

void link_stop(void)
{
    link_state = LINK_OFF;
}

/* Also called by keep_alive() in the interrupt part, hence all of it with interrupts off.
   Without a line the request waits for the next one. */
int link_send(struct request *r)
{
    byte i, k;

    _disable();
    for (i = 0; i < OPEN_ && open_[i]; i++)
        ;
    if (i == OPEN_) {
        _enable();
        return 0;
    }
    do {
        if (++number == 0)
            number = 1;
        for (k = 0; k < OPEN_ && !(open_[k] && open_[k]->number == number); k++)
            ;
    } while (k < OPEN_);
    r->number = number;
    r->order  = order++;
    r->retry  = 0;
    r->error  = 0;
    r->got    = 0;
    r->state  = R_WAIT;
    open_[i]  = r;
    if (link_lost && r != &ping) {
        r->error = E_GONE;              /* its handle is from before */
        r->state = R_DONE;
        open_[i] = 0;
    } else if (link_state == LINK_UP || r == &link_hello) {
        queue[(qfirst + qcount) % OPEN_] = r;
        qcount++;
    }                                   /* else welcome() sees to it */
    _enable();
    ask_pump();
    return 1;
}

/* Gives up a request whose memory will be used for something else.  Works only as
   long as no line is up, which will not send or answer it any more. */
int link_cancel(struct request *r)
{
    byte i;

    _disable();
    if (FLOWS && r->state == R_WAIT) {
        _enable();
        return 0;
    }
    for (i = 0; i < OPEN_; i++)
        if (open_[i] == r)
            open_[i] = 0;
    if (r->state == R_WAIT)
        r->state = R_IDLE;
    _enable();
    return 1;
}
