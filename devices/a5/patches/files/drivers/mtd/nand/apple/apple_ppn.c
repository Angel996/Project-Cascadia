// SPDX-License-Identifier: GPL-2.0-only
/*
 * PPN NAND controller (FMI/FMC) on the Apple A5, PIO only.
 *
 * Written from the behavioural specification
 * devices/a5/docs/research/p105-nand-spec.md; no DMA, no sequencer.
 *
 * Credit: that the on-media format of this package is the same on the A5 as
 * on the iPhone 5, and the write path that first proved program and erase
 * possible on it, are the work of crystal-lized (iPhone 5, S5L8950X series,
 * 2026), who allows this work to build on theirs.
 */

#include <linux/delay.h>
#include <linux/ctype.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/unaligned.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>

#include "apple_ppn.h"
#include "sftl.h"

#define FMI0_BASE		0x31200000
#define FMI1_BASE		0x31300000
#define FMI_WINDOW		0x100000

/* FMI registers. */
#define F_CONFIG		0x00
#define F_CONTROL		0x04
#define F_STATUS		0x0c
#define F_INT_EN		0x10
#define F_DATA			0x14
#define F_DMA_STATUS		0x1c
#define F_PIO			0x34
#define F_ECC_INIT		0x80014

#define CONTROL_RX		3
#define CONTROL_TX		5
#define CONTROL_STOP		6
#define PIO_CONFIG_DATA		5
#define PIO_CONFIG_ID		0
#define DMA_READY_BITS		0x18
#define PIO_MAX_BURST		1024u
#define STATUS_DONE		BIT(1)
#define STATUS_POLL_DONE	BIT(8)
#define FMI_ALL_EVENTS		0x10f
#define FMC_ALL_EVENTS		0x31ffff

/* FMC registers. */
#define FMC_OFF			0x40000
#define C_ON			(FMC_OFF + 0x00)
#define C_IF_CTRL		(FMC_OFF + 0x08)
#define C_CE_CTRL		(FMC_OFF + 0x0c)
#define C_RW_CTRL		(FMC_OFF + 0x10)
#define C_CMD			(FMC_OFF + 0x14)
#define C_ADDR0			(FMC_OFF + 0x18)
#define C_ADDR1			(FMC_OFF + 0x1c)
#define C_ADDRNUM		(FMC_OFF + 0x20)
#define C_DATANUM		(FMC_OFF + 0x24)
#define C_INT_MASK		(FMC_OFF + 0x40)
#define C_STATUS		(FMC_OFF + 0x44)
#define C_NAND_STATUS		(FMC_OFF + 0x48)
#define C_STATUS_MASK		(FMC_OFF + 0x4c)

#define RW_CMD1			0x01
#define RW_CMD2			0x02
#define RW_ADDR			0x08
#define RW_POLL			0x50
#define ST_MATCH		0x20

#define ON_SDR			1
#define IF_CTRL_TIMING		0x23210
#define IF_CTRL_LOW_POWER	0xffff
#define IF_CTRL_POLL_CLEAR	0x100000

/* NAND opcodes. */
#define OP_RESET		0xff
#define OP_READ_ID		0x90
#define OP_GET_FEAT		0xee
#define OP_SET_FEAT		0xef
#define OP_FEAT_CONFIRM		0xe7
#define OP_PARAM		0x92
#define OP_PARAM_CONFIRM	0x97
#define OP_READ			0x0a
#define OP_READ_CONFIRM		0x37
#define OP_DATA_OUT		0x7a
#define OP_END			0x77
#define OP_PROGRAM		0x8a
#define OP_PROG_CONFIRM		0x17
#define OP_ERASE		0x6a
#define OP_ERASE_CONFIRM	0xd7
#define OP_STATUS_WAIT		0x79
#define OP_RAW_STATUS		0x7d77

#define ST_READY		0x40
#define ST_GENERAL_ERR		0x10
#define ST_FAIL			0x01

#define FEAT_FIRMWARE		0x9080
#define FEAT_BAD_BLOCK		0x84
#define FEAT_POWER_STATE	0x0180
#define POWER_STATE_ASYNC	2

#define NBUS			2
#define NCAU_LEGACY		2
#define NCAU_MAX		4
#define BUS_CE			0		/* the one populated CE on each bus */
#define ROW_ADDR_BYTES		4		/* program and erase, PPN 1.5 and later */
#define FULL_ADDR_BYTES		8		/* read: byte count, column, row */
#define RAW_PAGE_BYTES		16448u
#define UNIT_SECTOR_BYTES	1028u
#define UNIT_SECTORS		4u
#define RAW_UNIT_DATA1		1024u
#define RAW_UNIT_META		16u
#define RAW_UNIT_DATA2		3072u

#define WAIT_PHASE_US		100000
#define WAIT_STATUS_US		2000000
#define WAIT_ERASE_US		2000000
#define WAIT_RESET_MS		50

static bool hold_probe;
module_param(hold_probe, bool, 0644);
MODULE_PARM_DESC(hold_probe, "Defer probing the hardware until cleared and bound");

#ifndef CONFIG_APPLE_PPN_DISCOVERY_ONLY
#ifndef CONFIG_APPLE_PPN_ARRAY_READ_DIAGNOSTIC
static bool allow_write;
module_param(allow_write, bool, 0600);
MODULE_PARM_DESC(allow_write, "Permit program and erase operations");
static bool allow_8bank_async;
module_param(allow_8bank_async, bool, 0400);
MODULE_PARM_DESC(allow_8bank_async,
		 "Allow the 8-bank PPN async-SDR transition and array reads");
#else
/* Separate, boot-only opt-ins: metadata capture never reads array data blocks. */
static bool allow_array_read_once;
module_param(allow_array_read_once, bool, 0400);
MODULE_PARM_DESC(allow_array_read_once,
		 "One-shot page read using explicit per-bank array_read_blocks");
static unsigned int array_read_blocks[NBUS * NCAU_MAX];
static unsigned int array_read_blocks_count;
module_param_array_named(array_read_blocks, array_read_blocks, uint,
			 &array_read_blocks_count, 0400);
MODULE_PARM_DESC(array_read_blocks,
		 "Explicit block number for each bank; required for array reads");
static bool allow_readonly_metadata;
module_param(allow_readonly_metadata, bool, 0400);
MODULE_PARM_DESC(allow_readonly_metadata,
		 "Read-only eight-bank BBT and VFL snapshot; no array sample reads");
/* Requires metadata opt-in; keeps the bus available only for bounded sysfs reads. */
static bool allow_readonly_page_stream;
module_param(allow_readonly_page_stream, bool, 0400);
MODULE_PARM_DESC(allow_readonly_page_stream,
		 "Enable bounded read-only PPN page stream; requires allow_readonly_metadata");
#endif
#endif

static bool ppn_8bank_async_enabled(void)
{
#ifdef CONFIG_APPLE_PPN_DISCOVERY_ONLY
	return false;
#elif defined(CONFIG_APPLE_PPN_ARRAY_READ_DIAGNOSTIC)
	return allow_array_read_once || allow_readonly_metadata ||
		allow_readonly_page_stream;
#else
	return allow_8bank_async;
#endif
}

#if defined(CONFIG_APPLE_PPN_FAULT_INJECT) && !defined(SFTL_NO_WRITE) && \
	!defined(CONFIG_APPLE_PPN_DISCOVERY_ONLY)
#define PPN_INJECT	1
/*
 * Test only (CONFIG_APPLE_PPN_FAULT_INJECT): make the media look as if a
 * program or an erase failed.  Release kernels leave this out.
 */
static int inject_program = -1;
module_param(inject_program, int, 0644);
MODULE_PARM_DESC(inject_program, "Test only: the Nth page program from now fails (-1 off)");
static int inject_mode = 1;
module_param(inject_mode, int, 0644);
MODULE_PARM_DESC(inject_mode, "Test only: 1 = the failing page is not programmed, 2 = programmed then reported failed");
static int inject_erase = -1;
module_param(inject_erase, int, 0644);
MODULE_PARM_DESC(inject_erase, "Test only: the Nth block erase from now fails (-1 off)");

static bool inject_erase_now(void)
{
	return inject_erase >= 0 && inject_erase-- == 0;
}

/* 0: no failure; 1: fail without programming; 2: program, then report a failure. */
static int inject_program_now(void)
{
	if (inject_program < 0 || inject_program-- != 0)
		return 0;
	return inject_mode == 2 ? 2 : 1;
}
#else
#define PPN_INJECT	0

static inline bool inject_erase_now(void)
{
	return false;
}

static inline int inject_program_now(void)
{
	return 0;
}
#endif

struct ppn_bus {
	void __iomem *fmi;
	u32 if_ctrl;			/* what a software reset writes back */
};

#define BBT_MAX_BYTES		512u
#define VFL_BLOCK_A		2086u
#define VFL_BLOCK_B		2087u
#define VFL_SNAPSHOT_HEADER_SIZE	44u
#ifdef CONFIG_APPLE_PPN_ARRAY_READ_DIAGNOSTIC
#define PPN_PAGE_STREAM_HEADER_SIZE	28u
#define PPN_PAGE_STREAM_MAX_OOB_READS	16384u
#define PPN_PAGE_STREAM_MAX_FULL_READS	2048u
#define PPN_PAGE_STREAM_IDLE_MS		120000u
#define PPN_PAGE_STREAM_OP_OOB		0u
#define PPN_PAGE_STREAM_OP_FULL		1u
#define PPN_PAGE_STREAM_OP_FINISH	2u
#endif
#define VFL_SNAPSHOT_RECORD_HEADER_SIZE	28u
#define VFL_ST_ERASED		0x49

