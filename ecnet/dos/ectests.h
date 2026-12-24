/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Falk Ahlendorf
 *
 * ectests.h - what the test programs ECDTEST, ECWTEST and ECATEST share.  DETAIL is the type
 * of what check() shows if something is wrong, DETAIL_FORMAT how it is printed. */
#ifndef ECTESTS_H
#define ECTESTS_H
#include <dos.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef DETAIL
#define DETAIL        long
#define DETAIL_FORMAT "%ld"
#endif

#define TICKS (*(volatile unsigned __far *) MK_FP(0x40, 0x6C))  /* 18.2 per second */

static unsigned errors;

static void check(int ok, const char *what, DETAIL detail)
{
    if (!ok) {
        printf("*** WRONG: %s (" DETAIL_FORMAT ", error %d)\n", what, detail, _doserrno);
        if (++errors > 20)
            exit(1);
    }
    fflush(stdout);                     /* it is there even if the computer hangs later */
}

#endif
