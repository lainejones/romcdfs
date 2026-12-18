/* cdfs.c - a small read-only ISO 9660 file system for AmigaOS boot ROMs.
 * Version 1.1. Included into a driver's source; see README.md.
 *
 * A boot ROM has no room for a full CD file system, so a bootable CD with no
 * CD01 file system registered gets this one: plain ISO 9660 names (";1" and
 * a trailing "." dropped, compared without case), directories, files, and
 * the packets DOS, the Shell and Workbench use to boot and read from it.
 * Discs can be changed; a lock or file of a disc taken out waits for it to
 * come back. There is no Rock Ridge, Joliet or audio, and nothing can be
 * written.
 *
 * Copyright (c) 2026 Ferenc Boldog, Laine Jones
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * From https://github.com/fboldog/mtec-mastercard (MCDevice/cdfs.c), which is
 * based on ODFileSystem (https://github.com/reinauer/ODFileSystem, Copyright
 * (c) 2026 Stefan Reinauer, BSD-2-Clause), cut down to plain ISO 9660 for
 * booting; its ISO record handling follows backends/iso9660.
 *
 * It runs as the handler process DOS starts for the CD's boot node, from a
 * seglist that jumps into the driver, and reads through that driver with
 * DoIO: whole sectors go straight into the caller's buffer, the rest through
 * one cached sector.
 */
#include <exec/memory.h>
#include <dos/dos.h>
#include <dos/dosextens.h>
#include <dos/filehandler.h>
#include <devices/input.h>
#include <devices/inputevent.h>
#include <devices/timer.h>
#include <devices/trackdisk.h>

struct DosLibrary *DOSBase;

/* The project's own header: CDFS_DEVICE, and whatever its build needs for
   the calls into exec and dos (see README.md). */
#include "cdfs_host.h"
#ifndef CDFS_DEVICE
#error cdfs_host.h must define CDFS_DEVICE, the name of the device to read from
#endif

/* The version of this file: see CHANGELOG.md. It is raised when the file
   behaves differently or asks something else of cdfs_host.h. */
#define CDFS_VERSION  1
#define CDFS_REVISION 1

#ifndef CDFS_TIMER
#define CDFS_TIMER "timer.device"
#endif

/* Memory for the sector buffer: MEMF_24BITDMA too, say, when the board's DMA
   reaches only 16 MB. */
#ifndef CDFS_BUFMEM
#define CDFS_BUFMEM MEMF_PUBLIC
#endif

#define CDFS_SECTOR 2048

/* A file or directory: its extent, and its parent directory's. The record
   that names it is at rsec:roff; rsec 0 if not known yet. */
struct CdfsObj {
    ULONG lba, size;
    ULONG plba, psize;
    ULONG rsec;
    UWORD roff;
    UWORD dir;
    struct DosList *vol;        /* the disc it is on */
};

struct CdfsLock {
    struct FileLock fl;
    struct CdfsObj o;
};

struct CdfsFile {
    struct CdfsObj o;
    ULONG pos;
};

struct Cdfs {
    struct MsgPort *port;       /* the handler's packet port */
    struct MsgPort ioport;
    struct IOStdReq io;
    UBYTE *buf;                 /* one sector */
    ULONG bufsec;               /* which, or ~0 */
    struct CdfsObj root;
    struct DosList *vol;        /* the disc in the drive, or 0 */
    ULONG blocks;
    UWORD locks;                /* locks and files on it */
    UBYTE add, tried;           /* vol still to go on the DOS list; disc read */
    struct DosList *old;        /* the last disc, kept while it has locks */
    struct DosList *rem;        /* to take off the DOS list */
    UWORD oldlocks;
    ULONG changes;              /* TD_CHANGENUM when last looked */
    struct MsgPort tport;
    struct timerequest treq;    /* a look at the drive every second */
    struct IOStdReq inp;        /* input.device, to tell Workbench */
};

