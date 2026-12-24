/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Falk Ahlendorf
 *
 * ecatest.c - tests ECNET's interface for programs (ecnet.h), and shows its use.
 *   ECATEST N:\      with one computer; leaves API.DAT there
 *   ECATEST N:\ A    together with ECATEST N:\ B on another computer: sharing, locks, who sees what when */
#include <dos.h>
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ecnet.h"

#define TICKS (*(volatile unsigned __far *) MK_FP(0x40, 0x6C))

static unsigned errors;
static char     a[8192];
static char     n[80], drive[64];
static unsigned dos_error;              /* of ecnet() */

static void check(int ok, const char *what, long detail)
{
    if (!ok) {
        printf("*** WRONG: %s (%ld, error %d)\n", what, detail, _doserrno);
        errors++;
    }
    fflush(stdout);
}

/* one call of ECNET */
static unsigned ecnet(unsigned char function, unsigned bx)
{
    union REGS r;

    r.h.ah = EC_API;
    r.h.al = function;
    r.x.bx = bx;
    r.x.cx = 0;
    int86(0x2F, &r, &r);
    dos_error = r.x.cx;
    return r.h.al;
}

/* 0 = ECNET is not loaded */
static struct ecnet_info __far *info(void)
{
    union REGS   r;
    struct SREGS s;

    segread(&s);
    r.x.ax = EC_API << 8 | EC_INFO;
    r.x.bx = 0;
    int86x(0x2F, &r, &r, &s);
    return r.h.al == 0xFF && r.x.bx == EC_MAGIC ? MK_FP(s.es, r.x.di) : 0;
}

/* open and close only give a few codes; DOS keeps the real one */
static int real_error(void)
{
    struct DOSERROR e;

    return dosexterr(&e);
}

static const char *name(const char *file)
{
    sprintf(n, "%s%s", drive, file);
    return n;
}

static int make(const char *file)
{
    int f = -1;

    check(_dos_creat(name(file), 0, &f) == 0, "create", 0);
    return f;
}

static unsigned put(int f, long at, char c, unsigned count)
{
    unsigned x = 0, e;

    memset(a, c, count);
    lseek(f, at, SEEK_SET);
    e = _dos_write(f, a, count, &x);
    return e ? e : x != count;
}

/* the byte there, or -1 */
static int get(int f, long at)
{
    unsigned x = 0;
    char     c;

    lseek(f, at, SEEK_SET);
    return _dos_read(f, &c, 1, &x) || !x ? -1 : c;
}

static unsigned until(unsigned handle, unsigned wanted)
{
    unsigned t = TICKS, r;

    while ((r = ecnet(EC_STATE, handle)) != wanted && TICKS - t < 1500)
        ;
    return r;
}

static void stepped(unsigned char function, unsigned bx, unsigned char result);

