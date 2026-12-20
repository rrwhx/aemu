/* Freestanding MI300X tests. Exercise public registers, queue packets and
 * AMDHSA code in device memory without depending on an AMD toolchain. */
#include "aemu/mi300x.h"
#include "compute.h"

enum {
    AQL = 0x1000,
    KD = 0x2000,
    CODE = 0x3000,
    ARGS = 0x4000,
    INPUT = 0x5000,
    OUTPUT = 0x6000,
    SIGNAL = 0x7000,
    RPTR = 0x7100,
    ROOT = 0x8000,
    TABLE = 0x9000,
    PM4 = 0xa000,
    DATA = 0xb000,
};

#define VRAM AEMU_MI_VRAM_BASE
#define CFG (PCI_ECAM + 0x8000) /* 00:01.0 */

static uintptr_t mem, db, regs, diag;

#include "psp.h"
#include "smu.h"
#include "media.h"

static void finish(unsigned error) {
    CHECK(wait_status(diag) == (error ? AEMU_ACCEL_FAULT : AEMU_ACCEL_DONE));
    CHECK(read32(diag, AEMU_ACCEL_ERROR) == error);
}

static void compute_queue(unsigned index, uint64_t ring, unsigned bell, unsigned vmid) {
    write32(regs, AEMU_MI_GRBM_GFX_CNTL, 4 + (index << 8));
    write32(diag, AEMU_ACCEL_CMD, AEMU_ACCEL_RESET);
    write32(regs, AEMU_MI_CP_HQD_VMID, vmid);
    write64(regs, AEMU_MI_CP_HQD_PQ_BASE, ring >> 8);
    write32(regs, AEMU_MI_CP_HQD_PQ_CONTROL, 7); /* 1 KiB, 16 AQL slots */
    write32(regs, AEMU_MI_CP_HQD_AQL_CONTROL, index == 0);
    write32(regs, AEMU_MI_CP_HQD_DOORBELL_CONTROL, AEMU_MI_CP_DOORBELL_ENABLE | bell);
    write32(regs, AEMU_MI_CP_HQD_ACTIVE, 1);
}

/* A barrier waiting on guest RAM leaves a queue runnable. Releasing it
 * in D3hot must defer completion until D0. FLR must cancel it entirely. */
static void test_power_reset(void) {
    static _Alignas(64) volatile uint64_t signals[16];
    static _Alignas(256) uint64_t ring[128];
    unsigned msix = find_cap(CFG, 0x11);
    write32(CFG, msix, read32(CFG, msix) | (1u << 31)); /* Keep vector 0 masked. */
    write32(mem, AQL, 0x12345678);
    signals[0] = signals[8] = 1; /* AMD_SIGNAL_KIND_USER */
    ring[0] = 3;                 /* AQL BARRIER_AND */
    ring[1] = (uintptr_t)signals;
    ring[7] = (uintptr_t)(signals + 8);
    for (unsigned reset = 0; reset < 2; reset++) {
        signals[1] = signals[9] = 1;
        compute_queue(0, (uintptr_t)ring, 0, 0);
        write32(diag, AEMU_ACCEL_IRQ_ENABLE, 1);
        write32(db, 0, 0);
        CHECK(read32(diag, AEMU_ACCEL_STATUS) == AEMU_ACCEL_BUSY);
        if (reset) {
            pci_flr(CFG);
        } else {
            pci_power(CFG, 3);
            CHECK(read32(diag, AEMU_ACCEL_STATUS) == UINT32_MAX);
        }
        signals[1] = 0;
        for (unsigned i = 0; i < 1024; i++) {
            CHECK(signals[9] == 1);
        }
        if (!reset) {
            pci_power(CFG, 0);
            finish(0);
            CHECK(!signals[9]);
            CHECK(read32(mem, AQL) == 0x12345678);
            CHECK(read32(regs, AEMU_MI_MSIX_PBA) == 1);
        }
    }
    write32(regs, AEMU_MI_GRBM_GFX_CNTL, 4);
    CHECK(!read32(regs, AEMU_MI_CP_HQD_ACTIVE));
    CHECK(!read32(diag, AEMU_ACCEL_STATUS));
    CHECK(!read32(mem, AQL));
    CHECK(!(read32(CFG, msix) & (1u << 31)));
    CHECK(!read32(regs, AEMU_MI_MSIX_PBA));
}