static int cdfs_same(const UBYTE *a, const char *b, int n)
{
    while (n--)
        if (*a++ != (UBYTE)*b++)
            return 0;
    return 1;
}

static LONG cdfs_read(struct Cdfs *c, ULONG sec, void *dst, ULONG len)
{
    c->io.io_Command = CMD_READ;
    c->io.io_Offset = sec * CDFS_SECTOR;
    c->io.io_Length = len;
    c->io.io_Data = dst;
    return DoIO((struct IORequest *)&c->io) || c->io.io_Actual != len;
}

static UBYTE *cdfs_sector(struct Cdfs *c, ULONG sec)
{
    if (c->bufsec != sec) {
        c->bufsec = ~0UL;
        if (cdfs_read(c, sec, c->buf, CDFS_SECTOR))
            return 0;
        c->bufsec = sec;
    }
    return c->buf;
}

/* ISO 9660 stores numbers both ways; these read the big-endian copies. */
#define CDFS_BE32(p) (*(ULONG *)(p))

/* The data starts after the extended attribute record, if there is one. */
static void cdfs_set_obj(struct CdfsObj *o, const UBYTE *r)
{
    o->lba = CDFS_BE32(r + 6) + r[1];
    o->size = CDFS_BE32(r + 14);
    o->dir = r[25] & 2;
}

/* The next record of directory o from byte *pos, without "." and "..";
   0 at the end. The record stays in the sector buffer. */
static UBYTE *cdfs_dir_next(struct Cdfs *c, struct CdfsObj *o, ULONG *pos, struct CdfsObj *found)
{
    while (*pos < o->size) {
        ULONG sec = o->lba + (*pos >> 11);
        UWORD off = *pos & (CDFS_SECTOR - 1);
        UBYTE *r = cdfs_sector(c, sec);
        if (!r)
            return 0;
        r += off;
        if (!r[0] || off + r[0] > CDFS_SECTOR) {
            *pos = (*pos | (CDFS_SECTOR - 1)) + 1;   /* records don't cross sectors */
            continue;
        }
        *pos += r[0];
        if ((r[32] == 1 && r[33] <= 1) || (r[25] & 4))
            continue;                           /* ".", "..", associated */
        if (found) {
            cdfs_set_obj(found, r);
            found->vol = o->vol;
            found->plba = o->lba;
            found->psize = o->size;
            found->rsec = sec;
            found->roff = off;
        }
        return r;
    }
    return 0;
}

/* The name of record r without ";1" and a trailing ".", at most 106
   characters, as a FileInfoBlock holds. */
static UWORD cdfs_rec_name(const UBYTE *r, char *d)
{
    UWORD n = 0, k;
    for (k = 0; k < r[32] && r[33 + k] != ';' && n < 106; k++)
        d[n++] = r[33 + k];
    if (n && d[n - 1] == '.')
        n--;
    return n;
}

static UBYTE cdfs_upper(UBYTE ch)
{
    return (ch >= 'a' && ch <= 'z') || (ch >= 0xE0 && ch <= 0xFE && ch != 0xF7) ? ch - 32 : ch;
}

/* The directory holding o, a file or directory; its own parent is in its
   ".." record. */
static int cdfs_up(struct Cdfs *c, struct CdfsObj *o)
{
    UBYTE *r;
    if (o->lba == c->root.lba)
        return 0;
    o->lba = o->plba;
    o->size = o->psize;
    o->dir = 2;
    o->rsec = 0;
    o->plba = o->psize = 0;
    if (o->lba != c->root.lba) {
        if (!(r = cdfs_sector(c, o->lba)))
            return 0;
        r += r[0];                              /* "." then ".." */
        o->plba = CDFS_BE32(r + 6);
        o->psize = CDFS_BE32(r + 14);
    }
    return 1;
}

/* Follows a path from o: "a/b", "/" for the parent. A "vol:" or "assign:"
   in front is skipped: DOS passes no lock for a volume's root and the
   assign's lock for an assign, as ODFileSystem relies on too. */
