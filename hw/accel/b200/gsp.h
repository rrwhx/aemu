#ifndef AEMU_GB100_GSP_H
#define AEMU_GB100_GSP_H

#include "hw/pci/pci.h"
#include "fifo.h"
#include "qmd.h"

enum {
    GSP_PAGE_SIZE = 4096,
    GSP_RING_PAGES = 64,
    GSP_STATUS_PAGES = 128,
    GSP_MESSAGE_VECTOR = 0,
    GSP_SWGEN0 = 1 << 6,
    GSP_GR_STALL_VECTOR = 1,
    GSP_GR_NONSTALL_VECTOR = 2,
    GSP_CE0_STALL_VECTOR = 3,
    GSP_CE0_NONSTALL_VECTOR = 4,
    GSP_CE1_STALL_VECTOR = 5,
    GSP_CE1_NONSTALL_VECTOR = 6,
    CE_BLOCKING_INTERRUPT = 1u << 5,
    CE_NONBLOCKING_INTERRUPT = 1u << 6,
    CE_RELEASE_FLAGS = (1u << 27) | (63u << 14) | CE_BLOCKING_INTERRUPT | CE_NONBLOCKING_INTERRUPT,
    GSP_FAULT_VECTOR = 64,
    GSP_FAULT_SIZE = 64 << 10,
    GSP_ACCESS_VECTOR = 65,
    GSP_ACCESS_CONFIG_RESET = 0xc0100080u, /* COUNT_PCIE, COUNT_PD, GVA, threshold 128 */
    GSP_ACCESS_ENTRIES = 4096,
    GSP_ACCESS_SIZE = GSP_ACCESS_ENTRIES * 32,
    GB100_BAR1_PDB = 4096,
    GB100_BAR2_PDB = 8192,
    GB100_BAR1_SIZE = 256 << 20, /* Window into GPU memory via the BAR1 page tables. */
    GB100_REG_SIZE = 64 << 20,
    GB100_INST_SIZE = 32 << 20,
    RPC_CONTINUATION = 71,
    RPC_RM_CONTROL = 76,
    RM_CONTROL_HEADER = 40,
    RPC_RM_ALLOC = 103,
    NV_ERR_NOT_SUPPORTED = 0x56,
};

/* A fragmented message may declare more parameters than its first record
 * contains. Only the consumer of the assembled request requires all bytes. */
bool gsp_control_length(const uint8_t* data, unsigned size, uint32_t* length);

enum { ENGINE_GR,
       ENGINE_CE0,
       ENGINE_CE1,
       ENGINE_COUNT };
typedef struct GspEngine {
    const char* name;
    uint32_t desc, rm, top, irq, fault, base, runlist, local;
    unsigned stall, nonstall, replay;
} GspEngine;

extern const GspEngine gb100_engines[ENGINE_COUNT];

/* A dedicated CE channel uses CE0. Copies on the GR runlist use CE1. */
static inline const GspEngine* gb100_copy_engine(unsigned rm) {
    return &gb100_engines[rm == gb100_engines[ENGINE_CE0].rm ? ENGINE_CE0 : ENGINE_CE1];
}

typedef struct QmdQueue {
    struct QmdSlot* slots;
    unsigned size, free, head, tail;
} QmdQueue;

/* Client handles, context shares and channels can all refer to the
 * same address space. UVM may install or revoke its root at any time. */
typedef struct GspAddressSpace {
    uint64_t internal, external;
    uint64_t shared_window, local_window;
    struct QmdLatch* latches;
    unsigned refs;
} GspAddressSpace;

static inline uint64_t gsp_pdb(const GspAddressSpace* va) {
    return !va ? 0 : va->external ? va->external
                                  : va->internal;
}

/* MME parameters may span several pushbuffer packets. */
typedef struct MacroState {
    uint32_t regs[25], args[2], param, method;
    unsigned pc, first, end, repeat, steps, count;
    bool last, fifo;
} MacroState;

/* C9B5 has packed and separate X/Y methods for the same origin. */
typedef struct CopyBlock {
    uint32_t shape, width, height, depth, layer, x, y;
} CopyBlock;

typedef struct GspObject {
    uint32_t client, parent, handle, type;
    uint32_t event, action;
    struct GspObject* next;
    uint64_t timeslice, service;
    unsigned interleave;
    bool preempt;
    uint32_t gfx_preempt, compute_preempt;
    GspAddressSpace* va;
    struct RmMemory* memory;
    struct RmEventBuffer* ring;
    bool scheduled;
    struct GspChannel* channel;
    uint64_t context[3];
    uint64_t methods[2];
} GspObject;

typedef struct ChannelFault {
    uint64_t address;
    DMAAccess access;
    unsigned type;
    bool posted;
} ChannelFault;