static void check_output(void) {
    for (unsigned i = 0; i < 64; i++) {
        CHECK(read32(mem, OUTPUT + i * 4) == 3 * i + 7);
        write32(mem, OUTPUT + i * 4, 0);
    }
}

static void test_aql(void) {
    for (unsigned i = 0; i < sizeof(add7_code) / 4; i++) {
        write32(mem, CODE + i * 4, add7_code[i]);
    }
    for (unsigned i = 0; i < 64; i++) {
        write32(mem, INPUT + i * 4, i * 3);
    }
    write64(mem, ARGS, VRAM + INPUT);
    write64(mem, ARGS + 8, VRAM + OUTPUT);
    write64(mem, KD + 8, 16); /* kernarg size */
    write64(mem, KD + 16, CODE - KD);
    write64(mem, KD + 40, 1ull << 32);
    write64(mem, KD + 48, 0x8400af0040ull); /* two user SGPRs */
    write64(mem, KD + 56, 8);               /* kernarg_segment_ptr */
    write64(mem, SIGNAL, 1);                /* AMD_SIGNAL_KIND_USER */
    write64(mem, SIGNAL + 8, 18);
    compute_queue(0, VRAM + AQL, 0, 0);
    write64(regs, AEMU_MI_CP_HQD_RPTR_REPORT, VRAM + RPTR);
    for (unsigned id = 0; id < 18; id++) {
        unsigned off = AQL + (id & 15) * 64;
        write64(mem, off + 8, 0x4000000001ull);
        write64(mem, off + 16, 0x100000001ull);
        write64(mem, off + 32, VRAM + KD);
        write64(mem, off + 40, VRAM + ARGS);
        write64(mem, off + 56, VRAM + SIGNAL);
        write64(mem, off, 0x0001004000010002ull);
        write32(db, 4, 0); /* split 64-bit stores commit low half last */
        write32(db, 0, id);
        finish(0);
        CHECK(read32(mem, RPTR) == id + 1);
        CHECK(read32(mem, SIGNAL + 8) == 17 - id);
        CHECK(read32(diag, AEMU_ACCEL_STEPS_LO) == 8);
        check_output();
    }

    /* Two eight-step kernels share one budget. Retry the unretired
     * packet with the same doorbell after acknowledging the fault. */
    compute_queue(0, VRAM + AQL, 0, 0);
    write64(mem, SIGNAL + 8, 2);
    write32(diag, AEMU_MI_LIMIT, 10);
    write32(db, 0, 1);
    finish(AEMU_ACCEL_LIMIT);
    CHECK(read32(diag, AEMU_ACCEL_STEPS_LO) == 10);
    CHECK(read32(diag, AEMU_ACCEL_COMPLETED) == 1);
    CHECK(read32(mem, SIGNAL + 8) == 1);
    write32(diag, AEMU_ACCEL_CMD, AEMU_ACCEL_ACK);
    write32(db, 0, 1);
    finish(0);
    CHECK(read32(diag, AEMU_ACCEL_STEPS_LO) == 8);
    CHECK(!read32(mem, SIGNAL + 8));
    check_output();
}

