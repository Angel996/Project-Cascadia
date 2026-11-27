# Offline tests for the Swiss FTL core

Spec section 8.1 against a raw NAND dump, plus the writer on an in-memory
overlay of the dump. The dump is only ever read.

    make
    ./nandtest "<dump-dir>" --write "<nand-backup>/I1"

`<dump-dir>` holds `bus{N}-cau{C}.b{S}.bin` and matching `.bin.st` sidecars
for all four banks. `S` is the first block in a segment. The original
`w0c` dump uses S = 0, 500, 1000. Segments must cover every MLC block
exactly once. Each page has 16,448 bytes, interleaved as four units of
1,024 data bytes, 16 metadata bytes, then 3,072 data bytes. The sidecar
holds one status byte per page in the same block and page order.

For 030800P set `NANDTEST_GEO=2088,128,64`. The `slc/` subdirectory must
contain explicit SLC reads of VFL blocks 2086 and 2087 in all four banks.
The original reference dump can use its legacy MLC-to-SLC view fallback.
The read-only acquisition tool in [nand-dump](../nand-dump) records both views.
Use `./nandtest "<dump-dir>" --check-input` to check segment coverage and
lengths before mounting the image.

The optional third argument to `--write` is a saved three-volume LwVM header
prefix. It is read as `<prefix>.header-0.bin` and
`<prefix>.header-4095.bin`, 4,096 bytes each, to check a planned or saved
Linux header. NAND data and VFL metadata come from the dump files.

The writer tests enforce on the overlay what the hardware requires: erase before
program, ascending pages in a block, no touching of non-FTL blocks. The tests
cover partial pages and siblings, close and BTOC, commit, crash replay, reclaim,
tree compaction and remount.

Use separate invocations for `--faults`, `--recover`, and
`--lwvm <old-header> <planned-header>`. Each starts with a new in-memory
overlay. The `--rung3` through `--rung7` modes also use this offline backend.

`make test` builds and runs `vfltest`, a synthetic 030800P regression that needs
no NAND dump or hardware. It checks per-profile geometry and last-superblock
mapping, both ordinary VFL pointers into block 2087 and the post-rollover
`0x8001`..`0x8004` pointers into block 2086, plus out-of-range pages, wrong
table sections and tables that are not older than their header. The current
device's four VFL banks were also read-only captured and passed the same
`sftl_load_vfl()` path; those device-specific captures are kept outside Git.

`profiletest` checks both supported PPN geometries across all dense bank widths,
the last page, superblock boundaries, and rebuilt context sections. With two
capture files it additionally tests LwVM chunk translation and the iOS
primary/backup headers. The second file must contain the LBA 4095 backup
header at byte offset 4096:

    make profiletest
    ./profiletest /path/to/disk-0-4.bin /path/to/disk-4094-4.bin

Credit: the format and the first write path on this package are the work of
crystal-lized.
