/*
 * Copyright (c) 2019-2023, Intel Corporation. All rights reserved.
 * Copyright (c) 2024-2025, Altera Corporation. All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <assert.h>
#include <errno.h>
#include <string.h>
#include <arch_helpers.h>
#include <common/debug.h>
#include <drivers/delay_timer.h>
#include <lib/mmio.h>
#include <platform_def.h>
#include "config_dma/socfpga_config_dma.h"

/* Bounded register polls that do not depend on the delay timer */
#define CONFIG_DMA_POLL_RETRIES		100000U

/* Driver State Structures */
struct dw_dma_chan {
	int id;
	bool in_use;
	uintptr_t base;				/* controller base */
	/* bookkeeping for LLI transfers */
	struct dw_dma_lli_desc *lli_virt;	/* pointer to first LLI used */
	int lli_count;
};

/* Static Variables */
static struct dw_dma_chan channels[MAX_CHANNELS];
static uintptr_t g_base = DMAC_BASE;

/*
 * Simple static descriptor pool. Replace with dynamic allocator if needed.
 * Temporary place the lli_desc at RAM, this struct will be allocating at the OCRAM,
 * and the HPS OCRAM is not mapped at the MNOC, thus accessing the LLI will failed,
 * temporarily place the LLI at DDR RAM 0x80040000, the software component need to
 * decide a proper allocated address for this
 */
#define LLI_POOL_BASE 0x80040000

static struct dw_dma_lli_desc (*lli_pool)
	[MAX_LLIS_PER_TRANSFER] =
	(struct dw_dma_lli_desc (*)[MAX_LLIS_PER_TRANSFER]) LLI_POOL_BASE;

/* Helper Functions */
static inline uintptr_t reg_addr(uintptr_t base, uint32_t off)
{
	return (base + off);
}

static inline uintptr_t chan_base(int ch)
{
	return reg_addr(g_base, CH_REG_OFF(ch, 0));
}

static inline bool chan_valid(int ch)
{
	return (ch >= 0) && (ch < MAX_CHANNELS) && channels[ch].in_use;
}

static inline bool chan_enabled(int ch)
{
	return (mmio_read_32(reg_addr(g_base, REG_DMAC_CHEN)) &
		DMAC_CHEN_EN(ch)) != 0U;
}

/* Reject requests that cannot be described by 4 KiB aligned LLIs. */
static int check_request(uint64_t src, uint64_t dst, uint32_t len,
			 uint8_t transfer_width_bytes)
{
	if (transfer_width_bytes != CONFIG_DMA_TR_WIDTH_BYTES) {
		ERROR("DW DMA: Unsupported transfer width %u\n",
		      transfer_width_bytes);
		return -EINVAL;
	}

	if ((len == 0U) || ((len % CONFIG_DMA_CHUNK_BYTES) != 0U)) {
		ERROR("DW DMA: Length 0x%x is not a non-zero 4 KiB multiple\n",
		      len);
		return -EINVAL;
	}

	if ((src % CONFIG_DMA_CHUNK_BYTES) != 0U) {
		ERROR("DW DMA: Source 0x%llx is not 4 KiB aligned\n",
		      (unsigned long long)src);
		return -EINVAL;
	}

	if ((src >= CONFIG_DMA_ADDR_LIMIT) ||
	    (len > (CONFIG_DMA_ADDR_LIMIT - src))) {
		ERROR("DW DMA: Source range 0x%llx+0x%x out of range\n",
		      (unsigned long long)src, len);
		return -ERANGE;
	}

	if ((dst >= CONFIG_DMA_ADDR_LIMIT) ||
	    ((dst % CONFIG_DMA_TR_WIDTH_BYTES) != 0U)) {
		ERROR("DW DMA: Invalid destination 0x%llx\n",
		      (unsigned long long)dst);
		return -EINVAL;
	}

	return 0;
}

/* Initialization / Reset */
void dw_dma_init(uintptr_t base_addr)
{
	unsigned int retry = CONFIG_DMA_POLL_RETRIES;
	int i;

	g_base = base_addr;

	/* Assert reset, the bit self-clears once reset completes */
	mmio_write_32(reg_addr(g_base, REG_DMAC_RESET), 0x1);
	while (((mmio_read_32(reg_addr(g_base, REG_DMAC_RESET)) & 0x1U) != 0U) &&
	       (--retry != 0U)) {
	}

	if (retry == 0U) {
		WARN("DW DMA: Reset did not complete\n");
	}

	for (i = 0; i < MAX_CHANNELS; ++i) {
		channels[i].id = i;
		channels[i].in_use = false;
		channels[i].base = g_base;
		channels[i].lli_virt = NULL;
		channels[i].lli_count = 0;

		/* Disable the channel and drop any stale status */
		mmio_write_32(reg_addr(g_base, REG_DMAC_CHEN), DMAC_CHEN_EN_WE(i));
		mmio_write_32(chan_base(i) + REG_CH_INTCLEAR, CH_INTCLEAR_ALL);
	}

	/* Enable DMAC */
	mmio_write_32(reg_addr(g_base, REG_DMAC_CFG), 0x3);

	VERBOSE("DW DMA: Initialized at 0x%lx\n", g_base);
}