struct apple_ppn {
	struct device *dev;
	struct ppn_bus bus[NBUS];
	struct mutex lock;
	bool gone;
	bool bbt_valid;
	struct apple_ppn_geo geo;	/* from the device parameters at bring-up */
	u8 bad_block_bitmap[NBUS * NCAU_MAX * BBT_MAX_BYTES];
	void *vfl_snapshot;
	size_t vfl_snapshot_size;
#ifdef CONFIG_APPLE_PPN_ARRAY_READ_DIAGNOSTIC
	bool diag_transition_attempted;
	bool diag_page_stream_active;
	unsigned int diag_page_reads;
	unsigned int diag_page_oob_reads;
	unsigned int diag_page_full_reads;
	u8 *diag_page_scratch;
	u8 *diag_page_response;
	size_t diag_page_response_len;
	struct delayed_work diag_page_timeout_work;
#endif
};

/*
 * The row layout follows the package's device parameters.  Program and erase
 * are for supported packages only: the reference one (040472P_HYNIX_B_,
 * 1064 x 256) and 030800P (2088 x 128); any other probes read-only, and the
 * FTL mounts only a package it has a profile for.
 */
static struct apple_ppn *ppn_singleton;
static DEFINE_MUTEX(ppn_global_lock);

static inline u32 rd(const struct ppn_bus *b, unsigned long reg)
{
	return readl(b->fmi + reg);
}

static inline void wr(const struct ppn_bus *b, unsigned long reg, u32 v)
{
	writel(v, b->fmi + reg);
}

static int wait_phase(const struct ppn_bus *b, u32 bits)
{
	u32 v;
	int ret;

	ret = readl_poll_timeout(b->fmi + C_STATUS, v,
				 (v & bits) == bits, 1, WAIT_PHASE_US);
	if (ret)
		return ret;
	wr(b, C_STATUS, bits);
	return 0;
}

static void clear_events(const struct ppn_bus *b)
{
	wr(b, C_INT_MASK, 0);
	wr(b, F_INT_EN, 0);
	wr(b, C_STATUS, FMC_ALL_EVENTS);
	wr(b, F_STATUS, FMI_ALL_EVENTS);
}

/* Software reset of a bus: no NAND reset. */
static void bus_soft_reset(const struct ppn_bus *b)
{
	wr(b, F_CONTROL, CONTROL_STOP);
	wr(b, C_ON, ON_SDR);
	wr(b, C_IF_CTRL, b->if_ctrl);
}

static void ce_select(const struct ppn_bus *b)
{
	wr(b, C_CE_CTRL, BIT(BUS_CE));
}

static void ce_deselect(const struct ppn_bus *b)
{
	wr(b, C_CE_CTRL, 0);
}

static int cmd_only(const struct ppn_bus *b, u32 op)
{
	wr(b, C_CMD, op);
	wr(b, C_RW_CTRL, RW_CMD1);
	return wait_phase(b, RW_CMD1);
}

static void set_addr(const struct ppn_bus *b, u32 addr, unsigned int nbytes)
{
	wr(b, C_ADDR0, addr);
	wr(b, C_ADDRNUM, (nbytes + 7) & 7);
}

static int cmd_addr_cmd(const struct ppn_bus *b, u32 op1, u32 op2, u32 addr,
			unsigned int nbytes)
{
	wr(b, C_CMD, op1 | op2 << 8);
	set_addr(b, addr, nbytes);
	wr(b, C_RW_CTRL, RW_CMD1 | RW_CMD2 | RW_ADDR);
	return wait_phase(b, RW_CMD1 | RW_CMD2 | RW_ADDR);
}

static int cmd_addr(const struct ppn_bus *b, u32 op, u32 addr, unsigned int nbytes)
{
	wr(b, C_CMD, op);
	set_addr(b, addr, nbytes);
	wr(b, C_RW_CTRL, RW_CMD1 | RW_ADDR);
	return wait_phase(b, RW_CMD1 | RW_ADDR);
}

#ifndef CONFIG_APPLE_PPN_DISCOVERY_ONLY
/* Read command with the full address: byte count, byte column, row. */
static int cmd_read_full(const struct ppn_bus *b, u32 row)
{
	wr(b, C_CMD, OP_READ | OP_READ_CONFIRM << 8);
	wr(b, C_ADDR0, RAW_PAGE_BYTES);
	wr(b, C_ADDR1, row);
	wr(b, C_ADDRNUM, (FULL_ADDR_BYTES + 7) & 7);
	wr(b, C_RW_CTRL, RW_CMD1 | RW_CMD2 | RW_ADDR);
	return wait_phase(b, RW_CMD1 | RW_CMD2 | RW_ADDR);
}
#endif

/*
 * Arm a status poll on the bus.  Separated from waiting for it so the program
 * path can have one poll running per bus.
 */
static void poll_start(const struct ppn_bus *b)
{
	clear_events(b);
	wr(b, C_IF_CTRL, b->if_ctrl & ~IF_CTRL_POLL_CLEAR);
	wr(b, C_STATUS_MASK, 0x4040);
	wr(b, C_DATANUM, 0);
	wr(b, C_INT_MASK, ST_MATCH);
	wr(b, C_RW_CTRL, RW_POLL);
}

static bool poll_ready(const struct ppn_bus *b)
{
	return rd(b, F_STATUS) & STATUS_POLL_DONE;
}

static u8 poll_finish(const struct ppn_bus *b)
{
	u8 status = (u8)rd(b, C_NAND_STATUS);

	wr(b, F_STATUS, STATUS_POLL_DONE);
	wr(b, C_RW_CTRL, 0);
	wr(b, C_IF_CTRL, b->if_ctrl);
	return status;
}

static void poll_abort(const struct ppn_bus *b)
{
	wr(b, C_RW_CTRL, 0);
	wr(b, C_IF_CTRL, b->if_ctrl);
}

static int poll_wait(const struct ppn_bus *b, unsigned int timeout_us, u8 *status)
{
	ktime_t end = ktime_add_us(ktime_get(), timeout_us);

	poll_start(b);
	while (!poll_ready(b)) {
		if (ktime_after(ktime_get(), end)) {
			poll_abort(b);
			return -ETIMEDOUT;
		}
		cpu_relax();
	}
	*status = poll_finish(b);
	return 0;
}

/* Operation status: 0x77 0x7d, then poll. */
static int op_status(const struct ppn_bus *b, u8 *status)
{
	int ret;

	wr(b, C_CMD, OP_RAW_STATUS);
	wr(b, C_RW_CTRL, RW_CMD1 | RW_CMD2);
	ret = wait_phase(b, RW_CMD1 | RW_CMD2);
	if (ret)
		return ret;
	return poll_wait(b, WAIT_STATUS_US, status);
}

static int wait_fifo(const struct ppn_bus *b)
{
	u32 v;

	return readl_poll_timeout(b->fmi + F_DMA_STATUS, v, v & DMA_READY_BITS,
				  1, WAIT_PHASE_US);
}

/* One PIO burst, n bytes (multiple of 4, at most PIO_MAX_BURST). */
static int rx_burst(const struct ppn_bus *b, u8 *buf, unsigned int n)
{
	int ret;

	wr(b, F_CONFIG, PIO_CONFIG_DATA);
	wr(b, F_PIO, ((n << 8) & 0x7fc00) | 1);
	wr(b, F_CONTROL, CONTROL_RX);
	ret = wait_fifo(b);
	if (ret)
		return ret;
	ioread32_rep(b->fmi + F_DATA, buf, n / 4);
	return 0;
}

#ifndef CONFIG_APPLE_PPN_DISCOVERY_ONLY
static int wait_tx_done(const struct ppn_bus *b)
{
	u32 v;
	int ret;

	ret = readl_poll_timeout(b->fmi + F_STATUS, v, v & STATUS_DONE, 1, WAIT_PHASE_US);
	if (!ret)
		wr(b, F_STATUS, STATUS_DONE);
	return ret;
}

static int tx_burst(const struct ppn_bus *b, const u8 *buf, unsigned int n)
{
	int ret;

	wr(b, F_CONFIG, PIO_CONFIG_DATA);
	wr(b, F_PIO, ((n << 8) & 0x7fc00) | 1);
	wr(b, F_CONTROL, CONTROL_TX);
	ret = wait_fifo(b);
	if (ret)
		return ret;
	iowrite32_rep(b->fmi + F_DATA, buf, n / 4);
	return wait_tx_done(b);
}
#endif

/*
 * One 4112-byte unit, one start, four sectors of 1028 bytes.  The stream is
 * 1024 data, 16 metadata, 3072 data, so the metadata straddles sectors 0 and 1.
 */
