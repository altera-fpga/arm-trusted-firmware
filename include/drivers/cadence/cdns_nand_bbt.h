/*
 * Copyright (c) 2026, Altera Corporation. All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * U-Boot/Linux-compatible flash Bad Block Table support for Cadence NAND
 * (NAND_BBT_USE_FLASH | NAND_BBT_NO_OOB), matching cadence_nand.c in U-Boot.
 */

#ifndef CDN_NAND_BBT_H
#define CDN_NAND_BBT_H

#include <stdbool.h>
#include <stdint.h>

#include <drivers/cadence/cdns_nand.h>

/* Memory-BBT entry encoding (same as U-Boot nand_bbt.c) */
#define CDNS_BBT_GOOD		0x00U
#define CDNS_BBT_WORN		0x01U
#define CDNS_BBT_RESERVED	0x02U
#define CDNS_BBT_FACTORY_BAD	0x03U

/*
 * Scan/create/read flash BBT (U-Boot nand_default_bbt / nand_scan_bbt).
 * Must be called after host_init geometry is valid.
 */
int cdns_nand_bbt_init(const cnf_dev_info_t *info);

/* true once a RAM BBT is available (from flash or factory scan) */
bool cdns_nand_bbt_ready(void);

/*
 * Return 1 if bad/reserved (skip), 0 if good, <0 on error.
 * allow_bbt: if false, BBT-reserved blocks count as bad (normal boot path).
 */
int cdns_nand_bbt_is_bad(unsigned int block, bool allow_bbt);

/*
 * Mark block worn in RAM BBT, write OOB marker, update flash BBT
 * (U-Boot nand_block_markbad_lowlevel).
 */
int cdns_nand_bbt_markbad(unsigned int block);

/*
 * Grown-bad hook for erase / page-program / uncorrectable read failure.
 * No-op if BBT is not ready or a BBT update is already in progress.
 */
int cdns_nand_bbt_on_io_fail(unsigned int block);

#endif /* CDN_NAND_BBT_H */
