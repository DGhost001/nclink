/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Falk Ahlendorf
 *
 * ecredir.h - between ecres.asm, ecredir.c and the loader ecnet.c */
#ifndef ECREDIR_H
#define ECREDIR_H
#include "ecnet.h"

#pragma pack(1)
struct regs {                   /* at the INT 2Fh, and what is returned */
    word ax, bx, cx, dx, si, di, es, ds;
    word param;                 /* the word on the stack above the return address */
    word cf;
};
struct entry {                  /* a DOS directory entry */
    byte  name[11];
    byte  attr;
    byte  unused[10];
    word  time, date, cluster;
    dword size;
};
#pragma pack()

extern struct ecnet_info info;
extern word              psp;
#pragma aux psp "_*"

#ifdef INIT
#define redir_init g_redir_init
#endif
void GATE redir_init(byte drive, byte __far *sda, byte __far *cds, byte __far * __far *sfts);

#endif
