/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Falk Ahlendorf
 *
 * i_cache.c - finds or makes the cache file while ECNET is loaded.  Not resident.
 *
 * The resident part writes to the sectors of this file without asking DOS.  So
 * they are taken from the FAT, and then each piece is read both through DOS and
 * by its sector number, before anything is written. */
#include <dos.h>
#include <i86.h>
#include "eclink.h"
#include "ecredir.h"
#include "eccache.h"
#include "ecfile.h"
#include "ecinit.h"

dword cache_client, cache_boots;

#define CHUNK 8                     /* sectors */
static byte buffer[CHUNK * PAGE], buffer2[PAGE];
static word fat_first, fat_at;      /* sector of the FAT that is in buffer2 + 1 */
static byte fat16;

static const char magic[8] = "ECNETCAC";

static word dos_call(word ax, word bx, word cx, const void *dx)
{
    r.bx = bx;
    r.cx = cx;
    r.dx = (word) dx;
    r.ds = 0;
    return call(ax);
}

/* seeks to a sector of the file; 1 = failed */
static word seek(word handle, word sector)
{
    dos_call(0x4200, handle, sector >> 7, (void *) (sector << 9));
    return r.cf;
}

static int fat_byte(word at)
{
    const word sector = at >> 9;

    if (fat_at != sector + 1) {
        fat_at = 0;
        if (disk_io(4, fat_first + sector, 1, buffer2))
            return -1;
        fat_at = sector + 1;
    }
    return buffer2[at & (PAGE - 1)];
}

/* the cluster after this one; 1 = cannot be read, FFF8 and up = none */
static word next_cluster(word c)
{
    int  low, high;
    word n, at;

    if (fat16) {
        /* up to 128 KB of FAT: the byte offset does not fit into a word */
        if (fat_at != (c >> 8) + 1) {
            fat_at = 0;
            if (disk_io(4, fat_first + (c >> 8), 1, buffer2))
                return 1;
            fat_at = (c >> 8) + 1;
        }
        return ((word *) buffer2)[c & 255];
    }
    at   = c + (c >> 1);
    low  = fat_byte(at);
    high = fat_byte(at + 1);
    if (low < 0 || high < 0)
        return 1;
    n = (word) high << 8 | low;
    n = c & 1 ? n >> 4 : n & 0xFFF;
    return n >= 0xFF8 ? n | 0xF000 : n;
}

static byte same(const byte *a, const byte *b, word n)
{
    while (n--)
        if (*a++ != *b++)
            return 0;
    return 1;
}

/* finds the sectors of the open file */
static const char *map(word handle)
{
    byte __far *sft, __far *disk;
    word        cluster, per, first_data, last, left = CACHE_SECTORS, sector, n, i, at;
    byte        drive;

    r.bx = *(byte __far *) (*(byte __far * __far *) MK_FP(psp, 0x34) + handle);
    r.ax = 0x1216;                          /* the entry in DOS's file table */
    r.ds = data_segment();
    multiplex(&r);
    if (r.cf)
        return "DOS does not tell where the file is.";
    sft     = MK_FP(r.es, r.di);
    drive   = sft[5] & 0x3F;
    cluster = *(word __far *) (sft + 0x0B);
    if (sft[6] & 0x80)
        return "The cache must be on a local disk.";
    r.ds = 0;
    r.dx = drive + 1;
    if ((byte) call(0x3200))
        return "The cache must be on a local disk.";
    disk = MK_FP(r.ds, r.bx);
    if (disk[0] != drive || *(word __far *) (disk + 2) != PAGE)
        return "This disk cannot be used for a cache.";
    per        = disk[4] + 1;
    fat_first  = *(word __far *) (disk + 6);
    first_data = *(word __far *) (disk + 0x0B);
    last       = *(word __far *) (disk + 0x0D);
    fat16      = last >= 0xFF6;
    fat_at     = 0;
    cache_disk.unit    = disk[1];
    cache_disk.driver  = *(byte __far * __far *) (disk + 0x12);
    cache_disk.media   = disk[0x16];
    cache_disk.extents = 0;

    while (left) {
        if (cluster < 2 || cluster > last)
            return "The FAT is not readable.";
        if (cluster - 2 > (0xFFFF - first_data - per) / per)
            return "This disk cannot be used for a cache.";
        sector = (cluster - 2) * per + first_data;
        n = per < left ? per : left;
        i = cache_disk.extents;
        if (i && cache_disk.extent[i - 1].sector + cache_disk.extent[i - 1].count == sector)
            cache_disk.extent[i - 1].count += n;
        else {
            if (i == EXTENTS)
                return "The file is in too many pieces. ECNET /D deletes it.";
            cache_disk.extent[i].sector = sector;
            cache_disk.extent[i].count  = n;
            cache_disk.extents++;
        }
        left   -= n;
        cluster = next_cluster(cluster);
    }

    /* does DOS find the same there?  The first and the last sector of each piece */
    for (i = at = 0; i < cache_disk.extents; i++) {
        n = cache_disk.extent[i].count;
        for (left = 0; left < 2; left++) {
            sector = left ? n - 1 : 0;
            if (seek(handle, at + sector) || dos_call(0x3F00, handle, PAGE, buffer) != PAGE || r.cf
                || disk_io(4, cache_disk.extent[i].sector + sector, 1, buffer2) || !same(buffer, buffer2, PAGE))
                return "The sectors on the disk are not where they should be.";
        }
        at += n;
    }
    return 0;
}

