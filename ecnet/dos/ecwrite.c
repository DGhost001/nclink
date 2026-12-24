/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Falk Ahlendorf
 *
 * ecwrite.c - ECNET for DOS: open files, and what happens to the data that was
 * written to them.
 *
 * It goes to the cache on the disk first.  work() sends it from there, a step at
 * a time: called while the foreground waits for something, and by the timer or
 * while DOS waits for a key.  Both never run at the same time (rbusy in
 * ecres.asm).  Without a cache it goes to the send buffers directly.
 *
 * If the server has forgotten the handles (it was started anew, or the line was
 * dead for too long), files are opened again and everything is sent once more. */
#include <dos.h>
#include <i86.h>
#include "ecfile.h"

struct ofile         ofiles[NOPEN];
struct page          file_page;
struct file_rec      new_rec;
struct ec_sent       sent;
dword                serial;
volatile word        changes;

#define CHANGED_MAX 8
static volatile dword changed_id[CHANGED_MAX];
static volatile byte  nchanged;         /* more than CHANGED_MAX: all files */

#define WBUFS 3
static struct wbuf {
    struct request r;
    struct ofile  *e;                   /* 0 = free */
    byte           data[PAGE];
} wbufs[WBUFS];

/* one request at a time that is not a WRITE */
static struct request job;
static struct ofile  *job_file;         /* 0 = none is under way */
static byte           job_kind;
enum { J_OPEN, J_CUT, J_SIZE, J_COMMIT, J_CLOSE, J_ABORT };
static byte           job_answer[40], job_data[80];
static byte           had_cache;

/* ---- the line */
/* the line is up, or comes up now; 0 = it is dead */
byte online(void)
{
    if (retrying && link_state == LINK_DEAD) {
        retrying   = 0;
        link_hurry = 1;
    }
    while (link_state != LINK_UP)
        if (link_state == LINK_DEAD && !link_hurry)
            return 0;
    return 1;
}

word start(struct request *r, byte type, byte nhead)
{
    r->type  = type;
    r->nhead = nhead;
    return online() && link_send(r) ? 0 : DEAD;
}

/* 0, an error code or DEAD */
word finish(struct request *r)
{
    while (r->state != R_DONE)
        if (link_state != LINK_UP && !online() && link_cancel(r))
            return DEAD;
    return r->error;
}

/* ---- INVALIDATE */
void changed(dword id)
{
    changes++;
    if (nchanged < CHANGED_MAX)
        changed_id[nchanged] = id;
    if (nchanged <= CHANGED_MAX)
        nchanged++;
}

void collect(void)
{
    struct ofile *e;
    dword         ids[CHANGED_MAX];
    byte          n, i;

    if (!nchanged)
        return;
    _disable();
    n = nchanged;
    for (i = 0; i < CHANGED_MAX; i++)
        ids[i] = changed_id[i];
    nchanged = 0;
    _enable();
    for (e = ofiles; e < ofiles + NOPEN; e++) {
        if (!e->state)
            continue;
        for (i = 0; i < n; i++)
            if (i == CHANGED_MAX || ids[i] == e->id) {
                e->flags |= e->flags & MODIFIED ? CHANGED | FOREIGN : CHANGED;
                if (!file_page.hi && file_page.key == e - ofiles + 1)
                    file_page.key = 0;
                break;
            }
    }
}

/* ---- the table */
struct ofile *new_file(void)
{
    struct ofile *e;
    byte         *p;
    word          i;

    for (e = ofiles; e < ofiles + NOPEN; e++)
        if (!e->state) {
            for (p = (byte *) e, i = 0; i < sizeof(*e); i++)
                p[i] = 0;
            return e;
        }
    return 0;
}

/* that has the changes to a file of the cache; there is only one */
static struct ofile *owner(int f)
{
    struct ofile *e;

    for (e = ofiles; e < ofiles + NOPEN; e++)
        if (e->state && e->f == f && (e->flags & MODIFIED))
            return e;
    return 0;
}

