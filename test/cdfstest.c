/* cdfstest.c - checks the CD file system on the discs mkiso.py makes.
 * Copyright (c) 2026 Laine Jones
 * SPDX-License-Identifier: BSD-2-Clause
 *
 *   cdfstest                  the disc CDFSTEST is in CD0:
 *   cdfstest SWAP a b c       also changes discs, in WinUAE: the host's paths
 *                             of three images with the volumes CDFSTEST, DISCB
 *                             and DISCC, and uae-configuration as T8/uae-configuration
 *   cdfstest SWAP a b c cmd   the same on a real machine: cmd is the command
 *                             that changes the disc, with %s where a, b or c
 *                             goes ("BlueSCSIToolbox DEVICE=x UNIT=3 SETCD=%s"
 *                             with the three CD numbers)
 *
 * m68k-amigaos-gcc -m68000 -Os -noixemul -Wall -Wno-pointer-sign -s -o cdfstest cdfstest.c
 */
#include <stdio.h>
#include <string.h>
#include <dos/dos.h>
#include <dos/dosextens.h>
#include <proto/dos.h>
#include <proto/exec.h>

static int bad;

static void ok(const char *what, int good)
{
    printf("%s  %s\n", good ? "ok  " : "FAIL", what);
    if (!good) bad++;
}

static LONG same(const char *a, const char *b)
{
    BPTR la = Lock((STRPTR)a, SHARED_LOCK), lb = Lock((STRPTR)b, SHARED_LOCK);
    LONG r = la && lb ? SameLock(la, lb) : 99;
    if (la) UnLock(la);
    if (lb) UnLock(lb);
    return r;
}

static const char *swapcmd = "T8/uae-configuration cdimage0 \"%s,image\"";

static void swap(const char *iso)
{
    char cmd[300];
    sprintf(cmd, swapcmd, iso);
    SystemTagList((STRPTR)cmd, NULL);
    Delay(50 * 12);
    printf("      disc: %s\n", iso);
}

static int listed(const char *name)
{
    struct DosList *d = LockDosList(LDF_VOLUMES | LDF_READ);
    int r = FindDosEntry(d, (STRPTR)name, LDF_VOLUMES) != NULL;
    UnLockDosList(LDF_VOLUMES | LDF_READ);
    return r;
}

int main(int argc, char **argv)
{
    struct Process *me = (struct Process *)FindTask(NULL);
    APTR win = me->pr_WindowPtr;
    static struct FileInfoBlock fib __attribute__((aligned(4)));
    char buf[64];
    BPTR f, l, p, l2, f2;
    LONG n;

    me->pr_WindowPtr = (APTR)-1;                        /* no requesters */
    ok("a file is itself", same("CD0:DATA.TXT", "CD0:data.txt") == LOCK_SAME);
    ok("an empty file is itself", same("CD0:EMPTY1", "CD0:EMPTY1") == LOCK_SAME);
    ok("two empty files differ", same("CD0:EMPTY1", "CD0:EMPTY2") != LOCK_SAME);
    ok("an empty file and the next one differ", same("CD0:EMPTY1", "CD0:DATA.TXT") != LOCK_SAME);
    ok("a directory is itself", same("CD0:DIR1", "CD0:DIR1") == LOCK_SAME);
    ok("the root is itself", same("CD0:", "CD0:DIR1//") == LOCK_SAME);
    ok("a directory is the one reached as a parent", same("CD0:DIR1", "CD0:DIR1/DIR2//") == LOCK_SAME);
    ok("directories differ", same("CD0:DIR1", "CD0:DIR1/DIR2") != LOCK_SAME);

    l = Lock("CD0:DIR1/DIR2/DEEP.TXT", SHARED_LOCK);
    p = l ? ParentDir(l) : 0;
    ok("a file's parent has its name", p && Examine(p, &fib) && !strcmp(fib.fib_FileName, "DIR2"));
    if (p) UnLock(p);
    if (l) UnLock(l);

    f = Open("CD0:DATA.TXT", MODE_READWRITE);
    ok("MODE_READWRITE opens a file", f != 0);
    if (f) {
        n = Read(f, buf, 8);
        ok("and reads it", n == 8 && !memcmp(buf, "CDFSTEST", 8));
        SetIoErr(0);
        n = Write(f, "x", 1);
        ok("and refuses to write it", n == -1 && IoErr() == ERROR_DISK_WRITE_PROTECTED);
        Close(f);
    }
    ok("MODE_READWRITE of no file fails", !(f = Open("CD0:NOFILE", MODE_READWRITE)));
    ok("MODE_NEWFILE fails", !(f = Open("CD0:NEW", MODE_NEWFILE)) && IoErr() == ERROR_DISK_WRITE_PROTECTED);

    if (argc >= 5 && !strcmp(argv[1], "SWAP")) {
        if (argc > 5) swapcmd = argv[5];
        f = Open("CD0:DATA.TXT", MODE_OLDFILE);
        n = f ? Read(f, buf, 8) : 0;
        ok("a file on the first disc", n == 8);
        swap(argv[3]);
        ok("the second disc is there", listed("DISCB"));
        ok("the first one's volume stays", listed("CDFSTEST"));
        ok("its file cannot be read", f && Read(f, buf, 8) == -1);
        swap(argv[2]);
        ok("the second volume is gone", !listed("DISCB"));
        ok("the first disc's file reads on", f && Read(f, buf, 8) == 8 && !memcmp(buf, " 0123456", 8));
        swap(argv[3]);
        f2 = Open("CD0:DATA.TXT", MODE_OLDFILE);
        l2 = Lock("CD0:DIR1", SHARED_LOCK);
        ok("a file and a lock on the second disc", f2 && l2);
        swap(argv[4]);
        ok("the third disc is there", listed("DISCC"));
        if (f) Close(f);                                /* two discs back */
        Delay(150);
        ok("the second volume stays: it has a file and a lock", listed("DISCB"));
        if (f2) Close(f2);
        Delay(150);
        ok("and with the lock only", listed("DISCB"));
        if (l2) UnLock(l2);
        Delay(150);
        ok("and goes with the lock", !listed("DISCB"));
        l = Lock("CD0:DATA.TXT", SHARED_LOCK);
        ok("the third disc works", l != 0);
        if (l) UnLock(l);
        printf("      the first volume is %s\n", listed("CDFSTEST") ? "still listed" : "gone");
    }
    me->pr_WindowPtr = win;
    printf("%s: %d failed\n", bad ? "FAILED" : "PASSED", bad);
    return bad ? 10 : 0;
}