static void test_aql_slots(void) {
    enum { POLL = RPTR + 8,
           EVENT = RPTR + 16 };
    compute_queue(0, VRAM + AQL, 0, 0);
    write32(regs, AEMU_MI_CP_HQD_ACTIVE, 0);
    write32(regs, AEMU_MI_CP_HQD_PQ_CONTROL, AEMU_MI_CP_SLOT_WPTR | AEMU_MI_CP_WPP_CLAMP | 7);
    write64(regs, AEMU_MI_CP_HQD_RPTR_REPORT, VRAM + RPTR);
    write64(regs, AEMU_MI_CP_HQD_WPTR_POLL, VRAM + POLL);
    for (unsigned i = 0; i < 128; i += 8) {
        write64(mem, AQL + i, 0);
    }
    write64(mem, RPTR, 0);
    write64(mem, SIGNAL + 8, 1);
    write64(mem, SIGNAL + 16, VRAM + EVENT);
    write32(mem, SIGNAL + 24, 97);
    write64(mem, AQL + 56, VRAM + SIGNAL);
    write32(mem, AQL, 1);      /* INVALID until the first producer publishes */
    write32(mem, AQL + 64, 5); /* OR with no satisfied dependencies */
    write64(mem, POLL, 2);
    write32(regs, AEMU_MI_CP_PQ_WPTR_POLL_CNTL1, 1);
    CHECK(!read32(diag, AEMU_ACCEL_STATUS));
    write32(regs, AEMU_MI_CP_HQD_ACTIVE, 1);
    CHECK(read32(regs, AEMU_MI_CP_HQD_PQ_WPTR) == 32);
    CHECK(read32(diag, AEMU_ACCEL_STATUS) == AEMU_ACCEL_BUSY);
    write32(mem, AQL, 3); /* AND with no unmet dependencies */
    write32(db, 0, 0);    /* an older doorbell cannot rewind the queue */
    for (unsigned n = 0; !read32(mem, RPTR); n++) {
        CHECK(n < 1000000);
    }
    CHECK(read32(mem, AQL) == 1 && !read32(mem, SIGNAL + 8));
    CHECK(read32(mem, EVENT) == 97 && !read32(mem, EVENT + 4));
    write32(diag, AEMU_ACCEL_CMD, AEMU_ACCEL_ACK);
    CHECK(read32(diag, AEMU_ACCEL_STATUS) == AEMU_ACCEL_BUSY);
    CHECK(read32(mem, RPTR) == 1);
    write32(diag, AEMU_ACCEL_CMD, AEMU_ACCEL_RESET);
    CHECK(!read32(regs, AEMU_MI_CP_HQD_ACTIVE));
    CHECK(!read32(regs, AEMU_MI_CP_HQD_PQ_WPTR));
    CHECK(!read32(regs, AEMU_MI_CP_HQD_RPTR_REPORT));
    write64(mem, SIGNAL + 16, 0);

    /* A ready OR may skip an earlier nonzero signal. A malformed user
     * signal must fault before the completion value changes. */
    compute_queue(0, VRAM + AQL, 0, 0);
    write64(mem, SIGNAL + 64, 1);
    write64(mem, SIGNAL + 72, 1);
    write64(mem, AQL + 8, VRAM + SIGNAL + 64);
    write64(mem, AQL + 16, VRAM + SIGNAL);
    write64(mem, AQL + 56, VRAM + SIGNAL + 64);
    write32(mem, AQL, 5);
    write32(db, 0, 0);
    finish(0);
    CHECK(!read32(mem, SIGNAL + 72));
    write64(mem, AQL + 64 + 56, VRAM + SIGNAL + 8);
    write32(mem, AQL + 64, 3);
    write32(db, 0, 1);
    finish(AEMU_ACCEL_BAD_COMMAND);

    /* Reject malformed producer pointers and sub-packet rings. */
    compute_queue(0, VRAM + AQL, 0, 0);
    write32(regs, AEMU_MI_CP_HQD_PQ_CONTROL, 2);
    write32(db, 0, 0);
    finish(AEMU_ACCEL_BAD_COMMAND);
    compute_queue(0, VRAM + AQL, 0, 0);
    write32(regs, AEMU_MI_CP_HQD_PQ_RPTR, 1);
    write32(db, 0, 0);
    finish(AEMU_ACCEL_BAD_COMMAND);
}

#define GPU_ADDR(off) GPU_DWORDS(VRAM + (off))
#include "queues.h"