void lost_pages(int f)
{
    struct ofile *e = owner(f);

    if (e)
        e->flags |= NORECOVER;
}

void begin(struct ofile *e)
{
    if (e->flags & MODIFIED)
        return;
    e->flags |= MODIFIED;
    e->limit  = e->size;
    e->serial = ++serial;
}

/* for ECNET without parameters.  The index must be a word: with a byte the compiler (Open Watcom,
   -os) stores the 0 at a wrong address, because it does not clear BH. */
static void keep_name(const char *name, word n)
{
    word i;

    for (i = 0; i < sizeof(sent.name) - 1 && i < n && name[i]; i++)
        sent.name[i] = name[i];
    sent.name[i] = 0;
}

void release(struct ofile *e, word error)
{
    const char *p, *name;

    if (error && error != E_CONFLICT) {
        sent.failed++;
        sent.name[0] = 0;
        if (e->f) {
            for (p = name = cache_record(e->f)->path; *p; p++)
                if (*p == '\\')
                    name = p + 1;
            keep_name(name, sizeof(sent.name));
        }
    }
    if (e->f && f_open[e->f])
        f_open[e->f]--;
    if (file_page.key == e - ofiles + 1)
        file_page.key = file_page.hi = 0;
    e->state    = F_FREE;
    e->error    = (byte) error;
}

/* ---- sending */
static struct wbuf *free_buffer(void)
{
    struct wbuf *w;

    for (w = wbufs; w < wbufs + WBUFS; w++)
        if (!w->e)
            return w;
    return 0;
}

/* From here on the request is on its way: if the line dies it will be repeated. */
static void launch(struct wbuf *w, struct ofile *e, dword at, word lo, word hi)
{
    *(word *) w->r.head        = e->handle;
    *(dword *) (w->r.head + 2) = at + lo;
    w->r.type   = WRITE;
    w->r.nhead  = 6;
    w->r.data   = w->data + lo;
    w->r.ndata  = hi - lo;
    w->r.answer = 0;
    w->r.max    = 0;
    w->e        = e;
    e->flying++;
    link_send(&w->r);
}

/* The changed bytes of file_page go to the cache.  0 = not now. */
byte put_away(void)
{
    struct ofile *e = ofiles + file_page.key - 1;
    struct wbuf  *w;

    if (!file_page.hi)
        return 1;
    if (!e->error) {
        if (e->f) {
            if (!cache_change(e->f, (word) file_page.number, file_page.data, file_page.lo, file_page.hi, e->serial)
                && cache_on) {
                cache_tick();
                return 0;
            }
        } else {
            if ((e->flags & (CUT | STALE)) || link_state != LINK_UP || (w = free_buffer()) == 0)
                return 0;
            far_copy(w->data, file_page.data, PAGE);
            launch(w, e, file_page.number << 9, file_page.lo, file_page.hi);
        }
    }
    file_page.lo = file_page.hi = 0;
    if (e->flags & FOREIGN)
        file_page.key = 0;              /* the rest of the page may be old */
    return 1;
}

static void send_page(void)
{
    struct wbuf  *w = free_buffer();
    struct ofile *e;
    dword         at;
    word          lo, hi;
    int           s;

    if (!w)
        return;
    for (s = pg_unsent(0); s >= 0; s = pg_unsent(s + 1)) {
        e = owner(pg_file[s]);
        if (!e || e->error || (e->flags & (STALE | CUT)))
            continue;
        at = (dword) pg_page[s] << 9;
        cache_send(s, w->data, &lo, &hi, (e->flags & RESENT) != 0);
        if (!cache_on)
            return;
        if (at + hi > e->size)
            hi = e->size > at ? (word) (e->size - at) : 0;
        if (lo < hi)
            launch(w, e, at, lo, hi);
        return;
    }
}

/* all WRITEs have been answered */
static byte drained(struct ofile *e)
{
    if (e->flying)
        return 0;
    return e->error || !(file_page.hi && file_page.key == e - ofiles + 1) && !cache_waits(e->f);
}

