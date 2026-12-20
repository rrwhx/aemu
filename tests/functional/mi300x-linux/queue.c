/* Submit a linked gfx942 kernel through the Linux KFD user queue API. */
#include <elf.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

struct kfd_ioctl_dbg_trap_args;
#include <hsakmt/hsakmt.h>

#include "aemu/accelerator.h"
#include "gemm.h"
#include "hsaco.h"

enum { PAGE_BYTES = 4096,
       PACKETS = 128,
       RING_BYTES = PACKETS * AQL_PACKET_SIZE };

struct Allocation {
    void* address;
    size_t size;
};

struct Pointers {
    _Alignas(64) HSAuint64 read;
    _Alignas(64) HSAuint64 write;
};

struct Dispatch {
    _Alignas(PAGE_BYTES) uint8_t image[HSACO_SIZE];
    _Alignas(64) struct {
        uint64_t kind;
        int64_t value;
    } signal;
    struct GemmBuffers buffers;
};

static bool success(const char* call, HSAKMT_STATUS status) {
    if (status != HSAKMT_STATUS_SUCCESS) {
        printf("%s returned %u\n", call, (unsigned)status);
        return false;
    }
    return true;
}

#define KMT(call) success(#call, call)

static bool allocate(struct Allocation* mem, size_t size, bool executable) {
    HsaMemFlags flags = {0};
    HSAuint64 alternate = 0;
    void* address = NULL;

    flags.ui32.NonPaged = 1;
    flags.ui32.HostAccess = 1;
    flags.ui32.ExecuteAccess = executable;
    if (!KMT(hsaKmtAllocMemory(0, size, flags, &address))) {
        return false;
    }
    if (!KMT(hsaKmtMapMemoryToGPU(address, size, &alternate))) {
        KMT(hsaKmtFreeMemory(address, size));
        return false;
    }
    *mem = (struct Allocation){address, size};
    if (alternate && alternate != (uintptr_t)address) {
        puts("The MI300X test needs a shared CPU and GPU address");
        return false;
    }
    memset(address, 0, size);
    return true;
}

static bool release(struct Allocation* mem) {
    if (!mem->address) {
        return true;
    }
    bool ok = KMT(hsaKmtUnmapMemoryToGPU(mem->address));
    return KMT(hsaKmtFreeMemory(mem->address, mem->size)) && ok;
}

static bool dispatch(HsaQueueResource* q, uint32_t* ring, struct Dispatch* d, uint32_t kd) {
    gemm_prepare(&d->buffers);
    d->signal.kind = 1; /* AMD_SIGNAL_KIND_USER */
    d->signal.value = 1;

    /* The write index is one past the packet. The doorbell carries the
     * index of the last published packet. No kernel driver call submits it. */
    *q->Queue_write_ptr_aql = 1;
    hsaco_dispatch(ring, d->image, (uintptr_t)d->image, kd,
                   (uintptr_t)&d->buffers.args, (uintptr_t)&d->signal, GEMM_ROWS);
    __atomic_store_n(q->Queue_DoorBell_aql, 0, __ATOMIC_RELEASE);

    for (unsigned i = 0; i < 1000; i++) {
        if (__atomic_load_n(&d->signal.value, __ATOMIC_ACQUIRE) == 0 &&
            __atomic_load_n(q->Queue_read_ptr_aql, __ATOMIC_ACQUIRE) == 1) {
            bool correct = gemm_check(d->buffers.out);
            printf("KFD GEMM signal=0 read=1 elements=%u match=%u\n",
                   GEMM_ROWS * GEMM_COLS, correct);
            return correct;
        }
        usleep(1000);
    }
    printf("KFD GEMM timeout signal=%lld read=%llu\n", (long long)d->signal.value,
           (unsigned long long)*q->Queue_read_ptr_aql);
    return false;
}

static bool test_node(unsigned node) {
    struct Allocation ptrs = {0}, packets = {0}, data = {0};
    struct HsacoSymbol symbol = {.name = "gemm.kd"};
    bool ok = false;

    /* KFD validates exact buffer mappings. The read and write pointers
     * share one page. The ring must occupy its own allocation. */
    if (!allocate(&ptrs, PAGE_BYTES, false) || !allocate(&packets, RING_BYTES, false) ||
        !allocate(&data, sizeof(struct Dispatch), true)) {
        goto out;
    }
    struct Dispatch* d = data.address;
    if (hsaco_load(d->image, (uintptr_t)d->image, &symbol, 1) < 0) {
        goto out;
    }
    uint32_t kernarg_size;
    memcpy(&kernarg_size, d->image + symbol.offset + 8, sizeof(kernarg_size));
    if (kernarg_size > sizeof(d->buffers.args)) {
        printf("Unexpected kernarg segment size %u\n", kernarg_size);
        goto out;
    }
    struct Pointers* indices = ptrs.address;
    HsaQueueResource q = {
        .Queue_read_ptr_aql = &indices->read,
        .Queue_write_ptr_aql = &indices->write,
    };
    uint32_t* ring = packets.address;
    for (unsigned i = 0; i < PACKETS; ++i) {
        ring[i * (AQL_PACKET_SIZE / sizeof(*ring))] = 1; /* HSA_PACKET_TYPE_INVALID */
    }
    if (!KMT(hsaKmtCreateQueue(node, HSA_QUEUE_COMPUTE_AQL, 100, HSA_QUEUE_PRIORITY_NORMAL,
                               ring, RING_BYTES, NULL, &q))) {
        goto out;
    }
    puts("AEMU_MI_KFD_QUEUE_OK");
    ok = dispatch(&q, ring, d, symbol.offset);
    ok &= KMT(hsaKmtDestroyQueue(q.QueueId));
out:
    ok &= release(&data);
    ok &= release(&packets);
    ok &= release(&ptrs);
    return ok;
}

bool probe_queue(void) {
    HsaSystemProperties system;
    bool ok = false;

    if (!KMT(hsaKmtOpenKFD())) {
        return false;
    }
    if (KMT(hsaKmtAcquireSystemProperties(&system))) {
        for (unsigned i = 0; i < system.NumNodes; i++) {
            HsaNodeProperties node;
            if (!KMT(hsaKmtGetNodeProperties(i, &node))) {
                break;
            }
            uint32_t id = ((uint32_t)node.DeviceId << 16) | node.VendorId;
            if (node.NumFComputeCores && id == AEMU_MI300X_ID) {
                ok = test_node(i);
                break;
            }
        }
        ok &= KMT(hsaKmtReleaseSystemProperties());
    }
    ok &= KMT(hsaKmtCloseKFD());
    return ok;
}
