# P105 eight-bank NAND support

This change set adds support for the tested iPad mini 1 (P105AP) 32 GB PPN configuration with firmware `030800P`, eight banks, 2,088 blocks per bank, 128 MLC pages and 64 SLC pages per block. The VFL reports 2,084 superblocks for this profile. It retains the existing four-bank profiles, including the 16 GB reference package and four-bank `030800P` configuration.

The 8-bank profile is specific to these measured parameters. It does not imply support for every 32 GB package, other firmware identifiers, or a 64 GB device. Stop before mounting or writing when the detected firmware, bank count, block/page geometry, capacity, or VFL profile differs.

## Implementation

The PPN driver recognizes the eight-bank `030800P` layout and keeps program/erase behind the existing controller write gate. SFTL selects its bank-width profile at runtime, parses the matching VFL tables and capacity, and uses the corrected context, replay, map, and writer paths. The block layer continues to require its independent FTL write gate and a named writable LwVM volume. Only the explicitly selected Linux volume may be writable. System and Data stay read-only.

LwVM geometry is derived from media size. The synthetic regression covers 16, 32, and 64 GB media and verifies backup-header LBAs of 4095, 8191, and 16383 respectively. Those parser cases do not certify physical NAND support for all capacities.

Build from a clean Cascadia checkout using the existing A5 kernel build workflow. Use a standard Alpine bootstrap or package-based rootfs build. Do not copy a machine-specific filesystem image. Select the unique Wi-Fi MAC per device through Cascadia's existing `WIFI_MAC` firmware-generation mechanism. Never bake an address, network configuration, device identifier, firmware binary, or user rootfs into source.

## Tests

Run the synthetic suite with:

```sh
make -C devices/a5/tests/nand-eight-bank test
```

`vfltest` exercises generated VFL tables, the eight-bank profile, rollover pointers, malformed pointers, and the four-bank path. `lwvmgeometrytest` builds synthetic headers for 16/32/64 GB capacities. `writercowtest` compiles the production portable SFTL mapping, mount, serialization, LwVM, and writer source against a sparse COW NAND model. It exercises four- and eight-bank allocation, writes and overwrites, cross-bank placement, readback, garbage collection, erase/program failure handling, context reload, and replay after an interrupted context commit. The model enforces NAND page-program ordering and erased-page rules.

These host tests are synthetic. They do not prove that an arbitrary physical NAND package is compatible. Hardware testing completed on one four-bank 16 GB P105 and one eight-bank 32 GB P105 with the configurations above. The eight-bank device mounted real iOS logical data read-only, then booted Alpine from the Linux LwVM volume. The R14 configuration enables ext4 journaling and read-write mounting for the Linux volume, while System and Data remain protected. A post-reboot persistent-file test is not independently verified by the source artifacts reviewed for this patch. This is limited hardware evidence, not a guarantee of safe recovery from arbitrary controller, power, or media failures.

## Installation and recovery risks

The iOS System, iOS Data, Linux volume, and FTL metadata share one physical NAND device. A valid LwVM header does not make the underlying metadata independent. Before installation, verify the exact package/profile and both LwVM header copies, preserve the available FTL/LwVM metadata, and keep the writer disabled until the Linux-only volume plan has been reviewed. Any write failure or mapping inconsistency is a stop condition. Do not retry, erase, or attempt an automatic rollback against uncertain FTL state.

A normal iOS user-data backup is not a raw NAND recovery image. If FTL metadata is damaged, recovery may require a separately validated raw-media procedure and can remain impossible. Keep the existing iOS boot path unchanged until the standalone Linux boot has been validated. Physical writes require a separately reviewed authorization and plan.

## License and attribution

Project Cascadia is GPL-2.0. These changes retain the source files' license notices and upstream attribution. The SFTL format and initial write-path work retain the credit in the source headers. Related upstream work is tracked in [PR #68](https://github.com/rzxvx/Project-Cascadia/pull/68) and [PR #99](https://github.com/rzxvx/Project-Cascadia/pull/99). This branch is a follow-up stacked on PR #99 and has not been pushed or submitted.
