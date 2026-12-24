/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Falk Ahlendorf
 *
 * ecredir.c - ECNET for DOS: the drive.  DOS 3.x hands all operations on a
 * network drive to INT 2Fh, AH = 11h (the "network redirector"); ecres.asm
 * calls redir() for them on our own stack.  We are inside DOS here and must
 * not call it.  What is written goes to ecwrite.c.
 *
 * What is read goes through the cache on the local disk (eccache.c).  Each
 * open asks the server, which answers with the MD5; if the line is dead, what
 * the cache has is still readable. */
#include <dos.h>
#include <i86.h>
#include "eclink.h"
#include "ecredir.h"
#include "ecfile.h"

#define NOT_REMOTE 0xFFFF       /* handle of a directory while the line is dead */
#define AHEAD 2                 /* requests of 8 pages under way while reading */

#define A_VOLUME 0x08
#define A_DIR    0x10

/* DOS 3.10-3.31: the swappable data area */
#define SDA_DTA     0x0C
#define SDA_PROCESS 0x1A
#define SDA_MACHINE 0x1C
#define SDA_ALLOWED 0x29
#define SDA_ATTR    0x23A       /* of the search */
#define SDA_NAME    0x27C       /* near pointers to the full names, "N:\DIR\NAME.EXT" */
#define SDA_NEWNAME 0x27E

#pragma pack(1)
struct sft {                    /* an open file, as DOS 3.x has it */
    word  refs;
    word  mode;
    byte  attr;
    word  info;
    dword driver;
    word  number;               /* 1 + that in ofiles; first cluster on a local drive */
    word  time, date;
    dword size, pos;
    byte  unused[7];
    byte  name[11];
    dword share;
    word  machine, process;     /* DOS sets them itself, but not for an FCB */
};
struct found {                  /* the work area of a directory search */
    byte  drive;                /* 1 = A, + 80h for a network */
    byte  mask[11];
    byte  attr;
    word  index;                /* of the next entry */
    word  handle;               /* the server's, 0 = nothing more */
    dword tag;                  /* of this version of the directory in the cache */
    struct entry entry;
};
#pragma pack()

/* set by redir_init() */
static byte          drive;     /* 0 = A */
static byte __far   *sda;
static word          dos_ds;
static byte __far   *cds;
static byte __far * __far *sfts; /* DOS's open files */
extern word          allowed;   /* ecres.asm */
extern dword __based(__segname("_CODE")) old2f;
extern dword __based(__segname("_CODE")) old08, __based(__segname("_CODE")) old13, __based(__segname("_CODE")) old28;
extern void __cdecl  int2f(void), __cdecl int08(void), __cdecl int13(void), __cdecl int28(void);
#pragma aux allowed "_*"
#pragma aux old2f "_*"
#pragma aux old08 "_*"
#pragma aux old13 "_*"
#pragma aux old28 "_*"

extern struct regs regs;
#pragma aux regs "_rg"

struct ecnet_info info;

static byte           again;                /* the same call once more; the first try may have done a part */
static struct request req, ahead[AHEAD];
static byte           head[10];             /* parameters of the next call() */
static byte           sent_path[160];       /* what follows them */
static byte           reply[40];
static byte           answer[40];           /* the last one */
static word           answer_length;
static byte           space[8];             /* the last answer to DISKSPACE */

/* where pages come from: an open file or a directory */
struct source {
    struct ofile *file;         /* 0 = a directory */
    word  handle, key;
    int   f;                    /* in the cache, or NOFILE */
    dword size;                 /* only used with f */
    byte  modified;             /* by us and not committed: the server's MD5s say nothing */
    dword at;                   /* only these bytes are wanted: others may be locked */
    word  length;
};

static struct page dir_page;

/* MD5s of 32 pages */
static struct {
    struct request r;
    word  handle, changes;
    word  group;
    byte  md5[32][16];
} sums;
/* the MD5 of what was opened last; that of its only page if it has just one */
static byte whole[16];
static int  whole_f;
static word whole_changes;

/* ---- requests */
static word wait_req(void)
{
    while (req.state != R_DONE)
        if (!online())
            return DEAD;
    return 0;
}

/* The parameters are in head[], the answer goes to answer[]; 0, an error code or DEAD.
   If the line dies the request stays under way.  When it is wanted again it is not sent twice;
   if not, what it has opened or locked is given back. */
static word call(byte type, byte nhead, const byte __far *data, word ndata)
{
    word e, handle;
    byte same = 0;

    if (ndata > sizeof(sent_path))
        return E_NOPATH;
    if (req.state == R_WAIT) {
        same = type == req.type && nhead == req.nhead && ndata == req.ndata && equal(head, req.head, nhead)
               && equal(data, sent_path, ndata);
        if (wait_req())
            return DEAD;
        if (!same && !req.error && (req.type == OPEN || req.type == LOCK)) {
            if (req.type == OPEN) {
                handle = *(word *) reply;
                *(word *) req.head = handle;
                req.head[2] = 4;
                req.type    = CLOSE;
                req.nhead   = 7;
            } else
                req.type = UNLOCK;
            req.ndata = 0;
            link_send(&req);
            if (wait_req())
                return DEAD;
        }
    }
    if (!same) {
        far_copy(req.head, head, nhead);
        far_copy(sent_path, data, ndata);
        req.data   = sent_path;
        req.ndata  = ndata;
        req.answer = reply;
        req.max    = sizeof(reply);
        if (start(&req, type, nhead))
            return DEAD;
        if (wait_req())
            return DEAD;
    }
    e = req.error;
    answer_length = req.got;
    req.state = R_IDLE;
    far_copy(answer, reply, sizeof(answer));
    return e;
}

static word length(const byte __far *s)
{
    word n = 0;

    while (s[n])
        n++;
    return n;
}

/* name is "N:\DIR\NAME.EXT" */
static word call_path(byte type, byte nhead, const byte __far *name)
{
    return call(type, nhead, name + 2, length(name + 2));
}

#define ANSWER(type, at) (*(type *) (answer + (at)))

/* ---- reading */
/* the handle for a request; it may have changed while we were waiting for something */
static word current(const struct source *from, word *handle)
{
    *handle = from->handle;
    if (from->file) {
        if (from->file->flags & STALE)
            return online() ? E_GONE : DEAD;
        *handle = from->file->handle;
    }
    return 0;
}

