# Read-only PPN capture

Build `ppn_dump.ko` against the running read-only RAM kernel. After mounting
Swiss FTL read-only, load the module into that RAM kernel. It imports the PPN
read, geometry and lifetime functions. Selecting a range through
`/dev/ppndump` changes the module's in-memory cursor. Page program and erase
are absent from the module.

Run the capture on the host. Use a private destination and authenticated SSH
to the iPad:

    python3 capture.py --geometry 2088 128 64 /path/to/dump -- ssh -o BatchMode=yes root@ipad

This requires Python 3.11 or later on the host and `flock` and `timeout` on the
iPad. The command checks that the running kernel identifies as the read-only
build, both NAND write gates are closed, all three block devices report
read-only, and the probed package matches the selected geometry. It streams
data to the host. The iPad holds only a page buffer, status bytes and the
selector lock in RAM.

Each MLC segment is named `busB-cauC.bFIRST.bin`. Its `.bin.st` sidecar has
one status byte per page. The SLC row view has the same layout under
`slc/`, with the SLC page count per block. Bank order is
`2 × CAU + bus`. All physical blocks are included, even blocks the VFL
excludes or classifies as bad. The SLC VFL log preserves the four usage
tables used for that classification. The PPN driver also exposes the raw
package bitmap read during probe as
`/sys/bus/platform/devices/31200000.ppn/bad_block_bitmap`. Save a copy
alongside the capture when the running kernel provides it. It contains
`ceil(blocks / 8)` bytes per bank in the same order, with no padding
between banks. It is distinct from the VFL usage tables.

The raw page is 16,448 bytes, interleaved as four units of 1,024 data bytes,
16 metadata bytes, then 3,072 data bytes. A failed driver read has a
`0xee` status and a zero placeholder. Other status bytes are the package
responses. The 2088/128/64 capture requires 26,377,353,216 bytes plus
filesystem overhead.

The manifest records lengths, SHA-256 hashes and status counts. Rerun the
same command to resume an interrupted transfer on the same RAM boot. Add
`--verify` before the destination to read all segments again and compare the
payload and status checksums against the manifest and saved files. Stop any
other tool using the selector during acquisition. `dump.sh` is the
original 1064-block MLC-only wrapper.
