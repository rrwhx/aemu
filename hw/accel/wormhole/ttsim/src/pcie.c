// SPDX-FileCopyrightText: (c) 2025-2026 Tenstorrent USA, Inc.
// SPDX-License-Identifier: Apache-2.0
// AEMU changes: GNU C11 port. bound synchronous DMA work and prevent wrapping either address.

// Host-visible PCIe endpoint of the currently-selected chip: config space and the BAR0/BAR2/BAR4
// windows (TLBs, iATU, DMA engines).
#include "sim.h"
#include "pcie.h"
#include "aemu/accelerator.h"
#include "aemu/wormhole.h"

// WH BAR4 is mapped to the top 32MB of BAR0
#define BAR4_SOC_OFFSET (AEMU_WH_BAR0_SIZE - AEMU_WH_BAR4_SIZE)

#define ARC_BAR0_CSM_BASE 0x1FE80000
#define ARC_BAR0_CSM_LIMIT 0x1FEFFFFF
#define ARC_BAR0_APB_BASE 0x1FF00000
#define ARC_BAR0_APB_LIMIT 0x1FFFFFFF
#define ARC_COORD (0 | (10 << 6))
#define IATU_BASE 0x1200ull
#define IATU_LIMIT 0x31FFull
#define IATU_SUPPORTED_INBOUND_CTRL_2 0xC8000400u
#define IATU_SUPPORTED_INBOUND_TARGET 0x1E000000ull
#define IATU_OUTBOUND_WINDOW_LIMIT 0xFFFDFFFFu

#define DMA_BUFFER_SIZE (4u * 1024)

static void verify_iatu_region_write(uint32_t offset, uint32_t value) {
    uint32_t slot = offset / 0x100;
    TTSIM_ASSERT(slot < 32, "bar2: iATU offset=0x%x", offset);
    bool inbound = slot & 1;
    uint32_t region = slot >> 1;
    uint32_t reg = offset % 0x100;
    if (!inbound) {
        const IatuRegion r = g_p_tile.iatu_outbound[region];
        if (r.ctrl_2 & IATU_REGION_ENABLE) {
            uint64_t base = ((uint64_t)r.upper_base << 32) | r.lower_base;
            uint64_t limit = ((uint64_t)r.upper_base << 32) | r.lower_limit;
            TTSIM_VERIFY(base <= limit, UndefinedBehavior,
                "bar2: outbound iATU region=%u base=0x%llx > limit=0x%llx", region, base, limit);
            TTSIM_VERIFY(limit <= IATU_OUTBOUND_WINDOW_LIMIT, UndefinedBehavior,
                "bar2: outbound iATU region=%u limit=0x%llx outside window", region, limit);
        }
        return;
    }
    // verify that configuration aligns with simulator's hard-coded inbound iatu
    TTSIM_VERIFY(region == 1, UnsupportedFunctionality, "bar2: inbound iATU region=%d", region);
    switch (reg) {
        case 0x00:
            TTSIM_VERIFY(value == 0, UnsupportedFunctionality, "bar2: iATU ctrl_1=0x%x", value);
            return;
        case 0x04:
            TTSIM_VERIFY(!(value & IATU_REGION_ENABLE) || (value == IATU_SUPPORTED_INBOUND_CTRL_2),
                UnsupportedFunctionality, "bar2: inbound iATU ctrl_2=0x%x", value);
            return;
        case 0x14:
            TTSIM_VERIFY(value == (uint32_t)IATU_SUPPORTED_INBOUND_TARGET, UnsupportedFunctionality,
                "bar2: inbound iATU lower_target=0x%x", value);
            return;
        case 0x18:
            TTSIM_VERIFY(value == (uint32_t)(IATU_SUPPORTED_INBOUND_TARGET >> 32), UnsupportedFunctionality,
                "bar2: inbound iATU upper_target=0x%x", value);
            return;
        default:
            TTSIM_ERROR(UnsupportedFunctionality, "bar2: iATU reg offset=0x%x", reg);
    }
}

