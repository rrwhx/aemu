#ifndef AEMU_GB100_H
#define AEMU_GB100_H

#include "gsp.h"
#include "qemu/anon-memory.h"
#include "internal.h"

enum {
    EMEM_BYTES = 1024,
    FAULT_GET = 0xb83028,
    FAULT_PUT = 0xb8302c, /* replayable buffer 1 */
    FAULT_ENTRY_BYTES = 32,
    FAULT_ENTRIES = GSP_FAULT_SIZE / FAULT_ENTRY_BYTES,
    FAULT_PTE = 2,
    FAULT_PRIV = 5,
    FAULT_RO = 6,
    FAULT_ATOMIC = 15,
    ACCESS_BASE = 0xb83100,
    ACCESS_STRIDE = 0x100,
    LEAF = 0xb81000,
    LEAF_ENABLE = 0xb81200,
    LEAF_DISABLE = 0xb81400,
    TOP = 0xb81600,
    TOP_ENABLE = 0xb81608,
    TOP_DISABLE = 0xb81610,
    TRIGGER = 0xb81640,
};

typedef struct Fsp {
    uint8_t emem[EMEM_BYTES];
    uint32_t ptr, head, tail, reply, end;
    bool clock_boost;
} Fsp;

/* Two top-level words, each bit summarizing a pair of 32-bit leaves. */
typedef struct Interrupts {
    uint32_t pending[128], enable[128], top[2], mask[2];
    uint32_t sent[128];
} Interrupts;

/* Each saved grid owns its CTA state, fault cursor and pending copies.
 * Rotate contexts at a device callback boundary, never mid-instruction. */
typedef struct ComputeContext {
    struct GB100* gpu;
    GspChannel* channel;
    B200 engine;
    unsigned fault_type;
#ifdef CONFIG_STAT
    uint64_t host_ns;
    uint32_t code_crc;
#endif
} ComputeContext;

typedef struct GB100 {
    PCIDevice pci;
    uint64_t timer_offset, timer_latch;
    uint32_t window;
    Interrupts intr;
    Fsp fsp;
    Gsp gsp;
    DeviceTimer work;
    AnonMemory fb;
    uint32_t scratch[64], reset2[16], thermal;
} GB100;

/* SEC_TIMER and firmware heartbeats count elapsed guest time.
 * PTIMER and engine reports include the guest-programmed epoch. */
static inline uint64_t gb100_elapsed_ns(const GB100* s) {
    return b200_elapsed_ns(s->pci.parent_obj.machine);
}

static inline uint64_t gb100_ptimer(const GB100* s) {
    return gb100_elapsed_ns(s) + s->timer_offset;
}

uint8_t* gb100_vram(GB100* s, uint64_t addr, unsigned size);
uint8_t* gb100_aperture(GB100* s, unsigned bar, uint64_t off, unsigned size,
                        DMAAccess access, uint32_t* mmio);
uint8_t* gb100_channel_map(GB100* s, GspChannel* c, uint64_t va, unsigned size,
                           DMAAccess access);
uint8_t* gb100_probe_map(void* opaque, uint64_t addr, unsigned size, DMAAccess access);
uint8_t* gb100_sm_atomic(void* opaque, uint64_t addr, unsigned bytes, DMAAtomicOp op);
uint8_t* gb100_sm_map(void* opaque, uint64_t addr, unsigned bytes,
                      DMAAccess access, GpuMapping* range);
bool gb100_sm_is_doorbell(void* opaque, uint64_t addr);
bool gb100_replay_faults(GB100* s, const GspChannel* c, uint32_t data);
void gb100_count_access(GB100* s, GspChannel* c, uint64_t va, unsigned aperture);
void gb100_forget_access(Gsp* g, uint64_t instance);
void gb100_clear_access(Gsp* g, uint32_t command, uint32_t tag);
uint32_t gb100_access_read(Gsp* g, unsigned off);
void gb100_access_write(GB100* s, unsigned off, uint32_t data);
bool gb100_post_fault(GB100* s, GspChannel* c, uint64_t addr, DMAAccess access, unsigned type);
void gb100_fault_get(GB100* s, unsigned get);
void gb100_report_error(GB100* s, const GspChannel* c, unsigned xid, uint64_t address);
void gb100_channel_fault(GB100* s, GspChannel* c, unsigned xid, uint64_t addr);
uint8_t* gb100_copy_map(GB100* s, GspChannel* c, uint64_t va, unsigned bytes, DMAAccess access);

bool gb100_copy_method(GB100* s, GspChannel* c, unsigned m, uint32_t data);
bool gb100_transfer(GB100* s, GspChannel* c, uint32_t flags);
bool gb100_host_sem(GB100* s, GspChannel* c, uint32_t command);
bool gb100_grid_release(void* opaque, const Release* r);
bool gb100_compute_report(GB100* s, GspChannel* c, unsigned method, uint32_t command);
bool gb100_copy_release(GB100* s, GspChannel* c, uint32_t flags);

bool gb100_sm_ring_doorbell(void* opaque, uint64_t payload);
uint32_t gb100_run_channel(void* opaque);
void gb100_submit_work(GB100* s, uint32_t token);

bool gb100_signal_qmd(GB100* s, GspChannel* c, uint64_t addr, unsigned action);
bool gb100_finish_grid(GB100* s, GspChannel* c);
bool gb100_complete_qmd(GB100* s, GspChannel* c);
bool gb100_schedule_grid(GB100* s, GspChannel* c);
bool gb100_channel_step(GB100* s, GspChannel* c);
bool gb100_compute_method(GB100* s, GspChannel* c, unsigned m, uint32_t data);
bool gb100_mme_dma(GB100* s, GspChannel* c, unsigned m, uint32_t data);
bool gb100_macro(GB100* s, GspChannel* c, unsigned method, uint32_t value);
uint32_t gb100_intr_read(Interrupts* q, unsigned off);
void gb100_intr_write(GB100* s, unsigned off, uint32_t value);

#endif