#ifndef CONFIG_APPLE_PPN_DISCOVERY_ONLY
static int rx_unit(const struct ppn_bus *b, u8 *data, u8 *meta)
{
	void __iomem *fifo = b->fmi + F_DATA;
	int ret;

	clear_events(b);
	wr(b, F_CONFIG, PIO_CONFIG_DATA);
	wr(b, F_PIO, (UNIT_SECTOR_BYTES << 8) | UNIT_SECTORS);
	wr(b, F_CONTROL, CONTROL_RX);

	ret = wait_fifo(b);
	if (ret)
		return ret;
	ioread32_rep(fifo, data, 256);
	ioread32_rep(fifo, meta, 1);
	ret = wait_fifo(b);
	if (ret)
		return ret;
	ioread32_rep(fifo, meta + 4, 3);
	ioread32_rep(fifo, data + 1024, 254);
	ret = wait_fifo(b);
	if (ret)
		return ret;
	ioread32_rep(fifo, data + 2040, 257);
	ret = wait_fifo(b);
	if (ret)
		return ret;
	ioread32_rep(fifo, data + 3068, 257);
	return 0;
}
#endif

#if !defined(SFTL_NO_WRITE) && !defined(CONFIG_APPLE_PPN_DISCOVERY_ONLY)
/*
 * Transmit one 4112-byte unit the way a unit is received: one start, four
 * sectors of 1028 bytes, the 16 metadata bytes 1024 bytes into the stream.
 * The end of the unit is the done bit, as on the set-feature transmit.
 */
static int tx_unit(const struct ppn_bus *b, const u8 *data, const u8 *meta)
{
	void __iomem *fifo = b->fmi + F_DATA;
	int ret;

	clear_events(b);
	wr(b, F_CONFIG, PIO_CONFIG_DATA);
	wr(b, F_PIO, (UNIT_SECTOR_BYTES << 8) | UNIT_SECTORS);
	wr(b, F_CONTROL, CONTROL_TX);

	ret = wait_fifo(b);
	if (ret)
		return ret;
	iowrite32_rep(fifo, data, 256);
	iowrite32_rep(fifo, meta, 1);
	ret = wait_fifo(b);
	if (ret)
		return ret;
	iowrite32_rep(fifo, meta + 4, 3);
	iowrite32_rep(fifo, data + 1024, 254);
	ret = wait_fifo(b);
	if (ret)
		return ret;
	iowrite32_rep(fifo, data + 2040, 257);
	ret = wait_fifo(b);
	if (ret)
		return ret;
	iowrite32_rep(fifo, data + 3068, 257);
	return wait_tx_done(b);
}

static unsigned int tx_shape;
module_param(tx_shape, uint, 0644);
MODULE_PARM_DESC(tx_shape, "Page transmit: 0 = one start per 4112-byte unit, 1 = bursts of up to 1024 bytes");

/* The burst form: one start per piece of at most 1024 bytes. */
static int tx_unit_bursts(const struct ppn_bus *b, const u8 *data, const u8 *meta)
{
	unsigned int off;
	int ret;

	ret = tx_burst(b, data, RAW_UNIT_DATA1);
	if (ret)
		return ret;
	ret = tx_burst(b, meta, RAW_UNIT_META);
	for (off = 0; !ret && off < RAW_UNIT_DATA2; off += PIO_MAX_BURST)
		ret = tx_burst(b, data + RAW_UNIT_DATA1 + off,
			       min(RAW_UNIT_DATA2 - off, PIO_MAX_BURST));
	return ret;
}

static int tx_page(const struct ppn_bus *b, const u8 *data, const u8 *meta)
{
	unsigned int u;
	int ret = 0;

	for (u = 0; !ret && u < SFTL_LBAS_PER_PAGE; u++) {
		const u8 *d = data + u * SFTL_LBA_SIZE, *m = meta + u * SFTL_META_LBA;

		ret = tx_shape ? tx_unit_bursts(b, d, m) : tx_unit(b, d, m);
	}
	return ret;
}
#endif

/*
 * The row as iBEC builds it: page, then block, then CAU, then the SLC bit,
 * each field as wide as the device parameters say.  On the reference package
 * (8 + 11 + 4 bits) this is page | block << 8 | cau << 19 | slc << 23.
 */
static u32 make_row(const struct apple_ppn *p, unsigned int cau, unsigned int block,
		    unsigned int page, bool slc)
{
	const struct apple_ppn_geo *g = &p->geo;
	unsigned int cau_shift = g->page_bits + g->block_bits;

	return page | block << g->page_bits | cau << cau_shift |
	       (slc ? BIT(cau_shift + g->cau_bits) : 0);
}

static int nand_reset(const struct ppn_bus *b)
{
	int ret;

	ce_select(b);
	udelay(10);
	ret = cmd_only(b, OP_RESET);
	ce_deselect(b);
	return ret;
}

static int read_id(const struct ppn_bus *b, u8 *id)
{
	u32 words[2], v;
	int ret;

	ce_select(b);
	clear_events(b);
	wr(b, C_CMD, OP_READ_ID);
	set_addr(b, 0, 1);
	wr(b, C_RW_CTRL, RW_CMD1 | RW_ADDR);
	ret = wait_phase(b, RW_CMD1 | RW_ADDR);
	if (ret)
		goto out;
	wr(b, F_CONFIG, PIO_CONFIG_ID);
	wr(b, F_PIO, (8 << 8) | 1);
	wr(b, F_CONTROL, CONTROL_RX);
	ret = readl_poll_timeout(b->fmi + F_STATUS, v, v & STATUS_DONE, 1, WAIT_PHASE_US);
	if (ret)
		goto out;
	words[0] = rd(b, F_DATA);
	words[1] = rd(b, F_DATA);
	memcpy(id, words, 8);
out:
	ce_deselect(b);
	bus_soft_reset(b);
	return ret;
}

/*
 * Get feature: data in bursts of up to 1024 bytes; a tail shorter than a word
 * goes as one last 4-byte burst.
 */
#ifndef CONFIG_APPLE_PPN_DISCOVERY_ONLY
static int get_feature(const struct ppn_bus *b, u32 feature, u8 *buf, unsigned int n)
{
	unsigned int done = 0;
	u8 st;
	int ret;

	ce_select(b);
	clear_events(b);
	ret = cmd_addr_cmd(b, OP_GET_FEAT, OP_FEAT_CONFIRM, feature, 2);
	if (!ret)
		ret = op_status(b, &st);
	if (!ret && st != ST_READY)
		ret = -EIO;
	if (!ret)
		ret = cmd_only(b, OP_DATA_OUT);
	while (!ret && done < n) {
		unsigned int left = n - done;

		if (left >= 4) {
			unsigned int chunk = min(left, PIO_MAX_BURST) & ~3u;

			ret = rx_burst(b, buf + done, chunk);
			done += chunk;
		} else {
			u8 tail[4];

			ret = rx_burst(b, tail, 4);
			memcpy(buf + done, tail, left);
			done = n;
		}
	}
	wr(b, F_CONTROL, CONTROL_STOP);
	if (!ret)
		ret = cmd_only(b, OP_END);
	ce_deselect(b);
	return ret;
}

/* Set feature: one 4-byte word out. */
static int set_feature(struct apple_ppn *p, const struct ppn_bus *b,
		       unsigned int bus, u32 feature, u32 value)
{
	__le32 v = cpu_to_le32(value);
	u8 st = 0xff;
	int ret;

	dev_info(p->dev,
		 "bus %u CE0 SET_FEATURE cmd=%02x addr=%02x %02x data=%02x %02x %02x %02x confirm=%02x\n",
		 bus, OP_SET_FEAT, feature & 0xff, (feature >> 8) & 0xff,
		 value & 0xff, (value >> 8) & 0xff, (value >> 16) & 0xff,
		 (value >> 24) & 0xff, OP_FEAT_CONFIRM);
	ce_select(b);
	wr(b, F_CONTROL, CONTROL_STOP);
	ret = cmd_addr(b, OP_SET_FEAT, feature, 2);
	if (!ret) {
		clear_events(b);
		ret = tx_burst(b, (const u8 *)&v, 4);
	}
	if (!ret)
		ret = cmd_only(b, OP_FEAT_CONFIRM);
	if (!ret)
		ret = op_status(b, &st);
	if (!ret && st != ST_READY)
		ret = -EIO;
	if (!ret)
		ret = cmd_only(b, OP_END);
	wr(b, F_CONTROL, CONTROL_STOP);
	ce_deselect(b);
	bus_soft_reset(b);
	if (ret)
		dev_err(p->dev, "bus %u SET_FEATURE 0x%04x failed: ret=%d status=%02x\n",
			bus, feature, ret, st);
	else
		dev_info(p->dev, "bus %u SET_FEATURE 0x%04x completed: status=%02x\n",
			 bus, feature, st);
	return ret;
}
#endif

static int read_params(const struct ppn_bus *b, u8 *buf)
{
	u8 st;
	int ret;

	ce_select(b);
	clear_events(b);
	ret = cmd_addr_cmd(b, OP_PARAM, OP_PARAM_CONFIRM, 0, 1);
	if (!ret)
		ret = op_status(b, &st);
	if (!ret && st != ST_READY)
		ret = -EIO;
	if (!ret)
		ret = cmd_only(b, OP_DATA_OUT);
	if (!ret)
		ret = rx_burst(b, buf, 512);
	if (!ret)
		ret = cmd_only(b, OP_END);
	ce_deselect(b);
	return ret;
}

static bool ppn_030800p_geometry(const struct apple_ppn_geo *g,
				 unsigned int caus, unsigned int cau_bits)
{
	return g->caus == caus && g->blocks == 2088 &&
	       g->mlc_pages == 128 && g->slc_pages == 64 &&
	       g->page_bits == 7 && g->block_bits == 12 &&
	       g->cau_bits == cau_bits;
}

