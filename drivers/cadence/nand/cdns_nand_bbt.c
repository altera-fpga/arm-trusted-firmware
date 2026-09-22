/*
 * Copyright (c) 2026, Altera Corporation. All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Flash Bad Block Table compatible with U-Boot Cadence NAND
 * (NAND_BBT_USE_FLASH | NAND_BBT_NO_OOB, patterns "Bbt0" / "1tbB").
 */

#include <errno.h>
#include <stdbool.h>
#include <string.h>

#include <arch_helpers.h>
#include <common/debug.h>
#include <drivers/cadence/cdns_nand.h>
#include <drivers/cadence/cdns_nand_bbt.h>
#include <lib/mmio.h>
#include <lib/utils.h>
#include <platform_def.h>

#define CDNS_BBT_SCAN_MAXBLOCKS		4U
#define CDNS_BBT_ENTRY_MASK		0x03U
#define CDNS_BBT_ENTRY_SHIFT		2U

/* RAM BBT: 2 bits/block → supports up to 32K blocks (8 KiB table) */
#define CDNS_BBT_RAM_BYTES		8192U

static uint8_t bbt_ram[CDNS_BBT_RAM_BYTES];
static bool bbt_ready;
static bool bbt_updating;	/* true while markbad / BBT write is in flight */
static uint32_t bbt_nblocks;
static int bbt_td_page = -1;		/* absolute page of primary BBT */
static int bbt_md_page = -1;		/* absolute page of mirror BBT */
static uint8_t bbt_td_ver;
static uint8_t bbt_md_ver;

static const uint8_t bbt_pattern[4] = { 'B', 'b', 't', '0' };
static const uint8_t mirror_pattern[4] = { '1', 't', 'b', 'B' };

static const cnf_dev_info_t *gi;

static uint8_t bbt_get_entry(unsigned int block)
{
	uint8_t entry = bbt_ram[block >> CDNS_BBT_ENTRY_SHIFT];

	entry >>= (block & CDNS_BBT_ENTRY_MASK) * 2U;
	return entry & CDNS_BBT_ENTRY_MASK;
}

static void bbt_mark_entry(unsigned int block, uint8_t mark)
{
	uint8_t shift = (uint8_t)((block & CDNS_BBT_ENTRY_MASK) * 2U);
	uint8_t msk = (uint8_t)((mark & CDNS_BBT_ENTRY_MASK) << shift);

	bbt_ram[block >> CDNS_BBT_ENTRY_SHIFT] |= msk;
}

static void bbt_set_entry(unsigned int block, uint8_t mark)
{
	uint8_t shift = (uint8_t)((block & CDNS_BBT_ENTRY_MASK) * 2U);
	uint32_t idx = block >> CDNS_BBT_ENTRY_SHIFT;

	bbt_ram[idx] &= (uint8_t)~(CDNS_BBT_ENTRY_MASK << shift);
	bbt_ram[idx] |= (uint8_t)((mark & CDNS_BBT_ENTRY_MASK) << shift);
}

static uint32_t pages_per_block(void)
{
	return gi->block_size / gi->page_size;
}

static int read_page_data(uint32_t block, uint32_t page, uint8_t *buf)
{
	size_t len = (size_t)gi->page_size + (size_t)gi->spare_size;
	int ret;

	flush_dcache_range((uintptr_t)buf, len);
	ret = cdns_nand_pio_read_page(block, page, (uintptr_t)buf);
	if (ret != 0) {
		return ret;
	}
	inv_dcache_range((uintptr_t)buf, len);
	return 0;
}

static int write_page_data(uint32_t block, uint32_t page, uint8_t *buf)
{
	size_t len = (size_t)gi->page_size + (size_t)gi->spare_size;

	flush_dcache_range((uintptr_t)buf, len);
	return cdns_nand_pio_write_page(block, page, (uintptr_t)buf);
}

/*
 * Search last CDNS_BBT_SCAN_MAXBLOCKS for NO_OOB pattern in page 0.
 * Returns absolute page number or -1.
 */
