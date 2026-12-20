// Exercise CUDA objects through the guest driver, including the copy
// engine's array upload/download and both point and filtered lookups.
#include "computeCheck.cuh"

constexpr int width = 37, height = 27, pixels = width * height;

static cudaTextureObject_t texture(const cudaResourceDesc& res, cudaTextureAddressMode mode,
                                   bool linear = false, bool normalized = false) {
    cudaTextureDesc sampler{};
    sampler.addressMode[0] = sampler.addressMode[1] = mode;
    sampler.filterMode = linear ? cudaFilterModeLinear : cudaFilterModePoint;
    sampler.normalizedCoords = normalized;
    sampler.readMode = normalized ? cudaReadModeNormalizedFloat : cudaReadModeElementType;
    cudaTextureObject_t object;
    CUDA_CHECK(cudaCreateTextureObject(&object, &res, &sampler, nullptr));
    return object;
}

__global__ void fetch(cudaTextureObject_t buffer, cudaTextureObject_t pitch, float* result) {
    int i = threadIdx.x;
    float2 v = tex1Dfetch<float2>(buffer, i);
    result[i * 3] = v.x;
    result[i * 3 + 1] = v.y;
    float x = float(i % 8) + 1;
    float y = float(i / 8) + 1;
    result[i * 3 + 2] = tex2D<float>(pitch, x, y);
}

static void check_linear() {
    DeviceArray<float> x(64), out(3 * 32);
    x.fill(192);
    float* image;
    size_t pitch;
    CUDA_CHECK(cudaMallocPitch(&image, &pitch, 8 * sizeof(float), 4));
    CUDA_CHECK(cudaMemcpy2D(image, pitch, x.host.data(), 32, 32, 4, cudaMemcpyHostToDevice));
    cudaResourceDesc res{};
    res.resType = cudaResourceTypeLinear;
    res.res.linear = {x.ptr, cudaCreateChannelDesc<float2>(), x.bytes()};
    auto buffer = texture(res, cudaAddressModeClamp);
    res = {};
    res.resType = cudaResourceTypePitch2D;
    res.res.pitch2D = {image, cudaCreateChannelDesc<float>(), 8, 4, pitch};
    auto pitched = texture(res, cudaAddressModeClamp, true);
    fetch<<<1, 32>>>(buffer, pitched, out.ptr);
    out.download();
    Comparison cmp{0};
    for (int i = 0; i < 32; i++) {
        cmp.check(out.host[3 * i], x.host[2 * i]);
        cmp.check(out.host[3 * i + 1], x.host[2 * i + 1]);
        int right = i % 8 == 7 ? i : i + 1;
        int down = i < 24 ? 8 : 0;
        float mean = (x.host[i] + x.host[right] + x.host[i + down] + x.host[right + down]) / 4;
        cmp.check(out.host[3 * i + 2], mean);
    }
    CUDA_CHECK(cudaDestroyTextureObject(pitched));
    CUDA_CHECK(cudaDestroyTextureObject(buffer));
    CUDA_CHECK(cudaFree(image));
    std::printf("Linear and pitched textures passed values=%d\n", cmp.count);
}

__global__ void read_array(cudaTextureObject_t tex, cudaSurfaceObject_t surface, float* out) {
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < pixels) {
        int x = i % width, y = i / width;
        out[i] = tex2D<float>(tex, x + 0.5f, y + 0.5f);
        out[pixels + i] = tex2D<float>(tex, x - 0.5f, y + 0.5f);
        out[2 * pixels + i] = surf2Dread<float>(surface, x * 4, y);
        out[3 * pixels + i] = surf2Dread<float>(surface, (x - 1) * 4, y, cudaBoundaryModeZero);
        out[4 * pixels + i] = surf2Dread<float>(surface, (x + 1) * 4, y, cudaBoundaryModeClamp);
    }
}

__global__ void write_array(cudaSurfaceObject_t surface, const float* in) {
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < pixels) {
        int x = i % width, y = i / width;
        surf2Dwrite(in[i] * 2, surface, x * 4, y);
        surf2Dwrite(-7.f, surface, x * 4, y + height, cudaBoundaryModeZero);
    }
}