static int check_params(struct device *dev, const u8 *buf, struct apple_ppn_geo *g)
{
	if (memcmp(buf, "PPN Device Info", 16) ||
	    get_unaligned_le32(buf + 0x34) != SFTL_PAGE_SIZE + SFTL_META_PAGE) {
		dev_err(dev, "unexpected device parameters: %*ph\n", 64, buf);
		return -ENODEV;
	}
	g->caus = get_unaligned_le32(buf + 0x10);
	g->blocks = get_unaligned_le32(buf + 0x18);
	g->mlc_pages = get_unaligned_le32(buf + 0x20);
	g->slc_pages = get_unaligned_le32(buf + 0x24);
	g->cau_bits = get_unaligned_le32(buf + 0x14);
	g->block_bits = get_unaligned_le32(buf + 0x1c);
	g->page_bits = get_unaligned_le32(buf + 0x28);
	/* Bound each width before adding widths or using them in shifts. */
	if ((g->caus != NCAU_LEGACY && g->caus != NCAU_MAX) ||
	    g->page_bits >= 32 || g->block_bits >= 32 || g->cau_bits >= 32 ||
	    g->page_bits + g->block_bits + g->cau_bits >= 32 ||
	    !g->blocks || g->blocks > BBT_MAX_BYTES * 8 ||
	    !g->mlc_pages || !g->slc_pages || g->slc_pages > g->mlc_pages ||
	    g->blocks > BIT(g->block_bits) || g->mlc_pages > BIT(g->page_bits) ||
	    g->caus > BIT(g->cau_bits)) {
		dev_err(dev, "device parameters out of range: %*ph\n", 64, buf);
		return -ENODEV;
	}
	return 0;
}

static bool same_geometry(const struct apple_ppn_geo *a, const struct apple_ppn_geo *b)
{
	return a->blocks == b->blocks && a->mlc_pages == b->mlc_pages &&
	       a->slc_pages == b->slc_pages && a->caus == b->caus &&
	       a->page_bits == b->page_bits &&
	       a->block_bits == b->block_bits && a->cau_bits == b->cau_bits;
}

/*
 * Full bring-up of both buses, used at probe and to recover from a general
 * error.  The order is the one that works on this package; only the populated
 * chip enable of each bus is touched.
 */
static int ppn_bringup(struct apple_ppn *p)
{
	u8 *buf;
	u8 id[8] = {};
	struct apple_ppn_geo geo = {};
	unsigned int n;
	int ret;
#ifndef CONFIG_APPLE_PPN_DISCOVERY_ONLY
	u8 fw[16];
	unsigned int bbt_bytes;
	unsigned int c;
	bool is_030800p;
	bool read_bbt;
#ifdef CONFIG_APPLE_PPN_ARRAY_READ_DIAGNOSTIC
	read_bbt = allow_readonly_metadata;
#else
	read_bbt = true;
#endif
#endif

	buf = kmalloc(512, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	for (n = 0; n < NBUS; n++) {
		struct ppn_bus *b = &p->bus[n];

		b->if_ctrl = 0;
		bus_soft_reset(b);
		wr(b, F_ECC_INIT, 0);
	}

	for (n = 0; n < NBUS; n++) {
		struct ppn_bus *b = &p->bus[n];

		ret = nand_reset(b);
		if (ret) {
			dev_err(p->dev, "bus %u: reset command timed out\n", n);
			goto out;
		}
		msleep(WAIT_RESET_MS);
		b->if_ctrl = IF_CTRL_LOW_POWER;
		wr(b, C_IF_CTRL, b->if_ctrl);

		ret = read_id(b, id);
		if (ret || memcmp(id, "PPN", 3) || id[3] != 1 || id[4] != 5 || id[5] != 5) {
			dev_err(p->dev, "bus %u: id %*ph (ret %d)\n", n, 8, id, ret);
			ret = ret ? ret : -ENODEV;
			goto out;
		}
		dev_info(p->dev, "bus %u: PPN read ID %8ph\n", n, id);
	}
	for (n = 0; n < NBUS; n++) {
		struct apple_ppn_geo params = {};

		ret = read_params(&p->bus[n], buf);
		if (!ret)
			ret = check_params(p->dev, buf, &params);
		if (ret)
			goto out;
		if (n == 0)
			geo = params;
		else if (!same_geometry(&geo, &params)) {
			dev_err(p->dev, "bus %u: mismatched PPN geometry\n", n);
			ret = -ENODEV;
			goto out;
		}
	}
	dev_info(p->dev, "geometry: %u CAUs per bus; %u blocks x %u MLC pages (SLC %u), row bits %u/%u/%u\n",
		 geo.caus, geo.blocks, geo.mlc_pages, geo.slc_pages, geo.page_bits,
		 geo.block_bits, geo.cau_bits);
#ifdef CONFIG_APPLE_PPN_DISCOVERY_ONLY
	/* This image has no command path beyond reset, ID and parameter discovery. */
	if (p->geo.blocks && !same_geometry(&p->geo, &geo)) {
		dev_err(p->dev, "PPN geometry changed after discovery\n");
		ret = -ENODEV;
		goto out;
	}
	if (!ppn_030800p_geometry(&geo, NCAU_MAX, 2)) {
		dev_err(p->dev, "unexpected parameter-page geometry; expected 4 CAUs/bus and 2088/128/64 profile\n");
		ret = -ENODEV;
		goto out;
	}
	if (!p->geo.blocks)
		p->geo = geo;
	p->bbt_valid = false;
	dev_info(p->dev,
		 "discovery-only: %u buses x %u CAUs/bus = %u declared banks; "
		 "SET_FEATURE, GET_FEATURE, firmware/BBT reads and array access compiled out\n",
		 NBUS, geo.caus, NBUS * geo.caus);
	for (n = 0; n < geo.caus; n++)
		dev_info(p->dev, "parameter-page bank map: %u=bus0/CAU%u, %u=bus1/CAU%u\n",
			 n * NBUS, n, n * NBUS + 1, n);
	ret = 0;
	goto out;
#else
#ifdef CONFIG_APPLE_PPN_ARRAY_READ_DIAGNOSTIC
	/* This diagnostic image is deliberately bound to the discovered 8-bank geometry. */
	if (!ppn_030800p_geometry(&geo, NCAU_MAX, 2)) {
		dev_err(p->dev, "array diagnostic refuses non-matching 8-bank geometry\n");
		ret = -ENODEV;
		goto out;
	}
#endif
	if (geo.caus == NCAU_MAX) {
		/* Do not change an unrecognized 8-bank package's interface state. */
		if (!ppn_030800p_geometry(&geo, NCAU_MAX, 2)) {
			dev_err(p->dev, "unrecognized 8-bank PPN geometry; refusing power-state change\n");
			ret = -ENODEV;
			goto out;
		}
		if (!ppn_8bank_async_enabled()) {
			dev_info(p->dev,
#ifdef CONFIG_APPLE_PPN_ARRAY_READ_DIAGNOSTIC
				 "8-bank discovery only; mode transition disabled (opt in with apple_ppn.allow_readonly_metadata=1 or allow_array_read_once=1)\n");
#else
				 "8-bank discovery only; async transition and array reads disabled (opt in with apple_ppn.allow_8bank_async=1)\n");
#endif
			if (p->geo.blocks && !same_geometry(&p->geo, &geo)) {
				ret = -ENODEV;
				goto out;
			}
			if (!p->geo.blocks)
				p->geo = geo;
			p->bbt_valid = false;
			ret = 0;
			goto out;
		}
	}

#ifdef CONFIG_APPLE_PPN_ARRAY_READ_DIAGNOSTIC
	p->diag_transition_attempted = true;
#endif
	for (n = 0; n < NBUS; n++) {
		ret = set_feature(p, &p->bus[n], n, FEAT_POWER_STATE,
				  POWER_STATE_ASYNC);
		if (ret) {
			dev_err(p->dev, "bus %u: power state: %d\n", n, ret);
			goto out;
		}
	}

	for (n = 0; n < NBUS; n++) {
		p->bus[n].if_ctrl = IF_CTRL_TIMING;
		wr(&p->bus[n], C_IF_CTRL, IF_CTRL_TIMING);
	}

	for (n = 0; n < NBUS; n++) {
		ret = get_feature(&p->bus[n], FEAT_FIRMWARE, fw, sizeof(fw));
		if (ret)
			goto out;
		dev_info(p->dev, "bus %u: package firmware %16pE\n", n, fw);
		if (n == 0)
			memcpy(geo.firmware, fw, sizeof(fw));
		else if (memcmp(geo.firmware, fw, sizeof(fw))) {
			dev_err(p->dev, "bus %u: mismatched PPN firmware\n", n);
			ret = -ENODEV;
			goto out;
		}
	}
	is_030800p = !memcmp(geo.firmware, "030800P\0\0\0\0\0\0\0\0\0", 16);
	geo.reference = !memcmp(geo.firmware, "040472P_HYNIX_B_", 16) &&
		geo.caus == NCAU_LEGACY &&
		geo.blocks == 1064 && geo.mlc_pages == 256 && geo.slc_pages == 128 &&
		geo.page_bits == 8 && geo.block_bits == 11 && geo.cau_bits == 4;
	geo.read_supported = geo.reference ||
		(is_030800p && (ppn_030800p_geometry(&geo, NCAU_LEGACY, 1) ||
				ppn_030800p_geometry(&geo, NCAU_MAX, 2)));
	/* Eight-bank is enabled for read-only mount validation; writes remain 4-bank only. */
	geo.supported = geo.reference ||
		(is_030800p && (ppn_030800p_geometry(&geo, NCAU_LEGACY, 1) ||
				ppn_030800p_geometry(&geo, NCAU_MAX, 2)));
	/* Isolated writer build; runtime allow_write remains mandatory. */
	geo.write_supported = geo.reference ||
		(is_030800p && (ppn_030800p_geometry(&geo, NCAU_LEGACY, 1) ||
				ppn_030800p_geometry(&geo, NCAU_MAX, 2)));
#ifndef CONFIG_APPLE_PPN_ARRAY_READ_DIAGNOSTIC
	if (!geo.write_supported && allow_write) {
		dev_err(p->dev, "package has no validated FTL/write profile; refusing allow_write\n");
		ret = -ENODEV;
		goto out;
	}
#else
	if (ppn_8bank_async_enabled() && !geo.read_supported) {
		dev_err(p->dev, "array diagnostic refuses unrecognized NAND firmware\n");
		ret = -ENODEV;
		goto out;
	}
#endif
	if (geo.read_supported && !geo.supported)
		dev_info(p->dev, "8-bank PPN read profile validated; FTL mount remains disabled\n");

	if (read_bbt) {
		/* Keep raw per-CAU feature bytes in bank order; do not infer polarity. */
		bbt_bytes = DIV_ROUND_UP(geo.blocks, 8);
		for (n = 0; n < NBUS; n++) {
			for (c = 0; c < geo.caus; c++) {
				ret = get_feature(&p->bus[n], FEAT_BAD_BLOCK | c << 8,
						  buf, bbt_bytes);
				if (ret) {
					dev_err(p->dev, "bus %u cau %u: bad-block table: %d\n",
						n, c, ret);
					goto out;
				}
				if (!p->geo.blocks)
					memcpy(p->bad_block_bitmap +
					       (c * NBUS + n) * bbt_bytes,
					       buf, bbt_bytes);
			}
		}
		p->bbt_valid = true;
	} else {
		p->bbt_valid = false;
	}
	/* Recovery may reinitialize the buses, but the published layout is fixed. */
	if (!p->geo.blocks)
		p->geo = geo;
	else if (!same_geometry(&p->geo, &geo) ||
		 memcmp(p->geo.firmware, geo.firmware, sizeof(geo.firmware))) {
		dev_err(p->dev, "PPN package changed after probe\n");
		ret = -ENODEV;
	}
#endif

out:
	kfree(buf);
	return ret;
}