/* count pages from the given one to memory; *got = bytes that came, less at the end of the file */
static word read_pages(const struct source *from, dword number, byte __far *to, word count, word *got)
{
    word e = 0, err, n;
    byte first = 0, open = 0, short_ = 0, size = from->length ? 15 : 7;
    struct request *r;
    word handle;

    *got = 0;
    if ((e = current(from, &handle)) != 0)
        return e;
    for (;;) {
        while (count && !e && !short_ && open < AHEAD) {
            r = &ahead[(first + open) % AHEAD];
            n = count > 8 ? 8 : count;
            *(word *) r->head        = handle;
            *(dword *) (r->head + 2) = number;
            r->head[6] = n;
            *(dword *) (r->head + 7)  = from->at;
            *(dword *) (r->head + 11) = from->length;
            r->ndata   = 0;
            r->answer  = to;
            r->max     = n * PAGE;
            if ((e = start(r, READ, size)) != 0)
                break;
            open++;
            number += n;
            count  -= n;
            to     += n * PAGE;
        }
        if (!open)
            return e;
        r = &ahead[first % AHEAD];
        first++;
        open--;
        err = finish(r);
        if (!e)
            e = err;
        if (e == DEAD) {
            while (open--)              /* nothing may arrive in this memory later */
                link_cancel(&ahead[first++ % AHEAD]);
            return e;
        }
        if (!e && !short_) {
            *got += r->got;
            short_ = r->got < r->max;
        }
    }
}

/* ---- the cache */
static byte sums_held(word handle, word group)
{
    return sums.handle == handle && sums.group == group && sums.changes == changes;
}

/* sends the request for the MD5s around this page if they are not there */
static word sums_start(const struct source *from, word page)
{
    word handle;

    if (current(from, &handle))
        return DEAD;
    if (sums_held(handle, page >> 5))
        return 0;
    if (sums.r.state == R_WAIT && finish(&sums.r) == DEAD)
        return DEAD;                                /* an answer nobody waited for */
    sums.handle = 0;
    *(word *) sums.r.head        = handle;
    *(dword *) (sums.r.head + 2) = page & ~31;
    sums.r.head[6] = 32;
    sums.r.ndata   = 0;
    sums.r.answer  = sums.md5;
    sums.r.max     = sizeof(sums.md5);
    sums.changes   = changes;
    sums.group     = page >> 5;
    if (start(&sums.r, MD5, 7))
        return DEAD;
    sums.handle = handle;
    return 0;
}

/* the MD5s of this page and the following ones in the same group of 32; 0 = not to be had */
static const byte *sums_get(const struct source *from, word page, word count)
{
    if (from->size <= PAGE && !from->modified && whole_f == from->f && whole_changes == changes)
        return whole;
    if (sums_start(from, page))
        return 0;
    if (finish(&sums.r)) {
        sums.handle = 0;
        return 0;
    }
    if (sums.changes != changes || sums.group != page >> 5 || ((page & 31) + count) * 16 > sums.r.got)
        return 0;
    return sums.md5[page & 31];
}

/* Asks for the MD5 if it is not known whether this page in the cache is still right.
   Afterwards *slot has it and is right, or is -1.  0 or DEAD. */
static word settle(const struct source *from, word page, int *slot)
{
    const byte *md5;

    while ((*slot = cache_find(from->f, page)) >= 0 && cache_doubt(*slot)) {
        md5 = sums_get(from, page, 1);
        if (!md5) {
            *slot = -1;
            return link_state == LINK_UP ? 0 : DEAD;
        }
        cache_check(*slot, md5);
    }
    return 0;
}

/* pages from the server, also into the cache; at most to the end of the group of 32 */
static word fetch(const struct source *from, dword number, byte __far *to, word count, word *got)
{
    const word  before = changes;
    const byte *md5;
    word        e, i;

    if (from->f && from->size > PAGE && !from->modified)
        sums_start(from, (word) number);    /* on its way together with the pages */
    e = read_pages(from, number, to, count, got);
    if (e || !from->f)
        return e;
    if (count == 1)
        for (i = *got; i < PAGE; i++)
            to[i] = 0;
    count = (*got + PAGE - 1) / PAGE;
    if (!count || number * PAGE + *got > from->size || (*got & (PAGE - 1)) && number * PAGE + *got != from->size)
        return 0;                                   /* it is not what was opened */
    if (from->modified) {
        cache_store(from->f, (word) number, count, to, 0);
        return 0;
    }
    md5 = sums_get(from, (word) number, count);
    if (md5 && before == changes)
        cache_store(from->f, (word) number, count, to, md5);
    return 0;
}

static word get_page(struct page *p, const struct source *from, dword number)
{
    const word before = changes;
    word       e;
    int        slot;

    if (p->key == from->key && p->number == number)
        return 0;
    p->key    = 0;
    p->number = number;
    if (from->f && number * PAGE >= from->size)
        p->len = 0;
    else {
        if (settle(from, (word) number, &slot))
            return DEAD;
        if (slot >= 0 && cache_read(slot, 1, p->data))
            p->len = from->size - number * PAGE < PAGE ? (word) (from->size - number * PAGE) : PAGE;
        else if ((e = fetch(from, number, p->data, 1, &p->len)) != 0)
            return e;
    }
    if (before == changes)
        p->key = from->key;
    return 0;
}

/* whole pages, as many as are at hand in one go */
static word get_pages(const struct source *from, dword number, byte __far *to, word count, word *got)
{
    const word page = (word) number;
    word       n;
    int        slot;

    if (from->f) {
        if (settle(from, page, &slot))
            return DEAD;
        if (slot >= 0 && (n = cache_read(slot, count, to)) != 0) {
            *got = n * PAGE;
            return 0;
        }
        n = 32 - (page & 31);
        if (count > n)
            count = n;
        for (n = 1; n < count && cache_find(from->f, page + n) < 0; n++)
            ;
        count = n;
    }
    return fetch(from, number, to, count, got);
}

/* the open file that this call is about */
static struct ofile *this_file(void)
{
    const word n = ((struct sft __far *) MK_FP(regs.es, regs.di))->number;

    return n && n <= NOPEN && ofiles[n - 1].state ? &ofiles[n - 1] : 0;
}

