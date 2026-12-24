/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Falk Ahlendorf
 *
 * ecmodem.c - ECNET for DOS: dialing with AT commands (Zimodem, 86Box) */
#include <string.h>
#include "eclink.h"

#define TPS 18

char modem_text[64];
static char line[64];
static byte nline;

void wait_ticks(word n)
{
    const word t = ticks;

    while ((word) (ticks - t) < n)
        ;
}

static void send(const char *s)
{
    while (*s)
        tx_putc(*s++);
}

/* a line from the modem; 0 if none came in time */
static int get_line(word n, int (*stop)(void))
{
    const word t = ticks;
    int        c;

    while ((word) (ticks - t) < n) {
        c = rx_getc();
        if (c < 0) {
            if (stop && stop())
                return -1;
            continue;
        }
        if (c == '\r' || c == '\n') {
            if (nline) {
                line[nline] = 0;
                nline = 0;
                return 1;
            }
        } else if (nline < sizeof(line) - 1)
            line[nline++] = c;
    }
    return 0;
}

static int wait_ok(word n)
{
    const word t = ticks;

    while ((word) (ticks - t) < n)
        if (get_line(n - (ticks - t), 0) == 1 && !strcmp(line, "OK"))
            return 1;
    return 0;
}

static void clear(void)
{
    rx_flush();
    nline = 0;
}

void modem_hangup(void)
{
    wait_ticks(TPS + 6);            /* the escape sequence needs a second of silence */
    clear();
    send("+++");
    wait_ticks(TPS + 6);
    clear();
    send("ATH\r");
    wait_ok(2 * TPS);
}

int modem_dial(const char *address, unsigned seconds, int (*stop)(void))
{
    const word limit = seconds * TPS;
    word       t;
    int        i, r;

    for (i = 0;; i++) {
        clear();
        send("AT\r");
        if (wait_ok(TPS))
            break;
        if (i == 3)
            return M_NOMODEM;
        if (i == 1)
            modem_hangup();         /* still connected from before? */
    }
    clear();
    send("ATDT");                   /* without quotes: 86Box does not know them */
    send(address);
    tx_putc('\r');
    t = ticks;
    while ((word) (ticks - t) < limit) {
        r = get_line(limit - (ticks - t), stop);
        if (r < 0)
            return M_BREAK;
        if (!r)
            break;
        if (!strncmp(line, "AT", 2))
            continue;               /* the echo */
        strcpy(modem_text, line);
        if (!strncmp(line, "CONNECT", 7))
            return M_OK;
        if (!strncmp(line, "NO ", 3) || !strncmp(line, "BUSY", 4) || !strncmp(line, "ERROR", 5))
            return M_FAILED;
    }
    return M_TIMEOUT;
}
