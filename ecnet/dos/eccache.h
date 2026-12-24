/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Falk Ahlendorf
 *
 * eccache.h - the cache on the local disk.
 *
 * One file of 1 MB that is never moved: sector 0 header, then the file
 * records, the page records, the pages.  A page is only used if it is
 * known to be the server's current one: the MD5 of the whole file has not
 * changed since the page was stored, or the page's own MD5 is still right.
 * The MD5s all come from the server. */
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
    char  path[98];             /* "\DIR\NAME.EXT" and a 0 */
};
struct page_rec {               /* 32 bytes */
    byte  md5[16];
    dword id;                   /* of the file */
    byte  version[6];           /* start of the MD5 of the whole file when this was right */
    word  page;
    byte  file;                 /* 0 = free */
    byte  unused;
    word  stamp;
};
struct cache_head {
    char  magic[8];             /* "ECNETCAC" */
    word  version, pages, files;
    dword server;
};
#pragma pack()
#define CACHE_VERSION 1

/* tables in memory, ecres.asm */
extern word  pg_page[], pg_stamp[], f_hash[], f_stamp[];
extern byte  pg_file[], pg_old[], f_open[], res_small[], res_end[];
extern dword f_tag[];
int  __cdecl pg_find(int from, unsigned page, int file);
unsigned __cdecl pg_oldest(void);
#pragma aux pg_page "_*"
#pragma aux pg_stamp "_*"
#pragma aux pg_file "_*"
#pragma aux pg_old "_*"
#pragma aux f_hash "_*"
#pragma aux f_stamp "_*"
#pragma aux f_open "_*"
#pragma aux f_tag "_*"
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
#endif

/* reading (4) or writing (8); 0 = done */
byte GATE disk_io(byte what, word sector, word count, void __far *memory);
byte GATE cache_io(byte what, word sector, word count, void __far *memory);
word GATE cache_hash(const char __far *path, word n);

/* All of these do nothing useful when cache_on is 0. */
int  cache_lookup(const char __far *path, word n);
struct file_rec *cache_record(int f);
int  cache_opened(const char __far *path, word n, const struct file_rec *new);
int  cache_by_tag(dword tag);
word cache_read(int f, word page, word count, byte __far *to);
int  cache_unsure(int f, word page);
void cache_check(int slot, const byte *md5);
void cache_store(int f, word page, word count, const byte __far *from, const byte *md5);
void cache_flush(void);
void cache_tick(void);

#endif
