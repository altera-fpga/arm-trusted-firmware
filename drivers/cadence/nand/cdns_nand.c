/*
 * Copyright (c) 2022-2023, Intel Corporation. All rights reserved.
 * Copyright (c) 2025, Altera Corporation. All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <string.h>

#include <arch_helpers.h>
#include <common/debug.h>
#include <drivers/cadence/cdns_nand.h>
#include <drivers/cadence/cdns_nand_bbt.h>
#include <drivers/delay_timer.h>
#include <drivers/nand.h>
#include <lib/mmio.h>
#include <lib/utils.h>
#include <platform_def.h>

/* NAND flash device information struct */
static cnf_dev_info_t dev_info;

/*
 * Scratch buffers for read and write operations
 * DMA transfer of Cadence NAND expects data 8 bytes aligned
 * to be written to register.
 */
static uint8_t *scratch_buff = (uint8_t *)PLAT_NAND_SCRATCH_BUFF;

static int cdns_nand_mtd_block_is_bad(unsigned int block);
static int cdns_nand_io_read(unsigned int offset, uintptr_t buffer,
			     size_t length, size_t *out_length);

/* Wait for controller to be in idle state */
static inline void cdns_nand_wait_idle(void)
{
	uint32_t reg = 0U;

	do {
		udelay(CNF_DEF_DELAY_US);
		reg = mmio_read_32(CNF_CMDREG(CTRL_STATUS));
	} while (CNF_GET_CTRL_BUSY(reg) != 0U);
}

/* Wait for given thread to be in ready state */
static inline void cdns_nand_wait_thread_ready(uint8_t thread_id)
{
	uint32_t reg = 0U;

	do {
		udelay(CNF_DEF_DELAY_US);
		reg = mmio_read_32(CNF_CMDREG(TRD_STATUS));
		reg &= (1U << (uint32_t)thread_id);
	} while (reg != 0U);
}

static inline uint32_t cdns_nand_get_thread_status(uint8_t thread_id)
{
	uint32_t status = 0U;

	/* Select thread */
	mmio_write_32(CNF_CMDREG(CMD_STAT_PTR), (uint32_t)thread_id);

	/* Get last command status. */
	status = mmio_read_32(CNF_CMDREG(CMD_STAT));

	return status;
}

/* Check if the last operation/command in selected thread is completed */
static int cdns_nand_last_opr_status(uint8_t thread_id)
{
	uint8_t nthreads = 0U;
	uint32_t reg = 0U;

	/* Get number of threads */
	reg = mmio_read_32(CNF_CTRLPARAM(FEATURE));
	nthreads = CNF_GET_NTHREADS(reg);

	if (thread_id > nthreads) {
		ERROR("%s: Invalid thread ID\n", __func__);
		return -EINVAL;
	}

	/* Select thread */
	mmio_write_32(CNF_CMDREG(CMD_STAT_PTR), (uint32_t)thread_id);

	uint32_t err_mask = CNF_ECMD | CNF_EECC | CNF_EDEV | CNF_EDQS | CNF_EFAIL |
				CNF_EBUS | CNF_EDI | CNF_EPAR | CNF_ECTX | CNF_EPRO;

	do {
		udelay(CNF_DEF_DELAY_US * 2);
		reg = mmio_read_32(CNF_CMDREG(CMD_STAT));
	} while ((reg & CNF_CMPLT) == 0U);

	/* last operation is completed, make sure no other error bits are set */
	if ((reg & err_mask) == 1U) {
		ERROR("%s, CMD_STATUS:0x%x\n", __func__, reg);
		return -EIO;
	}

	return 0;
}

/* Set feature command */
int cdns_nand_set_feature(uint8_t feat_addr, uint8_t feat_val, uint8_t thread_id)
{
	/* Wait for thread to be ready */
	cdns_nand_wait_thread_ready(thread_id);

	/* Set feature address */
	mmio_write_32(CNF_CMDREG(CMD_REG1), (uint32_t)feat_addr);
	/* Set feature volume */
	mmio_write_32(CNF_CMDREG(CMD_REG2), (uint32_t)feat_val);

	/* Set feature command */
	uint32_t reg = (CNF_WORK_MODE_PIO << CNF_CMDREG0_CT);

	reg |= (thread_id << CNF_CMDREG0_TRD);
	reg |= (CNF_DEF_VOL_ID << CNF_CMDREG0_VOL);
	reg |= (CNF_INT_DIS << CNF_CMDREG0_INTR);
	reg |= (CNF_CT_SET_FEATURE << CNF_CMDREG0_CMD);
	mmio_write_32(CNF_CMDREG(CMD_REG0), reg);

	return cdns_nand_last_opr_status(thread_id);
}

/* Reset command to the selected device */
int cdns_nand_reset(uint8_t thread_id)
{
	/* Operation is executed in selected thread */
	cdns_nand_wait_thread_ready(thread_id);

	/* Select memory */
	mmio_write_32(CNF_CMDREG(CMD_REG4),
			(CNF_DEF_DEVICE << CNF_CMDREG4_MEM));

	/* Issue reset command */
	uint32_t reg = (CNF_WORK_MODE_PIO << CNF_CMDREG0_CT);

	reg |= (thread_id << CNF_CMDREG0_TRD);
	reg |= (CNF_DEF_VOL_ID << CNF_CMDREG0_VOL);
	reg |= (CNF_INT_DIS << CNF_CMDREG0_INTR);
	reg |= (CNF_CT_RESET_ASYNC << CNF_CMDREG0_CMD);
	mmio_write_32(CNF_CMDREG(CMD_REG0), reg);

	return cdns_nand_last_opr_status(thread_id);
}