static int search_bbt_pattern(const uint8_t *pattern, uint8_t *version_out)
{
	uint8_t *buf = cdns_nand_get_scratch();
	uint32_t ppb = pages_per_block();
	int start = (int)bbt_nblocks - 1;
	int i;
	int act;
	int ret;

	*version_out = 0U;

	for (i = 0; i < (int)CDNS_BBT_SCAN_MAXBLOCKS; i++) {
		act = start - i;
		if (act < 0) {
			break;
		}

		ret = read_page_data((uint32_t)act, 0U, buf);
		if (ret != 0) {
			continue;
		}

		if (memcmp(buf, pattern, 4) == 0) {
			*version_out = buf[4];
			NOTICE("CNF: BBT pattern found blk=%d page=%u ver=0x%02x\n",
			       act, (unsigned int)act * ppb, *version_out);
			return (int)((unsigned int)act * ppb);
		}
	}

	return -1;
}

/* Parse flash 2-bit table into RAM BBT (U-Boot read_bbt mapping). */
static int parse_flash_bbt(uint32_t start_page)
{
	uint8_t *buf = cdns_nand_get_scratch();
	uint32_t ppb = pages_per_block();
	uint32_t block = start_page / ppb;
	uint32_t page = start_page % ppb;
	/* NO_OOB marker: 4 pattern + 1 version */
	uint32_t marker_len = 5U;
	uint32_t totlen = (bbt_nblocks + 3U) >> 2;	/* 2 bits/block */
	uint32_t act = 0U;
	uint32_t offset_in_page = marker_len;
	uint32_t npages = (marker_len + totlen + gi->page_size - 1U) /
			  gi->page_size;
	int ret;

	if (npages > ppb) {
		ERROR("CNF: BBT needs %u pages but block has %u\n", npages, ppb);
		return -ENOSPC;
	}

	zeromem(bbt_ram, sizeof(bbt_ram));

	while (totlen > 0U) {
		uint32_t chunk;
		uint32_t i;

		ret = read_page_data(block, page, buf);
		if (ret != 0) {
			ERROR("CNF: BBT read fail blk=%u page=%u\n", block, page);
			return ret;
		}

		chunk = gi->page_size - offset_in_page;
		if (chunk > totlen) {
			chunk = totlen;
		}

		for (i = 0U; i < chunk; i++) {
			uint8_t dat = buf[offset_in_page + i];
			uint32_t j;

			for (j = 0U; j < 8U; j += 2U) {
				uint8_t tmp = (dat >> j) & 0x03U;

				if (act >= bbt_nblocks) {
					return 0;
				}
				if (tmp == 0x03U) {
					/* good on flash → leave RAM 00 */
				} else if (tmp == 0x00U) {
					bbt_mark_entry(act, CDNS_BBT_FACTORY_BAD);
				} else {
					bbt_mark_entry(act, CDNS_BBT_WORN);
				}
				act++;
			}
		}

		totlen -= chunk;
		offset_in_page = 0U;
		page++;
		if (page >= ppb) {
			if (totlen != 0U) {
				ERROR("CNF: BBT crosses erase-block boundary\n");
				return -ENOSPC;
			}
		}
	}

	NOTICE("CNF: parsed flash BBT, %u blocks from %u page(s)\n",
	       bbt_nblocks, npages);
	return 0;
}

static int create_bbt_from_factory(void)
{
	uint32_t blk;
	int is_bad;
	uint32_t bad_cnt = 0U;

	NOTICE("CNF: BBT create — scanning factory OOB markers on %u blocks\n",
	       bbt_nblocks);

	zeromem(bbt_ram, sizeof(bbt_ram));

	for (blk = 0U; blk < bbt_nblocks; blk++) {
		is_bad = cdns_nand_factory_block_is_bad(blk, 0);
		if (is_bad < 0) {
			return is_bad;
		}
		if (is_bad == 1) {
			bbt_mark_entry(blk, CDNS_BBT_FACTORY_BAD);
			bad_cnt++;
		}
	}

	NOTICE("CNF: BBT create scan done — %u factory bad\n", bad_cnt);
	return 0;
}

