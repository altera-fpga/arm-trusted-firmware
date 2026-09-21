/*
 * Copyright (c) 2025-2026, Altera Corporation. All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef SOCFPGA_CLI_H
#define SOCFPGA_CLI_H

#if ENABLE_ATF_CLI

/*
 * Enter blocking debug CLI at the given boot stage.
 * Type 'exit' to continue boot.
 */
void socfpga_cli_run(const char *stage);

#endif /* ENABLE_ATF_CLI */

#endif /* SOCFPGA_CLI_H */