static uint32_t *iatu_reg_field(uint32_t offset) {
    uint32_t slot = offset / 0x100;
    TTSIM_ASSERT(slot < 32, "bar2: iATU offset=0x%x", offset);
    uint32_t reg = offset % 0x100;
    IatuRegion *r = (slot & 1) ? &g_p_tile.iatu_inbound[slot >> 1] : &g_p_tile.iatu_outbound[slot >> 1];
    switch (reg) {
        case 0x00: return &r->ctrl_1;
        case 0x04: return &r->ctrl_2;
        case 0x08: return &r->lower_base;
        case 0x0C: return &r->upper_base;
        case 0x10: return &r->lower_limit;
        case 0x14: return &r->lower_target;
        case 0x18: return &r->upper_target;
        default: TTSIM_ERROR(UnimplementedFunctionality, "bar2: iATU reg offset=0x%x", reg);
    }
}

void pcie_init(void) {
    PcieTile *p_tile = &g_p_tile;
    p_tile->pci_cfg_bar0_lo = (uint32_t)AEMU_WH_BAR0 | 0xC;
    p_tile->pci_cfg_bar0_hi = AEMU_WH_BAR0 >> 32;
    p_tile->pci_cfg_bar2_lo = AEMU_WH_BAR2;
    p_tile->pci_cfg_bar4_lo = (uint32_t)AEMU_WH_BAR4 | 0xC;
    p_tile->pci_cfg_bar4_hi = AEMU_WH_BAR4 >> 32;
    p_tile->pci_cfg_command_status = 0x2;
    p_tile->pci_cfg_interrupt_line_pin = 0xFF;
}

uint32_t pcie_config_rd32(uint32_t offset) {
    switch (offset) {
        case 0x0: return AEMU_WORMHOLE_ID; // vendor ID, device ID
        case 0x04: return g_p_tile.pci_cfg_command_status;
        case 0x08: return (AEMU_WH_PCI_CLASS << 8) | AEMU_WH_PCI_REVISION;  // class code, subclass, prog-if, revision ID
        case 0x0C: return g_p_tile.pci_cfg_cache_latency_header;
        case 0x10: return g_p_tile.pci_cfg_bar0_lo;
        case 0x14: return g_p_tile.pci_cfg_bar0_hi;
        case 0x18: return g_p_tile.pci_cfg_bar2_lo;
        case 0x1C: return g_p_tile.pci_cfg_bar2_hi;
        case 0x20: return g_p_tile.pci_cfg_bar4_lo;
        case 0x24: return g_p_tile.pci_cfg_bar4_hi;
        case 0x28: return 0; // cardbus CIS pointer (none)
        case 0x2C: return 0; // subsystem vendor/device (non-Galaxy)
        case 0x30: return 0; // expansion ROM pointer (none)
        case 0x34: return 0; // capabilities pointer (none)
        case 0x38: return 0; // reserved
        case 0x3C: return g_p_tile.pci_cfg_interrupt_line_pin;
        default: TTSIM_ERROR(UnimplementedFunctionality, "offset=0x%x", offset);
    }
}

void pcie_config_wr32(uint32_t offset, uint32_t data) {
    PcieTile *p_tile = &g_p_tile;
    uint32_t *p_reg;
    uint32_t write_mask;
    switch (offset) {
        case 0x04: p_reg = &p_tile->pci_cfg_command_status; write_mask = 0xFFFF; break;
        case 0x0C: p_reg = &p_tile->pci_cfg_cache_latency_header; write_mask = 0xFFFF; break;
        case 0x10: p_reg = &p_tile->pci_cfg_bar0_lo; write_mask = (uint32_t)(~((uint64_t)AEMU_WH_BAR0_SIZE - 1)); break;
        case 0x14: p_reg = &p_tile->pci_cfg_bar0_hi; write_mask = (uint32_t)(~(((uint64_t)AEMU_WH_BAR0_SIZE - 1) >> 32)); break;
        case 0x18: p_reg = &p_tile->pci_cfg_bar2_lo; write_mask = (uint32_t)(~((uint64_t)AEMU_WH_BAR2_SIZE - 1)); break;
        case 0x1C: return; // BAR3 is unimplemented
        case 0x20: p_reg = &p_tile->pci_cfg_bar4_lo; write_mask = (uint32_t)(~((uint64_t)AEMU_WH_BAR4_SIZE - 1)); break;
        case 0x24: p_reg = &p_tile->pci_cfg_bar4_hi; write_mask = (uint32_t)(~(((uint64_t)AEMU_WH_BAR4_SIZE - 1) >> 32)); break;
        case 0x30: return; // expansion ROM is write-ignore
        case 0x3C: p_reg = &p_tile->pci_cfg_interrupt_line_pin; write_mask = 0xFF; break;
        default: TTSIM_ERROR(UnimplementedFunctionality, "offset=0x%x", offset);
    }
    *p_reg = (*p_reg & ~write_mask) | (data & write_mask);
}

