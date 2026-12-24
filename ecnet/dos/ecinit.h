/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Falk Ahlendorf
 *
 * ecinit.h - the loading part of ECNET.EXE: ecnet.c, i_cache.c */
#ifndef ECINIT_H
#define ECINIT_H

struct dosregs { word ax, bx, cx, dx, si, di, ds, es, cf; };
extern void __cdecl dos(struct dosregs *r);
extern void __cdecl multiplex(struct dosregs *r);

static word data_segment(void);
#pragma aux data_segment = "mov ax,ds" value [ax];

/* ecnet.c */
extern struct dosregs r;
word call(word ax);             /* INT 21h with r; r.ds = 0 means our data segment */
void put(const char *s);
void put_number(dword n);

/* i_cache.c */
const char *cache_open(const char *name);   /* 0 = cache_on is set, else what is wrong */
const char *cache_delete(const char *name, int force);  /* what to tell the user */
void cache_load(dword server);              /* the server's number, from HELLO */
word cache_foreign(dword server);           /* files that wait to be sent to another server */
word cache_recover(void);                   /* files that were closed but not completely sent */
extern dword cache_client, cache_boots;     /* the computer's number; 0 = none */
word cache_pages(void);

#endif
