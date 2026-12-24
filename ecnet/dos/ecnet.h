/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Falk Ahlendorf
 *
 * ecnet.h - what the resident part of ECNET.EXE, its loader and other programs share */
#ifndef ECNET_H
#define ECNET_H

/* INT 2Fh, AH = ECh, AL = one of these; AL returns the result.  Look for ECNET with EC_INFO
   first.  An AL that has not changed means that ECNET is busy in an interrupted call.
   All but EC_INFO and EC_STATE may use the disk: only call them when DOS could be called. */
#define EC_API     0xEC
#define EC_MAGIC   0x4345
#define EC_INFO    0        /* AL = FFh, BX = EC_MAGIC, ES:DI -> struct ecnet_info */
#define EC_UNLOAD  0x01     /* for ECNET /U; BX = 1: also if data is lost by it.  ES = its memory, or an EC_NOT_... */

/* BX = a DOS handle of the calling program, or EC_ALL.  AL = EC_CLEAN ... */
#define EC_STATE   0x12     /* has the server everything? */
#define EC_FLUSH   0x13     /* sends it in the background; ask with EC_STATE when it is done */
#define EC_WAIT    0x14     /* sends it and waits; EC_OFFLINE if there is no line */
#define EC_ALL     0xFFFF

#define EC_DISCARD 0x15     /* empties the cache, but for open and unsent files.  AL = 0, CX = pages left */
#define EC_HANGUP  0x16     /* until EC_CONNECT, or Retry after "not ready".  BX = 1: also with open files.
                               AL = 0 or an EC_NOT_... */
#define EC_CONNECT 0x17     /* dials, if there is no line; see ecnet_info.link.  AL = 0 */

#define EC_CLEAN   0        /* the server has it on its disk, and others see it */
#define EC_DIRTY   1        /* not yet */
#define EC_OFFLINE 2        /* not yet, and there is no line */
#define EC_ERROR   3        /* the server does not take it, CX = DOS error */
#define EC_HANDLE  4        /* not an open file on this drive */

#define EC_NOT_LAST 1       /* other programs have hooked the interrupts after ECNET */
#define EC_NOT_OPEN 2       /* files are open */
#define EC_NOT_SENT 3       /* data would be lost */

/* ecnet_info.link */
#define EC_CALLING    1
#define EC_CONNECTED  2
#define EC_NOLINE     3     /* waits before the next call */
#define EC_REDIAL     4
#define EC_LOGIN      5
#define EC_HUNGUP     6     /* by EC_HANGUP */

#pragma pack(1)
struct ecnet_info {
    unsigned char  version;         /* 3 */
    unsigned char  drive;           /* 0 = A */
    unsigned char  link;            /* EC_CONNECTED ... */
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
    unsigned char  dirty;           /* open files with changes that the server does not have */
    char           address[64];
};
#pragma pack()

#endif