typedef struct TlbTarget {
    uint32_t coord;
    uint32_t coord_start;
    uint64_t addr;
    bool mcast;
} TlbTarget;

static TlbTarget tlb_translate(uint32_t offset, uint32_t size) {
    uint32_t tlb_index, window_bits;
    if (offset < 0x9C00000) {
        tlb_index = offset / 0x100000;
        window_bits = 20; // 1 MiB TLBs (indices 0-155)
    } else if (offset < 0xB000000) {
        tlb_index = ((offset - 0x9C00000) / 0x200000) + 156;
        window_bits = 21; // 2 MiB TLBs (indices 156-165)
    } else {
        tlb_index = ((offset - 0xB000000) / 0x1000000) + 166;
        window_bits = 24; // 16 MiB TLBs (indices 166-185)
    }
    uint32_t window_mask = (1 << window_bits) - 1;
    offset &= window_mask;
    uint32_t n_addr_bits = 36 - window_bits; // number of local_offset bits in TLB config
    TTSIM_VERIFY(tlb_index < ARRAY_SIZE(g_p_tile.tlb_cfg), UnsupportedFunctionality, "tlb_index=%d", tlb_index); // a DMA device address
    TTSIM_VERIFY(offset + size - 1 <= window_mask, UnsupportedFunctionality, "TLB region overrun: offset=0x%x size=%d", offset, size);
    uint64_t tlb_cfg = g_p_tile.tlb_cfg[tlb_index];
    uint64_t addr_bits = tlb_cfg & ((1ull << n_addr_bits) - 1);
    uint64_t addr = (addr_bits << window_bits) | offset;
    tlb_cfg >>= n_addr_bits; // after this shift, bit positions correspond directly to the spec's "first bit" column relative to N
    TTSIM_VERIFY(!(tlb_cfg & ~(uint64_t)0x2EFFFFFF), UnsupportedFunctionality, "tlb_cfg=0x%llx", tlb_cfg);
    uint32_t ordering = extract32(tlb_cfg, 26, 2);
    TTSIM_VERIFY(ordering != 3, UndefinedBehavior, "tlb_cfg ordering=%d", ordering);
    bool mcast = extract32(tlb_cfg, 25, 1);
    if (!mcast) {
        TTSIM_VERIFY(!(tlb_cfg & 0x00FFF000), UnsupportedFunctionality,
            "x_start/y_start set without mcast: tlb_cfg=0x%llx", tlb_cfg);
    }
    uint32_t coord = remap_virtual_coordinate(&g_p_tile.base, 0, tlb_cfg & 0xFFF);
    uint32_t coord_start = mcast ? remap_virtual_coordinate(&g_p_tile.base, 0, (tlb_cfg >> 12) & 0xFFF) : 0;
    return (TlbTarget){coord, coord_start, addr, mcast};
}

