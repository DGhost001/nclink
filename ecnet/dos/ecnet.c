/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Falk Ahlendorf
 *
 * ecnet.c - ECNET.EXE: the command line, and loading and unloading the drive.
 * None of this stays in memory.  It has no C library, and it reaches the
 * resident part's code only through the gates in ecres.asm. */
#include <dos.h>
#include <i86.h>
#include "eclink.h"
#include "ecredir.h"
#include "eccache.h"
#include "ecfile.h"
#include "ecinit.h"

int start_here(void);               /* not main(): that would bring in the C library */

extern void __cdecl __interrupt __far ignore(void);

struct dosregs r;
static byte           is_on;    /* the ASK is ours */
#define q link_hello

static char           address[64], cache_name[72] = "C:\\ECNET.CAC";
static word           divisor = 6;     /* 115200 / speed */


/* ---- DOS */
word call(word ax)
{
    r.ax = ax;
    if (!r.ds)
        r.ds = data_segment();
    dos(&r);
    return r.ax;
}

void put(const char *s)
{
    word n = 0;

    while (s[n])
        n++;
    r.bx = 1;
    r.cx = n;
    r.dx = (word) s;
    r.ds = 0;
    call(0x4000);
}

static void put_far(const char __far *s)
{
    char c[2];

    c[1] = 0;
    while ((c[0] = *s++) != 0)
        put(c);
}

/* without a division: the library's would be in the resident part */
void put_number(dword n)
{
    static const dword power[] = { 1000000000, 100000000, 10000000, 1000000, 100000, 10000, 1000, 100, 10, 1 };
    char text[11];
    byte i, k = 0, digit;

    for (i = 0; i < 10; i++) {
        for (digit = '0'; n >= power[i]; digit++)
            n -= power[i];
        if (k || digit != '0' || i == 9)
            text[k++] = digit;
    }
    text[k] = 0;
    put(text);
}

static void put_drive(byte d)
{
    char text[3];

    text[0] = 'A' + d;
    text[1] = ':';
    text[2] = 0;
    put(text);
}

static int esc(void)
{
    r.ds = 0;
    if (!(byte) call(0x0B00))
        return 0;
    return (byte) call(0x0800) == 27;
}

/* ---- the resident copy */
static struct ecnet_info __far *resident(void)
{
    r.ax = EC_API << 8 | EC_INFO;
    r.bx = r.es = r.di = 0;
    r.ds = data_segment();
    multiplex(&r);
    if ((byte) r.ax != 0xFF || r.bx != EC_MAGIC)
        return 0;
    return MK_FP(r.es, r.di);
}

static int status(void)
{
    static const char *const link[] = { "not connected", "calling", "connected", "connection lost", "calling again", "calling again", "hung up" };
    struct ecnet_info __far *i = resident();

    if (!i) {
        put("ECNET is not loaded.\r\n");
        return 1;
    }
    put("Drive ");
    put_drive(i->drive);
    put("  ");
    put_far(i->address);
    put("  ");
    put(link[i->link <= 6 ? i->link : 0]);
    put("\r\nOpen files: ");
    put_number(i->files);
    if (i->dirty) {
        put(", with changes that are not sent: ");
        put_number(i->dirty);
    }
    if (i->waiting) {
        put(", closed but not completely sent: ");
        put_number(i->waiting);
    }
    if (i->unsent) {
        put(", pages to be sent: ");
        put_number(i->unsent);
    }
    if (i->failed) {
        put("\r\nFiles that could not be saved: ");
        put_number(i->failed);
    }
    if (i->conflicts) {
        put("\r\nStored beside a newer version on the server: ");
        put_number(i->conflicts);
    }
    if (i->name[0]) {
        put(", the last one: ");
        put_far(i->name);
    }
    put("\r\nFrames: ");
    put_number(i->sent);
    put(" sent, ");
    put_number(i->received);
    put(" received, ");
    put_number(i->resent);
    put(" repeated, ");
    put_number(i->bad);
    put(" damaged, ");
    put_number(i->timeouts);
    put(" timeouts, ");
    put_number(i->overruns);
    put(" characters lost\r\nCache: ");
    if (i->cache == 1) {
        put_number(i->pages);
        put(" of ");
        put_number(PAGES);
        put(" pages in use; ");
        put_number(i->hits);
        put(" pages read from it, ");
        put_number(i->misses);
        put(" from the server\r\n");
    } else
        put(i->cache ? "off after a disk error\r\n" : "none\r\n");
    return i->link == EC_CONNECTED ? 0 : 1;
}

