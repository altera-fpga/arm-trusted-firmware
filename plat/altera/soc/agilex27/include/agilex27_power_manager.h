/*
 * Copyright (c) 2022-2023, Intel Corporation. All rights reserved.
 * Copyright (c) 2024, Altera Corporation. All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef POWERMANAGER_H
#define POWERMANAGER_H

#define AGX27_PWRMGR_BASE					0x9167000

/* DSU */
#define AGX27_PWRMGR_DSU_FWENCTL					0x0
#define AGX27_PWRMGR_DSU_PGENCTL					0x4
#define AGX27_PWRMGR_DSU_PGSTAT					0x8
#define AGX27_PWRMGR_DSU_PWRSTAT0				0x14

/* DSU Macros*/
#define AGX27_PWRMGR_DSU_FWEN(x)					((x) & 0xf)
#define AGX27_PWRMGR_DSU_PGEN(x)					((x) & 0xf)
#define AGX27_PWRMGR_DSU_PGEN_OUT(x)				((x) & 0xf)
#define AGX27_PWRMGR_DSU_SINGLE_PACCEPT(x)			((x) & 0x1)
#define AGX27_PWRMGR_DSU_SINGLE_PDENY(x)				(((x) & 0x1) << 1)
#define AGX27_PWRMGR_DSU_SINGLE_FSM_STATE(x)			(((x) & 0xff) << 8)
#define AGX27_PWRMGR_DSU_SINGLE_PCH_DONE(x)			(((x) & 0x1) << 31)
#define AGX27_PWRMGR_DSU_MULTI_PACTIVE_IN(x)			((x) & 0xff)
#define AGX27_PWRMGR_DSU_MULTI_PACCEPT(x)			(((x) & 0xff) << 8)
#define AGX27_PWRMGR_DSU_MULTI_PDENY(x)				(((x) & 0xff) << 16)
#define AGX27_PWRMGR_DSU_MULTI_PCH_DONE(x)			(((x) & 0x1) << 31)

/* CPU */
#define AGX27_PWRMGR_CPU_PWRCTLR0				0x18
#define AGX27_PWRMGR_CPU_PWRCTLR1				0x20
#define AGX27_PWRMGR_CPU_PWRCTLR2				0x28
#define AGX27_PWRMGR_CPU_PWRCTLR3				0x30
// TODO
#define AGX27_PWRMGR_CPU_PWRSTAT0				0x1c
#define AGX27_PWRMGR_CPU_PWRSTAT1				0x24
#define AGX27_PWRMGR_CPU_PWRSTAT2				0x2c
#define AGX27_PWRMGR_CPU_PWRSTAT3				0x34
#define AGX27_PWRMGR_CPU_RUN_PCH(x)				((x) & 0x1)
#define AGX27_PWRMGR_CPU_POLL_COUNT				10
#define AGX27_PWRMGR_CPU_DELAY_10_US				10

/* CPU_SINGLE_FSM_STATE located at bit 9:2,
 * masking with 0x3fc to get the field
 */
#define AGX27_PWRMGR_CPU_SINGLE_FSM_STATE(x)			(((x) & 0x3fc) >> 2)
#define AGX27_PWRMGR_CPU_PROG_CPU_ON_STATE			0x10

/* APS */
#define AGX27_PWRMGR_APS_FWENCTL					0x38
#define AGX27_PWRMGR_APS_PGENCTL					0x3C
#define AGX27_PWRMGR_APS_PGSTAT					0x40

/* PSS */
// ALT_PWR_MGR_CSR_PSS_PWRMGR_OFST				0x9167044
#define AGX27_PWRMGR_PSS_FWENCTL					0x44
#define AGX27_PWRMGR_PSS_PGENCTL					0x48
#define AGX27_PWRMGR_PSS_PGSTAT					0x4c

/* PSS Macros*/
#define AGX27_PWRMGR_PSS_FWEN(x)					((x) & 0xff)
#define AGX27_PWRMGR_PSS_PGEN(x)					((x) & 0xff)
#define AGX27_PWRMGR_PSS_PGEN_OUT(x)				((x) & 0xff)

/* MPU */
// ALT_PWR_MGR_CSR_MPU_PWRMGR_OFST				0x9167050
#define AGX27_PWRMGR_MPU_PCHCTLR					0x50
#define AGX27_PWRMGR_MPU_PCHSTAT					0x54
/* mpu_bootconfig is in Security Manager (not PWR_MGR); absolute addr only */
#define AGX27_SECMGR_MPU_BOOTCONFIG			U(0x091520C0)
#define AGX27_SECMGR_BOOTCONFIG_CORE_MASK			U(0xC00)
#define AGX27_SECMGR_BOOTCONFIG_CORE_SHIFT			U(10)
#define AGX27_PWRMGR_CPU_POWER_STATE_MASK			0x1E

/* MPU Macros*/
#define AGX27_PWRMGR_MPU_TRIGGER_PCH_DSU(x)			((x) & 0x1)
#define AGX27_PWRMGR_MPU_TRIGGER_PCH_CPU(x)			(((x) & 0xf) << 1)
#define AGX27_PWRMGR_MPU_STATUS_PCH_CPU(x)			(((x) & 0xf) << 1)

/* DSU cluster PPU. PWPR is 0x08030000 inside the core-PPU window. */
#define AGX27_CLUSTER_PPU_PWPR					0x08030000
#define AGX27_CLUSTER_PPU_PWSR					0x08030008
#define AGX27_CLUSTER_PPU_STATE_ON				0x8
#define AGX27_CLUSTER_PPU_POLL_COUNT				1000
#define AGX27_CLUSTER_PPU_DELAY_10_US				10
#define AGX27_CLUSTER_PPU_PWR_POLICY(x)				((x) & 0xf)
#define AGX27_CLUSTER_PPU_PWR_STATUS(x)				((x) & 0xf)

/* DSU Core PPU */
#define AGX27_CORE_PPU_BASE					0x8080000
#define AGX27_CORE_PPU_OFFSET					0x100000
#define AGX27_CORE_PPU_PWPR					0x0
#define AGX27_CORE_PPU_PWSR					0x8
#define AGX27_CORE_PPU_STATE_OFF				0x0
#define AGX27_CORE_PPU_STATE_ON					0x8
#define AGX27_CORE_PPU_POLL_COUNT				10
#define AGX27_CORE_PPU_DELAY_10_US				10

/* DSU Core PPU Macros */
#define AGX27_CORE_PPU_PWR_POLICY(x)				((x) & 0xf)
#define AGX27_CORE_PPU_PWR_STATUS(x)				((x) & 0xf)

/* Shared Macros */
#define AGX27_PWRMGR(_reg)					(AGX27_PWRMGR_BASE + \
								(AGX27_PWRMGR_##_reg))
#define AGX27_CORE_PPU(_cpu, _reg)				(AGX27_CORE_PPU_BASE + \
								((_cpu) * AGX27_CORE_PPU_OFFSET) + \
								(AGX27_CORE_PPU_##_reg))

/* POWER MANAGER ERROR CODE */
#define AGX27_PWRMGR_HANDOFF_PERIPHERAL				-1
#define AGX27_PWRMGR_PSS_STAT_BUSY_E_BUSY			0x0
#define AGX27_PWRMGR_PSS_STAT_BUSY(x)				(((x) & 0x000000FF) >> 0)

#ifndef __ASSEMBLER__

typedef struct handoff_t handoff;
void config_pwrmgr_handoff(handoff *hoff_ptr);

#endif /* __ASSEMBLER__ */
#endif