static void tlb_window_write(uint32_t offset, const void *p, uint32_t size) {
    TlbTarget target = tlb_translate(offset, size);
    if (target.mcast) {
        uint32_t start_x = target.coord_start & 63, end_x = target.coord & 63;
        uint32_t start_y = target.coord_start >> 6, end_y = target.coord >> 6;
        uint32_t disabled_col_mask = g_p_tile.base.router_cfg_1[0];
        uint32_t disabled_row_mask = g_p_tile.base.router_cfg_3[0];
        TTSIM_VERIFY((start_x <= end_x) && (start_y <= end_y), UndefinedBehavior,
            "multicast start (%d,%d) past end (%d,%d)", start_x, start_y, end_x, end_y);
        TTSIM_VERIFY(!(((1ull << start_x) & NONTENSIX_COL_MASK) || ((1ull << start_y) & NONTENSIX_ROW_MASK) ||
                       ((1ull << end_x) & NONTENSIX_COL_MASK) || ((1ull << end_y) & NONTENSIX_ROW_MASK)),
            UndefinedBehavior, "multicast rectangle not within Tensix grid");
        for (uint32_t y = start_y; y <= end_y; y++) {
            for (uint32_t x = start_x; x <= end_x; x++) {
                if ((disabled_col_mask & (1ull << x)) || (disabled_row_mask & (1ull << y))) {
                    continue;
                }
                uint32_t coord = x | (y << 6);
                tile_wr_bytes(coord, target.addr, p, size);
            }
        }
    } else {
        tile_wr_bytes(target.coord, target.addr, p, size);
    }
}

static void tlb_window_read(uint32_t offset, void *p, uint32_t size) {
    TlbTarget target = tlb_translate(offset, size);
    TTSIM_VERIFY(!target.mcast, UndefinedBehavior, "multicast read");
    tile_rd_bytes(target.coord, target.addr, p, size);
}

static uint32_t *dma_reg_ptr(uint32_t offset) {
    switch (offset) {
        case 0x208: return &g_p_tile.dma.write_transfer_size;
        case 0x20c: return &g_p_tile.dma.write_sar_low;
        case 0x214: return &g_p_tile.dma.write_dar_low;
        case 0x218: return &g_p_tile.dma.write_dar_high;
        case 0x060: return &g_p_tile.dma.write_done_imwr_low;
        case 0x064: return &g_p_tile.dma.write_done_imwr_high;
        case 0x070: return &g_p_tile.dma.write_imwr_data;
        case 0x308: return &g_p_tile.dma.read_transfer_size;
        case 0x30c: return &g_p_tile.dma.read_sar_low;
        case 0x310: return &g_p_tile.dma.read_sar_high;
        case 0x314: return &g_p_tile.dma.read_dar_low;
        case 0x0cc: return &g_p_tile.dma.read_done_imwr_low;
        case 0x0d0: return &g_p_tile.dma.read_done_imwr_high;
        case 0x0dc: return &g_p_tile.dma.read_imwr_data;
        case 0x00c: return &g_p_tile.dma.write_engine_en;
        case 0x010: return &g_p_tile.dma.write_doorbell;
        case 0x054: return &g_p_tile.dma.write_int_mask;
        case 0x068: return &g_p_tile.dma.write_abort_imwr_low;
        case 0x06c: return &g_p_tile.dma.write_abort_imwr_high;
        case 0x200: return &g_p_tile.dma.write_control1;
        case 0x210: return &g_p_tile.dma.write_sar_high;
        case 0x02c: return &g_p_tile.dma.read_engine_en;
        case 0x030: return &g_p_tile.dma.read_doorbell;
        case 0x0a8: return &g_p_tile.dma.read_int_mask;
        case 0x0d4: return &g_p_tile.dma.read_abort_imwr_low;
        case 0x0d8: return &g_p_tile.dma.read_abort_imwr_high;
        case 0x300: return &g_p_tile.dma.read_control1;
        case 0x318: return &g_p_tile.dma.read_dar_high;
        default: TTSIM_ERROR(UnimplementedFunctionality, "offset=0x%x", offset);
    }
}