/* The start of reading and writing: the handle is good and we know the current state. */
static word prepare(struct ofile *e, struct sft __far *t, struct source *from)
{
    word error;

    if (e->error)
        return e->error;
    if ((error = others(e)) != 0)
        return error;
    collect();
    if (e->flags & (CUT | FIXSIZE | FOREIGN))
        if ((error = reach(e, W_SYNC)) != 0)
            return error;
    if ((e->flags & STALE) && (link_state == LINK_UP || !e->f || (e->flags & CHANGED)) && (error = ready(e)) != 0)
        return error;
    if ((e->flags & CHANGED) && !(e->flags & MODIFIED)) {
        if (!file_page.hi && file_page.key == e - ofiles + 1)
            file_page.key = 0;
        e->flags &= ~CHANGED;
        *(word *) head = e->handle;
        head[2] = 0;
        *(dword *) (head + 3) = 0;
        if ((error = call(COMMIT, 7, 0, 0)) != 0) {
            e->flags |= CHANGED;
            return error;
        }
        e->size = ANSWER(dword, 0);
        if (e->f) {
            far_copy(&new_rec, cache_record(e->f), sizeof(new_rec));
            new_rec.size = e->size;
            new_rec.time = ANSWER(word, 4);
            new_rec.date = ANSWER(word, 6);
            far_copy(new_rec.md5, answer + 8, 16);
            cache_update(e->f, &new_rec);
        }
    }
    t->size        = e->size;
    from->file     = e;
    from->key      = e - ofiles + 1;
    from->f        = e->flags & FOREIGN ? NOFILE : e->f;
    from->size     = e->size;
    from->modified = (e->flags & MODIFIED) != 0;
    from->length   = 0;
    return 0;
}

static word make_room(void);

static word do_read(void)
{
    struct sft __far *t = MK_FP(regs.es, regs.di);
    byte __far       *to = *(byte __far * __far *) (sda + SDA_DTA);
    struct ofile     *f = this_file();
    struct source     from;
    dword             pos = t->pos;
    word              left = regs.cx, off, n, e, want;

    if (!f)
        return E_HANDLE;
    if ((e = prepare(f, t, &from)) != 0)
        return e;
    if (pos >= f->size)                 /* what is beyond the end needs no request */
        left = 0;
    else if (left > f->size - pos)
        left = (word) (f->size - pos);
    from.at     = pos;
    from.length = left;
    if (left && file_page.hi && (file_page.key != from.key || file_page.number != pos >> 9
                                 || file_page.number != (pos + left - 1) >> 9)
        && (e = make_room()) != 0)
        return e;
    while (left) {
        off = (word) pos & (PAGE - 1);
        if (off || left < PAGE) {
            if ((e = get_page(&file_page, &from, pos >> 9)) != 0)
                return e;
            if (file_page.len <= off)
                break;
            n = file_page.len - off;
            if (n > left)
                n = left;
            far_copy(to, file_page.data + off, n);
        } else {
            want = left / PAGE;
            if (from.f && want > 32)
                want = 32;
            if ((e = get_pages(&from, pos >> 9, to, want, &n)) != 0)
                return e;
            if (!n)
                break;
            if (n & (PAGE - 1))
                left = n;               /* the end of the file */
        }
        to   += n;
        pos  += n;
        left -= n;
    }
    regs.cx = (word) (pos - t->pos);
    t->pos  = pos;
    return 0;
}

/* ---- writing */
/* the page that is being changed goes to the cache, if need be after waiting for room */
static word make_room(void)
{
    while (!put_away()) {
        if (!online())
            return DEAD;
        work();
    }
    return 0;
}

static word set_size(struct ofile *f, dword size)
{
    word e;

    if (size == f->size)
        return 0;
    if ((e = make_room()) != 0)
        return e;
    begin(f);
    if (size < f->size) {
        file_page.key = 0;
        if (f->f)
            cache_cut(f->f, size, file_page.data);
        if (f->flags & CUT) {
            if (size < f->cut)
                f->cut = size;
            f->flags |= FIXSIZE;
        } else {
            f->cut    = size;
            f->flags |= CUT;
        }
        if (size < f->limit)
            f->limit = size;
    } else {
        f->flags |= FIXSIZE;
        if (file_page.key == f - ofiles + 1)
            file_page.key = 0;
    }
    f->size = size;
    return 0;
}

static word do_write(void)
{
    struct sft __far *t = MK_FP(regs.es, regs.di);
    const byte __far *data = *(byte __far * __far *) (sda + SDA_DTA);
    struct ofile     *f = this_file();
    struct source     from;
    dword             pos = t->pos, number;
    word              left = regs.cx, off, n, e;
    byte              i;

    if (!f)
        return E_HANDLE;
    if (f->error == E_FULL) {           /* as a full local disk */
        regs.cx = 0;
        return 0;
    }
    if (!(f->mode & 3))
        return E_DENIED;
    if ((e = prepare(f, t, &from)) != 0)
        return e;
    t->info &= ~0x40;                   /* written to */
    if (!left) {
        e = set_size(f, pos);
        t->size = f->size;
        return e;
    }
    if (pos + left < pos || (f->f && (pos + left) >> 9 > 0xFFF0)) {
        regs.cx = 0;
        return 0;
    }
    begin(f);
    if (pos > f->size && (e = set_size(f, pos)) != 0)
        return e;                       /* there are zeros in between */
    from.modified = 1;
    while (left) {
        off    = (word) pos & (PAGE - 1);
        number = pos >> 9;
        if (!off && left >= PAGE && f->f) {
            if (file_page.hi && (file_page.key != from.key || file_page.number - number >= left >> 9)
                && (e = make_room()) != 0)
                return e;
            file_page.key = file_page.hi = 0;       /* all of it is new */
            n = cache_write(f->f, (word) number, left >> 9, data, f->serial) << 9;
            if (!n) {
                if (!cache_on)
                    return E_GENERAL;
                if (f->error)
                    return f->error;
                cache_tick();
                work();
                if (cache_unsent && !online())
                    return DEAD;
                continue;
            }
        } else {
            n = PAGE - off;
            if (n > left)
                n = left;
            if (file_page.key != from.key || file_page.number != number) {
                if ((e = make_room()) != 0)
                    return e;
                if (number << 9 >= f->size || !off && pos + n >= f->size) {
                    file_page.key    = from.key;    /* nothing of the old contents is needed */
                    file_page.number = number;
                    file_page.len    = 0;
                    for (e = 0; e < PAGE; e++)
                        file_page.data[e] = 0;
                } else {
                    from.size   = f->size;
                    from.at     = pos;
                    from.length = n;
                    if ((e = get_page(&file_page, &from, number)) != 0)
                        return e;
                    for (e = file_page.len; e < PAGE; e++)
                        file_page.data[e] = 0;
                    file_page.key = from.key;
                }
            } else if (file_page.hi && (off > file_page.hi || off + n < file_page.lo)) {
                if ((e = make_room()) != 0)         /* what lies between is not ours to send */
                    return e;
                if (file_page.key != from.key)
                    continue;
            }
            far_copy(file_page.data + off, data, n);
            if (!file_page.hi) {
                file_page.lo = off;
                file_page.hi = off + n;
            } else {
                if (off < file_page.lo)
                    file_page.lo = off;
                if (off + n > file_page.hi)
                    file_page.hi = off + n;
            }
            if (off + n > file_page.len)
                file_page.len = off + n;
        }
        pos  += n;
        data += n;
        left -= n;
        if (pos > f->size)
            f->size = pos;
    }
    work();                             /* the first pages leave now */
    i = f->mode & 0x70;
    if (i == 0x30 || i == 0x40) {       /* others may have locked it: the program has to know */
        e = reach(f, W_SYNC);
        if (e == E_LOCK) {
            f->error = 0;
            if (f->f)
                cache_unpage(f->f, (word) (t->pos >> 9), (word) ((pos >> 9) - (t->pos >> 9)) + 1);
            file_page.key = file_page.hi = 0;
        }
        if (e && e != E_FULL)
            return e;
        if (e)
            pos = t->pos;
    }
    regs.cx = (word) (pos - t->pos);
    t->pos  = pos;
    t->size = f->size;
    return 0;
}