void dw_dma_deinit(void)
{
	int i;

	/* Stop all channels and clear state */
	for (i = 0; i < MAX_CHANNELS; ++i) {
		if (channels[i].in_use) {
			(void)dw_dma_abort(i);
		}

		channels[i].in_use = false;
		channels[i].lli_virt = NULL;
		channels[i].lli_count = 0;
	}

	VERBOSE("DW DMA: Deinitialized\n");
}

/* Channel Management */
int dw_dma_chan_alloc(void)
{
	int i;

	for (i = 0; i < MAX_CHANNELS; ++i) {
		if (!channels[i].in_use) {
			channels[i].in_use = true;
			channels[i].lli_virt = NULL;
			channels[i].lli_count = 0;
			VERBOSE("DW DMA: Allocated channel %d\n", i);
			return i;
		}
	}

	ERROR("DW DMA: No free channel available\n");
	return -ENOMEM;
}

void dw_dma_chan_free(int ch)
{
	if (!chan_valid(ch)) {
		return;
	}

	(void)dw_dma_abort(ch);
	mmio_write_32(chan_base(ch) + REG_CH_CFG_HI, 0);

	channels[ch].in_use = false;
	channels[ch].lli_virt = NULL;
	channels[ch].lli_count = 0;

	VERBOSE("DW DMA: channel %d is free\n", ch);
}

/*
 * Stop a channel: suspend it so in-flight bursts drain, then disable it
 * and clear its status so the channel can be programmed again.
 */
int dw_dma_abort(int ch)
{
	uintptr_t chen = reg_addr(g_base, REG_DMAC_CHEN);
	uintptr_t chbase;
	unsigned int retry;

	if ((ch < 0) || (ch >= MAX_CHANNELS)) {
		return -EINVAL;
	}

	chbase = chan_base(ch);

	if (chan_enabled(ch)) {
		mmio_write_32(chen, DMAC_CHEN_SUSP(ch) | DMAC_CHEN_SUSP_WE(ch));

		retry = CONFIG_DMA_POLL_RETRIES;
		while (((mmio_read_32(chbase + REG_CH_INTSTATUS) &
			 CH_INTSTAT_CH_SUSPENDED) == 0U) && (--retry != 0U)) {
		}

		mmio_write_32(chen, DMAC_CHEN_EN_WE(ch) | DMAC_CHEN_SUSP_WE(ch));

		retry = CONFIG_DMA_POLL_RETRIES;
		while (chan_enabled(ch) && (--retry != 0U)) {
		}
	}

	mmio_write_32(chbase + REG_CH_INTCLEAR, CH_INTCLEAR_ALL);

	if (chan_enabled(ch)) {
		ERROR("DW DMA: Channel %d failed to stop\n", ch);
		return -ETIMEDOUT;
	}

	return 0;
}

/*
 * Multiblock preparation using LLI descriptors
 * - Splits the transfer into LLIs of up to 4 MiB each
 * - Source increments, destination stays fixed at the stream FIFO
 * - Flow control is the StreamSplitter credit handshake on the source side
 * - Does NOT start the channel; caller must call dw_dma_start(ch)
 *
 * LLI and source addresses are DMA (identity-mapped physical) addresses.
 */