/* Encode four RAM BBT entries into one U-Boot-compatible flash BBT byte. */
static uint8_t bbt_flash_byte(uint32_t byte_index)
{
	uint8_t byte = 0xFFU;
	uint32_t j;

	for (j = 0U; j < 4U; j++) {
		uint32_t block = (byte_index * 4U) + j;
		uint8_t dat;
		uint8_t flash_bits;
		uint32_t shift = j * 2U;

		if (block >= bbt_nblocks) {
			break;
		}

		dat = bbt_get_entry(block);
		if (dat == CDNS_BBT_GOOD) {
			flash_bits = 0x03U;
		} else if (dat == CDNS_BBT_FACTORY_BAD) {
			flash_bits = 0x00U;
		} else if (dat == CDNS_BBT_RESERVED) {
			continue; /* Reserved is encoded as 11 in the flash BBT. */
		} else {
			flash_bits = 0x01U;
		}

		byte &= (uint8_t)~(0x03U << shift);
		byte |= (uint8_t)(flash_bits << shift);
	}

	return byte;
}

/*
 * Write one NO_OOB BBT copy (primary or mirror) to a free block near the end.
 * Flash encoding: good=11, factory=00, worn=01/10 (we use 01).
 */
static int write_one_bbt(const uint8_t *pattern, uint8_t version, int *page_out,
			 int other_page)
{
	uint8_t *buf = cdns_nand_get_scratch();
	uint32_t ppb = pages_per_block();
	uint32_t data_bytes = (bbt_nblocks + 3U) >> 2;
	uint32_t offs = 5U;	/* pattern(4) + version(1) */
	uint32_t need = offs + data_bytes;
	uint32_t npages = (need + gi->page_size - 1U) / gi->page_size;
	uint32_t bi;
	uint32_t attempts;
	int start = (int)bbt_nblocks - 1;
	int preferred_block;
	int b;
	int ret;

	if (npages > ppb) {
		ERROR("CNF: BBT needs %u pages but block has %u\n", npages, ppb);
		return -ENOSPC;
	}

	preferred_block = (*page_out >= 0) ? *page_out / (int)ppb : -1;
	attempts = CDNS_BBT_SCAN_MAXBLOCKS +
		   ((preferred_block >= 0) ? 1U : 0U);

	for (bi = 0U; bi < attempts; bi++) {
		bool reuse = (preferred_block >= 0) && (bi == 0U);
		uint32_t scan_index = ((preferred_block >= 0) && (bi > 0U)) ?
				      bi - 1U : bi;

		b = reuse ? preferred_block : start - (int)scan_index;
		if (b < 0) {
			break;
		}
		if (!reuse && (b == preferred_block)) {
			continue;
		}

		/* Reuse this copy's block; otherwise select a free tail block. */
		switch (bbt_get_entry((unsigned int)b)) {
		case CDNS_BBT_WORN:
		case CDNS_BBT_FACTORY_BAD:
			continue;
		case CDNS_BBT_RESERVED:
			if (!reuse) {
				continue;
			}
			break;
		default:
			break;
		}
		if (other_page >= 0 &&
		    ((unsigned int)b * ppb) == (uint32_t)other_page) {
			continue;
		}

		ret = cdns_nand_erase_blocks((uint32_t)b, 1U);
		if (ret != 0) {
			ERROR("CNF: erase for BBT blk=%d failed %d\n", b, ret);
			bbt_set_entry((unsigned int)b, CDNS_BBT_WORN);
			if (reuse) {
				*page_out = -1;
			}
			continue;
		}

		for (uint32_t page = 0U; page < npages; page++) {
			uint32_t page_start = page * gi->page_size;
			uint32_t data_start = (page_start < offs) ? offs :
					      page_start;
			uint32_t data_end = page_start + gi->page_size;
			uint32_t payload_end = offs + data_bytes;
			uint32_t pos;

			if (data_end > payload_end) {
				data_end = payload_end;
			}

			memset(buf, 0xFF, (size_t)gi->page_size +
			       (size_t)gi->spare_size);
			if (page == 0U) {
				memcpy(buf, pattern, 4U);
				buf[4] = version;
			}

			for (pos = data_start; pos < data_end; pos++) {
				buf[pos - page_start] =
					bbt_flash_byte(pos - offs);
			}

			cdns_nand_restore_xfer();
			ret = write_page_data((uint32_t)b, page, buf);
			if (ret != 0) {
				ERROR("CNF: write BBT blk=%d page=%u failed %d\n",
				      b, page, ret);
				break;
			}
		}
		if (ret != 0) {
			bbt_set_entry((unsigned int)b, CDNS_BBT_WORN);
			if (reuse) {
				*page_out = -1;
			}
			continue;
		}

		bbt_set_entry((unsigned int)b, CDNS_BBT_RESERVED);
		*page_out = (int)((unsigned int)b * ppb);
		NOTICE("CNF: BBT written blk=%d page=%d pages=%u ver=0x%02x pattern=%.4s\n",
		       b, *page_out, npages, version, (const char *)pattern);
		return 0;
	}

	ERROR("CNF: no space left to write BBT\n");
	return -ENOSPC;
}

