/* Length-prefixed weights and independent CPU reference tensors. */
#pragma once
#include "computeCheck.cuh"

struct VisionFixture {
    const char* model;
    FILE* input = nullptr;
    int checks = 0;
    double largest = 0;

    void open(const char* name, const char* path) {
        model = name;
        input = std::fopen(path, "rb");
        if (!input) {
            std::perror(path);
            std::exit(1);
        }
    }

    template <class T>
    void read_record(std::vector<T>& values) {
        uint32_t n;
        if (std::fread(&n, sizeof(n), 1, input) != 1 || n != values.size() ||
            std::fread(values.data(), sizeof(T), n, input) != n) {
            std::fprintf(stderr, "Invalid %s record after check %d\n", model, checks);
            std::exit(1);
        }
    }

    template <class T>
    void upload(DeviceArray<T>& data) {
        read_record(data.host);
        data.upload();
    }

    template <class T>
    void compare(const char* name, DeviceArray<T>& data) {
        data.download();
        std::vector<T> expected(data.host.size());
        read_record(expected);
        double error = 0, norm = 0, maximum = 0, scale = 0;
        for (size_t i = 0; i < expected.size(); ++i) {
            double ref = float(expected[i]), diff = float(data.host[i]) - ref;
            error += diff * diff;
            norm += ref * ref;
            maximum = std::max(maximum, std::abs(diff));
            scale = std::max(scale, std::abs(ref));
        }
        double relative = std::sqrt(error / std::max(norm, 1e-30));
        std::printf("%s check=%d op=%s values=%zu relative_l2=%g max_abs=%g\n",
                    model, ++checks, name, expected.size(), relative, maximum);
        if (!(relative <= 0.01 && maximum <= 0.04 * scale)) {
            std::exit(1);
        }
        largest = std::max(largest, relative);
    }

    void finish() {
        if (std::fgetc(input) != EOF || std::ferror(input)) {
            std::fprintf(stderr, "Unexpected data after %s logits\n", model);
            std::exit(1);
        }
        std::fclose(input);
    }

    int classification(const DeviceArray<float>& scores) {
        finish();
        return std::max_element(scores.host.begin(), scores.host.end()) - scores.host.begin();
    }
};
