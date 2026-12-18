# Changes

## 1.1 (18.12.2026)

- `cdfs.c` includes `devices/trackdisk.h` itself (for `TD_CHANGESTATE` and
  `TD_CHANGENUM`). 1.0 only compiled where the driver around it had included
  that header already. No change in what it does.

## 1.0 (17.12.2026)

The first version. Against `MCDevice/cdfs.c` of mtec-mastercard at 32df502
(the first commit here):

- The driver around it supplies a `cdfs_host.h`: `CDFS_DEVICE`, and
  optionally `CDFS_TIMER`, `CDFS_BUFMEM` (the memory for the sector buffer)
  and its own call stubs. The file no longer needs `same()`, `NewList()`,
  `dev_name` or `timer_name` from the driver.
- All names start with `cdfs_` (functions), `Cdfs` (structures) or `CDFS_`.
- Fixed: `SameLock()` said two empty files were the same one when they share
  a start sector, and did not look at which disc a lock is on. Files are now
  compared by their directory records, and the discs are compared too.
- `MODE_READWRITE` opens a file that is there. Writing to it fails with -1
  and `ERROR_DISK_WRITE_PROTECTED` (a refused write returned 0 before).
- `test/cdfstest.c` and `test/mkiso.py`.