static void dma_read_engine(void) { // H2D
    uint32_t size = g_p_tile.dma.read_transfer_size;
    TTSIM_VERIFY(size && !(size & 3), UndefinedBehavior, "size=%d", size);
    TTSIM_VERIFY(!(g_p_tile.dma.read_dar_low & 3), UndefinedBehavior, "misaligned device address=0x%x", g_p_tile.dma.read_dar_low);
    TTSIM_VERIFY(!g_p_tile.dma.read_dar_high, UnsupportedFunctionality, "64-bit device address: dar_high=0x%x", g_p_tile.dma.read_dar_high);
    uint64_t host_src = (uint64_t)g_p_tile.dma.read_sar_low | ((uint64_t)g_p_tile.dma.read_sar_high << 32);
    uint32_t dev_dst = g_p_tile.dma.read_dar_low;
    TTSIM_VERIFY(size <= AEMU_WH_MAX_BYTES && size - 1 <= UINT32_MAX - dev_dst &&
        size - 1 <= UINT64_MAX - host_src, UnsupportedFunctionality, "DMA size=%u", size);
    uint8_t dma_buffer[DMA_BUFFER_SIZE];
    for (uint32_t off = 0; off < size;) {
        uint32_t chunk = (size - off < DMA_BUFFER_SIZE) ? size - off : DMA_BUFFER_SIZE;
        libttsim_pci_dma_mem_rd_bytes(host_src + off, dma_buffer, chunk);
        tlb_window_write(dev_dst + off, dma_buffer, chunk);
        off += chunk;
    }
    // signal completion via imwr write into sysmem
    uint64_t rd_done_addr = (uint64_t)g_p_tile.dma.read_done_imwr_low | ((uint64_t)g_p_tile.dma.read_done_imwr_high << 32);
    libttsim_pci_dma_mem_wr_bytes(rd_done_addr, &g_p_tile.dma.read_imwr_data, 4);
}

static void dma_write_engine(void) { // D2H
    uint32_t size = g_p_tile.dma.write_transfer_size;
    TTSIM_VERIFY(size && !(size & 3), UndefinedBehavior, "size=%d", size);
    TTSIM_VERIFY(!(g_p_tile.dma.write_sar_low & 3), UndefinedBehavior, "misaligned device address=0x%x", g_p_tile.dma.write_sar_low);
    TTSIM_VERIFY(!g_p_tile.dma.write_sar_high, UnsupportedFunctionality, "64-bit device address: sar_high=0x%x", g_p_tile.dma.write_sar_high);
    uint64_t host_dst = (uint64_t)g_p_tile.dma.write_dar_low | ((uint64_t)g_p_tile.dma.write_dar_high << 32);
    uint32_t dev_src = g_p_tile.dma.write_sar_low;
    TTSIM_VERIFY(size <= AEMU_WH_MAX_BYTES && size - 1 <= UINT32_MAX - dev_src &&
        size - 1 <= UINT64_MAX - host_dst, UnsupportedFunctionality, "DMA size=%u", size);
    uint8_t dma_buffer[DMA_BUFFER_SIZE];
    for (uint32_t off = 0; off < size;) {
        uint32_t chunk = (size - off < DMA_BUFFER_SIZE) ? size - off : DMA_BUFFER_SIZE;
        tlb_window_read(dev_src + off, dma_buffer, chunk);
        libttsim_pci_dma_mem_wr_bytes(host_dst + off, dma_buffer, chunk);
        off += chunk;
    }
    // signal completion
    uint64_t wr_done_addr = (uint64_t)g_p_tile.dma.write_done_imwr_low | ((uint64_t)g_p_tile.dma.write_done_imwr_high << 32);
    libttsim_pci_dma_mem_wr_bytes(wr_done_addr, &g_p_tile.dma.write_imwr_data, 4);
}

// Match the access against p_tile's host-programmed BAR0/2/4, which decode only while Command.MSE (bit 1) is set.
static bool pcie_bar_decode(const PcieTile *p_tile, uint64_t paddr, uint32_t size, uint32_t *p_bar, uint64_t *p_offset) {
    if (!(p_tile->pci_cfg_command_status & 2)) {
        return false;
    }
    const uint64_t bar_base[3] = {
        ((uint64_t)p_tile->pci_cfg_bar0_hi << 32) | (p_tile->pci_cfg_bar0_lo & ~0xFu),
        ((uint64_t)p_tile->pci_cfg_bar2_hi << 32) | (p_tile->pci_cfg_bar2_lo & ~0xFu),
        ((uint64_t)p_tile->pci_cfg_bar4_hi << 32) | (p_tile->pci_cfg_bar4_lo & ~0xFu)};
    const uint64_t bar_size[3] = {AEMU_WH_BAR0_SIZE, AEMU_WH_BAR2_SIZE, AEMU_WH_BAR4_SIZE};
    uint32_t hit = 3;
    for (uint32_t i = 0; i < 3; i++) {
        if (((paddr - bar_base[i]) < bar_size[i]) || ((bar_base[i] - paddr) < size)) {
            TTSIM_VERIFY(hit == 3, UndefinedBehavior, "paddr=0x%llx size=%d hits bar%u and bar%u", paddr, size, 2 * hit, 2 * i);
            hit = i;
        }
    }
    if (hit == 3) {
        return false;
    }
    uint64_t offset = paddr - bar_base[hit];
    TTSIM_VERIFY((offset < bar_size[hit]) && (size <= (bar_size[hit] - offset)), UndefinedBehavior,
        "bar%u overrun: paddr=0x%llx size=%d", 2 * hit, paddr, size);
    *p_bar = 2 * hit;
    *p_offset = offset;
    return true;
}

