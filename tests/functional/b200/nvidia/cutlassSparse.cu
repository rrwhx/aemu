/* CUTLASS examples 83 and 84. Compress A on the GPU, then compare the
 * paired-CTA product with a dot product over the original dense rows. */
#include "cutlassCheck.cuh"
#include <cutlass/gemm/collective/collective_builder.hpp>
#include <cutlass/epilogue/collective/collective_builder.hpp>
#include <cutlass/gemm/device/gemm_universal_adapter.h>
#include <cutlass/transform/kernel/sparse_gemm_compressor.hpp>
#include <cutlass/transform/device/transform_universal_adapter.hpp>
#include <cutlass/util/packed_stride.hpp>
#include <type_traits>

using Arch = cutlass::arch::Sm100;
using Row = cutlass::layout::RowMajor;
using Col = cutlass::layout::ColumnMajor;
using Shape = cute::Shape<int, int, int, int>;
using Cluster = cute::Shape<cute::_2, cute::_1, cute::_1>;
using Half = cutlass::half_t;
using F4 = cutlass::float_e2m1_t;
using F8 = cutlass::float_e4m3_t;

struct HalfProduct {
    using A = Half;
    using B = Half;
    using Out = float;
    using FormatA = A;
    using FormatB = B;
    using Op = cutlass::arch::OpClassSparseTensorOp;
    using Main = cutlass::gemm::KernelSparseTmaWarpSpecialized2SmSm100;
    using Epi = cutlass::epilogue::TmaWarpSpecialized2Sm;
    static constexpr int k = 64, align_a = 16, align_b = 8;
};

struct NvProduct {
    using A = F4;
    using B = F4;
    using Out = cutlass::bfloat16_t;
    using FormatA = cutlass::nv_float4_t<A>;
    using FormatB = cutlass::nv_float4_t<B>;
    using Op = cutlass::arch::OpClassBlockScaledSparseTensorOp;
    using Main = cutlass::gemm::KernelSparseTmaWarpSpecialized2SmNvf4Sm100;
    using Epi = cutlass::epilogue::TmaWarpSpecialized2SmNvf4;
    static constexpr int k = 256, align_a = 64, align_b = 32;
};

struct MxProduct {
    using A = F8;
    using B = F4;
    using Out = cutlass::bfloat16_t;
    using FormatA = cutlass::mx_float8_t<A>;
    using FormatB = cutlass::mx_float4_t<B>;
    using Op = cutlass::arch::OpClassBlockScaledSparseTensorOp;
    using Main = cutlass::gemm::KernelSparseTmaWarpSpecialized2SmMxf8f6f4Sm100;
    using Epi = cutlass::epilogue::TmaWarpSpecialized2SmMxf8f6f4;
    static constexpr int k = 256, align_a = 64, align_b = 128;
};

struct MxSixProduct : MxProduct {
    using B = cutlass::float_e3m2_t;
    using FormatB = cutlass::mx_float6_t<B>;
};

template <class T>
static void set_input(DeviceArray<uint8_t>& storage, unsigned i, int x) {
    T* ptr = reinterpret_cast<T*>(storage.host.data());
    if constexpr (cute::is_subbyte_v<T>) {
        auto it = cute::subbyte_iterator<T>(ptr);
        it[i] = T(float(x));
    } else {
        ptr[i] = T(float(x));
    }
}

