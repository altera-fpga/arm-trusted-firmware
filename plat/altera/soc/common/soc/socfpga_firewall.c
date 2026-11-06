/*
 * Copyright (c) 2019-2023, Intel Corporation. All rights reserved.
 * Copyright (c) 2024-2026, Altera Corporation. All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <lib/cassert.h>
#include <lib/mmio.h>
#include <lib/utils_def.h>

#include "socfpga_noc.h"
#include "socfpga_plat_def.h"
#include "socfpga_system_manager.h"

void enable_nonsecure_access(void)
{
	enable_ns_peripheral_access();
	enable_ns_bridge_access();
}

void enable_ns_peripheral_access(void)
{
	mmio_write_32(SOCFPGA_L4_PER_SCR(NAND_REGISTER), DISABLE_L4_FIREWALL);
#if	((PLATFORM_MODEL == PLAT_SOCFPGA_STRATIX10) || \
	(PLATFORM_MODEL == PLAT_SOCFPGA_AGILEX) || \
	(PLATFORM_MODEL == PLAT_SOCFPGA_N5X))
	mmio_write_32(SOCFPGA_L4_PER_SCR(NAND_DATA), DISABLE_L4_FIREWALL);
#endif

	mmio_write_32(SOCFPGA_L4_SYS_SCR(NAND_ECC), DISABLE_L4_FIREWALL);
	mmio_write_32(SOCFPGA_L4_SYS_SCR(NAND_READ_ECC), DISABLE_L4_FIREWALL);
	mmio_write_32(SOCFPGA_L4_SYS_SCR(NAND_WRITE_ECC),
		DISABLE_L4_FIREWALL);

	mmio_write_32(SOCFPGA_L4_PER_SCR(USB0_REGISTER), DISABLE_L4_FIREWALL);
	mmio_write_32(SOCFPGA_L4_PER_SCR(USB1_REGISTER), DISABLE_L4_FIREWALL);
	mmio_write_32(SOCFPGA_L4_SYS_SCR(USB0_ECC), DISABLE_L4_FIREWALL);
	mmio_write_32(SOCFPGA_L4_SYS_SCR(USB1_ECC), DISABLE_L4_FIREWALL);

	mmio_write_32(SOCFPGA_L4_PER_SCR(SPI_MASTER0), DISABLE_L4_FIREWALL);
	mmio_write_32(SOCFPGA_L4_PER_SCR(SPI_MASTER1), DISABLE_L4_FIREWALL);
	mmio_write_32(SOCFPGA_L4_PER_SCR(SPI_SLAVE0), DISABLE_L4_FIREWALL);
	mmio_write_32(SOCFPGA_L4_PER_SCR(SPI_SLAVE1), DISABLE_L4_FIREWALL);

	mmio_write_32(SOCFPGA_L4_PER_SCR(EMAC0), DISABLE_L4_FIREWALL);
	mmio_write_32(SOCFPGA_L4_PER_SCR(EMAC1), DISABLE_L4_FIREWALL);
	mmio_write_32(SOCFPGA_L4_PER_SCR(EMAC2), DISABLE_L4_FIREWALL);

	mmio_write_32(SOCFPGA_L4_SYS_SCR(EMAC0RX_ECC), DISABLE_L4_FIREWALL);
	mmio_write_32(SOCFPGA_L4_SYS_SCR(EMAC0TX_ECC), DISABLE_L4_FIREWALL);
	mmio_write_32(SOCFPGA_L4_SYS_SCR(EMAC1RX_ECC), DISABLE_L4_FIREWALL);
	mmio_write_32(SOCFPGA_L4_SYS_SCR(EMAC1TX_ECC), DISABLE_L4_FIREWALL);
	mmio_write_32(SOCFPGA_L4_SYS_SCR(EMAC2RX_ECC), DISABLE_L4_FIREWALL);
	mmio_write_32(SOCFPGA_L4_SYS_SCR(EMAC2TX_ECC), DISABLE_L4_FIREWALL);

	mmio_write_32(SOCFPGA_L4_PER_SCR(SDMMC), DISABLE_L4_FIREWALL);
	mmio_write_32(SOCFPGA_L4_SYS_SCR(SDMMC_ECC), DISABLE_L4_FIREWALL);

	mmio_write_32(SOCFPGA_L4_PER_SCR(GPIO0), DISABLE_L4_FIREWALL);
	mmio_write_32(SOCFPGA_L4_PER_SCR(GPIO1), DISABLE_L4_FIREWALL);

	mmio_write_32(SOCFPGA_L4_PER_SCR(I2C0), DISABLE_L4_FIREWALL);
	mmio_write_32(SOCFPGA_L4_PER_SCR(I2C1), DISABLE_L4_FIREWALL);
	mmio_write_32(SOCFPGA_L4_PER_SCR(I2C2), DISABLE_L4_FIREWALL);
	mmio_write_32(SOCFPGA_L4_PER_SCR(I2C3), DISABLE_L4_FIREWALL);
	mmio_write_32(SOCFPGA_L4_PER_SCR(I2C4), DISABLE_L4_FIREWALL);

	mmio_write_32(SOCFPGA_L4_PER_SCR(SP_TIMER0), DISABLE_L4_FIREWALL);
	mmio_write_32(SOCFPGA_L4_PER_SCR(SP_TIMER1), DISABLE_L4_FIREWALL);

	mmio_write_32(SOCFPGA_L4_PER_SCR(UART0), DISABLE_L4_FIREWALL);
	mmio_write_32(SOCFPGA_L4_PER_SCR(UART1), DISABLE_L4_FIREWALL);

	mmio_write_32(SOCFPGA_L4_SYS_SCR(DMA_ECC), DISABLE_L4_FIREWALL);


	mmio_write_32(SOCFPGA_L4_SYS_SCR(OCRAM_ECC), DISABLE_L4_FIREWALL);

	mmio_write_32(SOCFPGA_L4_SYS_SCR(CLK_MGR), DISABLE_L4_FIREWALL);

	mmio_write_32(SOCFPGA_L4_SYS_SCR(IO_MGR), DISABLE_L4_FIREWALL);


	mmio_write_32(SOCFPGA_L4_SYS_SCR(RST_MGR), DISABLE_L4_FIREWALL);

	mmio_write_32(SOCFPGA_L4_SYS_SCR(SYS_MGR), DISABLE_L4_FIREWALL);

	mmio_write_32(SOCFPGA_L4_SYS_SCR(OSC0_TIMER), DISABLE_L4_FIREWALL);
	mmio_write_32(SOCFPGA_L4_SYS_SCR(OSC1_TIMER), DISABLE_L4_FIREWALL);

	mmio_write_32(SOCFPGA_L4_SYS_SCR(WATCHDOG0), DISABLE_L4_FIREWALL);
	mmio_write_32(SOCFPGA_L4_SYS_SCR(WATCHDOG1), DISABLE_L4_FIREWALL);
	mmio_write_32(SOCFPGA_L4_SYS_SCR(WATCHDOG2), DISABLE_L4_FIREWALL);
	mmio_write_32(SOCFPGA_L4_SYS_SCR(WATCHDOG3), DISABLE_L4_FIREWALL);
#if	PLATFORM_MODEL == PLAT_SOCFPGA_AGILEX3 || PLATFORM_MODEL == PLAT_SOCFPGA_AGILEX27
	mmio_write_32(SOCFPGA_L4_SYS_SCR(WATCHDOG4), DISABLE_L4_FIREWALL);
#endif

	mmio_write_32(SOCFPGA_L4_SYS_SCR(DAP), DISABLE_L4_FIREWALL);

#if	PLATFORM_MODEL == PLAT_SOCFPGA_AGILEX3 || PLATFORM_MODEL == PLAT_SOCFPGA_AGILEX27
	mmio_write_32(SOCFPGA_L4_SYS_SCR(PWRMGR), DISABLE_L4_FIREWALL);

	mmio_write_32(SOCFPGA_L4_SYS_SCR(USB1_RXECC), DISABLE_L4_FIREWALL);
	mmio_write_32(SOCFPGA_L4_SYS_SCR(USB1_TXECC), DISABLE_L4_FIREWALL);
#endif

	mmio_write_32(SOCFPGA_L4_SYS_SCR(L4_NOC_PROBES), DISABLE_L4_FIREWALL);

	mmio_write_32(SOCFPGA_L4_SYS_SCR(L4_NOC_QOS), DISABLE_L4_FIREWALL);

#if PLATFORM_MODEL == PLAT_SOCFPGA_STRATIX10
	enable_ns_ocram_access();
	mmio_write_32(SOCFPGA_SYSMGR(SDMMC), SYSMGR_SDMMC_DRVSEL(3));
#endif

}

void enable_ns_ocram_access(void)
{
	mmio_clrbits_32(SOCFPGA_CCU_NOC(CPU0, RAM0),
		SOCFPGA_CCU_NOC_ADMASK_P_MASK | SOCFPGA_CCU_NOC_ADMASK_NS_MASK);
	mmio_clrbits_32(SOCFPGA_CCU_NOC(IOM, RAM0),
		SOCFPGA_CCU_NOC_ADMASK_P_MASK | SOCFPGA_CCU_NOC_ADMASK_NS_MASK);
}

void enable_ns_bridge_access(void)
{
	mmio_write_32(SOCFPGA_SOC2FPGA_SCR_REG_BASE, DISABLE_BRIDGE_FIREWALL);
	mmio_write_32(SOCFPGA_LWSOC2FPGA_SCR_REG_BASE, DISABLE_BRIDGE_FIREWALL);
}

void enable_ocram_firewall(void)
{
	mmio_setbits_32(SOCFPGA_CCU_NOC(CPU0, RAM0),
		SOCFPGA_CCU_NOC_ADMASK_P_MASK | SOCFPGA_CCU_NOC_ADMASK_NS_MASK);
	mmio_setbits_32(SOCFPGA_CCU_NOC(IOM, RAM0),
		SOCFPGA_CCU_NOC_ADMASK_P_MASK | SOCFPGA_CCU_NOC_ADMASK_NS_MASK);
}

#if (PLATFORM_MODEL == PLAT_SOCFPGA_AGILEX5) || \
	(PLATFORM_MODEL == PLAT_SOCFPGA_AGILEX3)
/*
 * Agilex 5/3 OCRAM firewall SCR (base OCRAM_REG_BASE). Four regions; region
 * access 0 = secure+NS, 1 = secure-only. TRM: do not 32-bit-write byte0 of
 * base/limit registers.
 */