/* ---- the other requests */
static void send_job(struct ofile *e, byte kind, byte type, byte nhead, word ndata)
{
    job_file   = e;
    job_kind   = kind;
    job.type   = type;
    job.nhead  = nhead;
    job.data   = job_data;
    job.ndata  = ndata;
    job.answer = job_answer;
    job.max    = sizeof(job_answer);
    link_send(&job);
}

static void send_size(struct ofile *e, byte kind, dword size)
{
    *(word *) job.head        = e->handle;
    *(dword *) (job.head + 2) = size;
    send_job(e, kind, TRUNC, 6, 0);
}

static void next_job(void)
{
    struct ofile *e;
    const char   *path;
    word          n;

    for (e = ofiles; e < ofiles + NOPEN; e++) {
        if (!e->state)
            continue;
        if (e->flags & LATER) {
            if (ticks - e->later < 180)
                continue;
            e->flags &= ~LATER;
        }
        if (e->flags & STALE) {
            if (e->error)
                continue;
            job.head[0] = e->mode & 0x70 | (e->flags & (MODIFIED | CREATED) ? 2 : e->mode & 7);
            job.head[1] = e->flags & TRYNEW ? 3 : 1;
            job.head[2] = 0;
            path = cache_record(e->f)->path;
            for (n = 0; path[n]; n++)
                job_data[n] = path[n];
            if (cache_on)
                send_job(e, J_OPEN, OPEN, 3, n);
            return;
        }
        if ((e->flags & CUT) && !e->error) {
            send_size(e, J_CUT, e->cut);
            return;
        }
        if (!e->want || !drained(e))
            continue;
        if (e->error && e->want != W_CLOSE) {
            e->want = 0;
            continue;
        }
        if ((e->flags & FIXSIZE) && !e->error) {
            send_size(e, J_SIZE, e->size);
            return;
        }
        if (e->want == W_SYNC || (e->want == W_COMMIT && !(e->flags & (MODIFIED | CREATED)))) {
            e->want = 0;
            continue;
        }
        *(word *) job.head       = e->handle;
        *(word *) (job.head + 3) = e->time;
        *(word *) (job.head + 5) = e->date;
        if (e->error || (e->flags & DISCARD)) {
            job.head[2] = 4;
            send_job(e, J_ABORT, CLOSE, 7, 0);
            return;
        }
        n = 0;
        job.head[2] = e->flags & SETTIME ? 1 : 0;
        if ((e->flags & RESENT) && !(e->flags & FOREIGN)) {
            job.head[2] |= 2;
            far_copy(job_data, cache_record(e->f)->md5, 16);
            n = 16;
        }
        if (e->want == W_CLOSE)
            send_job(e, J_CLOSE, CLOSE, 7, n);
        else
            send_job(e, J_COMMIT, COMMIT, 7, n);
        return;
    }
}

/* The changes of e are in the server's file; or stored beside it: then the answer has that name,
   and conflict is its length. */
void committed(struct ofile *e, const byte *answer, byte conflict)
{
    struct ofile *o;

    if (conflict) {
        sent.conflicts++;
        keep_name((const char *) answer + 1, conflict - 1);
    }

    if (e->f) {
        far_copy(&new_rec, cache_record(e->f), sizeof(new_rec));
        if (!conflict) {
            new_rec.size = *(dword *) answer;
            new_rec.time = *(word *) (answer + 4);
            new_rec.date = *(word *) (answer + 6);
            new_rec.attr |= 0x20;
            far_copy(new_rec.md5, answer + 8, 16);
        }
        cache_commit(e->f, &new_rec, !conflict && !(e->flags & FOREIGN));
    }
    for (o = ofiles; o < ofiles + NOPEN; o++)
        if (o->state && o->id == e->id && (o != e || conflict || (e->flags & FOREIGN)))
            o->flags |= CHANGED;
    if (file_page.key == e - ofiles + 1 && (conflict || (e->flags & FOREIGN)))
        file_page.key = 0;
    e->flags &= ~(MODIFIED | CREATED | FOREIGN | NORECOVER | RESENT | SETTIME | FIXSIZE | CUT);
    changes++;                          /* MD5s that are on their way are old */
}