static void pcie_bar0_rd(uint32_t offset, void *p, uint32_t size) {
    switch (offset) {
        case 0x00000000 ... 0x1EFFFFFF:
        {
            tlb_window_read(offset, p, size);
            break;
        }
        case ARC_BAR0_CSM_BASE ... ARC_BAR0_CSM_LIMIT: {
            uint32_t csm_offset = offset - ARC_BAR0_CSM_BASE;
            tile_rd_bytes(ARC_COORD, ARC_NOC_XBAR_BASE + ARC_CSM_BASE + csm_offset, p, size);
            break;
        }
        case ARC_BAR0_APB_BASE ... ARC_BAR0_APB_LIMIT: {
            uint32_t apb_offset = offset - ARC_BAR0_APB_BASE;
            tile_rd_bytes(ARC_COORD, ARC_NOC_XBAR_BASE + ARC_APB_BASE + apb_offset, p, size);
            break;
        }
        default:
            TTSIM_ERROR(UnimplementedFunctionality, "bar0: offset=0x%x size=%d", offset, size);
    }
}

static void pcie_bar2_rd(uint32_t offset, void *p, uint32_t size) {
    TTSIM_VERIFY(size == 4, UnsupportedFunctionality, "bar2: size=%d", size);
    TTSIM_VERIFY(!(offset & 3), UnsupportedFunctionality, "bar2: misaligned offset=0x%x", offset);
    switch (offset) {
        case 0x0 ... IATU_BASE - 1:
            stl_le_p(p, *dma_reg_ptr(offset));
            break;
        case IATU_BASE ... IATU_LIMIT:
            stl_le_p(p, *iatu_reg_field(offset - IATU_BASE));
            break;
        default:
            TTSIM_ERROR(UnimplementedFunctionality, "bar2: offset=0x%x size=%d", offset, size);
    }
}

static void pcie_bar4_rd(uint64_t offset, void *p, uint32_t size) {
    pcie_bar0_rd(BAR4_SOC_OFFSET + offset, p, size);
}

void pcie_mem_rd_bytes(uint64_t paddr, void *p, uint32_t size) {
    TTSIM_VERIFY(size, UndefinedBehavior, "size=%d", size);
    uint32_t bar;
    uint64_t offset;
    TTSIM_VERIFY(pcie_bar_decode(&g_p_tile, paddr, size, &bar, &offset), UndefinedBehavior,
        "paddr=0x%llx size=%d command=0x%x", paddr, size, g_p_tile.pci_cfg_command_status);
    switch (bar) {
        case 0: pcie_bar0_rd(offset, p, size); break;
        case 2: pcie_bar2_rd(offset, p, size); break;
        case 4: pcie_bar4_rd(offset, p, size); break;
    }
}

static void tlb_cfg_wr64(uint32_t tlb_offset, uint64_t data) {
    uint32_t index = tlb_offset / 8;
    TTSIM_ASSERT(index < ARRAY_SIZE(g_p_tile.tlb_cfg), "index=%d", index);
    g_p_tile.tlb_cfg[index] = data;
}

static void tlb_cfg_wr32(uint32_t tlb_offset, uint32_t data) {
    uint32_t index = tlb_offset / 8;
    TTSIM_ASSERT(index < ARRAY_SIZE(g_p_tile.tlb_cfg), "index=%d", index);
    if (tlb_offset & 4) {
        g_p_tile.tlb_cfg[index] = (g_p_tile.tlb_cfg[index] & 0xFFFFFFFFull) | ((uint64_t)data << 32);
    } else {
        g_p_tile.tlb_cfg[index] = (g_p_tile.tlb_cfg[index] & 0xFFFFFFFF00000000ull) | data;
    }
}

