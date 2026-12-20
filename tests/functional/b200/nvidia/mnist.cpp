/* ONNX Model Zoo MNIST-12. Keep all intermediate activations on the
 * device and download snapshots for an independent CPU comparison. */
#include "blasCheck.cuh"
#include "dnnCheck.h"
#include "mnist-data.h"

template <size_t N>
static void upload(DeviceArray<float>& a, const float (&values)[N]) {
    std::copy_n(values, N, a.host.begin());
    a.upload();
}

static void compare(DeviceArray<float>& device, const std::vector<float>& expected,
                    Comparison& diff) {
    device.download();
    for (size_t i = 0; i < expected.size(); i++) {
        diff.check(device.host[i], expected[i]);
    }
}

struct Stage {
    Image conv, pooled, bias;
    DeviceArray<float> weights, offsets, y, z;
    int stride;

    Stage(const Image& input, int channels, int stride)
        : conv(channels, input.h, input.w), pooled(channels, input.h / stride, input.w / stride),
          bias(channels, 1, 1), weights(25 * channels * input.channels), offsets(channels),
          y(conv.size()), z(pooled.size()), stride(stride) {
    }

    std::vector<float> run(cudnnHandle_t handle, cudnnActivationDescriptor_t relu, const Image& in,
                           DeviceArray<float>& x, const std::vector<float>& ref, Comparison& diff) {
        convolution(handle, in, x.ptr, weights.ptr, conv, y.ptr, 5, 1, CUDNN_DATA_FLOAT);
        auto result = reference_conv(in, ref.data(), weights.host, conv, 5, 1, 2);
        compare(y, result, diff);
        dnn(cudnnAddTensor(handle, &one, bias.desc, offsets.ptr, &one, conv.desc, y.ptr));
        dnn(cudnnActivationForward(handle, relu, &one, conv.desc, y.ptr, &zero, conv.desc, y.ptr));
        for (int i = 0; i < conv.size(); i++) {
            result[i] = std::max(0.0f, result[i] + offsets.host[i / (conv.h * conv.w)]);
        }
        compare(y, result, diff);
        auto pooled_ref = max_pool(handle, conv, y, pooled, z, stride, result);
        compare(z, pooled_ref, diff);
        return pooled_ref;
    }
};

int main() {
    std::setbuf(stdout, nullptr);
    cudnnHandle_t handle;
    cublasHandle_t blas;
    cudnnActivationDescriptor_t relu;
    dnn(cudnnCreate(&handle));
    dnn(cudnnCreateActivationDescriptor(&relu));
    dnn(cudnnSetActivationDescriptor(relu, CUDNN_ACTIVATION_RELU, CUDNN_PROPAGATE_NAN, 0));
    check(cublasCreate(&blas));
    Image input(1, 28, 28);
    DeviceArray<float> x(input.size()), w(256 * 10), y(10);
    Stage first(input, 8, 2), second(first.pooled, 16, 3);
    upload(first.weights, filter1);
    upload(first.offsets, bias1);
    upload(second.weights, filter2);
    upload(second.offsets, bias2);
    upload(w, matrix);

    Comparison layers{2e-4}, fixture{2e-4};
    unsigned correct = 0;
    for (int example = -1; example < int(sizeof(labels)); example++) {
        if (example < 0) {
            upload(x, sample);
        } else {
            for (int i = 0; i < input.size(); i++) {
                x.host[i] = pixels[example * input.size() + i] / 255.0f;
            }
            x.upload();
        }
        auto a = first.run(handle, relu, input, x, x.host, layers);
        auto b = second.run(handle, relu, first.pooled, first.z, a, layers);
        upload(y, bias3);
        // Row-major [256,10] is the column-major [10,256] transpose.
        check(cublasSgemv(blas, CUBLAS_OP_N, 10, 256, &one, w.ptr, 10, second.z.ptr, 1,
                          &one, y.ptr, 1));
        std::vector<float> expected(10);
        for (int j = 0; j < 10; j++) {
            double sum = bias3[j];
            for (int i = 0; i < 256; i++) {
                sum += double(b[i]) * matrix[10 * i + j];
            }
            expected[j] = sum;
        }
        compare(y, expected, layers);
        auto prediction = std::max_element(y.host.begin(), y.host.end()) - y.host.begin();
        if (example < 0) {
            for (int i = 0; i < 10; i++) {
                fixture.check(y.host[i], logits[i]);
            }
            std::printf("ONNX reference passed logits=%d max_error=%g\n", fixture.count, fixture.maximum);
        } else {
            std::printf("MNIST sample=%d expected=%d predicted=%td\n", example, labels[example], prediction);
            correct += prediction == labels[example];
        }
    }
    check(cublasDestroy(blas));
    dnn(cudnnDestroyActivationDescriptor(relu));
    dnn(cudnnDestroy(handle));
    std::printf("MNIST correct=%u/%zu elements=%d max_error=%g\n", correct, sizeof(labels),
                layers.count, layers.maximum);
    return correct == sizeof(labels) ? 0 : 1;
}
