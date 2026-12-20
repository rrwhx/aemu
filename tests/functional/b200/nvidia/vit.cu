/* Torchvision ViT-B/16. The CPU supplies the image as 196 flat patches.
 * All projections, attention, normalization and residuals run on the GPU. */
#include "blasCheck.cuh"
#include "transformer.cuh"
#include "visionCheck.cuh"
#include <cuda_fp16.h>

constexpr int tokens = 197, width = 768, heads = 12, depth = width / heads;
constexpr int elements = tokens * width, scores = heads * tokens * tokens;
static VisionFixture model;
static cublasHandle_t blas;
static constexpr float one = 1, zero = 0;

__global__ void bias(float* x, const float* offset, const float* residual, int size, int columns) {
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < size) {
        float v = x[i] + offset[i % columns];
        x[i] = residual ? v + residual[i] : v;
    }
}

__global__ void narrow(const float* x, __half* out, int size, bool gelu) {
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < size) {
        float v = x[i];
        if (gelu) {
            v *= 0.5f * (1 + erff(v * 0.7071067811865475f));
        }
        out[i] = __float2half_rn(v);
    }
}

__global__ void normalize(const float* x, const float* scale, const float* offset, __half* out) {
    int base = blockIdx.x * width;
    float sum = 0;
    for (int i = threadIdx.x; i < width; i += 32) {
        sum += x[base + i];
    }
    float mean = warp_sum(sum) / width;
    float variance = 0;
    for (int i = threadIdx.x; i < width; i += 32) {
        float d = x[base + i] - mean;
        variance += d * d;
    }
    float inv = rsqrtf(warp_sum(variance) / width + 1e-6f);
    for (int i = threadIdx.x; i < width; i += 32) {
        out[base + i] = __float2half_rn((x[base + i] - mean) * inv * scale[i] + offset[i]);
    }
}

__global__ void softmax(const float* logits, __half* out) {
    int base = blockIdx.x * tokens;
    float largest = -INFINITY;
    for (int i = threadIdx.x; i < tokens; i += 32) {
        largest = fmaxf(largest, logits[base + i]);
    }
    largest = warp_max(largest);
    float sum = 0;
    for (int i = threadIdx.x; i < tokens; i += 32) {
        sum += __expf(logits[base + i] - largest);
    }
    float inv = 1.f / warp_sum(sum);
    for (int i = threadIdx.x; i < tokens; i += 32) {
        out[base + i] = __float2half_rn(__expf(logits[base + i] - largest) * inv);
    }
}

static void linear(const __half* x, int rows, int in, int out, float* dst,
                   const float* residual = nullptr) {
    DeviceArray<__half> weight(out * in);
    DeviceArray<float> offset(out);
    model.upload(weight);
    model.upload(offset);
    check(cublasGemmEx(blas, CUBLAS_OP_T, CUBLAS_OP_N, out, rows, in, &one,
                       weight.ptr, CUDA_R_16F, in, x, CUDA_R_16F, in, &zero, dst,
                       CUDA_R_32F, out, CUBLAS_COMPUTE_32F, CUBLAS_GEMM_DEFAULT));
    bias<<<(rows * out + 255) / 256, 256>>>(dst, offset.ptr, residual, rows * out, out);
    CUDA_CHECK(cudaDeviceSynchronize());
}

static void norm(const float* x, __half* out, int rows) {
    DeviceArray<float> scale(width), offset(width);
    model.upload(scale);
    model.upload(offset);
    normalize<<<rows, 32>>>(x, scale.ptr, offset.ptr, out);
    CUDA_CHECK(cudaDeviceSynchronize());
}

static void attention(const __half* qkv, __half* out) {
    // Each head starts 64 values after the previous one. Q, K and V
    // occupy separate 768-element spans of each token's projected row.
    DeviceArray<float> logits(scores), attended(elements);
    DeviceArray<__half> probabilities(scores);
    const float factor = 0.125f;
    check(cublasGemmStridedBatchedEx(blas, CUBLAS_OP_T, CUBLAS_OP_N, tokens, tokens, depth,
                                     &factor, qkv + width, CUDA_R_16F, 3 * width, depth,
                                     qkv, CUDA_R_16F, 3 * width, depth, &zero, logits.ptr, CUDA_R_32F,
                                     tokens, tokens * tokens, heads, CUBLAS_COMPUTE_32F, CUBLAS_GEMM_DEFAULT));
    softmax<<<heads * tokens, 32>>>(logits.ptr, probabilities.ptr);
    check(cublasGemmStridedBatchedEx(blas, CUBLAS_OP_N, CUBLAS_OP_N, depth, tokens, tokens,
                                     &one, qkv + 2 * width, CUDA_R_16F, 3 * width, depth,
                                     probabilities.ptr, CUDA_R_16F, tokens, tokens * tokens, &zero,
                                     attended.ptr, CUDA_R_32F, width, depth, heads,
                                     CUBLAS_COMPUTE_32F, CUBLAS_GEMM_DEFAULT));
    narrow<<<(elements + 255) / 256, 256>>>(attended.ptr, out, elements, false);
    CUDA_CHECK(cudaDeviceSynchronize());
}

int main() {
    std::setbuf(stdout, nullptr);
    model.open("ViT", "/vit.bin");
    check(cublasCreate(&blas));
    DeviceArray<float> x(elements), y(elements), tmp(4 * elements), position(elements);
    DeviceArray<__half> patches(elements - width), work(4 * elements), normalized(elements);
    model.upload(patches);
    linear(patches.ptr, tokens - 1, width, width, x.ptr + width);
    DeviceArray<float> cls(width);
    model.upload(cls);
    model.upload(position);
    CUDA_CHECK(cudaMemcpy(x.ptr, cls.ptr, width * sizeof(float), cudaMemcpyDeviceToDevice));
    check(cublasSaxpy(blas, elements, &one, position.ptr, 1, x.ptr, 1));
    model.compare("embedding", x);
    for (int layer = 0; layer < 12; ++layer) {
        norm(x.ptr, normalized.ptr, tokens);
        linear(normalized.ptr, tokens, width, 3 * width, tmp.ptr);
        narrow<<<(3 * elements + 255) / 256, 256>>>(tmp.ptr, work.ptr, 3 * elements, false);
        attention(work.ptr, normalized.ptr);
        linear(normalized.ptr, tokens, width, width, y.ptr, x.ptr);
        model.compare("attention", y);
        norm(y.ptr, normalized.ptr, tokens);
        linear(normalized.ptr, tokens, width, 4 * width, tmp.ptr);
        narrow<<<(4 * elements + 255) / 256, 256>>>(tmp.ptr, work.ptr, 4 * elements, true);
        linear(work.ptr, tokens, 4 * width, width, x.ptr, y.ptr);
        model.compare("mlp", x);
    }
    DeviceArray<float> logits(1000);
    norm(x.ptr, normalized.ptr, 1);
    linear(normalized.ptr, 1, width, 1000, logits.ptr);
    model.compare("logits", logits);
    check(cublasDestroy(blas));
    int label = model.classification(logits);
    std::printf("ViT class=%d blocks=12 checks=%d max_relative_l2=%g\n", label, model.checks, model.largest);
    return label == 258 && model.checks == 26 ? 0 : 1;
}
