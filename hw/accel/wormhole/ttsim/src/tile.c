// SPDX-FileCopyrightText: (c) 2025-2026 Tenstorrent USA, Inc.
// SPDX-License-Identifier: Apache-2.0
// AEMU changes: single-chip C model with a shared NoC implementation for Tensix and Ethernet.
// AEMU changes: omit multi-chip Ethernet firmware and initialization.

// Per-tile infrastructure: tile init, NOC routing, TDMA, Ethernet, DRAM, debug/config registers.
#include "sim.h"
#include "riscv_defines.h"
#define PCIE_HOST_WINDOW_BASE 0x800000000ull
#define NIU_CFG_0_NOC_ID_TRANSLATE_EN (1u << 14)

typedef struct TileRef {
    char type;
    uint32_t id;
} TileRef;

static uint64_t translate_pci_dma_addr(uint64_t addr, uint32_t size);
static TileRef coord_to_tile(uint32_t coord);
static uint32_t tile_to_coord(char tile_type, uint32_t tile_id);

static inline NocState *get_noc(char type, uint32_t id) {
    return type == 'T' ? &g_t_tiles[id].noc : &g_e_tiles[id].noc;
}

static uint32_t logical_harvesting_mask(uint32_t chip_id) {
    return 0x40; // N150
}

static const uint8_t TENSIX_COLUMNS[] = {1, 2, 3, 4, 6, 7, 8, 9};
static const uint8_t TENSIX_ROWS[] = {1, 2, 3, 4, 5, 7, 8, 9, 10, 11};

uint32_t tensix_harvested_row_mask() {
    // Harvesting mask bits index TENSIX_ROWS, but router_cfg_3 is indexed by physical row.
    uint32_t logical_mask = logical_harvesting_mask(g_current_chip_id);
    uint32_t physical_mask = 0;
    for (uint32_t row = 0; row < ARRAY_SIZE(TENSIX_ROWS); row++) {
        if (logical_mask & (1u << row)) {
            physical_mask |= 1u << TENSIX_ROWS[row];
        }
    }
    return physical_mask;
}

uint32_t tensix_harvested_column_mask() {
    return 0;
}

static uint32_t noc_translation_table_get(const uint32_t table[NUM_NOC_TRANSLATION_TABLES], uint32_t index) {
    TTSIM_ASSERT(index < 32);
    return (table[index / 8] >> (4 * (index & 7))) & 0xF;
}

static void noc_translation_table_set(uint32_t table[NUM_NOC_TRANSLATION_TABLES], uint32_t index, uint32_t value) {
    TTSIM_ASSERT(index < 32);
    TTSIM_ASSERT(value < 16);
    uint32_t shift = 4 * (index & 7);
    table[index / 8] = (table[index / 8] & ~(0xFu << shift)) | (value << shift);
}

static uint32_t noc_translation_table_find(
    const uint32_t table[NUM_NOC_TRANSLATION_TABLES], uint32_t physical_coord, uint32_t first, uint32_t last) {
    for (uint32_t logical_coord = first; logical_coord <= last; logical_coord++) {
        if (noc_translation_table_get(table, logical_coord) == physical_coord) {
            return logical_coord;
        }
    }
    TTSIM_UNREACHABLE("physical_coord=%d first=%d last=%d", physical_coord, first, last);
}

static void base_tile_init(char tile_type, BaseTile *p_tile, uint32_t tile_id) {
    uint32_t physical_coord = tile_to_coord(tile_type, tile_id);
    uint32_t logical_mask = logical_harvesting_mask(g_current_chip_id);
    for (uint32_t noc = 0; noc < NUM_NOCS; noc++) {
        p_tile->router_cfg_1[noc] = NONTENSIX_COL_MASK | tensix_harvested_column_mask();
        p_tile->router_cfg_3[noc] = NONTENSIX_ROW_MASK | tensix_harvested_row_mask();
        p_tile->niu_cfg_0[noc] = NOC_REGS_NIU_CFG_0_RESET_VALUE | NIU_CFG_0_NOC_ID_TRANSLATE_EN;
        p_tile->router_cfg_0[noc] = NOC_REGS_ROUTER_CFG_0_RESET_VALUE;
        for (uint32_t coord = 0; coord < 16; coord++) {
            noc_translation_table_set(p_tile->noc_translation_x[noc], coord, coord);
            noc_translation_table_set(p_tile->noc_translation_y[noc], coord, coord);
        }
        noc_translation_table_set(p_tile->noc_translation_x[noc], 16, noc ? 9 : 0);
        noc_translation_table_set(p_tile->noc_translation_x[noc], 17, noc ? 4 : 5);
        noc_translation_table_set(p_tile->noc_translation_y[noc], 16, noc ? 11 : 0);
        noc_translation_table_set(p_tile->noc_translation_y[noc], 17, noc ? 5 : 6);
        for (uint32_t column = 0; column < ARRAY_SIZE(TENSIX_COLUMNS); column++) {
            uint32_t physical_column = TENSIX_COLUMNS[column];
            noc_translation_table_set(p_tile->noc_translation_x[noc], 18 + column, noc ? (9 - physical_column) : physical_column);
        }
        uint32_t translated_row = 0;
        // Firmware assigns logical rows to active physical rows first, then appends harvested rows.
        for (uint32_t harvested = 0; harvested <= 1; harvested++) {
            for (uint32_t physical_row = 0; physical_row < ARRAY_SIZE(TENSIX_ROWS); physical_row++) {
                if (((logical_mask >> physical_row) & 1) == harvested) {
                    uint32_t physical_y = TENSIX_ROWS[physical_row];
                    noc_translation_table_set(
                        p_tile->noc_translation_y[noc], 18 + translated_row, noc ? (11 - physical_y) : physical_y);
                    translated_row++;
                }
            }
        }
        // noc logical id
        uint32_t physical_x = physical_coord & 63;
        uint32_t physical_y = physical_coord >> 6;
        if (noc) {
            physical_x = 9 - physical_x;
            physical_y = 11 - physical_y;
        }
        uint32_t logical_x;
        uint32_t logical_y;
        if (tile_type == 'T') {
            logical_x = noc_translation_table_find(p_tile->noc_translation_x[noc], physical_x, 18, 25);
            logical_y = noc_translation_table_find(p_tile->noc_translation_y[noc], physical_y, 18, 27);
        } else if (tile_type == 'E') {
            logical_x = noc_translation_table_find(p_tile->noc_translation_x[noc], physical_x, 18, 25);
            logical_y = noc_translation_table_find(p_tile->noc_translation_y[noc], physical_y, 16, 17);
        } else {
            logical_x = noc_translation_table_find(p_tile->noc_translation_x[noc], physical_x, 16, 17);
            logical_y = physical_y;
        }
        p_tile->noc_id_logical[noc] = logical_x | (logical_y << 6);
    }
}

void t_tile_init(uint32_t tile_id) {
    TensixTile *p_tile = &g_t_tiles[tile_id];
    base_tile_init('T', &p_tile->base, tile_id);
    p_tile->noc.base = &p_tile->base;
    p_tile->noc.sram = p_tile->sram;
    p_tile->noc.sram_size = sizeof(p_tile->sram);
    p_tile->noc.streams = TENSIX_NUM_NOC_OVERLAY_STREAMS;
    for (uint32_t rv32_id = 0; rv32_id < ARRAY_SIZE(p_tile->rv32); rv32_id++) {
        rv32_init(&p_tile->rv32[rv32_id], 'T', tile_id, rv32_id);
    }
    for (uint32_t tensix_id = 0; tensix_id < ARRAY_SIZE(p_tile->tensix); tensix_id++) {
        tensix_init(&p_tile->tensix[tensix_id], tile_id, tensix_id);
    }
    // BRISC runs from reset; ttsim starts it held too, as software does before it loads firmware
    p_tile->soft_reset_0 = RISCV_DEBUG_REGS_SOFT_RESET_0_RESET_VALUE | 0x800;
}

void e_tile_init(uint32_t tile_id) {
    EthTile *p_tile = &g_e_tiles[tile_id];
    base_tile_init('E', &p_tile->base, tile_id);
    p_tile->noc.base = &p_tile->base;
    p_tile->noc.sram = p_tile->sram;
    p_tile->noc.sram_size = sizeof(p_tile->sram);
    p_tile->noc.streams = ETH_NUM_NOC_OVERLAY_STREAMS;
    for (uint32_t rv32_id = 0; rv32_id < ARRAY_SIZE(p_tile->rv32); rv32_id++) {
        rv32_init(&p_tile->rv32[rv32_id], 'E', tile_id, rv32_id);
    }
    p_tile->soft_reset_0 = 0x800;
    const uint32_t riscv_ret_inst = 0x8067;
    p_tile->ierisc_reset_pc = 0;
    stl_le_p(&p_tile->sram[0x210], (6 << 16) | (14 << 12)); // ETH_FW_VERSION_ADDR = 6.14.0
    stl_le_p(&p_tile->sram[0x1104], 3); // ETH_TRAIN_STATUS_ADDR = NOT_CONNECTED
    const uint32_t jmp_addr = 0x440; // This is the address jumped to by the context switch
    stl_le_p(&p_tile->sram[0x9020], jmp_addr); // This is the jump table
    stl_le_p(&p_tile->sram[jmp_addr], riscv_ret_inst); // Make this function a no-op
    p_tile->erisc_mac_0 = ETH_MAC_REGS_ERISC_MAC_0_RESET_VALUE;
    p_tile->erisc_mac_1 = ETH_MAC_REGS_ERISC_MAC_1_RESET_VALUE;
    for (uint32_t i = 0; i < ETH_NUM_TX_RX_QUEUES; i++) {
        p_tile->eth_txq_control[i] = ETH_TXQ_CONTROL_RESET_VALUE;
    }
}

void p_tile_init(void) {
    base_tile_init('P', &g_p_tile.base, 0);
}

// Firmware publishes a queue control block (QCB) in ARC CSM following
// the telemetry tables. Wormhole's QCB stores the queue offset, not a
// physical pointer. See tt-kmd/wormhole.c and tt-kmd/msgqueue.h.
enum {
    ARC_QCB = 0x300,
    ARC_QUEUE = 0x320,
    ARC_QUEUE_HEADER = 32,
    ARC_MSG_SIZE = 32,
    ARC_MSG_COUNT = 8,
};
_Static_assert(ARC_QUEUE + ARC_QUEUE_HEADER + ARC_MSG_COUNT * 2 * ARC_MSG_SIZE <= ARC_CSM_SIZE,
               "ARC mailboxes must be within CSM");

#define ARC_TELEMETRY_TABLE_CSM_OFFSET 0x100
#define ARC_TELEMETRY_VALUES_CSM_OFFSET 0x200
#define GDDR_STATUS_TRAINED (0x55555555u >> (32 - 2 * NUM_DRAM_CHANNELS)) // Mark every channel trained.
#define AICLK_MHZ 1000
#define ARC_SMBUS_TELEMETRY_CSM_OFFSET 0x78d60 // matches management firmware placement
#define LEGACY_TELEM_FW_BUNDLE_VERSION 49
#define FLASH_BUNDLE_VERSION 0x12040000 // v18.4
#define ETH_LIVE_STATUS_MASK 0xFFFF     // all 16 eth tiles live

static uint64_t board_id(uint32_t chip_id) {
    return UINT64_C(0x18000000001); // N150
}

static uint32_t asic_location(uint32_t chip_id) {
    return chip_id;
}

void a_tile_init(void) {
    base_tile_init('A', &g_a_tile.base, 0);
    g_a_tile.reset_unit_scratch[0] = 0xC0DE0001;
    stl_le_p(&g_a_tile.csm[ARC_QCB], ARC_QUEUE);
    stl_le_p(&g_a_tile.csm[ARC_QCB + 4], ARC_MSG_COUNT);

    // UMD requires firmware version written to legacy csm region
    stl_le_p(
        &g_a_tile.csm[ARC_SMBUS_TELEMETRY_CSM_OFFSET + LEGACY_TELEM_FW_BUNDLE_VERSION * 4], FLASH_BUNDLE_VERSION);

    uint64_t chip_board_id = board_id(g_current_chip_id);
    uint32_t chip_asic_location = asic_location(g_current_chip_id);
    bool any_rows_harvested = logical_harvesting_mask(g_current_chip_id) != 0;

    const struct {
        uint16_t tag;
        uint32_t value;
    } telem[] = {
        {1, (uint32_t)(chip_board_id >> 32)},
        {2, (uint32_t)chip_board_id},
        {3, 1 + g_current_chip_id},     // ASIC_ID
        {4, any_rows_harvested},        // HARVESTING_STATE
        {11, 40u << 16},                // ASIC_TEMPERATURE: 40 C
        {13, 35u << 16},                // BOARD_TEMPERATURE: 35 C
        {14, AICLK_MHZ},                // AICLK (MHz)
        {15, 900},                      // AXICLK (MHz)
        {16, 540},                      // ARCCLK (MHz)
        {21, ETH_LIVE_STATUS_MASK},     // ETH_LIVE_STATUS: one bit per live eth tile
        {22, GDDR_STATUS_TRAINED},      // GDDR_STATUS: all channels trained (2 bits/channel, 0b01)
        {28, FLASH_BUNDLE_VERSION},
        {32, 1},                        // TIMER_HEARTBEAT
        {52, chip_asic_location},       // ASIC_LOCATION
    };
    const uint32_t n = ARRAY_SIZE(telem);
    stl_le_p(&g_a_tile.csm[ARC_TELEMETRY_TABLE_CSM_OFFSET + 0], 1); // version
    stl_le_p(&g_a_tile.csm[ARC_TELEMETRY_TABLE_CSM_OFFSET + 4], n); // entry_count
    for (uint32_t i = 0; i < n; i++) {
        stl_le_p(&g_a_tile.csm[(ARC_TELEMETRY_TABLE_CSM_OFFSET + 8) + 4 * i], telem[i].tag | (i << 16));
        stl_le_p(&g_a_tile.csm[ARC_TELEMETRY_VALUES_CSM_OFFSET + 4 * i], telem[i].value);
    }
}

static uint32_t tile_to_coord(char tile_type, uint32_t tile_id) {
    if (tile_type == 'T') {
        TTSIM_ASSERT(tile_id < NUM_T_TILES);
        uint32_t tile_x = tile_id % 8;
        uint32_t tile_y = tile_id / 8;
        tile_x += (tile_x >= 4) ? 2 : 1;
        tile_y += (tile_y >= 5) ? 2 : 1;
        return tile_x | (tile_y << 6);
    } else
    if (tile_type == 'E') {
        TTSIM_ASSERT(tile_id < NUM_E_TILES);
        uint32_t tile_x = tile_id % 8;
        uint32_t tile_y = (tile_id / 8) * 6;
        if (tile_x & 1) {
            tile_x = tile_x / 2;
        } else {
            tile_x = (6 - tile_x) / 2 + 4;
        }
        tile_x += (tile_x >= 4) ? 2 : 1;
        return tile_x | (tile_y << 6);
    } else if (tile_type == 'A') {
        TTSIM_ASSERT(tile_id == 0);
        return (0 | (10 << 6));
    } else if (tile_type == 'P') {
        TTSIM_ASSERT(tile_id == 0);
        return (0 | (3 << 6));
    } else
    {
        TTSIM_UNREACHABLE("tile_type=%c", tile_type);
    }
}

static TileRef coord_to_tile(uint32_t coord) {
    switch (coord) {
        case 0 | (0 << 6):
        case 0 | (1 << 6):
        case 0 | (11 << 6):
            return (TileRef){'D', 0}; // DRAM channel 0
        case 0 | (5 << 6):
        case 0 | (6 << 6):
        case 0 | (7 << 6):
            return (TileRef){'D', 1}; // DRAM channel 1
        case 5 | (0 << 6):
        case 5 | (1 << 6):
        case 5 | (11 << 6):
            return (TileRef){'D', 2}; // DRAM channel 2
        case 5 | (2 << 6):
        case 5 | (9 << 6):
        case 5 | (10 << 6):
            return (TileRef){'D', 3}; // DRAM channel 3
        case 5 | (3 << 6):
        case 5 | (4 << 6):
        case 5 | (8 << 6):
            return (TileRef){'D', 4}; // DRAM channel 4
        case 5 | (5 << 6):
        case 5 | (6 << 6):
        case 5 | (7 << 6):
            return (TileRef){'D', 5}; // DRAM channel 5
        case 0 | (3 << 6):
            return (TileRef){'P', 0}; // PCIE tile (just one)
        case 0 | (10 << 6):
            return (TileRef){'A', 0}; // ARC tile (just one)
        default:
            break;
    }
    uint32_t coord_x = coord & 63;
    uint32_t coord_y = coord >> 6;
    uint32_t tile_x, tile_y;
    switch (coord_x) {
        case 1 ... 4:
            tile_x = coord_x - 1;
            break;
        case 6 ... 9:
            tile_x = coord_x - 2;
            break;
        default:
            TTSIM_ERROR(UnimplementedFunctionality, "coord (%d,%d)", coord_x, coord_y);
    }
    uint32_t tile_id;
    switch (coord_y) {
        case 0: case 6:
            if (tile_x < 4) {
                tile_id = 2*tile_x + 1;
            } else {
                tile_id = 6 - 2*(tile_x - 4);
            }
            if (coord_y) {
                tile_id += 8;
            }
            TTSIM_ASSERT(tile_id < NUM_E_TILES);
            return (TileRef){'E', tile_id};
        case 1 ... 5:
            tile_y = coord_y - 1;
            tile_id = tile_x + tile_y*8;
            TTSIM_ASSERT(tile_id < NUM_T_TILES);
            return (TileRef){'T', tile_id};
        case 7 ... 11:
            tile_y = coord_y - 2;
            tile_id = tile_x + tile_y*8;
            TTSIM_ASSERT(tile_id < NUM_T_TILES);
            return (TileRef){'T', tile_id};
        default:
            TTSIM_ERROR(UnimplementedFunctionality, "coord (%d,%d)", coord_x, coord_y);
    }
}

