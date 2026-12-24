/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Falk Ahlendorf
 *
 * eccache.c - the cache on the local disk, see eccache.h.  Works on sectors
 * through the disk's driver, because DOS cannot be called here.
 *
 * What is on the disk is right at any moment, whenever the power fails:
 * a page record is cleared there before its page is written, and gets its new
 * contents after it.  All that can get lost is that a page was there. */
#include <i86.h>
#include "eclink.h"
#include "eccache.h"

extern void __cdecl call_driver(void __far *driver, void *packet);

struct cache_disk cache_disk;
struct cache_stat cache_stat;
byte              cache_on;
word              now;

static struct page_rec recs[16];        /* one sector of page records */
static word            recs_at;         /* its number + 1, 0 = none */
static byte            recs_new;        /* to be written */
static struct file_rec frecs[4];        /* one sector of file records */
static word            frecs_at;
static word            hint;            /* where the search for free slots goes on */

#define BIT(s)   (1 << ((s) & 7))
#define IS_OLD(s) (pg_old[(s) >> 3] & BIT(s))
/* With a page that was written here the bit has another meaning: only a part of it is to be sent. */
#define DIRTY(s)  (pg_stamp[s] >= S_SENT)
#define DOUBT(s)  (IS_OLD(s) && !DIRTY(s))
/* all slots of a file */
#define EACH_PAGE(s, f) for (s = pg_next(0, f); s >= 0; s = pg_next(s + 1, f))
#define FROM_PATH 30                    /* offset in struct file_rec */

word cache_unsent;

/* ---- disk */
byte disk_io(byte what, word sector, word count, void __far *memory)
{
#pragma pack(1)
    static struct {
        byte  length, unit, command;
        word  status;
        byte  reserved[8], media;
        void __far *memory;
        word  count, sector;
        dword label;
    } p;
#pragma pack()

    p.length  = sizeof(p);
    p.unit    = cache_disk.unit;
    p.command = what;
    p.status  = 0;
    p.media   = cache_disk.media;
    p.memory  = memory;
    p.count   = count;
    p.sector  = sector;
    p.label   = 0;
    call_driver(cache_disk.driver, &p);
    return (p.status & 0x8000) || p.count != count;
}

/* the same with sectors of the cache file; an error switches the cache off */
byte cache_io(byte what, word sector, word count, void __far *memory)
{
    byte i, n;
    word s;

    if (sector + count > CACHE_SECTORS)
        return cache_on = 0, 1;
    while (count) {
        s = sector;
        for (i = 0; i < cache_disk.extents && s >= cache_disk.extent[i].count; i++)
            s -= cache_disk.extent[i].count;
        if (i == cache_disk.extents)
            return cache_on = 0, 1;
        n = 64;
        if (n > count)
            n = count;
        if (n > cache_disk.extent[i].count - s)
            n = cache_disk.extent[i].count - s;
        if (disk_io(what, cache_disk.extent[i].sector + s, n, memory))
            return cache_on = 0, 1;
        sector += n;
        count  -= n;
        memory  = (byte __far *) memory + n * PAGE;
    }
    return 0;
}

void cache_flush(void)
{
    if (cache_on && recs_new) {
        recs_new = 0;
        cache_io(8, PAGE_AT - 1 + recs_at, 1, recs);
    }
}

/* the record of a slot */
static struct page_rec *record(int slot)
{
    const word at = (slot >> 4) + 1;

    if (at != recs_at) {
        cache_flush();
        recs_at = at;
        if (cache_io(4, PAGE_AT - 1 + at, 1, recs))
            recs_at = 0;
    }
    return &recs[slot & 15];
}

struct file_rec *cache_record(int f)
{
    const word at = ((f - 1) >> 2) + 1;

    if (at != frecs_at) {
        frecs_at = at;
        if (cache_io(4, FILE_AT - 1 + at, 1, frecs))
            frecs_at = 0;
    }
    return &frecs[(f - 1) & 3];
}

/* ---- time */
void cache_tick(void)
{
    word i;

    if (++now < S_MAX)
        return;
    for (i = 0; i < PAGES; i++)
        if (!DIRTY(i))
            pg_stamp[i] >>= 1;
    for (i = 0; i <= FILES; i++)
        f_stamp[i] >>= 1;
    now = S_MAX / 2 + 1;
}

