/* CUTLASS example 77 generation with grouped queries and a remapped KV cache. */
#include "cutlassCheck.cuh"
#include "device/fmha.hpp"
#include "collective/fmha_fusion.hpp"
#include "collective/sm100_fmha_gen_mainloop_warpspecialized.hpp"
#include "collective/sm100_fmha_gen_epilogue_warpspecialized.hpp"
#include "kernel/sm100_fmha_gen_kernel_warpspecialized.hpp"
#include "kernel/fmha_tile_scheduler.hpp"

using namespace cute;
using namespace cutlass::fmha;
using Input = cutlass::float_e5m2_t;
using Half = cutlass::half_t;
using Problem = Shape<_1, int, int, Shape<Shape<int, int>, int>>;
using Query = Stride<_0, _1, Stride<Stride<int, int>, int>>;
using Token = Stride<_0, _1, Stride<Stride<_0, int>, int>>;
using Cache = Stride<int, _1, Stride<Stride<_0, int>, int>>;
using Mainloop = collective::Sm100FmhaGenMainloopWarpspecialized<
    Input, float, float, Half, Shape<_128, _64, _128>, Query, Token, Token, Cache, Cache, Query>;
using Epilogue = collective::Sm100FmhaGenEpilogueWarpspecialized<Half, Query>;
using Attention = device::FMHA<kernel::Sm100FmhaGenKernelWarpspecialized<
    Problem, Mainloop, Epilogue, kernel::IndividualTileScheduler>>;

int main() {
    constexpr int batch = 2, dim = 128, groups = 4, heads = 2, capacity = 160;
    constexpr int token = dim * heads, vector_size = token * groups;
    DeviceArray<Input> q(batch * vector_size), k(batch * token), v(batch * token);
    DeviceArray<Input> keys(batch * capacity * token), values(batch * capacity * token);
    DeviceArray<Half> output(batch * vector_size);
    DeviceArray<int> lengths(batch), slots(batch);
    lengths.host = {63, 129};
    slots.host = {1, 0};
    slots.upload();
    keys.fill(42);
    values.fill(77);
    Query query{_0{}, _1{}, {{dim, groups * dim}, vector_size}};
    Token next{_0{}, _1{}, {{_0{}, dim}, token}};
    Cache cache{token, _1{}, {{_0{}, dim}, capacity * token}};
    Comparison diff{0.025};
    for (int step = 0; step < 2; step++) {
        lengths.upload();
        q.fill(100 + step);
        k.fill(200 + step);
        v.fill(300 + step);
        Attention::Arguments args{
            {_1{}, capacity, dim, {{groups, heads}, batch}},
            lengths.ptr,
            slots.ptr,
            q.ptr,
            query,
            k.ptr,
            next,
            v.ptr,
            next,
            keys.ptr,
            cache,
            values.ptr,
            cache,
            output.ptr,
            query,
            hardware(),
        };
        output.poison();
        run_cutlass<Attention>(args);
        output.download();
        for (int b = 0; b < batch; b++) {
            int base = slots.host[b] * capacity * token;
            int offset = base + lengths.host[b] * token;
            std::copy_n(k.host.data() + b * token, token, keys.host.data() + offset);
            std::copy_n(v.host.data() + b * token, token, values.host.data() + offset);
            lengths.host[b]++;
            for (int h = 0; h < heads * groups; h++) {
                int i = b * vector_size + h * dim;
                check_attention(diff, q.host.data() + i, output.host.data() + i, lengths.host[b],
                                dim, dim, 1.0 / std::sqrt(dim), [&](int j) {
                                    int pos = base + j * token + (h / groups) * dim;
                                    return std::make_pair(keys.host.data() + pos, values.host.data() + pos);
                                });
            }
        }
        std::vector<Input> actual(keys.host.size());
        for (auto* buffer : {&keys, &values}) {
            CUDA_CHECK(cudaMemcpy(actual.data(), buffer->ptr, buffer->bytes(), cudaMemcpyDeviceToHost));
            if (std::memcmp(actual.data(), buffer->host.data(), buffer->bytes())) {
                std::fprintf(stderr, "KV cache mismatch on step %d\n", step);
                return 1;
            }
        }
    }
    std::printf("GQA generation passed elements=%d max_error=%g\n", diff.count, diff.maximum);
    return 0;
}
