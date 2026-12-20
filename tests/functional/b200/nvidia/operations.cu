/* Small CUDA correctness tests. The same executable can run against
 * PantheonSim on the host or the R580 driver in a Linux guest. */
#include "check.cuh"
#include <cuda_bf16.h>
#include <cuda_fp16.h>
#include <algorithm>
#include <cmath>

constexpr int count = 64;
__constant__ float coefficients[count];

struct LaunchInfo {
    unsigned sm, limit, dynamic, last;
};

__global__ void launch_info(LaunchInfo* out, unsigned words) {
    extern __shared__ unsigned data[];
    if (!threadIdx.x) {
        data[words - 1] = blockIdx.x + 1;
    }
    __syncthreads();
    if (threadIdx.x == 31) {
        LaunchInfo info;
        asm volatile("mov.u32 %0, %%smid;" : "=r"(info.sm));
        asm volatile("mov.u32 %0, %%nsmid;" : "=r"(info.limit));
        asm volatile("mov.u32 %0, %%dynamic_smem_size;" : "=r"(info.dynamic));
        info.last = data[words - 1];
        out[blockIdx.x] = info;
    }
}

static void check_launch() {
    constexpr unsigned blocks = 16;
    LaunchInfo host[blocks], *device;
    int sms;
    CUDA_CHECK(cudaDeviceGetAttribute(&sms, cudaDevAttrMultiProcessorCount, 0));
    CUDA_CHECK(cudaMalloc(&device, sizeof(host)));
    for (unsigned bytes = 1024; bytes <= 8192; bytes *= 2) {
        launch_info<<<blocks, 32, bytes>>>(device, bytes / sizeof(unsigned));
        CUDA_CHECK(cudaGetLastError());
        CUDA_CHECK(cudaMemcpy(host, device, sizeof(host), cudaMemcpyDeviceToHost));
        for (unsigned i = 0; i < blocks; ++i) {
            const auto& v = host[i];
            if (v.sm >= v.limit || v.limit < unsigned(sms) ||
                v.dynamic != bytes || v.last != i + 1) {
                std::fprintf(stderr, "CTA %u SM %u/%u count %d shared %u/%u tail %u\n",
                             i, v.sm, v.limit, sms, v.dynamic, bytes, v.last);
                std::exit(1);
            }
        }
    }
    CUDA_CHECK(cudaFree(device));
    std::puts("Launch geometry passed");
}

__global__ void add(float* x) {
    x[threadIdx.x] += 1.0f;
}

__global__ void conversions(const float* x, float* out) {
    int i = threadIdx.x;
    out[i] = __half2float(__float2half_rn(x[i]));
    out[i + count] = __bfloat162float(__float2bfloat16_rn(x[i]));
}

struct PackedLane {
    __half2 a, b, c, sum, product, fused;
    __nv_bfloat162 x, y, minimum, maximum;
    unsigned long long key;
    unsigned group, whole;
    int unanimous;
};

__global__ void packed_ops(PackedLane* data) {
    auto& v = data[threadIdx.x];
    v.sum = __hadd2_sat(v.a, v.b);
    v.product = __hmul2_sat(v.a, v.b);
    v.fused = __hfma2_sat(v.a, v.b, v.c);
    v.minimum = __hmin2(v.x, v.y);
    v.maximum = __hmax2(v.x, v.y);
    v.group = __match_any_sync(0xffffffff, v.key);
    v.whole = __match_all_sync(0xffffffff, v.key, &v.unanimous);
}

