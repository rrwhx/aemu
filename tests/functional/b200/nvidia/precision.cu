/* Identical SASS on the guest NVIDIA driver and the host simulator.
 * All MMA operands are exactly representable in FP16 and BF16. */
#include "computeCheck.cuh"
#include <cuda_fp16.h>
#include <cuda_bf16.h>

constexpr unsigned lanes = 32, elements = 128;

__global__ void roundtrip(const float* src, float* dst) {
    int i = threadIdx.x;
    float x = src[i];
    dst[i] = __half2float(__float2half_rn(x));
    dst[lanes + i] = __bfloat162float(__float2bfloat16_rn(x));
    unsigned fp4, fp8;
    asm volatile("{ .reg .b8 v; cvt.rn.satfinite.e2m1x2.f32 v, %1, %1;"
                 " cvt.rn.f16x2.e2m1x2 %0, v; }" : "=r"(fp4) : "f"(x));
    asm volatile("{ .reg .b16 v; cvt.rn.satfinite.e4m3x2.f32 v, %1, %1;"
                 " cvt.rn.f16x2.e4m3x2 %0, v; }" : "=r"(fp8) : "f"(x));
    dst[2 * lanes + i] = __half2float(__ushort_as_half(fp4));
    dst[3 * lanes + i] = __half2float(__ushort_as_half(fp8));
}

/* Each lane supplies two adjacent K positions per fragment. A is
 * constant across the 16 rows. B is constant across the eight columns. */
template <bool bf16>
__global__ void accumulate(const unsigned* src, float* out) {
    float d[4] = {};
    unsigned i = threadIdx.x & 3;
    for (int step = 0; step < 4; step++) {
        unsigned a = src[i], b = src[i + 4], c = src[i + 8], e = src[i + 12];
#define MMA(type) asm volatile(                                    \
    "mma.sync.aligned.m16n8k16.row.col.f32." type "." type ".f32 " \
    "{%0,%1,%2,%3}, {%4,%4,%5,%5}, {%6,%7}, {%0,%1,%2,%3};"        \
    : "+f"(d[0]), "+f"(d[1]), "+f"(d[2]), "+f"(d[3])               \
    : "r"(a), "r"(b), "r"(c), "r"(e))
        if (bf16) {
            MMA("bf16");
        } else {
            MMA("f16");
        }
#undef MMA
        src += 16;
    }
    for (int j = 0; j < 4; ++j) {
        out[4 * threadIdx.x + j] = d[j];
    }
}

static void check_conversions(bool dump) {
    const float input[] = {0, 0.25f, 0.5f, 0.75f, 1, 1.25f, 1.75f, 2.5f,
                           3.5f, 5, 6, 7, 448, 512, 0x1p-9f, 0x1p-16f};
    const float fp4[] = {0, 0, 0.5f, 1, 1, 1, 2, 2, 4, 4, 6, 6, 6, 6, 0, 0};
    DeviceArray<float> x(lanes), out(4 * lanes);
    for (unsigned i = 0; i < lanes; i++) {
        x.host[i] = i < 16 ? input[i] : -input[i - 16];
    }
    x.upload();
    roundtrip<<<1, lanes>>>(x.ptr, out.ptr);
    out.download();
    Comparison cmp{0};
    for (unsigned i = 0; i < lanes; i++) {
        float value = x.host[i];
        cmp.check(out.host[i], value);
        cmp.check(out.host[lanes + i], value);
        cmp.check(out.host[2 * lanes + i], std::copysign(fp4[i % 16], value));
        float f = std::abs(value);
        cmp.check(out.host[3 * lanes + i], std::copysign(f < 0x1p-9f ? 0 : std::min(448.f, f), value));
    }
    if (dump) {
        dump_values(out.host.data(), out.host.size());
    }
    std::printf("FP16 BF16 FP4 FP8 round trips passed values=%d\n", cmp.count);
}

template <bool bf16>
static void check_mma(bool dump) {
    DeviceArray<uint16_t> in(128);
    DeviceArray<float> out(elements);
    double reference = 0;
    float serial = 0;
    for (int k = 0; k < 64; ++k) {
        float a = (k * 13 % 23 - 11) * (k % 3 ? 0.125f : 0x1p-15f);
        float b = (k * 17 % 19 - 9) * (k % 5 ? 0.0625f : 0x1p-15f);
        auto encode = [](float v) -> uint16_t {
            return bf16 ? __bfloat16_as_ushort(__float2bfloat16(v)) : __half_as_ushort(__float2half(v));
        };
        unsigned pos = 32 * (k / 16) + k % 16;
        in.host[pos] = encode(a);
        in.host[pos + 16] = encode(b);
        reference += double(a) * b;
        serial = std::fma(a, b, serial);
    }
    in.upload();
    out.poison();
    accumulate<bf16><<<1, lanes>>>(reinterpret_cast<unsigned*>(in.ptr), out.ptr);
    out.download();
    Comparison cmp{2e-6};
    for (float v : out.host) {
        cmp.check(v, reference);
    }
    if (dump) {
        dump_values(out.host.data(), out.host.size());
    }
    std::printf("MMA %s passed values=%d max_abs=%g sequential_abs=%g\n",
                bf16 ? "BF16" : "FP16", cmp.count, cmp.maximum, std::abs(serial - reference));
}

int main(int argc, char** argv) {
    bool dump = argc == 2 && !std::strcmp(argv[1], "--values");
    check_conversions(dump);
    check_mma<false>(dump);
    check_mma<true>(dump);
    return 0;
}
