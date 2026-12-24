/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Falk Ahlendorf
 *
 * ecredir.c - ECNET for DOS: the drive.  DOS 3.x hands all operations on a
 * network drive to INT 2Fh, AH = 11h (the "network redirector"); ecres.asm
 * calls redir() for them on our own stack.  We are inside DOS here and must
 * not call it.  So far read-only: everything that writes is refused. */
#include <dos.h>
#include <i86.h>
#include "eclink.h"
#include "ecredir.h"

#define PAGE  512
#define DEAD  0xFF00            /* not an error code: the line is dead */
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
    word  unused[3];
    byte  unused2;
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
    dword unused;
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
static byte          stale;     /* the sizes in the SFTs may be old */

static struct request req, ahead[AHEAD];
static byte           answer[40];

/* The last page that was only used in part, one for files and one for
   directories, so that small steps do not cost a request each. */
struct page {
    word handle, len;
    dword number;
    byte data[PAGE];
};
static struct page file_page, dir_page;

static void changed(dword id)
{
    (void) id;
    changes++;
    file_page.handle = 0;
    stale = 1;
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

static word get_page(struct page *p, word handle, dword number)
{
    const word before = changes;
    word       e;

    if (p->handle == handle && p->number == number)
        return 0;
    p->handle = 0;
    e = read_pages(handle, number, p->data, 1, &p->len);
    p->number = number;
    if (!e && before == changes)
        p->handle = handle;
    return e;
}

static word do_read(void)
{
    struct sft __far *f = MK_FP(regs.es, regs.di);
    byte __far       *to = *(byte __far * __far *) (sda + SDA_DTA);
    dword             pos = f->pos;
    word              left = regs.cx, off, n, e;

    /* What is beyond the end needs no request */
    if (!stale) {
        if (pos >= f->size)
            left = 0;
        else if (left > f->size - pos)
            left = (word) (f->size - pos);
    }
    while (left) {
        off = (word) pos & (PAGE - 1);
        if (off || left < PAGE) {
            if ((e = get_page(&file_page, f->handle, pos >> 9)) != 0)
                return e;
            if (file_page.len <= off)
                break;
            n = file_page.len - off;
            if (n > left)
                n = left;
            far_copy(to, file_page.data + off, n);
        } else {
            if ((e = read_pages(f->handle, pos >> 9, to, left / PAGE, &n)) != 0)
                return e;
            if (n < (left & ~(PAGE - 1)))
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

/* ---- open and close */
static word do_open(const byte __far *name)
{
    struct sft __far *f = MK_FP(regs.es, regs.di);
    byte              mode = (byte) regs.param, plain[11];
    word              e;

    if ((mode & 0x70) > 0x40)
        mode &= 7;                      /* an FCB; DOS uses share mode 7 for it */
    if ((mode & 7) && !(f->mode & 0x8000)) {
        e = call_path(STAT, 0, name);   /* programs want to know whether it exists */
        return e ? e : E_DENIED;
    }
    req.head[0] = mode & 0x70;
    req.head[1] = 1;                    /* only an existing file */
    req.head[2] = 0;
    if ((e = call_path(OPEN, 3, name)) != 0)
        return e;
    if (!files)
        stale = 0;
    files++;
    template(plain, last_part(name));
    far_copy(f->name, plain, 11);
    f->handle = ANSWER(word, 0);
    f->attr   = ANSWER(byte, 7);
    f->time   = ANSWER(word, 8);
    f->date   = ANSWER(word, 10);
    f->size   = ANSWER(dword, 12);
    f->pos    = 0;
    f->driver = 0;
    f->info   = 0x8040 | drive;         /* network, not written to */
    f->process = *(word __far *) (sda + SDA_PROCESS);
    f->machine = *(word __far *) (sda + SDA_MACHINE);
    regs.ax   = 1;
    return 0;
}

static void do_close(void)
{
    struct sft __far *f = MK_FP(regs.es, regs.di);
    byte              i;

    if (f->refs && --f->refs)
        return;                         /* another handle still uses it */
    if (file_page.handle == f->handle)
        file_page.handle = 0;
    if (files)
        files--;
    *(word *) req.head = f->handle;
    req.head[2] = 4;                    /* nothing to be written */
    for (i = 3; i < 7; i++)
        req.head[i] = 0;
    call(CLOSE, 7, 0, 0);               /* if the line is dead the server closes it itself */
}

/* ---- directories */
static byte wanted(byte attr, byte search)
{
    if (search == A_VOLUME)
        return attr & A_VOLUME;
    return !(attr & ~search & (0x02 | 0x04 | A_VOLUME | A_DIR));
}

static word search(struct found __far *d)
{
    struct entry *x;
    word          e;
    byte          i;

    if (!d->handle)
        return E_NOMORE;
    for (;;) {
        e = get_page(&dir_page, d->handle, d->index >> 4);
        if (e)
            return e == 6 ? E_NOMORE : e;
        if (((d->index & 15) + 1) * 32 > dir_page.len)
            return E_NOMORE;
        x = (struct entry *) dir_page.data + (d->index & 15);
        d->index++;
        if (!wanted(x->attr, d->attr))
            continue;
        for (i = 0; i < 11 && (d->mask[i] == '?' || d->mask[i] == x->name[i]); i++)
            ;
        if (i == 11)
            break;
    }
    far_copy(&d->entry, x, sizeof(*x));
    return 0;
}

static word find_first(const byte __far *name)
{
    struct found __far *d = *(struct found __far * __far *) (sda + SDA_DTA);
    const byte __far   *last = last_part(name);
    struct entry        x;
    byte                attr = sda[SDA_ATTR], i;
    word                e, n;

    if (!template(x.name, last) && attr != A_VOLUME) {
        /* one name: no need for the whole directory */
        if ((e = call_path(STAT, 0, name)) != 0)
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
        n = (word) (last - name) - 2;   /* "\DIR\" */
        if (n > 1)
            n--;
        if (attr == A_VOLUME)
            n = 1;                      /* only the root has a label */
        if ((e = call(OPENDIR, 0, name + 2, n)) != 0)
            return e == E_NOFILE ? E_NOPATH : e;
        d->handle = ANSWER(word, 0);
    }
    d->drive = 0x80 | (drive + 1);
    far_copy(d->mask, x.name, 11);
    d->attr   = attr;
    d->index  = 0;
    d->unused = 0;
    return d->handle ? search(d) : 0;
}

/* ---- the rest */
static word do_attr(const byte __far *name)
{
    word e = call_path(STAT, 0, name);

    regs.ax = ANSWER(byte, 4);
    return e;
}

static word do_chdir(const byte __far *name)
{
    word e = call_path(STAT, 0, name);

    if (e == DEAD)
        return e;
    return e || !(ANSWER(byte, 4) & A_DIR) ? E_NOPATH : 0;
}

static word do_space(void)
{
    word e = call(DISKSPACE, 0, 0, 0);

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

    if (function == EC_INFO) {
        info.link     = link_state;
        info.files    = files;
        info.sent     = link_stat.sent;
        info.received = link_stat.received;
        info.resent   = link_stat.resent;
        info.bad      = link_stat.bad;
        info.timeouts = link_stat.timeouts;
        info.overruns = ask_stat.overruns;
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