/* ---- files */
word cache_hash(const char __far *path, word n)
{
    word h = n;

    while (n--)
        h = (h << 5 | h >> 11) ^ (byte) *path++;
    return h ? h : 1;
}

/* the number of a file or directory, NOFILE if it is not in the cache */
int cache_lookup(const char __far *path, word n)
{
    word             h, i;
    int              f;
    struct file_rec *r;

    if (!cache_on || n >= sizeof(r->path))
        return NOFILE;
    h = cache_hash(path, n);
    for (f = 1; f <= FILES; f++) {
        if (f_hash[f] != h)
            continue;
        r = cache_record(f);
        if (!cache_on)
            return NOFILE;
        for (i = 0; i < n && r->path[i] == path[i]; i++)
            ;
        if (i == n && !r->path[n]) {
            f_stamp[f] = now;
            return f;
        }
    }
    return NOFILE;
}

static void stamp(int s, word value)
{
    if (pg_stamp[s] == S_UNSENT)
        cache_unsent--;
    if (value == S_UNSENT)
        cache_unsent++;
    pg_stamp[s] = value;
}

static void free_slot(int s)
{
    pg_file[s] = 0;
    stamp(s, 0);
}

static void use_slot(int s, int f, word page)
{
    pg_page[s] = page;
    pg_file[s] = f;
    if (f_top[f] <= page)
        f_top[f] = page + 1;
}

static void forget_pages(int f)
{
    int s;

    EACH_PAGE(s, f)
        free_slot(s);
    f_top[f] = 0;
}

static void write_file(void)
{
    if (cache_on)
        cache_io(8, FILE_AT - 1 + frecs_at, 1, frecs);
}

/* The server has opened this file or directory; new has all but the path.
   Gives its number, and makes its pages doubtful if it has changed. */
int cache_opened(const char __far *path, word n, const struct file_rec *new)
{
    int              f = cache_lookup(path, n), i;
    struct file_rec *r;
    word             s;

    if (!cache_on || n >= sizeof(r->path))
        return NOFILE;
    if (f)
        cache_update(f, new);
    else {
        for (i = 1, s = 0xFFFF; i <= FILES; i++) {
            if (!f_hash[i]) {
                f = i;
                break;
            }
            if (!f_open[i] && f_stamp[i] <= s) {
                s = f_stamp[i];
                f = i;
            }
        }
        if (!f)
            return NOFILE;
        forget_pages(f);
        r = cache_record(f);
        if (!cache_on)
            return NOFILE;
        far_copy(r, new, FROM_PATH);
        far_copy(r->path, path, n);
        r->path[n] = 0;
        r->pending = 0;
        f_hash[f]  = cache_hash(path, n);
        f_tag[f]   = *(dword *) r->md5;
        f_stamp[f] = now;
        write_file();
    }
    return cache_on ? f : NOFILE;
}

/* the same for one that is in the cache; new has all but the path */
void cache_update(int f, const struct file_rec *new)
{
    struct file_rec *r = cache_record(f);
    int              s;
    byte             i;

    if (!cache_on)
        return;
    for (i = 0; i < 16 && r->md5[i] == new->md5[i]; i++)
        ;
    if (r->id != new->id || r->kind != new->kind)
        forget_pages(f);
    else if (i < 16)
        EACH_PAGE(s, f)
            if (!DIRTY(s))
                pg_old[s >> 3] |= BIT(s);
    if (i == 16 && r->id == new->id && r->kind == new->kind && r->size == new->size && r->time == new->time
        && r->date == new->date && r->attr == new->attr)
        return;
    far_copy(r, new, FROM_PATH);
    f_tag[f] = *(dword *) r->md5;
    write_file();
}

/* the name does not exist any more */
void cache_forget(const char __far *path, word n)
{
    const int f = cache_lookup(path, n);
    struct file_rec *r;

    if (!f || f_open[f])
        return;
    forget_pages(f);
    f_hash[f] = 0;
    r = cache_record(f);
    r->kind = 0;
    write_file();
}

