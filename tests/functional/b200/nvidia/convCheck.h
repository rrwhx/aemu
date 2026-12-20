/* Unit-stride cross-correlation shared by cuDNN and TensorRT checks. */
#pragma once
#include <vector>

struct ImageShape {
    int channels, h, w;
    bool channels_last = false;

    int size() const {
        return channels * h * w;
    }
    int index(int c, int y, int x) const {
        return channels_last ? (y * w + x) * channels + c : (c * h + y) * w + x;
    }
};

template <class T, class W>
static std::vector<float> reference_conv(const ImageShape& in, const T* src,
                                         const std::vector<W>& weights, const ImageShape& out,
                                         int kernel, int groups, int pad) {
    std::vector<float> result(out.size());
    int depth = in.channels / groups;
    for (int c = 0; c < out.channels; c++) {
        int first = (c / (out.channels / groups)) * depth;
        for (int y = 0; y < out.h; y++) {
            for (int x = 0; x < out.w; x++) {
                double sum = 0;
                for (int i = 0; i < kernel * kernel; i++) {
                    int r = y + i / kernel - pad;
                    int s = x + i % kernel - pad;
                    if (r < 0 || r >= in.h || s < 0 || s >= in.w) {
                        continue;
                    }
                    for (int k = 0; k < depth; k++) {
                        int f = !in.channels_last ? (c * depth + k) * kernel * kernel + i : (c * kernel * kernel + i) * depth + k;
                        sum += double(float(src[in.index(first + k, r, s)])) * float(weights[f]);
                    }
                }
                result[out.index(c, y, x)] = sum;
            }
        }
    }
    return result;
}
