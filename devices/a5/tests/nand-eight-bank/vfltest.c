/* SPDX-License-Identifier: GPL-2.0-only */
// SPDX-License-Identifier: GPL-2.0-only
/* Synthetic 030800P VFL rollover regression; performs no NAND I/O. */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sftl.h"

#define VFL_A 2086u
#define VFL_B 2087u
#define TABLE_A 0x8000u

struct image {
	int no_rollover;
	int bad_pointer;
	int bad_section;
	int bad_sequence;
	u32 banks;
};

static u32 image_banks(const struct image *im)
{
	return im->banks ? im->banks : SFTL_BANKS;
}

static void make_header(u8 *data, bool rollover, struct image *im)
{
	u32 i;

	memset(data, 0xff, SFTL_PAGE_SIZE);
	sftl_put32(data, 0xffffffffu);
	sftl_put32(data + 4, image_banks(im) == SFTL_MAX_BANKS ? 7812500u : 3906250u);
	sftl_put16(data + 12, SFTL_NUM_SB);
	for (i = 0; i < image_banks(im); i++) {
		u32 page = 1 + i;
		u32 pos = (rollover ? TABLE_A : 0) | page;

		if (im->bad_pointer && i == image_banks(im) - 1)
			pos = TABLE_A | 63;
		sftl_put32(data + 0x200 + 32 * i, pos);
	}
}

static void make_table(u8 *data, u32 bank)
{
	u32 b;

	memset(data, 0, SFTL_PAGE_SIZE);
	for (b = 0; b < SFTL_BLOCKS; b++)
		sftl_put16(data + 2 * b, b == 10 && bank == 0 ? 0xc101 : 0);
}

static void set_entry(u8 *meta, u16 section, u32 sequence)
{
	memset(meta, 0xff, SFTL_META_PAGE);
	meta[0] = SFTL_MT_VFL;
	sftl_put16(meta + 1, section);
	sftl_put32(meta + 4, ~sequence);
}

static int fake_read(void *opaque, unsigned int bank, unsigned int block,
		     unsigned int page, bool slc, u8 *data, u8 *meta, u8 *status)
{
	struct image *im = opaque;
	u32 seq = 0, section = 5;
	bool header = false, table = false;

	if (bank >= image_banks(im) || !slc || (block != VFL_A && block != VFL_B))
		return -EINVAL;
	memset(data, 0xff, SFTL_PAGE_SIZE);
	memset(meta, 0xff, SFTL_META_PAGE);
	if (block == VFL_B && page < 64) {
		seq = page;
		if (page >= 1 && page <= image_banks(im)) {
			section = page - 1;
			table = true;
		}
		if (page == 63) {
			header = true;
			section = 0xffff;
		}
	} else if (block == VFL_A && !im->no_rollover &&
		   page < image_banks(im) + 2) {
		seq = 64 + page;
		if (page >= 1 && page <= image_banks(im)) {
			section = page - 1;
			table = true;
		}
		if (page == image_banks(im) + 1) {
			header = true;
			section = 0xffff;
		}
	} else {
		*status = SFTL_ST_ERASED;
		return 0;
	}
	if (table)
		make_table(data, section);
	if (table && im->bad_section && block == VFL_A && page == 3)
		section = 4;
	if (header) {
		bool rollover = block == VFL_A;

		if (im->bad_sequence && block == VFL_A)
			seq = 64;
		make_header(data, rollover, im);
	}
	set_entry(meta, section, seq);
	*status = SFTL_ST_OK;
	return 0;
}

static void profile_test(void)
{
	struct sftl *fs = calloc(1, sizeof(*fs));
	u32 bank, page, slot, offset;

	assert(fs);
	assert(!sftl_geo_select(2088, 128, 64));
	fs->banks = SFTL_BANKS;
	assert(SFTL_NUM_SB == 2079 && SFTL_LBAS_PER_SB == 2048);
	assert(SFTL_CTX_TREE_VBA == 32 && SFTL_TREE_LBAS == 16);
	assert(SFTL_TOTAL_LBAS == 3906266);
	fs->shape[2078].width = SFTL_BANKS;
	for (offset = 0; offset < SFTL_BANKS; offset++)
		fs->shape[2078].bank[offset] = offset;
	for (offset = 0; offset < SFTL_LBAS_PER_SB; offset++) {
		assert(sftl_locate(fs, sftl_vba(2078, offset), &bank, &page, &slot));
		assert(bank == (offset / 4) % SFTL_BANKS);
		assert(page == offset / (SFTL_BANKS * 4));
		assert(slot == offset % 4);
	}
	assert(!sftl_locate(fs, sftl_vba(2079, 0), &bank, &page, &slot));
	assert(sftl_geo_select(2088, 256, 64) == -ENODEV);
	free(fs);
}

