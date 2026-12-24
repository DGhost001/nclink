/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Falk Ahlendorf
 *
 * ecdtest.c - tests the network drive: ECDTEST N: C:\REF compares it with a
 * copy of the served folder, by all the ways DOS has to read. */
#include <direct.h>
#include <dos.h>
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef unsigned char byte;

static unsigned errors, files, dirs;
static char     a[24576], b[24576];
static char    *drive, *ref;

static void check(int ok, const char *what, const char *name)
{
    if (!ok) {
        printf("*** WRONG: %s: %s (error %d)\n", what, name, _doserrno);
        errors++;
    }
}

/* random pieces from random places, then once from start to end */
static void compare(const char *n, const char *r, unsigned long size)
{
    int      f, g;
    unsigned i, want, x, y;
    long     at;

    check(_dos_open(n, O_RDONLY, &f) == 0, "open", n);
    if (_dos_open(r, O_RDONLY, &g)) {
        check(0, "no such file in the copy", r);
        return;
    }
    check(filelength(f) == size && filelength(g) == size, "size", n);
    for (i = 0; i < 12; i++) {
        at   = size ? ((unsigned long) rand() << 15 | rand()) % (size + 20) : 0;
        want = i & 1 ? rand() % 100 : rand() % 5000;
        if (i == 5)
            at = size > 512 ? 512 : 0;
        lseek(f, at, SEEK_SET);
        lseek(g, at, SEEK_SET);
        x = y = 9999;
        memset(a, 1, 5100);
        memset(b, 1, 5100);
        check(_dos_read(f, a, want, &x) == 0, "read", n);
        _dos_read(g, b, want, &y);
        check(x == y && !memcmp(a, b, 5100), "contents of a piece", n);
        check(tell(f) == at + x, "position", n);
    }
    at = -(long) (size < 700 ? size : 700);
    check(lseek(f, at, SEEK_END) == size + at, "seek from the end", n);
    lseek(g, at, SEEK_END);
    _dos_read(f, a, 1000, &x);
    _dos_read(g, b, 1000, &y);
    check(x == -at && x == y && !memcmp(a, b, x), "the end", n);
    lseek(f, 0, SEEK_SET);
    lseek(g, 0, SEEK_SET);
    do {
        want = 1 + rand() % (sizeof(a) - 1);
        check(_dos_read(f, a, want, &x) == 0, "read", n);
        _dos_read(g, b, want, &y);
        check(x == y && !memcmp(a, b, x), "contents", n);
    } while (x == want && y == want);
    _dos_close(f);
    _dos_close(g);
}

/* walks both trees; the listing of the network drive goes to standard output */
static void walk(const char *n, const char *r)
{
    struct find_t x, y;
    char          p[80], q[80];
    unsigned      e, count = 0, other = 0, attr;

    dirs++;
    sprintf(p, "%s\\*.*", n);
    for (e = _dos_findfirst(p, _A_SUBDIR | _A_HIDDEN | _A_SYSTEM, &x); !e; e = _dos_findnext(&x)) {
        if (x.name[0] == '.')
            continue;
        count++;
        printf("= %s\\%s %02X %lu %04X %04X\n", n + 2, x.name, x.attrib, x.size, x.wr_date, x.wr_time);
        sprintf(p, "%s\\%s", n, x.name);
        sprintf(q, "%s\\%s", r, x.name);
        check(_dos_getfileattr(p, &attr) == 0 && attr == x.attrib, "attributes", p);
        check(_dos_findfirst(p, 0x16, &y) == 0 && y.size == x.size && y.attrib == x.attrib && y.wr_time == x.wr_time
              && y.wr_date == x.wr_date && !strcmp(x.name, y.name), "found by its name", p);
        check(_dos_findnext(&y) != 0, "found only once", p);
        if (x.attrib & _A_SUBDIR)
            walk(p, q);
        else {
            files++;
            compare(p, q, x.size);
        }
    }
    check(e == 18, "end of the directory", n);
    sprintf(q, "%s\\*.*", r);
    for (e = _dos_findfirst(q, _A_SUBDIR | _A_HIDDEN | _A_SYSTEM, &x); !e; e = _dos_findnext(&x))
        other += x.name[0] != '.';
    check(count == other, "number of files", n);
}

/* the old way, 128 bytes at a time */
static void fcb(const char *name83, const char *copy, const char *directory)
{
    static byte   block[44];
    union REGS    r;
    struct SREGS  s;
    unsigned      n = 0, y;
    char          old[80];
    int           g;

    segread(&s);
    getcwd(old, sizeof(old));
    _dos_setdrive(drive[0] - 'A' + 1, &y);
    check(chdir(directory) == 0, "chdir", directory);
    memset(block, 0, sizeof(block));
    block[0] = drive[0] - 'A' + 1;
    memcpy(block + 1, name83, 11);
    r.h.ah = 0x0F;
    r.x.dx = (unsigned) block;
    intdosx(&r, &r, &s);
    check(r.h.al == 0, "FCB open", name83);
    r.h.ah = 0x1A;
    r.x.dx = (unsigned) a;
    intdosx(&r, &r, &s);
    _dos_open(copy, O_RDONLY, &g);
    for (;;) {
        r.h.ah = 0x14;
        r.x.dx = (unsigned) block;
        intdosx(&r, &r, &s);
        if (r.h.al == 1)
            break;
        memset(b, 0, 128);
        _dos_read(g, b, 128, &y);
        if ((r.h.al != 0 && r.h.al != 3) || memcmp(a, b, 128)) {
            check(0, "FCB read", name83);
            break;
        }
        n++;
        if (r.h.al == 3)
            break;
    }
    check(n == (filelength(g) + 127) / 128, "FCB: number of records", name83);
    _dos_close(g);
    r.h.ah = 0x10;
    r.x.dx = (unsigned) block;
    intdosx(&r, &r, &s);
    check(r.h.al == 0, "FCB close", name83);
    check(chdir("\\") == 0, "chdir", "\\");
    _dos_setdrive(old[0] - 'A' + 1, &y);
}