static LONG cdfs_locate(struct Cdfs *c, struct CdfsObj *o, const UBYTE *bname)
{
    UWORD len = bname[0], i = 1, k;
    const UBYTE *s = bname + 1;
    for (k = 0; k < len; k++)
        if (s[k] == ':')
            i = k + 2;                          /* DOS gives the lock to start from */
    while (i <= len) {
        UWORD start = i, n;
        while (i <= len && bname[i] != '/')
            i++;
        n = i - start;
        i++;
        if (!n) {
            if (!cdfs_up(c, o))
                return ERROR_OBJECT_NOT_FOUND;
            continue;
        }
        if (!o->dir)
            return ERROR_OBJECT_NOT_FOUND;
        {
            struct CdfsObj d = *o;
            ULONG pos = 0;
            UBYTE *r;
            char nm[108];
            for (;;) {
                if (!(r = cdfs_dir_next(c, &d, &pos, o)))
                    return ERROR_OBJECT_NOT_FOUND;
                if (cdfs_rec_name(r, nm) == n) {
                    for (k = 0; k < n && cdfs_upper(nm[k]) == cdfs_upper(bname[start + k]); k++)
                        ;
                    if (k == n)
                        break;
                }
            }
        }
    }
    return 0;
}

/* Days since 1978 for an ISO date (years since 1900, month, day...). */
static void cdfs_iso_date(const UBYTE *d, struct DateStamp *ds)
{
    static const UWORD cum[12] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };
    LONG y = d[0] + 1900;
    ds->ds_Days = ds->ds_Minute = ds->ds_Tick = 0;
    if (y < 1978 || d[1] < 1 || d[1] > 12)
        return;
    ds->ds_Days = 365 * (y - 1978) + (y - 1977) / 4 + cum[d[1] - 1] + d[2] - 1 +
                  (!(y & 3) && d[1] > 2);
    ds->ds_Minute = d[3] * 60 + d[4];
    ds->ds_Tick = d[5] * TICKS_PER_SECOND;
}

static void cdfs_fill_fib(struct Cdfs *c, struct FileInfoBlock *fib, const UBYTE *r)
{
    UBYTE n;
    LONG type = r[25] & 2 ? ST_USERDIR : ST_FILE;
    memset(&fib->fib_DirEntryType, 0, sizeof *fib - 4);
    fib->fib_DirEntryType = fib->fib_EntryType = type;
    n = cdfs_rec_name(r, (char *)fib->fib_FileName + 1);
    fib->fib_FileName[0] = n;
    fib->fib_Size = CDFS_BE32(r + 14);
    fib->fib_NumBlocks = (fib->fib_Size + CDFS_SECTOR - 1) / CDFS_SECTOR;
    fib->fib_Protection = FIBF_ARCHIVE | FIBF_WRITE | FIBF_DELETE;     /* "---ar-e-" */
    cdfs_iso_date(r + 18, &fib->fib_Date);
    (void)c;
}

/* Examine: the root is the volume, anything else its record, looked up in
   the parent directory if not known. */
static LONG cdfs_examine(struct Cdfs *c, struct CdfsObj *o, struct FileInfoBlock *fib)
{
    UBYTE *r;
    if (o->lba == c->root.lba) {
        UBYTE *v = (UBYTE *)BADDR(c->vol->dol_Name);
        memset(&fib->fib_DirEntryType, 0, sizeof *fib - 4);
        fib->fib_DirEntryType = fib->fib_EntryType = ST_ROOT;
        memcpy(fib->fib_FileName, v, v[0] + 1);
        fib->fib_Date = c->vol->dol_misc.dol_volume.dol_VolumeDate;
    } else {
        if (!o->rsec) {
            struct CdfsObj p = { o->plba, o->psize, 0, 0, 0, 0, 2, 0 }, f;
            ULONG pos = 0;
            while ((r = cdfs_dir_next(c, &p, &pos, &f)) && f.lba != o->lba)
                ;
            if (!r)
                return ERROR_OBJECT_NOT_FOUND;
            o->rsec = f.rsec;
            o->roff = f.roff;
        }
        if (!(r = cdfs_sector(c, o->rsec)))
            return ERROR_NOT_A_DOS_DISK;
        cdfs_fill_fib(c, fib, r + o->roff);
    }
    fib->fib_DiskKey = 0;                       /* ExNext starts at the top */
    return 0;
}

