/* Single-input, single-output inference through the guest TensorRT C++ API. */
#pragma once
#include "computeCheck.cuh"
#include <NvInfer.h>
#include <fstream>
#include <memory>
#include <string>
#include <sys/mount.h>
#include <sys/stat.h>

namespace trt {
using namespace nvinfer1;

class Logger : public ILogger {
    void log(Severity level, const char* msg) noexcept override {
        if (level <= Severity::kINFO) {
            std::printf("TRT %d %s\n", int(level), msg);
        }
    }
};

inline void require(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "TRT failed at %s\n", what);
        std::exit(1);
    }
}

inline size_t elements(Dims dims) {
    require(dims.nbDims >= 0, "tensor dimensions");
    size_t n = 1;
    for (int i = 0; i < dims.nbDims; ++i) {
        require(dims.d[i] > 0 && uint64_t(dims.d[i]) <= SIZE_MAX / n, "tensor extent");
        n *= dims.d[i];
    }
    return n;
}

class Session {
public:
    Logger logger;
    std::unique_ptr<IBuilder> builder;
    std::unique_ptr<INetworkDefinition> net;
    std::unique_ptr<IBuilderConfig> config;

private:
    std::unique_ptr<IRuntime> runtime;
    std::unique_ptr<ICudaEngine> engine;
    std::unique_ptr<IExecutionContext> context;
    cudaStream_t stream{};
    const char* plan_path = "/model.plan";
    const char* input_name = nullptr;
    const char* output_name = nullptr;

    void mount_cache(bool reuse) {
        require(mkdir("/engine", 0755) == 0 &&
                    mount("engine", "/engine", "9p", reuse ? MS_RDONLY : 0,
                          "trans=virtio,version=9p2000.L") == 0,
                "mount engine directory");
        plan_path = "/engine/model.plan";
        cudaDeviceProp prop{};
        CUDA_CHECK(cudaGetDeviceProperties(&prop, 0));
        char config[384];
        std::snprintf(config, sizeof(config), "TRT runtime=%d device=%s sm=%d.%d sms=%d",
                      getInferLibVersion(), prop.name, prop.major, prop.minor, prop.multiProcessorCount);
        std::puts(config);
        if (reuse) {
            std::ifstream metadata("/engine/metadata");
            std::string line;
            while (std::getline(metadata, line)) {
                if (line == config) {
                    return;
                }
            }
            require(false, "saved engine device or runtime mismatch");
        }
    }

    void load() {
        std::ifstream file(plan_path, std::ios::binary | std::ios::ate);
        auto bytes = file.tellg();
        require(bytes > 0 && bytes <= INT32_MAX, "plan size");
        std::vector<char> data(static_cast<size_t>(bytes));
        require(file.seekg(0).read(data.data(), bytes).good(), "read engine");
        std::printf("TRT plan bytes=%zu\n", data.size());
        runtime.reset(createInferRuntime(logger));
        require(bool(runtime), "createInferRuntime");
        engine.reset(runtime->deserializeCudaEngine(data.data(), data.size()));
        require(engine && engine->getNbIOTensors() == 2, "deserializeCudaEngine");
        for (int i = 0; i < 2; ++i) {
            const char* name = engine->getIOTensorName(i);
            if (engine->getTensorIOMode(name) == TensorIOMode::kINPUT) {
                input_name = name;
            } else {
                output_name = name;
            }
        }
        require(input_name && output_name, "network arity");
        context.reset(engine->createExecutionContext());
        require(bool(context), "createExecutionContext");
    }

public:
    Session(int argc, char** argv, bool typed = false) {
        std::setbuf(stdout, nullptr);
        CUDA_CHECK(cudaStreamCreate(&stream));
        if (argc != 1) {
            std::string mode = argv[1];
            bool reuse = mode == "--load-engine";
            require(argc == 2 && (reuse || mode == "--save-engine"), "engine options");
            mount_cache(reuse);
            if (reuse) {
                std::puts("TRT loading saved engine");
                load();
                return;
            }
        }
        builder.reset(createInferBuilder(logger));
        require(builder && builder->setMaxThreads(1), "createInferBuilder");
        unsigned flags = typed ? 1u << unsigned(NetworkDefinitionCreationFlag::kSTRONGLY_TYPED) : 0;
        net.reset(builder->createNetworkV2(flags));
        config.reset(builder->createBuilderConfig());
        require(net && config, "createNetworkV2");
        config->setBuilderOptimizationLevel(0);
        config->setMemoryPoolLimit(MemoryPoolType::kWORKSPACE, 64u << 20);
    }

    bool needs_build() const {
        return !engine;
    }

    ~Session() {
        CUDA_CHECK(cudaStreamDestroy(stream));
    }

    void build() {
        require(net->getNbInputs() == 1 && net->getNbOutputs() == 1, "network arity");
        std::puts("TRT building network");
        std::unique_ptr<IHostMemory> plan(builder->buildSerializedNetwork(*net, *config));
        require(plan && plan->size(), "buildSerializedNetwork");
        std::ofstream file(plan_path, std::ios::binary);
        file.write(static_cast<const char*>(plan->data()), plan->size());
        file.close();
        require(file.good(), "save engine");
        plan.reset();
        load();
    }

    size_t input_size() const {
        return elements(context->getTensorShape(input_name));
    }
    size_t output_size() const {
        return elements(context->getTensorShape(output_name));
    }

    void run(DeviceArray<float>& input, DeviceArray<float>& output, const Dims* shape = nullptr) {
        const char* x = input_name;
        const char* y = output_name;
        if (shape) {
            require(context->setInputShape(x, *shape), "setInputShape");
        }
        require(engine->getTensorDataType(x) == DataType::kFLOAT &&
                    engine->getTensorDataType(y) == DataType::kFLOAT &&
                    elements(context->getTensorShape(x)) == input.host.size() &&
                    elements(context->getTensorShape(y)) == output.host.size(),
                "I/O layout");
        require(context->setTensorAddress(x, input.ptr) && context->setTensorAddress(y, output.ptr),
                "setTensorAddress");
        output.poison();
        CUDA_CHECK(cudaDeviceSynchronize());
        require(context->enqueueV3(stream), "enqueueV3");
        CUDA_CHECK(cudaStreamSynchronize(stream));
        output.download();
    }
};
} // namespace trt
