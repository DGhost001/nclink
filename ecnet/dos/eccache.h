/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Falk Ahlendorf
 *
 * eccache.h - the cache on the local disk.
 *
 * One file of 1 MB that is never moved: sector 0 header, then the file
 * records, the page records, the pages.  A page is only used if it is
 * known to be the server's current one: the MD5 of the whole file has not
 * changed since the page was stored, or the page's own MD5 is still right.
 * The MD5s all come from the server.
 *
 * Pages that were written here and are not in the server's file yet are never
 * found by a later load, unless their file was closed: its record then says so. */
#ifndef ECCACHE_H
#define ECCACHE_H

#define PAGE     512
#ifndef PAGES                   /* the Makefile can make a small cache for tests */
#define PAGES    1856           /* also in ecres.asm; multiple of 16 */
#define FILES    240            /* numbered from 1; multiple of 4 */
#endif
#define NOFILE   0

#define FILE_AT  1              /* sectors of the cache file */
#define PAGE_AT  (FILE_AT + FILES / 4)
#define DATA_AT  (PAGE_AT + PAGES / 16)
#define CACHE_SECTORS 2048
#define EXTENTS  64

#define KIND_FILE 1
#define KIND_DIR  2

#pragma pack(1)
struct file_rec {               /* 128 bytes */
    dword id;                   /* the server's number of the path */
    byte  md5[16];
    dword size;
    word  time, date;
    byte  attr, kind;
    char  path[78];             /* "\DIR\NAME.EXT" and a 0 */
    /* closed, but the server does not have all of it yet; the rest is from before */
    byte  pending;              /* 1, or 2 if the file is new */
    byte  settime;
    word  count;                /* pages */
    dword newsize, limit;       /* what is left of the old contents */
    dword serial;
    word  newtime, newdate;
};
struct page_rec {               /* 32 bytes */
    byte  md5[16];              /* or struct change */
    dword id;                   /* of the file */
    byte  version[6];           /* start of the MD5 of the whole file when this was right */
    word  page;
    byte  file;                 /* 0 = free */
    byte  dirty;                /* 1 = written here */
    word  stamp;
};
struct change {                 /* in place of the MD5 */
    word  lo, hi;               /* what is to be sent */
    word  first, end;           /* what has changed since the last COMMIT */
    dword serial;               /* of these changes */
};
struct cache_head {
    char  magic[8];             /* "ECNETCAC" */
    word  version, pages, files;
    dword server;
    dword client, boots;        /* the computer's number, how often ECNET was loaded */
};
#pragma pack()
#define CACHE_VERSION 2

/* tables in memory, ecres.asm */
extern word  pg_page[], pg_stamp[], f_hash[], f_stamp[], f_top[];
extern byte  pg_file[], pg_old[], f_open[], res_small[], res_end[];
extern dword f_tag[];
/* pg_stamp of pages that were written here.  They are always right. */
#define S_UNSENT 0xFFFF
#define S_SENT   0xFFFE         /* the server has it, but not yet in the file */
#define S_MAX    0xFF00
int  __cdecl pg_unsent(int from);
int  __cdecl pg_next(int from, int file);
int  __cdecl pg_find(int from, unsigned page, int file);
unsigned __cdecl pg_oldest(void);
#define PG_BIT(s)    (1 << ((s) & 7))
#define IS_OLD(s)    (pg_old[(s) >> 3] & PG_BIT(s))
#define SET_OLD(s)   (pg_old[(s) >> 3] |= PG_BIT(s))
#define CLEAR_OLD(s) (pg_old[(s) >> 3] &= ~PG_BIT(s))
#pragma aux pg_page "_*"
#pragma aux pg_stamp "_*"
#pragma aux pg_file "_*"
#pragma aux pg_old "_*"
#pragma aux f_hash "_*"
#pragma aux f_stamp "_*"
#pragma aux f_open "_*"
#pragma aux f_tag "_*"
#pragma aux f_top "_*"
#pragma aux res_small "_*"
#pragma aux res_end "_*"

/* where the file is on the disk; set by the loader */
struct cache_disk {
    byte __far *driver;
    byte  unit, media, extents;
    struct { word sector, count; } extent[EXTENTS];
};
extern struct cache_disk cache_disk;
extern byte cache_on;           /* cleared by a disk error */
extern word now;                /* the clock of the LRU */
extern struct cache_stat { dword hits, misses; } cache_stat;

#ifdef INIT
#define cache_io   g_cache_io
#define disk_io    g_disk_io
#define cache_hash g_cache_hash
#define cache_pages g_cache_pages
#define equal      g_equal
#endif

/* reading (4) or writing (8); 0 = done */
byte GATE disk_io(byte what, word sector, word count, void __far *memory);
byte GATE cache_io(byte what, word sector, word count, void __far *memory);
word GATE cache_hash(const char __far *path, word n);
word GATE cache_pages(void);    /* how many are in use */
byte GATE equal(const void __far *a, const void __far *b, word n);

/* All of these do nothing useful when cache_on is 0. */
int  cache_lookup(const char __far *path, word n);
struct file_rec *cache_record(int f);
int  cache_opened(const char __far *path, word n, const struct file_rec *new);
void cache_update(int f, const struct file_rec *new);
int  cache_by_tag(dword tag);
int  cache_find(int f, word page);  /* the slot of this page, or -1 */
byte cache_doubt(int slot);     /* nobody knows whether it is still right */
word cache_read(int slot, word count, byte __far *to);
void cache_check(int slot, const byte *md5);
void cache_store(int f, word page, word count, const byte __far *from, const byte *md5);
void cache_flush(void);
void cache_forget(const char __far *path, word n);
void cache_empty(void);         /* all but files that are open or not sent */
/* writing.  0 = no room: everything is waiting to be sent */
word cache_write(int f, word page, word count, const byte __far *from, dword serial);
byte cache_change(int f, word page, const byte *from, word lo, word hi, dword serial);
extern word cache_unsent;       /* pages */
byte cache_waits(int f);        /* has some of them */
void cache_send(int slot, byte *to, word *lo, word *hi, byte all);
void cache_again(int f);        /* all of them are to be sent once more */
void cache_cut(int f, dword size, byte *buffer);
void cache_commit(int f, const struct file_rec *new, byte keep);
void cache_drop(int f);
void cache_unpage(int f, word page, word count);
void cache_closed(int f, const struct file_rec *change);
extern void lost_pages(int f);  /* ecwrite.c: some that were sent had to go */
void cache_tick(void);

#endif