static void test_pm4(void) {
    /* Feed the same kernel through a compute indirect buffer. */
    static const uint32_t stream[] = {
        ADD7_DISPATCH(VRAM + CODE, VRAM + ARGS),
        PKT3(0x49, 8),
        0,
        2u << 29,
        GPU_ADDR(RPTR),
        0x12345678,
        0x9abcdef0,
        0,
    };
    for (unsigned i = 0; i < sizeof(stream) / 4; i++) {
        write32(mem, PM4 + 256 + i * 4, stream[i]);
    }
    compute_queue(1, VRAM + PM4, 16, 0);
    write32(mem, PM4, PKT3(0x3f, 4));
    write64(mem, PM4 + 4, VRAM + PM4 + 256);
    write32(mem, PM4 + 12, sizeof(stream) / 4);
    write32(db, 16, 4);
    finish(0);
    CHECK(read32(regs, AEMU_MI_CP_HQD_PQ_RPTR) == 4);
    CHECK(read32(mem, RPTR) == 0x12345678 && read32(mem, RPTR + 4) == 0x9abcdef0);
    check_output();

    /* Restore a queue with pending work before its first doorbell. */
    write32(regs, AEMU_MI_CP_HQD_ACTIVE, 0);
    write32(mem, PM4 + 16, 0x80000000); /* type 2 NOP */
    write64(regs, AEMU_MI_CP_HQD_PQ_WPTR, 5);
    CHECK(read32(regs, AEMU_MI_CP_HQD_PQ_RPTR) == 4);
    write32(regs, AEMU_MI_CP_HQD_ACTIVE, 1);
    finish(0);
    CHECK(read32(regs, AEMU_MI_CP_HQD_PQ_RPTR) == 5);

    /* Reconstruct the high half of a restored read position, then
     * cross another low word boundary using low-first MMIO writes. */
    write32(regs, AEMU_MI_CP_HQD_ACTIVE, 0);
    write32(mem, PM4 + 1016, 0x80000000);
    write32(mem, PM4 + 1020, 0x80000000);
    write32(regs, AEMU_MI_CP_HQD_PQ_RPTR, UINT32_MAX - 1);
    write64(regs, AEMU_MI_CP_HQD_PQ_WPTR, (UINT64_C(2) << 32) - 1);
    write32(regs, AEMU_MI_CP_HQD_ACTIVE, 1);
    finish(0);
    CHECK(read32(regs, AEMU_MI_CP_HQD_PQ_RPTR) == UINT32_MAX);
    write64(regs, AEMU_MI_CP_HQD_PQ_WPTR, UINT64_C(2) << 32);
    finish(0);
    CHECK(!read32(regs, AEMU_MI_CP_HQD_PQ_RPTR));
    CHECK(read32(regs, AEMU_MI_CP_HQD_PQ_WPTR_HI) == 2);
}

static void test_sdma_restore(void) {
    /* Restore RLC0 with a nonzero upper pointer, then suspend and
     * resume it using the same register sequence as the Linux driver. */
    uintptr_t rlc = regs + AEMU_MI_SDMA(0x130) - AEMU_MI_SDMA_RB_CNTL;
    unsigned control = 10 << 1;
    write32(regs, AEMU_MI_SELECT_SDMA, 2);
    write32(rlc, AEMU_MI_SDMA_RB_CNTL, control);
    CHECK(read32(rlc, AEMU_MI_SDMA_CONTEXT_STATUS) & 4);
    write64(rlc, AEMU_MI_SDMA_RPTR, UINT64_C(1) << 32);
    write32(rlc, AEMU_MI_SDMA_MINOR_PTR_UPDATE, 1);
    write64(rlc, AEMU_MI_SDMA_WPTR, (UINT64_C(1) << 32) + 16);
    write32(rlc, AEMU_MI_SDMA_MINOR_PTR_UPDATE, 0);
    CHECK(read32(rlc, AEMU_MI_SDMA_WPTR_HI) == 1);
    write64(rlc, AEMU_MI_SDMA_RB_BASE, (VRAM + DATA) >> 8);
    write32(mem, DATA, 5); /* FENCE */
    write64(mem, DATA + 4, VRAM + RPTR);
    write32(mem, DATA + 12, 0xf00d);
    write32(rlc, AEMU_MI_SDMA_RB_CNTL, control | AEMU_MI_SDMA_RB_ENABLE);
    finish(0);
    CHECK(read32(mem, RPTR) == 0xf00d);
    write32(rlc, AEMU_MI_SDMA_RB_CNTL, control);
    CHECK(read32(rlc, AEMU_MI_SDMA_CONTEXT_STATUS) & 4);
    CHECK(read32(rlc, AEMU_MI_SDMA_RPTR) == 16 && read32(rlc, AEMU_MI_SDMA_RPTR_HI) == 1);
    write32(rlc, AEMU_MI_SDMA_RB_CNTL, control | AEMU_MI_SDMA_RB_ENABLE);
    CHECK(!read32(diag, AEMU_ACCEL_STATUS));
    CHECK(read32(rlc, AEMU_MI_SDMA_RPTR) == 16 && read32(rlc, AEMU_MI_SDMA_RPTR_HI) == 1);
    write32(diag, AEMU_ACCEL_CMD, AEMU_ACCEL_RESET);
    CHECK(!read32(rlc, AEMU_MI_SDMA_RPTR_HI));
    write32(regs, AEMU_MI_SELECT_SDMA, 0);
}