static word do_flush(void)
{
    struct ofile *f = this_file();

    return !f ? E_HANDLE : f->flags & (MODIFIED | CREATED) ? reach(f, W_COMMIT) : f->error;
}

/* CX:DX is the start, SI and the word on the stack are the length */
static word do_lock(byte type)
{
    struct ofile *f = this_file();
    word          e;

    if (!f)
        return E_HANDLE;
    if (f->error)
        return f->error;
    if ((e = others(f)) != 0 || (e = ready(f)) != 0)
        return e;
    if (type == UNLOCK && (e = reach(f, W_SYNC)) != 0)
        return e;
    *(word *) head       = f->handle;
    *(word *) (head + 2) = regs.dx;
    *(word *) (head + 4) = regs.cx;
    *(word *) (head + 6) = regs.param;
    *(word *) (head + 8) = regs.si;
    e = call(type, 10, 0, 0);
    if (type == LOCK) {
        if (!e)
            f->locks++;
    } else if (!e || e == E_CONFLICT) {
        if (f->locks)
            f->locks--;
        if (f->flags & (MODIFIED | CREATED))    /* UNLOCK is a COMMIT, too */
            committed(f, answer, e ? answer_length : 0);
    }
    return e;
}

/* ---- names */
/* "NAME.EXT" or "NA*.*" to "NAME    EXT"; tells whether there are wildcards */
static byte template(byte *to, const byte __far *name)
{
    byte i, end = 8, wild = 0, c;

    for (i = 0; i < 11; i++)
        to[i] = ' ';
    for (i = 0; (c = *name) != 0; name++) {
        if (c == '.') {
            i   = 8;
            end = 11;
        } else if (c == '*') {
            wild = 1;
            while (i < end)
                to[i++] = '?';
        } else {
            wild |= c == '?';
            if (i < end)
                to[i++] = c;
        }
    }
    return wild;
}

/* the last part of a full name */
static const byte __far *last_part(const byte __far *name)
{
    const byte __far *p = name;

    for (; *name; name++)
        if (*name == '\\')
            p = name + 1;
    return p;
}

/* ---- directories */
static byte wanted(byte attr, byte search)
{
    if (search == A_VOLUME)
        return attr & A_VOLUME;
    return !(attr & ~search & (0x02 | 0x04 | A_VOLUME | A_DIR));
}

/* the next entry of the directory that has this name and is wanted */
static word next_entry(const struct source *from, word *index, const byte __far *mask, byte attr, struct entry **found)
{
    struct entry *x;
    word          e;
    byte          i;

    for (;;) {
        e = get_page(&dir_page, from, *index >> 4);
        if (e)
            return e == E_HANDLE ? E_NOMORE : e;
        if (((*index & 15) + 1) * 32 > dir_page.len)
            return E_NOMORE;
        x = (struct entry *) dir_page.data + (*index & 15);
        ++*index;
        if (!wanted(x->attr, attr))
            continue;
        for (i = 0; i < 11 && (mask[i] == '?' || mask[i] == x->name[i]); i++)
            ;
        if (i == 11) {
            *found = x;
            return 0;
        }
    }
}

/* the length of "\DIR" in "\DIR\NAME", 1 for the root */
static word parent(const byte __far *path)
{
    const word n = (word) (last_part(path) - path);

    return n > 1 ? n - 1 : 1;
}

/* STAT without the server: from the directory in the cache, else from the file there.
   Puts what the server would answer into answer[]. */
static word cached_stat(const byte __far *path)
{
    const word       n = length(path);
    struct source    from;
    struct file_rec *r;
    struct entry    *x;
    byte             name[11];
    word             index = 0, e;

    if (n == 1) {
        ANSWER(byte, 4)  = A_DIR;
        ANSWER(word, 5)  = 0;
        ANSWER(word, 7)  = 0x21;
        ANSWER(dword, 9) = 0;
        return 0;
    }
    if ((from.f = cache_lookup(path, parent(path))) != NOFILE && (r = cache_record(from.f))->kind == KIND_DIR) {
        from.handle = from.key = NOT_REMOTE;
        from.file   = 0;
        from.size   = r->size;
        from.modified = from.length = 0;
        dir_page.key  = 0;
        template(name, last_part(path));
        e = next_entry(&from, &index, name, 0x16, &x);
        if (!e) {
            ANSWER(byte, 4)  = x->attr;
            ANSWER(word, 5)  = x->time;
            ANSWER(word, 7)  = x->date;
            ANSWER(dword, 9) = x->size;
        }
        if (e != DEAD)
            return e ? E_NOFILE : 0;
    }
    if ((from.f = cache_lookup(path, n)) == NOFILE)
        return DEAD;
    r = cache_record(from.f);
    ANSWER(byte, 4)  = r->attr;
    ANSWER(word, 5)  = r->time;
    ANSWER(word, 7)  = r->date;
    ANSWER(dword, 9) = r->kind == KIND_DIR ? 0 : r->size;
    return cache_on ? 0 : DEAD;
}

