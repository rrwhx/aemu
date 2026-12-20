/* Exercise GEM, SDMA and compute command submission through libdrm_amdgpu. */
#include <amdgpu.h>
#include <amdgpu_drm.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "aemu/accelerator.h"
#include "../mi300x/compute.h"

enum { BO_SIZE = 1024 * 1024 };

#define CHECK(call)                      \
    do {                                 \
        int rc = (call);                 \
        printf("%s rc=%d\n", #call, rc); \
        if (rc) {                        \
            goto out;                    \
        }                                \
    } while (0)

/* A preferred heap alone does not establish where the BO resides. Linux
 * reports per-file VRAM residency in KiB through the amdgpu fdinfo hook. */
static int64_t vram_kib(amdgpu_device_handle device) {
    char filename[64], line[256];
    int64_t kib = -1;

    snprintf(filename, sizeof(filename), "/proc/self/fdinfo/%d",
             amdgpu_device_get_fd(device));
    FILE* f = fopen(filename, "r");
    if (!f) {
        perror(filename);
        return -1;
    }
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "drm-memory-vram: %" SCNd64 " KiB", &kib) == 1) {
            break;
        }
    }
    fclose(f);
    printf("VRAM resident=%" PRId64 " KiB\n", kib);
    return kib;
}

static uint32_t pattern(unsigned index) {
    return index * 2654435761u ^ 0xa3c68459u;
}

static bool submit(amdgpu_context_handle ctx, amdgpu_bo_list_handle list,
                   unsigned ip, uint64_t va, unsigned dwords) {
    struct amdgpu_cs_ib_info ib = {.ib_mc_address = va, .size = dwords};
    struct amdgpu_cs_request request = {
        .ip_type = ip,
        .resources = list,
        .number_of_ibs = 1,
        .ibs = &ib,
    };
    uint32_t expired = 0;

    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    CHECK(amdgpu_cs_submit(ctx, 0, &request, 1));
    struct amdgpu_cs_fence fence = {
        .context = ctx,
        .ip_type = ip,
        .fence = request.seq_no,
    };
    CHECK(amdgpu_cs_query_fence_status(&fence, 5000000000ULL, 0, &expired));
    printf("ip=%u fence=%" PRIu64 " signaled=%u\n", ip, request.seq_no, expired);
    return expired != 0;
out:
    return false;
}

/* Reuse the same indirect buffer only after the SDMA fence has signaled.
 * The compute kernel reads the input produced by SDMA. */
static bool run_queues(amdgpu_context_handle ctx, amdgpu_bo_list_handle list,
                       uint64_t va, uint8_t* cpu) {
    enum { CODE = 0x1000,
           ARGS = 0x2000,
           INPUT = 0x2100,
           OUTPUT = 0x2200 };
    volatile uint32_t* input = (uint32_t*)(cpu + INPUT);
    volatile uint32_t* output = (uint32_t*)(cpu + OUTPUT);
    /* SDMA WRITE_LINEAR, 64 dwords and four NOPs for 32-byte alignment. */
    uint32_t sdma[72] = {2, GPU_DWORDS(va + INPUT), 63};
    const uint64_t args[] = {va + INPUT, va + OUTPUT};
    const uint32_t pm4[] = {
        ADD7_DISPATCH(va + CODE, va + ARGS),
        0xffff1000,
        0xffff1000, /* single-dword NOPs */
    };

    for (unsigned i = 0; i < 64; i++) {
        sdma[4 + i] = 3 * i;
        input[i] = 0xaaaaaaaa;
        output[i] = 0xbbbbbbbb;
    }
    memcpy(cpu, sdma, sizeof(sdma));
    if (!submit(ctx, list, AMDGPU_HW_IP_DMA, va, sizeof(sdma) / 4)) {
        return false;
    }
    for (unsigned i = 0; i < 64; i++) {
        if (input[i] != 3 * i) {
            printf("SDMA mismatch at word %u\n", i);
            return false;
        }
    }
    puts("AEMU_MI_DRM_SDMA_OK");

    memcpy(cpu + ARGS, args, sizeof(args));
    memcpy(cpu + CODE, add7_code, sizeof(add7_code));
    memcpy(cpu, pm4, sizeof(pm4));
    if (!submit(ctx, list, AMDGPU_HW_IP_COMPUTE, va, sizeof(pm4) / 4)) {
        return false;
    }
    for (unsigned i = 0; i < 64; i++) {
        if (output[i] != 3 * i + 7) {
            printf("Compute mismatch at word %u\n", i);
            return false;
        }
    }
    puts("AEMU_MI_DRM_COMPUTE_OK");
    return true;
}

