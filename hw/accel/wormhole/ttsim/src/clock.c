// SPDX-FileCopyrightText: (c) 2025-2026 Tenstorrent USA, Inc.
// SPDX-License-Identifier: Apache-2.0
// AEMU changes: GNU C11 port. libttsim.cpp clock loop only, with bounded work per tick.

#include "sim.h"

// The first busy T tile at or after tile_id, or NUM_T_TILES if none
static inline uint32_t next_busy_t_tile(uint32_t tile_id) {
    uint64_t mask = ~0ull << (tile_id % 64);
    for (uint32_t word = tile_id / 64; word < ARRAY_SIZE(g_t_tiles_busy); word++, mask = ~0ull) {
        uint64_t busy = g_t_tiles_busy[word] & mask;
        if (busy) {
            return 64 * word + __builtin_ctzll(busy);
        }
    }
    return NUM_T_TILES;
}

static bool t_tile_active(const TensixTile *p_tile) {
    uint32_t active = p_tile->rv32_cores_active;
    for (uint32_t tensix_id = 0; tensix_id < ARRAY_SIZE(p_tile->tensix); tensix_id++) {
        active |= p_tile->tensix[tensix_id].inst_pipes_active;
        active |= p_tile->tensix[tensix_id].expand_pipes_active;
    }
    return active;
}

#define PAUSE_CLOCKS 256 // a core that executes PAUSE sits out the clocks up to the next multiple of this

static void resume_paused_cores(void) {
    for (uint32_t tile_id = 0; tile_id < NUM_T_TILES; tile_id++) {
        TensixTile *p_tile = &g_t_tiles[tile_id];
        if (p_tile->rv32_cores_paused) {
            p_tile->rv32_cores_active |= p_tile->rv32_cores_paused;
            p_tile->rv32_cores_paused = 0;
            ttsim_t_tile_set_busy(tile_id);
        }
    }
    g_chip->t_tile_cores_paused = false;
}

void ttsim_step(void) {
    if (g_chip->t_tile_cores_paused && !(g_clock % PAUSE_CLOCKS)) {
        resume_paused_cores();
    }
    // Idle tiles are skipped. The mask is reread after each tile, so a tile woken by a lower-numbered one is still
    // clocked this cycle.
    for (uint32_t tile_id = next_busy_t_tile(0); tile_id < NUM_T_TILES; tile_id = next_busy_t_tile(tile_id + 1)) {
        TensixTile *p_tile = &g_t_tiles[tile_id];
        for (uint32_t rv32_mask = p_tile->rv32_cores_active; rv32_mask; rv32_mask &= rv32_mask - 1) {
            uint32_t rv32_index = __builtin_ctz(rv32_mask);
            rv32_step(&p_tile->rv32[rv32_index]);
        }
        for (uint32_t tensix_id = 0; tensix_id < ARRAY_SIZE(p_tile->tensix); tensix_id++) {
            TensixState *p_tensix = &p_tile->tensix[tensix_id];
            for (uint32_t pipe_mask = p_tensix->expand_pipes_active; pipe_mask; pipe_mask &= pipe_mask - 1) {
                tensix_frontend_step(p_tensix, __builtin_ctz(pipe_mask));
            }
            for (uint32_t pipe_mask = p_tensix->inst_pipes_active; pipe_mask; pipe_mask &= pipe_mask - 1) {
                uint32_t pipe = __builtin_ctz(pipe_mask);
                uint32_t inst_rd_ptr = p_tensix->inst_rd_ptr[pipe];
                if (inst_rd_ptr != p_tensix->inst_wr_ptr[pipe]) {
                    uint32_t inst = p_tensix->inst[pipe][inst_rd_ptr];
                    if (tensix_decode_and_execute(p_tensix, pipe, inst)) {
                        p_tensix->inst_origin_count[pipe][p_tensix->inst_origin[pipe][inst_rd_ptr]]--;
                        inst_rd_ptr = (inst_rd_ptr + 1) % TENSIX_INST_FIFO_SIZE;
                        p_tensix->inst_rd_ptr[pipe] = inst_rd_ptr;
                        if (inst_rd_ptr == p_tensix->inst_wr_ptr[pipe]) {
                            p_tensix->inst_pipes_active &= ~(1 << pipe);
                        }
                    }
                }
            }
        }
        if (!t_tile_active(p_tile)) {
            g_t_tiles_busy[tile_id / 64] &= ~(1ull << (tile_id % 64));
        }
    }
    for (uint64_t rv32_mask = g_rv32_cores_active; rv32_mask; rv32_mask &= rv32_mask - 1) {
        uint32_t core_index = __builtin_ctzll(rv32_mask);
        uint32_t tile_id = core_index / RV32_CORES_PER_E_TILE;
        uint32_t rv32_index = core_index % RV32_CORES_PER_E_TILE;
        Rv32HartState *p_hart = &g_e_tiles[tile_id].rv32[rv32_index];
        // Hack: for simulator perf, an eth core busy lately (its sram written to, or it issued a NOC or eth command)
        // takes several steps per clock, so relayed traffic doesn't wait on it; an idle one takes one
        uint32_t steps = (g_clock < g_e_tiles[tile_id].busy_until) ? ETH_BUSY_STEPS : 1;
        for (uint32_t i = 0; (i < steps) && ((g_rv32_cores_active >> core_index) & 1); i++) {
            rv32_step(p_hart);
        }
    }
    g_clock++;
}
