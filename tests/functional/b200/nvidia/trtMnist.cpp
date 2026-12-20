/* Parse the original MNIST-12 ONNX model and verify both logits and labels. */
#include "tensorRTCheck.h"
#include "mnist-data.h"
#include <NvOnnxParser.h>

int main(int argc, char** argv) {
    trt::Session session(argc, argv);
    if (session.needs_build()) {
        std::unique_ptr<nvonnxparser::IParser> parser(
            nvonnxparser::createParser(*session.net, session.logger));
        trt::require(parser && parser->parseFromFile("/mnist-12.onnx", 2), "parse MNIST");
        session.config->clearFlag(nvinfer1::BuilderFlag::kTF32);
        session.build();
    }

    DeviceArray<float> input(784), output(10);
    std::copy_n(sample, input.host.size(), input.host.begin());
    input.upload();
    session.run(input, output);
    Comparison reference{2e-4};
    for (int i = 0; i < 10; ++i) {
        reference.check(output.host[i], logits[i]);
    }
    for (size_t n = 0; n < sizeof(labels); ++n) {
        for (size_t i = 0; i < input.host.size(); ++i) {
            input.host[i] = pixels[n * input.host.size() + i] / 255.f;
        }
        input.upload();
        session.run(input, output);
        auto best = std::max_element(output.host.begin(), output.host.end());
        trt::require(best - output.host.begin() == labels[n], "MNIST prediction");
    }
    std::printf("TRT MNIST correct=%zu logits=%d max_error=%g\n",
                sizeof(labels), reference.count, reference.maximum);
}
