#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "sftl.h"

static void profile(u32 blocks, u32 pages, u32 slc, u32 expected_sbs,
                    u32 tree_start, u32 tree_min)
{
    struct sftl *fs = calloc(1, sizeof(*fs));
    assert(fs);
    assert(sftl_geo_select(blocks, pages, slc) == 0);
    assert(SFTL_NUM_SB == expected_sbs);
    assert(SFTL_CTX_TREE_VBA == tree_start && SFTL_TREE_LBAS == tree_min);
    assert(SFTL_LBAS_PER_SB == 16 * pages);
    for (u32 width = 1; width <= SFTL_BANKS; width++) {
        for (u32 i = 0; i < width; i++)
            fs->shape[1].bank[i] = SFTL_BANKS - i - 1;
        fs->shape[1].width = width;
        fs->shape[2] = fs->shape[1];
        for (u32 offset = 0; offset < width * pages * SFTL_LBAS_PER_PAGE; offset++) {
            u32 bank, page, slot;
            assert(sftl_locate(fs, sftl_vba(1, offset), &bank, &page, &slot));
            assert(bank == SFTL_BANKS - ((offset / 4) % width) - 1);
            assert(page == offset / (width * 4));
            assert(slot == offset % 4);
        }
        u32 bank, page, slot;
        if (width < SFTL_BANKS)
            assert(!sftl_locate(fs, sftl_vba(1, width * pages * 4), &bank, &page, &slot));
        assert(sftl_locate(fs, sftl_vba(2, 0), &bank, &page, &slot));
        assert(bank == SFTL_BANKS - 1 && page == 0 && slot == 0);
        assert(!sftl_locate(fs, sftl_vba(expected_sbs, 0), &bank, &page, &slot));
    }
    printf("%u/%u/%u geometry, all dense bank widths, last-page and superblock boundaries OK\n",
           blocks, pages, slc);
    free(fs);
}

int main(int argc, char **argv)
{
    u8 primary[4096], backup[4096];
    struct sftl_lwvm map;
    FILE *in;

    assert(argc == 3);
    profile(1064, 256, 128, 1055, 24, 32);
    profile(2088, 128, 64, 2079, 32, 16);
    assert(sftl_geo_select(2088, 256, 64) != 0);
    in = fopen(argv[1], "rb");
    assert(in && fread(primary, 1, sizeof(primary), in) == sizeof(primary));
    fclose(in);
    in = fopen(argv[2], "rb");
    assert(in && !fseek(in, 4096, SEEK_SET));
    assert(fread(backup, 1, sizeof(backup), in) == sizeof(backup));
    fclose(in);
    assert(!sftl_lwvm_parse(primary, backup, &map));
    assert(map.nparts == 2);
    assert(map.part[0].nlbas == 534620u);
    assert(map.part[1].nlbas > 1238948u);
    for (u32 part = 0; part < map.nparts; part++) {
        const struct sftl_part *p = &map.part[part];
        for (u32 i = 4096; i < p->nlbas; i += 4096) {
            u32 previous, next;
            assert(!sftl_part_lba(p, i-1, &previous));
            assert(!sftl_part_lba(p, i, &next));
            assert(previous % 4096 == 4095 && next % 4096 == 0);
        }
    }
    backup[42] ^= 1;
    assert(sftl_lwvm_parse(primary, backup, &map));
    puts("Captured iOS LwVM headers parse, both volumes cross every chunk, mismatched copy rejected");
    return 0;
}
