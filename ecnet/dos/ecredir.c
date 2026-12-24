/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Falk Ahlendorf
 *
 * ecredir.c - ECNET for DOS: the drive.  DOS 3.x hands all operations on a
 * network drive to INT 2Fh, AH = 11h (the "network redirector"); ecres.asm
 * calls redir() for them on our own stack.  We are inside DOS here and must
 * not call it.  So far read-only: everything that writes is refused.
 *
 * What is read goes through the cache on the local disk (eccache.c).  Each
 * open asks the server, which answers with the MD5; if the line is dead, what
 * the cache has is still readable. */
#include <dos.h>
#include <i86.h>
#include "eclink.h"
#include "ecredir.h"
#include "eccache.h"

#define DEAD  0xFF00            /* not an error code: the line is dead */
#define NOT_REMOTE 0xFFFF       /* handle of something opened while the line was dead */
#define AHEAD 2                 /* requests of 8 pages under way while reading */

#define E_FUNCTION 0x01
#define E_NOFILE   0x02
#define E_NOPATH   0x03
#define E_DENIED   0x05
#define E_NOMORE   0x12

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
    word  handle;               /* the server's; first cluster on a local drive */
    word  time, date;
    dword size, pos;
    dword id;                   /* the server's number of the file */
    word  unused;
    byte  cached;               /* number in the cache, 0 = not there */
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
extern word          allowed;   /* ecres.asm */
extern dword __based(__segname("_CODE")) old2f;
extern void __cdecl  int2f(void);
#pragma aux allowed "_*"
#pragma aux old2f "_*"

extern struct regs regs;
#pragma aux regs "_rg"

struct ecnet_info info;

static word          files;     /* open ones */
static volatile word changes;   /* INVALIDATEs, counted by the interrupt part */
#define CHANGED 8
static volatile dword changed_id[CHANGED];  /* files that others changed while they are open here: */
static volatile byte  nchanged;             /* their sizes may be old, and they bypass the cache */

static struct request req, ahead[AHEAD];
static byte           answer[40];
static byte           space[8];             /* the last answer to DISKSPACE */

/* where pages come from: an open file or a directory */
struct source {
    word  handle;
    int   f;                    /* in the cache, or NOFILE */
    dword size;                 /* only used with f */
};

/* The last page that was only used in part, one for files and one for
   directories, so that small steps do not cost a request each. */
struct page {
    word  handle;
    int   f;
    dword number;
    word  len;
    byte  data[PAGE];
};
static struct page file_page, dir_page;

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

static void changed(dword id)
{
    byte i;

    changes++;
    file_page.handle = 0;
    for (i = 0; i < nchanged && i < CHANGED; i++)
        if (changed_id[i] == id)
            return;
    if (i < CHANGED)
        changed_id[i] = id;
    if (nchanged <= CHANGED)
        nchanged++;             /* more than CHANGED: all of them */
}

static byte is_changed(dword id)
{
    byte i;

    for (i = 0; i < nchanged; i++)
        if (i == CHANGED || changed_id[i] == id)
            return 1;
    return 0;
}

/* ---- requests; all return 0, an error code or DEAD */
static word start(struct request *r, byte type, byte nhead)
{
    r->type  = type;
    r->nhead = nhead;
    return link_state == LINK_UP && link_send(r) ? 0 : DEAD;
}

static word finish(struct request *r)
{
    while (r->state != R_DONE)
        if (link_state != LINK_UP)
            return DEAD;
    return r->error;
}