#define OCRAM_FW_ENABLE_SET_OFST		0x04U
#define OCRAM_FW_ENABLE_CLEAR_OFST		0x08U
#define OCRAM_FW_REGION0_BASE_OFST		0x10U
#define OCRAM_FW_REGION0_LIMIT_OFST		0x14U
#define OCRAM_FW_REGION0_ACCESS_OFST		0x18U

#define OCRAM_FW_ACCESS_NS_OK			0x0U
#define OCRAM_FW_ACCESS_SECURE_ONLY		0x1U

/* PLAT_SEC_ENTRY / PLAT_CPUID_RELEASE sit in 0x7E000..0x7EFFF */
#define OCRAM_NS_LOW_BASE			0x00000000U
#define OCRAM_NS_LOW_LIMIT			0x0007DFFFU
#define OCRAM_SEC_ENTRY_BASE			0x0007E000U
#define OCRAM_SEC_ENTRY_LIMIT			0x0007EFFFU
#define OCRAM_NS_HANDOFF_BASE			0x0007F000U
#define OCRAM_NS_HANDOFF_LIMIT			0x0007FFFFU

/* BL2 and its SDMMC buffer rely on the whole BL2 region staying NS. */
CASSERT((BL2_BASE >= OCRAM_NS_LOW_BASE) &&
	(BL2_LIMIT <= (OCRAM_NS_LOW_LIMIT + 1U)),
	assert_bl2_within_ocram_ns_region);

