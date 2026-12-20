#ifndef AEMU_WORMHOLE_CHIP_H
#define AEMU_WORMHOLE_CHIP_H

#include <stdint.h>
#include <stdbool.h>
#include "aemu/accelerator.h"
#include "aemu/wormhole.h"
#include "hw/core/dma.h"

enum { WH_STEP_BATCH = 64 };

typedef struct WhChip WhChip;

/* Chip transactions return success or a DMA fault. The transport owns
 * the address space and decides whether a write targets RAM or an MSI. */
typedef struct WhDMA {
    void* opaque;
    bool (*read)(void* opaque, uint64_t address, void* dst, uint32_t size);
    bool (*write)(void* opaque, uint64_t address, const void* src, uint32_t size);
} WhDMA;

typedef struct WhRequest {
    uint32_t operation, coord;
    uint64_t address;
} WhRequest;

typedef struct WhError {
    uint32_t code, detail;
    uint64_t address;
} WhError;

typedef bool WhMSI(void* opaque, uint64_t address, uint32_t data);

/* MMIO and PCI transports share DMA callbacks and lazy chip lifetime. */
typedef struct WhEndpoint {
    WhChip* chip;
    const DMAAddressSpace* dma;
    WhMSI* msi;
    void* msi_opaque;
} WhEndpoint;

WhChip* wh_create(WhDMA dma);
void wh_destroy(WhChip* chip);
WhChip* wh_endpoint_open(WhEndpoint* endpoint, const DMAAddressSpace* dma,
                         WhMSI* msi, void* msi_opaque);
void wh_endpoint_close(WhEndpoint* endpoint);
uint64_t wh_clock(const WhChip* chip);
bool wh_active(const WhChip* chip);
WhError wh_transfer(WhChip* chip, const WhRequest* req, uint8_t* data, uint32_t count);

#endif
