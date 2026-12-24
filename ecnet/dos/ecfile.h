/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Falk Ahlendorf
 *
 * ecfile.h - open files, and the work in the background: ecredir.c, ecwrite.c */
#ifndef ECFILE_H
#define ECFILE_H
#include "eclink.h"
#include "eccache.h"

#define DEAD  0xFF00            /* not an error code: the line is dead */

#define E_FUNCTION 0x01
#define E_NOFILE   0x02
#define E_NOPATH   0x03
#define E_HANDLES  0x04
#define E_DENIED   0x05
#define E_HANDLE   0x06
#define E_NOMORE   0x12
#define E_GENERAL  0x1F
#define E_SHARE    0x20
#define E_LOCK     0x21
#define E_FULL     0x27
#define E_CONFLICT 0xC0

/* A file that DOS has open, or that is closed but not completely on the server. */
struct ofile {
    byte  state;                /* F_... */
    byte  want;                 /* W_... */
    byte  f;                    /* in the cache, or NOFILE */
    byte  mode;                 /* DOS open mode */
    word  flags;
    byte  error;                /* of a WRITE that was sent long ago */
    byte  flying;               /* WRITEs without an answer */
    byte  refused;              /* error of the last COMMIT */
    word  locks;
    word  handle;               /* the server's */
    dword id;                   /* its number of the file */
    dword size;                 /* as we see it */
    dword limit;                /* so much is left of the server's version, */
    dword cut;                  /* and that is to be cut to this */
    dword serial;               /* of the changes */
    word  time, date;           /* to be set */
    word  process, later;
};
#define NOPEN 20
extern struct ofile ofiles[NOPEN];

#define F_FREE    0
#define F_OPEN    1
#define F_CLOSING 2
/* what the background has to reach; back to 0 then */
#define W_SYNC    1             /* all WRITEs answered */
#define W_COMMIT  2
#define W_CLOSE   3

#define MODIFIED  0x0001        /* something is not in the server's file yet */
#define CREATED   0x0002        /* by us, and not committed */
#define FOREIGN   0x0004        /* others have changed it at the same time */
#define NORECOVER 0x0008        /* not all changes are in the cache any more */
#define STALE     0x0010        /* the handle is worth nothing, it has to be opened again */
#define CUT       0x0020        /* TRUNC to cut is to be sent before anything else */
#define FIXSIZE   0x0040        /* TRUNC to size, after everything else */
#define SETTIME   0x0080
#define RESENT    0x0100        /* everything is sent once more */
#define CHANGED   0x0200        /* by others; size and MD5 are not known */
#define SAVE      0x0400        /* closed: to be noted on the disk */
#define DISCARD   0x0800        /* close without the changes */
#define ISFCB     0x1000
#define LATER     0x2000        /* somebody else has it open: try again */
#define SAVED     0x4000
#define TRYNEW    0x8000

/* The last page that was only used in part, one for files and one for
   directories, so that small steps do not cost a request each.  In that of the files
   the bytes from lo to hi may be waiting to be put away. */
struct page {
    word  key;                  /* 1 + number in ofiles, or the server's handle of a directory; 0 = nothing */
    dword number;
    word  len;
    word  lo, hi;
    byte  data[PAGE];
};
extern struct page file_page;

/* What the cache is to be told about a file; one for all, because each has 128 bytes.  Fill it
   and use it without waiting in between: work() and all that calls it change it, too. */
extern struct file_rec new_rec;

/* ecres.asm */
extern volatile byte work_left, retrying;
extern byte __far   *indos;
#pragma aux work_left "_*"
#pragma aux retrying "_*"
#pragma aux indos "_*"

/* ecwrite.c */
extern struct ec_sent { word waiting, failed, conflicts; char name[13]; } sent;
extern volatile word changes;   /* INVALIDATEs, counted by the interrupt part */
void changed(dword id);         /* for it */
byte online(void);              /* waits for a call that is under way */
word work(void);                /* one step; DEAD if nothing can be done because the line is dead */
word ready(struct ofile *e);    /* the handle is good */
word reach(struct ofile *e, byte want);
word closings(void);            /* waits until all files that were closed are on the server */
word others(struct ofile *e);   /* what was written to the same file by another handle */
void collect(void);             /* INVALIDATEs */
void begin(struct ofile *e);    /* the first change */
byte put_away(void);
struct ofile *new_file(void);
void release(struct ofile *e, word error);
word settled(struct ofile *e);  /* no COMMIT is under way: the file may be changed */
void start_close(struct ofile *e);
void committed(struct ofile *e, const byte *answer, byte conflict);
extern dword serial;
word finish(struct request *r);
word start(struct request *r, byte type, byte nhead);

#endif