template <class Product>
static void check(const char* name) {
    constexpr int rows = 256, cols = 128, depth = Product::k;
    using A = typename Product::A;
    using B = typename Product::B;
    using Out = typename Product::Out;
    using Op = typename Product::Op;
    using Tile = cute::Shape<cute::_256, cute::_128, cute::Int<depth>>;
    constexpr int align = 16 / sizeof(Out);
    using Epilogue = typename cutlass::epilogue::collective::CollectiveBuilder<
        Arch, Op, Tile, Cluster, cutlass::epilogue::collective::EpilogueTileAuto,
        float, float, Out, Row, align, Out, Row, align, typename Product::Epi>::CollectiveOp;
    using Mainloop = typename cutlass::gemm::collective::CollectiveBuilder<
        Arch, Op, typename Product::FormatA, Row, Product::align_a,
        typename Product::FormatB, Col, Product::align_b, float, Tile, Cluster,
        cutlass::gemm::collective::StageCountAutoCarveoutEpi<Epilogue>,
        typename Product::Main>::CollectiveOp;
    using Kernel = cutlass::gemm::kernel::GemmUniversal<Shape, Mainloop, Epilogue>;
    using Gemm = cutlass::gemm::device::GemmUniversalAdapter<Kernel>;
    using Sparse = typename Mainloop::SparseConfig;
    using Utility = cutlass::transform::kernel::StructuredSparseCompressorUtility<Shape, A, Row, Sparse>;
    using Compress = cutlass::transform::device::TransformUniversalAdapter<
        cutlass::transform::kernel::StructuredSparseCompressor<Shape, A, Row, Sparse, Arch>>;

    Shape shape{rows, cols, depth, 1};
    auto sa = cutlass::make_cute_packed_stride(cutlass::gemm::TagToStrideA_t<Row>{}, {rows, depth, 1});
    auto sb = cutlass::make_cute_packed_stride(typename Kernel::StrideB{}, {cols, depth, 1});
    auto sc = cutlass::make_cute_packed_stride(typename Kernel::StrideC{}, {rows, cols, 1});
    Utility sizes(shape, sa);
    DeviceArray<uint8_t> a(sizes.get_raw_tensor_A_bytes()), b(cols * depth * cute::sizeof_bits_v<B> / 8);
    DeviceArray<uint8_t> packed(sizes.get_compressed_tensor_A_bytes()), meta(sizes.get_tensor_E_bytes());
    DeviceArray<Out> out(rows * cols);
    std::vector<float> x(rows * depth), y(cols * depth);
    // Sparse NVFP4 selects two pairs in every eight values. The other
    // formats select two scalar positions in each group of four.
    constexpr int pair = std::is_same_v<A, F4> ? 2 : 1;
    for (int i = 0; i < rows * depth; i++) {
        int j = i / pair;
        bool keep = (j + j / 4 + i / depth) % 4 < 2;
        x[i] = keep ? (i % 5 < 2 ? -1 : 2) : 0;
        set_input<A>(a, i, x[i]);
    }
    for (int i = 0; i < cols * depth; i++) {
        y[i] = i % 7 - 3;
        set_input<B>(b, i, y[i]);
    }
    a.upload();
    b.upload();
    typename Compress::Arguments input{shape, {reinterpret_cast<A*>(a.ptr), sa, reinterpret_cast<A*>(packed.ptr), meta.ptr}, {hardware()}};
    run_cutlass<Compress>(input);
    auto la = Sparse::fill_layoutA(shape);
    auto le = Sparse::fill_layoutE(shape);
    auto left = reinterpret_cast<typename Mainloop::ArrayElementA*>(packed.ptr);
    auto right = reinterpret_cast<typename Mainloop::ArrayElementB*>(b.ptr);
    auto launch = [&](auto... scales) {
        typename Gemm::Arguments args{
            cutlass::gemm::GemmUniversalMode::kGemm,
            shape,
            {left, la, right, sb, meta.ptr, le, scales...},
            {{1.0f, 0.0f}, out.ptr, sc, out.ptr, sc},
        };
        run_cutlass<Gemm>(args);
    };
    if constexpr (std::is_same_v<A, Half>) {
        launch();
    } else {
        using Config = typename Mainloop::Sm1xxBlkScaledConfig;
        using Scale = typename Product::FormatA::ScaleFactorType;
        auto lsa = Config::tile_atom_to_shape_SFA(shape);
        auto lsb = Config::tile_atom_to_shape_SFB(shape);
        DeviceArray<Scale> as(cute::size(cute::filter_zeros(lsa)));
        DeviceArray<Scale> bs(cute::size(cute::filter_zeros(lsb)));
        auto scale = [](auto& s, auto layout, auto& values) {
            for (int i = 0; i < int(values.size()); i++) {
                int idx = layout(i / depth, i % depth, 0);
                float v = float(1 << ((idx + idx / 7) % 3));
                s.host[idx] = Scale(v);
                values[i] *= v;
            }
            s.upload();
        };
        scale(as, lsa, x);
        scale(bs, lsb, y);
        launch(as.ptr, lsa, bs.ptr, lsb);
    }
    out.download();
    Comparison diff{0};
    for (int i = 0; i < rows; i++) {
        for (int j = 0; j < cols; j++) {
            float sum = 0;
            for (int k = 0; k < depth; k++) {
                sum += x[i * depth + k] * y[j * depth + k];
            }
            diff.check(float(out.host[i * cols + j]), float(Out(sum)));
        }
    }
    std::printf("Sparse %s passed elements=%d\n", name, diff.count);
}

int main() {
    check<HalfProduct>("FP16");
    check<NvProduct>("NVFP4");
    check<MxProduct>("MXFP8 x MXFP4");
    check<MxSixProduct>("MXFP8 x MXFP6");
    return 0;
}