static int write_bbt_pair(void)
{
	int ret;
	bool outer = !bbt_updating;

	bbt_updating = true;

	bbt_td_ver = (bbt_td_ver == 0U) ? 1U : (uint8_t)(bbt_td_ver + 1U);
	bbt_md_ver = bbt_td_ver;

	ret = write_one_bbt(bbt_pattern, bbt_td_ver, &bbt_td_page, bbt_md_page);
	if (ret == 0) {
		ret = write_one_bbt(mirror_pattern, bbt_md_ver, &bbt_md_page,
				    bbt_td_page);
	}

	if (outer) {
		bbt_updating = false;
	}
	return ret;
}

/* Mark last scan region reserved if hosting BBT pages */
static void mark_bbt_regions(void)
{
	uint32_t ppb = pages_per_block();

	if (bbt_td_page >= 0) {
		bbt_set_entry((unsigned int)bbt_td_page / ppb, CDNS_BBT_RESERVED);
	}
	if (bbt_md_page >= 0) {
		bbt_set_entry((unsigned int)bbt_md_page / ppb, CDNS_BBT_RESERVED);
	}
}

int cdns_nand_bbt_init(const cnf_dev_info_t *info)
{
	uint32_t need;
	int ret;

	gi = info;
	bbt_ready = false;
	bbt_td_page = -1;
	bbt_md_page = -1;
	bbt_td_ver = 0U;
	bbt_md_ver = 0U;

	if ((info == NULL) || (info->block_size == 0U) ||
	    (info->page_size == 0U) || (info->total_size == 0ULL)) {
		return -EINVAL;
	}

	bbt_nblocks = (uint32_t)(info->total_size / info->block_size);
	need = (bbt_nblocks + 3U) >> 2;	/* bytes of RAM BBT */
	if (need > CDNS_BBT_RAM_BYTES) {
		ERROR("CNF: BBT too large (%u blocks need %u bytes)\n",
		      bbt_nblocks, need);
		return -ENOMEM;
	}

	NOTICE("CNF: BBT init (U-Boot Cadence USE_FLASH|NO_OOB) nblocks=%u\n",
	       bbt_nblocks);

	bbt_td_page = search_bbt_pattern(bbt_pattern, &bbt_td_ver);
	bbt_md_page = search_bbt_pattern(mirror_pattern, &bbt_md_ver);

	if ((bbt_td_page < 0) && (bbt_md_page < 0)) {
		NOTICE("CNF: no flash BBT — create from factory scan + write\n");
		ret = create_bbt_from_factory();
		if (ret != 0) {
			return ret;
		}
		ret = write_bbt_pair();
		if (ret != 0) {
			WARN("CNF: flash BBT write failed (%d); using RAM BBT only\n",
			     ret);
		}
	} else {
		int use_page;
		uint8_t use_ver;

		if (bbt_td_page < 0) {
			use_page = bbt_md_page;
			use_ver = bbt_md_ver;
		} else if (bbt_md_page < 0) {
			use_page = bbt_td_page;
			use_ver = bbt_td_ver;
		} else if ((int8_t)(bbt_td_ver - bbt_md_ver) >= 0) {
			use_page = bbt_td_page;
			use_ver = bbt_td_ver;
		} else {
			use_page = bbt_md_page;
			use_ver = bbt_md_ver;
		}

		NOTICE("CNF: using flash BBT page=%d ver=0x%02x\n",
		       use_page, use_ver);
		ret = parse_flash_bbt((uint32_t)use_page);
		if (ret != 0) {
			ERROR("CNF: flash BBT parse failed, factory fallback\n");
			ret = create_bbt_from_factory();
			if (ret != 0) {
				return ret;
			}
		}

		/* Mirror missing → rewrite pair */
		if ((bbt_td_page < 0) || (bbt_md_page < 0)) {
			NOTICE("CNF: incomplete BBT mirror — rewriting pair\n");
			(void)write_bbt_pair();
		}
	}

	mark_bbt_regions();
	bbt_ready = true;
	NOTICE("CNF: BBT ready (td_page=%d md_page=%d)\n",
	       bbt_td_page, bbt_md_page);
	return 0;
}

