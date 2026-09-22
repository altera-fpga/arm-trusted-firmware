/*
 * Copyright (c) 2025-2026, Altera Corporation. All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Optional SoCFPGA ATF debug CLI (ENABLE_ATF_CLI=1).
 * Common commands aligned with bare-metal console (memread/memwrite/memdump),
 * without bare-metal example self-tests.
 *
 * Stage select (build-time):
 *   ATF_CLI_AT_BL2=1   stop in BL2
 *   ATF_CLI_AT_BL31=1  stop in BL31
 */

#include <stdbool.h>
#include <string.h>

#include <arch.h>
#include <arch_helpers.h>
#include <drivers/console.h>
#include <lib/mmio.h>
#include <lib/utils_def.h>
#include <platform_def.h>

#if SOCFPGA_BOOT_SOURCE_NAND
#include <drivers/cadence/cdns_nand.h>
#include <drivers/cadence/cdns_nand_bbt.h>
#endif

#include <socfpga_mailbox.h>
#include <socfpga_reset_manager.h>
#include "cli.h"

#if ENABLE_ATF_CLI

#define CLI_LINE_MAX		80

static bool cli_exit_requested;
static const char hex_digits[] = "0123456789ABCDEF";

static void cli_puts(const char *s)
{
	if (s == NULL) {
		return;
	}

	while (*s != '\0') {
		(void)console_putc(*s++);
	}
}

static const char *skip_spaces(const char *s)
{
	while ((*s == ' ') || (*s == '\t')) {
		s++;
	}
	return s;
}

static int parse_hex(const char *s, uint64_t *out)
{
	uint64_t val = 0U;
	int digits = 0;

	if ((s == NULL) || (out == NULL)) {
		return -1;
	}

	s = skip_spaces(s);
	if ((s[0] == '0') && ((s[1] == 'x') || (s[1] == 'X'))) {
		s += 2;
	}

	while (*s != '\0') {
		char c = *s;
		uint64_t nibble;

		if ((c == ' ') || (c == '\t')) {
			break;
		}

		if ((c >= '0') && (c <= '9')) {
			nibble = (uint64_t)(c - '0');
		} else if ((c >= 'a') && (c <= 'f')) {
			nibble = (uint64_t)(c - 'a') + 10U;
		} else if ((c >= 'A') && (c <= 'F')) {
			nibble = (uint64_t)(c - 'A') + 10U;
		} else {
			return -1;
		}

		val = (val << 4) | nibble;
		digits++;
		s++;
	}

	if (digits == 0) {
		return -1;
	}

	*out = val;
	return 0;
}

static int parse_u32(const char *s, uint32_t *out)
{
	uint64_t tmp;

	if (parse_hex(s, &tmp) != 0) {
		/* decimal fallback */
		uint32_t val = 0U;
		int digits = 0;

		s = skip_spaces(s);
		while ((*s >= '0') && (*s <= '9')) {
			val = (val * 10U) + (uint32_t)(*s - '0');
			digits++;
			s++;
		}
		if (digits == 0) {
			return -1;
		}
		*out = val;
		return 0;
	}

	*out = (uint32_t)tmp;
	return 0;
}

static void print_hex32(uint32_t val)
{
	for (int i = 7; i >= 0; i--) {
		(void)console_putc(hex_digits[(val >> (i * 4)) & 0xFU]);
	}
}

static void print_hex64(uint64_t val)
{
	for (int i = 15; i >= 0; i--) {
		(void)console_putc(hex_digits[(val >> (i * 4)) & 0xFU]);
	}
}

static void print_u32_dec(uint32_t val)
{
	char buf[11];
	int i = 0;

	if (val == 0U) {
		(void)console_putc('0');
		return;
	}

	while (val > 0U) {
		buf[i++] = (char)('0' + (val % 10U));
		val /= 10U;
	}
	while (i > 0) {
		(void)console_putc(buf[--i]);
	}
}

static void cli_reset(int warm)
{
	if (warm != 0) {
		mailbox_reset_warm(1U);
	} else {
		mailbox_reset_cold();
	}

	for (;;) {
		wfi();
	}
}