/* Set operation work mode */
static void cdns_nand_set_opr_mode(void)
{
	/* Wait for controller to be in idle state */
	cdns_nand_wait_idle();
	/* NAND mini controller settings for SDR mode and Combo PHY settings. */
	mmio_write_32(CNF_MINICTRL(ASYNC_TOGGLE_TIMINGS), CNF_ASYNC_TOGGLE_TIMINGS_VAL);
	mmio_write_32(CNF_MINICTRL(TIMINGS0), CNF_MINICTRL_TIMINGS0_VAL);
	mmio_write_32(CNF_MINICTRL(TIMINGS1), CNF_MINICTRL_TIMINGS1_VAL);
	mmio_write_32(CNF_MINICTRL(TIMINGS2), CNF_MINICTRL_TIMINGS2_VAL);
	mmio_write_32(CNF_MINICTRL(DLL_PHY_CTRL), CNF_DLL_PHY_CTRL_VAL);
	mmio_write_32(CP_CTB(CTRL_REG), CP_CTRL_REG_SDR);
	mmio_write_32(CP_CTB(TSEL_REG), CP_TSEL_REG_SDR);
	mmio_write_32(CP_DLL(DQ_TIMING_REG), CP_DQ_TIMING_REG_SDR);
	mmio_write_32(CP_DLL(DQS_TIMING_REG), CP_DQS_TIMING_REG_SDR);
	mmio_write_32(CP_DLL(GATE_LPBK_CTRL_REG), CP_GATE_LPBK_CTRL_REG_SDR);
	mmio_write_32(CP_DLL(MASTER_CTRL_REG), CP_DLL_MASTER_CTRL_REG_SDR);
	mmio_write_32(CP_DLL(SLAVE_CTRL_REG), CP_DLL_SLAVE_CTRL_REG_SDR);

	/* Wait for controller to be in idle state */
	cdns_nand_wait_idle();
	/* Set operation work mode in common settings to SDR. */
	mmio_clrbits_32(CNF_MINICTRL(CMN_SETTINGS), (BIT(1) | BIT(0)));
}

/* Data transfer configuration */
static void cdns_nand_transfer_config(void)
{
	/* Wait for controller to be in idle state */
	cdns_nand_wait_idle();

	/* DMA burst select */
	mmio_write_32(CNF_CTRLCFG(DMA_SETTINGS),
			(CNF_DMA_BURST_SIZE_MAX << CNF_DMA_SETTINGS_BURST) |
			(1 << CNF_DMA_SETTINGS_OTE));

	/* Enable pre-fetching for 1K */
	mmio_write_32(CNF_CTRLCFG(FIFO_TLEVEL),
			(CNF_DMA_PREFETCH_SIZE << CNF_FIFO_TLEVEL_POS) |
			(CNF_DMA_PREFETCH_SIZE << CNF_FIFO_TLEVEL_DMA_SIZE));

	/* Disable cache and multi-plane operations. */
	mmio_write_32(CNF_CTRLCFG(MULTIPLANE_CFG), 0);
	mmio_write_32(CNF_CTRLCFG(CACHE_CFG), 0);

	/* ECC engine configuration. */
	mmio_write_32(CNF_CTRLCFG(ECC_CFG0), CNF_ECC_CFG0_VAL);

	/*
	 * Skip-bytes protects factory BBM in spare. Offset must be page_size
	 * (start of OOB), not a hard-coded 8K assumption.
	 */
	mmio_write_32(CNF_MINICTRL(SKIP_BYTES_CFG), CNF_SKIP_BYTES_CFG_VAL);
	mmio_write_32(CNF_MINICTRL(SKIP_BYTES_OFFSET),
		      (dev_info.page_size != 0U) ?
		      dev_info.page_size : CNF_SKIP_BYTES_OFFSET_VAL);

	/* Transfer config - sector count, sector size, last sector size. */
	mmio_write_32(CNF_CTRLCFG(TRANS_CFG0), CNF_TRANS_CFG0_VAL);
	mmio_write_32(CNF_CTRLCFG(TRANS_CFG1), CNF_TRANS_CFG1_VAL);

	/* Disable pre-fetching. */
	cdns_nand_wait_idle();
	mmio_write_32(CNF_CTRLCFG(FIFO_TLEVEL), 0);

	NOTICE("CNF: xfer cfg skip=0x%x off=0x%x ecc0=0x%x t0=0x%x t1=0x%x\n",
	       mmio_read_32(CNF_MINICTRL(SKIP_BYTES_CFG)),
	       mmio_read_32(CNF_MINICTRL(SKIP_BYTES_OFFSET)),
	       mmio_read_32(CNF_CTRLCFG(ECC_CFG0)),
	       mmio_read_32(CNF_CTRLCFG(TRANS_CFG0)),
	       mmio_read_32(CNF_CTRLCFG(TRANS_CFG1)));
}