static bool check_submission(amdgpu_device_handle device, amdgpu_bo_handle bo,
                             void* mapped) {
    amdgpu_va_handle range = NULL;
    amdgpu_context_handle ctx = NULL;
    amdgpu_bo_list_handle list = NULL;
    unsigned flags = AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_WRITEABLE |
                     AMDGPU_VM_PAGE_EXECUTABLE;
    bool bound = false, passed = false;
    uint64_t va;

    CHECK(amdgpu_va_range_alloc(device, amdgpu_gpu_va_range_general,
                                BO_SIZE, 4096, 0, &va, &range, 0));
    CHECK(amdgpu_bo_va_op(bo, 0, BO_SIZE, va, flags, AMDGPU_VA_OP_MAP));
    bound = true;
    CHECK(amdgpu_cs_ctx_create(device, &ctx));
    CHECK(amdgpu_bo_list_create(device, 1, &bo, NULL, &list));
    passed = run_queues(ctx, list, va, mapped);
out:
    if (list) {
        passed &= !amdgpu_bo_list_destroy(list);
    }
    if (ctx) {
        passed &= !amdgpu_cs_ctx_free(ctx);
    }
    if (bound) {
        passed &= !amdgpu_bo_va_op(bo, 0, BO_SIZE, va, 0, AMDGPU_VA_OP_UNMAP);
    }
    if (range) {
        passed &= !amdgpu_va_range_free(range);
    }
    return passed;
}

static bool check_vram(amdgpu_device_handle device) {
    struct amdgpu_bo_alloc_request req = {
        .alloc_size = BO_SIZE,
        .phys_alignment = 4096,
        .preferred_heap = AMDGPU_GEM_DOMAIN_VRAM,
        .flags = AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
    };
    struct amdgpu_bo_info info;
    amdgpu_bo_handle bo = NULL;
    int64_t before = vram_kib(device);
    bool passed = false;
    void* mapped;

    CHECK(amdgpu_bo_alloc(device, &req, &bo));
    CHECK(amdgpu_bo_query_info(bo, &info));
    if (info.alloc_size != BO_SIZE || !(info.preferred_heap & req.preferred_heap)) {
        printf("Unexpected BO bytes=%" PRIu64 " heap=%x\n",
               info.alloc_size, info.preferred_heap);
        goto out;
    }
    CHECK(amdgpu_bo_cpu_map(bo, &mapped));
    volatile uint32_t* words = mapped;
    for (unsigned i = 0; i < BO_SIZE / 4; i++) {
        words[i] = pattern(i);
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    CHECK(amdgpu_bo_cpu_unmap(bo));

    CHECK(amdgpu_bo_cpu_map(bo, &mapped));
    words = mapped;
    unsigned i;
    for (i = 0; i < BO_SIZE / 4; i++) {
        uint32_t value = words[i];
        if (value != pattern(i)) {
            printf("VRAM word %u got %08x expected %08x\n", i, value, pattern(i));
            break;
        }
    }
    int64_t after = vram_kib(device);
    if (i == BO_SIZE / 4 && before >= 0 && after - before >= BO_SIZE / 1024) {
        passed = check_submission(device, bo, mapped);
    }
    passed &= !amdgpu_bo_cpu_unmap(bo);
out:
    if (bo) {
        int rc = amdgpu_bo_free(bo);
        printf("amdgpu_bo_free rc=%d\n", rc);
        passed &= !rc;
    }
    return passed;
}

bool probe_drm(void) {
    amdgpu_device_handle device = NULL;
    struct amdgpu_gpu_info gpu;
    struct amdgpu_heap_info total, visible;
    uint32_t major, minor;
    bool passed = false;

    /* The first render node belongs to the physical function. Additional
     * nodes can represent compute partitions of the same MI300X. */
    int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        perror("open /dev/dri/renderD128");
        return false;
    }
    CHECK(amdgpu_device_initialize(fd, &major, &minor, &device));
    CHECK(amdgpu_query_gpu_info(device, &gpu));
    CHECK(amdgpu_query_heap_info(device, AMDGPU_GEM_DOMAIN_VRAM, 0, &total));
    CHECK(amdgpu_query_heap_info(device, AMDGPU_GEM_DOMAIN_VRAM,
                                 AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED, &visible));
    const char* name = amdgpu_get_marketing_name(device);
    printf("DRM %u.%u device=%04x name=%s VRAM=%" PRIu64 " visible=%" PRIu64 "\n",
           major, minor, gpu.asic_id, name ? name : "unknown",
           total.heap_size, visible.heap_size);
    passed = gpu.asic_id == (AEMU_MI300X_ID >> 16) &&
             visible.heap_size >= BO_SIZE && check_vram(device);
out:
    if (device) {
        int rc = amdgpu_device_deinitialize(device);
        printf("amdgpu_device_deinitialize rc=%d\n", rc);
        passed &= !rc;
    }
    return close(fd) == 0 && passed;
}