static void cli_print_help(void)
{
	cli_puts("Commands:\n");
	cli_puts("  help                 - show this help\n");
	cli_puts("  core                 - show current core id\n");
	cli_puts("  mpidr                - dump mpidr_el1 hex\n");
	cli_puts("  el                   - show current EL\n");
	cli_puts("  clear                - clear console screen\n");
	cli_puts("  memdump <addr> [n]   - dump memory bytes (default n=16)\n");
	cli_puts("  memread <addr>       - read 32-bit register/value\n");
	cli_puts("  memwrite <addr> <v>  - write 32-bit register/value\n");
	cli_puts("  reset cold|warm      - platform reset\n");
	cli_puts("  bridge [enable|disable] - bridge reset status/control\n");
#if SOCFPGA_BOOT_SOURCE_NAND
	cli_puts("  nand bad             - show bad NAND blocks\n");
	cli_puts("  nand markbad <off>   - mark NAND block bad (UNSAFE)\n");
#endif
	cli_puts("  exit                 - exit CLI and continue boot\n");
}

static void cli_bridge_status(void)
{
	uint32_t brg = mmio_read_32(SOCFPGA_RSTMGR(BRGMODRST));

	cli_puts("Bridge Reset Status:\n");
	cli_puts((brg & RSTMGR_BRGMODRST_SOC2FPGA) != 0U ?
		 "  SOC2FPGA      : in reset\n" :
		 "  SOC2FPGA      : enabled\n");
	cli_puts((brg & RSTMGR_BRGMODRST_LWHPS2FPGA) != 0U ?
		 "  LWSOC2FPGA    : in reset\n" :
		 "  LWSOC2FPGA    : enabled\n");
	cli_puts((brg & RSTMGR_BRGMODRST_FPGA2SOC) != 0U ?
		 "  F2SOC         : in reset\n" :
		 "  F2SOC         : enabled\n");
	cli_puts((brg & RSTMGR_BRGMODRST_F2SSDRAM0) != 0U ?
		 "  F2SDRAM       : in reset\n" :
		 "  F2SDRAM       : enabled\n");
}

static void cli_cmd_memdump(const char *args)
{
	uint64_t addr;
	uint32_t count = 16U;
	uint32_t i;
	const char *p = skip_spaces(args);

	if (*p == '\0') {
		cli_puts("Usage: memdump <addr> [count]\n");
		return;
	}

	if (parse_hex(p, &addr) != 0) {
		cli_puts("Usage: memdump <addr> [count]\n");
		return;
	}

	while ((*p != '\0') && (*p != ' ') && (*p != '\t')) {
		p++;
	}
	p = skip_spaces(p);
	if (*p != '\0') {
		if (parse_u32(p, &count) != 0) {
			cli_puts("Usage: memdump <addr> [count]\n");
			return;
		}
		if (count == 0U) {
			count = 1U;
		}
	}

	for (i = 0U; i < count; i += 16U) {
		uint32_t j;

		print_hex32((uint32_t)(addr + i));
		cli_puts(": ");
		for (j = 0U; (j < 16U) && ((i + j) < count); j++) {
			uint8_t b = mmio_read_8((uintptr_t)(addr + i + j));

			(void)console_putc(hex_digits[(b >> 4) & 0xFU]);
			(void)console_putc(hex_digits[b & 0xFU]);
			(void)console_putc(' ');
		}
		cli_puts("\n");
	}
}

static void cli_cmd_memread(const char *args)
{
	uint64_t addr;
	uint32_t val;
	const char *p = skip_spaces(args);

	if ((*p == '\0') || (parse_hex(p, &addr) != 0)) {
		cli_puts("Usage: memread <addr>\n");
		return;
	}

	val = mmio_read_32((uintptr_t)addr);
	cli_puts("[0x");
	print_hex32((uint32_t)addr);
	cli_puts("] = 0x");
	print_hex32(val);
	cli_puts("\n");
}

static void cli_cmd_memwrite(const char *args)
{
	uint64_t addr;
	uint64_t val64;
	const char *p = skip_spaces(args);

	if (*p == '\0') {
		cli_puts("Usage: memwrite <addr> <value>\n");
		return;
	}
	if (parse_hex(p, &addr) != 0) {
		cli_puts("Usage: memwrite <addr> <value>\n");
		return;
	}
	while ((*p != '\0') && (*p != ' ') && (*p != '\t')) {
		p++;
	}
	p = skip_spaces(p);
	if ((*p == '\0') || (parse_hex(p, &val64) != 0)) {
		cli_puts("Usage: memwrite <addr> <value>\n");
		return;
	}

	mmio_write_32((uintptr_t)addr, (uint32_t)val64);
	cli_puts("Wrote 0x");
	print_hex32((uint32_t)val64);
	cli_puts(" to [0x");
	print_hex32((uint32_t)addr);
	cli_puts("]\n");
}