/* Without a line what the cache knows comes first; else what is closed has to arrive. */
static word stat(const byte __far *name)
{
    word e;

    if (link_state != LINK_UP && (e = cached_stat(name + 2)) != DEAD)
        return e;
    if ((e = closings()) == 0)
        e = call_path(STAT, 0, name);
    return e == DEAD ? cached_stat(name + 2) : e;
}

/* tells the cache what the server has opened: new_rec */
static int opened(const byte __far *path, word n)
{
    far_copy(whole, new_rec.md5, 16);
    whole_changes = changes;
    whole_f       = new_rec.size > 0xFFFFUL * PAGE ? NOFILE : cache_opened(path, n, &new_rec);
    return whole_f;
}

static word search(struct found __far *d)
{
    struct source from;
    struct entry *x;
    word          e, index = d->index;
    byte          mask[11];

    if (!d->handle)
        return E_NOMORE;
    from.handle = from.key = d->handle;
    from.file   = 0;
    from.f      = cache_by_tag(d->tag);
    from.modified = from.length = 0;
    if (from.f)
        from.size = cache_record(from.f)->size;
    if (!cache_on)
        from.f = NOFILE;
    far_copy(mask, d->mask, 11);
    e = next_entry(&from, &index, mask, d->attr, &x);
    if (!e) {
        far_copy(&d->entry, x, sizeof(*x));
        d->index = index;
    }
    return e;
}

static word find_first(const byte __far *name)
{
    struct found __far *d = *(struct found __far * __far *) (sda + SDA_DTA);
    const byte __far   *last = last_part(name);
    struct entry        x;
    byte                attr = sda[SDA_ATTR], i;
    word                e, n;
    int                 f;

    if (!template(x.name, last) && attr != A_VOLUME) {
        /* one name: no need for the whole directory */
        if ((e = stat(name)) != 0)
            return e == E_NOFILE ? E_NOMORE : e;
        if (!wanted(ANSWER(byte, 4), attr) || !*last)
            return E_NOMORE;
        x.attr = ANSWER(byte, 4);
        for (i = 0; i < 10; i++)
            x.unused[i] = 0;
        x.time    = ANSWER(word, 5);
        x.date    = ANSWER(word, 7);
        x.cluster = 0;
        x.size    = ANSWER(dword, 9);
        far_copy(&d->entry, &x, sizeof(x));
        d->handle = 0;
    } else {
        n = attr == A_VOLUME ? 1 : parent(name + 2);    /* only the root has a label */
        e = DEAD;
        if (link_state == LINK_UP || cache_lookup(name + 2, n) == NOFILE)
            if ((e = closings()) == 0)
                e = call(OPENDIR, 0, name + 2, n);
        if (!e) {
            d->handle = ANSWER(word, 0);
            new_rec.id    = ANSWER(dword, 2);
            new_rec.size  = ANSWER(dword, 6);
            far_copy(new_rec.md5, answer + 10, 16);
            new_rec.time  = new_rec.date = 0;
            new_rec.attr  = A_DIR;
            new_rec.kind  = KIND_DIR;
            d->tag    = opened(name + 2, n) ? *(dword *) new_rec.md5 : 0;
        } else if (e == DEAD && (f = cache_lookup(name + 2, n)) != NOFILE && cache_record(f)->kind == KIND_DIR) {
            d->handle = NOT_REMOTE;
            d->tag    = f_tag[f];
        } else
            return e == E_NOFILE ? E_NOPATH : e;
    }
    d->drive = 0x80 | (drive + 1);
    far_copy(d->mask, x.name, 11);
    d->attr   = attr;
    d->index  = 0;
    return d->handle ? search(d) : 0;
}

/* ---- open and close */
/* action 1: only an existing file, 2: create or empty it, 3: only create */
static word do_open(const byte __far *name, byte action)
{
    struct sft __far *t = MK_FP(regs.es, regs.di);
    const word        n = length(name + 2);
    byte              mode = (byte) regs.param, plain[11], fcb = 0, result;
    word              e;
    int               f;
    struct ofile     *o;

    if (action != 1)
        mode = 2;
    if (t->mode & 0x8000)
        fcb = 1;
    if ((mode & 0x70) > 0x40)
        mode &= 7;                      /* an FCB; DOS uses share mode 7 for it */
    e = DEAD;
    f = cache_lookup(name + 2, n);
    if (link_state == LINK_UP || !f || (mode & 7) || action != 1) {
        e = closings();
        for (o = ofiles; !e && f && o < ofiles + NOPEN; o++)
            if (o->state && o->f == f && (o->flags & MODIFIED) && reach(o, W_COMMIT) == DEAD)
                e = DEAD;
        if (!e && !new_file())
            return E_HANDLES;
        if (!e) {
            head[0] = mode;
            head[1] = action;
            head[2] = action == 1 ? 0 : (byte) regs.param & 0x27;
            e = call_path(OPEN, 3, name);
        }
    }
    if (e == DEAD && !(mode & 7) && action == 1 && link_state != LINK_UP) {
        if (!f || cache_record(f)->kind != KIND_FILE) {
            e = cached_stat(name + 2);  /* perhaps it is known that there is none */
            return !e ? (ANSWER(byte, 4) & A_DIR) ? E_DENIED : DEAD : e;
        }
        if (!cache_on || (o = new_file()) == 0)
            return DEAD;
        far_copy(&new_rec, cache_record(f), sizeof(new_rec));
        o->flags = STALE;               /* opened there when the line is up again */
        for (e = 0; e < NOPEN; e++)
            if (ofiles[e].state && ofiles[e].f == f && (ofiles[e].flags & MODIFIED))
                new_rec.size = ofiles[e].size;
        result = 1;
    } else if (e)
        return e;
    else {
        o = new_file();
        o->handle = ANSWER(word, 0);
        result    = ANSWER(byte, 2);
        new_rec.id    = ANSWER(dword, 3);
        new_rec.attr  = ANSWER(byte, 7);
        new_rec.time  = ANSWER(word, 8);
        new_rec.date  = ANSWER(word, 10);
        new_rec.size  = ANSWER(dword, 12);
        new_rec.kind  = KIND_FILE;
        far_copy(new_rec.md5, answer + 16, 16);
        f = opened(name + 2, n);
    }
    o->state   = F_OPEN;
    o->f       = f;
    o->mode    = mode;
    o->id      = new_rec.id;
    o->size    = new_rec.size;
    o->process = *(word __far *) (sda + SDA_PROCESS);
    if (fcb)
        o->flags |= ISFCB;
    if (f)
        f_open[f]++;
    t->info = 0x8040 | drive;           /* network, not written to */
    if (result != 1) {                  /* new or emptied: begins with a change */
        begin(o);
        o->size = o->limit = 0;
        if (f)
            cache_cut(f, 0, 0);
        if (result == 3)
            o->flags |= CREATED;
        t->info &= ~0x40;
        t->mode  = t->mode & ~7 | 2;
    }
    template(plain, last_part(name));
    far_copy(t->name, plain, 11);
    t->number  = o - ofiles + 1;
    t->attr    = new_rec.attr;
    t->time    = new_rec.time;
    t->date    = new_rec.date;
    t->size    = o->size;
    t->pos     = 0;
    t->driver  = 0;
    t->process = o->process;
    t->machine = *(word __far *) (sda + SDA_MACHINE);
    regs.ax    = result;
    return 0;
}

