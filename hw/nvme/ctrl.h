#ifndef AEMU_NVME_CTRL_H
#define AEMU_NVME_CTRL_H

#include "hw/core/device-timer.h"
#include "hw/core/dma.h"
#include "hw/core/irq.h"
#include "hw/nvme/nvme.h"

enum { BLOCK_BYTES = 512,
       MAX_QID = 8 };
enum { EVENT_ERROR,
       EVENT_SMART,
       EVENT_TYPES };

typedef enum NvmeIrqMode {
    NVME_IRQ_LINE,
    NVME_IRQ_MESSAGE,
    NVME_IRQ_VECTORED, /* The transport owns per-vector masks. */
} NvmeIrqMode;

typedef struct NvmeRing {
    uint64_t base;
    uint16_t size, head, tail;
} NvmeRing;

typedef struct NvmeSQ {
    NvmeRing ring;
    uint16_t cqid;
} NvmeSQ;

typedef struct NvmeCQ {
    NvmeRing ring;
    uint16_t vector;
    bool irq, phase;
} NvmeCQ;

typedef struct NvmeCtrl {
    const DMAAddressSpace* dma;
    NvmeIrqMode irq_mode;
    IRQState irq[MAX_QID + 1];
    uint16_t vid, ssvid;
    uint8_t eui[8];
    BlockBackend* disk;
    bool readonly;
    uint64_t blocks;
    char serial[NVME_SERIAL_MAX + 1];
    uint64_t sectors_read, sectors_written, host_reads, host_writes, errors;
    uint8_t last_error[64];

    DeferredWork* work;
    uint64_t asq, acq;
    uint32_t cc, csts, aqa, intms, no_coalescing;
    uint32_t sq_count, cq_count, next_sq;
    NvmeSQ sq[MAX_QID + 1];
    NvmeCQ cq[MAX_QID + 1];
    bool write_cache;
    uint32_t async_config, aer, event[EVENT_TYPES];
    unsigned event_mask;
    bool abort_aer;
    uint16_t temp_high, temp_low;
} NvmeCtrl;

void nvme_reset(NvmeCtrl* s);
void nvme_set_irq_mode(NvmeCtrl* s, NvmeIrqMode mode);
void nvme_run(void* opaque);
uint32_t nvme_read32(NvmeCtrl* s, unsigned reg);
void nvme_write32(NvmeCtrl* s, unsigned reg, uint32_t value);

#endif