static uint32_t riscv_tdma_regs_rd32(uint32_t tile_id, uint32_t offset) {
    TTSIM_VERIFY(!(offset & 3), UndefinedBehavior, "misaligned offset=0x%x", offset);
    RISCV_TDMA_REGS_SWITCH(offset) {
        RISCV_TDMA_REGS_STATUS_CASES() return RISCV_TDMA_REGS_STATUS_RESET_VALUE;
        RISCV_TDMA_REGS_RD_DEFAULT_CASES()
        default: TTSIM_ERROR(UnsupportedFunctionality, "offset=0x%x", offset);
    }
}

static void riscv_tdma_regs_wr32(uint32_t tile_id, uint32_t offset, uint32_t data) {
    TTSIM_VERIFY(!(offset & 3), UndefinedBehavior, "misaligned offset=0x%x", offset);
    TensixTile *p_tile = &g_t_tiles[tile_id];
    RISCV_TDMA_REGS_SWITCH(offset) {
        RISCV_TDMA_REGS_XMOV_SRC_ADDR_CASES() p_tile->tdma_xmov_src_addr = data; break; // L1 address >> 4
        RISCV_TDMA_REGS_XMOV_DST_ADDR_CASES() // must be MEM_MOVER_VIEW_IRAM_BASE_ADDR (0x4 << 12)
            TTSIM_VERIFY(data == 0x4000, UnsupportedFunctionality, "XMOV_DST_ADDR=0x%x", data);
            break;
        RISCV_TDMA_REGS_XMOV_SIZE_CASES() p_tile->tdma_xmov_size = data; break; // size in bytes >> 4
        RISCV_TDMA_REGS_XMOV_DIRECTION_CASES() // must be XMOV_L1_TO_L0
            TTSIM_VERIFY(data == 1, UnsupportedFunctionality, "XMOV_DIRECTION=0x%x", data);
            break;
        RISCV_TDMA_REGS_COMMAND_ADDR_CASES() {
            TTSIM_VERIFY(data == 0x40, UnsupportedFunctionality, "data=0x%x", data); // cmd=CMD_TDMA_XMOV, mover_number=0
            uint32_t src_addr = p_tile->tdma_xmov_src_addr;
            uint32_t size = p_tile->tdma_xmov_size;
            TTSIM_VERIFY(size <= (RV32_IRAM_SIZE / 16), UndefinedBehavior, "TDMA xmov_size=%d", size);
            TTSIM_VERIFY(in_bounds(src_addr, size, TENSIX_SRAM_SIZE / 16), UndefinedBehavior, "TDMA xmov_src_addr=0x%x size=%d", src_addr, size);
            memcpy(p_tile->ncrisc_iram, &p_tile->sram[src_addr * 16], size * 16);
            break;
        }
        RISCV_TDMA_REGS_STATUS_CASES() break; // discards stores, so they can fill the store queue to order memory operations
        RISCV_TDMA_REGS_CLK_GATE_EN_CASES() break;
        RISCV_TDMA_REGS_WR_DEFAULT_CASES()
        default: TTSIM_ERROR(UnsupportedFunctionality, "offset=0x%x", offset);
    }
}

static inline void set_bits(uint32_t *array, uint32_t n_words, uint32_t shift, uint32_t data) {
    uint32_t word = shift / 32;
    array[word] |= (uint64_t)data << (shift & 31);
    if (word + 1 < n_words) {
        array[word + 1] |= (uint64_t)data >> (32 - (shift & 31));
    }
}

static uint32_t debug_bus_rd_data(const TensixState *p_tensix, uint32_t ctrl) {
    TTSIM_VERIFY((extract32(ctrl, 29, 1)), UnsupportedFunctionality, "DBG_BUS_CTRL must be enabled");
    uint32_t signal_sel = extract32(ctrl, 0, 16);
    uint32_t daisy_sel = extract32(ctrl, 16, 8);
    uint32_t read32_sel = extract32(ctrl, 25, 2);

    uint32_t data[4] = {0};
    if (daisy_sel == 6) {
        if (signal_sel <= 5) { // ADCs
            uint32_t which = signal_sel >> 1;
            uint32_t channel = signal_sel & 1;
            uint32_t pipe = (which == 2) ? 2 : 0; // always reads thread 2's ADCs for packer, thread 0's ADCs for both unpackers
            const TensixAddrCtrl *p = &p_tensix->addr_ctrl[pipe][which];
            set_bits(data, 4, 0,   channel ? p->ch1_x    : p->ch0_x);
            set_bits(data, 4, 18,  channel ? p->ch1_x_cr : p->ch0_x_cr);
            set_bits(data, 4, 64,  channel ? p->ch1_y    : p->ch0_y);
            set_bits(data, 4, 80,  channel ? p->ch1_y_cr : p->ch0_y_cr);
            // Z and W only get 8 bits each of readback, even where the counters are wider
            set_bits(data, 4, 96,  (channel ? p->ch1_z    : p->ch0_z)    & 0xFF);
            set_bits(data, 4, 104, (channel ? p->ch1_z_cr : p->ch0_z_cr) & 0xFF);
            set_bits(data, 4, 112, (channel ? p->ch1_w    : p->ch0_w)    & 0xFF);
            set_bits(data, 4, 120, (channel ? p->ch1_w_cr : p->ch0_w_cr) & 0xFF);
            return data[read32_sel];
        }
    } else if (daisy_sel == 3) {
        if (signal_sel == 4) { // fidelity phases
            const uint32_t FIDELITY_BASE_BIT = 62;
            for (uint32_t pipe = 0; pipe < 3; pipe++) {
                set_bits(data, 4, FIDELITY_BASE_BIT + 2*pipe, p_tensix->fidelity[pipe]);
            }
            return data[read32_sel];
        }
        if (signal_sel == 2) { // RWCs
            for (uint32_t pipe = 0; pipe < 3; pipe++) {
                set_bits(data, 4, 16*pipe,      p_tensix->src_a_rwc[pipe]);
                set_bits(data, 4, 16*pipe + 8,  p_tensix->src_a_rwc_cr[pipe]);
                set_bits(data, 4, 16*pipe + 48, p_tensix->src_b_rwc[pipe]);
                set_bits(data, 4, 16*pipe + 56, p_tensix->src_b_rwc_cr[pipe]);
            }
            set_bits(data, 4, 96,  p_tensix->dst_rwc[0]);
            set_bits(data, 4, 112, p_tensix->dst_rwc_cr[0]);
            return data[read32_sel];
        } else if (signal_sel == 3) {
            set_bits(data, 4, 0,  p_tensix->dst_rwc[1]);
            set_bits(data, 4, 16, p_tensix->dst_rwc_cr[1]);
            set_bits(data, 4, 32, p_tensix->dst_rwc[2]);
            set_bits(data, 4, 48, p_tensix->dst_rwc_cr[2]);
            return data[read32_sel];
        }
    }
    TTSIM_ERROR(UnsupportedFunctionality, "daisy_sel=%d signal_sel=%d read32_sel=%d", daisy_sel, signal_sel, read32_sel);
}

static uint32_t riscv_debug_regs_rd32(char tile_type, uint32_t tile_id, uint32_t tensix_id, uint32_t offset) {
    TTSIM_VERIFY(!(offset & 3), UndefinedBehavior, "misaligned offset=0x%x", offset);
    TensixTile *p_tile = &g_t_tiles[tile_id];
    RISCV_DEBUG_REGS_SWITCH(offset) {
        RISCV_DEBUG_REGS_DBG_ARRAY_RD_DATA_CASES()
            if (tile_type == 'T') {
                TTSIM_VERIFY(p_tile->dbg_array_rd_en, UnsupportedFunctionality, "DBG_ARRAY_RD_DATA when DBG_ARRAY_RD_EN=0");
                return tensix_debug_array_rd32(&p_tile->tensix[0], p_tile->dbg_array_rd_cmd);
            }
            TTSIM_ERROR(UnsupportedFunctionality, "DBG_ARRAY_RD_DATA in eth tile");
        RISCV_DEBUG_REGS_DBG_RD_DATA_CASES()
            if (tile_type == 'T') {
                return debug_bus_rd_data(&p_tile->tensix[0], p_tile->dbg_bus_ctrl);
            }
            TTSIM_ERROR(UnsupportedFunctionality, "DBG_RD_DATA in eth tile");
        RISCV_DEBUG_REGS_DBG_INSTRN_BUF_STATUS_CASES() TTSIM_ERROR(UnsupportedFunctionality, "DBG_INSTRN_BUF_STATUS");
        RISCV_DEBUG_REGS_DBG_FEATURE_DISABLE_CASES()
            if (tile_type == 'T') {
                return 0;
            }
            TTSIM_ERROR(UnsupportedFunctionality, "DBG_FEATURE_DISABLE in eth tile");
        RISCV_DEBUG_REGS_TENSIX_CREG_RDDATA_CASES()
            if (tile_type == 'T') {
                return p_tile->tensix_creg_rddata;
            }
            TTSIM_ERROR(UnsupportedFunctionality, "TENSIX_CREG_RDDATA in eth tile");
        RISCV_DEBUG_REGS_SOFT_RESET_0_CASES()
            return tile_type == 'T' ? p_tile->soft_reset_0 : g_e_tiles[tile_id].soft_reset_0;
        RISCV_DEBUG_REGS_WALL_CLOCK_0_CASES() return (uint32_t)g_clock;
        RISCV_DEBUG_REGS_WALL_CLOCK_1_CASES() return (uint32_t)(g_clock >> 32); // high part, unlatched
        // On Wormhole and Blackhole the latched high part follows the counter from any access to WALL_CLOCK_0 until
        // the next access to another register, so its value depends on bus timing. The live high part differs from
        // what the hardware returns only across a carry out of the low part, so no latch is modeled.
        RISCV_DEBUG_REGS_WALL_CLOCK_1_AT_CASES() return (uint32_t)(g_clock >> 32);
        RISCV_DEBUG_REGS_RD_DEFAULT_CASES()
        default: TTSIM_ERROR(UndefinedBehavior, "offset=0x%x", offset);
    }
}

// RISC_PREFETCH_CTRL turns on the I$ stream prefetcher of chosen cores and sets how many lines it runs ahead
// (Max_Req_Count). Prefetching changes only timing. Supported: everything off, or prefetch on for any of the TRISCs
// and BRISC with a count of 2 to 7, the counts measured to help
void risc_prefetch_ctrl_wr(uint32_t tile_id, uint32_t tensix_id, uint32_t data) {
    TensixTile *p_tile = &g_t_tiles[tile_id];
    // Enable_Trisc [2:0], Enable_Brisc [3], Enable_NocRisc [4], Max_Req_Count [12:5]
    uint32_t enables = data & 0xF;
    uint32_t count = (data >> 5) & 0xFF;
    TTSIM_VERIFY(!(data & 0x10), UnsupportedFunctionality, "RISC_PREFETCH_CTRL=0x%x: NCRISC I$ prefetch", data);
    TTSIM_VERIFY(!(data & ~0x1FFF), UnsupportedFunctionality, "RISC_PREFETCH_CTRL=0x%x sets reserved bits", data);
    TTSIM_VERIFY(!enables || ((count >= 2) && (count <= 7)), UnsupportedFunctionality,
        "RISC_PREFETCH_CTRL=0x%x: I$ prefetch with Max_Req_Count %d (2-7 supported)", data, count);
    p_tile->risc_prefetch_ctrl = data;
}

static bool riscv_debug_regs_wr32(uint32_t tile_id, uint32_t tensix_id, uint32_t offset, uint32_t data) {
    TTSIM_VERIFY(!(offset & 3), UndefinedBehavior, "misaligned offset=0x%x", offset);
    TensixTile *p_tile = &g_t_tiles[tile_id];
    RISCV_DEBUG_REGS_SWITCH(offset) {
        RISCV_DEBUG_REGS_CG_CTRL_HYST0_CASES()
            TTSIM_VERIFY(!(data & 0x80808080), UnsupportedFunctionality, "cg_ctrl_hyst0=0x%x", data);
            break;
        RISCV_DEBUG_REGS_CG_CTRL_HYST1_CASES()
            TTSIM_VERIFY(!(data & 0x80808080), UnsupportedFunctionality, "cg_ctrl_hyst1=0x%x", data);
            break;
        RISCV_DEBUG_REGS_CG_CTRL_HYST2_CASES()
            TTSIM_VERIFY(!(data & 0x80808080), UnsupportedFunctionality, "cg_ctrl_hyst2=0x%x", data);
            break;
        RISCV_DEBUG_REGS_DBG_BUS_CTRL_CASES()
            TTSIM_VERIFY(!(data & 0xD9000000), UnsupportedFunctionality, "reserved bit set in DBG_BUS_CTRL=0x%x", data);
            p_tile->dbg_bus_ctrl = data;
            break;
        RISCV_DEBUG_REGS_TENSIX_CREG_READ_CASES()
            TTSIM_VERIFY(data < TENSIX_CFG_STATE_SIZE * 4, UnimplementedFunctionality,
                "TENSIX_CREG_READ: data=0x%x", data);
            p_tile->tensix_creg_rddata = tensix_cfg_rd32(&p_tile->tensix[0], 0, 4 * data);
            break;
        RISCV_DEBUG_REGS_DBG_ARRAY_RD_EN_CASES()
            TTSIM_VERIFY(data <= 1, UnsupportedFunctionality, "DBG_ARRAY_RD_EN: data=0x%x", data);
            p_tile->dbg_array_rd_en = data;
            break;
        RISCV_DEBUG_REGS_DBG_ARRAY_RD_CMD_CASES()
            TTSIM_VERIFY(p_tile->dbg_array_rd_en, UnsupportedFunctionality, "DBG_ARRAY_RD_CMD when DBG_ARRAY_RD_EN=0");
            p_tile->dbg_array_rd_cmd = data;
            break;
        RISCV_DEBUG_REGS_DBG_FEATURE_DISABLE_CASES()
            TTSIM_VERIFY(!data, UnsupportedFunctionality, "DBG_FEATURE_DISABLE=0x%x", data);
            break;
        RISCV_DEBUG_REGS_SOFT_RESET_0_CASES() {
            data &= 0x7FFFFFFF; // ignore bit 31 written by UMD
            TTSIM_VERIFY(!(data & ~0x47800), UnsupportedFunctionality, "SOFT_RESET_0=0x%x", data);
            static const uint32_t soft_reset_bits[] = {0x800, 0x1000, 0x2000, 0x4000, 0x40000};
            _Static_assert(ARRAY_SIZE(soft_reset_bits) == RV32_CORES_PER_T_TILE, "soft reset count");
            for (uint32_t rv32_id = 0; rv32_id < RV32_CORES_PER_T_TILE; rv32_id++) {
                if (data & soft_reset_bits[rv32_id]) { // put core into reset
                    ttsim_rv32_set_core_active('T', tile_id, rv32_id, false);
                    // The hardware discards the values in the mailboxes this core writes
                    for (uint32_t reader = 0; (rv32_id != RV32_ID_NCRISC) && (reader < 4); reader++) {
                        TTSIM_VERIFY(!p_tile->tensix[0].mailbox_has_data[rv32_id][reader], NonContractualBehavior,
                            "mailbox %u to %u: writer soft reset while the mailbox holds a value", rv32_id, reader);
                    }
                } else if (!ttsim_rv32_get_core_active('T', tile_id, rv32_id)) { // take core out of reset
                    ttsim_rv32_set_core_active('T', tile_id, rv32_id, true);
                    rv32_reset_caches(&p_tile->rv32[rv32_id]);
                    memset(p_tile->rv32[rv32_id].x_regs, 0, sizeof(p_tile->rv32[rv32_id].x_regs));
                    uint32_t reset_pc;
                    switch (rv32_id) {
                        case RV32_ID_BRISC: reset_pc = 0; break; // reset PC for brisc is always zero
                        case RV32_ID_TRISC0:
                            reset_pc = (p_tile->trisc_reset_pc_override & 1) ? p_tile->trisc0_reset_pc : 0x6000;
                            break;
                        case RV32_ID_TRISC1:
                            reset_pc = (p_tile->trisc_reset_pc_override & 2) ? p_tile->trisc1_reset_pc : 0xA000;
                            break;
                        case RV32_ID_TRISC2:
                            reset_pc = (p_tile->trisc_reset_pc_override & 4) ? p_tile->trisc2_reset_pc : 0xE000;
                            break;
                        case RV32_ID_NCRISC:
                            reset_pc = (p_tile->ncrisc_reset_pc_override & 1) ? p_tile->ncrisc_reset_pc : 0x12000;
                            break;
                        default: TTSIM_UNREACHABLE("rv32_id=%d", rv32_id);
                    }
                    p_tile->rv32[rv32_id].pc = reset_pc;
                }
            }
            p_tile->soft_reset_0 = data;
            break;
        }
        RISCV_DEBUG_REGS_WR_DEFAULT_CASES()
        default: TTSIM_ERROR(UndefinedBehavior, "offset=0x%x", offset);
    }
    return true;
}

