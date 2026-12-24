/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Falk Ahlendorf
 *
 * ectest.c - tests ECNET's serial line and link: speed, errors, CPU load */
#include <conio.h>
#include <dos.h>
#include <fcntl.h>
#include <i86.h>
#include <io.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "eclink.h"

#define PAGE 512
#define NAME "\\ECTEST.$$$"
#define TMP  "ECTEST.TMP"

#define BIOS_TICKS (*(volatile word __far *) MK_FP(0x40, 0x6C))

static struct request req[MAXPENDING];
static byte           page[MAXPENDING][PAGE], pattern[PAGE];
static byte           is_on;
static dword          spins;        /* loops while waiting */
static word           idle_rate;    /* the same per tick when nothing else runs */
static int            disk = -1;    /* file written to while waiting */
static word           disk_blocks;
static const char    *password = "";
static volatile word  changes;      /* reported by the server */
static dword          file_id;

static void changed(dword id)
{
    if (id == file_id)
        changes++;
}

static void off(void)
{
    if (is_on)
        ask_off();
    is_on = 0;
}

static void quit(const char *why)
{
    if (is_on && link_state != LINK_OFF) {
        link_stop();
        modem_hangup();
    }
    off();
    if (disk >= 0) {
        _dos_close(disk);
        remove(TMP);
    }
    printf("%s\n", why);
    exit(1);
}

static int __far critical(unsigned a, unsigned b, unsigned __far *c)
{
    (void) a; (void) b; (void) c;
    return _HARDERR_FAIL;
}

static int esc(void)
{
    return kbhit() && getch() == 27;
}

/* Waits for r, at most n ticks, and counts how often the loop runs. The idle speed
   must be measured with the very same loop. */
static void spin(volatile struct request *r, word n)
{
    const word t = BIOS_TICKS;
    dword      count = 0;

    while (r->state != R_DONE) {
        count++;
        if (link_state == LINK_DEAD || (word) (BIOS_TICKS - t) >= n)
            break;
    }
    spins += count;
}

static void wait(struct request *r)
{
    unsigned n;

    while (disk >= 0 && r->state != R_DONE && link_state == LINK_UP) {
        if ((disk_blocks++ & 31) == 0)
            lseek(disk, 0, SEEK_SET);
        _dos_write(disk, pattern, PAGE, &n);
    }
    spin(r, 1100);
    if (r->state != R_DONE)
        quit("The link is dead.");
    if (kbhit() && getch() == 27)
        quit("Stopped.");
}

static void start(struct request *r, byte type, byte nhead)
{
    r->type  = type;
    r->nhead = nhead;
    if (!link_send(r))
        quit("Too many requests.");
}

static void call(struct request *r, byte type, byte nhead)
{
    static char text[40];

    start(r, type, nhead);
    wait(r);
    if (r->error) {
        sprintf(text, "Request %02X: error %02X", type, r->error);
        quit(text);
    }
    r->data  = 0;
    r->ndata = 0;
}

static void report(const char *what, dword bytes, word t, dword spun)
{
    dword cs = (dword) t * 1000 / 182;      /* 1/100 s */
    int   busy;

    if (!t)
        t = 1;
    if (!cs)
        cs = 1;
    busy = 100 - (int) (spun * 100 / ((dword) idle_rate * t));
    printf("%-26s%7lu bytes %4lu.%lu s %6lu bytes/s", what, bytes, cs / 100, cs / 10 % 10, bytes * 100 / cs);
    if (disk < 0)
        printf("   CPU %d %%", busy < 0 ? 0 : busy);
    printf("\n");
}

