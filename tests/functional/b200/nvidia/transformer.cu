/* One pre-norm decoder block with deterministic inputs and no model files.
 * One warp per token. The independent scalar reference accumulates in double. */
#include "check.cuh"
#include "transformer.cuh"
#include <cmath>
#include <algorithm>

namespace {
constexpr int tokens = 16;
constexpr int width = 32;
constexpr int hidden = 64;
constexpr int tile = tokens * hidden;
constexpr float epsilon = 1e-5f;

enum Buffer { X,
              WQ,
              WK,
              WV,
              WO,
              W1,
              W2,
              Norm,
              Q,
              K,
              V,
              Prob,
              Context,
              Skip,
              Act,
              Y,
              Count };
constexpr int capacity = width * hidden;
static float host[Count][capacity];
static float* device[Count];
static bool dump;

__global__ void rms_norm(const float* x, float* y) {
    int i = blockIdx.x * width + threadIdx.x;
    float value = x[i];
    y[i] = value * rsqrtf(warp_sum(value * value) * (1.0f / width) + epsilon);
}

__global__ void causal_softmax(float* row) {
    unsigned lane = threadIdx.x;
    row += blockIdx.x * tokens;
    float x = lane <= blockIdx.x ? row[lane] * 0.176776695f : -1e20f;
    float m = warp_max(x);
    float weight = __expf(x - m);
    float p = weight / warp_sum(weight);
    if (lane < tokens) {
        row[lane] = p;
    }
}

__global__ void silu(float* data) {
    unsigned i = blockIdx.x * hidden + threadIdx.x;
    float x = data[i];
    data[i] = x / (1.0f + __expf(-x));
}

void compare(Buffer buf, int length) {
    float actual[capacity];
    CUDA_CHECK(cudaGetLastError());
    CUDA_CHECK(cudaMemcpy(actual, device[buf], length * sizeof(float), cudaMemcpyDeviceToHost));
    if (dump) {
        dump_values(actual, length);
    }
    for (int i = 0; i < length; i++) {
        float expected = host[buf][i];
        if (!(std::fabs(actual[i] - expected) <= 2e-5f * (1 + std::fabs(expected)))) {
            std::fprintf(stderr, "Buffer %d index %d got %.9g expected %.9g\n",
                         buf, i, actual[i], expected);
            std::exit(1);
        }
    }
}

void normalize(Buffer input) {
    rms_norm<<<tokens, width>>>(device[input], device[Norm]);
    for (int i = 0; i < tokens; i++) {
        double ss = 0;
        for (int j = 0; j < width; j++) {
            double x = host[input][i * width + j];
            ss += x * x;
        }
        double rms = std::sqrt(ss / width + epsilon);
        for (int j = 0; j < width; j++) {
            host[Norm][i * width + j] = host[input][i * width + j] / rms;
        }
    }
    compare(Norm, tokens * width);
}

template <int cols = width, int depth = width, bool transpose = true>
void multiply(Buffer a, Buffer b, Buffer out, Buffer skip = Count) {
    if (skip == Count) {
        product<cols, depth, transpose, false><<<tokens, cols>>>(
            device[a], device[b], nullptr, device[out]);
    } else {
        product<cols, depth, transpose, true><<<tokens, cols>>>(
            device[a], device[b], device[skip], device[out]);
    }
    for (int i = 0; i < tokens; i++) {
        for (int j = 0; j < cols; j++) {
            double acc = 0;
            for (int k = 0; k < depth; k++) {
                acc += (double)host[a][i * depth + k] * host[b][transpose ? j * depth + k : k * cols + j];
            }
            int index = i * cols + j;
            host[out][index] = acc + (skip == Count ? 0 : host[skip][index]);
        }
    }
    compare(out, tokens * cols);
}

void attention() {
    multiply(Norm, WQ, Q);
    multiply(Norm, WK, K);
    multiply(Norm, WV, V);
    multiply<tokens>(Q, K, Prob);
    causal_softmax<<<tokens, width>>>(device[Prob]);
    for (int i = 0; i < tokens; i++) {
        float* row = host[Prob] + i * tokens;
        double m = *std::max_element(row, row + i + 1);
        double total = 0;
        for (int j = 0; j <= i; j++) {
            total += std::exp((row[j] - m) / std::sqrt((double)width));
        }
        for (int j = 0; j < tokens; j++) {
            row[j] = j <= i ? std::exp((row[j] - m) / std::sqrt((double)width)) / total : 0;
        }
    }
    compare(Prob, tokens * tokens);
    std::puts("Causal softmax passed");
    multiply<width, tokens, false>(Prob, V, Context);
    multiply(Context, WO, Skip, X);
    std::puts("Attention passed");
}
} // namespace

int main(int argc, char** argv) {
    dump = argc == 2 && !std::strcmp(argv[1], "--values");
    std::setbuf(stdout, nullptr);
    unsigned seed = 42;
    for (int b = 0; b < Count; b++) {
        CUDA_CHECK(cudaMalloc(&device[b], sizeof(host[b])));
        if (b <= W2) {
            for (auto& x : host[b]) {
                seed = seed * 1664525u + 1013904223u;
                x = ((int)(seed >> 24) - 128) * (b ? 1.0f / 1024 : 1.0f / 128);
            }
            CUDA_CHECK(cudaMemcpy(device[b], host[b], sizeof(host[b]), cudaMemcpyHostToDevice));
        }
    }
    normalize(X);
    std::puts("RMSNorm passed");
    attention();
    normalize(Skip);
    multiply<hidden>(Norm, W1, Act);
    silu<<<tokens, hidden>>>(device[Act]);
    for (int i = 0; i < tile; i++) {
        double x = host[Act][i];
        host[Act][i] = x / (1 + std::exp(-x));
    }
    compare(Act, tile);
    multiply<width, hidden>(Act, W2, Y, Skip);
    for (auto ptr : device) {
        CUDA_CHECK(cudaFree(ptr));
    }
    std::puts("Transformer block passed");
}
