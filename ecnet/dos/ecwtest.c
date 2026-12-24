/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Falk Ahlendorf
 *
 * ecwtest.c - tests writing on the network drive: ECWTEST N:\W C:\W [seed [parts]] does the same
 * in two new directories, on the network and on a local disk, and compares all the time.
 * Parts: n names, handles, locks, FCBs; s small, m middle, l large file.
 *   /R N: C:\W   only compares the files of both directories
 *   /L FILE n    counts up n times in a file that other computers count up, too
 *   /B FILE n    writes n KB, with the times; /T FILE: writes, then hangs with the file open
 *   /E FILE      changes three places in it
 *   /F FILE n    writes a file of n KB with contents that the host can check
 *   /K FILE      locks 256 places in it, writes, and waits while the server is started anew */
#include <direct.h>
#include <dos.h>
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

typedef unsigned char byte;
#define TICKS (*(volatile unsigned __far *) MK_FP(0x40, 0x6C))

static unsigned errors;
static char     a[16384], b[16384];
static char     n[80], l[80];

static void check(int ok, const char *what, long detail)
{
    if (!ok) {
        printf("*** WRONG: %s (%ld, error %d)\n", what, detail, _doserrno);
        if (++errors > 20)
            exit(1);
    }
}

static unsigned long rnd(unsigned long below)
{
    return ((unsigned long) rand() << 15 | rand()) % below;
}

static void fill(char *p, unsigned count)
{
    while (count--)
        *p++ = rand() >> 3;
}

static void names(const char **argv, const char *file)
{
    sprintf(n, "%s\\%s", argv[1], file);
    sprintf(l, "%s\\%s", argv[2], file);
}

static void open_both(int mode, int *f, int *g)
{
    check(_dos_open(n, mode, f) == 0, "open", 0);
    check(_dos_open(l, mode, g) == 0, "open the local one", 0);
}

static void same_files(void)
{
    int           f, g;
    unsigned      x, y;
    unsigned long at = 0;

    open_both(O_RDONLY, &f, &g);
    check(filelength(f) == filelength(g), "length of the file", filelength(f) - filelength(g));
    do {
        x = y = 9999;
        check(_dos_read(f, a, sizeof(a), &x) == 0, "read", at);
        _dos_read(g, b, sizeof(b), &y);
        if (x != y || memcmp(a, b, x)) {
            check(0, n, at);
            break;
        }
        at += x;
    } while (x);
    _dos_close(f);
    _dos_close(g);
}

/* DOS leaves what was on the disk between the old end and a new one; the server has zeros there */
static void zeros(int g, long to)
{
    static const char none[512];
    long     at = lseek(g, 0, SEEK_END);
    unsigned x;

    for (; at < to; at += x)
        if (_dos_write(g, none, to - at > 512 ? 512 : (unsigned) (to - at), &x) || !x)
            break;
    lseek(g, to, SEEK_SET);
}

/* anything that can be done with an open file */
static void edits(unsigned rounds, unsigned long max)
{
    int      f, g;
    unsigned i, count, x, y;
    long     at;
    unsigned what;

    open_both(O_RDWR, &f, &g);
    for (i = 0; i < rounds; i++) {
        what = rnd(100);
        at   = rnd(max);
        if (what < 5)
            at = filelength(g);
        lseek(f, at, SEEK_SET);
        lseek(g, at, SEEK_SET);
        count = what & 1 ? rnd(80) + 1 : rnd(6000) + 1;
        if (what < 50) {
            fill(a, count);
            zeros(g, at);
            check(_dos_write(f, a, count, &x) == 0 && x == count, "write", at);
            _dos_write(g, a, count, &y);
            if (what < 20) {                    /* a few small ones behind it */
                for (y = 0; y < 5; y++) {
                    _dos_write(f, a + y * 7, 7, &x);
                    _dos_write(g, a + y * 7, 7, &x);
                }
            }
        } else if (what < 85) {
            memset(a, 1, count);
            memset(b, 1, count);
            check(_dos_read(f, a, count, &x) == 0, "read", at);
            _dos_read(g, b, count, &y);
            check(x == y && !memcmp(a, b, count), "contents of a piece", at);
        } else if (what < 91) {
            check(_dos_write(f, a, 0, &x) == 0, "truncate", at);
            zeros(g, at);
            _dos_write(g, a, 0, &x);
        } else if (what < 95) {
            check(_dos_commit(f) == 0, "flush", at);
        } else {
            check(_dos_close(f) == 0, "close", at);
            _dos_close(g);
            same_files();
            open_both(O_RDWR, &f, &g);
        }
        check(filelength(f) == filelength(g), "length", filelength(f) - filelength(g));
    }
    check(_dos_close(f) == 0, "close", 0);
    _dos_close(g);
    same_files();
}

