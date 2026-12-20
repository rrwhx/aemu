/* Optional host test adapter for the single-chip TT-UMD libttsim ABI.
 * TT-UMD serializes calls to this API. The chip and all instruction
 * execution come from the same objects as AEMU's system frontends. */
#include "hw/accel/wormhole/chip.h"

#include <fenv.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

#define EXPORT __attribute__((visibility("default")))

typedef void HostRead(uint64_t addr, void* dst, uint32_t size);
typedef void HostWrite(uint64_t addr, const void* src, uint32_t size);

static WhChip* chip;
static HostRead* host_read;
static HostWrite* host_write;
static fenv_t host_env;
static uint64_t reads, writes, dma_in, dma_out;

static _Noreturn void fail(const char* what) {
    fprintf(stderr, "AEMU Wormhole: %s\n", what);
    _Exit(EXIT_FAILURE);
}

static void enter_chip(void) {
    fegetenv(&host_env);
    fesetenv(FE_DFL_ENV);
}

static void leave_chip(void) {
    fesetenv(&host_env);
}

static bool read_dma(void* opaque, uint64_t addr, void* dst, uint32_t size) {
    if (!host_read) {
        fail("missing DMA read callback");
    }
    dma_in += size;
    leave_chip();
    host_read(addr, dst, size);
    enter_chip();
    return true;
}

static bool write_dma(void* opaque, uint64_t addr, const void* src, uint32_t size) {
    if (!host_write) {
        fail("missing DMA write callback");
    }
    dma_out += size;
    leave_chip();
    host_write(addr, src, size);
    enter_chip();
    return true;
}

EXPORT void libttsim_set_pci_dma_mem_callbacks(HostRead* rd, HostWrite* wr) {
    host_read = rd;
    host_write = wr;
}

EXPORT void libttsim_init(void) {
    if (chip) {
        fail("duplicate initialization");
    }
    enter_chip();
    chip = wh_create((WhDMA){.read = read_dma, .write = write_dma});
    leave_chip();
    if (!chip) {
        fail("cannot initialize the chip");
    }
    reads = writes = dma_in = dma_out = 0;
}

EXPORT void libttsim_exit(void) {
    if (chip) {
        fprintf(stderr, "AEMU_WORMHOLE cycles=%" PRIu64 " bar_read=%" PRIu64 " bar_write=%" PRIu64 " dma_read=%" PRIu64 " dma_write=%" PRIu64 "\n",
                wh_clock(chip), reads, writes, dma_in, dma_out);
        enter_chip();
        wh_destroy(chip);
        leave_chip();
        chip = NULL;
        host_read = NULL;
        host_write = NULL;
    }
}

static void transfer(unsigned operation, uint64_t addr, void* data, uint32_t count) {
    if (!chip) {
        fail("transfer before initialization");
    }
    WhRequest req = {.operation = operation, .address = addr};
    enter_chip();
    WhError error = wh_transfer(chip, &req, data, count);
    leave_chip();
    if (error.code) {
        fprintf(stderr, "AEMU Wormhole: op=%u addr=%#" PRIx64 " size=%u clock=%" PRIu64 " error=%u detail=%u fault=%#" PRIx64 "\n", operation, addr, count,
                wh_clock(chip), error.code, error.detail, error.address);
        _Exit(EXIT_FAILURE);
    }
}

EXPORT uint32_t libttsim_pci_config_rd32(uint32_t bdf, uint32_t offset) {
    uint32_t value;
    if (bdf > UINT16_MAX || (offset & 3)) {
        fail("invalid config read");
    }
    if (bdf) {
        return UINT32_MAX;
    }
    transfer(AEMU_WH_CONFIG_READ, offset, &value, sizeof(value));
    return value;
}

EXPORT void libttsim_pci_config_wr32(uint32_t bdf, uint32_t offset, uint32_t data) {
    if (bdf || (offset & 3)) {
        fail("invalid config write");
    }
    transfer(AEMU_WH_CONFIG_WRITE, offset, &data, sizeof(data));
}

EXPORT void libttsim_pci_mem_rd_bytes(uint64_t addr, void* dst, uint32_t size) {
    reads += size;
    transfer(AEMU_WH_BAR_READ, addr, dst, size);
}

EXPORT void libttsim_pci_mem_wr_bytes(uint64_t addr, const void* src, uint32_t size) {
    writes += size;
    transfer(AEMU_WH_BAR_WRITE, addr, (void*)src, size);
}

EXPORT void libttsim_clock(uint32_t clocks) {
    transfer(AEMU_WH_STEP, 0, NULL, clocks);
}

/* TT-UMD requires these compatibility symbols to exist. The upstream
 * ABI forbids direct tile access on Wormhole, which is reached via BARs. */
EXPORT void libttsim_tile_rd_bytes(uint32_t x, uint32_t y, uint64_t addr,
                                   void* dst, uint32_t size) {
    fail("direct tile reads are unsupported");
}

EXPORT void libttsim_tile_wr_bytes(uint32_t x, uint32_t y, uint64_t addr,
                                   const void* src, uint32_t size) {
    fail("direct tile writes are unsupported");
}