void cache_empty(void)
{
    struct file_rec *r;
    word             i;
    byte             k, new;

    for (i = 0; i < PAGES; i++)
        if (pg_file[i] && !f_open[pg_file[i]])
            free_slot(i);
    for (i = 1; i <= FILES; i += 4) {
        r = cache_record(i);
        for (k = new = 0; k < 4; k++)
            if (f_hash[i + k] && !f_open[i + k]) {
                f_hash[i + k] = 0;
                r[k].kind = 0;
                new = 1;
            }
        if (new)
            write_file();
    }
}

/* a directory whose search goes on */
int cache_by_tag(dword tag)
{
    int f;

    if (cache_on)
        for (f = 1; f <= FILES; f++)
            if (f_tag[f] == tag && f_hash[f]) {
                f_stamp[f] = now;
                return f;
            }
    return NOFILE;
}

/* ---- pages */
/* reads this page and those after it that are in one piece on the disk and known to be right */
word cache_read(int s, word count, byte __far *to)
{
    const int  f    = pg_file[s];
    const word page = pg_page[s];
    int        i;
    word       n;

    for (n = 0, i = s; n < count && i < PAGES && pg_file[i] == f && pg_page[i] == page + n && !DOUBT(i); n++, i++)
        if (!DIRTY(i))
            pg_stamp[i] = now;
    if (cache_io(4, DATA_AT + s, n, to))
        return 0;
    cache_stat.hits += n;
    return n;
}

/* the slot of this page, or -1; one that is doubtful only if there is no other */
int cache_find(int f, word page)
{
    int s, doubtful = -1;

    if (cache_on && f)
        for (s = pg_find(0, page, f); s >= 0; s = pg_find(s + 1, page, f)) {
            if (!DOUBT(s))
                return s;
            doubtful = s;
        }
    return doubtful;
}

byte cache_doubt(int slot)
{
    return DOUBT(slot);
}

/* the slot is right if it has this MD5, else it is given up */
void cache_check(int slot, const byte *md5)
{
    struct page_rec *r = record(slot);
    const int        f = pg_file[slot];
    byte             i;

    if (!cache_on)
        return;
    for (i = 0; i < 16 && r->md5[i] == md5[i]; i++)
        ;
    if (i < 16) {
        free_slot(slot);
        return;
    }
    pg_old[slot >> 3] &= ~BIT(slot);
    far_copy(r->version, cache_record(f)->md5, sizeof(r->version));
    recs_new = 1;
}

/* The records of the free slots around this one are cleared on the disk, before anything is
   written to them; they are in recs then. */
static void clear_free(int slot)
{
    const int at = slot & ~15;
    byte      i, clear = 0;

    record(slot);
    for (i = 0; i < 16; i++)
        if (recs[i].file && !pg_file[at + i])
            recs[i].file = recs[i].dirty = 0, clear = 1;
    if (clear) {
        recs_new = 1;
        cache_flush();
    }
}

/* A free slot; its record is in recs, and is free on the disk too.  -1 = there is none:
   all pages wait to be sent or were used just now. */
static int allocate(void)
{
    word n, s, oldest;
    byte i;

    for (;;) {
        for (n = 0, s = hint; n < PAGES && pg_file[s]; n++)
            if (++s == PAGES)
                s = 0;
        if (n < PAGES)
            break;
        /* full: what was not used for longest goes, a few accesses at once
           because each search takes time */
        oldest = pg_oldest();
        if (oldest == S_SENT) {
            for (n = i = 0; n < PAGES && i < 32; n++)
                if (pg_stamp[n] == S_SENT && pg_file[n]) {
                    lost_pages(pg_file[n]);
                    free_slot(n);
                    i++;
                }
            continue;
        }
        if (oldest > S_SENT)
            return -1;
        oldest = oldest + 8 >= S_SENT ? S_SENT - 1 : oldest + 8;
        for (n = 0; n < PAGES; n++)
            if (pg_stamp[n] <= oldest && pg_stamp[n] != now)
                free_slot(n);
        for (n = 0; n < PAGES && pg_file[n]; n++)
            ;
        if (n == PAGES)
            return -1;
    }
    hint = s + 1 == PAGES ? 0 : s + 1;
    clear_free(s);
    return cache_on ? s : -1;
}

