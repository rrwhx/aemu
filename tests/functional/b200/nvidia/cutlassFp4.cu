/* CUTLASS example 72 block-scaled GEMM, with FP32 inputs quantized on the GPU. */
#include "cutlassCheck.cuh"
#include <cuda_fp4.h>
#include <cutlass/gemm/device/gemm_universal_adapter.h>
#include <cutlass/gemm/collective/collective_builder.hpp>
#include <cutlass/epilogue/collective/collective_builder.hpp>
#include <cutlass/detail/sm100_blockscaled_layout.hpp>
#include <cutlass/util/packed_stride.hpp>

using Arch = cutlass::arch::Sm100;
using Op = cutlass::arch::OpClassBlockScaledTensorOp;
using Row = cutlass::layout::RowMajor;
using Col = cutlass::layout::ColumnMajor;
using Tile = cute::Shape<cute::_128, cute::_128, cute::_256>;
using Cluster = cute::Shape<cute::_1, cute::_1, cute::_1>;
using Epilogue = cutlass::epilogue::collective::CollectiveBuilder<
    Arch, Op, Tile, Cluster, cutlass::epilogue::collective::EpilogueTileAuto,
    float, float, float, Row, 4, float, Row, 4,
    cutlass::epilogue::collective::EpilogueScheduleAuto>::CollectiveOp;
using Stages = cutlass::gemm::collective::StageCountAutoCarveout<sizeof(Epilogue::SharedStorage)>;
using Fp4 = cutlass::float_e2m1_t;

constexpr int size_mn = 128, depth = 256, count = size_mn * depth;

// One thread computes one block scale, then packs adjacent K values.
// Each block contains a peak of 6 times an exactly representable scale.
template <int group, class Scale, class Layout>
__global__ void quantize(const float* data, uint8_t* packed, Scale* scales, Layout layout) {
    int start = (blockIdx.x * blockDim.x + threadIdx.x) * group;
    float peak = 0;
    for (int i = 0; i < group; i++) {
        peak = fmaxf(peak, fabsf(data[start + i]));
    }
    float scale = peak / 6.0f;
    scales[layout(start / depth, start % depth, 0)] = Scale(scale);
    for (int i = start; i < start + group; i += 2) {
        float2 pair = make_float2(data[i] / scale, data[i + 1] / scale);
        packed[i / 2] = __nv_cvt_float2_to_fp4x2(pair, __NV_E2M1, cudaRoundNearest);
    }
}

constexpr float values[] = {0, 0.5f, 1, 1.5f, 2, 3, 4, 6};

static uint8_t nearest(float x) {
    int best = 0;
    for (int i = 1; i < 8; i++) {
        float d = std::abs(std::abs(x) - values[i]);
        float prev = std::abs(std::abs(x) - values[best]);
        if (d < prev || (d == prev && !(i & 1))) {
            best = i;
        }
    }
    return best | (x < 0 ? 8 : 0);
}

template <int group, class Scale, class Layout>
static std::vector<float> prepare(DeviceArray<uint8_t>& packed, DeviceArray<Scale>& scales,
                                  Layout layout, uint32_t seed) {
    DeviceArray<float> data(count);
    std::vector<float> ref(count), factors(count / group);
    for (int start = 0; start < count; start += group) {
        seed = 1664525 * seed + 1013904223;
        float scale = (group == 16 ? 0.375f : 0.5f) * (1u << (seed >> 30));
        factors[start / group] = scale;
        for (int i = 0; i < group; i++) {
            seed = 1664525 * seed + 1013904223;
            float value = i ? (int(seed >> 27) - 16) * 0.25f : 6.0f;
            data.host[start + i] = value * scale;
        }
    }
    data.upload();
    quantize<group><<<count / group / 128, 128>>>(data.ptr, packed.ptr, scales.ptr, layout);
    CUDA_CHECK(cudaGetLastError());
    packed.download();
    scales.download();
    for (int i = 0; i < count; i++) {
        float scale = factors[i / group];
        uint8_t code = nearest(data.host[i] / scale);
        unsigned actual = (packed.host[i / 2] >> (4 * (i % 2))) & 15;
        float factor = float(scales.host[layout(i / depth, i % depth, 0)]);
        if (code != actual || scale != factor) {
            std::fprintf(stderr, "FP4 mismatch at %d, got %u * %g expected %u * %g\n",
                         i, actual, factor, code, scale);
            std::exit(1);
        }
        ref[i] = (code & 8 ? -scale : scale) * values[code & 7];
    }
    return ref;
}

template <class Format>
static void check(const char* name) {
    using Mainloop = typename cutlass::gemm::collective::CollectiveBuilder<
        Arch, Op, Format, Row, 32, Format, Col, 32, float, Tile, Cluster,
        Stages, cutlass::gemm::collective::KernelScheduleAuto>::CollectiveOp;
    using Kernel = cutlass::gemm::kernel::GemmUniversal<
        cute::Shape<int, int, int, int>, Mainloop, Epilogue>;
    using Gemm = cutlass::gemm::device::GemmUniversalAdapter<Kernel>;
    using Config = typename Mainloop::Sm1xxBlkScaledConfig;
    using Scale = typename Format::ScaleFactorType;
    constexpr int n = size_mn;
    auto problem = cute::make_shape(n, n, depth, 1);
    auto sa = Config::tile_atom_to_shape_SFA(problem);
    auto sb = Config::tile_atom_to_shape_SFB(problem);
    auto a = cutlass::make_cute_packed_stride(typename Kernel::StrideA{}, {n, depth, 1});
    auto b = cutlass::make_cute_packed_stride(typename Kernel::StrideB{}, {n, depth, 1});
    auto c = cutlass::make_cute_packed_stride(typename Kernel::StrideC{}, {n, n, 1});
    DeviceArray<uint8_t> left(count / 2), right(count / 2);
    DeviceArray<Scale> ls(cute::size(cute::filter_zeros(sa))), rs(cute::size(cute::filter_zeros(sb)));
    DeviceArray<float> output(n * n);
    auto x = prepare<Config::SFVecSize>(left, ls, sa, 42);
    auto y = prepare<Config::SFVecSize>(right, rs, sb, 17);
    typename Gemm::Arguments args{
        cutlass::gemm::GemmUniversalMode::kGemm,
        problem,
        {reinterpret_cast<Fp4*>(left.ptr), a, reinterpret_cast<Fp4*>(right.ptr), b,
         ls.ptr, sa, rs.ptr, sb},
        {{1.0f, 0.0f}, output.ptr, c, output.ptr, c},
    };
    run_cutlass<Gemm>(args);
    output.download();
    Comparison diff{0};
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            double expected = 0;
            for (int k = 0; k < depth; k++) {
                expected += x[i * depth + k] * y[j * depth + k];
            }
            diff.check(output.host[i * n + j], expected);
        }
    }
    std::printf("CUTLASS %s passed elements=%d\n", name, diff.count);
}

int main() {
    check<cutlass::nv_float4_t<Fp4>>("NVFP4");
    check<cutlass::mx_float4_t<Fp4>>("MXFP4");
    return 0;
}