int dw_dma_prep_h2d_multiblock(int ch, uintptr_t src_addr,
			       uintptr_t dst_periph_addr,
			       uint32_t len_bytes,
			       uint8_t src_periph_hs_id,
			       uint8_t transfer_width_bytes)
{
	uintptr_t chbase;
	uint32_t ctl_low;
	uint32_t cfg_hi;
	uint32_t remaining;
	uint64_t src = src_addr;
	uint64_t dst = dst_periph_addr;
	uint64_t next;
	int count;
	int i;
	int ret;

	if (!chan_valid(ch)) {
		return -EINVAL;
	}

	ret = check_request(src, dst, len_bytes, transfer_width_bytes);
	if (ret != 0) {
		return ret;
	}

	count = (int)div_round_up(len_bytes, CONFIG_DMA_MAX_LLI_BYTES);
	if (count > MAX_LLIS_PER_TRANSFER) {
		ERROR("DW DMA: %d LLIs needed, pool holds %d\n",
		      count, MAX_LLIS_PER_TRANSFER);
		return -ENOMEM;
	}

	if (chan_enabled(ch)) {
		ERROR("DW DMA: Channel %d is busy\n", ch);
		return -EBUSY;
	}

	chbase = chan_base(ch);

	ctl_low = CH_CTL_SRC_TR_WIDTH(CH_CTL_TR_WIDTH_256) |
		  CH_CTL_DST_TR_WIDTH(CH_CTL_TR_WIDTH_256) |
		  CH_CTL_SRC_MSIZE(CH_CTL_MSIZE_128) |
		  CH_CTL_DST_MSIZE(CH_CTL_MSIZE_1) |
		  CH_CTL_SINC(CH_CTL_ADDR_INC) |
		  CH_CTL_DINC(CH_CTL_ADDR_FIXED);

	remaining = len_bytes;
	for (i = 0; i < count; ++i) {
		struct dw_dma_lli_desc *d = &lli_pool[ch][i];
		uint32_t seg = MIN(remaining, CONFIG_DMA_MAX_LLI_BYTES);

		memset(d, 0, sizeof(*d));

		d->sar_low = (uint32_t)src;
		d->sar_high = (uint32_t)(src >> 32);
		d->dar_low = (uint32_t)dst;
		d->dar_high = (uint32_t)(dst >> 32);
		d->block_ts = (seg / CONFIG_DMA_TR_WIDTH_BYTES) - 1U;
		d->ctl_low = ctl_low;
		d->ctl_high = LLI_CTL_HIGH_VALID_BIT;

		if (i == (count - 1)) {
			d->ctl_high |= LLI_CTL_HIGH_LAST_BYTE;
		} else {
			next = (uint64_t)(uintptr_t)&lli_pool[ch][i + 1];
			d->llp_low = (uint32_t)next;
			d->llp_high = (uint32_t)(next >> 32);
		}

		src += seg;
		remaining -= seg;
	}

	/* Descriptors must reach memory before the DMA fetches them */
	flush_dcache_range((uintptr_t)&lli_pool[ch][0],
			   (size_t)count * sizeof(struct dw_dma_lli_desc));

	mmio_write_32(chbase + REG_CH_INTCLEAR, CH_INTCLEAR_ALL);

	/*
	 * MULTI_BLK_TYPE is fixed in hardware, so CFG_LO is left untouched.
	 * Source uses the hardware handshake, destination handshake is unused.
	 */
	cfg_hi = CH_CFG_H_TT_FC(TT_FC_PER_TO_MEM_DMAC) |
		 CH_CFG_H_HS_SEL_SRC(CH_CFG_HS_SEL_HW) |
		 CH_CFG_H_HS_SEL_DST(CH_CFG_HS_SEL_SW) |
		 CH_CFG_H_SRC_PER(src_periph_hs_id) |
		 CH_CFG_H_PRIORITY(0) |
		 CH_CFG_H_SRC_OSR_LMT(0xF) |
		 CH_CFG_H_DST_OSR_LMT(0xF);
	mmio_write_32(chbase + REG_CH_CFG_HI, cfg_hi);

	mmio_write_32(chbase + REG_CH_INTSTATUS_ENABLE, CH_INTSTAT_ENABLE_MASK);

	/*
	 * Only the source side walks the LLI chain; the destination is
	 * contiguous, so DAR must also be programmed in the channel registers.
	 */
	mmio_write_32(chbase + REG_CH_SRC_ADDR, lli_pool[ch][0].sar_low);
	mmio_write_32(chbase + REG_CH_SRC_ADDR + 4U, lli_pool[ch][0].sar_high);
	mmio_write_32(chbase + REG_CH_DST_ADDR, (uint32_t)dst);
	mmio_write_32(chbase + REG_CH_DST_ADDR + 4U, (uint32_t)(dst >> 32));
	mmio_write_32(chbase + REG_CH_BLOCK_TS, lli_pool[ch][0].block_ts);
	mmio_write_32(chbase + REG_CH_CTL, ctl_low);

	next = (uint64_t)(uintptr_t)&lli_pool[ch][0];
	mmio_write_32(chbase + REG_CH_LLP, (uint32_t)next);
	mmio_write_32(chbase + REG_CH_LLP_HI, (uint32_t)(next >> 32));

	channels[ch].lli_virt = &lli_pool[ch][0];
	channels[ch].lli_count = count;

	VERBOSE("DW DMA: Prepared transfer on channel %d, %d descriptors\n",
		ch, count);

	return 0;
}

