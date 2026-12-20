/* CUTLASS example 75. Group FP8 token projections by expert, then
 * combine two weighted results for each token in the original order. */
#include "cutlassCheck.cuh"
#include <cutlass/gemm/group_array_problem_shape.hpp>
#include <cutlass/gemm/collective/collective_builder.hpp>
#include <cutlass/epilogue/collective/collective_builder.hpp>
#include <cutlass/gemm/device/gemm_universal_adapter.h>
#include <cutlass/util/packed_stride.hpp>

using Arch = cutlass::arch::Sm100;
using Op = cutlass::arch::OpClassTensorOp;
using Row = cutlass::layout::RowMajor;
using Col = cutlass::layout::ColumnMajor;
using Input = cutlass::float_e4m3_t;
using Half = cutlass::half_t;
using Shape = cute::Shape<int, int, int>;
using Problem = cutlass::gemm::GroupProblemShape<Shape>;
using Tile = cute::Shape<cute::_128, cute::_128, cute::_128>;
using Cluster = cute::Shape<cute::_1, cute::_1, cute::_1>;
using Epilogue = cutlass::epilogue::collective::CollectiveBuilder<
    Arch, Op, Tile, Cluster, cutlass::epilogue::collective::EpilogueTileAuto,
    float, float, Half, Col*, 8, Half, Col*, 8,
    cutlass::epilogue::PtrArrayTmaWarpSpecialized1Sm>::CollectiveOp;
using Stages = cutlass::gemm::collective::StageCountAutoCarveout<sizeof(Epilogue::SharedStorage)>;
using Mainloop = cutlass::gemm::collective::CollectiveBuilder<
    Arch, Op, Input, Row*, 16, Input, Col*, 16, float, Tile, Cluster,
    Stages, cutlass::gemm::KernelPtrArrayTmaWarpSpecialized1SmSm100>::CollectiveOp;
using Kernel = cutlass::gemm::kernel::GemmUniversal<Problem, Mainloop, Epilogue>;
using Gemm = cutlass::gemm::device::GemmUniversalAdapter<Kernel>;

constexpr int experts = 3, tokens = 24, dim = 128;
constexpr int matrix = dim * dim, capacity = tokens * dim;

struct Route {
    int expert, row;
    float weight;
};

// Each expert has a fixed capacity but only receives its selected rows.
// Ties go to the lower expert ID. Atomic allocation can change row order.
__global__ void route(const Input* x, const Input* gate, Route* routes, int* counts) {
    int t = threadIdx.x;
    float scores[experts];
    for (int e = 0; e < experts; e++) {
        float sum = 0;
        for (int j = 0; j < dim; j++) {
            sum += float(x[t * dim + j]) * float(gate[e * dim + j]);
        }
        scores[e] = sum;
    }
    int best = scores[1] > scores[0], next = 1 - best;
    if (scores[2] > scores[best]) {
        next = best;
        best = 2;
    } else if (scores[2] > scores[next]) {
        next = 2;
    }
    float w = 1.0f / (1.0f + expf((scores[next] - scores[best]) * 0.125f));
    routes[2 * t] = {best, atomicAdd(counts + best, 1), w};
    routes[2 * t + 1] = {next, atomicAdd(counts + next, 1), 1.0f - w};
}

__global__ void dispatch(const Input* x, const Route* routes, const int* counts,
                         Input* packed, Shape* shapes) {
    int i = blockIdx.x, k = threadIdx.x;
    if (!i && k < experts) {
        shapes[k] = Shape{counts[k], int(dim), int(dim)};
    }
    Route r = routes[i];
    packed[r.expert * capacity + r.row * dim + k] = x[(i / 2) * dim + k];
}

__global__ void activate(const Half* hidden, const Route* routes, Input* packed) {
    Route r = routes[blockIdx.x];
    int k = threadIdx.x;
    float value = float(hidden[r.expert * capacity + k * tokens + r.row]);
    packed[r.expert * capacity + r.row * dim + k] = Input(fmaxf(0.0f, value));
}

__global__ void combine(const Half* data, const Route* routes, float* out) {
    int t = blockIdx.x, j = threadIdx.x;
    float sum = 0;
    for (int i = 0; i < 2; i++) {
        Route r = routes[t * 2 + i];
        sum += r.weight * float(data[r.expert * capacity + j * tokens + r.row]);
    }
    out[t * dim + j] = sum;
}

