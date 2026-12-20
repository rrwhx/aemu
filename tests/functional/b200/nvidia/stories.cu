/* FP32 autoregressive inference for the public stories260K checkpoint.
 * Keep the weights and per-layer KV cache resident across decode steps. */
#include "stories.h"
#include "check.cuh"
#include "transformer.cuh"

namespace {
constexpr int dim = 64, hidden = 172, layers = 5, heads = 8, kv_heads = 4;
constexpr int vocab = 512, context = 512;
constexpr int head = dim / heads, kv = kv_heads * head;
constexpr int config[] = {dim, hidden, layers, heads, kv_heads, vocab, context};

// llama2.c version 0 layout. The classifier shares the embedding table.
struct Checkpoint {
    int header[7];
    float embedding[vocab * dim];
    float att_norm[layers][dim];
    float q[layers][dim * dim], k[layers][kv * dim], v[layers][kv * dim];
    float out[layers][dim * dim];
    float ffn_norm[layers][dim];
    float gate[layers][hidden * dim], down[layers][dim * hidden], up[layers][hidden * dim];
    float final_norm[dim];
    float cosine[context][head / 2], sine[context][head / 2];
};

// A single-token projection is a one-row product with transposed weights.
template <int rows, int cols = dim, bool residual = false>
void project(const float* x, const float* weights, float* out) {
    product<rows, cols, true, residual><<<1, rows>>>(x, weights, residual ? out : nullptr, out);
}

__global__ void norm(const float* x, const float* scale, float* out) {
    int i = threadIdx.x;
    float a = x[i], b = x[i + 32];
    float factor = rsqrtf(warp_sum(a * a + b * b) * (1.0f / dim) + 1e-5f);
    out[i] = scale[i] * (factor * a);
    out[i + 32] = scale[i + 32] * (factor * b);
}

__device__ void rotate_pair(float* p, float c, float s) {
    float a = p[0], b = p[1];
    p[0] = c * a - s * b;
    p[1] = s * a + c * b;
}

__global__ void rotate(float* q, float* k, const float* cosine, const float* sine) {
    int pair = threadIdx.x, i = pair * 2;
    float c = cosine[pair % (head / 2)], s = sine[pair % (head / 2)];
    rotate_pair(q + i, c, s);
    if (i < kv) {
        rotate_pair(k + i, c, s);
    }
}

// One warp per query head. Each pair of query heads shares one KV head.
__global__ void attention(const float* q, const float* keys, const float* values,
                          int pos, float* out) {
    __shared__ float scores[context];
    int lane = threadIdx.x, h = blockIdx.x;
    int base = h / (heads / kv_heads) * head;
    float maximum = -1e30f;
    for (int t = lane; t <= pos; t += 32) {
        float score = 0;
#pragma unroll
        for (int j = 0; j < head; j++) {
            score += q[h * head + j] * keys[t * kv + base + j];
        }
        score *= rsqrtf(float(head));
        scores[t] = score;
        maximum = fmaxf(maximum, score);
    }
    maximum = warp_max(maximum);
    float sum = 0;
    for (int t = lane; t <= pos; t += 32) {
        float w = __expf(scores[t] - maximum);
        scores[t] = w;
        sum += w;
    }
    float inv = 1.0f / warp_sum(sum);
    __syncwarp();
    if (lane < head) {
        float x = 0;
        for (int t = 0; t <= pos; t++) {
            x += (scores[t] * inv) * values[t * kv + base + lane];
        }
        out[h * head + lane] = x;
    }
}

__global__ void swiglu(float* gate, const float* up) {
    int i = threadIdx.x;
    float x = gate[i];
    gate[i] = x * (1.0f / (1.0f + __expf(-x))) * up[i];
}
} // namespace

struct Stories {
    Checkpoint weights;
    float key[layers][context * kv], value[layers][context * kv];
    float x[dim], tmp[dim], query[dim], gate[hidden], up[hidden], logits[vocab];
};

Stories* stories_load(const void* checkpoint, size_t size) {
    if (size != sizeof(Checkpoint) || std::memcmp(checkpoint, config, sizeof(config))) {
        std::fprintf(stderr, "Expected the stories260K FP32 checkpoint\n");
        std::exit(1);
    }
    Stories* gpu;
    CUDA_CHECK(cudaMalloc(&gpu, sizeof(*gpu)));
    CUDA_CHECK(cudaMemcpy(&gpu->weights, checkpoint, size, cudaMemcpyHostToDevice));
    return gpu;
}

void stories_step(Stories* gpu, int token, int pos, float* logits) {
    const Checkpoint* w = &gpu->weights;
    CUDA_CHECK(cudaMemcpyAsync(gpu->x, w->embedding + token * dim, sizeof(gpu->x),
                               cudaMemcpyDeviceToDevice));
    for (int i = 0; i < layers; i++) {
        float *keys = gpu->key[i], *values = gpu->value[i];
        norm<<<1, 32>>>(gpu->x, w->att_norm[i], gpu->tmp);
        project<dim>(gpu->tmp, w->q[i], gpu->query);
        project<kv>(gpu->tmp, w->k[i], keys + pos * kv);
        project<kv>(gpu->tmp, w->v[i], values + pos * kv);
        rotate<<<1, dim / 2>>>(gpu->query, keys + pos * kv, w->cosine[pos], w->sine[pos]);
        attention<<<heads, 32>>>(gpu->query, keys, values, pos, gpu->tmp);
        project<dim, dim, true>(gpu->tmp, w->out[i], gpu->x);

        norm<<<1, 32>>>(gpu->x, w->ffn_norm[i], gpu->tmp);
        project<hidden>(gpu->tmp, w->gate[i], gpu->gate);
        project<hidden>(gpu->tmp, w->up[i], gpu->up);
        swiglu<<<1, hidden>>>(gpu->gate, gpu->up);
        project<dim, hidden, true>(gpu->gate, w->down[i], gpu->x);
    }
    norm<<<1, 32>>>(gpu->x, w->final_norm, gpu->tmp);
    project<vocab>(gpu->tmp, w->embedding, gpu->logits);
    CUDA_CHECK(cudaGetLastError());
    CUDA_CHECK(cudaMemcpy(logits, gpu->logits, sizeof(gpu->logits), cudaMemcpyDeviceToHost));
}

void stories_free(Stories* gpu) {
    CUDA_CHECK(cudaFree(gpu));
}