/* Only GPFIFO objects enter the runlist. Each has at most one
 * active grid, and retains its interpreter for subsequent launches. */
typedef struct GspChannel {
    ChannelFault fault;
    GspObject *owner, *group;
    struct GspChannel* next;
    struct ComputeContext* context;
    uint64_t last_run, last_push;
    uint64_t fifo, instance, userd, push_base;
    uint32_t entries, engine, cid;
    bool pending, failed, waiting, running;
    unsigned wait_vector;
    uint32_t inline_left;
    uint64_t inline_addr, qmd_addr, active_qmd;
    QmdQueue queue;
    QmdHeader active;
    uint16_t counters[64];
    unsigned launched;
    uint64_t notifier;
    uint32_t notifier_space;
    uint32_t userd_space, get, put;
    GpuPush push;
    uint32_t copy[3], sem[4], release[4], phys_mode[2];
    uint32_t src[2], pitch[2], rows, remap, constant[2];
    CopyBlock block[2];
    uint32_t blit_flags, row, offset;
    uint32_t memop[3];
    MacroState macro;
    uint32_t mme_pos, start_pos, mme[3 * 4096], start[128], dram[0xc00];
    uint64_t mme_fifo_addr;
    uint32_t mme_fifo_words, shadow_mode;
    /* Compute state methods use their native word indices. Command
     * methods (launches, DMA and signals) never enter these arrays. */
    uint32_t state[0x3800 / 4], shadow[0x3800 / 4];
    uint32_t report[3];
    uint32_t token;
    bool bound;
    uint16_t classes[8];
} GspChannel;

static inline uint32_t gr_state(const GspChannel* c, unsigned method) {
    return c->state[method / 4];
}

static inline uint64_t gr_address(const GspChannel* c, unsigned high) {
    return (uint64_t)gr_state(c, high) << 32 | gr_state(c, high + 4);
}

typedef struct AccessCount {
    uint64_t instance, base;
    uint32_t count, subregions;
    bool notified;
} AccessCount;

typedef struct AccessBuffer {
    uint64_t pages[GSP_ACCESS_SIZE / GSP_PAGE_SIZE];
    uint32_t config, lo, hi, get, put, info;
    AccessCount counters[256];
} AccessBuffer;

typedef struct Gsp {
    /* Guest addresses only. Recheck DMA permissions on each access. */
    uint8_t message[16 * GSP_PAGE_SIZE];
    uint8_t* control; /* Pending multi-record RM control */
    unsigned control_size;
    uint32_t control_seq;
    uint64_t command[GSP_RING_PAGES], status[GSP_STATUS_PAGES];
    uint32_t read, write, rx_seq, tx_seq, os, last_heartbeat;
    uint32_t cmd_head, msg_tail;
    bool mctp;
    uint64_t bars[3];
    uint64_t peer_domain[8], peer_mailbox[8];
    uint8_t peer_mask, peer_reverse[8];
    uint64_t pde[2];
    uint32_t shift[2];
    uint32_t settings;
    const struct GspAbi* abi;
    bool extended;
    GspObject* objects;
    GspChannel* channels;
    uint64_t tick, min_service, event_sequence;
    bool message_irq;
    uint64_t shared_page, poll_mask;
    /* C369 hardware fault ring in DMA memory. The guest consumes GET. */
    uint32_t fault_get, fault_put;
    uint64_t fault_buffer[GSP_FAULT_SIZE / GSP_PAGE_SIZE];
    uint64_t fault_shadow[GSP_FAULT_SIZE / GSP_PAGE_SIZE], shadow_queue;
    AccessBuffer access[2];
    uint32_t poll_ms;
    uint8_t reserved[184];
    bool active, suspended, cuda_limit, have_system, have_registry;
} Gsp;

uint64_t gb100_fb_size(PCIDevice* dev);
void gb100_init_userd(PCIDevice* dev, const GspChannel* c);
void gb100_stop_grid(GspChannel* c);
void gb100_free_latches(GspAddressSpace* va);
void gsp_free_objects(Gsp* g);
void gb100_free_context(GspChannel* c);
uint8_t* gsp_map_page(PCIDevice* dev, uint64_t addr, DMAAccess access);
unsigned gsp_rm_init(PCIDevice* dev, Gsp* g, uint8_t* data, unsigned len, unsigned max);
uint32_t gsp_rm_rpc(PCIDevice* dev, Gsp* g, uint32_t function, uint8_t* data, unsigned len);
void gsp_reset(Gsp* g);
bool gsp_boot(PCIDevice* dev, Gsp* g, uint64_t boot);
bool gsp_post_event(PCIDevice* dev, Gsp* g, uint32_t client, uint32_t handle);
void gsp_doorbell(PCIDevice* dev, Gsp* g);
#endif