/* something that is not the same every day */
static word clock_date(void)
{
    r.ds = 0;
    call(0x2A00);
    return r.dx ^ r.cx << 9;
}

/* writes a new, empty cache */
static byte clear(dword server)
{
    struct cache_head *h = (struct cache_head *) buffer;
    word i;

    for (i = 0; i < sizeof(buffer); i++)
        buffer[i] = 0;
    for (i = 0; i < DATA_AT; i += CHUNK)
        if (cache_io(8, i, DATA_AT - i < CHUNK ? DATA_AT - i : CHUNK, buffer))
            return 1;
    for (i = 0; i < 8; i++)
        h->magic[i] = magic[i];
    h->version = CACHE_VERSION;
    h->pages   = PAGES;
    h->files   = FILES;
    h->server  = server;
    h->client  = cache_client;
    h->boots   = cache_boots;
    return cache_io(8, 0, 1, buffer);
}

const char *cache_open(const char *name)
{
    struct cache_head *h = (struct cache_head *) buffer;
    const char *problem;
    word        handle, i, k;
    byte        fresh = 0;

    r.ds = 0;
    if (call(0x3000) >> 8 > 30)
        return "Works only with DOS or DCP up to 3.30.";
    handle = dos_call(0x3D00, 0, 0, name);
    if (!r.cf && !dos_call(0x3F00, handle, PAGE, buffer) && !r.cf) {
        dos_call(0x3E00, handle, 0, 0);         /* empty: the power failed while it was made */
        r.cf = 1;
        r.ax = 2;
    }
    if (r.cf) {
        if (r.ax != 2)
            return "The file cannot be opened.";
        put("Making the cache file ");
        put(name);
        put(" ...\r\n");
        handle = dos_call(0x3C00, 0, 0, name);
        if (r.cf)
            return "The file cannot be made.";
        fresh = 1;
        seek(handle, CACHE_SECTORS);
        dos_call(0x4000, handle, 0, 0);         /* the length is where we are */
        /* every sector different, for the comparison in map() */
        for (i = 0; i < CACHE_SECTORS && !r.cf; i += CHUNK) {
            for (k = 0; k < CHUNK; k++) {
                *(word *) (buffer + k * PAGE) = i + k;
                *(word *) (buffer + k * PAGE + 2) = *(word __far *) MK_FP(0x40, 0x6C);
            }
            if (seek(handle, i) || dos_call(0x4000, handle, sizeof(buffer), buffer) != sizeof(buffer))
                break;
        }
        if (i < CACHE_SECTORS) {
            dos_call(0x3E00, handle, 0, 0);
            dos_call(0x4100, 0, 0, name);
            return "There is no room for 1 MB on the disk.";
        }
        dos_call(0x3E00, handle, 0, 0);
        r.ds = 0;
        call(0x0D00);                           /* all buffers to the disk */
        handle = dos_call(0x3D00, 0, 0, name);
        if (r.cf)
            return "The file cannot be opened.";
    } else {
        seek(handle, 0);
        i = dos_call(0x3F00, handle, PAGE, buffer);
        if (i != PAGE || !same((byte *) h->magic, (const byte *) magic, 8)) {
            dos_call(0x3E00, handle, 0, 0);
            return "This is not a cache of ECNET.";
        }
        if (h->version != CACHE_VERSION || h->pages != PAGES || h->files != FILES)
            fresh = 1;                              /* of another version */
        else {
            cache_client = h->client;
            cache_boots  = h->boots;
        }
    }
    r.ds = 0;
    dos_call(0x4202, handle, 0, 0);             /* the length */
    problem = r.cf || r.dx != CACHE_SECTORS >> 7 || r.ax ? "The file has the wrong length." : map(handle);
    dos_call(0x3E00, handle, 0, 0);
    if (problem)
        return problem;
    if (!cache_client)
        cache_client = *(dword __far *) MK_FP(0x40, 0x6C) ^ (dword) clock_date() << 16 | 1;
    cache_boots++;
    if (fresh && clear(0))
        return "The disk cannot be written to.";
    if (cache_io(4, 0, 1, buffer))
        return "The disk cannot be read.";
    h->boots = cache_boots;
    if (cache_io(8, 0, 1, buffer))
        return "The disk cannot be written to.";
    /* read-only, hidden, system: must not be deleted or moved while its sectors are used */
    dos_call(0x4301, 0, 7, name);
    cache_on = 1;
    return 0;
}

