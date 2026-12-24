/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Falk Ahlendorf
 *
 * ecnet.h - what the resident part of ECNET.EXE, its loader and other programs share */
#ifndef ECNET_H
#define ECNET_H

/* INT 2Fh, AH = ECh.  AL = 0: AL = FFh, BX = 4345h ("EC"), ES:DI -> struct ecnet_info */
#define EC_API    0xEC
#define EC_MAGIC  0x4345
/* AL = 1, for ECNET /U: AL = 0: gone, ES = its memory; or 1 other programs
   have hooked the interrupts, 2 files are open */
#define EC_INFO   0
#define EC_UNLOAD 1

#pragma pack(1)
struct ecnet_info {
    unsigned char  version;         /* 1 */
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
    char           address[64];
};
#pragma pack()

#endif
