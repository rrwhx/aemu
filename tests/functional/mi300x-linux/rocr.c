/* Exercise the distribution ROCr loader, allocator, AQL queue and signals.
 * Run as a child of the guest probe so errors cannot take down PID 1. */
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <hsa/hsa.h>
#include <hsa/hsa_ext_amd.h>
#include "gemm.h"

#define HSA(expr)                                                        \
    do {                                                                 \
        hsa_status_t rc = (expr);                                        \
        if (rc != HSA_STATUS_SUCCESS) {                                  \
            const char* text = NULL;                                     \
            hsa_status_string(rc, &text);                                \
            printf("%s failed (%#x) %s\n", #expr, rc, text ? text : ""); \
            exit(1);                                                     \
        }                                                                \
    } while (0)

typedef struct Agents {
    hsa_agent_t cpu, gpu;
} Agents;

static hsa_status_t visit_agent(hsa_agent_t agent, void* opaque) {
    Agents* agents = opaque;
    hsa_device_type_t type;
    char name[64];

    HSA(hsa_agent_get_info(agent, HSA_AGENT_INFO_DEVICE, &type));
    HSA(hsa_agent_get_info(agent, HSA_AGENT_INFO_NAME, name));
    if (type == HSA_DEVICE_TYPE_CPU) {
        agents->cpu = agent;
    } else if (type == HSA_DEVICE_TYPE_GPU && !strcmp(name, "gfx942")) {
        agents->gpu = agent;
    }
    return HSA_STATUS_SUCCESS;
}

static hsa_status_t visit_region(hsa_region_t region, void* opaque) {
    hsa_region_t* kernarg = opaque;
    hsa_region_segment_t seg;
    uint32_t flags;

    HSA(hsa_region_get_info(region, HSA_REGION_INFO_SEGMENT, &seg));
    if (seg == HSA_REGION_SEGMENT_GLOBAL) {
        HSA(hsa_region_get_info(region, HSA_REGION_INFO_GLOBAL_FLAGS, &flags));
        if (flags & HSA_REGION_GLOBAL_FLAG_KERNARG) {
            *kernarg = region;
        }
    }
    return HSA_STATUS_SUCCESS;
}

static bool dispatch(hsa_agent_t gpu, hsa_region_t kernarg, hsa_executable_symbol_t symbol) {
    /* Keep argument storage and test matrices in a single fine-grained
     * allocation. The GPU sees the same virtual addresses as the CPU. */
    struct GemmBuffers* buf;
    uint32_t bytes;
    hsa_kernel_dispatch_packet_t packet = {
        .workgroup_size_x = 64,
        .workgroup_size_y = 1,
        .workgroup_size_z = 1,
        .grid_size_x = GEMM_ROWS * GEMM_COLS,
        .grid_size_y = 1,
        .grid_size_z = 1,
    };
    HSA(hsa_executable_symbol_get_info(symbol, HSA_EXECUTABLE_SYMBOL_INFO_KERNEL_OBJECT,
                                       &packet.kernel_object));
    HSA(hsa_executable_symbol_get_info(symbol, HSA_EXECUTABLE_SYMBOL_INFO_KERNEL_KERNARG_SEGMENT_SIZE,
                                       &bytes));
    HSA(hsa_executable_symbol_get_info(symbol, HSA_EXECUTABLE_SYMBOL_INFO_KERNEL_GROUP_SEGMENT_SIZE,
                                       &packet.group_segment_size));
    HSA(hsa_executable_symbol_get_info(symbol, HSA_EXECUTABLE_SYMBOL_INFO_KERNEL_PRIVATE_SEGMENT_SIZE,
                                       &packet.private_segment_size));
    if (bytes > sizeof(buf->args)) {
        printf("Unexpected kernarg segment size %u\n", bytes);
        return false;
    }
    HSA(hsa_memory_allocate(kernarg, sizeof(*buf), (void**)&buf));
    HSA(hsa_amd_agents_allow_access(1, &gpu, NULL, buf));
    gemm_prepare(buf);
    packet.kernarg_address = &buf->args;

    hsa_queue_t* queue;
    HSA(hsa_queue_create(gpu, 128, HSA_QUEUE_TYPE_MULTI, NULL, NULL,
                         packet.private_segment_size, packet.group_segment_size, &queue));
    HSA(hsa_signal_create(1, 0, NULL, &packet.completion_signal));
    uint64_t slot = hsa_queue_add_write_index_relaxed(queue, 1);
    hsa_kernel_dispatch_packet_t* ring = queue->base_address;
    hsa_kernel_dispatch_packet_t* p = ring + (slot & (queue->size - 1));
    /* Publish header and 1D setup together, after the packet body. */
    memcpy((uint8_t*)p + 4, (uint8_t*)&packet + 4, sizeof(packet) - 4);
    uint32_t header = (1u << 16) | HSA_PACKET_TYPE_KERNEL_DISPATCH |
                      (HSA_FENCE_SCOPE_SYSTEM << HSA_PACKET_HEADER_ACQUIRE_FENCE_SCOPE) |
                      (HSA_FENCE_SCOPE_SYSTEM << HSA_PACKET_HEADER_RELEASE_FENCE_SCOPE);
    __atomic_store_n((uint32_t*)p, header, __ATOMIC_RELEASE);
    hsa_signal_store_screlease(queue->doorbell_signal, slot);

    uint64_t frequency;
    HSA(hsa_system_get_info(HSA_SYSTEM_INFO_TIMESTAMP_FREQUENCY, &frequency));
    hsa_signal_value_t value = hsa_signal_wait_scacquire(packet.completion_signal,
                                                         HSA_SIGNAL_CONDITION_LT, 1, 10 * frequency, HSA_WAIT_STATE_ACTIVE);
    printf("ROCr gfx942 gemm slot=%" PRIu64 " signal=%" PRId64 "\n", slot, (int64_t)value);
    bool ok = value == 0 && gemm_check(buf->out);
    HSA(hsa_queue_destroy(queue));
    HSA(hsa_signal_destroy(packet.completion_signal));
    HSA(hsa_memory_free(buf));
    return ok;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    int fd = open("/gemm.hsaco", O_RDONLY);
    if (fd < 0) {
        perror("gemm.hsaco");
        return 1;
    }
    Agents agents = {0};
    hsa_region_t kernarg = {0};
    hsa_code_object_reader_t reader;
    hsa_executable_t exec;
    hsa_executable_symbol_t symbol;
    HSA(hsa_init());
    HSA(hsa_iterate_agents(visit_agent, &agents));
    if (!agents.gpu.handle || !agents.cpu.handle) {
        puts("Missing CPU or gfx942 agent");
        return 1;
    }
    HSA(hsa_agent_iterate_regions(agents.cpu, visit_region, &kernarg));
    if (!kernarg.handle) {
        puts("Missing kernarg region");
        return 1;
    }
    HSA(hsa_code_object_reader_create_from_file(fd, &reader));
    HSA(hsa_executable_create_alt(HSA_PROFILE_BASE, HSA_DEFAULT_FLOAT_ROUNDING_MODE_DEFAULT,
                                  NULL, &exec));
    HSA(hsa_executable_load_agent_code_object(exec, agents.gpu, reader, NULL, NULL));
    HSA(hsa_executable_freeze(exec, NULL));
    HSA(hsa_executable_get_symbol_by_name(exec, "gemm.kd", &agents.gpu, &symbol));
    bool ok = dispatch(agents.gpu, kernarg, symbol);
    HSA(hsa_executable_destroy(exec));
    HSA(hsa_code_object_reader_destroy(reader));
    close(fd);
    HSA(hsa_shut_down());
    return !ok;
}
