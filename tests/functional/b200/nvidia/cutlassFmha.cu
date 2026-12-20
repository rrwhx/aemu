/* Run the forward kernel from CUTLASS example 77 on one head. */
#include "cutlassCheck.cuh"
#include <type_traits>
#include "device/fmha.hpp"
#include "collective/fmha_fusion.hpp"
#include "collective/sm100_fmha_fwd_mainloop_tma_warpspecialized.hpp"
#include "collective/sm100_fmha_fwd_epilogue_tma_warpspecialized.hpp"
#include "kernel/fmha_tile_scheduler.hpp"
#include "kernel/sm100_fmha_fwd_kernel_tma_warpspecialized.hpp"

using namespace cute;
using namespace cutlass::fmha;
using Half = cutlass::half_t;
using Heads = tuple<tuple<int, int>, int>;
using ShapeQK = tuple<int, int, int, Heads>;
using Query = tuple<int, _1, Heads>;
using Key = tuple<int, _1, tuple<tuple<_0, int>, int>>;
using Stats = tuple<_1, Heads>;

template <typename Input, class Mask = collective::NoMask>
static void check(const char* name, double tolerance) {
    using Mainloop = collective::Sm100FmhaFwdMainloopTmaWarpspecialized<
        Input, float, float, Shape<_256, _128, _64>, Query, Key, Key, Mask>;
    using Epilogue = collective::Sm100FmhaFwdEpilogueTmaWarpspecialized<
        Half, float, typename Mainloop::TileShapePV, Query, Stats>;
    using Attention = device::FMHA<kernel::Sm100FmhaFwdKernelTmaWarpspecialized<
        ShapeQK, Mainloop, Epilogue, kernel::IndividualTileScheduler>>;

    constexpr int rows = 256, keys = 256, dim = 64;
    DeviceArray<Input> data((rows + 2 * keys) * dim);
    DeviceArray<Half> output(rows * dim);
    DeviceArray<float> lse(rows);
    data.fill(42);
    Input *q = data.ptr, *k = q + rows * dim, *v = k + keys * dim;
    Query query{dim, _1{}, {{dim, dim}, rows * dim}};
    Key key{dim, _1{}, {{_0{}, dim}, keys * dim}};
    Stats stats{_1{}, {{rows, rows}, rows}};
    typename Attention::Arguments args{
        {rows, keys, dim, {{1, 1}, 1}},
        {q, query, k, key, v, key},
        {output.ptr, query, lse.ptr, stats},
        hardware(),
    };
    run_cutlass<Attention>(args);
    output.download();

    Comparison diff{tolerance};
    for (int i = 0; i < rows; i++) {
        int visible = std::is_same_v<Mask, collective::CausalMask> ? i + 1 : keys;
        check_attention(diff, data.host.data() + i * dim, output.host.data() + i * dim,
                        visible, dim, dim, 1.0 / std::sqrt(dim), [&](int j) {
                            const Input* row = data.host.data() + (rows + j) * dim;
                            return std::make_pair(row, row + keys * dim);
                        });
    }
    std::printf("CUTLASS FMHA %s passed elements=%d max_error=%g\n", name, diff.count, diff.maximum);
}

int main() {
    check<Half>("FP16", 0.001);
    check<cutlass::float_e4m3_t>("FP8", 0.01);
    check<Half, collective::CausalMask>("causal", 0.001);
    return 0;
}