/* Update the nand flash device info */
static int cdns_nand_update_dev_info(void)
{
	uint32_t reg = 0U;
	static const char *const device_type[] = {
		"Unknown",
		"ONFI",
		"JEDEC/Toggle",
		"Legacy"
	};

	NOTICE("CNF: NAND Flash Device details\n");

	/* Get Manufacturer ID and Device ID. */
	reg = mmio_read_32(CNF_CTRLPARAM(MFR_ID));
	dev_info.mfr_id = FIELD_GET(CNF_MFR_ID_MASK, reg);
	dev_info.dev_id = FIELD_GET(CNF_DEV_ID_MASK, reg);
	NOTICE(" -- Manufacturer ID: 0x%02x\n", dev_info.mfr_id);
	NOTICE(" -- Device ID: 0x%02x\n", dev_info.dev_id);

	/* Read the Device type and number of LUNs. */
	reg = mmio_read_32(CNF_CTRLPARAM(DEV_PARAMS0));
	dev_info.type = CNF_GET_DEV_TYPE(reg);
	NOTICE(" -- Device type '%s' detected\n", device_type[dev_info.type]);
	if (dev_info.type == CNF_DT_UNKNOWN) {
		ERROR("CNF: Device type is 'Unknown', exit\n");
		return -ENXIO;
	}
	dev_info.nluns = CNF_GET_NLUNS(reg);

	/* Pages per block - number of pages in a block. */
	reg = mmio_read_32(CNF_CTRLCFG(DEV_LAYOUT));
	dev_info.npages_per_block = CNF_GET_NPAGES_PER_BLOCK(reg);
	INFO(" -- Pages per block: %d\n", dev_info.npages_per_block);

	/* Sector size and last sector size */
	reg = mmio_read_32(CNF_CTRLCFG(TRANS_CFG1));
	dev_info.sector_size = CNF_GET_SCTR_SIZE(reg);
	dev_info.last_sector_size = CNF_GET_LAST_SCTR_SIZE(reg);

	/* Page size and spare size */
	reg = mmio_read_32(CNF_CTRLPARAM(DEV_AREA));
	dev_info.page_size = CNF_GET_PAGE_SIZE(reg);
	dev_info.spare_size = CNF_GET_SPARE_SIZE(reg);
	NOTICE(" -- Page main area size: %d bytes\n", dev_info.page_size);
	NOTICE(" -- Page spare area size: %d bytes\n", dev_info.spare_size);

	/* Device blocks per LUN */
	dev_info.nblocks_per_lun = mmio_read_32(CNF_CTRLPARAM(DEV_BLOCKS_PLUN));
	NOTICE(" -- Blocks per LUN: %d\n", dev_info.nblocks_per_lun);

	/* Calculate block size and total device size */
	dev_info.block_size = (dev_info.npages_per_block * dev_info.page_size);
	NOTICE(" -- Pages per block: %d\n", dev_info.npages_per_block);
	NOTICE(" -- Block/erase size: %d bytes\n", dev_info.block_size);

	dev_info.total_size = ((unsigned long long)dev_info.block_size *
				(unsigned long long)dev_info.nblocks_per_lun *
				dev_info.nluns);
	NOTICE(" -- Total device size: %llu bytes\n", dev_info.total_size);

	return 0;
}

/* NAND Flash Controller/Host initialization */
int cdns_nand_host_init(void)
{
	uint32_t reg = 0U;
	int ret = 0;
	uint32_t timeout_count = (CNF_DD_INIT_COMP_US / CNF_DEF_DELAY_US);

	INFO("CNF: Starting Device Discovery Process\n");
	NOTICE("CNF: host_init: waiting for device discovery...\n");
	do {
		/* Read controller status register for init complete */
		reg = mmio_read_32(CNF_CMDREG(CTRL_STATUS));

		/* Verify the device INIT state, break if complete. */
		if (CNF_GET_INIT_COMP(reg))
			break;

		udelay(CNF_DEF_DELAY_US);
	} while (--timeout_count != 0);

	if (timeout_count == 0) {
		ERROR("CNF: Device Discovery Process timed out\n");
		return -ETIMEDOUT;
	}

	NOTICE("CNF: host_init: device discovery complete (CTRL_STATUS=0x%x)\n",
	       mmio_read_32(CNF_CMDREG(CTRL_STATUS)));
	ret = cdns_nand_update_dev_info();
	if (ret != 0) {
		return ret;
	}

	/* Status polling mode, device control and status register. */
	cdns_nand_wait_idle();
	mmio_clrbits_32(CNF_CTRLCFG(RDST_CTRL_0), BIT(0));

	/* Write protect. */
	cdns_nand_wait_idle();
	mmio_setbits_32(CNF_MINICTRL(WP_SETTINGS), BIT(0));

	/* Set operation work mode */
	cdns_nand_set_opr_mode();

	/* Set data transfer configuration parameters */
	cdns_nand_transfer_config();

	NOTICE("CNF: host_init: NAND controller ready (scratch=0x%lx)\n",
	       (unsigned long)PLAT_NAND_SCRATCH_BUFF);

	return 0;
}

/* erase: Block erase command */
int cdns_nand_erase(uint32_t offset, uint32_t size)
{
	/* Determine the starting block offset i.e row address */
	uint32_t row_address = dev_info.npages_per_block * offset;

	/* Wait for thread to be in ready state */
	cdns_nand_wait_thread_ready(CNF_DEF_TRD);

	/*Set row address */
	mmio_write_32(CNF_CMDREG(CMD_REG1), row_address);

	/* Operation bank number */
	mmio_write_32(CNF_CMDREG(CMD_REG4), (CNF_DEF_DEVICE << CNF_CMDREG4_MEM));

	/* Block erase command */
	uint32_t reg = (CNF_WORK_MODE_PIO << CNF_CMDREG0_CT);

	reg |= (CNF_DEF_TRD << CNF_CMDREG0_TRD);
	reg |= (CNF_DEF_VOL_ID << CNF_CMDREG0_VOL);
	reg |= (CNF_INT_DIS << CNF_CMDREG0_INTR);
	reg |= (CNF_CT_ERASE << CNF_CMDREG0_CMD);
	reg |= (((size-1) & 0xFF) << CNF_CMDREG0_CMD);
	mmio_write_32(CNF_CMDREG(CMD_REG0), reg);

	/* Wait for erase operation to complete */
	return cdns_nand_last_opr_status(CNF_DEF_TRD);
}