/* files, directories, attributes and times; the same on both, errors too */
static void both(const char *what, unsigned x, unsigned y)
{
    if (x != y)
        printf("network %u, local %u: ", x, y);
    check(x == y, what, x);
}

static void trees(const char **argv)
{
    int      f, g;
    unsigned x, y, d1, t1;
    char     p[80], q[80];
    struct find_t s;

    names(argv, "NEW.TXT");
    both("create", _dos_creatnew(n, 0, &f), _dos_creatnew(l, 0, &g));
    _dos_write(f, "hello", 5, &x);
    _dos_write(g, "hello", 5, &x);
    both("close", _dos_close(f), _dos_close(g));
    both("create again", _dos_creatnew(n, 0, &f), _dos_creatnew(l, 0, &g));
    open_both(O_RDWR, &f, &g);
    both("set the time", _dos_setftime(f, 0x1234, 0x5678), _dos_setftime(g, 0x1234, 0x5678));
    _dos_close(f);
    _dos_close(g);
    _dos_open(n, O_RDONLY, &f);
    _dos_getftime(f, &d1, &t1);
    _dos_close(f);
    check(d1 == 0x1234 && t1 == 0x5678, "time", d1);
    both("write to a file open for reading", (_dos_open(n, O_RDONLY, &f), _dos_write(f, a, 1, &x)),
         (_dos_open(l, O_RDONLY, &g), _dos_write(g, a, 1, &y)));
    _dos_close(f);
    _dos_close(g);
    both("read from a file open for writing", (_dos_open(n, O_WRONLY, &f), _dos_read(f, a, 1, &x)),
         (_dos_open(l, O_WRONLY, &g), _dos_read(g, a, 1, &y)));
    lseek(f, 3, SEEK_SET);
    lseek(g, 3, SEEK_SET);
    _dos_write(f, "P!", 2, &x);
    _dos_write(g, "P!", 2, &x);
    _dos_close(f);
    _dos_close(g);
    same_files();
    both("read-only", _dos_setfileattr(n, 1), _dos_setfileattr(l, 1));
    both("write to a read-only file", _dos_open(n, O_RDWR, &f), _dos_open(l, O_RDWR, &g));
    both("empty a read-only file", _dos_creat(n, 0, &f), _dos_creat(l, 0, &g));
    both("delete a read-only file", (remove(n), _doserrno), (remove(l), _doserrno));
    _dos_getfileattr(n, &x);
    _dos_getfileattr(l, &y);
    both("attributes", x, y);
    both("hidden", _dos_setfileattr(n, 0x22), _dos_setfileattr(l, 0x22));
    _dos_getfileattr(n, &x);
    both("attributes", x, 0x22);
    _dos_setfileattr(n, 0x20);
    _dos_setfileattr(l, 0x20);

    names(argv, "DIR");
    both("mkdir", mkdir(n), mkdir(l));
    both("mkdir again", (mkdir(n), _doserrno), (mkdir(l), _doserrno));
    names(argv, "NEW.TXT");
    strcpy(p, n);
    strcpy(q, l);
    names(argv, "DIR\\MOVED.DAT");
    both("rename", rename(p, n), rename(q, l));
    both("rename what is not there", (rename(p, n), _doserrno), (rename(q, l), _doserrno));
    same_files();
    names(argv, "DIR");
    both("rmdir with a file in it", (rmdir(n), _doserrno), (rmdir(l), _doserrno));
    names(argv, "DIR\\MOVED.DAT");
    both("delete", remove(n), remove(l));
    both("delete again", (remove(n), _doserrno), (remove(l), _doserrno));
    both("search", _dos_findfirst(n, 0, &s), _dos_findfirst(l, 0, &s));
    names(argv, "DIR");
    both("rmdir", rmdir(n), rmdir(l));
    both("rmdir again", (rmdir(n), _doserrno), (rmdir(l), _doserrno));
    names(argv, "NODIR\\X");
    both("create without a directory", _dos_creat(n, 0, &f), _dos_creat(l, 0, &g));

    names(argv, "EMPTY.TXT");
    _dos_creat(n, 0, &f);
    _dos_creat(l, 0, &g);
    both("close an empty file", _dos_close(f), _dos_close(g));
    same_files();
}

