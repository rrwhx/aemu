/* Single-sequence Stories42M kernels. The Python driver passes contiguous
 * host arrays and retains the per-layer KV cache between calls. */
#include "transformer.cuh"
#include <math_constants.h>
#include <climits>
#include <cstdint>

namespace {
constexpr int heads = 8, width = 64, dim = heads * width, context = 128;

__global__ void normalize(float* x, const float* weight, int cols, float eps) {
    x += blockIdx.x * cols;
    float sum = 0;
    for (int i = threadIdx.x; i < cols; i += 32) {
        sum += x[i] * x[i];
    }
    float inv = rsqrtf(warp_sum(sum) / cols + eps);
    for (int i = threadIdx.x; i < cols; i += 32) {
        x[i] = x[i] * inv * weight[i];
    }
}

template <bool swiglu>
__global__ void combine(float* x, const float* y, int size) {
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < size) {
        float a = x[i];
        x[i] = swiglu ? a / (1.0f + __expf(-a)) * y[i] : a + y[i];
    }
}

// One warp rotates the 32 adjacent pairs in a query and its new key.
__global__ void rope(float2* q, float2* k, int pos) {
    int pair = threadIdx.x, i = blockIdx.x * 32 + pair;
    float angle = (pos + blockIdx.x / heads) * __powf(10000.0f, -pair / 32.0f);
    float s, c;
    __sincosf(angle, &s, &c);
    float2 a = q[i], b = k[i];
    q[i] = make_float2(c * a.x - s * a.y, s * a.x + c * a.y);
    k[i] = make_float2(c * b.x - s * b.y, s * b.x + c * b.y);
}

// FP32 online softmax over the causal prefix. Each lane accumulates two
// output components, sharing the score reduction across the head.
__global__ void attend(float2* q, const float2* keys, const float2* values, int pos) {
    int i = blockIdx.x * 32 + threadIdx.x;
    int offset = i % (dim / 2);
    float2 query = q[i], sum = {};
    float maximum = -CUDART_INF_F, norm = 0;
    for (int t = 0; t <= pos + int(blockIdx.x) / heads; ++t) {
        int j = t * (dim / 2) + offset;
        float2 k = keys[j], v = values[j];
        float score = warp_sum(query.x * k.x + query.y * k.y) * rsqrtf(float(width));
        float next = fmaxf(maximum, score);
        float old = __expf(maximum - next), weight = __expf(score - next);
        norm = norm * old + weight;
        sum.x = sum.x * old + weight * v.x;
        sum.y = sum.y * old + weight * v.y;
        maximum = next;
    }
    q[i] = make_float2(sum.x / norm, sum.y / norm);
}

// GGUF MXFP4 pairs values 16 positions apart. Use half the UE8M0 scale
// with doubled E2M1 levels, including the subnormal scales at e = 0, 1.
__device__ float half_scale(unsigned e) {
    return __uint_as_float(e < 2 ? 0x00200000u << e : (e - 1) << 23);
}

__global__ void quantize(const float* x, uint8_t* packed) {
    int lane = threadIdx.x;
    float v = x[blockIdx.x * 32 + lane], a = fabsf(v);
    float peak = warp_max(a);
    // Match GGUF's rounded FP32 log2 even just below a power of two.
    uint8_t e = peak ? int(floorf(log2f(peak))) + 125 : 0;
    float d = half_scale(e);
    // The GGUF encoder picks the first nearest level, including +0.
    unsigned code = (a > 0.5f * d) + (a > 1.5f * d) + (a > 2.5f * d) +
                    (a > 3.5f * d) + (a > 5 * d) + (a > 7 * d) + (a > 10 * d);
    if (v < 0 && code) {
        code |= 8;
    }
    unsigned high = __shfl_down_sync(0xffffffff, code, 16);
    packed += blockIdx.x * 17;
    if (!lane) {
        packed[0] = e;
    }
    if (lane < 16) {
        packed[lane + 1] = code | (high << 4);
    }
}

__global__ void dequantize(const uint8_t* packed, float* x) {
    int lane = threadIdx.x;
    packed += blockIdx.x * 17;
    unsigned byte = packed[1 + lane % 16];
    unsigned code = lane < 16 ? byte & 15 : byte >> 4;
    int level = code & 7;
    int twice = level <= 4 ? level : level == 5 ? 6
                                 : level == 6   ? 8
                                                : 12;
    x[blockIdx.x * 32 + lane] = (code & 8 ? -twice : twice) * half_scale(packed[0]);
}