uint32_t remap_virtual_coordinate(const BaseTile *base_tile, uint32_t noc_instance, uint32_t coord) {
    uint32_t coord_x = coord & 63;
    uint32_t coord_y = coord >> 6;
    TTSIM_ASSERT(coord <= 0xFFF, "coord=0x%x", coord);
    TTSIM_VERIFY((coord_x < 32) && (coord_y < 32), UnsupportedFunctionality, "virtual coordinate %d,%d", coord_x, coord_y);
    if (base_tile->niu_cfg_0[noc_instance] & NIU_CFG_0_NOC_ID_TRANSLATE_EN) {
        coord_x = noc_translation_table_get(base_tile->noc_translation_x[noc_instance], coord_x);
        coord_y = noc_translation_table_get(base_tile->noc_translation_y[noc_instance], coord_y);
    } else {
        TTSIM_ERROR(UnsupportedFunctionality, "translation disabled");
    }
    TTSIM_VERIFY((coord_x <= 9) && (coord_y <= 11), UndefinedBehavior, "coordinate after translation %d,%d is outside the grid", coord_x, coord_y);
    if (noc_instance) {
        coord_x = 9 - coord_x;
        coord_y = 11 - coord_y;
    }
    return coord_x | (coord_y << 6);
    return coord_x | (coord_y << 6);
}

static uint32_t noc_node_id(uint32_t noc_instance, uint32_t coord) {
    if (noc_instance) {
        coord = (9 | (11 << 6)) - coord;
    }
    // XXX other fields of this register need to be filled in
    uint32_t routing_dir = !noc_instance; // true on NOC0, false on NOC1
    return coord | (10 << 12) | (12 << 19) | (routing_dir << 28);
}

// NOC registers common to every tile type, backed by BaseTile storage.
static uint32_t base_noc_regs_rd32(const BaseTile *p_tile, char tile_type, uint32_t tile_id, uint32_t noc_instance, uint32_t offset) {
    NOC_REGS_SWITCH(offset) {
        NOC_REGS_NOC_NODE_ID_CASES() {
            uint32_t coord = tile_to_coord(tile_type, tile_id);
            return noc_node_id(noc_instance, coord);
        }
        NOC_REGS_NIU_CFG_0_CASES() return p_tile->niu_cfg_0[noc_instance];
        NOC_REGS_ROUTER_CFG_0_CASES() return p_tile->router_cfg_0[noc_instance];
        NOC_REGS_ROUTER_CFG_1_CASES() return p_tile->router_cfg_1[noc_instance];
        NOC_REGS_ROUTER_CFG_2_CASES() return p_tile->router_cfg_2[noc_instance];
        NOC_REGS_ROUTER_CFG_3_CASES() return p_tile->router_cfg_3[noc_instance];
        NOC_REGS_NOC_X_ID_TRANSLATE_TABLE_0_CASES()
        NOC_REGS_NOC_X_ID_TRANSLATE_TABLE_1_CASES()
        NOC_REGS_NOC_X_ID_TRANSLATE_TABLE_2_CASES()
        NOC_REGS_NOC_X_ID_TRANSLATE_TABLE_3_CASES()
            return p_tile->noc_translation_x[noc_instance][(offset - NOC_REGS_NOC_X_ID_TRANSLATE_TABLE_0) / 4];
        NOC_REGS_NOC_Y_ID_TRANSLATE_TABLE_0_CASES()
        NOC_REGS_NOC_Y_ID_TRANSLATE_TABLE_1_CASES()
        NOC_REGS_NOC_Y_ID_TRANSLATE_TABLE_2_CASES()
        NOC_REGS_NOC_Y_ID_TRANSLATE_TABLE_3_CASES()
            return p_tile->noc_translation_y[noc_instance][(offset - NOC_REGS_NOC_Y_ID_TRANSLATE_TABLE_0) / 4];
        NOC_REGS_NOC_ID_LOGICAL_CASES() return p_tile->noc_id_logical[noc_instance];
        NOC_REGS_NIU_MST_RD_DATA_WORD_RECEIVED_CASES()
            TTSIM_ERROR(UnsupportedFunctionality, "NIU_MST_RD_DATA_WORD_RECEIVED");
        default:
            TTSIM_ERROR(UnimplementedFunctionality, "tile_type=%c tile_id=%d offset=0x%x", tile_type, tile_id, offset);
    }
}

// ARC reset unit scratch 6 and 7 drive the PCIe controller's sideband bits for reads and writes from the NoC. With
// this bit set, a read (scratch 6) or write (scratch 7) in the NoC-to-host window reaches the controller's own
// registers (DBI) at the window offset instead of going out through the outbound iATU.
static const uint32_t RESET_UNIT_SCRATCH_PCIE_DBI = 1u << 21;

static uint32_t pcie_dbi_rd32(uint64_t offset) {
    switch (offset) {
        case DBI_DEVICE_CONTROL_DEVICE_STATUS: return g_p_tile.dbi_device_control;
        default:
            TTSIM_ERROR(UnimplementedFunctionality, "pcie_dbi: offset=0x%llx", offset);
    }
}

static void pcie_dbi_wr32(uint64_t offset, uint32_t value) {
    switch (offset) {
        case DBI_DEVICE_CONTROL_DEVICE_STATUS: g_p_tile.dbi_device_control = value; break;
        default:
            TTSIM_ERROR(UnimplementedFunctionality, "pcie_dbi: offset=0x%llx", offset);
    }
}

static uint32_t noc_regs_rd32(char tile_type, uint32_t tile_id, uint32_t noc_instance, uint32_t offset) {
    TTSIM_VERIFY(!(offset & 3), UndefinedBehavior, "misaligned offset=0x%x", offset);
    uint32_t cmd_buf = offset / 0x400;
    NocState *p_tile = get_noc(tile_type, tile_id);
    NOC_REGS_SWITCH(offset) {
        NOC_REGS_NOC_TARG_ADDR_LO_CASES()
            return p_tile->noc_targ_addr_lo[noc_instance][cmd_buf];
        NOC_REGS_NOC_TARG_ADDR_MID_CASES()
            return p_tile->noc_targ_addr_mid[noc_instance][cmd_buf];
        NOC_REGS_NOC_RET_ADDR_LO_CASES()
            return p_tile->noc_ret_addr_lo[noc_instance][cmd_buf];
        NOC_REGS_NOC_RET_ADDR_MID_CASES()
            return p_tile->noc_ret_addr_mid[noc_instance][cmd_buf];
        NOC_REGS_NOC_PACKET_TAG_CASES()
            return p_tile->noc_packet_tag[noc_instance][cmd_buf];
        NOC_REGS_NOC_CTRL_CASES()
            return p_tile->noc_ctrl[noc_instance][cmd_buf];
        NOC_REGS_NOC_AT_LEN_BE_CASES()
            return p_tile->noc_at_len_be[noc_instance][cmd_buf];
        NOC_REGS_NOC_AT_DATA_CASES()
            return p_tile->noc_at_data[noc_instance][cmd_buf];
        NOC_REGS_NOC_CMD_CTRL_CASES()
            return 0; // always return "done" right now
        NOC_REGS_NIU_MST_ATOMIC_RESP_RECEIVED_CASES() return p_tile->niu_mst_atomic_resp_received[noc_instance];
        NOC_REGS_NIU_MST_WR_ACK_RECEIVED_CASES() return p_tile->niu_mst_wr_ack_received[noc_instance];
        NOC_REGS_NIU_MST_RD_RESP_RECEIVED_CASES() return p_tile->niu_mst_rd_resp_received[noc_instance];
        NOC_REGS_NIU_MST_POSTED_ATOMIC_SENT_CASES() return p_tile->niu_mst_posted_atomic_sent[noc_instance];
        NOC_REGS_NIU_MST_NONPOSTED_WR_REQ_SENT_CASES() return p_tile->niu_mst_nonposted_wr_req_sent[noc_instance];
        NOC_REGS_NIU_MST_POSTED_WR_REQ_SENT_CASES() return p_tile->niu_mst_posted_wr_req_sent[noc_instance];
        NOC_REGS_NIU_MST_REQS_OUTSTANDING_ID_CASES()
            return p_tile->niu_mst_reqs_outstanding[noc_instance][NOC_REGS_NIU_MST_REQS_OUTSTANDING_ID_INDEX(offset)];
        NOC_REGS_NIU_MST_WRITE_REQS_OUTGOING_ID_CASES()
            return 0; // NIU_MST_WRITE_REQS_OUTGOING_ID would be incremented and decremented by the same amount for write transactions
        default:
            return base_noc_regs_rd32(p_tile->base, tile_type, tile_id, noc_instance, offset);
    }
}

// A NOC transfer whose far end is the issuing tile itself, from one range of its memory to another, size bytes each.
// The NIU reads the source and writes the destination a flit at a time, with nothing ordering the reads of later
// flits against the writes of earlier ones, so where the ranges overlap a destination byte whose source byte lies in
// the destination range may get either the source's old value or one this transfer already wrote there, depending on
// timing. Identical ranges are fine: every byte is written back with its own value.
static void noc_check_self_overlap(uint64_t src_addr, uint64_t dst_addr, uint64_t size) {
    TTSIM_VERIFY((src_addr == dst_addr) || (src_addr >= dst_addr + size) || (dst_addr >= src_addr + size),
        UnpredictableValue, "transfer within one tile: src_addr=0x%llx and dst_addr=0x%llx overlap, size=%llu",
        src_addr, dst_addr, size);
}

