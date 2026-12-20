#ifndef AEMU_MI300X_H
#define AEMU_MI300X_H

/* MI300X bridge extension. BASE is a contiguous array of 64-byte HSA
 * dispatch or barrier packets. COUNT is the number of packets to execute.
 * Queue is the guest amd_queue_t pointer for kernels requesting that SGPR.
 * Limit counts wave instructions across the entire submission. */
enum {
    AEMU_MI_QUEUE_LO = 0x100,
    AEMU_MI_QUEUE_HI = 0x104,
    AEMU_MI_LIMIT = 0x108,
    AEMU_MI_PC_LO = 0x110,
    AEMU_MI_PC_HI = 0x114,
    AEMU_MI_WAVE = 0x118,
    AEMU_MI_GROUP_X = 0x120,
    AEMU_MI_GROUP_Y = 0x124,
    AEMU_MI_GROUP_Z = 0x128,
};

#define AEMU_MI_DEFAULT_LIMIT (1u << 26)
#define AEMU_MI_LDS_BASE 0x1000000000000ull
#define AEMU_MI_PRIVATE_BASE 0x2000000000000ull

/* MI300X PCI endpoint. All register addresses below are BAR5 byte offsets.
 * The BAR0 aperture shows a 128 MiB slice of the 192 GiB local memory.
 * BAR2 doorbells are 64-bit stores at the programmed byte offsets. */
#define AEMU_MI_VRAM_BASE 0x400000000000ull
#define AEMU_MI_VRAM_SIZE (192ull << 30)
#define AEMU_MI_BAR0_SIZE (128u << 20)
#define AEMU_MI_BAR2_SIZE (8u << 20)
#define AEMU_MI_BAR5_SIZE (1u << 20)

/* GC 9.4.3. Select a queue with GRBM_GFX_CNTL (ME 1 or 2, pipe 0..3,
 * queue 0..7). HQD_PQ_BASE is the address divided by 256. Queue size
 * occupies PQ_CONTROL[5:0] and is log2(ring size in dwords) - 1.
 * For AQL enable AQL_CONTROL bit 0, then write the last packet ID to
 * the assigned doorbell. PM4 doorbells carry the next dword offset.
 * CP_PQ_WPTR_POLL_CNTL1 is a one-shot queue bitmask. The memory write
 * index is the next packet ID for AQL, the next dword offset for PM4. */
#define AEMU_MI_GC(reg) (0x8000u + 4u * (reg))
enum {
    AEMU_MI_GRBM_GFX_CNTL = AEMU_MI_GC(0x0022),
    AEMU_MI_CP_PQ_WPTR_POLL_CNTL1 = AEMU_MI_GC(0x1084),
    AEMU_MI_CP_HQD_ACTIVE = AEMU_MI_GC(0x1247),
    AEMU_MI_CP_HQD_VMID = AEMU_MI_GC(0x1248),
    AEMU_MI_CP_HQD_PQ_BASE = AEMU_MI_GC(0x124d),
    AEMU_MI_CP_HQD_PQ_BASE_HI = AEMU_MI_GC(0x124e),
    AEMU_MI_CP_HQD_PQ_RPTR = AEMU_MI_GC(0x124f),
    AEMU_MI_CP_HQD_RPTR_REPORT = AEMU_MI_GC(0x1250),
    AEMU_MI_CP_HQD_RPTR_REPORT_HI = AEMU_MI_GC(0x1251),
    AEMU_MI_CP_HQD_WPTR_POLL = AEMU_MI_GC(0x1252),
    AEMU_MI_CP_HQD_WPTR_POLL_HI = AEMU_MI_GC(0x1253),
    AEMU_MI_CP_HQD_DOORBELL_CONTROL = AEMU_MI_GC(0x1254),
    AEMU_MI_CP_HQD_PQ_CONTROL = AEMU_MI_GC(0x1256),
    AEMU_MI_CP_HQD_DEQUEUE_REQUEST = AEMU_MI_GC(0x125d),
    AEMU_MI_CP_HQD_AQL_CONTROL = AEMU_MI_GC(0x127a),
    AEMU_MI_CP_HQD_PQ_WPTR = AEMU_MI_GC(0x127b),
    AEMU_MI_CP_HQD_PQ_WPTR_HI = AEMU_MI_GC(0x127c),
    AEMU_MI_CP_HQD_AQL_DISPATCH_ID = AEMU_MI_GC(0x127e),
    AEMU_MI_CP_HQD_AQL_DISPATCH_HI = AEMU_MI_GC(0x127f),
};
#define AEMU_MI_CP_DOORBELL_ENABLE (1u << 30)
#define AEMU_MI_CP_WPP_CLAMP (1u << 16)
#define AEMU_MI_CP_SLOT_WPTR (2u << 25)