static BPTR cdfs_new_lock(struct Cdfs *c, struct CdfsObj *o, LONG access)
{
    struct CdfsLock *l = (struct CdfsLock *)AllocMem(sizeof *l, MEMF_PUBLIC | MEMF_CLEAR);
    if (!l)
        return 0;
    l->fl.fl_Key = o->lba;
    l->fl.fl_Access = access;
    l->fl.fl_Task = c->port;
    l->fl.fl_Volume = MKBADDR(c->vol);
    l->o = *o;
    c->locks++;
    return MKBADDR(l);
}

/* The object a lock names; the root for none. */
static struct CdfsObj *cdfs_lock_obj(struct Cdfs *c, BPTR lock)
{
    return lock ? &((struct CdfsLock *)BADDR(lock))->o : &c->root;
}

/* Whether two objects are the same one. Empty files can share a start
   sector, so files are told apart by their records; a directory's may not
   be known yet, but its start sector is its own. */
static int cdfs_same_obj(const struct CdfsObj *a, const struct CdfsObj *b)
{
    return a->vol == b->vol && a->lba == b->lba && a->dir == b->dir &&
           (a->dir || (a->rsec == b->rsec && a->roff == b->roff));
}

static void cdfs_reply(struct Cdfs *c, struct DosPacket *dp, LONG r1, LONG r2)
{
    struct MsgPort *to = dp->dp_Port;
    struct Message *m = dp->dp_Link;
    dp->dp_Res1 = r1;
    dp->dp_Res2 = r2;
    dp->dp_Port = c->port;
    m->mn_Node.ln_Name = (char *)dp;
    PutMsg(to, m);
}

static LONG cdfs_file_read(struct Cdfs *c, struct CdfsFile *f, UBYTE *d, ULONG len, LONG *err)
{
    ULONG done = 0;
    if (len > f->o.size - f->pos)
        len = f->o.size - f->pos;
    while (done < len) {
        ULONG off = f->pos & (CDFS_SECTOR - 1), sec = f->o.lba + (f->pos >> 11), n = len - done;
        if (!off && n >= CDFS_SECTOR) {
            n &= ~(CDFS_SECTOR - 1);
            if (cdfs_read(c, sec, d + done, n))
                break;
        } else {
            UBYTE *b = cdfs_sector(c, sec);
            if (!b)
                break;
            if (n > CDFS_SECTOR - off)
                n = CDFS_SECTOR - off;
            memcpy(d + done, b + off, n);
        }
        done += n;
        f->pos += n;
    }
    if (done < len) {
        *err = ERROR_NOT_A_DOS_DISK;
        return -1;
    }
    return done;
}

/* Whether o's disc is in the drive. */
static LONG cdfs_check(struct Cdfs *c, struct CdfsObj *o)
{
    return !c->vol ? ERROR_NO_DISK : o->vol != c->vol ? ERROR_DEVICE_NOT_MOUNTED : 0;
}

/* A lock or file is gone: an old disc's volume goes too with its last one. */
static void cdfs_release(struct Cdfs *c, struct CdfsObj *o)
{
    if (o->vol == c->vol)
        c->locks--;
    else if (o->vol == c->old && !--c->oldlocks) {
        c->rem = c->old;
        c->old = 0;
    }
}

