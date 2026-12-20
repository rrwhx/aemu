/* CUTLASS SM100 collective with one 128x128 output tile per CTA pair. */
#include "dense.h"
#include "cutlassCheck.cuh"
#include <cutlass/gemm/device/gemm_universal_adapter.h>
#include <cutlass/gemm/collective/collective_builder.hpp>
#include <cutlass/epilogue/collective/collective_builder.hpp>
#include <cutlass/util/packed_stride.hpp>

using Arch = cutlass::arch::Sm100;
using TensorOp = cutlass::arch::OpClassTensorOp;
using Layout = cutlass::layout::ColumnMajor;
using Tile = cute::Shape<cute::_128, cute::_128, cute::_64>;
using Cluster = cute::Shape<cute::_2, cute::_1, cute::_1>;
using Epilogue = cutlass::epilogue::collective::CollectiveBuilder<
    Arch, TensorOp, Tile, Cluster, cutlass::epilogue::collective::EpilogueTileAuto,
    float, float, float, Layout, 4, float, Layout, 4,
    cutlass::epilogue::collective::EpilogueScheduleAuto>::CollectiveOp;
using Stages = cutlass::gemm::collective::StageCountAutoCarveout<sizeof(Epilogue::SharedStorage)>;
using Half = cutlass::half_t;
using Mainloop = cutlass::gemm::collective::CollectiveBuilder<
    Arch, TensorOp, Half, Layout, 8, Half, Layout, 8, float, Tile, Cluster,
    Stages, cutlass::gemm::collective::KernelScheduleAuto>::CollectiveOp;
using Kernel = cutlass::gemm::kernel::GemmUniversal<
    cute::Shape<int, int, int, int>, Mainloop, Epilogue>;
using Gemm = cutlass::gemm::device::GemmUniversalAdapter<Kernel>;

int main() {
    Dense d(false);
    constexpr int n = Dense::n;
    auto a = cutlass::make_cute_packed_stride(Kernel::StrideA{}, {n, n, 1});
    auto b = cutlass::make_cute_packed_stride(Kernel::StrideB{}, {n, n, 1});
    auto c = cutlass::make_cute_packed_stride(Kernel::StrideC{}, {n, n, 1});
    Gemm::Arguments args{cutlass::gemm::GemmUniversalMode::kGemm,
                         {n, n, n, 1},
                         {reinterpret_cast<Half*>(d.a), a, reinterpret_cast<Half*>(d.b), b},
                         {{1.0f, 0.0f}, d.c, c, d.c, c}};
    run_cutlass<Gemm>(args);
    return d.verify() ? 0 : 1;
}