static void job_done(void)
{
    struct ofile *e = job_file;
    const byte    error = job.error;
    const dword   size = *(dword *) (job_answer + 12);
    byte          i;

    job_file = 0;
    if (error == E_GONE)
        return;                         /* session_lost() has seen to it, or will */
    if (error == E_CONFLICT && (job_kind == J_COMMIT || job_kind == J_CLOSE)) {
        committed(e, job_answer, job.got);
        e->refused = E_CONFLICT;
        if (job_kind == J_CLOSE)
            release(e, E_CONFLICT);
        else if (e->want == W_COMMIT)
            e->want = 0;
        return;
    }
    switch (job_kind) {
    case J_OPEN:
        if (error == E_NOFILE && !(e->flags & TRYNEW) && (e->flags & MODIFIED) && !e->limit) {
            e->flags |= TRYNEW;         /* it was new, or nothing of the old one is needed */
            return;
        }
        if (error == E_SHARE && e->state == F_CLOSING) {
            e->flags |= LATER;
            e->later  = ticks;
            return;
        }
        if (error) {
            e->error = error;
            return;
        }
        e->flags &= ~(STALE | TRYNEW);
        e->handle = *(word *) job_answer;
        if (e->flags & MODIFIED) {
            e->flags |= RESENT | FIXSIZE;
            if (e->limit < size) {
                e->flags |= CUT;
                e->cut    = e->limit;
            }
            cache_again(e->f);
        } else {
            const byte *md5 = cache_record(e->f)->md5;

            for (i = 0; i < 16 && md5[i] == job_answer[16 + i]; i++)
                ;
            if (i < 16)
                e->flags |= CHANGED;
        }
        return;
    case J_CUT:
        e->flags &= ~CUT;
        break;
    case J_SIZE:
        e->flags &= ~FIXSIZE;
        break;
    case J_COMMIT:
        e->refused = error;
        if (e->want == W_COMMIT)        /* it may have been closed since */
            e->want = 0;
        if (!error)
            committed(e, job_answer, 0);
        return;                         /* after an error the changes are still there */
    case J_CLOSE:
        if (error)
            break;
        if (e->flags & (MODIFIED | CREATED | SETTIME))
            committed(e, job_answer, 0);
        release(e, 0);
        return;
    case J_ABORT:
        if (e->f && (e->flags & MODIFIED))
            cache_drop(e->f);
        release(e, e->error);
        return;
    }
    if (error)
        e->error = error;               /* a CLOSE is sent again then, without the changes */
}

/* ---- after a long time without a line */
static void session_lost(void)
{
    struct ofile *e;

    for (e = ofiles; e < ofiles + NOPEN; e++) {
        if (!e->state || (e->flags & STALE))
            continue;
        e->flags |= STALE;
        if (e->locks || !e->f || (e->flags & MODIFIED) && (e->flags & (NORECOVER | FOREIGN)))
            if (!e->error)
                e->error = E_GENERAL;   /* what others did in the meantime cannot be known */
        e->locks = 0;
    }
}

static void answers(void)
{
    struct wbuf *w;

    for (w = wbufs; w < wbufs + WBUFS; w++)
        if (w->e && w->r.state == R_DONE && !(w->r.error == E_GONE && link_lost)) {
            w->e->flying--;
            if (w->r.error && w->r.error != E_GONE && !w->e->error)
                w->e->error = w->r.error;
            w->e = 0;
        }
    if (job_file && job.state == R_DONE && !(job.error == E_GONE && link_lost))
        job_done();
}