/* Waits until the server has written the file to its disk.  If the line is dead and the user does
   not want to wait any longer, the background goes on with it. */
static word do_close(void)
{
    word e;
    static struct ofile *closing;
    struct sft __far    *t = MK_FP(regs.es, regs.di);
    struct ofile        *f;

    if (!again || t->number) {
        if (t->refs && --t->refs)
            return 0;                   /* another handle still uses it */
        f = this_file();
        t->number = 0;
        closing   = 0;
        if (!f || f->state != F_OPEN)
            return 0;
        if ((t->info & 0x4000) && (f->mode & 3)) {
            f->flags |= SETTIME;        /* the program has set the time */
            f->time   = t->time;
            f->date   = t->date;
        }
        if (f->flags & (MODIFIED | CREATED | SETTIME) || f->error)
            closing = f;
        start_close(f);
    }
    if (!closing)
        return 0;
    while (closing->state == F_CLOSING) {
        if (!online())
            return DEAD;
        work();
    }
    e = closing->error;
    closing = 0;
    return e;
}

/* A program ends, and DOS forgets its FCBs without closing them. */
static void end_process(void)
{
    const word    process = *(word __far *) (sda + SDA_PROCESS);
    struct ofile *f;

    for (f = ofiles; f < ofiles + NOPEN; f++)
        if (f->state == F_OPEN && (f->flags & ISFCB) && f->process == process) {
            f->flags |= DISCARD;
            start_close(f);
        }
}

/* ---- names */
static word change_path(byte type, byte nhead, const byte __far *name)
{
    word e = closings();

    if (!e)
        e = call_path(type, nhead, name);
    if (e == E_NOFILE && type == RMDIR)
        e = E_NOPATH;
    if (!e && type == DELETE)
        cache_forget(name + 2, length(name + 2));
    return e;
}

/* "NAME    EXT" behind a path; returns the length */
static word add_name(byte *to, word n, const byte *name)
{
    byte i;

    if (n > 1)
        to[n++] = '\\';
    for (i = 0; i < 11; i++) {
        if (name[i] == ' ')
            continue;
        if (i == 8)
            to[n++] = '.';
        to[n++] = name[i];
    }
    return n;
}

/* DELETE and RENAME, also with wildcards: COMMAND.COM leaves those to us */
static word each(byte type, const byte __far *name, const byte __far *to)
{
    static byte    both[160];
    struct source  from;
    struct entry  *x;
    byte           mask[11], target[11], name_[11], attr = sda[SDA_ATTR], i, wild;
    word           e, index = 0, n, k, m, last = 0, count = 0;

    wild = template(mask, last_part(name));
    if (!wild) {
        if (type == DELETE)
            return change_path(DELETE, 0, name);
        n = length(name + 2);
        k = length(to + 2);
        if (n + 1 + k > sizeof(both))
            return E_NOPATH;
        far_copy(both, name + 2, n);
        both[n] = 0;
        far_copy(both + n + 1, to + 2, k);
        if ((e = closings()) == 0 && (e = call(RENAME, 0, both, n + 1 + k)) == 0)
            cache_forget(name + 2, n);
        return e;
    }
    if ((e = closings()) != 0 || (e = call(OPENDIR, 0, name + 2, parent(name + 2))) != 0)
        return e == E_NOFILE ? E_NOPATH : e;
    from.handle = from.key = ANSWER(word, 0);
    from.file     = 0;
    from.f        = NOFILE;
    from.modified = from.length = 0;
    if (to)
        template(target, last_part(to));
    while ((e = next_entry(&from, &index, mask, attr & ~(A_DIR | A_VOLUME), &x)) == 0) {
        n = parent(name + 2);
        far_copy(both, name + 2, n);
        n = m = add_name(both, n, x->name);
        if (to) {
            for (i = 0; i < 11; i++)
                name_[i] = target[i] == '?' ? x->name[i] : target[i];
            both[n++] = 0;
            k = parent(to + 2);
            far_copy(both + n, to + 2, k);
            n += add_name(both + n, k, name_);
        }
        e = call(type, 0, both, n);
        if (e == DEAD || e == E_GONE)
            return e;
        if (e)
            last = e;
        else
            cache_forget(both, m);
        count++;
    }
    return e != E_NOMORE ? e : count ? last : E_NOFILE;
}

/* ---- the rest */
static word do_attr(const byte __far *name)
{
    word e = stat(name);

    regs.ax = ANSWER(byte, 4);
    return e;
}

static word do_chdir(const byte __far *name)
{
    word e = stat(name);

    if (e == DEAD)
        return e;
    return e || !(ANSWER(byte, 4) & A_DIR) ? E_NOPATH : 0;
}

static word do_space(void)
{
    word e = call(DISKSPACE, 0, 0, 0);

    if (!e)
        far_copy(space, answer, 8);
    else if (e == DEAD && *(word *) space) {
        far_copy(answer, space, 8);     /* as it was */
        e = 0;
    }
    if (!e) {
        regs.ax = 0xF800 | ANSWER(byte, 0);
        regs.dx = ANSWER(word, 2);
        regs.cx = ANSWER(word, 4);
        regs.bx = ANSWER(word, 6);
    }
    return e;
}

