/* ResNet-18/50 on the guest NVIDIA stack. References are downloaded only
 * for comparison. The next operator consumes the device's own output. */
#include "blasCheck.cuh"
#include "dnnCheck.h"
#include "visionCheck.cuh"
#include <cuda_fp16.h>
#include <memory>

struct Tensor {
    Image image;
    DeviceArray<__half> data;

    Tensor(int channels, int width)
        : image(channels, width, width, CUDNN_DATA_HALF, CUDNN_TENSOR_NHWC), data(image.size()) {
    }
};

static VisionFixture model;
static int convs;

static void activate(cudnnHandle_t handle, Tensor& x) {
    cudnnActivationDescriptor_t relu;
    dnn(cudnnCreateActivationDescriptor(&relu));
    dnn(cudnnSetActivationDescriptor(relu, CUDNN_ACTIVATION_RELU, CUDNN_PROPAGATE_NAN, 0));
    dnn(cudnnActivationForward(handle, relu, &one, x.image.desc, x.data.ptr,
                               &zero, x.image.desc, x.data.ptr));
    dnn(cudnnDestroyActivationDescriptor(relu));
}

static std::unique_ptr<Tensor> conv_bn(cudnnHandle_t handle, Tensor& x, int out,
                                       int k, int stride) {
    auto y = std::make_unique<Tensor>(out, x.image.w / stride);
    DeviceArray<__half> filter(out * x.image.channels * k * k);
    model.upload(filter);
    std::printf("ResNet conv=%d input=%dx%d filters=%d kernel=%d stride=%d\n",
                ++convs, x.image.w, x.image.channels, out, k, stride);
    y->data.poison();
    convolution(handle, x.image, x.data.ptr, filter.ptr, y->image, y->data.ptr,
                k, 1, CUDNN_DATA_HALF, stride);
    model.compare("conv", y->data);

    Image params(out, 1, 1, CUDNN_DATA_FLOAT, CUDNN_TENSOR_NHWC);
    DeviceArray<float> scale(out), bias(out), mean(out), var(out);
    model.upload(scale);
    model.upload(bias);
    model.upload(mean);
    model.upload(var);
    dnn(cudnnBatchNormalizationForwardInference(handle, CUDNN_BATCHNORM_SPATIAL,
                                                &one, &zero, y->image.desc, y->data.ptr, y->image.desc, y->data.ptr,
                                                params.desc, scale.ptr, bias.ptr, mean.ptr, var.ptr, 1e-5));
    model.compare("batchnorm", y->data);
    return y;
}

static std::unique_ptr<Tensor> pool(cudnnHandle_t handle, Tensor& x, bool average) {
    int k = average ? x.image.w : 3, stride = average ? k : 2, pad = average ? 0 : 1;
    auto y = std::make_unique<Tensor>(x.image.channels, x.image.w / stride);
    cudnnPoolingDescriptor_t op;
    dnn(cudnnCreatePoolingDescriptor(&op));
    dnn(cudnnSetPooling2dDescriptor(op, average ? CUDNN_POOLING_AVERAGE_COUNT_EXCLUDE_PADDING : CUDNN_POOLING_MAX,
                                    CUDNN_PROPAGATE_NAN, k, k, pad, pad, stride, stride));
    dnn(cudnnPoolingForward(handle, op, &one, x.image.desc, x.data.ptr,
                            &zero, y->image.desc, y->data.ptr));
    dnn(cudnnDestroyPoolingDescriptor(op));
    model.compare(average ? "average" : "max", y->data);
    return y;
}

int main() {
    static_assert(RESNET_DEPTH == 18 || RESNET_DEPTH == 50);
    constexpr bool bottleneck = RESNET_DEPTH == 50;
    constexpr int blocks[] = {3, 4, 6, 3};
    const char* path = bottleneck ? "/resnet50.bin" : "/resnet18.bin";
    std::setbuf(stdout, nullptr);
    model.open("ResNet", path);
    cudnnHandle_t handle;
    cublasHandle_t blas;
    dnn(cudnnCreate(&handle));
    check(cublasCreate(&blas));

    Tensor photo(3, 224);
    model.upload(photo.data);
    auto x = conv_bn(handle, photo, 64, 7, 2);
    activate(handle, *x);
    x = pool(handle, *x, false);
    for (int stage = 0; stage < 4; ++stage) {
        int channels = 64 << stage;
        for (int block = 0; block < (bottleneck ? blocks[stage] : 2); ++block) {
            int stride = stage && !block ? 2 : 1;
            auto a = conv_bn(handle, *x, channels, bottleneck ? 1 : 3, bottleneck ? 1 : stride);
            activate(handle, *a);
            auto b = conv_bn(handle, *a, channels, 3, bottleneck ? stride : 1);
            if (bottleneck) {
                activate(handle, *b);
                b = conv_bn(handle, *b, 4 * channels, 1, 1);
            }
            if (x->image.channels != b->image.channels) {
                x = conv_bn(handle, *x, b->image.channels, 1, stride);
            }
            dnn(cudnnAddTensor(handle, &one, x->image.desc, x->data.ptr,
                               &one, b->image.desc, b->data.ptr));
            activate(handle, *b);
            model.compare("residual", b->data);
            x = std::move(b);
        }
    }
    x = pool(handle, *x, true);
    int width = x->image.channels;
    DeviceArray<__half> weights(1000 * width);
    DeviceArray<float> scores(1000);
    model.upload(weights);
    model.upload(scores);
    check(cublasGemmEx(blas, CUBLAS_OP_T, CUBLAS_OP_N, 1000, 1, width, &one,
                       weights.ptr, CUDA_R_16F, width, x->data.ptr, CUDA_R_16F, width,
                       &one, scores.ptr, CUDA_R_32F, 1000, CUBLAS_COMPUTE_32F, CUBLAS_GEMM_DEFAULT));
    model.compare("logits", scores);
    check(cublasDestroy(blas));
    dnn(cudnnDestroy(handle));
    int label = model.classification(scores);
    std::printf("ResNet-%d class=%d convs=%d checks=%d max_relative_l2=%g\n",
                RESNET_DEPTH, label, convs, model.checks, model.largest);
    return label == 258 ? 0 : 1;
}