static void refused(void)
{
    char     p[80];
    int      f, g;
    unsigned n;
    struct find_t x;

    sprintf(p, "%s\\NEW.TXT", drive);
    check(_dos_creatnew(p, 0, &f) == 5, "create must be refused", p);
    check(_dos_creat(p, 0, &f) == 5, "create must be refused", p);
    check(_dos_open(p, O_RDONLY, &f) == 2, "missing file", p);
    check(_dos_open(p, O_RDWR, &f) == 2, "missing file", p);
    check(_dos_findfirst(p, 0, &x) == 18, "missing file, search", p);
    sprintf(p, "%s\\NODIR\\NEW.TXT", drive);
    check(_dos_open(p, O_RDONLY, &f) == 3, "missing directory", p);
    check(_dos_findfirst(p, 0, &x) == 3, "missing directory, search", p);
    sprintf(p, "%s\\NODIR", drive);
    check(chdir(p) != 0, "chdir to a missing directory", p);
    check(mkdir(p) != 0, "mkdir must be refused", p);
    sprintf(p, "%s\\SUB", drive);
    check(rmdir(p) != 0, "rmdir must be refused", p);
    sprintf(p, "%s\\HELLO.TXT", drive);
    check(chdir(p) != 0, "chdir to a file", p);
    check(_dos_open(p, O_RDWR, &f) == 5, "writing must be refused", p);
    check(_dos_setfileattr(p, 1) == 5, "attributes must be refused", p);
    check(remove(p) != 0, "deleting must be refused", p);
    sprintf(b, "%s\\X.TXT", drive);
    check(rename(p, b) != 0, "renaming must be refused", p);
    check(_dos_open(p, O_RDONLY, &f) == 0, "open", p);
    g = dup(f);
    check(_dos_read(f, a, 3, &n) == 0 && n == 3, "read", p);
    _dos_close(f);
    check(_dos_read(g, a, 3, &n) == 0 && n == 3 && !memcmp(a, "lo ", 3), "a second handle after closing the first", p);
    check(_dos_write(g, a, 3, &n) != 0 || n == 0, "writing must be refused", p);
    _dos_close(g);
}

int main(int argc, char **argv)
{
    struct diskfree_t d;
    struct find_t     x;
    char              p[80];
    unsigned          t, n, free_;
    int               f;
    unsigned long     total = 0;

    if (argc > 1 && !stricmp(argv[1], "/M")) {       /* the largest free block of memory */
        _dos_allocmem(0xFFFF, &free_);
        printf("free %u\n", free_);
        return 0;
    }
    if (argc > 1 && !stricmp(argv[1], "/X")) {       /* started from the network drive */
        printf("running %s\n", argv[0]);
        return 77;
    }
    if (argc > 2 && !stricmp(argv[1], "/W")) {      /* reads a file that grows, until 4 bytes were added */
        if (_dos_open(argv[2], O_RDONLY, &f)) {
            printf("*** WRONG: open %s\n", argv[2]);
            return 1;
        }
        do                                          /* the end of the file */
            _dos_read(f, a, 100, &n);
        while (n);
        total = tell(f);
        t = *(volatile unsigned __far *) MK_FP(0x40, 0x6C);
        while (tell(f) < total + 4 && *(volatile unsigned __far *) MK_FP(0x40, 0x6C) - t < 1800)
            if (_dos_read(f, a, 100, &n) == 0 && n)
                printf("grown by %.*s\n", n, a);
        printf("now %lu\n", (unsigned long) tell(f));
        _dos_close(f);
        return 0;
    }
    drive = argv[1];
    ref   = argv[2];
    walk(drive, ref);
    printf("%u files, %u directories\n", files, dirs);
    refused();
    printf("refusals done\n");
    sprintf(p, "%s\\SUB\\DATA.BIN", ref);
    fcb("DATA    BIN", p, "\\SUB");
    printf("FCB done\n");
    sprintf(p, "%s\\*.*", drive);
    check(_dos_findfirst(p, _A_VOLID, &x) == 0 && x.attrib == _A_VOLID, "label", p);
    printf("label %s\n", x.name);
    check(_dos_getdiskfree(drive[0] - 'A' + 1, &d) == 0, "disk space", drive);
    printf("space %u %u %u %u\n", d.sectors_per_cluster, d.avail_clusters, d.bytes_per_sector, d.total_clusters);
    sprintf(p, "%s\\SUB\\ECDTEST.EXE", drive);
    fflush(stdout);
    check(spawnl(P_WAIT, p, p, "/X", NULL) == 77, "run a program", p);
    sprintf(p, "%s\\BIG.BIN", drive);
    if (_dos_open(p, O_RDONLY, &f) == 0) {
        t = *(volatile unsigned __far *) MK_FP(0x40, 0x6C);
        while (_dos_read(f, a, sizeof(a), &n) == 0 && n)
            total += n;
        t = *(volatile unsigned __far *) MK_FP(0x40, 0x6C) - t;
        _dos_close(f);
        printf("speed %lu bytes/s\n", total * 182 / 10 / (t ? t : 1));
    }
    printf(errors ? "%u errors\n" : "All right.\n", errors);
    return errors != 0;
}