/* a page without a known MD5 */
static void unknown(struct page_rec *r)
{
    byte i;

    for (i = 0; i < 16; i++)
        r->md5[i] = 0;
    for (i = 0; i < sizeof(r->version); i++)
        r->version[i] = 0;
}

/* Pages that came from the server, with their MD5s; md5 = 0: from a file with changes that
   are not committed.  Those are only good until the computer is switched off. */
void cache_store(int f, word page, word count, const byte __far *from, const byte *md5)
{
    struct page_rec *r;
    struct file_rec *file;
    int              s, first, n;

    cache_stat.misses += count;
    if (!cache_on || !f)
        return;
    while (count) {
        /* slots in one piece and with their records in one sector are written at once */
        first = allocate();
        if (first < 0)
            return;
        for (n = 1; n < count && ((first + n) & 15) && !pg_file[first + n]; n++)
            ;
        if (cache_io(8, DATA_AT + first, n, (void __far *) from))
            return;
        file = cache_record(f);
        for (s = first; s < first + n; s++) {
            r = record(s);
            if (!cache_on)
                return;
            if (md5) {
                far_copy(r->md5, md5, 16);
                far_copy(r->version, file->md5, sizeof(r->version));
                md5 += 16;
            } else
                unknown(r);
            r->dirty = 0;
            r->id    = file->id;
            r->page  = page;
            r->file  = f;
            r->stamp = now;
            recs_new = 1;
            use_slot(s, f, page);
            pg_stamp[s] = now;
            pg_old[s >> 3] &= ~BIT(s);
            page++;
        }
        hint   = first + n == PAGES ? 0 : first + n;
        count -= n;
        from  += n * PAGE;
    }
}

/* ---- pages that were written here */
/* The slot of this page if it was written before, or -1; then there is none. */
static int written(int f, word page)
{
    int s;

    for (s = pg_find(0, page, f); s >= 0; s = pg_find(s + 1, page, f)) {
        if (DIRTY(s))
            return s;
        free_slot(s);                   /* on the disk it stays, and is right if the changes come to nothing */
    }
    return -1;
}

/* the contents of a slot are on the disk; now its record */
static void mark(int s, int f, word page, word lo, word hi, dword serial)
{
    const dword      id = cache_record(f)->id;
    struct page_rec *r  = record(s);
    struct change   *c  = (struct change *) r->md5;

    if (!DIRTY(s)) {
        unknown(r);
        c->first = lo;
        c->end   = hi;
    } else {
        if (lo < c->first)
            c->first = lo;
        if (hi > c->end)
            c->end = hi;
        if (pg_stamp[s] == S_UNSENT) {
            if (c->lo < lo)
                lo = c->lo;
            if (c->hi > hi)
                hi = c->hi;
        }
    }
    c->lo     = lo;
    c->hi     = hi;
    c->serial = serial;
    r->id     = id;
    r->page   = page;
    r->file   = f;
    r->dirty  = 1;
    r->stamp  = now;
    recs_new  = 1;
    use_slot(s, f, page);
    stamp(s, S_UNSENT);
    if (lo || hi < PAGE)
        pg_old[s >> 3] |= BIT(s);
    else
        pg_old[s >> 3] &= ~BIT(s);
}

/* whole pages; tells how many were taken */
word cache_write(int f, word page, word count, const byte __far *from, dword serial)
{
    word done = 0, n, i;
    int  s;

    while (done < count) {
        n = 1;
        s = written(f, page);
        if (s < 0) {
            s = allocate();
            if (s < 0)
                break;
            while (n < count - done && ((s + n) & 15) && !pg_file[s + n] && written(f, page + n) < 0)
                n++;
            hint = s + n == PAGES ? 0 : s + n;
            clear_free(s);              /* written() may have made some of these free */
        }
        if (cache_io(8, DATA_AT + s, n, (void __far *) from))
            break;
        for (i = 0; i < n; i++)
            mark(s + i, f, page + i, 0, PAGE, serial);
        done += n;
        page += n;
        from += n * PAGE;
    }
    return done;
}

/* A page of which the bytes from lo to hi are new.  0 = not now: there is no room, or another
   part of the page has to be sent first. */