static uint32_t cdns_nand_get_row_address(uint32_t page, uint32_t block)
{
	uint32_t row_address = 0U;
	uint32_t req_bits = 0U;

	/* The device info is not populated yet. */
	if (dev_info.npages_per_block == 0U)
		return 0;

	for (uint32_t i = 0U; i < sizeof(uint32_t) * 8; i++) {
		if ((1U << i) & dev_info.npages_per_block)
			req_bits = i;
	}

	row_address = ((page & GENMASK_32((req_bits - 1), 0)) |
			(block << req_bits));

	return row_address;
}

/* NAND Flash page read */
static int cdns_nand_read_page(uint32_t block, uint32_t page, uintptr_t buffer)
{

	/* Wait for thread to be ready */
	cdns_nand_wait_thread_ready(CNF_DEF_TRD);

	/* Select device */
	mmio_write_32(CNF_CMDREG(CMD_REG4),
			(CNF_DEF_DEVICE << CNF_CMDREG4_MEM));

	/* Set host memory address for DMA transfers */
	mmio_write_32(CNF_CMDREG(CMD_REG2), (buffer & UINT32_MAX));
	mmio_write_32(CNF_CMDREG(CMD_REG3), ((buffer >> 32) & UINT32_MAX));

	/* Set row address */
	mmio_write_32(CNF_CMDREG(CMD_REG1),
			cdns_nand_get_row_address(page, block));

	/* Page read command */
	uint32_t reg = (CNF_WORK_MODE_PIO << CNF_CMDREG0_CT);

	reg |= (CNF_DEF_TRD << CNF_CMDREG0_TRD);
	reg |= (CNF_DEF_VOL_ID << CNF_CMDREG0_VOL);
	reg |= (CNF_INT_DIS << CNF_CMDREG0_INTR);
	reg |= (CNF_DMA_MASTER_SEL << CNF_CMDREG0_DMA);
	reg |= (CNF_CT_PAGE_READ << CNF_CMDREG0_CMD);
	reg |= (((CNF_READ_SINGLE_PAGE - 1) & 0xFF) << CNF_CMDREG0_CMD);
	mmio_write_32(CNF_CMDREG(CMD_REG0), reg);

	/* Wait for read operation to complete */
	if (cdns_nand_last_opr_status(CNF_DEF_TRD)) {
		ERROR("%s: Page read failed\n", __func__);
		return -EIO;
	}

	return 0;
}

/* NAND Flash page program (for BBT write / markbad OOB) */
static int cdns_nand_write_page(uint32_t block, uint32_t page, uintptr_t buffer)
{
	cdns_nand_wait_thread_ready(CNF_DEF_TRD);

	mmio_write_32(CNF_CMDREG(CMD_REG4),
		      (CNF_DEF_DEVICE << CNF_CMDREG4_MEM));
	mmio_write_32(CNF_CMDREG(CMD_REG2), (buffer & UINT32_MAX));
	mmio_write_32(CNF_CMDREG(CMD_REG3), ((buffer >> 32) & UINT32_MAX));
	mmio_write_32(CNF_CMDREG(CMD_REG1),
		      cdns_nand_get_row_address(page, block));

	uint32_t reg = (CNF_WORK_MODE_PIO << CNF_CMDREG0_CT);

	reg |= (CNF_DEF_TRD << CNF_CMDREG0_TRD);
	reg |= (CNF_DEF_VOL_ID << CNF_CMDREG0_VOL);
	reg |= (CNF_INT_DIS << CNF_CMDREG0_INTR);
	reg |= (CNF_DMA_MASTER_SEL << CNF_CMDREG0_DMA);
	reg |= (CNF_CT_PAGE_PROGRAM << CNF_CMDREG0_CMD);
	reg |= (((CNF_READ_SINGLE_PAGE - 1) & 0xFF) << CNF_CMDREG0_CMD);
	mmio_write_32(CNF_CMDREG(CMD_REG0), reg);

	if (cdns_nand_last_opr_status(CNF_DEF_TRD)) {
		ERROR("%s: Page program failed\n", __func__);
		return -EIO;
	}

	return 0;
}

int cdns_nand_pio_read_page(uint32_t block, uint32_t page, uintptr_t buffer)
{
	return cdns_nand_read_page(block, page, buffer);
}

int cdns_nand_pio_write_page(uint32_t block, uint32_t page, uintptr_t buffer)
{
	int ret = cdns_nand_write_page(block, page, buffer);

	if (ret != 0) {
		(void)cdns_nand_bbt_on_io_fail(block);
	}
	return ret;
}

int cdns_nand_erase_blocks(uint32_t block, uint32_t nblocks)
{
	int ret = cdns_nand_erase(block, nblocks);

	/* Multi-block erase does not report which block failed. */
	if ((ret != 0) && (nblocks == 1U)) {
		(void)cdns_nand_bbt_on_io_fail(block);
	}
	return ret;
}