/* ---- called again and again */
word work(void)
{
    struct ofile *e;

    if (link_lost) {
        link_lost = 0;                  /* all requests have their E_GONE already */
        session_lost();
    }
    answers();
    collect();
    if (cache_on)
        had_cache = 1;
    else if (had_cache) {
        had_cache = 0;                  /* a disk error */
        for (e = ofiles; e < ofiles + NOPEN; e++) {
            if ((e->flags & (MODIFIED | STALE)) && !e->error)
                e->error = E_GENERAL;
            e->f = NOFILE;
        }
    }
    if (file_page.hi && ofiles[file_page.key - 1].want)
        put_away();
    for (e = ofiles; e < ofiles + NOPEN; e++) {
        if (!e->state)
            continue;
        if ((e->flags & SAVE) && !(file_page.hi && file_page.key == e - ofiles + 1)) {
            e->flags &= ~SAVE;
            if (e->f && !e->error && !(e->flags & (NORECOVER | FOREIGN))) {
                new_rec.pending = e->flags & CREATED ? 2 : 1;
                new_rec.settime = (e->flags & SETTIME) != 0;
                new_rec.newsize = e->size;
                new_rec.limit   = e->limit;
                new_rec.serial  = e->serial;
                new_rec.newtime = e->time;
                new_rec.newdate = e->date;
                cache_closed(e->f, &new_rec);
                e->flags |= SAVED;
            }
        }
        if (e->state == F_CLOSING && (e->flags & STALE) && !e->flying && job_file != e
            && (e->error || (e->flags & DISCARD) || !(e->flags & (MODIFIED | CREATED)))) {
            if (e->f && (e->flags & MODIFIED))
                cache_drop(e->f);
            release(e, e->error);
        } else if (e->error && e->want && e->want != W_CLOSE)
            e->want = 0;
    }
    if (link_state == LINK_UP && !link_lost) {
        if (cache_unsent)
            send_page();
        if (!job_file)
            next_job();
    }
    work_left = cache_unsent || job_file || link_lost;
    for (e = ofiles; e < ofiles + NOPEN; e++)
        if (e->state && (e->want || e->flying || (e->flags & (STALE | CUT))))
            work_left = 1;
    return 0;
}

void __cdecl background(void)
{
    work();
}

/* ---- waiting for it */
word ready(struct ofile *e)
{
    while (e->flags & STALE) {
        if (e->error)
            return e->error;
        if (!online())
            return DEAD;
        work();
    }
    return 0;
}

word reach(struct ofile *e, byte want)
{
    if (want == W_COMMIT)
        e->refused = 0;
    if (e->want < want)
        e->want = want;
    work();
    while (e->want) {
        if (!online()) {
            if (e->want == W_SYNC)
                e->want = 0;
            return DEAD;
        }
        work();
    }
    return e->error ? e->error : want == W_COMMIT ? e->refused : 0;
}

/* The answer to a COMMIT means that all changes are in the file: none may be added before it. */
word settled(struct ofile *e)
{
    while (e->want == W_COMMIT) {
        if (!online()) {
            if (job_file == e)
                return DEAD;
            e->want = 0;
        } else
            work();
    }
    return 0;
}

word closings(void)
{
    struct ofile *e;

    for (e = ofiles; e < ofiles + NOPEN; e++)
        while (e->state == F_CLOSING && !(e->flags & LATER)) {
            if (!online())
                return DEAD;
            work();
        }
    return 0;
}

word others(struct ofile *e)
{
    struct ofile *o;
    word          error;

    for (o = ofiles; o < ofiles + NOPEN; o++)
        if (o != e && o->state == F_OPEN && o->id == e->id && (o->flags & MODIFIED)) {
            error = reach(o, W_COMMIT);
            if (error == DEAD)
                return DEAD;
        } else if (o->state == F_CLOSING && o->id == e->id && closings())
            return DEAD;
    return 0;
}

void start_close(struct ofile *e)
{
    e->state = F_CLOSING;
    e->want  = W_CLOSE;
    if ((e->flags & (MODIFIED | CREATED)) && !(e->flags & DISCARD))
        e->flags |= SAVE;
    work();
}