static void test_sdma(void) {
    /* Block a compute queue on an AND barrier; SDMA unblocks it. */
    write64(mem, SIGNAL + 8, 1);
    write64(mem, SIGNAL + 64, 1);
    write64(mem, SIGNAL + 72, 1);
    compute_queue(0, VRAM + AQL, 0, 0);
    for (unsigned i = 0; i < 64; i += 8) {
        write64(mem, AQL + i, 0);
    }
    write64(mem, AQL, 3);
    write64(mem, AQL + 8, VRAM + SIGNAL);
    write64(mem, AQL + 56, VRAM + SIGNAL + 64);
    write32(db, 0, 0);
    CHECK(read32(diag, AEMU_ACCEL_STATUS) == AEMU_ACCEL_BUSY);

    /* Configure the graphics ring and MSI-X vector 64. */
    static _Alignas(4096) uint32_t ring[1024];
    static uint8_t src[5003], dst[5003];
    unsigned cap = find_cap(CFG, 0x11);
    unsigned control = read32(CFG, cap);
    CHECK(((control >> 16) & 0x7ff) + 1 == AEMU_MI_MSIX_VECTORS);
    CHECK(read32(CFG, cap + 4) == (AEMU_MI_MSIX_TABLE | 5));
    unsigned entry = AEMU_MI_MSIX_TABLE + 64 * 16;
    enable_msi_receiver();
    write64(regs, entry, PCI_MSI);
    write32(regs, entry + 8, 81);
    write32(regs, entry + 12, 1);
    write32(CFG, cap, control | (1u << 31));
    write32(regs, AEMU_MI_SELECT_SDMA, 1);
    write64(regs, AEMU_MI_SDMA_RB_BASE, (uintptr_t)ring >> 8);
    write32(regs, AEMU_MI_SDMA_RPTR_ADDR_HI, VRAM >> 32);
    write32(regs, AEMU_MI_SDMA_RPTR_ADDR, RPTR);
    write32(regs, AEMU_MI_SDMA_DOORBELL_OFF, 8);
    write32(regs, AEMU_MI_SDMA_DOORBELL, AEMU_MI_SDMA_DOORBELL_ENABLE);
    write32(regs, AEMU_MI_SDMA_RB_CNTL, AEMU_MI_SDMA_RB_ENABLE | (10 << 1) | AEMU_MI_SDMA_RPTR_WRITEBACK);
    for (unsigned i = 0; i < sizeof(src); i++) {
        src[i] = i * 37;
    }
    uint32_t commands[] = {
        1,
        sizeof(src) - 1,
        0,
        (uintptr_t)src,
        0,
        GPU_ADDR(DATA + 3),
        1,
        sizeof(src) - 1,
        0,
        GPU_ADDR(DATA + 3),
        (uintptr_t)dst,
        0,
        5,
        GPU_ADDR(DATA + 0x2000),
        0x12345678, /* FENCE */
        10 | (47u << 25),
        GPU_ADDR(SIGNAL + 8),
        ~0u,
        ~0u,
        0,
        0,
        0, /* ATOMIC_ADD64 */
        6,
        0x123, /* TRAP */
    };
    for (unsigned i = 0; i < sizeof(commands) / 4; i++) {
        ring[i] = commands[i];
    }
    write32(db, 8, sizeof(commands));
    finish(0);
    CHECK(read32(mem, RPTR) == sizeof(commands));
    CHECK(read32(mem, DATA + 0x2000) == 0x12345678);
    CHECK(read32(diag, AEMU_ACCEL_DETAIL) == 0x123);
    CHECK(read32(regs, AEMU_MI_MSIX_PBA + 8) == 1 && !msi_pending());
    write32(regs, entry + 12, 0);
    CHECK(!read32(regs, AEMU_MI_MSIX_PBA + 8) && msi_pending());
    write32(CFG, cap, control);
    for (unsigned i = 0; i < sizeof(src); i++) {
        CHECK(src[i] == dst[i]);
    }
    /* Bus master disable must prevent even a command fetch in host RAM. */
    write32(CFG, 4, 2);
    write32(db, 8, sizeof(commands) + 4);
    finish(AEMU_ACCEL_DMA_ERROR);
    CHECK(read32(diag, AEMU_ACCEL_FAULT_LO) == (uintptr_t)ring + sizeof(commands));
    write32(CFG, 4, 6 | 0x20000000);
    write32(diag, AEMU_ACCEL_CMD, AEMU_ACCEL_RESET);
    write32(regs, AEMU_MI_SELECT_SDMA, 0);
    finish(0);
    CHECK(!read32(mem, SIGNAL + 72));
}

