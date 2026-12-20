/* Helpers shared by the optional cuDNN inference tests. */
#pragma once
#include "computeCheck.cuh"
#include "convCheck.h"
#include <cudnn.h>

static void dnn(cudnnStatus_t status) {
    if (status != CUDNN_STATUS_SUCCESS) {
        std::fprintf(stderr, "cuDNN error %s\n", cudnnGetErrorString(status));
        std::exit(1);
    }
}

struct Image : ImageShape {
    cudnnTensorFormat_t format;
    cudnnTensorDescriptor_t desc;

    Image(int channels, int h, int w, cudnnDataType_t type = CUDNN_DATA_FLOAT,
          cudnnTensorFormat_t format = CUDNN_TENSOR_NCHW)
        : ImageShape{channels, h, w, format == CUDNN_TENSOR_NHWC}, format(format) {
        dnn(cudnnCreateTensorDescriptor(&desc));
        dnn(cudnnSetTensor4dDescriptor(desc, format, type, 1, channels, h, w));
    }
    Image(const Image&) = delete;
    Image& operator=(const Image&) = delete;
    ~Image() {
        dnn(cudnnDestroyTensorDescriptor(desc));
    }
};

static constexpr float one = 1, zero = 0;

/* Symmetric padding for odd square kernels, including strided projections. */
static void convolution(cudnnHandle_t handle, const Image& in, const void* src,
                        const void* weights, const Image& out, void* dst,
                        int kernel, int groups, cudnnDataType_t type, int stride = 1) {
    cudnnFilterDescriptor_t filter;
    cudnnConvolutionDescriptor_t conv;
    dnn(cudnnCreateFilterDescriptor(&filter));
    dnn(cudnnSetFilter4dDescriptor(filter, type, in.format, out.channels,
                                   in.channels / groups, kernel, kernel));
    dnn(cudnnCreateConvolutionDescriptor(&conv));
    dnn(cudnnSetConvolution2dDescriptor(conv, kernel / 2, kernel / 2, stride, stride, 1, 1,
                                        CUDNN_CROSS_CORRELATION,
                                        type == CUDNN_DATA_INT8 ? CUDNN_DATA_INT32 : CUDNN_DATA_FLOAT));
    dnn(cudnnSetConvolutionGroupCount(conv, groups));
    bool tensor = in.format == CUDNN_TENSOR_NHWC && type == CUDNN_DATA_HALF;
    if (tensor) {
        dnn(cudnnSetConvolutionMathType(conv, CUDNN_TENSOR_OP_MATH));
    }
    const auto algo = tensor ? CUDNN_CONVOLUTION_FWD_ALGO_IMPLICIT_PRECOMP_GEMM : CUDNN_CONVOLUTION_FWD_ALGO_IMPLICIT_GEMM;
    size_t bytes;
    dnn(cudnnGetConvolutionForwardWorkspaceSize(handle, in.desc, filter, conv, out.desc, algo, &bytes));
    void* workspace = nullptr;
    if (bytes) {
        CUDA_CHECK(cudaMalloc(&workspace, bytes));
    }
    dnn(cudnnConvolutionForward(handle, &one, in.desc, src, filter, weights, conv, algo,
                                workspace, bytes, &zero, out.desc, dst));
    CUDA_CHECK(cudaDeviceSynchronize());
    if (workspace) {
        CUDA_CHECK(cudaFree(workspace));
    }
    dnn(cudnnDestroyConvolutionDescriptor(conv));
    dnn(cudnnDestroyFilterDescriptor(filter));
}

static std::vector<float> max_pool(cudnnHandle_t handle, const Image& in, DeviceArray<float>& x,
                                   const Image& out, DeviceArray<float>& y, int stride,
                                   const std::vector<float>& ref) {
    cudnnPoolingDescriptor_t pool;
    dnn(cudnnCreatePoolingDescriptor(&pool));
    dnn(cudnnSetPooling2dDescriptor(pool, CUDNN_POOLING_MAX, CUDNN_PROPAGATE_NAN,
                                    stride, stride, 0, 0, stride, stride));
    dnn(cudnnPoolingForward(handle, pool, &one, in.desc, x.ptr, &zero, out.desc, y.ptr));
    dnn(cudnnDestroyPoolingDescriptor(pool));
    std::vector<float> result(out.size(), -INFINITY);
    for (int i = 0; i < out.size(); ++i) {
        int c = i / (out.h * out.w), r = i / out.w % out.h, col = i % out.w;
        for (int j = 0; j < stride * stride; j++) {
            int index = in.index(c, r * stride + j / stride, col * stride + j % stride);
            result[i] = std::max(result[i], ref[index]);
        }
    }
    return result;
}