bool cdns_nand_bbt_ready(void)
{
	return bbt_ready;
}

int cdns_nand_bbt_is_bad(unsigned int block, bool allow_bbt)
{
	uint8_t e;

	if (!bbt_ready) {
		return -EINVAL;
	}
	if (block >= bbt_nblocks) {
		return -EINVAL;
	}

	e = bbt_get_entry(block);
	switch (e) {
	case CDNS_BBT_GOOD:
		return 0;
	case CDNS_BBT_RESERVED:
		return allow_bbt ? 0 : 1;
	default:
		return 1;
	}
}

int cdns_nand_bbt_markbad(unsigned int block)
{
	uint8_t *buf = cdns_nand_get_scratch();
	int ret;
	uint32_t bbm_col;

	if (!bbt_ready || (gi == NULL)) {
		return -EINVAL;
	}
	if (block >= bbt_nblocks) {
		return -EINVAL;
	}

	if (bbt_get_entry(block) == CDNS_BBT_RESERVED) {
		return -EPERM;
	}

	if (cdns_nand_bbt_is_bad(block, true) == 1) {
		return 0; /* already bad */
	}

	NOTICE("CNF: markbad blk=%u - OOB + flash BBT update\n", block);

	bbt_updating = true;

	/*
	 * Erase then program OOB BBM (large-page pos 0): full-page 0xFF with
	 * first two spare bytes 0x00. Skip-bytes must be off so HW does not
	 * overlay 0xFFFF on the marker column.
	 */
	ret = cdns_nand_erase_blocks(block, 1U);
	if (ret != 0) {
		WARN("CNF: markbad erase blk=%u ret=%d (continue)\n", block, ret);
	}

	cdns_nand_restore_xfer();
	mmio_write_32(CNF_MINICTRL(SKIP_BYTES_CFG), 0U);
	mmio_write_32(CNF_MINICTRL(SKIP_BYTES_OFFSET), 0U);

	memset(buf, 0xFF, (size_t)gi->page_size + (size_t)gi->spare_size);
	bbm_col = gi->page_size;
	buf[bbm_col] = 0x00U;
	buf[bbm_col + 1U] = 0x00U;
	flush_dcache_range((uintptr_t)buf,
			   (size_t)gi->page_size + (size_t)gi->spare_size);
	ret = cdns_nand_pio_write_page(block, 0U, (uintptr_t)buf);
	cdns_nand_restore_xfer();
	if (ret != 0) {
		ERROR("CNF: markbad OOB write failed %d\n", ret);
		bbt_updating = false;
		return ret;
	}

	bbt_set_entry(block, CDNS_BBT_WORN);
	ret = write_bbt_pair();
	bbt_updating = false;
	if (ret != 0) {
		ERROR("CNF: markbad flash BBT update failed %d\n", ret);
		return ret;
	}

	return 0;
}

int cdns_nand_bbt_on_io_fail(unsigned int block)
{
	if (!bbt_ready || bbt_updating || (gi == NULL)) {
		return 0;
	}
	if (block >= bbt_nblocks) {
		return 0;
	}

	NOTICE("CNF: I/O fail blk=%u - grown-bad markbad\n", block);
	return cdns_nand_bbt_markbad(block);
}
