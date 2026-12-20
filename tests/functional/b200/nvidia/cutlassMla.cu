/* CUTLASS example 77, paged latent attention on a pair of Blackwell CTAs. */
#include "cutlassCheck.cuh"
#include "device/sm100_mla.hpp"
#include "kernel/sm100_mla_tile_scheduler.hpp"

using namespace cute;
using namespace cutlass::fmha;
using Half = cutlass::half_t;
using MlaTile = Shape<_128, _128, Shape<_512, _64>>;
using Kernel = kernel::Sm100FmhaMlaKernelTmaWarpspecialized<
    MlaTile, Half, float, Half, float, kernel::Sm100MlaIndividualTileScheduler>;
using Attention = device::MLA<Kernel>;

int main() {
    constexpr int batch = 2, heads = 128, latent = 512, width = latent + 64;
    constexpr int page_size = 128, pages = 2, capacity = pages * page_size;
    DeviceArray<Half> q(batch * heads * width), cache(batch * capacity * width);
    DeviceArray<Half> output(batch * heads * latent);
    DeviceArray<float> lse(batch * heads);
    DeviceArray<int> lengths(batch), table(batch * pages);
    q.fill(41);
    cache.fill(95);
    lengths.host = {93, 173};
    table.host = {2, 0, 3, 1};
    lengths.upload();
    table.upload();
    Kernel::TensorStride query{width, _1{}, heads * width};
    Kernel::TensorStride page{width, _1{}, page_size * width};
    Kernel::TensorStride out{latent, _1{}, heads * latent};
    float scale = 1.0f / std::sqrt(192.0f);
    Attention::Arguments args{
        {_128{}, capacity, {_512{}, _64{}}, batch},
        {scale, q.ptr, query, q.ptr + latent, query, cache.ptr, page, cache.ptr + latent, page, lengths.ptr, table.ptr, {_1{}, pages}, batch * pages, page_size},
        {output.ptr, out, lse.ptr, {_1{}, heads}},
        hardware(),
        1,
        nullptr,
    };
    run_cutlass<Attention>(args);
    output.download();
    lse.download();
    Comparison diff{0.001}, logsum{0.001};
    for (int b = 0; b < batch; b++) {
        for (int h = 0; h < heads; h++) {
            int i = b * heads + h;
            double expected = check_attention(
                diff, q.host.data() + i * width, output.host.data() + i * latent,
                lengths.host[b], width, latent, scale, [&](int j) {
                    int id = table.host[b * pages + j / page_size];
                    const Half* row = cache.host.data() + (id * page_size + j % page_size) * width;
                    return std::make_pair(row, row);
                });
            logsum.check(lse.host[i], expected);
        }
    }
    std::printf("MLA paged attention passed elements=%d max_error=%g lse_error=%g\n",
                diff.count, diff.maximum, logsum.maximum);
    return 0;
}