static void check_array() {
    DeviceArray<float> values(5 * pixels);
    std::vector<float> src(pixels);
    for (int i = 0; i < pixels; i++) {
        src[i] = 3 * i + 1;
    }
    cudaChannelFormatDesc fmt = cudaCreateChannelDesc<float>();
    cudaArray_t array;
    CUDA_CHECK(cudaMallocArray(&array, &fmt, width, height, cudaArraySurfaceLoadStore));
    size_t stride = width * sizeof(float);
    CUDA_CHECK(cudaMemcpy2DToArray(array, 0, 0, src.data(), stride, stride, height,
                                   cudaMemcpyHostToDevice));
    cudaResourceDesc res{};
    res.resType = cudaResourceTypeArray;
    res.res.array.array = array;
    auto tex = texture(res, cudaAddressModeBorder);
    cudaSurfaceObject_t surface;
    CUDA_CHECK(cudaCreateSurfaceObject(&surface, &res));
    read_array<<<(pixels + 127) / 128, 128>>>(tex, surface, values.ptr);
    values.download();
    Comparison cmp{0};
    for (int i = 0; i < pixels; i++) {
        float left = i % width ? src[i - 1] : 0;
        cmp.check(values.host[i], src[i]);
        cmp.check(values.host[pixels + i], left);
        cmp.check(values.host[2 * pixels + i], src[i]);
        cmp.check(values.host[3 * pixels + i], left);
        cmp.check(values.host[4 * pixels + i], (i + 1) % width ? src[i + 1] : src[i]);
    }
    write_array<<<(pixels + 127) / 128, 128>>>(surface, values.ptr);
    std::vector<float> result(pixels);
    CUDA_CHECK(cudaMemcpy2DFromArray(result.data(), stride, array, 0, 0, stride, height,
                                     cudaMemcpyDeviceToHost));
    for (int i = 0; i < pixels; i++) {
        cmp.check(result[i], 2 * src[i]);
    }
    CUDA_CHECK(cudaDestroySurfaceObject(surface));
    CUDA_CHECK(cudaDestroyTextureObject(tex));
    CUDA_CHECK(cudaFreeArray(array));
    std::printf("Array texture and surface passed values=%d\n", cmp.count);
}

__global__ void colors(cudaTextureObject_t tex, float4* out) {
    int i = threadIdx.x;
    out[i] = tex2D<float4>(tex, (i % 8 + 1.5f) / 8, (i / 8 - 0.5f) / 4);
}

static void check_colors() {
    cudaArray_t array;
    auto fmt = cudaCreateChannelDesc<uchar4>();
    CUDA_CHECK(cudaMallocArray(&array, &fmt, 8, 4));
    unsigned char bytes[128];
    for (int i = 0; i < 128; i++) {
        bytes[i] = 31 * i + 9;
    }
    CUDA_CHECK(cudaMemcpy2DToArray(array, 0, 0, bytes, 32, 32, 4, cudaMemcpyHostToDevice));
    cudaResourceDesc res{};
    res.resType = cudaResourceTypeArray;
    res.res.array.array = array;
    auto tex = texture(res, cudaAddressModeWrap, false, true);
    DeviceArray<float4> out(32);
    colors<<<1, 32>>>(tex, out.ptr);
    out.download();
    Comparison cmp{1e-6};
    for (int i = 0; i < 32; i++) {
        int index = ((i / 8 + 3) % 4) * 8 + (i + 1) % 8;
        auto v = out.host[i];
        int j = 4 * index;
        for (float f : {v.x, v.y, v.z, v.w}) {
            cmp.check(f, bytes[j++] / 255.0);
        }
    }
    CUDA_CHECK(cudaDestroyTextureObject(tex));
    CUDA_CHECK(cudaFreeArray(array));
    std::printf("Normalized texture passed values=%d\n", cmp.count);
}

__global__ void sample_line(cudaTextureObject_t tex, cudaSurfaceObject_t surface, float2* out) {
    int i = threadIdx.x;
    // 0.9981 rounds to 1.0 with eight fractional bits in a filter weight.
    out[i].x = tex1D<float>(tex, float(i) + 1.4981f);
    out[i].y = surf1Dread<float>(surface, (i - 1) * 4, cudaBoundaryModeZero);
}

static void check_line() {
    cudaArray_t array;
    auto fmt = cudaCreateChannelDesc<float>();
    CUDA_CHECK(cudaMallocArray(&array, &fmt, width, 0, cudaArraySurfaceLoadStore));
    float src[width];
    for (int i = 0; i < width; i++) {
        src[i] = i * i - 1;
    }
    CUDA_CHECK(cudaMemcpy2DToArray(array, 0, 0, src, sizeof(src), sizeof(src), 1,
                                   cudaMemcpyHostToDevice));
    cudaResourceDesc res{};
    res.resType = cudaResourceTypeArray;
    res.res.array.array = array;
    auto tex = texture(res, cudaAddressModeClamp, true);
    cudaSurfaceObject_t surface;
    CUDA_CHECK(cudaCreateSurfaceObject(&surface, &res));
    DeviceArray<float2> out(width);
    sample_line<<<1, width>>>(tex, surface, out.ptr);
    out.download();
    Comparison cmp{0};
    for (int i = 0; i < width; i++) {
        cmp.check(out.host[i].x, src[i < width - 1 ? i + 1 : i]);
        cmp.check(out.host[i].y, i ? src[i - 1] : 0);
    }
    CUDA_CHECK(cudaDestroySurfaceObject(surface));
    CUDA_CHECK(cudaDestroyTextureObject(tex));
    CUDA_CHECK(cudaFreeArray(array));
    std::printf("1D filtering and surface passed values=%d\n", cmp.count);
}

int main() {
    std::setbuf(stdout, nullptr);
    check_linear();
    check_array();
    check_colors();
    check_line();
    return 0;
}