/* One packet; returns its first result, *err its second. */
static LONG cdfs_packet(struct Cdfs *c, struct DosPacket *dp, LONG *err)
{
    LONG a1 = dp->dp_Arg1, a2 = dp->dp_Arg2, a3 = dp->dp_Arg3;
    struct CdfsObj o;
    switch (dp->dp_Type) {
    case ACTION_IS_FILESYSTEM:
    case ACTION_FLUSH:
    case ACTION_INHIBIT:
        return DOSTRUE;
    case ACTION_CURRENT_VOLUME:
        return MKBADDR(c->vol);
    case ACTION_LOCATE_OBJECT:
        o = *cdfs_lock_obj(c, a1);
        if ((*err = cdfs_check(c, &o)) || (*err = cdfs_locate(c, &o, (UBYTE *)BADDR(a2))))
            return 0;
        return cdfs_new_lock(c, &o, a3);
    case ACTION_COPY_DIR:
        if (!a1)
            return 0;
        /* fall through */
    case ACTION_COPY_DIR_FH:
        o = dp->dp_Type == ACTION_COPY_DIR ? *cdfs_lock_obj(c, a1) : ((struct CdfsFile *)a1)->o;
        if ((*err = cdfs_check(c, &o)))
            return 0;
        return cdfs_new_lock(c, &o, SHARED_LOCK);
    case ACTION_FREE_LOCK:
        if (a1) {
            cdfs_release(c, cdfs_lock_obj(c, a1));
            FreeMem(BADDR(a1), sizeof(struct CdfsLock));
        }
        return DOSTRUE;
    case ACTION_PARENT:
    case ACTION_PARENT_FH:
        o = dp->dp_Type == ACTION_PARENT ? *cdfs_lock_obj(c, a1) : ((struct CdfsFile *)a1)->o;
        if ((*err = cdfs_check(c, &o)) || !cdfs_up(c, &o))
            return 0;                           /* the root has none */
        return cdfs_new_lock(c, &o, SHARED_LOCK);
    case ACTION_SAME_LOCK:
        return cdfs_same_obj(cdfs_lock_obj(c, a1), cdfs_lock_obj(c, a2)) ? DOSTRUE : DOSFALSE;
    case ACTION_EXAMINE_OBJECT:
    case ACTION_EXAMINE_FH:
        o = dp->dp_Type == ACTION_EXAMINE_OBJECT ? *cdfs_lock_obj(c, a1) : ((struct CdfsFile *)a1)->o;
        if ((*err = cdfs_check(c, &o)) || (*err = cdfs_examine(c, &o, (struct FileInfoBlock *)BADDR(a2))))
            return DOSFALSE;
        if (dp->dp_Type == ACTION_EXAMINE_OBJECT && a1)
            cdfs_lock_obj(c, a1)->rsec = o.rsec, cdfs_lock_obj(c, a1)->roff = o.roff;
        return DOSTRUE;
    case ACTION_EXAMINE_NEXT: {
        struct FileInfoBlock *fib = (struct FileInfoBlock *)BADDR(a2);
        ULONG pos = fib->fib_DiskKey;
        UBYTE *r;
        o = *cdfs_lock_obj(c, a1);
        if ((*err = cdfs_check(c, &o)))
            return DOSFALSE;
        if (!o.dir || !(r = cdfs_dir_next(c, &o, &pos, 0))) {
            *err = ERROR_NO_MORE_ENTRIES;
            return DOSFALSE;
        }
        cdfs_fill_fib(c, fib, r);
        fib->fib_DiskKey = pos;
        return DOSTRUE;
    }
    case ACTION_FINDINPUT:
    case ACTION_FINDUPDATE:                     /* a file that is there; writes fail */
    case ACTION_FH_FROM_LOCK: {
        struct FileHandle *fh = (struct FileHandle *)BADDR(a1);
        struct CdfsFile *f;
        o = *cdfs_lock_obj(c, a2);
        if ((*err = cdfs_check(c, &o)) ||
            (dp->dp_Type != ACTION_FH_FROM_LOCK && (*err = cdfs_locate(c, &o, (UBYTE *)BADDR(a3)))))
            return DOSFALSE;
        if (o.dir) {
            *err = ERROR_OBJECT_WRONG_TYPE;
            return DOSFALSE;
        }
        if (!(f = (struct CdfsFile *)AllocMem(sizeof *f, MEMF_PUBLIC | MEMF_CLEAR))) {
            *err = ERROR_NO_FREE_STORE;
            return DOSFALSE;
        }
        f->o = o;
        fh->fh_Arg1 = (LONG)f;
        if (dp->dp_Type == ACTION_FH_FROM_LOCK)
            FreeMem(BADDR(a2), sizeof(struct CdfsLock));       /* the file takes its count */
        else
            c->locks++;
        return DOSTRUE;
    }
    case ACTION_READ:
        if ((*err = cdfs_check(c, &((struct CdfsFile *)a1)->o)))
            return -1;
        return cdfs_file_read(c, (struct CdfsFile *)a1, (UBYTE *)a2, a3, err);
    case ACTION_SEEK: {
        struct CdfsFile *f = (struct CdfsFile *)a1;
        LONG old = f->pos, to = a2 + (a3 == OFFSET_BEGINNING ? 0 : a3 == OFFSET_END ? (LONG)f->o.size : old);
        if ((*err = cdfs_check(c, &f->o)))
            return -1;
        if (to < 0 || (ULONG)to > f->o.size) {
            *err = ERROR_SEEK_ERROR;
            return -1;
        }
        f->pos = to;
        return old;
    }
    case ACTION_END:
        cdfs_release(c, &((struct CdfsFile *)a1)->o);
        FreeMem((APTR)a1, sizeof(struct CdfsFile));
        return DOSTRUE;
    case ACTION_INFO:
        a1 = a2;
        /* fall through */
    case ACTION_DISK_INFO: {
        struct InfoData *id = (struct InfoData *)BADDR(a1);
        memset(id, 0, sizeof *id);
        id->id_DiskState = ID_WRITE_PROTECTED;
        id->id_NumBlocks = id->id_NumBlocksUsed = c->blocks;
        id->id_BytesPerBlock = CDFS_SECTOR;
        id->id_DiskType = c->vol ? ID_DOS_DISK : ID_NO_DISK_PRESENT;
        id->id_VolumeNode = MKBADDR(c->vol);
        id->id_InUse = c->locks;
        return DOSTRUE;
    }
    case ACTION_DELETE_OBJECT:
    case ACTION_RENAME_OBJECT:
    case ACTION_CREATE_DIR:
    case ACTION_SET_PROTECT:
    case ACTION_SET_COMMENT:
    case ACTION_SET_DATE:
    case ACTION_FINDOUTPUT:
    case ACTION_WRITE:
    case ACTION_RENAME_DISK:
        *err = ERROR_DISK_WRITE_PROTECTED;
        return dp->dp_Type == ACTION_WRITE ? -1 : DOSFALSE;
    }
    *err = ERROR_ACTION_NOT_KNOWN;
    return DOSFALSE;
}

