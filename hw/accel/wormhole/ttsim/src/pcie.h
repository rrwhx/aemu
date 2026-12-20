// SPDX-FileCopyrightText: (c) 2025-2026 Tenstorrent USA, Inc.
// SPDX-License-Identifier: Apache-2.0
// AEMU changes: Wormhole-only GNU C11 port.

// Host-facing configuration space and BARs for this chip.
#pragma once
#include <stdint.h>

void pcie_init(void);
uint32_t pcie_config_rd32(uint32_t offset);
void pcie_config_wr32(uint32_t offset, uint32_t data);
void pcie_mem_rd_bytes(uint64_t paddr, void *p, uint32_t size);
void pcie_mem_wr_bytes(uint64_t paddr, const void *p, uint32_t size);