const cnf_dev_info_t *cdns_nand_get_dev_info(void)
{
	return &dev_info;
}

uint8_t *cdns_nand_get_scratch(void)
{
	return scratch_buff;
}

int cdns_nand_read(unsigned int offset, uintptr_t buffer, size_t length,
					size_t *out_length)
{
	return cdns_nand_io_read(offset, buffer, length, out_length);
}

/*
 * TF-A generic NAND hooks. nand_seek_bb() still uses mtd_block_is_bad.
 * FIP data read uses Cadence cdns_nand_io_read(), not generic nand_read().
 */
static int cdns_nand_mtd_read_page(struct nand_device *nand, unsigned int page,
				   uintptr_t buffer)
{
	uint32_t nb_pages;
	uint32_t block;
	uint32_t page_in_block;
	size_t xfer_len;
	int ret;
	static unsigned int read_page_logs;
	const uint8_t *p;

	(void)nand;

	if ((dev_info.page_size == 0U) || (dev_info.block_size == 0U)) {
		return -EINVAL;
	}

	nb_pages = dev_info.block_size / dev_info.page_size;
	if (nb_pages == 0U) {
		return -EINVAL;
	}

	block = page / nb_pages;
	page_in_block = page % nb_pages;

	/*
	 * Cadence TRANS_CFG includes spare on the last sector, so DMA writes
	 * more than page_size. Bounce via scratch (same as cdns_nand_read)
	 * to avoid corrupting the caller's buffer past the page.
	 */
	xfer_len = (size_t)dev_info.page_size + (size_t)dev_info.spare_size;
	flush_dcache_range((uintptr_t)scratch_buff, xfer_len);

	if (read_page_logs < 16U) {
		NOTICE("CNF: mtd_read_page page=%u blk=%u in_blk=%u row=0x%x\n",
		       page, block, page_in_block,
		       cdns_nand_get_row_address(page_in_block, block));
	}

	ret = cdns_nand_read_page(block, page_in_block, (uintptr_t)scratch_buff);
	if (ret != 0) {
		ERROR("CNF: mtd_read_page FAIL abs_page=%u blk=%u ret=%d cmd_stat=0x%x\n",
		      page, block, ret,
		      cdns_nand_get_thread_status(CNF_DEF_TRD));
		/* Persist grown-bad so BL2→BL31→payload needs no U-Boot BBT. */
		(void)cdns_nand_bbt_on_io_fail(block);
		return ret;
	}

	inv_dcache_range((uintptr_t)scratch_buff, xfer_len);
	memcpy((void *)buffer, scratch_buff, dev_info.page_size);

	if (read_page_logs < 16U) {
		p = (const uint8_t *)buffer;
		NOTICE("CNF: mtd_read_page OK page=%u data0=%02x%02x%02x%02x\n",
		       page, p[0], p[1], p[2], p[3]);
		read_page_logs++;
	}

	return 0;
}

/*
 * Restore Cadence transfer/ECC/skip to the defaults used for normal
 * page reads after a temporary TT_BBM-style access.
 */
static void cdns_nand_restore_default_xfer(void)
{
	uint32_t skip_off;

	cdns_nand_wait_idle();

	mmio_write_32(CNF_CTRLCFG(ECC_CFG0), CNF_ECC_CFG0_VAL);
	mmio_write_32(CNF_CTRLCFG(TRANS_CFG0), CNF_TRANS_CFG0_VAL);
	mmio_write_32(CNF_CTRLCFG(TRANS_CFG1), CNF_TRANS_CFG1_VAL);

	skip_off = (dev_info.page_size != 0U) ?
		   dev_info.page_size : CNF_SKIP_BYTES_OFFSET_VAL;
	mmio_write_32(CNF_MINICTRL(SKIP_BYTES_CFG), CNF_SKIP_BYTES_CFG_VAL);
	mmio_write_32(CNF_MINICTRL(SKIP_BYTES_OFFSET), skip_off);
}

void cdns_nand_restore_xfer(void)
{
	cdns_nand_restore_default_xfer();
}

/*
 * Cadence TT_BBM path (matches Linux cadence_nand_read_bbm /
 * cadence_nand_prepare_data_size(TT_BBM)):
 *   - TRANS offset = page_size + bbm_offs (ONFI large-page bbm_offs = 0)
 *   - last sector size = 8, sector count = 1
 *   - skip-bytes off, ECC off
 *   - DMA returns BBM bytes at buf[0..]
 */