/* The primary volume descriptor: the first of type 1 in the set that starts
   at sector 16 (a boot record may come before it). */
static UBYTE *cdfs_pvd(struct Cdfs *c)
{
    ULONG s;
    UBYTE *p;
    for (s = 16; s < 32 && (p = cdfs_sector(c, s)) && cdfs_same(p + 1, "CD001", 5) && p[0] != 255; s++)
        if (p[0] == 1)
            return p;
    return 0;
}

/* Tells Workbench a disc came or went. */
static void cdfs_event(struct Cdfs *c, UBYTE cls)
{
    struct InputEvent ie;
    if (!c->inp.io_Device)
        return;
    memset(&ie, 0, sizeof ie);
    ie.ie_Class = cls;
    c->inp.io_Command = IND_WRITEEVENT;
    c->inp.io_Data = &ie;
    c->inp.io_Length = sizeof ie;
    DoIO((struct IORequest *)&c->inp);
}

/* The disc in the drive: its volume, or the last disc's again if it is the
   same one (same name and date), so its locks work again. */
static void cdfs_mount(struct Cdfs *c)
{
    struct DosList *v;
    struct DateStamp ds;
    UBYTE *p, *on;
    char name[33];
    int k, n = 0;
    c->bufsec = ~0UL;
    if (!(p = cdfs_pvd(c)))
        return;
    cdfs_set_obj(&c->root, p + 156);
    c->blocks = CDFS_BE32(p + 84);
    for (k = 0; k < 32; k++)                    /* volume ID, without trailing spaces */
        if ((name[k] = p[40 + k]) != ' ' && name[k])
            n = k + 1;
    if (!n)
        name[n++] = 'C', name[n++] = 'D';       /* no volume ID */
    name[n] = 0;
    cdfs_iso_date(p + 156 + 18, &ds);
    if ((v = c->old) && (on = (UBYTE *)BADDR(v->dol_Name))[0] == n && cdfs_same(on + 1, name, n) &&
        cdfs_same((UBYTE *)&v->dol_misc.dol_volume.dol_VolumeDate, (char *)&ds, sizeof ds)) {
        c->old = 0;
        c->locks = c->oldlocks;
    } else {
        if (!(v = (struct DosList *)MakeDosEntry((STRPTR)name, DLT_VOLUME)))
            return;
        v->dol_misc.dol_volume.dol_DiskType = ID_DOS_DISK;
        v->dol_misc.dol_volume.dol_VolumeDate = ds;
        c->add = 1;
        c->locks = 0;
    }
    v->dol_Task = c->port;
    c->vol = c->root.vol = v;
    cdfs_event(c, IECLASS_DISKINSERTED);
}

