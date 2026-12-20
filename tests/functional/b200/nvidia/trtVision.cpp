/* Run an exported classifier with TensorRT. Its only input is the image. */
#include "tensorRTCheck.h"
#include "visionCheck.cuh"
#include <NvOnnxParser.h>
#include <string>

int main(int argc, char** argv) {
    std::string name(argv[0]);
    trt::Session session(argc, argv, true);
    if (session.needs_build()) {
        std::unique_ptr<nvonnxparser::IParser> parser(
            nvonnxparser::createParser(*session.net, session.logger));
        trt::require(parser && parser->parseFromFile((name + ".onnx").c_str(), 2), "parse classifier");
        session.build();
    }
    VisionFixture fixture;
    fixture.open("TRT", (name + ".bin").c_str());
    DeviceArray<float> input(session.input_size()), output(session.output_size());
    fixture.upload(input);
    session.run(input, output);
    if (output.host.size() != 1000) {
        fixture.compare("attention", output);
        fixture.finish();
        std::printf("TRT attention outputs=%zu\n", output.host.size());
        return 0;
    }
    fixture.compare("logits", output);
    int label = fixture.classification(output);
    std::printf("TRT vision class=%d logits=1000\n", label);
    return label == 258 ? 0 : 1;
}