static void rollover_case(struct image *im, bool want_ok, u32 expected_block,
		  u32 expected_pages)
{
	struct sftl_ops ops = { .read_page = fake_read };
	struct sftl *fs = calloc(1, sizeof(*fs));
	int ret;

	assert(fs && !sftl_geo_select_banks(2088, 128, 64, image_banks(im)));
	assert(!sftl_init(fs, &ops, im));
	ret = sftl_load_vfl(fs);
	if (want_ok) {
		assert(!ret);
		assert(fs->vfl_block == expected_block && fs->vfl_log_pages == expected_pages);
		assert(fs->reported_lbas ==
		       (image_banks(im) == SFTL_MAX_BANKS ? 7812500u : 3906250u));
		assert(fs->total_lbas == fs->reported_lbas + SFTL_HIDDEN_LBAS);
		assert(fs->total_lbas ==
		       (image_banks(im) == SFTL_MAX_BANKS ? 7812516u : 3906266u));
		assert(fs->usage[0][10] == 0xc101);
		assert(fs->sig_bank == 0 && fs->sig_block == 10);
		assert(fs->shape[1].width == image_banks(im));
	} else {
		assert(ret < 0);
	}
	sftl_exit(fs);
	free(fs);
}

static void eight_bank_bounds_and_profile_test(void)
{
	struct image im = { .banks = SFTL_MAX_BANKS };
	struct sftl_ops ops = { .read_page = fake_read };
	struct sftl *fs = calloc(1, sizeof(*fs));
	u32 bank, page, slot, offset;

	assert(fs);
	assert(!sftl_geo_select_banks(2088, 128, 64, SFTL_MAX_BANKS));
	assert(SFTL_NUM_SB == 2084 && SFTL_MAX_SB == 2084);
	assert(SFTL_LBAS_PER_SB == 4096);
	assert(!sftl_init(fs, &ops, &im));
	assert(fs->banks == SFTL_MAX_BANKS);
	fs->shape[2078].width = SFTL_MAX_BANKS;
	for (offset = 0; offset < SFTL_MAX_BANKS; offset++)
		fs->shape[2078].bank[offset] = offset;
	for (offset = 0; offset < SFTL_LBAS_PER_SB; offset++) {
		assert(sftl_locate(fs, sftl_vba(2078, offset), &bank, &page, &slot));
		assert(bank == (offset / 4) % SFTL_MAX_BANKS);
		assert(page == offset / (SFTL_MAX_BANKS * 4));
		assert(slot == offset % 4);
	}
	assert(sftl_geo_select_banks(2088, 128, 64, 0) == -EINVAL);
	assert(sftl_geo_select_banks(2088, 128, 64, 3) == -EINVAL);
	assert(sftl_geo_select_banks(2088, 128, 64, 9) == -EINVAL);
	assert(sftl_geo_select_banks(1064, 256, 128, 8) == -ENODEV);
	fs->shape[2083].width = SFTL_MAX_BANKS;
	for (offset = 0; offset < SFTL_MAX_BANKS; offset++)
		fs->shape[2083].bank[offset] = offset;
	for (offset = 0; offset < SFTL_LBAS_PER_SB; offset++) {
		assert(sftl_locate(fs, sftl_vba(2083, offset), &bank, &page, &slot));
		assert(bank == (offset / 4) % SFTL_MAX_BANKS);
	}
	assert(!sftl_locate(fs, sftl_vba(2084, 0), &bank, &page, &slot));
	/* With the 8-bank RO gate removed, mount reaches the data-page scan. */
	assert(sftl_mount(fs) == -EINVAL);
	assert(fs->total_lbas == 7812516u);
	/* The writer passes the 8-bank gate; this VFL-only mock has no signature page. */
	assert(sftl_writer_start(fs, 0) == -EINVAL);
	sftl_exit(fs);
	free(fs);
}

int main(void)
{
	struct image im = { .banks = SFTL_BANKS };

	profile_test();
	eight_bank_bounds_and_profile_test();
	rollover_case(&im, true, VFL_A, 6);
	puts("030800P profile boundaries and wrapped VFL pointers 0x8001..0x8004 pass");
	im.no_rollover = 1;
	rollover_case(&im, true, VFL_B, 64);
	puts("unwrapped VFL table pointers select block B and accept its last log page");
	im.no_rollover = 0;
	im.bad_pointer = 1;
	rollover_case(&im, false, 0, 0);
	im.bad_pointer = 0;
	im.bad_section = 1;
	rollover_case(&im, false, 0, 0);
	im.bad_section = 0;
	im.bad_sequence = 1;
	rollover_case(&im, false, 0, 0);
	puts("wrapped VFL out-of-range, wrong-section, and non-prior table pointers rejected");
	{
		struct image im8 = { .banks = SFTL_MAX_BANKS };

		rollover_case(&im8, true, VFL_A, SFTL_MAX_BANKS + 2);
		im8.no_rollover = 1;
		rollover_case(&im8, true, VFL_B, 64);
		im8.no_rollover = 0;
		im8.bad_pointer = 1;
		rollover_case(&im8, false, 0, 0);
		im8.bad_pointer = 0;
		im8.bad_section = 1;
		rollover_case(&im8, false, 0, 0);
		im8.bad_section = 0;
		im8.bad_sequence = 1;
		rollover_case(&im8, false, 0, 0);
	}
	puts("eight-bank VFL rollover, table bounds, and malformed pointers pass");
	return 0;
}