#ifndef CONFIG_APPLE_PPN_DISCOVERY_ONLY
static int read_page_once(struct apple_ppn *p, unsigned int bank, unsigned int block,
			  unsigned int page, bool slc, u8 *data, u8 *meta, u8 *status)
{
	const struct ppn_bus *b = &p->bus[bank & 1];
	u8 st;
	int ret;

	bus_soft_reset(b);
	ce_select(b);
	clear_events(b);
	ret = cmd_read_full(b, make_row(p, bank >> 1, block, page, slc));
	if (!ret)
		ret = op_status(b, &st);
	if (ret)
		goto out;
	*status = st;
	/* The package has committed to the data; a general error ends it here. */
	if (!(st & ST_GENERAL_ERR)) {
		unsigned int u;

		ret = cmd_only(b, OP_DATA_OUT);
		for (u = 0; !ret && u < SFTL_LBAS_PER_PAGE; u++)
			ret = rx_unit(b, data + u * SFTL_LBA_SIZE, meta + u * SFTL_META_LBA);
		if (!ret)
			ret = cmd_only(b, OP_END);
	}
out:
	ce_deselect(b);
	bus_soft_reset(b);
	return ret;
}
#endif /* !CONFIG_APPLE_PPN_DISCOVERY_ONLY */

#ifdef CONFIG_APPLE_PPN_ARRAY_READ_DIAGNOSTIC
static int ppn_array_read_once_diag(struct apple_ppn *p)
{
	u8 *pagebuf;
	unsigned int bank;
	unsigned int banks = NBUS * p->geo.caus;
	int ret = 0;

	if (!ppn_030800p_geometry(&p->geo, NCAU_MAX, 2) ||
	    !p->geo.read_supported)
		return -ENODEV;
	if (array_read_blocks_count != banks) {
		dev_err(p->dev, "array diagnostic requires one explicit block for each of %u banks\n",
			banks);
		return -EINVAL;
	}
	for (bank = 0; bank < banks; bank++) {
		if (array_read_blocks[bank] >= p->geo.blocks) {
			dev_err(p->dev, "array diagnostic bank %u block %u is outside geometry\n",
				bank, array_read_blocks[bank]);
			return -ERANGE;
		}
	}
	pagebuf = kmalloc(SFTL_PAGE_SIZE + SFTL_META_PAGE, GFP_KERNEL);
	if (!pagebuf)
		return -ENOMEM;

	dev_info(p->dev,
		 "array diagnostic: one MLC read at selected block/page 0 per bank; no scan/retry\n");
	for (bank = 0; bank < banks; bank++) {
		u8 status = 0;
		unsigned int block = array_read_blocks[bank];

		ret = read_page_once(p, bank, block, 0, false, pagebuf,
				     pagebuf + SFTL_PAGE_SIZE, &status);
		dev_info(p->dev,
			 "array diagnostic bank %u (bus %u CAU %u) block %u page 0: ret=%d status=%02x\n",
			 bank, bank & 1, bank >> 1, block, ret, status);
		if (!ret && status != ST_READY && status != 0x42)
			ret = -EIO;
		if (ret)
			break;
	}
	memzero_explicit(pagebuf, SFTL_PAGE_SIZE + SFTL_META_PAGE);
	kfree(pagebuf);
	return ret;
}

/*
 * Read-only raw VFL snapshot format (little endian): 44-byte header followed
 * by fixed records.  Each record carries bank/bus/CAU, block/page, transport
 * return, raw NAND status, data-valid flag, 16 KiB data and 64-byte metadata.
 * The first erased page is retained as the log terminator; later pages are not
 * read.  No BBT polarity or block classification is inferred here.
 */
static int ppn_vfl_snapshot_capture(struct apple_ppn *p)
{
	const size_t record_size = VFL_SNAPSHOT_RECORD_HEADER_SIZE +
		SFTL_PAGE_SIZE + SFTL_META_PAGE;
	const unsigned int banks = NBUS * p->geo.caus;
	unsigned int max_records, records = 0, bank, slot, page;
	size_t max_size;
	u8 *snapshot, *pagebuf;
	bool complete = true;

	if (!ppn_030800p_geometry(&p->geo, NCAU_MAX, 2) || banks != 8)
		return -ENODEV;
	max_records = banks * 2 * p->geo.slc_pages;
	max_size = VFL_SNAPSHOT_HEADER_SIZE + (size_t)max_records * record_size;
	snapshot = kvzalloc(max_size, GFP_KERNEL);
	pagebuf = kmalloc(SFTL_PAGE_SIZE + SFTL_META_PAGE, GFP_KERNEL);
	if (!snapshot || !pagebuf) {
		kvfree(snapshot);
		kfree(pagebuf);
		return -ENOMEM;
	}
	memcpy(snapshot, "PPNVFL1\0", 8);
	put_unaligned_le32(1, snapshot + 8);
	put_unaligned_le32(banks, snapshot + 12);
	put_unaligned_le32(p->geo.blocks, snapshot + 16);
	put_unaligned_le32(p->geo.slc_pages, snapshot + 20);
	put_unaligned_le32(SFTL_PAGE_SIZE, snapshot + 24);
	put_unaligned_le32(SFTL_META_PAGE, snapshot + 28);
	put_unaligned_le32(VFL_SNAPSHOT_RECORD_HEADER_SIZE, snapshot + 32);

	for (bank = 0; bank < banks && complete; bank++) {
		for (slot = 0; slot < 2 && complete; slot++) {
			unsigned int block = slot ? VFL_BLOCK_B : VFL_BLOCK_A;

			for (page = 0; page < p->geo.slc_pages; page++) {
				u8 *record = snapshot + VFL_SNAPSHOT_HEADER_SIZE +
					(size_t)records * record_size;
				u8 status = 0xff;
				int ret;

				memset(pagebuf, 0, SFTL_PAGE_SIZE + SFTL_META_PAGE);
				ret = read_page_once(p, bank, block, page, true, pagebuf,
						     pagebuf + SFTL_PAGE_SIZE, &status);
				put_unaligned_le32(bank, record + 0);
				put_unaligned_le32(bank & 1, record + 4);
				put_unaligned_le32(bank >> 1, record + 8);
				put_unaligned_le32(block, record + 12);
				put_unaligned_le32(page, record + 16);
				put_unaligned_le32((u32)ret, record + 20);
				record[24] = status;
				record[25] = (!ret && !(status & ST_GENERAL_ERR)) ? 1 : 0;
				if (record[25]) {
					memcpy(record + VFL_SNAPSHOT_RECORD_HEADER_SIZE,
					       pagebuf, SFTL_PAGE_SIZE + SFTL_META_PAGE);
				}
				records++;
				if (ret || (status & ST_GENERAL_ERR)) {
					dev_err(p->dev,
						"VFL snapshot stopped at bank %u block %u page %u: ret=%d status=%02x\n",
						bank, block, page, ret, status);
					complete = false;
					break;
				}
				if (status == VFL_ST_ERASED)
					break;
			}
		}
	}
	put_unaligned_le32(records, snapshot + 36);
	put_unaligned_le32(complete ? 1 : 0, snapshot + 40);
	p->vfl_snapshot = snapshot;
	p->vfl_snapshot_size = VFL_SNAPSHOT_HEADER_SIZE +
		(size_t)records * record_size;
	if (complete)
		dev_info(p->dev, "read-only VFL snapshot captured: %u banks, %u raw pages, %zu bytes\n",
			 banks, records, p->vfl_snapshot_size);
	else
		dev_warn(p->dev, "partial read-only VFL snapshot retained: %u raw pages, %zu bytes\n",
			 records, p->vfl_snapshot_size);
	memzero_explicit(pagebuf, SFTL_PAGE_SIZE + SFTL_META_PAGE);
	kfree(pagebuf);
	return 0;
}