static void hangup(void)
{
    if (!is_on) {
        ask_on(divisor, 0);
        is_on = 1;
        wait_ticks(4);
    }
    modem_hangup();
    ask_off();
    is_on = 0;
}

static int unload(int force)
{
    struct ecnet_info __far *i = resident();
    word memory;

    if (!i) {
        put("ECNET is not loaded.\r\n");
        return 1;
    }
    r.ds = 0;
    if ((byte) call(0x1900) == i->drive) {
        put("Change to another drive first.\r\n");
        return 1;
    }
    r.ax = EC_API << 8 | EC_UNLOAD;
    r.bx = force;
    multiplex(&r);
    if ((byte) r.ax) {
        put((byte) r.ax == EC_NOT_OPEN ? "Files are open on the network drive.\r\n"
            : (byte) r.ax == EC_NOT_SENT ? "Without a connection, files that were not sent yet would be lost. ECNET /U /F does it anyway.\r\n"
                             : "Another program was loaded after ECNET. Remove that one first.\r\n");
        return 1;
    }
    memory   = r.es;
    divisor  = i->divisor;              /* its memory is still there */
    ask_flow = i->flow;
    hangup();
    r.ds = 0;
    r.es = memory;
    call(0x4900);
    put(r.cf ? "ECNET is off, but its memory could not be freed.\r\n" : "ECNET is unloaded.\r\n");
    return r.cf ? 1 : 0;
}

static byte ask_it(byte function, word bx)
{
    r.ax = EC_API << 8 | function;
    r.bx = bx;
    multiplex(&r);
    return (byte) r.ax;
}

/* /W /E /H /R */
static int command(byte what, int force)
{
    struct ecnet_info __far *i = resident();
    byte                     n;

    if (!i) {
        put("ECNET is not loaded.\r\n");
        return 1;
    }
    switch (what) {
    case 'W':
        for (n = ask_it(EC_FLUSH, EC_ALL); n == EC_DIRTY && !esc(); n = ask_it(EC_STATE, EC_ALL))
            ;
        put(n == EC_CLEAN ? "Everything is on the server.\r\n" : n == EC_DIRTY ? "Not everything has been sent yet.\r\n"
            : n == EC_OFFLINE ? "Not everything has been sent, and there is no connection.\r\n"
                              : "The server does not take the changes to an open file.\r\n");
        return n != EC_CLEAN;
    case 'E':
        ask_it(EC_DISCARD, 0);
        put(r.cx ? "The cache is empty, but for files that are open or not sent.\r\n" : "The cache is empty.\r\n");
        return 0;
    case 'H':
        n = ask_it(EC_HANGUP, force);
        put(!n ? "Hung up. ECNET /R calls again.\r\n" : n == EC_NOT_OPEN ? "Files are open on the network drive. /H /F hangs up all the same.\r\n"
            : "Files that were not sent yet would be lost. /H /F hangs up all the same.\r\n");
        return n != 0;
    }
    ask_it(EC_CONNECT, 0);
    do
        resident();
    while (i->link != EC_CONNECTED && i->link != EC_NOLINE && !esc());
    put(i->link == EC_CONNECTED ? "Connected.\r\n" : i->link == EC_NOLINE ? "No connection.\r\n" : "Still calling.\r\n");
    return i->link != EC_CONNECTED;
}

/* ---- loading */
static int fail(const char *why)
{
    if (is_on) {
        if (link_state != LINK_OFF) {
            link_stop();
            hangup();
        } else {
            ask_off();
            is_on = 0;
        }
    }
    put(why);
    put("\r\n");
    return 1;
}

static const char *hello(void)
{
    volatile word __far *clock = MK_FP(0x40, 0x6C);
    word                 n = 0;

    /* it stays in memory, to be sent again when the line was lost */
    while (link_password[n])
        n++;
    q.type    = HELLO;
    q.head[0] = 1;
    *(dword *) (q.head + 1) = cache_client ? cache_client : (dword) (clock[1] ^ 0x4345) << 16 | clock[0];
    *(dword *) (q.head + 5) = cache_client ? cache_boots : (dword) ticks << 16 | clock[0];
    q.nhead   = 9;
    q.data    = link_password;
    q.ndata   = n;
    q.answer  = link_welcome;
    q.max     = sizeof(link_welcome);
    link_send(&q);
    while (q.state != R_DONE)
        if (link_state != LINK_UP)
            return "The connection was lost.";
        else if (esc())
            return "Stopped.";
    return !q.error ? 0 : q.error == 0x56 ? "The server wants another password (/P)."
         : q.error == 0x01 ? "The server has another version of the protocol." : "The server refuses.";
}