static void noc_cmd_ctrl(char tile_type, uint32_t tile_id, uint32_t noc_instance, uint32_t cmd_buf) {
    NocState *p_tile = get_noc(tile_type, tile_id);
    uint32_t noc_at_len_be = p_tile->noc_at_len_be[noc_instance][cmd_buf];
    uint32_t txn_id = extract32(p_tile->noc_packet_tag[noc_instance][cmd_buf], 10, 4);
    uint32_t noc_ctrl = p_tile->noc_ctrl[noc_instance][cmd_buf];
    TTSIM_VERIFY((!extract32(noc_ctrl, 2, 1)), UnsupportedFunctionality, "byte enable writes");
    // ignore bit 6 for now (NOC_CMD_VC_LINKED) -- need error checks
    TTSIM_VERIFY((!extract32(noc_ctrl, 9, 1)), UnsupportedFunctionality, "mem rd drop ack");
    TTSIM_VERIFY((!extract32(noc_ctrl, 10, 3)), UnsupportedFunctionality, "noc_ctrl=0x%x", noc_ctrl);
    if (extract32(noc_ctrl, 7, 1)) { // NOC_CMD_VC_STATIC
        // bit 13 (buddy) only picks between a class's two VCs, which aren't modeled
        uint32_t static_vc_class = extract32(noc_ctrl, 14, 2);
        TTSIM_VERIFY((extract32(noc_ctrl, 5, 1) ? (static_vc_class == 2) : (static_vc_class <= 1)), UndefinedBehavior,
            "static_vc_class=%d with noc_ctrl=0x%x", static_vc_class, noc_ctrl);
    }
    TTSIM_VERIFY((!extract32(noc_ctrl, 16, 1)), UnsupportedFunctionality, "noc_ctrl=0x%x", noc_ctrl);
    TTSIM_VERIFY((!extract32(noc_ctrl, 18, 9)), UnsupportedFunctionality, "noc_ctrl=0x%x", noc_ctrl);
    TTSIM_VERIFY((!extract32(noc_ctrl, 27, 4)), UnsupportedFunctionality, "noc_ctrl=0x%x", noc_ctrl);
    TTSIM_VERIFY((!extract32(noc_ctrl, 31, 1)), UnsupportedFunctionality, "noc_ctrl=0x%x", noc_ctrl);
    if (extract32(noc_ctrl, 5, 1)) { // multicast
        TTSIM_VERIFY((!extract32(noc_ctrl, 0, 1)), UnsupportedFunctionality, "multicast atomics");
        TTSIM_VERIFY((extract32(noc_ctrl, 1, 1)), UnsupportedFunctionality, "multicast reads");
        TTSIM_VERIFY((!extract32(noc_ctrl, 3, 1)), UnimplementedFunctionality, "multicast inline writes");
        TTSIM_VERIFY((extract32(noc_ctrl, 8, 1)), UnsupportedFunctionality, "multicast without path reserve");
        // Note: two multicasts without path reservation on one VC whose trees share a link can deadlock; not checked
        // Note: HW erratum BH-85: a router can lose a flit when a later hop backs off a path-reserving multicast's
        // reservation (another packet holds the multicast VC there), hanging the NoC; not modeled
    } else {
        TTSIM_VERIFY((!extract32(noc_ctrl, 8, 1)), UnsupportedFunctionality, "unicast with path reserve");
        TTSIM_VERIFY((!extract32(noc_ctrl, 17, 1)), UnsupportedFunctionality, "unicast with broadcast src_include");
        if (extract32(noc_ctrl, 0, 1)) { // atomic
            TTSIM_VERIFY((!extract32(noc_ctrl, 1, 1)), UnsupportedFunctionality, "atomic should be a read, not a write");
        } else if (!extract32(noc_ctrl, 1, 1)) { // read
            TTSIM_VERIFY((!extract32(noc_ctrl, 3, 1)), UnsupportedFunctionality, "read with inline set");
            TTSIM_VERIFY((extract32(noc_ctrl, 4, 1)), UnsupportedFunctionality, "read with resp_marked clear");
        }
    }

    uint64_t noc_targ_addr = (uint64_t)p_tile->noc_targ_addr_lo[noc_instance][cmd_buf] | ((uint64_t)p_tile->noc_targ_addr_mid[noc_instance][cmd_buf] << 32);
    uint64_t noc_ret_addr = (uint64_t)p_tile->noc_ret_addr_lo[noc_instance][cmd_buf] | ((uint64_t)p_tile->noc_ret_addr_mid[noc_instance][cmd_buf] << 32);
    uint64_t src_addr = noc_targ_addr & ((1ull << 36) - 1);
    uint64_t dst_addr = noc_ret_addr & ((1ull << 36) - 1);

    uint32_t src_coordinate = noc_targ_addr >> 36;
    uint32_t dst_coordinate = noc_ret_addr >> 36;
    uint32_t dst_coordinate_start = dst_coordinate;
    if (extract32(noc_ctrl, 5, 1)) { // multicast
        dst_coordinate_start = dst_coordinate >> 12;
        dst_coordinate &= 0xFFF;
    }
    TTSIM_VERIFY(src_coordinate <= 0xFFF, UnsupportedFunctionality, "src_coordinate=0x%x", src_coordinate);
    TTSIM_VERIFY(dst_coordinate <= 0xFFF, UnsupportedFunctionality, "dst_coordinate=0x%x", dst_coordinate);
    TTSIM_VERIFY(dst_coordinate_start <= 0xFFF, UnsupportedFunctionality, "dst_coordinate_start=0x%x", dst_coordinate_start);
    src_coordinate = remap_virtual_coordinate(p_tile->base, noc_instance, src_coordinate);
    dst_coordinate = remap_virtual_coordinate(p_tile->base, noc_instance, dst_coordinate);
    dst_coordinate_start = remap_virtual_coordinate(p_tile->base, noc_instance, dst_coordinate_start);
    // XXX Apparently on WH, this writes the translated coords back to the ADDR_MID registers -- not the most straightforward
    TileRef src_ref = coord_to_tile(src_coordinate);
    char src_tile_type = src_ref.type;
    uint32_t src_tile_id = src_ref.id;
    TileRef dst_ref = coord_to_tile(dst_coordinate);
    char dst_tile_type = dst_ref.type;
    uint32_t dst_tile_id = dst_ref.id;

    if (extract32(noc_ctrl, 5, 1)) { // multicast
        TTSIM_VERIFY((noc_at_len_be >= 1) && (noc_at_len_be <= NOC_MAX_PACKET_SIZE), UnsupportedFunctionality, "multicast: noc_at_len_be=%d", noc_at_len_be);
        TTSIM_VERIFY(src_tile_type == tile_type, UnsupportedFunctionality, "multicast: src_tile_type=%c", src_tile_type);
        TTSIM_VERIFY(src_tile_id == tile_id, UnsupportedFunctionality, "multicast: src_tile_id=0x%x", src_tile_id); // write must be from current tile
        // A rectangle of the sending tile alone is never delivered or acknowledged on the hardware unless the source is
        // included and the path not reserved: the request stays outstanding and the NIU sends no later multicast
        TTSIM_VERIFY((dst_coordinate_start != src_coordinate) || (dst_coordinate != src_coordinate) ||
            (extract32(noc_ctrl, 17, 1) && !extract32(noc_ctrl, 8, 1)), UndefinedBehavior,
            "multicast to the sender alone: noc_ctrl=0x%x", noc_ctrl);
        TTSIM_VERIFY(in_bounds(src_addr, noc_at_len_be, p_tile->sram_size), UnsupportedFunctionality, "multicast: src_addr=0x%llx", src_addr);

        if (dst_addr < TENSIX_SRAM_SIZE) { // L1 -> L1
            TTSIM_VERIFY(in_bounds(dst_addr, noc_at_len_be, TENSIX_SRAM_SIZE), UnsupportedFunctionality, "multicast: dst_addr=0x%llx", dst_addr);
        } else { // L1 -> MMIO
            TTSIM_VERIFY(noc_at_len_be == 4, UnsupportedFunctionality, "multicast register write: dst_addr=0x%llx len=%d", dst_addr, noc_at_len_be);
            TTSIM_VERIFY(!(dst_addr & 3), UndefinedBehavior, "multicast register write: misaligned dst_addr=0x%llx", dst_addr);
        }
        TTSIM_VERIFY((src_addr & 15) == (dst_addr & 15), UndefinedBehavior, "multicast: alignment of src_addr=0x%llx and dst_addr=0x%llx does not match",
            src_addr, dst_addr);

        uint32_t dst_start_x = dst_coordinate_start & 63;
        uint32_t dst_start_y = dst_coordinate_start >> 6;
        uint32_t dst_end_x = dst_coordinate & 63;
        uint32_t dst_end_y = dst_coordinate >> 6;
        // XXX This does not handle spans that wrap around (i.e. start > end). For NOC1, virtualization flips the
        // order of start and end, and then the span goes in the direction we support.
        if (noc_instance) {
            TTSIM_VERIFY(dst_start_x >= dst_end_x, UnsupportedFunctionality, "dst_start_x=%d dst_end_x=%d", dst_start_x, dst_end_x);
            TTSIM_VERIFY(dst_start_y >= dst_end_y, UnsupportedFunctionality, "dst_start_y=%d dst_end_y=%d", dst_start_y, dst_end_y);
            uint32_t x = dst_start_x, y = dst_start_y;
            dst_start_x = dst_end_x;
            dst_start_y = dst_end_y;
            dst_end_x = x;
            dst_end_y = y;
        } else {
            TTSIM_VERIFY(dst_start_x <= dst_end_x, UnsupportedFunctionality, "dst_start_x=%d dst_end_x=%d", dst_start_x, dst_end_x);
            TTSIM_VERIFY(dst_start_y <= dst_end_y, UnsupportedFunctionality, "dst_start_y=%d dst_end_y=%d", dst_start_y, dst_end_y);
        }
        for (uint32_t dst_y = dst_start_y; dst_y <= dst_end_y; dst_y++) {
            for (uint32_t dst_x = dst_start_x; dst_x <= dst_end_x; dst_x++) {
                if ((p_tile->base->router_cfg_1[noc_instance] & (1ull << dst_x)) ||
                    (p_tile->base->router_cfg_3[noc_instance] & (1ull << dst_y))) {
                    continue;
                }
                dst_coordinate = dst_x | (dst_y << 6);
                TileRef multicast_ref = coord_to_tile(dst_coordinate);
                char multicast_tile_type = multicast_ref.type;
                uint32_t multicast_tile_id = multicast_ref.id;
                TTSIM_VERIFY(multicast_tile_type == 'T', UnsupportedFunctionality, "multicast: multicast_tile_type=%c", multicast_tile_type);
                if ((multicast_tile_type == tile_type) && (multicast_tile_id == tile_id)) {
                    if (!extract32(noc_ctrl, 17, 1)) { // to source tile with BRCST_SRC_INCLUDE not set
                        continue;
                    }
                    noc_check_self_overlap(src_addr, dst_addr, noc_at_len_be);
                }
                tile_wr_bytes(dst_coordinate, dst_addr, &p_tile->sram[src_addr], noc_at_len_be);
                if (extract32(noc_ctrl, 4, 1)) { // nonposted
                    p_tile->niu_mst_wr_ack_received[noc_instance]++;
                    // NIU_MST_REQS_OUTSTANDING_ID is decremented once per response
                    p_tile->niu_mst_reqs_outstanding[noc_instance][txn_id]--;
                }
            }
        }
        if (extract32(noc_ctrl, 4, 1)) { // nonposted
            p_tile->niu_mst_nonposted_wr_req_sent[noc_instance]++;
            // NIU_MST_REQS_OUTSTANDING_ID is incremented once per request
            // This is the only transaction type that does not result in a net zero change in the counter
            p_tile->niu_mst_reqs_outstanding[noc_instance][txn_id]++;
        } else {
            p_tile->niu_mst_posted_wr_req_sent[noc_instance]++;
        }
    } else if (extract32(noc_ctrl, 0, 1)) { // atomic -- src is the remote tile, dst is the current tile
        // NOC_AT_WRAP(31) | NOC_AT_INS_INCR_GET, with bits 1:0 selecting the word within the 16B line
        TTSIM_VERIFY((noc_at_len_be & ~3u) == 0x107C, UnsupportedFunctionality, "atomic: noc_at_len_be=0x%x", noc_at_len_be);
        TTSIM_VERIFY(!(src_addr & 3), UndefinedBehavior, "atomic: misaligned src_addr=0x%llx", src_addr);
        // The increment lands on the word noc_at_len_be selects within the 16B line, the result is read from src_addr
        TTSIM_VERIFY((extract32(src_addr, 2, 2) == extract32(noc_at_len_be, 0, 2)), UnsupportedFunctionality,
            "atomic: src_addr=0x%llx noc_at_len_be=0x%x", src_addr, noc_at_len_be);
        TTSIM_VERIFY(!(dst_addr & 3), UndefinedBehavior, "atomic: misaligned dst_addr=0x%llx", dst_addr);

        TTSIM_VERIFY(dst_tile_type == tile_type, UnsupportedFunctionality, "atomic: dst_tile_type=%c", dst_tile_type);
        TTSIM_VERIFY(dst_tile_id == tile_id, UnsupportedFunctionality, "atomic: dst_tile_id=0x%x", dst_tile_id); // must be to current tile
        TTSIM_VERIFY(in_bounds(dst_addr, 4, p_tile->sram_size), UnsupportedFunctionality, "atomic: dst_addr=0x%llx", dst_addr);
        TTSIM_VERIFY((src_tile_type == 'T') || (src_tile_type == 'E'), UndefinedBehavior, "atomic: src_tile_type=%c", src_tile_type);

        uint32_t noc_at_data = p_tile->noc_at_data[noc_instance][cmd_buf];
        // A posted atomic gets no response, so its old value never comes back to dst_addr
        bool posted = !extract32(noc_ctrl, 4, 1);
        uint32_t old_data;
        tile_rd_bytes(src_coordinate, src_addr, &old_data, 4);
        uint32_t data = old_data + noc_at_data;
        tile_wr_bytes(src_coordinate, src_addr, &data, 4);
        if (!posted) {
            stl_le_p(&p_tile->sram[dst_addr], old_data);
        }

        if (extract32(noc_ctrl, 4, 1)) { // nonposted
            p_tile->niu_mst_atomic_resp_received[noc_instance]++;
        } else {
            p_tile->niu_mst_posted_atomic_sent[noc_instance]++;
        }
    } else if (extract32(noc_ctrl, 3, 1)) { // inline write -- src is the remote tile, dst is the current tile
        TTSIM_VERIFY((src_tile_type == 'T') || (src_tile_type == 'E'), UnsupportedFunctionality, "inline write: src_tile_type=%c", src_tile_type);
        TTSIM_VERIFY(dst_tile_type == tile_type, UnsupportedFunctionality, "inline write: dst_tile_type=%c", dst_tile_type);
        TTSIM_VERIFY(dst_tile_id == tile_id, UnsupportedFunctionality, "inline write: dst_tile_id=0x%x", dst_tile_id); // must be from current tile
        if (src_addr >= RISCV_LOCAL_MEM_BASE) { // inline data -> MMIO
            // noc_at_len_be is ignored for inline MMIO writes, and a 4B write is always performed
            TTSIM_VERIFY(!(src_addr & 3), UndefinedBehavior, "inline write: misaligned src_addr=0x%llx", src_addr);
        } else { // inline data -> L1
            TTSIM_VERIFY(noc_at_len_be, UnsupportedFunctionality, "inline write: noc_at_len_be=0x%x", noc_at_len_be);
            uint32_t shift = __builtin_ctz(noc_at_len_be);
            uint32_t be = noc_at_len_be >> shift;
            // Only support aligned 4B writes for now
            TTSIM_VERIFY(!(shift & 3) && (be == 15), UnsupportedFunctionality, "inline write: noc_at_len_be=0x%x", noc_at_len_be);
            TTSIM_VERIFY((src_addr & 15) == (shift & 15), UnsupportedFunctionality, "inline write: src_addr=0x%llx shift=%d", src_addr, shift);
            if (src_tile_type == 'T') {
                TTSIM_VERIFY(in_bounds(src_addr, 4, TENSIX_SRAM_SIZE), UnsupportedFunctionality, "inline write: src_addr=0x%llx", src_addr);
            } else {
                TTSIM_VERIFY(in_bounds(src_addr, 4, ETH_SRAM_SIZE), UnsupportedFunctionality, "inline write: src_addr=0x%llx", src_addr);
            }
        }
        uint32_t noc_at_data = p_tile->noc_at_data[noc_instance][cmd_buf];
        tile_wr_bytes(src_coordinate, src_addr, &noc_at_data, sizeof(noc_at_data));
        if (extract32(noc_ctrl, 4, 1)) { // nonposted
            p_tile->niu_mst_wr_ack_received[noc_instance]++;
            p_tile->niu_mst_nonposted_wr_req_sent[noc_instance]++;
        } else {
            p_tile->niu_mst_posted_wr_req_sent[noc_instance]++;
        }
    } else if (extract32(noc_ctrl, 1, 1)) { // write -- either L1 -> L1 or L1 -> DRAM, alignment is the same for both cases
        TTSIM_VERIFY((noc_at_len_be >= 1) && (noc_at_len_be <= NOC_MAX_PACKET_SIZE), UnsupportedFunctionality, "write: noc_at_len_be=%d", noc_at_len_be);
        TTSIM_VERIFY(src_tile_type == tile_type, UnsupportedFunctionality, "write: src_tile_type=%c", src_tile_type);
        TTSIM_VERIFY(src_tile_id == tile_id, UnsupportedFunctionality, "write: src_tile_id=0x%x", src_tile_id); // write must be from current tile
        TTSIM_VERIFY(in_bounds(src_addr, noc_at_len_be, p_tile->sram_size), UnsupportedFunctionality, "write: src_addr=0x%llx", src_addr);
        TTSIM_ASSERT((dst_tile_type == 'D') || (dst_tile_type == 'T') || (dst_tile_type == 'E') || (dst_tile_type == 'P') || (dst_tile_type == 'A'),
            "write: dst_tile_type=%c", dst_tile_type);
        TTSIM_VERIFY((src_addr & 15) == (dst_addr & 15), UndefinedBehavior, "write: alignment of src_addr=0x%llx and dst_addr=0x%llx does not match",
            src_addr, dst_addr);
        if ((dst_tile_type == tile_type) && (dst_tile_id == tile_id)) {
            noc_check_self_overlap(src_addr, dst_addr, noc_at_len_be);
        }
        tile_wr_bytes(dst_coordinate, dst_addr, &p_tile->sram[src_addr], noc_at_len_be);
        if (extract32(noc_ctrl, 4, 1)) { // nonposted
            p_tile->niu_mst_wr_ack_received[noc_instance]++;
            p_tile->niu_mst_nonposted_wr_req_sent[noc_instance]++;
        } else {
            p_tile->niu_mst_posted_wr_req_sent[noc_instance]++;
        }
    } else { // read
        TTSIM_VERIFY((noc_at_len_be >= 1) && (noc_at_len_be <= NOC_MAX_PACKET_SIZE), UnsupportedFunctionality, "read: noc_at_len_be=%d", noc_at_len_be);
        TTSIM_VERIFY(dst_tile_type == tile_type, UnsupportedFunctionality, "read: dst_tile_type=%c", dst_tile_type);
        TTSIM_VERIFY(dst_tile_id == tile_id, UnsupportedFunctionality, "read: dst_tile_id=0x%x", dst_tile_id); // read must be to current tile
        TTSIM_VERIFY(in_bounds(dst_addr, noc_at_len_be, p_tile->sram_size), UnsupportedFunctionality, "read: dst_addr=0x%llx", dst_addr);
        TTSIM_ASSERT((src_tile_type == 'D') || (src_tile_type == 'T') || (src_tile_type == 'E') || (src_tile_type == 'P') || (src_tile_type == 'A'),
            "read: src_tile_type=%c", src_tile_type);
        if (src_tile_type == 'D') { // DRAM -> L1
            TTSIM_VERIFY((src_addr & 31) == (dst_addr & 31), UndefinedBehavior, "read: alignment of src_addr=0x%llx and dst_addr=0x%llx does not match",
                src_addr, dst_addr);
        } else if ((src_addr >= RISCV_LOCAL_MEM_BASE) && (src_tile_type != 'P')) { // MMIO -> L1
            TTSIM_VERIFY((noc_at_len_be <= (4 - (dst_addr & 3))), UndefinedBehavior, "read: noc_at_len_be=%d crosses a 4B boundary", noc_at_len_be);
            TTSIM_VERIFY((src_addr & 3) == (dst_addr & 3), UndefinedBehavior, "read: misaligned src_addr=0x%llx or dst_addr=0x%llx", src_addr, dst_addr);
        } else if (src_tile_type != 'P') { // L1 -> L1
            TTSIM_VERIFY((src_addr & 15) == (dst_addr & 15), UndefinedBehavior, "read: alignment of src_addr=0x%llx and dst_addr=0x%llx does not match",
                src_addr, dst_addr);
            if ((src_tile_type == tile_type) && (src_tile_id == tile_id)) {
                noc_check_self_overlap(src_addr, dst_addr, noc_at_len_be);
            }
        }
        tile_rd_bytes(src_coordinate, src_addr, &p_tile->sram[dst_addr], noc_at_len_be);
        p_tile->niu_mst_rd_resp_received[noc_instance]++;
    }
}