static void one(void)
{
    struct ecnet_info __far *i = info();
    unsigned t, pages;
    int      f, g, l;

    check(i->version == 3 && i->drive == (drive[0] | 32) - 'a' && i->link == EC_CONNECTED, "info", i->link);
    check(ecnet(EC_WAIT, EC_ALL) == EC_CLEAN, "clean at the start", 0);
    check(ecnet(EC_STATE, 99) == EC_HANDLE, "no such handle", 0);
    check(ecnet(EC_STATE, 1) == EC_HANDLE, "a handle that is not on the drive", 0);
    check(_dos_creat("C:\\LOCAL.$$$", 0, &l) == 0, "local file", 0);
    check(ecnet(EC_FLUSH, l) == EC_HANDLE, "a local file", 0);
    _dos_close(l);
    remove("C:\\LOCAL.$$$");

    f = make("API.DAT");
    g = make("OTHER.DAT");
    check(!put(f, 0, 'a', 8000), "write", 0);
    check(!put(g, 0, 'o', 100), "write", 0);
    check(ecnet(EC_STATE, f) == EC_DIRTY, "dirty", 0);
    info();
    check(i->files == 2 && i->dirty == 2, "two dirty files", i->dirty);
    t = TICKS;
    check(ecnet(EC_FLUSH, f) == EC_DIRTY, "flush does not wait", 0);
    t = TICKS - t;
    check(t < 15, "flush took so many ticks", t);
    check(until(f, EC_CLEAN) == EC_CLEAN, "sent in the background", 0);
    check(ecnet(EC_STATE, g) == EC_DIRTY, "the other file is still dirty", 0);
    check(ecnet(EC_STATE, EC_ALL) == EC_DIRTY, "not everything is clean", 0);
    check(ecnet(EC_WAIT, EC_ALL) == EC_CLEAN, "wait for all", 0);
    check(ecnet(EC_STATE, g) == EC_CLEAN, "the other file", 0);
    _dos_close(g);
    printf("flush done\n");

    /* what is written while a flush is under way must not be lost */
    for (t = 0; t < 12; t++) {
        check(!put(f, t * 600L, 'b' + t, 700), "write", t);
        ecnet(EC_FLUSH, f);
        check(!put(f, t * 600L + 300, 'B' + t, 20), "write during the flush", t);
        if (t & 1)
            check(!put(f, 8000L + t * 50, 'B' + t, 50), "append during the flush", t);
    }
    ecnet(EC_FLUSH, f);
    check(_dos_close(f) == 0, "close during the flush", 0);
    check(ecnet(EC_STATE, EC_ALL) == EC_CLEAN, "clean after the close", 0);
    /* most of all between the COMMIT and its answer: a moment that is hit by trying */
    f = make("RACE.DAT");
    for (t = 0; t < 60; t++) {
        check(!put(f, t * 1024L, 'r', 10), "write", t);
        ecnet(EC_FLUSH, f);
        delay(t * 5);
        check(!put(f, t * 1024L + 512, 's', 512), "write during the COMMIT", t);
        if (t % 3 == 0) {
            check(until(f, EC_DIRTY) == EC_DIRTY, "dirty after a write", t);
            check(ecnet(EC_WAIT, f) == EC_CLEAN, "wait", t);
        }
    }
    check(_dos_close(f) == 0, "close", 0);
    printf("writing during a flush done\n");

    /* the cache */
    check(_dos_open(name("API.DAT"), O_RDONLY, &f) == 0, "open", 0);
    check(get(f, 3 * 600L + 305) == 'E' && get(f, 3 * 600L + 330) == 'e' && get(f, 8570) == 'M', "contents", get(f, 8570));
    _dos_close(f);
    info();
    pages = i->pages;
    f = make("OTHER.DAT");
    put(f, 0, 'x', 3000);
    check(ecnet(EC_DISCARD, 0) == 0, "discard", 0);
    info();
    check(i->cache != 1 || i->pages < pages && i->pages == dos_error && i->pages >= 5, "pages after it", i->pages);
    check(get(f, 2999) == 'x', "an unsent page stays", 0);
    printf("discard done\n");

    /* a call in a call */
    check(ecnet(EC_WAIT, f) == EC_CLEAN, "sent", 0);
    stepped(EC_STATE, f, EC_CLEAN);
    stepped(0x7F, 0x4321, 0x7F);                /* not known: goes on to other programs */
    put(f, 0, 'x', 1);
    printf("a call in a call done\n");

    /* hanging up */
    check(ecnet(EC_HANGUP, 0) == EC_NOT_OPEN, "hang up with an open file", 0);
    check(ecnet(EC_HANGUP, 1) == 0, "hang up all the same", 0);
    info();
    check(i->link == EC_HUNGUP, "hung up", i->link);
    check(ecnet(EC_STATE, f) == EC_OFFLINE, "dirty and offline", 0);
    check(ecnet(EC_WAIT, f) == EC_OFFLINE, "waiting without a line", 0);
    for (t = TICKS; TICKS - t < 200;)
        ;
    info();
    check(i->link == EC_HUNGUP, "does not dial again by itself", i->link);
    ecnet(EC_CONNECT, 0);
    for (t = TICKS; info() && i->link != EC_CONNECTED && TICKS - t < 1500;)
        ;
    check(i->link == EC_CONNECTED, "connected again", i->link);
    check(until(f, EC_CLEAN) == EC_CLEAN, "the flush goes on", 0);
    check(_dos_close(f) == 0, "close", 0);
    check(ecnet(EC_HANGUP, 0) == 0, "hang up", 0);
    ecnet(EC_CONNECT, 0);               /* at once: while it is still hanging up */
    for (t = TICKS; info() && i->link != EC_CONNECTED && TICKS - t < 1500;)
        ;
    check(i->link == EC_CONNECTED, "connected once more", i->link);
    check(_dos_open(name("OTHER.DAT"), O_RDONLY, &f) == 0 && get(f, 2999) == 'x', "read after it", 0);
    _dos_close(f);
    printf("hanging up done\n");
}

/* ---- A second call between any two instructions of the first one where an interrupt could
   come, as from the timer: the processor's single step mode makes it. */
static unsigned inner;                  /* how many were answered */

extern unsigned char ask_info(void);
#pragma aux ask_info = "mov ax,0EC00h" "xor bx,bx" "int 2Fh" value [al] modify [ax bx cx dx si di es];

static void __interrupt __far step(union INTPACK r)
{
    if (r.w.flags & 0x200)
        inner += ask_info() == 0xFF;
}

