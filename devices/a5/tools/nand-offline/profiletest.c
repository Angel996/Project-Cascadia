#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "sftl.h"
#include "rung6.c"

struct context_fixture {
    u8 *data;
    u8 *meta;
    u32 nlbas;
};

static int context_read(void *hw, unsigned int bank, unsigned int block, unsigned int page,
                        bool slc, u8 *data, u8 *meta, u8 *status)
{
    struct context_fixture *f = hw;
    u32 index = page * SFTL_BANKS + bank;

    assert(block == 1 && !slc && index * SFTL_LBAS_PER_PAGE < f->nlbas);
    memcpy(data, f->data + index * SFTL_PAGE_SIZE, SFTL_PAGE_SIZE);
    memcpy(meta, f->meta + index * SFTL_META_PAGE, SFTL_META_PAGE);
    *status = SFTL_ST_OK;
    return 0;
}

static void check_context(void)
{
    struct context_fixture f = {
        .data = malloc(SFTL_CTX_MAX_PAGES * SFTL_PAGE_SIZE),
        .meta = malloc(SFTL_CTX_MAX_PAGES * SFTL_META_PAGE),
    };
    static const struct sftl_ops ops = { .read_page = context_read };
    struct sftl *fs = calloc(1, sizeof(*fs));
    u32 last = SFTL_NUM_SB - 1;
    u32 last_count = (SFTL_CTX_TREE_VBA - sftl_geo.sec_lbas[4]) * SFTL_LBA_SIZE + 4 * last;

    assert(fs && f.data && f.meta);
    assert(!sftl_init(fs, &ops, &f));
    fs->ctx_sb = 1;
    fs->ctx_weave = 100;
    fs->total_lbas = SFTL_TOTAL_LBAS;
    assert(!sftl_map_init(&fs->map, fs->total_lbas));
    assert(!sftl_map_set(&fs->map, 100, sftl_vba(2, 3)));
    fs->shape[1].width = SFTL_BANKS;
    for (u32 bank = 0; bank < SFTL_BANKS; bank++)
        fs->shape[1].bank[bank] = bank;
    fs->stats[0] = 42;
    fs->useq[last].count = 7;
    fs->reads[last] = 9;
    assert(!sftl_ctx_build(fs, fs->ctx_sb, fs->ctx_weave, f.data, f.meta, &f.nlbas));
    fs->ctx_lbas = f.nlbas;
    assert(!golden(fs));
    sftl_put32(f.data, 2);
    sftl_put32(f.data + 8, 2);
    assert(!golden(fs));
    f.data[last_count] ^= 1;
    assert(golden(fs) == 1);
    sftl_exit(fs);
    free(fs);
    free(f.data);
    free(f.meta);
}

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
    check_context();
}

int main(int argc, char **argv)
{
    u8 primary[4096], backup[4096];
    struct sftl_lwvm map;
    FILE *in;

    assert(argc == 1 || argc == 3);
    profile(1064, 256, 128, 1055, 24, 32);
    profile(2088, 128, 64, 2079, 32, 16);
    assert(sftl_geo_select(2088, 256, 64) != 0);
    if (argc == 1)
        return 0;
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