static void check_packed() {
    PackedLane input[count]{}, output[count], *device;
    for (int i = 0; i < count; ++i) {
        auto& v = input[i];
        // All inputs and intermediate results are exact binary fractions.
        float a = (i % 17 - 8) * 0.25f, b = (i % 7 - 3) * 0.5f;
        v.a = __floats2half2_rn(a, b);
        v.b = __floats2half2_rn(b, -a);
        v.c = __floats2half2_rn(-0.25f, 0.5f);
        v.x = __floats2bfloat162_rn(a, b);
        v.y = __floats2bfloat162_rn(b, -a);
        // The first warp needs both halves of the key. The second agrees.
        v.key = i < 32 ? (0x8000000000000000ULL | (i & 6ULL) << 32 | (i & 1))
                       : 0x123456789abcdef0ULL;
    }
    CUDA_CHECK(cudaMalloc(&device, sizeof(input)));
    CUDA_CHECK(cudaMemcpy(device, input, sizeof(input), cudaMemcpyHostToDevice));
    packed_ops<<<1, count>>>(device);
    CUDA_CHECK(cudaGetLastError());
    CUDA_CHECK(cudaMemcpy(output, device, sizeof(output), cudaMemcpyDeviceToHost));
    CUDA_CHECK(cudaFree(device));
    auto sat = [](float v) {
        return std::clamp(v, 0.0f, 1.0f);
    };
    for (int i = 0; i < count; ++i) {
        const auto& v = output[i];
        for (auto part : {&float2::x, &float2::y}) {
            float a = __half22float2(input[i].a).*part, b = __half22float2(input[i].b).*part;
            float c = __half22float2(input[i].c).*part;
            if (__half22float2(v.sum).*part != sat(a + b) ||
                __half22float2(v.product).*part != sat(a * b) ||
                __half22float2(v.fused).*part != sat(a * b + c) ||
                __bfloat1622float2(v.minimum).*part != std::min(a, b) ||
                __bfloat1622float2(v.maximum).*part != std::max(a, b)) {
                std::fprintf(stderr, "Packed arithmetic mismatch at %d\n", i);
                std::exit(1);
            }
        }
        unsigned group = 0;
        for (int lane = 0; lane < 32; ++lane) {
            if (input[i / 32 * 32 + lane].key == input[i].key) {
                group |= 1u << lane;
            }
        }
        bool all = group == 0xffffffff;
        if (v.group != group || v.whole != (all ? group : 0) || v.unanimous != all) {
            std::fprintf(stderr, "64-bit warp key mismatch at %d\n", i);
            std::exit(1);
        }
    }
    std::puts("Packed arithmetic and 64-bit warp matches passed");
}

__global__ void math_ops(const float* x, float* out) {
    int i = threadIdx.x;
    out[i] = rsqrtf(x[i]);
    out[i + count] = __expf(-x[i] * 0.125f);
}

__global__ void storage(const float* x, float* out) {
    int i = threadIdx.x;
    volatile float private_data[count];
    private_data[i] = x[i];
    private_data[i ^ 1] = coefficients[i];
    int j = (int)x[i] & 1;
    out[i] = private_data[i ^ j];
}

struct Accumulator {
    float4 sum;
    float2 pair;
    unsigned winner, wins;
    float4 old[count];
};

__global__ void accumulate(Accumulator* data) {
    unsigned i = threadIdx.x;
    data->old[i] = atomicAdd_block(&data->sum, make_float4(1, -2, 3, -4));
    atomicAdd_system(&data->pair, make_float2(0.5f, -1));
    if (!atomicCAS_block(&data->winner, 0u, i + 1)) {
        atomicAdd_block(&data->wins, 1u);
    }
}

static bool atomics() {
    Accumulator host, *device;
    CUDA_CHECK(cudaMalloc(&device, sizeof(host)));
    CUDA_CHECK(cudaMemset(device, 0, sizeof(host)));
    accumulate<<<1, count>>>(device);
    CUDA_CHECK(cudaGetLastError());
    CUDA_CHECK(cudaMemcpy(&host, device, sizeof(host), cudaMemcpyDeviceToHost));
    CUDA_CHECK(cudaFree(device));
    // CUDA only requires atomicity per component. Each column must
    // contain every previous value, possibly in a different order.
    for (auto member : {&float4::x, &float4::y, &float4::z, &float4::w}) {
        float values[count];
        for (int i = 0; i < count; ++i) {
            values[i] = host.old[i].*member;
        }
        std::sort(values, values + count);
        float delta = (host.sum.*member) / count;
        for (int i = 0; i < count; ++i) {
            if (values[i] != delta * (delta > 0 ? i : count - 1 - i)) {
                return false;
            }
        }
    }
    return host.sum.x == count && host.sum.y == -2 * count &&
           host.sum.z == 3 * count && host.sum.w == -4 * count &&
           host.pair.x == 0.5f * count && host.pair.y == -count &&
           host.winner && host.winner <= count && host.wins == 1;
}

__global__ void fail() {
    asm volatile("trap;");
}

