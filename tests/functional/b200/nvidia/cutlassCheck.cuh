/* Use the upstream operation to prepare and launch its native kernel. */
#pragma once
#include "computeCheck.cuh"
#include <cute/tensor.hpp>
#include <cutlass/kernel_hardware_info.h>

static cutlass::KernelHardwareInfo hardware() {
    cutlass::KernelHardwareInfo info{};
    info.sm_count = cutlass::KernelHardwareInfo::query_device_multiprocessor_count(0);
    return info;
}

template <class Op>
static void run_cutlass(typename Op::Arguments& args) {
    Op op;
    void* scratch = nullptr;
    size_t size = Op::get_workspace_size(args);
    if (size) {
        CUDA_CHECK(cudaMalloc(&scratch, size));
    }
    auto check = [](cutlass::Status status) {
        if (status != cutlass::Status::kSuccess) {
            std::fprintf(stderr, "CUTLASS error %s (%s)\n", cutlassGetStatusString(status),
                         cudaGetErrorString(cudaGetLastError()));
            std::exit(1);
        }
    };
    check(op.can_implement(args));
    check(op.initialize(args, scratch));
    check(op.run());
    CUDA_CHECK(cudaDeviceSynchronize());
    CUDA_CHECK(cudaFree(scratch));
}