static int load(int wanted)
{
    byte __far    *list, __far *cds, __far *sda;
    byte __far * __far *sfts;
    const char    *problem;
    word           t, i;
    int            n, d;

    if (resident())
        return fail("ECNET is already loaded.");
    r.ds = 0;
    t = call(0x3000);
    if ((byte) t != 3 || (t >> 8) < 10 || (t >> 8) > 31)
        return fail("This needs DOS or DCP 3.10 to 3.31.");
    if (ask_find_askorg())
        return fail("ASKORG is loaded. Start the computer without it.");

    /* a free drive letter */
    call(0x5200);
    list = MK_FP(r.es, r.bx);
    cds  = *(byte __far * __far *) (list + 0x16);
    sfts = (byte __far * __far *) (list + 4);
    for (d = wanted >= 0 ? wanted : 2;; d++) {
        if (d >= list[0x21])
            return fail("No drive letter is free; LASTDRIVE in CONFIG.SYS makes more.");
        if (!*(word __far *) (cds + d * 0x51 + 0x43))
            break;
        if (wanted >= 0)
            return fail("This drive letter is in use.");
    }
    cds += d * 0x51;
    r.ds = r.si = 0;
    call(0x5D06);                       /* the swappable data area */
    if (r.cf)
        return fail("DOS does not tell where its data area is.");
    sda = MK_FP(r.ds, r.si);

    if (cache_name[0] && (problem = cache_open(cache_name)) != 0) {
        put(cache_name);
        put(": ");
        put(problem);
        put(" Loading without a cache.\r\n");
    }
    link_init();
    ask_on(divisor, 0);
    is_on = 1;
    wait_ticks(9);
    if (ask_flow && !(ask_lines() & L_CTS))
        return fail("CTS is off: the modem does not let us send. Cable or modem setting? Without CTS: /N");
    put("Dialing ");
    put(address);
    put(" ... ");
    n = modem_dial(address, 60, esc);
    put(modem_text);
    put("\r\n");
    if (n != M_OK)
        return fail(n == M_NOMODEM ? "The modem does not answer." : n == M_TIMEOUT ? "No connection in 60 s."
                    : n == M_BREAK ? "Stopped." : "No connection.");
    link_start((dword) *(word __far *) MK_FP(0x40, 0x6C) << 16 | ticks | 1);
    for (t = ticks; link_state == LINK_CALL && (word) (ticks - t) < 270 && !esc();)
        ;
    if (link_state != LINK_UP)
        return fail("The server does not answer.");
    if ((problem = hello()) != 0)
        return fail(problem);

    if (cache_on && cache_foreign(*(dword *) (link_welcome + 2))) {
        put("The cache has files that were not sent to another server yet. Loading without it.\r\n");
        cache_on = 0;
    }
    if (cache_on) {
        cache_load(*(dword *) (link_welcome + 2));
        cache_recover();
    }
    serial = (cache_boots << 16) + 1;

    /* from here on nothing can go wrong */
    for (i = 0; (info.address[i] = address[i]) != 0; i++)
        ;
    info.divisor = divisor;
    info.flow    = ask_flow;
    info.cache   = cache_on;
    redir_init(d, sda, cds, sfts);
    link_address = info.address;        /* from now on it calls again by itself */
    put("Drive ");
    put_drive(d);
    put(" is connected. ECNET /U removes it.\r\n");
    if (cache_on) {
        put("Cache ");
        put(cache_name);
        put(": ");
        put_number(cache_pages());
        put(" of ");
        put_number(PAGES);
        put(" pages in use.\r\n");
    }

    r.ds = 0;
    r.es = *(word __far *) MK_FP(psp, 0x2C);
    call(0x4900);                       /* the environment is not needed */
    for (i = 0; i < 5; i++) {
        r.ds = 0;
        r.bx = i;
        call(0x3E00);                   /* also ends a redirection */
    }
    r.ds = 0;
    r.dx = data_segment() - psp + (((word) (cache_on ? res_end : res_small) + 15) >> 4);
    call(0x3100);
    return 0;                           /* never */
}