#if SOCFPGA_BOOT_SOURCE_NAND
static bool cli_nand_bbt_init(void)
{
	const cnf_dev_info_t *info;

	if (cdns_nand_bbt_ready()) {
		return true;
	}

	if (cdns_nand_host_init() != 0) {
		cli_puts("Failed to initialize NAND controller.\n");
		return false;
	}

	info = cdns_nand_get_dev_info();
	if ((info == NULL) || (cdns_nand_bbt_init(info) != 0) ||
	    !cdns_nand_bbt_ready()) {
		cli_puts("Failed to initialize NAND BBT.\n");
		return false;
	}

	return true;
}

static void cli_cmd_nand_bad(void)
{
	const cnf_dev_info_t *info;
	uint32_t bad_count = 0U;
	uint32_t block;
	uint32_t nblocks;

	if (!cli_nand_bbt_init()) {
		return;
	}

	info = cdns_nand_get_dev_info();
	if ((info == NULL) || (info->block_size == 0U)) {
		cli_puts("NAND geometry is unavailable.\n");
		return;
	}

	nblocks = (uint32_t)(info->total_size / info->block_size);
	cli_puts("Bad blocks:\n");
	for (block = 0U; block < nblocks; block++) {
		int ret = cdns_nand_bbt_is_bad(block, true);

		if (ret < 0) {
			cli_puts("  BBT query failed\n");
			return;
		}
		if (ret == 1) {
			cli_puts("  0x");
			print_hex64((uint64_t)block * info->block_size);
			cli_puts("\n");
			bad_count++;
		}
	}

	cli_puts("Total bad blocks: ");
	print_u32_dec(bad_count);
	cli_puts("\n");
}

static void cli_cmd_nand_markbad(const char *args)
{
	const cnf_dev_info_t *info;
	uint64_t offset;
	uint32_t block;
	int bad;
	int skip;
	int ret;

	if (!cli_nand_bbt_init()) {
		return;
	}

	info = cdns_nand_get_dev_info();
	if ((info == NULL) || (info->block_size == 0U)) {
		cli_puts("NAND geometry is unavailable.\n");
		return;
	}

	if ((*args == '\0') || (parse_hex(args, &offset) != 0)) {
		cli_puts("Usage: nand markbad <offset>\n");
		return;
	}
	if ((offset >= info->total_size) ||
	    ((offset % info->block_size) != 0U)) {
		cli_puts("Offset must be an erase-block-aligned NAND address.\n");
		return;
	}

	block = (uint32_t)(offset / info->block_size);
	bad = cdns_nand_bbt_is_bad(block, true);
	skip = cdns_nand_bbt_is_bad(block, false);
	if ((bad < 0) || (skip < 0)) {
		cli_puts("BBT query failed.\n");
		return;
	}
	if ((skip == 1) && (bad == 0)) {
		cli_puts("Refusing to mark a flash-BBT reserved block.\n");
		return;
	}
	if (bad == 1) {
		cli_puts("Block is already bad.\n");
		return;
	}

	ret = cdns_nand_bbt_markbad(block);
	if (ret != 0) {
		cli_puts("Failed to mark NAND block bad.\n");
		return;
	}

	cli_puts("Marked bad block at 0x");
	print_hex64(offset);
	cli_puts("\n");
}
#endif