static void pcie_bar0_wr(uint32_t offset, const void *p, uint32_t size) {
    switch (offset) {
        case 0x00000000 ... 0x1EFFFFFF:
        {
            tlb_window_write(offset, p, size);
            break;
        }
        case 0x1FC00000 ... 0x1FC005CF: {
            TTSIM_VERIFY(!(offset & (size - 1)), UnsupportedFunctionality, "bar0: misaligned offset=0x%x size=%d", offset, size);
            uint32_t tlb_offset = offset - 0x1FC00000;
            if (size == 8) {
                tlb_cfg_wr64(tlb_offset, ldq_le_p(p));
            } else if (size == 4) {
                tlb_cfg_wr32(tlb_offset, ldl_le_p(p));
            } else {
                TTSIM_ERROR(UnsupportedFunctionality, "tlb_cfg: size=%d", size);
            }
            break;
        }
        case ARC_BAR0_CSM_BASE ... ARC_BAR0_CSM_LIMIT: {
            uint32_t csm_offset = offset - ARC_BAR0_CSM_BASE;
            tile_wr_bytes(ARC_COORD, ARC_NOC_XBAR_BASE + ARC_CSM_BASE + csm_offset, p, size);
            break;
        }
        case ARC_BAR0_APB_BASE ... ARC_BAR0_APB_LIMIT: {
            uint32_t apb_offset = offset - ARC_BAR0_APB_BASE;
            tile_wr_bytes(ARC_COORD, ARC_NOC_XBAR_BASE + ARC_APB_BASE + apb_offset, p, size);
            break;
        }
        default:
            TTSIM_ERROR(UnimplementedFunctionality, "bar0: offset=0x%x size=%d", offset, size);
    }
}

static void pcie_bar2_wr(uint32_t offset, const void *p, uint32_t size) {
    TTSIM_VERIFY(size == 4, UnsupportedFunctionality, "bar2: size=%d", size);
    TTSIM_VERIFY(!(offset & 3), UnsupportedFunctionality, "bar2: misaligned offset=0x%x", offset);
    switch (offset) {
        case 0x0 ... IATU_BASE - 1: {
            uint32_t value = ldl_le_p(p);
            *dma_reg_ptr(offset) = value;
            if ((offset == 0x10) || (offset == 0x30)) {
                // The doorbell value selects the DMA channel; only channel 0 is modeled.
                TTSIM_VERIFY(!value, UnsupportedFunctionality, "bar2: DMA doorbell channel=%u", value);
                if (offset == 0x10) { // DMA_WRITE_DOORBELL: device -> host
                    dma_write_engine();
                } else { // DMA_READ_DOORBELL: host -> device
                    dma_read_engine();
                }
            }
            break;
        }
        case IATU_BASE ... IATU_LIMIT: {
            uint32_t iatu_offset = offset - IATU_BASE;
            uint32_t value = ldl_le_p(p);
            *iatu_reg_field(iatu_offset) = value;
            verify_iatu_region_write(iatu_offset, value);
            break;
        }
        default:
            TTSIM_ERROR(UnimplementedFunctionality, "bar2: offset=0x%x size=%d", offset, size);
    }
}

static void pcie_bar4_wr(uint64_t offset, const void *p, uint32_t size) {
    pcie_bar0_wr(BAR4_SOC_OFFSET + offset, p, size);
}

void pcie_mem_wr_bytes(uint64_t paddr, const void *p, uint32_t size) {
    uint32_t bar;
    uint64_t offset;
    TTSIM_VERIFY(pcie_bar_decode(&g_p_tile, paddr, size, &bar, &offset), UndefinedBehavior,
        "paddr=0x%llx size=%d command=0x%x", paddr, size, g_p_tile.pci_cfg_command_status);
    switch (bar) {
        case 0: pcie_bar0_wr(offset, p, size); break;
        case 2: pcie_bar2_wr(offset, p, size); break;
        case 4: pcie_bar4_wr(offset, p, size); break;
        default: TTSIM_UNREACHABLE("bar=%u", bar);
    }
}
