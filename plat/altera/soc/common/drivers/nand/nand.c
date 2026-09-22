/*
 * Copyright (c) 2022-2023, Intel Corporation. All rights reserved.
 * Copyright (c) 2024-2025, Altera Corporation. All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include <arch_helpers.h>
#include <common/debug.h>
#include <drivers/cadence/cdns_nand.h>
#include <drivers/delay_timer.h>
#include <drivers/nand.h>
#include <lib/mmio.h>
#include <lib/utils.h>
#include <platform_def.h>

#include "nand.h"

#if PLATFORM_MODEL == PLAT_SOCFPGA_AGILEX5
#include "agilex5_pinmux.h"
#elif PLATFORM_MODEL == PLAT_SOCFPGA_AGILEX3
#include "agilex3_pinmux.h"
#elif PLATFORM_MODEL == PLAT_SOCFPGA_AGILEX72
#include "agilex72_pinmux.h"
#endif
#include "combophy/combophy.h"

int nand_init(void)
{
	return cdns_nand_host_init();
}

/*
 * Scratch for TF-A nand_read() partial-page copies and Cadence DMA.
 * Must fit page + spare (TRANS_CFG includes spare bytes).
 */
void plat_get_scratch_buffer(void **buffer_addr, size_t *buf_size)
{
	assert(buffer_addr != NULL);
	assert(buf_size != NULL);

	*buffer_addr = (void *)(uintptr_t)PLAT_NAND_SCRATCH_BUFF;
	*buf_size = (size_t)PLATFORM_MTD_MAX_PAGE_SIZE + 0x1000U;
}