const char *cache_delete(const char *name, int force)
{
    struct file_rec   *f = (struct file_rec *) buffer;
    struct cache_head *h = (struct cache_head *) buffer;
    word handle, n, i, k;

    handle = dos_call(0x3D00, 0, 0, name);
    if (r.cf)
        return "There is no such file.";
    n = dos_call(0x3F00, handle, PAGE, buffer);
    if (n != PAGE || !same((byte *) h->magic, (const byte *) magic, 8)) {
        dos_call(0x3E00, handle, 0, 0);
        return "This is not a cache of ECNET.";
    }
    if (h->version == CACHE_VERSION && !force) {
        seek(handle, FILE_AT);
        for (i = 0; i < FILES / 4 && dos_call(0x3F00, handle, PAGE, buffer) == PAGE; i++)
            for (k = 0; k < 4; k++)
                if (f[k].kind && f[k].path[0] && f[k].pending) {
                    dos_call(0x3E00, handle, 0, 0);
                    return "has files that were not sent to the server yet. /D /F deletes it all the same.";
                }
    }
    dos_call(0x3E00, handle, 0, 0);
    dos_call(0x4301, 0, 0, name);
    dos_call(0x4100, 0, 0, name);
    return r.cf ? "The file cannot be deleted." : "deleted.";
}

static dword waiting[FILES + 1];        /* serial numbers of files that were closed */
static word  found[FILES + 1];          /* their pages */

/* calls each(number, record) for the files that were closed, but are not completely on the server */
static word pending_files(void (*each)(int f, struct file_rec *r))
{
    struct file_rec *f = (struct file_rec *) buffer;
    word             i, k, n = 0;

    for (i = 0; i < FILES / 4; i++) {
        if (cache_io(4, FILE_AT + i, 1, buffer))
            return n;
        for (k = 0; k < 4; k++)
            if (f[k].kind && f[k].path[0] && f[k].pending) {
                n++;
                if (each)
                    each(i * 4 + k + 1, &f[k]);
            }
    }
    return n;
}

word cache_foreign(dword server)
{
    if (cache_io(4, 0, 1, buffer) || ((struct cache_head *) buffer)->server == server)
        return 0;
    return pending_files(0);
}