static void noc_regs_wr32(char tile_type, uint32_t tile_id, uint32_t noc_instance, uint32_t offset, uint32_t data) {
    TTSIM_VERIFY(!(offset & 3), UndefinedBehavior, "misaligned offset=0x%x", offset);
    NocState *p_tile = get_noc(tile_type, tile_id);
    uint32_t cmd_buf = offset / 0x400;
    NOC_REGS_SWITCH(offset) {
        NOC_REGS_NOC_TARG_ADDR_LO_CASES()
            p_tile->noc_targ_addr_lo[noc_instance][cmd_buf] = data;
            break;
        NOC_REGS_NOC_TARG_ADDR_MID_CASES()
            TTSIM_VERIFY(!(data & ~NOC_REGS_NOC_TARG_ADDR_MID_WRITE_MASK), NonContractualBehavior,
                "noc_targ_addr_mid=0x%x: the NIU keeps only 0x%08x", data, NOC_REGS_NOC_TARG_ADDR_MID_WRITE_MASK);
            p_tile->noc_targ_addr_mid[noc_instance][cmd_buf] = data;
            break;
        NOC_REGS_NOC_RET_ADDR_LO_CASES()
            p_tile->noc_ret_addr_lo[noc_instance][cmd_buf] = data;
            break;
        NOC_REGS_NOC_RET_ADDR_MID_CASES()
            TTSIM_VERIFY(!(data & ~NOC_REGS_NOC_RET_ADDR_MID_WRITE_MASK), NonContractualBehavior,
                "noc_ret_addr_mid=0x%x: the NIU keeps only 0x%08x", data, NOC_REGS_NOC_RET_ADDR_MID_WRITE_MASK);
            p_tile->noc_ret_addr_mid[noc_instance][cmd_buf] = data;
            break;
        NOC_REGS_NOC_PACKET_TAG_CASES()
            // Only support having packet id set in the packet tag
            TTSIM_VERIFY(!(data & ~(0xF << 10)), UnsupportedFunctionality, "noc_packet_tag=0x%x", data);
            p_tile->noc_packet_tag[noc_instance][cmd_buf] = data;
            break;
        NOC_REGS_NOC_CTRL_CASES()
            p_tile->noc_ctrl[noc_instance][cmd_buf] = data;
            break;
        NOC_REGS_NOC_AT_LEN_BE_CASES()
            p_tile->noc_at_len_be[noc_instance][cmd_buf] = data;
            break;
        NOC_REGS_NOC_AT_DATA_CASES()
            p_tile->noc_at_data[noc_instance][cmd_buf] = data;
            break;
        NOC_REGS_NOC_CMD_CTRL_CASES()
            TTSIM_VERIFY(data == 1, UndefinedBehavior, "noc_cmd_ctrl[%d] data=0x%x", cmd_buf, data);
            if (tile_type == 'E') {
                eth_set_busy(&g_e_tiles[tile_id]);
            }
            noc_cmd_ctrl(tile_type, tile_id, noc_instance, cmd_buf);
            break;
        NOC_REGS_NOC_CLEAR_OUTSTANDING_REQ_CNT_CASES()
            // Only support clearing all the transaction ids
            TTSIM_VERIFY(data, UnsupportedFunctionality, "no-op mask: noc_clear_outstanding_req_cnt=0x%x", data);
            TTSIM_VERIFY(data == ((1 << NUM_NOC_TRANSACTION_IDS) - 1), UnsupportedFunctionality, "noc_clear_outstanding_req_cnt=0x%x", data);
            for (uint32_t i = 0; i < NUM_NOC_TRANSACTION_IDS; i++) {
                p_tile->niu_mst_reqs_outstanding[noc_instance][i] = 0;
            }
            break;
        NOC_REGS_NIU_CFG_0_CASES()
            p_tile->base->niu_cfg_0[noc_instance] = data;
            break;
        NOC_REGS_NOC_X_ID_TRANSLATE_TABLE_0_CASES()
        NOC_REGS_NOC_X_ID_TRANSLATE_TABLE_1_CASES()
        NOC_REGS_NOC_X_ID_TRANSLATE_TABLE_2_CASES()
        NOC_REGS_NOC_X_ID_TRANSLATE_TABLE_3_CASES()
            p_tile->base->noc_translation_x[noc_instance][(offset - NOC_REGS_NOC_X_ID_TRANSLATE_TABLE_0) / 4] = data;
            break;
        NOC_REGS_NOC_Y_ID_TRANSLATE_TABLE_0_CASES()
        NOC_REGS_NOC_Y_ID_TRANSLATE_TABLE_1_CASES()
        NOC_REGS_NOC_Y_ID_TRANSLATE_TABLE_2_CASES()
        NOC_REGS_NOC_Y_ID_TRANSLATE_TABLE_3_CASES()
            p_tile->base->noc_translation_y[noc_instance][(offset - NOC_REGS_NOC_Y_ID_TRANSLATE_TABLE_0) / 4] = data;
            break;
        NOC_REGS_NOC_ID_LOGICAL_CASES() p_tile->base->noc_id_logical[noc_instance] = data; break;
        NOC_REGS_ROUTER_CFG_0_CASES() p_tile->base->router_cfg_0[noc_instance] = data; break;
        NOC_REGS_ROUTER_CFG_1_CASES()
            TTSIM_VERIFY((data & NONTENSIX_COL_MASK) == NONTENSIX_COL_MASK, UndefinedBehavior, "router_cfg_1=0x%x", data); // cannot clear non-tensix cols
            p_tile->base->router_cfg_1[noc_instance] = data;
            break;
        NOC_REGS_ROUTER_CFG_2_CASES() p_tile->base->router_cfg_2[noc_instance] = data; break;
        NOC_REGS_ROUTER_CFG_3_CASES()
            TTSIM_VERIFY((data & NONTENSIX_ROW_MASK) == NONTENSIX_ROW_MASK, UndefinedBehavior, "router_cfg_3=0x%x", data); // cannot clear non-tensix rows
            p_tile->base->router_cfg_3[noc_instance] = data;
            break;
        default:
            TTSIM_ERROR(UnimplementedFunctionality, "offset=0x%x", offset);
    }
}

static uint32_t noc_overlay_rd32(char tile_type, uint32_t tile_id, uint32_t offset) {
    TTSIM_VERIFY(!(offset & 3), UndefinedBehavior, "misaligned offset=0x%x", offset);
    NocState *p_tile = get_noc(tile_type, tile_id);
    uint32_t stream = offset / 0x1000;
    TTSIM_VERIFY(stream < p_tile->streams, UndefinedBehavior, "stream=%d", stream);
    offset &= 0xFFF; // offset within stream
    switch (offset) {
        case NOC_OVERLAY_STREAM_REMOTE_SRC: return p_tile->overlay_stream_remote_src[stream];
        case NOC_OVERLAY_STREAM_REMOTE_DEST_BUF_START: return p_tile->overlay_stream_remote_dest_buf_start[stream];
        case NOC_OVERLAY_STREAM_REMOTE_DEST_BUF_SIZE: return p_tile->overlay_stream_remote_dest_buf_size[stream];
        case NOC_OVERLAY_STREAM_PERF_CONFIG:
            TTSIM_VERIFY(!stream, UnsupportedFunctionality, "perf_config: stream=%d", stream);
            return p_tile->overlay_stream_perf_config;
        case NOC_OVERLAY_STREAM_REMOTE_DEST_BUF_SPACE_AVAILABLE: return p_tile->overlay_stream_remote_dest_buf_space_available[stream];
        default: TTSIM_ERROR(UnimplementedFunctionality, "offset=0x%x", offset);
    }
}

static void noc_overlay_wr32(char tile_type, uint32_t tile_id, uint32_t offset, uint32_t data) {
    TTSIM_VERIFY(!(offset & 3), UndefinedBehavior, "misaligned offset=0x%x", offset);
    NocState *p_tile = get_noc(tile_type, tile_id);
    uint32_t stream = offset / 0x1000;
    TTSIM_VERIFY(stream < p_tile->streams, UndefinedBehavior, "stream=%d", stream);
    offset &= 0xFFF; // offset within stream
    switch (offset) {
        case NOC_OVERLAY_STREAM_REMOTE_SRC:
            TTSIM_VERIFY(data <= 0xFFFFFF, UnsupportedFunctionality, "stream_remote_src: data=0x%x", data);
            p_tile->overlay_stream_remote_src[stream] = data;
            break;
        case NOC_OVERLAY_STREAM_REMOTE_DEST_BUF_START:
            p_tile->overlay_stream_remote_dest_buf_start[stream] = data & 0x1FFFF;
            break;
        case NOC_OVERLAY_STREAM_REMOTE_DEST_BUF_SIZE:
            p_tile->overlay_stream_remote_dest_buf_size[stream] = data & 0x1FFFF;
            p_tile->overlay_stream_remote_dest_buf_space_available[stream] = data & 0x1FFFF;
            break;
        case NOC_OVERLAY_STREAM_REMOTE_DEST_BUF_SPACE_AVAILABLE_UPDATE:
            TTSIM_VERIFY(!(data & 0x3F), UnsupportedFunctionality, "stream_remote_dest_buf_space_available_update: data=0x%x", data);
            data = (p_tile->overlay_stream_remote_dest_buf_space_available[stream] + (data >> 6)) & 0x1FFFF;
            p_tile->overlay_stream_remote_dest_buf_space_available[stream] = data;
            break;
        case NOC_OVERLAY_STREAM_PERF_CONFIG:
            TTSIM_VERIFY(!stream, UnsupportedFunctionality, "perf_config: stream=%d", stream);
            TTSIM_VERIFY(!(data & 0xFFFFFFFE), UnsupportedFunctionality, "perf_config: data=0x%x", data);
            p_tile->overlay_stream_perf_config = data;
            break;
        default:
            TTSIM_ERROR(UnimplementedFunctionality, "offset=0x%x", offset);
    }
}

static inline uint32_t trisc_pipe(uint32_t riscv_id) {
    _Static_assert(RV32_ID_TRISC1 == RV32_ID_TRISC0 + 1, "TRISC IDs must be consecutive");
    _Static_assert(RV32_ID_TRISC2 == RV32_ID_TRISC0 + 2, "TRISC IDs must be consecutive");
    // Every caller's window is unmapped for the other RISCs and the NoC, where a load may never return
    TTSIM_VERIFY((riscv_id >= RV32_ID_TRISC0) && (riscv_id <= RV32_ID_TRISC2), UndefinedBehavior, "riscv_id=%d", riscv_id);
    return riscv_id - RV32_ID_TRISC0;
}

static void tensix_mop_cfg_wr32(uint32_t tile_id, uint32_t riscv_id, uint32_t offset, uint32_t data) {
    TensixTile *p_tile = &g_t_tiles[tile_id];
    uint32_t pipe = trisc_pipe(riscv_id);
    TTSIM_ASSERT(!(offset & 3), "misaligned offset=0x%x", offset);
    TENSIX_MOP_CFG_SWITCH(offset) {
        TENSIX_MOP_CFG_LOOP_CASES()
            // Not checked: on the hardware a store while one of this thread's MOPs is queued or expanding changes the
            // instructions that MOP has still to emit, and the loop counts of a MOP taken after it; ttsim copies the
            // configuration as it takes each MOP. Software waits on MOP sync first and uses that load's result: a later
            // store can pass a load whose result nothing uses
            p_tile->tensix[0].mop_cfg[pipe][TENSIX_MOP_CFG_LOOP_INDEX(offset)] = data;
            break;
        default:
            TTSIM_ERROR(UndefinedBehavior, "offset=0x%x", offset); // unmapped past the LOOP words
    }
}

static uint32_t tensix_regfile_rd32(uint32_t tile_id, uint32_t riscv_id, uint32_t offset) {
    TensixTile *p_tile = &g_t_tiles[tile_id];
    // BRISC's window holds all three threads' GPRs, thread t's at offset 0x100 * t. Nothing orders the read against a
    // Tensix instruction still in flight that writes the GPR: it returns the old value or the new one. Offsets 0x400
    // and up alias the offset with bits 11:10 clear (NonContractualBehavior); a slot with no thread hangs BRISC.
    if (riscv_id == RV32_ID_BRISC) {
        TTSIM_VERIFY((offset & 0x3FF) < 0x300, UndefinedBehavior, "offset=0x%x", offset);
        TTSIM_VERIFY(offset < 0x400, UnsupportedFunctionality, "BRISC GPR alias, offset=0x%x", offset);
        riscv_id = RV32_ID_TRISC0 + (offset >> 8);
        offset &= 0xFF;
    } else {
        // A TRISC's window holds its own thread's GPRs; offsets 0x100 and up alias the offset with bits 11:8 clear
        // (NonContractualBehavior)
        TTSIM_VERIFY(offset < 0x100, UnsupportedFunctionality, "TRISC GPR alias, offset=0x%x", offset);
    }
    uint32_t pipe = trisc_pipe(riscv_id);
    TTSIM_ASSERT(!(offset & 3), "misaligned offset=0x%x", offset);
    TENSIX_REGFILE_SWITCH(offset) {
        TENSIX_REGFILE_GPR_CASES()
            return p_tile->tensix[0].dma_regs[pipe][TENSIX_REGFILE_GPR_INDEX(offset)];
        default:
            TTSIM_ERROR(UndefinedBehavior, "offset=0x%x", offset);
    }
}

static void tensix_regfile_wr32(uint32_t tile_id, uint32_t riscv_id, uint32_t offset, uint32_t data) {
    TensixTile *p_tile = &g_t_tiles[tile_id];
    // BRISC's window also holds threads 1 and 2's GPRs (address bits 9:8 pick the thread); its writes there are legal,
    // not modeled. Offsets 0x400 and up alias as for reads.
    if (riscv_id == RV32_ID_BRISC) {
        TTSIM_VERIFY((offset & 0x3FF) < 0x300, UndefinedBehavior, "offset=0x%x", offset);
        TTSIM_VERIFY(offset < 0x400, UnsupportedFunctionality, "BRISC GPR alias, offset=0x%x", offset);
        TTSIM_VERIFY(offset < 0x100, UnsupportedFunctionality, "BRISC write to thread %d GPRs, offset=0x%x", offset >> 8,
            offset);
    } else {
        TTSIM_VERIFY(offset < 0x100, UnsupportedFunctionality, "TRISC GPR alias, offset=0x%x", offset);
    }
    riscv_id = (riscv_id == RV32_ID_BRISC) ? RV32_ID_TRISC0 : riscv_id;
    uint32_t pipe = trisc_pipe(riscv_id);
    TTSIM_ASSERT(!(offset & 3), "misaligned offset=0x%x", offset);
    TENSIX_REGFILE_SWITCH(offset) {
        TENSIX_REGFILE_GPR_CASES()
            p_tile->tensix[0].dma_regs[pipe][TENSIX_REGFILE_GPR_INDEX(offset)] = data;
            break;
        default:
            TTSIM_ERROR(UndefinedBehavior, "offset=0x%x", offset);
    }
}

// The store stalls while the thread cannot accept another instruction, as a TTI does
static bool tensix_inst_wr32(uint32_t tile_id, uint32_t riscv_id, uint32_t pipe_aperture, uint32_t offset,
                                           uint32_t data) {
    TTSIM_VERIFY(!offset, UnsupportedFunctionality, "offset=0x%x", offset);
    TensixTile *p_tile = &g_t_tiles[tile_id];
    if (riscv_id == RV32_ID_BRISC) {
        if (!tensix_can_push_inst(&p_tile->tensix[0], pipe_aperture, true)) {
            return false;
        }
        tensix_push_inst(&p_tile->tensix[0], pipe_aperture, data, true); // bypasses MOP expander
        return true;
    }
    TTSIM_VERIFY(!pipe_aperture, UnsupportedFunctionality, "TENSIX_INST%d aperture only mapped for brisc", pipe_aperture);
    uint32_t pipe = trisc_pipe(riscv_id);
    if (!tensix_can_push_inst(&p_tile->tensix[0], pipe, false)) {
        return false;
    }
    tensix_push_inst(&p_tile->tensix[0], pipe, data, false);
    return true;
}

