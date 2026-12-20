/* One single-chip Wormhole simulator per MMIO or PCI endpoint. */
#include "sim.h"
#include "pcie.h"
#include "chip.h"
#include "qemu/bswap.h"
#include <setjmp.h>
#include <sys/mman.h>

struct WhChip {
    ChipState state;
    WhDMA dma;
    jmp_buf fault;
    WhError error;
};

/* The upstream decoder rejects undefined and unsupported operations from
 * deep inside the tile pipelines. These paths have no owned temporaries.
 * Unwind only as far as the current chip transaction. */
_Noreturn void ttsim_error(TTSimErrorCategory category, const char* func, const char* fmt, ...) {
    WhChip* chip = (WhChip*)g_chip;
    bool unsupported = category == UnimplementedFunctionality || category == UnsupportedFunctionality;
    chip->error.code = unsupported ? AEMU_ACCEL_UNSUPPORTED : AEMU_ACCEL_DEVICE_ERROR;
    chip->error.detail = category;
    longjmp(chip->fault, 1);
}

static _Noreturn void dma_fault(WhChip* chip, uint64_t addr, uint32_t size) {
    chip->error = (WhError){AEMU_ACCEL_DMA_ERROR, size, addr};
    longjmp(chip->fault, 1);
}

void libttsim_pci_dma_mem_rd_bytes(uint64_t addr, void* p, uint32_t size) {
    WhChip* chip = (WhChip*)g_chip;
    if (!chip->dma.read(chip->dma.opaque, addr, p, size)) {
        dma_fault(chip, addr, size);
    }
}

void libttsim_pci_dma_mem_wr_bytes(uint64_t addr, const void* p, uint32_t size) {
    WhChip* chip = (WhChip*)g_chip;
    if (!chip->dma.write(chip->dma.opaque, addr, p, size)) {
        dma_fault(chip, addr, size);
    }
}

WhChip* wh_create(WhDMA dma) {
    /* ChipState includes all L1 arrays. Reserve anonymous pages and allow
     * the kernel to commit each tile's SRAM only as it is touched. */
    WhChip* chip = mmap(NULL, sizeof(*chip), PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (chip == MAP_FAILED) {
        return NULL;
    }

    chip->dma = dma;
    ChipState* saved = g_chip;
    g_chip = &chip->state;
    if (setjmp(chip->fault)) {
        g_chip = saved;
        wh_destroy(chip);
        return NULL;
    }
    ttsim_init();
    pcie_init();
    g_chip = saved;
    return chip;
}

static bool endpoint_read(void* opaque, uint64_t address, void* dst, uint32_t size) {
    WhEndpoint* endpoint = opaque;
    return dma_read(endpoint->dma, address, dst, size);
}

static bool endpoint_write(void* opaque, uint64_t address, const void* src, uint32_t size) {
    WhEndpoint* endpoint = opaque;
    if (size == 4 && endpoint->msi &&
        endpoint->msi(endpoint->msi_opaque, address, ldl_le_p(src))) {
        return true;
    }
    return dma_write(endpoint->dma, address, src, size);
}

WhChip* wh_endpoint_open(WhEndpoint* endpoint, const DMAAddressSpace* dma,
                         WhMSI* msi, void* msi_opaque) {
    if (!endpoint->chip) {
        endpoint->dma = dma;
        endpoint->msi = msi;
        endpoint->msi_opaque = msi_opaque;
        endpoint->chip = wh_create((WhDMA){
            .opaque = endpoint,
            .read = endpoint_read,
            .write = endpoint_write,
        });
    }
    return endpoint->chip;
}

void wh_endpoint_close(WhEndpoint* endpoint) {
    wh_destroy(endpoint->chip);
    endpoint->chip = NULL;
}

void wh_destroy(WhChip* chip) {
    if (chip) {
        ChipState* saved = g_chip;
        g_chip = &chip->state;
        ttsim_exit();
        g_chip = saved;
        munmap(chip, sizeof(*chip));
    }
}

uint64_t wh_clock(const WhChip* chip) {
    return chip ? chip->state.clock : 0;
}

bool wh_active(const WhChip* chip) {
    const ChipState* s = &chip->state;
    for (unsigned i = 0; i < ARRAY_SIZE(s->t_tiles_busy); ++i) {
        if (s->t_tiles_busy[i]) {
            return true;
        }
    }
    return s->rv32_cores_active || s->t_tile_cores_paused;
}

WhError wh_transfer(WhChip* chip, const WhRequest* req, uint8_t* data, uint32_t count) {
    ChipState* saved = g_chip;
    uint64_t addr = req->address;

    g_chip = &chip->state;
    chip->error = (WhError){.address = addr};
    if (setjmp(chip->fault)) {
        g_chip = saved;
        return chip->error;
    }
    switch (req->operation) {
    case AEMU_WH_TILE_READ:
        tile_rd_bytes(req->coord, addr, data, count);
        break;
    case AEMU_WH_TILE_WRITE:
        tile_wr_bytes(req->coord, addr, data, count);
        break;
    case AEMU_WH_BAR_READ:
        pcie_mem_rd_bytes(addr, data, count);
        break;
    case AEMU_WH_BAR_WRITE:
        pcie_mem_wr_bytes(addr, data, count);
        break;
    case AEMU_WH_CONFIG_READ:
        stl_le_p(data, pcie_config_rd32(addr));
        break;
    case AEMU_WH_CONFIG_WRITE:
        pcie_config_wr32(addr, ldl_le_p(data));
        break;
    case AEMU_WH_STEP:
        for (uint32_t i = 0; i < count; i++) {
            ttsim_step();
        }
        break;
    default:
        g_chip = saved;
        return (WhError){AEMU_ACCEL_BAD_COMMAND, req->operation, addr};
    }
    g_chip = saved;
    return (WhError){0};
}