static void two_handles(const char **argv)
{
    int      f, g, h;
    unsigned x;

    names(argv, "TWO.DAT");
    _dos_creat(l, 0, &g);
    _dos_write(g, "xAAxx", 5, &x);
    _dos_close(g);
    _dos_creat(n, 0, &f);
    _dos_write(f, "xxxxx", 5, &x);
    _dos_close(f);
    _dos_open(n, O_RDWR, &f);
    _dos_open(n, O_RDONLY, &h);
    check(_dos_read(h, a, 5, &x) == 0 && x == 5, "second handle", x);
    lseek(f, 1, SEEK_SET);
    _dos_write(f, "AA", 2, &x);
    lseek(h, 0, SEEK_SET);
    check(_dos_read(h, a, 5, &x) == 0 && x == 5 && !memcmp(a, "xAAxx", 5), "second handle sees the change", a[1]);
    g = dup(f);
    _dos_close(f);
    lseek(g, 5, SEEK_SET);
    _dos_write(g, "end", 3, &x);
    lseek(g, 0, SEEK_SET);
    check(_dos_read(g, a, 100, &x) == 0 && x == 8 && !memcmp(a, "xAAxxend", 8), "dup", x);
    lseek(g, 5, SEEK_SET);
    _dos_write(g, a, 0, &x);
    _dos_close(g);
    _dos_close(h);
    same_files();
}

/* the old way */
static void fcb(const char **argv)
{
    static byte   block[44];
    union REGS    r;
    struct SREGS  s;
    unsigned      i, k, y;
    char          old[80];
    static const byte functions[] = { 0x16, 0x15, 0x15, 0x15, 0x10 };

    segread(&s);
    getcwd(old, sizeof(old));
    for (k = 1; k <= 2; k++) {
        _dos_setdrive(argv[k][0] - 'A' + 1, &y);
        chdir(argv[k]);
        memset(block, 0, sizeof(block));
        memcpy(block + 1, "FCB     DAT", 11);
        r.h.ah = 0x1A;
        r.x.dx = (unsigned) a;
        intdosx(&r, &r, &s);
        for (i = 0; i < sizeof(functions); i++) {
            memset(a, '0' + i, 128);
            r.h.ah = functions[i];
            r.x.dx = (unsigned) block;
            intdosx(&r, &r, &s);
            check(r.h.al == 0, "FCB function", functions[i] << 8 | r.h.al);
        }
        chdir("\\");
    }
    _dos_setdrive(old[0] - 'A' + 1, &y);
    names(argv, "FCB.DAT");
    same_files();
}

static void locks(const char **argv)
{
    int      f, g;
    unsigned x;

    names(argv, "LOCK.DAT");
    f = _dos_creat(n, 0, &f) ? -1 : f;
    memset(a, 'L', 3000);
    _dos_write(f, a, 3000, &x);
    _dos_close(f);
    check(_dos_open(n, O_RDWR | SH_DENYNO, &f) == 0, "open shared", 0);
    check(_dos_open(n, O_RDWR | SH_DENYNO, &g) == 0, "open shared again", 0);
    check(lock(f, 1000, 70) == 0, "lock", 0);
    check(lock(g, 1069, 5) != 0, "locked by another handle", 0);
    lseek(g, 1010, SEEK_SET);
    x = 0;
    check(_dos_write(g, "no", 2, &x) != 0, "write to a locked part", x);
    lseek(g, 1070, SEEK_SET);
    check(_dos_write(g, "yes", 3, &x) == 0 && x == 3, "write beside a locked part", x);
    lseek(f, 1000, SEEK_SET);
    check(_dos_write(f, "mine", 4, &x) == 0, "write to the own part", 0);
    check(unlock(f, 1000, 70) == 0, "unlock", 0);
    check(unlock(f, 1000, 70) != 0, "unlock again", 0);
    lseek(g, 1000, SEEK_SET);
    check(_dos_read(g, a, 80, &x) == 0 && !memcmp(a, "mineLL", 6) && !memcmp(a + 70, "yesLL", 5), "after the unlock", a[0]);
    _dos_close(f);
    _dos_close(g);
    remove(n);
}