static void recover(int f, struct file_rec *p)
{
    struct ofile *e;
    word          i;

    put(p->path);
    put("\r\n");
    for (e = ofiles; e < ofiles + NOPEN && e->state; e++)
        ;
    if (e == ofiles + NOPEN || found[f] != p->count) {
        /* cannot happen, but half a file must not be sent */
        put("  is not complete and cannot be sent.\r\n");
        for (i = 0; i < PAGES; i++)
            if (pg_file[i] == f && pg_stamp[i] == S_UNSENT) {
                pg_file[i] = pg_stamp[i] = 0;
                cache_unsent--;
            }
        p->pending = 0;
        cache_io(8, FILE_AT + ((f - 1) >> 2), 1, buffer);
        return;
    }
    f_open[f] = 1;
    e->state  = F_CLOSING;
    e->want   = W_CLOSE;
    e->f      = f;
    e->mode   = 2;
    e->flags  = STALE | MODIFIED | SAVED | (p->pending == 2 ? CREATED : 0) | (p->settime ? SETTIME : 0);
    e->id     = p->id;
    e->size   = p->newsize;
    e->limit  = p->limit;
    e->serial = p->serial;
    e->time   = p->newtime;
    e->date   = p->newdate;
}

word cache_recover(void)
{
    if (!pending_files(0))
        return 0;
    put("Files that were not sent completely before:\r\n");
    pending_files(recover);
    work_left = 1;
    return 1;
}

static void use_slot(word s, const struct page_rec *p)
{
    pg_file[s] = p->file;
    pg_page[s] = p->page;
    if (f_top[p->file] <= p->page)
        f_top[p->file] = p->page + 1;
}

/* fills the tables in memory */
void cache_load(dword server)
{
    struct cache_head *h = (struct cache_head *) buffer;
    struct file_rec   *f;
    struct page_rec   *p;
    word               i, k, n, length;
    /* the start of the MD5s, to compare with the pages' version */
    static byte        version[FILES + 1][6];
    static dword       id[FILES + 1];
    struct change     *c;

    if (cache_io(4, 0, 1, buffer))
        return;
    if (h->server != server && clear(server)) {
        cache_on = 0;
        return;
    }
    for (i = 0; i < FILES; i += CHUNK * 4) {
        n = FILES / 4 - i / 4;
        if (n > CHUNK)
            n = CHUNK;
        if (cache_io(4, FILE_AT + i / 4, n, buffer))
            return;
        for (k = 0; k < n * 4; k++) {
            f = (struct file_rec *) buffer + k;
            if (!f->kind || !f->path[0])
                continue;
            for (length = 0; length < sizeof(f->path) - 1 && f->path[length]; length++)
                ;
            f_hash[i + k + 1] = cache_hash(f->path, length);
            f_tag[i + k + 1] = *(dword *) f->md5;
            id[i + k + 1]    = f->id;
            far_copy(version[i + k + 1], f->md5, 6);
            waiting[i + k + 1] = f->pending ? f->serial : 0;
        }
    }
    for (i = 0; i < PAGES; i += CHUNK * 16) {
        n = (PAGES - i) / 16;
        if (n > CHUNK)
            n = CHUNK;
        if (cache_io(4, PAGE_AT + i / 16, n, buffer))
            return;
        for (k = 0; k < n * 16; k++) {
            p = (struct page_rec *) buffer + k;
            if (!p->file || p->file > FILES || !f_hash[p->file] || p->id != id[p->file])
                continue;
            if (p->dirty) {
                c = (struct change *) p->md5;
                if (!waiting[p->file] || c->serial != waiting[p->file])
                    continue;               /* its file was never closed */
                found[p->file]++;
                use_slot(i + k, p);
                pg_stamp[i + k] = S_UNSENT;
                cache_unsent++;
                continue;
            }
            use_slot(i + k, p);
            pg_stamp[i + k] = p->stamp;
            if (p->stamp > now)
                now = p->stamp;
            if (p->stamp > f_stamp[p->file])
                f_stamp[p->file] = p->stamp;
            if (!same(p->version, version[p->file], 6))
                pg_old[(i + k) >> 3] |= 1 << (k & 7);
        }
    }
}

word cache_pages(void)
{
    word i, n = 0;

    for (i = 0; i < PAGES; i++)
        n += pg_file[i] != 0;
    return n;
}