int cdns_nand_factory_block_is_bad(unsigned int block, int verbose)
{
	uint8_t *buf = scratch_buff;
	uint32_t page;
	uint32_t max_block;
	uint32_t bbm_col;
	uint32_t ecc0;
	uint32_t tcfg0;
	uint32_t tcfg1;
	uint32_t i;
	uint32_t row;
	int ret;
	bool is_bad = false;
	static bool tcfg_logged;

	if ((dev_info.page_size == 0U) || (dev_info.block_size == 0U)) {
		ERROR("CNF: block_is_bad: geometry not ready\n");
		return -EINVAL;
	}

	max_block = (uint32_t)(dev_info.total_size / dev_info.block_size);
	if (block >= max_block) {
		ERROR("CNF: block_is_bad: blk %u out of range (max %u)\n",
		      block, max_block);
		return -EINVAL;
	}

	/* Large-page ONFI: badblockpos = 0 → column = start of spare. */
	bbm_col = dev_info.page_size;

	cdns_nand_wait_idle();

	/* Disable skip-bytes so HW does not overlay 0xFFFF on the marker. */
	mmio_write_32(CNF_MINICTRL(SKIP_BYTES_CFG), 0U);
	mmio_write_32(CNF_MINICTRL(SKIP_BYTES_OFFSET), 0U);

	/* Match Linux: clear ECC_EN only, keep strength / other ECC fields. */
	ecc0 = mmio_read_32(CNF_CTRLCFG(ECC_CFG0));
	mmio_write_32(CNF_CTRLCFG(ECC_CFG0), ecc0 & ~CNF_ECC_EN);

	/*
	 * TRAN_CFG0: SEC_CNT=1, OFFSET=page_size (+ bbm_offs=0)
	 * TRAN_CFG1: SECTOR_SIZE=0, LAST_SEC_SIZE=8
	 */
	tcfg0 = 1U | FIELD_PREP(CNF_SECTOR_OFFSET_MASK, bbm_col);
	tcfg1 = FIELD_PREP(CNF_LAST_SECTOR_MASK, 8U);
	mmio_write_32(CNF_CTRLCFG(TRANS_CFG0), tcfg0);
	mmio_write_32(CNF_CTRLCFG(TRANS_CFG1), tcfg1);

	if (!tcfg_logged && (verbose != 0)) {
		NOTICE("CNF: TT_BBM col=0x%x ecc0 0x%x->0x%x t0=0x%x t1=0x%x\n",
		       bbm_col, ecc0, mmio_read_32(CNF_CTRLCFG(ECC_CFG0)),
		       tcfg0, tcfg1);
		tcfg_logged = true;
	}

	for (page = 0U; page < 2U; page++) {
		/* 0xFF so a failed/no DMA does not false-positive as bad. */
		memset(buf, 0xFF, 64U);
		flush_dcache_range((uintptr_t)buf, 64U);

		row = cdns_nand_get_row_address(page, block);
		ret = cdns_nand_read_page(block, page, (uintptr_t)buf);
		if (ret != 0) {
			ERROR("CNF: BBM read fail blk=%u page=%u row=0x%x ret=%d cmd_stat=0x%x\n",
			      block, page, row, ret,
			      cdns_nand_get_thread_status(CNF_DEF_TRD));
			cdns_nand_restore_default_xfer();
			return ret;
		}

		inv_dcache_range((uintptr_t)buf, 64U);

		if (verbose != 0) {
			NOTICE("CNF: BBM blk=%u page=%u row=0x%x bbm=%02x%02x\n",
			       block, page, row, buf[0], buf[1]);
		}

		/* bbm_len = 2 (same as Linux cadence driver). */
		for (i = 0U; i < 2U; i++) {
			if (buf[i] != 0xFFU) {
				is_bad = true;
				break;
			}
		}

		if (is_bad) {
			NOTICE("CNF: BAD blk %u @0x%llx page%u mk %02x %02x\n",
			       block,
			       (unsigned long long)block * dev_info.block_size,
			       page, buf[0], buf[1]);
			cdns_nand_restore_default_xfer();
			return 1;
		}
	}

	if (verbose != 0) {
		NOTICE("CNF: GOOD block %u @ 0x%llx\n",
		       block, (unsigned long long)block * dev_info.block_size);
	}
	cdns_nand_restore_default_xfer();
	return 0;
}

/*
 * Prefer flash/RAM BBT (U-Boot cadence path). Fall back to factory OOB TT_BBM.
 */
static int cdns_nand_mtd_block_is_bad(unsigned int block)
{
	int ret;

	if (cdns_nand_bbt_ready()) {
		ret = cdns_nand_bbt_is_bad(block, false);
		if (ret > 0) {
			NOTICE("CNF: BBT says BAD/reserved blk=%u\n", block);
		}
		return ret;
	}

	return cdns_nand_factory_block_is_bad(block, 1);
}

/*
 * Cadence io_mtd read: skip factory/BBT bad blocks, and on uncorrectable
 * read mark the block grown-bad then continue. Lives here so generic
 * nand_read() stays fail-fast for other platforms.
 */