static void ocram_fw_write_addr_reg(uintptr_t reg, uint32_t val)
{
	mmio_write_8(reg + 1U, (uint8_t)((val >> 8) & 0xffU));
	mmio_write_8(reg + 2U, (uint8_t)((val >> 16) & 0xffU));
	mmio_write_8(reg + 3U, (uint8_t)((val >> 24) & 0xffU));
}

static void ocram_fw_program_region(unsigned int region, uint32_t base,
				    uint32_t limit, uint32_t access)
{
	uintptr_t base_reg = OCRAM_REG_BASE + OCRAM_FW_REGION0_BASE_OFST +
			     (region * 0x0cU);
	uintptr_t limit_reg = OCRAM_REG_BASE + OCRAM_FW_REGION0_LIMIT_OFST +
			      (region * 0x0cU);
	uintptr_t access_reg = OCRAM_REG_BASE + OCRAM_FW_REGION0_ACCESS_OFST +
			       (region * 0x0cU);

	mmio_write_32(OCRAM_REG_BASE + OCRAM_FW_ENABLE_CLEAR_OFST, BIT(region));
	ocram_fw_write_addr_reg(base_reg, base);
	ocram_fw_write_addr_reg(limit_reg, limit);
	mmio_write_32(access_reg, access);
	mmio_write_32(OCRAM_REG_BASE + OCRAM_FW_ENABLE_SET_OFST, BIT(region));
}

void socfpga_ocram_protect_sec_entry(void)
{
	/*
	 * Keep most OCRAM non-secure for SPL/U-Boot init RAM and handoff.
	 * Lock only the 4 KiB page that holds PLAT_SEC_ENTRY (ES-14868).
	 */
	mmio_write_32(OCRAM_REG_BASE + OCRAM_FW_ENABLE_CLEAR_OFST,
		      BIT(0) | BIT(1) | BIT(2) | BIT(3));

	ocram_fw_program_region(0U, OCRAM_NS_LOW_BASE, OCRAM_NS_LOW_LIMIT,
				OCRAM_FW_ACCESS_NS_OK);
	ocram_fw_program_region(1U, OCRAM_SEC_ENTRY_BASE, OCRAM_SEC_ENTRY_LIMIT,
				OCRAM_FW_ACCESS_SECURE_ONLY);
	ocram_fw_program_region(2U, OCRAM_NS_HANDOFF_BASE, OCRAM_NS_HANDOFF_LIMIT,
				OCRAM_FW_ACCESS_NS_OK);
}
#else
void socfpga_ocram_protect_sec_entry(void)
{
}
#endif