static void test_vm(void) {
    /* VMID 1: two levels, system RAM for inputs, VRAM for everything
     * else. A 16-byte kernarg load straddles two discontiguous pages. */
    static _Alignas(4096) uint32_t input[1024];
    unsigned read = AEMU_MI_PTE_VALID | AEMU_MI_PTE_READ;
    unsigned rw = read | AEMU_MI_PTE_WRITE;
    for (unsigned i = 0; i < 64; i++) {
        input[i] = i * 3;
    }
    write64(mem, ROOT, (VRAM + TABLE) | AEMU_MI_PTE_VALID);
    write64(mem, TABLE + 8, (VRAM + AQL) | read);
    write64(mem, TABLE + 16, (VRAM + KD) | read);
    write64(mem, TABLE + 24, (VRAM + CODE) | read);
    write64(mem, TABLE + 32, (VRAM + ARGS) | read);
    write64(mem, TABLE + 40, (VRAM + DATA) | read);
    write64(mem, TABLE + 48, (uintptr_t)input | read | AEMU_MI_PTE_SYSTEM);
    write64(mem, TABLE + 56, (VRAM + OUTPUT) | rw);
    write64(mem, ARGS + 4088, 0x6000);
    write64(mem, DATA, 0x7000);
    write64(mem, AQL, 0x0001004000010002ull);
    write64(mem, AQL + 8, 0x4000000001ull);
    write64(mem, AQL + 16, 0x100000001ull);
    write64(mem, AQL + 32, KD);
    write64(mem, AQL + 40, ARGS + 4088);
    write64(mem, AQL + 56, 0);
    write64(regs, AEMU_MI_VM_BASE(1), (VRAM + ROOT) | AEMU_MI_PTE_VALID);
    write64(regs, AEMU_MI_VM_END(1), 0xff);
    write32(regs, AEMU_MI_VM_CNTL(1), 3);
    compute_queue(0, AQL, 0, 1);
    write32(db, 0, 0);
    finish(AEMU_ACCEL_DMA_ERROR);
    CHECK(read32(diag, AEMU_ACCEL_FAULT_LO) == CODE);
    CHECK(read32(diag, AEMU_ACCEL_DETAIL) == AEMU_MI_PTE_EXEC);
    write64(mem, TABLE + 24, (VRAM + CODE) | read | AEMU_MI_PTE_EXEC);
    compute_queue(0, AQL, 0, 1);
    write32(db, 0, 0);
    finish(0);
    check_output();
    /* Reject producer overruns rather than replaying stale packets. */
    write32(db, 0, 17);
    finish(AEMU_ACCEL_BAD_COMMAND);
}