static int cdns_nand_io_read(unsigned int offset, uintptr_t buffer,
			     size_t length, size_t *out_length)
{
	uint32_t block;
	uint32_t end_block;
	uint32_t page_start;
	uint32_t start_offset;
	uint32_t nb_pages;
	uint32_t max_block;
	uint32_t bytes_read;
	uint32_t page;
	int is_bad;
	int result;

	if ((dev_info.block_size == 0U) || (dev_info.page_size == 0U) ||
	    (dev_info.total_size == 0ULL) || (length == 0U) ||
	    (offset >= dev_info.total_size) ||
	    ((offset + length - 1U) >= dev_info.total_size)) {
		ERROR("CNF: Invalid read parameters\n");
		return -EINVAL;
	}

	block = offset / dev_info.block_size;
	end_block = (offset + length - 1U) / dev_info.block_size;
	page_start = (offset % dev_info.block_size) / dev_info.page_size;
	start_offset = offset % dev_info.page_size;
	nb_pages = dev_info.block_size / dev_info.page_size;
	max_block = (uint32_t)(dev_info.total_size / dev_info.block_size);
	*out_length = 0UL;

	INFO("CNF: io_read block %u-%u page_start %u len %zu offset %u\n",
	     block, end_block, page_start, length, offset);

	while (block <= end_block) {
		uintptr_t blk_buf = buffer;
		size_t blk_len = length;
		size_t blk_got = *out_length;
		uint32_t blk_off = start_offset;
		bool grown_bad = false;

		if ((block >= max_block) || (end_block >= max_block)) {
			return -EIO;
		}

		is_bad = cdns_nand_mtd_block_is_bad(block);
		if (is_bad < 0) {
			return is_bad;
		}
		if (is_bad == 1) {
			block++;
			end_block++;
			continue;
		}

		for (page = page_start; page < nb_pages; page++) {
			size_t xfer_len = (size_t)dev_info.page_size +
					  (size_t)dev_info.spare_size;

			flush_dcache_range((uintptr_t)scratch_buff, xfer_len);
			result = cdns_nand_read_page(block, page,
						     (uintptr_t)scratch_buff);
			if (result != 0) {
				(void)cdns_nand_bbt_on_io_fail(block);
				grown_bad = true;
				break;
			}
			inv_dcache_range((uintptr_t)scratch_buff, xfer_len);

			if ((start_offset != 0U) ||
			    (length < dev_info.page_size)) {
				bytes_read = MIN((size_t)(dev_info.page_size -
							  start_offset),
						 length);
				memcpy((uint8_t *)buffer,
				       scratch_buff + start_offset,
				       bytes_read);
				start_offset = 0U;
			} else {
				bytes_read = dev_info.page_size;
				memcpy((uint8_t *)buffer, scratch_buff,
				       bytes_read);
			}

			length -= bytes_read;
			buffer += bytes_read;
			*out_length += bytes_read;

			if (length == 0U) {
				break;
			}

			udelay(CNF_READ_INT_DELAY_US);
		}

		if (grown_bad) {
			buffer = blk_buf;
			length = blk_len;
			*out_length = blk_got;
			start_offset = blk_off;
			block++;
			end_block++;
			continue;
		}

		page_start = 0U;
		block++;
	}

	return 0;
}

/*
 * Scan blocks covering FIP base so we can compare with U-Boot "nand bad".
 * Logs every block's BBM bytes (NOTICE) — verbose on purpose for PoC bring-up.
 */
static void cdns_nand_dump_bb_near_fip(void)
{
	uint32_t blk_size = dev_info.block_size;
	uint32_t max_block;
	uint32_t start_blk;
	uint32_t end_blk;
	uint32_t fip_blk;
	uint32_t blk;
	uint32_t bad_cnt = 0U;
	uint32_t good_cnt = 0U;
	int is_bad;
	uintptr_t fip_base = (uintptr_t)PLAT_NAND_DATA_BASE;

	if (blk_size == 0U) {
		ERROR("CNF: BBM scan skipped — erase size is 0\n");
		return;
	}

	max_block = (uint32_t)(dev_info.total_size / blk_size);
	fip_blk = (uint32_t)(fip_base / blk_size);
	start_blk = (fip_blk > 4U) ? (fip_blk - 4U) : 0U;
	/* ~64 MiB window after FIP base */
	end_blk = (uint32_t)((fip_base + (64ULL * 1024ULL * 1024ULL)) / blk_size);
	if (end_blk >= max_block) {
		end_blk = max_block - 1U;
	}

	NOTICE("CNF: ========== BBM SCAN START ==========\n");
	NOTICE("CNF: BBM scan blk %u..%u (%u blocks) FIP blk=%u base=0x%lx\n",
	       start_blk, end_blk, end_blk - start_blk + 1U,
	       fip_blk, (unsigned long)fip_base);
	NOTICE("CNF: geometry erase=%u page=%u spare=%u total_blks=%u\n",
	       blk_size, dev_info.page_size, dev_info.spare_size, max_block);
	NOTICE("CNF: pre-scan regs skip_cfg=0x%x skip_off=0x%x ecc0=0x%x tcfg0=0x%x tcfg1=0x%x\n",
	       mmio_read_32(CNF_MINICTRL(SKIP_BYTES_CFG)),
	       mmio_read_32(CNF_MINICTRL(SKIP_BYTES_OFFSET)),
	       mmio_read_32(CNF_CTRLCFG(ECC_CFG0)),
	       mmio_read_32(CNF_CTRLCFG(TRANS_CFG0)),
	       mmio_read_32(CNF_CTRLCFG(TRANS_CFG1)));

	for (blk = start_blk; blk <= end_blk; blk++) {
		is_bad = cdns_nand_mtd_block_is_bad(blk);
		if (is_bad < 0) {
			ERROR("CNF: BBM scan error at block %u (%d)\n", blk, is_bad);
			return;
		}
		if (is_bad == 1) {
			bad_cnt++;
			NOTICE("CNF: scan summary += BAD blk %u (running bad_cnt=%u)\n",
			       blk, bad_cnt);
		} else {
			good_cnt++;
		}
	}

	NOTICE("CNF: BBM scan done good=%u bad=%u (vs U-Boot nand bad)\n",
	       good_cnt, bad_cnt);
	NOTICE("CNF: post-scan skip=0x%x off=0x%x ecc0=0x%x t0=0x%x t1=0x%x\n",
	       mmio_read_32(CNF_MINICTRL(SKIP_BYTES_CFG)),
	       mmio_read_32(CNF_MINICTRL(SKIP_BYTES_OFFSET)),
	       mmio_read_32(CNF_CTRLCFG(ECC_CFG0)),
	       mmio_read_32(CNF_CTRLCFG(TRANS_CFG0)),
	       mmio_read_32(CNF_CTRLCFG(TRANS_CFG1)));
	NOTICE("CNF: ========== BBM SCAN END ==========\n");
}