byte cache_change(int f, word page, const byte *from, word lo, word hi, dword serial)
{
    int            s = written(f, page);
    struct change *c;

    if (s >= 0) {
        if (pg_stamp[s] == S_UNSENT) {
            c = (struct change *) record(s)->md5;
            if (lo > c->hi || hi < c->lo)
                return 0;
        }
    } else if ((s = allocate()) < 0)
        return 0;
    if (cache_io(8, DATA_AT + s, 1, (void *) from))
        return 0;
    mark(s, f, page, lo, hi, serial);
    return 1;
}

byte cache_waits(int f)
{
    int s;

    if (f && cache_unsent)
        for (s = pg_unsent(0); s >= 0; s = pg_unsent(s + 1))
            if (pg_file[s] == f)
                return 1;
    return 0;
}

/* reads a page that is to be sent; all: everything that has changed since the last COMMIT */
void cache_send(int s, byte *to, word *lo, word *hi, byte all)
{
    struct change *c;

    *lo = 0;
    *hi = PAGE;
    if (IS_OLD(s) || all) {
        c   = (struct change *) record(s)->md5;
        *lo = all ? c->first : c->lo;
        *hi = all ? c->end : c->hi;
    }
    if (!cache_io(4, DATA_AT + s, 1, to))
        stamp(s, S_SENT);
}

void cache_again(int f)
{
    int s;

    EACH_PAGE(s, f)
        if (DIRTY(s))
            stamp(s, S_UNSENT);
}

/* the file was made shorter; pages in memory keep zeros behind its end */
void cache_cut(int f, dword size, byte *buffer)
{
    const word last = (word) (size >> 9), at = (word) size & (PAGE - 1);
    word       i;
    int        s;

    EACH_PAGE(s, f) {
        if (pg_page[s] < last)
            continue;
        if (!DIRTY(s))
            free_slot(s);
        else if (pg_page[s] > last || !at) {
            record(s)->file = 0;            /* it must not come back */
            recs_new = 1;
            free_slot(s);
        } else if (!cache_io(4, DATA_AT + s, 1, buffer)) {
            for (i = at; i < PAGE; i++)
                buffer[i] = 0;
            cache_io(8, DATA_AT + s, 1, buffer);
        }
    }
    if (f_top[f] > last + 1)
        f_top[f] = last + 1;
    cache_flush();                          /* before the slots are used again */
}

/* The changes are in the server's file; keep = 0: together with others.  First the file's
   record: from then on the old records of its pages are worth nothing. */
void cache_commit(int f, const struct file_rec *new, byte keep)
{
    struct file_rec *r = cache_record(f);
    struct page_rec *p;
    byte             version[6];
    int              s;

    if (!cache_on)
        return;
    far_copy(r, new, FROM_PATH);
    r->pending = 0;
    f_tag[f]   = *(dword *) r->md5;
    far_copy(version, r->md5, sizeof(version));
    write_file();
    EACH_PAGE(s, f) {
        if (!DIRTY(s)) {
            if (!keep)
                pg_old[s >> 3] |= BIT(s);
        } else if (keep) {
            p = record(s);
            if (!cache_on)
                return;
            unknown(p);
            far_copy(p->version, version, sizeof(version));
            p->dirty = 0;
            recs_new = 1;
            stamp(s, now);
            pg_old[s >> 3] &= ~BIT(s);
        } else
            free_slot(s);
    }
}

/* the changes are given up */
void cache_drop(int f)
{
    struct file_rec *r;

    forget_pages(f);
    r = cache_record(f);
    if (cache_on && r->pending) {
        r->pending = 0;
        write_file();
    }
}

void cache_unpage(int f, word page, word count)
{
    int s;

    EACH_PAGE(s, f)
        if (pg_page[s] - page < count) {
            if (DIRTY(s))
                lost_pages(f);
            free_slot(s);
        }
}

/* Closed: what is still missing on the server is to be found again after switching the
   computer off.  change has the fields from pending on. */
void cache_closed(int f, const struct file_rec *change)
{
    struct file_rec *r;
    word             n = 0;
    int              s;

    EACH_PAGE(s, f)
        n += DIRTY(s);
    cache_flush();
    r = cache_record(f);
    if (!cache_on)
        return;
    far_copy(&r->pending, &change->pending, sizeof(*r) - FROM_PATH - sizeof(r->path));
    r->count = n;
    write_file();
}
