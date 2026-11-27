# Offline tests for the Swiss FTL core

Spec section 8.1 against a raw NAND dump, plus the writer on an in-memory
overlay of the dump. The dump is only ever read.

    make
    ./nandtest "<dump-dir>" --write "<nand-backup>/I1"

`<dump-dir>` holds `bus{N}-cau{C}.b{S}.bin` + `.st` for S = 0, 500, 1000 (the
`w0c` dump). The third argument is optional: a prefix of saved LwVM headers,
parsed as a check. Without `--write`, only the read-side tests run.

The writer tests enforce on the overlay what the hardware requires: erase before
program, ascending pages in a block, no touching of non-FTL blocks. The tests
cover partial pages and siblings, close and BTOC, commit, crash replay, reclaim,
tree compaction and remount.

`make test` builds and runs `vfltest`, a synthetic 030800P regression that needs
no NAND dump or hardware. It checks per-profile geometry and last-superblock
mapping, both ordinary VFL pointers into block 2087 and the post-rollover
`0x8001`..`0x8004` pointers into block 2086, plus out-of-range pages, wrong
table sections and tables that are not older than their header. The current
device's four VFL banks were also read-only captured and passed the same
`sftl_load_vfl()` path; those device-specific captures are kept outside Git.

Credit: the format and the first write path on this package are the work of
crystal-lized.