static MmioRead tensix_pc_buf_rd32(uint32_t tile_id, uint32_t riscv_id, uint32_t offset) {
    TTSIM_VERIFY(riscv_id != RV32_ID_BRISC, UnimplementedFunctionality, "BRISC side of the PC buffer");
    uint32_t pipe = trisc_pipe(riscv_id);
    TensixTile *p_tile = &g_t_tiles[tile_id];
    TTSIM_ASSERT(!(offset & 3), "misaligned offset=0x%x", offset);
    TENSIX_PC_BUF_SWITCH(offset) {
        TENSIX_PC_BUF_PC_CASES()
            // Retrying the read changes nothing, so stop stepping the core, unless it was put into reset earlier in
            // this clock
            if ((p_tile->rv32_cores_active >> riscv_id) & 1) {
                p_tile->rv32_cores_active &= ~(1 << riscv_id);
                p_tile->rv32_cores_parked |= 1 << riscv_id;
            }
            return (MmioRead){false, 0}; // stall until a PC is pushed, i.e. forever, as pushes are unimplemented
        TENSIX_PC_BUF_TENSIX_SYNC_CASES()
            // Not checked: while this load waits, the hardware still takes the RISC's next load from the PC buffer.
            // A semaphore load then ends this one at once, before the thread is idle, with the semaphore's value, and
            // gets this load's answer later; another done-check load hangs the RISC. A PC buffer load within two
            // (Wormhole) or six (Blackhole) instructions after this one gets there, unless one of those instructions
            // uses this load's value
            if (!tensix_thread_idle(&p_tile->tensix[0], pipe)) {
                return (MmioRead){false, 0}; // stall until previously issued Tensix instructions from this thread have finished
            }
            // An idle thread's STALLWAIT on its own units has been released, though a SEMWAIT may still be latched
            // Not checked: one whose condition on shared state (C8..C12) is never met holds the thread forever, where
            // a SEMWAIT after this load replaces it unless that STALLWAIT's block mask has B1
            if (!p_tile->tensix[0].wait_sems[pipe]) {
                p_tile->tensix[0].wait_block[pipe] = 0;
            }
            return (MmioRead){true, 0};
        TENSIX_PC_BUF_MOP_SYNC_CASES()
            return (MmioRead){tensix_mop_expander_idle(&p_tile->tensix[0], pipe), 0}; // stall until done expanding MOPs
        TENSIX_PC_BUF_SEMAPHORE_CASES() {
            // Not checked: a semaphore load right after another one, with no instruction between them, can be lost and
            // hang the TRISC (on Blackhole always, otherwise at three of the four positions of the pair in a 16-byte
            // block)
            uint32_t sem_index = TENSIX_PC_BUF_SEMAPHORE_INDEX(offset);
            TTSIM_ASSERT(sem_index < ARRAY_SIZE(p_tile->tensix[0].sem));
            return (MmioRead){true, p_tile->tensix[0].sem[sem_index]};
        }
        default: TTSIM_ERROR(UnimplementedFunctionality, "offset=0x%x", offset);
    }
}

static bool tensix_pc_buf_wr32(uint32_t tile_id, uint32_t riscv_id, uint32_t offset, uint32_t data) {
    TTSIM_VERIFY(riscv_id != RV32_ID_BRISC, UnimplementedFunctionality, "BRISC side of the PC buffer");
    trisc_pipe(riscv_id);
    TensixTile *p_tile = &g_t_tiles[tile_id];
    TTSIM_ASSERT(!(offset & 3), "misaligned offset=0x%x", offset);
    TENSIX_PC_BUF_SWITCH(offset) {
        TENSIX_PC_BUF_TENSIX_SYNC_CASES() break;
        TENSIX_PC_BUF_MOP_SYNC_CASES() break;
        TENSIX_PC_BUF_SEMAPHORE_CASES() {
            uint32_t sem_index = TENSIX_PC_BUF_SEMAPHORE_INDEX(offset);
            TTSIM_ASSERT(sem_index < ARRAY_SIZE(p_tile->tensix[0].sem));
            TensixState *p_tensix = &p_tile->tensix[0];
            if (data == 1) {
                TTSIM_VERIFY(p_tensix->sem[sem_index], NonContractualBehavior, "sem%d underflow", sem_index);
                p_tensix->sem[sem_index]--;
            } else {
                TTSIM_VERIFY(!data, UnsupportedFunctionality, "sem%d: data=0x%x", sem_index, data);
                TTSIM_VERIFY(p_tensix->sem[sem_index] < p_tensix->sem_max[sem_index], NonContractualBehavior,
                    "sem%d overflow: sem=%d sem_max=%d", sem_index, p_tensix->sem[sem_index], p_tensix->sem_max[sem_index]);
                p_tensix->sem[sem_index]++;
            }
            break;
        }
        default: TTSIM_ERROR(UnimplementedFunctionality, "offset=0x%x", offset);
    }
    return true;
}

// XXX only provides one message per writer and reader, where the hardware queues them in a pool per writer; SW that
// queues a second message for a reader before the first is read stalls here where the hardware would not
// XXX we don't implement the query whether the mailbox has data in it
static TensixState *tensix_mailbox_party(uint32_t tile_id, uint32_t riscv_id) {
    TTSIM_VERIFY(riscv_id < 4, UndefinedBehavior, "riscv_id=%d", riscv_id); // note that NCRISC cannot use the mailboxes
    return &g_t_tiles[tile_id].tensix[0];
}

static MmioRead tensix_mailbox_rd32(uint32_t tile_id, uint32_t riscv_id, uint32_t instance, uint32_t offset) {
    TTSIM_VERIFY(!offset, UnsupportedFunctionality, "offset=0x%x", offset);
    TensixState *p_tensix = tensix_mailbox_party(tile_id, riscv_id);
    uint32_t reader = riscv_id;
    // The hardware forgets a read waiting at a writer held in soft reset, and the reader hangs
    TTSIM_VERIFY(p_tensix->mailbox_has_data[instance][reader] || ttsim_rv32_get_core_active('T', tile_id, instance),
        NonContractualBehavior, "mailbox %u to %u: read while the writer is in soft reset", instance, reader);
    if (!p_tensix->mailbox_has_data[instance][reader]) {
        return (MmioRead){false, 0};
    }
    p_tensix->mailbox_has_data[instance][reader] = false;
    return (MmioRead){true, p_tensix->mailbox_data[instance][reader]};
}

static bool tensix_mailbox_wr32(uint32_t tile_id, uint32_t riscv_id, uint32_t instance, uint32_t offset, uint32_t data) {
    TTSIM_VERIFY(!offset, UnsupportedFunctionality, "offset=0x%x", offset);
    TensixState *p_tensix = tensix_mailbox_party(tile_id, riscv_id);
    uint32_t writer = riscv_id;
    if (p_tensix->mailbox_has_data[writer][instance]) {
        return false;
    }
    p_tensix->mailbox_has_data[writer][instance] = true;
    p_tensix->mailbox_data[writer][instance] = data;
    return true;
}

static uint32_t eth_txq_regs_rd32(uint32_t tile_id, uint32_t offset) {
    TTSIM_VERIFY(!(offset & 3), UndefinedBehavior, "misaligned offset=0x%x", offset);
    EthTile *p_tile = &g_e_tiles[tile_id];
    uint32_t queue_id = offset / 0x1000;
    offset &= 0xFFF;
    TTSIM_VERIFY(queue_id < ETH_NUM_TX_RX_QUEUES, UndefinedBehavior, "queue_id=%d", queue_id);
    switch (offset) {
        case ETH_TXQ_CONTROL: return p_tile->eth_txq_control[queue_id];
        case ETH_TXQ_CMD: return p_tile->eth_txq_cmd[queue_id];
        default: TTSIM_ERROR(UnimplementedFunctionality, "offset=0x%x", offset);
    }
}

static void eth_txq_regs_wr32(uint32_t tile_id, uint32_t offset, uint32_t data) {
    TTSIM_VERIFY(!(offset & 3), UndefinedBehavior, "misaligned offset=0x%x", offset);
    EthTile *p_tile = &g_e_tiles[tile_id];
    uint32_t queue_id = offset / 0x1000;
    offset &= 0xFFF;
    TTSIM_VERIFY(queue_id < ETH_NUM_TX_RX_QUEUES, UndefinedBehavior, "queue_id=%d", queue_id);
    switch (offset) {
        case ETH_TXQ_CMD:
            eth_set_busy(p_tile);
            TTSIM_ASSERT(!p_tile->eth_txq_cmd[queue_id], "eth_txq_cmd=0x%x", p_tile->eth_txq_cmd[queue_id]);
            TTSIM_VERIFY(p_tile->erisc_mac_0 == 0x30000001, UnsupportedFunctionality, "ERISC_MAC_0=0x%x", p_tile->erisc_mac_0);
            TTSIM_VERIFY(p_tile->erisc_mac_1 == 7, UnsupportedFunctionality, "ERISC_MAC_1=0x%x", p_tile->erisc_mac_1);
            if (data == 2) {
                uint32_t start_addr = p_tile->eth_txq_transfer_start_addr[queue_id];
                uint32_t size_bytes = p_tile->eth_txq_transfer_size_bytes[queue_id];
                uint32_t dest_addr = p_tile->eth_txq_dest_addr[queue_id];
                TTSIM_VERIFY(!(start_addr & 15), UndefinedBehavior, "eth_txq_transfer_start_addr=0x%x", start_addr);
                TTSIM_VERIFY(!(size_bytes & 15), UndefinedBehavior, "eth_txq_transfer_size_bytes=0x%x", size_bytes);
                TTSIM_VERIFY(!(dest_addr & 15), UndefinedBehavior, "eth_txq_dest_addr=0x%x", dest_addr);
                TTSIM_ERROR(UnimplementedFunctionality, "single chip has no Ethernet peer");
            } else if (data == 4) {
                TTSIM_VERIFY(queue_id != 1, UnimplementedFunctionality, "queue_id=%d", queue_id);
                TTSIM_VERIFY(!(p_tile->eth_txq_dest_addr[queue_id] & 3), UndefinedBehavior, "eth_txq_dest_addr=0x%x", p_tile->eth_txq_dest_addr[queue_id]);
                TTSIM_ERROR(UnimplementedFunctionality, "single chip has no Ethernet peer");
            } else {
                TTSIM_ERROR(UnsupportedFunctionality, "eth_txq_cmd=0x%x", data);
            }
            break;
        case ETH_TXQ_TRANSFER_START_ADDR:
            p_tile->eth_txq_transfer_start_addr[queue_id] = data;
            break;
        case ETH_TXQ_TRANSFER_SIZE_BYTES:
            p_tile->eth_txq_transfer_size_bytes[queue_id] = data;
            break;
        case ETH_TXQ_DEST_ADDR:
            p_tile->eth_txq_dest_addr[queue_id] = data;
            break;
        case ETH_TXQ_REMOTE_REG_DATA:
            p_tile->eth_txq_remote_reg_data[queue_id] = data;
            break;
        case ETH_TXQ_DATA_PACKET_ACCEPT_AHEAD:
            break;
        default:
            TTSIM_ERROR(UnimplementedFunctionality, "offset=0x%x", offset);
    }
}

static uint32_t eth_rxq_regs_rd32(uint32_t tile_id, uint32_t offset) {
    TTSIM_VERIFY(!(offset & 3), UndefinedBehavior, "misaligned offset=0x%x", offset);
    EthTile *p_tile = &g_e_tiles[tile_id];
    uint32_t queue_id = offset / 0x1000;
    offset &= 0xFFF;
    TTSIM_VERIFY(queue_id < ETH_NUM_TX_RX_QUEUES, UndefinedBehavior, "queue_id=%d", queue_id);
    switch (offset) {
        case ETH_RXQ_CONTROL: return p_tile->eth_rxq_control[queue_id];
        default: TTSIM_ERROR(UnimplementedFunctionality, "offset=0x%x", offset);
    }
}

static void eth_rxq_regs_wr32(uint32_t tile_id, uint32_t offset, uint32_t data) {
    TTSIM_VERIFY(!(offset & 3), UndefinedBehavior, "misaligned offset=0x%x", offset);
    EthTile *p_tile = &g_e_tiles[tile_id];
    uint32_t queue_id = offset / 0x1000;
    offset &= 0xFFF;
    TTSIM_VERIFY(queue_id < ETH_NUM_TX_RX_QUEUES, UndefinedBehavior, "queue_id=%d", queue_id);
    switch (offset) {
        case ETH_RXQ_CONTROL:
            TTSIM_VERIFY(data == 2, UnsupportedFunctionality, "eth_rxq_control=0x%x", data);
            p_tile->eth_rxq_control[queue_id] = data;
            break;
        default:
            TTSIM_ERROR(UnimplementedFunctionality, "offset=0x%x", offset);
    }
}

static uint32_t eth_ctrl_regs_rd32(uint32_t tile_id, uint32_t offset) {
    TTSIM_VERIFY(!(offset & 3), UndefinedBehavior, "misaligned offset=0x%x", offset);
    EthTile *p_tile = &g_e_tiles[tile_id];
    switch (offset) {
        case ETH_CTRL_REGS_ERISC_IRAM_LOAD: return p_tile->erisc_iram_load;
        case ETH_CTRL_REGS_IERISC_RESET_PC: return p_tile->ierisc_reset_pc;
        default: TTSIM_ERROR(UnimplementedFunctionality, "offset=0x%x", offset);
    }
}

static void eth_ctrl_regs_wr32(uint32_t tile_id, uint32_t offset, uint32_t data) {
    TTSIM_VERIFY(!(offset & 3), UndefinedBehavior, "misaligned offset=0x%x", offset);
    EthTile *p_tile = &g_e_tiles[tile_id];
    switch (offset) {
        case ETH_CTRL_REGS_ERISC_IRAM_LOAD:
            TTSIM_VERIFY(p_tile->erisc_mac_0 == 0x30000000, UnsupportedFunctionality, "ERISC_MAC_0=0x%x", p_tile->erisc_mac_0);
            TTSIM_VERIFY(p_tile->erisc_mac_1 == 6, UnsupportedFunctionality, "ERISC_MAC_1=0x%x", p_tile->erisc_mac_1);
            p_tile->erisc_iram_load = data; // Last bit gets set, then unset after copy is complete
            TTSIM_VERIFY(data*16 + RV32_IRAM_SIZE <= sizeof(p_tile->sram), UnsupportedFunctionality, "invalid data=0x%x", data);
            memcpy(p_tile->erisc_iram, &p_tile->sram[data * 16], RV32_IRAM_SIZE);
            break;
        case ETH_CTRL_REGS_IERISC_RESET_PC: p_tile->ierisc_reset_pc = data; break;
        default:
            TTSIM_ERROR(UnimplementedFunctionality, "offset=0x%x", offset);
    }
}

static void eth_mac_regs_wr32(uint32_t tile_id, uint32_t offset, uint32_t data) {
    TTSIM_VERIFY(!(offset & 3), UndefinedBehavior, "misaligned offset=0x%x", offset);
    EthTile *p_tile = &g_e_tiles[tile_id];
    switch (offset) {
        case ETH_MAC_REGS_ERISC_MAC_0:
            TTSIM_VERIFY((data == 0x30000000) || (data == 0x30000001), UnsupportedFunctionality, "ERISC_MAC_0=0x%x", data);
            p_tile->erisc_mac_0 = data;
            break;
        case ETH_MAC_REGS_ERISC_MAC_1:
            TTSIM_VERIFY((data == 6) || (data == 7), UnsupportedFunctionality, "ERISC_MAC_1=0x%x", data);
            p_tile->erisc_mac_1 = data;
            break;
        default:
            TTSIM_ERROR(UnimplementedFunctionality, "offset=0x%x", offset);
    }
}

static MmioRead t_tile_mmio_rd32(uint32_t tile_id, uint32_t riscv_id, uint64_t addr) {
    switch (addr) {
        case RISCV_TDMA_REGS_BASE ... RISCV_TDMA_REGS_LIMIT:
            return (MmioRead){true, riscv_tdma_regs_rd32(tile_id, addr - RISCV_TDMA_REGS_BASE)};
        case RISCV_DEBUG_REGS_BASE ... RISCV_DEBUG_REGS_LIMIT:
            return (MmioRead){true, riscv_debug_regs_rd32('T', tile_id, 0, addr - RISCV_DEBUG_REGS_BASE)};
        case NOC0_REGS_BASE ... NOC0_REGS_LIMIT:
            return (MmioRead){true, noc_regs_rd32('T', tile_id, 0, addr - NOC0_REGS_BASE)};
        case NOC1_REGS_BASE ... NOC1_REGS_LIMIT:
            return (MmioRead){true, noc_regs_rd32('T', tile_id, 1, addr - NOC1_REGS_BASE)};
        case NOC_OVERLAY_BASE ... NOC_OVERLAY_LIMIT:
            return (MmioRead){true, noc_overlay_rd32('T', tile_id, addr - NOC_OVERLAY_BASE)};
        case TENSIX_REGFILE_BASE ... TENSIX_REGFILE_LIMIT:
            return (MmioRead){true, tensix_regfile_rd32(tile_id, riscv_id, addr - TENSIX_REGFILE_BASE)};
        case TENSIX_PC_BUF_BASE ... TENSIX_PC_BUF_LIMIT:
            return tensix_pc_buf_rd32(tile_id, riscv_id, addr - TENSIX_PC_BUF_BASE);
        case TENSIX_MAILBOX0_BASE ... TENSIX_MAILBOX0_LIMIT:
            return tensix_mailbox_rd32(tile_id, riscv_id, 0, addr - TENSIX_MAILBOX0_BASE);
        case TENSIX_MAILBOX1_BASE ... TENSIX_MAILBOX1_LIMIT:
            return tensix_mailbox_rd32(tile_id, riscv_id, 1, addr - TENSIX_MAILBOX1_BASE);
        case TENSIX_MAILBOX2_BASE ... TENSIX_MAILBOX2_LIMIT:
            return tensix_mailbox_rd32(tile_id, riscv_id, 2, addr - TENSIX_MAILBOX2_BASE);
        case TENSIX_MAILBOX3_BASE ... TENSIX_MAILBOX3_LIMIT:
            return tensix_mailbox_rd32(tile_id, riscv_id, 3, addr - TENSIX_MAILBOX3_BASE);
        case TENSIX_CFG_BASE ... TENSIX_CFG_LIMIT:
            TTSIM_VERIFY(riscv_id < 4, UndefinedBehavior, "riscv_id=%d", riscv_id); // unmapped for NCRISC and the NoC on WH/BH
            return (MmioRead){true, tensix_cfg_rd32(&g_t_tiles[tile_id].tensix[0], 0, addr - TENSIX_CFG_BASE)};
        default:
            TTSIM_ERROR(UnimplementedFunctionality, "addr=0x%llx", addr);
    }
}

