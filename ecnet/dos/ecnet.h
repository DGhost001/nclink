/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Falk Ahlendorf
 *
 * ecnet.h - what the resident part of ECNET.EXE, its loader and other programs share */
#ifndef ECNET_H
#define ECNET_H

/* INT 2Fh, AH = ECh.  AL = 0: AL = FFh, BX = 4345h ("EC"), ES:DI -> struct ecnet_info */
#define EC_API    0xEC
#define EC_MAGIC  0x4345
/* AL = 1, for ECNET /U; BX = 1: also if data is lost by it.  AL = 0: gone, ES = its memory; or
   1 other programs have hooked the interrupts, 2 files are open, 3 data was not sent yet */
#define EC_INFO   0
#define EC_UNLOAD 1

#pragma pack(1)
struct ecnet_info {
    unsigned char  version;         /* 2 */
    unsigned char  drive;           /* 0 = A */
    unsigned char  link;            /* link_state in eclink.h: 2 = connected */
    unsigned char  files;           /* open files */
    unsigned long  sent, received;  /* frames */
    unsigned short resent, bad, timeouts, overruns;
    unsigned short divisor;         /* 115200 / speed */
    unsigned char  flow, unused;    /* CTS is looked at */
    unsigned char  cache, unused2;  /* 0 = none, 1 = in use, 2 = off after a disk error */
    unsigned short pages;           /* in the cache */
    unsigned long  hits, misses;    /* pages from the cache and from the server */
    unsigned short unsent;          /* pages in the cache that the server does not have */
    unsigned short waiting;         /* files that are closed, but not completely sent */
    unsigned short failed;          /* files whose changes were lost */
    unsigned short conflicts;       /* files stored beside another version of the server */
    char           name[13];        /* the last of these; with a conflict its new name */
    unsigned char  unused3;
    char           address[64];
};
#pragma pack()

#endif