static void cli_handle_line(char *line)
{
	const char *args;

	if (strcmp(line, "help") == 0) {
		cli_print_help();
		return;
	}
	if (strcmp(line, "exit") == 0) {
		cli_puts("Exiting CLI...\n");
		cli_exit_requested = true;
		return;
	}
	if (strcmp(line, "clear") == 0) {
		cli_puts("\033[2J\033[H");
		return;
	}
	if (strcmp(line, "core") == 0) {
		uint64_t mp = read_mpidr_el1();
		uint32_t aff1 = (uint32_t)((mp >> 8) & 0xFFU);

		cli_puts("Currently running on Core ");
		print_u32_dec(aff1);
		cli_puts("\n");
		return;
	}
	if (strcmp(line, "mpidr") == 0) {
		cli_puts("MPIDR_EL1 = 0x");
		print_hex64(read_mpidr_el1());
		cli_puts("\n");
		return;
	}
	if (strcmp(line, "el") == 0) {
		uint32_t el = (uint32_t)((read_current_el() >> 2) & 0x3U);

		cli_puts("Current EL: ");
		print_u32_dec(el);
		cli_puts("\n");
		return;
	}
	if (strcmp(line, "reset cold") == 0) {
		cli_puts("Rebooting...\n");
		cli_reset(0);
	}
	if (strcmp(line, "reset warm") == 0) {
		cli_puts("Rebooting...\n");
		cli_reset(1);
	}
	if (strcmp(line, "bridge") == 0) {
		cli_bridge_status();
		return;
	}
	if (strcmp(line, "bridge enable") == 0) {
		mmio_clrbits_32(SOCFPGA_RSTMGR(BRGMODRST),
				RSTMGR_BRGMODRST_SOC2FPGA |
				RSTMGR_BRGMODRST_LWHPS2FPGA |
				RSTMGR_BRGMODRST_FPGA2SOC);
		cli_puts("All bridges deasserted.\n");
		return;
	}
	if (strcmp(line, "bridge disable") == 0) {
		mmio_setbits_32(SOCFPGA_RSTMGR(BRGMODRST),
				RSTMGR_BRGMODRST_SOC2FPGA |
				RSTMGR_BRGMODRST_LWHPS2FPGA |
				RSTMGR_BRGMODRST_FPGA2SOC);
		cli_puts("All bridges asserted.\n");
		return;
	}

	if (strncmp(line, "memdump", 7) == 0) {
		args = skip_spaces(line + 7);
		cli_cmd_memdump(args);
		return;
	}
	if (strncmp(line, "memread", 7) == 0) {
		args = skip_spaces(line + 7);
		cli_cmd_memread(args);
		return;
	}
	if (strncmp(line, "memwrite", 8) == 0) {
		args = skip_spaces(line + 8);
		cli_cmd_memwrite(args);
		return;
	}

#if SOCFPGA_BOOT_SOURCE_NAND
	if (strcmp(line, "nand bad") == 0) {
		cli_cmd_nand_bad();
		return;
	}
	if ((strncmp(line, "nand markbad", 12) == 0) &&
	    ((line[12] == '\0') || (line[12] == ' ') ||
	     (line[12] == '\t'))) {
		cli_cmd_nand_markbad(skip_spaces(line + 12));
		return;
	}
	if ((strncmp(line, "nand", 4) == 0) &&
	    ((line[4] == '\0') || (line[4] == ' ') ||
	     (line[4] == '\t'))) {
		cli_puts("Usage: nand bad | nand markbad <offset>\n");
		return;
	}
#endif

	/* Short aliases (legacy ATF CLI / U-Boot style) */
	if (strncmp(line, "md ", 3) == 0) {
		cli_cmd_memread(line + 3);
		return;
	}
	if (strncmp(line, "mw ", 3) == 0) {
		cli_cmd_memwrite(line + 3);
		return;
	}
	if (strncmp(line, "mddump ", 7) == 0) {
		cli_cmd_memdump(line + 7);
		return;
	}

	if (line[0] != '\0') {
		cli_puts("Unknown command. Type 'help' for commands.\n");
	}
}

void socfpga_cli_run(const char *stage)
{
	char line[CLI_LINE_MAX];
	int len = 0;

	cli_exit_requested = false;

	cli_puts("--- SoCFPGA ATF CLI (");
	if (stage != NULL) {
		cli_puts(stage);
	}
	cli_puts(") ---\n");
	cli_puts("Type 'help'. Type 'exit' to continue boot.\n");
	cli_puts("SoCFPGA TF-A > ");

	while (!cli_exit_requested) {
		int c = console_getc();

		if ((c == '\r') || (c == '\n')) {
			(void)console_putc('\n');
			if (len >= CLI_LINE_MAX) {
				len = CLI_LINE_MAX - 1;
			}
			line[len] = '\0';
			cli_handle_line(line);
			if (cli_exit_requested) {
				break;
			}
			len = 0;
			cli_puts("SoCFPGA TF-A > ");
			continue;
		}

		if ((c == '\b') || (c == 0x7F)) {
			if (len > 0) {
				len--;
				cli_puts("\b \b");
			}
			continue;
		}

		if ((c >= 0x20) && (c <= 0x7E) && (len < (CLI_LINE_MAX - 1))) {
			line[len++] = (char)c;
			(void)console_putc(c);
		}
	}
}

#endif /* ENABLE_ATF_CLI */