/* ---- INT 2Fh, AH = ECh */
#define VECTOR(n) (*(dword __far *) MK_FP(0, (n) * 4))

static word our_segment(void);
#pragma aux our_segment = "mov ax,cs" value [ax];

/* 0 or EC_NOT_...: may we go away, or hang up? */
static byte busy(byte force)
{
    struct ofile *f;

    if (!force)
        for (f = ofiles; f < ofiles + NOPEN; f++)
            if (f->state == F_OPEN)
                return EC_NOT_OPEN;
    if (closings() && !force)
        for (f = ofiles; f < ofiles + NOPEN; f++)
            if (f->state == F_CLOSING && (f->flags & (MODIFIED | CREATED)) && !(f->flags & SAVED))
                return EC_NOT_SENT;         /* the others go on when there is a line, or ECNET is loaded again */
    return 0;
}

static void bye(void)
{
    word t;

    if (link_state == LINK_UP) {
        call(BYE, 0, 0, 0);
        for (t = ticks; (word) (ticks - t) < 5;)
            ;                           /* the last acknowledgement leaves */
    }
}

static byte unload(byte force)
{
    const word    seg = our_segment();
    struct ofile *f;
    word          t;

    for (t = 0; t < 5; t++) {
        static const byte ours[5] = { 0x08, 0x0C, 0x13, 0x28, 0x2F };

        if ((word) (VECTOR(ours[t]) >> 16) != seg)
            return EC_NOT_LAST;
    }
    for (f = ofiles; f < ofiles + NOPEN; f++)
        if (f->state == F_OPEN)
            return EC_NOT_OPEN;         /* /F or not */
    if ((t = busy(force)) != 0)
        return (byte) t;
    link_address = 0;                   /* no more calls */
    bye();
    cache_flush();
    link_stop();
    *(word __far *) (cds + 0x43) = 0;   /* no such drive */
    _disable();
    VECTOR(0x08) = old08;
    VECTOR(0x13) = old13;
    VECTOR(0x28) = old28;
    VECTOR(0x2F) = old2f;
    _enable();
    ask_off();
    return 0;
}

/* the open file of a handle of the program that is running */
static struct ofile *by_handle(word handle)
{
    byte __far       *p = MK_FP(*(word __far *) (sda + SDA_PROCESS), 0);
    struct sft __far *t;
    word              n;

    if (handle >= *(word __far *) (p + 0x32) || (n = (*(byte __far * __far *) (p + 0x34))[handle]) == 0xFF)
        return 0;
    for (p = *sfts; FP_OFF(p) != 0xFFFF; p = *(byte __far * __far *) p) {
        if (n < *(word __far *) (p + 4)) {
            t = (struct sft __far *) (p + 6 + n * 0x35);        /* the struct has not all of it */
            if (!t->refs || !(t->info & 0x8000) || (t->info & 0x3F) != drive || !t->number || t->number > NOPEN)
                return 0;
            return ofiles + t->number - 1;
        }
        n -= *(word __far *) (p + 4);
    }
    return 0;
}

#define UNSENT(f) ((f)->state && ((f)->flags & (MODIFIED | CREATED | SETTIME)))

/* EC_CLEAN ... for one file or, with 0, for all */
static byte sent_state(const struct ofile *only)
{
    const struct ofile *f;
    byte                r = EC_CLEAN, e;

    for (f = ofiles; f < ofiles + NOPEN; f++) {
        if (!f->state || (only && f != only))
            continue;
        e = f->error ? f->error : f->refused;
        if (e) {
            regs.cx = e == E_CONFLICT ? E_DENIED : e;
            return EC_ERROR;
        }
        if (UNSENT(f))
            r = link_state == LINK_UP ? EC_DIRTY : EC_OFFLINE;
    }
    return r;
}

static byte flush(byte function)
{
    struct ofile *only = 0, *f;

    if (regs.bx != EC_ALL && ((only = by_handle(regs.bx)) == 0 || only->state != F_OPEN))
        return EC_HANDLE;
    if (function != EC_STATE)
        for (f = ofiles; f < ofiles + NOPEN; f++)
            if (f->state == F_OPEN && (!only || f == only) && UNSENT(f) && !f->error && !f->want) {
                f->refused = 0;
                f->want    = W_COMMIT;
                work_left  = 1;
            }
    if (function == EC_FLUSH)
        work();
    if (function == EC_WAIT) {
        for (f = ofiles; f < ofiles + NOPEN; f++)
            while (f->state == F_OPEN && (!only || f == only) && f->want && online())
                work();
        if (!only)
            closings();
    }
    return sent_state(only);
}

/* info.link is link_state, so these must be the same; else this does not compile */
typedef char link_as_in_ecnet_h[LINK_CALL == EC_CALLING && LINK_UP == EC_CONNECTED && LINK_DEAD == EC_NOLINE
                                && LINK_DIAL == EC_REDIAL && LINK_HELLO == EC_LOGIN ? 1 : -1];

static byte api(void)
{
    byte function = (byte) regs.ax, r;
    struct ofile *f;

    if (function == EC_INFO) {
        info.link     = link_state == LINK_UP ? EC_CONNECTED : link_hurry ? EC_REDIAL : link_hold ? EC_HUNGUP : link_state;
        info.files    = info.waiting = info.dirty = 0;
        for (f = ofiles; f < ofiles + NOPEN; f++)
            if (f->state == F_OPEN) {
                info.files++;
                info.dirty += UNSENT(f) != 0;
            } else if (UNSENT(f))
                info.waiting++;
        info.unsent    = cache_unsent;
        info.failed    = sent.failed;
        info.conflicts = sent.conflicts;
        far_copy(info.name, sent.name, sizeof(info.name));
        info.sent     = link_stat.sent;
        info.received = link_stat.received;
        info.resent   = link_stat.resent;
        info.bad      = link_stat.bad;
        info.timeouts = link_stat.timeouts;
        info.overruns = ask_stat.overruns;
        info.cache    = cache_on ? 1 : info.cache ? 2 : 0;
        info.hits     = cache_stat.hits;
        info.misses   = cache_stat.misses;
        info.pages    = cache_on ? cache_pages() : 0;
        regs.bx = EC_MAGIC;
        regs.es = FP_SEG((void __far *) &info);
        regs.di = (word) &info;
        r = 0xFF;
    } else if (function == EC_UNLOAD) {
        r = unload((byte) regs.bx);
        regs.es = psp;
    } else if (function == EC_STATE || function == EC_FLUSH || function == EC_WAIT)
        r = flush(function);
    else if (function == EC_DISCARD) {
        whole_f = NOFILE;
        regs.cx = r = 0;
        if (cache_on) {
            cache_empty();
            regs.cx = cache_pages();
        }
    } else if (function == EC_HANGUP) {
        r = busy((byte) regs.bx);
        if (!r) {
            for (f = ofiles; f < ofiles + NOPEN && !f->state; f++)
                ;
            if (f == ofiles + NOPEN)
                bye();                  /* else the server keeps the handles for two minutes */
            link_hangup();
        }
    } else if (function == EC_CONNECT) {
        r = 0;
        if (link_state != LINK_UP && (link_hold || link_state == LINK_DEAD))
            link_hurry = 1;
    } else
        return 0;
    regs.ax = (regs.ax & 0xFF00) | r;
    return 1;
}