/* ---- the command line */
static byte upper(byte c)
{
    return c >= 'a' && c <= 'z' ? c - 32 : c;
}

static int speed(const char *s)
{
    static const struct { const char *name; word divisor; } known[] = {
        { "19200", 6 }, { "9600", 12 }, { "4800", 24 }, { "2400", 48 }, { "1200", 96 } };
    byte i, k;

    for (i = 0; i < 5; i++) {
        for (k = 0; known[i].name[k] && known[i].name[k] == s[k]; k++)
            ;
        if (!known[i].name[k] && !s[k]) {
            divisor = known[i].divisor;
            return 1;
        }
    }
    return 0;
}

static int usage(void)
{
    put("ECNET [N:] HOST:PORT [/Ppassword] [/Cfile] [/Bbaud] [/N]   connects a network drive\r\n"
        "ECNET                                                      shows its state\r\n"
        "ECNET /U                                                   removes it\r\n"
        "ECNET /D [/Cfile]                                          deletes the cache file\r\n"
        "ECNET /W   waits until everything is on the server      ECNET /E   empties the cache\r\n"
        "ECNET /H   hangs up                                    ECNET /R   calls again\r\n"
        "/F: /U, /D or /H also if files are not completely on the server\r\n"
        "/C: the cache, 1 MB, otherwise C:\\ECNET.CAC; /C-: none.\r\n"
        "/N: do not look at CTS.  Baud: at most 19200, which is the default.\r\n");
    return 2;
}

int start_here(void)
{
    const byte __far *tail = MK_FP(psp, 0x81);
    static char       word_[72];
    byte              n = *(byte __far *) MK_FP(psp, 0x80), k, i, off = 0, force = 0;
    int               drive = -1;

    r.ds = FP_SEG(ignore);
    r.dx = FP_OFF(ignore);
    call(0x2523);                       /* Ctrl-C must not leave the interrupts behind */
    while (n) {
        while (n && (*tail == ' ' || *tail == '\t')) {
            tail++;
            n--;
        }
        for (k = 0; n && *tail != ' ' && *tail != '\t'; n--, tail++)
            if (k < sizeof(word_) - 1)
                word_[k++] = *tail;
            else {
                put("An argument is too long.\r\n");
                return 2;
            }
        word_[k] = 0;
        if (!k)
            break;
        if (word_[0] == '/') {
            switch (upper(word_[1])) {
            case 'U': off = 1; break;
            case 'D': off = 2; break;
            case 'W': case 'E': case 'H': case 'R': off = upper(word_[1]); break;
            case 'F': force = 1; break;
            case 'N': ask_flow = 0; break;
            case 'B':
                if (!speed(word_ + 2))
                    return usage();
                break;
            case 'P':
                for (i = 0; i < sizeof(link_password) - 1 && (link_password[i] = word_[i + 2]) != 0; i++)
                    ;
                if (word_[i + 2] && i == sizeof(link_password) - 1) {
                    put("The password can have at most 31 characters.\r\n");
                    return 2;
                }
                break;
            case 'C':
                for (i = 0; i < sizeof(cache_name) - 1 && (cache_name[i] = upper(word_[i + 2])) != 0; i++)
                    ;
                if (cache_name[0] == '-')
                    cache_name[0] = 0;
                else if (!cache_name[0])
                    return usage();
                break;
            default:
                return usage();
            }
        } else if (k == 2 && word_[1] == ':' && upper(word_[0]) >= 'A' && upper(word_[0]) <= 'Z')
            drive = upper(word_[0]) - 'A';
        else if (k < sizeof(address) - 3 && !address[0])
            for (i = 0; (address[i] = word_[i]) != 0; i++)
                ;
        else
            return usage();
    }
    if (off == 2) {
        if (address[0] || !cache_name[0])
            return usage();
        if (resident()) {
            put("ECNET is loaded. ECNET /U first.\r\n");
            return 1;
        }
        put(cache_name);
        put(": ");
        put(cache_delete(cache_name, force));
        put("\r\n");
        return 0;
    }
    if (off > 2)
        return address[0] ? usage() : command(off, force);
    if (off)
        return address[0] ? usage() : unload(force);
    if (address[0])
        return load(drive);
    return drive >= 0 ? usage() : status();
}