/* the parameters are in req.head, the answer goes to answer[] */
static word call(byte type, byte nhead, const byte __far *data, word ndata)
{
    word e;

    req.data   = data;
    req.ndata  = ndata;
    req.answer = answer;
    req.max    = sizeof(answer);
    e = start(&req, type, nhead);
    return e ? e : finish(&req);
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
/* count pages from the given one to memory; *got = bytes that came, less at the end of the file */
static word read_pages(word handle, dword number, byte __far *to, word count, word *got)
{
    word e = 0, err, n;
    byte first = 0, open = 0, short_ = 0;
    struct request *r;

    *got = 0;
    for (;;) {
        while (count && !e && !short_ && open < AHEAD) {
            r = &ahead[(first + open) % AHEAD];
            n = count > 8 ? 8 : count;
            *(word *) r->head        = handle;
            *(dword *) (r->head + 2) = number;
            r->head[6] = n;
            r->ndata   = 0;
            r->answer  = to;
            r->max     = n * PAGE;
            if ((e = start(r, READ, 7)) != 0)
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
        if (e == DEAD)
            return e;                   /* nothing arrives any more */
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
static word sums_start(word handle, word page)
{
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
    if (from->size <= PAGE && whole_f == from->f && whole_changes == changes)
        return whole;
    if (sums_start(from->handle, page))
        return 0;
    if (finish(&sums.r)) {
        sums.handle = 0;
        return 0;
    }
    if (!sums_held(from->handle, page >> 5) || ((page & 31) + count) * 16 > sums.r.got)
        return 0;
    return sums.md5[page & 31];
}

/* Asks for the MD5 if it is not known whether this page in the cache is still right.
   Afterwards it is right or not in the cache.  0 or DEAD. */
static word settle(const struct source *from, word page)
{
    const byte *md5;
    int         slot;

    while ((slot = cache_unsure(from->f, page)) >= 0) {
        if (!(pg_old[slot >> 3] & (1 << (slot & 7))))
            return 0;
        md5 = sums_get(from, page, 1);
        if (!md5)
            return link_state == LINK_UP ? 0 : DEAD;
        cache_check(slot, md5);
    }
    return 0;
}

/* pages from the server, also into the cache; at most to the end of the group of 32 */
static word fetch(const struct source *from, dword number, byte __far *to, word count, word *got)
{
    const word  before = changes;
    const byte *md5;
    word        e, i;

    if (from->f && from->size > PAGE)
        sums_start(from->handle, (word) number);    /* on its way together with the pages */
    e = read_pages(from->handle, number, to, count, got);
    if (e || !from->f)
        return e;
    if (count == 1)
        for (i = *got; i < PAGE; i++)
            to[i] = 0;
    count = (*got + PAGE - 1) / PAGE;
    if (!count || number * PAGE + *got > from->size || (*got & (PAGE - 1)) && number * PAGE + *got != from->size)
        return 0;                                   /* it is not what was opened */
    md5 = sums_get(from, (word) number, count);
    if (md5 && before == changes)
        cache_store(from->f, (word) number, count, to, md5);
    return 0;
}

static word get_page(struct page *p, const struct source *from, dword number)
{
    const word before = changes;
    word       e;

    if (p->handle == from->handle && p->f == from->f && p->number == number)
        return 0;
    p->handle = 0;
    p->f      = from->f;
    p->number = number;
    if (from->f && number * PAGE >= from->size)
        p->len = 0;
    else {
        if (from->f && settle(from, (word) number))
            return DEAD;
        if (cache_read(from->f, (word) number, 1, p->data))
            p->len = from->size - number * PAGE < PAGE ? (word) (from->size - number * PAGE) : PAGE;
        else if ((e = fetch(from, number, p->data, 1, &p->len)) != 0)
            return e;
    }
    if (before == changes)
        p->handle = from->handle;
    return 0;
}

/* whole pages, as many as are at hand in one go */
static word get_pages(const struct source *from, dword number, byte __far *to, word count, word *got)
{
    const word page = (word) number;
    word       n;

    if (from->f) {
        if (settle(from, page))
            return DEAD;
        if ((n = cache_read(from->f, page, count, to)) != 0) {
            *got = n * PAGE;
            return 0;
        }
        n = 32 - (page & 31);
        if (count > n)
            count = n;
        for (n = 1; n < count && cache_unsure(from->f, page + n) < 0; n++)
            ;
        count = n;
    }
    return fetch(from, number, to, count, got);
}

static word do_read(void)
{
    struct sft __far *f = MK_FP(regs.es, regs.di);
    byte __far       *to = *(byte __far * __far *) (sda + SDA_DTA);
    struct source     from;
    dword             pos = f->pos;
    word              left = regs.cx, off, n, e, want;

    from.handle = f->handle;
    from.f      = f->cached;
    from.size   = f->size;
    if (is_changed(f->id))
        from.f = NOFILE;
    else if (pos >= f->size)            /* what is beyond the end needs no request */
        left = 0;
    else if (left > f->size - pos)
        left = (word) (f->size - pos);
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
    regs.cx = (word) (pos - f->pos);
    f->pos  = pos;
    if (regs.cx && f->size < pos)
        f->size = pos;                  /* it has grown */
    return 0;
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
            return e == 6 ? E_NOMORE : e;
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
        from.handle = NOT_REMOTE;
        from.size   = r->size;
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

static word stat(const byte __far *name)
{
    const word e = call_path(STAT, 0, name);

    return e == DEAD ? cached_stat(name + 2) : e;
}

/* tells the cache what the server has opened */
static int opened(const byte __far *path, word n, struct file_rec *new)
{
    far_copy(whole, new->md5, 16);
    whole_changes = changes;
    whole_f       = new->size > 0xFFFFUL * PAGE ? NOFILE : cache_opened(path, n, new);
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
    from.handle = d->handle;
    from.f      = cache_by_tag(d->tag);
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
    static struct file_rec new;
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
        e = call(OPENDIR, 0, name + 2, n);
        if (!e) {
            d->handle = ANSWER(word, 0);
            new.id    = ANSWER(dword, 2);
            new.size  = ANSWER(dword, 6);
            far_copy(new.md5, answer + 10, 16);
            new.attr  = A_DIR;
            new.kind  = KIND_DIR;
            d->tag    = opened(name + 2, n, &new) ? *(dword *) new.md5 : 0;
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
static word do_open(const byte __far *name)
{
    static struct file_rec new;
    struct sft __far *t = MK_FP(regs.es, regs.di);
    byte              mode = (byte) regs.param, plain[11];
    word              e, handle;
    int               f;

    if ((mode & 0x70) > 0x40)
        mode &= 7;                      /* an FCB; DOS uses share mode 7 for it */
    if ((mode & 7) && !(t->mode & 0x8000)) {
        e = stat(name);                 /* programs want to know whether it exists */
        return e ? e : E_DENIED;
    }
    if (!files)
        nchanged = 0;
    req.head[0] = mode & 0x70;
    req.head[1] = 1;                    /* only an existing file */
    req.head[2] = 0;
    e = call_path(OPEN, 3, name);
    if (!e) {
        handle   = ANSWER(word, 0);
        new.id   = ANSWER(dword, 3);
        new.attr = ANSWER(byte, 7);
        new.time = ANSWER(word, 8);
        new.date = ANSWER(word, 10);
        new.size = ANSWER(dword, 12);
        new.kind = KIND_FILE;
        far_copy(new.md5, answer + 16, 16);
        f = opened(name + 2, length(name + 2), &new);
    } else if (e == DEAD) {
        f = cache_lookup(name + 2, length(name + 2));
        if (f == NOFILE || cache_record(f)->kind != KIND_FILE) {
            e = cached_stat(name + 2);  /* perhaps it is known that there is none */
            return !e ? (ANSWER(byte, 4) & A_DIR) ? E_DENIED : DEAD : e;
        }
        far_copy(&new, cache_record(f), sizeof(new));
        handle = NOT_REMOTE;
        if (!cache_on)
            return DEAD;
    } else
        return e;
    files++;
    if (f)
        f_open[f]++;
    template(plain, last_part(name));
    far_copy(t->name, plain, 11);
    t->handle  = handle;
    t->cached  = f;
    t->id      = new.id;
    t->attr    = new.attr;
    t->time    = new.time;
    t->date    = new.date;
    t->size    = new.size;
    t->pos     = 0;
    t->driver  = 0;
    t->info    = 0x8040 | drive;        /* network, not written to */
    t->process = *(word __far *) (sda + SDA_PROCESS);
    t->machine = *(word __far *) (sda + SDA_MACHINE);
    regs.ax    = 1;
    return 0;
}

static void do_close(void)
{
    struct sft __far *t = MK_FP(regs.es, regs.di);
    byte              i;

    if (t->refs && --t->refs)
        return;                         /* another handle still uses it */
    if (file_page.handle == t->handle)
        file_page.handle = 0;
    if (files)
        files--;
    if (t->cached && f_open[t->cached])
        f_open[t->cached]--;
    if (t->handle == NOT_REMOTE)
        return;
    *(word *) req.head = t->handle;
    req.head[2] = 4;                    /* nothing to be written */
    for (i = 3; i < 7; i++)
        req.head[i] = 0;
    call(CLOSE, 7, 0, 0);               /* if the line is dead the server closes it itself */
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

static byte unload(void)
{
    const word seg = our_segment();
    word       t;

    if ((word) (VECTOR(8) >> 16) != seg || (word) (VECTOR(0x0C) >> 16) != seg || (word) (VECTOR(0x2F) >> 16) != seg)
        return 1;
    if (files)
        return 2;
    if (link_state == LINK_UP) {
        call(BYE, 0, 0, 0);
        for (t = ticks; (word) (ticks - t) < 5;)
            ;                           /* the last acknowledgement leaves */
    }
    cache_flush();
    link_stop();
    ask_off();
    *(word __far *) (cds + 0x43) = 0;   /* no such drive */
    _disable();
    VECTOR(0x2F) = old2f;
    _enable();
    return 0;
}

static byte api(void)
{
    byte function = (byte) regs.ax, r;
    word n;

    if (function == EC_INFO) {
        info.link     = link_state;
        info.files    = files;
        info.sent     = link_stat.sent;
        info.received = link_stat.received;
        info.resent   = link_stat.resent;
        info.bad      = link_stat.bad;
        info.timeouts = link_stat.timeouts;
        info.overruns = ask_stat.overruns;
        info.cache    = cache_on ? 1 : info.cache ? 2 : 0;
        info.hits     = cache_stat.hits;
        info.misses   = cache_stat.misses;
        info.pages    = 0;
        if (cache_on)
            for (n = 0; n < PAGES; n++)
                info.pages += pg_file[n] != 0;
        regs.bx = EC_MAGIC;
        regs.es = FP_SEG((void __far *) &info);
        regs.di = (word) &info;
        r = 0xFF;
    } else if (function == EC_UNLOAD) {
        r = unload();
        regs.es = psp;
    } else
        return 0;
    regs.ax = (regs.ax & 0xFF00) | r;
    return 1;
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
    switch (function) {
    case 0x05: e = do_chdir(name);   break;
    case 0x06: do_close(); e = 0;    break;
    case 0x07: e = 0;                break;     /* flush: nothing is ever written */
    case 0x08: e = do_read();        break;
    case 0x0A:
    case 0x0B: e = E_FUNCTION;       break;     /* locks: as without SHARE */
    case 0x0C: e = do_space();       break;
    case 0x0F: e = do_attr(name);    break;
    case 0x16: e = do_open(name);    break;
    case 0x1B: e = find_first(name); break;
    case 0x1C: e = search(*(struct found __far * __far *) (sda + SDA_DTA)); break;
    case 0x21:                                  /* seek from the end */
        {
            const dword to = f->size + (((dword) regs.cx << 16) | regs.dx);
            regs.dx = (word) (to >> 16);
            regs.ax = (word) to;
            e = 0;
        }
        break;
    default:   e = E_DENIED;         break;     /* everything that writes */
    }
    if (function != 0x08)
        cache_flush();                          /* while reading, only when needed */
    if (e == DEAD) {
        regs.param = drive;                     /* for INT 24h */
        return 2;
    }
    if (e) {
        regs.ax = e;
        regs.cf = 1;
    }
    return 1;
}

/* called by the loader when all is ready: switches the drive on */
void redir_init(byte number, byte __far *area, byte __far *entry)
{
    drive        = number;
    sda          = area;
    dos_ds       = FP_SEG(area);
    cds          = entry;
    allowed      = FP_OFF(area) + SDA_ALLOWED;
    info.version = 1;
    info.drive   = number;
    link_changed = changed;

    _disable();
    old2f        = VECTOR(0x2F);
    VECTOR(0x2F) = (dword) our_segment() << 16 | (word) int2f;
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