static void graph(float* x) {
    cudaStream_t stream, branch;
    cudaEvent_t fork, join;
    cudaGraph_t capture;
    cudaGraphExec_t exec;
    CUDA_CHECK(cudaStreamCreateWithFlags(&stream, cudaStreamNonBlocking));
    CUDA_CHECK(cudaStreamCreateWithFlags(&branch, cudaStreamNonBlocking));
    CUDA_CHECK(cudaEventCreateWithFlags(&fork, cudaEventDisableTiming));
    CUDA_CHECK(cudaEventCreateWithFlags(&join, cudaEventDisableTiming));
    CUDA_CHECK(cudaStreamBeginCapture(stream, cudaStreamCaptureModeGlobal));
    add<<<1, count, 0, stream>>>(x);
    CUDA_CHECK(cudaEventRecord(fork, stream));
    CUDA_CHECK(cudaStreamWaitEvent(branch, fork));
    add<<<1, count / 2, 0, branch>>>(x + count / 2);
    add<<<1, count / 2, 0, stream>>>(x);
    CUDA_CHECK(cudaEventRecord(join, branch));
    CUDA_CHECK(cudaStreamWaitEvent(stream, join));
    add<<<1, count, 0, stream>>>(x);
    CUDA_CHECK(cudaStreamEndCapture(stream, &capture));
    CUDA_CHECK(cudaGraphInstantiate(&exec, capture, nullptr, nullptr, 0));
    for (int i = 0; i < 3; i++) {
        CUDA_CHECK(cudaGraphLaunch(exec, stream));
    }
    CUDA_CHECK(cudaStreamSynchronize(stream));
    CUDA_CHECK(cudaGraphExecDestroy(exec));
    CUDA_CHECK(cudaGraphDestroy(capture));
    CUDA_CHECK(cudaEventDestroy(fork));
    CUDA_CHECK(cudaEventDestroy(join));
    CUDA_CHECK(cudaStreamDestroy(branch));
    CUDA_CHECK(cudaStreamDestroy(stream));
}

int main(int argc, char** argv) {
    std::setbuf(stdout, nullptr);
    if (argc == 2 && !std::strcmp(argv[1], "trap")) {
        fail<<<1, 1>>>();
        CUDA_CHECK(cudaGetLastError());
        cudaError_t error = cudaDeviceSynchronize();
        std::printf("Trap returned %d\n", (int)error);
        return error == cudaErrorLaunchFailure ? 0 : 1;
    }
    float input[count], table[count], host[2 * count], *x, *out;
    for (int i = 0; i < count; i++) {
        input[i] = i + 1;
        table[i] = 127 - i;
    }
    CUDA_CHECK(cudaMalloc(&x, sizeof(input)));
    CUDA_CHECK(cudaMalloc(&out, sizeof(host)));
    CUDA_CHECK(cudaMemcpy(x, input, sizeof(input), cudaMemcpyHostToDevice));
    CUDA_CHECK(cudaMemcpyToSymbol(coefficients, table, sizeof(table)));
    for (int test = 0; test < 4; test++) {
        const char* name[] = {"Immediate and graph", "FP16 and BF16", "Math", "Local and constant"};
        std::printf("Checking %s\n", name[test]);
        if (!test) {
            graph(x);
        } else if (test == 1) {
            float fractions[count];
            for (int i = 0; i < count; i++) {
                fractions[i] = (i - 29) / 7.0f;
            }
            CUDA_CHECK(cudaMemcpy(x, fractions, sizeof(fractions), cudaMemcpyHostToDevice));
            conversions<<<1, count>>>(x, out);
        } else if (test == 2) {
            CUDA_CHECK(cudaMemcpy(x, input, sizeof(input), cudaMemcpyHostToDevice));
            math_ops<<<1, count>>>(x, out);
        } else {
            storage<<<1, count>>>(x, out);
        }
        CUDA_CHECK(cudaGetLastError());
        CUDA_CHECK(cudaMemcpy(host, test ? out : x, test ? sizeof(host) : sizeof(input),
                              cudaMemcpyDeviceToHost));
        if (argc == 2 && !std::strcmp(argv[1], "--values")) {
            dump_values(host, test == 1 || test == 2 ? 2 * count : count);
        }
        for (int i = 0; i < count; i++) {
            float value = input[i];
            float a = test ? value : value + 9, b = value;
            if (test == 1) {
                float v = (i - 29) / 7.0f;
                a = __half2float(__float2half_rn(v));
                b = __bfloat162float(__float2bfloat16_rn(v));
            } else if (test == 2) {
                a = 1.0f / std::sqrt(value);
                b = std::exp(-value * 0.125f);
            } else if (test == 3 && ((int)value & 1)) {
                a = table[i];
            }
            if (!(std::fabs(host[i] - a) < 1e-5f) ||
                ((test == 1 || test == 2) && !(std::fabs(host[count + i] - b) < 1e-5f))) {
                std::fprintf(stderr, "%s mismatch at %d\n", name[test], i);
                return 1;
            }
        }
    }
    CUDA_CHECK(cudaFree(out));
    CUDA_CHECK(cudaFree(x));
    if (!atomics()) {
        std::fprintf(stderr, "Vector and block atomic results differ\n");
        return 1;
    }
    check_launch();
    check_packed();
    std::puts("CUDA operations passed");
}