/* The disc went: its volume stays, not mounted, while it has locks. */
static void cdfs_unmount(struct Cdfs *c)
{
    struct DosList *v = c->vol;
    v->dol_Task = 0;
    c->vol = c->root.vol = 0;
    if (c->locks) {
        c->old = v;                             /* an older one stays as it is */
        c->oldlocks = c->locks;
    } else
        c->rem = v;
    cdfs_event(c, IECLASS_DISKREMOVED);
}

/* Volumes on and off the DOS list, when it is free: a handler must not
   wait for it, DOS may be waiting for us. */
static void cdfs_dos_list(struct Cdfs *c)
{
    if ((c->add || c->rem) && (ULONG)AttemptLockDosList(LDF_VOLUMES | LDF_WRITE) > 1) {
        if (c->rem) {
            RemDosEntry(c->rem);
            FreeDosEntry(c->rem);
            c->rem = 0;
        }
        if (c->add) {
            AddDosEntry(c->vol);
            c->add = 0;
        }
        UnLockDosList(LDF_VOLUMES | LDF_WRITE);
    }
}

/* Every second: a disc out, a new one in. */
static void cdfs_poll(struct Cdfs *c)
{
    int in;
    if (c->add || c->rem)
        return;                                 /* the DOS list first */
    c->io.io_Command = TD_CHANGESTATE;
    in = !DoIO((struct IORequest *)&c->io) && !c->io.io_Actual;
    c->io.io_Command = TD_CHANGENUM;
    DoIO((struct IORequest *)&c->io);
    if (!in || c->io.io_Actual != c->changes) {
        if (c->vol)
            cdfs_unmount(c);
        c->changes = c->io.io_Actual;
        c->tried = 0;
    }
    if (in && !c->vol && !c->tried) {
        c->tried = 1;
        cdfs_mount(c);
    }
}

static void cdfs_tick(struct Cdfs *c)
{
    c->treq.tr_node.io_Command = TR_ADDREQUEST;
    c->treq.tr_time.tv_secs = 1;
    c->treq.tr_time.tv_micro = 0;
    SendIO((struct IORequest *)&c->treq);
}