/* moves the file with n requests open; type READ or WRITE */
static void transfer(const char *what, byte type, word handle, word pages, byte n)
{
    struct request *r;
    word            i, k, t, errors = 0;
    dword           s0;

    s0 = spins;
    t  = BIOS_TICKS;
    for (i = 0; i < pages + n; i++) {
        r = &req[i % n];
        if (i >= n) {
            k = i - n;
            wait(r);
            if (r->error)
                quit("The server reports an error.");
            if (type == READ) {
                *(word *) pattern = k;
                if (r->got != PAGE || memcmp(page[i % n], pattern, PAGE))
                    errors++;
            }
        }
        if (i >= pages)
            continue;
        *(word *) r->head        = handle;
        *(dword *) (r->head + 2) = type == READ ? i : (dword) i * PAGE;
        if (type == READ) {
            r->head[6] = 1;
            r->answer  = page[i % n];
            r->max     = PAGE;
            r->ndata   = 0;
            start(r, type, 7);
        } else {
            memcpy(page[i % n], pattern, PAGE);
            *(word *) page[i % n] = i;
            r->data   = page[i % n];
            r->ndata  = PAGE;
            r->max    = 0;
            start(r, type, 6);
        }
    }
    report(what, (dword) pages * PAGE, BIOS_TICKS - t, spins - s0);
    if (errors)
        printf("*** %u pages are WRONG\n", errors);
}

static void statistics(void)
{
    printf("Line: %u overruns, %u ring full, %u CTS stops; characters per interrupt 0:%u 1:%u 2:%u 3:%u more:%u\n",
           ask_stat.overruns, ask_stat.ring_full, ask_stat.stalls, ask_stat.depth[0], ask_stat.depth[1],
           ask_stat.depth[2], ask_stat.depth[3], ask_stat.depth[4]);
    printf("Link: %lu frames sent, %lu received, %u repeated, %u damaged, %u timeouts, %u NAKs\n",
           link_stat.sent, link_stat.received, link_stat.resent, link_stat.bad, link_stat.timeouts, link_stat.naks);
    if (changes)
        printf("The server reported %u changes of the file by others.\n", changes);
}

/* the ASK alone, connected to itself inside */
static void loop_test(unsigned divisor)
{
    word i, bad = 0, t, last;
    int  c, want = 0;

    ask_flow = 0;
    ask_on(divisor, 1);
    is_on = 1;
    wait_ticks(2);
    rx_flush();
    t = last = ticks;
    for (i = 0; want < 4096 && (word) (ticks - last) < 18;) {
        if (i < 4096 && tx_used() < 256)
            tx_putc((i++ * 7) & 0xFF);
        c = rx_getc();
        if (c >= 0) {
            if (c != ((want * 7) & 0xFF))
                bad++;
            want++;
            last = ticks;
        }
    }
    t = ticks - t;
    off();
    printf("ASK test: %d of 4096 characters came back, %u wrong, %u overruns, %u.%u s (%lu expected)\n",
           want, bad, ask_stat.overruns, t * 10 / 182, t * 100 / 182 % 10, 4096L * 10 * divisor / 115200L);
    exit(want == 4096 && !bad ? 0 : 1);
}