/* NAND RESET is specified to return PPN power state 0x0180 to low power. */
static int ppn_diag_restore_low_power(struct apple_ppn *p)
{
	u8 id[8], *params;
	unsigned int n;
	int ret = 0;

	for (n = 0; n < NBUS; n++) {
		int r = nand_reset(&p->bus[n]);

		dev_info(p->dev, "bus %u NAND RESET 0xff after diagnostic: ret=%d\n", n, r);
		if (r && !ret)
			ret = r;
		msleep(WAIT_RESET_MS);
		p->bus[n].if_ctrl = IF_CTRL_LOW_POWER;
		bus_soft_reset(&p->bus[n]);
	}
	if (ret)
		return ret;

	params = kmalloc(512, GFP_KERNEL);
	if (!params)
		return -ENOMEM;
	for (n = 0; n < NBUS; n++) {
		struct apple_ppn_geo geo = {};

		ret = read_id(&p->bus[n], id);
		if (ret || memcmp(id, "PPN\x01\x05\x05", 6)) {
			dev_err(p->dev, "bus %u low-power reset verification ID failed: ret=%d id=%8ph\n",
				n, ret, id);
			ret = ret ? ret : -ENODEV;
			break;
		}
		ret = read_params(&p->bus[n], params);
		if (!ret)
			ret = check_params(p->dev, params, &geo);
		if (!ret && !ppn_030800p_geometry(&geo, NCAU_MAX, 2))
			ret = -ENODEV;
		if (ret) {
			dev_err(p->dev, "bus %u low-power reset verification geometry failed: %d\n", n, ret);
			break;
		}
		dev_info(p->dev, "bus %u post-reset PPN ID/geometry verified in low-power mode\n", n);
	}
	kfree(params);
	if (!ret)
		p->diag_transition_attempted = false;
	return ret;
}

#ifdef CONFIG_APPLE_PPN_ARRAY_READ_DIAGNOSTIC
static void ppn_page_stream_result(struct apple_ppn *p, u8 op,
				   unsigned int bank, unsigned int block,
				   unsigned int page, u8 status, int ret,
				   u32 payload_len, bool valid)
{
	u8 *h = p->diag_page_response;

	memset(h, 0, PPN_PAGE_STREAM_HEADER_SIZE);
	memcpy(h, "PPNG", 4);
	h[4] = 1;
	h[5] = op;
	h[6] = bank;
	h[7] = status;
	put_unaligned_le16(block, h + 8);
	put_unaligned_le16(page, h + 10);
	put_unaligned_le32((u32)ret, h + 12);
	put_unaligned_le32(payload_len, h + 16);
	put_unaligned_le32(p->diag_page_reads, h + 20);
	h[24] = valid ? 1 : 0;
	p->diag_page_response_len = PPN_PAGE_STREAM_HEADER_SIZE + payload_len;
}

static void ppn_page_stream_timeout(struct work_struct *work)
{
	struct apple_ppn *p = container_of(to_delayed_work(work),
						  struct apple_ppn,
						  diag_page_timeout_work);
	int ret = 0;

	mutex_lock(&p->lock);
	if (p->diag_page_stream_active && !p->gone) {
		dev_warn(p->dev, "read-only page stream idle timeout; issuing NAND RESET and verifying low-power mode\n");
		ret = ppn_diag_restore_low_power(p);
		if (ret) {
			dev_err(p->dev, "idle timeout could not verify low-power mode: %d\n", ret);
			mod_delayed_work(system_wq, &p->diag_page_timeout_work,
					 msecs_to_jiffies(PPN_PAGE_STREAM_IDLE_MS));
		} else {
			p->diag_page_stream_active = false;
		}
	}
	mutex_unlock(&p->lock);
}
#endif