static void cdfs_init_port(struct MsgPort *mp, struct Task *me)
{
    mp->mp_Node.ln_Type = NT_MSGPORT;
    mp->mp_SigBit = AllocSignal(-1);
    mp->mp_SigTask = me;
    mp->mp_MsgList.lh_Head = (struct Node *)&mp->mp_MsgList.lh_Tail;
    mp->mp_MsgList.lh_Tail = 0;
    mp->mp_MsgList.lh_TailPred = (struct Node *)&mp->mp_MsgList.lh_Head;
}

/* The handler process. DOS sends the startup packet first. */
static void cdfs_main(void)
{
    struct Process *me = (struct Process *)FindTask(0);
    struct Cdfs cd, *c = &cd;
    struct DosPacket *dp;
    struct FileSysStartupMsg *fssm;
    struct DeviceNode *dn;
    struct Message *m;

    memset(c, 0, sizeof cd);
    c->port = &me->pr_MsgPort;
    WaitPort(c->port);
    m = (struct Message *)GetMsg(c->port);
    dp = (struct DosPacket *)m->mn_Node.ln_Name;
    fssm = (struct FileSysStartupMsg *)BADDR(dp->dp_Arg2);
    dn = (struct DeviceNode *)BADDR(dp->dp_Arg3);

    cdfs_init_port(&c->ioport, &me->pr_Task);
    cdfs_init_port(&c->tport, &me->pr_Task);
    c->io.io_Message.mn_ReplyPort = c->inp.io_Message.mn_ReplyPort = &c->ioport;
    c->treq.tr_node.io_Message.mn_ReplyPort = &c->tport;
    if (!(DOSBase = (struct DosLibrary *)OpenLibrary((STRPTR)"dos.library", 36)) ||
        !(c->buf = (UBYTE *)AllocMem(CDFS_SECTOR, CDFS_BUFMEM)) ||
        OpenDevice((STRPTR)CDFS_DEVICE, fssm->fssm_Unit, (struct IORequest *)&c->io, 0) ||
        OpenDevice((STRPTR)CDFS_TIMER, UNIT_VBLANK, (struct IORequest *)&c->treq, 0)) {
        cdfs_reply(c, dp, DOSFALSE, ERROR_NO_FREE_STORE);
        return;                                 /* resources stay: this is rare */
    }
    OpenDevice((STRPTR)"input.device", 0, (struct IORequest *)&c->inp, 0);
    if (c->inp.io_Error)
        c->inp.io_Device = 0;
    c->io.io_Command = TD_CHANGENUM;
    DoIO((struct IORequest *)&c->io);
    c->changes = c->io.io_Actual;
    c->tried = 1;
    cdfs_mount(c);
    dn->dn_Task = c->port;
    cdfs_reply(c, dp, DOSTRUE, 0);
    cdfs_tick(c);
    for (;;) {
        cdfs_dos_list(c);
        Wait(1UL << c->port->mp_SigBit | 1UL << c->tport.mp_SigBit);
        while ((m = (struct Message *)GetMsg(c->port))) {
            LONG err = 0, r;
            dp = (struct DosPacket *)m->mn_Node.ln_Name;
            r = cdfs_packet(c, dp, &err);
            cdfs_reply(c, dp, r, err);
        }
        if (GetMsg(&c->tport)) {
            cdfs_poll(c);
            cdfs_tick(c);
        }
    }
}

/* A seglist for DOS to start the handler from: a jump into the driver. */
static ULONG cdfs_seg[4];

static BPTR cdfs_seglist(void)
{
    ULONG a = (ULONG)cdfs_main;
    cdfs_seg[0] = sizeof cdfs_seg;
    cdfs_seg[2] = 0x4EF90000UL | a >> 16;       /* jmp a.l */
    cdfs_seg[3] = a << 16;
    CacheClearU();
    return MKBADDR(&cdfs_seg[1]);
}