/*
 * Single-request preparation. The Config DMA always walks a linked list,
 * so a request of up to 4 MiB is described by a single LLI.
 */
int dw_dma_prep_h2d_ex(int ch, uintptr_t src_addr,
		       uintptr_t dst_periph_addr,
		       uint32_t len_bytes,
		       uint8_t src_periph_hs_id,
		       uint8_t transfer_width_bytes)
{
	return dw_dma_prep_h2d_multiblock(ch, src_addr, dst_periph_addr,
					  len_bytes, src_periph_hs_id,
					  transfer_width_bytes);
}

int dw_dma_prep_h2d(int ch, uintptr_t src_addr,
			uintptr_t dst_periph_addr,
			uint32_t len)
{
	return dw_dma_prep_h2d_ex(ch, src_addr, dst_periph_addr, len,
				0 /* hs id default */,
				CONFIG_DMA_TR_WIDTH_BYTES);
}

/* Transfer Control */
int dw_dma_submit(int ch)
{
	(void)ch;
	return 0;
}

int dw_dma_start(int ch)
{
	if (!chan_valid(ch)) {
		return -EINVAL;
	}

	if ((channels[ch].lli_virt == NULL) || (channels[ch].lli_count == 0)) {
		ERROR("DW DMA: Channel %d has no prepared LLI\n", ch);
		return -EINVAL;
	}

	VERBOSE("DW DMA: Starting channel %d\n", ch);

	mmio_write_32(reg_addr(g_base, REG_DMAC_CHEN),
		      DMAC_CHEN_EN(ch) | DMAC_CHEN_EN_WE(ch));

	return 0;
}

/* Polling wait for completion with timeout_ms (simple busy-wait) */
int dw_dma_wait_for_completion(int ch, uint32_t timeout_ms)
{
	uintptr_t chbase;
	uint32_t status = 0;
	unsigned int elapsed = 0;

	if (!chan_valid(ch)) {
		return -EINVAL;
	}

	chbase = chan_base(ch);

	VERBOSE("DW DMA: In DMA wait\n");

	while (elapsed < timeout_ms) {
		status = mmio_read_32(chbase + REG_CH_INTSTATUS);

		if ((status & CH_INTSTAT_ERROR_MASK) != 0U) {
			ERROR("DW DMA: Error on channel %d, status=0x%x\n",
			      ch, status);
			(void)dw_dma_abort(ch);
			return -EIO;
		}

		if ((status & CH_INTSTAT_DMA_TFR_DONE) != 0U) {
			mmio_write_32(chbase + REG_CH_INTCLEAR, status);
			return 0;
		}

		udelay(1000);
		elapsed++;
	}

	ERROR("DW DMA: Timeout on channel %d after %u ms, final status=0x%x\n",
		ch, elapsed, status);
	(void)dw_dma_abort(ch);
	return -ETIMEDOUT;
}

/*
 * prepare + submit + start + wait
 * DMA completion only means the data left DDR; the caller must still
 * check the SDM configuration status through the mailbox.
 */
int dw_dma_transfer_h2d_blocking(int ch, uintptr_t src_addr,
					uintptr_t dst_periph_addr,
					uint32_t len,
					uint32_t timeout_ms)
{
	int r;

	INFO("DW DMA: Preparing transfer - src=0x%lx, dst=0x%lx, len=%u\n",
		src_addr, dst_periph_addr, len);

	r = dw_dma_prep_h2d(ch, src_addr, dst_periph_addr, len);
	if (r != 0) {
		ERROR("DW DMA: dw_dma_prep_h2d failed: %d\n", r);
		return r;
	}

	dw_dma_submit(ch);

	r = dw_dma_start(ch);
	if (r != 0) {
		return r;
	}

	return dw_dma_wait_for_completion(ch, timeout_ms);
}

/* cleanup LLI state for channel (does not change HW) */
void dw_dma_cleanup_llp(int ch)
{
	if (ch < 0 || ch >= MAX_CHANNELS) {
		return;
	}

	channels[ch].lli_virt = NULL;
	channels[ch].lli_count = 0;
	/* Note: do not free static pool; if dynamic allocation used, free here */
}

/* Interrupt Handler */
void dw_dma_irq_handler(void)
{
	int ch;
	uint32_t status;
	uintptr_t chbase;

	for (ch = 0; ch < MAX_CHANNELS; ++ch) {
		chbase = chan_base(ch);
		status = mmio_read_32(chbase + REG_CH_INTSTATUS);

		if (status != 0U) {
			mmio_write_32(chbase + REG_CH_INTCLEAR, status);
			/* user callback could be invoked here */
			VERBOSE("DW DMA: IRQ handler - channel %d status 0x%x\n",
				ch, status);
		}
	}
}
