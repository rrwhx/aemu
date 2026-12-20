/* Deterministic inference checks for NVIDIA's guest cuDNN library. */
#include "dnnCheck.h"
#include <cuda_fp16.h>
#include <cuda_bf16.h>

template <class T, class U = T>
static void check_conv(cudnnHandle_t handle, const char* name, cudnnDataType_t type,
                       int channels, int groups, int size, bool tensor = false) {
    std::printf("Testing %s\n", name);
    auto format = tensor || type == CUDNN_DATA_INT8 ? CUDNN_TENSOR_NHWC : CUDNN_TENSOR_NCHW;
    Image in(channels, size, size, type, format);
    Image out(channels, size, size, type == CUDNN_DATA_INT8 ? CUDNN_DATA_FLOAT : type, format);
    DeviceArray<T> x(in.size()), w(channels * (channels / groups) * 9);
    DeviceArray<U> y(out.size());
    for (int i = 0; i < in.size(); i++) {
        x.host[i] = T(float((i * 13 + i / 7) % 7 - 3));
    }
    for (int i = 0; i < int(w.host.size()); i++) {
        w.host[i] = T(float((i * 7 + i / 3) % 5 - 2));
    }
    x.upload();
    w.upload();
    y.poison();
    convolution(handle, in, x.ptr, w.ptr, out, y.ptr, 3, groups, type);
    auto ref = reference_conv(in, x.host.data(), w.host, out, 3, groups, 1);
    y.download();
    Comparison diff{0};
    for (int i = 0; i < out.size(); i++) {
        diff.check(float(y.host[i]), float(U(ref[i])));
    }
    std::printf("cuDNN %s passed elements=%d\n", name, diff.count);
}

static void check_ops(cudnnHandle_t handle) {
    Image in(4, 8, 8), params(4, 1, 1), out(4, 4, 4);
    DeviceArray<float> x(in.size()), y(in.size()), z(out.size());
    DeviceArray<float> scale(4), bias(4), mean(4), variance(4);
    x.fill(15);
    scale.fill(17);
    bias.fill(3);
    mean.fill(42);
    variance.host = {1, 2, 3, 4};
    variance.upload();
    constexpr double epsilon = 1e-4;
    dnn(cudnnBatchNormalizationForwardInference(handle, CUDNN_BATCHNORM_SPATIAL,
                                                &one, &zero, in.desc, x.ptr, in.desc, y.ptr, params.desc, scale.ptr, bias.ptr,
                                                mean.ptr, variance.ptr, epsilon));
    y.download();
    std::vector<float> ref(in.size());
    Comparison diff{1e-6};
    for (int i = 0; i < in.size(); i++) {
        int c = i / 64;
        ref[i] = bias.host[c] + scale.host[c] * (x.host[i] - mean.host[c]) /
                                    std::sqrt(variance.host[c] + epsilon);
        diff.check(y.host[i], ref[i]);
    }
    std::printf("cuDNN batch normalization passed elements=%d\n", diff.count);
    auto pooled = max_pool(handle, in, y, out, z, 2, ref);
    z.download();
    Comparison cmp{1e-6};
    for (int i = 0; i < out.size(); i++) {
        cmp.check(z.host[i], pooled[i]);
    }
    std::printf("cuDNN max pooling passed elements=%d\n", cmp.count);
}

int main() {
    std::setbuf(stdout, nullptr);
    cudnnHandle_t handle;
    dnn(cudnnCreate(&handle));
    check_conv<float>(handle, "FP32", CUDNN_DATA_FLOAT, 1, 1, 16);
    check_ops(handle);
    check_conv<__half>(handle, "FP16", CUDNN_DATA_HALF, 8, 1, 8);
    check_conv<__half>(handle, "NHWC FP16", CUDNN_DATA_HALF, 32, 1, 16, true);
    check_conv<__nv_bfloat16>(handle, "BF16", CUDNN_DATA_BFLOAT16, 8, 1, 8);
    check_conv<float>(handle, "grouped FP32", CUDNN_DATA_FLOAT, 8, 2, 8);
    check_conv<int8_t, float>(handle, "INT8", CUDNN_DATA_INT8, 8, 1, 8);
    dnn(cudnnDestroy(handle));
    std::puts("cuDNN convolution passed");
    return 0;
}