int main(int argc, const char **argv)
{
    int           f, g;
    unsigned      x, t, k, kb;
    unsigned long i;
    struct find_t s;
    const char   *parts = "nsml";

    if (argc > 1 && argv[1][0] == '/') {
        if (argc > 3 && (argv[1][1] == 'B' || argv[1][1] == 'F')) {
            kb = atoi(argv[3]);
            for (k = 0; k < sizeof(a); k++)
                a[k] = k * 7 + (k >> 8);
            t = TICKS;
            x = _dos_creat(argv[2], 0, &f);
            for (i = 0; !x && i < kb; i++) {
                *(unsigned *) a = i;
                x = _dos_write(f, a, 1024, &k);
                if (k != 1024)
                    x = 99;
            }
            if (x) {
                printf("write: error %u after %lu KB\n", x, i);
                _dos_close(f);
                return 1;
            }
            k = TICKS - t;
            x = _dos_close(f);
            t = TICKS - t;
            printf("%u KB written after %u ticks, closed after %u: %lu bytes/s, result %u\n", kb, k, t,
                   (unsigned long) kb * 18637 / (t ? t : 1), x);
            return x;
        }
        if (argc > 2 && argv[1][1] == 'E') {
            check(_dos_open(argv[2], O_RDWR, &f) == 0, "open", 0);
            memset(a, 'E', 4000);
            lseek(f, 100, SEEK_SET);
            check(_dos_write(f, "EDIT1", 5, &x) == 0, "write", 100);
            lseek(f, 5000, SEEK_SET);
            check(_dos_write(f, a, 4000, &x) == 0, "write", 5000);
            lseek(f, 0, SEEK_END);
            check(_dos_write(f, "at the end", 10, &x) == 0, "write", -1);
            x = _dos_close(f);
            printf("edited, result %u\n", x);
            return x;
        }
        if (argc > 2 && argv[1][1] == 'K') {
            check(_dos_open(argv[2], O_RDWR | SH_DENYNO, &f) == 0, "open", 0);
            for (i = 0; i < 256; i++)
                check(lock(f, i * 2, 1) == 0, "lock", i);
            check(_dos_write(f, a, 512, &x) == 0, "write", 0);
            for (t = TICKS; TICKS - t < 400;)
                ;
            x = _dos_close(f);
            printf("locked, result %u\n", x);
            return x;
        }
        if (argc > 2 && argv[1][1] == 'T') {
            _dos_creat(argv[2], 0, &f);
            for (i = 0; i < 20; i++)
                _dos_write(f, a, 1000, &x);
            printf("open\n");
            fflush(stdout);
            for (;;)
                ;
        }
        if (argc > 3 && argv[1][1] == 'L') {
            t = TICKS;
            srand(t);
            for (i = 0; i < atoi(argv[3]); i++) {
                if (_dos_open(argv[2], O_RDWR | SH_DENYNO, &f) || (i & 1) && _dos_close(f) + _dos_open(argv[2], O_RDWR | SH_DENYNO, &f)) {
                    printf("*** WRONG: open, error %d\n", _doserrno);
                    return 1;
                }
                for (k = 0; k < 5; k++) {
                    while (lock(f, 0, 6))
                        ;
                    lseek(f, 0, SEEK_SET);
                    _dos_read(f, a, 6, &x);
                    a[6] = 0;
                    sprintf(b, "%06lu", atol(a) + 1);
                    lseek(f, 0, SEEK_SET);
                    if (_dos_write(f, b, 6, &x) || unlock(f, 0, 6))
                        printf("*** WRONG: write or unlock, error %d\n", _doserrno);
                }
                _dos_close(f);
            }
            printf("counted %lu times\n", i * 5);
            return 0;
        }
        if (argc > 3 && argv[1][1] == 'R') {
            argv++;
            names(argv, "*.*");
            for (x = _dos_findfirst(l, 0, &s); !x; x = _dos_findnext(&s)) {
                names(argv, s.name);
                same_files();
            }
            printf(errors ? "%u errors\n" : "The same.\n", errors);
            return errors != 0;
        }
        return 2;
    }
    if (argc > 3)
        srand(atoi(argv[3]));
    if (argc > 4)
        parts = argv[4];
    check(mkdir(argv[1]) == 0, "mkdir", 0);
    check(mkdir(argv[2]) == 0, "mkdir on the local disk", 0);
    if (strchr(parts, 'n')) {
        trees(argv);
        printf("names done\n");
        two_handles(argv);
        printf("handles done\n");
        locks(argv);
        printf("locks done\n");
        fcb(argv);
        printf("FCB done\n");
    }
    fflush(stdout);
    for (x = 0; x < 3; x++) {
        static const char *const file[3] = { "SMALL.BIN", "MIDDLE.BIN", "LARGE.BIN" };
        static const unsigned long size[3] = { 700, 9000, 60000 };

        if (!strchr(parts, "sml"[x]))
            continue;
        names(argv, file[x]);
        _dos_creat(n, 0, &f);
        _dos_creat(l, 0, &g);
        if (x) {
            fill(a, sizeof(a));
            for (k = 0; k < x * 2; k++) {
                _dos_write(f, a, 5000, &t);
                _dos_write(g, a, 5000, &t);
            }
        }
        _dos_close(f);
        _dos_close(g);
        edits(60, size[x]);
        printf("%s done\n", file[x]);
        fflush(stdout);
    }
    printf(errors ? "%u errors\n" : "All right.\n", errors);
    return errors != 0;
}