static word operation(byte function, const byte __far *name)
{
    struct sft __far *f = MK_FP(regs.es, regs.di);
    struct ofile     *o;
    dword             to;

    if ((function == 0x06 && f->refs <= 1 || function == 0x07 || function >= 0x09 && function <= 0x0B)
        && (o = this_file()) != 0 && settled(o))
        return DEAD;
    switch (function) {
    case 0x01: return change_path(RMDIR, 0, name);
    case 0x03: return change_path(MKDIR, 0, name);
    case 0x05: return do_chdir(name);
    case 0x06: return do_close();
    case 0x07: return do_flush();
    case 0x08: return do_read();
    case 0x09: return do_write();
    case 0x0A: return do_lock(LOCK);
    case 0x0B: return do_lock(UNLOCK);
    case 0x0C: return do_space();
    case 0x0E:
        head[0] = (byte) regs.param;
        return change_path(SETATTR, 1, name);
    case 0x0F: return do_attr(name);
    case 0x11: return each(RENAME, name, MK_FP(dos_ds, *(word __far *) (sda + SDA_NEWNAME)));
    case 0x13: return each(DELETE, name, 0);
    case 0x16: return do_open(name, 1);
    case 0x17: return do_open(name, regs.param >> 8 ? 3 : 2);
    case 0x1B: return find_first(name);
    case 0x1C: return search(*(struct found __far * __far *) (sda + SDA_DTA));
    case 0x21:                                  /* seek from the end */
        to = f->size + (((dword) regs.cx << 16) | regs.dx);
        regs.dx = (word) (to >> 16);
        regs.ax = (word) to;
        return 0;
    }
    return E_DENIED;
}

/* ---- called by ecres.asm: 0 = not for us, 1 = done, 2 = the line is dead */
int __cdecl redir(void)
{
    const byte        function = (byte) regs.ax;
    const byte __far *name = 0;
    struct sft __far *f = MK_FP(regs.es, regs.di);
    word              e;

    if (regs.ax >> 8 == EC_API)
        return api();

    switch (function) {
    case 0x00:                          /* is there a network? */
        regs.ax |= 0xFF;
        return 1;
    case 0x1D:
        end_process();
        return 0;                       /* for all drives */
    case 0x06: case 0x07: case 0x08: case 0x09: case 0x0A: case 0x0B: case 0x21:
        if (!(f->info & 0x8000) || (f->info & 0x3F) != drive)
            return 0;
        break;
    case 0x0C:                          /* ES:DI is the drive's CDS */
        if (MK_FP(regs.es, regs.di) != (void __far *) cds)
            return 0;
        break;
    case 0x1C:
        if (**(byte __far * __far *) (sda + SDA_DTA) != (0x80 | (drive + 1)))
            return 0;
        break;
    case 0x01: case 0x03: case 0x05: case 0x0E: case 0x0F: case 0x11: case 0x13: case 0x16: case 0x17: case 0x1B:
        name = MK_FP(dos_ds, *(word __far *) (sda + SDA_NAME));
        if (name[0] != 'A' + drive || name[1] != ':')
            return 0;
        break;
    default:
        return 0;
    }

    cache_tick();
    for (again = retrying;; again = 1) {
        e = operation(function, name);
        if (e == E_GONE || (e && e != DEAD && link_lost))
            work();                     /* the handles are new: once more */
        else if (e != DEAD || link_state != LINK_UP)
            break;
    }
    if (function != 0x08 && function != 0x09)
        cache_flush();                          /* while reading and writing, only when needed */
    if (e == DEAD) {
        regs.param = drive;                     /* for INT 24h */
        return 2;
    }
    if (e == E_CONFLICT)
        e = E_DENIED;
    if (e) {
        regs.ax = e;
        regs.cf = 1;
    }
    return 1;
}

/* called by the loader when all is ready: switches the drive on */
void redir_init(byte number, byte __far *area, byte __far *entry, byte __far * __far *files)
{
    drive        = number;
    sda          = area;
    dos_ds       = FP_SEG(area);
    cds          = entry;
    sfts         = files;
    allowed      = FP_OFF(area) + SDA_ALLOWED;
    info.version = 3;
    info.drive   = number;
    link_changed = changed;

    indos        = area;
    _disable();
    old2f        = VECTOR(0x2F);
    VECTOR(0x2F) = (dword) our_segment() << 16 | (word) int2f;
    old08        = VECTOR(0x08);
    VECTOR(0x08) = (dword) our_segment() << 16 | (word) int08;
    old13        = VECTOR(0x13);
    VECTOR(0x13) = (dword) our_segment() << 16 | (word) int13;
    old28        = VECTOR(0x28);
    VECTOR(0x28) = (dword) our_segment() << 16 | (word) int28;
    _enable();
    cds[0] = 'A' + number;
    cds[1] = ':';
    cds[2] = '\\';
    cds[3] = 0;
    *(dword __far *) (cds + 0x45) = 0;
    *(dword __far *) (cds + 0x49) = 0xFFFFFFFF;
    *(word __far *) (cds + 0x4D)  = 0xFFFF;
    *(word __far *) (cds + 0x4F)  = 2;      /* the root's backslash */
    *(word __far *) (cds + 0x43)  = 0xC000; /* a network drive */
}