int main(int argc, char **argv)
{
    const char *address = 0;
    word        pages = 64, handle, t, i;
    unsigned    divisor = 6;
    byte        loop = 0, answer[40];
    dword       s0;
    int         r;

    for (i = 1; i < argc; i++) {
        if (argv[i][0] != '/')
            address = argv[i];
        else switch (argv[i][1] & 0xDF) {
            case 'T': loop = 1; break;
            case 'N': ask_flow = 0; break;
            case 'B': divisor = (unsigned) (115200L / atol(argv[i] + 2)); break;
            case 'K': pages = atoi(argv[i] + 2) * 2; break;
            case 'P': password = argv[i] + 2; break;
            default:  address = 0; i = argc; break;
        }
    }
    if ((!address && !loop) || divisor < 6 || !pages) {
        printf("ECTEST HOST:PORT [/Bbaud] [/Kkilobytes] [/Ppassword] [/N]   tests line and server\n"
               "ECTEST /T [/Bbaud]                                         tests the ASK alone\n"
               "/N: do not look at CTS.  Baud: at most 19200, which is the default.\n");
        return 2;
    }
    if (ask_find_askorg()) {
        printf("ASKORG is loaded. Start the computer without it.\n");
        return 1;
    }
    signal(SIGINT, SIG_IGN);
    signal(SIGBREAK, SIG_IGN);
    setbuf(stdout, NULL);
    for (i = 0; i < PAGE; i++)
        pattern[i] = (byte) (i * 5 + (i >> 8));

    /* how fast is the waiting loop when nothing else runs? */
    t = BIOS_TICKS;
    while (BIOS_TICKS == t)
        ;
    spin(&req[0], 18);                          /* is never done */
    idle_rate = (word) (spins / 18);

    link_init();
    link_changed = changed;
    if (loop)
        loop_test(divisor);
    ask_on(divisor, 0);
    is_on = 1;
    wait_ticks(9);
    r = ask_lines();
    printf("Modem lines: CTS %s, DSR %s, DCD %s\n", r & L_CTS ? "on" : "off", r & L_DSR ? "on" : "off",
           r & L_DCD ? "on" : "off");
    if (ask_flow && !(r & L_CTS))
        quit("CTS is off: the modem does not let us send. Cable or modem setting? Without CTS: /N");

    printf("Dialing %s ... ", address);
    t = ticks;
    r = modem_dial(address, 60, esc);
    if (r != M_OK) {
        modem_text[60] = 0;
        printf("%s\n", modem_text);
        quit(r == M_NOMODEM ? "The modem does not answer." : r == M_TIMEOUT ? "No connection in 60 s."
             : r == M_BREAK ? "Stopped." : "No connection.");
    }
    printf("%s, %u s\n", modem_text, (word) (ticks - t) / 18);
    t = ticks;
    link_start(((dword) BIOS_TICKS << 16) | ticks | 1);
    while (link_state == LINK_CALL && (word) (ticks - t) < 270 && !esc())
        ;
    if (link_state != LINK_UP)
        quit("The server does not answer.");

    req[0].head[0] = 1;                         /* HELLO */
    *(dword *) (req[0].head + 1) = 0x54534554;
    *(dword *) (req[0].head + 5) = ((dword) BIOS_TICKS << 16) | ticks;
    req[0].data   = password;
    req[0].ndata  = strlen(password);
    req[0].answer = answer;
    req[0].max    = sizeof(answer);
    call(&req[0], HELLO, 9);

    t = BIOS_TICKS;
    for (i = 0; i < 10; i++)
        call(&req[0], PING, 1);
    t = BIOS_TICKS - t;
    printf("Shortest answer: %lu ms\n", (dword) t * 550 / 100);

    req[0].head[0] = 2;                         /* OPEN: read and write, create */
    req[0].head[1] = 2;
    req[0].head[2] = 0x20;
    req[0].data    = NAME;
    req[0].ndata   = strlen(NAME);
    call(&req[0], OPEN, 3);
    handle  = *(word *) answer;
    file_id = *(dword *) (answer + 3);

    transfer("Write, 1 open", WRITE, handle, pages / 4 ? pages / 4 : 1, 1);
    transfer("Write, 4 open", WRITE, handle, pages, 4);
    t  = BIOS_TICKS;
    s0 = spins;
    *(word *) req[0].head = handle;
    req[0].head[2] = 0;
    memset(req[0].head + 3, 0, 4);
    req[0].answer = answer;
    req[0].max    = sizeof(answer);
    req[0].ndata  = 0;
    call(&req[0], COMMIT, 7);
    printf("Written to the server's disk: %lu ms\n", (dword) (word) (BIOS_TICKS - t) * 55);
    transfer("Read, 1 open", READ, handle, pages / 4 ? pages / 4 : 1, 1);
    transfer("Read, 4 open", READ, handle, pages, 4);

    _harderr(critical);
    if (_dos_creat(TMP, _A_NORMAL, (int *) &r) == 0) {
        disk = r;
        transfer("Read, disk writes", READ, handle, pages, 4);
        _dos_close(disk);
        disk = -1;
        remove(TMP);
        printf("%u blocks written to the disk meanwhile\n", disk_blocks);
    }

    *(word *) req[0].head = handle;
    req[0].head[2] = 4;
    req[0].ndata   = 0;
    call(&req[0], CLOSE, 7);
    req[0].data  = NAME;
    req[0].ndata = strlen(NAME);
    call(&req[0], DELETE, 0);
    call(&req[0], BYE, 0);
    statistics();
    wait_ticks(9);
    link_stop();
    modem_hangup();
    off();
    printf("Done.\n");
    return 0;
}