int apple_ppn_read_page(struct apple_ppn *p, unsigned int bank, unsigned int block,
			unsigned int page, bool slc, u8 *data, u8 *meta, u8 *status)
{
	return -EPERM;
}
EXPORT_SYMBOL_GPL(apple_ppn_read_page);
#else
#ifndef CONFIG_APPLE_PPN_DISCOVERY_ONLY
int apple_ppn_read_page(struct apple_ppn *p, unsigned int bank, unsigned int block,
			unsigned int page, bool slc, u8 *data, u8 *meta, u8 *status)
{
	int ret, attempt;

	mutex_lock(&p->lock);
	if (p->gone) {
		ret = -ENODEV;
		goto out;
	}
	if (p->geo.caus == NCAU_MAX &&
	    (!allow_8bank_async || !p->geo.read_supported)) {
		ret = -EPERM;
		goto out;
	}
	for (attempt = 0; attempt < 2; attempt++) {
		*status = 0;
		ret = read_page_once(p, bank, block, page, slc, data, meta, status);
		if (!ret && !(*status & ST_GENERAL_ERR))
			break;
		dev_warn(p->dev, "read bank %u block %u page %u slc %d: ret %d status %#x\n",
			 bank, block, page, slc, ret, *status);
		if (attempt == 0 && ppn_bringup(p)) {
			ret = -EIO;
			break;
		}
	}
	if (!ret && (*status & ST_GENERAL_ERR))
		ret = -EIO;
out:
	mutex_unlock(&p->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(apple_ppn_read_page);
#else
int apple_ppn_read_page(struct apple_ppn *p, unsigned int bank, unsigned int block,
			unsigned int page, bool slc, u8 *data, u8 *meta, u8 *status)
{
	return -EPERM;
}
EXPORT_SYMBOL_GPL(apple_ppn_read_page);
#endif
#endif /* CONFIG_APPLE_PPN_ARRAY_READ_DIAGNOSTIC */

#if defined(SFTL_NO_WRITE) || defined(CONFIG_APPLE_PPN_DISCOVERY_ONLY)
/* The read-only build carries no program or erase sequence at all. */
int apple_ppn_erase(struct apple_ppn *p, unsigned int bank, unsigned int block)
{
	return -EPERM;
}
EXPORT_SYMBOL_GPL(apple_ppn_erase);

int apple_ppn_program(struct apple_ppn *p, const struct sftl_prog *pages, unsigned int n)
{
	return -EPERM;
}
EXPORT_SYMBOL_GPL(apple_ppn_program);

#else
int apple_ppn_erase(struct apple_ppn *p, unsigned int bank, unsigned int block)
{
	const struct ppn_bus *b = &p->bus[bank & 1];
	u8 st;
	int ret;

	if (!allow_write || !p->geo.write_supported)
		return -EPERM;
	if (inject_erase_now()) {
		dev_warn(p->dev, "erase bank %u block %u: injected failure\n", bank, block);
		return -EIO;
	}
	mutex_lock(&p->lock);
	if (p->gone) {
		ret = -ENODEV;
		goto out;
	}
	bus_soft_reset(b);
	ce_select(b);
	clear_events(b);
	ret = cmd_addr_cmd(b, OP_ERASE, OP_ERASE_CONFIRM,
			   make_row(p, bank >> 1, block, 0, false), ROW_ADDR_BYTES);
	if (!ret)
		ret = cmd_only(b, OP_STATUS_WAIT);
	if (!ret)
		ret = poll_wait(b, WAIT_ERASE_US, &st);
	if (!ret)
		ret = op_status(b, &st);
	if (!ret)
		ret = cmd_only(b, OP_END);
	ce_deselect(b);
	bus_soft_reset(b);
	if (!ret && st != ST_READY) {
		dev_err(p->dev, "erase bank %u block %u status %#x\n", bank, block, st);
		ret = -EIO;
	}
out:
	mutex_unlock(&p->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(apple_ppn_erase);

/* Issue a program on the bus up to its confirm, then arm the status poll. */
static int program_start(const struct apple_ppn *p, const struct ppn_bus *b,
			 const struct sftl_prog *pg)
{
	int ret;

	bus_soft_reset(b);
	ce_select(b);
	clear_events(b);
	ret = cmd_addr(b, OP_PROGRAM, make_row(p, pg->bank >> 1, pg->block, pg->page, pg->slc),
		       ROW_ADDR_BYTES);
	if (ret)
		return ret;
	/* As on the set-feature transmit, the confirm follows with no stop. */
	ret = tx_page(b, pg->data, pg->meta);
	if (!ret)
		ret = cmd_only(b, OP_PROG_CONFIRM);
	if (!ret)
		ret = cmd_only(b, OP_STATUS_WAIT);
	if (ret)
		return ret;
	poll_start(b);
	return 0;
}

/*
 * Program a batch.  Pages are programmed one per CE at a time; the two buses
 * overlap, which is what gives the write speed.
 */
int apple_ppn_program(struct apple_ppn *p, const struct sftl_prog *pages, unsigned int n)
{
	unsigned int i, next[NBUS] = { 0, 0 }, count[NBUS] = { 0, 0 };
	const struct sftl_prog *busy[NBUS] = { NULL, NULL };
	bool inject_fail[NBUS] = { false, false };
	ktime_t started[NBUS] = { 0, 0 };
	int ret = 0;

	if (!allow_write || !p->geo.write_supported)
		return -EPERM;
	for (i = 0; i < n; i++)
		count[pages[i].bank & 1]++;

	mutex_lock(&p->lock);
	if (p->gone) {
		ret = -ENODEV;
		goto out;
	}
	while (!ret && (next[0] < count[0] || next[1] < count[1] || busy[0] || busy[1])) {
		for (i = 0; i < NBUS; i++) {
			const struct ppn_bus *b = &p->bus[i];

			if (busy[i]) {
				u8 st;

				if (!poll_ready(b)) {
					if (ktime_us_delta(ktime_get(), started[i]) >
					    WAIT_STATUS_US) {
						dev_err(p->dev, "program timeout bus %u\n", i);
						ret = -ETIMEDOUT;
					}
					continue;
				}
				st = poll_finish(b);
				ce_deselect(b);
				bus_soft_reset(b);
				if (PPN_INJECT && inject_fail[i]) {
					dev_warn(p->dev, "program bank %u block %u page %u: injected failure (programmed)\n",
						 busy[i]->bank, busy[i]->block, busy[i]->page);
					st |= ST_FAIL;
					inject_fail[i] = false;
				}
				if (st & (ST_GENERAL_ERR | ST_FAIL)) {
					dev_err(p->dev, "program bank %u block %u page %u: status %#x\n",
						busy[i]->bank, busy[i]->block, busy[i]->page, st);
					ret = -EIO;
				}
				busy[i] = NULL;
			}
			if (!ret && !busy[i] && next[i] < count[i]) {
				/* This bus's next page, in batch order. */
				unsigned int k, seen = 0;

				for (k = 0; k < n; k++) {
					if ((pages[k].bank & 1) != i)
						continue;
					if (seen++ == next[i])
						break;
				}
				switch (inject_program_now()) {
				case 1:
					dev_warn(p->dev, "program bank %u block %u page %u: injected failure (not programmed)\n",
						 pages[k].bank, pages[k].block, pages[k].page);
					ret = -EIO;
					break;
				case 2:
					inject_fail[i] = true;
					break;
				}
				if (ret)
					break;
				ret = program_start(p, b, &pages[k]);
				if (ret) {
					dev_err(p->dev, "program start bus %u: %d\n", i, ret);
					break;
				}
				busy[i] = &pages[k];
				started[i] = ktime_get();
				next[i]++;
			}
		}
		cpu_relax();
	}
	/* Leave nothing armed behind us. */
	for (i = 0; i < NBUS; i++) {
		if (busy[i]) {
			poll_abort(&p->bus[i]);
			ce_deselect(&p->bus[i]);
			bus_soft_reset(&p->bus[i]);
		}
	}
	if (ret == -EIO) {
		int r = ppn_bringup(p);

		if (r)
			dev_err(p->dev, "recovery failed: %d\n", r);
	}
out:
	mutex_unlock(&p->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(apple_ppn_program);
#endif

bool apple_ppn_write_allowed(struct apple_ppn *p)
{
#if defined(SFTL_NO_WRITE) || defined(CONFIG_APPLE_PPN_DISCOVERY_ONLY)
	return false;
#else
	return allow_write && p->geo.write_supported;
#endif
}
EXPORT_SYMBOL_GPL(apple_ppn_write_allowed);

void apple_ppn_geometry(struct apple_ppn *p, struct apple_ppn_geo *geo)
{
	*geo = p->geo;
	geo->banks = NBUS * p->geo.caus;
}
EXPORT_SYMBOL_GPL(apple_ppn_geometry);

struct apple_ppn *apple_ppn_get(void)
{
	struct apple_ppn *p;

	mutex_lock(&ppn_global_lock);
	p = ppn_singleton;
	if (p && !try_module_get(THIS_MODULE))
		p = NULL;
	if (p)
		get_device(p->dev);
	mutex_unlock(&ppn_global_lock);
	return p;
}
EXPORT_SYMBOL_GPL(apple_ppn_get);

void apple_ppn_put(struct apple_ppn *p)
{
	put_device(p->dev);
	module_put(THIS_MODULE);
}
EXPORT_SYMBOL_GPL(apple_ppn_put);

static int apple_ppn_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct apple_ppn *p;
	int ret;

	if (hold_probe)
		return -ENXIO;

	p = devm_kzalloc(dev, sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	p->dev = dev;
	mutex_init(&p->lock);
#ifdef CONFIG_APPLE_PPN_ARRAY_READ_DIAGNOSTIC
	INIT_DELAYED_WORK(&p->diag_page_timeout_work, ppn_page_stream_timeout);
	if (allow_readonly_page_stream && !allow_readonly_metadata) {
		dev_err(dev, "page stream requires apple_ppn.allow_readonly_metadata=1\n");
		return -EINVAL;
	}
	if (allow_readonly_page_stream) {
		p->diag_page_scratch = devm_kmalloc(dev,
						    SFTL_PAGE_SIZE + SFTL_META_PAGE,
						    GFP_KERNEL);
		p->diag_page_response = devm_kmalloc(dev,
						     PPN_PAGE_STREAM_HEADER_SIZE +
						     SFTL_PAGE_SIZE + SFTL_META_PAGE,
						     GFP_KERNEL);
		if (!p->diag_page_scratch || !p->diag_page_response)
			return -ENOMEM;
	}
#endif
	/*
	 * Claim both register windows, so nothing else maps them while the
	 * driver owns the controller: another driver's request fails, and with
	 * CONFIG_IO_STRICT_DEVMEM neither can /dev/mem.
	 */
	if (!devm_request_mem_region(dev, FMI0_BASE, FMI_WINDOW, "apple-ppn bus 0") ||
	    !devm_request_mem_region(dev, FMI1_BASE, FMI_WINDOW, "apple-ppn bus 1")) {
		dev_err(dev, "PPN register windows are in use by something else\n");
		return -EBUSY;
	}
	p->bus[0].fmi = devm_ioremap(dev, FMI0_BASE, FMI_WINDOW);
	p->bus[1].fmi = devm_ioremap(dev, FMI1_BASE, FMI_WINDOW);
	if (!p->bus[0].fmi || !p->bus[1].fmi)
		return -ENOMEM;

	ret = ppn_bringup(p);
	if (ret) {
#ifdef CONFIG_APPLE_PPN_ARRAY_READ_DIAGNOSTIC
		if (p->diag_transition_attempted) {
			int restore = ppn_diag_restore_low_power(p);

			if (restore)
				dev_err(dev, "failed to restore low-power NAND mode after setup error: %d\n",
					restore);
		}
#endif
		return ret;
	}
#ifdef CONFIG_APPLE_PPN_ARRAY_READ_DIAGNOSTIC
	if (p->diag_transition_attempted) {
		int read_ret = allow_readonly_metadata ?
			ppn_vfl_snapshot_capture(p) : ppn_array_read_once_diag(p);
		int restore = 0;

		if (read_ret || !allow_readonly_page_stream)
			restore = ppn_diag_restore_low_power(p);

		if (read_ret)
			dev_err(dev, "one-shot NAND read-only diagnostic stopped: %d\n", read_ret);
		if (restore)
			dev_err(dev, "low-power NAND restore/verification failed: %d\n", restore);
		if (read_ret || restore) {
			kvfree(p->vfl_snapshot);
			p->vfl_snapshot = NULL;
			p->vfl_snapshot_size = 0;
			return read_ret ? read_ret : restore;
		}
		if (allow_readonly_page_stream) {
			p->diag_page_stream_active = true;
			mod_delayed_work(system_wq, &p->diag_page_timeout_work,
					 msecs_to_jiffies(PPN_PAGE_STREAM_IDLE_MS));
			dev_info(dev, "bounded read-only page stream active (OOB<=%u, full<=%u; idle RESET after %u ms)\n",
				 PPN_PAGE_STREAM_MAX_OOB_READS,
				 PPN_PAGE_STREAM_MAX_FULL_READS,
				 PPN_PAGE_STREAM_IDLE_MS);
		} else {
			dev_info(dev, "one-shot read-only diagnostic complete; RESET returned both buses to verified low-power mode\n");
		}
	}
#endif

	mutex_lock(&ppn_global_lock);
	ppn_singleton = p;
	mutex_unlock(&ppn_global_lock);
	platform_set_drvdata(pdev, p);
#ifdef CONFIG_APPLE_PPN_DISCOVERY_ONLY
	dev_info(dev, "PPN controller discovery-only ready (SET_FEATURE and array access compiled out)\n");
#else
	if (p->geo.caus == NCAU_MAX && !ppn_8bank_async_enabled())
		dev_info(dev, "PPN controller discovery ready (8-bank data reads gated)\n");
	else
		dev_info(dev, "PPN controller ready (PIO%s)\n",
			 apple_ppn_write_allowed(p) ? ", program/erase enabled" : ", read-only");
#endif
	return 0;
}

static void apple_ppn_remove(struct platform_device *pdev)
{
	struct apple_ppn *p = platform_get_drvdata(pdev);

#ifdef CONFIG_APPLE_PPN_ARRAY_READ_DIAGNOSTIC
	cancel_delayed_work_sync(&p->diag_page_timeout_work);
#endif
	mutex_lock(&ppn_global_lock);
	ppn_singleton = NULL;
	mutex_unlock(&ppn_global_lock);
	mutex_lock(&p->lock);
	p->gone = true;
#ifdef CONFIG_APPLE_PPN_ARRAY_READ_DIAGNOSTIC
	if (p->diag_page_stream_active) {
		int ret = ppn_diag_restore_low_power(p);

		if (ret)
			dev_err(p->dev, "remove could not verify low-power NAND mode: %d\n", ret);
		p->diag_page_stream_active = false;
	}
#endif
	mutex_unlock(&p->lock);
	kvfree(p->vfl_snapshot);
	p->vfl_snapshot = NULL;
	p->vfl_snapshot_size = 0;
}

static ssize_t bad_block_bitmap_read(struct file *file, struct kobject *kobj,
				     struct bin_attribute *attr, char *buf,
				     loff_t off, size_t count)
{
	struct apple_ppn *p = dev_get_drvdata(kobj_to_dev(kobj));
	size_t size = NBUS * p->geo.caus * DIV_ROUND_UP(p->geo.blocks, 8);

	if (!p->bbt_valid)
		return -EAGAIN;
	return memory_read_from_buffer(buf, count, &off, p->bad_block_bitmap, size);
}
static BIN_ATTR_RO(bad_block_bitmap, 0);

static ssize_t vfl_snapshot_read(struct file *file, struct kobject *kobj,
				 struct bin_attribute *attr, char *buf,
				 loff_t off, size_t count)
{
	struct apple_ppn *p = dev_get_drvdata(kobj_to_dev(kobj));

	if (!p->vfl_snapshot || !p->vfl_snapshot_size)
		return -EAGAIN;
	return memory_read_from_buffer(buf, count, &off, p->vfl_snapshot,
				       p->vfl_snapshot_size);
}
static BIN_ATTR_RO(vfl_snapshot, 0);

#ifdef CONFIG_APPLE_PPN_ARRAY_READ_DIAGNOSTIC
static ssize_t readonly_page_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct apple_ppn *p = dev_get_drvdata(dev);
	unsigned int bank = 0, block = 0, page = 0;
	char mode = 0;
	int consumed = 0, parsed, ret = 0;
	u8 status = 0xff;
	u32 payload_len = 0;
	bool valid = false;

	if (!count || count > 64)
		return -EINVAL;
	if (!allow_readonly_page_stream || !allow_readonly_metadata ||
	    !p->diag_page_response || !p->diag_page_scratch)
		return -EPERM;
	if (sysfs_streq(buf, "F")) {
		mutex_lock(&p->lock);
		if (!p->diag_page_stream_active)
			ret = -ESHUTDOWN;
		else
			ret = ppn_diag_restore_low_power(p);
		if (!ret)
			p->diag_page_stream_active = false;
		ppn_page_stream_result(p, PPN_PAGE_STREAM_OP_FINISH, 0, 0, 0,
				       status, ret, 0, !ret);
		mutex_unlock(&p->lock);
		cancel_delayed_work(&p->diag_page_timeout_work);
		return count;
	}
	parsed = sscanf(buf, "R %u %u %u %c %n", &bank, &block, &page,
			&mode, &consumed);
	if (parsed != 4 || consumed < 0 ||
	    (mode != 'O' && mode != 'F'))
		return -EINVAL;
	while (consumed < count && isspace((unsigned char)buf[consumed]))
		consumed++;
	if (consumed != count)
		return -EINVAL;

	mutex_lock(&p->lock);
	if (p->gone || !p->diag_page_stream_active) {
		ret = -ESHUTDOWN;
		goto response;
	}
	if (!ppn_030800p_geometry(&p->geo, NCAU_MAX, 2) ||
	    !p->geo.read_supported) {
		ret = -ENODEV;
		goto response;
	}
	if (bank >= NBUS * NCAU_MAX || block >= p->geo.blocks - 4 ||
	    page >= p->geo.mlc_pages) {
		ret = -ERANGE;
		goto response;
	}
	if (p->diag_page_reads >= PPN_PAGE_STREAM_MAX_OOB_READS +
					 PPN_PAGE_STREAM_MAX_FULL_READS ||
	    (mode == 'O' && p->diag_page_oob_reads >=
					 PPN_PAGE_STREAM_MAX_OOB_READS) ||
	    (mode == 'F' && p->diag_page_full_reads >=
					 PPN_PAGE_STREAM_MAX_FULL_READS)) {
		ret = -EDQUOT;
		goto response;
	}
	p->diag_page_reads++;
	if (mode == 'O')
		p->diag_page_oob_reads++;
	else
		p->diag_page_full_reads++;
	if (mode == 'F') {
		ret = read_page_once(p, bank, block, page, false,
				     p->diag_page_response + PPN_PAGE_STREAM_HEADER_SIZE,
				     p->diag_page_response + PPN_PAGE_STREAM_HEADER_SIZE +
					     SFTL_PAGE_SIZE, &status);
	} else {
		ret = read_page_once(p, bank, block, page, false,
				     p->diag_page_scratch,
				     p->diag_page_scratch + SFTL_PAGE_SIZE, &status);
		if (!ret && !(status & ST_GENERAL_ERR))
			memcpy(p->diag_page_response + PPN_PAGE_STREAM_HEADER_SIZE,
			       p->diag_page_scratch + SFTL_PAGE_SIZE,
			       SFTL_META_PAGE);
	}
	valid = !ret && !(status & ST_GENERAL_ERR);
	if (!valid && !ret)
		ret = -EIO;
	if (valid)
		payload_len = mode == 'O' ? SFTL_META_PAGE :
			SFTL_PAGE_SIZE + SFTL_META_PAGE;
	memzero_explicit(p->diag_page_scratch,
			 SFTL_PAGE_SIZE + SFTL_META_PAGE);
	if ((p->diag_page_reads & 0xff) == 0)
		dev_info(p->dev, "read-only stream progress: %u pages (%u OOB, %u full)\n",
			 p->diag_page_reads, p->diag_page_oob_reads,
			 p->diag_page_full_reads);
response:
	ppn_page_stream_result(p, mode == 'F' ? PPN_PAGE_STREAM_OP_FULL :
				       PPN_PAGE_STREAM_OP_OOB, bank, block, page,
			       status, ret, payload_len, valid);
	if (p->diag_page_stream_active)
		mod_delayed_work(system_wq, &p->diag_page_timeout_work,
				 msecs_to_jiffies(PPN_PAGE_STREAM_IDLE_MS));
	mutex_unlock(&p->lock);
	return count;
}
static DEVICE_ATTR_WO(readonly_page);

static ssize_t readonly_page_result_read(struct file *file,
					 struct kobject *kobj,
					 struct bin_attribute *attr,
					 char *buf, loff_t off, size_t count)
{
	struct apple_ppn *p = dev_get_drvdata(kobj_to_dev(kobj));
	ssize_t ret;

	mutex_lock(&p->lock);
	if (!p->diag_page_response_len)
		ret = -EAGAIN;
	else
		ret = memory_read_from_buffer(buf, count, &off,
					      p->diag_page_response,
					      p->diag_page_response_len);
	mutex_unlock(&p->lock);
	return ret;
}

static struct bin_attribute bin_attr_readonly_page_result = {
	.attr = { .name = "readonly_page_result", .mode = 0400 },
	.size = PPN_PAGE_STREAM_HEADER_SIZE + SFTL_PAGE_SIZE + SFTL_META_PAGE,
	.read = readonly_page_result_read,
};

static struct attribute *apple_ppn_attrs[] = {
	&dev_attr_readonly_page.attr,
	NULL,
};
#endif

static struct bin_attribute *apple_ppn_bin_attrs[] = {
	&bin_attr_bad_block_bitmap,
	&bin_attr_vfl_snapshot,
#ifdef CONFIG_APPLE_PPN_ARRAY_READ_DIAGNOSTIC
	&bin_attr_readonly_page_result,
#endif
	NULL,
};

static const struct attribute_group apple_ppn_group = {
#ifdef CONFIG_APPLE_PPN_ARRAY_READ_DIAGNOSTIC
	.attrs = apple_ppn_attrs,
#endif
	.bin_attrs = apple_ppn_bin_attrs,
};

static const struct attribute_group *apple_ppn_groups[] = {
	&apple_ppn_group,
	NULL,
};

static const struct of_device_id apple_ppn_of_match[] = {
	{ .compatible = "apple,s5l8942-ppn" },
	{ .compatible = "apple,s5l8940x-ppn" },
	{ }
};
MODULE_DEVICE_TABLE(of, apple_ppn_of_match);

static struct platform_driver apple_ppn_driver = {
	.probe = apple_ppn_probe,
	.remove_new = apple_ppn_remove,
	.driver = {
		.name = "apple-ppn",
		.of_match_table = apple_ppn_of_match,
		.dev_groups = apple_ppn_groups,
	},
};
module_platform_driver(apple_ppn_driver);

MODULE_DESCRIPTION("Apple A5 PPN NAND controller (PIO)");
MODULE_AUTHOR("Project Cascadia; hardware findings by crystal-lized");
MODULE_LICENSE("GPL");
