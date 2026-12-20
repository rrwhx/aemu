/* GGUF MXFP4 projection via CUTLASS on SM100a. */
#include <cuda_runtime.h>
#include <cute/tensor.hpp>
#include <cutlass/epilogue/collective/collective_builder.hpp>
#include <cutlass/gemm/collective/collective_builder.hpp>
#include <cutlass/gemm/device/gemm_universal_adapter.h>
#include <cutlass/util/device_memory.h>
#include <cutlass/util/packed_stride.hpp>
#include <algorithm>
#include <climits>
#include <cstdint>
#include <vector>

namespace {
using Arch = cutlass::arch::Sm100;
using Op = cutlass::arch::OpClassBlockScaledTensorOp;
using Row = cutlass::layout::RowMajor;
using Col = cutlass::layout::ColumnMajor;
using Fp4 = cutlass::float_e2m1_t;
using Format = cutlass::mx_float4_t<Fp4>;
using Scale = Format::ScaleFactorType;
using Tile = cute::Shape<cute::_128, cute::_128, cute::_256>;
using Cluster = cute::Shape<cute::_1, cute::_1, cute::_1>;
using Epilogue = cutlass::epilogue::collective::CollectiveBuilder<
    Arch, Op, Tile, Cluster, cutlass::epilogue::collective::EpilogueTileAuto,
    float, float, void, Row, 4, float, Row, 4,
    cutlass::epilogue::TmaWarpSpecialized1Sm>::CollectiveOp;
using Mainloop = cutlass::gemm::collective::CollectiveBuilder<
    Arch, Op, Format, Row, 32, Format, Col, 32, float, Tile, Cluster,
    cutlass::gemm::collective::StageCountAutoCarveout<sizeof(Epilogue::SharedStorage)>,
    cutlass::gemm::KernelTmaWarpSpecialized1SmMxf4Sm100>::CollectiveOp;
using Kernel = cutlass::gemm::kernel::GemmUniversal<
    cute::Shape<int, int, int, int>, Mainloop, Epilogue>;
using Gemm = cutlass::gemm::device::GemmUniversalAdapter<Kernel>;
using Config = Mainloop::Sm1xxBlkScaledConfig;
static_assert(Config::SFVecSize == 32);

struct Operand {
    cutlass::DeviceAllocation<uint8_t> data;
    cutlass::DeviceAllocation<Scale> scales;

    // Each GGUF block stores one UE8M0 byte followed by 16 bytes pairing
    // K positions i and i+16. CUTLASS pairs adjacent K positions instead.
    template <class Layout>
    Operand(const uint8_t* src, int rows, int padded_rows, int k, int depth, Layout layout)
        : data(size_t(padded_rows) * depth / 2), scales(cute::size(cute::filter_zeros(layout))) {
        std::vector<uint8_t> packed(data.size());
        std::vector<Scale> factors(scales.size(), Scale::bitcast(127));
        for (int i = 0; i < rows; i++) {
            uint8_t* dst = packed.data() + size_t(i) * depth / 2;
            for (int j = 0; j < depth; j += 32) {
                factors[layout(i, j, 0)] = Scale::bitcast(*src++);
                for (int t = 0; t < 16; t += 2) {
                    dst[t / 2] = (src[t] & 15) | (src[t + 1] << 4);
                    dst[8 + t / 2] = (src[t] >> 4) | (src[t + 1] & 0xf0);
                }
                dst += 16;
                src += 16;
            }
            // Ignore unused nibbles at the end of a partial block.
            if (k != depth) {
                uint8_t* tail = dst - (depth - k + 1) / 2;
                if (k & 1) {
                    *tail++ &= 15;
                }
                std::fill(tail, dst, 0);
            }
        }
        data.copy_from_host(packed.data());
        scales.copy_from_host(factors.data());
    }
};
} // namespace

// Host arrays A[M,K] and B[N,K] contain ceil(K/32) GGUF blocks per row.
// Return A * B^T as row-major FP32. CUDA errors are positive, CUTLASS
// errors negative. No device allocations survive the call.
extern "C" int mxfp4_gemm(int m, int n, int k, const uint8_t* a, const uint8_t* b, float* out) try {
    if (!a || !b || !out || m <= 0 || n <= 0 || k <= 0 ||
        std::max({m, n, k}) > INT_MAX - 256) {
        return cudaErrorInvalidValue;
    }
    // TMA needs 16-byte strides for the FP32 output and packed inputs.
    const int cols = (n + 3) & ~3;
    const int depth = (k + 31) & ~31;
    auto shape = cute::make_shape(m, cols, depth, 1);
    auto sa = Config::tile_atom_to_shape_SFA(shape);
    auto sb = Config::tile_atom_to_shape_SFB(shape);
    auto da = cutlass::make_cute_packed_stride(Kernel::StrideA{}, {m, depth, 1});
    auto db = cutlass::make_cute_packed_stride(Kernel::StrideB{}, {cols, depth, 1});
    auto dc = cutlass::make_cute_packed_stride(Kernel::StrideD{}, {m, cols, 1});
    Operand left(a, m, m, k, depth, sa), right(b, n, cols, k, depth, sb);
    cutlass::DeviceAllocation<float> result(size_t(m) * cols);
    Gemm::Arguments args{
        cutlass::gemm::GemmUniversalMode::kGemm,
        shape,
        {reinterpret_cast<Fp4*>(left.data.get()), da,
         reinterpret_cast<Fp4*>(right.data.get()), db,
         left.scales.get(), sa, right.scales.get(), sb},
        {{1.0f, 0.0f}, nullptr, dc, result.get(), dc},
    };
    Gemm gemm;
    auto status = gemm.can_implement(args);
    if (status != cutlass::Status::kSuccess) {
        return -int(status);
    }
    cutlass::DeviceAllocation<uint8_t> workspace;
    if (size_t size = gemm.get_workspace_size(args)) {
        workspace.reset(size);
    }
    status = gemm(args, workspace.get());
    if (status != cutlass::Status::kSuccess) {
        return -int(status);
    }
    if (cols == n) {
        result.copy_to_host(out);
    } else {
        std::vector<float> padded(result.size());
        result.copy_to_host(padded.data());
        for (int i = 0; i < m; i++) {
            std::copy_n(padded.data() + size_t(i) * cols, n, out + size_t(i) * n);
        }
    }
    return 0;
} catch (const cutlass::cuda_exception& e) {
    return e.cudaError();
} catch (const std::bad_alloc&) {
    return cudaErrorMemoryAllocation;
} catch (...) {
    return cudaErrorUnknown;
}