/* SDMA 4.4.2 engine 0, graphics ring. Ring base in units of 256 bytes,
 * size in RB_CNTL[5:1] is log2(ring size in dwords). Pointers in bytes. */
#define AEMU_MI_SDMA(reg) (0x4980u + 4u * (reg))
enum {
    AEMU_MI_SDMA_RB_CNTL = AEMU_MI_SDMA(0x80),
    AEMU_MI_SDMA_RB_BASE = AEMU_MI_SDMA(0x81),
    AEMU_MI_SDMA_RB_BASE_HI = AEMU_MI_SDMA(0x82),
    AEMU_MI_SDMA_RPTR = AEMU_MI_SDMA(0x83),
    AEMU_MI_SDMA_RPTR_HI = AEMU_MI_SDMA(0x84),
    AEMU_MI_SDMA_WPTR = AEMU_MI_SDMA(0x85),
    AEMU_MI_SDMA_WPTR_HI = AEMU_MI_SDMA(0x86),
    AEMU_MI_SDMA_RPTR_ADDR_HI = AEMU_MI_SDMA(0x88),
    AEMU_MI_SDMA_RPTR_ADDR = AEMU_MI_SDMA(0x89),
    AEMU_MI_SDMA_CONTEXT_STATUS = AEMU_MI_SDMA(0x91),
    AEMU_MI_SDMA_DOORBELL = AEMU_MI_SDMA(0x92),
    AEMU_MI_SDMA_DOORBELL_OFF = AEMU_MI_SDMA(0xab),
    AEMU_MI_SDMA_MINOR_PTR_UPDATE = AEMU_MI_SDMA(0xb5),
};
#define AEMU_MI_SDMA_DOORBELL_ENABLE (1u << 28)
#define AEMU_MI_SDMA_RB_ENABLE (1u << 0)
#define AEMU_MI_SDMA_RPTR_WRITEBACK (1u << 12)

/* AEMU diagnostic page (separate from the AMD register set). STATUS,
 * ERROR, DETAIL, FAULT, STEPS and IRQ_ENABLE follow accelerator.h at
 * AEMU_MI_DIAGNOSTIC + their usual offsets. ACK clears the selected
 * queue's completion. RESET stops and clears that queue. The current
 * queue is the HQD selected by GRBM_GFX_CNTL unless SELECT_SDMA is
 * 1 (graphics), 2 (RLC0), 3 (RLC1), 4 (page) or 5..10 (RLC2..7). */
enum {
    AEMU_MI_DIAGNOSTIC = 0xf0000,
    AEMU_MI_VRAM_PAGE = 0xf0200, /* BAR0 bank, units of AEMU_MI_BAR0_SIZE */
    AEMU_MI_VRAM_MIB = 0xf0204,
    AEMU_MI_SELECT_SDMA = 0xf0208,
};

/* Graphics VM context registers. Add MMHUB_OFFSET for the independent
 * SDMA address spaces. Page table bases are byte addresses with flags in
 * the low bits. START/END are inclusive 4 KiB page numbers. */
#define AEMU_MI_MMHUB_OFFSET ((0x1a000u + 0xb40u) * 4 - AEMU_MI_GC(0x800))
#define AEMU_MI_VM_FAULT_CNTL AEMU_MI_GC(0x827)
#define AEMU_MI_VM_FAULT_STATUS AEMU_MI_GC(0x82b)
#define AEMU_MI_VM_CNTL(id) AEMU_MI_GC(0x0860 + (id))
#define AEMU_MI_VM_BASE(id) AEMU_MI_GC(0x08cb + 2 * (id))
#define AEMU_MI_VM_START(id) AEMU_MI_GC(0x08eb + 2 * (id))
#define AEMU_MI_VM_END(id) AEMU_MI_GC(0x090b + 2 * (id))
#define AEMU_MI_PTE_VALID (1u << 0)
#define AEMU_MI_PTE_SYSTEM (1u << 1)
#define AEMU_MI_PTE_EXEC (1u << 4)
#define AEMU_MI_PTE_READ (1u << 5)
#define AEMU_MI_PTE_WRITE (1u << 6)
#define AEMU_MI_PDE_LEAF (1ull << 54)
#define AEMU_MI_PTE_TF (1ull << 56)
#define AEMU_MI_MSIX_VECTORS 74
#define AEMU_MI_MSIX_TABLE 0xff000
#define AEMU_MI_MSIX_PBA 0xff800

#endif