static MmioRead t_tile_mmio_rd64(uint32_t tile_id, uint32_t riscv_id, uint64_t addr) {
    switch (addr) {
        default:
            TTSIM_ERROR(UnimplementedFunctionality, "addr=0x%llx", addr);
    }
}

static bool t_tile_mmio_wr32(uint32_t tile_id, uint32_t riscv_id, uint64_t addr, uint32_t data) {
    switch (addr) {
        case RISCV_TDMA_REGS_BASE ... RISCV_TDMA_REGS_LIMIT:
            riscv_tdma_regs_wr32(tile_id, addr - RISCV_TDMA_REGS_BASE, data);
            return true;
        case RISCV_DEBUG_REGS_BASE ... RISCV_DEBUG_REGS_LIMIT:
            return riscv_debug_regs_wr32(tile_id, 0, addr - RISCV_DEBUG_REGS_BASE, data);
        case NOC0_REGS_BASE ... NOC0_REGS_LIMIT:
            noc_regs_wr32('T', tile_id, 0, addr - NOC0_REGS_BASE, data);
            return true;
        case NOC1_REGS_BASE ... NOC1_REGS_LIMIT:
            noc_regs_wr32('T', tile_id, 1, addr - NOC1_REGS_BASE, data);
            return true;
        case NOC_OVERLAY_BASE ... NOC_OVERLAY_LIMIT:
            noc_overlay_wr32('T', tile_id, addr - NOC_OVERLAY_BASE, data);
            return true;
        case TENSIX_MOP_CFG_BASE ... TENSIX_MOP_CFG_LIMIT:
            tensix_mop_cfg_wr32(tile_id, riscv_id, addr - TENSIX_MOP_CFG_BASE, data);
            return true;
        case TENSIX_REGFILE_BASE ... TENSIX_REGFILE_LIMIT:
            tensix_regfile_wr32(tile_id, riscv_id, addr - TENSIX_REGFILE_BASE, data);
            return true;
        case TENSIX_INST_BASE ... TENSIX_INST_LIMIT:
            return tensix_inst_wr32(tile_id, riscv_id, 0, addr - TENSIX_INST_BASE, data);
        case TENSIX_INST1_BASE ... TENSIX_INST1_LIMIT:
            return tensix_inst_wr32(tile_id, riscv_id, 1, addr - TENSIX_INST1_BASE, data);
        case TENSIX_INST2_BASE ... TENSIX_INST2_LIMIT:
            return tensix_inst_wr32(tile_id, riscv_id, 2, addr - TENSIX_INST2_BASE, data);
        case TENSIX_PC_BUF_BASE ... TENSIX_PC_BUF_LIMIT:
            return tensix_pc_buf_wr32(tile_id, riscv_id, addr - TENSIX_PC_BUF_BASE, data);
        case TENSIX_MAILBOX0_BASE ... TENSIX_MAILBOX0_LIMIT:
            return tensix_mailbox_wr32(tile_id, riscv_id, 0, addr - TENSIX_MAILBOX0_BASE, data);
        case TENSIX_MAILBOX1_BASE ... TENSIX_MAILBOX1_LIMIT:
            return tensix_mailbox_wr32(tile_id, riscv_id, 1, addr - TENSIX_MAILBOX1_BASE, data);
        case TENSIX_MAILBOX2_BASE ... TENSIX_MAILBOX2_LIMIT:
            return tensix_mailbox_wr32(tile_id, riscv_id, 2, addr - TENSIX_MAILBOX2_BASE, data);
        case TENSIX_MAILBOX3_BASE ... TENSIX_MAILBOX3_LIMIT:
            return tensix_mailbox_wr32(tile_id, riscv_id, 3, addr - TENSIX_MAILBOX3_BASE, data);
        case TENSIX_CFG_BASE ... TENSIX_CFG_LIMIT: {
            TTSIM_VERIFY(riscv_id < 4, UndefinedBehavior, "riscv_id=%d", riscv_id); // unmapped for NCRISC and the NoC on WH/BH
            tensix_cfg_wr32(&g_t_tiles[tile_id].tensix[0], 0, addr - TENSIX_CFG_BASE, data);
            return true;
        }
        default:
            TTSIM_ERROR(UnimplementedFunctionality, "addr=0x%llx", addr);
    }
}

static bool t_tile_mmio_wr64(uint32_t tile_id, uint32_t riscv_id, uint64_t addr, uint64_t data) {
    switch (addr) {
        default:
            TTSIM_ERROR(UnimplementedFunctionality, "addr=0x%llx", addr);
    }
}

static uint32_t e_tile_mmio_rd32(uint32_t tile_id, uint64_t addr) {
    switch (addr) {
        case RISCV_DEBUG_REGS_BASE ... RISCV_DEBUG_REGS_LIMIT:
            return riscv_debug_regs_rd32('E', tile_id, 0, addr - RISCV_DEBUG_REGS_BASE);
        case NOC0_REGS_BASE ... NOC0_REGS_LIMIT:
            return noc_regs_rd32('E', tile_id, 0, addr - NOC0_REGS_BASE);
        case NOC1_REGS_BASE ... NOC1_REGS_LIMIT:
            return noc_regs_rd32('E', tile_id, 1, addr - NOC1_REGS_BASE);
        case NOC_OVERLAY_BASE ... NOC_OVERLAY_LIMIT:
            return noc_overlay_rd32('E', tile_id, addr - NOC_OVERLAY_BASE);
        case ETH_RXQ_BASE ... ETH_RXQ_LIMIT:
            return eth_rxq_regs_rd32(tile_id, addr - ETH_RXQ_BASE);
        case ETH_TXQ_BASE ... ETH_TXQ_LIMIT:
            return eth_txq_regs_rd32(tile_id, addr - ETH_TXQ_BASE);
        case ETH_CTRL_REGS_BASE ... ETH_CTRL_REGS_LIMIT:
            return eth_ctrl_regs_rd32(tile_id, addr - ETH_CTRL_REGS_BASE);
        default: TTSIM_ERROR(UnimplementedFunctionality, "addr=0x%llx", addr);
    }
}

static bool e_tile_mmio_wr32(uint32_t tile_id, uint64_t addr, uint32_t data) {
    EthTile *p_tile = &g_e_tiles[tile_id];
    switch (addr) {
        case 0xFFB12FF0: // ETH_FW_SIM_ERROR_ADDR (must match fw/eth/eth_fw.c)
            TTSIM_ERROR(UndefinedBehavior, "eth base fw reported error code %u on eth tile %u", data, tile_id);
        case RISCV_DEBUG_REGS_BASE + RISCV_DEBUG_REGS_SOFT_RESET_0:
            data &= ~(0x80047000); // ignored bits written by UMD
            TTSIM_VERIFY((data & ~0x800) == 0, UnsupportedFunctionality, "soft reset 0x%x", data);
            if (data == 0x800) { // Put core into reset
                ttsim_rv32_set_core_active('E', tile_id, 0, false);
            } else if (!ttsim_rv32_get_core_active('E', tile_id, 0)) { // Take core out of reset
                p_tile->rv32[0].pc = p_tile->ierisc_reset_pc;
                rv32_reset_caches(&p_tile->rv32[0]);
                ttsim_rv32_set_core_active('E', tile_id, 0, true);
            }
            p_tile->soft_reset_0 = data;
            return true;
        case NOC0_REGS_BASE ... NOC0_REGS_LIMIT:
            noc_regs_wr32('E', tile_id, 0, addr - NOC0_REGS_BASE, data);
            return true;
        case NOC1_REGS_BASE ... NOC1_REGS_LIMIT:
            noc_regs_wr32('E', tile_id, 1, addr - NOC1_REGS_BASE, data);
            return true;
        case NOC_OVERLAY_BASE ... NOC_OVERLAY_LIMIT:
            noc_overlay_wr32('E', tile_id, addr - NOC_OVERLAY_BASE, data);
            return true;
        case ETH_TXQ_BASE ... ETH_TXQ_LIMIT:
            eth_txq_regs_wr32(tile_id, addr - ETH_TXQ_BASE, data);
            return true;
        case ETH_RXQ_BASE ... ETH_RXQ_LIMIT:
            eth_rxq_regs_wr32(tile_id, addr - ETH_RXQ_BASE, data);
            return true;
        case ETH_CTRL_REGS_BASE ... ETH_CTRL_REGS_LIMIT:
            eth_ctrl_regs_wr32(tile_id, addr - ETH_CTRL_REGS_BASE, data);
            return true;
        case ETH_MAC_REGS_BASE ... ETH_MAC_REGS_LIMIT:
            eth_mac_regs_wr32(tile_id, addr - ETH_MAC_REGS_BASE, data);
            return true;
        default: TTSIM_ERROR(UnimplementedFunctionality, "addr=0x%llx", addr);
    }
}

MmioRead tile_mmio_rd32(char tile_type, uint32_t tile_id, uint32_t riscv_id, uint64_t addr) {
    if (tile_type == 'T') {
        return t_tile_mmio_rd32(tile_id, riscv_id, addr);
    } else if (tile_type == 'E') {
        return (MmioRead){true, e_tile_mmio_rd32(tile_id, addr)};
    } else {
        TTSIM_UNREACHABLE("tile_type=%c", tile_type);
    }
}

MmioRead tile_mmio_rd64(char tile_type, uint32_t tile_id, uint32_t riscv_id, uint64_t addr) {
    if (tile_type == 'T') {
        return t_tile_mmio_rd64(tile_id, riscv_id, addr);
    } else {
        TTSIM_UNREACHABLE("tile_type=%c", tile_type);
    }
}

bool tile_mmio_wr32(char tile_type, uint32_t tile_id, uint32_t riscv_id, uint64_t addr, uint32_t data) {
    if (tile_type == 'T') {
        return t_tile_mmio_wr32(tile_id, riscv_id, addr, data);
    } else if (tile_type == 'E') {
        return e_tile_mmio_wr32(tile_id, addr, data);
    } else {
        TTSIM_UNREACHABLE("tile_type=%c", tile_type);
    }
}

bool tile_mmio_wr64(char tile_type, uint32_t tile_id, uint32_t riscv_id, uint64_t addr, uint64_t data) {
    if (tile_type == 'T') {
        return t_tile_mmio_wr64(tile_id, riscv_id, addr, data);
    } else {
        TTSIM_UNREACHABLE("tile_type=%c", tile_type);
    }
}

static uint64_t translate_pci_dma_addr(uint64_t addr, uint32_t size) {
    TTSIM_VERIFY(size, UndefinedBehavior, "size=%d", size);
    const uint64_t WINDOW_SIZE = 0xFFFE0000ull;
    TTSIM_VERIFY(addr >= PCIE_HOST_WINDOW_BASE, UnimplementedFunctionality, "addr=0x%llx size=%d", addr, size);
    uint64_t offset = addr - PCIE_HOST_WINDOW_BASE;
    TTSIM_VERIFY(in_bounds(offset, size, WINDOW_SIZE), UnimplementedFunctionality, "addr=0x%llx size=%d", addr, size);
    bool matched = false;
    uint64_t translated = 0;
    for (size_t i = 0; i < 16; i++) {
        const IatuRegion r = g_p_tile.iatu_outbound[i];
        if (!(r.ctrl_2 & IATU_REGION_ENABLE)) {
            continue;
        }
        uint64_t base = ((uint64_t)r.upper_base << 32) | r.lower_base;
        uint64_t limit = ((uint64_t)r.upper_base << 32) | r.lower_limit;
        if ((offset >= base) && (offset + size - 1 <= limit)) {
            TTSIM_VERIFY(!matched, UndefinedBehavior,
                "bar2: outbound iATU offset=0x%llx size=%u matches multiple enabled regions", offset, size);
            uint64_t target = ((uint64_t)r.upper_target << 32) | r.lower_target;
            TTSIM_VERIFY(limit - base <= UINT64_MAX - target, UndefinedBehavior,
                "bar2: outbound iATU target overrun");
            translated = target + (offset - base);
            matched = true;
        }
    }
    // Only explicitly programmed regions can target guest physical memory.
    TTSIM_VERIFY(matched, UnsupportedFunctionality, "outbound iATU offset=0x%llx size=%u matches no enabled region", offset, size);
    return translated;
}

#define ARC_MISC_CNTL_IRQ0 (1u << 16)

static uint32_t arc_reset_unit_rd32(uint32_t offset) {
    TTSIM_ASSERT(!(offset & 3));
    RESET_UNIT_SWITCH(offset) {
        RESET_UNIT_SCRATCH_CASES()
            TTSIM_VERIFY(RESET_UNIT_SCRATCH_INDEX(offset) != 1, UndefinedBehavior, "scratch 1 is reserved");
            return g_a_tile.reset_unit_scratch[RESET_UNIT_SCRATCH_INDEX(offset)];
        RESET_UNIT_ARC_MISC_CNTL_CASES()
            return g_a_tile.arc_misc_cntl;
        RESET_UNIT_NOC_NODEID_X_0_CASES()
            return ARC_CSM_BASE + ARC_TELEMETRY_TABLE_CSM_OFFSET;
        RESET_UNIT_NOC_NODEID_Y_0_CASES()
            return ARC_CSM_BASE + ARC_TELEMETRY_VALUES_CSM_OFFSET;
        RESET_UNIT_ARC_MSG_QCB_PTR_CASES()
            return ARC_CSM_BASE + ARC_QCB;
        default:
            TTSIM_ERROR(UnimplementedFunctionality, "offset=0x%x", offset);
    }
}

static uint32_t arc_harvesting_mask(uint32_t chip_id) {
    const uint8_t LOGICAL_TO_ARC_BIT[] = {1, 3, 5, 7, 9, 8, 6, 4, 2, 0};
    uint32_t logical_mask = logical_harvesting_mask(chip_id);
    uint32_t arc_mask = 0;
    for (uint32_t row = 0; row < ARRAY_SIZE(LOGICAL_TO_ARC_BIT); row++) {
        if (logical_mask & (1u << row)) {
            arc_mask |= 1u << LOGICAL_TO_ARC_BIT[row];
        }
    }
    return arc_mask;
}

static bool arc_service_message(uint8_t code, uint32_t arg, uint32_t *resp) {
    switch (code) {
        case 0x2C: // GET_SMBUS_TELEMETRY_ADDR
            *resp = ARC_SMBUS_TELEMETRY_CSM_OFFSET;
            break;
        case 0x34: // GET_AICLK
            *resp = AICLK_MHZ;
            break;
        case 0x57: // ARC_GET_HARVESTING
            *resp = arc_harvesting_mask(g_current_chip_id);
            break;
        case 0x58: // SET_ETH_DRAM_TRAINED_STATUS
            *resp = 1; // report DRAM training complete
            break;
        case 0x90: // TEST
            *resp = arg + 1;
            break;
        case 0xC0: // POWER_SETTING (queue)
        case 0x11: // NOP
        case 0x21: // POWER_SETTING
        case 0x51: // PCIE_INDEX
        case 0x52: // ARC_GO_BUSY
        case 0x53: // ARC_GO_SHORT_IDLE
        case 0x54: // ARC_GO_LONG_IDLE
        case 0x56: // TRIGGER_RESET
        case 0xA0: // ASIC_STATE0
        case 0xA3: // ASIC_STATE3
        case 0xB6: // PCIE_RETRAIN (WH) / TOGGLE_GDDR_RESET (BH)
        case 0xB7: // CURR_DATE
        case 0xBC: // UPDATE_M3_AUTO_RESET_TIMEOUT
        case 0xBA: // DEASSERT_RISCV_RESET
        case 0xC1: // SET_WDT_TIMEOUT
            break; // does not modify modeled subsystems
        default:
            return false;
    }
    return true;
}