// Keep ownership within each C call, including early CUDA error returns.
template <class T>
struct Buffer {
    T* ptr = nullptr;
    Buffer() = default;
    Buffer(const Buffer&) = delete;
    Buffer& operator=(const Buffer&) = delete;
    ~Buffer() {
        if (ptr) {
            cudaFree(ptr);
        }
    }

    cudaError_t write(const T* src, int size, int offset = 0) {
        return cudaMemcpy(ptr + offset, src, sizeof(T) * size, cudaMemcpyHostToDevice);
    }

    cudaError_t init(int size, const T* src = nullptr) {
        cudaError_t status = cudaMalloc(&ptr, sizeof(T) * size);
        return status == cudaSuccess && src ? write(src, size) : status;
    }

    cudaError_t read(T* dst, int size, int offset = 0) {
        return cudaMemcpy(dst, ptr + offset, sizeof(T) * size, cudaMemcpyDeviceToHost);
    }
};

#define TRY(call)                \
    do {                         \
        cudaError_t rc = (call); \
        if (rc != cudaSuccess)   \
            return rc;           \
    } while (0)

template <bool swiglu>
int elementwise(int size, const float* x, const float* y, float* out) {
    if (size <= 0 || !x || !y || !out) {
        return cudaErrorInvalidValue;
    }
    Buffer<float> a, b;
    TRY(a.init(size, x));
    TRY(b.init(size, y));
    combine<swiglu><<<1 + (size - 1) / 128, 128>>>(a.ptr, b.ptr, size);
    TRY(cudaGetLastError());
    return a.read(out, size);
}
} // namespace

extern "C" int mxfp4_swiglu(int size, const float* gate, const float* up, float* out) {
    return elementwise<true>(size, gate, up, out);
}

extern "C" int mxfp4_add(int size, const float* x, const float* y, float* out) {
    return elementwise<false>(size, x, y, out);
}

extern "C" int mxfp4_rmsnorm(int m, int cols, float eps, const float* x, const float* weight, float* out) {
    if (m <= 0 || cols <= 0 || m > INT_MAX / cols || !x || !weight || !out) {
        return cudaErrorInvalidValue;
    }
    Buffer<float> data, scale;
    TRY(data.init(m * cols, x));
    TRY(scale.init(cols, weight));
    normalize<<<m, 32>>>(data.ptr, scale.ptr, cols, eps);
    TRY(cudaGetLastError());
    return data.read(out, m * cols);
}

extern "C" int mxfp4_attention(int m, int pos, const float* q, const float* k, const float* v,
                               float* keys, float* values, float* out) {
    if (pos < 0 || m <= 0 || pos > context - m || !q || !k || !v || !keys || !values || !out) {
        return cudaErrorInvalidValue;
    }
    int start = pos * dim, size = m * dim;
    Buffer<float> queries, kc, vc;
    TRY(queries.init(size, q));
    TRY(kc.init(start + size));
    TRY(vc.init(start + size));
    if (start) {
        TRY(kc.write(keys, start));
        TRY(vc.write(values, start));
    }
    TRY(kc.write(k, size, start));
    TRY(vc.write(v, size, start));
    auto query = reinterpret_cast<float2*>(queries.ptr);
    auto key = reinterpret_cast<float2*>(kc.ptr);
    rope<<<m * heads, 32>>>(query, key + start / 2, pos);
    TRY(cudaGetLastError());
    attend<<<m * heads, 32>>>(query, key, reinterpret_cast<float2*>(vc.ptr), pos);
    TRY(cudaGetLastError());
    TRY(kc.read(keys + start, size, start));
    TRY(vc.read(values + start, size, start));
    return queries.read(out, size);
}

extern "C" int mxfp4_quantize(int size, const float* x, uint8_t* packed) {
    if (size <= 0 || size % 32 || !x || !packed) {
        return cudaErrorInvalidValue;
    }
    int blocks = size / 32;
    Buffer<float> data;
    Buffer<uint8_t> codes;
    TRY(data.init(size, x));
    TRY(codes.init(blocks * 17));
    quantize<<<blocks, 32>>>(data.ptr, codes.ptr);
    TRY(cudaGetLastError());
    return codes.read(packed, blocks * 17);
}

extern "C" int mxfp4_dequantize(int size, const uint8_t* packed, float* out) {
    if (size <= 0 || size % 32 || !packed || !out) {
        return cudaErrorInvalidValue;
    }
    int blocks = size / 32;
    Buffer<uint8_t> codes;
    Buffer<float> data;
    TRY(codes.init(blocks * 17, packed));
    TRY(data.init(size));
    dequantize<<<blocks, 32>>>(codes.ptr, data.ptr);
    TRY(cudaGetLastError());
    return data.read(out, size);
}
