/* Host storage and scalar references for independent CUDA checks. */
#pragma once
#include "check.cuh"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

template <class T>
struct DeviceArray {
    std::vector<T> host;
    T* ptr;

    explicit DeviceArray(size_t count) : host(count) {
        CUDA_CHECK(cudaMalloc(&ptr, bytes()));
    }
    DeviceArray(const DeviceArray&) = delete;
    DeviceArray& operator=(const DeviceArray&) = delete;
    ~DeviceArray() {
        CUDA_CHECK(cudaFree(ptr));
    }

    size_t bytes() const {
        return host.size() * sizeof(T);
    }
    void upload() {
        CUDA_CHECK(cudaMemcpy(ptr, host.data(), bytes(), cudaMemcpyHostToDevice));
    }
    void download() {
        CUDA_CHECK(cudaMemcpy(host.data(), ptr, bytes(), cudaMemcpyDeviceToHost));
    }
    void poison() {
        CUDA_CHECK(cudaMemset(ptr, 0xff, bytes()));
    }
    void fill(uint32_t seed) {
        for (T& x : host) {
            seed = 1664525 * seed + 1013904223;
            x = T((int(seed >> 27) - 16) / 16.0f);
        }
        upload();
    }
};

struct Comparison {
    double tolerance;
    double maximum = 0;
    int count = 0;

    void check(double actual, double expected) {
        double error = std::abs(actual - expected);
        if (!(error <= tolerance)) {
            std::fprintf(stderr, "Output %d mismatch, got %g expected %g\n", count, actual, expected);
            std::exit(1);
        }
        maximum = std::max(maximum, error);
        count++;
    }
};

/* A row accessor returns pointers to one key and value. MLA uses a
 * wider key than value and may resolve each pair through a page table. */
template <class Input, class Output, class Lookup>
static double check_attention(Comparison& diff, const Input* query, const Output* actual,
                              int keys, int width, int value_width, double scale, Lookup lookup) {
    std::vector<double> weights(keys);
    for (int j = 0; j < keys; j++) {
        const auto* key = lookup(j).first;
        double dot = 0;
        for (int d = 0; d < width; d++) {
            dot += double(float(query[d])) * float(key[d]);
        }
        weights[j] = scale * dot;
    }
    double high = *std::max_element(weights.begin(), weights.end());
    double sum = 0;
    std::vector<double> result(value_width);
    for (int j = 0; j < keys; j++) {
        const auto* value = lookup(j).second;
        double weight = std::exp(weights[j] - high);
        sum += weight;
        for (int d = 0; d < value_width; d++) {
            result[d] += weight * float(value[d]);
        }
    }
    for (int d = 0; d < value_width; d++) {
        diff.check(float(actual[d]), result[d] / sum);
    }
    return high + std::log(sum);
}