static void test_sdma_vm(void) {
    /* Graphics VMID 2 is disabled. Only MMHUB VMID 2 can fetch this
     * ring. The first FENCE must fault on the read-only destination. */
    uintptr_t mmhub = regs + AEMU_MI_MMHUB_OFFSET;
    unsigned read = AEMU_MI_PTE_VALID | AEMU_MI_PTE_READ;
    unsigned gfx_fault = read32(regs, AEMU_MI_VM_FAULT_STATUS);
    write32(mmhub, AEMU_MI_VM_FAULT_CNTL, 1); /* Clear the bus-master fault. */
    CHECK(!read32(mmhub, AEMU_MI_VM_FAULT_STATUS));
    write64(mem, ROOT + 8, (VRAM + DATA) | read);
    write64(mem, ROOT + 16, (VRAM + OUTPUT) | read);
    write32(mem, DATA, 5);
    write64(mem, DATA + 4, 0x2000);
    write32(mem, DATA + 12, 0x1234);
    write64(mmhub, AEMU_MI_VM_BASE(2), (VRAM + ROOT) | AEMU_MI_PTE_VALID);
    write64(mmhub, AEMU_MI_VM_END(2), 2);
    write32(mmhub, AEMU_MI_VM_CNTL(2), 1);
    CHECK(!read32(regs, AEMU_MI_VM_CNTL(2)));
    write32(regs, AEMU_MI_SELECT_SDMA, 1);
    write64(regs, AEMU_MI_SDMA_RB_BASE, 0x1000 >> 8);
    write32(regs, AEMU_MI_SDMA_RB_CNTL, AEMU_MI_SDMA_RB_ENABLE | (10 << 1) | (2 << 24));
    write64(regs, AEMU_MI_SDMA_WPTR, 16);
    finish(AEMU_ACCEL_DMA_ERROR);
    CHECK(read32(diag, AEMU_ACCEL_FAULT_LO) == 0x2000);
    CHECK(read32(diag, AEMU_ACCEL_DETAIL) == AEMU_MI_PTE_WRITE);
    CHECK(((read32(mmhub, AEMU_MI_VM_FAULT_STATUS) >> 20) & 15) == 2);
    CHECK(read32(regs, AEMU_MI_VM_FAULT_STATUS) == gfx_fault);
    CHECK(!read32(mem, OUTPUT));
    write32(diag, AEMU_ACCEL_CMD, AEMU_ACCEL_ACK);
    write64(mem, ROOT + 16, (VRAM + OUTPUT) | read | AEMU_MI_PTE_WRITE);
    write64(regs, AEMU_MI_SDMA_WPTR, 16);
    finish(0);
    CHECK(read32(mem, OUTPUT) == 0x1234);
    write32(diag, AEMU_ACCEL_CMD, AEMU_ACCEL_RESET);
    write32(regs, AEMU_MI_SELECT_SDMA, 0);
}

static void test_mi300x_pci(void) {
    CHECK(read32(CFG, 0) == AEMU_MI300X_ID);
    CHECK((read32(CFG, 8) >> 8) == 0x038000);
    mem = pci_bar(CFG, 0, AEMU_MI_BAR0_SIZE, true);
    db = pci_bar(CFG, 2, AEMU_MI_BAR2_SIZE, true);
    regs = pci_bar(CFG, 5, AEMU_MI_BAR5_SIZE, false);
    diag = regs + AEMU_MI_DIAGNOSTIC;
    write32(CFG, 4, 6);
    CHECK(read32(diag, AEMU_ACCEL_ID) == AEMU_MI300X_ID);
    CHECK(read32(regs, 0xde3 * 4) == 192 * 1024);
#if UINTPTR_MAX > UINT32_MAX
    /* Native 64-bit BAR5 accesses must reach both halves of a register pair. */
    volatile uint64_t* queue_ptr =
        (volatile uint64_t*)(regs + AEMU_MI_DIAGNOSTIC + AEMU_MI_QUEUE_LO);
    const uint64_t wide = UINT64_C(0x1122334455667788);
    *queue_ptr = wide;
    __asm__ volatile("" ::: "memory");
    CHECK(*queue_ptr == wide);
    CHECK(read32(diag, AEMU_MI_QUEUE_LO) == (uint32_t)wide);
    CHECK(read32(diag, AEMU_MI_QUEUE_HI) == (uint32_t)(wide >> 32));
    write32(diag, AEMU_MI_QUEUE_LO, 0);
    write32(diag, AEMU_MI_QUEUE_HI, 0);
#endif
    write32(regs, AEMU_MI_VRAM_PAGE, AEMU_MI_VRAM_SIZE / AEMU_MI_BAR0_SIZE - 1);
    CHECK(read32(mem, AEMU_MI_BAR0_SIZE - 65536) == 0x28211407);
    write32(regs, 0, 0xffff0000u);
    write32(regs, 24, (AEMU_MI_VRAM_SIZE - 65536) >> 31);
    CHECK(read32(regs, 4) == 0x28211407);
    write32(regs, AEMU_MI_VRAM_PAGE, 0);
    test_power_reset();
    test_psp();
    test_smu();
    test_aql();
    test_aql_slots();
    test_pm4();
    test_sdma_restore();
    test_sdma();
    test_vm();
    test_sdma_vm();
    test_scheduler();
    test_media();
}