int cdns_nand_seek_bb(uintptr_t base, unsigned int offset, size_t *extra_offset)
{
	int ret;
	uint32_t erase = dev_info.block_size;
	uint32_t start_blk;
	uint32_t end_blk;
	uint32_t bb_count;

	if (erase == 0U) {
		ERROR("CNF: seek_bb: erase size is 0\n");
		return -EINVAL;
	}

	start_blk = (uint32_t)(base / erase);
	if (offset != 0U) {
		end_blk = (uint32_t)((base + offset - 1U) / erase);
	} else {
		end_blk = start_blk;
	}

	NOTICE("CNF: seek_bb ENTER base=0x%lx off=0x%x → logical blk %u..%u\n",
	       (unsigned long)base, offset, start_blk, end_blk);

	ret = nand_seek_bb(base, offset, extra_offset);
	if (ret != 0) {
		ERROR("CNF: nand_seek_bb(base=0x%lx off=0x%x) failed %d\n",
		      (unsigned long)base, offset, ret);
		return ret;
	}

	bb_count = (uint32_t)(*extra_offset / erase);
	NOTICE("CNF: seek_bb OK extra=0x%zx (%u BB skipped) → phys=0x%lx (phys_blk=%u)\n",
	       *extra_offset, bb_count,
	       (unsigned long)(base + offset + *extra_offset),
	       (uint32_t)((base + offset + *extra_offset) / erase));

	return 0;
}

/*
 * Logged Cadence io_mtd read (factory/BBT skip + grown-bad on ECC).
 */
int cdns_nand_read_bbm(unsigned int offset, uintptr_t buffer, size_t length,
		       size_t *out_length)
{
	int ret;
	const uint8_t *p;
	uint32_t erase = dev_info.block_size;
	static unsigned int read_calls;

	read_calls++;
	NOTICE("CNF: nand_read ENTER #%u off=0x%x len=%zu blk=%u buf=0x%lx\n",
	       read_calls, offset, length,
	       (erase != 0U) ? (offset / erase) : 0U,
	       (unsigned long)buffer);

	ret = cdns_nand_io_read(offset, buffer, length, out_length);
	if (ret != 0) {
		ERROR("CNF: nand_read FAIL #%u offset=0x%x len=%zu ret=%d\n",
		      read_calls, offset, length, ret);
		return ret;
	}

	NOTICE("CNF: nand_read OK #%u out_len=%zu\n",
	       read_calls,
	       (out_length != NULL) ? *out_length : 0UL);

	if ((buffer != 0U) && (length >= 4U)) {
		p = (const uint8_t *)buffer;
		NOTICE("CNF: data[0..3]= %02x %02x %02x %02x\n",
		       p[0], p[1], p[2], p[3]);
		/* ToC header name is often ASCII "TOC0.0" at start of FIP */
		if ((p[0] == (uint8_t)'T') && (p[1] == (uint8_t)'O') &&
		    (p[2] == (uint8_t)'C')) {
			NOTICE("CNF: data looks like FIP ToC header (TOC...)\n");
		} else if ((p[0] == 0x7FU) && (p[1] == 0x45U) &&
			   (p[2] == 0x4CU) && (p[3] == 0x46U)) {
			NOTICE("CNF: data looks like ELF magic\n");
		} else if ((p[0] == 0xFFU) && (p[1] == 0xFFU) &&
			   (p[2] == 0xFFU) && (p[3] == 0xFFU)) {
			NOTICE("CNF: WARNING data starts with 0xFF\n");
		} else if ((p[0] == 0x00U) && (p[1] == 0x00U) &&
			   (p[2] == 0x00U) && (p[3] == 0x00U)) {
			NOTICE("CNF: WARNING data starts with 0x00\n");
		}
	}

	return 0;
}

/* io mtd functions */
int cdns_nand_init_mtd(unsigned long long *size, unsigned int *erase_size)
{
	struct nand_device *nand;

	NOTICE("CNF: init_mtd ENTER (register nand_device + BBM hooks)\n");

	*size = dev_info.total_size;
	*erase_size = dev_info.block_size;

	nand = get_nand_device();
	nand->page_size = dev_info.page_size;
	nand->block_size = dev_info.block_size;
	nand->size = dev_info.total_size;
	nand->nb_planes = 1U;
	nand->buswidth = 8U;
	nand->mtd_block_is_bad = cdns_nand_mtd_block_is_bad;
	nand->mtd_read_page = cdns_nand_mtd_read_page;

	NOTICE("CNF: nand_device page=%u spare=%u erase=%u size=0x%llx\n",
	       dev_info.page_size, dev_info.spare_size, dev_info.block_size,
	       (unsigned long long)dev_info.total_size);
	NOTICE("CNF: hooks is_bad=%p read_page=%p FIP=0x%x scratch=0x%lx\n",
	       (void *)cdns_nand_mtd_block_is_bad,
	       (void *)cdns_nand_mtd_read_page,
	       PLAT_NAND_DATA_BASE,
	       (unsigned long)PLAT_NAND_SCRATCH_BUFF);

	if (cdns_nand_bbt_init(&dev_info) != 0) {
		WARN("CNF: BBT init failed — falling back to OOB-only BBM\n");
	}

	cdns_nand_dump_bb_near_fip();

	NOTICE("CNF: init_mtd DONE size=0x%llx erase=0x%x\n",
	       *size, *erase_size);

	return 0;
}