# romcdfs

A small read-only ISO 9660 file system for AmigaOS, made to fit in the boot
ROM of a SCSI controller. A driver includes `cdfs.c` and can then boot from a
CD, and read it, when the system has no CD file system of its own.

It is shared by:

- [mtec-mastercard](https://github.com/fboldog/mtec-mastercard) (fboldog), where it comes from
- [GVPSCSI](https://github.com/lainejones/GVPSCSI) (Laine Jones)

GVPSCSI builds with it since 1.0.1. mtec-mastercard still carries its own copy.

## What it does

- Plain ISO 9660 names: `;1` and a trailing `.` are dropped, upper and lower
  case are the same.
- Directories, files and their dates; what DOS, the Shell and Workbench need
  to boot from a CD and read it.
- Disc changes: the drive is asked every second. A disc taken out while a
  program has a file or a lock on it can be put back, and the program goes on.
- No Rock Ridge, no Joliet, no audio, and nothing is written.

It needs Kickstart 2.0 (dos.library 36). It should run on a plain 68000, but
that has not been tested.

## Using it

Add the repository as a submodule and include the file once, from C:

```c
#include "romcdfs/cdfs.c"
```

Every project supplies its own `cdfs_host.h` somewhere on the include path:

| Name | |
| --- | --- |
| `CDFS_DEVICE` | required: the name of the device to read from (a string or a `char` array) |
| `CDFS_TIMER` | optional: `"timer.device"`, if the driver already has that string |
| `CDFS_BUFMEM` | optional: the memory flags for the one-sector buffer, `MEMF_PUBLIC` unless set. A board whose DMA reaches only 16 MB sets `MEMF_24BITDMA \| MEMF_PUBLIC` |

The file calls exec and dos by their usual names, plus `memset` and `memcpy`.
A driver with its own call stubs includes them in `cdfs_host.h` too;
`DOSBase` is defined by `cdfs.c` just before. For mtec-mastercard that is:

```c
#define CDFS_DEVICE dev_name
#define CDFS_TIMER  timer_name
#include "gen/cdfsstubs.h"
```

and for GVPSCSI:

```c
#define CDFS_DEVICE gv_devname
#define CDFS_BUFMEM (MEMF_24BITDMA | MEMF_PUBLIC)
```

Two functions are for the driver; everything else is `static` too and
starts with `cdfs_`:

- `cdfs_seglist()` returns a seglist for the boot node's `dn_SegList`. Set
  `dn_GlobalVec` to -1 and give it 8192 bytes of stack.
- `cdfs_main()` is the handler process itself, for a driver that makes its
  own seglist.

The device has to support `CMD_READ`, `TD_CHANGESTATE` and `TD_CHANGENUM`,
with 2048-byte sectors, and must not be expunged while the handler runs.

## Versions

`cdfs.c` has a version number (`CDFS_VERSION`, `CDFS_REVISION`), and every
version is a git tag (`v1.1`). It goes up when the file behaves differently
or asks something else of `cdfs_host.h`; changes to this README or the tests
alone do not count. [CHANGELOG.md](CHANGELOG.md) says what each one brought.
Point the submodule at a tag, and name the version in your own change log.

## Tests

`test/mkiso.py` writes a small test disc and `test/cdfstest.c` checks the file
system on it. With `SWAP` and three discs (volumes `CDFSTEST`, `DISCB`,
`DISCC`) it also changes discs: in WinUAE by itself, on a real machine with
a command you give it (see the top of `cdfstest.c`).

Passed on 15 December 2026 in WinUAE (68030, Kickstart 3.2), in GVPSCSI's ROM:
all checks with disc changes, files copied from a 280 MB CD, and booting from
a CD. mtec-mastercard's ROM driver compiles with it, but has not been run.
On 18 December 2026 the same checks, with disc changes, passed on a real
A500 with a GVP A530 and a BlueSCSI (68EC030), with the file loaded by
`Mount`. Not tested yet: a plain 68000, a real CD-ROM drive.

## Known limits

- Only the last disc taken out with files or locks on it can come back. If a
  second one is taken out the same way, the first one's volume stays in the
  DOS list, unusable, until the next reset.

## Licence and credits

BSD-2-Clause, see [LICENSE](LICENSE).

Written by Ferenc Boldog (fboldog) for mtec-mastercard. It is based on
[ODFileSystem](https://github.com/reinauer/ODFileSystem) by Stefan Reinauer
(BSD-2-Clause, see [LICENSE.ODFileSystem](LICENSE.ODFileSystem)), which is
where the ISO 9660 code comes from.
