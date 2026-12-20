// SPDX-FileCopyrightText: (c) 2025-2026 Tenstorrent USA, Inc.
// SPDX-License-Identifier: Apache-2.0
// AEMU changes: GNU C11 port. one chip per device, with zero-filled, lazily committed DRAM.

#include "sim.h"
#include <sys/mman.h>

_Thread_local ChipState *g_chip;

void ttsim_init(void) {
    p_tile_init();
    for (uint32_t tile_id = 0; tile_id < ARRAY_SIZE(g_t_tiles); tile_id++) {
        t_tile_init(tile_id);
    }
    for (uint32_t tile_id = 0; tile_id < ARRAY_SIZE(g_e_tiles); tile_id++) {
        e_tile_init(tile_id);
    }
    a_tile_init();
    for (uint32_t i = 0; i < ARRAY_SIZE(g_dram); i++) {
        // Note that MAP_PRIVATE is required if we ever fork(), or else child processes will share DRAM with parent
        // MAP_NORESERVE keeps the mostly untouched DRAM out of commit accounting, which fork() would otherwise refuse
        g_dram[i].p_mem = (uint8_t *)mmap(NULL, DRAM_CHANNEL_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        TTSIM_VERIFY(g_dram[i].p_mem != MAP_FAILED, SystemError, "DRAM mmap() failed");
    }
}

void ttsim_exit(void) {
    for (size_t i = 0; i < ARRAY_SIZE(g_dram); ++i) {
        DramChannel dram = g_dram[i];
        if (dram.p_mem && dram.p_mem != MAP_FAILED) {
            munmap(dram.p_mem, DRAM_CHANNEL_SIZE);
        }
    }
}

bool ttsim_rv32_get_core_active(char tile_type, uint32_t tile_id, uint32_t rv32_id) {
    if (tile_type == 'T') {
        const TensixTile *p_tile = &g_t_tiles[tile_id];
        return ((p_tile->rv32_cores_active | p_tile->rv32_cores_parked | p_tile->rv32_cores_paused) >> rv32_id) & 1;
    } else {
        TTSIM_ASSERT(tile_type == 'E', "tile_type=%c", tile_type);
        uint32_t core_index = tile_id * RV32_CORES_PER_E_TILE + rv32_id;
        return (g_rv32_cores_active >> core_index) & 1;
    }
}

void ttsim_rv32_set_core_active(char tile_type, uint32_t tile_id, uint32_t rv32_id, bool active) {
    if (tile_type == 'T') {
        if (active) {
            g_t_tiles[tile_id].rv32_cores_active |= 1 << rv32_id;
            ttsim_t_tile_set_busy(tile_id);
        } else {
            g_t_tiles[tile_id].rv32_cores_active &= ~(1 << rv32_id);
            g_t_tiles[tile_id].rv32_cores_parked &= ~(1 << rv32_id);
            g_t_tiles[tile_id].rv32_cores_paused &= ~(1 << rv32_id);
        }
    } else {
        TTSIM_ASSERT(tile_type == 'E', "tile_type=%c", tile_type);
        uint32_t core_index = tile_id * RV32_CORES_PER_E_TILE + rv32_id;
        if (active) {
            g_rv32_cores_active |= 1ull << core_index;
        } else {
            g_rv32_cores_active &= ~(1ull << core_index);
        }
    }
}
