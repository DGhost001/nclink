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

    if (++now != 0xFFFF)
        return;
    for (i = 0; i < PAGES; i++)
        pg_stamp[i] >>= 1;
    for (i = 0; i <= FILES; i++)
        f_stamp[i] >>= 1;
    now = 0x8000;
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

static void forget_pages(int f)
{
    word s;

    for (s = 0; s < PAGES; s++)
        if (pg_file[s] == f)
            pg_file[s] = 0;
}

/* The server has opened this file or directory; new has all but the path.
   Gives its number, and makes its pages doubtful if it has changed. */
int cache_opened(const char __far *path, word n, const struct file_rec *new)
{
    int              f = cache_lookup(path, n), i;
    struct file_rec *r;
    word             s;
    byte             same;

    if (!cache_on || n >= sizeof(r->path))
        return NOFILE;
    if (f) {
        r = cache_record(f);
        for (i = 0; i < 16 && r->md5[i] == new->md5[i]; i++)
            ;
        same = i == 16 && r->kind == new->kind && r->id == new->id;
        if (r->id != new->id || r->kind != new->kind)
            forget_pages(f);
        else if (!same)
            for (s = 0; s < PAGES; s++)
                if (pg_file[s] == f)
                    pg_old[s >> 3] |= BIT(s);
        if (same && r->size == new->size && r->time == new->time && r->date == new->date && r->attr == new->attr)
            return f;
    } else {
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
    }
    if (!cache_on)
        return NOFILE;
    far_copy(r, new, sizeof(*r) - sizeof(r->path));
    far_copy(r->path, path, n);
    r->path[n] = 0;
    f_hash[f]  = cache_hash(path, n);
    f_tag[f]   = *(dword *) r->md5;
    f_stamp[f] = now;
    cache_io(8, FILE_AT - 1 + frecs_at, 1, frecs);
    return cache_on ? f : NOFILE;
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
/* reads as many of the pages as are in one piece on the disk and known to be right */
word cache_read(int f, word page, word count, byte __far *to)
{
    int  s, i;
    word n;

    if (!cache_on || !f)
        return 0;
    for (s = pg_find(0, page, f); s >= 0 && IS_OLD(s); s = pg_find(s + 1, page, f))
        ;
    if (s < 0)
        return 0;
    for (n = 0, i = s; n < count && i < PAGES && pg_file[i] == f && pg_page[i] == page + n && !IS_OLD(i); n++, i++)
        pg_stamp[i] = now;
    if (cache_io(4, DATA_AT + s, n, to))
        return 0;
    cache_stat.hits += n;
    return n;
}

/* a slot with this page of which nobody knows whether it is still right, or -1 */
int cache_unsure(int f, word page)
{
    return cache_on && f ? pg_find(0, page, f) : -1;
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
        pg_file[slot] = 0;
        return;
    }
    pg_old[slot >> 3] &= ~BIT(slot);
    far_copy(r->version, cache_record(f)->md5, sizeof(r->version));
    recs_new = 1;
}

/* a free slot; its record is in recs, and is free on the disk too */
static int allocate(void)
{
    word n, s, oldest;
    byte i, clear = 0;

    for (;;) {
        for (n = 0, s = hint; n < PAGES && pg_file[s]; n++)
            if (++s == PAGES)
                s = 0;
        if (n < PAGES)
            break;
        /* full: what was not used for longest goes, a few accesses at once
           because each search takes time */
        oldest = pg_oldest();
        oldest = oldest > 0xFFF0 ? 0xFFFF : oldest + 8;
        for (n = 0; n < PAGES; n++)
            if (pg_stamp[n] <= oldest && pg_stamp[n] != now)
                pg_file[n] = 0;
        for (n = 0; n < PAGES && pg_file[n]; n++)
            ;
        if (n == PAGES)
            return -1;
    }
    hint = s + 1 == PAGES ? 0 : s + 1;
    record(s);
    n = s & ~15;
    for (i = 0; i < 16; i++)
        if (recs[i].file && !pg_file[n + i])
            recs[i].file = 0, clear = 1;
    if (clear) {
        recs_new = 1;
        cache_flush();
    }
    return cache_on ? s : -1;
}

/* pages that came from the server, with their MD5s */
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
            far_copy(r->md5, md5, 16);
            r->id    = file->id;
            far_copy(r->version, file->md5, sizeof(r->version));
            r->page  = page;
            r->file  = f;
            r->stamp = now;
            recs_new = 1;
            pg_page[s]  = page;
            pg_stamp[s] = now;
            pg_file[s]  = f;
            pg_old[s >> 3] &= ~BIT(s);
            md5 += 16;
            page++;
        }
        hint   = first + n == PAGES ? 0 : first + n;
        count -= n;
        from  += n * PAGE;
    }
}