// The producer/consumer positions include a wrap bit. A full response
// queue leaves the corresponding request in place until the next IRQ.
static void arc_service_queue(void) {
    uint8_t *queue = &g_a_tile.csm[ARC_QUEUE];
    uint8_t *requests = queue + ARC_QUEUE_HEADER;
    uint8_t *responses = requests + ARC_MSG_COUNT * ARC_MSG_SIZE;
    uint32_t req_write = ldl_le_p(queue);
    uint32_t rsp_read = ldl_le_p(queue + 4);
    uint32_t req_read = ldl_le_p(queue + 16);
    uint32_t rsp_write = ldl_le_p(queue + 20);
    unsigned period = 2 * ARC_MSG_COUNT;

    if ((req_write | rsp_read | req_read | rsp_write) >= period ||
        (req_write - req_read) % period > ARC_MSG_COUNT) {
        return;
    }
    while (req_read != req_write && (rsp_write - rsp_read) % period < ARC_MSG_COUNT) {
        const uint8_t *request = requests + (req_read % ARC_MSG_COUNT) * ARC_MSG_SIZE;
        uint8_t *response = responses + (rsp_write % ARC_MSG_COUNT) * ARC_MSG_SIZE;
        uint32_t value = 0;
        bool ok = arc_service_message(request[0], ldl_le_p(request + 4), &value);
        memset(response, 0, ARC_MSG_SIZE);
        stl_le_p(response, ok ? 0 : 0xff);
        stl_le_p(response + 4, value);
        req_read = (req_read + 1) % period;
        rsp_write = (rsp_write + 1) % period;
    }
    stl_le_p(queue + 16, req_read);
    stl_le_p(queue + 20, rsp_write);
}

static void arc_reset_unit_wr32(uint32_t offset, uint32_t value) {
    TTSIM_ASSERT(!(offset & 3));
    RESET_UNIT_SWITCH(offset) {
        RESET_UNIT_SCRATCH_CASES()
            TTSIM_VERIFY(RESET_UNIT_SCRATCH_INDEX(offset) != 1, UndefinedBehavior, "scratch 1 is reserved");
            g_a_tile.reset_unit_scratch[RESET_UNIT_SCRATCH_INDEX(offset)] = value;
            break;
        RESET_UNIT_ARC_MISC_CNTL_CASES()
            g_a_tile.arc_misc_cntl = value;
            if (value & ARC_MISC_CNTL_IRQ0) {
                uint32_t msg = g_a_tile.reset_unit_scratch[5];
                if ((msg & 0xff00) == 0xaa00) {
                    uint32_t *args = &g_a_tile.reset_unit_scratch[3];
                    bool ok = arc_service_message(msg, *args, args);
                    g_a_tile.reset_unit_scratch[5] = ok ? msg & 0xff : UINT32_MAX;
                }
                arc_service_queue();
                g_a_tile.arc_misc_cntl &= ~ARC_MISC_CNTL_IRQ0;
            }
            break;
        default:
            TTSIM_ERROR(UnimplementedFunctionality, "offset=0x%x", offset);
    }
}

static uint32_t arc_apb_rd32(uint32_t apb_offset) {
    switch (apb_offset) {
        case ARC_APB_RESET_UNIT_BASE ... ARC_APB_RESET_UNIT_LIMIT:
            return arc_reset_unit_rd32(apb_offset - ARC_APB_RESET_UNIT_BASE);
        case ARC_APB_NIU0_BASE ... ARC_APB_NIU0_LIMIT:
            return base_noc_regs_rd32(&g_a_tile.base, 'A', 0, 0, apb_offset - ARC_APB_NIU0_BASE);
        case ARC_APB_NIU1_BASE ... ARC_APB_NIU1_LIMIT:
            return base_noc_regs_rd32(&g_a_tile.base, 'A', 0, 1, apb_offset - ARC_APB_NIU1_BASE);
        default:
            TTSIM_ERROR(UnimplementedFunctionality, "offset=0x%x", apb_offset);
    }
}

static void arc_apb_wr32(uint32_t apb_offset, uint32_t value) {
    switch (apb_offset) {
        case ARC_APB_RESET_UNIT_BASE ... ARC_APB_RESET_UNIT_LIMIT:
            arc_reset_unit_wr32(apb_offset - ARC_APB_RESET_UNIT_BASE, value);
            break;
        default:
            TTSIM_ERROR(UnimplementedFunctionality, "offset=0x%x", apb_offset);
    }
}

static void arc_tile_rd_bytes(uint64_t addr, void *p, uint32_t size) {
    switch (addr) {
        case ARC_NOC_NIU0_BASE ... ARC_NOC_NIU0_LIMIT:
            TTSIM_VERIFY((size == 4) && !(addr & 3), UndefinedBehavior, "arc_niu: addr=0x%llx size=%d", addr, size);
            stl_le_p(p, base_noc_regs_rd32(&g_a_tile.base, 'A', 0, 0, (uint32_t)(addr - ARC_NOC_NIU0_BASE)));
            return;
        case ARC_NOC_NIU1_BASE ... ARC_NOC_NIU1_LIMIT:
            TTSIM_VERIFY((size == 4) && !(addr & 3), UndefinedBehavior, "arc_niu: addr=0x%llx size=%d", addr, size);
            stl_le_p(p, base_noc_regs_rd32(&g_a_tile.base, 'A', 0, 1, (uint32_t)(addr - ARC_NOC_NIU1_BASE)));
            return;
    }
    TTSIM_VERIFY((addr >= ARC_NOC_XBAR_BASE) && (addr <= ARC_NOC_XBAR_LIMIT), UnimplementedFunctionality,
        "arc: addr=0x%llx size=%d", addr, size);
    uint64_t offset = addr - ARC_NOC_XBAR_BASE;
    switch (offset) {
        case ARC_CSM_BASE ... ARC_CSM_LIMIT: {
            uint32_t csm_offset = offset - ARC_CSM_BASE;
            TTSIM_VERIFY((uint64_t)csm_offset + (uint64_t)size <= ARC_CSM_SIZE, UndefinedBehavior,
                "arc_csm overrun: offset=0x%x size=%d", csm_offset, size);
            memcpy(p, &g_a_tile.csm[csm_offset], size);
            break;
        }
        case ARC_APB_BASE ... ARC_APB_LIMIT: {
            uint32_t apb_offset = offset - ARC_APB_BASE;
            TTSIM_VERIFY((size == 4) && !(apb_offset & 3), UndefinedBehavior,
                "arc_apb: offset=0x%x size=%d", apb_offset, size);
            stl_le_p(p, arc_apb_rd32(apb_offset));
            break;
        }
        default:
            TTSIM_ERROR(UnimplementedFunctionality, "arc: offset=0x%llx size=%d", offset, size);
    }
}

static void arc_tile_wr_bytes(uint64_t addr, const void *p, uint32_t size) {
    TTSIM_VERIFY((addr >= ARC_NOC_XBAR_BASE) && in_bounds(addr, size, ARC_NOC_XBAR_LIMIT + 1),
        UnimplementedFunctionality, "arc: addr=0x%llx size=%d", addr, size);
    uint64_t offset = addr - ARC_NOC_XBAR_BASE;
    switch (offset) {
        case ARC_CSM_BASE ... ARC_CSM_LIMIT: {
            uint32_t csm_offset = offset - ARC_CSM_BASE;
            TTSIM_VERIFY((uint64_t)csm_offset + (uint64_t)size <= ARC_CSM_SIZE, UndefinedBehavior,
                "arc_csm overrun: offset=0x%x size=%d", csm_offset, size);
            memcpy(&g_a_tile.csm[csm_offset], p, size);
            break;
        }
        case ARC_APB_BASE ... ARC_APB_LIMIT: {
            uint32_t apb_offset = offset - ARC_APB_BASE;
            TTSIM_VERIFY((size == 4) && !(apb_offset & 3), UndefinedBehavior,
                "arc_apb: offset=0x%x size=%d", apb_offset, size);
            arc_apb_wr32(apb_offset, ldl_le_p(p));
            break;
        }
        default:
            TTSIM_ERROR(UnimplementedFunctionality, "arc: offset=0x%llx size=%d", offset, size);
    }
}

// A transfer within one tile can pass a pointer into the same L1 (noc_check_self_overlap admits identical ranges only),
// hence memmove for the L1 copies.
void tile_rd_bytes(uint32_t coord, uint64_t addr, void *p, uint32_t size) {
    TileRef ref = coord_to_tile(coord);
    char tile_type = ref.type;
    uint32_t tile_id = ref.id;
    if (tile_type == 'D') {
        if ((addr >= DRAM_APB_BASE) && (addr <= DRAM_APB_LIMIT)) {
            uint32_t apb_offset = addr - DRAM_APB_BASE;
            TTSIM_VERIFY((size == 4) && !(apb_offset & 3), UndefinedBehavior, "dram apb offset=0x%x, size=%d", apb_offset, size);
            TTSIM_VERIFY((apb_offset >= DRAM_APB_NIU_BASE) && (apb_offset <= DRAM_APB_NIU_LIMIT),
                UnimplementedFunctionality, "dram apb offset=0x%x", apb_offset);
            uint32_t niu_offset = apb_offset % 0x8000;
            uint32_t noc_instance = (apb_offset / 0x8000) % 2;
            TTSIM_VERIFY(niu_offset == NOC_REGS_NOC_NODE_ID, UnimplementedFunctionality, "dram apb niu offset=0x%x", niu_offset);
            stl_le_p(p, noc_node_id(noc_instance, coord));
            return;
        }
        TTSIM_VERIFY(in_bounds(addr, size, DRAM_CHANNEL_SIZE), UndefinedBehavior, "DRAM read overrun");
        memcpy(p, &g_dram[tile_id].p_mem[addr], size);
    } else if (tile_type == 'E') {
        if (addr < ETH_SRAM_SIZE) {
            TTSIM_VERIFY(in_bounds(addr, size, ETH_SRAM_SIZE), UndefinedBehavior, "ETH read overrun");
            memmove(p, &g_e_tiles[tile_id].sram[addr], size);
            return;
        }
        TTSIM_VERIFY(size == 4, UnimplementedFunctionality, "tile=%c%d addr=0x%llx size=%d", tile_type, tile_id, addr, size);
        stl_le_p(p, e_tile_mmio_rd32(tile_id, addr));
    } else if (tile_type == 'T') {
        if (addr < sizeof(g_t_tiles[tile_id].sram)) {
            TTSIM_VERIFY(in_bounds(addr, size, sizeof(g_t_tiles[tile_id].sram)), UndefinedBehavior, "access past end of tensix_sram");
            memmove(p, &g_t_tiles[tile_id].sram[addr], size);
            return;
        }
        if (size == 4) {
            MmioRead result = t_tile_mmio_rd32(tile_id, 0xFFFFFFFF, addr); // no riscv_id in this path
            TTSIM_VERIFY(result.done, UnimplementedFunctionality, "t_tile_mmio_rd32 failed: addr=0x%llx", addr);
            stl_le_p(p, result.data);
        } else {
            TTSIM_VERIFY(size == 8, UnsupportedFunctionality, "tile=%c%d addr=0x%llx size=%d", tile_type, tile_id, addr, size);
            MmioRead result = t_tile_mmio_rd64(tile_id, 0xFFFFFFFF, addr); // no riscv_id in this path
            TTSIM_ASSERT(result.done, "t_tile_mmio_rd64 failed: addr=0x%llx", addr);
            stq_le_p(p, result.data);
        }
    } else if (tile_type == 'P') {
        TTSIM_ASSERT(!tile_id, "tile=%c%d", tile_type, tile_id);
        if ((g_a_tile.reset_unit_scratch[6] & RESET_UNIT_SCRATCH_PCIE_DBI) && (addr >= PCIE_HOST_WINDOW_BASE)) {
            TTSIM_VERIFY((size == 4) && !(addr & 3), UndefinedBehavior, "pcie_dbi: addr=0x%llx size=%d", addr, size);
            stl_le_p(p, pcie_dbi_rd32(addr - PCIE_HOST_WINDOW_BASE));
            return;
        }
        libttsim_pci_dma_mem_rd_bytes(translate_pci_dma_addr(addr, size), p, size);
    } else if (tile_type == 'A') {
        TTSIM_ASSERT(!tile_id, "tile=%c%d", tile_type, tile_id);
        arc_tile_rd_bytes(addr, p, size);
    } else {
        TTSIM_UNREACHABLE("tile_type=%c", tile_type);
    }
}

void tile_wr_bytes(uint32_t coord, uint64_t addr, const void *p, uint32_t size) {
    TileRef ref = coord_to_tile(coord);
    char tile_type = ref.type;
    uint32_t tile_id = ref.id;
    if (tile_type == 'D') {
        TTSIM_VERIFY(in_bounds(addr, size, DRAM_CHANNEL_SIZE), UndefinedBehavior, "DRAM write overrun");
        memcpy(&g_dram[tile_id].p_mem[addr], p, size);
    } else if (tile_type == 'E') {
        if (addr < ETH_SRAM_SIZE) {
            TTSIM_VERIFY(in_bounds(addr, size, ETH_SRAM_SIZE), UndefinedBehavior, "ETH write overrun");
            // Base FW switches to user code when LAUNCH_ERISC_APP_FLAG is set
            // This is the active erisc case
            if (addr == 0x9004) {
                TTSIM_VERIFY(size == 4, UnsupportedFunctionality, "LAUNCH_ERISC_APP_FLAG size=0x%x", size);
                uint32_t data = ldl_le_p(p);
                uint32_t old_data = ldl_le_p(&g_e_tiles[tile_id].sram[addr]);
                if ((data == 1) && (old_data != 1)) { // Start active erisc core
                    g_e_tiles[tile_id].rv32[0].pc = 0x9040; // FIRMWARE_BASE
                    g_e_tiles[tile_id].rv32[0].x_regs[1] = g_e_tiles[tile_id].ierisc_reset_pc;
                    g_e_tiles[tile_id].rv32[0].x_regs[2] = RISCV_LOCAL_MEM_LIMIT + 1; // sp: the top of local memory
                    ttsim_rv32_set_core_active('E', tile_id, 0, true);
                } else if ((data == 0) && (old_data == 1)) { // Stop active erisc core
                    ttsim_rv32_set_core_active('E', tile_id, 0, false);
                }
            }
            eth_set_busy(&g_e_tiles[tile_id]);
            memmove(&g_e_tiles[tile_id].sram[addr], p, size);
            return;
        }
        TTSIM_VERIFY(size == 4, UnimplementedFunctionality, "tile=%c%d addr=0x%llx size=%d", tile_type, tile_id, addr, size);
        bool done = e_tile_mmio_wr32(tile_id, addr, ldl_le_p(p));
        TTSIM_ASSERT(done, "e_tile_mmio_wr32 failed: addr=0x%llx", addr);
    } else if (tile_type == 'T') {
        if (addr < sizeof(g_t_tiles[tile_id].sram)) {
            TTSIM_VERIFY(in_bounds(addr, size, sizeof(g_t_tiles[tile_id].sram)), UndefinedBehavior, "access past end of tensix_sram");
            memmove(&g_t_tiles[tile_id].sram[addr], p, size);
            return;
        }
        if (size == 4) {
            bool done = t_tile_mmio_wr32(tile_id, 0xFFFFFFFF, addr, ldl_le_p(p)); // no riscv_id in this path
            TTSIM_VERIFY(done, UnimplementedFunctionality, "t_tile_mmio_wr32 failed: addr=0x%llx", addr);
        } else {
            TTSIM_VERIFY(size == 8, UnsupportedFunctionality, "tile=%c%d addr=0x%llx size=%d", tile_type, tile_id, addr, size);
            bool done = t_tile_mmio_wr64(tile_id, 0xFFFFFFFF, addr, ldq_le_p(p)); // no riscv_id in this path
            TTSIM_ASSERT(done, "t_tile_mmio_wr64 failed: addr=0x%llx", addr);
        }
    } else if (tile_type == 'P') {
        TTSIM_ASSERT(!tile_id, "tile=%c%d", tile_type, tile_id);
        if ((g_a_tile.reset_unit_scratch[7] & RESET_UNIT_SCRATCH_PCIE_DBI) && (addr >= PCIE_HOST_WINDOW_BASE)) {
            TTSIM_VERIFY((size == 4) && !(addr & 3), UndefinedBehavior, "pcie_dbi: addr=0x%llx size=%d", addr, size);
            pcie_dbi_wr32(addr - PCIE_HOST_WINDOW_BASE, ldl_le_p(p));
            return;
        }
        libttsim_pci_dma_mem_wr_bytes(translate_pci_dma_addr(addr, size), p, size);
    } else if (tile_type == 'A') {
        TTSIM_ASSERT(!tile_id, "tile=%c%d", tile_type, tile_id);
        arc_tile_wr_bytes(addr, p, size);
    } else {
        TTSIM_UNREACHABLE("tile_type=%c", tile_type);
    }
}
