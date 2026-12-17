/* SPDX-License-Identifier: GPL-2.0-only */
/* Synthetic media-derived LwVM geometry regression. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sftl.h"

#define HEADER_SIZE 4096u
#define MAP_OFF 0x800u
#define MAP_FREE 0xf111u

static void put64(u8 *p, u64 value)
{
    sftl_put32(p, (u32)value);
    sftl_put32(p + 4, (u32)(value >> 32));
}

static void make_header(u8 *header, u64 media_size, u32 chunk_lbas)
{
    u32 chunks = (u32)((media_size + (u64)chunk_lbas * SFTL_LBA_SIZE - 1) /
                       ((u64)chunk_lbas * SFTL_LBA_SIZE));
    memset(header, 0, HEADER_SIZE);
    sftl_put32(header, 0xcf88906au);
    put64(header + 0x20, media_size);
    sftl_put32(header + 0x28, 1);
    put64(header + 0x200 + 32, 0);
    put64(header + 0x200 + 40, media_size);
    for (u32 i = 0; i < SFTL_LWVM_CHUNKS; i++)
        sftl_put16(header + MAP_OFF + 2 * i, i < chunks ? (u16)i : MAP_FREE);
    sftl_put32(header + 0x2c, sftl_crc32(header, HEADER_SIZE));
}

static void check_size(u64 bytes, u32 expected_chunk)
{
    u8 header[HEADER_SIZE];
    struct sftl_lwvm vm;
    u32 lba;

    assert(sftl_lwvm_backup_lba(bytes) == expected_chunk - 1);
    make_header(header, bytes, expected_chunk);
    assert(!sftl_lwvm_parse(header, header, &vm));
    assert(vm.part[0].chunk_lbas == expected_chunk);
    assert(vm.part[0].nlbas == bytes / SFTL_LBA_SIZE);
    assert(!sftl_part_lba(&vm.part[0], expected_chunk - 1, &lba));
    assert(lba % expected_chunk == expected_chunk - 1);
    if (vm.part[0].nlbas > expected_chunk) {
        assert(!sftl_part_lba(&vm.part[0], expected_chunk, &lba));
        assert(lba % expected_chunk == 0);
    }
}

int main(void)
{
    check_size(16000000000ull, 4096);
    check_size(32000000000ull, 8192);
    check_size(64000000000ull, 16384);
    puts("Synthetic 16/32/64 GB LwVM geometry and backup-header translation PASS");
    return 0;
}