static void project(DeviceArray<Shape>& shapes, Input* a, Input* b, Half* d) {
    DeviceArray<Kernel::InternalStrideA> sa(experts);
    DeviceArray<Kernel::InternalStrideB> sb(experts);
    DeviceArray<Kernel::InternalStrideC> sc(experts);
    DeviceArray<const Input*> pa(experts), pb(experts);
    DeviceArray<const Half*> pc(experts);
    DeviceArray<Half*> pd(experts);
    for (int e = 0; e < experts; e++) {
        sa.host[e] = cutlass::make_cute_packed_stride(Kernel::InternalStrideA{}, {tokens, dim, 1});
        sb.host[e] = cutlass::make_cute_packed_stride(Kernel::InternalStrideB{}, {dim, dim, 1});
        sc.host[e] = cutlass::make_cute_packed_stride(Kernel::InternalStrideC{}, {tokens, dim, 1});
        pa.host[e] = a + e * capacity;
        pb.host[e] = b + e * matrix;
        pc.host[e] = pd.host[e] = d + e * capacity;
    }
    pa.upload();
    pb.upload();
    pc.upload();
    pd.upload();
    sa.upload();
    sb.upload();
    sc.upload();
    Gemm::Arguments args{
        cutlass::gemm::GemmUniversalMode::kGrouped,
        {experts, shapes.ptr, nullptr},
        {pa.ptr, sa.ptr, pb.ptr, sb.ptr},
        {{1.0f, 0.0f}, pc.ptr, sc.ptr, pd.ptr, sc.ptr},
        hardware(),
    };
    run_cutlass<Gemm>(args);
}

static float dot(const Input* a, const Input* b) {
    float sum = 0;
    for (int k = 0; k < dim; k++) {
        sum += float(a[k]) * float(b[k]);
    }
    return sum;
}

int main() {
    DeviceArray<Input> x(capacity), gate(experts * dim), packed(experts * capacity);
    DeviceArray<Input> up(experts * matrix), down(experts * matrix);
    DeviceArray<Half> hidden(experts * capacity), output(experts * capacity);
    DeviceArray<float> out(capacity);
    DeviceArray<Shape> shapes(experts);
    DeviceArray<Route> routes(tokens * 2);
    DeviceArray<int> counts(experts);
    x.fill(47);
    gate.fill(221);
    up.fill(19);
    down.fill(71);
    counts.upload();
    hidden.poison();
    output.poison();
    route<<<1, tokens>>>(x.ptr, gate.ptr, routes.ptr, counts.ptr);
    CUDA_CHECK(cudaGetLastError());
    dispatch<<<tokens * 2, dim>>>(x.ptr, routes.ptr, counts.ptr, packed.ptr, shapes.ptr);
    CUDA_CHECK(cudaGetLastError());
    project(shapes, packed.ptr, up.ptr, hidden.ptr);
    activate<<<tokens * 2, dim>>>(hidden.ptr, routes.ptr, packed.ptr);
    CUDA_CHECK(cudaGetLastError());
    project(shapes, packed.ptr, down.ptr, output.ptr);
    combine<<<tokens, dim>>>(output.ptr, routes.ptr, out.ptr);
    CUDA_CHECK(cudaGetLastError());

    counts.download();
    routes.download();
    hidden.download();
    output.download();
    out.download();
    Comparison products{0}, result{0.0001}, weights{0.000001};
    bool seen[experts][tokens] = {};
    for (int t = 0; t < tokens; t++) {
        const Input* in = x.host.data() + t * dim;
        float logits[experts];
        int ids[] = {0, 1, 2};
        for (int e = 0; e < experts; e++) {
            logits[e] = dot(in, gate.host.data() + e * dim) / 8;
        }
        std::stable_sort(ids, ids + experts, [&](int i, int j) { return logits[i] > logits[j]; });
        double total = std::exp(double(logits[ids[0]])) + std::exp(double(logits[ids[1]]));
        double expected[dim] = {};
        for (int i = 0; i < 2; i++) {
            int e = ids[i];
            Route r = routes.host[2 * t + i];
            if (r.expert != e || r.row < 0 || r.row >= tokens ||
                r.row >= counts.host[e] || seen[e][r.row]) {
                std::fprintf(stderr, "Invalid expert routing for token %d\n", t);
                return 1;
            }
            seen[e][r.row] = true;
            double w = std::exp(double(logits[e])) / total;
            weights.check(r.weight, w);
            Input activation[dim];
            for (int j = 0; j < dim; j++) {
                float v = float(Half(dot(in, up.host.data() + e * matrix + j * dim)));
                products.check(float(hidden.host[e * capacity + j * tokens + r.row]), v);
                activation[j] = Input(std::max(v, 0.0f));
            }
            for (int j = 0; j < dim; j++) {
                float v = float(Half(dot(activation, down.host.data() + e * matrix + j * dim)));
                products.check(float(output.host[e * capacity + j * tokens + r.row]), v);
                expected[j] += w * v;
            }
        }
        for (int j = 0; j < dim; j++) {
            result.check(out.host[t * dim + j], expected[j]);
        }
    }
    std::printf("Grouped FP8 MoE passed rows=%d,%d,%d products=%d outputs=%d max_error=%g\n",
                counts.host[0], counts.host[1], counts.host[2], products.count, result.count, result.maximum);
    return 0;
}
