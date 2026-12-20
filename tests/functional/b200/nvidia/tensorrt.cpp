/* Build and execute a small linear layer plus ReLU in the guest.
 * TensorRT must choose and execute its own implementation. */
#include "tensorRTCheck.h"

using namespace nvinfer1;

int main(int argc, char** argv) {
    constexpr int rows = 16, width = 32, cols = 32;
    trt::Session session(argc, argv);
    std::vector<float> weights(width * cols);
    for (int i = 0; i < width * cols; i++) {
        weights[i] = float((i * 13 + i / 7) % 9 - 4) * 0.125f;
    }
    if (session.needs_build()) {
        auto& net = session.net;
        auto* x = net->addInput("x", DataType::kFLOAT, Dims2{rows, width});
        auto* w = net->addConstant(Dims2{width, cols}, {DataType::kFLOAT, weights.data(), width * cols});
        trt::require(x && w, "inputs");
        auto* mm = net->addMatrixMultiply(*x, MatrixOperation::kNONE, *w->getOutput(0), MatrixOperation::kNONE);
        trt::require(mm, "matrix multiply");
        auto* relu = net->addActivation(*mm->getOutput(0), ActivationType::kRELU);
        trt::require(relu, "ReLU");
        relu->getOutput(0)->setName("y");
        net->markOutput(*relu->getOutput(0));
        session.build();
    }
    DeviceArray<float> input(rows * width), output(rows * cols);
    Comparison diff{0};
    for (int pass = 0; pass < 2; ++pass) {
        input.fill(121 + pass);
        session.run(input, output);
        for (int i = 0; i < rows; i++) {
            for (int j = 0; j < cols; j++) {
                double sum = 0;
                for (int k = 0; k < width; k++) {
                    sum += input.host[i * width + k] * weights[k * cols + j];
                }
                diff.check(output.host[i * cols + j], std::max(sum, 0.0));
            }
        }
    }
    std::printf("TRT linear ReLU passed elements=%d\n", diff.count);
}