static void stepped(unsigned char function, unsigned bx, unsigned char result)
{
    void (__interrupt __far *old)() = _dos_getvect(1);
    void __far *ecnet_ = _dos_getvect(0x2F);
    unsigned    a = EC_API << 8 | function, b = bx, c = 0x1234, d = 0x5678;

    inner = 0;
    _dos_setvect(1, step);
    _asm {
        mov  ax,a
        mov  bx,b
        mov  cx,c
        mov  dx,d
        push bp
        pushf
        pop  si
        or   si,100h
        push si
        popf
        pushf
        call dword ptr ecnet_
        pushf
        pop  si
        and  si,0FEFFh
        push si
        popf
        pop  bp
        mov  a,ax
        mov  b,bx
        mov  c,cx
        mov  d,dx
    }
    _dos_setvect(1, old);
    check((a & 255) == result && a >> 8 == EC_API, "stepped: AX", a);
    check(b == bx && d == 0x5678, "stepped: BX, DX", b);
    check(inner > 10, "stepped: calls in between", inner);
}

/* ---- two computers.  A step is over when there is a file for it. */
static void done(int step)
{
    char s[14];
    int  f;

    sprintf(s, "STEP%d.%s", step, errors ? "X" : "OK");
    f = make(s);
    _dos_close(f);
}

static void wait_for(int step)
{
    char          s[14];
    struct find_t d;
    unsigned      t = TICKS;

    sprintf(s, "STEP%d.*", step);
    while (_dos_findfirst(name(s), 0, &d)) {
        if (TICKS - t > 4000) {
            printf("*** WRONG: step %d of the other computer did not come\n", step);
            exit(1);
        }
        delay(300);
    }
}

static void both(char who)
{
    int      f, g;
    unsigned x, t;

    if (who == 'A') {
        f = make("SHARED.DAT");
        put(f, 0, '1', 3000);
        _dos_close(f);
        done(1);
        wait_for(2);                    /* B has it open for reading */
        check(_dos_open(name("SHARED.DAT"), O_RDWR | SH_DENYNO, &f) == 0, "open shared", 0);
        check(lock(f, 1000, 100) == 0, "lock", 0);
        check(!put(f, 1000, '2', 100) && !put(f, 2500, '2', 1), "write", 0);
        done(3);
        wait_for(4);                    /* B has tried */
        check(ecnet(EC_WAIT, f) == EC_CLEAN, "flush", 0);
        done(5);
        wait_for(6);                    /* B has seen it, but not the locked part */
        check(!put(f, 1050, '3', 10), "write", 0);
        check(unlock(f, 1000, 100) == 0, "unlock", 0);
        done(7);
        wait_for(8);                    /* B has written there */
        check(get(f, 1050) == '4' && get(f, 1049) == '2' && get(f, 1051) == '3', "what B has written", get(f, 1050));
        _dos_close(f);
        done(9);
        wait_for(10);                   /* B has it for itself */
        check(_dos_open(name("SHARED.DAT"), O_RDONLY | SH_DENYNO, &f) != 0 && real_error() == 32, "open what B does not share", 0);
        check(remove(name("SHARED.DAT")) != 0, "delete what is open", 0);
        done(11);
        wait_for(12);
        check(_dos_open(name("SHARED.DAT"), O_RDONLY | SH_DENYNO, &f) == 0 && get(f, 0) == '5', "after B has closed it", 0);
        _dos_close(f);
    } else {
        wait_for(1);
        check(_dos_open(name("SHARED.DAT"), O_RDWR | SH_DENYNO, &f) == 0, "open shared", 0);
        check(get(f, 1000) == '1' && get(f, 2500) == '1', "first contents", 0);
        done(2);
        wait_for(3);                    /* A has locked and written, but not flushed */
        check(get(f, 2500) == '1', "changes are not visible yet", get(f, 2500));
        check(lock(f, 1050, 1) != 0 && _doserrno == 33, "lock what A has locked", 0);
        check(lock(f, 1100, 1) == 0 && unlock(f, 1100, 1) == 0, "lock beside it", 0);
        check(put(f, 1099, 'x', 1) != 0, "write where A has locked", 0);
        done(4);
        wait_for(5);                    /* flushed */
        check(get(f, 2500) == '2', "visible after the flush", get(f, 2500));
        done(6);
        for (t = TICKS; (x = lock(f, 1050, 1)) != 0 && TICKS - t < 1500;)
            ;
        check(!x, "lock after A", 0);
        check(get(f, 1050) == '3', "what A wrote before the unlock", get(f, 1050));
        check(!put(f, 1050, '4', 1), "write", 0);
        check(unlock(f, 1050, 1) == 0, "unlock", 0);
        done(8);
        _dos_close(f);
        wait_for(9);
        check(_dos_open(name("SHARED.DAT"), O_RDWR | SH_DENYRW, &g) == 0, "open for this one alone", 0);
        done(10);
        wait_for(11);
        check(!put(g, 0, '5', 1), "write", 0);
        _dos_close(g);
        done(12);
    }
}

int main(int argc, const char **argv)
{
    if (argc < 2)
        return 2;
    if (!info()) {
        printf("ECNET is not loaded.\n");
        return 1;
    }
    strcpy(drive, argv[1]);
    if (argc > 2)
        both(argv[2][0] & 0xDF);
    else
        one();
    printf(errors ? "%u errors\n" : "All right.\n", errors);
    return errors != 0;
}
